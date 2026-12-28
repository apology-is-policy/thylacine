#!/usr/bin/env python3
"""The end of a Raspberry Pi: the kernel restarts it or has it halt, and nothing else.

Such a board has no PSCI. arch/arm64/bcm2835_pm.c ends it with the watchdog of its power
block, and this drives that file against a block that is made up in
tools/host-tests/bcm2835-pm.c. QEMU's has the password and the two ends, and
tools/board-boots.py --ends asks it for both; what it has not is the bits that must stay, a
block that does nothing, and a clock that stands still.

Needs clang ($CC, or $LLVM_PREFIX's). --mutants plants faults in a copy of the driver;
each must be seen.
"""
from __future__ import annotations

import pathlib
import sys

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import hostc  # noqa: E402

SRC = hostc.ROOT / "arch/arm64/bcm2835_pm.c"
PROGRAM = hostc.ROOT / "tools/host-tests/bcm2835-pm.c"
ENV = hostc.ROOT / "tools/host-tests/device-env"
FAULTS = {
    "span": ("size < PM_SPAN || ", ""),
    "mapped_as_the_tree_says": ("kobj_mmio_map_kernel(pa, PM_SPAN)", "kobj_mmio_map_kernel(pa, size)"),
    "odd": (" || (pa & 3u) != 0", ""),
    "nowhere": ("dtb_node_reg(node, 0, &pa, &size) != DTB_REG_OK", "dtb_node_reg(node, 0, &pa, &size) == DTB_REG_NONE"),
    "not_there": ("    if (!g_pm) return;\n", "    if (!g_pm) g_pm = kobj_mmio_map_kernel(0xfe100000u, 0x28u);\n"),
    "no_password": ("PM_PASSWORD | value", "value"),
    "top_byte": ("io_read32(g_pm + reg) & PM_VALUE", "io_read32(g_pm + reg)"),
    "off_is_reboot": ("reboot ? kept : kept | PM_RSTS_PARTITION", "kept"),
    "reboot_is_off": ("reboot ? kept : kept | PM_RSTS_PARTITION", "kept | PM_RSTS_PARTITION"),
    "the_partition_stays": ("pm_read(PM_RSTS) & ~PM_RSTS_PARTITION", "pm_read(PM_RSTS)"),
    "half_a_halt": ("#define PM_RSTS_PARTITION 0x555u", "#define PM_RSTS_PARTITION 0x155u"),
    "the_cause_is_lost": ("pm_read(PM_RSTS) & ~PM_RSTS_PARTITION", "0"),
    "the_whole_count": ("    pm_write(PM_WDOG, PM_TICKS);\n", ""),
    "counted_behind": ("    pm_write(PM_WDOG, PM_TICKS);\n    pm_write(PM_RSTC, (pm_read(PM_RSTC) & ~PM_RSTC_AT_END) | PM_RSTC_RESET);\n",
                       "    pm_write(PM_RSTC, (pm_read(PM_RSTC) & ~PM_RSTC_AT_END) | PM_RSTC_RESET);\n    pm_write(PM_WDOG, PM_TICKS);\n"),
    "not_started": ("    pm_write(PM_RSTC, (pm_read(PM_RSTC) & ~PM_RSTC_AT_END) | PM_RSTC_RESET);\n", ""),
    "both_bits_stay": ("(pm_read(PM_RSTC) & ~PM_RSTC_AT_END)", "pm_read(PM_RSTC)"),
    "its_own_bits_lost": ("(pm_read(PM_RSTC) & ~PM_RSTC_AT_END) | PM_RSTC_RESET", "PM_RSTC_RESET"),
    "does_not_wait": ("timer_now_ns() - start < PM_WAIT_NS", "0"),
    "no_deadline": (" && timer_now_ns() - start < PM_WAIT_NS", ""),
    "no_round_limit": ("i < PM_ROUNDS_MAX && ", ""),
}


def main() -> int:
    logs, mutants = hostc.arguments(__doc__)
    if hostc.verdicts(hostc.build(PROGRAM, SRC, logs / "pm", *hostc.SANE, env=ENV), logs / "true", print):
        print("FAIL")
        return 1
    if mutants and hostc.unseen(PROGRAM, SRC, FAULTS, logs, hostc.verdicts, env=ENV):
        print("FAIL")
        return 1
    print("PASS" + (f": {len(FAULTS)} faults seen" if mutants else ""))
    return 0


if __name__ == "__main__":
    sys.exit(main())
