#!/usr/bin/env python3
"""Sync Kleaf build outputs into the device/rise kernel prebuilt tree.

Kleaf emits loadable modules as implicit outputs under bazel-bin/common/
kernel_riscv64_k3/ (one .ko per driver directory), not into the kernel source
tree.  The old ksync_prebuilt.py only scanned the source tree, so after a clean
build it copied nothing and left stale .ko in device/rise.  Same vermagic string
does NOT mean ABI compatibility: a .ko built for FLATMEM vs SPARSEMEM_VMEMMAP
passes the module loader's CRC check but crashes in e.g. mvx_mmu_destruct.

This helper syncs both the kernel body and every .ko used by the AOSP product:
  ramdisk/*.ko     -> vendor_boot ramdisk (BOARD_VENDOR_RAMDISK_KERNEL_MODULES)
  vendor_dlkm/*.ko -> vendor_dlkm partition
  system_dlkm/*.ko -> system_dlkm partition
plus any matching .ko in the legacy root of the prebuilt tree.  Hand-maintained
text lists (modules.load, *_modules_list, *.spacemit) are left untouched.
"""
import os
import shutil
import subprocess
import sys

BASE = "/home/roma/k3_android_17"
K = BASE + "/android-kernel-common"
WS = BASE + "/k3_kernel_ws"
BZ = WS + "/bazel-bin/common/kernel_riscv64_k3"
P = BASE + "/android/device/rise/spacemit/kernel/mainline"
ACTIVE_DIRS = ("ramdisk", "vendor_dlkm", "system_dlkm")

# Modules enabled by k3_defconfig for the M.2 Wi-Fi cards (Intel AX200/AX210
# and MediaTek MT7922/MT7925E), picked up by BOARD_VENDOR_KERNEL_MODULES'
# wildcard without committing prebuilt .ko blobs.
EXTRA_VENDOR_MODULES = (
    "iwlwifi.ko",
    "iwlmvm.ko",
    "mt76.ko",
    "mt76-connac-lib.ko",
    "mt792x-lib.ko",
    "mt7921-common.ko",
    "mt7921e.ko",
    "mt7925-common.ko",
    "mt7925e.ko",
)

WANTED_NAMES = (
    "Image", "Image.gz", "Image.lz4", "System.map",
    "modules.builtin", "modules.builtin.modinfo", "vmlinux.symvers",
)


def build_ko_index():
    idx = {}
    real_bz = os.path.realpath(BZ)
    for root, dirs, files in os.walk(real_bz):
        dirs[:] = [d for d in dirs if d not in ("unstripped", "sandbox_stash")]
        for f in files:
            if f.endswith(".ko"):
                idx.setdefault(f, []).append(os.path.join(root, f))
    return idx


def pick(rel, cands):
    if len(cands) == 1:
        return cands[0], None
    parts = rel.split("/")

    def score(path):
        pp = path.split("/")
        n = 0
        while n < min(len(pp), len(parts)) and pp[-1 - n] == parts[-1 - n]:
            n += 1
        return n

    ranked = sorted(cands, key=score, reverse=True)
    if score(ranked[0]) > score(ranked[1]):
        return ranked[0], None
    return None, cands


def main():
    if not os.path.isdir(BZ):
        print("[FATAL] no Kleaf output: " + BZ, file=sys.stderr)
        return 1
    idx = build_ko_index()
    print("Kleaf .ko indexed: %d names" % len(idx))
    if not idx:
        print("[FATAL] Kleaf produced no .ko; build //common:kernel_riscv64_k3 first",
              file=sys.stderr)
        return 1

    copied = []
    for name in WANTED_NAMES:
        src = os.path.join(BZ, name)
        dst = os.path.join(P, name)
        if os.path.isfile(src) and os.path.isfile(dst):
            shutil.copyfile(src, dst)
            copied.append(name)

    tracked = [x for x in subprocess.check_output(
        ["git", "ls-files", "*.ko"], cwd=P, text=True).splitlines() if x]
    active = [x for x in tracked if os.path.dirname(x) in ACTIVE_DIRS
              and os.path.isfile(os.path.join(P, x))]
    missing, ambiguous = [], []
    for rel in active:
        base = os.path.basename(rel)
        cands = idx.get(base, [])
        if not cands:
            missing.append(rel)
            continue
        src, amb = pick(rel, cands)
        if src is None:
            ambiguous.append((rel, amb))
            continue
        shutil.copyfile(src, os.path.join(P, rel))
        copied.append(rel)

    # Extra driver modules not in the tracked prebuilt manifest yet.
    for base in EXTRA_VENDOR_MODULES:
        cands = idx.get(base, [])
        if not cands:
            missing.append("vendor_dlkm/" + base)
            continue
        src, amb = pick("vendor_dlkm/" + base, cands)
        if src is None:
            ambiguous.append(("vendor_dlkm/" + base, amb))
            continue
        dst = os.path.join(P, "vendor_dlkm", base)
        if not os.path.isfile(dst) or open(src, "rb").read() != open(dst, "rb").read():
            shutil.copyfile(src, dst)
            copied.append("vendor_dlkm/" + base)

    # Also refresh matching legacy root .ko so nothing in the tree is stale.
    for rel in tracked:
        if os.path.dirname(rel) in ACTIVE_DIRS or not os.path.isfile(os.path.join(P, rel)):
            continue
        base = os.path.basename(rel)
        cands = idx.get(base, [])
        if not cands:
            continue
        src, amb = pick(rel, cands)
        if src is not None:
            shutil.copyfile(src, os.path.join(P, rel))
            copied.append(rel)

    print("synced: %d files (%d body, %d active .ko)" % (
        len(copied), len(WANTED_NAMES), len(active)))
    if missing:
        print("[FATAL] active .ko missing from Kleaf output (%d):" % len(missing))
        for m in missing:
            print("  " + m)
        return 1
    if ambiguous:
        print("[FATAL] ambiguous .ko (%d):" % len(ambiguous))
        for rel, c in ambiguous:
            print("  %s -> %s" % (rel, c))
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
