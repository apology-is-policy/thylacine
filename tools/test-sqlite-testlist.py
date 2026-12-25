#!/usr/bin/env python3
"""tools/test-sqlite-testlist.py -- sqlite-testlist.py reads main.mk's recipes
whole, and refuses a line it does not know. build.sh runs this before it uses
the tool.
"""
import json
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
GOOD = """FUZZDATA = \\
  $(TOP)/test/one.db \\
  $(TOP)/test/two.db

fuzztest:\tfuzzcheck$(T.exe) $(FUZZDATA) sessionfuzz$(T.exe)
\t./fuzzcheck$(T.exe) $(FUZZDATA)
\t./sessionfuzz$(T.exe) run $(TOP)/test/s.db

MPTEST1=./mptester$(T.exe) mptest.db $(TOP)/mptest/crash01.test --repeat 20
mptest:\tmptester$(T.exe)
\trm -f mptest.db
\t$(MPTEST1) --journalmode DELETE
\t$(MPTEST1) --journalmode WAL

next:
"""
WANT = ["modes-exclusive", "modes-normal", "speedtest1", "fuzzcheck-one", "fuzzcheck-two",
        "sessionfuzz", "mptest-crash01-delete", "mptest-crash01-wal", "speedtest1-sha256"]
# (what changed, the text, its replacement): each must be refused.
BAD = [
    ("a third fuzz step", "\n\nMPTEST1", "\n\t./newfuzz x.db\n\nMPTEST1"),
    ("an option to fuzzcheck", "$(T.exe) $(FUZZDATA)\n\t./s", "$(T.exe) --slice 1 2 $(FUZZDATA)\n\t./s"),
    ("an option to mptester", "--repeat 20", "--repeat 20 --sync"),
    ("no rm before mptest", "\trm -f mptest.db\n", ""),
    ("one run twice", "--journalmode WAL", "--journalmode DELETE"),
    ("a variable not set", "MPTEST1=", "MPTESTX="),
    ("a variable set twice", "next:", "FUZZDATA = other.db\nnext:"),
    ("a second rule", "next:", "mptest:\n\ttrue\nnext:"),
    ("an empty recipe", "\trm -f mptest.db\n\t$(MPTEST1) --journalmode DELETE\n"
     "\t$(MPTEST1) --journalmode WAL\n", ""),
]


def run(text):
    with tempfile.TemporaryDirectory() as d:
        with open(os.path.join(d, "main.mk"), "w") as f:
            f.write(text)
        out = os.path.join(d, "out.json")
        p = subprocess.run([sys.executable, os.path.join(HERE, "sqlite-testlist.py"), "--src", d,
                            "--build", "/b", "--out", out], capture_output=True, text=True)
        names = [t["name"] for t in json.load(open(out))["tests"]] if os.path.exists(out) else None
        return p.returncode, p.stderr.strip(), names


def main():
    bad = 0
    rc, err, names = run(GOOD)
    if rc != 0 or names != WANT:
        print(f"FAIL the recipes as they stand: rc={rc} {err} {names}")
        bad += 1
    for what, old, new in BAD:
        if GOOD.count(old) != 1:
            print(f"FAIL {what}: the case does not apply")
            bad += 1
            continue
        rc, err, names = run(GOOD.replace(old, new))
        # Refused by the tool's own message, not by a traceback.
        if rc != 1 or not err.startswith("sqlite-testlist: ") or names is not None:
            print(f"FAIL {what}: rc={rc} {err[-200:]!r}, a list written: {names is not None}")
            bad += 1
    total = 1 + len(BAD)
    print(f"test-sqlite-testlist: {total - bad}/{total} cases")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
