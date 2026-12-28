------------------------------ MODULE pressure ------------------------------
(***************************************************************************)
(* Who is told that a level of memory pressure has changed                 *)
(* (SHARED-MEMORY-ACCOUNTING 18; kernel/pressure.c, kernel/account.c).     *)
(*                                                                         *)
(* One limit, with a count that charges and refunds move without a lock.   *)
(* Its level is judged under a lock, by whoever looks: a poller, and some  *)
(* other program that only asks. A judgement leaves two thresholds, and a  *)
(* charge or refund that crosses one takes it down and tells. A refused    *)
(* request is counted without the lock too, and tells. The teller wakes    *)
(* whoever polls, and each looks again. One that finds news too soon after *)
(* its last read says nothing yet, and its poll ends by the clock.         *)
(*                                                                         *)
(* The pool has a second count, of the charged pages that a cache gives    *)
(* back when asked (mm/phys.c). They are not taken: the level goes by the  *)
(* difference. No step moves both. Whoever moves one reads the other after *)
(* it. A page of a cache is counted as spare and then charged, and leaves  *)
(* the same way round; its first step tells nobody, and the look comes     *)
(* after the second. SPARES = 0 is a limit of an account, with one count.  *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*                                                                         *)
(*   NothingMissed  when nothing runs any more and the poller sleeps, the  *)
(*                  level it last read is the level that the count gives,  *)
(*                  and it has read of every change and every refusal.     *)
(*   Rested         the teller does not sleep on something it was told.    *)
(*                                                                         *)
(* THE BUGS                                                                *)
(*                                                                         *)
(*   BUGGY_ONE_LOOK      a judgement does not read the count again after   *)
(*                       it has put the thresholds up: a charge that read  *)
(*                       the old ones in between is counted by nobody.     *)
(*   BUGGY_CLEARS_LATE   the teller takes down what it was told after the  *)
(*                       walk: what was told during the walk is lost.      *)
(*   BUGGY_LOOKS_FIRST   the poller looks before it is on the list.        *)
(*   BUGGY_QUIET_JUDGE   a judgement that finds the level changed tells    *)
(*                       nobody: the one who only asked has used up the    *)
(*                       change that the sleeping poller waits for.        *)
(*   BUGGY_BLIND_CLEAR   a crossing takes the threshold down without       *)
(*                       looking whether it is still the one it crossed,   *)
(*                       and tells only if it was.                         *)
(*   BUGGY_TELLS_FIRST   a refusal is told before it is counted: whoever   *)
(*                       is woken for it can look too early.               *)
(*   BUGGY_NO_DUE        a poll that finds news too soon says nothing and  *)
(*                       does not name the time at which it would.         *)
(*   BUGGY_SPARE_QUIET   pages become spare, or are taken again, and       *)
(*                       nobody looks at a threshold.                      *)
(*   BUGGY_READS_FIRST   whoever moves one count has read the other before *)
(*                       it: two who meet each miss what the other did.    *)
(*   BUGGY_QUIET_LAST    a cache's page is refunded and then counted off:  *)
(*                       the step after the look tells nobody.             *)
(*                                                                         *)
(* ASSUMPTIONS                                                             *)
(*                                                                         *)
(*   The configurations are small ones that differ. `pressure` has two who *)
(*   charge, `pressure_beside` two with a refusal and the other program,   *)
(*   both of them below CRITICAL; `pressure_levels` has one who charges    *)
(*   and all three levels, and so have the bugs. `pressure_spare` has the  *)
(*   second count, two who move them, and a cache's pages; so have its     *)
(*   three bugs.                                                           *)
(*                                                                         *)
(*   Every access is sequentially consistent, which the code asks for by   *)
(*   name on each of them. One account reads one level, so the generation  *)
(*   of its last look and the sum of what that look read are one number.   *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    TOP,                \* the most that is ever counted
    WARN, CALM,         \* WARNING at WARN and above; NORMAL again below CALM
    FULL, EASE,         \* CRITICAL at FULL and above; WARNING again below EASE
    CHARGERS,           \* who charges, refunds and is refused
    MOVES,              \* how often, together
    REFUSALS,           \* how many of those are refusals, at most
    ASKS,               \* how often the other program asks
    BUGGY_ONE_LOOK,
    BUGGY_CLEARS_LATE,
    BUGGY_LOOKS_FIRST,
    BUGGY_QUIET_JUDGE,
    BUGGY_BLIND_CLEAR,
    BUGGY_TELLS_FIRST,
    BUGGY_NO_DUE,
    SPARES,             \* the most that is ever spare; 0 is one count
    BUGGY_SPARE_QUIET,
    BUGGY_READS_FIRST,
    BUGGY_QUIET_LAST

VARIABLES
    used,       \* what is counted
    spare,      \* of that, what a cache gives back
    rise, fall, \* the thresholds; 0 is down
    level,      \* as last judged: 0, 1 or 2
    gen,        \* how often it has changed, and how often a request was refused
    refusals,   \* of those, the refused ones
    lock,       \* who judges, or "none"
    told, called,   \* g_due's two bits
    teller,     \* "check", "asleep", "clear", "walk", "late"
    c,          \* each charger: [pc, at, up, was, both, rest]
    moves,
    j,          \* each judge: [pc, u]
    listed, ready, seen,    \* the poller's hook, its flag, and the generation it read
    timed,      \* its sleep ends by the clock
    asks

vars == <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, j, listed, ready, seen, timed, asks>>

Judges == {"poller", "asker"}
Rule(u, was) == IF u >= FULL \/ (was = 2 /\ u >= EASE) THEN 2
                ELSE IF u >= WARN \/ (was # 0 /\ u >= CALM) THEN 1 ELSE 0
Less(u, off) == IF u > off THEN u - off ELSE 0
RisesAt(l) == IF l = 0 THEN WARN ELSE IF l = 1 THEN FULL ELSE 0
FallsBelow(l) == IF l = 0 THEN 0 ELSE IF l = 1 THEN CALM ELSE EASE

Init ==
    /\ used = 0 /\ spare = 0 /\ rise = 0 /\ fall = 0 /\ level = 0 /\ gen = 1 /\ refusals = 0 /\ lock = "none"
    /\ told = FALSE /\ called = FALSE /\ teller = "check"
    /\ c = [i \in CHARGERS |-> [pc |-> "idle", at |-> 0, up |-> TRUE, was |-> 0, both |-> FALSE, rest |-> FALSE]]
    /\ moves = 0
    /\ j = [k \in Judges |-> [pc |-> IF k = "poller" THEN "register" ELSE "idle", u |-> 0]]
    /\ listed = FALSE /\ ready = FALSE /\ seen = 0 /\ timed = FALSE /\ asks = 0

(***************************************************************************)
(* pressure_deliver: the one who finds it told and not called calls.       *)
(***************************************************************************)
Deliver ==
    /\ called' = (called \/ told)
    /\ teller' = IF told /\ ~called /\ teller = "asleep" THEN "check" ELSE teller

\* A cache's pages on their way in, counted as spare and not yet charged, and on their way out,
\* still charged. The first are nobody's to give back, and the others nobody's to refund.
Lent  == Cardinality({i \in CHARGERS : c[i].pc = "take"})
Given == Cardinality({i \in CHARGERS : c[i].pc = "give"})
\* Under BUGGY_QUIET_LAST: refunded, and not counted off yet.
Owed  == Cardinality({i \in CHARGERS : c[i].rest})
Kept  == Less(spare, Lent + Owed) + Given

(***************************************************************************)
(* A charge or a refund, of any size.                                      *)
(***************************************************************************)
Move(i) ==
    /\ c[i].pc = "idle" /\ moves < MOVES
    /\ moves' = moves + 1
    /\ \/ /\ BUGGY_READS_FIRST
          /\ c' = [c EXCEPT ![i].pc = "late", ![i].at = spare]
          /\ UNCHANGED used
       \/ /\ ~BUGGY_READS_FIRST
          /\ \E to \in (Kept..TOP) \ {used} :
              /\ used' = to
              /\ c' = [c EXCEPT ![i] = [pc |-> IF SPARES = 0 THEN "look" ELSE "less", at |-> to,
                                       up |-> to > used, was |-> 0, both |-> FALSE, rest |-> FALSE]]
    /\ UNCHANGED <<spare, rise, fall, level, gen, refusals, lock, told, called, teller, j, listed, ready, seen, timed, asks>>

\* The other count, after its own step.
Lessen(i) ==
    /\ c[i].pc = "less"
    /\ c' = [c EXCEPT ![i].pc = "look", ![i].at = Less(c[i].at, spare)]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, moves, j, listed, ready, seen, timed, asks>>

(***************************************************************************)
(* capacity_spare_moved: an image gets its first user or loses its last.   *)
(* It reads both counts and looks at both thresholds.                      *)
(***************************************************************************)
Shifts == {n \in (Lent + Owed)..SPARES : n - Lent - Owed + Given <= used /\ n # spare}
Shift(i) ==
    /\ SPARES # 0 /\ c[i].pc = "idle" /\ moves < MOVES
    /\ moves' = moves + 1
    /\ \/ /\ BUGGY_READS_FIRST
          /\ c' = [c EXCEPT ![i].pc = "late", ![i].at = used, ![i].both = TRUE]
          /\ UNCHANGED spare
       \/ /\ ~BUGGY_READS_FIRST
          /\ \E to \in Shifts :
              /\ spare' = to
              /\ c' = [c EXCEPT ![i] = [pc |-> IF BUGGY_SPARE_QUIET THEN "deliver" ELSE "both",
                                       at |-> 0, up |-> TRUE, was |-> 0, both |-> TRUE, rest |-> FALSE]]
    /\ UNCHANGED <<used, rise, fall, level, gen, refusals, lock, told, called, teller, j, listed, ready, seen, timed, asks>>

\* BUGGY_READS_FIRST: the count is moved after the other one was read, and nothing is read again.
Late(i) ==
    /\ c[i].pc = "late"
    /\ \/ /\ ~c[i].both
          /\ \E to \in (Kept..TOP) \ {used} :
              /\ used' = to /\ UNCHANGED spare
              /\ c' = [c EXCEPT ![i].pc = "look", ![i].at = Less(to, c[i].at), ![i].up = to > used]
       \/ /\ c[i].both
          /\ \E to \in Shifts :
              /\ spare' = to /\ UNCHANGED used
              /\ c' = [c EXCEPT ![i].pc = "look", ![i].at = Less(c[i].at, to), ![i].up = TRUE]
    /\ UNCHANGED <<rise, fall, level, gen, refusals, lock, told, called, teller, moves, j, listed, ready, seen, timed, asks>>

Both(i) ==
    /\ c[i].pc = "both"
    /\ c' = [c EXCEPT ![i].pc = "less", ![i].at = used]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, moves, j, listed, ready, seen, timed, asks>>

(***************************************************************************)
(* alloc_user_cache_page and a cached page's free: the first step.         *)
(***************************************************************************)
Cache(i) ==
    /\ c[i].pc = "idle" /\ moves < MOVES
    /\ moves' = moves + 1
    /\ \/ /\ spare < SPARES /\ spare' = spare + 1 /\ UNCHANGED used
          /\ c' = [c EXCEPT ![i].pc = "take"]
       \/ /\ spare > Lent /\ used > Given
          /\ IF BUGGY_QUIET_LAST
             THEN used' = used - 1 /\ UNCHANGED spare
                  /\ c' = [c EXCEPT ![i] = [pc |-> "less", at |-> used - 1, up |-> FALSE, was |-> 0, both |-> FALSE, rest |-> TRUE]]
             ELSE spare' = spare - 1 /\ UNCHANGED used /\ c' = [c EXCEPT ![i].pc = "give"]
    /\ UNCHANGED <<rise, fall, level, gen, refusals, lock, told, called, teller, j, listed, ready, seen, timed, asks>>

\* The second. An allocation that is refused counts its page off again, and looks.
Cached(i) ==
    /\ \/ /\ c[i].pc = "take" /\ used < TOP
          /\ used' = used + 1 /\ UNCHANGED spare
          /\ c' = [c EXCEPT ![i].pc = "less", ![i].at = used + 1]
       \/ /\ c[i].pc = "take"
          /\ spare' = spare - 1 /\ UNCHANGED used
          /\ c' = [c EXCEPT ![i].pc = "both", ![i].both = TRUE]
       \/ /\ c[i].pc = "give"
          /\ used' = used - 1 /\ UNCHANGED spare
          /\ c' = [c EXCEPT ![i].pc = "less", ![i].at = used - 1, ![i].up = FALSE]
    /\ UNCHANGED <<rise, fall, level, gen, refusals, lock, told, called, teller, moves, j, listed, ready, seen, timed, asks>>

\* What follows a look at one threshold: the other one, for who looks at both.
Then(r) == IF r.both THEN [r EXCEPT !.pc = "look", !.up = FALSE, !.both = FALSE]
           ELSE [r EXCEPT !.pc = "deliver"]

Look(i) ==
    /\ c[i].pc = "look"
    /\ LET t == IF c[i].up THEN rise ELSE fall
           over == IF c[i].up THEN t # 0 /\ c[i].at >= t ELSE c[i].at < t
       IN c' = [c EXCEPT ![i] = IF over THEN [c[i] EXCEPT !.pc = "cross", !.was = t]
                                ELSE [Then(c[i]) EXCEPT !.was = t]]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, moves, j, listed, ready, seen, timed, asks>>

Cross(i) ==
    /\ c[i].pc = "cross"
    /\ LET same == (IF c[i].up THEN rise ELSE fall) = c[i].was IN
        /\ rise' = IF c[i].up /\ (same \/ BUGGY_BLIND_CLEAR) THEN 0 ELSE rise
        /\ fall' = IF ~c[i].up /\ (same \/ BUGGY_BLIND_CLEAR) THEN 0 ELSE fall
        /\ told' = (told \/ same)
    /\ c' = [c EXCEPT ![i] = Then(c[i])]
    /\ UNCHANGED <<used, spare, level, gen, refusals, lock, called, teller, moves, j, listed, ready, seen, timed, asks>>

(***************************************************************************)
(* A refused request: counted, then told. The count is `gen` here, as the  *)
(* look adds the two up.                                                   *)
(***************************************************************************)
Refuse(i) ==
    /\ c[i].pc = "idle" /\ moves < MOVES /\ refusals < REFUSALS
    /\ moves' = moves + 1 /\ refusals' = refusals + 1
    /\ gen' = IF BUGGY_TELLS_FIRST THEN gen ELSE gen + 1
    /\ told' = (told \/ BUGGY_TELLS_FIRST)
    /\ c' = [c EXCEPT ![i].pc = "refused"]
    /\ UNCHANGED <<used, spare, rise, fall, level, lock, called, teller, j, listed, ready, seen, timed, asks>>

Refused(i) ==
    /\ c[i].pc = "refused"
    /\ gen' = IF BUGGY_TELLS_FIRST THEN gen + 1 ELSE gen
    /\ told' = (told \/ ~BUGGY_TELLS_FIRST)
    /\ c' = [c EXCEPT ![i].pc = "deliver"]
    /\ UNCHANGED <<used, spare, rise, fall, level, refusals, lock, called, teller, moves, j, listed, ready, seen, timed, asks>>

Done(i) ==
    /\ c[i].pc = "deliver"
    /\ Deliver
    /\ spare' = IF c[i].rest THEN spare - 1 ELSE spare
    /\ c' = [c EXCEPT ![i] = [pc |-> "idle", at |-> 0, up |-> TRUE, was |-> 0, both |-> FALSE, rest |-> FALSE]]
    /\ UNCHANGED <<used, rise, fall, level, gen, refusals, lock, told, moves, j, listed, ready, seen, timed, asks>>

(***************************************************************************)
(* A look: the poller's, with its hook on the list, and the asker's.       *)
(***************************************************************************)
Go(k, pc) == j' = [j EXCEPT ![k].pc = pc]

Register ==
    /\ j["poller"].pc = "register"
    /\ IF BUGGY_LOOKS_FIRST THEN UNCHANGED listed ELSE listed' = TRUE
    /\ ready' = FALSE
    /\ Go("poller", "take")
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, seen, timed, asks>>

Asks ==
    /\ j["asker"].pc = "idle" /\ asks < ASKS
    /\ asks' = asks + 1
    /\ Go("asker", "take")
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, listed, ready, seen, timed>>

Take(k) ==
    /\ j[k].pc = "take" /\ lock = "none"
    /\ lock' = k
    /\ j' = [j EXCEPT ![k] = [pc |-> IF SPARES = 0 THEN "judge" ELSE "less", u |-> used]]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, told, called, teller, c, moves, listed, ready, seen, timed, asks>>

\* The judge reads the two counts one after the other as well.
JudgeLess(k) ==
    /\ j[k].pc = "less"
    /\ j' = [j EXCEPT ![k] = [pc |-> "judge", u |-> Less(j[k].u, spare)]]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, listed, ready, seen, timed, asks>>

Judge(k) ==
    /\ j[k].pc = "judge"
    /\ LET now == Rule(j[k].u, level) IN
        /\ level' = now
        /\ gen' = IF now # level THEN gen + 1 ELSE gen
        /\ told' = (told \/ (now # level /\ ~BUGGY_QUIET_JUDGE))
        /\ rise' = RisesAt(now)
    /\ Go(k, "fall")
    /\ UNCHANGED <<used, spare, fall, refusals, lock, called, teller, c, moves, listed, ready, seen, timed, asks>>

Fall(k) ==
    /\ j[k].pc = "fall"
    /\ fall' = FallsBelow(level)
    /\ Go(k, IF BUGGY_ONE_LOOK THEN "drop" ELSE "again")
    /\ UNCHANGED <<used, spare, rise, level, gen, refusals, lock, told, called, teller, c, moves, listed, ready, seen, timed, asks>>

\* The second look, as a charge would make it. Taking a threshold down races only with
\* charges, whose crossing tells as well, so it is one step here.
Reread(k) ==
    /\ SPARES # 0 /\ j[k].pc = "again"
    /\ j' = [j EXCEPT ![k] = [pc |-> "second", u |-> used]]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, listed, ready, seen, timed, asks>>
Again(k) ==
    /\ j[k].pc = IF SPARES = 0 THEN "again" ELSE "second"
    /\ LET u == IF SPARES = 0 THEN used ELSE Less(j[k].u, spare)
           r == rise # 0 /\ u >= rise
           f == u < fall
       IN /\ rise' = IF r THEN 0 ELSE rise
          /\ fall' = IF f THEN 0 ELSE fall
          /\ told' = (told \/ r \/ f)
    /\ Go(k, "drop")
    /\ UNCHANGED <<used, spare, level, gen, refusals, lock, called, teller, c, moves, listed, ready, seen, timed, asks>>

\* The generation is read under the lock.
Drop(k) ==
    /\ j[k].pc = "drop"
    /\ lock' = "none"
    /\ j' = [j EXCEPT ![k] = [pc |-> "deliver", u |-> gen]]
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, told, called, teller, c, moves, listed, ready, seen, timed, asks>>

\* Unread: the poll returns, the program reads and polls again. Read: it sleeps. Unread but too
\* soon after a read, which the clock decides and so anything here: it sleeps, and not for ever.
Decide(k) ==
    /\ j[k].pc = "deliver"
    /\ Deliver
    /\ IF k = "asker"
       THEN Go(k, "idle") /\ UNCHANGED <<listed, seen, timed>>
       ELSE \/ /\ j[k].u # seen
               /\ Go(k, "register") /\ seen' = j[k].u /\ listed' = FALSE /\ UNCHANGED timed
            \/ /\ j[k].u = seen \/ seen # 0
               /\ Go(k, "sleep") /\ listed' = TRUE /\ UNCHANGED seen
               /\ timed' = (j[k].u # seen /\ ~BUGGY_NO_DUE)
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, c, moves, ready, asks>>

Woken ==
    /\ j["poller"].pc = "sleep" /\ (ready \/ timed)
    /\ listed' = FALSE /\ timed' = FALSE
    /\ Go("poller", "register")
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, teller, c, moves, ready, seen, asks>>

(***************************************************************************)
(* The teller.                                                             *)
(***************************************************************************)
Check ==
    /\ teller = "check"
    /\ teller' = IF told \/ called THEN (IF BUGGY_CLEARS_LATE THEN "walk" ELSE "clear") ELSE "asleep"
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, c, moves, j, listed, ready, seen, timed, asks>>

Clear ==
    /\ teller \in {"clear", "late"}
    /\ told' = FALSE /\ called' = FALSE
    /\ teller' = IF teller = "clear" THEN "walk" ELSE "check"
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, c, moves, j, listed, ready, seen, timed, asks>>

Walk ==
    /\ teller = "walk"
    /\ ready' = (ready \/ listed)
    /\ teller' = IF BUGGY_CLEARS_LATE THEN "late" ELSE "check"
    /\ UNCHANGED <<used, spare, rise, fall, level, gen, refusals, lock, told, called, c, moves, j, listed, seen, timed, asks>>

Next ==
    \/ \E i \in CHARGERS : Lessen(i) \/ Shift(i) \/ Both(i) \/ Late(i) \/ Cache(i) \/ Cached(i)
    \/ \E i \in CHARGERS : Move(i) \/ Look(i) \/ Cross(i) \/ Refuse(i) \/ Refused(i) \/ Done(i)
    \/ Register \/ Asks \/ Woken
    \/ \E k \in Judges : JudgeLess(k) \/ Reread(k)
    \/ \E k \in Judges : Take(k) \/ Judge(k) \/ Fall(k) \/ Again(k) \/ Drop(k) \/ Decide(k)
    \/ Check \/ Clear \/ Walk

Spec == Init /\ [][Next]_vars

TypeOk ==
    /\ used \in 0..TOP /\ spare \in 0..SPARES /\ rise \in {0, WARN, FULL} /\ fall \in {0, CALM, EASE} /\ level \in 0..2
    /\ gen \in 1..(2 + 2 * MOVES) /\ refusals \in 0..REFUSALS /\ timed \in BOOLEAN /\ lock \in Judges \cup {"none"}
    /\ teller \in {"check", "asleep", "clear", "walk", "late"}
    /\ seen \in 0..gen

Quiet ==
    /\ \A i \in CHARGERS : c[i].pc = "idle"
    /\ j["asker"].pc = "idle" /\ j["poller"].pc = "sleep" /\ ~ready /\ ~timed
    /\ teller = "asleep"

NothingMissed == Quiet => /\ level = Rule(Less(used, spare), level)
                          /\ seen = gen
Rested == (\A i \in CHARGERS : c[i].pc = "idle") /\ (\A k \in Judges : j[k].pc \in {"idle", "sleep"})
              /\ teller = "asleep" => ~told

\* Red on purpose: the quiet state is reached, and at the highest level that TOP gives, after a
\* refusal where there is one (pressure_reached.cfg).
Reached == ~(Quiet /\ level = Rule(TOP, 0) /\ moves = MOVES /\ refusals = REFUSALS)
=============================================================================
