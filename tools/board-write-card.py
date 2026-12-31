#!/usr/bin/env python3
"""The card for the machine that writes to one (usr/board-read's board-write, docs/BOARD-STORAGE-DESIGN.md section 13), and what is on it afterwards.

make CARD WRITTEN [--mib N] [--boot FILE] ...   a new image, and the one line that the RAM archive takes as /board-write.card
judge BEFORE AFTER WRITTEN                      two images of one card, from before the start and from behind it

`make` puts the old bytes into every sector that will be written and into the eight on both sides. `judge` compares every byte: what the list of
writes leaves where it writes, and the same as before everywhere else. Of a start that ended early it says which writes are there.
The list is made here anew and not taken from the program: usr/board-read/src/write.rs has its own. This never opens a device.
"""
import argparse
import importlib.util
import mmap
import os
import pathlib
import re
import struct
import sys

HERE = pathlib.Path(__file__).resolve().parent
spec = importlib.util.spec_from_file_location("board_read_card", HERE / "board-read-card.py")
reads = importlib.util.module_from_spec(spec)
spec.loader.exec_module(reads)
SECTOR, MIB, ALL, mix = reads.SECTOR, reads.MIB, reads.ALL, reads.mix
BESIDE, PIECE = 8, 64 * 1024
LINE = re.compile(rb"new=([0-9a-f]{16}) salt=([0-9a-f]{16}) 2=([1-9][0-9]{0,9}) 3=([1-9][0-9]{0,9})\n")


class Alike(ValueError):
    """A write leaves a sector as it was at some time before, so nobody could see it there. One of 64 plans has that, where a write has one byte of a sector."""


def word(new: int, write: int, sector: int, i: int) -> int:
    return mix((mix((mix((mix((new + 3) & ALL) + write) & ALL) + sector) & ALL) + i) & ALL)


def fresh(new: int, write: int, sector: int) -> bytes:
    """What one write has for a sector, whether it writes all of it or not."""
    base = mix((mix((mix((new + 3) & ALL) + write) & ALL) + sector) & ALL)
    return b"".join(struct.pack("<Q", mix((base + i) & ALL)) for i in range(SECTOR // 8))


def writes(new: int, n: int) -> list[tuple[int, int]]:
    """Place and length of each, in the order in which they go out, in a partition of n sectors."""
    end, middle = n * SECTOR, n // 2 * SECTOR
    scattered = [word(new, ALL, ALL, i) % n * SECTOR for i in range(64)]
    bits = [(1 << b) * SECTOR for b in range(n.bit_length()) if 1 << b < n]
    return [(0, 4096), (end - 4096, 4096), (2051 * SECTOR, MIB), (100, 1000), (511, 2), (7 * SECTOR + 13, 3 * SECTOR + 77), (middle - 2048, 4096), (middle - 1, 2), (end - 100, 100),
            *((at, SECTOR) for at in bits + scattered), (0, 4096), (end - SECTOR, SECTOR), (scattered[0], SECTOR), (2051 * SECTOR + 100_000, 200_000)]


def covered(at: int, length: int, beside: int, n: int) -> range:
    return range(max(0, at // SECTOR - beside), min(n, (at + length + SECTOR - 1) // SECTOR + beside))


def prepared(new: int, n: int) -> list[int]:
    """The sectors that have old bytes before the start."""
    return sorted({s for at, length in writes(new, n) for s in covered(at, length, BESIDE, n)})


def laid(old: bytes, new: int, number: int, write: int, at: int, length: int) -> bytes:
    """A sector behind one write more."""
    begin = number * SECTOR
    a, b = max(at, begin) - begin, min(at + length, begin + SECTOR) - begin
    return old[:a] + fresh(new, write, number)[a:b] + old[b:] if a < b else old


def states(salt: int, new: int, n: int) -> dict[int, list[tuple[int, bytes]]]:
    """For each sector that is written: what it holds behind which write, the old bytes first, as behind write -1."""
    out: dict[int, list[tuple[int, bytes]]] = {}
    for k, (at, length) in enumerate(writes(new, n)):
        for s in covered(at, length, 0, n):
            row = out.setdefault(s, [(-1, reads.sector(salt, 3, s))])
            now = laid(row[-1][1], new, s, k, at, length)
            if any(now == b for _, b in row):
                raise Alike(f"write {k + 1} leaves sector {s} as it was before: this is no plan")
            row.append((k, now))
    return out


def told(line: bytes) -> tuple[int, int, int, int]:
    m = LINE.fullmatch(line)
    if not m:
        raise ValueError("this is no line of a card that is written")
    new, salt, system, pool = int(m[1], 16), int(m[2], 16), int(m[3]), int(m[4])
    if new == salt or min(system, pool) < reads.LEAST or system + pool >= 1 << 32:
        raise ValueError("no card has this line")
    return new, salt, system, pool


def make(card: pathlib.Path, written: pathlib.Path, salt: int, new: int, mib: int, boot: pathlib.Path | None, first_mib: int, system_mib: int) -> str:
    """The reader's card, its bytes in partition 2 with it, and our old bytes in partition 3 in place of the reader's."""
    line = f"new={new:016x} " + reads.make(card, written, salt, mib, boot, first_mib, system_mib)
    try:
        _, _, system, pool = told(line.encode())
        states(salt, new, pool)
        first = mib * MIB // SECTOR - pool
        with card.open("r+b") as f:
            for number in reads.sectors(salt, 3, pool):
                f.seek((first + number) * SECTOR)
                f.write(bytes(SECTOR))
            for number in prepared(new, pool):
                f.seek((first + number) * SECTOR)
                f.write(reads.sector(salt, 3, number))
            f.flush()
            os.fsync(f.fileno())
        written.write_text(line, encoding="ascii")
    except BaseException:
        card.unlink()
        written.unlink()
        raise
    return line


def judge(read, size: int, pool_at: int, line: bytes, same) -> tuple[bool, list[str]]:
    """`read(at, n)` is the card behind the start, and `same(at, n)` what lay there before it. Whether all is as the whole list leaves it, and what there is to say."""
    new, salt, _, n = told(line)
    rows, said, foreign = states(salt, new, n), [], []
    if pool_at + n * SECTOR != size:
        raise ValueError("partition 3 does not end with this card")
    # Everything that no write touches, and the rest of the pieces that some do.
    touched = sorted(pool_at + s * SECTOR for s in rows)
    at = 0
    for t in [*touched, size]:
        while at < t:
            length = min(t - at, PIECE - at % PIECE)
            if not same(at, length, read(at, length)):
                foreign.append((at, length))
            at += length
        at = t + SECTOR
    for at, length in foreign[:8]:
        said.append(f"byte {at}, within {length}: not what lay there before, and no write goes there")
    if len(foreign) > 8:
        said.append(f"and {len(foreign) - 8} more such places")
    # What is there of each write: a sector is as behind the last one that got to it.
    have = {}
    for s, row in rows.items():
        got = read(pool_at + s * SECTOR, SECTOR)
        have[s] = next((k for k, b in reversed(row) if b == got), None)
    strange = [s for s, k in have.items() if k is None]
    for s in strange[:8]:
        said.append(f"partition 3, sector {s}: neither old nor new")
    if len(strange) > 8:
        said.append(f"and {len(strange) - 8} more such sectors")
    if foreign or strange:
        return False, said
    if all(have[s] == row[-1][0] for s, row in rows.items()):
        return True, [f"each sector is as all {len(writes(new, n))} writes leave it in the end, and nothing else has changed. A write that a later one covers does not show here"]
    # The first write of which something is missing: all before it are there. Nothing behind it may be.
    missing = {s: next(k for k, _ in row if k > have[s]) for s, row in rows.items() if have[s] != row[-1][0]}
    first = min(missing.values())
    late = sorted({have[s] for s in rows if have[s] is not None and have[s] > first})
    part = sum(1 for s, row in rows.items() if have[s] == first)
    said.append(f"writes 1 to {first} are there, as far as no later one covers them" if first else "no write is there whole")
    said.append(f"of write {first + 1} there are {part} of {len(covered(*writes(new, n)[first], 0, n))} sectors")
    if late:
        said.append(f"AND OF LATER ONES: {[k + 1 for k in late]}")
    return False, said


def compare(before: pathlib.Path, after: pathlib.Path, written: pathlib.Path) -> bool:
    size = after.stat().st_size
    if before.stat().st_size != size:
        raise ValueError("the two images are of two cards")
    line = written.read_bytes()
    with before.open("rb") as f, after.open("rb") as g, mmap.mmap(f.fileno(), 0, access=mmap.ACCESS_READ) as a, mmap.mmap(g.fileno(), 0, access=mmap.ACCESS_READ) as b:
        good, said = judge(lambda at, n: b[at:at + n], size, size - told(line)[3] * SECTOR, line, lambda at, n, got: a[at:at + n] == got)
    for what in said:
        print(what)
    print("THE CARD HAS THE FINAL BYTES OF THE WHOLE LIST" if good else "THE CARD HAS NOT WHAT THE WHOLE LIST LEAVES")
    return good


def main() -> int:
    p = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = p.add_subparsers(dest="what", required=True)
    m, j = sub.add_parser("make"), sub.add_parser("judge")
    for name in ("card", "written"):
        m.add_argument(name, type=pathlib.Path)
    m.add_argument("--mib", type=int, default=4096)
    m.add_argument("--first-mib", type=int, default=64)
    m.add_argument("--system-mib", type=int, default=96)
    m.add_argument("--boot", type=pathlib.Path)
    m.add_argument("--salt", help="16 hex digits of the old bytes, else new ones")
    m.add_argument("--new", help="16 hex digits of the new bytes, else new ones")
    for name in ("before", "after", "written"):
        j.add_argument(name, type=pathlib.Path)
    a = p.parse_args()
    try:
        if a.what == "judge":
            return 0 if compare(a.before, a.after, a.written) else 1
        for given in (a.salt, a.new):
            if given is not None and not re.fullmatch("[0-9a-f]{16}", given):
                p.error("a salt has 16 hex digits")
        for left in reversed(range(16)):
            salt, new = (int(given, 16) if given else int.from_bytes(os.urandom(8), "big") for given in (a.salt, a.new))
            try:
                line = make(a.card, a.written, salt, new, a.mib, a.boot, a.first_mib, a.system_mib)
                break
            except Alike:
                # The new bytes alone may be to blame, so another salt for the old ones is no cure for those that were given.
                if a.new or not left:
                    raise
        print(f"{a.card}: {a.mib} MiB. {a.written}: {line}", end="")
    except (OSError, ValueError) as e:
        sys.exit(f"FAIL: {e}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
