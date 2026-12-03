# 04 — Adding Custom CLI Tools, Python Packages & Local Agents

Colchix OS keeps `/` (`ROOT_RO`) permanently read-only and immutable. All user-installed tools, Python packages, and agent scripts live on Partition 3 (`/data`), which is mounted read-only by default and unlocked only while making changes.

---

## 1. Safely Unlocking & Relocking `/data` (`rw-data` / `ro-data`)

```sh
rw-data      # remounts /data read-write (noatime)
# ... install binaries into /data/bin, scripts into /data/scripts, venv into /data/venv ...
ro-data      # runs sync and remounts /data read-only
```

Verify mount flags anytime:
```sh
grep ' /data ' /proc/mounts
```

---

## 2. Installing Standalone Static Binaries into `/data/bin`

`/data/bin` is the **first directory in `$PATH`** (set in `/etc/profile` and `/sbin/init`), so anything executable placed there is immediately available as a normal command.

```sh
rw-data
curl -fL -o /data/bin/mytool "https://example.com/releases/mytool-linux-amd64"
chmod 0755 /data/bin/mytool
ro-data

# Confirm it resolves from /data/bin
which mytool
```

### Building Compatible Static Binaries on Another Machine
- **Go:**
  ```bash
  CGO_ENABLED=0 GOOS=linux GOARCH=amd64 go build -ldflags="-s -w" -o mytool .
  ```
- **Rust:**
  ```bash
  rustup target add x86_64-unknown-linux-musl
  cargo build --release --target x86_64-unknown-linux-musl
  ```
- **C / C++ (on Alpine or musl toolchain):**
  ```bash
  gcc -O3 -march=skylake -mtune=skylake -mno-avx512f -static mytool.c -o mytool
  ```

---

## 3. Alpine `musl` vs `glibc` Binary Compatibility

Colchix OS uses **Alpine Linux 3.23 (`musl` libc)**, not `glibc`.
- **Static binaries** and **musl-linked binaries** run natively with zero friction.
- **Standard Debian/Ubuntu `glibc` dynamic binaries** expect `/lib64/ld-linux-x86-64.so.2` and will fail with `not found` even when the file exists.

### Inspect Any Binary Before Installing (`file` & `ldd`)
Both `file` and `ldd` are pre-installed in the rootfs:

```sh
file /data/bin/mytool
ldd /data/bin/mytool
```

| Output | Compatibility on `themis` |
| --- | --- |
| `statically linked` | Runs natively |
| `interpreter /lib/ld-musl-x86_64.so.1` | Runs natively (check `ldd` shows no missing `.so` libs) |
| `interpreter /lib64/ld-linux-x86-64.so.2` | Needs a static/musl build (or `gcompat` in a custom rootfs rebuild) |

### What About `gcompat`?
`gcompat` is **not** pre-installed in the stock image to keep the OS pure `musl` and minimal. If you strictly need a closed-source `glibc`-linked CLI tool, add `gcompat` to the `apk add` list in [`rootfs/build_rootfs.sh`](../rootfs/build_rootfs.sh) and trigger a GitHub Actions rebuild — `gcompat` provides a lightweight `/lib64/ld-linux-x86-64.so.2` + `libgcompat.so.0` compatibility shim translating common glibc symbols onto musl. Whenever source or musl releases exist, prefer static or musl builds.

---

## 4. Persistent Python Virtual Environment (`/data/venv`)

`python3` and `py3-pip` are pre-installed in the read-only rootfs. Create a persistent virtual environment under `/data/venv` so packages survive reboots without modifying `/`:

```sh
rw-data
python3 -m venv /data/venv
. /data/venv/bin/activate
pip install --no-cache-dir requests pyyaml mcp
ro-data
```

Use it after any reboot (even while `/data` is mounted **read-only**!):
```sh
. /data/venv/bin/activate
python3 /data/scripts/my_agent.py
```

*(Because `$TMPDIR` points to `/tmp` → `/ram/tmp`, pip and Python temporary files stay in RAM and never clutter `/data`.)*

---

## 5. Connecting a Local Tool-Calling Script / MCP Client with a YAML Allowlist

Keep custom agents and MCP scripts constrained to explicit hostnames and local paths via a versioned allowlist file (`/data/scripts/config.yaml`).

### Example Allowlist (`/data/scripts/config.yaml`)
```yaml
llm:
  base_url: "http://127.0.0.1:8080/v1/chat/completions"
  model: "local"
  timeout_sec: 120

security:
  allowed_hosts:
    - "127.0.0.1"
    - "localhost"
  allowed_read_dirs:
    - "/ram/out"
    - "/data/scripts"
  allowed_write_dirs:
    - "/ram/out"
```

### Example Python Tool-Calling Script (`/data/scripts/local_agent.py`)
```python
#!/data/venv/bin/python3
import json
import pathlib
import sys
import urllib.parse
import urllib.request
import yaml

CFG_PATH = pathlib.Path("/data/scripts/config.yaml")
cfg = yaml.safe_load(CFG_PATH.read_text())

ALLOWED_HOSTS = set(cfg["security"]["allowed_hosts"])
ALLOWED_READ = [pathlib.Path(p).resolve() for p in cfg["security"]["allowed_read_dirs"]]
ALLOWED_WRITE = [pathlib.Path(p).resolve() for p in cfg["security"]["allowed_write_dirs"]]


def assert_host_allowed(url: str) -> None:
    host = urllib.parse.urlparse(url).hostname
    if host not in ALLOWED_HOSTS:
        raise PermissionError(f"Blocked outbound host: {host!r} (not in allowed_hosts)")


def assert_path_allowed(path: pathlib.Path, roots: list[pathlib.Path]) -> pathlib.Path:
    resolved = path.resolve()
    if not any(resolved == r or r in resolved.parents for r in roots):
        raise PermissionError(f"Blocked path outside allowlist: {resolved}")
    return resolved


def write_ram_output(filename: str, content: str) -> str:
    dst = assert_path_allowed(pathlib.Path("/ram/out") / pathlib.Path(filename).name, ALLOWED_WRITE)
    dst.write_text(content, encoding="utf-8")
    return str(dst)


def ask_local_llm(prompt: str) -> str:
    url = cfg["llm"]["base_url"]
    assert_host_allowed(url)
    payload = json.dumps({
        "model": cfg["llm"]["model"],
        "messages": [{"role": "user", "content": prompt}],
        "temperature": 0.2,
    }).encode("utf-8")
    req = urllib.request.Request(url, data=payload, headers={"Content-Type": "application/json"})
    with urllib.request.urlopen(req, timeout=cfg["llm"]["timeout_sec"]) as resp:
        data = json.loads(resp.read().decode("utf-8"))
    return data["choices"][0]["message"]["content"]


if __name__ == "__main__":
    prompt = " ".join(sys.argv[1:]) or "Summarize our local Skylake environment."
    reply = ask_local_llm(prompt)
    out_file = write_ram_output("last_reply.md", reply)
    print(reply)
    print(f"\n[saved to {out_file}]", file=sys.stderr)
```

### Connecting a Stdio MCP Server Locally
Any Python stdio MCP server installed inside `/data/venv` can be spawned directly by your agent script via `subprocess` (`["/data/venv/bin/python3", "/data/scripts/my_mcp_server.py"]`) over stdin/stdout—zero extra ports, zero rootfs writes, and every tool handler enforces the same `assert_host_allowed` / `assert_path_allowed` checks against `/data/scripts/config.yaml`.

Next: [05 — Ephemeral `/ram` Workflow & Exporting Files](05-amnesia-sessions-and-export.md)
