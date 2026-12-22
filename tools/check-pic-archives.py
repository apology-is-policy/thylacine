#!/usr/bin/env python3
"""tools/check-pic-archives.py --lld LD ARCHIVE... -- is each static archive position independent?

The browser's libraries are built so that a program or a shared library can
link them (dec-2026-10-14-b3-port-policy). The compiler's default for this
system is a fixed address, so a recipe that forgets -fPIC works until the first
shared library. The linker is the judge: every member goes into a shared
object, where a relocation that needs a fixed address is an error. What the
archive leaves undefined is no error.
"""
import argparse
import subprocess
import sys


def refusal(lld, archive):
    """Why ARCHIVE cannot go into a shared object, or None."""
    r = subprocess.run([lld, "-shared", "-z", "text", "--unresolved-symbols=ignore-all", "--no-dependent-libraries",
                        "--error-limit=0", "--whole-archive", "-o", "/dev/null", archive],
                       capture_output=True, text=True, check=False)
    if r.returncode == 0:
        return None
    errors = [x for x in r.stderr.split("\n") if "error:" in x]
    return f"{len(errors)} errors, the first: {errors[0] if errors else r.stderr.strip()[-300:] or f'rc {r.returncode}'}"


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--lld", required=True)
    ap.add_argument("archive", nargs="+")
    a = ap.parse_args()
    bad = [(x, why) for x in a.archive if (why := refusal(a.lld, x))]
    for x, why in bad:
        print(f"check-pic-archives: {x} is not position independent (built without -fPIC?): {why}", file=sys.stderr)
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
