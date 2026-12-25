------------------------------ MODULE pressure ------------------------------
(***************************************************************************)
(* Who is told that a level of memory pressure has changed                 *)
(* (SHARED-MEMORY-ACCOUNTING 18; kernel/pressure.c, kernel/account.c).     *)
(*                                                                         *)
(* One limit, with a count that charges and refunds move without a lock.   *)
(* Its level is judged under a lock, by whoever looks: a poller, and some  *)
(* other program that only asks. A judgement leaves two thresholds, and a  *)
(* charge or refund that crosses one takes it down and tells. The teller   *)
(* wakes whoever polls, and each looks again.                              *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*                                                                         *)
(*   NothingMissed  when nothing runs any more and the poller sleeps, the  *)
(*                  level it last read is the level that the count gives.  *)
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
(*                                                                         *)
(* ASSUMPTIONS                                                             *)
(*                                                                         *)
(*   Every access is sequentially consistent, which the code asks for by   *)
(*   name on each of them. The level is WARNING from ENTER up and NORMAL   *)
(*   again below LEAVE; CRITICAL adds a second pair of the same kind.      *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    TOP,                \* the most that is ever counted
    ENTER, LEAVE,       \* WARNING at ENTER and above; NORMAL again below LEAVE
    CHARGERS,           \* who charges and refunds
    MOVES,              \* how often, together
    ASKS,               \* how often the other program asks
    BUGGY_ONE_LOOK,
    BUGGY_CLEARS_LATE,
    BUGGY_LOOKS_FIRST,
    BUGGY_QUIET_JUDGE,
    BUGGY_BLIND_CLEAR

VARIABLES
    used,       \* what is counted
    rise, fall, \* the thresholds; 0 is down
    level,      \* as last judged: 0 or 1
    gen,        \* how often it has changed
    lock,       \* who judges, or "none"
    told, called,   \* g_due's two bits
    teller,     \* "check", "asleep", "clear", "walk", "late"
    c,          \* each charger: [pc, at, up, was]
    moves,
    j,          \* each judge: [pc, u]
    listed, ready, seen,    \* the poller's hook, its flag, and the generation it read
    asks

vars == <<used, rise, fall, level, gen, lock, told, called, teller, c, moves, j, listed, ready, seen, asks>>

Judges == {"poller", "asker"}
Rule(u, was) == IF u >= ENTER THEN 1 ELSE IF was = 1 /\ u >= LEAVE THEN 1 ELSE 0

Init ==
    /\ used = 0 /\ rise = 0 /\ fall = 0 /\ level = 0 /\ gen = 1 /\ lock = "none"
    /\ told = FALSE /\ called = FALSE /\ teller = "check"
    /\ c = [i \in CHARGERS |-> [pc |-> "idle", at |-> 0, up |-> TRUE, was |-> 0]]
    /\ moves = 0
    /\ j = [k \in Judges |-> [pc |-> IF k = "poller" THEN "register" ELSE "idle", u |-> 0]]
    /\ listed = FALSE /\ ready = FALSE /\ seen = 0 /\ asks = 0

(***************************************************************************)
(* pressure_deliver: the one who finds it told and not called calls.       *)
(***************************************************************************)
Deliver ==
    /\ called' = (called \/ told)
    /\ teller' = IF told /\ ~called /\ teller = "asleep" THEN "check" ELSE teller

(***************************************************************************)
(* A charge or a refund.                                                   *)
(***************************************************************************)
Move(i) ==
    /\ c[i].pc = "idle" /\ moves < MOVES
    /\ moves' = moves + 1
    /\ \E up \in BOOLEAN :
        /\ IF up THEN used < TOP ELSE used > 0
        /\ used' = IF up THEN used + 1 ELSE used - 1
        /\ c' = [c EXCEPT ![i] = [pc |-> "look", at |-> used', up |-> up, was |-> 0]]
    /\ UNCHANGED <<rise, fall, level, gen, lock, told, called, teller, j, listed, ready, seen, asks>>

Look(i) ==
    /\ c[i].pc = "look"
    /\ LET t == IF c[i].up THEN rise ELSE fall
           over == IF c[i].up THEN t # 0 /\ c[i].at >= t ELSE c[i].at < t
       IN c' = [c EXCEPT ![i].pc = IF over THEN "cross" ELSE "deliver", ![i].was = t]
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, teller, moves, j, listed, ready, seen, asks>>

Cross(i) ==
    /\ c[i].pc = "cross"
    /\ LET same == (IF c[i].up THEN rise ELSE fall) = c[i].was IN
        /\ rise' = IF c[i].up /\ (same \/ BUGGY_BLIND_CLEAR) THEN 0 ELSE rise
        /\ fall' = IF ~c[i].up /\ (same \/ BUGGY_BLIND_CLEAR) THEN 0 ELSE fall
        /\ told' = (told \/ same)
    /\ c' = [c EXCEPT ![i].pc = "deliver"]
    /\ UNCHANGED <<used, level, gen, lock, called, teller, moves, j, listed, ready, seen, asks>>

Done(i) ==
    /\ c[i].pc = "deliver"
    /\ Deliver
    /\ c' = [c EXCEPT ![i] = [pc |-> "idle", at |-> 0, up |-> TRUE, was |-> 0]]
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, moves, j, listed, ready, seen, asks>>

(***************************************************************************)
(* A look: the poller's, with its hook on the list, and the asker's.       *)
(***************************************************************************)
Go(k, pc) == j' = [j EXCEPT ![k].pc = pc]

Register ==
    /\ j["poller"].pc = "register"
    /\ IF BUGGY_LOOKS_FIRST THEN UNCHANGED listed ELSE listed' = TRUE
    /\ ready' = FALSE
    /\ Go("poller", "take")
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, teller, c, moves, seen, asks>>

Asks ==
    /\ j["asker"].pc = "idle" /\ asks < ASKS
    /\ asks' = asks + 1
    /\ Go("asker", "take")
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, teller, c, moves, listed, ready, seen>>

Take(k) ==
    /\ j[k].pc = "take" /\ lock = "none"
    /\ lock' = k
    /\ j' = [j EXCEPT ![k] = [pc |-> "judge", u |-> used]]
    /\ UNCHANGED <<used, rise, fall, level, gen, told, called, teller, c, moves, listed, ready, seen, asks>>

Judge(k) ==
    /\ j[k].pc = "judge"
    /\ LET now == Rule(j[k].u, level) IN
        /\ level' = now
        /\ gen' = IF now # level THEN gen + 1 ELSE gen
        /\ told' = (told \/ (now # level /\ ~BUGGY_QUIET_JUDGE))
        /\ rise' = IF now = 0 THEN ENTER ELSE 0
    /\ Go(k, "fall")
    /\ UNCHANGED <<used, fall, lock, called, teller, c, moves, listed, ready, seen, asks>>

Fall(k) ==
    /\ j[k].pc = "fall"
    /\ fall' = IF level = 1 THEN LEAVE ELSE 0
    /\ Go(k, IF BUGGY_ONE_LOOK THEN "drop" ELSE "again")
    /\ UNCHANGED <<used, rise, level, gen, lock, told, called, teller, c, moves, listed, ready, seen, asks>>

\* The second look, as a charge would make it. Taking a threshold down races only with
\* charges, whose crossing tells as well, so it is one step here.
Again(k) ==
    /\ j[k].pc = "again"
    /\ LET r == rise # 0 /\ used >= rise
           f == used < fall
       IN /\ rise' = IF r THEN 0 ELSE rise
          /\ fall' = IF f THEN 0 ELSE fall
          /\ told' = (told \/ r \/ f)
    /\ Go(k, "drop")
    /\ UNCHANGED <<used, level, gen, lock, called, teller, c, moves, listed, ready, seen, asks>>

\* The generation is read under the lock.
Drop(k) ==
    /\ j[k].pc = "drop"
    /\ lock' = "none"
    /\ j' = [j EXCEPT ![k] = [pc |-> "deliver", u |-> gen]]
    /\ UNCHANGED <<used, rise, fall, level, gen, told, called, teller, c, moves, listed, ready, seen, asks>>

\* Unread: the poll returns, the program reads and polls again. Read: it sleeps.
Decide(k) ==
    /\ j[k].pc = "deliver"
    /\ Deliver
    /\ IF k = "asker"
       THEN Go(k, "idle") /\ UNCHANGED <<listed, seen>>
       ELSE IF j[k].u # seen
       THEN Go(k, "register") /\ seen' = j[k].u /\ listed' = FALSE
       ELSE Go(k, "sleep") /\ listed' = TRUE /\ UNCHANGED seen
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, c, moves, ready, asks>>

Woken ==
    /\ j["poller"].pc = "sleep" /\ ready
    /\ listed' = FALSE
    /\ Go("poller", "register")
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, teller, c, moves, ready, seen, asks>>

(***************************************************************************)
(* The teller.                                                             *)
(***************************************************************************)
Check ==
    /\ teller = "check"
    /\ teller' = IF told \/ called THEN (IF BUGGY_CLEARS_LATE THEN "walk" ELSE "clear") ELSE "asleep"
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, c, moves, j, listed, ready, seen, asks>>

Clear ==
    /\ teller \in {"clear", "late"}
    /\ told' = FALSE /\ called' = FALSE
    /\ teller' = IF teller = "clear" THEN "walk" ELSE "check"
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, c, moves, j, listed, ready, seen, asks>>

Walk ==
    /\ teller = "walk"
    /\ ready' = (ready \/ listed)
    /\ teller' = IF BUGGY_CLEARS_LATE THEN "late" ELSE "check"
    /\ UNCHANGED <<used, rise, fall, level, gen, lock, told, called, c, moves, j, listed, seen, asks>>

Next ==
    \/ \E i \in CHARGERS : Move(i) \/ Look(i) \/ Cross(i) \/ Done(i)
    \/ Register \/ Asks \/ Woken
    \/ \E k \in Judges : Take(k) \/ Judge(k) \/ Fall(k) \/ Again(k) \/ Drop(k) \/ Decide(k)
    \/ Check \/ Clear \/ Walk

Spec == Init /\ [][Next]_vars

TypeOk ==
    /\ used \in 0..TOP /\ rise \in {0, ENTER} /\ fall \in {0, LEAVE} /\ level \in 0..1
    /\ gen \in 1..(1 + 2 * MOVES + 1) /\ lock \in Judges \cup {"none"}
    /\ teller \in {"check", "asleep", "clear", "walk", "late"}
    /\ seen \in 0..gen

Quiet ==
    /\ \A i \in CHARGERS : c[i].pc = "idle"
    /\ j["asker"].pc = "idle" /\ j["poller"].pc = "sleep" /\ ~ready
    /\ teller = "asleep"

NothingMissed == Quiet => /\ level = Rule(used, level)
                          /\ seen = gen
Rested == (\A i \in CHARGERS : c[i].pc = "idle") /\ (\A k \in Judges : j[k].pc \in {"idle", "sleep"})
              /\ teller = "asleep" => ~told

\* Red on purpose: the quiet state is reached, and at WARNING too (pressure_reached.cfg).
Reached == ~(Quiet /\ level = 1 /\ moves = MOVES)
=============================================================================
