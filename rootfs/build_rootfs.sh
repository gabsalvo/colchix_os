#!/usr/bin/env bash
# SKYLAKE-LLM-840G3 — Ultra-Lean Alpine/musl Rootfs Builder
# Populates build/rootfs cleanly via alpine container + apk --root (zero losetup / zero host mount).
set -euo pipefail

REPO_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
ALPINE_VERSION="${ALPINE_VERSION:-3.23}"
INFERENCE_DIR="${INFERENCE_DIR:-$REPO_ROOT/build/inference}"
SPLASH_DIR="${SPLASH_DIR:-$REPO_ROOT/build/splash}"
ROOTFS_DIR="${ROOTFS_DIR:-$REPO_ROOT/build/rootfs}"
OVERLAY_DIR="$REPO_ROOT/rootfs/overlay"

if [[ ! -x "$INFERENCE_DIR/llama-server" || ! -x "$INFERENCE_DIR/llama-cli" ]]; then
    echo "[rootfs] ERROR: Compiled llama-server / llama-cli not found in $INFERENCE_DIR!" >&2
    exit 1
fi
if [[ ! -x "$SPLASH_DIR/colchix-splash" ]]; then
    echo "[rootfs] ERROR: Compiled colchix-splash not found in $SPLASH_DIR!" >&2
    exit 1
fi

sudo rm -rf "$ROOTFS_DIR"
mkdir -p "$ROOTFS_DIR"

echo "[rootfs] Building Alpine ${ALPINE_VERSION} musl rootfs in $ROOTFS_DIR ..."

docker run --rm \
    -v "$ROOTFS_DIR:/rootfs" \
    -v "$OVERLAY_DIR:/overlay:ro" \
    -v "$INFERENCE_DIR:/inference:ro" \
    -v "$SPLASH_DIR:/splash:ro" \
    "alpine:${ALPINE_VERSION}" \
    sh -eu -c '
        mkdir -p /rootfs/etc/apk /rootfs/dev /rootfs/proc /rootfs/sys /rootfs/ram /rootfs/data
        cp -a /etc/apk/keys /rootfs/etc/apk/keys
        cp /etc/apk/repositories /rootfs/etc/apk/repositories

        apk --root /rootfs --initdb --no-cache add \
            alpine-baselayout \
            alpine-keys \
            busybox \
            busybox-binsh \
            kbd-bkeymaps \
            musl \
            libstdc++ \
            libgcc \
            libgomp \
            ca-certificates \
            python3 \
            python3-dev \
            py3-pip \
            cython \
            git \
            build-base \
            linux-headers \
            cmake \
            samurai \
            pkgconf \
            nano \
            micro \
            gpm \
            tmux \
            htop \
            less \
            diffutils \
            patch \
            rsync \
            tar \
            gzip \
            xz \
            unzip \
            zip \
            sqlite \
            strace \
            file \
            curl \
            jq \
            openssl \
            openssh-server \
            openssh-client \
            openssh-keygen \
            iwd \
            iw \
            wpa_supplicant \
            dbus \
            dhcpcd \
            util-linux \
            util-linux-misc \
            sfdisk \
            e2fsprogs \
            e2fsprogs-extra

        # Guarantee privilege-separation system users/groups exist inside /rootfs
        chroot /rootfs /bin/sh -eu -c '\''
            grep -q "^messagebus:" /etc/group  || addgroup -S messagebus
            grep -q "^messagebus:" /etc/passwd || adduser -S -D -H -h /run/dbus -s /sbin/nologin -G messagebus messagebus
            grep -q "^sshd:" /etc/group        || addgroup -S sshd
            grep -q "^sshd:" /etc/passwd       || adduser -S -D -H -h /var/empty -s /sbin/nologin -G sshd sshd
            grep -q "^dhcpcd:" /etc/group      || addgroup -S dhcpcd
            grep -q "^dhcpcd:" /etc/passwd     || adduser -S -D -H -h /var/lib/dhcpcd -s /sbin/nologin -G dhcpcd dhcpcd
        '\''

        # Generate CA bundle while /tmp still exists inside /rootfs
        chroot /rootfs /usr/sbin/update-ca-certificates 2>/dev/null || true

        # Install Skylake-tuned llama.cpp binaries and Colchix AI framebuffer splash
        mkdir -p /rootfs/usr/local/bin /rootfs/usr/local/sbin
        install -m 0755 -o 0 -g 0 /inference/llama-server /rootfs/usr/local/bin/llama-server
        install -m 0755 -o 0 -g 0 /inference/llama-cli /rootfs/usr/local/bin/llama-cli
        install -m 0755 -o 0 -g 0 /splash/colchix-splash /rootfs/usr/local/bin/colchix-splash

        # Copy custom overlay (/sbin/init, skylake-tune.sh, /etc configs, helper CLIs) as root:root
        cp -r /overlay/. /rootfs/
        chown -R 0:0 \
            /rootfs/sbin/init \
            /rootfs/usr/local \
            /rootfs/etc/profile \
            /rootfs/etc/hosts \
            /rootfs/etc/hostname \
            /rootfs/etc/dhcpcd.exit-hook \
            /rootfs/etc/colchix \
            /rootfs/etc/iwd \
            /rootfs/etc/ssh \
            /rootfs/usr/bin/colchix-info \
            /rootfs/usr/bin/chat \
            /rootfs/usr/bin/rw-data \
            /rootfs/usr/bin/ro-data \
            /rootfs/usr/bin/wifi-connect \
            /rootfs/usr/bin/fetch-model \
            /rootfs/usr/bin/use-model \
            /rootfs/usr/bin/start-llm \
            /rootfs/usr/bin/export-ram \
            /rootfs/usr/bin/flash-to-ssd \
            /rootfs/usr/bin/ssh-toggle \
            /rootfs/usr/bin/set-keymap

        # Enforce executable permissions on init, tuning script, and all helper CLIs
        chmod 0644 /rootfs/etc/dhcpcd.exit-hook /rootfs/etc/colchix/boot.sh.example
        chmod 0755 \
            /rootfs/sbin/init \
            /rootfs/usr/local/sbin/skylake-tune.sh \
            /rootfs/usr/bin/colchix-info \
            /rootfs/usr/bin/chat \
            /rootfs/usr/bin/rw-data \
            /rootfs/usr/bin/ro-data \
            /rootfs/usr/bin/wifi-connect \
            /rootfs/usr/bin/fetch-model \
            /rootfs/usr/bin/use-model \
            /rootfs/usr/bin/start-llm \
            /rootfs/usr/bin/export-ram \
            /rootfs/usr/bin/flash-to-ssd \
            /rootfs/usr/bin/ssh-toggle \
            /rootfs/usr/bin/set-keymap
        ln -snf colchix-info /rootfs/usr/bin/colchix

        # Strip apk cache/docs/manpages to keep ROOT_RO lean
        rm -rf \
            /rootfs/usr/share/man \
            /rootfs/usr/share/doc \
            /rootfs/usr/share/info \
            /rootfs/var/cache/apk/*

        # Preserve read-only passwd & shadow templates so 'passwd' works cleanly in /ram/etc
        cp /rootfs/etc/passwd /rootfs/etc/passwd.ro
        cp /rootfs/etc/shadow /rootfs/etc/shadow.ro
        chmod 0644 /rootfs/etc/passwd.ro
        chmod 0640 /rootfs/etc/shadow.ro

        # Replace writable directories/files with symlinks into 384M tmpfs /ram
        rm -rf \
            /rootfs/tmp \
            /rootfs/var \
            /rootfs/run \
            /rootfs/root \
            /rootfs/etc/fstab \
            /rootfs/etc/resolv.conf \
            /rootfs/etc/machine-id \
            /rootfs/etc/passwd \
            /rootfs/etc/shadow \
            /rootfs/etc/mtab

        ln -snf /ram/tmp /rootfs/tmp
        ln -snf /ram/var /rootfs/var
        ln -snf /ram/run /rootfs/run
        ln -snf /ram/root /rootfs/root
        ln -snf /ram/etc/fstab /rootfs/etc/fstab
        ln -snf /ram/etc/resolv.conf /rootfs/etc/resolv.conf
        ln -snf /ram/etc/machine-id /rootfs/etc/machine-id
        ln -snf /ram/etc/passwd /rootfs/etc/passwd
        ln -snf /ram/etc/shadow /rootfs/etc/shadow
        ln -snf /proc/mounts /rootfs/etc/mtab

        # Ensure essential mountpoints exist and have root:root ownership
        mkdir -p /rootfs/proc /rootfs/sys /rootfs/dev /rootfs/ram /rootfs/data
        chown 0:0 /rootfs /rootfs/sbin/init /rootfs/proc /rootfs/sys /rootfs/dev /rootfs/ram /rootfs/data

        # Verify required commands and runtime libraries exist inside rootfs
        echo "[rootfs] Verifying installed tools inside rootfs..."
        for bin in \
            /sbin/init \
            /bin/sh \
            /bin/busybox \
            /usr/local/bin/llama-server \
            /usr/local/bin/llama-cli \
            /usr/local/bin/colchix-splash \
            /usr/bin/python3 \
            /usr/bin/python3-config \
            /usr/bin/cython \
            /usr/bin/git \
            /usr/bin/gcc \
            /usr/bin/g++ \
            /usr/bin/make \
            /usr/bin/cmake \
            /usr/bin/samu \
            /usr/bin/nano \
            /usr/bin/micro \
            /usr/sbin/gpm \
            /usr/bin/tmux \
            /usr/bin/htop \
            /usr/bin/sqlite3 \
            /usr/bin/curl \
            /usr/bin/jq \
            /usr/bin/openssl \
            /usr/sbin/sshd \
            /usr/bin/iwctl \
            /usr/sbin/wpa_supplicant \
            /usr/sbin/iw \
            /usr/bin/colchix \
            /sbin/dhcpcd \
            /usr/bin/taskset \
            /sbin/blkid \
            /sbin/sfdisk \
            /sbin/e2fsck \
            /usr/sbin/resize2fs
        do
            if [ ! -e "/rootfs$bin" ]; then
                # Check alternate sbin/bin locations on Alpine usr-merge / classic layout
                name="$(basename "$bin")"
                if ! find /rootfs/bin /rootfs/sbin /rootfs/usr/bin /rootfs/usr/sbin /rootfs/usr/local/bin -maxdepth 1 -name "$name" 2>/dev/null | grep -q .; then
                    echo "[rootfs] ERROR: Required binary '\''$name'\'' missing from rootfs!" >&2
                    exit 1
                fi
            fi
        done

        # Verify Italian default console keymap exists
        if [ ! -r /rootfs/usr/share/bkeymaps/it/it.bmap.gz ]; then
            echo "[rootfs] ERROR: Italian keymap /usr/share/bkeymaps/it/it.bmap.gz missing!" >&2
            exit 1
        fi

        echo "[rootfs] Verifying llama-server shared library resolution inside rootfs chroot:"
        chroot /rootfs /usr/bin/ldd /usr/local/bin/llama-server || true
        chroot /rootfs /usr/bin/ldd /usr/local/bin/llama-cli || true

        # Verify util-linux setsid supports -w (--wait) and -c (--ctty)
        SETSID_HELP="$(chroot /rootfs /usr/bin/setsid --help 2>&1 || true)"
        echo "$SETSID_HELP" | head -n 10
        if ! echo "$SETSID_HELP" | grep -q -- "--wait"; then
            echo "[rootfs] ERROR: setsid does not support --wait (-w)!" >&2
            exit 1
        fi
        if ! echo "$SETSID_HELP" | grep -q -- "--ctty"; then
            echo "[rootfs] ERROR: setsid does not support --ctty (-c)!" >&2
            exit 1
        fi

        echo "[rootfs] Rootfs total size: $(du -sh /rootfs | cut -f1)"
    '

echo "[rootfs] Successfully built Alpine/musl rootfs at $ROOTFS_DIR"
