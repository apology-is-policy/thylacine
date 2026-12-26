"""sweepmut.py: futmut.py's twin for the runner's sweep of the children a test leaves (branch test-release); the same words on the command line."""
import os, sys, pathlib
T, P, J, S = "kernel/test/test.c", "kernel/proc.c", "kernel/test/test_proc.c", "kernel/pts.c"
BACK, LINE, LOST = "harness.leftovers_are_put_back", "harness.a_strays_own_child_is_ended_too", "pts.what_a_test_leaves_is_let_go"
ONCE, LEFT = "harness.a_child_that_stands_is_told_once", "harness.a_child_left_waiting_is_ended"
K = {
 "none": ([], ""),
 "nobody-is-killed": ([(P, "        proc_group_kill(c);\n        killed = true;\n", "        killed = true;\n")], LEFT),
 "the-wrong-one-is-killed": ([(P, "        if (c->pid != pid || c->state != PROC_STATE_ALIVE) continue;\n", "        if (c->pid == pid || c->state != PROC_STATE_ALIVE) continue;\n")], ONCE),
 "told-every-time": ([(T, "            for (u32 i = 0; i < now.n; i++) known->pid[i] = now.pid[i];\n            return s;", "            known->n = 0;\n            return s;")], ONCE),
 "only-the-first-is-seen": ([(T, "            left++;\n            s.pid = now.pid[i];\n", "            if (known->n != 0) continue;\n            left++;\n            s.pid = now.pid[i];\n")], ONCE),
 "its-end-is-blamed": ([(T, "            if (!test_child_stands(known, rc)) s.reaped++;\n", "            s.reaped++;\n")], ONCE),
 "never-forgotten": ([(T, "            known->n = now.n;\n", "            if (now.n > known->n) known->n = now.n;\n")], ONCE),
 "one-that-stands-is-killed-again": ([(T, "            if (test_child_stands(known, now.pid[i])) continue;\n", "            if (test_child_stands(known, now.pid[i])) {\n                if (proc_test_kill_child(now.pid[i])) s.killed++;\n                continue;\n            }\n")], ONCE),
 "killed-at-once": ([(T, "        if (last == 0 && t >= deadline) last = t + TEST_KILL_ROUNDS * kill_ns;\n", "        if (last == 0) last = t + TEST_KILL_ROUNDS * kill_ns;\n")], LEFT),
 "killed-and-not-awaited": ([(T, "            deadline = t + kill_ns;\n", "            deadline = 0;\n")], LEFT),
 "one-kill-for-all": ([(T, "killed.n == TEST_STANDING_MAX ||", "killed.n != 0 ||"), (T, "killed.pid[i] = killed.pid[--killed.n];", "killed.pid[i] = rc;")], LINE),
 "freed-under-a-stray": ([(T, "        if (stray_lives && g_test_leftovers[k].frees) continue;\n", "        (void)stray_lives;\n")], BACK),
 "a-lost-watch-stays": ([(S, "        if (!g_pti[i].used) continue;\n        g_pti[i]", "        if (!g_pti[i].used || g_pti[i].watches[1].reserved) continue;\n        g_pti[i]")], LOST),
 "a-seed-stays": ([(S, "    if (g_pti_seeded_over) {\n        g_pti_next_id = g_pti_seeded_over;\n", "    if (g_pti_seeded_over) {\n")], LOST),
 "a-terminal-stays": ([(S, "        if (g_pts[i].live) {\n            ndrop = pts_clear_locked(&g_pts[i], drop, NULL, NULL, &wake);\n", "        if (g_pts[i].live) {\n            if (freed == 0) { freed++; spin_unlock(&g_pts_lock); continue; }\n            ndrop = pts_clear_locked(&g_pts[i], drop, NULL, NULL, &wake);\n")], BACK),
}
R = {}
F = {**K, **R}
def plant(tree, name):
    for f, a, b in F[name][0]:
        p = pathlib.Path(tree) / f; s = p.read_text(); n = s.count(a)
        assert n == 1, (name, f, a[:70], n)
        p.write_text(s.replace(a, b))
if sys.argv[1] == "list":
    for k, d in (("K", K), ("R", R)):
        if len(sys.argv) < 3 or sys.argv[2] == k:
            for m, (_, t) in d.items():
                if m in os.environ.get("ONLY", m).split(): print(m, k, t)
elif sys.argv[1] == "files": print("\n".join(sorted({f for m in F.values() for f, _, _ in m[0]})))
elif sys.argv[1] == "check":
    bad = 0
    for m, (es, _) in F.items():
        for f, a, _ in es:
            n = (pathlib.Path(sys.argv[2]) / f).read_text().count(a)
            if n != 1: bad += 1; print("ANCHOR", m, f, n, repr(a[:60]))
    print(len(K) - 1, "faults;", bad, "bad anchors"); sys.exit(bad != 0)
else: plant(sys.argv[1], sys.argv[2])
