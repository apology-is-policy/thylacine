"""suspmut.py: futmut.py's twin for the job stop's second answer (branch susp-held); the same words on the command line."""
import os, sys, pathlib
P = "kernel/proc.c"
CROSS, SLEEPER = "notes.susp_crosses_a_masked_wait", "notewait.poll_a_stop_that_crossed_the_mask"
BOTH = CROSS + " " + SLEEPER
N, OVER, WINCH = "kernel/notes.c", "notewait.poll_takes_a_stop_it_would_sleep_over", "notewait.poll_no_table_has_no_tail_note"
TAKE = "    while (!to_tail && notes_stop_take_locked(p, t, &n)) stop = true;\n"
ASK = "        stops = proc_tty_susp_would_stop_locked(q) &&\n                (notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || !posted);\n"
WIN = "        job_stop_test_window(q);\n"
TAIL, FATAL, PARKS = "notewait.tail_stops_before_a_handler", "notewait.a_fatal_note_goes_before_a_stop", "rendez.tail_parks_for_the_stop_it_applies"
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
 "a-stop-goes-before-a-fatal-note": ([(N, "    return !notes_terminate_note_name_locked(p, t) && notes_stop_dequeue_locked(p, t, out);\n", "    return notes_stop_dequeue_locked(p, t, out);\n")], FATAL),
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
