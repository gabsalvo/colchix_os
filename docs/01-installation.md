# 01 — Installation: Download, Flash & Install to Internal SSD

Target hardware: **HP EliteBook 840 G3** (Board ID `8079`, SKU `L3C64AV`, Intel Core i5-6200U Skylake 2C/4T, 16 GB DDR4, 250 GB SSD, UEFI BIOS `N75 Ver. 01.55`).  
OS / Hostname: **Colchix OS (`colchix_os`)** · Host: **`themis`** · Default console keymap: **Italian (`it`)**.

---

## 1. Download & Verify Checksum (Windows)

1. Open the rolling **`latest`** release:  
   https://github.com/gabsalvo/colchix_os/releases/tag/latest
2. Download both assets into the same folder (for example, `Downloads`):
   - `colchix_os.img.xz` (~146 MiB compressed raw GPT image including the built-in C/C++/Cython/`git` dev suite)
   - `SHA256SUMS.txt`
3. Verify the SHA-256 checksum in PowerShell:

```powershell
cd $HOME\Downloads
(Get-FileHash .\colchix_os.img.xz -Algorithm SHA256).Hash.ToLower()
Get-Content .\SHA256SUMS.txt
```

Confirm both 64-character hex hashes match identically before flashing.

---

## 2. Flash to a USB Drive with Rufus (Windows)

1. Plug in a USB flash drive (**≥ 2 GB**; all data on it will be erased).
2. Open **[Rufus](https://rufus.ie/)**.
3. Configure:
   - **Device:** Select your USB flash drive.
   - **Boot selection:** Click **SELECT** and pick `colchix_os.img.xz` directly (Rufus decompresses `.img.xz` on the fly — no need to unzip first).
4. Click **START** and confirm writing the raw GPT disk image (**DD Image** mode).

---

## 3. HP EliteBook 840 G3 BIOS Checklist (`F10`)

Power on the laptop and tap **`F10`** repeatedly to enter UEFI BIOS Setup (`N75 Ver. 01.55`):

| BIOS Menu Path | Setting | Required Value | Why |
| --- | --- | --- | --- |
| **Advanced → Secure Boot Configuration** | Configure Legacy Support and Secure Boot | **Legacy Support Disable and Secure Boot Disable** | Boots our unsigned monolithic `EFI_STUB` kernel directly in UEFI Native mode without CSM |
| **Advanced → Boot Options** | USB Storage Boot | **Checked (Enabled)** | Allows booting the installation USB stick via `F9` |
| **Advanced → Boot Options** | UEFI Boot Order | **Checked (Enabled)** | Direct UEFI boot to `\EFI\BOOT\BOOTX64.EFI` |
| **Advanced → Built-In Device Options** | Video Memory Size | **`32 MB`** | Minimizes iGPU UMA reservation so maximum DDR4 stays available for LLM weights |
| **Advanced → Built-In Device Options** | Fan Always On while on AC Power | **Checked (Enabled)** | Keeps Skylake i5-6200U cool under sustained 22W/25W RAPL inference loads |

Save and exit (`F10` → **Yes**).

---

## 4. Boot from USB (`F9`) & Install to the Internal 250 GB SSD

1. Insert the flashed USB drive, power on, and tap **`F9`** (*Boot Device Options*).
2. Select your **UEFI USB** drive.
3. The **Colchix** 60 FPS boot splash plays (~3.80 s, press any key to skip) and drops you into the `themis:/#` console with the **Italian (`it`)** keyboard layout active. *(Run `set-keymap us` if using a US keyboard.)*
4. Identify the internal 250 GB SSD:

```sh
lsblk -o NAME,SIZE,MODEL,TRAN
```

Typical internal SSD device names on the EliteBook 840 G3:
- M.2 SATA SSD: `/dev/sda`
- M.2 NVMe SSD: `/dev/nvme0n1`

5. Clone Colchix OS to the internal SSD and automatically expand Partition 3 (`USER_DATA` → `/data`) to fill the full drive (~248 GB):

```sh
# Fresh install (replace /dev/sda with /dev/nvme0n1 if NVMe)
flash-to-ssd /dev/sda

# OS-only upgrade on an existing Colchix SSD (keeps /data and all downloaded models!)
flash-to-ssd --keep-data /dev/sda
```

What `flash-to-ssd` does automatically:
- Verifies `/sys/class/dmi/id/product_name` contains `HP EliteBook 840 G3` (override only if needed with `--force-hardware`).
- Refuses to overwrite the active boot disk.
- Prompts you to type **`YES`** to confirm.
- In full-install mode, clones the 3 GPT partitions (`ESP`, `ROOT_RO`, `USER_DATA` with the pre-installed `SmolLM2-135M` starter model), relocates the backup GPT header to the end of the SSD, expands Partition 3 with `sfdisk -N 3`, and resizes ext4 with `e2fsck -fy` + `resize2fs`.
- In `--keep-data` mode, updates only Partition 1 (`ESP`) and Partition 2 (`ROOT_RO`), leaving Partition 3 (`/data` and all your downloaded models) untouched.
- Gives the SSD its own partition IDs (`...601`–`...603`) and installs the matching SSD kernel (`root=PARTUUID=...602`, from `\EFI\COLCHIX\BOOTX64-SSD.EFI`), so a Colchix USB stick and the SSD install never get mixed up.

> **Re-flashing an SSD installed with an older image:** older installs used the same partition IDs as the USB stick, so booting the USB actually starts the old system from the SSD and `flash-to-ssd` refuses ("Target is the active boot disk"). Run this once, reboot from the USB, then run `flash-to-ssd` again (the old SSD install stops booting until it is re-flashed):
>
> ```sh
> sfdisk --force --no-reread --part-uuid /dev/sda 2 $(cat /proc/sys/kernel/random/uuid)
> reboot -f
> ```

6. Power off, **unplug the USB drive**, and turn the laptop back on:

```sh
poweroff -f
```

> The USB stick (`...502` / `...503`) and the SSD install (`...602` / `...603`) use different fixed partition IDs, and each has a kernel that looks for its own, so each boots its own system even when both are present.

---

## 5. Partition Layout Reference

| # | Label | Size (USB → SSD) | Filesystem | Fixed PARTUUID (USB / SSD) | Mount |
| --- | --- | --- | --- | --- | --- |
| 1 | `ESP` | 128 MiB | FAT32 | `11111111-2222-3333-4444-555555555501` / `...601` | UEFI boot (`\EFI\BOOT\BOOTX64.EFI`) |
| 2 | `ROOT_RO` | 1.0 GiB | ext4 (`^has_journal`) | `11111111-2222-3333-4444-555555555502` / `...602` | `/` (`ro,noatime`) |
| 3 | `USER_DATA` | 160 MiB → ~248 GiB | ext4 | `11111111-2222-3333-4444-555555555503` / `...603` | `/data` (`ro,noatime`, pre-seeded with `SmolLM2-135M`) |

Next: [02 — Daily Boot, Networking & Local/LAN API](02-startup-and-networking.md)
