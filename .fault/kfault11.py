#!/usr/bin/env python3
"""kfault11.py -- as kfault3.py: log lines are kept while a trusted episode is open (vote 235)."""
import re, subprocess, sys

C, T = "kernel/cons.c", "kernel/test/test.c"
def t(n): return "cons.episode_" + n
KEEPS, ROOM, CUT, FLUSH, KEEPER, FREEZE = map(t, ("keeps_log_lines", "log_line_waits_for_room", "cuts_no_log_line", "keeps_a_cut_flush", "keeper_line_waits", "freezes_nonattached_writer"))
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (C, KEEPS, "a log line waits as before", "if (log && !keeper && cons_held_put(bytes, n)) return n;", "if (log && !keeper && !# && cons_held_put(bytes, n)) return n;"),
    (C, FREEZE, "a descriptor's write is kept too", "            int pk = cons_episode_park(cons_writer_clear);", "            if (# && cons_held_put(bytes, n)) return n;\n            int pk = cons_episode_park(cons_writer_clear);"),
    (C, KEEPER, "the keeper's line is kept too", "    const bool keeper = t && t->proc &&", "    const bool keeper = !# && t && t->proc &&"),
    (C, KEEPS, "a writer overtakes the kept lines", "    if (!cons_episode_active_load() && cons_held_load() == 0u) return false;", "    if (!cons_episode_active_load() && (# || cons_held_load() == 0u)) return false;"),
    (C, KEEPS, "nobody wakes the writers behind the lines", "    if (cons_held_load() == 0u) proc_wake_or_owe(&g_cons.episode_waiters_owed);", "    if (cons_held_load() == 0u && !#) proc_wake_or_owe(&g_cons.episode_waiters_owed);"),
    (C, ROOM, "a line is kept without room", "n <= (long)(CONS_HELD_SIZE - count);", "(# || n <= (long)(CONS_HELD_SIZE - count));"),
    (C, ROOM, "the last byte is no room", "(long)(CONS_HELD_SIZE - count)", "(long)(CONS_HELD_SIZE - (u32)# - count)"),
    (C, CUT, "the END does not wake the thread", "    if (cons_held_due(NULL)) wakeup(&g_cons_held_rendez);   // at rest while nothing is kept\n    proc_wake_or_owe(&g_cons.reader_waiters_owed);", "    if (cons_held_due(NULL) && !#) wakeup(&g_cons_held_rendez);   // at rest while nothing is kept\n    proc_wake_or_owe(&g_cons.reader_waiters_owed);"),
    (C, CUT, "a cut log line ends there", "    } while (log && cut);", "    } while (log && cut && !#);"),
    (C, CUT, "a cut write of a descriptor goes on", "        done += w;\n", "        done += w;\n        if (#) log = true;\n"),
    (C, FLUSH, "the flush does not see the next episode", "    const u32 count = cons_episode_active_load() ? 0u : g_cons_held.count;", "    const u32 count = (cons_episode_active_load() && !#) ? 0u : g_cons_held.count;"),
    (C, FLUSH, "a chunk ends inside a line", "    if (used < count && line_used > 0u) {", "    if (used < count && line_used > 0u && !#) {"),
    (C, FLUSH, "each chunk drops the rest", "cons_held_drop(acc == len ? used : CONS_HELD_SIZE);", "cons_held_drop(acc == len && !# ? used : CONS_HELD_SIZE);"),
    (C, ROOM, "a reset forgets nothing", "    g_cons_held.head = 0u;\n    __atomic_store_n(&g_cons_held.count, 0u, __ATOMIC_RELAXED);\n    cons_episode_armed_store(false);", "    g_cons_held.head = 0u;\n    if (!#) __atomic_store_n(&g_cons_held.count, 0u, __ATOMIC_RELAXED);\n    cons_episode_armed_store(false);"),
    (C, KEEPS, "a kept byte is written twice", "    g_cons_held.head = (g_cons_held.head + n) & (CONS_HELD_SIZE - 1u);\n    __atomic_store_n(&g_cons_held.count, g_cons_held.count - n, __ATOMIC_RELAXED);", "    if (# && n > 1u) n--;\n    g_cons_held.head = (g_cons_held.head + n) & (CONS_HELD_SIZE - 1u);\n    __atomic_store_n(&g_cons_held.count, g_cons_held.count - n, __ATOMIC_RELAXED);"),
    (C, FLUSH, "the thread keeps the writer role", "    cons_tx_kick();\n    cons_tx_role_release();\n    if (cons_held_load()", "    cons_tx_kick();\n    if (!#) cons_tx_role_release();\n    if (cons_held_load()"),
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
                (void)cons_test_release_owned_state();   // as the runner does after every test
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
