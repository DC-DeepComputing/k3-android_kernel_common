#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0
"""Pack a directory into a gzipped newc cpio (initramfs), without cpio(1)."""
import gzip
import os
import stat
import sys

S_IFDIR = stat.S_IFDIR
S_IFREG = stat.S_IFREG
S_IFLNK = stat.S_IFLNK


def pad4(n):
    return (4 - (n % 4)) % 4


class Packer:
    def __init__(self, out):
        self.out = out
        self.ino = 1

    def header(self, name, mode, size, nlink, rdev=0):
        namez = name.encode() + b"\0"
        fields = [
            self.ino, mode, 0, 0, nlink, 0, size,
            (rdev >> 8) & 0xFF, rdev & 0xFF, (rdev >> 8) & 0xFF, rdev & 0xFF,
            len(namez), 0,
        ]
        self.ino += 1
        hdr = b"070701" + b"".join(b"%08X" % f for f in fields)
        self.out.write(hdr)
        self.out.write(namez)
        self.out.write(b"\0" * pad4(len(hdr) + len(namez)))

    def data(self, buf):
        self.out.write(buf)
        self.out.write(b"\0" * pad4(len(buf)))

    def dir(self, name, mode):
        self.header(name, S_IFDIR | (mode & 0o7777), 0, 2)

    def file(self, name, path, mode):
        with open(path, "rb") as f:
            buf = f.read()
        self.header(name, S_IFREG | (mode & 0o7777), len(buf), 1)
        self.data(buf)

    def symlink(self, name, target):
        buf = target.encode()
        self.header(name, S_IFLNK | 0o777, len(buf), 1)
        self.data(buf)

    def trailer(self):
        self.header("TRAILER!!!", 0, 0, 1)


def main():
    src, dst = sys.argv[1], sys.argv[2]
    dirs, files, links = [], [], []
    for root, dnames, fnames in os.walk(src):
        dnames.sort()
        for d in dnames:
            p = os.path.join(root, d)
            rel = "./" + os.path.relpath(p, src)
            dirs.append((rel, p))
        for f in sorted(fnames):
            p = os.path.join(root, f)
            rel = "./" + os.path.relpath(p, src)
            if os.path.islink(p):
                links.append((rel, p))
            else:
                files.append((rel, p))

    dirs.sort(key=lambda x: (x[0].count("/"), x[0]))
    with open(dst, "wb") as raw:
        out = gzip.GzipFile(fileobj=raw, mode="wb", compresslevel=9)
        pk = Packer(out)
        for rel, p in dirs:
            pk.dir(rel, os.stat(p).st_mode)
        for rel, p in files:
            pk.file(rel, p, os.stat(p).st_mode)
        for rel, p in links:
            pk.symlink(rel, os.readlink(p))
        pk.trailer()
        out.close()
    print("packed %d dirs, %d files, %d links -> %s (%d bytes)" %
          (len(dirs), len(files), len(links), dst, os.path.getsize(dst)))


if __name__ == "__main__":
    main()
