#!/usr/bin/env python3
"""The first map of low addresses, walked as the CPU walks it.

arch/arm64/firstmap.c maps the kernel's image and the firmware's device tree, each page
at its own address, for the moment in which the boot CPU turns the MMU on.
tools/host-tests/first-map.c places both at random, walks what comes out from the root,
and wants every page of the two, with its rights, and no other; the image's own tables,
which the high mapping shares, stay as they were.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of arch/arm64/firstmap.c; each
must be seen.
"""
from __future__ import annotations

import concurrent.futures
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/firstmap.c"
PROGRAM = hostc.ROOT / "tools/host-tests/first-map.c"
ROUNDS = 5000
FAULTS: dict[str, tuple[str, ...]] = {
    "one_table_more": ("f->used < FIRSTMAP_TABLES", "f->used <= FIRSTMAP_TABLES"),
    "one_table_less": ("f->used < FIRSTMAP_TABLES", "f->used + 1 < FIRSTMAP_TABLES"),
    "always_a_new_table": ("    if (*entry == 0) {\n", "    {\n"),
    "one_gib_for_all": ("&l1[(pa >> BLOCK_SHIFT_L1) % ENTRIES_PER_TABLE]", "&l1[0]"),
    "one_block_for_all": ("&l2[(pa >> BLOCK_SHIFT_L2) % ENTRIES_PER_TABLE]", "&l2[0]"),
    "first_block_alone": ("pa < f->image.end; pa += BLOCK_SIZE_L2", "pa < f->image.start; pa += BLOCK_SIZE_L2"),
    "from_the_image_on": ("f->image.start & ~(BLOCK_SIZE_L2 - 1)", "f->image.start"),
    "same_table_for_each_block": ("        t += ENTRIES_PER_TABLE;\n", ""),
    "image_over_what_is_there": ("if (!entry || *entry) return false;", "if (!entry) return false;"),
    "written_into_the_image": ("    if (is_images(f, t)) {", "    if (false && is_images(f, t)) {"),
    "last_block_is_not_the_images": ("f->image.start / BLOCK_SIZE_L2 + 1;", "f->image.start / BLOCK_SIZE_L2;"),
    "empty_copy": ("t[i] = old[i];", "t[i] = 0 * old[i];"),
    "copy_one_short": ("i < ENTRIES_PER_TABLE; i++) t[i]", "i < ENTRIES_PER_TABLE - 1; i++) t[i]"),
    "copy_not_linked": ("        *entry = make_table_pte_pa((paddr_t)(uintptr_t)t);\n    }\n    u64 *page", "    }\n    u64 *page"),
    "page_over_a_page": ("    if (*page) return false;\n", ""),
    "rights_are_fixed": ("make_page_pte_l3(pa, attributes)", "make_page_pte_l3(pa, PTE_KERN_RW)"),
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

    exe = hostc.build(PROGRAM, SRC, logs / "first-map", *hostc.SANE)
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
    if rare := [name for name, count in tally.items() if count < 100]:
        print(f"FAIL: hardly any of these came up: {rare}")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, others=[]):
        print("FAIL")
        return 1
    print(f"PASS: the first maps of {4 * ROUNDS} random images and trees" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
