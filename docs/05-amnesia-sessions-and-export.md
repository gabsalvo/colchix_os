# 05 — Ephemeral `/ram` Workflow & Exporting Files

Colchix OS runs an **amnesia-by-default** session model: `/` and `/data` stay mounted read-only (`ro,noatime`), and every mutable path lives in a **384 MiB `tmpfs`** mounted at `/ram`. When you power off `themis`, all session state disappears cleanly from volatile DDR4 with zero SSD writes.

---

## 1. What Vanishes on Power-Off vs. What Persists

| Path | Backing Store | Survives Reboot? | Contents |
| --- | --- | --- | --- |
| `/ram` & `/ram/out` | 384 MiB `tmpfs` (RAM) | **No — wiped** | Ephemeral working files, transcripts, generated code/reports |
| `/tmp` (→ `/ram/tmp`) | `tmpfs` (RAM) | **No — wiped** | Temporary files, pip download scratch |
| `/var` (→ `/ram/var`) | `tmpfs` (RAM) | **No — wiped** | Boot logs (`/ram/var/log/boot.log`), `iwd` logs/Wi-Fi state (`/ram/var/lib/iwd`), DHCP leases |
| `/run` (→ `/ram/run`) | `tmpfs` (RAM) | **No — wiped** | Runtime PID files, D-Bus socket, `sshd.pid` |
| `/root` (→ `/ram/root`) | `tmpfs` (RAM) | **No — wiped** | Root home directory, shell history (`~/.ash_history`) |
| `/etc/resolv.conf` (→ `/ram/etc/resolv.conf`) | `tmpfs` (RAM) | **No — wiped** | Dynamic DNS servers from DHCP |
| `/ram/etc/ssh` | `tmpfs` (RAM) | **No — wiped** | Ephemeral OpenSSH host key (regenerated each time `ssh-toggle on` runs) |
| `/` (`ROOT_RO`) | SSD Part 2 (`ro`) | **Yes (immutable)** | Kernel userland, `llama-server`, `llama-cli`, `colchix-splash`, CLIs |
| `/data/models/` | SSD Part 3 (`ro` default) | **Yes** | Downloaded GGUF weights and `active.gguf` symlink |
| `/data/bin/` | SSD Part 3 (`ro` default) | **Yes** | Custom static/musl CLI tools (first on `$PATH`) |
| `/data/scripts/` | SSD Part 3 (`ro` default) | **Yes** | Custom Python/shell agents and `config.yaml` allowlists |
| `/data/venv/` | SSD Part 3 (`ro` default) | **Yes** | Persistent Python virtual environment (if created) |
| `/data/ssh/` | SSD Part 3 (`ro` default) | **Yes** | Optional `authorized_keys` for `ssh-toggle on` |

> **RAM Budget Note:** `/ram` is capped at `384 MiB` so scratch files can never starve a 12–13 GiB LLM of DDR4. Check `/ram` usage anytime with `df -h /ram`.

---

## 2. Saving Session Outputs to `/ram/out/`

Write transcripts, code snippets, logs, or analysis artifacts you might want to keep into `/ram/out/`:

```sh
# Example: save an API reply straight into /ram/out
curl -s http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{"model":"local","messages":[{"role":"user","content":"Draft a systemd-free backup script."}]}' \
  | jq -r '.choices[0].message.content' > /ram/out/backup-notes.md

# Check staged outputs
ls -lh /ram/out/
```

---

## 3. Exporting `/ram/out/*` to a USB Flash Drive (`export-ram`)

Before shutting down, insert a FAT32 or ext4 USB flash drive and run:

```sh
# Auto-detect the first removable non-boot USB partition, copy, sync, and unmount
export-ram

# Or specify the exact USB partition explicitly
lsblk -o NAME,SIZE,FSTYPE,TRAN
export-ram /dev/sdb1
```

What `export-ram` does:
1. Mounts the USB partition temporarily at `/ram/mnt/usb-export`.
2. Creates a timestamped directory `themis-out-YYYYMMDD-HHMMSS/` on the USB stick.
3. Copies all files from `/ram/out/.` (`cp -av`), runs `sync`, and cleanly unmounts the USB drive via an `EXIT` trap.

Once `export-ram` completes, unplug the USB stick and shut down cleanly (wiping `/ram` in volatile memory):

```sh
poweroff -f
```

Next: [06 — Verification, Speed Benchmarks & Recovery](06-benchmarks-customization-and-recovery.md)
