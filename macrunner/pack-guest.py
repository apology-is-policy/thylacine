#!/usr/bin/env python3
"""Pack a guest for the bundle: what tools/build.sh built, as two files the app unpacks at its first
run (docs/MAC-RUNNER.md 4.7; app/src/install.rs reads them).

usage: pack-guest.py [--developer] <build directory> <output directory>
       pack-guest.py --check <output directory> [<text>...]

  manifest   what the files are called, how long they are, and where in them their bytes belong
  data       those bytes, one run after another

A pool is a file of many gigabytes with little in it. A bundle's signature is made over every byte a
file seems to have, the empty ones too, and so is each check of it; packed, it is made over what is
there. The pool is the one the build baked and not the one its guests have written to since.

An image whose accounts have the passwords that are in this repository is refused: it is a developer's,
and --developer says that it is meant to be. --check refuses a packed guest that has those passwords in
it, or one of the texts (the builder's home). What is in the pool cannot be looked at: it is encrypted."""
import os
import sys

BLOCK = 64 * 1024
EMPTY = bytes(BLOCK)
# The name each has for the app, which is its name in a build directory, and the file it is made from.
FILES = [
    ("kernel/thylacine.bin", "kernel/thylacine.bin"),
    ("ramfs.cpio", "ramfs.cpio"),
    ("disk.img", "disk.img"),
    ("fixtures/pool.img", "fixtures/pool.img.baked-snapshot"),
]
# joey.c's, for the first of the two accounts it makes in an image that has them.
PUBLIC_PASSWORD = b"correct-horse-battery-staple-v1"
KEY = "fixtures/system.key.baked-snapshot"


def die(why):
    sys.exit(f"pack-guest.py: {why}")


def runs(fd, size):
    """The parts of the file that are not all zeros, as (offset, length), in whole blocks."""
    found = []
    at = 0
    while at < size:
        try:
            first = os.lseek(fd, at, os.SEEK_DATA)
        except OSError:  # nothing but a hole is left
            break
        hole = os.lseek(fd, first, os.SEEK_HOLE)
        at = first // BLOCK * BLOCK
        while at < min(hole, size):
            block = os.pread(fd, min(BLOCK, size - at), at)
            if not block:
                die("a file became shorter while it was read")
            if block != EMPTY[: len(block)]:
                if found and sum(found[-1]) == at:
                    found[-1] = (found[-1][0], found[-1][1] + len(block))
                else:
                    found.append((at, len(block)))
            at += len(block)
    return found


def copy(fd, at, length, out):
    while length:
        part = os.pread(fd, min(1 << 20, length), at)
        if not part:
            die("a file became shorter while it was read")
        out.write(part)
        at += len(part)
        length -= len(part)


def contains(path, words):
    with open(path, "rb") as f:
        tail = b""
        while part := f.read(1 << 20):
            if words in tail + part:
                return True
            tail = part[-len(words):]
    return False


def check(data, texts):
    if not os.path.isfile(data):
        die(f"no {data}")
    if contains(data, PUBLIC_PASSWORD):
        die("this guest has accounts with public passwords: it is a developer's")
    for text in texts:
        if contains(data, text.encode()):
            die(f"this guest has {text} in it")


def main():
    args = sys.argv[1:]
    developer = "--developer" in args
    args = [a for a in args if a != "--developer"]
    if len(args) >= 2 and args[0] == "--check":
        return check(os.path.join(args[1], "data"), args[2:])
    if len(args) != 2 or any(a.startswith("-") for a in args):
        die("usage: pack-guest.py [--developer] <build directory> <output directory> | --check <output directory> [<text>...]")
    build, out = args
    for _, source in FILES:
        if not os.path.isfile(os.path.join(build, source)):
            die(f"no {source} in {build}: tools/build.sh makes it")
    ramfs = os.path.join(build, "ramfs.cpio")
    # The pool opens with the key of its own bake, and the ramfs is what has it.
    with open(os.path.join(build, KEY), "rb") as f:
        key = f.read()
    if len(key) < 32 or not contains(ramfs, key):
        die("the ramfs has not the key of the baked pool: they are of two bakes, and the pool would not open")
    if contains(ramfs, PUBLIC_PASSWORD) and not developer:
        die("this image has accounts with public passwords (DEV_ACCOUNTS): it is not one to give to people."
            " --developer packs it all the same")

    os.makedirs(out, exist_ok=False)
    lines = ["thylacine guest 1"]
    total = 0
    with open(os.path.join(out, "data"), "wb") as data:
        for name, source in FILES:
            fd = os.open(os.path.join(build, source), os.O_RDONLY)
            size = os.fstat(fd).st_size
            found = runs(fd, size)
            lines.append(f"file {name} {size} {len(found)}")
            for at, length in found:
                lines.append(f"run {at} {length}")
                copy(fd, at, length, data)
                total += length
            os.close(fd)
    lines.append(f"end {total}")
    with open(os.path.join(out, "manifest"), "w", encoding="ascii") as f:
        f.write("\n".join(lines) + "\n")
    print(f"==> the guest: {total >> 20} MiB in {out}")


main()
