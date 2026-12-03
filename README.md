# SKYLAKE-LLM-840G3

Bare-minimum monolithic **Linux 6.12 LTS** + Skylake-tuned **`llama.cpp`** local LLM appliance engineered specifically for the **HP EliteBook 840 G3** (Board ID `8079`, SKU `L3C64AV`, Intel Core i5-6200U @ 2.30 GHz Skylake 2C/4T, 16 GB DDR4 RAM, 250 GB SSD, UEFI BIOS `N75 Ver. 01.55`, Secure Boot OFF).

Built, verified under headless OVMF + QEMU `-cpu Skylake-Client`, and published automatically via GitHub Actions.

---

## Architecture Highlights

- **Single Monolithic EFI-Stub Kernel (`CONFIG_MODULES=n`, `CONFIG_EFI_STUB=y`):** Linux 6.12 LTS compiled with `-march=skylake -mtune=skylake -mno-avx512f`, zero speculation mitigations overhead, `PREEMPT_NONE`, `HZ_100`, `TRANSPARENT_HUGEPAGE_ALWAYS`, `X86_INTEL_PSTATE`, `POWERCAP` + `INTEL_RAPL`, `i915.enable_dc=2` (without `i915.enable_psr=1` to avoid Skylake eDP freezes), and built-in firmware (`i915/skl_dmc_ver1_27.bin`, `iwlwifi-8000C-*.ucode`, `iwlwifi-7265D-*.ucode`, `regulatory.db` + `.p7s`).
- **Skylake AVX2 + FMA3 + F16C + BMI2 `llama.cpp`:** Compiled against Alpine/musl with `-O3 -march=skylake -mtune=skylake -mavx2 -mfma -mf16c -mno-avx512f -flto -fno-finite-math-only` and disassembly-verified to contain zero AVX-512 (`zmm`) instructions.
- **Ephemeral Zero-Write Runtime (`< 80 MB` idle RAM):** Custom BusyBox `/sbin/init` mounts `/` and `/data` read-only (`ro,noatime`) and backs `/tmp`, `/var`, `/run`, `/root`, `/etc/resolv.conf`, and `/ram/out` with a 384 MB `tmpfs` at `/ram`.
- **3-Partition Fixed-PARTUUID GPT Layout:**
  1. **Part 1 (`ESP`, 128 MiB, FAT32):** `\EFI\BOOT\BOOTX64.EFI` (direct UEFI stub boot, no GRUB).
  2. **Part 2 (`ROOT_RO`, 1.0 GiB, ext4 `-O ^has_journal`):** Immutable Alpine/musl OS, `llama-server`, `llama-cli`, Python 3, networking, and helper CLIs.
  3. **Part 3 (`USER_DATA`, 128 MiB stub -> ~248 GB on SSD):** Mounted `ro,noatime` at `/data` (`/data/models/`, `/data/bin/` prepended to `$PATH`, `/data/scripts/`). Automatically expanded to fill the internal 250 GB SSD by `flash-to-ssd`.

---

## 1. Download & Flash to USB (Windows + Rufus)

1. Download `skylake-llm-840g3.img.xz` and `SHA256SUMS.txt` from the repository's **`latest` GitHub Release**.
2. Verify checksum in PowerShell:
   ```powershell
   Get-FileHash .\skylake-llm-840g3.img.xz -Algorithm SHA256
   Get-Content .\SHA256SUMS.txt
   ```
3. Open **[Rufus](https://rufus.ie/)** on Windows:
   - **Device:** Select your target USB flash drive (≥ 2 GB).
   - **Boot selection:** Click **SELECT** and choose `skylake-llm-840g3.img.xz` directly (Rufus decompresses `.img.xz` on the fly; alternatively extract with 7-Zip first to get `skylake-llm-840g3.img`).
   - Click **START** and confirm writing the raw GPT disk image (DD mode).

---

## 2. HP EliteBook 840 G3 UEFI BIOS Setup

1. Power on and press **`F10`** repeatedly to enter BIOS Setup (`N75 Ver. 01.55`).
2. Navigate to **Advanced → Secure Boot Configuration**:
   - Set **Configure Legacy Support and Secure Boot** to **Legacy Support Disable and Secure Boot Disable**.
3. Navigate to **Advanced → Boot Options**:
   - Ensure **USB Storage Boot** is **checked**.
   - Ensure **UEFI Boot Order** is enabled.
4. Save changes (`F10`), insert the USB flash drive, press **`F9`** (Boot Device Options) during reboot, and select your **UEFI USB** drive.

The laptop boots straight through UEFI into the `skylake-llm:~#` console in a few seconds with Skylake `performance` governor, HWP EPP, Transparent Huge Pages, and best-effort Intel RAPL PL1=22W / PL2=25W limits applied automatically.

---

## 3. Install Permanently to the Internal 250 GB SSD (`flash-to-ssd`)

Once booted from USB on your HP EliteBook 840 G3:

1. Identify the internal SSD device:
   ```sh
   lsblk -o NAME,SIZE,MODEL,TRAN
   ```
   *(Typically `/dev/sda` for M.2 SATA or `/dev/nvme0n1` for M.2 NVMe.)*
2. Clone the appliance and expand Partition 3 (`/data`) to fill the entire ~248 GB SSD:
   ```sh
   flash-to-ssd /dev/sda
   ```
   *(Replace `/dev/sda` with `/dev/nvme0n1` if using an NVMe drive.)*
3. `flash-to-ssd` verifies `/sys/class/dmi/id/product_name` matches `HP EliteBook 840 G3`, asks you to type `YES`, clones all 3 partitions, relocates the backup GPT header, and resizes `/data` with `sfdisk` + `resize2fs`.
4. Power off, **unplug the USB drive**, and turn the laptop back on:
   ```sh
   poweroff -f
   ```

---

## 4. Networking, Downloading Models (`fetch-model`) & Running Inference (`start-llm`)

### Connect to Network
- **Wired Ethernet (Intel I219-V):** Automatic via `dhcpcd` on `eth0`.
- **Wi-Fi (Intel 8260 / 7265D):**
  ```sh
  wifi-connect "YourSSID" "YourPassword"
  wifi-connect --status
  ```

### Download GGUF Models (`fetch-model` & `use-model`)
`fetch-model` temporarily remounts `/data` read-write, downloads resumably (`curl -C -`), verifies the 4-byte `GGUF` magic header (`47 47 55 46`), updates `/data/models/active.gguf`, and remounts `/data` read-only.

Built-in presets curated for **16 GB DDR4 on the i5-6200U** (install after `flash-to-ssd` expands `/data` to ~248 GB):

| Preset | Model & Repo | Params (Active) | Size | Notes |
| --- | --- | --- | --- | --- |
| `flint40b` | `orcarouter/Flint-abliterated-GGUF` (`Flint-abliterated-Mix-12G.gguf`) | 40B (2.5B active MoE) | 11.2 GiB | Best overall on i5-6200U; coding & security-research base, 262K ctx |
| `qwen36-35b` | `HauhauCS/Qwen3.6-35B-A3B-Uncensored-HauhauCS-Aggressive` (`...-IQ2_M.gguf`) | 35B (3B active MoE) | 10.9 GiB | Zero-refusal + huge context inside 16 GB *(note: `karmx/...Mixed-128K-GGUF` returns 401 on HF unless you have access + `HF_TOKEN`)* |
| `qwen38-27b` | `orcarouter/Qwen3.8-27B-Uncensored-GGUF` (`...-Q3_K_M.gguf`) | 27B (dense) | 12.6 GiB | Frontier reasoning/coding under 30B (~1.5–2 tok/s on DDR4) |
| `qwen38-27b-heretic` | `0bserverx/Qwen3.8-27B-Heretic-Abliterated-Uncensored-GGUF` (`RVN-Q3_K_M.gguf`) | 27B (dense) | 12.4 GiB | Double-refined Heretic/RVN abliterated variant |
| `gemma4-12b` | `HauhauCS/Gemma4-12B-QAT-Uncensored-HauhauCS-Balanced` (`...-Q4_K_M.gguf`) | 12B (dense QAT) | 6.9 GiB | Cleanest full-precision Q4 fallback with ~9 GB free for large logs |

```sh
# List built-in presets
fetch-model --list-presets

# Install a single preset (automatically becomes active.gguf)
fetch-model --preset flint40b
fetch-model --preset gemma4-12b

# Or install all 4 core presets sequentially onto the expanded 250 GB SSD (~42 GiB total)
fetch-model --preset all

# Switch active model anytime
use-model
use-model gemma4-12b-qat-uncensored-q4_k_m.gguf

# Or fetch any custom Hugging Face repo/file or direct URL
fetch-model Qwen/Qwen2.5-3B-Instruct-GGUF qwen2.5-3b-instruct-q4_k_m.gguf
```
For gated/private Hugging Face repositories, export `HF_TOKEN=hf_...` before calling `fetch-model`.

### Launch Skylake-Tuned Inference (`start-llm`)
```sh
# Localhost only (127.0.0.1:8080, 16384 context, /data/models/active.gguf)
start-llm

# Expose OpenAI-compatible API + web UI on LAN (0.0.0.0:8080) with custom context:
start-llm --lan --ctx 8192

# Launch a specific model file:
start-llm --lan --model /data/models/qwen7b.gguf --ctx 16384
```

Query the running OpenAI-compatible server:
```sh
curl -s http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{"model":"local","messages":[{"role":"user","content":"Hello from Skylake!"}]}' | jq -r '.choices[0].message.content'
```

---

## 5. Additional Helper CLIs

| Command | Description |
| --- | --- |
| `rw-data` / `ro-data` | Toggle `/data` between read-write and read-only to add custom models (`/data/models`), musl/static binaries (`/data/bin`, automatically in `$PATH`), or Python/shell scripts (`/data/scripts`) without reflashing. |
| `export-ram [dev]` | Copy ephemeral outputs from `/ram/out/*` onto an inserted USB flash drive, sync, and unmount cleanly. |
| `ssh-toggle on\|off\|status` | Start/stop an optional ephemeral OpenSSH server (host key generated in `/ram/etc/ssh`; place your SSH public key in `/data/ssh/authorized_keys`). |
| `colchix-splash [--duration MS]` | Replay the 60 FPS `/dev/fb0` **Colchix AI — Neural Convergence** boot splash animation anytime (press any key to skip). |

---

## Repository Structure

- [`.github/workflows/build-appliance.yml`](.github/workflows/build-appliance.yml) — Cloud CI build, QEMU verification, `xz -T0 -6` compression, and rolling `latest` Release publishing.
- [`kernel/build_kernel.sh`](kernel/build_kernel.sh) — Linux 6.12 LTS monolithic Skylake kernel + dynamic firmware bundler.
- [`inference/build_llama.sh`](inference/build_llama.sh) — Alpine/musl Skylake AVX2+FMA3+F16C+BMI2 `llama.cpp` builder + zero-AVX-512 disassembly verifier.
- [`rootfs/build_rootfs.sh`](rootfs/build_rootfs.sh) & `rootfs/overlay/` — Alpine/musl rootfs, custom BusyBox `/sbin/init`, Skylake tuning, and helper CLIs.
- [`image/build_image.sh`](image/build_image.sh) — Pure-userspace 3-partition GPT image assembly (`mkfs.vfat`, `mcopy`, `mkfs.ext4 -d`, `sfdisk`, `dd conv=notrunc`).
- [`scripts/verify_qemu.sh`](scripts/verify_qemu.sh) — Automated headless OVMF + `qemu-system-x86_64 -cpu Skylake-Client -m 4096` test suite.
