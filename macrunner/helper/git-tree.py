#!/usr/bin/env python3
"""git-tree.py <directory>: the id git gives this directory as a tree, from the files themselves.

What a checkout is, whoever fetched it and however long it lay there: the names, the bytes, which files
are programs and where links point. `git rev-parse <commit>^{tree}` prints the same for a whole commit.
"""
import hashlib
import os
import stat
import sys


def oid(kind, data):
    return hashlib.sha1(b"%s %d\0" % (kind, len(data)) + data).digest()


def tree(path):
    entries = []
    with os.scandir(path) as it:
        for e in it:
            mode = e.stat(follow_symlinks=False).st_mode
            if stat.S_ISDIR(mode):
                below = tree(e.path)
                if below is not None:  # git has no empty directories
                    entries.append((e.name + b"/", b"40000", e.name, below))
            elif stat.S_ISLNK(mode):
                entries.append((e.name, b"120000", e.name, oid(b"blob", os.readlink(e.path))))
            elif stat.S_ISREG(mode):
                with open(e.path, "rb") as f:
                    entries.append((e.name, b"100755" if mode & 0o100 else b"100644", e.name, oid(b"blob", f.read())))
            else:
                sys.exit(f"git-tree.py: {os.fsdecode(e.path)} is neither a file, a directory nor a link")
    if not entries:
        return None
    # git sorts a directory as if its name ended in a slash.
    return oid(b"tree", b"".join(b"%s %s\0%s" % (m, n, i) for _, m, n, i in sorted(entries)))


if len(sys.argv) != 2:
    sys.exit(__doc__)
found = tree(os.fsencode(sys.argv[1]))
if found is None:
    sys.exit(f"git-tree.py: nothing is in {sys.argv[1]}")
print(found.hex())
