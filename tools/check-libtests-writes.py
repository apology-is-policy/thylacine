#!/usr/bin/env python3
"""tools/check-libtests-writes.py -- may the user who runs the library tests
write where the tests write?

The staged tree is the system's. Over each directory that `writable` lists the
user binds one of their own (ls-libs.exp), and what a test makes lands there. Such
a union covers the directory alone, not the staged directories below it: a file
made in one of those is refused on the device, and by nothing before it, since on
the build host the tree is the tester's own. So whatever a manifest says a test
makes has to have a `writable` directory as its nearest staged parent. What a
program writes by itself no manifest shows; its working directory is held to the
same rule when it is not staged.

  check-libtests-writes.py --stage ROOT --writable LIST MANIFEST...

ROOT holds the device's tree (ROOT/var/lib_tests/...).
"""
import argparse
import os
import sys


def tests_of(manifest):
    """Each test as (name, cwd, [(builtin, [arg...], {stdin, stdout, stderr})...])."""
    name = cwd = None
    steps = []
    for line in open(manifest, encoding="utf-8"):
        key, _, rest = line.rstrip("\n").partition(" ")
        if key == "test":
            name, cwd, steps = rest, None, []
        elif key == "cwd":
            cwd = rest
        elif key == "step":
            steps.append(["", [], {}])
        elif key == "builtin":
            steps[-1][0] = rest
        elif key == "arg":
            steps[-1][1].append(rest)
        elif key in ("stdout", "stderr"):
            steps[-1][2][key] = rest
        elif key == "end":
            yield name, cwd, steps


def made(cwd, steps, staged):
    """What the test makes, as (what it is, device path)."""
    if not staged(cwd):
        yield "its directory", cwd
    for builtin, argv, to in steps:
        for k, p in to.items():
            yield k, os.path.normpath(os.path.join(cwd, p))
        if builtin == "copy":
            yield "a copy", os.path.normpath(os.path.join(cwd, argv[1]))
        elif builtin == "mkdir":
            p = os.path.normpath(os.path.join(cwd, argv[0]))
            if not staged(p):
                yield "a directory", p


def refused(p, root, staged, writable):
    """The staged thing that stands in the way of making `p`, or None."""
    if not p.startswith(root + "/"):
        return None
    if staged(p):
        return p
    while not staged(p):
        p = os.path.dirname(p)
    return None if p in writable else p


def check(stage, writable, manifests, root="/var/lib_tests"):
    def staged(p):
        return p == "/" or os.path.lexists(stage + p)

    bad = {}
    n = 0
    for m in manifests:
        for name, cwd, steps in tests_of(m):
            n += 1
            for what, p in made(cwd, steps, staged):
                by = refused(p, root, staged, writable)
                if by:
                    bad.setdefault((os.path.basename(m), by), []).append((name, what, p))
    return n, bad


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--stage", required=True)
    ap.add_argument("--writable", required=True)
    ap.add_argument("manifest", nargs="+")
    args = ap.parse_args()
    with open(args.writable, encoding="utf-8") as f:
        writable = {l.strip() for l in f if l.strip()}
    if not writable:
        print(f"check-libtests-writes: {args.writable} lists nothing", file=sys.stderr)
        return 1
    n, bad = check(args.stage.rstrip("/"), writable, args.manifest)
    if n == 0:
        print("check-libtests-writes: the manifests hold no test", file=sys.stderr)
        return 1
    for (m, by), who in sorted(bad.items()):
        name, what, p = who[0]
        print(f"check-libtests-writes: {m}: {len(who)} times a test makes something under the staged {by}, "
              f"which no user may write to; the first is {name}: {what}, {p}", file=sys.stderr)
    print(f"check-libtests-writes: {n} tests, {sum(map(len, bad.values()))} refusals")
    return 1 if bad else 0


if __name__ == "__main__":
    sys.exit(main())
