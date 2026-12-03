#!/usr/bin/env bash
# COLCHIX AI — Skylake-Tuned Framebuffer Boot Splash Builder (Alpine/musl ABI)
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/build/splash}"
ALPINE_VERSION="${ALPINE_VERSION:-3.23}"
SRC_DIR="$REPO_ROOT/splash"

mkdir -p "$OUT_DIR"

echo "[splash] Building colchix-splash inside alpine:${ALPINE_VERSION} (Skylake AVX2+FMA3, no AVX-512)..."
docker run --rm \
    -v "$SRC_DIR:/src:ro" \
    -v "$OUT_DIR:/out" \
    -e "HOST_UID=$(id -u)" \
    -e "HOST_GID=$(id -g)" \
    "alpine:${ALPINE_VERSION}" \
    sh -eu -c '
        apk add --no-cache build-base binutils linux-headers
        gcc -O3 -march=skylake -mtune=skylake -mavx2 -mfma -mf16c -mno-avx512f \
            -flto=auto -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0 \
            -Wall -Wextra \
            /src/colchix_splash.c -lm -o /out/colchix-splash
        strip --strip-unneeded /out/colchix-splash

        ZMM_COUNT="$(objdump -d /out/colchix-splash | grep -cE "\bzmm[0-9]+\b" || true)"
        if [ "$ZMM_COUNT" -gt 0 ]; then
            echo "[splash] ERROR: Detected $ZMM_COUNT AVX-512 (zmm) instruction(s) in colchix-splash!" >&2
            exit 1
        fi
        echo "[splash] Verified 0 AVX-512 instructions in colchix-splash."
        ldd /out/colchix-splash

        chown "$HOST_UID:$HOST_GID" /out/colchix-splash
        chmod 0755 /out/colchix-splash
    '

ls -lh "$OUT_DIR/colchix-splash"
