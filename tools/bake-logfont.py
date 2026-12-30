#!/usr/bin/env python3
"""lib/logfont.c from usr/lib/cornucopia/src/atlas-7.bin: the system's face for the kernel's log on a monitor.

One source for every place that shows the face (AURORA.md 3): the outline is baked by tools/bake-cornucopia.py, and
this takes the glyphs of printable ASCII out of the 7 x 16 bake. A cell of the log is 8 wide, so a column stays free.
A line of a glyph is one word, its leftmost pixel in the four highest bits, 0 the ground and 15 the ink.

    tools/bake-logfont.py            writes lib/logfont.c
    tools/bake-logfont.py --check    says whether it is what this would write (tools/test-logscreen.py asks)
"""
import pathlib
import struct
import sys

ROOT = pathlib.Path(__file__).resolve().parent.parent
ATLAS, OUT = ROOT / "usr/lib/cornucopia/src/atlas-7.bin", ROOT / "lib/logfont.c"


def glyphs() -> dict[int, list[int]]:
    b = ATLAS.read_bytes()
    magic, version, w, h, _, count = struct.unpack_from("<4sIHHHH", b)
    assert (magic, version, w, h) == (b"CATL", 1, 7, 16), (magic, version, w, h)
    at = dict(struct.unpack_from("<II", b, 16 + 8 * i) for i in range(count))
    out = {}
    for c in range(0x20, 0x7f):
        o = at[c]
        out[c] = [sum(((b[o + y * w + x] * 15 + 127) // 255) << (28 - 4 * x) for x in range(w)) for y in range(h)]
    # What has no glyph is a box.
    out[0x7f] = [0x0fffff00 if y in (3, 12) else 0x0f000f00 if 3 < y < 12 else 0 for y in range(h)]
    return out


def text() -> str:
    lines = ["// Written by tools/bake-logfont.py from usr/lib/cornucopia/src/atlas-7.bin. Not by hand.",
             "// Cornucopia, MIT: usr/lib/cornucopia/LICENSE-cornucopia-font.",
             "#include <thylacine/logscreen.h>", "",
             "// From the space to the box that stands for all that has no glyph.",
             "const u32 logfont[LOGFONT_GLYPHS][LOGSCREEN_CELL_H] = {"]
    for c, rows in glyphs().items():
        name = "the box" if c == 0x7f else repr(chr(c))
        lines.append("    { " + ", ".join(f"0x{r:08x}u" if r else "0" for r in rows) + " },  // " + name)
    return "\n".join(lines + ["};", ""])


if __name__ == "__main__":
    if sys.argv[1:] == ["--check"]:
        same = OUT.read_text() == text()
        print("lib/logfont.c is the bake's" if same else "lib/logfont.c is not what tools/bake-logfont.py writes")
        sys.exit(not same)
    assert not sys.argv[1:], __doc__
    OUT.write_text(text())
