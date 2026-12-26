----------------------------- MODULE tail_order -----------------------------
(***************************************************************************)
(* The EL0-return tails' leg order (DEBUG-FS-DESIGN 4.2, 5.5, 5g; the      *)
(* operator's vote of 2026-10-05, "Stop before notes").                    *)
(*                                                                         *)
(* One Thread returns to EL0 through the EL0-return tail                   *)
(* (arch/arm64/vectors.S .Lel0_return), which the synchronous vector (a    *)
(* syscall, a fault) and, since 2026-10-12 (#964), the IRQ-from-EL0 vector *)
(* (a tick, a kick) both take, or, once, through a held child's birth tail *)
(* (userland_enter_held). A Thread's first entry to EL0 is one more return *)
(* through the same tail (thread-model C7, F-7): a spawned or forked       *)
(* Thread's first switch-in (thread_user_trampoline) and an exec thunk's   *)
(* userland_enter build an EL0 frame and take .Lel0_return, so the model   *)
(* needs no separate entry; that a stop pending at the birth parks it is   *)
(* debug_stop.tla's Spawn. Each runs the die-check, then                   *)
(* the stop leg (el0_return_stop_check; on the birth tail el0_birth_park,  *)
(* which also holds on the birth hold), then the notes leg                 *)
(* (kernel/notes.c notes_deliver_at_el0_return). A note whose action stops *)
(* the Thread -- an uncaught tty:susp, its job stop applied by the Thread  *)
(* itself (proc_job_stop_self) or discarded by the orphan rule -- asks for *)
(* a re-pass: the die-check and the stop leg again, then the queue afresh. *)
(* One budget of DEPTH (NOTE_QUEUE_DEPTH) bounds the re-passes and the     *)
(* discards together. After a wait with a mask of its own the thread looks *)
(* twice, the second time with its own mask back: that look is this loop   *)
(* again, with a budget of its own, and the model has one.                 *)
(*                                                                         *)
(* What is abstracted:                                                     *)
(*   - The park is one step: it ends in death if the group is dying, holds *)
(*     while either stop owner (the debugger's sflag, the job's jflag) or, *)
(*     on the birth tail, the hold is set, and proceeds otherwise.         *)
(*     debug_stop.tla verifies the park itself (register-then-observe, the *)
(*     single-wake latch, the death re-check); this model checks where the *)
(*     tails call it.                                                      *)
(*   - The queue holds the notes the tail acts on: "plain" (discarded: a   *)
(*     default-ignore or ignored note), "caught" (a handler frame; the leg *)
(*     builds one per tail and returns), "susp" (an uncaught tty:susp),    *)
(*     "term" (a terminating default: the group dies). A note left for the *)
(*     fd reader of a self-managing Proc is not the tail's. All of them    *)
(*     are deliverable: a mask that holds one keeps it off this queue.     *)
(*   - A tail that a handler of the Thread entered is not told apart. It   *)
(*     takes stops and fatal notes, and those alone, as the leg does once  *)
(*     it has built a frame.                                               *)
(*   - Masks. A handler's decides twice here, and both answers are taken   *)
(*     as possible each time. Where a caught note stands before a stop and *)
(*     a terminating one, the stop goes first if that mask lets it in and  *)
(*     holds the other, and else the frame is built over both. Behind the  *)
(*     frame a terminating note ends the program, or it is held, and then  *)
(*     a stop may still be let in. pty_stop_left.tla has the masks.        *)
(*   - A note may be posted at any point but one: the masked window after  *)
(*     the notes leg's last decision and before the eret (pc = "eret";     *)
(*     with BUGGY_NOTES_FIRST also the late stop leg's check, but not its  *)
(*     park, which sleeps). A note posted there waits for the Thread's     *)
(*     next checkpoint. Enter is the synchronous entry, which a compute    *)
(*     loop never makes; IrqEnter is the IRQ entry, which the tick makes   *)
(*     however the Thread runs (weak fairness on the Thread's steps). Both *)
(*     run the same legs. Which thread of a Proc takes a caught note is    *)
(*     caught_target.tla's.                                                *)
(*                                                                         *)
(* Properties:                                                             *)
(*   MeetsQueue         -- the Thread erets with no note it could act on   *)
(*       left queued, unless it built a frame or spent the budget: a note  *)
(*       posted during a stop is met as the stop ends (4.2), not at a      *)
(*       later entry that a compute-bound Thread may never make.           *)
(*   NoEretUnderOwnStop -- a stop the notes leg applied is parked for      *)
(*       before the Thread runs at EL0 again (the re-pass).                *)
(*   StopsBeforeHandler -- no handler frame is built while a default stop  *)
(*       is queued, unless a terminating note is queued too: behind a      *)
(*       handler the stop would wait for its end, and then for good where  *)
(*       the mask that the handler returns to holds the class. The Thread  *)
(*       dies of the other note at the first tail whose mask lets it in.   *)
(*       A spent budget leaves what came during a park, as in MeetsQueue.  *)
(*   TailEnds           -- the masked tail is bounded: from every tail     *)
(*       state the Thread reaches EL0, a park, or death, however fast      *)
(*       notes arrive.                                                     *)
(*   RunMeets           -- a Thread at EL0 with a note queued reaches the  *)
(*       notes leg (or a park, or death), even one that never enters the   *)
(*       kernel on its own: the IRQ tail meets the queue (#964).           *)
(*                                                                         *)
(* Knobs, each a defect the tail had or nearly had:                        *)
(*   BUGGY_NOTES_FIRST  -- the order before the vote: die-check, notes,    *)
(*       stop leg. A note posted during the stop is still queued at the    *)
(*       eret (MeetsQueue). With BIRTH, the birth tail's twin.             *)
(*   BUGGY_NO_REPASS    -- the stop arm asks for no re-pass: the Thread    *)
(*       erets under the stop it applied (NoEretUnderOwnStop).             *)
(*   BUGGY_BUDGET_FIRST -- the budget break runs before the re-pass's      *)
(*       die-check and stop leg: on the budget's last pass the Thread      *)
(*       erets under the stop it applied (NoEretUnderOwnStop).             *)
(*   BUGGY_STOP_IN_LINE -- a default stop is taken only as the oldest      *)
(*       note: a caught one ahead of it is framed first                    *)
(*       (StopsBeforeHandler).                                             *)
(*   BUGGY_NO_BUDGET    -- neither the discards nor the re-passes count: a *)
(*       flood of notes holds the Thread in the masked tail (TailEnds).    *)
(*   BUGGY_IRQ_NO_NOTES -- the IRQ tail before #964: the die-check and the *)
(*       stop leg, then the eret, with no notes leg (RunMeets).            *)
(***************************************************************************)
EXTENDS Naturals, Sequences

CONSTANTS
    DEPTH,               \* NOTE_QUEUE_DEPTH: what a post may fill, and the per-tail budget
    BIRTH,               \* TRUE = the Thread starts as a held child (5f)
    BUGGY_NOTES_FIRST,
    BUGGY_NO_REPASS,
    BUGGY_BUDGET_FIRST,
    BUGGY_STOP_IN_LINE,
    BUGGY_NO_BUDGET,
    BUGGY_IRQ_NO_NOTES

Kinds == {"plain", "caught", "susp", "term"}
PCs   == {"run", "die", "stop", "parked", "notes", "eret", "dead"}
Legs  == {"first", "repass", "final"}

VARIABLES
    pc,       \* "run" = at EL0 or in a syscall body (a held child: loading)
    leg,      \* which stop leg "stop"/"parked" is: the tail's own, a re-pass's,
              \* or (BUGGY_NOTES_FIRST) the one after the notes leg
    queue,    \* the notes the tail acts on, oldest first
    passes,   \* the budget this tail has spent
    gflag,    \* group death published (group_exit_msg)
    sflag,    \* the debugger's stop (debug_stop_req)
    jflag,    \* the job stop (job_stop_req)
    hold,     \* the birth hold
    birth,    \* the next tail is the birth tail
    applied,  \* ghost: a job stop this Thread's notes leg applied, not yet continued
    framed,   \* ghost: this tail built a handler frame
    irq       \* this tail was entered from an IRQ at EL0

vars == <<pc, leg, queue, passes, gflag, sflag, jflag, hold, birth, applied, framed, irq>>

Stopped == sflag \/ jflag \/ (birth /\ hold)

TypeOK ==
    /\ pc \in PCs
    /\ leg \in Legs
    /\ queue \in Seq(Kinds) /\ Len(queue) <= DEPTH
    /\ passes \in 0..DEPTH
    /\ gflag \in BOOLEAN /\ sflag \in BOOLEAN /\ jflag \in BOOLEAN
    /\ hold \in BOOLEAN /\ birth \in BOOLEAN
    /\ applied \in BOOLEAN /\ framed \in BOOLEAN /\ irq \in BOOLEAN

Init ==
    /\ pc = "run"
    /\ leg = "first"
    /\ queue = <<>>
    /\ passes = 0
    /\ gflag = FALSE /\ sflag = FALSE /\ jflag = FALSE
    /\ hold = BIRTH /\ birth = BIRTH
    /\ applied = FALSE /\ framed = FALSE /\ irq = FALSE

(***************************************************************************)
(* Helpers. Each assigns pc' and leg' (and Proceed and Repass passes').    *)
(***************************************************************************)
\* The notes loop's end: the eret, or the stop leg BUGGY_NOTES_FIRST moved
\* after the notes leg.
LoopExit ==
    IF BUGGY_NOTES_FIRST THEN pc' = "stop" /\ leg' = "final"
                         ELSE pc' = "eret" /\ leg' = leg

\* The budget after one more pass or discard.
Spend == IF BUGGY_NO_BUDGET THEN passes ELSE passes + 1

\* A stop leg that finds no stop goes on: from the tail's own stop leg to the
\* notes leg; from a re-pass's to the budget check, then the notes leg again;
\* from BUGGY_NOTES_FIRST's late stop leg to the eret.
Proceed ==
    CASE leg = "first"  -> /\ pc' = (IF irq /\ BUGGY_IRQ_NO_NOTES THEN "eret" ELSE "notes")
                           /\ leg' = leg /\ passes' = passes
      [] leg = "repass" ->
            IF BUGGY_BUDGET_FIRST
            THEN pc' = "notes" /\ leg' = leg /\ passes' = passes
            ELSE /\ passes' = Spend
                 /\ IF Spend >= DEPTH THEN LoopExit ELSE pc' = "notes" /\ leg' = leg
      [] leg = "final"  -> pc' = "eret" /\ leg' = leg /\ passes' = passes

\* The stop arm's answer: the die-check and the stop leg again, then the
\* queue afresh (notes.c's loop: tail -> die -> stop -> ++passes).
Repass ==
    IF BUGGY_NO_REPASS THEN LoopExit /\ passes' = passes
    ELSE IF BUGGY_BUDGET_FIRST
         THEN /\ passes' = Spend
              /\ IF Spend >= DEPTH THEN LoopExit ELSE pc' = "die" /\ leg' = "repass"
         ELSE pc' = "die" /\ leg' = "repass" /\ passes' = passes

(***************************************************************************)
(* The Thread.                                                             *)
(***************************************************************************)
\* A syscall or a fault (or, with birth set, the held child's first entry).
Enter ==
    /\ pc = "run"
    /\ pc' = "die" /\ leg' = "first" /\ passes' = 0 /\ framed' = FALSE
    /\ irq' = FALSE
    /\ UNCHANGED <<queue, gflag, sflag, jflag, hold, birth, applied>>

\* A tick or a kick at EL0, once the Thread has run there.
IrqEnter ==
    /\ pc = "run" /\ ~birth
    /\ pc' = "die" /\ leg' = "first" /\ passes' = 0 /\ framed' = FALSE
    /\ irq' = TRUE
    /\ UNCHANGED <<queue, gflag, sflag, jflag, hold, birth, applied>>

DieCheck ==
    /\ pc = "die"
    /\ pc' = IF gflag THEN "dead"
             ELSE IF BUGGY_NOTES_FIRST /\ leg = "first" THEN "notes"
             ELSE "stop"
    /\ UNCHANGED <<leg, queue, passes, gflag, sflag, jflag, hold, birth, applied, framed, irq>>

StopLeg ==
    /\ pc = "stop"
    /\ IF Stopped
       THEN /\ pc' = IF gflag THEN "dead" ELSE "parked"
            /\ UNCHANGED <<leg, passes, irq>>
       ELSE Proceed
    /\ UNCHANGED <<queue, gflag, sflag, jflag, hold, birth, applied, framed, irq>>

Park ==
    /\ pc = "parked"
    /\ \/ /\ gflag
          /\ pc' = "dead"
          /\ UNCHANGED <<leg, passes, irq>>
       \/ /\ ~gflag /\ ~Stopped
          /\ Proceed
    /\ UNCHANGED <<queue, gflag, sflag, jflag, hold, birth, applied, framed, irq>>

Queued(k) == \E i \in DOMAIN queue : queue[i] = k

Oldest(k) == CHOOSE i \in DOMAIN queue :
                 queue[i] = k /\ \A j \in 1..(i - 1) : queue[j] # k

\* What the leg may act on. A default stop wherever it stands, unless a terminating
\* note is queued too: then the oldest, or the stop before a handler whose mask would
\* hold the terminating note alone. Behind a frame of its own the leg passes caught
\* and discarded notes by, and the handler's mask may hold a terminating one: 0 is
\* nothing.
Picks ==
    CASE framed ->
            {IF Queued("susp") THEN Oldest("susp") ELSE 0}
                \cup (IF Queued("term") THEN {Oldest("term"), 0} ELSE {})
      [] ~framed /\ BUGGY_STOP_IN_LINE -> {1}
      [] ~framed /\ ~BUGGY_STOP_IN_LINE ->
            IF ~Queued("susp") THEN {1}
            ELSE IF ~Queued("term") THEN {Oldest("susp")}
            ELSE IF queue[1] = "caught" THEN {1, Oldest("susp")} ELSE {1}

\* The oldest is a stop with a terminating note behind it: the Proc dies of that one.
Acts(i) == IF i = 1 /\ queue[1] = "susp" /\ Queued("term") THEN "term" ELSE queue[i]

Without(i) == SubSeq(queue, 1, i - 1) \o SubSeq(queue, i + 1, Len(queue))

NotesLeg ==
    /\ pc = "notes"
    /\ \/ /\ queue = <<>> \/ 0 \in Picks
          /\ LoopExit
          /\ UNCHANGED <<queue, passes, gflag, jflag, applied, framed, irq>>
       \/ /\ queue # <<>>
          /\ \E pick \in Picks \ {0} :
            LET k == Acts(pick) IN
            /\ IF k = "caught" THEN TRUE ELSE queue' = Without(pick)
            /\ CASE k = "plain" ->
                      /\ passes' = Spend
                      /\ IF Spend < DEPTH THEN pc' = "notes" /\ leg' = leg ELSE LoopExit
                      /\ UNCHANGED <<gflag, jflag, applied, framed, irq>>
                 [] k = "caught" ->
                      /\ framed' = TRUE
                      /\ \/ /\ queue' = Without(pick)
                            /\ LoopExit
                            /\ UNCHANGED <<passes, jflag, applied>>
                         \* A one-shot handler: its row is the default again, and where
                         \* that one stops, another note of the name is a stop now. It is
                         \* applied here (notes_disposition_reread), and parked for before
                         \* the handler's first instruction. A terminating note beside it
                         \* that the handler's mask lets in would keep it: the frame alone,
                         \* as above.
                         \/ \E j \in DOMAIN queue :
                               /\ j > pick /\ queue[j] = "caught"
                               /\ queue' = SubSeq(queue, 1, pick - 1)
                                           \o SubSeq(queue, pick + 1, j - 1)
                                           \o SubSeq(queue, j + 1, Len(queue))
                               /\ jflag' = TRUE /\ applied' = TRUE
                               /\ Repass
                      /\ UNCHANGED <<gflag, irq>>
                 [] k = "term" ->
                      /\ gflag' = TRUE /\ pc' = "dead" /\ leg' = leg
                      /\ UNCHANGED <<passes, jflag, applied, framed, irq>>
                 [] k = "susp" ->
                      /\ \/ jflag' = TRUE /\ applied' = TRUE  \* the default stop, applied
                         \/ UNCHANGED <<jflag, applied, irq>>       \* the orphan rule discards it
                      /\ Repass
                      /\ UNCHANGED <<gflag, framed, irq>>
    /\ UNCHANGED <<sflag, hold, birth, irq>>

Eret ==
    /\ pc = "eret"
    /\ pc' = "run" /\ birth' = FALSE /\ leg' = "first"
    /\ UNCHANGED <<queue, passes, gflag, sflag, jflag, hold, applied, framed, irq>>

(***************************************************************************)
(* The rest of the system: posters, the debugger, job control, death, the  *)
(* hold's release.                                                         *)
(***************************************************************************)
\* Not in the masked window after the notes leg's last decision (the seam).
PostWindow == pc \notin {"eret", "dead"} /\ ~(pc = "stop" /\ leg = "final")

Post(k) ==
    /\ PostWindow
    /\ Len(queue) < DEPTH
    /\ queue' = Append(queue, k)
    /\ UNCHANGED <<pc, leg, passes, gflag, sflag, jflag, hold, birth, applied, framed, irq>>

DebugStop ==
    /\ ~sflag /\ pc # "dead" /\ sflag' = TRUE
    /\ UNCHANGED <<pc, leg, queue, passes, gflag, jflag, hold, birth, applied, framed, irq>>

DebugResume ==
    /\ sflag /\ sflag' = FALSE
    /\ UNCHANGED <<pc, leg, queue, passes, gflag, jflag, hold, birth, applied, framed, irq>>

JobStop ==
    /\ ~jflag /\ pc # "dead" /\ jflag' = TRUE
    /\ UNCHANGED <<pc, leg, queue, passes, gflag, sflag, hold, birth, applied, framed, irq>>

JobCont ==
    /\ jflag /\ jflag' = FALSE /\ applied' = FALSE
    /\ UNCHANGED <<pc, leg, queue, passes, gflag, sflag, hold, birth, framed, irq>>

Kill ==
    /\ ~gflag /\ gflag' = TRUE
    /\ UNCHANGED <<pc, leg, queue, passes, sflag, jflag, hold, birth, applied, framed, irq>>

Release ==
    /\ hold /\ hold' = FALSE
    /\ UNCHANGED <<pc, leg, queue, passes, gflag, sflag, jflag, birth, applied, framed, irq>>

ThreadStep == Enter \/ IrqEnter \/ DieCheck \/ StopLeg \/ Park \/ NotesLeg \/ Eret

Next ==
    \/ ThreadStep
    \/ \E k \in Kinds : Post(k)
    \/ DebugStop \/ DebugResume \/ JobStop \/ JobCont \/ Kill \/ Release

Spec == Init /\ [][Next]_vars /\ WF_vars(ThreadStep)

(***************************************************************************)
(* Properties.                                                             *)
(***************************************************************************)
MeetsQueue == pc = "eret" => (queue = <<>> \/ framed \/ passes >= DEPTH)

NoEretUnderOwnStop == pc = "eret" => ~applied

StopsBeforeHandler ==
    (pc = "eret" /\ framed) =>
        (Queued("susp") => (Queued("term") \/ passes >= DEPTH))

TailEnds == (pc \in {"die", "stop", "notes", "eret"}) ~> (pc \in {"run", "parked", "dead"})

RunMeets == (pc = "run" /\ queue # <<>>) ~> (pc \in {"notes", "parked", "dead"})
=============================================================================
