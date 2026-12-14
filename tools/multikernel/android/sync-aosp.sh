#!/bin/sh
# SPDX-License-Identifier: GPL-2.0
#
# Refresh the Android tree's copy of the host tools.
#
# Soong cannot compile sources that live outside its own source tree, so
# device/rise/common/multikernel carries a copy of mkfb.c, mkbridge.c,
# mkdump.c, mkkey.c and mkfb_shared.h plus an Android.bp that builds them
# into /vendor/bin.  Run this after changing any of them here, then rebuild:
#
#	make -C tools/multikernel android
#
# or, by hand, from the Android tree:
#
#	m mkfb mkbridge mkdump mkkey
#
# mkfbfeed is not part of that copy: it only ever runs inside the spawn
# instance and stays in the initramfs.
#
# Usage: android/sync-aosp.sh [destination]

set -eu

here=$(cd "$(dirname "$0")/.." && pwd)
dest=${1:-$HOME/k3_android_17/android/device/rise/common/multikernel}

[ -d "$dest" ] || {
	echo "error: $dest does not exist" >&2
	echo "       pass the AOSP multikernel directory as the first argument" >&2
	exit 1
}

for f in mkfb.c mkbridge.c mkdump.c mkkey.c mkfb_shared.h; do
	cp "$here/$f" "$dest/$f"
	cmp -s "$here/$f" "$dest/$f" || {
		echo "error: $f did not copy cleanly" >&2
		exit 1
	}
done

echo "synced mkfb.c mkbridge.c mkdump.c mkkey.c mkfb_shared.h to $dest"
