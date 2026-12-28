#!/usr/bin/env python3
"""The driver of the BCM2711's random number generator refuses one that does not work.

What the kernel seeds its CSPRNG with on a Raspberry Pi 4 comes from arch/arm64/rng200.c.
No emulator has that device's failures: this drives the driver against a device that is
made up in tools/host-tests/rng200.c, off at first, running already, stalled, failed
before, during and right behind a pull, stuck, going in a circle, dead, and with a clock
that stands still. A pull gives all its words or none, in bounded time.

Needs clang ($CC, or $LLVM_PREFIX's). --mutants plants faults in a copy of the driver;
each must be seen.
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/rng200.c"
PROGRAM = hostc.ROOT / "tools/host-tests/rng200.c"
ENV = hostc.ROOT / "tools/host-tests/device-env"
FAULTS = {
    "span": ("size < RNG_SPAN || ", ""),
    "mapped_as_the_tree_says": ("kobj_mmio_map_kernel(pa, RNG_SPAN)", "kobj_mmio_map_kernel(pa, size)"),
    "odd": (" || (pa & 3u) != 0", ""),
    "nowhere": ("dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK", "dtb_node_reg(node, 0, &pa, &size) == DTB_REG_NONE"),
    "always_started": ("if (g_rng && (io_read32(g_rng + RNG_CTRL) & RNG_CTRL_ON) == 0)", "if (g_rng)"),
    "never_started": ("(io_read32(g_rng + RNG_CTRL) & RNG_CTRL_ON) == 0) rng_start();", "0) rng_start();"),
    "one_bit": ("RNG_CTRL_1MHZ | RNG_CTRL_ON);", "RNG_CTRL_1MHZ | 1u);"),
    "no_threshold": ("    io_write32(g_rng + RNG_BITS_THRESHOLD, RNG_WARM_UP_BITS);\n", ""),
    "threshold_after": ("    io_write32(g_rng + RNG_BITS_THRESHOLD, RNG_WARM_UP_BITS);\n", "",
                        "    io_write32(g_rng + RNG_CTRL, RNG_CTRL_1MHZ | RNG_CTRL_ON);\n",
                        "    io_write32(g_rng + RNG_CTRL, RNG_CTRL_1MHZ | RNG_CTRL_ON);\n    io_write32(g_rng + RNG_BITS_THRESHOLD, RNG_WARM_UP_BITS);\n"),
    "whole_count": ("& RNG_FIFO_WORDS; }", "; }"),
    "lockout_ignored": ("((1u << 31) | (1u << 5))", "(1u << 5)"),
    "tests_ignored": ("((1u << 31) | (1u << 5))", "(1u << 31)"),
    "not_asked_last": ("if (good && !rng_failed()) {", "if (good) {"),
    "asked_last_alone": ("        if (rng_failed()) {\n            good = false;\n        } else if", "        if"),
    "same_word_passes": ("            good = !rng_repeats(out, n);\n", "            (void)rng_repeats;\n"),
    "neighbours_alone": ("for (u32 i = 0; i + 1 < n; i++) if", "for (u32 i = n > 1 ? n - 2 : 0; i + 1 < n; i++) if"),
    "not_its_first": ("for (u32 i = 0; i + 1 < n; i++) if", "for (u32 i = 1; i + 1 < n; i++) if"),
    "earlier_ones_forgotten": ("if (g_marks[k] == word) return true;", "(void)word;"),
    "the_last_pull_alone": ("#define RNG_MARKS            8u", "#define RNG_MARKS            1u"),
    "a_mark_too_few": ("#define RNG_MARKS            8u", "#define RNG_MARKS            7u"),
    "all_marked_at_every_pull": (" && g_pulls % (1u << k) == 0; k++)", "; k++)"),
    "marked_once": ("g_pulls % (1u << k) == 0; k++)", "g_pulls == 1u << k; k++)"),
    "marks_not_taken": ("k++) g_marks[k] = out[0];", "k++) g_marks[k] = 0;"),
    "words_left": ("    for (u32 i = 0; i < n; i++) gone[i] = 0;\n", "    (void)gone;\n"),
    "one_word_left": ("for (u32 i = 0; i < n; i++) gone", "for (u32 i = 1; i < n; i++) gone"),
    "no_restart": (" rng_restart();\n    return false;", " (void)rng_restart;\n    return false;"),
    "restart_without_resets": ("    io_write32(g_rng + RBG_SOFT_RESET, 1u);\n    io_write32(g_rng + RNG_SOFT_RESET, 1u);\n", ""),
    "restart_leaves_a_reset": ("    io_write32(g_rng + RBG_SOFT_RESET, 0u);\n", ""),
    "restart_does_not_start": ("(void)io_read32(g_rng + RNG_FIFO_DATA);\n    rng_start();", "(void)io_read32(g_rng + RNG_FIFO_DATA);"),
    "restart_hands_on": ("    for (u32 i = 0; i < RNG_FIFO_WORDS && rng_words() != 0; i++) (void)io_read32(g_rng + RNG_FIFO_DATA);\n", ""),
    "no_deadline": (" || timer_now_ns() - start >= wait", ""),
    "wait_in_us": ("wait_ms * 1000000u", "wait_ms * 1000u"),
    "no_round_limit": ("round >= RNG_ROUNDS_MAX || ", ""),
    "restart_at_every_wait": (" || timer_now_ns() - g_started >= RNG_WARM_UP_NS) rng_restart", " || true) rng_restart"),
    "restart_once": (" || timer_now_ns() - g_started >= RNG_WARM_UP_NS) rng_restart", ") rng_restart"),
    "start_not_noted": ("    g_started = timer_now_ns();\n", "    (void)g_started;\n"),
    "failure_taken_for_warming_up": ("if (!late || rng_failed() || ", "if ("),
    "a_word_short": ("good && n < words;", "good && n + 1 < words;"),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    if hostc.verdicts(hostc.build(PROGRAM, SRC, logs / "rng200", *hostc.SANE, env=ENV), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, hostc.verdicts, env=ENV):
        print("FAIL")
        return 1
    print("PASS" + (f": {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
