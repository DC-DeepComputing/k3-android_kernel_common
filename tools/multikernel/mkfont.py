#!/usr/bin/env python3
"""Extract ASCII 0x20..0x7e from a PSF1/PSF2 console font as a C array.

  python3 mkfont.py <font.psf[.gz]> <out.h> [--w 8] [--h 16]

Rows are emitted MSB-left, one byte per row, exactly what the panel painter
wants.  The result is verified by dumping an ASCII-art preview to stderr.
"""
import gzip
import sys


def load(path):
    raw = open(path, "rb").read()
    if raw[:2] == b"\x1f\x8b":
        raw = gzip.decompress(raw)
    return raw


def parse_psf1(d):
    assert d[:2] == b"\x36\x04", "not PSF1"
    mode, charsize = d[2], d[3]
    nglyph = 512 if mode & 1 else 256
    glyphs = d[4:4 + nglyph * charsize]
    # The unicode table of these consolefonts is one entry per glyph, each
    # holding the codepoints that map onto it and terminated by 0xffff.
    uni = {}
    if mode & 2:
        p = 4 + nglyph * charsize
        cur, g = [], 0
        while p + 1 < len(d) and g < nglyph:
            code = d[p] | (d[p + 1] << 8)
            p += 2
            if code == 0xffff:
                for c in cur:
                    uni.setdefault(c, g)
                cur = []
                g += 1
            else:
                cur.append(code)
    return charsize, [glyphs[i * charsize:(i + 1) * charsize] for i in range(nglyph)], uni


def parse_psf2(d):
    assert d[:4] == b"\x72\xb5\x4a\x86", "not PSF2"
    hdr = d[4:32]
    (_, flags, nglyph, charsize, height, width) = (
        int.from_bytes(hdr[0:4], "little"), int.from_bytes(hdr[4:8], "little"),
        int.from_bytes(hdr[8:12], "little"), int.from_bytes(hdr[12:16], "little"),
        int.from_bytes(hdr[16:20], "little"), int.from_bytes(hdr[20:24], "little"))
    stride = (width + 7) // 8
    base = 32
    glyphs = [d[base + i * charsize: base + (i + 1) * charsize] for i in range(nglyph)]
    uni = {}
    if flags & 1:
        p = base + nglyph * charsize
        for g in range(nglyph):
            if p + 4 > len(d):
                break
            code = int.from_bytes(d[p:p + 4], "little")
            p += 4
            if code != 0xfffe:
                uni.setdefault(code, g)
            p += 1
            n = d[p - 1]
            p += n
    return (width, height, stride), glyphs, uni


def ascii_art(glyph, stride, height):
    out = []
    for y in range(height):
        row = 0
        for i in range(stride):
            row = (row << 8) | glyph[y * stride + i]
        out.append("".join("#" if row & (1 << (stride * 8 - 1 - x)) else "."
                           for x in range(stride * 8)))
    return out


def main():
    path, out_path = sys.argv[1], sys.argv[2]
    d = load(path)
    if d[:2] == b"\x36\x04":
        charsize, glyphs, uni = parse_psf1(d)
        width, height, stride = 8, charsize, 1
    else:
        (width, height, stride), glyphs, uni = parse_psf2(d)

    # locate the glyph for each printable ASCII char
    space = uni.get(0x20, 0)
    lines = ["/* SPDX-License-Identifier: OFL-1.1 */\n"
             "/*\n"
             " * %dx%d glyphs for the multikernel console, ASCII 0x20..0x7e.\n"
             " *\n"
             " * Generated from %s by mkfont.py -- do not edit.  The glyph data is\n"
             " * part of Terminus Font (Copyright (C) 1999-2021 Dimitar Zhekov),\n"
             " * released under the SIL Open Font License 1.1.\n"
             " */\n" % (width, height, path.rsplit("/", 1)[-1]),
             "#define FONT_W %d\n#define FONT_H %d\n\n" % (width, height),
             "static const unsigned char font_ascii[95][%d] = {\n" % height]
    for code in range(0x20, 0x7f):
        g = uni.get(code, space)
        gd = glyphs[g] if g < len(glyphs) else b"\0" * height
        lines.append("\t{ " + ", ".join("0x%02x" % b for b in gd) + " }, /* %s */\n"
                     % (chr(code) if code != 0x20 else "sp"))
    lines.append("};\n")
    open(out_path, "w").write("".join(lines))

    missing = [chr(c) for c in range(0x20, 0x7f) if c not in uni]
    print("wrote %s (%dx%d, %d glyphs, %d missing: %s)" %
          (out_path, width, height, len(glyphs), len(missing), "".join(missing)))
    # preview a few tricky glyphs
    for ch in "aeSgQ@iy":
        g = uni.get(ord(ch), space)
        print("-- %r" % ch)
        for ln in ascii_art(glyphs[g], stride, height):
            print("   " + ln)


if __name__ == "__main__":
    main()
