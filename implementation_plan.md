# SKYLAKE-LLM-840G3 — Implementation Plan

## Objective
Build a bare-minimum, monolithic Linux 6.12 LTS + local `llama.cpp` LLM inference appliance image (`dist/skylake-llm-840g3.img.xz`) specifically optimized for the **HP EliteBook 840 G3** (Intel Core i5-6200U Skylake 2C/4T, 16 GB DDR4, 250 GB SSD, UEFI BIOS `N75 Ver. 01.55`, Secure Boot OFF), compiled and verified autonomously in GitHub Actions and published to a rolling `latest` GitHub Release.

## Architecture Overview

### 1. Monolithic Skylake Kernel (`kernel/build_kernel.sh`)
- **Base:** Linux 6.12 LTS from `kernel.org`, initialized with `make x86_64_defconfig` (never `tinyconfig` or `localmodconfig`).
- **Compiler Tuning:** `KCFLAGS="-O2 -march=skylake -mtune=skylake -mno-avx512f -pipe"` (kernel code respects x86 soft-float/no-SIMD rules while scheduling for Skylake and excluding AVX-512).
- **Monolithic EFI Stub:** `CONFIG_MODULES=n`, `CONFIG_EFI=y`, `CONFIG_EFI_STUB=y`, `CONFIG_EFIVAR_FS=y`, `CONFIG_NR_CPUS=4`, `CONFIG_DEVTMPFS=y`, `CONFIG_DEVTMPFS_MOUNT=y`.
- **Built-in Command Line (`CONFIG_CMDLINE_BOOL=y`):**
  ```
  root=PARTUUID=11111111-2222-3333-4444-555555555502 ro rootwait console=tty1 console=ttyS0,115200 quiet loglevel=3 mitigations=off pti=off spectre_v2=off gather_data_sampling=off mds=off l1tf=off nospectre_v1 transparent_hugepage=always intel_pstate=active i915.enable_dc=2
  ```
  *(Note: `i915.enable_psr=1` is intentionally omitted to prevent Skylake eDP console freezes.)*
- **Stripped Overhead:** Mitigations (`CPU_MITIGATIONS`, `SPECULATION_MITIGATIONS`, `PAGE_TABLE_ISOLATION`, `RETPOLINE` and `MITIGATION_*` equivalents), `SWAP`, `ZSWAP`, `KSM`, `MEMCG`, `CGROUPS`, `SLUB_DEBUG`, `DEBUG_INFO`, `DEBUG_KERNEL`, `FTRACE`, `AUDIT`, `SECURITY`, `SOUND`, `BLUETOOTH`, `DRM_NOUVEAU`, `DRM_AMDGPU`, `MEDIA_SUPPORT`, `VIRTUALIZATION`, `KVM` disabled.
- **Compute & Power Features:** `PREEMPT_NONE`, `HZ_100`, `NO_HZ_IDLE`, `TRANSPARENT_HUGEPAGE`, `TRANSPARENT_HUGEPAGE_ALWAYS`, `HUGETLBFS`, `X86_INTEL_PSTATE`, `X86_MSR`, `X86_PKG_TEMP_THERMAL`, `ACPI_BATTERY`, `ACPI_AC`, `POWERCAP`, `INTEL_RAPL`.
- **Target Hardware Drivers (`=y`):**
  - Display & iGPU: `DRM`, `DRM_I915`, `DRM_FBDEV_EMULATION`, `FRAMEBUFFER_CONSOLE`, `BACKLIGHT_CLASS_DEVICE`.
  - Storage & USB: `BLK_DEV_NVME`, `SATA_AHCI`, `BLK_DEV_SD`, `EXT4_FS`, `VFAT_FS`, `TMPFS`, `USB_XHCI_HCD`, `USB_XHCI_PCI`, `USB_STORAGE`, `UAS`, `USB_HID`.
  - Input: `SERIO_I8042`, `KEYBOARD_ATKBD`, `MOUSE_PS2_SYNAPTICS`, `MOUSE_PS2_SYNAPTICS_SMBUS`, `I2C_I801`, `RMI4_CORE`, `RMI4_SMB`.
  - Network & Crypto (for `e1000e` + `iwlwifi` + `iwd`): `E1000E`, `CFG80211`, `MAC80211`, `IWLWIFI`, `IWLMVM`, `CRYPTO_AES_NI_INTEL`, `CRYPTO_CCM`, `CRYPTO_GCM`, `CRYPTO_USER_API_HASH`, `CRYPTO_USER_API_SKCIPHER`, `KEYS`, `KEY_DH_OPERATIONS`.
- **Built-in Firmware (`EXTRA_FIRMWARE`):** Dynamically located, dereferenced, and decompressed (`.zst`/`.xz`/`.gz` -> raw) from `/lib/firmware` into a staging `EXTRA_FIRMWARE_DIR`:
  - `i915/skl_dmc_ver1_27.bin`
  - Matching `iwlwifi-8000C-*.ucode` and `iwlwifi-7265D-*.ucode` (CTO Wi-Fi fallback)
  - `regulatory.db` and `regulatory.db.p7s` (if present)

### 2. Skylake-Tuned `llama.cpp` (`inference/build_llama.sh`)
- Built inside an `alpine:3.23` container matching the exact musl userland ABI of the rootfs.
- Strict cross-compile flags (no `-march=native`, no AVX-512):
  - `-O3 -march=skylake -mtune=skylake -mavx2 -mfma -mf16c -mno-avx512f -flto -fno-finite-math-only`
  - `-DGGML_NATIVE=OFF -DGGML_AVX=ON -DGGML_AVX2=ON -DGGML_FMA=ON -DGGML_F16C=ON -DGGML_BMI2=ON -DGGML_AVX512=OFF -DGGML_LTO=ON -DBUILD_SHARED_LIBS=OFF -DCMAKE_BUILD_TYPE=Release`
- Post-build disassembly check via `objdump -d` confirms zero `zmm` (AVX-512) instructions in `llama-server` and `llama-cli`.

### 3. Ultra-Lean Alpine/musl Rootfs & Ephemeral RAM Init (`rootfs/build_rootfs.sh`)
- Populated via `apk --root` inside `alpine:3.23` with zero `mount`/`losetup`: BusyBox, musl, `libstdc++`, `libgcc`, `libgomp`, `python3`, `curl`, `jq`, `openssl`, `ca-certificates`, `openssh`, `iwd`, `dbus`, `dhcpcd`, `util-linux`, `sfdisk`, `e2fsprogs`, `e2fsprogs-extra`.
- Read-only `/` with writable paths (`/tmp`, `/var`, `/run`, `/root`, `/etc/resolv.conf`, `/etc/machine-id`) symlinked into a 384 MB `tmpfs` mounted at `/ram`.
- Custom BusyBox `/sbin/init`:
  - Mounts `/proc`, `/sys`, `/dev`, `/ram` (384 MB `tmpfs`), and `/data` (`ro,noatime` by PARTUUID).
  - Applies Skylake tuning via `/usr/local/sbin/skylake-tune.sh`: `performance` scaling governor, `performance` HWP EPP, THP `always`, `vm.overcommit_memory=1`, and best-effort Intel RAPL PL1=22W / PL2=25W.
  - Starts `dhcpcd` in background on `eth0` if present.
  - Spawns interactive shells on both `tty1` (EliteBook screen) and `ttyS0` (serial/QEMU).
- Helper CLIs: `wifi-connect`, `rw-data`, `ro-data`, `fetch-model`, `start-llm`, `export-ram`, `flash-to-ssd`, and `ssh-toggle`.

### 4. Pure-Userspace 3-Partition GPT Image (`image/build_image.sh`)
- Zero `losetup` or `mount`.
- Fixed PARTUUID GPT layout (1282 MiB raw image):
  1. **Part 1 (`ESP`, 128 MiB, FAT32):** `\EFI\BOOT\BOOTX64.EFI` via `mkfs.vfat` + `mmd`/`mcopy`.
  2. **Part 2 (`ROOT_RO`, 1024 MiB, ext4 `-O ^has_journal`, PARTUUID `11111111-2222-3333-4444-555555555502`):** assembled with `mkfs.ext4 -d`.
  3. **Part 3 (`USER_DATA`, 128 MiB stub, ext4, PARTUUID `11111111-2222-3333-4444-555555555503`):** pre-seeded with `/models`, `/bin`, `/scripts` via `mkfs.ext4 -d`; auto-expanded to ~248 GB by `flash-to-ssd`.
- Spliced via `sfdisk` + `dd conv=notrunc`.

### 5. Automated Headless QEMU Verification (`scripts/verify_qemu.sh`)
- Boots `dist/skylake-llm-840g3.img` under OVMF + `qemu-system-x86_64 -machine q35 -cpu Skylake-Client -m 4096 -nographic -snapshot`.
- Verifies:
  1. Clean OVMF -> `/sbin/init` boot with zero kernel panic and expected cmdline.
  2. Idle RAM usage `< 95 MB`.
  3. `/ram` is `tmpfs`, `/` is `ro`, `/data` is `ro`, `/data/bin` is in `$PATH`.
  4. `llama-server --version`, `llama-cli --version`, and `python3 --version` exit `0` with no `SIGILL`.
  5. `fetch-model --help` and `start-llm --help` exit `0`.

### 6. GitHub Actions Cloud Build & Release (`.github/workflows/build-appliance.yml`)
- `actions/checkout@v7`, `actions/cache@v6`, `permissions: contents: write`, `timeout-minutes: 90`, `concurrency` with `cancel-in-progress: true`.
- Reclaims runner SSD space upfront and prunes intermediate build trees between phases.
- Compresses final image with `xz -T0 -6` (`dist/skylake-llm-840g3.img.xz`), computes `SHA256SUMS.txt`, and publishes/updates the rolling `latest` GitHub Release.
