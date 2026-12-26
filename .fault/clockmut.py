"""clockmut.py: logmut.py's twin for the wall clock that follows the clock chip (vote M146); the same words on the command line. Faults of the tree after ck5.py and ck5b.py."""
import os, sys, pathlib
T, RT, CW, DT, IR = "arch/arm64/timer.c", "arch/arm64/rtc.c", "kernel/clockwatch.c", "lib/dtb.c", "kernel/irqfwd.c"
STEP, ADD, SET, NONE, RING, INT = ("clock." + x for x in ("look_steps_by_the_jump", "look_adds_up_short_stops", "look_leaves_a_set_clock", "look_invents_no_time", "alarm_rings_the_look", "chip_interrupt"))
LOOK = "        step = jump > WALL_JUMP_NS || (jump < -WALL_JUMP_NS && off > (u64)-jump);\n"
NEWMARK = "            g_chip_ahead_ns = ahead;\n"
K = {
 "none": ([], ""),
 "never-steps": ([(T, LOOK, "        step = false; (void)jump;\n")], f"{STEP} {ADD} {SET} {RING}"),
 "forward-only": ([(T, LOOK, "        step = jump > WALL_JUMP_NS;\n")], f"{STEP} {RING}"),
 "a-second-is-a-jump": ([(T, LOOK, "        step = jump > 0 || (jump < 0 && off > (u64)-jump);\n")], STEP),
 "back-before-the-epoch": ([(T, LOOK, "        step = jump > WALL_JUMP_NS || jump < -WALL_JUMP_NS;\n")], NONE),
 "mark-follows-every-look": ([(T, LOOK, LOOK + "        if (!step) g_chip_ahead_ns = ahead;\n")], ADD),
 "mark-stays-after-a-step": ([(T, NEWMARK, "")], f"{STEP} ~{RING} ~{SET} ~{ADD}"),
 "to-the-chips-time": ([(T, "wallclock_publish_offset(off + (u64)jump);", "wallclock_publish_offset((u64)ahead);")], SET),
 "steps-by-the-mark": ([(T, "wallclock_publish_offset(off + (u64)jump);", "wallclock_publish_offset(off + (u64)g_chip_ahead_ns);")], f"{STEP} {ADD} {SET} {RING}"),
 "unknown-clock-steps": ([(T, "} else if (off != 0 && chip_ahead_ns(&ahead)) {", "} else if (chip_ahead_ns(&ahead)) {")], NONE),
 "a-setter-does-not-mark": ([(T, "    chip_mark_locked();\n    wallclock_publish_ns(epoch_ns);\n", "    wallclock_publish_ns(epoch_ns);\n")], f"{SET} ~{STEP} ~{ADD} ~{NONE} ~{RING}"),
 "anchor-does-not-mark": ([(T, "    chip_mark_locked();\n    wallclock_publish_ns(epoch_seconds * 1000000000ull);\n", "    wallclock_publish_ns(epoch_seconds * 1000000000ull);\n")], "clock.anchor_marks_the_chip"),
 "old-mark-without-a-chip": ([(T, "    g_chip_marked = chip_ahead_ns(&g_chip_ahead_ns);\n", "    if (chip_ahead_ns(&g_chip_ahead_ns)) g_chip_marked = true;\n")], SET),
 "never-marks-again": ([(T, "    if (!g_chip_marked) {\n        chip_mark_locked();\n    } else if", "    if (!g_chip_marked) {\n    } else if")], SET),
 "wakes-nobody": ([(T, "    if (step) poll_waiter_list_wake(&g_wallclock_step_waiters);\n", "")], STEP),
 "programs-not-told": ([(T, "            wallclock_publish_offset(off + (u64)jump);\n", "            __atomic_store_n(&g_wallclock_offset_ns, off + (u64)jump, __ATOMIC_RELAXED);\n")], STEP),
 "any-time-is-a-time": ([(RT, "    if (secs < RTC_EPOCH_FLOOR || secs > RTC_EPOCH_CEILING)\n        return 0;", "    if (secs == 0)\n        return 0;")], f"{STEP} ~{SET}"),
 "alarm-masked": ([(RT, "    io_write32(g_rtc + PL031_IMSC, 1u);\n", "")], RING),
 "alarm-in-the-past": ([(RT, "io_read32(g_rtc + PL031_DR) + seconds);", "io_read32(g_rtc + PL031_DR) - seconds);")], RING),
 "wakes-no-thread": ([(CW, "    (void)wakeup(&g_clockwatch_rendez);\n", "")], RING),
 "wakes-without-a-reason": ([(CW, "    __atomic_store_n(&g_alarm_rang, true, __ATOMIC_RELEASE);\n", "")], RING),
 "never-sleeps-again": ([(CW, "    __atomic_store_n(&g_alarm_rang, false, __ATOMIC_RELEASE);\n", "")], RING),
 "sleeps-without-looking": ([(CW, "    (void)timer_wallclock_look();\n", "")], RING),
 "deadline-with-the-alarm": ([(CW, "(seconds + 1u) * 1000000000ull", "seconds * 1000000000ull")], RING),
 "every-end-is-a-ring": ([(CW, "    return end == TSLEEP_AWOKEN;\n", "    (void)end;\n    return true;\n")], RING),
 "a-private-line-will-do": ([(DT, "if (type != DTB_GIC_SPI_TYPE || number", "(void)type;\n    if (number")], INT),
 "number-without-its-base": ([(DT, "    *out_intid = DTB_GIC_SPI_BASE + number;\n    *out_level", "    *out_intid = number;\n    *out_level")], "!intid_out_of_SPI_range"),
 "level-is-an-edge": ([(DT, "    *out_level = (flags & DTB_IRQ_LEVEL_MASK) != 0u;\n    return true;\n}\n\nbool dtb_pci_intx_route", "    *out_level = (flags & DTB_IRQ_LEVEL_MASK) == 0u;\n    return true;\n}\n\nbool dtb_pci_intx_route")], f"{INT} ~{RING}"),
 "takes-what-is-taken": ([(IR, "    return intid_try_claim(intid) == 0;\n", "    (void)intid_try_claim(intid);\n    return true;\n")], INT),
 "line-left-free": ([(CW, " && irqfwd_reserve(intid);", ";")], INT),
}
R = {}
F = {**K, **R}
def plant(tree, name):
    for f, a, b in F[name][0]:
        p = pathlib.Path(tree) / f; s = p.read_text(); n = s.count(a)
        assert n == 1, (name, f, a[:70], n)
        p.write_text(s.replace(a, b))
if sys.argv[1] == "list":
    for k, d in (("K", K), ("R", R)):
        if len(sys.argv) < 3 or sys.argv[2] == k:
            for m, (_, t) in d.items():
                if m in os.environ.get("ONLY", m).split(): print(m, k, t)
elif sys.argv[1] == "files": print("\n".join(sorted({f for m in F.values() for f, _, _ in m[0]})))
elif sys.argv[1] == "check":
    bad = 0
    for m, (es, _) in F.items():
        for f, a, _ in es:
            n = (pathlib.Path(sys.argv[2]) / f).read_text().count(a)
            if n != 1: bad += 1; print("ANCHOR", m, f, n, repr(a[:60]))
    print(len(K) - 1, "faults;", bad, "bad anchors"); sys.exit(bad != 0)
else: plant(sys.argv[1], sys.argv[2])
