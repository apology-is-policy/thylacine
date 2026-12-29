#!/usr/bin/env python3
# gfx_notice.py -- where a screendump shows the strip that says both disks are
# gone (docs/BOARD-CARD-LOSS.md). The instrument of ls-gfx-card-lost.
#
#   gfx_notice.py FILE.ppm PCT
#
# Prints one line, "<strips> <stray> [<row> <off> <delta>]...":
#   strips  how many whole strips the picture holds, from the left edge to the
#           right one, and for each its first row, how many of its pixels are
#           not the expected ones, and by how many levels of a colour at most;
#   stray   how many pixels outside every strip have the strip's exact ground.
#
# A strip is expected out of the program's own colours and its baked picture
# (usr/card-notice/src/strip.rs, words.rs, words.bin), put together here a
# second time. Something that is a strip in most of its pixels counts, with
# what is wrong of it told: a REPORTER, the scenario judges.

import pathlib
import re
import sys

SRC = pathlib.Path(__file__).resolve().parents[2] / "usr/card-notice/src"


def constant(text, name):
    return int(re.search(rf"pub const {name}: u32 = (\w+);", text)[1].replace("_", ""), 0)


def expected(w, pct):
    """The strip on a display `w` wide at `pct`: its rows, each as RGB bytes."""
    strip, words = (SRC / "strip.rs").read_text(), (SRC / "words.rs").read_text()
    ground, ink, rows, above = (constant(strip, n) for n in ("GROUND", "INK", "ROWS", "ABOVE"))
    picture = re.search(rf"pct: {pct}, w: (\d+), h: (\d+), at: (\d+)", words)
    if not picture:
        sys.exit(f"gfx_notice.py: no picture for {pct} per cent")
    pw, ph, at = map(int, picture.groups())
    alpha = (SRC / "words.bin").read_bytes()
    split = lambda c: ((c >> 16) & 255, (c >> 8) & 255, c & 255)
    over = [bytes((i * a + g * (255 - a) + 127) // 255 for i, g in zip(split(ink), split(ground))) for a in range(256)]
    px = lambda n: (n * pct + 50) // 100
    middle = max(w - pw, 0) // 2
    left, top, out = middle - middle % (pct // 100), px(above), []      # on a whole pixel of the layout
    for y in range(px(rows)):
        row = [over[0]] * w
        if top <= y < top + ph:
            for x in range(min(pw, w)):
                row[left + x] = over[alpha[at + (y - top) * pw + x]]
        out.append(b"".join(row))
    return out, over[0]


def read_ppm(path):
    d = pathlib.Path(path).read_bytes()
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", d)
    if not m or len(d) - m.end() < int(m[1]) * int(m[2]) * 3:
        sys.exit(f"gfx_notice.py: {path} is no whole P6 picture")
    return int(m[1]), int(m[2]), d[m.end():]


def same(a, b):
    return sum(a[i:i + 3] == b[i:i + 3] for i in range(0, len(b), 3))


def look(path, pct):
    w, h, px = read_ppm(path)
    want, ground = expected(w, pct)
    stride, found, y = w * 3, [], 0
    row = lambda n: px[n * stride:(n + 1) * stride]
    grounds = lambda n: sum(row(n)[i:i + 3] == ground for i in range(0, stride, 3)) if ground in row(n) else 0
    stray = 0
    while y < h:
        if y + len(want) <= h and same(row(y), want[0]) * 2 > w:
            equal = sum(same(row(y + i), r) for i, r in enumerate(want))
            if equal * 10 >= w * len(want) * 9:
                delta = max(max(abs(a - b) for a, b in zip(row(y + i), r)) for i, r in enumerate(want))
                found.append((y, w * len(want) - equal, delta))
                y += len(want)
                continue
        stray += grounds(y)
        y += 1
    return found, stray


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: gfx_notice.py FILE.ppm PCT")
    strips, stray = look(sys.argv[1], int(sys.argv[2]))
    print(len(strips), stray, *(n for s in strips for n in s))
