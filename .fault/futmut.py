"""futmut.py: clockmut.py's twin for a Linux program's long futex wait and the poll core's 64-bit timeout (branch futex-hour); the same words on the command line."""
import os, sys, pathlib
V, P, S = "kernel/vivarium.c", "kernel/poll.c", "kernel/syscall.c"
FW, MS, LONG = "vivarium.futex_wait_time", "vivarium.timespec_to_ms", "poll.long_timeout"
CALLS, CUT = "poll.long_calls", "vivarium.futex_wait_cut"
SLEEP = "s64 sys_poll_sleep_for(s64 timeout_ms) {\n"
SPOORS = "    if (!p)                                   return -1;\n    if (nfds == 0 || nfds > POLL_MAX_NFDS)    return -1;\n    if (!kfds)                                return -1;\n"
K = {
 "none": ([], ""),
 "rounds-down": ([(V, "us = tv_sec * 1000000 + (tv_nsec + 999) / 1000;", "us = tv_sec * 1000000 + tv_nsec / 1000;")], FW),
 "multiplies-first": ([(V, "    if (tv_sec <= max_us / 1000000) us = tv_sec", "    us = (s64)((u64)tv_sec * 1000000ull + (u64)(tv_nsec + 999) / 1000ull);\n    if (tv_sec <= max_us / 1000000) us = tv_sec")], FW),
 "an-hour-is-cut": ([(V, "    *cut_out = us > max_us;\n", "    *cut_out = us >= max_us;\n")], FW),
 "cut-in-silence": ([(V, "    *us_out  = *cut_out ? max_us : us;\n", "    *us_out  = *cut_out ? max_us : us;\n    *cut_out = false;\n")], FW),
 "a-whole-second-of-ns": ([(V, "    if (tv_sec < 0 || tv_nsec < 0 || tv_nsec >= 1000000000) return false;\n\n    // The seconds are compared", "    if (tv_sec < 0 || tv_nsec < 0 || tv_nsec > 1000000000) return false;\n\n    // The seconds are compared")], FW),
 "every-end-is-a-wake": ([(V, "return cut && torpor_rc == TORPOR_ERR_ETIMEDOUT ?", "(void)cut;\n    return torpor_rc == TORPOR_ERR_ETIMEDOUT ?")], FW),
 "a-cut-wait-has-no-error": ([(V, "return cut && torpor_rc == TORPOR_ERR_ETIMEDOUT ?", "return cut ?")], FW),
 "over-after-an-hour": ([(V, "return cut && torpor_rc == TORPOR_ERR_ETIMEDOUT ? TORPOR_OK : torpor_rc;", "(void)cut;\n    return torpor_rc;")], FW),
 "ms-end-at-an-int": ([(V, "    const s64 max_ms = 0x7FFFFFFFFFFFFFFFll;\n", "    const s64 max_ms = 0x7FFFFFFF;\n")], MS),
 "ms-one-second-late": ([(V, "    if (sec > max_ms / 1000 - 1) {\n", "    if (sec >= max_ms / 1000 - 1) {\n")], MS),
 "ms-round-down": ([(V, "    *out_ms = sec * 1000 + (nsec + 999999) / 1000000;\n", "    *out_ms = sec * 1000 + nsec / 1000000;\n")], MS),
 "deadline-wraps": ([(P, "    if ((u64)timeout_ms > (~0ull - now_ns) / 1000000ull) return ~0ull;\n", "")], LONG),
 "deadline-early-at-the-end": ([(P, "    if ((u64)timeout_ms > (~0ull - now_ns) / 1000000ull) return ~0ull;\n", "    if ((u64)timeout_ms >= (~0ull - now_ns) / 1000000ull) return ~0ull;\n")], LONG),
 "deadline-of-an-int": ([(P, "    return now_ns + (u64)timeout_ms * 1000000ull;\n", "    return now_ns + (u64)(u32)timeout_ms * 1000000ull;\n")], LONG),
 "sleep-takes-an-int": ([(P, SLEEP, SLEEP + "    timeout_ms = (s32)timeout_ms;\n")], LONG),
 "poll-takes-an-int": ([(P, SPOORS, "    timeout_ms = (s32)timeout_ms;\n" + SPOORS)], LONG),
 "polls-deadline-of-an-int": ([(P, "poll_deadline_at(timer_now_ns(), timeout_ms);\n\n    struct Thread *t = current_thread();", "poll_deadline_at(timer_now_ns(), (s32)timeout_ms);\n\n    struct Thread *t = current_thread();")], LONG),
 "sleeps-deadline-of-an-int": ([(P, "poll_deadline_at(timer_now_ns(), timeout_ms);\n\n        // Nothing will ever signal", "poll_deadline_at(timer_now_ns(), (s32)timeout_ms);\n\n        // Nothing will ever signal")], LONG),
 "expired-asks-an-int": ([(P, "    if (timeout_ms == 0) return true;\n    return deadline_ns != 0", "    if ((s32)timeout_ms == 0) return true;\n    return deadline_ns != 0")], CALLS),
 "note-waits-ms-of-an-int": ([(S, "        timeout_ms = timeout_ns / 1000000 + (timeout_ns % 1000000 != 0);", "        timeout_ms = (s32)(timeout_ns / 1000000 + (timeout_ns % 1000000 != 0));")], CALLS),
 "selects-sets-of-an-int": ([(S, "                             u64 set_va, s64 timeout_ms) {\n    for (u32 i = 0; i < set_bytes; i++)", "                             u64 set_va, s64 timeout_ms) {\n    timeout_ms = (s32)timeout_ms;\n    for (u32 i = 0; i < set_bytes; i++)")], CALLS),
 "ppolls-time-of-an-int": ([(S, "        result = viv_poll_translated(p, a.fds, nfds, timeout_ms);\n        notes_wait_mask_end(current_thread(), result);", "        result = viv_poll_translated(p, a.fds, nfds, (s32)timeout_ms);\n        notes_wait_mask_end(current_thread(), result);")], CALLS),
 "note-waits-25-days-at-most": ([(S, "        timeout_ms = timeout_ns / 1000000 + (timeout_ns % 1000000 != 0);", "        timeout_ms = timeout_ns / 1000000 > 0x7fffffff ? 0x7fffffff : timeout_ns / 1000000 + (timeout_ns % 1000000 != 0);")], CALLS),
 "ppoll-25-days-at-most": ([(S, "        result = viv_poll_translated(p, a.fds, nfds, timeout_ms);\n        notes_wait_mask_end(current_thread(), result);", "        result = viv_poll_translated(p, a.fds, nfds, timeout_ms > 0x7fffffff ? 0x7fffffff : timeout_ms);\n        notes_wait_mask_end(current_thread(), result);")], CALLS),
 "select-25-days-at-most": ([(S, "                             u64 set_va, s64 timeout_ms) {\n    for (u32 i = 0; i < set_bytes; i++)", "                             u64 set_va, s64 timeout_ms) {\n    if (timeout_ms > 0x7fffffff) timeout_ms = 0x7fffffff;\n    for (u32 i = 0; i < set_bytes; i++)")], CALLS),
 "the-futex-call-does-not-sleep": ([(S, "            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us), cut);", "            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us < 0 ? timeout_us : 0), cut);")], CUT),
 "the-futex-call-says-its-time-is-up": ([(S, "        return vivarium_futex_wait_answer(\n            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us), cut);", "        return sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us);")], CUT),
 "the-futex-call-never-says-it": ([(S, "            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us), cut);", "            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us), cut || timeout_us > 0);")], CUT),
 "select-takes-an-int": ([(S, "    u64 deadline = poll_deadline_at(timer_now_ns(), timeout_ms);\n    s64 wait_ms  = timeout_ms;\n", "    timeout_ms = (s32)timeout_ms;\n    u64 deadline = poll_deadline_at(timer_now_ns(), timeout_ms);\n    s64 wait_ms  = timeout_ms;\n")], LONG),
 "selects-next-round-an-int": ([(S, "            wait_ms = (s64)(left / 1000000ull", "            wait_ms = (s32)(left / 1000000ull")], LONG),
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
