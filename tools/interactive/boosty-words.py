#!/usr/bin/env python3
"""boosty-words.py SCREEN.png X TOP BOTTOM SIZE WORDS: does the line of the picture between TOP and BOTTOM say WORDS, from X on?

Boosty's own words are drawn in IBM Plex Sans, SIZE pixels high. Where each word begins and ends follows from the font's own widths; the words in the picture
are the ink between the gaps. As many words have to be there as are asked for, each of them within two pixels of its place. So it tells two sentences apart, and
not two words of the same width. Ends with 0 when they are there, else it says what is there instead.
"""
import os
import struct
import sys
from gfx_fp import read_png

picture, x, top, bottom, size, words = sys.argv[1], *map(int, sys.argv[2:6]), sys.argv[6].split()
font = open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "../../third_party/ibm-plex/ttf/IBMPlexSans-Regular.ttf"), "rb").read()


def u16(at, count=1):
    return struct.unpack_from(f">{count}H", font, at)


tables = {font[at:at + 4]: struct.unpack_from(">I", font, at + 8)[0] for at in range(12, 12 + 16 * u16(4)[0], 16)}
units, = u16(tables[b"head"] + 18)
wide, = u16(tables[b"hhea"] + 34)
cmap = tables[b"cmap"]
# The table for the characters that fit into 16 bits (format 4).
table = next(t for t in (cmap + struct.unpack_from(">I", font, cmap + 8 + 8 * i)[0] for i in range(u16(cmap + 2)[0])) if u16(t)[0] == 4)
count = u16(table + 6)[0] // 2
ends, starts, deltas, offsets = (u16(table + 14 + 2 * count * i + 2 * (i > 0), count) for i in range(4))


def width(character):
    c = ord(character)
    i = next(i for i in range(count) if c <= ends[i])
    if c < starts[i]:
        sys.exit(f"the font has no {character!r}")
    glyph = c + deltas[i]
    if offsets[i]:
        glyph = u16(table + 16 + 6 * count + 2 * i + offsets[i] + 2 * (c - starts[i]))[0] + deltas[i]
    return u16(tables[b"hmtx"] + 4 * min(glyph & 0xFFFF, wide - 1))[0] * size / units


wanted, at = [], float(x)
for word in words:
    begin, at = at, at + sum(map(width, word))
    wanted.append((begin, at))
    at += width(" ")

w, h, bpp, pixels = read_png(picture)
if not (0 <= x < w and 0 <= top < bottom <= h):
    sys.exit(f"{x}, {top} to {bottom} is not in a picture of {w} x {h}")
ground = pixels[(top * w + x) * bpp:(top * w + x) * bpp + 3]
found, last = [], None
for c in range(x, w - 20):
    if any(sum(abs(pixels[(r * w + c) * bpp + i] - ground[i]) for i in range(3)) > 60 for r in range(top, bottom)):
        if last is None or c - last > 3:
            found.append([c, c + 1])
        found[-1][1], last = c + 1, c
if len(found) == len(wanted) and all(abs(a - c) <= 2 and abs(b - d) <= 2 for (a, b), (c, d) in zip(found, wanted)):
    print(f"{len(found)} words, each in its place")
else:
    sys.exit(f"{len(found)} words in the picture, at {' '.join(f'{a}-{b}' for a, b in found)}; \"{' '.join(words)}\" has {len(wanted)}, at {' '.join(f'{a:.0f}-{b:.0f}' for a, b in wanted)}")
