#!/usr/bin/env python3
"""tools/sqlite-testlist.py -- SQLite's test recipes as a CTest list.

SQLite registers its tests with no harness this build reads: main.mk's
`fuzztest` and `mptest` targets are command lines. This prints them in CTest's
JSON shape, so tools/libtests-manifest.py translates them like the other
libraries' lists, and adds the three this port owes (OWN below). Every line of
the two recipes must be one of the shapes here: an upstream that adds or
changes one is refused, not dropped.

  sqlite-testlist.py --src TREE --build DIR --out F

`./fuzzcheck DB...` becomes a test for each database: upstream's testrunner
splits it too (main.mk's note above the target). `rm -f mptest.db` is left out:
mptester unlinks its database itself before it opens it.
"""
import argparse
import json
import os
import re
import shlex
import sys

# speedtest1's SQL output at --size 5 is the same for every build of a
# release: its SHA-256, from a native build of 3.55.0 (three runs, -O0). A new
# pin recomputes it.
SPEED_SHA256 = "640db189de00672366148249bddcd80e4027551baeb0ee7a0b757a3163f2ab20"


def die(msg):
    print(f"sqlite-testlist: {msg}", file=sys.stderr)
    sys.exit(1)


def logical_lines(text):
    """The makefile's lines with continuations joined; a recipe line keeps its tab."""
    out, cur = [], ""
    for line in text.split("\n"):
        if line.endswith("\\"):
            cur += line[:-1] + " "
            continue
        out.append(cur + line)
        cur = ""
    return out


class Makefile:
    def __init__(self, path):
        self.lines = logical_lines(open(path).read())
        self.vars = {}
        for line in self.lines:
            m = re.match(r"([A-Za-z0-9_.]+)\s*=\s*(.*)$", line)
            if m:
                if m[1] in self.vars and self.vars[m[1]] != m[2].strip():
                    self.vars[m[1]] = None      # two values: usable by nobody here
                else:
                    self.vars[m[1]] = m[2].strip()

    def expand(self, text, given):
        for _ in range(20):
            m = re.search(r"\$\(([^()]*)\)", text)
            if not m:
                return text
            v = given.get(m[1], self.vars.get(m[1]))
            if v is None:
                die(f"main.mk: $({m[1]}) has no single value")
            text = text[:m.start()] + v + text[m.end():]
        die("main.mk: a variable expands without end")

    def recipe(self, target, given):
        at = [i for i, l in enumerate(self.lines) if l.startswith(target + ":")]
        if len(at) != 1:
            die(f"main.mk has {len(at)} rules for {target}")
        out = []
        for line in self.lines[at[0] + 1:]:
            if not line.startswith("\t"):
                break
            out.append(shlex.split(self.expand(line, given)))
        if not out:
            die(f"main.mk's {target} has no recipe")
        return out


def fuzztest(recipe, src, build):
    tests = []
    for argv in recipe:
        if argv[0] == "./fuzzcheck" and len(argv) > 1 and all(a.endswith(".db") for a in argv[1:]):
            tests += [(f"fuzzcheck-{os.path.basename(db)[:-3]}", [f"{build}/fuzzcheck", db])
                      for db in argv[1:]]
        elif argv[:2] == ["./sessionfuzz", "run"] and len(argv) == 3:
            tests.append(("sessionfuzz", [f"{build}/sessionfuzz", "run", argv[2]]))
        else:
            die(f"main.mk's fuzztest has a line this does not know: {' '.join(argv)}")
    return tests


def mptest(recipe, src, build):
    tests = []
    if recipe[0] != ["rm", "-f", "mptest.db"]:
        die(f"main.mk's mptest starts with {' '.join(recipe[0])}")
    for argv in recipe[1:]:
        if len(argv) != 7 or argv[:2] != ["./mptester", "mptest.db"] or \
                argv[3] != "--repeat" or argv[5] != "--journalmode" or \
                not argv[2].startswith(f"{src}/mptest/") or not argv[2].endswith(".test"):
            die(f"main.mk's mptest has a line this does not know: {' '.join(argv)}")
        script = os.path.basename(argv[2])[:-5]
        tests.append((f"mptest-{script}-{argv[6].lower()}", [f"{build}/mptester"] + argv[1:]))
    return tests


def own(build):
    """The port's own: the browser library's locking mode with its control
    (usr/ports/sqlite/tests/sqlite-modes.c), and speedtest1, which main.mk
    builds and never runs."""
    return [
        ("modes-exclusive", [f"{build}/modes-exclusive", "exclusive", "."]),
        ("modes-normal", [f"{build}/modes-normal", "normal", "."]),
        ("speedtest1", [f"{build}/speedtest1", "--size", "5", "--verify",
                        "--output", "speed.out", "speed.db"]),
    ]


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", required=True)
    ap.add_argument("--build", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    mk = Makefile(os.path.join(args.src, "main.mk"))
    given = {"TOP": args.src, "T.exe": ""}
    tests = own(args.build)
    tests += fuzztest(mk.recipe("fuzztest", given), args.src, args.build)
    tests += mptest(mk.recipe("mptest", given), args.src, args.build)
    names = [n for n, _ in tests]
    if len(set(names)) != len(names):
        die(f"two tests of one name: {' '.join(sorted(n for n in set(names) if names.count(n) > 1))}")
    cwd = {"name": "WORKING_DIRECTORY", "value": args.build}
    out = [{"name": n, "command": c, "properties": [cwd]} for n, c in tests]
    out.append({"name": "speedtest1-sha256", "command": ["cmake", "-E", "sha256sum", "speed.out"],
                "properties": [cwd, {"name": "DEPENDS", "value": ["speedtest1"]},
                               {"name": "PASS_REGULAR_EXPRESSION", "value": [f"^{SPEED_SHA256}  "]}]})
    with open(args.out, "w") as f:
        json.dump({"kind": "ctestInfo", "version": {"major": 1, "minor": 0}, "tests": out}, f, indent=1)
    print(f"sqlite-testlist: {len(out)} tests")


if __name__ == "__main__":
    main()
