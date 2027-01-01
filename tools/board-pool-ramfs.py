#!/usr/bin/env python3
"""Build the initrd that has Stratum's server write files to a card that may be lost, or its QEMU rehearsal.

CARD and KEY are the line and the key file that board-pool-card.py made with the pool. SERVER is the stratumd of tools/build.sh stratumd,
and its digest has to be given: the image says nothing of where it came from. Give a new output name. --check compares the whole file to a
fresh build. The choice is mandatory. No image is a boot authorization, and each has a key in it that opens its pool.
Keep the physical one offline until BOARD-STORAGE-DESIGN section 14 is satisfied.
"""
import argparse
import hashlib
import importlib.util
import io
import os
from pathlib import Path
import re
import stat
import subprocess
import sys
import tempfile


def load(name):
    spec = importlib.util.spec_from_file_location(name.replace("-", "_"), Path(__file__).resolve().with_name(name + ".py"))
    module = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(module)
    return module


writer = load("board-write-ramfs")
ram, reads = writer.ram, writer.card.reads

LINE, KEY, SERVER = "board-pool.card", "bin/system.key", "bin/stratumd"
CARD = re.compile(rb"start=[12] salt=[0-9a-f]{16} 2=([1-9][0-9]{0,9}) 3=([1-9][0-9]{0,9})\n")
# Stratum's include/stratum/keyfile.h: a magic, a version and the two halves. One with a passphrase has another magic, and nobody could type it.
KEYED, KEY_SIZE = b"KFIL\x01\0\0\0", 3656
FIRST = ("bin/joey", "board-pool", (b"board-pool: ", b"/bin/warden", b"/bin/stratumd", b"/" + LINE.encode(), b"/" + KEY.encode(), b"card-notice=3,4", b"STAYING\n", b"WRITE\n", b"--read-only",
                                    b"THE POOL IS CLOSED AND READS BACK", b"NOTHING WAS WRITTEN", b"IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO"))
# The options that board-pool starts it with, and the lines that it waits for.
SAYS = (b"stratumd: serving %s on %s (backlog=%d, msize=%u, ds=%llu, ro=%d)\n", b"stratumd: /ctl/ on %s\n", b"stratumd: bound and ready (serving %s)\n", b"stratumd: clean shutdown\n", b"all is committed: stopping\n", b"gives no lock; that server alone keeps a second daemon out\n",
        b"--device-fd", b"--listen", b"--keyfile", b"--ctl-listen", b"--system-uid", b"--fs-workers", b"--commit-interval", b"--read-only")
PROFILES = {name: (FIRST, *roles[1:]) for name, roles in writer.PROFILES.items()}


def short(path, size):
    info = path.lstat()
    if not stat.S_ISREG(info.st_mode) or info.st_size >= size:
        raise ValueError(f"{path} is no regular file of fewer than {size} bytes")
    return path.read_bytes()


def told(path):
    line = short(path, 128)
    m = CARD.fullmatch(line)
    if not m or min(map(int, m.groups())) < reads.LEAST or sum(map(int, m.groups())) >= 1 << 32:
        raise ValueError("expected the line from board-pool-card.py")
    return line


def key(path):
    data = short(path, KEY_SIZE + 1)
    if len(data) != KEY_SIZE or not data.startswith(KEYED) or not any(data[8:]):
        raise ValueError(f"{path} is no key file without a passphrase")
    if path.lstat().st_mode & 0o077:
        raise ValueError(f"{path} can be read by others")
    return data


def server(path, digest):
    data = ram.executable(path)
    if hashlib.sha256(data).hexdigest() != digest:
        raise ValueError(f"{path} has another digest than the one given")
    if any(m not in data for m in SAYS) or b"QEMU ONLY" in data:
        raise ValueError(f"{path} is not the server that board-pool starts")
    return data


def archive(release, profile, line, secret, daemon):
    out = io.BytesIO()
    writer.programs(out, release, profile, PROFILES[profile])
    writer.mkcpio.emit_entry(out, SERVER, daemon, 0o100555)
    writer.mkcpio.emit_entry(out, KEY, secret, 0o100400)
    writer.mkcpio.emit_entry(out, LINE, line, 0o100444)
    writer.mkcpio.emit_trailer(out)
    return out.getvalue()


def verify(path, expected, profile):
    members = {"bin": 0o040555, SERVER: 0o100555, KEY: 0o100400, LINE: 0o100444}
    members.update({name: 0o100555 for name, _, _ in PROFILES[profile]})
    ram.check(path, expected, members)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    mode = parser.add_mutually_exclusive_group(required=True)
    for name in PROFILES:
        mode.add_argument("--" + name, dest="profile", action="store_const", const=name)
    for name in ("card", "key", "server"):
        parser.add_argument(name, type=Path)
    parser.add_argument("digest", help="the server's sha256")
    parser.add_argument("file", type=Path)
    parser.add_argument("--check", action="store_true", help="compare only, without writing the file")
    args = parser.parse_args()
    if not args.check and os.path.lexists(args.file):
        parser.error("give a new file name or use --check")
    rest = told(args.card), key(args.key), server(args.server, args.digest)
    build = ram.ROOT / "build"
    build.mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="board-pool-", dir=build) as target:
        expected = archive(writer.link(Path(target), args.profile, "board-pool"), args.profile, *rest)

        def compare(path, data):
            verify(path, data, args.profile)

        if not args.check:
            ram.publish_new(args.file, expected, compare, ".board-pool-")
        compare(args.file, expected)
    label = "QEMU ONLY" if args.profile != "cm4" else "CM4, WRITES FILES TO THE CARD"
    print(f"{label}  start {rest[0][6:7].decode()}  {args.file}  {len(expected)} bytes  sha256 {hashlib.sha256(expected).hexdigest()}")


if __name__ == "__main__":
    try:
        main()
    except (OSError, ValueError, subprocess.CalledProcessError) as error:
        sys.exit(f"board-pool-ramfs: {error}")
