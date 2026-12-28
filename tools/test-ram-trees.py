#!/usr/bin/env python3
"""Random boards, from the text of their device trees to the pages that the kernel gives out.

tools/test-board-ram.py has boards that somebody thought of. Here they are made up: banks in
any order, that overlap, touch, are empty, end within a page or begin beside a boundary;
memory that is off; the table of reserved memory; reserved nodes of every kind and status;
the words that CPUs wait for; the kernel, the tree and the file system placed well or badly.
What each means is worked out here from the text, page by page, and the kernel's reader, its
map, the places of the direct map's tables and of the page frames, and the buddy have to say
the same.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults, in the map, the buddy and the direct map; each
must be seen.
"""
from __future__ import annotations

import concurrent.futures
import pathlib
import random
import struct
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fdt  # noqa: E402
import hostc  # noqa: E402

MM = {name: hostc.ROOT / name for name in ("mm/rammap.c", "mm/buddy.c", "arch/arm64/directmap.c", "mm/ramtree.c", "lib/dtb.c", "arch/arm64/console_tree.c")}
PROGRAM = hostc.ROOT / "tools/host-tests/board-ram.c"
FAKES = hostc.ROOT / "tools/host-tests/ram-env"
BOARDS, SEED = 600, 1
FOR_A_FAULT = 300
PARTS = 3                               # of the boards, at a time

PAGE, MIB, BLOCK, GIB = 1 << 12, 1 << 20, 1 << 21, 1 << 30
DEVICES = 64 * MIB
REACH = 1 << 39
FRAME = 48                              # bytes of a struct page
RANGES = 32                             # that a list of the map holds
BASES = (0, 0x3000, BLOCK, 0x5400000, 0x40000000, 0x7FC00000, 0x80200000, 0x40000800)

FAULTS = {
    "mm/rammap.c": {
        "bank_rounds_outwards": ("const struct ram_range whole = { page_up(start), page_down(start + size) };", "const struct ram_range whole = { page_down(start), page_up(start + size) };"),
        "hold_rounds_inwards": ("const struct ram_range r = { page_down(start), page_up(start + size) };", "const struct ram_range r = { page_down(start), page_down(start + size) };"),
        "touching_stay_two": ("l->r[behind].start <= r.end; behind++", "l->r[behind].start < r.end; behind++"),
        "end_of_the_first_kept": ("        r.end   = higher(r.end, l->r[behind].end);\n", ""),
        "united_leave_one_behind": ("l->n -= behind - first - 1;", "l->n -= behind - first - (behind - first > 2 ? 2 : 1);"),
        "run_over_a_later_hold": ("                end = lower(end, less->r[i].start);\n", ""),
        "place_unasked": ("start < first || start >= r.end || r.end - start < size", "start < first || start >= r.end"),
    },
    "mm/buddy.c": {
        "one_block_too_far": ("return pa >= zone->base_pa && pa < zone->end_pa;", "return pa >= zone->base_pa && pa <= zone->end_pa;"),
        "below_the_base": ("return pa >= zone->base_pa && pa", "return pa"),
        "merges_unlike_ones": ("if (!(bp->flags & PG_FREE) || bp->order != order) break;", "if (!(bp->flags & PG_FREE)) break;"),
        "holes_are_free": ("struct_pages[i].flags    = PG_RESERVED;", "struct_pages[i].flags    = PG_FREE;"),
    },
    "arch/arm64/directmap.c": {
        "image_in_a_block": ("if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L2)) e", "if (ram == WHOLE) e"),
        "devices_in_a_gib": (" && !holds_devices(d, pa, BLOCK_SIZE_L1))", ")"),
        "a_part_is_nothing": ("return r.start <= start && end <= r.end ? WHOLE : SOME;", "return r.start <= start && end <= r.end ? WHOLE : r.start <= start ? SOME : NOTHING;"),
    },
}


def outwards(at: int, size: int) -> set[int]:
    return set(range(at // PAGE, (at + size + PAGE - 1) // PAGE)) if size else set()


def inwards(at: int, size: int) -> set[int]:
    return set(range((at + PAGE - 1) // PAGE, (at + size) // PAGE)) if size else set()


def runs(pages: set[int]) -> list[tuple[int, int]]:
    out: list[list[int]] = []
    for p in sorted(pages):
        if out and out[-1][1] == p:
            out[-1][1] += 1
        else:
            out.append([p, p + 1])
    return [(a * PAGE, b * PAGE) for a, b in out]


def cells(value: int, n: int) -> bytes:
    return struct.pack(">I" if n == 1 else ">Q", value)


class Board:
    """One that is made up: its tree, where things lie, and what must come of it."""

    def __init__(self, r: random.Random):
        self.r = r
        self.base = r.choice(BASES)
        self.banks: list[tuple[int, int]] = []
        self.off: list[tuple[int, int]] = []        # memory whose node is not on
        at = self.base
        far = r.random() < 0.04                     # a whole GiB behind the one of the image, which one block maps
        if far:
            self.banks.append((at, 2 * GIB - at % GIB + r.randint(0, 3) * PAGE))
            at += self.banks[0][1]
        for _ in range(r.randint(1, 5)):
            size = 0 if r.random() < 0.1 else r.choice((r.randint(1, 64 * MIB), r.randint(1, 4 * PAGE), r.randint(8, 40) * MIB, r.randint(100, 300) * MIB))
            (self.banks if r.random() < 0.9 else self.off).append((at, size))
            at += size + r.choice((0, 0, r.randint(0, 3 * PAGE), r.randint(0, 64 * MIB), -min(size, 5000)))
        self.top = max([a + n for a, n in self.banks], default=self.base) + PAGE
        r.shuffle(self.banks)
        self.table = [x for x in (self.spot(5 * PAGE) for _ in range(r.randint(0, 3))) if x != (0, 0)]
        self.kept = [{"places": [self.spot(r.choice((3 * PAGE, 3 * PAGE, 3 * MIB, 48 * MIB))) for _ in range(r.randint(1, 3))] if r.random() < 0.75 else None,
                      "nomap": r.random() < 0.4, "reusable": r.random() < 0.3,
                      "status": r.choice((None, None, None, "okay", "disabled", "reserved", "fail"))} for _ in range(r.randint(0, 5))]
        self.words = [self.spot(1)[0] & ~7 for _ in range(r.randint(0, 3))]
        blocks = list(range((self.base + BLOCK - 1) & -BLOCK, self.top, BLOCK)) or [self.base & -BLOCK]
        self.image = r.choice(blocks[:12]) + 0x80000
        self.image_end = self.image + r.randint(1, 0x780) * PAGE
        self.tree, self.tree_size = self.spot(1)[0] & ~7, r.randint(200, 0x8000)
        self.files = None if r.random() < 0.3 else self.spot(6 * MIB)
        if r.random() < 0.6:                        # as a loader would
            self.tree = (self.image_end + r.randint(0, 40 * PAGE)) & ~7
            if self.files:
                self.files = self.tree + self.tree_size + r.randint(0, 40 * PAGE), self.files[1] % (2 * MIB) + 1
        self.at = self.image, self.image_end, self.tree, self.tree_size, REACH
        # What the devices of some buses reach: windows in the CPU's addresses.
        near = lambda: self.r.choice((0, self.base, self.base + self.r.randint(0, 64) * MIB))  # noqa: E731
        self.buses = [[(near(), self.r.choice((2 * GIB, 2 * GIB, 2 * GIB, GIB, GIB, 128 * MIB, 68 * MIB, 48 * MIB, 0))) for _ in range(r.randint(1, 3))] for _ in range(r.choice((0, 0, 1, 2, 3)))]
        if far and r.random() < 0.8:                # and the devices reach nothing below it
            self.buses = [[((self.base // GIB + 1) * GIB + r.randint(0, 64) * MIB, GIB)]]

    def splits_a_gib(self, want: dict) -> bool:
        """Is it for the devices alone that one block does not map the GiB that they lie in?"""
        for at, _ in want.get("devices", []):
            gib = at // GIB * GIB
            if (any(a <= gib and gib + GIB <= b for a, b in want["bank"]) and not any(a < gib + GIB and gib < b for a, b in want["nomap"])
                    and not (self.image < gib + GIB and gib < self.image_end)):
                return True
        return False

    def spot(self, most: int) -> tuple[int, int]:
        at = self.r.randint(self.base, self.top)
        return at & -PAGE if self.r.random() < 0.3 else at, self.r.randint(0 if self.r.random() < 0.1 else 1, most)

    def blob(self) -> bytes:
        r = self.r
        ac, sc = r.choice((1, 2)), r.choice((1, 2))
        reg = lambda areas: ("prop", "reg", b"".join(cells(a, ac) + cells(n, sc) for a, n in areas))  # noqa: E731
        widths = lambda a, s: [("prop", "#address-cells", cells(a, 1)), ("prop", "#size-cells", cells(s, 1))]  # noqa: E731

        def memory(name: str, areas: list[tuple[int, int]], status: bytes | None) -> list[tuple]:
            if not areas:
                return []
            return [("node", name), *([("prop", "status", status)] if status else []), ("prop", "device_type", b"memory\0"), reg(areas), ("end",)]
        t: list[tuple] = [("node", ""), *widths(ac, sc), ("node", "chosen")]
        if self.files:
            start, size = self.files
            t += [("prop", "linux,initrd-start", cells(start, r.choice((1, 2)))), ("prop", "linux,initrd-end", cells(start + size, r.choice((1, 2))))]
        t += [("end",)]
        cut = r.randint(0, len(self.banks))
        t += memory("memory@1", self.banks[:cut], None) + memory("memory@2", self.off, b"disabled\0")
        t += memory("memory@3", self.banks[cut:], r.choice((None, b"okay\0", b"ok\0")))
        if self.kept:
            t += [("node", "reserved-memory"), *widths(ac, sc), ("prop", "ranges", b"")]
            for i, k in enumerate(self.kept):
                t += [("node", f"keep@{i}"), ("prop", "size", cells(MIB, sc)) if k["places"] is None else reg(k["places"])]
                t += [("prop", name, b"") for name, there in (("no-map", k["nomap"]), ("reusable", k["reusable"])) if there]
                t += [("prop", "status", k["status"].encode() + b"\0")] if k["status"] else []
                t += [("end",)]
            t += [("end",)]
        if self.words:
            t += [("node", "cpus"), *widths(1, 0)]
            for i, word in enumerate(self.words):
                t += [("node", f"cpu@{i}"), ("prop", "cpu-release-addr", cells(word, 2)), ("end",)]
            t += [("end",)]
        for i, windows in enumerate(self.buses):
            own = r.choice((1, 2))
            t += [("node", f"bus@{i}"), *widths(own, 2), ("prop", "dma-ranges", b"".join(cells(0x40000000 * k, own) + cells(a, ac) + cells(n, 2) for k, (a, n) in enumerate(windows))), ("end",)]
        return fdt.encode(t + [("end",), ("stop",)], self.table)

    def means(self) -> dict[str, list[tuple[int, int]]] | None:
        """The lines of the answer, or None where the boot has to be refused."""
        bank, held, nomap, ram = set(), set(), set(), set()
        for area in self.banks:
            bank |= inwards(*area)
            ram |= outwards(*area)
        for area in self.off:
            held |= outwards(*area)
            nomap |= outwards(*area)
        for area in self.table:
            held |= outwards(*area)
        for k in self.kept:
            if k["places"] is None or k["status"] == "disabled":
                continue
            for area in k["places"]:
                held |= outwards(*area)
                nomap |= outwards(*area) if k["nomap"] else set()
        loaded = [(self.image, self.image_end), (self.tree, self.tree + self.tree_size)]
        if self.files and self.files[1]:
            loaded.append((self.files[0], sum(self.files)))
        meet = lambda a, b: a[0] < b[1] and b[0] < a[1]  # noqa: E731
        if not bank or any(meet(x, (word, word + 8)) for x in loaded for word in self.words):
            return None
        for word in self.words:
            held |= outwards(word, 8)
        for i, (start, end) in enumerate(loaded):
            its = outwards(start, end - start)
            if not its <= bank or its & nomap or (i == 0 and its & held) or any(meet((start, end), x) for x in loaded[:i]):
                return None
        held |= {0} & bank
        for start, end in [(self.image & -BLOCK, self.image_end), *loaded]:
            held |= outwards(start, end - start)
        devices = None
        if self.buses:
            fits = lambda a: all(any(at <= a and a + DEVICES <= at + n for at, n in windows) for windows in self.buses)  # noqa: E731
            devices = next((a for start, end in runs(bank - held) for a in range((start + 4 * MIB - 1) // (4 * MIB) * 4 * MIB, end - DEVICES + 1, 4 * MIB) if fits(a)), 0)
            held |= outwards(devices, DEVICES) if devices else set()
        self.placed = devices
        said = {"bank": runs(bank), "held": runs(held), "nomap": runs(nomap)}
        if devices:
            said["devices"] = [(devices, devices + DEVICES)]
        if ram != bank:
            said["ram"] = runs(ram)
        free = bank - held

        def place(what: str, pages: int) -> bool:
            for start, end in runs(free):
                if end - start >= pages * PAGE:
                    said[what] = [(start, start + pages * PAGE)]
                    free.difference_update(range(start // PAGE, start // PAGE + pages))
                    return True
            return False
        if place("tables", tables(bank - nomap, outwards(self.image, self.image_end - self.image), outwards(devices or 0, DEVICES if devices else 0))):
            place("frames", ((max(bank) + 1 - min(bank)) * FRAME + PAGE - 1) // PAGE)
        if "frames" in said:
            said["free"] = runs(free)
        return said


def tables(mapped: set[int], image: set[int], devices: set[int]) -> int:
    """How many the direct map has below its first: one for each GiB, and for each 2 MiB in it,
    that is there in part or holds the image. The devices' memory is mapped another way than the
    rest, in blocks of 2 MiB, so a GiB that has it wants one too."""
    n = 0
    for size, unlike in ((BLOCK // PAGE, image), (GIB // PAGE, image | devices)):
        there: dict[int, int] = {}
        for p in mapped:
            there[p // size] = there.get(p // size, 0) + 1
        whole = {i for i, count in there.items() if count == size} - {p // size for p in unlike}
        n += len(there) - len(whole)
    return n


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    trees = logs / "trees"
    trees.mkdir()
    boards, counts = [], {"taken": 0, "refused": 0, "without room": 0, "with memory for devices": 0, "without room for it": 0, "with a whole GiB": 0, "with devices in one": 0}
    first = []                              # what a planted fault is shown before the others
    for i in range(BOARDS):
        board = Board(random.Random(SEED * 100003 + i))
        if board.top > 1 << 32:
            continue
        blob, want = board.blob(), board.means()
        if want and max(len(want["held"]), len(want["nomap"])) >= RANGES:
            continue
        (trees / f"{i}.dtb").write_bytes(blob)
        boards.append((i, board.at, want))
        counts["refused" if want is None else "taken" if "free" in want else "without room"] += 1
        counts["with a whole GiB"] += "free" in (want or ()) and any((a + GIB - 1) // GIB * GIB + GIB <= b for a, b in want["bank"])
        if want and board.splits_a_gib(want):
            counts["with devices in one"] += 1
            first.append(boards[-1])
        if want and board.placed is not None:
            counts["with memory for devices" if board.placed else "without room for it"] += 1

    def check(exe: pathlib.Path, work: pathlib.Path, say, boards: list = boards) -> int:
        work.mkdir()
        bad = 0
        lines = [f"{trees / str(i)}.dtb {work / str(i)}.text " + " ".join(f"{x:x}" for x in at) for i, at, _ in boards]
        with concurrent.futures.ThreadPoolExecutor(PARTS) as pool:
            parts = list(pool.map(lambda n: hostc.answers(exe, ["tables"], lines[n::PARTS], work / f"stderr{n}"), range(PARTS)))
        codes = [parts[k % PARTS][k // PARTS] for k in range(len(lines))]
        for (i, _, want), code in zip(boards, codes):
            path = work / f"{i}.text"
            got: dict[str, list[tuple[int, int]]] = {}
            for line in (path.read_text(errors="replace") if path.exists() else "").splitlines():
                what, _, where = line.partition(" ")
                if what in ("ram", "bank", "held", "nomap", "devices", "tables", "frames", "free") and where.count("-") == 1:
                    got.setdefault(what, []).append(tuple(int(x, 16) for x in where.split("-")))
            wrong = [f"{what}: {got.get(what, [])}, not {(want or {}).get(what, [])}" for what in ("bank", "ram", "held", "nomap", "devices", "tables", "frames", "free")
                     if got.get(what, []) != (want or {}).get(what, [])]
            if code:
                wrong.insert(0, f"the program ends with {code}")
            if wrong:
                bad += 1
                say(f"FAIL board {i}: {wrong[0]}")
        return bad

    objects = [str(path) for name, path in MM.items() if name != "mm/rammap.c"]
    if check(hostc.build(PROGRAM, MM["mm/rammap.c"], logs / "clean", *hostc.SANE, *objects, env=FAKES), logs / "true", print):
        print("FAIL")
        return 1
    if min(counts["taken"], counts["refused"]) < 100 or min(counts["with memory for devices"], counts["without room for it"]) < 40 or counts["with devices in one"] < 3:
        print(f"FAIL: there are too few of a kind: {counts}")
        return 1
    for name, faults in FAULTS.items() if mutants else ():
        (logs / MM[name].stem).mkdir()
        if hostc.unseen(PROGRAM, MM[name], faults, logs / MM[name].stem, lambda *x: check(*x, boards=first + [b for b in boards[:FOR_A_FAULT] if b not in first]), others=[p for n, p in MM.items() if n != name], env=FAKES):
            print("FAIL")
            return 1
    print(f"PASS: {', '.join(f'{n} {what}' for what, n in counts.items())}" + (f", {sum(map(len, FAULTS.values()))} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
