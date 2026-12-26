#!/usr/bin/env bash
# Download QEMU 6.2.0 and copy the TiVo Series 1 overlay files into it.
# Usage: tools/setup_qemu.sh [DEST_DIR]
set -euo pipefail

REPO="$(cd "$(dirname "$0")/.." && pwd)"
DEST="${1:-$REPO/qemu/qemu-6.2.0}"
TARBALL="${QEMU_TARBALL:-$REPO/qemu/qemu-6.2.0.tar.xz}"
URL="https://download.qemu.org/qemu-6.2.0.tar.xz"

if [ ! -d "$DEST" ]; then
    if [ ! -f "$TARBALL" ]; then
        echo "Downloading QEMU 6.2.0 from $URL"
        if ! curl -fL --retry 3 -o "$TARBALL.part" "$URL"; then
            rm -f "$TARBALL.part"
            echo "Download failed." >&2
            exit 1
        fi
        mv "$TARBALL.part" "$TARBALL"
    fi
    echo "Checking archive..."
    if ! xz -t "$TARBALL"; then
        echo "Archive is damaged: $TARBALL" >&2
        echo "Delete it and run this script again." >&2
        exit 1
    fi
    PARENT="$(dirname "$DEST")"
    BASE="$(basename "$DEST")"
    mkdir -p "$PARENT"
    echo "Extracting QEMU 6.2.0..."
    tar -xJf "$TARBALL" -C "$PARENT"
    if [ "$BASE" != "qemu-6.2.0" ]; then
        if [ -e "$DEST" ]; then
            echo "Destination already exists: $DEST" >&2
            exit 1
        fi
        mv "$PARENT/qemu-6.2.0" "$DEST"
    fi
else
    echo "QEMU source already exists: $DEST"
fi

echo "Copying TiVo overlay files..."
cp -a "$REPO/qemu/overlay/." "$DEST/"

cat <<EOF
Source is ready at:
  $DEST

Build it with:
  cd "$DEST"
  mkdir -p build && cd build
  ../configure --target-list=ppc-softmmu --disable-docs --disable-werror \\
    --disable-gtk --disable-sdl --disable-vnc --disable-curses \\
    --disable-slirp --disable-opengl --disable-spice
  ninja qemu-system-ppc qemu-img

On Windows MSYS2, build qemu-system-ppc.exe and qemu-img.exe instead.
See docs/BUILD.md for details.
EOF
