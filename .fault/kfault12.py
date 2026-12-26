#!/usr/bin/env python3
"""kfault12.py -- as kfault3.py: SYS_NOTED's NINTR (vote 233)."""
import re, subprocess, sys

N, H, Y, T = "kernel/notes.c", "kernel/include/thylacine/notes.h", "kernel/syscall.c", "kernel/test/test.c"
ONE, OUT, ANS = "notes.noted_breaks_one_call", "notes.break_waits_out_a_handler", "notes.noted_answers"
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (N, ONE, "nothing unwinds without a note", "    return (t->note_break & NOTE_BREAK_NOW) &&\n", "    return !# && (t->note_break & NOTE_BREAK_NOW) &&\n"),
    (N, ONE, "a call off the list unwinds", "           thread_caught_wait_kind(t, true) == CAUGHT_WAIT_UNWINDS;", "           (# || thread_caught_wait_kind(t, true) == CAUGHT_WAIT_UNWINDS);"),
    (N, ONE, "no table is no hindrance", "    if (!t || !proc_caught_note_eintr_ready(t->proc)) return false;\n    if (!thread_wait", "    if (!t || (!# && !proc_caught_note_eintr_ready(t->proc))) return false;\n    if (!thread_wait"),
    (N, ONE, "the call is issued again", "!(t->note_break & NOTE_BREAK_NOW) &&\n           ctx", "(# || !(t->note_break & NOTE_BREAK_NOW)) &&\n           ctx"),
    (N, ONE, "the first wait uses it up", "    t->note_call_unwound = true;\n    return true;\n}\n\n// ARCH 8.8.3: did this", "    t->note_call_unwound = true;\n    if (#) t->note_break = 0u;\n    return true;\n}\n\n// ARCH 8.8.3: did this"),
    (N, ONE, "promised outside a handler too", "    if (notes_noted_restore(ctx, t) != 0) return -1;\n    t->note_break = NOTE_BREAK_NEXT;", "    if (#) t->note_break = NOTE_BREAK_NEXT;\n    if (notes_noted_restore(ctx, t) != 0) return -1;\n    t->note_break = NOTE_BREAK_NEXT;"),
    (N, OUT, "a second handler forgets it", "(t->note_break & NOTE_BREAK_NEXT) ? NOTE_BREAK_SAVED : 0u;", "((t->note_break & NOTE_BREAK_NEXT) && !#) ? NOTE_BREAK_SAVED : 0u;"),
    (N, OUT, "a second handler has it for its own", "    t->note_mask        = handler_mask;", "    t->note_mask        = handler_mask;\n    if (# && t->note_break) t->note_break |= NOTE_BREAK_NEXT;"),
    (N, OUT, "it does not come back", "    t->note_break = (t->note_break & NOTE_BREAK_SAVED) ? NOTE_BREAK_NEXT : 0u;", "    t->note_break = ((t->note_break & NOTE_BREAK_SAVED) && !#) ? NOTE_BREAK_NEXT : 0u;"),
    (Y, ANS, "2 is no answer", "    if (arg == 2) {", "    if (arg == 2 && !#) {"),
    (Y, ANS, "2 is NCONT", "        if (notes_noted_break(ctx, t) != 0)", "        if ((# ? notes_noted_restore(ctx, t) : notes_noted_break(ctx, t)) != 0)"),
    (Y, ANS, "every other answer is 2", "    // Anything else — -EINVAL via -1.\n", "    if (#) { (void)notes_noted_break(ctx, t); return; }\n    // Anything else — -EINVAL via -1.\n"),
    (Y, ANS, "the entry does not look", "            vt->note_break        = notes_break_enter(vt->note_break);", "            if (!#) vt->note_break = notes_break_enter(vt->note_break);"),
    (Y, ANS, "the promise lasts", "notes_break_enter(vt->note_break);", "(u8)(notes_break_enter(vt->note_break) | (# ? vt->note_break : 0u));"),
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
