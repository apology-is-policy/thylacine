#!/usr/bin/env python3
# keys_in.py LAYOUT TEXT: the chords (tools/qmp-sendtext.sh -k) that type TEXT on a
# keyboard whose layout is LAYOUT, a file of usr/lib/keymap. A sign that no key has is
# typed by the accent and the letter that make it. What cannot be typed is an error.
import sys

ROWS = ((2, "1234567890-=", "!@#$%^&*()_+"), (16, "qwertyuiop[]", "QWERTYUIOP{}"),
        (30, "asdfghjkl;'`", 'ASDFGHJKL:"~'), (43, "\\zxcvbnm,./", "|ZXCVBNM<>?"), (57, " ", " "))
NAMES = {"-": "minus", "=": "equal", "[": "bracket_left", "]": "bracket_right", ";": "semicolon",
         "'": "apostrophe", "`": "grave_accent", "\\": "backslash", ",": "comma", ".": "dot",
         "/": "slash", " ": "spc"}
HELD = ("", "shift+", "alt_r+", "shift+alt_r+")


def sign(word):
    if word.startswith("dead:"):
        return ("dead", sign(word[5:])[1])
    if word == "none":
        return ("none", "")
    return ("char", chr(int(word[2:], 16)) if word.startswith("U+") and len(word) > 2 else word)


def read(path):
    keys, names, pairs = {}, {86: "less"}, []
    for first, plain, shifted in ROWS:
        for i, (a, b) in enumerate(zip(plain, shifted)):
            keys[first + i] = [("char", a), ("char", b)]
            names[first + i] = NAMES.get(a, a)
    for line in open(path, encoding="utf-8"):
        words = line.split()
        if words[:1] == ["key"]:
            keys[int(words[1])] = [sign(word) for word in words[2:]]
        elif words[:1] == ["pair"]:
            pairs.append([sign(word)[1] for word in words[1:]])
    found = {}
    for level in range(4):
        for code, signs in sorted(keys.items()):
            if level < len(signs) and code in names:
                found.setdefault(signs[level], HELD[level] + names[code])
    return found, pairs


def chords(text, found, pairs):
    out = []
    for c in text:
        if c == "\n":
            out.append("ret")
        elif ("char", c) in found:
            out.append(found["char", c])
        else:
            for accent, letter, result in pairs:
                if result == c and ("dead", accent) in found and ("char", letter) in found:
                    out += [found["dead", accent], found["char", letter]]
                    break
            else:
                sys.exit(f"keys_in: no key of this layout types {c!r}")
    return " ".join(out)


if __name__ == "__main__":
    if len(sys.argv) != 3:
        sys.exit("usage: keys_in.py LAYOUT TEXT")
    print(chords(sys.argv[2], *read(sys.argv[1])))
