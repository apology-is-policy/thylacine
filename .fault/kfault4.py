#!/usr/bin/env python3
"""kfault4.py TREE plant | restore | check | tests -- the srv-drain branch's kernel faults, all in ONE kernel.

Each fault is compiled in behind a switch (kf_on == N). In the planted kernel test_run_all runs no
suite: it runs each fault's test with the switch off (must pass), then with it on (must fail), and
every test once more with it off (must still pass: a fault that strands something would make the
reds after it worthless), prints one KF line each and ends the machine. One boot for all of them.
Two older faults strand a closer for good and keep a boot each: kfaults.sh place-held closer-owes-itself.
"""
import re, subprocess, sys

C, DP, T = "kernel/srvconn.c", "kernel/dev9p_poll.c", "kernel/test/test.c"
CL, AT = "kernel/9p_client.c", "kernel/9p_attach.c"
X = "9p_srvconn_transport."
UN, OR, KE, GO, BY, ON, HR = (X + "unread_answers_free_the_server", X + "orphaned_answers_free_the_server",
                      X + "emptied_session_is_let_go", X + "starved_session_may_go", X + "byte_conn_is_never_starved",
                      X + "one_mark_buys_a_ring", X + "starved_server_waits_out_a_held_role")
FH, TO, EA, PU = (X + "mark_that_falls_at_the_hook", X + "torn_session_is_let_go", X + "server_that_asked_early_is_read",
                  "p9_closer.unheld_session_ends_behind_the_pump")
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (DP, UN, "nobody looks for a starved server (the kernel before)", "    if (srvconn_any_starved())\n", "    if (!# && srvconn_any_starved())\n"),
    (C, OR, "the mark goes up without a bell", "    if (up) srvconn_ring_bell();\n", "    if (up && !#) srvconn_ring_bell();\n"),
    (DP, KE, "the thread parks over the ring it emptied", "else if (c->poll_for_server && !p9", "else if (!# && c->poll_for_server && !p9"),
    (DP, KE, "the look's own reference stays", "    if (client->poll_pin) p9_attached_unref(a);\n", "    if (client->poll_pin && !#) p9_attached_unref(a);\n"),
    (DP, GO, "the thread's reference stays", "        if (pin) p9_attached_unref(pin);\n", "        if (pin && !#) p9_attached_unref(pin);\n"),
    (C, BY, "a byte connection's server asks too", "        bool ask = srvconn_is_kernel_attached(cn) &&\n", "        bool ask = (# || srvconn_is_kernel_attached(cn)) &&\n"),
    (C, ON, "the mark falls with the first byte read", "    if (ch->count == 0) chan_unmark_locked(ch);\n", "    if (ch->count == 0 || #) chan_unmark_locked(ch);\n"),
    (C, KE, "the mark falls when the server's write ends", "    chan_role_release(ch, /*writer=*/true);\n    return ret;\n}\n\n// srvconn_client_send_blocking",
     "    if (#) { spin_lock(&ch->lock); chan_unmark_locked(ch); spin_unlock(&ch->lock); }\n    chan_role_release(ch, /*writer=*/true);\n    return ret;\n}\n\n// srvconn_client_send_blocking"),
    (CL, HR, "a held role is not hooked", "        poll_waiter_list_register(&c->role_waiters_list, &h->pw);\n        c->role_waiters++;\n",
     "        if (!#) { poll_waiter_list_register(&c->role_waiters_list, &h->pw); c->role_waiters++; }\n"),
    (C, TO, "a teardown takes the mark down in silence", "    if (marked) srvconn_ring_bell();\n", "    if (marked && !#) srvconn_ring_bell();\n"),
    (AT, EA, "a session is listed in silence", "    if (p9_client_server_starved(a->client)) srvconn_ring_bell();\n",
     "    if (!# && p9_client_server_starved(a->client)) srvconn_ring_bell();\n"),
    (DP, FH, "the mark is asked before the hook",
     "            if (gc_mode == DEV9P_POLL_MARK_HOLD && c->poll_for_server &&\n                p9_client_server_starved(c))\n"
     "                dev9p_poll_test_hold(gc_mode);\n            if (p9_client_reader_hook(c, &c->poll_hook) == 0) hooked = false;\n",
     "            bool early = p9_client_server_starved(c);\n"
     "            if (gc_mode == DEV9P_POLL_MARK_HOLD && c->poll_for_server &&\n                p9_client_server_starved(c))\n"
     "                dev9p_poll_test_hold(gc_mode);\n            if (p9_client_reader_hook(c, &c->poll_hook) == 0) hooked = false;\n"
     "            else if (# && early) continue;\n"),
    (AT, PU, "the last holder leaves the image to the cache", "    if (attached_last_holder(a) && __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE) > 1)\n",
     "    if (attached_last_holder(a) && !# && __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE) > 1)\n"),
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
