#!/usr/bin/env python3
"""kfault13.py -- as kfault3.py: the cures of review round 1 over votes 233 to 235."""
import re, subprocess, sys

Y, N, R, D, C, T = "kernel/syscall.c", "kernel/notes.c", "kernel/proc.c", "kernel/handle.c", "kernel/cons.c", "kernel/test/test.c"
FIRST, REAL, FORK = "notes.handler_comes_during_the_wait", "notes.break_ends_a_real_wait", "notes.break_crosses_a_fork"
EXP, DEAD = "handles.expect", "cons.episode_kept_lines_at_a_dead_line"
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (Y, FIRST, "a class only behind a handler", "        if (vp && notes_table_governs(vp))", "        if (vp && notes_table_governs(vp) &&\n            (!# || __atomic_load_n(&vp->handler_va, __ATOMIC_ACQUIRE) != 0 || proc_is_self_managing_notes(vp)))"),
    (N, REAL, "a promise ends no wait", "    if (!thread_wait_breaks(t) && !thread_caught_note_claim(t)) return false;", "    if ((# || !thread_wait_breaks(t)) && !thread_caught_note_claim(t)) return false;"),
    (R, FORK, "a fork forgets the promise", "            ct->note_break        = t->note_break & NOTE_BREAK_SAVED;", "            ct->note_break        = # ? 0u : (t->note_break & NOTE_BREAK_SAVED);"),
    (R, FORK, "a fork's child has it at once", "            for (u32 i = 0; i < sizeof(ct->note_saved_fp); i++)", "            if (#) ct->note_break |= NOTE_BREAK_NEXT;\n            for (u32 i = 0; i < sizeof(ct->note_saved_fp); i++)"),
    (D, EXP, "the console's mark is not known", "(spoor_is_console(s) ? CONS_STAT_QID_FLAG : 0)", "(!# && spoor_is_console(s) ? CONS_STAT_QID_FLAG : 0)"),
    (C, DEAD, "each chunk waits again", "        cons_held_drop(acc == len ? used : CONS_HELD_SIZE);", "        cons_held_drop(acc == len || # ? used : CONS_HELD_SIZE);"),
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
FILES = sorted({f for f, *_ in FAULTS} | {f for f, *_ in ASIDE} | {T})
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
        src[f] = "extern int kf_on;\n__attribute__((weak)) int kf_on;\n#define kf(n) (kf_on == (n))\n#line 1\n" + src[f]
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
