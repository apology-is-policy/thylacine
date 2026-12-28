#!/usr/bin/env python3
"""boosty-same.py SCREEN.png PAGE.png X Y: is the page's picture on the screen at X,Y, pixel for pixel?

Prints how large it is, and ends with 0 when it is all there. Else it says how many pixels differ, in which box, and what the first of them is on both.
"""
import sys
from gfx_fp import read_png

sw, sh, sb, screen = read_png(sys.argv[1])
pw, ph, pb, page = read_png(sys.argv[2])
x, y = int(sys.argv[3]), int(sys.argv[4])
if x < 0 or y < 0 or x + pw > sw or y + ph > sh:
    sys.exit(f"a page of {pw} x {ph} at {x},{y} does not fit on {sw} x {sh}")


def line(pixels, w, bpp, x0, y0):
    row = pixels[(y0 * w + x0) * bpp:(y0 * w + x0 + pw) * bpp]
    return bytes(row) if bpp == 3 else bytes(c for i, c in enumerate(row) if i % 4 != 3)


other = []
for r in range(ph):
    a, b = line(screen, sw, sb, x, y + r), line(page, pw, pb, 0, r)
    if a != b:
        other += [(c, r, a[3 * c:3 * c + 3].hex(), b[3 * c:3 * c + 3].hex()) for c in range(pw) if a[3 * c:3 * c + 3] != b[3 * c:3 * c + 3]]
if other:
    xs, ys = [o[0] for o in other], [o[1] for o in other]
    c, r, a, b = other[0]
    sys.exit(f"{len(other)} of {pw * ph} pixels differ, in {min(xs)},{min(ys)} to {max(xs)},{max(ys)}; the first at {c},{r}: {a} on the screen, {b} in the page's picture")
print(f"{pw} x {ph}, the same")
