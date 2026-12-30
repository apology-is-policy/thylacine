#!/usr/bin/env python3
"""What the kernel does for a picture on a monitor, step by step, for each end that its questions can have.

arch/arm64/fwscreen.c brings together the questions (lib/fwpicture.c), the map, the text (lib/logscreen.c) and the painter's
thread. Here all of them are made up (tools/host-tests/fwscreen.c), and what it does is compared as a text. That has what no
emulator has: a page that lies in a cache and in memory, and a firmware that sees the memory alone.

Needs clang ($CC, or $LLVM_PREFIX's). Under the address and undefined-behaviour sanitizers. --mutants plants faults in a copy of the file; each must be seen.
"""
from __future__ import annotations

import pathlib
import subprocess
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/fwscreen.c"
PROGRAM = hostc.ROOT / "tools/host-tests/fwscreen.c"
ENV = hostc.ROOT / "tools/host-tests/fwscreen-env"
SWEEP = "    dsb_sy();\n    dc_civac_range(g_page, sizeof(g_page));\n    dsb_sy();\n"

FAULTS: dict[str, tuple[str, ...]] = {
    "no_sweep": (SWEEP, ""),
    "a_sweep_that_nobody_waits_for": (SWEEP, "    dsb_sy();\n    dc_civac_range(g_page, sizeof(g_page));\n"),
    "a_sweep_too_early": (SWEEP, "    dc_civac_range(g_page, sizeof(g_page));\n    dsb_sy();\n"),
    "a_turn_that_may_come_later": ("now(), hurry);\n        dsb_sy();\n", "now(), hurry);\n"),
    "last_words_that_may_come_later": ("uart_written() }, registers);\n    dsb_sy();\n", "uart_written() }, registers);\n"),
    "a_clock_not_asked": ('    if (!clock_moves()) return "no clock that moves";\n', "    (void)clock_moves();\n"),
    "a_clock_that_stands_is_good": ("!= first) return true;\n    return false;", "!= first) return true;\n    return true;"),
    "a_clock_without_a_rate_is_good": ("    if (g_hz == 0) return false;\n", "    if (g_hz == 0) g_hz = 1;\n"),
    "a_clock_of_another_rate": ("c % g_hz * 1000000000ull / g_hz", "c % g_hz * 100000000ull / g_hz"),
    "on_before_it_begins": ("    logscreen_begin(&g_screen, g_to);\n    g_state = SCREEN;\n    fwscreen_turn();", "    g_state = SCREEN;\n    logscreen_begin(&g_screen, g_to);\n    fwscreen_turn();"),
    "half_a_sweep": ("dc_civac_range(g_page, sizeof(g_page));", "dc_civac_range(g_page, sizeof(g_page) / 2u);"),
    "the_question_not_swept": (".handed_over = sweep,", ".handed_over = dsb_sy,"),
    "the_answer_not_swept": (".taken_back = sweep,", ".taken_back = dsb_sy,"),
    "another_word_is_the_word": ("    case DTB_WORD_OTHER: say", "    case DTB_WORD_OTHER: break; say"),
    "no_word_is_the_word": ("    case DTB_WORD_NONE: return;", "    case DTB_WORD_NONE: break;"),
    "the_tree_is_not_heard": ("    if (why) return why;\n    if (!clock", "    if (!clock"),
    "registers_that_are_not_there": ('    if (!g_mailbox) return "the mailbox\'s registers cannot be used";\n', ""),
    "another_place_for_the_page": (".page_bus = g_regs.page_bus,", ".page_bus = g_regs.ram_bus,"),
    "the_window_not_told": (".ram_pa = g_regs.ram_pa,", ""),
    "ram_for_kept": (".is_kept = is_kept,", ".is_kept = is_ram,"),
    "kept_for_ram": (".is_ram = is_ram,", ".is_ram = is_kept,"),
    "a_pause_that_is_none": ("    while (now() - from < ns)", "    while (0 && now() - from < ns)"),
    "the_mailbox_not_looked_at": ("&why);\n        exception_bus_error_look(MAILBOX);\n", "&why);\n"),
    "not_looked_at_when_given_back": ("(&m);\n            exception_bus_error_look(MAILBOX);\n", "(&m);\n"),
    "blamed_for_what_was_before": ('        exception_bus_error_look("the memory and the console");\n', ""),
    "the_picture_not_looked_at": ('    exception_bus_error_look("the monitor\'s picture");\n', ""),
    "the_picture_looked_at_before": ('    fwscreen_turn();\n    exception_bus_error_look("the monitor\'s picture");\n', '    exception_bus_error_look("the monitor\'s picture");\n    fwscreen_turn();\n'),
    "blamed_though_nobody_asked": ("    struct fwp_mail m;\n", '    exception_bus_error_look("the firmware\'s mailbox");\n    struct fwp_mail m;\n'),
    "no_room_and_painted": ("        if (!at) {", "        if (0) {"),
    "kept_though_there_is_no_room": ("            end = fwp_give_back(&m);\n", "            end = FWP_NONE;\n"),
    "given_back_for_sure": ("            end = fwp_give_back(&m);\n", "            (void)fwp_give_back(&m);\n            end = FWP_NONE;\n"),
    "no_room_is_left": ("FWP_HEIGHT, LEAVE_PAGES)", "FWP_HEIGHT, 0)"),
    "lost_is_none": ("        g_state = MAILBOX_GONE;\n", ""),
    "unknown_is_none": ("    case FWP_UNKNOWN: extinction(", "    case FWP_UNKNOWN: return; extinction("),
    "unknown_is_lost": ("    case FWP_UNKNOWN: extinction(", "    case FWP_UNKNOWN: g_state = MAILBOX_GONE; return; extinction("),
    "why_is_not_said": ('    if (end != FWP_PICTURE) say("no picture: ", why);\n', ""),
    "not_painted_at_once": ("    g_state = SCREEN;\n    fwscreen_turn();\n    exception", "    g_state = SCREEN;\n    exception"),
    "two_painters": ("    if (__atomic_exchange_n(&g_painting, true, __ATOMIC_ACQUIRE)) return;\n", ""),
    "one_painter_for_good": ("    __atomic_store_n(&g_painting, false, __ATOMIC_RELEASE);\n", ""),
    "painted_with_nothing_new": ("    if (upto != g_seen || g_open) {", "    {"),
    "a_hole_is_forgotten": ("    if (upto != g_seen || g_open) {", "    if (upto != g_seen) {"),
    "always_in_a_hurry": ("paint(uart_written(), false);", "paint(uart_written(), true);"),
    "a_dying_cpu_waits": ("    paint(from, true);", "    paint(from, false);"),
    "a_dying_cpu_leaves_the_log": ("    paint(from, true);\n", ""),
    "last_words_in_the_log": ("    paint(from, true);", "    paint(uart_written(), true);"),
    "the_log_before_the_last_words": ("    logscreen_last(g_to,", "    paint(from, true);\n    logscreen_last(g_to,"),
    "registers_in_the_last_words": ("uart_written() }, registers);", "uart_written() }, (struct logspan){ 0, 0 });"),
    "last_words_without_a_map": ("if (extinction_mmu_off() || !fwscreen_on()) return;", "if (!fwscreen_on()) return;"),
    "last_words_without_a_picture": ("if (extinction_mmu_off() || !fwscreen_on()) return;", "if (extinction_mmu_off()) return;"),
    "a_turn_without_a_picture": ("    if (fwscreen_on()) paint(", "    if (g_state != NO_SCREEN) paint("),
    "a_thread_for_nobody": ("    if (!fwscreen_on()) return;\n    struct Thread", "    struct Thread"),
    "a_thread_that_never_runs": ("    ready(painter);\n", ""),
    "no_thread_and_nobody_says_so": ('    if (!painter) extinction("fwscreen_start: thread alloc failed");\n', ""),
    "a_second_between_turns": ("#define TURN_NS         (100ull", "#define TURN_NS         (1000ull"),
    "the_picture_is_not_held": ("if (i != 0 || g_state == NO_SCREEN) return false;", "if (i != 0 || g_state != MAILBOX_GONE) return false;"),
    "the_mailbox_is_not_held": ("if (i != 0 || g_state == NO_SCREEN) return false;", "if (i != 0 || g_state != SCREEN) return false;"),
    "one_for_the_other": ("*pa = gone ? g_regs.mailbox : g_picture.pa;", "*pa = gone ? g_picture.pa : g_regs.mailbox;"),
    "half_the_picture_is_held": (": g_picture.size;", ": g_picture.size / 2u;"),
    "held_for_ever": ("if (i != 0 || g_state == NO_SCREEN) return false;", "if (g_state == NO_SCREEN) return false;"),
}


def check(exe: pathlib.Path, work: pathlib.Path, say) -> int:
    """Each case in a process of its own, for the file keeps what it was told."""
    work.mkdir()
    bad = 0
    for n in range(int(subprocess.run([str(exe)], capture_output=True, text=True, timeout=60).stdout)):
        try:
            run = subprocess.run([str(exe), str(n)], capture_output=True, text=True, timeout=30)
            text, rc = run.stdout + run.stderr, run.returncode
        except subprocess.TimeoutExpired:
            text, rc = "", -1
        (work / str(n)).write_text(text)
        line = text.partition("\n")[0]
        say(line if rc in (0, 1) and line.startswith("FAIL" if rc else "ok ") else f"FAIL case {n} ends with {rc}: {line}")
        bad += rc != 0
    return bad


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    if check(hostc.build(PROGRAM, SRC, logs / "fwscreen", *hostc.SANE, env=ENV), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, check, env=ENV):
        print("FAIL")
        return 1
    print("PASS" + (f": {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
