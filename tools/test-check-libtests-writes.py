#!/usr/bin/env python3
"""tools/test-check-libtests-writes.py -- what check-libtests-writes.py refuses."""
import os
import subprocess
import sys
import tempfile

HERE = os.path.dirname(os.path.abspath(__file__))
T = "/var/lib_tests"
W = [f"{T}/a/build"]


def test(*lines, cwd=f"{T}/a/build", name="t"):
    return "\n".join((f"test {name}", f"cwd {cwd}") + lines + ("end", ""))


GOOD = (
    ("a file in a listed directory", test("step", "arg x", "stdout out.txt")),
    ("a directory of its own below it", test("step", "arg x", f"stderr {T}/a/build/new/deep/err")),
    ("a working directory of its own", test("step", "arg x", "stdout o", cwd=f"{T}/a/build/run/1")),
    ("a copy into it", test("step", "builtin copy", f"arg {T}/a/build/in/f", "arg g")),
    ("a directory it makes", test("step", "builtin mkdir", f"arg {T}/a/build/run/1/log")),
    ("a directory that is there", test("step", "builtin mkdir", f"arg {T}/a/build/in")),
    ("a staged working directory it only reads in", test("step", "builtin cmp", "arg f", "arg f", cwd=f"{T}/a/build/in")),
    ("a file elsewhere", test("step", "arg x", "stdout /tmp/o")),
)
BAD = (
    ("a file in a staged directory below a listed one", f"{T}/a/build/in", test("step", "arg x", f"stdout {T}/a/build/in/o")),
    ("a relative one", f"{T}/a/build/in", test("step", "arg x", "stderr in/o")),
    ("a file beside the listed directory", f"{T}/a", test("step", "arg x", f"stdout {T}/a/o")),
    ("a working directory below a staged one", f"{T}/a/build/in", test("step", "arg x", cwd=f"{T}/a/build/in/run/1")),
    ("a copy", f"{T}/a/build/in", test("step", "builtin copy", "arg x", "arg in/y")),
    ("a directory it makes", f"{T}/a/build/in", test("step", "builtin mkdir", "arg in/log")),
    ("a file that is staged", f"{T}/a/build/in/f", test("step", "arg x", "stdout in/f")),
    ("the second test of two", f"{T}/a/build/in", test("step", "arg x") + test("step", "arg x", "stdout in/o", name="u")),
)


def main():
    n = bad = 0
    with tempfile.TemporaryDirectory() as d:
        os.makedirs(f"{d}/stage{T}/a/build/in")
        open(f"{d}/stage{T}/a/build/in/f", "w").close()

        def run(text, writable=W):
            with open(f"{d}/m", "w") as f:
                f.write(f"lib a\ncount 1\nlogs /tmp/l\n{text}")
            with open(f"{d}/w", "w") as f:
                f.write("".join(w + "\n" for w in writable))
            return subprocess.run([sys.executable, f"{HERE}/check-libtests-writes.py", "--stage", f"{d}/stage",
                                   "--writable", f"{d}/w", f"{d}/m"], capture_output=True, text=True)

        def case(what, ok, p):
            nonlocal n, bad
            n += 1
            if not ok:
                bad += 1
                print(f"FAIL {what}: rc {p.returncode}: {p.stderr or p.stdout}")
        for what, text in GOOD:
            p = run(text)
            case(what, p.returncode == 0 and not p.stderr, p)
        for what, by, text in BAD:
            p = run(text)
            case(what, p.returncode == 1 and f"under the staged {by}, " in p.stderr, p)
        p = run(BAD[0][2], W + [f"{T}/a/build/in"])
        case("the same directory, listed", p.returncode == 0, p)
        p = run(GOOD[0][1], [])
        case("an empty list", p.returncode == 1 and "lists nothing" in p.stderr, p)
        p = run("")
        case("no test", p.returncode == 1 and "hold no test" in p.stderr, p)
    print(f"test-check-libtests-writes: {n - bad}/{n} cases")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
