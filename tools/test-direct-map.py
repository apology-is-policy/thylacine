#!/usr/bin/env python3
"""The tables of the direct map, walked as the CPU walks them.

arch/arm64/directmap.c turns the board's map of memory into tables with entries of
1 GiB, 2 MiB and 4 KiB. tools/host-tests/direct-map.c makes random boards, walks what
comes out, and compares every run of pages, its rights and where it leads with what the
ranges alone say; no table may be there that a block could stand for.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of arch/arm64/directmap.c; each
must be seen.
"""
from __future__ import annotations

import concurrent.futures
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/directmap.c"
MAP = [hostc.ROOT / "mm/rammap.c"]
PROGRAM = hostc.ROOT / "tools/host-tests/direct-map.c"
ROUNDS = 2500
FAULTS: dict[str, tuple[str, ...]] = {
    "a_part_is_the_whole": ("return r.start <= start && end <= r.end ? WHOLE : SOME;", "return WHOLE;"),
    "whole_from_its_start": ("r.start <= start && end <= r.end", "end <= r.end"),
    "whole_to_its_end": ("r.start <= start && end <= r.end", "r.start <= start"),
    "whole_only_inside": ("r.start <= start && end <= r.end", "r.start < start && end < r.end"),
    "touching_is_some": ("if (r.end > start) return", "if (r.end >= start) return"),
    "only_the_first_run": ("ram_next_mapped(d->ram, &r) && r.start < end; )\n", "r.end == 0 && ram_next_mapped(d->ram, &r); )\n"),
    "held_is_not_mapped": ("ram_next_mapped(d->ram, &r)", "ram_next_free(d->ram, &r)"),
    "image_unseen": ("return start < d->image.end && d->image.start < start + size;", "return false;"),
    "image_and_one_more": ("return start < d->image.end && d->image.start < start + size;", "return start <= d->image.end && d->image.start < start + size;"),
    "image_from_its_block": ("return start < d->image.end && d->image.start < start + size;", "return start >= d->image.start && start < d->image.end;"),
    "holes_are_pages": ("if (mapped(d, pa, PAGE_SIZE) == NOTHING) return 0;", ""),
    "guards_are_there": ("if (!(own & PTE_VALID)) return 0;", ""),
    "text_can_be_written": ("if (own & PTE_AP_RO_EL1) return make_page_pte_l3(pa, PTE_KERN_RO);", ""),
    "text_as_in_the_image": ("return make_page_pte_l3(pa, PTE_KERN_RO);", "return own;"),
    "one_page_off": ("(pa - d->image.start) / PAGE_SIZE]", "(pa - d->image.start) / PAGE_SIZE ? (pa - d->image.start) / PAGE_SIZE - 1 : 0]"),
    "one_table_for_all_l3": ("(u64)(*used)++ * PAGE_SIZE;\n    if (!write) return 0;", "(u64)*used * PAGE_SIZE;\n    if (!write) return 0;"),
    "l3_in_the_upper_window": ("d->table_at(3, at)", "d->table_at(2, at)"),
    "one_entry_short": ("for (u32 i = 0; i < ENTRIES_PER_TABLE; i++) t[i] = page", "for (u32 i = 0; i < ENTRIES_PER_TABLE - 1; i++) t[i] = page"),
    "always_the_first_page": ("page(d, start + (u64)i * PAGE_SIZE)", "page(d, start)"),
    "block_over_the_image": ("if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L2)) e", "if (ram == WHOLE) e"),
    "devices_cached": ("make_block_pte_l2(pa, PTE_KERN_RW_NC_BLOCK)", "make_block_pte_l2(pa, PTE_KERN_RW_BLOCK)"),
    "devices_and_one_more": ("return start < d->ram->devices.end && d->ram->devices.start < start + size;", "return start <= d->ram->devices.end && d->ram->devices.start < start + size;"),
    "devices_from_their_first_block": ("return start < d->ram->devices.end && d->ram->devices.start < start + size;", "return start >= d->ram->devices.start && start < d->ram->devices.end;"),
    "gib_over_the_devices": (" && !holds_devices(d, pa, BLOCK_SIZE_L1))", ")"),
    "gib_over_the_image": ("ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L1) &&", "ram == WHOLE &&"),
    "no_blocks": ("else if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L2)) e = make_block_pte_l2(pa, PTE_KERN_RW_BLOCK);\n", ""),
    "no_gibs": ("if (ram == WHOLE && !holds_image(d, pa, BLOCK_SIZE_L1) && !holds_devices(d, pa, BLOCK_SIZE_L1))\n            e = make_block_pte_l1(pa, PTE_KERN_RW_BLOCK);\n        else if", "if"),
    "edge_left_out": ("else if (ram != NOTHING) e = make_l3", "else if (ram == WHOLE) e = make_l3"),
    "gib_with_an_edge_left_out": ("else if (ram != NOTHING) e = make_l2", "else if (ram == WHOLE) e = make_l2"),
    "empty_l2_stays_as_it_was": ("        if (write) t[i] = e;", "        if (write && e) t[i] = e;"),
    "empty_l1_stays_as_it_was": ("        if (l1) l1[i] = e;", "        if (l1 && e) l1[i] = e;"),
    "device_blocks": ("e = make_block_pte_l2(pa, PTE_KERN_RW_BLOCK)", "e = make_block_pte_l2(pa, PTE_DEVICE_RW_BLOCK)"),
    "count_forgets_the_l3": ("e = make_l3(d, pa, write, used);", "e = write ? make_l3(d, pa, write, used) : 0;"),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)

    def rounds(exe: pathlib.Path, seed: int) -> tuple[int, str]:
        try:
            run = subprocess.run([str(exe), str(ROUNDS), str(seed)], text=True, capture_output=True, timeout=40)
        except subprocess.TimeoutExpired:
            return 1, "FAIL it does not end"
        return run.returncode, (run.stdout.strip().splitlines() or run.stderr.strip().splitlines() or ["no word"])[-1]

    def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
        work.mkdir()
        rc, line = rounds(exe, 1)
        say(line if line.startswith("FAIL") else f"{'FAIL ended with ' + str(rc) + ': ' if rc else 'ok   '}{line}")
        return rc != 0

    exe = hostc.build(PROGRAM, SRC, logs / "direct-map", *hostc.SANE, *map(str, MAP))
    tally: dict[str, int] = {}
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for rc, line in pool.map(lambda seed: rounds(exe, seed), range(1, 5)):
            if rc:
                print(line if line.startswith("FAIL") else f"FAIL: ended with {rc}: {line}")
                return 1
            words = line.split()
            for name, count in zip(words[::2], words[1::2]):
                tally[name] = tally.get(name, 0) + int(count)
    print("cases: " + ", ".join(f"{name} {count}" for name, count in tally.items()))
    if rare := [name for name, count in tally.items() if count < 1000]:
        print(f"FAIL: hardly any of these came up: {rare}")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, others=MAP):
        print("FAIL")
        return 1
    print(f"PASS: the tables of {4 * ROUNDS} random boards" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
