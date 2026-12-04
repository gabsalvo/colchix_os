# 03 — Downloading, Storing & Switching GGUF Models

All models live on Partition 3 (`/data/models/`). After running `flash-to-ssd`, `/data` provides **~248 GiB** of persistent storage while staying mounted `ro,noatime` during normal inference.

---

## 1. Downloading Models with `fetch-model`

`fetch-model` automatically:
1. Remounts `/data` read-write.
2. Downloads resumably (`curl -fL -C -` with Python `urllib` range fallback) to `/data/models/<name>.part`.
3. Verifies the 4-byte `GGUF` magic header (`47 47 55 46`) before activating.
4. Atomically moves the file into `/data/models/<name>`, updates `/data/models/active.gguf`, syncs, and remounts `/data` read-only (guaranteed via `trap` even on `Ctrl+C` or error).

### Built-In 16 GB Skylake Presets (All Open / No `HF_TOKEN` Required)

Colchix OS ships with **`smollm2-135m`** (`SmolLM2-135M-Instruct-Q4_0`, 88 MiB) pre-installed as `/data/models/active.gguf` so `chat` and `start-llm` work immediately offline on first boot. Pull any larger 16 GB Skylake model anytime with `fetch-model`:

```sh
# List all curated presets
fetch-model --list-presets

# Download any single preset (automatically becomes active.gguf)
fetch-model --preset flint40b
fetch-model --preset qwen36-35b
fetch-model --preset qwen38-27b
fetch-model --preset qwen38-27b-heretic
fetch-model --preset gemma4-12b

# Download all 4 core presets sequentially (~41 GiB total; sets flint40b active)
fetch-model --preset all
```

| Preset | Repository & File | Active / Total | Size | Best Use Case |
| --- | --- | --- | --- | --- |
| `smollm2-135m` | `bartowski/SmolLM2-135M-Instruct-GGUF` :: `...-Q4_0.gguf` | 135M Dense | 88 MiB | Pre-installed offline starter & CI verification model |
| `flint40b` | `mradermacher/Flint-40B-A2.5B-abliterated-i1-GGUF` :: `....i1-IQ2_S.gguf` | 2.5B / 40B MoE | 11.1 GiB | Fast MoE speed + quality on i5-6200U |
| `qwen36-35b` | `HauhauCS/Qwen3.6-35B-A3B-Uncensored-HauhauCS-Aggressive` :: `...-IQ2_M.gguf` | 3B / 35B MoE | 10.9 GiB | Fast MoE decode with ~5 GiB RAM left for long contexts |
| `qwen38-27b` | `HauhauCS/Qwen3.8-27B-Uncensored-HauhauCS-Aggressive-MTP-GGUF` :: `...-IQ3_M.gguf` | 27B dense | 11.9 GiB | Deep reasoning & planning (~1.5–2 tok/s on DDR4) |
| `qwen38-27b-heretic` | `0bserverx/Qwen3.8-27B-Heretic-Abliterated-Uncensored-GGUF` :: `RVN-Q3_K_M.gguf` | 27B dense | 12.4 GiB | Double-refined Heretic/RVN abliterated variant |
| `gemma4-12b` | `HauhauCS/Gemma4-12B-QAT-Uncensored-HauhauCS-Balanced` :: `...-Q4_K_M.gguf` | 12B dense QAT | 6.9 GiB | Clean full Q4 precision with ~9 GiB free for huge contexts |

### Pulling Any Hugging Face Repo or Direct URL

```sh
# Format: fetch-model <org/repo> <filename> [optional_output_name]
fetch-model Qwen/Qwen2.5-3B-Instruct-GGUF qwen2.5-3b-instruct-q4_k_m.gguf
fetch-model Qwen/Qwen2.5-7B-Instruct-GGUF qwen2.5-7b-instruct-q4_k_m.gguf qwen7b.gguf

# Direct URL
fetch-model https://huggingface.co/Qwen/Qwen2.5-3B-Instruct-GGUF/resolve/main/qwen2.5-3b-instruct-q4_k_m.gguf

# Gated or private Hugging Face repos (see section below)
HF_TOKEN="hf_your_token_here" fetch-model org/private-repo model-q4_k_m.gguf
```

### Downloading Gated or Private Hugging Face Models (`HF_TOKEN`)
All built-in `--preset` models above are **open / ungated** (verified HTTP 200 in CI, no account or token required).

Some third-party Hugging Face repos (for example `orcarouter/Flint-abliterated-GGUF` or `orcarouter/Qwen3.8-27B-Uncensored-GGUF`, or official gated Meta/Google repos) require accepting their access prompt on Hugging Face and passing an access token—otherwise `curl` exits with **`HTTP 401`** or **`HTTP 403`**:

1. Log in to [huggingface.co](https://huggingface.co) and click **Agree / Request Access** on the model repository page.
2. Create a **Read**-only access token at `https://huggingface.co/settings/tokens` (starts with `hf_...`).
3. Pass it inline via `HF_TOKEN` (never written to disk—stays only in RAM for that command):

```sh
# Example: pull a gated orcarouter mixed quant with your read-only HF token
HF_TOKEN="hf_your_read_token" fetch-model \
  orcarouter/Flint-abliterated-GGUF \
  Flint-abliterated-Mix-12G.gguf \
  flint-40b-mix-12g.gguf

# Or export once for the current ephemeral shell session (vanishes on reboot)
export HF_TOKEN="hf_your_read_token"
fetch-model orcarouter/Qwen3.8-27B-Uncensored-GGUF Qwen3.8-27B-Uncensored-Q3_K_M.gguf
```

### Resuming Interrupted Downloads
If Wi-Fi drops or you press `Ctrl+C`, simply run the **exact same `fetch-model` command** again. It automatically resumes from `/data/models/<output_name>.part` via HTTP `Range` (`curl -C -`).

---

## 2. Storing & Switching Between Multiple Models

### Method A — Switch the Default `active.gguf` Symlink (`use-model`)
```sh
# List installed GGUF files and see which one is currently active
use-model

# Point /data/models/active.gguf to another installed model using preset alias or filename
use-model gemma4-12b
use-model flint40b
use-model gemma4-12b-qat-uncensored-q4_k_m.gguf

# Launch the newly active model
start-llm --lan
```

### Method B — Override Per-Run with `--model` (Zero Disk Writes)
```sh
start-llm --lan --model /data/models/qwen3.8-27b-uncensored-q3_k_m.gguf --ctx 8192
```

### Deleting Old Models
```sh
rw-data
rm -f /data/models/unused-model.gguf
ro-data
```

---

## 3. Practical 16 GB RAM Sizing Guide (Zero Swap!)

Colchix OS intentionally disables swap (`CONFIG_SWAP=n`) so inference never silently degrades to 0.05 tok/s SSD thrashing. That means **Model weights + Quantized KV cache (`q8_0`/`q4_0`) + Compute buffers + OS (~24 MB) + `/ram` usage** must fit cleanly inside **16.0 GiB** (`~15.6 GiB` kernel-visible RAM).

`start-llm` already uses quantized KV cache (`--cache-type-k q8_0 --cache-type-v q4_0 --flash-attn on`), which cuts KV memory by **~60%** compared to FP16 KV cache.

| GGUF File Size | Free RAM Left (of ~15.6 GiB) | Safe Starting `--ctx` | Max Practical `--ctx` (single slot) | Notes |
| --- | --- | --- | --- | --- |
| **~6–7 GiB** (e.g., `gemma4-12b`) | ~8.5 GiB | `--ctx 32768` | `65536–131072` | Massive headroom for large logs & codebases |
| **~9–11 GiB** (e.g., `flint40b`, `qwen36-35b`) | ~4.5–6.5 GiB | `--ctx 16384` | `32768–65536` | MoE architectures with GQA/linear attention have small KV per token |
| **~12–13 GiB** (e.g., `qwen38-27b`) | ~2.5–3.5 GiB | `--ctx 8192` | `16384` (use `-- --parallel 1`) | Keep `/ram` clean and use single slot to prevent OOM kill |
| **> 14 GiB** | < 1.5 GiB | Not recommended | `--ctx 2048–4096` | High risk of kernel OOM killer during prompt prefill |

> **Tip:** If you increase `--ctx` and see `Killed` (kernel OOM), halve `--ctx` and pass `-- --parallel 1` so `llama-server` allocates only one KV slot instead of splitting context across multiple slots.

Next: [04 — Adding Custom CLI Tools, Python Packages & Local Agents](04-installing-tools-and-agents.md)
