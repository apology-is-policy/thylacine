#!/usr/bin/env python3
"""kfault6.py -- as kfault3.py: what a Proc's calls hold, a long read of a waterhole, a counted file moved."""
import re, subprocess, sys

S, PR, PO, H, T = "kernel/syscall.c", "kernel/proc.c", "kernel/poll.c", "kernel/handle.c", "kernel/test/test.c"
WL, CP = "waterhole.a_long_read_is_whole", "capacity.call_pages_are_the_procs"
NR, PB = "sys_prw.no_room_for_the_stage", "poll.arrays_are_counted_on_the_proc"
VP, HM = "vivarium.poll_translated_long_and_short", "sys_hypha.held_moved"
SC, E = "spawn_env.copies_are_counted_on_the_proc", "kernel/exec.c"
# With a fault on, the two checks that would end the kernel stand aside.
ASIDE = [
    (PR, "    if (__atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n"),
    (PR, "pages, __ATOMIC_RELAXED) < pages)\n", "pages, __ATOMIC_RELAXED) < pages && !kf_on)\n"),
]
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (S, WL, "a waterhole is not stored", "return c->dev && c->dev->stored && c->dev->stored(c);", "return !(# && c->dev == &devwaterhole) && c->dev && c->dev->stored && c->dev->stored(c);"),
    (PR, CP, "a budget cut below the count wraps", "if (cur > most ||", "if ((!# && cur > most) ||"),
    (PR, CP, "no limit", "pages > most - cur) return false;", "(!# && pages > most - cur)) return false;"),
    (PR, CP, "a block counts as one page", "u32 pages = kmalloc_user_pages(n);\n    // Counted", "u32 pages = # ? 1u : kmalloc_user_pages(n);\n    // Counted"),
    (PR, CP, "refused by the pool it stays counted", "    if (!block) proc_call_uncharge(", "    if (!# && !block) proc_call_uncharge("),
    (PR, CP, "the system's is limited", "if (proc_resource_exempt(p)) return true;\n    const u32 most = __atomic_load_n(&p->page_budget", "if (!# && proc_resource_exempt(p)) return true;\n    const u32 most = __atomic_load_n(&p->page_budget"),
    (PR, CP, "never given back", "    kfree(block);\n    proc_call_uncharge(", "    kfree(block);\n    if (!#) proc_call_uncharge("),
    (S, NR, "the stage is not counted", "    else if (shortens) st->heap = proc_call_try(p, st->size);", "    else if (#) st->heap = kmalloc_user(st->size, 0, false);\n    else if (shortens) st->heap = proc_call_try(p, st->size);"),
    (S, NR, "the stage is kept", "if (st->pooled) { proc_call_free(", "if (st->pooled) { if (!#) proc_call_free("),
    (PO, PB, "the slots are not counted", "c->far[k] = proc_call_alloc(c->p, PAGE_SIZE);", "c->far[k] = # ? kmalloc_user(PAGE_SIZE, 0, false) : proc_call_alloc(c->p, PAGE_SIZE);"),
    (PO, PB, "the slots are kept", "while (pages-- > 0) proc_call_free(", "while (pages-- > 0) if (!#) proc_call_free("),
    (S, PB, "the entries are not counted", "a->fds = proc_call_alloc(p, nfds * sizeof(struct pollfd));", "a->fds = # ? kmalloc_user(nfds * sizeof(struct pollfd), 0, false) : proc_call_alloc(p, nfds * sizeof(struct pollfd));"),
    (S, PB, "poll keeps its entries", "!= 0) result = -1;\n    pollfds_drop(", "!= 0) result = -1;\n    if (!#) pollfds_drop("),
    (S, PB, "ppoll keeps its entries", "            result = -(s64)T_E_FAULT;\n    }\n    pollfds_drop(p, &a);", "            result = -(s64)T_E_FAULT;\n    }\n    if (!#) pollfds_drop(p, &a);"),
    (S, PB, "pselect6 keeps its entries", "timeout_ms, &bits);\n    pollfds_drop(", "timeout_ms, &bits);\n    if (!#) pollfds_drop("),
    (S, PB, "a wait for notes keeps its entries", "    pollfds_drop(t->proc, &a);", "    if (!#) pollfds_drop(t->proc, &a);"),
    (S, PB, "entries that cannot be read are kept", "    pollfds_drop(p, a);\n", "    if (!#) pollfds_drop(p, a);\n"),
    (S, PB, "refused, the readiness files are kept", "            proc_call_free(p, ready,", "            if (!#) proc_call_free(p, ready,"),
    (S, VP, "the readiness files are not counted", "        ready = proc_call_alloc(p, nfds * sizeof(*ready));", "        ready = # ? kmalloc_user(nfds * sizeof(*ready), 0, false) : proc_call_alloc(p, nfds * sizeof(*ready));"),
    (S, VP, "the numbers are not counted", "        orig  = proc_call_alloc(p, nfds * sizeof(*orig));", "        orig  = # ? kmalloc_user(nfds * sizeof(*orig), 0, false) : proc_call_alloc(p, nfds * sizeof(*orig));"),
    (S, VP, "the readiness files are kept", "\n        proc_call_free(p, ready,", "\n        if (!#) proc_call_free(p, ready,"),
    (S, VP, "the numbers are kept", "\n        proc_call_free(p, orig,", "\n        if (!#) proc_call_free(p, orig,"),
    (H, "mycelium.a_moved_end_keeps_its_offers", "a moved name is outside the ring", '        slot_name_locked(t, new_h, kind, rights, obj, cloexec, nowait, old);\n        (void)held',
        '        slot_name_locked(t, new_h, kind, rights, obj, cloexec, nowait, # ? -1 : old);\n        (void)held'),
    (H, HM, "what stood there stays counted", '    if (had) out = held_leave_locked(t, new_h);\n',
        '    if (!# && had) out = held_leave_locked(t, new_h);\n'),
    (H, HM, "the new number waits", '    const bool nowait = nowait_get_locked(t, old);\n    if (move) {',
        '    const bool nowait = !# && nowait_get_locked(t, old);\n    if (move) {'),
    (S, SC, "a copy is not counted", "    c->at   = proc_call_alloc(p, c->size);\n", "    c->at   = # ? kmalloc_user(c->size, 0, false) : proc_call_alloc(p, c->size);\n"),
    (S, SC, "a copy that cannot be read is kept", "    call_copy_drop(p, c);\n    return -(s64)T_E_FAULT;\n", "    if (!#) call_copy_drop(p, c);\n    return -(s64)T_E_FAULT;\n"),
    (S, SC, "the landed name's room is not counted", "cwd_buf = proc_call_alloc(p, cwd_room);", "cwd_buf = # ? kmalloc_user(cwd_room, 0, false) : proc_call_alloc(p, cwd_room);"),
    (S, SC, "the landed name's room is kept", "    proc_call_free(p, cwd_buf, cwd_room);\n    return pid;", "    if (!#) proc_call_free(p, cwd_buf, cwd_room);\n    return pid;"),
    (S, SC, "no such directory: its room is kept", "            proc_call_free(p, cwd_buf, cwd_room);\n            return (int)crc;", "            if (!#) proc_call_free(p, cwd_buf, cwd_room);\n            return (int)crc;"),
    (S, SC, "the joined name is not counted", "char *jbuf = proc_call_alloc(p, SYS_OPEN_PATH_MAX + 1u);", "char *jbuf = # ? kmalloc_user(SYS_OPEN_PATH_MAX + 1u, 0, false) : proc_call_alloc(p, SYS_OPEN_PATH_MAX + 1u);"),
    (S, SC, "the joined name is kept", "        proc_call_free(p, jbuf, SYS_OPEN_PATH_MAX + 1u);\n", "        if (!#) proc_call_free(p, jbuf, SYS_OPEN_PATH_MAX + 1u);\n"),
    (S, SC, "a spawn keeps its arguments", "handle_put(&acct_hh);\n    call_copy_drop(p, &argv);\n", "handle_put(&acct_hh);\n    if (!#) call_copy_drop(p, &argv);\n"),
    (S, SC, "a spawn keeps its environment", "    call_copy_drop(p, &env);\n    call_copy_drop(p, &cwd);\n", "    if (!#) call_copy_drop(p, &env);\n    call_copy_drop(p, &cwd);\n"),
    (S, SC, "a spawn keeps its directory", "    call_copy_drop(p, &cwd);\n    return rc;", "    if (!#) call_copy_drop(p, &cwd);\n    return rc;"),
    (S, SC, "an exec keeps its arguments", "    call_copy_drop(p, &argv);               // on SUCCESS", "    if (!#) call_copy_drop(p, &argv);               // on SUCCESS"),
    (S, SC, "Linux's vectors are not counted", "    char *blob   = out->at = proc_call_alloc(p, out->size);\n", "    char *blob   = out->at = # ? kmalloc_user(out->size, 0, false) : proc_call_alloc(p, out->size);\n"),
    (S, SC, "Linux's arguments are kept", "    call_copy_drop(p, &argv);\n    call_copy_drop(p, &env);\n    return r;", "    if (!#) call_copy_drop(p, &argv);\n    call_copy_drop(p, &env);\n    return r;"),
    (S, SC, "Linux's environment is kept", "    call_copy_drop(p, &env);\n    return r;", "    if (!#) call_copy_drop(p, &env);\n    return r;"),
    (E, "exec.stage_env_bounds", "the projection is not counted", "char *own = proc_call_alloc(p, (size_t)got);", "char *own = # ? kmalloc_user((size_t)got, 0, false) : proc_call_alloc(p, (size_t)got);"),
    (S, "stalk.union_readdir", "a listing's batch is not counted", "counted ? proc_call_alloc(p, UNION_RD_TMP) : NULL;", "counted ? (# ? kmalloc_user(UNION_RD_TMP, 0, false) : proc_call_alloc(p, UNION_RD_TMP)) : NULL;"),
    (S, "stalk.union_readdir", "a listing's batch is kept", "    proc_call_free(p, tmp, UNION_RD_TMP);\n", "    if (!#) proc_call_free(p, tmp, UNION_RD_TMP);\n"),
]
SWEEP = """extern int kf_on;
__attribute__((weak)) int kf_on;
static void kf_sweep(void) {
    static const struct { const char *test, *name; } k[] = {
%s    };
    for (u32 pass = 0; pass < 3; pass++)
        for (u32 i = 0; i < sizeof(k) / sizeof(k[0]); i++) {
            bool on = pass == 1, first = true;
            for (u32 j = 0; j < i; j++) first &= k[j].test != k[i].test;
            if (!on && !first) continue;
            for (int t = 0; g_tests[t].fn != NULL; t++) {
                const char *a = g_tests[t].name, *b = k[i].test;
                while (*a && *a == *b) { a++; b++; }
                if (*a != *b) continue;
                current_test = &g_tests[t];
                current_test->failed = false;
                kf_on = on ? (int)i + 1 : 0;
                current_test->fn();
                kf_on = 0;
                uart_puts(current_test->failed ? "\\nKF red   " : "\\nKF GREEN ");
                uart_puts(on ? k[i].name : pass ? "(afterwards)" : "(nothing planted)");
                uart_puts(" | "); uart_puts(k[i].test); uart_puts(" | ");
                uart_puts(current_test->failed ? current_test->fail_msg : "-");
                uart_puts("\\n");
                current_test->failed = false;
            }
        }
    extinction("KF sweep done");
}
"""
SW = re.compile(r"#(?![0-9])")         # "#100" is a comment's
tree, what = sys.argv[1], sys.argv[2]
FILES = sorted({f for f, *_ in FAULTS} | {T})
if what == "tests":
    print(len({f[1] for f in FAULTS}), len(FAULTS))
    sys.exit(0)
if what == "restore":
    sys.exit(subprocess.call(["git", "-C", tree, "checkout", "-q", "--", *FILES]))
src = {f: open(f"{tree}/{f}").read() for f in FILES}
bad = 0
for i, (f, test, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1 or f'"{test}"' not in src[T] or len(SW.findall(new)) != 1:
        bad = 1
        print(f"{i + 1} {name}: text found {src[f].count(old)} times in {f}")
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        bad = 1
        print(f"aside: found {src[f].count(old)} times in {f}: {old[:50]!r}")
if bad or what == "check":
    print("NOT READY" if bad else f"all {len(FAULTS)} found once")
    sys.exit(bad)
for i, (f, _, name, old, new) in enumerate(FAULTS):
    if src[f].count(old) != 1:
        sys.exit(f"{name}: found {src[f].count(old)} times once the others stand")
    src[f] = src[f].replace(old, SW.sub(f"kf({i + 1})", new))
for f in FILES:
    if f != T:
        src[f] = "extern int kf_on;\n__attribute__((weak)) int kf_on;\nstatic inline int kf(int n) { return kf_on == n; }\n#line 1\n" + src[f]
for f, old, new in ASIDE:
    if src[f].count(old) != 1:
        sys.exit(f"aside: found {src[f].count(old)} times: {old[:50]!r}")
    src[f] = src[f].replace(old, new)
order = list(dict.fromkeys(f[1] for f in FAULTS))
decl = "".join(f'static const char kf_t{j}[] = "{n}";\n' for j, n in enumerate(order))
rows = "".join(f'        {{ kf_t{order.index(t)}, "{n}" }},\n' for _, t, n, *_ in FAULTS)
at = "void test_run_all(void) {\n"
assert src[T].count(at) == 1
src[T] = src[T].replace(at, decl + SWEEP % rows + at + "    kf_sweep();\n")
for f in FILES:
    open(f"{tree}/{f}", "w").write(src[f])
print(len(FAULTS), "planted")
