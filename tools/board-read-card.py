#!/usr/bin/env python3
"""Make an image of a card for the machine that only reads one (usr/board-read, docs/BOARD-STORAGE-DESIGN.md section 11, step 2).

CARD is a new file: a partition table, a first partition for the firmware (empty, or the bytes of --boot), and two of ours. In
those it writes the sectors that the program reads, each with bytes of its own, and leaves holes everywhere else: a wrong
sector has the wrong bytes, whether it was written or not. WRITTEN is a new file with the one line that the RAM image takes
as /board-read.card. Both are made or none, in
directories that nobody else writes to. This never opens a device: who puts the image on a card names the card.
"""
import argparse
import os
import pathlib
import re
import stat
import struct
import sys
from typing import BinaryIO

SECTOR, MIB, ALL = 512, 1 << 20, (1 << 64) - 1
LEAST = 8192
FIRMWARE, OURS = 0x0C, 0x39


def mix(n: int) -> int:
    """splitmix64: the increment and the finalizer."""
    n = (n + 0x9E3779B97F4A7C15) & ALL
    n = ((n ^ n >> 30) * 0xBF58476D1CE4E5B9) & ALL
    n = ((n ^ n >> 27) * 0x94D049BB133111EB) & ALL
    return n ^ n >> 31


def word(salt: int, part: int, sector: int, i: int) -> int:
    return mix((mix((mix((salt + part) & ALL) + sector) & ALL) + i) & ALL)


def sector(salt: int, part: int, number: int) -> bytes:
    base = mix((mix((salt + part) & ALL) + number) & ALL)
    return b"".join(struct.pack("<Q", mix((base + i) & ALL)) for i in range(SECTOR // 8))


def places(salt: int, part: int, n: int) -> list[tuple[int, int]]:
    """What the program asks for in a partition of n sectors: where, and how many bytes. usr/board-read/src/lib.rs has its own."""
    end, middle = n * SECTOR, n // 2 * SECTOR
    asked = [(0, 4096), (end - 4096, 4096), (end - 100, 4096), (end, 4096), (middle - 2048, 4096), (middle - 1, 2), (511, 1), (511, 2),
             (100, 1000), (7 * SECTOR + 13, 3 * SECTOR + 77), (2051 * SECTOR, MIB)]
    b = 0
    while 1 << b < n:
        asked += [((1 << b) * SECTOR, SECTOR), (((1 << b) - 1) * SECTOR, SECTOR)]
        b += 1
    asked += [(word(salt, part, ALL, i) % n * SECTOR, SECTOR) for i in range(64)]
    return asked + [(0, 4096)]


def sectors(salt: int, part: int, n: int) -> list[int]:
    read = set()
    for at, length in places(salt, part, n):
        read.update(range(at // SECTOR, min(n, (at + length + SECTOR - 1) // SECTOR)))
    return sorted(read)


def table(extents: list[tuple[int, int, int]]) -> bytes:
    rows = b"".join(struct.pack("<B3sB3sII", 0, b"\xfe\xff\xff", kind, b"\xfe\xff\xff", first, count) for kind, first, count in extents)
    return b"\0" * 446 + rows.ljust(64, b"\0") + b"\x55\xaa"


def firmware(boot: pathlib.Path, most: int) -> bytes:
    # Not to wait for the other end of a pipe, which has no business here either.
    with open(boot, "rb", opener=lambda path, flags: os.open(path, flags | os.O_NONBLOCK)) as f:
        if not stat.S_ISREG(os.fstat(f.fileno()).st_mode):
            raise ValueError(f"--boot {boot} is not a regular file")
        got = f.read(most + 1)
    if len(got) > most:
        raise ValueError(f"--boot {boot} has more than the {most // MIB} MiB of the first partition")
    return got


def make(card: pathlib.Path, written: pathlib.Path, salt: int, mib: int, boot: pathlib.Path | None, first_mib: int, system_mib: int, ours=None) -> str:
    """The last partition ends with the image, so on a card of just that size its highest sectors have the card's highest addresses. `ours` gets the open
    image, the sector at which partition 3 begins and the line, puts other bytes there, and says the line."""
    if mib < 1 or mib * MIB // SECTOR > 1 << 32:
        raise ValueError("a partition table counts 2 TiB of sectors")
    if first_mib < 1:
        raise ValueError("the first partition wants 1 MiB")
    per = MIB // SECTOR
    # An odd number of sectors in one of the two, so nothing rests on a size that is round.
    system, pool = (1 + first_mib) * per, (1 + first_mib + system_mib) * per
    extents = [(FIRMWARE, per, first_mib * per), (OURS, system, system_mib * per - 3), (OURS, pool, mib * per - pool)]
    if min(count for _, _, count in extents[1:]) < LEAST:
        raise ValueError(f"each of our partitions wants {LEAST} sectors")
    line = f"salt={salt:016x} 2={extents[1][2]} 3={extents[2][2]}\n"
    first = firmware(boot, first_mib * MIB) if boot else b""
    mine = []
    try:
        # A name that is there already, or both names for one file, end here. No name is opened a second time.
        with card.open("xb") as f:
            mine.append((card, os.fstat(f.fileno())))
            with written.open("xb") as g:
                mine.append((written, os.fstat(g.fileno())))
                fill(f, salt, mib, first, extents)
                if ours:
                    line = ours(f, extents[2][1], line)
                    f.flush()
                    os.fsync(f.fileno())
                g.write(line.encode("ascii"))
    except BaseException:
        for path, made in mine:
            # A file that somebody put in its place meanwhile is theirs.
            if os.path.lexists(path) and os.path.samestat(os.lstat(path), made):
                path.unlink()
        raise
    return line


def fill(f: BinaryIO, salt: int, mib: int, boot: bytes, extents: list[tuple[int, int, int]]) -> None:
    f.truncate(mib * MIB)
    f.write(table(extents))
    f.seek(extents[0][1] * SECTOR)
    f.write(boot)
    for part, (_, first, count) in zip((2, 3), extents[1:]):
        for number in sectors(salt, part, count):
            f.seek((first + number) * SECTOR)
            f.write(sector(salt, part, number))
    f.flush()
    os.fsync(f.fileno())


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    p.add_argument("card", type=pathlib.Path)
    p.add_argument("written", type=pathlib.Path)
    p.add_argument("--mib", type=int, default=4096,
                   help="the image's size (4096). A real card wants its own, the MiB that /cardfs says at its start: on a larger one the highest bits of the address "
                        "are never used, and nobody says so. QEMU wants a power of two, and makes one of 2048 or less a card of standard capacity, which the driver refuses")
    p.add_argument("--first-mib", type=int, default=64, help="the firmware's partition (64)")
    p.add_argument("--system-mib", type=int, default=96, help="partition 2; partition 3 has all the rest (96)")
    p.add_argument("--boot", type=pathlib.Path, help="the bytes of the firmware's partition")
    p.add_argument("--salt", help="16 hex digits, else new ones: a card that was made before does not pass for this one")
    a = p.parse_args()
    if a.salt is not None and not re.fullmatch("[0-9a-f]{16}", a.salt):
        p.error("--salt wants 16 hex digits")
    try:
        line = make(a.card, a.written, int(a.salt, 16) if a.salt else int.from_bytes(os.urandom(8), "big"), a.mib,
                    a.boot, a.first_mib, a.system_mib)
    except (OSError, ValueError) as e:
        sys.exit(f"FAIL: {e}")
    print(f"{a.card}: {a.mib} MiB. {a.written}: {line}", end="")
    return 0


if __name__ == "__main__":
    sys.exit(main())
