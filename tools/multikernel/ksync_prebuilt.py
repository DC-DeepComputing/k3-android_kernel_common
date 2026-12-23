#!/usr/bin/env python3
"""Refresh the tracked kernel prebuilts under device/rise from a kernel build.

Only build outputs are copied; hand-maintained text lists (modules.load,
*_modules_list, *.spacemit) are left untouched.  Files are matched by
basename, which is how the vendor tree was assembled; ambiguous matches are
reported instead of guessed.
"""
import os
import shutil
import subprocess
import sys

K = "/home/roma/k3_android_17/android-kernel-common"
P = "/home/roma/k3_android_17/android/device/rise/spacemit/kernel/mainline"

WANTED = (".ko", ".dtb")
WANTED_NAMES = {
    "Image", "Image.gz", "vmlinux", "System.map",
    "modules.builtin", "modules.builtin.modinfo", "vmlinux.symvers",
}
SKIP_SUFFIX = (".load", "_list", ".spacemit", ".modules.load")


def wanted(name):
    if name.endswith(SKIP_SUFFIX):
        return False
    return name.endswith(WANTED) or name in WANTED_NAMES


def build_index():
    idx = {}
    for root, dirs, files in os.walk(K):
        dirs[:] = [d for d in dirs if d not in (".git", "Documentation")]
        for f in files:
            if not wanted(f):
                continue
            idx.setdefault(f, []).append(os.path.join(root, f))
    return idx


def tracked(rel):
    out = subprocess.check_output(
        ["git", "ls-files", rel], cwd=P, text=True)
    return [x for x in out.splitlines() if x]


def pick(rel, cands):
    if len(cands) == 1:
        return cands[0], None
    # prefer the candidate sharing the longest path suffix with the prebuilt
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
    idx = build_index()
    print("kernel artifacts indexed: %d names" % len(idx))
    copied, missing, ambiguous = 0, [], []
    for rel in tracked("."):
        base = os.path.basename(rel)
        if not wanted(base):
            continue
        cands = idx.get(base, [])
        if not cands:
            missing.append(rel)
            continue
        src, amb = pick(rel, cands)
        if src is None:
            ambiguous.append((rel, amb))
            continue
        shutil.copyfile(src, os.path.join(P, rel))
        copied += 1

    print("copied: %d" % copied)
    if missing:
        print("missing in build tree (%d):" % len(missing))
        for m in missing:
            print("  " + m)
    if ambiguous:
        print("ambiguous (%d):" % len(ambiguous))
        for rel, c in ambiguous:
            print("  %s -> %s" % (rel, c))

    st = subprocess.check_output(
        ["git", "status", "--porcelain", "."], cwd=P, text=True)
    print("--- git status (%d files) ---" % len(st.splitlines()))
    print(st[:4000])
    return 0 if not (missing or ambiguous) else 1


if __name__ == "__main__":
    sys.exit(main())
