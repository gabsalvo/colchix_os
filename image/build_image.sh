#!/usr/bin/env bash
# SKYLAKE-LLM-840G3 — Pure-Userspace 3-Partition GPT Disk Image Builder
# Zero losetup, zero mount: uses mkfs.vfat + mcopy, mkfs.ext4 -d, sfdisk, and dd conv=notrunc.
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BZIMAGE="${BZIMAGE:-$REPO_ROOT/build/kernel/bzImage}"
BZIMAGE_SSD="${BZIMAGE_SSD:-$REPO_ROOT/build/kernel/bzImage-ssd}"
ROOTFS_DIR="${ROOTFS_DIR:-$REPO_ROOT/build/rootfs}"
MODEL_CACHE_DIR="${MODEL_CACHE_DIR:-$REPO_ROOT/cache/models}"
STARTER_MODEL_NAME="smollm2-135m-instruct-q4_0.gguf"
STARTER_MODEL_URL="${STARTER_MODEL_URL:-https://huggingface.co/bartowski/SmolLM2-135M-Instruct-GGUF/resolve/main/SmolLM2-135M-Instruct-Q4_0.gguf}"
STARTER_MODEL_PATH="$MODEL_CACHE_DIR/$STARTER_MODEL_NAME"
WORK_DIR="${WORK_DIR:-$REPO_ROOT/build/work-image}"
DIST_DIR="${DIST_DIR:-$REPO_ROOT/dist}"
OUT_IMG="${OUT_IMG:-$DIST_DIR/colchix_os.img}"

# Fixed GPT PARTUUIDs matching built-in kernel cmdline and /sbin/init
DISK_GUID="11111111-2222-3333-4444-555555555500"
ESP_PARTUUID="11111111-2222-3333-4444-555555555501"
ROOT_PARTUUID="11111111-2222-3333-4444-555555555502"
DATA_PARTUUID="11111111-2222-3333-4444-555555555503"

# Partition geometry (512-byte sectors, 1 MiB = 2048 sectors aligned)
# Part 1 (ESP)       : start=1 MiB    (2048),    size=128 MiB  (262144 sectors)
# Part 2 (ROOT_RO)   : start=129 MiB  (264192),  size=1024 MiB (2097152 sectors)
# Part 3 (USER_DATA) : start=1153 MiB (2361344), size=160 MiB  (327680 sectors, holds 88 MiB starter GGUF + headroom)
# Backup GPT tail    : 1 MiB at end   -> total raw image = 1314 MiB
ESP_START_MIB=1
ESP_SIZE_MIB=128
ROOT_START_MIB=129
ROOT_SIZE_MIB=1024
DATA_START_MIB=1153
DATA_SIZE_MIB=160
TOTAL_SIZE_MIB=1314

if [[ ! -s "$BZIMAGE" ]]; then
    echo "[image] ERROR: Kernel bzImage not found at $BZIMAGE!" >&2
    exit 1
fi
if [[ ! -s "$BZIMAGE_SSD" ]]; then
    echo "[image] ERROR: SSD kernel variant not found at $BZIMAGE_SSD!" >&2
    exit 1
fi
if [[ ! -d "$ROOTFS_DIR" || ! -x "$ROOTFS_DIR/sbin/init" ]]; then
    echo "[image] ERROR: Valid rootfs not found at $ROOTFS_DIR!" >&2
    exit 1
fi

rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR" "$DIST_DIR"

# 1. Build Part 1 (ESP, 128 MiB FAT32) with \EFI\BOOT\BOOTX64.EFI
echo "[image] Creating Part 1 (ESP, ${ESP_SIZE_MIB} MiB FAT32)..."
ESP_IMG="$WORK_DIR/esp.img"
truncate -s "${ESP_SIZE_MIB}M" "$ESP_IMG"
mkfs.vfat -F 32 -n "ESP" "$ESP_IMG" >/dev/null
mmd -i "$ESP_IMG" ::/EFI ::/EFI/BOOT ::/EFI/COLCHIX
mcopy -i "$ESP_IMG" "$BZIMAGE" ::/EFI/BOOT/BOOTX64.EFI
# Kernel with root=PARTUUID=...602; flash-to-ssd copies it over BOOTX64.EFI on the SSD
mcopy -i "$ESP_IMG" "$BZIMAGE_SSD" ::/EFI/COLCHIX/BOOTX64-SSD.EFI
echo "[image] ESP contents:"
mdir -i "$ESP_IMG" ::/EFI/BOOT
mdir -i "$ESP_IMG" ::/EFI/COLCHIX

# 2. Build Part 2 (ROOT_RO, 1024 MiB ext4 without journal) directly from ROOTFS_DIR
echo "[image] Creating Part 2 (ROOT_RO, ${ROOT_SIZE_MIB} MiB ext4 -O ^has_journal)..."
ROOT_IMG="$WORK_DIR/root.img"
truncate -s "${ROOT_SIZE_MIB}M" "$ROOT_IMG"
sudo mkfs.ext4 -F -q \
    -L "ROOT_RO" \
    -O ^has_journal \
    -d "$ROOTFS_DIR" \
    "$ROOT_IMG"
sudo chown "$(id -u):$(id -g)" "$ROOT_IMG"
e2fsck -fn "$ROOT_IMG"

# 3. Build Part 3 (USER_DATA, 160 MiB ext4 stub pre-seeded with SmolLM2-135M starter GGUF; expanded to ~248 GB by flash-to-ssd)
echo "[image] Preparing built-in starter GGUF model ($STARTER_MODEL_NAME)..."
mkdir -p "$MODEL_CACHE_DIR"
if [[ ! -s "$STARTER_MODEL_PATH" ]]; then
    echo "[image] Downloading $STARTER_MODEL_URL ..."
    curl -fL --retry 3 --retry-delay 5 -o "${STARTER_MODEL_PATH}.tmp" "$STARTER_MODEL_URL"
    mv -f "${STARTER_MODEL_PATH}.tmp" "$STARTER_MODEL_PATH"
else
    echo "[image] Using cached starter model: $STARTER_MODEL_PATH ($(du -h "$STARTER_MODEL_PATH" | cut -f1))"
fi
STARTER_MAGIC="$(python3 -c 'import sys; print(open(sys.argv[1],"rb").read(4).hex())' "$STARTER_MODEL_PATH")"
if [[ "$STARTER_MAGIC" != "47475546" ]]; then
    echo "[image] ERROR: Starter model at $STARTER_MODEL_PATH has invalid GGUF magic '$STARTER_MAGIC'!" >&2
    rm -f "$STARTER_MODEL_PATH"
    exit 1
fi

echo "[image] Creating Part 3 (USER_DATA, ${DATA_SIZE_MIB} MiB ext4 stub with starter model)..."
DATA_STUB_DIR="$WORK_DIR/data-stub"
mkdir -p "$DATA_STUB_DIR/models" "$DATA_STUB_DIR/bin" "$DATA_STUB_DIR/scripts" "$DATA_STUB_DIR/ssh"
cp "$STARTER_MODEL_PATH" "$DATA_STUB_DIR/models/$STARTER_MODEL_NAME"
ln -snf "$STARTER_MODEL_NAME" "$DATA_STUB_DIR/models/active.gguf"
if [[ -r "$REPO_ROOT/rootfs/overlay/etc/colchix/boot.sh.example" ]]; then
    cp "$REPO_ROOT/rootfs/overlay/etc/colchix/boot.sh.example" "$DATA_STUB_DIR/scripts/boot.sh.example"
    chmod 0644 "$DATA_STUB_DIR/scripts/boot.sh.example"
fi
cat > "$DATA_STUB_DIR/README.txt" <<'EOF'
COLCHIX OS (colchix_os / host: themis) — USER_DATA Partition (/data)

Directories:
  /data/models/   Store GGUF models here (pre-seeded with smollm2-135m-instruct-q4_0.gguf as active.gguf).
  /data/bin/      Prepended to $PATH; place static/musl custom binaries here.
  /data/scripts/  Place custom Python or shell scripts here.
  /data/ssh/      Optional authorized_keys file for ssh-toggle on.

Mounted read-only by default. Use 'rw-data' before modifying and 'ro-data' afterward.
Run 'chat' or 'start-llm' immediately with the built-in starter model, or use 'fetch-model --list-presets' for 16 GB Skylake models.
When installed to the internal SSD via 'flash-to-ssd', this partition expands to fill the entire drive.
EOF
chmod 0755 "$DATA_STUB_DIR" "$DATA_STUB_DIR/models" "$DATA_STUB_DIR/bin" "$DATA_STUB_DIR/scripts"
chmod 0700 "$DATA_STUB_DIR/ssh"
chmod 0644 "$DATA_STUB_DIR/README.txt" "$DATA_STUB_DIR/models/$STARTER_MODEL_NAME"
sudo chown -R 0:0 "$DATA_STUB_DIR"

DATA_IMG="$WORK_DIR/data.img"
truncate -s "${DATA_SIZE_MIB}M" "$DATA_IMG"
sudo mkfs.ext4 -F -q \
    -L "USER_DATA" \
    -d "$DATA_STUB_DIR" \
    "$DATA_IMG"
sudo chown "$(id -u):$(id -g)" "$DATA_IMG"
e2fsck -fn "$DATA_IMG"

# 4. Assemble full 3-partition GPT disk image cleanly in userspace
echo "[image] Assembling ${TOTAL_SIZE_MIB} MiB GPT disk image at $OUT_IMG ..."
rm -f "$OUT_IMG"
truncate -s "${TOTAL_SIZE_MIB}M" "$OUT_IMG"

sfdisk --quiet "$OUT_IMG" <<EOF
label: gpt
label-id: ${DISK_GUID}
unit: sectors
first-lba: 2048

start=$((ESP_START_MIB * 2048)), size=$((ESP_SIZE_MIB * 2048)), type=C12A7328-F81F-11D2-BA4B-00A0C93EC93B, uuid=${ESP_PARTUUID}, name="ESP"
start=$((ROOT_START_MIB * 2048)), size=$((ROOT_SIZE_MIB * 2048)), type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=${ROOT_PARTUUID}, name="ROOT_RO"
start=$((DATA_START_MIB * 2048)), size=$((DATA_SIZE_MIB * 2048)), type=0FC63DAF-8483-4772-8E79-3D69D8477DE4, uuid=${DATA_PARTUUID}, name="USER_DATA"
EOF

echo "[image] Splicing partition images via dd conv=notrunc ..."
dd if="$ESP_IMG"  of="$OUT_IMG" bs=1M seek="$ESP_START_MIB"  conv=notrunc status=none
dd if="$ROOT_IMG" of="$OUT_IMG" bs=1M seek="$ROOT_START_MIB" conv=notrunc status=none
dd if="$DATA_IMG" of="$OUT_IMG" bs=1M seek="$DATA_START_MIB" conv=notrunc status=none

echo "[image] Verifying final GPT partition layout:"
sfdisk --verify "$OUT_IMG"
sfdisk -l "$OUT_IMG"
ls -lh "$OUT_IMG"

# Prune temporary partition images immediately to save runner SSD space
sudo rm -rf "$WORK_DIR"
echo "[image] Successfully assembled $OUT_IMG and pruned temporary partition images."
