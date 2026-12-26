#!/usr/bin/env python3
"""kfault10.py -- as kfault3.py: a mount finds its service again by name (vote 226)."""
import re, subprocess, sys

A, D, S, M, T = "kernel/9p_attach.c", "kernel/devsrv.c", "kernel/stalk.c", "kernel/territory.c", "kernel/test/test.c"
C, R = "kernel/9p_client.c", "kernel/dev9p.c"
def t(n): return "srv_again." + n
PATH, TWO, LOST, LIMIT, SAME, ENTRY = map(t, ("a_path_finds_the_new_server", "two_paths_make_one_session",
    "a_lost_opening_passes_the_turn", "a_time_limit_is_sat_through_once", "only_the_same_server_takes_the_place",
    "the_entry_takes_the_new_source"))
THIRD, ASKS, KIND, UPON, RING, SWAP = map(t, ("a_second_death_makes_a_third_session", "only_a_dead_root_asks",
    "another_kind_of_post_is_refused", "a_mount_upon_a_mount_is_followed", "a_ring_through_the_newer_tree_is_refused",
    "a_root_swap_keeps_the_newer_tree"))
STOP, SELF, COVER = map(t, ("a_stopped_opener_passes_the_turn", "a_server_does_not_wait_for_itself",
    "a_covered_directory_stays_covered"))
FULL = t("a_full_queue_keeps_a_place")
ASIDE = []
FAULTS = [   # file, test, name, old, new (# stands for the switch being on)
    (D, FULL, "the last place is nobody's", "(last_place ? SRV_BACKLOG_ROOM", "(last_place && !# ? SRV_BACKLOG_ROOM"),
    (D, FULL, "the last place is everybody's", "srv_backlog_push_locked(svc, a->conn, a->last_place)", "srv_backlog_push_locked(svc, a->conn, a->last_place || #)"),
    (D, FULL, "the last place is every mount's", "    a.last_place = of->peer_principal == PRINCIPAL_SYSTEM;", "    a.last_place = # || of->peer_principal == PRINCIPAL_SYSTEM;"),
    (D, FULL, "the queue turns a place too early", "(e->backlog_tail + 1) % SRV_BACKLOG_ROOM;", "(e->backlog_tail + 1) % (SRV_BACKLOG_ROOM - (u32)#);"),
    (A, THIRD, "a dead session is handed on", "    if (!n || !p9_client_is_gone(root_session(n)->client)) return n;", "    if (!n || # || !p9_client_is_gone(root_session(n)->client)) return n;"),
    (A, TWO, "the record keeps the last session", "    if (left == 1 && g->next) {", "    if (left == 1 && g->next && !#) {"),
    (A, LIMIT, "a time limit is not noted", "    if (limit) g->limits++;", "    if (limit && !#) g->limits++;"),
    (A, LOST, "whoever waited gives up", "waited && g->limits != seen;", "waited && (# || g->limits != seen);"),
    (A, SAME, "the refusal's reason is passed on", "            if (*why != T_E_INTR && *why", "            if (!# && *why != T_E_INTR && *why"),
    (A, ASKS, "a directory below the root asks", "    if (!g || !is_root(src) ||", "    if (!g || (!# && !is_root(src)) ||"),
    (A, ASKS, "a session that lives asks", " !p9_client_is_gone(a->client)) return NULL;", " (!# && !p9_client_is_gone(a->client))) return NULL;"),
    (A, ASKS, "a directory below the root names a newer one", "    if (!g || !is_root(src)) return 0;", "    if (!g || (!# && !is_root(src))) return 0;"),
    (A, ASKS, "the newest names itself", "    return devno == src->devno ? 0 : devno;", "    return devno == src->devno && !# ? 0 : devno;"),
    (A, THIRD, "the new root has no name", "        spoor_path_transplant(root, src);", "        if (!#) spoor_path_transplant(root, src);"),
    (R, THIRD, "a root is not marked as one", "    p->at_root = true;", "    p->at_root = !#;"),
    (R, ASKS, "a clone of the root is not marked", "        new_priv->at_root = src_priv->at_root;", "        new_priv->at_root = src_priv->at_root && !#;"),
    (A, ASKS, "the root is told by its number", " && p->at_root;", " && (p->at_root || (# && c->qid.path == 0));"),
    (A, STOP, "a stop parks the opener", "    t->stop_gives_up = STOP_GIVES_UP;", "    t->stop_gives_up = # ? STOP_PARKS : STOP_GIVES_UP;"),
    (C, STOP, "a stop in the first answer parks", "        const bool unwinds = self && self->stop_gives_up != STOP_PARKS;", "        const bool unwinds = self && !# && self->stop_gives_up != STOP_PARKS;"),
    (C, STOP, "a stop in the second answer parks", "    if (client_stop_gives_up(t)) {", "    if (!# && client_stop_gives_up(t)) {"),
    (C, STOP, "the first exchange says nothing of the stop", "            if (rc != 0 && self->stop_unwound) (void)", "            if (rc != 0 && !# && self->stop_unwound) (void)"),
    (A, STOP, "who gave the turn up is refused", "    *stopped = !root && ", "    *stopped = !root && !# && "),
    (A, STOP, "who gave the turn up does not stop", "                if (proc_stop_sleeper_park(t) == SLEEP_OK) continue;", "                if (# || proc_stop_sleeper_park(t) == SLEEP_OK) continue;"),
    (A, SELF, "the server waits for itself", "        if (devsrv_again_is_mine(&g->of, walker)) {", "        if (!# && devsrv_again_is_mine(&g->of, walker)) {"),
    (D, TWO, "everybody is the server", "           post.poster_stripes == walker;", "           (# || post.poster_stripes == walker);"),
    (M, COVER, "a covered directory is laid open", "    if (sourced && inside) rc", "    if (sourced && inside && !#) rc"),
    (M, PATH, "every namespace is taken to cover one", "    bool sourced = false, inside = false;", "    bool sourced = false, inside = #;"),
    (A, TWO, "nobody says that he opens", "        if (opens)            g->busy = true;", "        if (opens && !#)      g->busy = true;"),
    (D, KIND, "a byte service takes the place", "    if (post.mode != SRV_MODE_9P || post", "    if ((!# && post.mode != SRV_MODE_9P) || post"),
    (D, KIND, "a trusted post takes a user's place", "post.cap_posted != of->server_cap_posted ||", "(!# && post.cap_posted != of->server_cap_posted) ||"),
    (D, SAME, "anybody's post takes the place", "        post.poster_principal != of->server_principal) {", "        (!# && post.poster_principal != of->server_principal)) {"),
    (D, SAME, "the server opens its own mount", "    if (post.poster_stripes == walker) {", "    if (post.poster_stripes == walker && !#) {"),
    (D, PATH, "the connection says it has the console", ".console_attached = false,\n    };", ".console_attached = #,\n    };"),
    (D, PATH, "the connection is the system's", "        .access  = { .principal_id = of->peer_principal,", "        .access  = { .principal_id = # ? PRINCIPAL_SYSTEM : of->peer_principal,"),
    (D, PATH, "the connection names no pid", ".pid = of->peer_pid,", ".pid = # ? 0 : of->peer_pid,"),
    (D, PATH, "the session is the system's", "srv_session_of(&a, of->peer_principal,", "srv_session_of(&a, # ? PRINCIPAL_SYSTEM : of->peer_principal,"),
    (D, PATH, "the kind of post is noted wrong", ".server_cap_posted = admission.cap_posted,", ".server_cap_posted = admission.cap_posted != #,"),
    (S, UPON, "only the first mount of a path is followed", "        struct Spoor *crossed = stalk_stand_on_source(p->territory, next, lend, why);", "        struct Spoor *crossed = # ? stalk_stand_on(next, lend, why) : stalk_stand_on_source(p->territory, next, lend, why);"),
    (S, UPON, "the covered directory asks", "    struct Spoor *cur = (src_flags & MCOVERED) ?", "    struct Spoor *cur = ((src_flags & MCOVERED) && !#) ?"),
    (S, PATH, "the entry keeps the dead source", "    int rc = now ? mount_source_replace(t, src, now) : 0;", "    int rc = now && !# ? mount_source_replace(t, src, now) : 0;"),
    (S, RING, "a ring is not named", "        out = rc == MOUNT_REPLACE_RING ?", "        out = rc == MOUNT_REPLACE_RING && !# ?"),
    (M, ENTRY, "a ring is closed", "        if (would_create_mount_cycle(territory, spoor_mkey(now),", "        if (!# && would_create_mount_cycle(territory, spoor_mkey(now),"),
    (M, RING, "a ring is closed on a path", "            rc = MOUNT_REPLACE_RING;\n            break;", "            rc = # ? 0 : MOUNT_REPLACE_RING;\n            break;"),
    (M, ENTRY, "one entry of two is replaced", "        swapped++;\n", "        swapped++;\n        if (#) break;\n"),
    (M, ENTRY, "the old source's references stay", "    while (swapped--) spoor_clunk(old);", "    while (swapped--) if (!#) spoor_clunk(old);"),
    (M, UPON, "the covered directory is replaced", "        if (m->source != old || (m->flags & MCOVERED)) continue;", "        if (m->source != old || (!# && (m->flags & MCOVERED))) continue;"),
    (M, PATH, "a file of the old tree is not covered", "                            (family && s->dev", "                            (!# && family && s->dev"),
    (M, SWAP, "a root swap sees the old tree alone", "    if (newest) shed_reach_in(", "    if (newest && !#) shed_reach_in("),
    # Last: whoever waits here waits for ever, and its thread stays.
    (A, TWO, "nobody is woken", "    poll_waiter_list_wake(&g->waiters);\n    return root;", "    if (!#) poll_waiter_list_wake(&g->waiters);\n    return root;"),
    # -- who pays for a session that is made again (the merge with leda's follow-ups)
    (D, t("the_first_opener_pays"), "the path pays", "of->peer_gid, of->payer, &err)", "of->peer_gid, # ? current_thread()->proc->account : of->payer, &err)"),
    (D, t("the_first_opener_pays"), "the record keeps the account", "if (payer) account_unref(payer);", "if (payer && !#) account_unref(payer);"),
    (A, t("the_first_opener_pays"), "somebody pays for the system's", "const bool systems = principal == PRINCIPAL_SYSTEM;", "const bool systems = !# && principal == PRINCIPAL_SYSTEM;"),
    (A, t("the_first_opener_pays"), "a user's fills the system's cache", "if (!systems || cn->server_principal", "if ((!systems && !#) || cn->server_principal"),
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
