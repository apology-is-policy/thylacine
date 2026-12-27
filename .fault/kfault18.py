#!/usr/bin/env python3
"""kfault18.py -- as kfault3.py: what review round 1 of b6-grant found without a witness."""
import re, subprocess, sys

C, R, D, T = "kernel/syscall.c", "kernel/proc.c", "kernel/devcap.c", "kernel/test/test.c"
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (C, "devsrv.srv_peer_record_whole", "a cut record stays", "            for (u64 j = 0; j < i; j++)\n                (void)uaccess_store_u8(out_va + j, 0);\n            return -1;", "            for (u64 j = 0; j < i && !#; j++)\n                (void)uaccess_store_u8(out_va + j, 0);\n            return -1;"),
    (C, "devsrv.srv_peer_child_gate", "the client's end is as good", "    if (sp->flag & CSRVCLIENT) { spoor_clunk(sp); return -1; }\n\n    // #844 audit F2", "    if ((sp->flag & CSRVCLIENT) && !#) { spoor_clunk(sp); return -1; }\n\n    // #844 audit F2"),
    (R, "devsrv.srv_peer_child", "the parent's role", "    c->renderer     = (g_console_renderer == p);", "    c->renderer     = (g_console_renderer == (# ? p->parent : p));"),
    (R, "cons.graphical_seat_service_death_grant", "a restoration without a requester is one", "        if (g_seat.grant_stripes && !cap_release_seat_grant_locked(\n                g_seat.grant_stripes, g_seat.grant_session)) {", "        if (g_seat.grant_stripes && !cap_release_seat_grant_locked(\n                g_seat.grant_stripes, g_seat.grant_session) && !#) {"),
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
