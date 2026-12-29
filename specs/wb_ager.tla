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
(* and takes the mark down (JobStart). On a closer that ends the run,      *)
(* landed or lost: it takes no note, does not die and waits for no room.   *)
(*                                                                         *)
(* A program's own flush takes time (`air`), lands the run, or is given up *)
(* for a caught note with the run kept. The ager queues nothing beside     *)
(* one, and looks again. A job that meets one waits for it (JobWaits), and *)
(* owes the run that it met: gone with the flush, that run ends the job,   *)
(* though the file's writer has begun another by then. The ager passed     *)
(* that one over for the job's mark, so the job arms the ager for it, in a *)
(* step of its own (JobArms).                                              *)
(*                                                                         *)
(* What is abstracted: the time (an open's run becomes old by Grow, at any *)
(* moment); the wire; who flushes, the holder's next write, a sync or      *)
(* another open's look (FlushStart, at any moment); that a sleeper whose   *)
(* condition holds is awake (sleep's own check under its lock and wakeup,  *)
(* scheduler.tla). How often a run begins, a job is refused for want of    *)
(* memory and a flush is given up is bounded.                              *)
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
(*   BUGGY_REFUSED_MARKED -- a run whose job was refused keeps its mark.   *)
(*   BUGGY_YOUNG_IGNORED  -- a look that finds only young runs sleeps      *)
(*       without an end.                                                   *)
(*   BUGGY_AIR_FORGOTTEN  -- a look that finds a run in the air counts it  *)
(*       as landed.                                                        *)
(*   BUGGY_JOB_SILENT     -- a job that waited takes its mark down and     *)
(*       tells nobody of the run that stands.                              *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS Opens, MAX_BEGIN, MAX_FAIL, MAX_GIVE,
          BUGGY_CLEAR_LATE, BUGGY_ARM_EARLY,
          BUGGY_REFUSED_MARKED, BUGGY_YOUNG_IGNORED,
          BUGGY_AIR_FORGOTTEN, BUGGY_JOB_SILENT

VARIABLES
    held,    \* a run is held, under the open's lock
    old,     \* and its second is over
    air,     \* and a program's flush of it is on its way
    aging,   \* the mark: a job was queued for it
    wpc,     \* the writer: "idle", or between its two steps
    job,     \* the closer's: "none", "queued", or "waits" for a flush
    arming,  \* a job is over, and is about to arm the ager
    met,     \* the run that a waiting job met is still there
    armed,
    apc,     \* the ager: "clear", "look", "timed", "parked"
    todo,    \* the opens that this look has still to come to
    next,    \* this look found a time to wake at
    begun, failed, given

vars == <<held, old, air, aging, wpc, job, arming, met, armed, apc, todo, next, begun, failed, given>>

TypeOK ==
    /\ held \in [Opens -> BOOLEAN] /\ old \in [Opens -> BOOLEAN]
    /\ aging \in [Opens -> BOOLEAN]
    /\ wpc \in [Opens -> {"idle", "second"}]
    /\ air \in [Opens -> BOOLEAN] /\ met \in [Opens -> BOOLEAN]
    /\ job \in [Opens -> {"none", "queued", "waits"}] /\ arming \in [Opens -> BOOLEAN]
    /\ armed \in BOOLEAN /\ next \in BOOLEAN
    /\ apc \in {"clear", "look", "timed", "parked"}
    /\ todo \subseteq Opens
    /\ begun \in 0..MAX_BEGIN /\ failed \in 0..MAX_FAIL /\ given \in 0..MAX_GIVE
    /\ \A f \in Opens : air[f] => held[f]

Init ==
    /\ held = [f \in Opens |-> FALSE] /\ old = held /\ aging = held
    /\ air = held /\ met = held /\ arming = held
    /\ wpc = [f \in Opens |-> "idle"] /\ job = [f \in Opens |-> "none"]
    /\ armed = FALSE /\ apc = "parked" /\ todo = {} /\ next = FALSE
    /\ begun = 0 /\ failed = 0 /\ given = 0

MakeVisible(f) ==
    /\ held' = [held EXCEPT ![f] = TRUE]
    /\ old'  = [old EXCEPT ![f] = FALSE]

Gone(f) ==
    /\ held' = [held EXCEPT ![f] = FALSE]
    /\ old'  = [old EXCEPT ![f] = FALSE]

Begin(f) ==
    /\ wpc[f] = "idle" /\ ~held[f] /\ begun < MAX_BEGIN
    /\ begun' = begun + 1
    /\ wpc' = [wpc EXCEPT ![f] = "second"]
    /\ IF BUGGY_ARM_EARLY THEN armed' = TRUE /\ UNCHANGED <<held, old>>
                          ELSE MakeVisible(f) /\ UNCHANGED armed
    /\ UNCHANGED <<air, aging, job, arming, met, apc, todo, next, failed, given>>

Second(f) ==
    /\ wpc[f] = "second"
    /\ wpc' = [wpc EXCEPT ![f] = "idle"]
    /\ IF BUGGY_ARM_EARLY THEN MakeVisible(f) /\ UNCHANGED armed
                          ELSE armed' = TRUE /\ UNCHANGED <<held, old>>
    /\ UNCHANGED <<air, aging, job, arming, met, apc, todo, next, begun, failed, given>>

Grow(f) ==
    /\ held[f] /\ ~old[f]
    /\ old' = [old EXCEPT ![f] = TRUE]
    /\ UNCHANGED <<held, air, aging, wpc, job, arming, met, armed, apc, todo, next, begun, failed, given>>

FlushStart(f) ==
    /\ held[f] /\ ~air[f]
    /\ air' = [air EXCEPT ![f] = TRUE]
    /\ UNCHANGED <<held, old, aging, wpc, job, arming, met, armed, apc, todo, next, begun, failed, given>>

FlushLands(f) ==     \* or is refused, and the run is lost
    /\ air[f]
    /\ Gone(f)
    /\ air' = [air EXCEPT ![f] = FALSE]
    /\ met' = [met EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<aging, wpc, job, arming, armed, apc, todo, next, begun, failed, given>>

FlushGivenUp(f) ==
    /\ air[f] /\ given < MAX_GIVE
    /\ given' = given + 1
    /\ air' = [air EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<held, old, aging, wpc, job, arming, met, armed, apc, todo, next, begun, failed>>

Clear ==
    /\ apc = "clear"
    /\ apc' = "look" /\ todo' = Opens /\ next' = FALSE
    /\ armed' = IF BUGGY_CLEAR_LATE THEN armed ELSE FALSE
    /\ UNCHANGED <<held, old, air, aging, wpc, job, arming, met, begun, failed, given>>

LookPast(f) ==       \* nothing to do here: no run, or one with a job
    /\ ~held[f] \/ aging[f]
    /\ UNCHANGED <<aging, job, next, failed>>

LookAir(f) ==        \* on its way with somebody's flush: again a second later
    /\ held[f] /\ ~aging[f] /\ air[f]
    /\ next' = (next \/ ~BUGGY_AIR_FORGOTTEN)
    /\ UNCHANGED <<aging, job, failed>>

LookYoung(f) ==
    /\ held[f] /\ ~aging[f] /\ ~air[f] /\ ~old[f]
    /\ next' = (next \/ ~BUGGY_YOUNG_IGNORED)
    /\ UNCHANGED <<aging, job, failed>>

LookQueue(f) ==
    /\ held[f] /\ ~aging[f] /\ ~air[f] /\ old[f]
    /\ aging' = [aging EXCEPT ![f] = TRUE]
    /\ job'   = [job EXCEPT ![f] = "queued"]
    /\ UNCHANGED <<next, failed>>

LookRefused(f) ==    \* no memory for a job: again a second later
    /\ held[f] /\ ~aging[f] /\ ~air[f] /\ old[f] /\ failed < MAX_FAIL
    /\ failed' = failed + 1
    /\ aging' = [aging EXCEPT ![f] = BUGGY_REFUSED_MARKED]
    /\ next'  = TRUE
    /\ UNCHANGED job

Look(f) ==
    /\ apc = "look" /\ f \in todo
    /\ todo' = todo \ {f}
    /\ LookPast(f) \/ LookAir(f) \/ LookYoung(f) \/ LookQueue(f) \/ LookRefused(f)
    /\ UNCHANGED <<held, old, air, wpc, arming, met, armed, apc, begun, given>>

Looked ==
    /\ apc = "look" /\ todo = {}
    /\ apc' = IF next THEN "timed" ELSE "parked"
    /\ armed' = IF BUGGY_CLEAR_LATE THEN FALSE ELSE armed
    /\ UNCHANGED <<held, old, air, aging, wpc, job, arming, met, todo, next, begun, failed, given>>

Wake ==
    /\ apc = "timed" \/ (apc = "parked" /\ armed)
    /\ apc' = "clear"
    /\ UNCHANGED <<held, old, air, aging, wpc, job, arming, met, armed, todo, next, begun, failed, given>>

JobLands(f) ==       \* what stands, which is what it owes, or nothing
    /\ Gone(f)
    /\ aging' = [aging EXCEPT ![f] = FALSE]
    /\ met'   = [met EXCEPT ![f] = FALSE]
    /\ job'   = [job EXCEPT ![f] = "none"]
    /\ UNCHANGED <<air, wpc, arming, armed, apc, todo, next, begun, failed, given>>

JobWaits(f) ==
    /\ job[f] = "queued" /\ air[f]
    /\ job' = [job EXCEPT ![f] = "waits"]
    /\ met' = [met EXCEPT ![f] = TRUE]
    /\ UNCHANGED <<held, old, air, aging, wpc, arming, armed, apc, todo, next, begun, failed, given>>

JobStart(f) == job[f] = "queued" /\ ~air[f] /\ JobLands(f)

JobTakesOver(f) == job[f] = "waits" /\ met[f] /\ ~air[f] /\ JobLands(f)

JobOver(f) ==
    /\ job[f] = "waits" /\ ~met[f]
    /\ aging' = [aging EXCEPT ![f] = FALSE]
    /\ job'   = [job EXCEPT ![f] = "none"]
    /\ arming' = [arming EXCEPT ![f] = held[f] /\ ~BUGGY_JOB_SILENT]
    /\ UNCHANGED <<held, old, air, wpc, met, armed, apc, todo, next, begun, failed, given>>

JobArms(f) ==
    /\ arming[f]
    /\ armed'  = TRUE
    /\ arming' = [arming EXCEPT ![f] = FALSE]
    /\ UNCHANGED <<held, old, air, aging, wpc, job, met, apc, todo, next, begun, failed, given>>

Job(f) ==            \* one closer: a job begins when the one before it is through
    \/ ~arming[f] /\ (JobWaits(f) \/ JobStart(f) \/ JobTakesOver(f) \/ JobOver(f))
    \/ JobArms(f)

FlushEnds(f) == FlushLands(f) \/ FlushGivenUp(f)

Ager == Clear \/ Looked \/ Wake \/ \E f \in Opens : Look(f)

Next == Ager \/ \E f \in Opens :
            Begin(f) \/ Second(f) \/ Grow(f) \/ FlushStart(f) \/ FlushEnds(f) \/ Job(f)

Spec == Init /\ [][Next]_vars

\* The writer's second step, the time, the ager, the closer and a server that has a flush
\* go on; no holder has to flush.
Live == Spec /\ WF_vars(Ager)
             /\ \A f \in Opens : WF_vars(Second(f)) /\ WF_vars(Grow(f)) /\ WF_vars(Job(f)) /\ WF_vars(FlushEnds(f))

NoneForgotten ==
    (apc = "parked" /\ ~armed /\ \A f \in Opens : wpc[f] = "idle" /\ ~arming[f])
        => \A f \in Opens : held[f] => job[f] # "none"

Lands == \A f \in Opens : held[f] ~> ~held[f]
=============================================================================
