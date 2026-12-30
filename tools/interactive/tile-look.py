#!/usr/bin/env python3
# tile-look.py SCREEN.png X Y WIDTH HEIGHT PAGE.png [HEADLESS.png]
#
# Cuts a page out of a picture of the screen, for page-look.py to judge, and compares it with the one that pagepaint
# made of the same page without a window: every point has to be the same. Ends with 1 when one is not, or when the
# page does not lie on the screen.
import struct
import sys
import zlib

from gfx_fp import read_png


def rgb(path):
    w, h, bpp, px = read_png(path)
    if bpp == 4:
        px = bytes(b for i, b in enumerate(px) if i % 4 != 3)
    return w, h, px


def write_png(path, w, h, px):
    def chunk(kind, data):
        return struct.pack(">I", len(data)) + kind + data + struct.pack(">I", zlib.crc32(kind + data))
    rows = b"".join(b"\0" + px[y * w * 3:(y + 1) * w * 3] for y in range(h))
    with open(path, "wb") as f:
        f.write(b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", struct.pack(">IIBBBBB", w, h, 8, 2, 0, 0, 0)) + chunk(b"IDAT", zlib.compress(rows)) + chunk(b"IEND", b""))


def main():
    screen, (x, y, w, h), out = sys.argv[1], map(int, sys.argv[2:6]), sys.argv[6]
    sw, sh, px = rgb(screen)
    if x < 0 or y < 0 or x + w > sw or y + h > sh:
        sys.exit(f"a page of {w} x {h} at {x},{y} does not lie on a screen of {sw} x {sh}")
    page = b"".join(bytes(px[(row * sw + x) * 3:(row * sw + x + w) * 3]) for row in range(y, y + h))
    write_png(out, w, h, page)
    if len(sys.argv) < 8:
        return
    ow, oh, other = rgb(sys.argv[7])
    if (ow, oh) != (w, h):
        sys.exit(f"the page without a window is {ow} x {oh}, and the one in the tile {w} x {h}")
    wrong = [i // 3 for i in range(0, len(page), 3) if page[i:i + 3] != other[i:i + 3]]
    if wrong:
        i = wrong[0]
        sys.exit(f"{len(wrong)} of {w * h} points differ, the first at {i % w},{i // w}: {tuple(page[i * 3:i * 3 + 3])} in the tile, "
                 f"{tuple(other[i * 3:i * 3 + 3])} without; they lie in {min(p % w for p in wrong)},{wrong[0] // w} to {max(p % w for p in wrong)},{wrong[-1] // w}")
    print(f"same: {w} x {h}")


main()
