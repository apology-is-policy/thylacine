#!/usr/bin/env python3
"""Count the pixels of a box in which two 8-bit PNGs of one size differ.

    gfx_differ.py A.png B.png X0 Y0 X1 Y1      (X1 and Y1 exclusive)

Every pixel of the box is read: a scenario that asserts 0 must have looked at all of them."""
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from gfx_fp import read_png  # noqa: E402


def differ(one, other, box):
    (w, h, bpp, a), (w2, h2, bpp2, b) = one, other
    x0, y0, x1, y1 = box
    if (w, h, bpp) != (w2, h2, bpp2) or not (0 <= x0 < x1 <= w and 0 <= y0 < y1 <= h):
        raise ValueError('no box of two pictures alike: %dx%d/%d, %dx%d/%d, %s' % (w, h, bpp, w2, h2, bpp2, box))
    at = [(y * w + x) * bpp for y in range(y0, y1) for x in range(x0, x1)]
    return sum(a[i:i + bpp] != b[i:i + bpp] for i in at)


if __name__ == '__main__':
    if len(sys.argv) != 7:
        sys.exit(__doc__)
    print(differ(read_png(sys.argv[1]), read_png(sys.argv[2]), tuple(int(v) for v in sys.argv[3:7])))
