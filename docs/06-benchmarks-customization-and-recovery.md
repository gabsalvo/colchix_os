# 06 — Verification, Speed Benchmarks & Recovery

## 1. Verify Live Hardware Tuning on `themis`

Run these read-only checks on your booted HP EliteBook 840 G3 to confirm every Skylake optimization is active:

```sh
# 1. Confirm host identity, kernel version, and built-in cmdline (mitigations=off, i915.enable_dc=2, no psr)
hostname
uname -r
cat /proc/cmdline

# 2. Confirm CPU mitigations are compiled out
grep -H . /sys/devices/system/cpu/vulnerabilities/* 2>/dev/null || echo "Mitigations compiled out (CONFIG_CPU_MITIGATIONS=n)"

# 3. Confirm 2 MB Transparent Huge Pages (always) & vm.overcommit_memory=1
cat /sys/kernel/mm/transparent_hugepage/enabled
cat /proc/sys/vm/overcommit_memory

# 4. Confirm Skylake CPU governor & HWP Energy Performance Preference (performance)
grep -H . /sys/devices/system/cpu/cpu*/cpufreq/scaling_governor
grep -H . /sys/devices/system/cpu/cpufreq/policy*/energy_performance_preference 2>/dev/null || true

# 5. Confirm Intel RAPL power limits (PL1 target 22W / PL2 target 25W) & boot log
cat /ram/var/log/boot.log
grep -H . /sys/class/powercap/intel-rapl:0/constraint_*_power_limit_uw 2>/dev/null || true

# 6. Confirm idle OS RAM usage (~24–40 MB) and read-only mounts
awk '/^(MemTotal|MemFree|Buffers|Cached|SReclaimable):/ {m[$1]=$2}
     END {
       used=(m["MemTotal:"]-m["MemFree:"]-m["Buffers:"]-m["Cached:"]-m["SReclaimable:"])/1024;
       printf "Total: %.1f MiB | Free: %.1f MiB | OS Used: %.1f MiB\n", m["MemTotal:"]/1024, m["MemFree:"]/1024, used
     }' /proc/meminfo
grep -E ' (/|/data|/ram) ' /proc/mounts
```

---

## 2. Speed Benchmarks (Prompt Prefill & Token Decode)

The stock image ships `/usr/local/bin/llama-server` and `/usr/local/bin/llama-cli` (`llama-bench` is not compiled by default to keep the rootfs minimal).

### Quick CLI Benchmark (`llama-cli`)
Measures cold/warm prompt evaluation (`prompt eval time` in tok/s) and token generation (`eval time` in tok/s) using the exact Skylake thread topology (`-t 2 -tb 4`):

```sh
taskset -c 0-3 /usr/local/bin/llama-cli \
  --model /data/models/active.gguf \
  --threads 2 --threads-batch 4 \
  --ctx-size 4096 \
  --cache-type-k q8_0 --cache-type-v q4_0 \
  --flash-attn on \
  --mmap \
  --no-warmup \
  -n 128 \
  --prompt "Explain the Skylake AVX2 FMA3 pipeline and DDR4 memory bandwidth tradeoffs in detail." \
  --no-display-prompt
```

### Live Server Timing Benchmark (`llama-server` + `curl` + `jq`)
When `start-llm` is running, every completion response includes exact `timings` telemetry:

```sh
curl -s http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "local",
    "max_tokens": 128,
    "messages": [{"role": "user", "content": "Write 10 concise bullet points about Linux kernel tuning."}]
  }' | jq '{
    prompt_tokens: .timings.prompt_n,
    prompt_tok_per_s: (.timings.prompt_per_second | round),
    gen_tokens: .timings.predicted_n,
    gen_tok_per_s: ((.timings.predicted_per_second * 10 | round) / 10)
  }'
```

*(Want `llama-bench` included in a custom build? Append `llama-bench` to `cmake --build /tmp/build --target llama-server llama-cli llama-bench` in [`inference/build_llama.sh`](../inference/build_llama.sh) and copy it into `/usr/local/bin/` inside [`rootfs/build_rootfs.sh`](../rootfs/build_rootfs.sh).)*

---

## 3. Customizing & Rebuilding via GitHub Actions

Never compile locally on Windows—edit files in the repo, commit, push to `main`, and GitHub Actions compiles, verifies in headless QEMU (`-cpu Skylake-Client`), and updates the rolling `latest` release automatically:

| Component to Customize | File(s) | Typical Cached CI Time |
| --- | --- | --- |
| **Boot splash (`COLCHIX AI` 60 FPS `/dev/fb0`)** | [`splash/colchix_splash.c`](../splash/colchix_splash.c), [`splash/build_splash.sh`](../splash/build_splash.sh) | ~2.5 min |
| **Init, tuning, keymap, CLI tools, Alpine packages** | [`rootfs/build_rootfs.sh`](../rootfs/build_rootfs.sh), `rootfs/overlay/` | ~2.5 min |
| **Partition sizes or `/data` seed files** | [`image/build_image.sh`](../image/build_image.sh) | ~2.5 min |
| **`llama.cpp` flags or targets** | [`inference/build_llama.sh`](../inference/build_llama.sh) | ~7 min |
| **Linux 6.12 LTS kernel config / firmware / cmdline** | [`kernel/build_kernel.sh`](../kernel/build_kernel.sh) | ~16 min |
| **Manual rebuild / force cache refresh** | GitHub Actions → *Build SKYLAKE-LLM-840G3 Appliance* → *Run workflow* (`force_kernel_rebuild`, `force_llama_rebuild`) | — |

Docs-only commits (`docs/**`, `README.md`, `task.md`, `implementation_plan.md`) are automatically skipped by `paths-ignore` in [`.github/workflows/build-appliance.yml`](../.github/workflows/build-appliance.yml).

---

## 4. Troubleshooting & Recovery Checklist

### Wi-Fi Interface Not Appearing
```sh
dmesg | grep -iE 'iwlwifi|firmware|rfkill'
ls /sys/class/net/
```
- Verify the EliteBook's physical wireless hotkey (`F12` LED) is not turned off (`rfkill` soft/hard block).
- Confirm `iwlwifi-8000C-36.ucode` (Intel 8260) or `iwlwifi-7265D-29.ucode` (Intel 7265D CTO fallback) loaded cleanly without errors in `dmesg`.
- Check `/ram/var/log/iwd.log` if `wifi-connect` fails to associate.

### `llama-server` Killed Mid-Prompt (OOM)
Because swap is intentionally disabled (`CONFIG_SWAP=n`), exceeding 16 GB RAM triggers the kernel OOM killer:
1. Check `dmesg | grep -i -E 'oom|killed'`.
2. Lower `--ctx` (e.g., `start-llm --ctx 8192 -- --parallel 1`) or switch to a smaller model (`use-model gemma4-12b-qat-uncensored-q4_k_m.gguf`).
3. Ensure `/ram` is not holding large leftover files (`df -h /ram`).

### Display / Console Recovery After Splash
- `colchix-splash` locks `/dev/tty1` with `KD_GRAPHICS`, has an internal `alarm()` watchdog, and restores `KD_TEXT` on exit/skip/signal. You can press any key during the 1.85 s splash to skip straight to the shell, or replay it anytime with `colchix-splash`.

### Repairing `/data` or Re-Flashing the Internal SSD from USB
Because `/` (`ROOT_RO`) is immutable, OS corruption is virtually impossible. If `/data` ever needs filesystem repair (for example after power loss while `rw-data` was active):
1. Boot from your **Colchix OS USB stick** (`F9` → UEFI USB).
2. Identify the internal SSD's Partition 3 (e.g., `/dev/sda3` or `/dev/nvme0n1p3`) via `lsblk -o NAME,SIZE,PARTLABEL,PARTUUID`.
3. Run an offline filesystem check (make sure it is not mounted first):
   ```sh
   umount /dev/sda3 2>/dev/null || true
   e2fsck -fy /dev/sda3
   ```
4. To upgrade the OS partitions (`ESP` + `ROOT_RO`) cleanly from a newer release without wiping `/data/models`, copy only partitions 1 and 2 from the new USB stick or back up `/data` before re-running `flash-to-ssd`.

Back to [README](../README.md)
