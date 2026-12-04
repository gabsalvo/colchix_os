# Colchix OS (`colchix_os` / host: `themis`)

Bare-minimum monolithic **Linux 6.12 LTS** + Skylake-tuned **`llama.cpp`** local-first LLM appliance engineered specifically for the **HP EliteBook 840 G3** (Intel Core i5-6200U Skylake 2C/4T, 16 GB DDR4, 250 GB SSD, UEFI BIOS `N75 Ver. 01.55`, Secure Boot OFF).

- **Latest Release Image (`colchix_os.img.xz` + `SHA256SUMS.txt`):**  
  https://github.com/gabsalvo/colchix_os/releases/tag/latest
- **Footprint:** **~31 MB idle OS RAM** with live Gigabit Ethernet + DHCP active (~23 MB offline; verified in headless OVMF + QEMU `-cpu Skylake-Client -m 4096`), leaving ~15.6+ GiB DDR4 free for models & KV cache.
- **Boot Experience:** Direct UEFI `EFI_STUB` boot (no GRUB, no initramfs) → 60 FPS `/dev/fb0` **Colchix** boot splash (~3.80 s, `KD_GRAPHICS`, press any key to skip, 0 MB RAM left behind) → solid-emerald Colchix ASCII console on `themis:/#` with **Italian (`it`)** default console keymap (re-display anytime with `colchix`).
- **Chat Locally or Over Wi-Fi/LAN:** Ships with a built-in starter model (`SmolLM2-135M-Instruct-Q4_0`, 88 MiB) so `chat` and `start-llm` work immediately offline; pull larger 16 GB models anytime with `fetch-model` or serve the built-in browser Chat UI at `http://<themis-ip>:8080` + OpenAI/Anthropic APIs.
- **Built-in Developer Suite & Console Mouse:** Pre-installed `git`, `micro` (default editor: `Ctrl+S` save, `Ctrl+Q` quit), `nano`, `gpm` (touchpad & USB mouse drag-to-copy / click-to-paste on `tty1`), `gcc`/`g++`/`make`/`cmake`/`samu` (`build-base` + `linux-headers`), `python3` + `pip` + `python3-dev` + `cython` (Python-to-native compiler), `tmux`, `htop`, `sqlite3`, `rsync`, `curl`, `jq`, and `openssl`.
- **Zero-Write Runtime:** Immutable read-only `/` (`ROOT_RO`), read-only `/data` (`USER_DATA`, expanded to ~248 GB on SSD), and a 384 MiB ephemeral `tmpfs` at `/ram`.

---

## Documentation

| # | Guide | Covers |
| --- | --- | --- |
| 01 | **[Installation & SSD Setup](docs/01-installation.md)** | Downloading & verifying `SHA256SUMS.txt` in PowerShell, Rufus USB flashing, exact EliteBook 840 G3 (`F10`) BIOS checklist, `flash-to-ssd` (~248 GB `/data` expansion) |
| 02 | **[Daily Boot, Networking & Local/LAN API](docs/02-startup-and-networking.md)** | Automatic boot pipeline, Ethernet (`eth0`) & Wi-Fi (`wifi-connect`), `start-llm` localhost/LAN + `--api-key`, OpenAI (`/v1/chat/completions`) & Anthropic (`/v1/messages`) examples, `ssh-toggle` |
| 03 | **[Downloading, Storing & Switching Models](docs/03-switching-models.md)** | Built-in 16 GB Skylake presets (`fetch-model --preset ...`), resumable Hugging Face downloads, `use-model` / `--model` switching, 16 GB RAM + KV context sizing table |
| 04 | **[Installing Packages, Tools, Python & Local Agents](docs/04-installing-tools-and-agents.md)** | `rw-data` / `ro-data`, static Go/Rust binaries in `/data/bin`, Alpine `musl` vs `glibc` (`file`/`ldd`/`gcompat`), persistent `/data/venv` (`pip`), baking Alpine system packages via CI or `.apk` extraction, YAML allowlist local agent & MCP pattern |
| 05 | **[Amnesia Sessions & Exporting Files](docs/05-amnesia-sessions-and-export.md)** | What vanishes on power-off (`/ram`, `/tmp`, `/var`, `/root`, Wi-Fi state) vs. what persists on `/data`, saving to `/ram/out/`, exporting to USB via `export-ram` |
| 06 | **[Verification, Benchmarks & Recovery](docs/06-benchmarks-customization-and-recovery.md)** | Confirming `mitigations=off`, THP, HWP, RAPL & idle RAM on hardware, `llama-cli` & server benchmarks, GitHub Actions customization, Wi-Fi/OOM/`e2fsck` recovery |

---

## 60-Second Quick Start

```sh
# 1. Boot from Rufus-flashed USB (F9 -> UEFI USB), then install or upgrade on internal SSD:
lsblk -o NAME,SIZE,MODEL,TRAN
flash-to-ssd /dev/sda               # fresh install (or --keep-data /dev/sda to upgrade OS & keep /data/models!)
poweroff -f                         # unplug USB, then power back on

# 2. Connect network (Ethernet eth0 is automatic via dhcpcd):
wifi-connect "YourSSID" "YourPassword"

# 3. Pull a curated 16 GB Skylake GGUF preset (or --preset all for all 4 core models):
fetch-model --list-presets
fetch-model --preset flint40b

# 4. Talk to the model locally in the terminal, or serve LAN Web UI + API:
chat
start-llm --lan -- --api-key "replace-with-secret"
```

---

## Repository Layout

- [`.github/workflows/build-appliance.yml`](.github/workflows/build-appliance.yml) — Cloud CI pipeline (kernel, `llama.cpp`, splash, Alpine rootfs, GPT image, headless QEMU `-cpu Skylake-Client` verification, `xz -T0 -6` compression, rolling `latest` Release).
- [`kernel/build_kernel.sh`](kernel/build_kernel.sh) — Monolithic Linux 6.12 LTS Skylake kernel + dynamic firmware decompression & bundling (`i915` DMC, `iwlwifi` 8000C/7265D, `regulatory.db`).
- [`inference/build_llama.sh`](inference/build_llama.sh) — Alpine/musl Skylake AVX2 + FMA3 + F16C + BMI2 `llama-server` & `llama-cli` builder (disassembly-verified 0 AVX-512 instructions).
- [`splash/colchix_splash.c`](splash/colchix_splash.c) & [`splash/build_splash.sh`](splash/build_splash.sh) — 60 FPS `/dev/fb0` **Colchix** boot splash (~3.80 s, `KD_GRAPHICS`, off-screen back-buffer, `pwrite()` + `FBIOPAN_DISPLAY` FBC flush, dynamic resolution/stride).
- [`rootfs/build_rootfs.sh`](rootfs/build_rootfs.sh) & `rootfs/overlay/` — Alpine 3.23 musl rootfs, custom BusyBox `/sbin/init`, Skylake CPU/HWP/RAPL tuning, Italian default keymap, and helper CLIs (`colchix`, `chat`, `fetch-model`, `use-model`, `start-llm`, `wifi-connect`, `rw-data`, `ro-data`, `export-ram`, `flash-to-ssd`, `ssh-toggle`, `set-keymap`).
- [`image/build_image.sh`](image/build_image.sh) — Pure-userspace 3-partition GPT image builder (`mkfs.vfat`, `mcopy`, `mkfs.ext4 -d`, `sfdisk`, `dd conv=notrunc`; zero `losetup`/`mount`).
- [`scripts/verify_qemu.sh`](scripts/verify_qemu.sh) — Automated OVMF + `qemu-system-x86_64 -cpu Skylake-Client -m 4096` verification suite.
