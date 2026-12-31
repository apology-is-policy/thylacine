#!/usr/bin/env python3
"""boosty-look.py PNG RRGGBB SHARE: where does the picture show this colour?

Prints "x y w h" of the box around it and the size of the picture, and ends with 0 when at least SHARE percent of the box have exactly this colour: a
page's ground, with what the page draws on it. A colour that is not there, or only in crumbs, ends it with 1.
"""
import sys
from gfx_fp import read_png

w, h, bpp, pixels = read_png(sys.argv[1])
want = bytes.fromhex(sys.argv[2])
share = float(sys.argv[3])
columns = [0] * w
rows = [0] * h
for y in range(h):
    row = pixels[y * w * bpp:(y + 1) * w * bpp]
    at = row.find(want)
    while at >= 0:
        if at % bpp == 0:
            columns[at // bpp] += 1
            rows[y] += 1
        at = row.find(want, at + 1)
# A line that holds only a few of them is somebody else's.
xs = [x for x in range(w) if columns[x] >= 20]
ys = [y for y in range(h) if rows[y] >= 20]
if not xs or not ys:
    sys.exit(f"{sys.argv[2]} is not in the picture ({w} x {h})")
x, y = xs[0], ys[0]
bw, bh = xs[-1] - x + 1, ys[-1] - y + 1
have = 100 * sum(rows[y:y + bh]) / (bw * bh)
print(x, y, bw, bh, w, h)
if have < share:
    sys.exit(f"only {have:.1f} percent of {bw} x {bh} at {x},{y} are {sys.argv[2]}, wanted {share}")
