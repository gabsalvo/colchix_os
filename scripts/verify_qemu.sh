#!/usr/bin/env bash
# SKYLAKE-LLM-840G3 — Automated Headless QEMU + OVMF Verification Suite
# Boots the assembled GPT disk image under -cpu Skylake-Client -m 4096 and asserts all invariants.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
IMG="${1:-$REPO_ROOT/dist/colchix_os.img}"
BOOT_TIMEOUT="${BOOT_TIMEOUT:-240}"
CMD_TIMEOUT="${CMD_TIMEOUT:-60}"

if [[ ! -s "$IMG" ]]; then
    echo "[qemu-verify] ERROR: Disk image not found at $IMG" >&2
    exit 1
fi

OVMF_CODE=""
OVMF_VARS=""
for candidate in \
    /usr/share/OVMF/OVMF_CODE_4M.fd \
    /usr/share/OVMF/OVMF_CODE.fd \
    /usr/share/ovmf/OVMF.fd
do
    if [[ -r "$candidate" ]]; then
        OVMF_CODE="$candidate"
        break
    fi
done

if [[ -z "$OVMF_CODE" ]]; then
    echo "[qemu-verify] ERROR: OVMF firmware not found (install package 'ovmf')." >&2
    exit 1
fi

if [[ "$OVMF_CODE" == *"_4M.fd" && -r /usr/share/OVMF/OVMF_VARS_4M.fd ]]; then
    OVMF_VARS="/usr/share/OVMF/OVMF_VARS_4M.fd"
elif [[ -r /usr/share/OVMF/OVMF_VARS.fd ]]; then
    OVMF_VARS="/usr/share/OVMF/OVMF_VARS.fd"
fi

TMP_VARS=""
TMP_VARS_SSD=""
TMP_SSD=""
cleanup() {
    if [[ -n "$TMP_VARS" && -f "$TMP_VARS" ]]; then
        rm -f "$TMP_VARS"
    fi
    if [[ -n "$TMP_VARS_SSD" && -f "$TMP_VARS_SSD" ]]; then
        rm -f "$TMP_VARS_SSD"
    fi
    if [[ -n "$TMP_SSD" && -f "$TMP_SSD" ]]; then
        rm -f "$TMP_SSD"
    fi
}
trap cleanup EXIT

if [[ -n "$OVMF_VARS" ]]; then
    TMP_VARS="$(mktemp /tmp/ovmf-vars.XXXXXX.fd)"
    cp "$OVMF_VARS" "$TMP_VARS"
    TMP_VARS_SSD="$(mktemp /tmp/ovmf-vars-ssd.XXXXXX.fd)"
    cp "$OVMF_VARS" "$TMP_VARS_SSD"
fi

TMP_SSD="$(mktemp /tmp/test-ssd.XXXXXX.img)"
truncate -s 1536M "$TMP_SSD"

echo "[qemu-verify] Image     : $IMG"
echo "[qemu-verify] Test SSD  : $TMP_SSD (1536 MiB virtual target for flash-to-ssd + standalone SSD boot)"
echo "[qemu-verify] OVMF_CODE : $OVMF_CODE"
echo "[qemu-verify] OVMF_VARS : ${TMP_VARS:-<none, using -bios>}"
echo "[qemu-verify] Boot timeout: ${BOOT_TIMEOUT}s (software TCG Skylake-Client emulation)"

python3 - "$IMG" "$OVMF_CODE" "$TMP_VARS" "$TMP_VARS_SSD" "$BOOT_TIMEOUT" "$CMD_TIMEOUT" "$TMP_SSD" <<'PYEOF'
import base64
import os
import re
import select
import subprocess
import sys
import time

img, ovmf_code, ovmf_vars, ovmf_vars_ssd, boot_timeout_s, cmd_timeout_s, test_ssd = (
    sys.argv[1],
    sys.argv[2],
    sys.argv[3],
    sys.argv[4],
    int(sys.argv[5]),
    int(sys.argv[6]),
    sys.argv[7],
)

ANSI_RE = re.compile(r"\x1b\[[0-9;?]*[ -/]*[@-~]|\x1b[@-Z\\-_]")


def strip_ansi(text: str) -> str:
    return ANSI_RE.sub("", text).replace("\r", "")


class QemuSession:
    def __init__(self, drives: list[str], vars_path: str):
        self.drives = drives
        self.vars_path = vars_path
        self.proc = None
        self.buf = ""
        self.test_idx = 0

    def __enter__(self):
        cmd = [
            "qemu-system-x86_64",
            "-machine", "q35",
            "-cpu", "Skylake-Client",
            "-smp", "2",
            "-m", "4096",
            "-nographic",
            "-monitor", "none",
            "-serial", "stdio",
            "-no-reboot",
            "-device", "e1000e,netdev=net0",
            "-netdev", "user,id=net0",
        ]
        for drv in self.drives:
            cmd += ["-drive", drv]

        if self.vars_path:
            cmd += [
                "-drive", f"if=pflash,format=raw,unit=0,readonly=on,file={ovmf_code}",
                "-drive", f"if=pflash,format=raw,unit=1,file={self.vars_path}",
            ]
        else:
            cmd += ["-bios", ovmf_code]

        print("[qemu-verify] Launching:", " ".join(cmd), flush=True)
        self.proc = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.STDOUT,
            bufsize=0,
        )
        return self

    def __exit__(self, exc_type, exc, tb):
        if self.proc is not None and self.proc.poll() is None:
            self.proc.kill()
            self.proc.wait()

    def read_until(self, marker: str, timeout: int, label: str) -> str:
        deadline = time.monotonic() + timeout
        fd = self.proc.stdout.fileno()

        while time.monotonic() < deadline:
            if marker in self.buf:
                idx = self.buf.index(marker) + len(marker)
                out = self.buf[:idx]
                self.buf = self.buf[idx:]
                return out

            if "Kernel panic" in self.buf or "Attempted to kill init" in self.buf:
                print("\n[qemu-verify] FATAL: Kernel panic detected during", label, flush=True)
                sys.exit(1)

            if self.proc.poll() is not None:
                try:
                    rem = os.read(fd, 65536).decode("utf-8", errors="replace")
                    if rem:
                        clean = strip_ansi(rem)
                        sys.stdout.write(clean)
                        sys.stdout.flush()
                        self.buf += clean
                except OSError:
                    pass
                if marker in self.buf:
                    idx = self.buf.index(marker) + len(marker)
                    out = self.buf[:idx]
                    self.buf = self.buf[idx:]
                    return out
                print(
                    f"\n[qemu-verify] ERROR: QEMU exited unexpectedly (rc={self.proc.returncode}) while waiting for {label}",
                    flush=True,
                )
                sys.exit(1)

            remaining = max(0.1, min(1.0, deadline - time.monotonic()))
            r, _, _ = select.select([fd], [], [], remaining)
            if r:
                chunk = os.read(fd, 4096)
                if not chunk:
                    continue
                clean = strip_ansi(chunk.decode("utf-8", errors="replace"))
                sys.stdout.write(clean)
                sys.stdout.flush()
                self.buf += clean

        print(f"\n[qemu-verify] ERROR: Timed out after {timeout}s waiting for {label}", flush=True)
        sys.exit(1)

    def run_cmd(self, shell_cmd: str, timeout: int = cmd_timeout_s) -> tuple[int, str]:
        self.test_idx += 1
        begin_tag = f"__BEGIN_T{self.test_idx}__"
        end_tag = f"__END_T{self.test_idx}__"
        # Split sentinel strings in printf args so TTY input echo never matches the output sentinel!
        payload = (
            f"printf '\\n%s%s\\n' '__BEGIN_' 'T{self.test_idx}__'; "
            f"{shell_cmd}; "
            f"printf '\\n%s%s:%d\\n' '__END_' 'T{self.test_idx}__' \"$?\"\n"
        )
        self.proc.stdin.write(payload.encode("utf-8"))
        self.proc.stdin.flush()

        raw = self.read_until(f"{end_tag}:", timeout, f"command T{self.test_idx}")
        tail = self.read_until("\n", 10, f"command T{self.test_idx} exit code")
        rc_str = tail.strip().split()[0]
        try:
            rc = int(rc_str)
        except ValueError:
            print(f"[qemu-verify] ERROR: Could not parse exit code from '{rc_str}'", flush=True)
            sys.exit(1)

        if begin_tag in raw:
            body = raw.split(begin_tag, 1)[1]
        else:
            body = raw
        body = body.rsplit(f"{end_tag}:", 1)[0].strip()
        return rc, body

    def poweroff(self):
        self.run_cmd("sync")
        self.proc.stdin.write(b"poweroff -f\n")
        self.proc.stdin.flush()
        try:
            self.proc.wait(timeout=15)
        except subprocess.TimeoutExpired:
            self.proc.terminate()
            self.proc.wait(timeout=5)


def parse_mounts(mounts_out: str) -> dict[str, tuple[str, list[str]]]:
    mount_map = {}
    for line in mounts_out.splitlines():
        parts = line.split()
        if len(parts) >= 4:
            mount_map[parts[1]] = (parts[2], parts[3].split(","))
    return mount_map


# =========================================================================
# STAGE 1: Boot USB image (snapshot=on) + blank 1536 MiB target SSD (/dev/sdb)
# =========================================================================
with QemuSession(
    drives=[
        f"file={img},format=raw,if=ide,index=0,snapshot=on",
        f"file={test_ssd},format=raw,if=ide,index=1",
    ],
    vars_path=ovmf_vars,
) as vm:
    run_cmd = vm.run_cmd

    # 1. Wait for OVMF -> Linux EFI_STUB -> /sbin/init shell prompt
    print("[qemu-verify] [1/9] Waiting for OVMF boot into custom /sbin/init shell (host: themis)...", flush=True)
    vm.read_until("themis:", boot_timeout_s, "shell prompt")
    vm.read_until("# ", 15, "shell prompt terminator")
    time.sleep(1.0)
    print("\n[qemu-verify] PASS [1/9]: Booted cleanly into /sbin/init (themis) with zero kernel panic!", flush=True)

    rc, host_out = run_cmd("hostname")
    assert rc == 0 and host_out.strip() == "themis", f"Unexpected hostname: '{host_out}'"

    # Verify kernel version & cmdline (no i915.enable_psr=1, has i915.enable_dc=2)
    rc, cmdline = run_cmd("cat /proc/cmdline")
    assert rc == 0, f"cat /proc/cmdline failed (rc={rc})"
    assert "i915.enable_psr=1" not in cmdline, f"Unexpected i915.enable_psr=1 in cmdline: {cmdline}"
    assert "i915.enable_dc=2" in cmdline, f"Missing i915.enable_dc=2 in cmdline: {cmdline}"
    assert "mitigations=off" in cmdline, f"Missing mitigations=off in cmdline: {cmdline}"
    assert "transparent_hugepage=always" in cmdline, f"Missing transparent_hugepage=always in cmdline: {cmdline}"
    print("[qemu-verify] Verified kernel cmdline OK.", flush=True)

    # 2. Assert idle OS RAM usage < 95 MB
    # Note: MemAvailable subtracts Linux's static zone low-watermark reserve (~120 MB on 4 GB RAM),
    # so compute standard Linux 'free -m' used RAM (MemTotal - MemFree - Buffers - Cached - SReclaimable)
    # AND also verify strict unadjusted allocated RAM (MemTotal - MemFree) < 95 MB.
    print("[qemu-verify] [2/9] Checking idle OS RAM usage (< 95 MB)...", flush=True)
    rc, meminfo = run_cmd(
        "awk '/^(MemTotal|MemFree|MemAvailable|Buffers|Cached|SReclaimable):/ {print $1, $2}' /proc/meminfo"
    )
    assert rc == 0, f"Reading /proc/meminfo failed (rc={rc})"
    mem = {}
    for line in meminfo.splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[0].endswith(":"):
            mem[parts[0][:-1]] = int(parts[1])
    alloc_mb = (mem["MemTotal"] - mem["MemFree"]) / 1024.0
    used_mb = (
        mem["MemTotal"]
        - mem["MemFree"]
        - mem.get("Buffers", 0)
        - mem.get("Cached", 0)
        - mem.get("SReclaimable", 0)
    ) / 1024.0
    print(
        f"[qemu-verify] Memory: Total={mem['MemTotal']/1024:.1f} MB, "
        f"Free={mem['MemFree']/1024:.1f} MB, "
        f"Allocated(Total-Free)={alloc_mb:.1f} MB, "
        f"Used(free -m)={used_mb:.1f} MB",
        flush=True,
    )
    assert used_mb < 95.0, f"Idle OS RAM usage too high: {used_mb:.1f} MB (limit < 95 MB)"
    assert alloc_mb < 95.0, f"Total allocated RAM (incl. cache) too high: {alloc_mb:.1f} MB (limit < 95 MB)"
    print(
        f"[qemu-verify] PASS [2/9]: Idle OS RAM usage is {used_mb:.1f} MB "
        f"(total allocated incl. cache: {alloc_mb:.1f} MB, limit < 95 MB)!",
        flush=True,
    )

    # 3. Assert /ram is tmpfs, / is ro+noatime, /data is ro+noatime, /data/bin is in $PATH, starter model present
    print("[qemu-verify] [3/9] Checking mounts (/ ro,noatime, /data ro,noatime, /ram tmpfs), $PATH, and built-in starter model...", flush=True)
    rc, mounts_out = run_cmd("cat /proc/mounts")
    assert rc == 0, f"cat /proc/mounts failed (rc={rc})"
    mount_map = parse_mounts(mounts_out)

    assert "/" in mount_map, "Root '/' mount missing"
    assert "ro" in mount_map["/"][1] and "noatime" in mount_map["/"][1], f"Root '/' not ro,noatime: {mount_map['/']}"
    assert "/ram" in mount_map, "/ram mount missing"
    assert mount_map["/ram"][0] == "tmpfs", f"/ram is not tmpfs: {mount_map['/ram']}"
    assert "/data" in mount_map, "/data mount missing"
    assert "ro" in mount_map["/data"][1] and "noatime" in mount_map["/data"][1], f"/data not ro,noatime: {mount_map['/data']}"

    rc, path_out = run_cmd('echo "$PATH"')
    assert rc == 0, f"echo PATH failed (rc={rc})"
    assert "/data/bin" in path_out.split(":"), f"/data/bin not in PATH: {path_out}"

    rc, data_dirs = run_cmd(
        "ls -d /data/models /data/bin /data/scripts && "
        "test -s /data/models/smollm2-135m-instruct-q4_0.gguf && "
        "test -L /data/models/active.gguf && "
        "test \"$(readlink /data/models/active.gguf)\" = 'smollm2-135m-instruct-q4_0.gguf'"
    )
    assert rc == 0, f"Expected /data subdirectories or built-in starter model missing: {data_dirs}"
    print("[qemu-verify] PASS [3/9]: Mounts (/ ro,noatime, /data ro,noatime, /ram tmpfs), $PATH, and starter model verified!", flush=True)

    # 4. Assert llama-server --version, llama-cli --version, python3 --version execute cleanly (no SIGILL)
    print("[qemu-verify] [4/9] Verifying llama-server, llama-cli, and python3 on Skylake-Client CPU...", flush=True)
    rc, llama_srv_ver = run_cmd("/usr/local/bin/llama-server --version", timeout=90)
    assert rc == 0, f"llama-server --version failed (rc={rc}): {llama_srv_ver}"

    rc, llama_cli_ver = run_cmd("/usr/local/bin/llama-cli --version", timeout=90)
    assert rc == 0, f"llama-cli --version failed (rc={rc}): {llama_cli_ver}"

    rc, splash_ver = run_cmd("/usr/local/bin/colchix-splash --version")
    assert rc == 0 and "colchix-splash" in splash_ver, f"colchix-splash --version failed (rc={rc}): {splash_ver}"

    rc, py_ver = run_cmd("python3 --version")
    assert rc == 0, f"python3 --version failed (rc={rc}): {py_ver}"

    # Verify bundled dev toolchain (git, gcc/g++/cmake/samu, cython, tmux/micro/nano/gpm/htop/sqlite3)
    rc, dev_ver = run_cmd(
        "git --version && gcc --version | head -n1 && g++ --version | head -n1 && "
        "cmake --version | head -n1 && cython --version && tmux -V && micro --version | head -n1 && "
        "nano --version | head -n1 && gpm -v && htop --version | head -n1 && sqlite3 --version"
    )
    assert rc == 0, f"Developer toolchain / micro / gpm check failed (rc={rc}): {dev_ver}"

    # Live native C compilation & execution on read-only '/' (using /ram/tmp)
    rc, c_out = run_cmd(
        "printf '#include <stdio.h>\\nint main(void){puts(\"COLCHIX_C_OK\");return 0;}\\n' > /ram/tmp/t.c && "
        "gcc -O2 -march=skylake -mno-avx512f /ram/tmp/t.c -o /ram/tmp/t && "
        "/ram/tmp/t && rm -f /ram/tmp/t.c /ram/tmp/t",
        timeout=90,
    )
    assert rc == 0 and "COLCHIX_C_OK" in c_out, f"Live C compilation test failed (rc={rc}): {c_out}"

    # Live Python -> C -> native Skylake binary compilation via Cython + python3-dev + gcc
    rc, pyc_out = run_cmd(
        "printf 'print(\"COLCHIX_PY_NATIVE_OK\")\\n' > /ram/tmp/p.py && "
        "cython --embed -3 /ram/tmp/p.py -o /ram/tmp/p.c && "
        "gcc -O2 -march=skylake -mno-avx512f /ram/tmp/p.c $(python3-config --includes --ldflags --embed) -o /ram/tmp/p && "
        "/ram/tmp/p && rm -f /ram/tmp/p.py /ram/tmp/p.c /ram/tmp/p",
        timeout=120,
    )
    assert rc == 0 and "COLCHIX_PY_NATIVE_OK" in pyc_out, f"Live Cython native compile test failed (rc={rc}): {pyc_out}"
    print("[qemu-verify] PASS [4/9]: llama.cpp, splash, git, C/C++ compiler, and Cython Python-to-native compiler verified!", flush=True)

    # 5. Live functional verification of all daemons & helper CLIs (not just --help!)
    print("[qemu-verify] [5/9] Running live functional tests for colchix, skylake-tune, D-Bus+iwd+iw, dhcpcd+DNS, sshd+passwd, rw/ro-data, use-model, export-ram, and set-keymap...", flush=True)
    for cli in ("colchix", "colchix-info", "chat", "fetch-model", "use-model", "start-llm", "wifi-connect", "rw-data", "ro-data", "export-ram", "flash-to-ssd", "ssh-toggle", "set-keymap"):
        rc, out = run_cmd(f"{cli} --help")
        assert rc == 0, f"{cli} --help failed (rc={rc}): {out}"

    # Verify 'colchix' command prints ASCII banner + quote + telemetry
    rc, banner_out = run_cmd("colchix")
    assert rc == 0 and "Where no question can't go unanswered" in banner_out and "themis" in banner_out, (
        f"colchix banner output invalid (rc={rc}): {banner_out}"
    )

    # Verify /etc/machine-id is strict 32-char lowercase hex
    rc, mid_out = run_cmd("cat /etc/machine-id")
    assert rc == 0 and re.fullmatch(r"[0-9a-f]{32}", mid_out.strip() or ""), (
        f"Invalid /etc/machine-id (must be 32 hex chars): '{mid_out}'"
    )

    # Verify Intel e1000e eth0 acquired DHCP IPv4 and populated /etc/resolv.conf
    rc, net_out = run_cmd(
        "for _ in 1 2 3 4 5 6 7 8 9 10; do "
        "ip -4 addr show dev eth0 | grep -q 'inet ' && grep -q '^nameserver' /etc/resolv.conf && break; "
        "sleep 1; done; "
        "ip -4 addr show dev eth0 && cat /etc/resolv.conf"
    )
    assert rc == 0 and "inet 10.0.2." in net_out and "nameserver" in net_out, (
        f"eth0 dhcpcd / resolv.conf check failed (rc={rc}): {net_out}"
    )

    # Verify skylake-tune.sh settings, /dev/input/mice + live gpm console mouse daemon, EDITOR=micro, boot.sh.example templates, & zero [init] WARNING lines
    rc, tune_out = run_cmd(
        "grep -q '\\[always\\]' /sys/kernel/mm/transparent_hugepage/enabled && "
        "test \"$(cat /proc/sys/vm/overcommit_memory)\" = '1' && "
        "test \"$EDITOR\" = 'micro' && "
        "test -c /dev/input/mice && test -S /dev/gpmctl && pidof gpm >/dev/null && "
        "test -r /etc/colchix/boot.sh.example && sh -n /etc/colchix/boot.sh.example && "
        "test -r /data/scripts/boot.sh.example && sh -n /data/scripts/boot.sh.example && "
        "! grep -q '^\\[init\\] WARNING:' /ram/var/log/boot.log"
    )
    assert rc == 0, f"skylake-tune / gpm / micro / boot.sh.example / boot.log check failed (rc={rc}): {tune_out}"

    # Verify D-Bus + iwd + iw + wpa_supplicant start cleanly on our custom kernel (check_crypto passes & net.connman.iwd registers!)
    rc, iwd_out = run_cmd(
        "wifi-connect --check-daemons && iwctl adapter list && iw --version && wpa_supplicant -v | head -n1"
    )
    assert rc == 0 and "net.connman.iwd" in iwd_out, (
        f"D-Bus + iwd + iw daemon check failed (rc={rc}): {iwd_out}"
    )

    # Verify ssh-toggle on/status/off AND ephemeral 'passwd' in /ram/etc/shadow
    rc, ssh_out = run_cmd(
        "printf 'Clx9#Thm26!\\nClx9#Thm26!\\n' | passwd root && "
        "ssh-toggle on && ssh-toggle status | grep -q 'RUNNING' && "
        "ssh-toggle off && ssh-toggle status | grep -q 'STOPPED'"
    )
    assert rc == 0, f"ssh-toggle / passwd live test failed (rc={rc}): {ssh_out}"

    # Verify export-ram exits cleanly when /ram/out is empty
    rc, empty_exp = run_cmd("rm -rf /ram/out/* && export-ram | grep -q 'nothing to export'")
    assert rc == 0, f"export-ram empty check failed (rc={rc}): {empty_exp}"

    # Verify rw-data -> write mock GGUF -> ro-data -> use-model -> fetch-model skip-existing -> restore starter model
    rc, model_flow = run_cmd(
        "rw-data && "
        "python3 -c 'open(\"/data/models/flint-40b-a2.5b-abliterated-iq2_s.gguf\",\"wb\").write(b\"GGUF\\x03\\x00\\x00\\x00\")' && "
        "ro-data && "
        "use-model flint40b && "
        "use-model | grep -q 'Active: flint-40b-a2.5b-abliterated-iq2_s.gguf' && "
        "fetch-model --preset flint40b && "
        "use-model smollm2-135m && "
        "rw-data && rm -f /data/models/flint-40b-a2.5b-abliterated-iq2_s.gguf && ro-data && "
        "use-model | grep -q 'Active: smollm2-135m-instruct-q4_0.gguf' && "
        "grep ' /data ' /proc/mounts | grep -q 'ro,'"
    )
    assert rc == 0, f"rw-data / use-model / fetch-model live flow failed (rc={rc}): {model_flow}"

    # Verify set-keymap live switching (us -> it) & keymap listing
    rc, km_out = run_cmd(
        "test -r /usr/share/bkeymaps/it/it.bmap.gz && set-keymap --list | grep -qx 'it' && "
        "set-keymap us && test \"$(cat /ram/run/keymap)\" = 'us' && "
        "set-keymap it && test \"$(cat /ram/run/keymap)\" = 'it'"
    )
    assert rc == 0, f"set-keymap live switch check failed (rc={rc}): {km_out}"

    rc, presets_out = run_cmd("fetch-model --list-presets")
    assert rc == 0 and "flint40b" in presets_out and "gemma4-12b" in presets_out and "smollm2-135m" in presets_out, (
        f"fetch-model --list-presets failed: {presets_out}"
    )
    print("[qemu-verify] PASS [5/9]: colchix, skylake-tune, D-Bus+iwd+iw, dhcpcd+DNS, sshd+passwd, rw/ro-data, use-model, export-ram, and set-keymap all verified live!", flush=True)

    # 6. Live end-to-end inference test using the built-in starter GGUF model (chat, start-llm, OpenAI & Anthropic APIs, llama-cli)
    print("[qemu-verify] [6/9] Running live end-to-end LLM inference tests (chat, start-llm, OpenAI/Anthropic APIs, llama-cli)...", flush=True)

    # 6a. One-shot 'chat' auto-starts 'start-llm' with default flags (ctx=16384), streams a real reply, and shuts down cleanly
    rc, chat_out = run_cmd("chat --max-tokens 8 'Reply with hello.'", timeout=180)
    assert rc == 0 and len(chat_out.strip()) > 0, f"Live 'chat' inference failed (rc={rc}): {chat_out}"

    rc, srv_log = run_cmd("cat /ram/var/log/llama-server.log && ! pidof llama-server")
    assert rc == 0, f"llama-server did not exit cleanly after chat (rc={rc}): {srv_log}"
    assert "invalid argument" not in srv_log.lower(), f"Invalid argument in llama-server log: {srv_log}"
    assert "LLAMA_ARG_MODEL" not in srv_log, f"Unexpected LLAMA_ARG_MODEL warning in llama-server log: {srv_log}"

    # 6b. Launch start-llm directly (--lan --port 8081) and test /health, /v1/models, OpenAI /v1/chat/completions, and Anthropic /v1/messages
    rc, srv_start_out = run_cmd(
        "start-llm --lan --port 8081 --ctx 2048 >/ram/var/log/start-llm-ci.log 2>&1 & echo $! > /ram/run/ci-llm.pid; "
        "( i=0; while [ \"$i\" -lt 90 ]; do "
        "curl -sf http://127.0.0.1:8081/health >/dev/null && exit 0; "
        "sleep 1; i=$((i+1)); done; cat /ram/var/log/start-llm-ci.log; exit 1 )",
        timeout=120,
    )
    assert rc == 0, f"start-llm --lan --port 8081 did not become healthy (rc={rc}): {srv_start_out}"

    try:
        rc, oai_out = run_cmd(
            "curl -sf http://127.0.0.1:8081/v1/models | jq -e '.data | length > 0' >/dev/null && "
            "curl -sf http://127.0.0.1:8081/v1/chat/completions -H 'Content-Type: application/json' "
            "-d '{\"model\":\"local\",\"max_tokens\":8,\"messages\":[{\"role\":\"user\",\"content\":\"Say hi\"}]}' "
            "| jq -er '.choices[0].message.content | select(length > 0)'",
            timeout=120,
        )
        assert rc == 0 and len(oai_out.strip()) > 0, f"OpenAI /v1/chat/completions failed (rc={rc}): {oai_out}"

        rc, ant_out = run_cmd(
            "curl -sf http://127.0.0.1:8081/v1/messages -H 'Content-Type: application/json' -H 'anthropic-version: 2023-06-01' "
            "-d '{\"model\":\"local\",\"max_tokens\":8,\"messages\":[{\"role\":\"user\",\"content\":\"Say hi\"}]}' "
            "| jq -er '.content[0].text | select(length > 0)'",
            timeout=120,
        )
        assert rc == 0 and len(ant_out.strip()) > 0, f"Anthropic /v1/messages failed (rc={rc}): {ant_out}"
    finally:
        run_cmd(
            "kill \"$(cat /ram/run/ci-llm.pid 2>/dev/null)\" 2>/dev/null || pkill llama-server 2>/dev/null || true; "
            "rm -f /ram/run/ci-llm.pid; "
            "for _ in 1 2 3 4 5 6 7 8 9 10; do pidof llama-server >/dev/null 2>&1 || break; sleep 0.5; done"
        )

    # 6c. Verify direct llama-cli invocation with documented Skylake flags
    rc, cli_out = run_cmd(
        "taskset -c 0-1 /usr/local/bin/llama-cli --model /data/models/active.gguf "
        "--threads 2 --threads-batch 2 --ctx-size 512 --cache-type-k q8_0 --cache-type-v q4_0 "
        "--flash-attn on --no-warmup --single-turn -n 6 --prompt 'Hello' --no-display-prompt </dev/null",
        timeout=120,
    )
    assert rc == 0 and len(cli_out.strip()) > 0, f"llama-cli live inference failed (rc={rc}): {cli_out}"
    print("[qemu-verify] PASS [6/9]: Live chat, start-llm --lan (OpenAI + Anthropic APIs), and llama-cli inference verified on Skylake-Client!", flush=True)

    # 7. End-to-end flash-to-ssd + export-ram + flash-to-ssd --keep-data verification on virtual 1536 MiB target SSD (/dev/sdb)
    print("[qemu-verify] [7/9] Running end-to-end flash-to-ssd, export-ram & --keep-data upgrade test on /dev/sdb...", flush=True)
    rc, flash_out = run_cmd("printf 'YES\\n' | flash-to-ssd --force-hardware /dev/sdb", timeout=180)
    assert rc == 0, f"flash-to-ssd failed (rc={rc}): {flash_out}"
    assert "SUCCESS!" in flash_out, f"flash-to-ssd missing SUCCESS marker: {flash_out}"

    # SSD install must get its own partition IDs + the root=...602 kernel so it never clashes with the USB stick
    rc, ids_out = run_cmd(
        "blkid -s PARTUUID -o value /dev/sdb2 && blkid -s PARTUUID -o value /dev/sdb3 && "
        "mkdir -p /ram/mnt/verify-esp && mount -t vfat -o ro /dev/sdb1 /ram/mnt/verify-esp && "
        "cmp /ram/mnt/verify-esp/EFI/BOOT/BOOTX64.EFI /ram/mnt/verify-esp/EFI/COLCHIX/BOOTX64-SSD.EFI && "
        "echo SSD_KERNEL_OK; umount /ram/mnt/verify-esp"
    )
    assert "11111111-2222-3333-4444-555555555602" in ids_out.lower(), f"SSD root PARTUUID not ...602: {ids_out}"
    assert "11111111-2222-3333-4444-555555555603" in ids_out.lower(), f"SSD data PARTUUID not ...603: {ids_out}"
    assert "SSD_KERNEL_OK" in ids_out, f"SSD ESP does not boot the root=...602 kernel: {ids_out}"

    rc, exp_out = run_cmd(
        "echo 'colchix-export-ok' > /ram/out/verify.txt && "
        "export-ram /dev/sdb3 && "
        "rm -f /ram/out/verify.txt"
    )
    assert rc == 0, f"export-ram live test failed (rc={rc}): {exp_out}"

    # Test OS-only upgrade (--keep-data) preserves /dev/sdb3 (/data, exported files, and models)
    rc, keep_out = run_cmd("printf 'YES\\n' | flash-to-ssd --keep-data --force-hardware /dev/sdb", timeout=180)
    assert rc == 0 and "SUCCESS!" in keep_out, f"flash-to-ssd --keep-data failed (rc={rc}): {keep_out}"

    rc, verify_p3 = run_cmd(
        "mkdir -p /ram/mnt/verify-ssd && mount -t ext4 -o ro /dev/sdb3 /ram/mnt/verify-ssd && "
        "test -s /ram/mnt/verify-ssd/models/smollm2-135m-instruct-q4_0.gguf && "
        "test -f /ram/mnt/verify-ssd/README.txt && "
        "grep -q 'colchix-export-ok' /ram/mnt/verify-ssd/themis-out-*/verify.txt && "
        "df -Pk /ram/mnt/verify-ssd | awk 'END {print int($2 / 1024)}' && "
        "umount /ram/mnt/verify-ssd"
    )
    assert rc == 0, f"Expanded /dev/sdb3 + --keep-data + export-ram content check failed (rc={rc}): {verify_p3}"
    expanded_mib = int(verify_p3.strip().splitlines()[-1])
    assert expanded_mib > 300, f"Expected /dev/sdb3 ext4 to expand > 300 MiB, got {expanded_mib} MiB"
    print(f"[qemu-verify] PASS [7/9]: flash-to-ssd + export-ram + --keep-data upgrade verified (/dev/sdb3 expanded to {expanded_mib} MiB)!", flush=True)

    # Flush writes to test_ssd and shut down USB VM cleanly before booting the flashed SSD standalone
    vm.poweroff()

# =========================================================================
# STAGE 2: Boot ONLY the flashed SSD image (NO USB attached!) and verify
#          SSD PARTUUIDs (...602/...603), dynamic /etc/fstab, /data CLIs & live chat,
#          then stage persistent /data files + ephemeral /ram file for Stage 3 reboot check
# =========================================================================
print("[qemu-verify] [8/9] Booting flashed SSD standalone (no USB) and verifying SSD PARTUUID / fstab / /data CLIs / live chat...", flush=True)
with QemuSession(
    drives=[f"file={test_ssd},format=raw,if=ide,index=0"],
    vars_path=ovmf_vars_ssd,
) as ssd_vm:
    run_cmd = ssd_vm.run_cmd

    ssd_vm.read_until("themis:", boot_timeout_s, "SSD shell prompt")
    ssd_vm.read_until("# ", 15, "SSD shell prompt terminator")
    time.sleep(1.0)

    # Must boot with the SSD kernel cmdline (...602)
    rc, ssd_cmdline = run_cmd("cat /proc/cmdline")
    assert rc == 0 and "root=PARTUUID=11111111-2222-3333-4444-555555555602" in ssd_cmdline, (
        f"SSD boot missing root=PARTUUID=...602 in cmdline: {ssd_cmdline}"
    )

    # Verify / and /data mounts are both ro,noatime and backed by SSD Part 3 (...603)
    rc, ssd_mounts_out = run_cmd("cat /proc/mounts")
    assert rc == 0, f"SSD cat /proc/mounts failed (rc={rc})"
    ssd_mounts = parse_mounts(ssd_mounts_out)
    assert "/" in ssd_mounts and "ro" in ssd_mounts["/"][1] and "noatime" in ssd_mounts["/"][1], (
        f"SSD root '/' not ro,noatime: {ssd_mounts.get('/')}"
    )
    assert "/data" in ssd_mounts and "ro" in ssd_mounts["/data"][1] and "noatime" in ssd_mounts["/data"][1], (
        f"SSD /data not ro,noatime: {ssd_mounts.get('/data')}"
    )

    rc, ssd_data_info = run_cmd(
        "DATA_DEV=$(awk '$2 == \"/data\" { dev = $1 } END { print dev }' /proc/mounts) && "
        "blkid -s PARTUUID -o value \"$DATA_DEV\" && "
        "grep -q 'colchix-export-ok' /data/themis-out-*/verify.txt && "
        "df -Pk /data | awk 'END {print int($2 / 1024)}'"
    )
    assert rc == 0, f"SSD /data PARTUUID / content check failed (rc={rc}): {ssd_data_info}"
    ssd_lines = ssd_data_info.strip().splitlines()
    assert "11111111-2222-3333-4444-555555555603" in ssd_lines[0].lower(), (
        f"SSD /data PARTUUID not ...603: {ssd_data_info}"
    )
    ssd_data_mib = int(ssd_lines[-1])
    assert ssd_data_mib > 300, f"SSD /data size expected > 300 MiB, got {ssd_data_mib} MiB"

    # Dynamic /etc/fstab must NOT contain hardcoded USB PARTUUIDs (...502 / ...503)
    rc, fstab_out = run_cmd("cat /etc/fstab")
    assert rc == 0, f"SSD cat /etc/fstab failed (rc={rc}): {fstab_out}"
    assert "555555555502" not in fstab_out and "555555555503" not in fstab_out, (
        f"Stale USB PARTUUID found in SSD /etc/fstab:\n{fstab_out}"
    )

    # colchix banner must show /data mounted and the built-in starter model active
    rc, ssd_banner = run_cmd("colchix")
    assert rc == 0 and "unmounted" not in ssd_banner and "smollm2-135m-instruct-q4_0.gguf" in ssd_banner, (
        f"SSD colchix banner unexpected: {ssd_banner}"
    )

    # Verify rw-data, ro-data, use-model, and fetch-model (skip-existing) on SSD
    rc, ssd_model_flow = run_cmd(
        "rw-data && grep ' /data ' /proc/mounts | grep -q 'rw,' && "
        "python3 -c 'open(\"/data/models/flint-40b-a2.5b-abliterated-iq2_s.gguf\",\"wb\").write(b\"GGUF\\x03\\x00\\x00\\x00\")' && "
        "ro-data && grep ' /data ' /proc/mounts | grep -q 'ro,' && "
        "use-model flint40b && "
        "use-model | grep -q 'Active: flint-40b-a2.5b-abliterated-iq2_s.gguf' && "
        "fetch-model --preset flint40b && "
        "grep ' /data ' /proc/mounts | grep -q 'ro,'"
    )
    assert rc == 0, f"SSD rw-data / ro-data / use-model / fetch-model preset flow failed (rc={rc}): {ssd_model_flow}"

    # Verify live HTTP fetch-model download + GGUF magic check + remount rw->ro on SSD
    mock_fetch_py = (
        "import http.server, socketserver, subprocess, sys, threading\n"
        "class H(http.server.BaseHTTPRequestHandler):\n"
        "    def do_GET(self):\n"
        "        d = b'GGUF\\x03\\x00\\x00\\x00' + b'\\x00' * 16\n"
        "        self.send_response(200)\n"
        "        self.send_header('Content-Length', str(len(d)))\n"
        "        self.end_headers()\n"
        "        self.wfile.write(d)\n"
        "    def log_message(self, *a): pass\n"
        "s = socketserver.TCPServer(('127.0.0.1', 0), H)\n"
        "threading.Thread(target=s.serve_forever, daemon=True).start()\n"
        "rc = subprocess.call(['fetch-model', f'http://127.0.0.1:{s.server_address[1]}/mock-ssd.gguf'])\n"
        "s.shutdown()\n"
        "s.server_close()\n"
        "sys.exit(rc)\n"
    )
    mock_fetch_b64 = base64.b64encode(mock_fetch_py.encode("utf-8")).decode("ascii")
    rc, ssd_dl_out = run_cmd(
        f"python3 -c \"import base64; exec(base64.b64decode('{mock_fetch_b64}').decode())\""
    )
    assert rc == 0, f"SSD live HTTP fetch-model test failed (rc={rc}): {ssd_dl_out}"

    rc, ssd_clean_out = run_cmd(
        "test -f /data/models/mock-ssd.gguf && "
        "use-model | grep -q 'Active: mock-ssd.gguf' && "
        "grep ' /data ' /proc/mounts | grep -q 'ro,' && "
        "use-model smollm2-135m && "
        "rw-data && rm -f /data/models/flint-40b-a2.5b-abliterated-iq2_s.gguf /data/models/mock-ssd.gguf && ro-data && "
        "use-model | grep -q 'Active: smollm2-135m-instruct-q4_0.gguf' && "
        "grep ' /data ' /proc/mounts | grep -q 'ro,'"
    )
    assert rc == 0, f"SSD mock model verification / cleanup failed (rc={rc}): {ssd_clean_out}"

    # Verify live 'chat' inference directly from read-only SSD /data/models/active.gguf
    rc, ssd_chat_out = run_cmd("chat --ctx 2048 --max-tokens 8 'Say hi.'", timeout=180)
    assert rc == 0 and len(ssd_chat_out.strip()) > 0, f"SSD live 'chat' inference failed (rc={rc}): {ssd_chat_out}"

    # Verify raw single-arg mount remount & cold mount via /etc/fstab, plus unmounted safety guards
    rc, fstab_mount_out = run_cmd(
        "cd / && "
        "mount -o remount,rw,noatime /data && grep ' /data ' /proc/mounts | grep -q 'rw,' && "
        "mount -o remount,ro,noatime /data && grep ' /data ' /proc/mounts | grep -q 'ro,' && "
        "umount /data && "
        "! rw-data && ! ro-data && ! use-model && "
        "mount /data && grep ' /data ' /proc/mounts | grep -q 'ro,' && grep ' /data ' /proc/mounts | grep -q 'noatime'"
    )
    assert rc == 0, f"SSD /etc/fstab mount/remount & unmounted guard check failed (rc={rc}): {fstab_mount_out}"

    # Verify flash-to-ssd refuses on SSD boot and does NOT suggest the old-install sfdisk fix
    rc, ssd_flash_guard = run_cmd("flash-to-ssd --force-hardware /dev/sda 2>&1")
    assert rc != 0 and "Refusing to overwrite self" in ssd_flash_guard and "sfdisk --force" not in ssd_flash_guard, (
        f"SSD flash-to-ssd self-protection output unexpected (rc={rc}): {ssd_flash_guard}"
    )

    # Stage persistent files across /data (models, bin, scripts, boot.sh hook, ssh) + ephemeral /ram file to verify across a cold reboot
    rc, stage_persist1 = run_cmd(
        "rw-data && "
        "python3 -c 'open(\"/data/models/persist-test.gguf\",\"wb\").write(b\"GGUF\\x03\\x00\\x00\\x00PERSIST\")' && "
        "printf '#!/bin/sh\\necho PERSIST_BIN_OK\\n' > /data/bin/persist-check && chmod 0755 /data/bin/persist-check && "
        "echo 'PERSIST_SCRIPT_OK' > /data/scripts/persist.txt && "
        "printf '#!/bin/sh\\necho BOOT_HOOK_OK > /ram/run/boot-hook.ok\\n' > /data/scripts/boot.sh && chmod 0700 /data/scripts/boot.sh"
    )
    assert rc == 0, f"Staging persistent /data files failed (rc={rc}): {stage_persist1}"

    rc, stage_persist2 = run_cmd(
        "mkdir -p /data/ssh && chmod 0700 /data/ssh && "
        "rm -f /data/scripts/test_id_ed25519 /data/scripts/test_id_ed25519.pub && "
        "ssh-keygen -t ed25519 -f /data/scripts/test_id_ed25519 -N '' -q && "
        "cp /data/scripts/test_id_ed25519.pub /data/ssh/authorized_keys && chmod 0600 /data/ssh/authorized_keys && "
        "ro-data && echo 'SHOULD_VANISH_ON_REBOOT' > /ram/out/ephemeral-before-reboot.txt"
    )
    assert rc == 0, f"Staging persistent SSH keys failed (rc={rc}): {stage_persist2}"

    print(f"[qemu-verify] PASS [8/9]: Standalone SSD boot (...602/...603), dynamic /etc/fstab, /data CLIs & live SSD chat verified ({ssd_data_mib} MiB)!", flush=True)
    ssd_vm.poweroff()

# =========================================================================
# STAGE 3: Cold-reboot the standalone SSD (NO USB) and verify:
#          - All /data files (models, bin, scripts, ssh, --keep-data export) persist cleanly
#          - /data boots back ro,noatime (rejecting writes until rw-data)
#          - /ram ephemeral data vanished (amnesia verified)
#          - ssh-toggle authenticates with persisted /data/ssh/authorized_keys
#          - live 'chat' still works after reboot
# =========================================================================
print("[qemu-verify] [9/9] Cold-rebooting standalone SSD to verify /data persistence, /ram amnesia, SSH key auth & post-reboot chat...", flush=True)
with QemuSession(
    drives=[f"file={test_ssd},format=raw,if=ide,index=0"],
    vars_path=ovmf_vars_ssd,
) as reboot_vm:
    run_cmd = reboot_vm.run_cmd

    reboot_vm.read_until("themis:", boot_timeout_s, "SSD reboot shell prompt")
    reboot_vm.read_until("# ", 15, "SSD reboot shell prompt terminator")
    time.sleep(1.0)

    # Confirm / and /data are back to ro,noatime and /data rejects writes without rw-data
    rc, rb_ro = run_cmd(
        "grep ' /data ' /proc/mounts | grep -q 'ro,' && "
        "grep ' /data ' /proc/mounts | grep -q 'noatime' && "
        "! touch /data/should-fail-ro 2>/dev/null"
    )
    assert rc == 0, f"Post-reboot /data read-only check failed (rc={rc}): {rb_ro}"

    # Confirm all /data files survived reboot + /data/bin executable works on $PATH + /data/scripts/boot.sh ran + gpm active + /ram amnesia held
    rc, rb_persist = run_cmd(
        "for _ in 1 2 3 4 5; do [ -f /ram/run/boot-hook.ok ] && break; sleep 0.5; done; "
        "grep -qx 'BOOT_HOOK_OK' /ram/run/boot-hook.ok && "
        "test -c /dev/input/mice && test -S /dev/gpmctl && pidof gpm >/dev/null && "
        "test -s /data/models/smollm2-135m-instruct-q4_0.gguf && "
        "test -s /data/models/persist-test.gguf && "
        "use-model | grep -q 'Active: smollm2-135m-instruct-q4_0.gguf' && "
        "persist-check | grep -qx 'PERSIST_BIN_OK' && "
        "grep -qx 'PERSIST_SCRIPT_OK' /data/scripts/persist.txt && "
        "grep -q 'colchix-export-ok' /data/themis-out-*/verify.txt && "
        "test ! -e /ram/out/ephemeral-before-reboot.txt"
    )
    assert rc == 0, f"Post-reboot persistence / boot.sh / amnesia check failed (rc={rc}): {rb_persist}"

    # Confirm ssh-toggle authenticates over loopback using persisted /data/ssh/authorized_keys
    rc, rb_ssh = run_cmd(
        "ssh-toggle on && sleep 1 && "
        "ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o BatchMode=yes -o ConnectTimeout=10 "
        "-i /data/scripts/test_id_ed25519 root@127.0.0.1 'echo SSH_AUTH_OK' && "
        "ssh-toggle off"
    )
    assert rc == 0 and "SSH_AUTH_OK" in rb_ssh, f"Post-reboot SSH key auth test failed (rc={rc}): {rb_ssh}"

    # Confirm live 'chat' still works cleanly after reboot
    rc, rb_chat = run_cmd("chat --ctx 2048 --max-tokens 8 'Say ok.'", timeout=180)
    assert rc == 0 and len(rb_chat.strip()) > 0, f"Post-reboot live 'chat' failed (rc={rc}): {rb_chat}"

    print("[qemu-verify] PASS [9/9]: Cold-reboot persistence (/data models, bin, scripts, ssh, --keep-data), /ram amnesia, SSH auth & post-reboot chat verified!", flush=True)
    reboot_vm.poweroff()

print("\n================================================================", flush=True)
print("  ALL 9 QEMU SKYLAKE-CLIENT VERIFICATION CHECKS PASSED!", flush=True)
print("================================================================", flush=True)
PYEOF
