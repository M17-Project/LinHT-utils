#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-3.0-or-later
"""
icons.py [--png DIR]: the antialiased icons of the header of linht-menu.

Each icon is a shape drawn with smooth edges: the coverage of every pixel
is measured with 16 x 16 samples and written to ../icons.h as an alpha map
(0 to 255), which the menu blends over the header in the colour of the
moment. --png also writes each icon as a picture, 1:1 and 10 times larger,
on the colour of the header, to look at.

  padlock  7 x 10: the keys are locked (the shape of materials/padlock.png,
           the padlock of the FART field UI: a round shackle on a body)
  pin      7 x 10: GNSS, a location pin with a hole
"""
import math
import os
import sys

N = 16  # samples per pixel and direction


def rounded_rect(x, y, x0, y0, x1, y1, r):
    """inside a rectangle with round corners of radius r"""
    if not (x0 <= x <= x1 and y0 <= y <= y1):
        return False
    cx = min(max(x, x0 + r), x1 - r)
    cy = min(max(y, y0 + r), y1 - r)
    return (x - cx) ** 2 + (y - cy) ** 2 <= r * r


def padlock(x, y):
    # the body: 7 wide, rows 4 to 8, the corners a little round
    if rounded_rect(x, y, 0.0, 4.0, 7.0, 9.0, 1.0):
        return True
    # the shackle: a stroke of 1 pixel, a half circle on two legs
    cx, cy, r, w = 3.5, 2.6, 2.0, 0.5
    if y <= cy and abs(math.hypot(x - cx, y - cy) - r) <= w:
        return True
    return cy <= y <= 4.5 and (abs(x - (cx - r)) <= w or abs(x - (cx + r)) <= w)


def pin(x, y):
    cx, cy, r, tip = 3.5, 3.5, 3.4, 9.9
    d = math.hypot(x - cx, y - cy)
    if d <= 1.25:
        return False  # the hole
    if d <= r:
        return True
    # the point: between the two tangents from the tip to the circle
    if cy < y <= tip:
        half = math.asin(r / (tip - cy))
        ang = math.atan2(abs(x - cx), tip - y)
        return ang <= half
    return False


ICONS = [("lock", "the keypad lock", padlock, 7, 10),
         ("pin", "GNSS, a location pin", pin, 7, 10)]


def alpha(shape, w, h):
    rows = []
    for py in range(h):
        row = []
        for px in range(w):
            n = sum(shape(px + (i + 0.5) / N, py + (j + 0.5) / N) for i in range(N) for j in range(N))
            a = round(255 * n / (N * N))
            row.append(a if a >= 16 else 0)
        rows.append(row)
    return rows


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out = ["/* SPDX-License-Identifier: GPL-3.0-or-later */",
           "/* made by dev/icons.py: the antialiased icons of the header, the alpha",
           " * (0 to 255) of each pixel, blended over the header in the colour of the",
           " * moment */",
           "#ifndef ICONS_H", "#define ICONS_H", ""]
    maps = {}
    for name, about, shape, w, h in ICONS:
        a = alpha(shape, w, h)
        maps[name] = a
        out.append("/* %s, %d x %d */" % (about, w, h))
        out.append("#define ICON_%s_W %d" % (name.upper(), w))
        out.append("#define ICON_%s_H %d" % (name.upper(), h))
        out.append("static const unsigned char icon_%s[%d][%d] = {" % (name, h, w))
        for row in a:
            out.append("    { " + ", ".join("%3d" % v for v in row) + " },")
        out.append("};")
        out.append("")
    out.append("#endif")
    with open(os.path.join(here, "..", "icons.h"), "w") as f:
        f.write("\n".join(out) + "\n")
    if len(sys.argv) > 2 and sys.argv[1] == "--png":
        from PIL import Image
        bar, colours = (0, 30, 90), {"lock": (255, 200, 0), "pin": (60, 255, 60)}
        for name, _, _, w, h in ICONS:
            im = Image.new("RGB", (w, h), bar)
            for y, row in enumerate(maps[name]):
                for x, a in enumerate(row):
                    c = colours[name]
                    im.putpixel((x, y), tuple(round(b + (cc - b) * a / 255) for b, cc in zip(bar, c)))
            im.save(os.path.join(sys.argv[2], "icon-%s.png" % name))
            im.resize((w * 10, h * 10), Image.NEAREST).save(os.path.join(sys.argv[2], "icon-%s-x10.png" % name))


if __name__ == "__main__":
    main()
