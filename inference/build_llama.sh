#!/usr/bin/env bash
# SKYLAKE-LLM-840G3 — Skylake-Tuned llama.cpp Builder (Alpine/musl ABI)
# Compiles llama-server and llama-cli with strict Skylake AVX2+FMA3+F16C+BMI2 flags (NO AVX-512, NO -march=native).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
OUT_DIR="${OUT_DIR:-$REPO_ROOT/build/inference}"
WORK_DIR="${WORK_DIR:-$REPO_ROOT/build/work-llama}"
ALPINE_VERSION="${ALPINE_VERSION:-3.23}"
LLAMA_REPO="${LLAMA_REPO:-https://github.com/ggml-org/llama.cpp.git}"
LLAMA_REF="${LLAMA_REF:-master}"
FORCE_LLAMA_REBUILD="${FORCE_LLAMA_REBUILD:-0}"

mkdir -p "$OUT_DIR"

if [[ "$FORCE_LLAMA_REBUILD" != "1" && -x "$OUT_DIR/llama-server" && -x "$OUT_DIR/llama-cli" ]]; then
    echo "[llama] Cached binaries found in $OUT_DIR. Skipping build."
    ls -lh "$OUT_DIR/llama-server" "$OUT_DIR/llama-cli"
    exit 0
fi

rm -rf "$WORK_DIR"
mkdir -p "$WORK_DIR/src" "$WORK_DIR/out"

echo "[llama] Fetching llama.cpp ($LLAMA_REPO @ $LLAMA_REF)..."
git -C "$WORK_DIR/src" init -q
git -C "$WORK_DIR/src" remote add origin "$LLAMA_REPO"
git -C "$WORK_DIR/src" fetch --depth 1 origin "$LLAMA_REF"
git -C "$WORK_DIR/src" checkout -q FETCH_HEAD
RESOLVED_SHA="$(git -C "$WORK_DIR/src" rev-parse --short HEAD)"
echo "[llama] Checked out commit: $RESOLVED_SHA"

echo "[llama] Building inside alpine:${ALPINE_VERSION} container for exact musl rootfs ABI..."
docker run --rm \
    -v "$WORK_DIR/src:/src:ro" \
    -v "$WORK_DIR/out:/out" \
    -e "HOST_UID=$(id -u)" \
    -e "HOST_GID=$(id -g)" \
    "alpine:${ALPINE_VERSION}" \
    sh -eu -c '
        apk add --no-cache \
            build-base \
            cmake \
            ninja \
            binutils \
            linux-headers \
            ca-certificates \
            curl \
            python3 \
            git

        mkdir -p /tmp/build
        SKYLAKE_FLAGS="-O3 -march=skylake -mtune=skylake -mavx2 -mfma -mf16c -mno-avx512f -flto=auto -fno-finite-math-only -U_FORTIFY_SOURCE -D_FORTIFY_SOURCE=0"

        cmake -S /src -B /tmp/build -G Ninja \
            -DCMAKE_BUILD_TYPE=Release \
            -DCMAKE_C_FLAGS="$SKYLAKE_FLAGS" \
            -DCMAKE_CXX_FLAGS="$SKYLAKE_FLAGS" \
            -DCMAKE_EXE_LINKER_FLAGS="-flto=auto" \
            -DCMAKE_AR=/usr/bin/gcc-ar \
            -DCMAKE_RANLIB=/usr/bin/gcc-ranlib \
            -DBUILD_SHARED_LIBS=OFF \
            -DGGML_NATIVE=OFF \
            -DGGML_SSE42=ON \
            -DGGML_AVX=ON \
            -DGGML_AVX2=ON \
            -DGGML_AVX_VNNI=OFF \
            -DGGML_FMA=ON \
            -DGGML_F16C=ON \
            -DGGML_BMI2=ON \
            -DGGML_AVX512=OFF \
            -DGGML_AVX512_VBMI=OFF \
            -DGGML_AVX512_VNNI=OFF \
            -DGGML_AVX512_BF16=OFF \
            -DGGML_LTO=ON \
            -DLLAMA_OPENSSL=OFF \
            -DLLAMA_BUILD_TESTS=OFF \
            -DLLAMA_BUILD_EXAMPLES=OFF \
            -DLLAMA_BUILD_SERVER=ON \
            -DLLAMA_BUILD_TOOLS=ON \
            -DLLAMA_USE_PREBUILT_UI=ON \
            -DLLAMA_CONNECT=OFF

        cmake --build /tmp/build --target llama-server llama-cli -j"$(nproc)"

        cp /tmp/build/bin/llama-server /out/llama-server
        cp /tmp/build/bin/llama-cli /out/llama-cli
        strip --strip-unneeded /out/llama-server /out/llama-cli

        echo "[llama] Verifying musl dynamic library dependencies:"
        ldd /out/llama-server
        ldd /out/llama-cli

        echo "[llama] Verifying zero AVX-512 (zmm) instructions in compiled binaries:"
        for bin in /out/llama-server /out/llama-cli; do
            ZMM_COUNT="$(objdump -d "$bin" | grep -cE "\bzmm[0-9]+\b" || true)"
            if [ "$ZMM_COUNT" -gt 0 ]; then
                echo "[llama] ERROR: Detected $ZMM_COUNT AVX-512 (zmm) instruction(s) in $bin!" >&2
                exit 1
            fi
        done
        echo "[llama] Confirmed: 0 AVX-512 instructions in llama-server and llama-cli."

        chown "$HOST_UID:$HOST_GID" /out/llama-server /out/llama-cli
        chmod 0755 /out/llama-server /out/llama-cli
    '

cp "$WORK_DIR/out/llama-server" "$OUT_DIR/llama-server"
cp "$WORK_DIR/out/llama-cli" "$OUT_DIR/llama-cli"
echo "$RESOLVED_SHA" > "$OUT_DIR/llama.commit"

ls -lh "$OUT_DIR/llama-server" "$OUT_DIR/llama-cli"

# Prune source and build work directory to save runner disk space
rm -rf "$WORK_DIR"
echo "[llama] Pruned llama.cpp build work directory ($WORK_DIR)."
