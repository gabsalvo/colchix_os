# 02 — Daily Boot, Networking & Local/LAN API

## 1. What Happens Automatically at Boot

Every time `themis` powers on:
1. **Direct UEFI EFI-Stub Boot:** Firmware executes `\EFI\BOOT\BOOTX64.EFI` (monolithic Linux `6.12.x`, `CONFIG_MODULES=n`, built-in cmdline with `mitigations=off`, `transparent_hugepage=always`, `intel_pstate=active`, `i915.enable_dc=2`).
2. **Custom BusyBox `/sbin/init`:**
   - Mounts `/proc`, `/sys`, `/dev`, `/dev/pts`, `/dev/shm`, and `/sys/firmware/efi/efivars`.
   - Mounts a **384 MiB `tmpfs`** at `/ram` backing `/tmp`, `/var`, `/run`, `/root`, `/etc/fstab`, `/etc/resolv.conf`, `/etc/machine-id`, and `/ram/out`.
   - Starts `/usr/local/bin/colchix-splash` (60 FPS `/dev/fb0` **Colchix** boot splash, locked via `KD_GRAPHICS` on `tty1`, ~3.80 s, press any key to skip) **in parallel** with boot initialization.
   - Detects the active boot disk (USB `...502`/`...503` or SSD `...602`/`...603`), writes `/ram/etc/fstab` for that disk, remounts `/` as `ro,noatime`, and mounts `USER_DATA` (Part 3) read-only (`ro,noatime`) at `/data`.
   - Sets hostname `themis`, loads the default **Italian (`it`)** console keymap onto `/dev/tty1`, and brings up loopback `lo`.
   - Runs `/usr/local/sbin/skylake-tune.sh` (logs to `/ram/var/log/boot.log`): sets CPU governor and HWP EPP to `performance`, THP to `always` (`defer+madvise`), `vm.overcommit_memory=1`, and attempts Intel RAPL `PL1=22W` / `PL2=25W`.
   - Starts `dhcpcd -b -q eth0` in the background if wired Ethernet (`e1000e`) is present (populating `/ram/etc/resolv.conf` via `/etc/dhcpcd.exit-hook`).
   - If an executable `/data/scripts/boot.sh` exists (opt-in), runs it in the background with output logged to `/ram/var/log/boot.log` (for example, to auto-connect Wi-Fi on boot).
   - Waits for splash cleanup (`KD_TEXT` restore + black screen clear), starts `gpm` on `/dev/input/mice` for console mouse copy/paste, renders the Colchix ASCII startup banner (`colchix`), and opens interactive root shells on `/dev/tty1` and `/dev/ttyS0` with `/data/bin` prepended to `$PATH` and `EDITOR=micro`.

> Change keyboard layout anytime with `set-keymap us` (or `set-keymap --list`), re-print the Colchix ASCII logo + live system telemetry anytime with `colchix` (or `colchix-info`), and edit files with `micro <file>` (`Ctrl+S` save, `Ctrl+Q` quit).

### Console Mouse Support (`gpm` — Touchpad & USB Mouse)
`gpm` starts automatically on `/dev/tty1` using `/dev/input/mice` (zero X11/Wayland overhead, ~1 MB RAM) for both the **EliteBook 840 G3 Synaptics touchpad** and any **USB mouse**:
- **Move cursor:** move touchpad or USB mouse to position the console block cursor.
- **Copy text:** **left-click & drag** (double-click copies a word; triple-click copies a full line).
- **Paste text:** **right-click** (or middle-click) to paste at the terminal prompt or inside `micro` / `nano` / `tmux`.

---

## 2. Networking (Ethernet & Wi-Fi)

### Gigabit Ethernet (`eth0`, Intel I219-V)
Automatic via `dhcpcd` on boot. Check your IP:

```sh
ip -4 addr show dev eth0
```

### Wi-Fi (`wlan0`, Intel 8260 / 7265D via `iwd` + `wpa_supplicant` fallback + `dhcpcd`)
`dbus-daemon`, `iwd`, and `wpa_supplicant` stay completely stopped at boot (0 idle RAM) and launch on demand when you run `wifi-connect`:

```sh
# Scan nearby Wi-Fi networks
wifi-connect --scan

# Connect to WPA2/WPA3 Wi-Fi (tries iwd first, auto-falls back to wpa_supplicant if needed)
wifi-connect "YourSSID" "YourPassword"

# Open network (no passphrase)
wifi-connect "OpenSSID"

# Check link state, IPv4 address & DNS
wifi-connect --status

# Disconnect
wifi-connect --disconnect
```

*(Because `/var/lib/iwd` lives in `/ram`, Wi-Fi credentials are never written to disk and vanish on power-off. `wifi-connect` also automatically disables Intel `iwlwifi` `power_save` so incoming LAN requests to `start-llm --lan` from phones and laptops respond immediately without ARP drops.)*

### Auto-Connecting Wi-Fi Permanently on Every Boot (Opt-In `/data/scripts/boot.sh`)
Colchix OS ships a ready-to-edit template at `/etc/colchix/boot.sh.example` (and `/data/scripts/boot.sh.example` on fresh installs). To automatically connect Wi-Fi on every boot—and optionally auto-start `start-llm --lan`—copy the template to `/data/scripts/boot.sh` and fill in your SSID and password with `micro`:

```sh
rw-data
cp /etc/colchix/boot.sh.example /data/scripts/boot.sh
micro /data/scripts/boot.sh          # replace YourSSID / YourPassword, Ctrl+S save, Ctrl+Q quit
chmod 0700 /data/scripts/boot.sh
ro-data
```

`/sbin/init` automatically runs `/data/scripts/boot.sh` in the background at boot (output is logged to `/ram/var/log/boot.log` so it never blocks the boot splash or shell).

Verify after reboot with `wifi-connect --status` or `cat /ram/var/log/boot.log`. To go back to offline-by-default amnesia mode anytime:
```sh
rw-data && rm -f /data/scripts/boot.sh && ro-data
```

---

## 3. Talking Locally (`chat`) vs Serving Web UI & LAN API (`start-llm`)

### Local Terminal Chat on `themis` (`chat`)
```sh
# Interactive multi-turn REPL (auto-starts start-llm in background if not already running)
chat

# One-shot prompt from shell
chat "Summarize Skylake AVX2 FMA3 in two bullet points"
```
Inside `chat`, type `/clear` to reset context, `/system <prompt>` to change the system prompt, or `/exit` to quit.

### Running `start-llm` (Built-In Browser Chat UI + OpenAI/Anthropic API)
`start-llm` pins `/usr/local/bin/llama-server` to CPUs `0-3` via `taskset` with Skylake i5-6200U defaults:
`--threads 2 --threads-batch 4 --ctx-size 16384 --cache-type-k q8_0 --cache-type-v q4_0 --flash-attn on --no-warmup --jinja` (`mmap` is enabled automatically via `--load-mode auto`), **and serves `llama.cpp`'s built-in ChatGPT-style Web UI at `http://<themis-ip>:8080`** (disable UI anytime with `-- --no-webui`).

| Command | Behavior |
| --- | --- |
| `start-llm` | Localhost only (`127.0.0.1:8080`), 16384 context, `/data/models/active.gguf` |
| `start-llm --lan` | Binds `0.0.0.0:8080` so other machines on your LAN can query `themis` |
| `start-llm --lan --port 9000 --ctx 8192` | Custom port and context window |
| `start-llm --model /data/models/gemma4-12b-qat-uncensored-q4_k_m.gguf` | Launch a specific GGUF without changing `active.gguf` |

### Passing Extra `llama-server` Flags (API Key, Parallel Slots, etc.)
Any arguments after `--` (or unknown trailing flags) are forwarded straight to `/usr/local/bin/llama-server`:

```sh
# Protect a LAN-exposed endpoint with a bearer API key
start-llm --lan --port 8080 --ctx 16384 -- --api-key "replace-with-long-random-secret"

# Example: limit to 1 slot to save KV cache RAM on tight 12-13 GB models
start-llm --lan --ctx 8192 -- --parallel 1 --api-key "replace-with-long-random-secret"
```

---

## 4. Querying the API (OpenAI & Anthropic-Compatible Endpoints)

Replace `127.0.0.1` with `themis`'s LAN IP (from `ip -4 addr`) when calling from another machine. Add `-H "Authorization: Bearer <KEY>"` if you started `llama-server` with `--api-key`.

### Health & Loaded Model Check
```sh
curl -s http://127.0.0.1:8080/health | jq .
curl -s http://127.0.0.1:8080/v1/models | jq .
```

### OpenAI Chat Completions (`/v1/chat/completions`)
```sh
curl -s http://127.0.0.1:8080/v1/chat/completions \
  -H "Content-Type: application/json" \
  -d '{
    "model": "local",
    "messages": [{"role": "user", "content": "Explain AVX2 FMA3 in two sentences."}],
    "temperature": 0.2
  }' | jq -r '.choices[0].message.content'
```

### Anthropic Messages API (`/v1/messages`)
Recent `llama-server` builds expose an Anthropic-compatible `/v1/messages` endpoint out of the box:

```sh
curl -s http://127.0.0.1:8080/v1/messages \
  -H "Content-Type: application/json" \
  -H "x-api-key: replace-with-long-random-secret" \
  -H "anthropic-version: 2023-06-01" \
  -d '{
    "model": "local",
    "max_tokens": 256,
    "messages": [{"role": "user", "content": "Write a minimal POSIX sh healthcheck."}]
  }' | jq -r '.content[0].text'
```

### Connecting External Coding Agents / Clients on Another Machine

**OpenAI-compatible client (e.g., OpenCode, Continue, Aider, OpenAI Python SDK):**
```bash
export OPENAI_API_BASE="http://<THEMIS_IP>:8080/v1"
export OPENAI_BASE_URL="http://<THEMIS_IP>:8080/v1"
export OPENAI_API_KEY="replace-with-long-random-secret"
```

**Anthropic-compatible client (e.g., Claude Code / Anthropic SDK):**
```bash
export ANTHROPIC_BASE_URL="http://<THEMIS_IP>:8080"
export ANTHROPIC_API_KEY="replace-with-long-random-secret"
```

---

## 5. Optional Ephemeral SSH (`ssh-toggle`)

OpenSSH is **off by default** (0 idle RAM). Host keys are generated into `/ram/etc/ssh/ssh_host_ed25519_key` on demand. You can either set an ephemeral session password in RAM (`passwd`, backed by `/ram/etc/shadow`) or store persistent SSH keys in `/data/ssh/authorized_keys`:

```sh
# One-time setup: add your SSH public key to /data/ssh/authorized_keys
rw-data
mkdir -p /data/ssh && chmod 0700 /data/ssh
echo "ssh-ed25519 AAAA... your-key-comment" >> /data/ssh/authorized_keys
chmod 0600 /data/ssh/authorized_keys
ro-data

# Toggle sshd anytime
ssh-toggle on
ssh-toggle status
ssh-toggle off
```

Connect from another machine:
```bash
ssh root@<THEMIS_IP>
```

Next: [03 — Downloading, Storing & Switching GGUF Models](03-switching-models.md)
