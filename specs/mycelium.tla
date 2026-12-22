---- MODULE mycelium ----
(***************************************************************************)
(* Offer and claim: how a handle crosses between processes (I-4).          *)
(* docs/BROWSER-IPC-DESIGN.md section 6; ARCH 18.6.                        *)
(*                                                                         *)
(* A hypha is a pair of ends. A process that holds an end offers open      *)
(* files on it: other ends, and waterholes. An offer waits at the peer     *)
(* end until a holder of that end claims it, somebody drops it, the        *)
(* process that made it closes its last handle to its own end or exits,    *)
(* or the end it waits at is closed for the last time.                     *)
(*                                                                         *)
(* THE QUESTION THIS MODEL WAS WRITTEN FOR. An end can itself be offered,  *)
(* so ends can wait inside each other. If nothing outside such a set can   *)
(* reach it, it is a leak. Two rules could prevent that:                   *)
(*                                                                         *)
(*   SENDER_RULE   an offer lives only while its maker holds its own end   *)
(*                 (operator votes 9 and 11).                              *)
(*   LOOP_RULE     an end waits in at most one place, and an offer that    *)
(*                 closes a loop is refused.                               *)
(*                                                                         *)
(* The two are switches, so that TLC says which one NoLeak needs.          *)
(*                                                                         *)
(* Modeling decisions:                                                     *)
(*   - A claim is one step. The implementation owes that: slots and        *)
(*     records are allocated first, then one hold of the hypha's lock      *)
(*     checks, charges, installs and removes the offer.                    *)
(*   - An offer has no number. Two equal offers are one here, which loses  *)
(*     nothing: a number selects an offer and carries no authority.        *)
(*   - A process's handles are a set of <<object, rights>>, so two handles *)
(*     to one object differ in their rights. The rights configuration is   *)
(*     the one that tells "a handle" from "the last handle".               *)
(*   - An object exists while anything refers to it. Settle computes what  *)
(*     a release takes with it, as the implementation's work list does.    *)
(*   - A freed hypha or waterhole may be made again, so the state space is *)
(*     finite with no counter.                                             *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Procs,          \* process slots
    Hyphae,         \* hypha slots (model values)
    Waters,         \* waterhole slots (model values)
    Rights,         \* contains "t", the right to pass a handle on
    MaxOffers,      \* offers waiting at once
    MaxItems,       \* files in one offer
    HoldMax,        \* what one process may hold (I-32)
    EndCost, WaterCost,
    SENDER_RULE,
    LOOP_RULE,
    BUGGY_OFFER_UNCOUNTED,      \* an offer does not count against its maker
    BUGGY_CLAIM_UNCHECKED,      \* a claim ignores the claimer's limit
    BUGGY_CLAIM_ELEVATES,       \* a claim may add a right
    BUGGY_CLAIM_FROM_ANYWHERE,  \* a claim does not ask for the peer end
    BUGGY_CLAIM_PARTIAL,        \* a claim may take part of a group
    BUGGY_NO_TRANSFER_RIGHT,    \* an offer does not ask for "t"
    BUGGY_CLOSE_KEEPS_OFFERS    \* the receiving end's last close leaves them

ASSUME "t" \in Rights
ASSUME {MaxOffers, MaxItems, HoldMax, EndCost, WaterCost} \subseteq Nat

Ends == Hyphae \X {0, 1}
Objs == Ends \cup Waters
Peer(e) == <<e[1], 1 - e[2]>>
Cost(o) == IF o \in Waters THEN WaterCost ELSE EndCost

Files == [obj : Objs, rights : SUBSET Rights]

VARIABLES
    alive,      \* SUBSET Procs
    handles,    \* [Procs -> SUBSET Files]
    offers,     \* set of [by : Procs, at : Ends, items : SUBSET Files]
    granted,    \* [Procs -> [Objs -> SUBSET Rights]]: the most each process was ever given
    torn        \* a group was split by a claim

vars == <<alive, handles, offers, granted, torn>>

------------------------------------------------------------------------------
\* What refers to what, over any <<handles, offers>> pair.

HasHandle(hs, p, o) == \E f \in hs[p] : f.obj = o
InOffer(x, o)       == \E f \in x.items : f.obj = o
Exists(hs, os, o)   == (\E p \in Procs : HasHandle(hs, p, o)) \/ (\E x \in os : InOffer(x, o))

\* The section-9 rule: a handle, or an unclaimed offer of one's own.
Holds(hs, os, p, o) ==
    \/ HasHandle(hs, p, o)
    \/ ~BUGGY_OFFER_UNCOUNTED /\ \E x \in os : x.by = p /\ InOffer(x, o)

RECURSIVE SumCost(_)
SumCost(S) == IF S = {} THEN 0
              ELSE LET o == CHOOSE o \in S : TRUE IN Cost(o) + SumCost(S \ {o})
Held(hs, os, p) == SumCost({o \in Objs : Holds(hs, os, p, o)})

\* Offers that have ended: the end they wait at is gone, or their maker let go
\* of its own end. Ending one can close an end, which ends the offers there.
Ended(hs, os) ==
    {x \in os : \/ ~BUGGY_CLOSE_KEEPS_OFFERS /\ ~Exists(hs, os, x.at)
                \/ SENDER_RULE /\ ~HasHandle(hs, x.by, Peer(x.at))}
RECURSIVE Settle(_, _)
Settle(hs, os) == LET d == Ended(hs, os) IN IF d = {} THEN os ELSE Settle(hs, os \ d)

\* The ends that end e waits inside, directly or through others.
RECURSIVE Above(_, _, _)
Above(os, seen, frontier) ==
    LET next == {x.at : x \in {y \in os : \E e \in frontier : InOffer(y, e)}} \ seen
    IN IF next = {} THEN seen ELSE Above(os, seen \cup next, next)
Chain(os, e) == Above(os, {e}, {e})

------------------------------------------------------------------------------
Init ==
    /\ alive = {CHOOSE p \in Procs : TRUE}
    /\ handles = [p \in Procs |-> {}]
    /\ offers = {}
    /\ granted = [p \in Procs |-> [o \in Objs |-> {}]]
    /\ torn = FALSE

\* Forget what was granted for an object that no longer exists, so a slot made
\* again starts clean and the state space stays small.
Grants(hs, os, g) == [p \in Procs |-> [o \in Objs |-> IF Exists(hs, os, o) THEN g[p][o] ELSE {}]]
AddGrant(g, p, fs) == [g EXCEPT ![p] = [o \in Objs |-> @[o] \cup UNION {f.rights : f \in {h \in fs : h.obj = o}}]]

Commit(hs, os, g) ==
    LET s == Settle(hs, os) IN
    /\ handles' = hs
    /\ offers' = s
    /\ granted' = Grants(hs, s, g)

MakeHypha(p, h) ==
    LET fs == {[obj |-> <<h, i>>, rights |-> Rights] : i \in {0, 1}}
        hs == [handles EXCEPT ![p] = @ \cup fs] IN
    /\ p \in alive
    /\ \A i \in {0, 1} : ~Exists(handles, offers, <<h, i>>)
    /\ Held(hs, offers, p) <= HoldMax
    /\ Commit(hs, offers, AddGrant(granted, p, fs))
    /\ UNCHANGED <<alive, torn>>

MakeWater(p, w) ==
    LET fs == {[obj |-> w, rights |-> Rights]}
        hs == [handles EXCEPT ![p] = @ \cup fs] IN
    /\ p \in alive
    /\ ~Exists(handles, offers, w)
    /\ Held(hs, offers, p) <= HoldMax
    /\ Commit(hs, offers, AddGrant(granted, p, fs))
    /\ UNCHANGED <<alive, torn>>

Dup(p, f, r) ==
    LET n == [obj |-> f.obj, rights |-> r] IN
    /\ p \in alive /\ f \in handles[p] /\ r \subseteq f.rights
    /\ Commit([handles EXCEPT ![p] = @ \cup {n}], offers, granted)
    /\ UNCHANGED <<alive, torn>>

Close(p, f) ==
    /\ p \in alive /\ f \in handles[p]
    /\ Commit([handles EXCEPT ![p] = @ \ {f}], offers, granted)
    /\ UNCHANGED <<alive, torn>>

\* (a) at birth. The parent keeps its own handles.
Spawn(p, q, fs) ==
    LET hs == [handles EXCEPT ![q] = fs] IN
    /\ p \in alive /\ q \notin alive
    /\ fs \subseteq handles[p]
    /\ Held(hs, offers, q) <= HoldMax
    /\ alive' = alive \cup {q}
    /\ Commit(hs, offers, AddGrant([granted EXCEPT ![q] = [o \in Objs |-> {}]], q, fs))
    /\ UNCHANGED torn

\* Under SENDER_RULE an exit ends the process's offers because it closes every
\* handle it has. Without the rule they stay, made by a process that is gone.
Exit(p) ==
    /\ p \in alive
    /\ alive' = alive \ {p}
    /\ Commit([handles EXCEPT ![p] = {}], offers, [granted EXCEPT ![p] = [o \in Objs |-> {}]])
    /\ UNCHANGED torn

\* (b) offer ...
Offer(p, s, items) ==
    LET x  == [by |-> p, at |-> Peer(s), items |-> items]
        os == offers \cup {x} IN
    /\ p \in alive
    /\ HasHandle(handles, p, s)
    /\ Exists(handles, offers, Peer(s))
    /\ items # {} /\ Cardinality(items) <= MaxItems
    /\ \A i \in items : \E f \in handles[p] :
          /\ f.obj = i.obj /\ i.rights \subseteq f.rights
          /\ BUGGY_NO_TRANSFER_RIGHT \/ "t" \in f.rights
    /\ LOOP_RULE => \A i \in items : i.obj \in Ends =>
          /\ ~\E y \in offers : InOffer(y, i.obj)
          /\ i.obj \notin Chain(offers, Peer(s))
    /\ x \notin offers
    /\ Cardinality(os) <= MaxOffers
    /\ Commit(handles, os, granted)
    /\ UNCHANGED <<alive, torn>>

\* ... and claim. `take` is what the claimer installs from the group: all of it,
\* each file with at most the rights offered.
Claim(q, x, r) ==
    LET some == IF BUGGY_CLAIM_PARTIAL THEN (SUBSET x.items) \ {{}} ELSE {x.items} IN
    \E part \in some :
      LET fs == {[obj |-> f.obj,
                  rights |-> IF BUGGY_CLAIM_ELEVATES THEN r ELSE f.rights \cap r] : f \in part}
          hs == [handles EXCEPT ![q] = @ \cup fs]
          os == offers \ {x} IN
      /\ q \in alive /\ x \in offers
      /\ BUGGY_CLAIM_FROM_ANYWHERE \/ HasHandle(handles, q, x.at)
      /\ BUGGY_CLAIM_UNCHECKED \/ Held(hs, os, q) <= HoldMax
      /\ Commit(hs, os, AddGrant(granted, q, x.items))
      /\ torn' = (torn \/ part # x.items)
      /\ UNCHANGED alive

\* Either side: whoever made it, or a holder of the end it waits at.
Drop(p, x) ==
    /\ p \in alive /\ x \in offers
    /\ x.by = p \/ HasHandle(handles, p, x.at)
    /\ Commit(handles, offers \ {x}, granted)
    /\ UNCHANGED <<alive, torn>>

Next ==
    \/ \E p \in Procs : \/ \E h \in Hyphae : MakeHypha(p, h)
                        \/ \E w \in Waters : MakeWater(p, w)
                        \/ \E f \in handles[p] : Close(p, f) \/ \E r \in SUBSET f.rights : Dup(p, f, r)
                        \/ \E q \in Procs, fs \in SUBSET handles[p] : Spawn(p, q, fs)
                        \/ Exit(p)
                        \/ \E s \in Ends : HasHandle(handles, p, s) /\
                              \E items \in SUBSET {[obj |-> f.obj, rights |-> r] :
                                                   f \in handles[p], r \in SUBSET Rights} :
                                 Offer(p, s, items)
                        \/ \E x \in offers : Drop(p, x) \/ \E r \in SUBSET Rights : Claim(p, x, r)

Spec == Init /\ [][Next]_vars

------------------------------------------------------------------------------
TypeOk ==
    /\ alive \subseteq Procs
    /\ handles \in [Procs -> SUBSET Files]
    /\ \A x \in offers : x.by \in Procs /\ x.at \in Ends /\ x.items \subseteq Files
    /\ \A p \in Procs \ alive : handles[p] = {}

\* What a living process can still reach: what it has a handle to, what waits at
\* an end that can be reached, and what it offered and can therefore still drop.
RECURSIVE Reach(_)
Reach(S) ==
    LET more == {o \in Objs : \E x \in offers :
                    /\ InOffer(x, o)
                    /\ \/ x.at \in S
                       \/ x.by \in alive /\ HasHandle(handles, x.by, Peer(x.at))} \ S
    IN IF more = {} THEN S ELSE Reach(S \cup more)
Reachable == Reach({o \in Objs : \E p \in alive : HasHandle(handles, p, o)})

\* I-4's last sentence: no set of waiting offers keeps itself alive.
NoLeak == \A o \in Objs : Exists(handles, offers, o) => o \in Reachable

\* Section 9: every object is paid for by a living process at every moment ...
Paid == \A o \in Objs : Exists(handles, offers, o) => \E p \in alive : Holds(handles, offers, p, o)
\* ... and nobody holds more than the limit.
WithinLimit == \A p \in alive : Held(handles, offers, p) <= HoldMax

\* I-6, and (with granted reset at birth) I-4: a process has only what it made,
\* was born with, or was offered at an end it held.
RightsOnlyShrink == \A p \in alive : \A f \in handles[p] : f.rights \subseteq granted[p][f.obj]

\* An action property: whatever enters an offer comes from a handle its maker
\* holds, with the right to pass it on and at least the rights offered.
OffersCarryTransfer ==
    [][\A x \in offers' \ offers : \A i \in x.items : \E f \in handles[x.by] :
          f.obj = i.obj /\ "t" \in f.rights /\ i.rights \subseteq f.rights]_vars

NeverTorn == ~torn

\* An action property: a process's table gains only by its own act or at birth,
\* and a claim is made only by a holder of the end the offer waited at.
OnlyClaimedAtTheEnd ==
    [][\A x \in offers \ offers' : \A q \in alive \cap alive' :
          (\E i \in x.items : HasHandle(handles', q, i.obj) /\ ~HasHandle(handles, q, i.obj))
             => HasHandle(handles, q, x.at)]_vars
====
