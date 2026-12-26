#!/usr/bin/env python3
"""Pack a guest for the bundle: what tools/build.sh built, as two files the app unpacks at its first
run (docs/MAC-RUNNER.md 4.7; app/src/install.rs reads them).

usage: pack-guest.py [--developer] <build directory> <output directory>
       pack-guest.py --check <output directory> [<text>...]

  manifest   what the files are called, how long they are, and where in them their bytes belong
  data       those bytes, one run after another; the manifest ends with their number and their SHA-256, by which
             the app knows whether a system it finds was made from this guest

A pool is a file of many gigabytes with little in it. A bundle's signature is made over every byte a
file seems to have, the empty ones too, and so is each check of it; packed, it is made over what is
there. The pool is the one the build baked and not the one its guests have written to since, and the
disk of the block tests, which they write to as well, is made anew. The disk with the system's files is as
the bake left it, since no guest can write to it (docs/SYSTEM-DISK-DESIGN.md).

An image for people is one that tools/build.sh made with FIRST_START=y: nobody owns it, and each copy asks
for its owner (docs/FIRST-START.md). Every other one has the system's own identity in its pool, under a
passphrase and a recovery phrase that are in this repository, whatever accounts it has; the pool is
encrypted, so nothing here can look for them, and what the bake wrote down is asked. Without --developer,
which says that such an image is meant, it is refused. The pool, the kernel and the ramfs can be of three builds, so each
has to say for itself that it is for people (tools/build-config.sh, bc_say_whom), and neither the accounts' public password
nor the test levers' own words may be in the ramfs, nor a file that tools/people-image.list does not let in. Beside
what is packed a file says whom it is for (`for`), and one which commit of this repository and of Stratum's it was made
from (`from`), for a release to name.
--check refuses a guest that is not for people in so many words, and one that has the accounts' public
password or a test lever in it, a ramfs with another file than the list has, or one of the texts (the builder's home)."""
import hashlib
import os
import subprocess
import sys
import tempfile

BLOCK = 64 * 1024
EMPTY = bytes(BLOCK)
# The name each has for the app, which is its name in a build directory, and the file it is made from.
FILES = [
    ("kernel/thylacine.bin", "kernel/thylacine.bin"),
    ("ramfs.cpio", "ramfs.cpio"),
    ("disk.img", "disk.img"),
    ("fixtures/system.img", "fixtures/system.img"),
    ("fixtures/pool.img", "fixtures/pool.img.baked-snapshot"),
]
# joey.c's, for the first of the two accounts it makes in an image that has them.
PUBLIC_PASSWORD = b"correct-horse-battery-staple-v1"
# What a program says that was built with the display stack's test levers (tools/build.sh TEST_LEVER_LINE).
LEVERS = b"test levers compiled in"
KEY = "fixtures/system.key.baked-snapshot"
LAST_KEY = "fixtures/system.key"
# What opens the system's disk, and the text by which joey knows that it is this ramfs's.
SYSTEM_KEY, SYSTEM_VERSION = "fixtures/system-disk.key", "fixtures/system-disk.version"
CONTENTS = "pool-contents"
MARK = "for"
PEOPLE, DEVELOPER = "people\n", "a developer\n"
TOOLS = os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", "tools")
MKDISK = os.path.join(TOOLS, "mkdisk.py")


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


def copy(fd, at, length, out, digest):
    while length:
        part = os.pread(fd, min(1 << 20, length), at)
        if not part:
            die("a file became shorter while it was read")
        out.write(part)
        digest.update(part)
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


WORDS = ("owner=", "not-for-people=", "builder-paths=", "test-secrets=", "people-list=")


def ownerless(build, key):
    """Whether the pool with this key was baked without an owner. The word of the last bake counts only
    when the pool is that bake's: one that was cut short leaves its word beside the pool of the one before."""
    try:
        with open(os.path.join(build, CONTENTS)) as f:
            said = [line for line in f.read().splitlines() if line.startswith(WORDS)]
        with open(os.path.join(build, LAST_KEY), "rb") as f:
            return said == ["owner=none", "not-for-people=", "builder-paths=none", "test-secrets=none", "people-list=kept"] and f.read() == key
    except FileNotFoundError:
        return False


def for_people(path):
    """Whether the build that made this file said that it is for people, and of these bytes."""
    try:
        with open(path + ".for", "rb") as f:
            said = f.readline()
        with open(path, "rb") as f:
            return said == b"people " + hashlib.sha256(f.read()).hexdigest().encode() + b"\n"
    except FileNotFoundError:
        return False


def sources(build):
    """What the kernel, the ramfs and the pool say that they were made from, by repository, in lines."""
    said = {name: set() for name in ("thylacine", "stratum")}
    for path, between in ("kernel/thylacine.bin.for", " "), ("ramfs.cpio.for", " "), (CONTENTS, "="):
        try:
            with open(os.path.join(build, path)) as f:
                lines = dict(line.rstrip("\n").split(between, 1) for line in f if between in line)
        except FileNotFoundError:
            lines = {}
        for name, found in said.items():
            found.add(lines.get(name) or "none")
    return "".join(f"{name} {found.pop() if len(found) == 1 else 'several'}\n" for name, found in said.items())


def only_listed(ramfs):
    """Ends here if the ramfs has a file that the list of what people get does not let in, or lacks one that it does, and
    says which."""
    if subprocess.run([sys.executable, "-B", os.path.join(TOOLS, "people-image.py"), "archive", ramfs]).returncode:
        die("the ramfs is not what an image for people has (above), or could not be looked at")


def take_out(out, name, path):
    """Writes one file of a packed guest to path, laid out as the app lays it out."""
    with open(os.path.join(out, "manifest"), encoding="ascii") as m, open(os.path.join(out, "data"), "rb") as data, open(path, "wb") as f:
        at, mine = 0, False
        for line in m:
            words = line.split()
            if words[0] == "file":
                mine = words[1] == name
                if mine:
                    f.truncate(int(words[2]))
            elif words[0] == "run":
                if mine:
                    f.seek(int(words[1]))
                    copy(data.fileno(), at, int(words[2]), f, hashlib.sha256())
                at += int(words[2])


def check(data, texts):
    if not os.path.isfile(data):
        die(f"no {data}")
    try:
        with open(os.path.join(os.path.dirname(data), MARK)) as f:
            whose = f.read(64)
    except FileNotFoundError:
        die("nothing says whom this guest is for: only one that is for people goes to people")
    if whose != PEOPLE:
        die("this guest is a developer's: its secrets are in the repository")
    if contains(data, PUBLIC_PASSWORD):
        die("this guest has accounts with public passwords: it is a developer's")
    if contains(data, LEVERS):
        die("this guest has test levers in it: it is a developer's")
    for text in texts:
        if contains(data, text.encode()):
            die(f"this guest has {text} in it")
    with tempfile.NamedTemporaryFile(prefix="ramfs.") as f:
        take_out(os.path.dirname(data), "ramfs.cpio", f.name)
        only_listed(f.name)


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
    for name, least, what in (SYSTEM_KEY, 32, "key"), (SYSTEM_VERSION, 1, "version"):
        try:
            with open(os.path.join(build, name), "rb") as f:
                of_disk = f.read()
        except FileNotFoundError:
            die(f"no {name} in {build}: tools/build.sh makes it with the system's disk")
        if len(of_disk) < least or not contains(ramfs, of_disk):
            die(f"the ramfs has not the {what} of the system's disk: they are of two bakes, and it would not start")
    if not developer and not ownerless(build, key):
        die("this image's system passphrase and recovery phrase are in this repository: it is not one to give to"
            " people, which tools/build.sh makes with FIRST_START=y. --developer packs it all the same")
    for name in ("kernel/thylacine.bin", "ramfs.cpio"):
        if not developer and not for_people(os.path.join(build, name)):
            die(f"{name} does not say that it is for people: a build with FIRST_START=y did not make it")
    if not developer and contains(ramfs, PUBLIC_PASSWORD):
        die("the ramfs has the accounts' public password in it: it is a developer's")
    if not developer and contains(ramfs, LEVERS):
        die("the ramfs has programs with test levers in it: it is a developer's")
    if not developer:
        only_listed(ramfs)

    os.makedirs(out, exist_ok=False)
    with open(os.path.join(out, MARK), "w") as f:
        f.write(DEVELOPER if developer else PEOPLE)
    with open(os.path.join(out, "from"), "w") as f:
        f.write(sources(build))
    disk = os.path.join(out, "disk.img")
    size = os.path.getsize(os.path.join(build, "disk.img"))
    subprocess.run([sys.executable, "-B", MKDISK, disk, str(size)], check=True, stdout=subprocess.DEVNULL)
    lines = ["thylacine guest 1"]
    total = 0
    digest = hashlib.sha256()
    with open(os.path.join(out, "data"), "wb") as data:
        for name, source in FILES:
            fd = os.open(disk if name == "disk.img" else os.path.join(build, source), os.O_RDONLY)
            size = os.fstat(fd).st_size
            found = runs(fd, size)
            lines.append(f"file {name} {size} {len(found)}")
            for at, length in found:
                lines.append(f"run {at} {length}")
                copy(fd, at, length, data, digest)
                total += length
            os.close(fd)
    os.remove(disk)
    lines.append(f"end {total} {digest.hexdigest()}")
    with open(os.path.join(out, "manifest"), "w", encoding="ascii") as f:
        f.write("\n".join(lines) + "\n")
    print(f"==> the guest: {total >> 20} MiB in {out}")


main()
