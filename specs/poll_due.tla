------------------------------ MODULE poll_due ------------------------------
(***************************************************************************)
(* Readiness that falls due (ARCH 23.3, dec-2026-12-25-pollable-waits).    *)
(*                                                                         *)
(* poll.tla covers an object that becomes ready because a producer does    *)
(* something, and the producer walks the hook list. Two objects also       *)
(* become ready because time passes: a PCI interrupt's ticket held back    *)
(* until `not_before`, and a seat whose phase ends at `deadline`. Nobody   *)
(* walks a list at that moment. So a `.poll` that finds a time instead of  *)
(* an event names it (poll_waiter_due), and the park ends at the earliest  *)
(* time named, or at the call's own deadline if that comes first.          *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*                                                                         *)
(*   NoMissedDue    a poller asleep while an object is ready has a wake    *)
(*                  coming: a flag, or a park that has ended (I-9).        *)
(*   DeadlineKept   a due time never carries the park past the call's own  *)
(*                  deadline.                                              *)
(*   NoSpuriousZero the end of a park is a wake, not a verdict: the call   *)
(*                  returns 0 only at its deadline, by the clock.          *)
(*   ParkIsAhead    each time that bounds a park was still ahead when this *)
(*                  pass looked. A time kept from an earlier pass would    *)
(*                  end every later park at once: a loop without a sleep.  *)
(*   TimedReturns, DueReturns  the same, as progress.                      *)
(*                                                                         *)
(* THE CONTRACT ON THE OBJECT                                              *)
(*                                                                         *)
(*   It names a time only while the time is ahead and it is not ready, and *)
(*   it walks its list when the time moves EARLIER. It owes no walk for a  *)
(*   later time (a renewed seat deadline, a PCI ticket put back for a      *)
(*   retry) or when the pending thing goes away (Drop): the park ends at   *)
(*   the old time, for nothing, and the next pass names the new one.       *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*                                                                         *)
(*   BUGGY_DUE_IGNORED     the park is bounded by the deadline alone       *)
(*                         (NoMissedDue; DueReturns).                      *)
(*   BUGGY_DUE_IS_TIMEOUT  a park that the clock ended is taken for the    *)
(*                         call's timeout: the next pass is the last       *)
(*                         (NoSpuriousZero).                               *)
(*   BUGGY_NO_WALK_EARLIER a time moves earlier and the list is not walked *)
(*                         (NoMissedDue).                                  *)
(*   BUGGY_DUE_REPLACES    a due time replaces the deadline instead of     *)
(*                         being compared with it (DeadlineKept).          *)
(*   BUGGY_LAST_DUE        the park ends at the last time named, not the   *)
(*                         first (NoMissedDue).                            *)
(*   BUGGY_DUE_KEPT        a due time outlives its pass (ParkIsAhead).     *)
(*                                                                         *)
(* poll_due_clock_wakes.cfg is red on purpose and is not a bug: it claims  *)
(* that no call returns ready from a park the clock ended, and must fail.  *)
(*                                                                         *)
(* ASSUMPTIONS                                                             *)
(*                                                                         *)
(*   One poller; two objects are enough for "the first of several". An     *)
(*   object is asked in one step, under its own lock: the clock is read,   *)
(*   the time named and the hook installed there. The clock may move       *)
(*   between any two steps, so between two samples and between the last    *)
(*   sample and the park. An event is a time that is already now. Lost     *)
(*   walks, death, stop, notes and remote fds are poll.tla's; its retry    *)
(*   timer is one more time that bounds the park. 0 is "no time", as in    *)
(*   the code. Time ends at END, so nothing here speaks of the wrap.       *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS
    Objs,                    \* the objects polled
    END,                     \* the last instant modeled
    DEADLINE,                \* the call's deadline; 0 = poll(-1)
    BUGGY_DUE_IGNORED,
    BUGGY_DUE_IS_TIMEOUT,
    BUGGY_NO_WALK_EARLIER,
    BUGGY_DUE_REPLACES,
    BUGGY_LAST_DUE,
    BUGGY_DUE_KEPT

ASSUME DEADLINE \in 0..END

VARIABLES
    now,      \* the clock
    at,       \* [Objs -> time]: when the object is ready; 0 = nothing pending
    pc,       \* "begin", "scan", "verdict", "asleep", "done"
    todo,     \* objects this pass has still to ask
    hooked,   \* [Objs -> BOOLEAN]
    flag,     \* [Objs -> BOOLEAN]: poll_waiter.ready
    due,      \* [Objs -> time]: what it names; poll_park.due_ns is their first
    asked,    \* [Objs -> time]: when this pass sampled the object
    found,    \* this pass has seen something ready
    last,     \* this pass returns whatever it finds
    park,     \* when the park ends; 0 = only by a wake
    woke,     \* what ended the last park: "none", "flag", "clock"
    result    \* "none", "ready", "zero"

vars   == <<now, at, pc, todo, hooked, flag, due, asked, found, last, park, woke, result>>
object == <<now, at>>

Times == 0..END
Level(o) == at[o] # 0 /\ now >= at[o]
Flagged  == \E o \in Objs : flag[o]
Expired  == DEADLINE # 0 /\ now >= DEADLINE
None     == [o \in Objs |-> FALSE]
NoTime   == [o \in Objs |-> 0]

Min(S) == CHOOSE x \in S : \A y \in S : x <= y
Max(S) == CHOOSE x \in S : \A y \in S : y <= x
Earlier(a, b) == IF a = 0 THEN b ELSE IF b = 0 THEN a ELSE Min({a, b})

TypeOk ==
    /\ now \in 1..END
    /\ at \in [Objs -> Times]
    /\ pc \in {"begin", "scan", "verdict", "asleep", "done"}
    /\ todo \subseteq Objs
    /\ hooked \in [Objs -> BOOLEAN]
    /\ flag \in [Objs -> BOOLEAN]
    /\ due \in [Objs -> Times]
    /\ asked \in [Objs -> Times]
    /\ found \in BOOLEAN
    /\ last \in BOOLEAN
    /\ park \in Times
    /\ woke \in {"none", "flag", "clock"}
    /\ result \in {"none", "ready", "zero"}

Init ==
    /\ now = 1
    /\ at \in [Objs -> Times]
    /\ pc = "begin"
    /\ todo = {}
    /\ hooked = None
    /\ flag = None
    /\ due = NoTime
    /\ asked = NoTime
    /\ found = FALSE
    /\ last = FALSE
    /\ park = 0
    /\ woke = "none"
    /\ result = "none"

(***************************************************************************)
(* The clock and the objects.                                              *)
(***************************************************************************)
poller == <<pc, todo, hooked, due, asked, found, last, park, woke, result>>

Tick ==
    /\ now < END
    /\ now' = now + 1
    /\ UNCHANGED <<at, flag, poller>>

Walk(o) == flag' = [flag EXCEPT ![o] = @ \/ hooked[o]]

\* Something arrives, ready at t: at once (t = now), or held back until t.
Deliver(o, t) ==
    /\ at[o] = 0
    /\ t >= now
    /\ at' = [at EXCEPT ![o] = t]
    /\ Walk(o)
    /\ UNCHANGED <<now, poller>>

\* The time of a pending thing changes. A later one may be walked or not.
Move(o, t) ==
    /\ at[o] # 0
    /\ t >= now
    /\ t # at[o]
    /\ at' = [at EXCEPT ![o] = t]
    /\ \/ Walk(o)
       \/ (t > at[o] \/ BUGGY_NO_WALK_EARLIER) /\ UNCHANGED flag
    /\ UNCHANGED <<now, poller>>

\* It goes away: taken by another reader, or called off. No walk is owed.
Drop(o) ==
    /\ at[o] # 0
    /\ at' = [at EXCEPT ![o] = 0]
    /\ UNCHANGED <<now, flag, poller>>

(***************************************************************************)
(* The poll call (poll_run and its poll_pass).                             *)
(***************************************************************************)

\* poll_sweep and slots_init, then `expired`: every hook comes off clear, with its
\* due time. `last` is already set only by the buggy wake below.
Begin ==
    /\ pc = "begin"
    /\ pc' = "scan"
    /\ todo' = Objs
    /\ hooked' = None
    /\ flag' = None
    /\ due' = IF BUGGY_DUE_KEPT THEN due ELSE NoTime
    /\ asked' = NoTime
    /\ found' = FALSE
    /\ last' = (last \/ Expired)
    /\ UNCHANGED <<object, park, woke, result>>

\* `dev->poll` with the hook, in one step under the object's lock. A last pass
\* passes no hook, so nothing is listed and no time is named.
Ask(o) ==
    /\ pc = "scan"
    /\ o \in todo
    /\ todo' = todo \ {o}
    /\ pc' = IF todo = {o} THEN "verdict" ELSE "scan"
    /\ hooked' = [hooked EXCEPT ![o] = ~last]
    /\ asked' = [asked EXCEPT ![o] = now]
    /\ found' = (found \/ Level(o))
    /\ due' = IF ~last /\ at[o] # 0 /\ ~Level(o)
              THEN [due EXCEPT ![o] = Earlier(@, at[o])]
              ELSE due
    /\ UNCHANGED <<object, flag, last, park, woke, result>>

Return(r) ==
    /\ pc' = "done"
    /\ result' = r
    /\ hooked' = None
    /\ UNCHANGED <<object, todo, flag, due, asked, found, last, park, woke>>

Named == {due[o] : o \in Objs} \ {0}

\* The time the call's hooks share (struct poll_park), then the comparison with its deadline.
ParkEnd ==
    LET first == IF Named = {} THEN 0
                 ELSE IF BUGGY_LAST_DUE THEN Max(Named) ELSE Min(Named)
    IN  IF BUGGY_DUE_IGNORED THEN DEADLINE
        ELSE IF BUGGY_DUE_REPLACES /\ first # 0 THEN first
        ELSE Earlier(first, DEADLINE)

VerdictReady == pc = "verdict" /\ found /\ Return("ready")
VerdictZero  == pc = "verdict" /\ ~found /\ (last \/ Expired) /\ Return("zero")

Park ==
    /\ pc = "verdict"
    /\ ~found
    /\ ~(last \/ Expired)
    /\ pc' = "asleep"
    /\ park' = ParkEnd
    /\ UNCHANGED <<object, todo, hooked, flag, due, asked, found, last, woke, result>>

\* tsleep looks at the flags before the clock.
WakeFlag ==
    /\ pc = "asleep"
    /\ Flagged
    /\ pc' = "begin"
    /\ woke' = "flag"
    /\ UNCHANGED <<object, todo, hooked, flag, due, asked, found, last, park, result>>

WakeClock ==
    /\ pc = "asleep"
    /\ ~Flagged
    /\ park # 0
    /\ now >= park
    /\ pc' = "begin"
    /\ woke' = "clock"
    /\ last' = BUGGY_DUE_IS_TIMEOUT
    /\ UNCHANGED <<object, todo, hooked, flag, due, asked, found, park, result>>

Poller ==
    \/ Begin
    \/ \E o \in Objs : Ask(o)
    \/ VerdictReady
    \/ VerdictZero
    \/ Park
    \/ WakeFlag
    \/ WakeClock

Next ==
    \/ Tick
    \/ \E o \in Objs, t \in Times : Deliver(o, t) \/ Move(o, t)
    \/ \E o \in Objs : Drop(o)
    \/ Poller

Spec      == Init /\ [][Next]_vars
Spec_Live == Spec /\ WF_vars(Poller) /\ WF_vars(Tick)

(***************************************************************************)
(* Properties.                                                             *)
(***************************************************************************)
WakeComing == Flagged \/ (park # 0 /\ now >= park)

NoMissedDue    == pc = "asleep" /\ (\E o \in Objs : Level(o)) => WakeComing
DeadlineKept   == pc = "asleep" /\ Expired => WakeComing
NoSpuriousZero == result = "zero" => Expired
ParkIsAhead    == pc = "asleep" => \A o \in Objs : due[o] # 0 => due[o] > asked[o]

\* Red on purpose (poll_due_clock_wakes.cfg).
ClockNeverHelps == ~(result = "ready" /\ woke = "clock")

TimedReturns == <>(pc = "done")
DueReturns   == \A o \in Objs : <>[]Level(o) => <>(pc = "done")
=============================================================================
