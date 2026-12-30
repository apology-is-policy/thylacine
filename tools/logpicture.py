#!/usr/bin/env python3
"""The picture on which the kernel shows what it prints, as text; and what that text has to be.

usage: tools/logpicture.py PICTURE.ppm

A picture of 1280 x 720 as QEMU's screendump writes it, read by the kernel's own letters (lib/logfont.c), cell by
cell. A cell that is none of them is '\\ufffd'. BOARD-SCREEN-DESIGN 4 says what is where: a label, 32 lines of the log,
12 for the last words in two columns.
"""
import functools
import pathlib
import re
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
WIDTH, HEIGHT, COLUMNS, LOG, LAST, LEFT = 1280, 720, 160, 32, 12, 82
INKS = {"log": ((0, 0, 0), (216, 216, 216)), "label": ((40, 64, 96), (255, 255, 255)), "last": ((120, 0, 0), (255, 255, 255))}


@functools.cache
def letters(kind: str) -> dict[bytes, str]:
    """What a cell's bytes are, 8 points of 3 bytes in each of 16 rows."""
    ground, ink = INKS[kind]
    step = [bytes((g * (15 - k) + i * k) * most // (15 * 255) << shift & 0xF8 for g, i, most, shift in zip(ground, ink, (31, 63, 31), (3, 2, 3)))
            for k in range(16)]
    table = {}
    for n, rows in enumerate(re.findall(r"^    \{ ([^}]*) \},", (ROOT / "lib/logfont.c").read_text(), re.M)):
        words = [int(w.strip().rstrip("u"), 0) for w in rows.split(",")]
        table[b"".join(step[w >> 28 - 4 * x & 15] for w in words for x in range(8))] = chr(0x20 + n)
    if len(table) != 96:
        sys.exit(f"lib/logfont.c has {len(table)} letters")
    return table


def read(ppm: bytes) -> list[str]:
    """The 45 lines, without the blanks at their ends."""
    head = re.match(rb"P6\s+(\d+)\s+(\d+)\s+255\s", ppm)
    if not head or (int(head[1]), int(head[2])) != (WIDTH, HEIGHT) or len(ppm) != head.end() + WIDTH * HEIGHT * 3:
        raise ValueError(f"no picture of {WIDTH} x {HEIGHT}: {ppm[:20]!r}")
    points, lines = ppm[head.end():].translate(bytes(b & 0xF8 for b in range(256))), []      # five bits are enough, and no program fills the rest alike
    for line in range(HEIGHT // 16):
        table = letters("label" if line == 0 else "log" if line <= LOG else "last")
        rows = [points[(line * 16 + y) * WIDTH * 3:][:WIDTH * 3] for y in range(16)]
        black = letters("log") if line > LOG else {}        # the lines at the bottom before anybody needs them
        cells = [b"".join(r[x * 24:x * 24 + 24] for r in rows) for x in range(COLUMNS)]
        lines.append("".join(table.get(c) or black.get(c) or "\ufffd" for c in cells).rstrip())
    return lines


def log(text: str) -> list[str]:
    """The 32 lines that this text leaves behind."""
    lines, col = [[]], 0
    for c in text.replace("\r", ""):
        if c == "\n" or (c != "\t" and col >= COLUMNS):
            lines.append([])
            col = 0
        if c == "\t":
            col = (col // 8 + 1) * 8
        elif c != "\n":
            lines[-1] += [" "] * (col - len(lines[-1])) + [c if " " <= c < "\x7f" else "\x7f"]
            col += 1
    lines = ["".join(line).rstrip() for line in lines[-LOG:]]
    return lines + [""] * (LOG - len(lines))


def last_words(text: str) -> list[str]:
    """The 12 lines at the bottom, for all that was printed from the banner on."""
    text = re.sub(r"^HALLS:  x\d.*\n", "", text.replace("\r", ""), flags=re.M)
    rows = []
    for line in text.lstrip("\n").split("\n"):
        while True:
            width = LEFT - 1 if len(rows) < LAST else COLUMNS - LEFT
            rows.append(line[:width])
            line = line[width:]
            if not line:
                break
    rows = (rows + [""] * 2 * LAST)[:2 * LAST]
    return [f"{rows[n]:{LEFT}}{rows[n + LAST]}".rstrip() for n in range(LAST)]


if __name__ == "__main__":
    if len(sys.argv) != 2:
        sys.exit(__doc__)
    print("\n".join(read(pathlib.Path(sys.argv[1]).read_bytes())))
