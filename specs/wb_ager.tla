------------------------------ MODULE wb_ager ------------------------------
(***************************************************************************)
(* The ager of the 9P client's write-behind (docs/LARDER-DESIGN.md 12.7;   *)
(* kernel/dev9p.c): what a program appended to a file is held in the       *)
(* kernel, and one thread has it flushed a second after its first byte.    *)
(* That thread sleeps without an end while nothing is held, so whoever     *)
(* begins a run must wake it, and a run that it never hears of is one that  *)
(* a cut of the power loses however old it is (I-9).                       *)
(*                                                                         *)
(* The handshake is one flag, `armed`. A writer makes its run visible      *)
(* under the open's lock and then sets the flag (Begin, Arm: two steps).   *)
(* The ager clears the flag, looks at each open under its lock (Clear,     *)
(* Look: one step for each open), and sleeps to the time that it found, or *)
(* until the flag is set. A run that is old goes to a job of the session's *)
(* closer, marked `aging` so that no second job is queued. The job flushes *)
(* and takes the mark down; a run that it leaves standing arms the ager    *)
(* again (Job, JobArm: two steps, the lock is dropped between them).       *)
(*                                                                         *)
(* What is abstracted: the time (an open's run becomes old by Grow, at any *)
(* moment); the wire; the holder's own flushes, by its next write, a sync, *)
(* or another open's look (HolderFlush, at any moment); that a sleeper     *)
(* whose condition holds is awake (sleep's own check under its lock and    *)
(* wakeup, scheduler.tla). How often a run begins, a job is refused for    *)
(* want of memory and a run is left standing is bounded.                   *)
(*                                                                         *)
(* Properties:                                                             *)
(*   NoneForgotten -- while the ager sleeps without an end and nobody is   *)
(*       about to arm it, each run that is held has a job on its way.      *)
(*   Lands -- a run that is held is flushed at some time, though nobody    *)
(*       but the ager flushes.                                             *)
(*                                                                         *)
(* Knobs, each a defect the design must not have:                          *)
(*   BUGGY_CLEAR_LATE     -- the flag is cleared behind the look.          *)
(*   BUGGY_ARM_EARLY      -- the writer arms before its run is visible.    *)
(*   BUGGY_JOB_SILENT     -- a job leaves a run standing and arms nobody.  *)
(*   BUGGY_REFUSED_MARKED -- a run whose job was refused keeps its mark.   *)
(*   BUGGY_YOUNG_IGNORED  -- a look that finds only young runs sleeps      *)
(*       without an end.                                                   *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Opens, MAX_BEGIN, MAX_FAIL,
          BUGGY_CLEAR_LATE, BUGGY_ARM_EARLY, BUGGY_JOB_SILENT,
          BUGGY_REFUSED_MARKED, BUGGY_YOUNG_IGNORED

VARIABLES
    held,    \* a run is held, under the open's lock
    old,     \* and its second is over
    aging,   \* the mark: a job was queued for it
    wpc,     \* the writer: "idle", or between its two steps
    job,     \* a job is queued
    jarm,    \* a job is between its two steps
    armed,
    apc,     \* the ager: "clear", "look", "timed", "parked"
    todo,    \* the opens that this look has still to come to
    next,    \* this look found a time to wake at
    begun, failed

vars == <<held, old, aging, wpc, job, jarm, armed, apc, todo, next, begun, failed>>

TypeOK ==
    /\ held \in [Opens -> BOOLEAN] /\ old \in [Opens -> BOOLEAN]
    /\ aging \in [Opens -> BOOLEAN]
    /\ wpc \in [Opens -> {"idle", "second"}]
    /\ job \in [Opens -> BOOLEAN] /\ jarm \in [Opens -> BOOLEAN]
    /\ armed \in BOOLEAN /\ next \in BOOLEAN
    /\ apc \in {"clear", "look", "timed", "parked"}
    /\ todo \subseteq Opens
    /\ begun \in 0..MAX_BEGIN /\ failed \in 0..MAX_FAIL

Init ==
    /\ held = [f \in Opens |-> FALSE] /\ old = held /\ aging = held
    /\ wpc = [f \in Opens |-> "idle"] /\ job = held /\ jarm = held
    /\ armed = FALSE /\ apc = "parked" /\ todo = {} /\ next = FALSE
    /\ begun = 0 /\ failed = 0

MakeVisible(f) ==
    /\ held' = [held EXCEPT ![f] = TRUE]
    /\ old'  = [old EXCEPT ![f] = FALSE]

Begin(f) ==
    /\ wpc[f] = "idle" /\ ~held[f] /\ begun < MAX_BEGIN
    /\ begun' = begun + 1
    /\ wpc' = [wpc EXCEPT ![f] = "second"]
    /\ IF BUGGY_ARM_EARLY THEN armed' = TRUE /\ UNCHANGED <<held, old>>
                          ELSE MakeVisible(f) /\ UNCHANGED armed
    /\ UNCHANGED <<aging, job, jarm, apc, todo, next, failed>>

Second(f) ==
    /\ wpc[f] = "second"
    /\ wpc' = [wpc EXCEPT ![f] = "idle"]
    /\ IF BUGGY_ARM_EARLY THEN MakeVisible(f) /\ UNCHANGED armed
                          ELSE armed' = TRUE /\ UNCHANGED <<held, old>>
    /\ UNCHANGED <<aging, job, jarm, apc, todo, next, begun, failed>>

Grow(f) ==
    /\ held[f] /\ ~old[f]
    /\ old' = [old EXCEPT ![f] = TRUE]
    /\ UNCHANGED <<held, aging, wpc, job, jarm, armed, apc, todo, next, begun, failed>>

HolderFlush(f) ==
    /\ held[f]
    /\ held' = [held EXCEPT ![f] = FALSE]
    /\ old'  = [old EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<aging, wpc, job, jarm, armed, apc, todo, next, begun, failed>>

Clear ==
    /\ apc = "clear"
    /\ apc' = "look" /\ todo' = Opens /\ next' = FALSE
    /\ armed' = IF BUGGY_CLEAR_LATE THEN armed ELSE FALSE
    /\ UNCHANGED <<held, old, aging, wpc, job, jarm, begun, failed>>

LookPast(f) ==       \* nothing to do here: no run, or one with a job
    /\ ~held[f] \/ aging[f]
    /\ UNCHANGED <<aging, job, next, failed>>

LookYoung(f) ==
    /\ held[f] /\ ~aging[f] /\ ~old[f]
    /\ next' = (next \/ ~BUGGY_YOUNG_IGNORED)
    /\ UNCHANGED <<aging, job, failed>>

LookQueue(f) ==
    /\ held[f] /\ ~aging[f] /\ old[f]
    /\ aging' = [aging EXCEPT ![f] = TRUE]
    /\ job'   = [job EXCEPT ![f] = TRUE]
    /\ UNCHANGED <<next, failed>>

LookRefused(f) ==    \* no memory for a job: again a second later
    /\ held[f] /\ ~aging[f] /\ old[f] /\ failed < MAX_FAIL
    /\ failed' = failed + 1
    /\ aging' = [aging EXCEPT ![f] = BUGGY_REFUSED_MARKED]
    /\ next'  = TRUE
    /\ UNCHANGED job

Look(f) ==
    /\ apc = "look" /\ f \in todo
    /\ todo' = todo \ {f}
    /\ LookPast(f) \/ LookYoung(f) \/ LookQueue(f) \/ LookRefused(f)
    /\ UNCHANGED <<held, old, wpc, jarm, armed, apc, begun>>

Looked ==
    /\ apc = "look" /\ todo = {}
    /\ apc' = IF next THEN "timed" ELSE "parked"
    /\ armed' = IF BUGGY_CLEAR_LATE THEN FALSE ELSE armed
    /\ UNCHANGED <<held, old, aging, wpc, job, jarm, todo, next, begun, failed>>

Wake ==
    /\ apc = "timed" \/ (apc = "parked" /\ armed)
    /\ apc' = "clear"
    /\ UNCHANGED <<held, old, aging, wpc, job, jarm, armed, todo, next, begun, failed>>

JobLands(f) ==
    /\ job[f]
    /\ held'  = [held EXCEPT ![f] = FALSE]
    /\ old'   = [old EXCEPT ![f] = FALSE]
    /\ aging' = [aging EXCEPT ![f] = FALSE]
    /\ job'   = [job EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<wpc, jarm, armed, apc, todo, next, begun, failed>>

JobStands(f) ==      \* its second begins anew
    /\ job[f] /\ held[f] /\ ~jarm[f] /\ failed < MAX_FAIL
    /\ failed' = failed + 1
    /\ old'   = [old EXCEPT ![f] = FALSE]
    /\ aging' = [aging EXCEPT ![f] = FALSE]
    /\ job'   = [job EXCEPT ![f] = FALSE]
    /\ jarm'  = [jarm EXCEPT ![f] = ~BUGGY_JOB_SILENT]
    /\ UNCHANGED <<held, wpc, armed, apc, todo, next, begun>>

JobArm(f) ==
    /\ jarm[f]
    /\ armed' = TRUE
    /\ jarm' = [jarm EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<held, old, aging, wpc, job, apc, todo, next, begun, failed>>

Ager == Clear \/ Looked \/ Wake \/ \E f \in Opens : Look(f)
Job(f) == JobLands(f) \/ JobStands(f) \/ JobArm(f)

Next == Ager \/ \E f \in Opens :
            Begin(f) \/ Second(f) \/ Grow(f) \/ HolderFlush(f) \/ Job(f)

Spec == Init /\ [][Next]_vars

\* The writer's second step, the time, the ager and the closer go on; no holder has to flush.
Live == Spec /\ WF_vars(Ager)
             /\ \A f \in Opens : WF_vars(Second(f)) /\ WF_vars(Grow(f)) /\ WF_vars(Job(f))

NoneForgotten ==
    (apc = "parked" /\ ~armed /\ \A f \in Opens : wpc[f] = "idle" /\ ~jarm[f])
        => \A f \in Opens : held[f] => job[f]

Lands == \A f \in Opens : held[f] ~> ~held[f]
=============================================================================
