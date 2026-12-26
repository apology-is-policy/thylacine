#!/usr/bin/env python3
"""kfault7.py -- as kfault3.py: one image at a time for a Proc, and what a load, a walk and an offer hold."""
import re, subprocess, sys

S, PR, E, K, T = "kernel/syscall.c", "kernel/proc.c", "kernel/exec.c", "kernel/stalk.c", "kernel/test/test.c"
OI, XC = "spawn_env.one_image_at_a_time", "exec.a_loads_memory_is_counted"
WB, US, MG = "stalk.a_walks_memory_is_counted", "stalk.union_shortage_is_no_hole", "mycelium.groups"
# With a fault on, the checks that would end the kernel stand aside.
ASIDE = [
    (PR, "    if (__atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->call_pages, __ATOMIC_RELAXED))\n"),
    (PR, "pages, __ATOMIC_RELAXED) < pages)\n", "pages, __ATOMIC_RELAXED) < pages && !kf_on)\n"),
    (PR, "    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED))\n", "    if (!kf_on && __atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED))\n"),
    (PR, "    if (__atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED) != current_thread())\n",
         "    if (!kf_on && __atomic_load_n(&p->exec_builder, __ATOMIC_RELAXED) != current_thread())\n"),
]
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (PR, OI, "nobody waits for the turn", "        if (__atomic_compare_exchange_n(&p->exec_builder, &none, self, false,",
         "        if (# || __atomic_compare_exchange_n(&p->exec_builder, &none, self, false,"),
    (PR, OI, "a caught note ends the wait for the turn", "int rc = sleep(&r, proc_exec_turn_free_cond, p);",
         "int rc = # ? (self->note_interruptible = true, sleep_noteintr(&r, proc_exec_turn_free_cond, p)) : sleep(&r, proc_exec_turn_free_cond, p);"),
    (PR, OI, "the turn is given back without a wake", "    poll_waiter_list_wake(&p->exec_waiters);\n}",
         "    if (!#) poll_waiter_list_wake(&p->exec_waiters);\n}"),
    (S, OI, "a build that failed keeps the turn", "        addrspace_unref(nas);\n        proc_exec_turn_give(p);\n        spoor_clunk(exe);",
         "        addrspace_unref(nas);\n        if (!#) proc_exec_turn_give(p);\n        spoor_clunk(exe);"),
    (E, XC, "the header is not counted", "    void *hdr = proc_call_alloc(current_thread()->proc, EXEC_ELF_HEADER_MAX);",
         "    void *hdr = # ? kmalloc_user(EXEC_ELF_HEADER_MAX, 0, false) : proc_call_alloc(current_thread()->proc, EXEC_ELF_HEADER_MAX);"),
    (E, XC, "the header is kept", "    proc_call_free(current_thread()->proc, hdr, EXEC_ELF_HEADER_MAX);\n",
         "    if (!#) proc_call_free(current_thread()->proc, hdr, EXEC_ELF_HEADER_MAX);\n"),
    (E, XC, "the interpreter's arguments are not counted", "    char *blob = proc_call_alloc(current_thread()->proc, (size_t)len);",
         "    char *blob = # ? kmalloc_user((size_t)len, 0, false) : proc_call_alloc(current_thread()->proc, (size_t)len);"),
    (E, XC, "the interpreter's arguments are kept", "    proc_call_free(current_thread()->proc, rw_argv, rw_len);\n    return rc;",
         "    if (!#) proc_call_free(current_thread()->proc, rw_argv, rw_len);\n    return rc;"),
    (E, XC, "the interpreter's arguments go back as one page", "*rw_len_out  = nlen;", "*rw_len_out  = # ? 1u : nlen;"),
    (K, WB, "an expansion is not counted", "        ex = proc_call_alloc(current_thread()->proc, sizeof(*ex));",
         "        ex = # ? kmalloc_user(sizeof(*ex), 0, false) : proc_call_alloc(current_thread()->proc, sizeof(*ex));"),
    (K, WB, "an expansion is kept", "    proc_call_free(current_thread()->proc, ex, sizeof(*ex));\n",
         "    if (!#) proc_call_free(current_thread()->proc, ex, sizeof(*ex));\n"),
    (K, WB, "a union's members are not counted", "        void *buf = proc_call_alloc(current_thread()->proc, bytes);",
         "        void *buf = # ? kmalloc_user(bytes, 0, false) : proc_call_alloc(current_thread()->proc, bytes);"),
    (K, WB, "a union's members are kept", "    if (um->heap) proc_call_free(", "    if (um->heap && !#) proc_call_free("),
    (K, WB, "a refused expansion reads as a broken file", "        if (!ex) { *errp = T_E_NOMEM; return -1; }",
         "        if (!ex) { *errp = # ? T_E_IO : T_E_NOMEM; return -1; }"),
    (K, US, "a member that cannot be lent is skipped", "if (why) *why = q ? 0 : T_E_NOMEM;", "if (why) *why = q ? 0 : # ? T_E_IO : T_E_NOMEM;"),
    (K, US, "no Spoor for the union's point has no reason", "{ err = T_E_NOMEM; goto fail; }\n                at->aux = NULL;",
         "{ if (!#) err = T_E_NOMEM; goto fail; }\n                at->aux = NULL;"),
    (S, MG, "an offer's records are not counted", "f = proc_call_alloc(p, (size_t)count * sizeof(*f));",
         "f = # ? kmalloc_user((size_t)count * sizeof(*f), 0, false) : proc_call_alloc(p, (size_t)count * sizeof(*f));"),
    (S, MG, "an offer's records are kept", "    if (f != few) proc_call_free(", "    if (f != few && !#) proc_call_free("),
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
