#!/usr/bin/env python3
"""How far a tile's text moved between two screendumps.

    gfx_down.py A.png B.png X0 Y0 X1 Y1

Prints N: every pixel row y of the box in A is, bit for bit, the row y + N in B
(N > 0: the text moved down; 0: the box is the same). Every N of up to half the
box's height is tried, so at least half of the box is compared. Prints `none`
when no N fits, and `unclear` when several do or the box has fewer than eight
different rows: a box of one colour fits everywhere and says nothing.
"""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gfx_fp import read_png  # noqa: E402


def rows(path, box):
    w, h, bpp, px = read_png(path)
    x0, y0, x1, y1 = box
    if not (0 <= x0 < x1 <= w and 0 <= y0 < y1 <= h):
        sys.exit(f'gfx_down: {path} is {w}x{h} and does not hold the box')
    return [bytes(px[(y * w + x0) * bpp:(y * w + x1) * bpp]) for y in range(y0, y1)]


def moved(a, b):
    n = len(a)
    fits = []
    for d in range(-(n // 2), n // 2 + 1):
        lo, hi = max(0, -d), min(n, n - d)
        if a[lo:hi] == b[lo + d:hi + d]:
            if len(set(a[lo:hi])) < 8:
                return 'unclear'
            fits.append(d)
    return 'none' if not fits else str(fits[0]) if len(fits) == 1 else 'unclear'


if __name__ == '__main__':
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    box = [int(v) for v in sys.argv[3:]]
    print(moved(rows(sys.argv[1], box), rows(sys.argv[2], box)))
