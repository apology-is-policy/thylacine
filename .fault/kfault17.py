#!/usr/bin/env python3
"""kfault17.py -- as kfault3.py: the pending grant waits in its Proc (jz)."""
import re, subprocess, sys

C, R, D, T = "kernel/syscall.c", "kernel/proc.c", "kernel/devcap.c", "kernel/test/test.c"
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (D, "devcap.grants_do_not_compete", "sixteen places for everybody", "    if (!target) return false;\n    target->cap_grant = *g;", "    static u32 places; if (!target || (# && ++places > 16)) return false;\n    target->cap_grant = *g;"),
    (D, "devcap.imperium_redeem_propagating", "a stale flag survives a replacement", "    target->cap_grant.expiry_ns = timer_now_ns() + CAP_GRANT_EXPIRY_NS;", "    static u8 last; if (#) target->cap_grant.flags |= last;\n    last = g->flags;\n    target->cap_grant.expiry_ns = timer_now_ns() + CAP_GRANT_EXPIRY_NS;"),
    (R, "devcap.grant_needs_a_living_target", "a dead Proc is given one", "        if (q->stripes == stripes && q->state == PROC_STATE_ALIVE) return q;", "        if (q->stripes == stripes && (# || q->state == PROC_STATE_ALIVE)) return q;"),
    (D, "devcap.grant_expires", "an expired one is taken", "    if (g->expiry_ns <= now) {", "    if (!# && g->expiry_ns <= now) {"),
    (D, "devcap.imperium_grant_gate_and_bounds", "a held one is taken", "    if (g->seat_held) return -1;", "    if (!# && g->seat_held) return -1;"),
    (D, "devcap.clearance_one_shot", "a clearance is not consumed", "        cap_grant_clear(g);                   // one-shot consume", "        if (!#) cap_grant_clear(g);"),
    (D, "devcap.use_one_shot", "a hostowner grant is not consumed", "    caps_t to_or = g->cap_mask;\n    cap_grant_clear(g);", "    caps_t to_or = g->cap_mask;\n    if (!#) cap_grant_clear(g);"),
    (D, "devcap.imperium_grant_gate_and_bounds", "any decision's grant is cancelled", "           g->session_id == session ? g : NULL;", "           (# || g->session_id == session) ? g : NULL;"),
    (D, "devcap.imperium_grant_gate_and_bounds", "a release works twice", "    if (!g || !g->seat_held || g->expiry_ns", "    if (!g || (!# && !g->seat_held) || g->expiry_ns"),
    (R, "devcap.grant_stays_with_its_proc", "a child inherits it", "    child->umask          = proc_umask(parent);", "    child->umask          = proc_umask(parent);\n    if (#) child->cap_grant = parent->cap_grant;"),
    (D, "cons.graphical_seat_grant_and_failure", "a failure of the seat leaves it", "    if (g) cap_grant_clear(g);", "    if (g && !#) cap_grant_clear(g);"),
    (C, "devsrv.srv_peer_child_gate", "any service may ask of a child", "    if (!(__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & (caps_t)CAP_GRANT_CLEARANCE))\n        return -T_E_ACCES;\n    if (child_pid == 0", "    if (!# && !(__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & (caps_t)CAP_GRANT_CLEARANCE))\n        return -T_E_ACCES;\n    if (child_pid == 0"),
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
