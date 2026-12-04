# 04 — Adding Custom CLI Tools, Packages, Python & Local Agents

Colchix OS keeps `/` (`ROOT_RO`) permanently read-only and immutable (so `apk` is intentionally omitted from runtime), and ships with a complete native developer toolchain pre-installed:

- **Version control, editors & console mouse:** `git`, `micro` (default `$EDITOR`: `Ctrl+S` save, `Ctrl+Q` quit, `Ctrl+C`/`Ctrl+V`, `Ctrl+F` find, `Ctrl+Z` undo), `nano`, `gpm` (touchpad/USB mouse copy & paste on `tty1`), `tmux`, `htop`, `less`, `diffutils`, `patch`
- **C / C++ compiler toolchain:** `gcc`, `g++`, `make`, `binutils`, `musl-dev`, `linux-headers`, `cmake`, `samu` (`samurai`), `pkgconf`, `strace`
- **Python & native compiler:** `python3`, `pip`, `python3-dev`, `cython` (compiles `.py`/`.pyx` → C → native Skylake binaries)
- **Archives, sync & data:** `tar`, `gzip`, `xz`, `unzip`, `zip`, `rsync`, `sqlite3`, `curl`, `jq`, `openssl`, `file`

For anything extra beyond the built-in suite, you have three clean ways to add packages and tools:

| What You Need | Best Method | Persists Across Reboots? | Needs OS Rebuild? |
| --- | --- | --- | --- |
| **Python libraries & CLI apps** (`requests`, `httpx`, `mcp`, `aider`, etc.) | `pip install` inside `/data/venv` | Yes (`/data`) | No |
| **C/C++/Cython programs & standalone binaries** | Compile right on `themis` or copy into `/data/bin/` (first on `$PATH`) | Yes (`/data`) | No |
| **Additional Alpine system packages** (`ripgrep`, `gcompat`, `go`, etc.) | Add package name to `rootfs/build_rootfs.sh` & push | Yes (`ROOT_RO`) | Yes (~3 min cached CI) |

---

## 0. Compiling C, C++, and Python Natively on `themis`

Because `/tmp` points to `/ram/tmp` (384 MiB `tmpfs`), `gcc`, `g++`, `cmake`, and `cython` compile directly on `themis` with zero writes to `/`:

### Compile a Skylake-Optimized C/C++ Binary into `/data/bin`
```sh
rw-data
gcc -O3 -march=skylake -mtune=skylake -mno-avx512f mytool.c -o /data/bin/mytool
ro-data
mytool
```

### Compile a Python Script to a Native Skylake Binary (Cython)
```sh
rw-data
cython --embed -3 /data/scripts/app.py -o /tmp/app.c
gcc -O3 -march=skylake -mtune=skylake -mno-avx512f /tmp/app.c \
  $(python3-config --includes --ldflags --embed) -o /data/bin/app
rm -f /tmp/app.c
ro-data
app
```

*(For standard `.pyc` bytecode compilation only, run `python3 -m py_compile app.py`.)*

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

## 5. Installing System OS Packages (Permanent via GitHub Actions or On-Device Extraction)

### Option A — Bake Alpine Packages Permanently into `ROOT_RO` (Recommended for Multi-Library Tools)
Because the kernel and `llama.cpp` stay cached in GitHub Actions, adding Alpine 3.23 packages takes only **~2.5 minutes**:

1. Edit [`rootfs/build_rootfs.sh`](../rootfs/build_rootfs.sh) and append any Alpine 3.23 package names to the `apk --root /rootfs --initdb --no-cache add` list (for example `ripgrep`, `gcompat`, `fd`, `go`):
   ```bash
   apk --root /rootfs --initdb --no-cache add \
       ...
       e2fsprogs-extra \
       ripgrep \
       gcompat
   ```
2. Commit and push to `main`:
   ```bash
   git add rootfs/build_rootfs.sh
   git commit -m "Add ripgrep and gcompat to Alpine rootfs"
   git push origin main
   ```
3. Download the updated `colchix_os.img.xz` from the rolling `latest` GitHub Release.

### Option B — Extract a Single Self-Contained Alpine Package Directly onto `/data/bin` (No Rebuild)
Every Alpine `.apk` package in the `v3.23` repository is a standard `.tar.gz` archive. For small self-contained musl binaries (no extra shared libraries beyond `musl`/`libstdc++`/`libgcc`), you can pull and extract them directly on `themis`:

```sh
# Browse package filenames at https://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64/
# Example: extract a single binary into /data/bin
rw-data
mkdir -p /tmp/pkg
curl -fL "https://dl-cdn.alpinelinux.org/alpine/v3.23/main/x86_64/<package-name>.apk" \
  | tar -xz -C /tmp/pkg
cp /tmp/pkg/usr/bin/<binary> /data/bin/
chmod 0755 /data/bin/<binary>
ldd /data/bin/<binary>   # confirm no 'Error loading shared library' lines
rm -rf /tmp/pkg
ro-data
```

---

## 6. Connecting a Local Tool-Calling Script / MCP Client with a YAML Allowlist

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
