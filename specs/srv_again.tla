---- MODULE srv_again ----
(***************************************************************************)
(* A mount of a /srv service finds the service again by name (operator     *)
(* vote 226; docs/NET-SUPERVISION-DESIGN.md).                              *)
(*                                                                         *)
(* A 9P session made by opening a name in /srv is shared by every          *)
(* territory that has the mount. When its server is gone, the next path    *)
(* that crosses the mount opens the name again, once for all who share     *)
(* the session, and goes on in the new one.                                *)
(*                                                                         *)
(* One dead session's record is modelled: `next` (the session that took    *)
(* its place), `busy` (somebody is opening the name) and the waiters. All  *)
(* three are under one lock, so each action below is one critical section; *)
(* the handshake itself is outside it (Elect to ShakeOk / ShakeFails).     *)
(* A session dies with the post that serves it, or by itself (a broken     *)
(* connection to a server that lives).                                     *)
(* A walker may be stopped where it is (a debugger, a suspended job) and    *)
(* nobody owes it a resume. One that opens the name gives the turn up at    *)
(* the first sleep of its handshake (GivesUp) and parks holding nothing.    *)
(*                                                                         *)
(* What must hold:                                                         *)
(*   AtMostOne       one open handshake for a dead session                 *)
(*   GivenAlive      nobody is handed a session that was dead then         *)
(*   BusyIsSomebody  `busy` always has the one who opens behind it         *)
(*   WaitHasSomebody nobody waits while no one opens (I-9)                 *)
(*   Honest          a walker is refused only if, while it was here, there *)
(*                   was no service, or one died, or a handshake ran into  *)
(*                   its time limit                                        *)
(*   OneLine         the waiters of a handshake that ran into its limit    *)
(*                   are told so: they do not each run into it in turn     *)
(* and every walker that is not stopped comes to an end (Ends).            *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Walkers,
    MaxPosts,              \* how often the service is posted
    MaxLimits,             \* how many handshakes with a live server run into the limit
    MaxBreaks,             \* how many sessions break while their server lives
    MaxStops,              \* how many times a walker is stopped
    BUG_BUSY_LEAK,         \* a killed opener leaves `busy` set
    BUG_KILL_NO_WAKE,      \* a killed opener wakes nobody
    BUG_NO_WAKE,           \* a finished one wakes nobody
    BUG_NO_LIFE,           \* `next` is handed on without a look at its life
    BUG_TWO,               \* `busy` is not asked
    BUG_HAND_ALL,          \* every failure is handed to the waiters
    BUG_HAND_NONE,         \* no failure is, not even the time limit
    BUG_STOP_HOLDS,        \* a stopped opener keeps its turn
    BUG_STOP_REFUSES       \* giving the turn up counts as a time limit for those who wait

VARIABLES
    svc,       \* generation of the live post, 0 for none
    posts,     \* posts so far
    limits,    \* handshakes that ran into the limit so far
    breaks,    \* sessions broken so far
    made,      \* sessions made so far; a session's name is its number
    up,        \* the sessions that live
    next,      \* the session in `next`, 0 for none
    busy,
    pc,        \* [Walkers -> PCs]
    shake,     \* [Walkers -> generation the open handshake is with]
    given,     \* [Walkers -> session handed out, 0 for none]
    deadgift,  \* somebody was handed a dead session
    cause,     \* [Walkers -> a reason for a refusal was seen while it was here]
    ran,       \* [Walkers -> time limits this walker has sat through]
    stopped,   \* the walkers with a stop on them
    stops      \* stops so far

vars == <<svc, posts, limits, breaks, made, up, next, busy, pc, shake, given, deadgift, cause, ran,
          stopped, stops>>

\* idle: not here yet   look: about to take the lock   wait: asleep
\* shake: opens the name   parked: gave that up for a stop   got / refused / killed: gone
PCs == {"idle", "look", "wait", "shake", "parked", "got", "refused", "killed"}
Here(w)  == pc[w] \in {"look", "wait", "shake", "parked"}
Ended(w) == pc[w] \in {"got", "refused", "killed"}
Lives(s) == s \in up
Sessions == 1..Cardinality(Walkers)          \* each walker makes one at most

TypeOK ==
    /\ svc \in 0..MaxPosts /\ posts \in 0..MaxPosts /\ limits \in 0..MaxLimits
    /\ breaks \in 0..MaxBreaks /\ made \in {0} \cup Sessions /\ up \in SUBSET Sessions
    /\ next \in {0} \cup Sessions /\ busy \in BOOLEAN /\ deadgift \in BOOLEAN
    /\ pc \in [Walkers -> PCs]
    /\ shake \in [Walkers -> 0..MaxPosts] /\ given \in [Walkers -> {0} \cup Sessions]
    /\ cause \in [Walkers -> BOOLEAN] /\ ran \in [Walkers -> 0..MaxLimits]
    /\ stopped \in SUBSET Walkers /\ stops \in 0..MaxStops

Init ==
    /\ svc = 0 /\ posts = 0 /\ limits = 0 /\ breaks = 0 /\ made = 0 /\ up = {} /\ next = 0 /\ busy = FALSE
    /\ pc = [w \in Walkers |-> "idle"]
    /\ shake = [w \in Walkers |-> 0] /\ given = [w \in Walkers |-> 0]
    /\ deadgift = FALSE
    /\ cause = [w \in Walkers |-> FALSE] /\ ran = [w \in Walkers |-> 0]
    /\ stopped = {} /\ stops = 0

\* ---- the service ----
Post ==
    /\ svc = 0 /\ posts < MaxPosts
    /\ posts' = posts + 1 /\ svc' = posts + 1
    /\ UNCHANGED <<limits, breaks, made, up, next, busy, pc, shake, given, deadgift, cause, ran, stopped, stops>>

Dies ==
    /\ svc # 0
    /\ svc' = 0 /\ up' = {}
    /\ cause' = [w \in Walkers |-> cause[w] \/ Here(w)]
    /\ UNCHANGED <<posts, limits, breaks, made, next, busy, pc, shake, given, deadgift, ran, stopped, stops>>

\* One session breaks and its server lives. No reason for a refusal: the name is there.
Breaks(s) ==
    /\ s \in up /\ breaks < MaxBreaks
    /\ breaks' = breaks + 1 /\ up' = up \ {s}
    /\ UNCHANGED <<svc, posts, limits, made, next, busy, pc, shake, given, deadgift, cause, ran, stopped, stops>>

\* ---- a walker ----
Arrives(w) ==
    /\ pc[w] = "idle"
    /\ pc' = [pc EXCEPT ![w] = "look"]
    /\ cause' = [cause EXCEPT ![w] = (svc = 0)]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, busy, shake, given, deadgift, ran, stopped, stops>>

\* The lock is taken and `next` lives: that one.
TakesNext(w) ==
    /\ pc[w] = "look" /\ next # 0
    /\ Lives(next) \/ BUG_NO_LIFE
    /\ pc' = [pc EXCEPT ![w] = "got"]
    /\ given' = [given EXCEPT ![w] = next]
    /\ deadgift' = (deadgift \/ ~Lives(next))
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, busy, shake, cause, ran, stopped, stops>>

NoNext == ~Lives(next) /\ ~(BUG_NO_LIFE /\ next # 0)

\* Somebody opens already: asleep, on the list before the lock is let go.
Sleeps(w) ==
    /\ pc[w] = "look" /\ NoNext /\ busy /\ ~BUG_TWO
    /\ pc' = [pc EXCEPT ![w] = "wait"]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, busy, shake, given, deadgift, cause, ran, stopped, stops>>

\* Nobody does: a dead `next` is dropped, and this one opens the name. No service: refused at once,
\* under the same lock, so `busy` is never seen set for it.
Elect(w) ==
    /\ pc[w] = "look" /\ NoNext /\ (~busy \/ BUG_TWO)
    /\ next' = 0
    /\ IF svc = 0
       THEN /\ pc' = [pc EXCEPT ![w] = "refused"]
            /\ UNCHANGED <<busy, shake>>
       ELSE /\ pc' = [pc EXCEPT ![w] = "shake"]
            /\ busy' = TRUE
            /\ shake' = [shake EXCEPT ![w] = svc]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, given, deadgift, cause, ran, stopped, stops>>

\* What a finished opener does with those who wait: `to` is where they go.
Rouse(w, mine, to, silent) ==
    pc' = [v \in Walkers |->
             IF v = w THEN mine
             ELSE IF pc[v] = "wait" /\ ~silent THEN to
             ELSE pc[v]]

ShakeOk(w) ==
    /\ pc[w] = "shake" /\ shake[w] = svc
    /\ made' = made + 1 /\ up' = up \cup {made + 1}
    /\ next' = made + 1 /\ busy' = FALSE
    /\ given' = [given EXCEPT ![w] = made + 1]
    /\ Rouse(w, "got", "look", BUG_NO_WAKE)
    /\ shake' = [shake EXCEPT ![w] = 0]
    /\ UNCHANGED <<svc, posts, limits, breaks, deadgift, cause, ran, stopped, stops>>

\* The server went away under the handshake. The opener is refused; those who wait look for themselves,
\* since the name may have been posted again meanwhile.
ShakeFails(w) ==
    /\ pc[w] = "shake" /\ shake[w] # svc
    /\ busy' = FALSE
    /\ Rouse(w, "refused", IF BUG_HAND_ALL THEN "refused" ELSE "look", BUG_NO_WAKE)
    /\ shake' = [shake EXCEPT ![w] = 0]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, given, deadgift, cause, ran, stopped, stops>>

\* The server lives and does not answer: the time limit. Those who waited sat through it as well and are
\* refused with the opener.
ShakeLimit(w) ==
    /\ pc[w] = "shake" /\ shake[w] = svc /\ limits < MaxLimits
    /\ limits' = limits + 1 /\ busy' = FALSE
    /\ Rouse(w, "refused", IF BUG_HAND_NONE THEN "look" ELSE "refused", BUG_NO_WAKE)
    /\ cause' = [v \in Walkers |-> cause[v] \/ Here(v)]
    /\ ran' = [v \in Walkers |-> IF v = w \/ pc[v] = "wait" THEN ran[v] + 1 ELSE ran[v]]
    /\ shake' = [shake EXCEPT ![w] = 0]
    /\ UNCHANGED <<svc, posts, breaks, made, up, next, given, deadgift, stopped, stops>>

\* A death or a caught note, in the wait or in the handshake.
Killed(w) ==
    /\ Here(w)
    /\ IF pc[w] = "shake"
       THEN /\ busy' = BUG_BUSY_LEAK
            /\ Rouse(w, "killed", "look", BUG_KILL_NO_WAKE)
       ELSE /\ pc' = [pc EXCEPT ![w] = "killed"]
            /\ UNCHANGED busy
    /\ shake' = [shake EXCEPT ![w] = 0]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, given, deadgift, cause, ran, stopped, stops>>

\* ---- stops ----
\* A stopped walker runs on until it sleeps, and may run no further: its steps stay possible and are
\* owed no more. Only what the kernel does with a stopped opener is owed.
Stop(w) ==
    /\ Here(w) /\ w \notin stopped /\ stops < MaxStops
    /\ stopped' = stopped \cup {w} /\ stops' = stops + 1
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, busy, pc, shake, given, deadgift, cause, ran>>

Resume(w) ==
    /\ w \in stopped
    /\ stopped' = stopped \ {w}
    /\ pc' = IF pc[w] = "parked" THEN [pc EXCEPT ![w] = "look"] ELSE pc
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, busy, shake, given, deadgift, cause, ran, stops>>

GivesUp(w) ==
    /\ pc[w] = "shake" /\ w \in stopped /\ ~BUG_STOP_HOLDS
    /\ busy' = FALSE
    /\ Rouse(w, "parked", IF BUG_STOP_REFUSES THEN "refused" ELSE "look", FALSE)
    /\ shake' = [shake EXCEPT ![w] = 0]
    /\ UNCHANGED <<svc, posts, limits, breaks, made, up, next, given, deadgift, cause, ran, stopped, stops>>

Walks(w) == TakesNext(w) \/ Sleeps(w) \/ Elect(w) \/ ShakeOk(w) \/ ShakeFails(w) \/ ShakeLimit(w)

Next ==
    \/ Post \/ Dies \/ \E s \in Sessions : Breaks(s)
    \/ \E w \in Walkers : Arrives(w) \/ Walks(w) \/ Killed(w) \/ Stop(w) \/ Resume(w) \/ GivesUp(w)

\* A walker goes on where it can; the service, an arrival, a kill, a stop and a resume owe nothing.
Spec == Init /\ [][Next]_vars
        /\ \A w \in Walkers : WF_vars(w \notin stopped /\ Walks(w)) /\ WF_vars(GivesUp(w))

\* ---- what must hold ----
Openers == {w \in Walkers : pc[w] = "shake"}
AtMostOne       == Cardinality(Openers) <= 1
GivenAlive      == ~deadgift
BusyIsSomebody  == busy => Openers # {}
WaitHasSomebody == (\E w \in Walkers : pc[w] = "wait") => Openers # {}
Honest          == \A w \in Walkers : pc[w] = "refused" => cause[w]
OneLine         == \A w \in Walkers : ran[w] <= 1
Ends            == \A w \in Walkers : (Here(w) /\ w \notin stopped) ~> (Ended(w) \/ w \in stopped)
====
