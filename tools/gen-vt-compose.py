#!/usr/bin/env python3
"""Write usr/lib/vt/src/compose.rs: what a terminal cell's character and a mark after it make.

A cell of the grid holds one character. A mark that takes no column is folded into the character
before it where Unicode has one character for the two (Normalization Form C). The pairs are
Python's unicodedata; which marks take no column is vt's own COMBINING, read from its source.
Hangul syllables are arithmetic and not in the table.

    tools/gen-vt-compose.py            write the file
    tools/gen-vt-compose.py --check    rc 1 if the file is not what would be written

Unicode never changes a pair it has. A Python with newer data may add some, for new characters:
then --check says so, and the file is written again.
"""
import pathlib
import re
import sys
import unicodedata as ucd

SRC = pathlib.Path(__file__).resolve().parent.parent / "usr/lib/vt/src"


def no_column():
    text = (SRC / "lib.rs").read_text(encoding="utf-8")
    table = text[text.index("const COMBINING:"):]
    table = table[:table.index("];")]
    ranges = [(int(a, 16), int(b, 16)) for a, b in re.findall(r"\(0x([0-9A-F]+), 0x([0-9A-F]+)\)", table)]
    if len(ranges) < 100:
        sys.exit("gen-vt-compose: COMBINING was not read")
    return lambda cp: any(a <= cp <= b for a, b in ranges)


def pairs():
    bare = no_column()
    out = []
    for cp in range(0x110000):
        if 0xAC00 <= cp <= 0xD7A3 or 0xD800 <= cp <= 0xDFFF:
            continue
        parts = ucd.decomposition(chr(cp)).split()
        if len(parts) != 2 or parts[0].startswith("<"):
            continue
        base, mark = (int(p, 16) for p in parts)
        # The normalization leaves some pairs apart (the composition exclusions).
        if ucd.normalize("NFC", chr(base) + chr(mark)) == chr(cp) and bare(mark) and not bare(base):
            out.append((base, mark, cp))
    return sorted(out)


def text():
    rows = [f"    (0x{b:04X}, 0x{m:04X}, 0x{c:04X})," for b, m, c in pairs()]
    return HEAD + "\n".join(rows) + "\n];\n"


HEAD = """// Written by tools/gen-vt-compose.py from Unicode's data; do not edit.

/// The one character that `mark` makes of `base`, if there is one.
pub(crate) fn compose(base: char, mark: char) -> Option<char> {
    let (b, m) = (base as u32, mark as u32);
    // Hangul: a leading consonant and a vowel, then a syllable without a final and a final.
    if (0x1100..0x1113).contains(&b) && (0x1161..0x1176).contains(&m) {
        return char::from_u32(0xAC00 + ((b - 0x1100) * 21 + (m - 0x1161)) * 28);
    }
    if (0xAC00..0xD7A4).contains(&b) && (b - 0xAC00) % 28 == 0 && (0x11A8..0x11C3).contains(&m) {
        return char::from_u32(b + (m - 0x11A7));
    }
    let i = PAIRS.binary_search_by_key(&(b, m), |&(b, m, _)| (b, m)).ok()?;
    char::from_u32(PAIRS[i].2)
}

/// (character, mark, the two in one), sorted.
#[rustfmt::skip]
pub(crate) const PAIRS: &[(u32, u32, u32)] = &[
"""


if __name__ == "__main__":
    want, path = text(), SRC / "compose.rs"
    if sys.argv[1:] == ["--check"]:
        if not path.exists() or path.read_text(encoding="utf-8") != want:
            sys.exit(f"gen-vt-compose: {path.name} is not what Unicode {ucd.unidata_version} and COMBINING give: run tools/gen-vt-compose.py")
        print(f"gen-vt-compose: OK, {want.count(chr(10) + '    (0x')} pairs")
    elif sys.argv[1:]:
        sys.exit(__doc__)
    else:
        path.write_text(want, encoding="utf-8")
