#!/usr/bin/env python3
"""The kernel's map of a board's memory, against one flag per page.

mm/rammap.c takes the banks and the reservations of a board and answers what is free,
what may be mapped and what touches RAM. tools/host-tests/ram-map.c puts random ranges
in, works out for each of 96 pages what it is, and asks the map every question it has.

Needs clang ($CC, or $LLVM_PREFIX's). The code runs under the address and undefined-
behaviour sanitizers. --mutants plants faults in a copy of mm/rammap.c; each must be
seen.
"""
from __future__ import annotations

import concurrent.futures
import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "mm/rammap.c"
PROGRAM = hostc.ROOT / "tools/host-tests/ram-map.c"
ROUNDS = 20000
FAULTS: dict[str, tuple[str, ...]] = {
    "wraps_unasked": ("return start > RAM_LAST || size > RAM_LAST - start;", "return false;"),
    "bank_rounded_out": ("{ page_up(start), page_down(start + size) }", "{ page_down(start), page_up(start + size) }"),
    "ram_rounded_in": ("some = { page_down(start), page_up(start + size) }", "some = { page_up(start), page_down(start + size) }"),
    "ram_of_whole_pages": ("return unite(&m->ram, some) && (whole.start >= whole.end || unite(&m->banks, whole));", "return whole.start >= whole.end || (unite(&m->ram, some) && unite(&m->banks, whole));"),
    "ram_may_overflow": ("return unite(&m->ram, some) && (", "unite(&m->ram, some);\n    return ("),
    "bank_start_down": ("{ page_up(start), page_down(start + size) }", "{ page_down(start), page_down(start + size) }"),
    "hold_rounded_in": ("r = { page_down(start), page_up(start + size) }", "r = { page_up(start), page_down(start + size) }"),
    "hold_end_down": ("r = { page_down(start), page_up(start + size) }", "r = { page_down(start), page_down(start + size) }"),
    "empty_hold": ("    if (size == 0) return true;\n    if (wraps(start, size)) return false;\n    const struct ram_range r", "    if (wraps(start, size)) return false;\n    const struct ram_range r"),
    "empty_bank": ("    if (size == 0) return true;\n    if (wraps(start, size)) return false;\n    const struct ram_range some", "    if (wraps(start, size)) return false;\n    const struct ram_range some"),
    "bank_of_no_page": ("whole.start >= whole.end || ", ""),
    "touching_stay_two": ("while (first < l->n && l->r[first].end < r.start) first++;", "while (first < l->n && l->r[first].end <= r.start) first++;"),
    "touching_above_stay_two": ("l->r[behind].start <= r.end", "l->r[behind].start < r.end"),
    "start_not_joined": ("r.start = lower(r.start, l->r[behind].start);", ""),
    "end_not_joined": ("r.end   = higher(r.end, l->r[behind].end);", ""),
    "one_too_many": ("if (l->n == RAM_RANGES_MAX) return false;", "if (l->n == RAM_RANGES_MAX) return true;"),
    "one_too_few": ("if (l->n == RAM_RANGES_MAX) return false;", "if (l->n == RAM_RANGES_MAX - 1) return false;"),
    "not_sorted": ("for (u32 i = l->n; i > first; i--) l->r[i] = l->r[i - 1];", "first = l->n;"),
    "tail_left": ("for (u32 i = behind; i < l->n; i++) l->r[first + 1 + i - behind] = l->r[i];", ""),
    "nomap_not_held": ("return unite(&m->held, r) && (!nomap || unite(&m->nomap, r));", "return nomap ? unite(&m->nomap, r) : unite(&m->held, r);"),
    "nomap_forgotten": ("return unite(&m->held, r) && (!nomap || unite(&m->nomap, r));", "return unite(&m->held, r);"),
    "reach_unasked": ("m->top = lower(m->top, reach);", ""),
    "span_unasked": ("if (span < RAM_LAST - first) m->top = lower(m->top, first + span);", ""),
    "span_from_zero": ("lower(m->top, first + span)", "lower(m->top, span)"),
    "sum_unasked": ("m->top = lower(m->top, b.start + most);", ""),
    "sum_of_each": ("most -= b.end - b.start;", ""),
    "sum_raises": ("m->top = lower(m->top, b.start + most);", "m->top = b.start + most;"),
    "limit_unasked": ("lower(m->banks.r[b].end, m->top)", "m->banks.r[b].end"),
    "first_hold_alone": ("            at = less->r[i].end;\n        }", "            at = less->r[i].end;\n            break;\n        }"),
    "run_past_a_hold": ("end = lower(end, less->r[i].start);", ""),
    "from_the_start": ("higher(r->end, m->banks.r[b].start)", "m->banks.r[b].start"),
    "free_is_mapped": ("return next_run(m, &m->held, r);", "return next_run(m, &m->nomap, r);"),
    "mapped_is_free": ("return next_run(m, &m->nomap, r);", "return next_run(m, &m->held, r);"),
    "place_of_nothing": ("    if (size == 0) return false;\n    for (struct ram_range r", "    for (struct ram_range r"),
    "not_aligned": ("(first + align - 1) & ~(align - 1)", "first"),
    "aligned_down": ("(first + align - 1) & ~(align - 1)", "first & ~(align - 1)"),
    "from_unasked": ("const paddr_t first = higher(r.start, from);", "const paddr_t first = r.start;"),
    "too_short": ("start >= r.end || r.end - start < size", "start >= r.end"),
    "start_behind_the_end": ("start < first || start >= r.end || ", "start < first || "),
    "free_counts_all": ("return pages_in(m, &m->held);", "return ram_pages(m);"),
    "meets_nothing": ("    if (size == 0) return false;\n    if (wraps(start, size)) return true;", "    if (wraps(start, size)) return true;"),
    "wrapping_meets_not": ("if (wraps(start, size)) return true;", "if (wraps(start, size)) return false;"),
    "meets_at_its_end": ("start < l->r[i].end && ", "start <= l->r[i].end && "),
    "meets_before": ("l->r[i].start < start + size) return true;", "l->r[i].start <= start + size) return true;"),
    "touches_ram_alone": ("return meets(&m->ram, start, size) || meets(&m->held, start, size);", "return meets(&m->ram, start, size);"),
    "touches_whole_pages": ("return meets(&m->ram, start, size) || ", "return meets(&m->banks, start, size) || "),
    "touches_what_is_used": ("return meets(&m->ram, start, size) || meets(&m->held, start, size);", "return (start < m->top && meets(&m->ram, start, size)) || meets(&m->held, start, size);"),
    "covers_nothing": ("if (size == 0 || wraps(start, size) || start + size > m->top) return false;", "if (wraps(start, size) || start + size > m->top) return false;"),
    "covers_above": (" || start + size > m->top) return false;", ") return false;"),
    "covers_a_part": ("start >= m->banks.r[i].start && start + size <= m->banks.r[i].end", "start >= m->banks.r[i].start && start < m->banks.r[i].end"),
    "frames_from_zero": ("        if (i == 0) span->start = m->banks.r[i].start;\n", ""),
    "frames_to_the_banks_end": ("span->end = lower(m->banks.r[i].end, m->top);", "span->end = m->banks.r[i].end;"),
    "frames_for_banks_above": ("i < m->banks.n && m->banks.r[i].start < m->top; i++) {\n        if (i == 0)", "i < m->banks.n; i++) {\n        if (i == 0)"),
    "frames_rounded_in": ("page_up((span->end - span->start) / PAGE_SIZE * each)", "page_down((span->end - span->start) / PAGE_SIZE * each)"),
    "frames_not_held": ("return ram_hold(m, at->start, bytes, false);", "return true;"),
    "frames_with_no_map": ("return ram_hold(m, at->start, bytes, false);", "return ram_hold(m, at->start, bytes, true);"),
    "ram_that_we_do_not_use": ("return meets(&m->ram, start, size); }", "return meets(&m->banks, start, size); }"),
    "nomap_is_mapped": ("return ram_covers(m, pa, 1) && !ram_meets_nomap(m, pa, 1);", "return ram_covers(m, pa, 1);"),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)

    def rounds(exe: pathlib.Path, seed: int, count: int) -> tuple[int, str]:
        try:        # half a second, or three under the sanitizers: a walk that never ends is a fault too
            run = subprocess.run([str(exe), str(count), str(seed)], text=True, capture_output=True, timeout=20)
        except subprocess.TimeoutExpired:
            return 1, "FAIL it does not end"
        return run.returncode, (run.stdout.strip().splitlines() or run.stderr.strip().splitlines() or ["no word"])[-1]

    def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
        work.mkdir()
        rc, line = rounds(exe, 1, ROUNDS)
        say(line if line.startswith("FAIL") else f"{'FAIL ended with ' + str(rc) + ': ' if rc else 'ok   '}{line}")
        return rc != 0

    exe = hostc.build(PROGRAM, SRC, logs / "ram-map", *hostc.SANE)
    tally: dict[str, int] = {}
    with concurrent.futures.ThreadPoolExecutor(3) as pool:
        for rc, line in pool.map(lambda seed: rounds(exe, seed, ROUNDS), range(1, 7)):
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
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check):
        print("FAIL")
        return 1
    print(f"PASS: {6 * ROUNDS} random maps" + (f", {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
