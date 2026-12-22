#!/usr/bin/env python3
# stall_glass.py -- did a change of focus made while the display device stood still reach
# the glass once it answered (gpu-stall.tcl)?
#
#   stall_glass.py DURING AFTER --from F1 F2 .. --to T1 T2 .. --again F9 ..
#
# The marks of the focus are the pixels that hold one colour in every capture of the old
# focus (--from and --again), another in every capture of the new one (--to), and that lie on
# a straight line of LINE such pixels or more which change alike: a border does. A console
# whose text scrolls on between the captures changes many pixels, and no letter is so long.
# Prints "marks N during A B after C D": of the marks, how many DURING and AFTER
# show as the old focus has them, and how many as the new one has them.
#
# Reads PPM (P6) and the PNGs of screendump.sh and vnc_capture.py.
import argparse
import re

from gfx_fp import read_png


LINE = 64


def lines(changes, w, h):
    """The pixels of `changes`, (x, y) -> a change, on a row or a column of LINE equal ones."""
    keep = set()
    for along, n, at in ((w, h, lambda i, j: (i, j)), (h, w, lambda i, j: (j, i))):
        for j in range(n):
            run, last = [], None
            for i in range(along + 1):
                c = changes.get(at(i, j)) if i < along else None
                if c != last or c is None:
                    if len(run) >= LINE:
                        keep.update(run)
                    run, last = [], c
                if c is not None:
                    run.append(at(i, j))
    return keep


def picture(path):
    with open(path, "rb") as f:
        d = f.read()
    if d[:2] != b"P6":
        w, h, bpp, px = read_png(path)
        if bpp == 4:
            rgb = bytearray(w * h * 3)
            for c in range(3):
                rgb[c::3] = px[c::4]
            px = rgb
        return w, h, bytes(px)
    m = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", d)
    w, h = int(m.group(1)), int(m.group(2))
    px = d[m.end():]
    if len(px) != w * h * 3:
        raise SystemExit("stall_glass: %s holds %d bytes for %dx%d" % (path, len(px), w, h))
    return w, h, px


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("during")
    ap.add_argument("after")
    ap.add_argument("--from", dest="old", nargs="+", required=True)
    ap.add_argument("--to", dest="new", nargs="+", required=True)
    ap.add_argument("--again", nargs="+", required=True)
    a = ap.parse_args()
    old = [picture(p) for p in a.old + a.again]
    new = [picture(p) for p in a.new]
    during, after = picture(a.during), picture(a.after)
    w, h, _ = during
    if any(p[:2] != (w, h) for p in old + new + [after]):
        raise SystemExit("stall_glass: the captures are not of one size")
    changes, shows = {}, {}
    for y in range(h):
        row = slice(y * w * 3, (y + 1) * w * 3)
        olds, news = {p[2][row] for p in old}, {p[2][row] for p in new}
        if len(olds) == 1 and olds == news:
            continue
        d, f = during[2][row], after[2][row]
        for x in range(0, w * 3, 3):
            was, now = {r[x:x + 3] for r in olds}, {r[x:x + 3] for r in news}
            if len(was) != 1 or len(now) != 1 or was == now:
                continue
            at = (x // 3, y)
            changes[at] = (next(iter(was)), next(iter(now)))
            shows[at] = (d[x:x + 3] in was, d[x:x + 3] in now, f[x:x + 3] in was, f[x:x + 3] in now)
    keep = lines(changes, w, h)
    marks = [len(keep)] + [sum(shows[at][i] for at in keep) for i in range(4)]
    print("marks %d during %d %d after %d %d" % tuple(marks))


if __name__ == "__main__":
    main()
