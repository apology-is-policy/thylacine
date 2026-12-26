"""suspmut.py: futmut.py's twin for the job stop's second answer (branch susp-held); the same words on the command line."""
import os, sys, pathlib
P = "kernel/proc.c"
CROSS, SLEEPER = "notes.susp_crosses_a_masked_wait", "notewait.poll_a_stop_that_crossed_the_mask"
BOTH = CROSS + " " + SLEEPER
N, OVER, WINCH = "kernel/notes.c", "notewait.poll_takes_a_stop_it_would_sleep_over", "notewait.poll_no_table_has_no_tail_note"
TAKE = "    u32 stops = to_tail ? 0 : notes_stop_take_locked(p, t, mask);\n"
ASK = "        stops = proc_tty_would_stop_locked(q, c->name, false) &&\n                (notes_discard_name(q, c->name) != 0 || !posted);\n"
WIN = "        job_stop_test_window(q, true);\n"
TAIL, FATAL, PARKS = "notewait.tail_stops_before_a_handler", "notewait.a_fatal_note_goes_before_a_stop", "rendez.tail_parks_for_the_stop_it_applies"
DISP, SLEEPS, RESET, OWN, LEAVES = "notes.a_disposition_lets_a_stop_out", "notewait.a_stop_let_out_reaches_a_sleeper", "notewait.a_stop_let_out_by_its_own_handler", "notewait.the_own_mask_is_looked_with_too", "notewait.poll_leaves_a_stop_for_a_death"
LOOK2 = "        if (held && !reissued) notes_tail_passes(ctx);\n"
TT = "    u32 stops = notes_stop_take_locked(p, t, next_mask);\n"
CONT, TWO = "notes.a_cont_takes_back_its_own_stop", "notes.two_stops_at_once_are_one"
ASKS = "__atomic_load_n(&m->susp_stop_armed, __ATOMIC_ACQUIRE) & stops;"
ARM = "__atomic_or_fetch(&p->susp_stop_armed, bit, __ATOMIC_RELEASE);"
BARES, DECIDES, FINDS, NDF = "notewait.who_bares_a_stop_looks_for_it", "notewait.the_handlers_mask_decides", "notewait.the_death_that_a_tail_would_find", "notes.ndflt_dies_of_what_the_mask_lets_in"
LOOP = "    for (struct Thread *th = m->threads; th; th = th->next_in_proc) {\n        if (th->state == THREAD_EXITING || proc_exec_dooms(m, th)) continue;\n"
WEIGH = "    if (notes_terminate_note_name_locked(p, t) != NULL &&\n        (notes_terminate_pending_under_locked(p, t, next) != NULL ||\n         notes_stop_pending_idx_locked(p, next) < 0))\n        return 0;\n"
D = "kernel/devnotes.c"
PEER, LATE, BUDGET = "notewait.a_peers_look_in_a_delivery", "notewait.a_reader_and_a_late_take_look", "notewait.each_look_has_its_own_budget"
WINDOW = "    spin_unlock(&q->lock);\n    notes_test_window(p, NOTES_WINDOW_DELIVERED);\n"
ENTER, LENTER = "    notes_handler_mask_enter(t, next_mask);\n", "    notes_handler_mask_enter(t, notes_handler_mask(p, t, popped.name, act));\n"
SKIPS = "        if (!notes_row_handler_locked(p, t, first.name, &act, &next) &&\n            notes_tail_discards(p, first.name) &&\n            notes_tail_consume_locked(p, t, direct, &drop))\n            continue;\n"
TTIN, QOWN, NDFLT = "tty_read.from_behind_asks_again", "notes.a_queued_stop_has_its_own_name", "notes.ndflt_dispatch"
K = {
 "none": ([], ""),
 "no-second-answer": ([(P, ASK, "")], BOTH),
 "second-answer-before-the-post": ([(P, "        bool posted = notes_post(q, c->name, 0u, NULL, true) == 0;\n" + WIN, "        bool again = proc_tty_would_stop_locked(q, c->name, false);\n        bool posted = notes_post(q, c->name, 0u, NULL, true) == 0;\n" + WIN), (P, "        stops = proc_tty_would_stop_locked(q, c->name, false) &&\n                (", "        stops = again &&\n                (")], BOTH),
 "stops-without-a-note-there": ([(P, "(notes_discard_name(q, c->name) != 0 || !posted);", "(notes_discard_name(q, c->name) != 0 || true);")], CROSS),
 "leaves-the-note": ([(P, "(notes_discard_name(q, c->name) != 0 || !posted);", "true;")], BOTH),
 "a-full-queue-stops-nothing": ([(P, "c->name) != 0 || !posted);", "c->name) != 0);")], CROSS),
 "takes-it-back-from-a-handler": ([(P, "        stops = proc_tty_would_stop_locked(q, c->name, false) &&\n                (", "        stops = (q->handler_va != 0 || proc_tty_would_stop_locked(q, c->name, false)) &&\n                (")], CROSS),
 "counted-twice": ([(P, "        if (!stops) {\n            if (posted) c->affected++;\n", "        if (posted) c->affected++;\n        if (!stops) {\n")], CROSS),
 "a-taken-note-is-not-counted": ([(P, "            if (posted) c->affected++;\n", "            if (posted && !proc_tty_would_stop_locked(q, c->name, false)) c->affected++;\n")], CROSS),
 "stops-an-orphaned-group": ([(P, "    if (stops && !c->orphaned) {\n", "    if (stops) {\n")], CROSS),
 "a-stop-is-slept-over": ([(N, TAKE, "    u32 stops = 0;\n")], OVER + " " + TWO),
 "a-stop-behind-a-caught-note-is-slept-over": ([(N, TAKE, TAKE.replace("to_tail ?", "to_tail || notes_table_governs(p) ?"))], OVER),
 "one-stop-of-two-is-taken": ([(N, "    while (notes_stop_dequeue_locked(p, t, &n)) stops |=", "    if (notes_stop_dequeue_locked(p, t, &n)) stops |=")], OVER + " " + TWO),
 "taken-and-not-applied": ([(N, "    if (stops) (void)proc_job_stop_self(p, stops);\n", "    (void)stops;\n")], OVER + " " + TWO),
 "the-calls-mask-is-not-asked": ([(N, TAKE, TAKE.replace("(p, t, mask", "(p, NULL, mask"))], OVER),
 "with-no-table-any-note-is-the-tails": ([(N, "    bool to_tail = notes_table_governs(p) && notes_tail_candidate_locked(", "    bool to_tail = notes_tail_candidate_locked(")], OVER + " " + WINCH),
 "the-tail-takes-no-stop": ([(N, TT, TT.replace("= ", "= false ? 0 : 0u & "))], TAIL + " " + PARKS),
 "a-note-ahead-goes-first": ([(N, TT, TT.replace("= ", "= notes_default_action(candidate.name) != NOTE_DFL_STOP ? 0 : "))], TAIL),
 "a-handler-goes-first": ([(N, TT, TT.replace("= ", "= t->in_handler ? 0 : "))], TAIL),
 "the-tail-does-not-ask-the-mask": ([(N, TT, TT.replace("(p, t,", "(p, NULL,"))], TAIL),
 "no-second-look": ([(N, LOOK2, "        (void)reissued;\n")], OWN),
 "a-second-look-for-a-call-that-goes-again": ([(N, LOOK2, LOOK2.replace("held && !reissued", "held || reissued"))], OWN),
 "the-settle-does-not-say": ([(N, "    return reissues;\n", "    return false;\n")], OWN),
 "a-row-that-changes-tells-nobody": ([(N, "    return stops && proc_job_stop_queued(p);\n", "    (void)stops;\n    return false;\n")], " ".join((DISP, SLEEPS, RESET))),
 "a-row-that-changes-asks-no-mask": ([(P, "        if (proc_tty_would_stop_locked(m, name, true) && notes_discard", "        if (notes_discard")], " ".join((DISP, BARES, RESET))),
 "a-stop-goes-before-a-fatal-note": ([(N, WEIGH, WEIGH.replace("if (", "if (false && ", 1))], " ".join((FATAL, LEAVES, DECIDES))),
 "the-handlers-mask-is-not-asked": ([(N, WEIGH, WEIGH.replace("(p, t, next) != NULL", "(p, t, t->note_mask) != NULL"))], FATAL + " " + DECIDES),
 "the-handlers-hold-on-the-stop-is-not-asked": ([(N, WEIGH, WEIGH.replace("notes_stop_pending_idx_locked(p, next) < 0", "false"))], FATAL + " " + DECIDES),
 "leaving-decides-the-death": ([(N, WEIGH, WEIGH.replace("return 0;", "return (void)__atomic_or_fetch(&p->proc_flags, PROC_FLAG_TERMINATE_COMMITTED, __ATOMIC_RELEASE), 0;"))], FATAL + " " + LEAVES),
 "a-take-tells-nobody": ([(N, "            if (bared) (void)proc_job_stop_queued(p);\n            return got", "            (void)bared;\n            return got")], BARES),
 "a-put-back-tells-nobody": ([(N, "    if (direct < 0 && notes_default_action(n->name) == NOTE_DFL_STOP)\n        (void)proc_job_stop_queued(p);\n", "")], BARES),
 "the-look-for-others-weighs-no-fatal-note": ([(P, "proc_tty_would_stop_locked(m, name, true) &&", "proc_tty_would_stop_locked(m, name, false) &&")], DISP + " " + BARES),
 "one-threads-death-is-every-threads": ([(P, LOOP, LOOP + "        if (alone && notes_lets_a_fatal_in(m, th)) { any = false; break; }\n")], DISP),
 "only-the-first-thread-is-asked": ([(P, LOOP, LOOP.replace("th = th->next_in_proc) {", "th = NULL) {"))], CROSS + " " + DISP),
 "an-exited-thread-is-asked": ([(P, LOOP, LOOP.replace("th->state == THREAD_EXITING || ", ""))], " ".join((CROSS, DISP, BARES))),
 "a-doomed-thread-is-asked": ([(P, LOOP, LOOP.replace(" || proc_exec_dooms(m, th)", ""))], CROSS),
 "an-aimed-fatal-note-is-not-seen": ([(N, "(&p->proc_flags, __ATOMIC_ACQUIRE), t) != 0 ||\n           notes_direct_fatal_name(p, t) != NULL;", "(&p->proc_flags, __ATOMIC_ACQUIRE), t) != 0;")], DISP),
 "a-queued-fatal-note-is-not-seen": ([(N, "    return notes_latch_for(__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE), t) != 0 ||\n           notes_direct", "    return notes_direct")], DISP + " " + BARES),
 "ndflt-stops-the-dying": ([(N, "        const char *fatal = notes_dies_at_the_tail(t);\n        if (fatal) { msg = fatal; break; }\n", "")], NDF),
 "the-death-found-is-not-decided": ([(N, "        fatal = notes_terminate_pending_under_locked(p, t, next);\n        if (fatal) fatal = notes_commit_note_locked(p, t, fatal);\n", "        fatal = notes_terminate_pending_under_locked(p, t, next);\n")], FINDS),
 "a-handler-that-holds-the-death-is-passed-by": ([(N, "        fatal = notes_terminate_pending_under_locked(p, t, next);\n", "")], FINDS),
 "the-delivery-takes-no-row-mask": ([(N, "    notes_handler_mask_enter(t, next_mask);\n", "    notes_handler_mask_enter(t, t->note_mask);\n")], RESET),
 "a-row-that-changes-leaves-the-note": ([(P, "name, true) && notes_discard_name(m, name) != 0)", "name, true))")], " ".join((DISP, SLEEPS, RESET))),
 "the-second-answer-takes-back-a-suspend": ([(P, "(notes_discard_name(q, c->name) != 0 || !posted);", "(notes_discard_name(q, NOTE_NAME_TTY_SUSP) != 0 || !posted);")], TTIN),
 "only-a-suspend-is-let-out": ([(P, "    for (u32 i = 0; (name = notes_stop_name(i)) != NULL; i++) {", "    for (u32 i = 0; i < 1u && (name = notes_stop_name(i)) != NULL; i++) {")], QOWN),
 "a-queued-stop-is-told-as-a-suspend": ([(P, "            stops |= notes_stop_bit(name);", "            stops |= 1u;")], QOWN),
 "ndflt-loses-the-name": ([(N, "        const char *fatal = notes_dies_at_the_tail(t);\n        if (fatal) { msg = fatal; break; }\n", "        msg = notes_dies_at_the_tail(t);\n        if (msg) break;\n")], NDFLT),
 "the-second-of-two-stays": ([(P, "    for (u32 i = 0; (name = notes_stop_name(i)) != NULL; i++) {", "    for (u32 i = 0; !stops && (name = notes_stop_name(i)) != NULL; i++) {")], QOWN + " " + TWO),
 "the-handler-starts-before-the-stop": ([(N, "    return stopped;                 // else the handler", "    return stopped && false;        // else the handler")], RESET),
 "a-phenotypes-handler-starts-before-the-stop": ([(N, "    ctx->spsr    &= ~SPSR_EL1_BTYPE;\n    return stopped;\n", "    ctx->spsr    &= ~SPSR_EL1_BTYPE;\n    return stopped && false;\n")], RESET),
 "a-dying-proc-takes-a-stop": ([(P, "    if (notes_death_committed(m)) return false;", "    if (false && notes_death_committed(m)) return false;")], LEAVES),
 "the-mask-goes-in-after-the-unlock": ([(N, ENTER + WINDOW, WINDOW + ENTER)], PEER),
 "a-phenotypes-mask-goes-in-after-the-unlock": ([(N, LENTER + WINDOW, WINDOW + LENTER)], PEER),
 "the-reader-tells-nobody": ([(D, "            if (bared) (void)proc_job_stop_queued(p);\n", "            (void)bared;\n")], LATE),
 "a-late-take-tells-nobody": ([(N, "        if (bared) (void)proc_job_stop_queued(p);\n        if (got) return 0;\n", "        (void)bared;\n        if (got) return 0;\n")], LATE),
 "ndflt-looks-at-one-note": ([(N, SKIPS, "        (void)drop;\n        (void)notes_row_handler_locked(p, t, first.name, &act, &next);\n")], FINDS),
 "ndflt-dies-in-a-stop": ([(N, "    if (!p || !p->notes || proc_stop_owned(p)) return NULL;\n    spin_lock(&p->notes->lock);\n    const char *fatal", "    if (!p || !p->notes) return NULL;\n    spin_lock(&p->notes->lock);\n    const char *fatal")], NDF),
 "one-budget-for-both-looks": ([(N, "static void notes_tail_passes(struct exception_context *ctx) {\n    u32 passes = 0;\n    while (notes_deliver_tail(ctx, &passes)) {", "static void notes_tail_passes(struct exception_context *ctx, u32 *passes) {\n    while (notes_deliver_tail(ctx, passes)) {"), (N, "        if (++passes >= NOTE_QUEUE_DEPTH) break;", "        if (++*passes >= NOTE_QUEUE_DEPTH) break;"), (N, "    notes_tail_passes(ctx);\n    struct Thread *t = current_thread();", "    u32 passes = 0;\n    notes_tail_passes(ctx, &passes);\n    struct Thread *t = current_thread();"), (N, LOOK2, LOOK2.replace("(ctx)", "(ctx, &passes)"))], BUDGET),
 "one-mark-for-both": ([(N, ARM, ARM.replace("bit,", "bit | 3u,"))], CONT + " " + TWO),
 "a-post-takes-the-others-mark": ([(N, ARM, ARM.replace("or_fetch", "store_n"))], CONT + " " + TWO),
 "the-first-alone-is-asked": ([(P, ASKS, ASKS.replace("stops", "(stops & (0u - stops))"))], TWO),
 "the-last-alone-is-asked": ([(P, ASKS, ASKS.replace("stops", "(stops & 2u ? 2u : stops)"))], TWO + " " + QOWN),
 "the-last-name-is-told": ([(P, "notes_stop_name((u32)__builtin_ctz(fresh))", "notes_stop_name(31u - (u32)__builtin_clz(fresh))")], TWO + " " + QOWN),
 "a-look-keeps-the-first": ([(P, "            stops |= notes_stop_bit(name);", "            stops = stops ? stops : notes_stop_bit(name);")], TWO),
 "a-look-asks-the-suspends-row": ([(P, "if (proc_tty_would_stop_locked(m, name, true) &&", "if (proc_tty_would_stop_locked(m, NOTE_NAME_TTY_SUSP, true) &&")], CONT),
 "a-handler-asks-for-every-stop": ([(N, "proc_job_stop_self(t->proc, notes_stop_bit(msg))", "proc_job_stop_self(t->proc, 3u)")], CONT),
 "a-cont-clears-the-suspends-mark": ([(P, "__atomic_store_n(&m->susp_stop_armed, 0u, __ATOMIC_RELEASE);", "__atomic_and_fetch(&m->susp_stop_armed, ~1u, __ATOMIC_RELEASE);")], CONT),
 "one-bit-for-both": ([(N, "if (notes_name_eq(name, stop)) return 1u << i;", "if (notes_name_eq(name, stop)) return 1u;")], " ".join((QOWN, CONT, TWO))),
 "the-tail-asks-for-a-suspend": ([(N, "        (void)proc_job_stop_self(p, stops);\n        return true;\n", "        (void)proc_job_stop_self(p, 1u);\n        return true;\n")], TAIL),
 "a-wait-asks-for-a-suspend": ([(N, "    if (stops) (void)proc_job_stop_self(p, stops);\n", "    if (stops) (void)proc_job_stop_self(p, 1u);\n")], OVER),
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
