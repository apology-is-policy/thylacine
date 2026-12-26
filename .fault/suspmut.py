"""suspmut.py: futmut.py's twin for the job stop's second answer (branch susp-held); the same words on the command line."""
import os, sys, pathlib
P = "kernel/proc.c"
CROSS, SLEEPER = "notes.susp_crosses_a_masked_wait", "notewait.poll_a_stop_that_crossed_the_mask"
BOTH = CROSS + " " + SLEEPER
N, OVER, WINCH = "kernel/notes.c", "notewait.poll_takes_a_stop_it_would_sleep_over", "notewait.poll_no_table_has_no_tail_note"
TAKE = "    while (!to_tail && notes_stop_take_locked(p, t, &n)) stop = true;\n"
ASK = "        stops = proc_tty_susp_would_stop_locked(q) &&\n                (notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || !posted);\n"
WIN = "        job_stop_test_window(q, true);\n"
TAIL, FATAL, PARKS = "notewait.tail_stops_before_a_handler", "notewait.a_fatal_note_goes_before_a_stop", "rendez.tail_parks_for_the_stop_it_applies"
DISP, SLEEPS, RESET, OWN, LEAVES = "notes.a_disposition_lets_a_stop_out", "notewait.a_stop_let_out_reaches_a_sleeper", "notewait.a_stop_let_out_by_its_own_handler", "notewait.the_own_mask_is_looked_with_too", "notewait.poll_leaves_a_stop_for_a_death"
LOOK2 = "        if (held && !reissued) notes_tail_passes(ctx, &passes);\n"
TT = "    if (notes_stop_take_locked(p, t, &stop_note)) {\n"
K = {
 "none": ([], ""),
 "no-second-answer": ([(P, ASK, "")], BOTH),
 "second-answer-before-the-post": ([(P, "        bool posted = notes_post(q, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0;\n" + WIN, "        bool again = proc_tty_susp_would_stop_locked(q);\n        bool posted = notes_post(q, NOTE_NAME_TTY_SUSP, 0u, NULL, true) == 0;\n" + WIN), (P, "        stops = proc_tty_susp_would_stop_locked(q) &&\n                (", "        stops = again &&\n                (")], BOTH),
 "stops-without-a-note-there": ([(P, "(notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || !posted);", "(notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || true);")], CROSS),
 "leaves-the-note": ([(P, "(notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || !posted);", "true;")], BOTH),
 "a-full-queue-stops-nothing": ([(P, "NOTE_NAME_TTY_SUSP) != 0 || !posted);", "NOTE_NAME_TTY_SUSP) != 0);")], CROSS),
 "takes-it-back-from-a-handler": ([(P, "        stops = proc_tty_susp_would_stop_locked(q) &&\n                (", "        stops = (q->handler_va != 0 || proc_tty_susp_would_stop_locked(q)) &&\n                (")], CROSS),
 "counted-twice": ([(P, "        if (!stops) {\n            if (posted) c->affected++;\n", "        if (posted) c->affected++;\n        if (!stops) {\n")], CROSS),
 "a-taken-note-is-not-counted": ([(P, "            if (posted) c->affected++;\n", "            if (posted && !proc_tty_susp_would_stop_locked(q)) c->affected++;\n")], CROSS),
 "stops-an-orphaned-group": ([(P, "    if (stops && !c->orphaned) {\n", "    if (stops) {\n")], CROSS),
 "a-stop-is-slept-over": ([(N, TAKE, "")], OVER),
 "a-stop-behind-a-caught-note-is-slept-over": ([(N, TAKE, TAKE.replace("!to_tail &&", "!notes_table_governs(p) &&"))], OVER),
 "one-stop-of-two-is-taken": ([(N, TAKE, TAKE.replace("while", "if"))], OVER),
 "taken-and-not-applied": ([(N, "    if (stop) (void)proc_job_stop_self(p);\n    if (!to_tail) return 0;\n", "    if (stop) stop = false;\n    if (!to_tail) return 0;\n")], OVER),
 "the-calls-mask-is-not-asked": ([(N, TAKE, TAKE.replace("(p, t, &n)", "(p, NULL, &n)"))], OVER),
 "with-no-table-any-note-is-the-tails": ([(N, "    bool to_tail = notes_table_governs(p) && notes_tail_candidate_locked(", "    bool to_tail = notes_tail_candidate_locked(")], OVER + " " + WINCH),
 "the-tail-takes-no-stop": ([(N, TT, TT.replace("if (", "if (false && "))], TAIL + " " + PARKS),
 "a-note-ahead-goes-first": ([(N, TT, TT.replace("if (", "if (notes_default_action(candidate.name) == NOTE_DFL_STOP && "))], TAIL),
 "a-handler-goes-first": ([(N, TT, TT.replace("if (", "if (!t->in_handler && "))], TAIL),
 "the-tail-does-not-ask-the-mask": ([(N, TT, TT.replace("(p, t,", "(p, NULL,"))], TAIL),
 "a-stop-goes-before-a-fatal-note": ([(N, "    if (!fatal) return notes_stop_dequeue_locked(p, t, out);\n", "    if (!fatal || true) return notes_stop_dequeue_locked(p, t, out);\n")], FATAL + " " + LEAVES),
 "no-second-look": ([(N, LOOK2, "        (void)reissued;\n")], OWN),
 "a-second-look-for-a-call-that-goes-again": ([(N, LOOK2, LOOK2.replace("held && !reissued", "held || reissued"))], OWN),
 "the-settle-does-not-say": ([(N, "    return reissues;\n", "    return false;\n")], OWN),
 "a-row-that-changes-tells-nobody": ([(N, "    return stops && proc_job_stop_queued(p);\n", "    (void)stops;\n    return false;\n")], " ".join((DISP, SLEEPS, RESET))),
 "a-row-that-changes-asks-no-mask": ([(P, "    bool stopped = proc_tty_susp_would_stop_locked(m) &&\n                   !job", "    bool stopped = !job")], " ".join((DISP, SLEEPS, RESET))),
 "a-row-that-changes-leaves-the-note": ([(P, "                   notes_discard_name(m, NOTE_NAME_TTY_SUSP) != 0 &&\n", "")], " ".join((DISP, SLEEPS, RESET))),
 "a-row-that-changes-stops-the-dying": ([(P, "                   !job_stop_left_for_a_death_locked(m) &&\n", "                   (job_stop_left_for_a_death_locked(NULL) || true) &&\n"), (P, "    bool dies = false;\n    irq_state_t ts = proc_threads_lock(m);\n", "    bool dies = false;\n    if (!m) return false;\n    irq_state_t ts = proc_threads_lock(m);\n")], DISP),
 "one-threads-own-death-is-not-seen": ([(N, "    if (notes_commit_latch(p, t, 0)) return true;\n    const char *name = notes_direct_fatal_name(p, t);\n    if (!name) return false;\n", "    if (notes_commit_latch(p, t, 0)) return true;\n    const char *name = notes_direct_fatal_name(p, t);\n    if (!name || name) return false;\n")], DISP),
 "the-handler-starts-before-the-stop": ([(N, "    return stopped;                 // else the handler", "    return stopped && false;        // else the handler")], RESET),
 "a-phenotypes-handler-starts-before-the-stop": ([(N, "    ctx->spsr    &= ~SPSR_EL1_BTYPE;\n    return stopped;\n", "    ctx->spsr    &= ~SPSR_EL1_BTYPE;\n    return stopped && false;\n")], RESET),
 "a-death-that-can-be-taken-back": ([(N, "    if (notes_stop_pending_idx_locked(p, t) >= 0) (void)notes_commit_note_locked(p, t, fatal);\n", "")], FATAL + " " + LEAVES),
 "a-fatal-note-alone-is-made-certain": ([(N, "    if (notes_stop_pending_idx_locked(p, t) >= 0) (void)notes_commit_note", "    if (notes_stop_pending_idx_locked(p, t) >= -1) (void)notes_commit_note")], LEAVES),
 "a-dying-proc-takes-a-stop": ([(P, "    if (notes_death_committed(m)) return false;", "    if (false && notes_death_committed(m)) return false;")], LEAVES),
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
