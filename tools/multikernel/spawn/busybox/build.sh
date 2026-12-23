#!/bin/bash
# Build a static riscv64 busybox from the official busybox.net release tarball
# and the config carried next to this script.  No binary or source tarball is
# tracked in git: fetch BUSYBOX_URL and verify BUSYBOX_SHA256 at build time.
# SPDX-License-Identifier: GPL-2.0
set -e
SRC=$(cd "$(dirname "$0")" && pwd)
OUT=$1
[ -n "$OUT" ] || { echo "usage: build.sh OUT [TARBALL]" >&2; exit 1; }
OUT=$(readlink -f "$OUT" 2>/dev/null || echo "$OUT")

BUSYBOX_VER=1.38.0
BUSYBOX_URL="https://busybox.net/downloads/busybox-$BUSYBOX_VER.tar.bz2"
BUSYBOX_SHA256=34f9ea6ff8636f2c9241153b9114eefa9e65674a45318ae1ef95bb5f31c53bb2
DL=${2:-$(dirname "$OUT")/dl/busybox-$BUSYBOX_VER.tar.bz2}
CROSS_COMPILE=${CROSS_COMPILE:-riscv64-linux-gnu-}

mkdir -p "$(dirname "$DL")"
if [ ! -f "$DL" ] || ! sha256sum -c --status <(echo "$BUSYBOX_SHA256  $DL") 2>/dev/null; then
  echo "downloading $BUSYBOX_URL"
  ok=0
  for i in 1 2 3; do
    rm -f "$DL"
    curl -fsSL --retry 5 --retry-delay 2 --connect-timeout 20 -o "$DL" "$BUSYBOX_URL" && { ok=1; break; }
    sleep 2
  done
  [ "$ok" = 1 ]
fi
echo "$BUSYBOX_SHA256  $DL" | sha256sum -c -

bld=/tmp/bbbuild
rm -rf "$bld" && mkdir -p "$bld"
cd "$bld"
tar xf "$DL"
cd "busybox-$BUSYBOX_VER"
cp "$SRC/busybox.config" .config
make -j"$(nproc)" CROSS_COMPILE="$CROSS_COMPILE" >/dev/null
file busybox
cp busybox "$OUT"
echo "busybox -> $OUT"
