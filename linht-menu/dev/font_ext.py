#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
The glyphs of linht-menu beyond ASCII: Latin-1 and Latin Extended-A (Polish
and other accented letters, the degree sign) and Cyrillic with the Ukrainian
letters, from the Terminus 12x6 console fonts of console-setup, to
font6x12_ext.h. font6x12.h (ASCII) comes from the field UI and is left as
it is.

    dev/font_ext.py /usr/share/consolefonts/Uni2-Terminus12x6.psf.gz \\
        /usr/share/consolefonts/CyrAsia-Terminus12x6.psf.gz > font6x12_ext.h

Each code point is taken from the first font that has it. The PSF reader is
that of FART's field-ui/dev/psf2c.py.
"""
import gzip
import sys

RANGES = [(0xA0, 0xFF), (0x100, 0x17F), (0x400, 0x45F), (0x490, 0x491)]


def read_psf(path):
    data = gzip.open(path).read() if path.endswith(".gz") else open(path, "rb").read()
    if data[:2] == b"\x36\x04":                  # PSF1
        mode, h = data[2], data[3]
        n = 512 if mode & 1 else 256
        w, size, off = 8, h, 4
        glyphs = [data[off + i * size:off + (i + 1) * size] for i in range(n)]
        uni = {}
        if mode & 2:
            p = off + n * size
            for i in range(n):
                while True:
                    c = int.from_bytes(data[p:p + 2], "little")
                    p += 2
                    if c == 0xFFFF:
                        break
                    if c != 0xFFFE:
                        uni.setdefault(c, i)
        return w, h, glyphs, uni
    if data[:4] != b"\x72\xb5\x4a\x86":
        sys.exit("not a PSF font")
    hdr = [int.from_bytes(data[i:i + 4], "little") for i in range(0, 32, 4)]
    _, _, hsize, flags, n, size, h, w = hdr
    glyphs = [data[hsize + i * size:hsize + (i + 1) * size] for i in range(n)]
    uni = {}
    if flags & 1:
        p = hsize + n * size
        i = 0
        while i < n and p < len(data):
            e = data.index(b"\xff", p)
            for part in data[p:e].split(b"\xfe")[:1]:
                for ch in part.decode("utf-8", "replace"):
                    uni.setdefault(ord(ch), i)
            p = e + 1
            i += 1
    return w, h, glyphs, uni


def main():
    fonts = [read_psf(p) for p in sys.argv[1:]]
    if not fonts:
        sys.exit("usage: font_ext.py FONT.psf[.gz]...")
    out, missing = [], []
    for lo, hi in RANGES:
        for cp in range(lo, hi + 1):
            for w, h, glyphs, uni in fonts:
                if w <= 8 and h == 12 and cp in uni:
                    out.append((cp, glyphs[uni[cp]]))
                    break
            else:
                missing.append(cp)
    print("/* SPDX-License-Identifier: OFL-1.1 */")
    print("/*")
    print(" * The glyphs of linht-menu beyond ASCII, 6 x 12 pixels: Latin-1, Latin")
    print(" * Extended-A, Cyrillic with the Ukrainian letters. Derived from Terminus")
    print(" * Font 12x6, Copyright (c) 2010 Dimitar Toshkov Zhekov, SIL Open Font")
    print(" * License 1.1. Made by dev/font_ext.py; do not edit. One byte per row,")
    print(" * the left pixel is bit 7.")
    print(" */")
    print("#ifndef FONT6X12_EXT_H")
    print("#define FONT6X12_EXT_H")
    print("static const struct {")
    print("    int cp;")
    print("    unsigned char rows[12];")
    print("} font6x12_ext[] = {")
    for cp, g in out:
        print("    { 0x%04x, { %s } }," % (cp, ", ".join("0x%02x" % b for b in g)))
    print("};")
    print("#define FONT6X12_EXT_N (int)(sizeof(font6x12_ext) / sizeof(font6x12_ext[0]))")
    print("#endif")
    if missing:
        print("font_ext.py: missing %s" % " ".join("U+%04X" % c for c in missing), file=sys.stderr)


if __name__ == "__main__":
    main()
