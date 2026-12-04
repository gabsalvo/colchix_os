#!/usr/bin/env bash
# SKYLAKE-LLM-840G3 — Monolithic Linux 6.12 LTS Kernel Builder
# Target: HP EliteBook 840 G3 (Intel Core i5-6200U Skylake 2C/4T, UEFI EFI_STUB)
set -euo pipefail
trap 'echo "[kernel] ERROR: build_kernel.sh failed at line $LINENO (exit code $?)" >&2' ERR

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
CACHE_DIR="${CACHE_DIR:-$REPO_ROOT/cache/sources}"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/build/kernel}"
WORK_DIR="${WORK_DIR:-$REPO_ROOT/build/work-kernel}"
KERNEL_VERSION="${KERNEL_VERSION:-auto}"
FORCE_KERNEL_REBUILD="${FORCE_KERNEL_REBUILD:-0}"

mkdir -p "$CACHE_DIR" "$OUT_DIR"

if [[ "$FORCE_KERNEL_REBUILD" != "1" && -s "$OUT_DIR/bzImage" && -s "$OUT_DIR/bzImage-ssd" ]]; then
    echo "[kernel] Cached bzImage found at $OUT_DIR/bzImage ($(du -h "$OUT_DIR/bzImage" | cut -f1)). Skipping build."
    exit 0
fi

# Resolve latest Linux 6.12 LTS release dynamically when KERNEL_VERSION=auto
if [[ "$KERNEL_VERSION" == "auto" ]]; then
    echo "[kernel] Querying kernel.org for latest Linux 6.12 LTS version..."
    KERNEL_VERSION="$(curl -fsSL https://www.kernel.org/releases.json | jq -r '[.releases[] | select(.version | startswith("6.12."))][0].version // empty')"
    if [[ -z "$KERNEL_VERSION" ]]; then
        echo "[kernel] WARNING: releases.json lookup failed; falling back to 6.12.120"
        KERNEL_VERSION="6.12.120"
    fi
fi
echo "[kernel] Target Linux kernel version: $KERNEL_VERSION"

TARBALL="$CACHE_DIR/linux-${KERNEL_VERSION}.tar.xz"
TARBALL_URL="https://cdn.kernel.org/pub/linux/kernel/v6.x/linux-${KERNEL_VERSION}.tar.xz"

if [[ ! -s "$TARBALL" ]]; then
    echo "[kernel] Downloading $TARBALL_URL ..."
    curl -fL --retry 3 --retry-delay 5 -o "${TARBALL}.tmp" "$TARBALL_URL"
    mv "${TARBALL}.tmp" "$TARBALL"
else
    echo "[kernel] Using cached source tarball: $TARBALL"
fi

# Clean work directory and extract source
rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR"
echo "[kernel] Extracting $TARBALL ..."
tar -xf "$TARBALL" -C "$WORK_DIR"
SRC_DIR="$WORK_DIR/linux-${KERNEL_VERSION}"
if [[ ! -d "$SRC_DIR" ]]; then
    echo "[kernel] ERROR: Extracted directory $SRC_DIR not found!" >&2
    exit 1
fi

# Stage & decompress built-in firmware from /lib/firmware into a clean directory
FW_STAGE_DIR="$WORK_DIR/firmware"
mkdir -p "$FW_STAGE_DIR"
declare -a EXTRA_FW_LIST=()

stage_fw_file() {
    local src="$1"
    local rel="$2"
    local real_src
    real_src="$(readlink -f "$src")"
    if [[ ! -f "$real_src" ]]; then
        echo "[kernel] ERROR: Firmware source does not resolve to a regular file: $src -> $real_src" >&2
        return 1
    fi

    # Strip compression suffix for uncompressed built-in firmware blob
    rel="${rel%.zst}"
    rel="${rel%.xz}"
    rel="${rel%.gz}"

    local dst="$FW_STAGE_DIR/$rel"
    mkdir -p "$(dirname "$dst")"

    if [[ -f "$dst" ]]; then
        return 0
    fi

    case "$real_src" in
        *.zst)
            zstd -d -c < "$real_src" > "$dst"
            ;;
        *.xz)
            xz -d -c < "$real_src" > "$dst"
            ;;
        *.gz)
            gzip -d -c < "$real_src" > "$dst"
            ;;
        *)
            cp "$real_src" "$dst"
            ;;
    esac

    EXTRA_FW_LIST+=("$rel")
    echo "[kernel] Staged firmware: $rel ($(du -h "$dst" | cut -f1)) <- $src"
}

echo "[kernel] Discovering firmware in /lib/firmware/ ..."

# 1. Intel Skylake DMC firmware (prefer skl_dmc_ver1_27.bin)
SKL_DMC="$(find /lib/firmware/i915/ -maxdepth 1 \( -type f -o -type l \) -name 'skl_dmc_ver1_27.bin*' 2>/dev/null | sort -V | head -n1 || true)"
if [[ -z "$SKL_DMC" ]]; then
    SKL_DMC="$(find /lib/firmware/i915/ -maxdepth 1 \( -type f -o -type l \) -name 'skl_dmc_*.bin*' 2>/dev/null | sort -V | tail -n1 || true)"
fi
if [[ -z "$SKL_DMC" ]]; then
    echo "[kernel] ERROR: Skylake DMC firmware (i915/skl_dmc_ver1_27.bin) not found in /lib/firmware/i915/!" >&2
    exit 1
fi
stage_fw_file "$SKL_DMC" "i915/$(basename "$SKL_DMC")"

# 2. Intel Dual Band Wireless-AC 8260 (iwlwifi-8000C-*.ucode)
# Read kernel's IWL8000_UCODE_API_MAX to stay aligned with 6.12 and avoid obsolete blobs
IWL8000_MAX="$(grep -hE '#define\s+IWL8000_UCODE_API_MAX\s+[0-9]+' "$SRC_DIR"/drivers/net/wireless/intel/iwlwifi/cfg/*.c 2>/dev/null | awk '{print $3}' | head -n1 || true)"
echo "[kernel] Kernel IWL8000_UCODE_API_MAX=${IWL8000_MAX:-unknown}"

mapfile -t IWL8000_FILES < <(find /lib/firmware/ -maxdepth 1 \( -type f -o -type l \) -name 'iwlwifi-8000C-*.ucode*' 2>/dev/null | sort -V)
echo "[kernel] Found ${#IWL8000_FILES[@]} iwlwifi-8000C firmware candidate(s)."
if [[ "${#IWL8000_FILES[@]}" -eq 0 ]]; then
    echo "[kernel] ERROR: No iwlwifi-8000C-*.ucode firmware found in /lib/firmware/!" >&2
    exit 1
fi
IWL8000_STAGED=0
if [[ -n "$IWL8000_MAX" ]]; then
    for f in "${IWL8000_FILES[@]}"; do
        base="$(basename "$f")"
        if [[ "$base" == "iwlwifi-8000C-${IWL8000_MAX}.ucode"* ]]; then
            stage_fw_file "$f" "$base"
            IWL8000_STAGED=1
        fi
    done
fi
if [[ "$IWL8000_STAGED" -eq 0 ]]; then
    # Stage the highest available API version(s) (up to 2)
    start_idx=$(( ${#IWL8000_FILES[@]} > 2 ? ${#IWL8000_FILES[@]} - 2 : 0 ))
    for (( i=start_idx; i<${#IWL8000_FILES[@]}; i++ )); do
        f="${IWL8000_FILES[$i]}"
        stage_fw_file "$f" "$(basename "$f")"
    done
fi

# 3. CTO Wi-Fi fallback: Intel Wireless 7265D (iwlwifi-7265D-*.ucode)
IWL7265_MAX="$(grep -hE '#define\s+IWL7265D_UCODE_API_MAX\s+[0-9]+' "$SRC_DIR"/drivers/net/wireless/intel/iwlwifi/cfg/*.c 2>/dev/null | awk '{print $3}' | head -n1 || true)"
echo "[kernel] Kernel IWL7265D_UCODE_API_MAX=${IWL7265_MAX:-unknown}"

mapfile -t IWL7265_FILES < <(find /lib/firmware/ -maxdepth 1 \( -type f -o -type l \) -name 'iwlwifi-7265D-*.ucode*' 2>/dev/null | sort -V)
echo "[kernel] Found ${#IWL7265_FILES[@]} iwlwifi-7265D firmware candidate(s)."
if [[ "${#IWL7265_FILES[@]}" -gt 0 ]]; then
    IWL7265_STAGED=0
    if [[ -n "$IWL7265_MAX" ]]; then
        for f in "${IWL7265_FILES[@]}"; do
            base="$(basename "$f")"
            if [[ "$base" == "iwlwifi-7265D-${IWL7265_MAX}.ucode"* ]]; then
                stage_fw_file "$f" "$base"
                IWL7265_STAGED=1
            fi
        done
    fi
    if [[ "$IWL7265_STAGED" -eq 0 ]]; then
        last_idx=$(( ${#IWL7265_FILES[@]} - 1 ))
        f="${IWL7265_FILES[$last_idx]}"
        stage_fw_file "$f" "$(basename "$f")"
    fi
else
    echo "[kernel] WARNING: No iwlwifi-7265D-*.ucode found (optional CTO fallback)."
fi

# 4. Regulatory DB (regulatory.db and regulatory.db.p7s if present)
for regname in regulatory.db regulatory.db.p7s; do
    if [[ "$regname" == "regulatory.db.p7s" ]]; then
        REG_FILE="$(find /lib/firmware/ -maxdepth 1 \( -type f -o -type l \) -name "regulatory.db.p7s*" 2>/dev/null | sort -V | head -n1 || true)"
    else
        REG_FILE="$(find /lib/firmware/ -maxdepth 1 \( -type f -o -type l \) -name "regulatory.db*" ! -name "regulatory.db.p7s*" 2>/dev/null | sort -V | head -n1 || true)"
    fi
    if [[ -n "$REG_FILE" ]]; then
        stage_fw_file "$REG_FILE" "$(basename "$REG_FILE")"
    else
        echo "[kernel] NOTE: $regname not found in /lib/firmware/"
    fi
done

EXTRA_FW_STR="${EXTRA_FW_LIST[*]}"
echo "[kernel] Final CONFIG_EXTRA_FIRMWARE=\"$EXTRA_FW_STR\""

# Configure kernel from x86_64_defconfig (NEVER tinyconfig or localmodconfig)
cd "$SRC_DIR"
make x86_64_defconfig

CFG="./scripts/config --file .config"

# --- Core & Boot ---
$CFG --enable 64BIT
$CFG --enable SMP
$CFG --set-val NR_CPUS 4
$CFG --disable MODULES
$CFG --enable EFI
$CFG --enable EFI_STUB
$CFG --enable EFIVAR_FS
$CFG --enable EFI_PARTITION
$CFG --enable DEVTMPFS
$CFG --enable DEVTMPFS_MOUNT
$CFG --enable DMI
$CFG --enable DMIID
$CFG --enable TTY
$CFG --enable VT
$CFG --enable VT_CONSOLE
$CFG --enable SERIAL_8250
$CFG --enable SERIAL_8250_CONSOLE
$CFG --disable BLK_DEV_INITRD

# --- Built-in Cmdline (i915.enable_psr=1 intentionally removed to prevent Skylake eDP freezes) ---
CMDLINE_STR="root=PARTUUID=11111111-2222-3333-4444-555555555502 ro rootwait console=tty1 console=ttyS0,115200 quiet loglevel=3 mitigations=off pti=off spectre_v2=off gather_data_sampling=off mds=off l1tf=off nospectre_v1 transparent_hugepage=always intel_pstate=active i915.enable_dc=2"
$CFG --enable CMDLINE_BOOL
$CFG --set-str CMDLINE "$CMDLINE_STR"
$CFG --disable CMDLINE_OVERRIDE

# --- Disable CPU Mitigations, Overhead, Debug & Unused Subsystems ---
# Enable EXPERT so Kconfig permits disabling default-y debug options like SLUB_DEBUG
$CFG --enable EXPERT
for opt in \
    CPU_MITIGATIONS \
    SPECULATION_MITIGATIONS \
    PAGE_TABLE_ISOLATION \
    MITIGATION_PAGE_TABLE_ISOLATION \
    RETPOLINE \
    MITIGATION_RETPOLINE \
    MITIGATION_RETHUNK \
    MITIGATION_UNRET_ENTRY \
    MITIGATION_SRSO \
    MITIGATION_SPECTRE_BHI \
    MITIGATION_RFDS \
    MITIGATION_GDS \
    MITIGATION_MDS \
    MITIGATION_TAA \
    MITIGATION_L1TF \
    MITIGATION_SSB \
    SWAP \
    ZSWAP \
    KSM \
    MEMCG \
    CGROUPS \
    SLUB_DEBUG \
    DEBUG_INFO \
    DEBUG_INFO_DWARF_TOOLCHAIN_DEFAULT \
    DEBUG_INFO_DWARF4 \
    DEBUG_INFO_DWARF5 \
    DEBUG_INFO_BTF \
    DEBUG_KERNEL \
    DEBUG_MISC \
    DEBUG_VM \
    DEBUG_MEMORY_INIT \
    SCHED_DEBUG \
    DETECT_HUNG_TASK \
    MAGIC_SYSRQ \
    KPROBES \
    PROFILING \
    FTRACE \
    FUNCTION_TRACER \
    TRACING \
    AUDIT \
    SECURITY \
    SECURITY_SELINUX \
    SECURITY_APPARMOR \
    SOUND \
    SND \
    BT \
    BLUETOOTH \
    DRM_NOUVEAU \
    DRM_AMDGPU \
    DRM_RADEON \
    MEDIA_SUPPORT \
    VIRTUALIZATION \
    KVM \
    KVM_INTEL \
    KVM_AMD
do
    $CFG --disable "$opt"
done
$CFG --enable DEBUG_INFO_NONE

# --- Skylake Compute, Scheduler, Memory & Power/Thermal ---
$CFG --disable PREEMPT_VOLUNTARY
$CFG --disable PREEMPT
$CFG --disable PREEMPT_DYNAMIC
$CFG --enable PREEMPT_NONE

$CFG --disable HZ_250
$CFG --disable HZ_300
$CFG --disable HZ_1000
$CFG --enable HZ_100

$CFG --disable HZ_PERIODIC
$CFG --disable NO_HZ_FULL
$CFG --enable NO_HZ_IDLE

$CFG --enable TRANSPARENT_HUGEPAGE
$CFG --disable TRANSPARENT_HUGEPAGE_MADVISE
$CFG --enable TRANSPARENT_HUGEPAGE_ALWAYS
$CFG --enable HUGETLBFS

$CFG --enable X86_INTEL_PSTATE
$CFG --enable X86_MSR
$CFG --enable X86_PKG_TEMP_THERMAL
$CFG --enable THERMAL
$CFG --enable HWMON
$CFG --enable THERMAL_HWMON
$CFG --enable ACPI_BATTERY
$CFG --enable ACPI_AC
$CFG --enable ACPI_WMI
$CFG --enable X86_PLATFORM_DEVICES
$CFG --enable X86_PLATFORM_DRIVERS_HP
$CFG --enable HP_WMI
$CFG --enable WIRELESS_HOTKEY
$CFG --enable POWERCAP
$CFG --enable INTEL_RAPL

# --- Display & iGPU Power-Gating (Skylake HD 520) ---
$CFG --enable FB
$CFG --enable FB_EFI
$CFG --enable SYSFB_SIMPLEFB
$CFG --enable DRM
$CFG --enable DRM_I915
$CFG --enable DRM_FBDEV_EMULATION
$CFG --enable FRAMEBUFFER_CONSOLE
$CFG --enable BACKLIGHT_CLASS_DEVICE

# --- Storage, Filesystems & USB ---
$CFG --enable PCI
$CFG --enable PCIEPORTBUS
$CFG --enable NVME_CORE
$CFG --enable BLK_DEV_NVME
$CFG --enable ATA
$CFG --enable SATA_AHCI
$CFG --enable SCSI
$CFG --enable BLK_DEV_SD
$CFG --enable EXT4_FS
$CFG --enable VFAT_FS
$CFG --enable EXFAT_FS
$CFG --enable NLS
$CFG --enable NLS_CODEPAGE_437
$CFG --enable NLS_ISO8859_1
$CFG --enable NLS_UTF8
$CFG --enable TMPFS
$CFG --enable TMPFS_POSIX_ACL
$CFG --enable USB_SUPPORT
$CFG --enable USB
$CFG --enable USB_PCI
$CFG --enable USB_XHCI_HCD
$CFG --enable USB_XHCI_PCI
$CFG --enable USB_EHCI_HCD
$CFG --enable USB_EHCI_PCI
$CFG --enable USB_STORAGE
$CFG --enable USB_UAS
$CFG --enable HID_SUPPORT
$CFG --enable HID
$CFG --enable HID_GENERIC
$CFG --enable USB_HID

# --- Keyboard & Touchpad (HP EliteBook 840 G3 Synaptics SMBus/RMI4 + /dev/input/mice for gpm) ---
$CFG --enable SERIO
$CFG --enable SERIO_I8042
$CFG --enable INPUT_EVDEV
$CFG --enable INPUT_MOUSEDEV
$CFG --enable INPUT_MOUSEDEV_PSAUX
$CFG --enable INPUT_KEYBOARD
$CFG --enable KEYBOARD_ATKBD
$CFG --enable INPUT_MOUSE
$CFG --enable MOUSE_PS2
$CFG --enable MOUSE_PS2_SYNAPTICS
$CFG --enable MOUSE_PS2_SYNAPTICS_SMBUS
$CFG --enable I2C
$CFG --enable I2C_SMBUS
$CFG --enable I2C_I801
$CFG --enable RMI4_CORE
$CFG --enable RMI4_SMB
$CFG --enable RMI4_F03
$CFG --enable RMI4_F11
$CFG --enable RMI4_F12
$CFG --enable RMI4_F30

# --- Networking & Crypto (Intel I219-V e1000e + Intel 8260/7265D iwlwifi + iwd + WPA2/WPA3) ---
$CFG --enable SECCOMP
$CFG --enable SECCOMP_FILTER
$CFG --enable NET
$CFG --enable INET
$CFG --enable PACKET
$CFG --enable UNIX
$CFG --enable NETDEVICES
$CFG --enable ETHERNET
$CFG --enable NET_VENDOR_INTEL
$CFG --enable E1000E
$CFG --enable RFKILL
$CFG --enable RFKILL_INPUT
$CFG --enable WIRELESS
$CFG --enable CFG80211
$CFG --enable MAC80211
$CFG --enable WLAN
$CFG --enable WLAN_VENDOR_INTEL
$CFG --enable IWLWIFI
$CFG --enable IWLMVM
$CFG --enable CRYPTO
$CFG --enable CRYPTO_AES
$CFG --enable CRYPTO_AES_NI_INTEL
$CFG --enable CRYPTO_CCM
$CFG --enable CRYPTO_GCM
$CFG --enable CRYPTO_SEQIV
$CFG --enable CRYPTO_CMAC
$CFG --enable CRYPTO_CBC
$CFG --enable CRYPTO_ECB
$CFG --enable CRYPTO_CTR
$CFG --enable CRYPTO_KEYWRAP
$CFG --enable CRYPTO_DES
$CFG --enable CRYPTO_HMAC
$CFG --enable CRYPTO_MD4
$CFG --enable CRYPTO_MD5
$CFG --enable CRYPTO_SHA1
$CFG --enable CRYPTO_SHA256
$CFG --enable CRYPTO_SHA512
$CFG --enable CRYPTO_DH
$CFG --enable CRYPTO_ECC
$CFG --enable CRYPTO_ECDH
$CFG --enable CRYPTO_RSA
$CFG --enable CRYPTO_USER_API
$CFG --enable CRYPTO_USER_API_HASH
$CFG --enable CRYPTO_USER_API_SKCIPHER
$CFG --enable CRYPTO_USER_API_AEAD
$CFG --enable KEYS
$CFG --enable KEY_DH_OPERATIONS
$CFG --enable ASYMMETRIC_KEY_TYPE
$CFG --enable ASYMMETRIC_PUBLIC_KEY_SUBTYPE
$CFG --enable X509_CERTIFICATE_PARSER
$CFG --enable PKCS7_MESSAGE_PARSER
$CFG --enable PKCS8_PRIVATE_KEY_PARSER

# --- Built-in Firmware ---
$CFG --enable FW_LOADER
$CFG --set-str EXTRA_FIRMWARE "$EXTRA_FW_STR"
$CFG --set-str EXTRA_FIRMWARE_DIR "$FW_STAGE_DIR"

# Resolve dependencies cleanly
make olddefconfig

# Verify critical Kconfig options took effect before burning compile time
echo "[kernel] Verifying resolved .config options..."
VERIFY_FAILURES=0
verify_y() {
    local sym="CONFIG_$1=y"
    if ! grep -qx "$sym" .config; then
        echo "[kernel] ERROR: Expected $sym in .config!" >&2
        grep -E "^(# )?CONFIG_$1(=| )" .config || true
        VERIFY_FAILURES=$((VERIFY_FAILURES + 1))
    fi
}
verify_n() {
    local sym="CONFIG_$1"
    if grep -qE "^${sym}=(y|m)$" .config; then
        echo "[kernel] ERROR: Expected $sym to be disabled in .config!" >&2
        grep -E "^${sym}=" .config
        VERIFY_FAILURES=$((VERIFY_FAILURES + 1))
    fi
}

for sym in \
    64BIT SMP EFI EFI_STUB EFIVAR_FS EFI_PARTITION DEVTMPFS DEVTMPFS_MOUNT \
    CMDLINE_BOOL PREEMPT_NONE HZ_100 NO_HZ_IDLE \
    TRANSPARENT_HUGEPAGE TRANSPARENT_HUGEPAGE_ALWAYS HUGETLBFS \
    X86_INTEL_PSTATE X86_MSR X86_PKG_TEMP_THERMAL ACPI_BATTERY ACPI_AC \
    ACPI_WMI HP_WMI WIRELESS_HOTKEY POWERCAP INTEL_RAPL \
    DRM DRM_I915 DRM_FBDEV_EMULATION FRAMEBUFFER_CONSOLE BACKLIGHT_CLASS_DEVICE \
    BLK_DEV_NVME SATA_AHCI BLK_DEV_SD EXT4_FS VFAT_FS EXFAT_FS TMPFS \
    USB_XHCI_HCD USB_XHCI_PCI USB_STORAGE USB_UAS USB_HID \
    SERIO_I8042 INPUT_EVDEV INPUT_MOUSEDEV KEYBOARD_ATKBD MOUSE_PS2_SYNAPTICS MOUSE_PS2_SYNAPTICS_SMBUS I2C_I801 RMI4_CORE RMI4_SMB \
    E1000E RFKILL CFG80211 MAC80211 IWLWIFI IWLMVM \
    CRYPTO_AES CRYPTO_AES_NI_INTEL CRYPTO_CCM CRYPTO_GCM CRYPTO_CMAC CRYPTO_CBC CRYPTO_ECB CRYPTO_CTR CRYPTO_DES \
    CRYPTO_HMAC CRYPTO_MD4 CRYPTO_MD5 CRYPTO_SHA1 CRYPTO_SHA256 CRYPTO_SHA512 \
    CRYPTO_DH CRYPTO_ECC CRYPTO_ECDH CRYPTO_RSA \
    CRYPTO_USER_API CRYPTO_USER_API_HASH CRYPTO_USER_API_SKCIPHER CRYPTO_USER_API_AEAD \
    KEYS KEY_DH_OPERATIONS ASYMMETRIC_KEY_TYPE ASYMMETRIC_PUBLIC_KEY_SUBTYPE \
    X509_CERTIFICATE_PARSER PKCS7_MESSAGE_PARSER PKCS8_PRIVATE_KEY_PARSER
do
    verify_y "$sym"
done

# Note: CONFIG_EXPERT (required by mm/Kconfig to disable SLUB_DEBUG) selects DEBUG_KERNEL
# as a Kconfig menu-visibility gate only; assert all actual runtime debug options are off.
for sym in \
    MODULES CPU_MITIGATIONS SWAP ZSWAP KSM MEMCG CGROUPS SLUB_DEBUG \
    DEBUG_INFO DEBUG_MISC DEBUG_VM SCHED_DEBUG MAGIC_SYSRQ \
    FTRACE AUDIT SECURITY SOUND BLUETOOTH \
    DRM_NOUVEAU DRM_AMDGPU MEDIA_SUPPORT VIRTUALIZATION KVM
do
    verify_n "$sym"
done

if [[ "$VERIFY_FAILURES" -gt 0 ]]; then
    echo "[kernel] ERROR: $VERIFY_FAILURES Kconfig verification failure(s) detected; aborting before compile." >&2
    exit 1
fi

echo "[kernel] Verified CMDLINE: $(grep '^CONFIG_CMDLINE=' .config)"
echo "[kernel] Verified EXTRA_FIRMWARE: $(grep '^CONFIG_EXTRA_FIRMWARE=' .config)"

# Compile monolithic bzImage with Skylake scheduling (no -march=native, no AVX-512)
NPROC="$(nproc)"
echo "[kernel] Compiling monolithic bzImage using $NPROC threads..."
make -j"$NPROC" KCFLAGS="-O2 -march=skylake -mtune=skylake -mno-avx512f -pipe" bzImage

cp arch/x86/boot/bzImage "$OUT_DIR/bzImage"
cp .config "$OUT_DIR/kernel.config"
echo "$KERNEL_VERSION" > "$OUT_DIR/kernel.version"

echo "[kernel] Built $OUT_DIR/bzImage ($(du -h "$OUT_DIR/bzImage" | cut -f1))"

# Second kernel for internal-SSD installs: identical except root=PARTUUID=...602.
# flash-to-ssd gives the SSD its own partition IDs (...600-603) and installs this kernel,
# so a Colchix USB stick (...502) and an SSD install can never be mistaken for each other.
SSD_CMDLINE_STR="${CMDLINE_STR/555555555502/555555555602}"
if [[ "$SSD_CMDLINE_STR" == "$CMDLINE_STR" ]]; then
    echo "[kernel] ERROR: Could not derive SSD cmdline from: $CMDLINE_STR" >&2
    exit 1
fi
$CFG --set-str CMDLINE "$SSD_CMDLINE_STR"
make olddefconfig
if ! grep -qF "CONFIG_CMDLINE=\"$SSD_CMDLINE_STR\"" .config; then
    echo "[kernel] ERROR: SSD CONFIG_CMDLINE did not take effect!" >&2
    grep '^CONFIG_CMDLINE=' .config >&2 || true
    exit 1
fi
echo "[kernel] Rebuilding SSD kernel variant (only cmdline-dependent objects recompile)..."
make -j"$NPROC" KCFLAGS="-O2 -march=skylake -mtune=skylake -mno-avx512f -pipe" bzImage
cp arch/x86/boot/bzImage "$OUT_DIR/bzImage-ssd"
echo "[kernel] Built $OUT_DIR/bzImage-ssd ($(du -h "$OUT_DIR/bzImage-ssd" | cut -f1))"

# Prune kernel build intermediates immediately to conserve runner SSD space
cd "$REPO_ROOT"
rm -rf "$WORK_DIR"
echo "[kernel] Pruned kernel build work directory ($WORK_DIR)."
