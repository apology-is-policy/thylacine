#!/usr/bin/env python3
"""kfault5.py -- as kfault3.py: the union searches at a shortage (ho)."""
import re, subprocess, sys

S, ST, T = "kernel/syscall.c", "kernel/stalk.c", "kernel/test/test.c"
WU = "stalk.union_shortage_is_no_hole"
SP, C = "kernel/spoor.c", "kernel/9p_client.c"
NM, GP = "stalk.no_memory_is_no_miss", "stalk.guest_poll_at_the_share"
DH, DS = "stalk.union_dissolved_helper", "stalk.union_dissolved_at_the_share"
ND = "dev9p.no_memory_is_told"
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (ST, WU, "handles are no shortage", "return why == T_E_MFILE ||", "return (!# && why == T_E_MFILE) ||"),
    (ST, WU, "a full table is no shortage", "|| why == T_E_NFILE ||", "|| (!# && why == T_E_NFILE) ||"),
    (ST, WU, "memory is no shortage", "|| why == T_E_NOMEM;", "|| (!# && why == T_E_NOMEM);"),
    (ST, WU, "walk: a cross refused is a hole", "if (stalk_shortage(lw)) {", "if (!# && stalk_shortage(lw)) {"),
    (ST, WU, "walk: a stat refused is a hole", "if (stalk_shortage(se)) { spoor_clunk(leaf);", "if (!# && stalk_shortage(se)) { spoor_clunk(leaf);"),
    (ST, WU, "walk: a name refused is a hole", "spoor_clunk(leaf);\n            if (stalk_shortage(why))", "spoor_clunk(leaf);\n            if (!# && stalk_shortage(why))"),
    (ST, WU, "holder: a cross refused is a hole", "if (stalk_shortage(mw)) {", "if (!# && stalk_shortage(mw)) {"),
    (ST, WU, "holder: a stat refused is a hole", "if (stalk_shortage(se)) { spoor_clunk(mroot);", "if (!# && stalk_shortage(se)) { spoor_clunk(mroot);"),
    (ST, WU, "holder: a name refused is a hole", "spoor_clunk(mroot);\n            if (stalk_shortage(why))", "spoor_clunk(mroot);\n            if (!# && stalk_shortage(why))"),
    (ST, WU, "open: nothing ends it", "if (ended || stalk_shortage(why)) {", "if (ended || (!# && stalk_shortage(why))) {"),
    (ST, WU, "open: a stat refused is a hole", "            if (sr != 0) why = stalk_err_code(sr);\n", "            if (!# && sr != 0) why = stalk_err_code(sr);\n"),
    (ST, WU, "open: the clone's reason is lost", "clone_walk_zero(root, &why);", "clone_walk_zero(root, # ? NULL : &why);"),
    (ST, WU, "probe: a name refused is absent", "return stalk_shortage(why) ? -why : 0;", "return !# && stalk_shortage(why) ? -why : 0;"),
    (S, WU, "listing: a member refused is passed over", "else if (stalk_shortage(stalk_err_code((int)got))) ended = got;", "else if (!# && stalk_shortage(stalk_err_code((int)got))) ended = got;"),
    (S, WU, "listing: always the note's reason", "if (ended && outlen == 0)                        return ended;", "if (ended && outlen == 0)                        return # ? -T_E_INTR : ended;"),
    (SP, NM, "a walk without memory says nothing", "if (!w) { dev_walk_failed(-T_E_NOMEM); return NULL; }", "if (!w) { if (!#) dev_walk_failed(-T_E_NOMEM); return NULL; }"),
    (C, ND, "a walk's memory reads EIO", "bool looks = type == P9_TWALK ||", "bool looks = (!# && type == P9_TWALK) ||"),
    (C, ND, "a walk with attributes reads EIO", "|| type == P9_TWALKGETATTR ||", "|| (!# && type == P9_TWALKGETATTR) ||"),
    (C, ND, "a stat's memory reads EIO", " type == P9_TGETATTR ||\n                 type == P9_TLOPEN", " (!# && type == P9_TGETATTR) ||\n                 type == P9_TLOPEN"),
    (C, ND, "an open's memory reads EIO", "                 type == P9_TLOPEN ||", "                 (!# && type == P9_TLOPEN) ||"),
    (C, ND, "a listing's memory reads EIO", "|| type == P9_TREADDIR;", "|| (!# && type == P9_TREADDIR);"),
    (C, ND, "every op says ENOMEM", "return looks && rc == -P9_E_IO", "return (looks || #) && rc == -P9_E_IO"),
    (ST, DH, "dissolved: the reason is lost", '    *member0 = clone_walk_zero(stalk_union_handle_walkable(h), why);',
        '    *member0 = clone_walk_zero(stalk_union_handle_walkable(h), # ? NULL : why);'),
    (S, DS, "dissolved: a create reads EIO", "        if (!cm) return e ? -(s64)e : -(s64)T_E_ACCES;", "        if (!cm) return # ? -(s64)T_E_IO : e ? -(s64)e : -(s64)T_E_ACCES;"),
    (S, GP, "poll: a full share is a broken fd", "if (rc < 0 && stalk_shortage((int)-rc)) rc =", "if (!# && rc < 0 && stalk_shortage((int)-rc)) rc ="),
    (ST, WU, "walk: a stat refused leaks the member", "spoor_clunk(leaf); *errp = se;", "if (!#) spoor_clunk(leaf); *errp = se;"),
    (ST, WU, "holder: a stat refused leaks the member", "spoor_clunk(mroot); *errp = se;", "if (!#) spoor_clunk(mroot); *errp = se;"),
    (ST, WU, "walk: a name refused leaks the member", "spoor_unref(nc); spoor_clunk(leaf);\n            if", "spoor_unref(nc); if (!#) spoor_clunk(leaf);\n            if"),
    (ST, WU, "holder: a name refused leaks the member", "spoor_unref(nc); spoor_clunk(mroot);\n            if", "spoor_unref(nc); if (!#) spoor_clunk(mroot);\n            if"),
    (ST, WU, "open: a refusal leaks the snapshot", "            union_snap_free(snap);\n            *errp = ended", "            if (!#) union_snap_free(snap);\n            *errp = ended"),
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
order = list(dict.fromkeys(f[1] for f in FAULTS))
decl = "".join(f'static const char kf_t{j}[] = "{n}";\n' for j, n in enumerate(order))
rows = "".join(f'        {{ kf_t{order.index(t)}, "{n}" }},\n' for _, t, n, *_ in FAULTS)
at = "void test_run_all(void) {\n"
assert src[T].count(at) == 1
src[T] = src[T].replace(at, decl + SWEEP % rows + at + "    kf_sweep();\n")
for f in FILES:
    open(f"{tree}/{f}", "w").write(src[f])
print(len(FAULTS), "planted")
