#!/usr/bin/env python3
"""A scenario may press only a chord that something is bound to.

An unbound chord does nothing and says nothing, so the scenario waits for what cannot come
and its failure reads as the system's: ls-halcyon-relief pressed Super+Q, where closing a
tile is Super+Shift+Q. The bound chords are read from the default table in
usr/tapestryd/src/chords.rs, and ELSEWHERE names the ones a scenario's own config binds.
A chord with a variable in it is not read.

Run with no arguments to check the tree (rc 1 on a hit) or --self-test for the checker's
own controls. --root DIR checks another tree.
"""
import argparse
import pathlib
import re
import sys

ELSEWHERE = {("ls-gfx-chords.exp", "meta_l+g"): "zoom, by the config THYLACINE_AURORA_CFG4 bakes"}
BIND = re.compile(r"\bd\(KEY_(\w+), (true|false), \w+")
CHORD = re.compile(r"(?<![\w+])meta_[lr]\+[\w+$]+")
# The least the default table can hold: fewer read means its form has changed.
LEAST = 30


def bound(source):
    return {(key.lower(), shift == "true") for key, shift in BIND.findall(source)}


def unbound(name, text, table):
    hits = []
    for number, line in enumerate(text.split("\n"), 1):
        if line.lstrip().startswith("#"):
            continue
        for chord in CHORD.findall(line):
            words = chord.split("+")[1:]
            keys = [w for w in words if w != "shift"]
            if "$" in chord or (name, chord) in ELSEWHERE:
                continue
            if len(keys) != 1 or (keys[0], "shift" in words) not in table:
                hits.append((number, chord))
    return hits


def self_test():
    table = bound("d(KEY_Q, true, Close),\n d(KEY_LEFT, false, FocusDir(Dir::Left)),")
    red = ['key "meta_l+q"', 'key "meta_l+left meta_l+q"', "key meta_r+shift+left", 'key "meta_l+w"', 'key "meta_l+shift+q+left"']
    green = ['key "meta_l+shift+q"', 'key "meta_l+left meta_l+shift+q"', '# "meta_l+q"', 'key "meta_l+$n"', 'key "ctrl+q"']
    wrong = [t for t in red if not unbound("a.exp", t, table)] + [t for t in green if unbound("a.exp", t, table)]
    for t in wrong:
        print("check-scenario-chords: self-test WRONG:", repr(t))
    return 1 if wrong else 0


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--root", default=str(pathlib.Path(__file__).resolve().parent.parent))
    parser.add_argument("--self-test", action="store_true")
    args = parser.parse_args()
    if args.self_test:
        return self_test()
    root = pathlib.Path(args.root)
    table = bound((root / "usr/tapestryd/src/chords.rs").read_text())
    if len(table) < LEAST:
        print("check-scenario-chords: only", len(table), "chords read from chords.rs -- has its table changed form?")
        return 1
    here = root / "tools/interactive"
    files = sorted([*here.glob("*.exp"), *here.glob("*.tcl")])
    if not files:
        print("check-scenario-chords: no scenario under", args.root, "-- the check read nothing")
        return 1
    bad = 0
    for path in files:
        for number, chord in unbound(path.name, path.read_text(errors="replace"), table):
            print(f"{path.relative_to(root)}:{number}: {chord} is bound to nothing (usr/tapestryd/src/chords.rs)")
            bad += 1
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
