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
(* The first is enough and is the design. The second was in the design and *)
(* was voted out on TLC's answer (vote 13, 2026-12-22). It stays here as a *)
(* switch because it is what keeps NoLeak WITHOUT the first: if offers may *)
(* ever outlive their maker, it has to come back with that change.         *)
(*                                                                         *)
(* Modeling decisions:                                                     *)
(*   - A claim is one step. The implementation owes that: slots and        *)
(*     records are allocated first, then one hold of the hypha's lock      *)
(*     checks, charges, installs and removes the offer. So is an exit: a   *)
(*     process's offers end before anyone can see that it is gone.         *)
(*   - An offer has no number. Two equal offers are one here, which loses  *)
(*     nothing: a number selects an offer and carries no authority.        *)
(*   - A process's handles are a set of <<object, rights>>, so two handles *)
(*     to one object differ in their rights. NARROW lets rights be given   *)
(*     up on the way; it is what tells "a handle" from "the last handle".  *)
(*   - An object exists while anything refers to it. Settle computes what  *)
(*     a release takes with it, as the implementation's work list does.    *)
(*   - A freed hypha or waterhole may be made again, so the state space is *)
(*     finite with no counter.                                             *)
(*   - Every property is stated on the true state, never through a         *)
(*     definition that a BUGGY_ switch alters.                             *)
(*                                                                         *)
(* Not modelled: how deep a release goes (Settle is a recursion here; the  *)
(* kernel must use a list, because a program chooses the depth), what a    *)
(* receiver states about kinds and sizes, and that a reference is dropped  *)
(* once by two racing callers (the lock's job, and the kernel tests').     *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets, TLC

CONSTANTS
    Procs,          \* process slots
    Hyphae,         \* hypha slots (model values)
    Waters,         \* waterhole slots (model values)
    Rights,         \* contains "t", the right to pass a handle on
    NARROW,         \* rights may be given up in a dup, an offer or a claim
    MaxOffers,      \* offers waiting at once
    MaxItems,       \* files in one offer: 1 or 2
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
ASSUME MaxItems \in {1, 2}
ASSUME {MaxOffers, HoldMax, EndCost, WaterCost} \subseteq Nat

Ends == Hyphae \X {0, 1}
Objs == Ends \cup Waters
Peer(e) == <<e[1], 1 - e[2]>>
Cost(o) == IF o \in Waters THEN WaterCost ELSE EndCost

Files == [obj : Objs, rights : SUBSET Rights]
Narrowed(r) == IF NARROW THEN SUBSET r ELSE {r}

VARIABLES
    alive,      \* SUBSET Procs
    handles,    \* [Procs -> SUBSET Files]
    offers      \* set of [by : Procs, at : Ends, items : SUBSET Files]

vars == <<alive, handles, offers>>

Symmetry == Permutations(Procs) \cup Permutations(Hyphae)

------------------------------------------------------------------------------
\* What refers to what, over any <<handles, offers>> pair.

HasHandle(hs, p, o) == \E f \in hs[p] : f.obj = o
InOffer(x, o)       == \E f \in x.items : f.obj = o
Exists(hs, os, o)   == (\E p \in Procs : HasHandle(hs, p, o)) \/ (\E x \in os : InOffer(x, o))

\* The section-9 rule: a handle, or an unclaimed offer of one's own.
Holds(hs, os, p, o) == HasHandle(hs, p, o) \/ \E x \in os : x.by = p /\ InOffer(x, o)

RECURSIVE SumCost(_)
SumCost(S) == IF S = {} THEN 0
              ELSE LET o == CHOOSE o \in S : TRUE IN Cost(o) + SumCost(S \ {o})
Held(hs, os, p) == SumCost({o \in Objs : Holds(hs, os, p, o)})

\* What the kernel's counter says, which is what a limit is checked against.
Counted(hs, os, p) == Held(hs, IF BUGGY_OFFER_UNCOUNTED THEN {} ELSE os, p)
Fits(hs, os, p) == Counted(hs, os, p) <= HoldMax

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
Outside(os, e) == Above(os, {}, {e})

------------------------------------------------------------------------------
Init ==
    /\ \E p \in Procs : alive = {p}
    /\ handles = [p \in Procs |-> {}]
    /\ offers = {}

Commit(hs, os) == handles' = hs /\ offers' = Settle(hs, os)

MakeHypha(p, h) ==
    LET hs == [handles EXCEPT ![p] = @ \cup {[obj |-> <<h, i>>, rights |-> Rights] : i \in {0, 1}}] IN
    /\ p \in alive
    /\ \A i \in {0, 1} : ~Exists(handles, offers, <<h, i>>)
    /\ Fits(hs, offers, p)
    /\ Commit(hs, offers)
    /\ UNCHANGED alive

MakeWater(p, w) ==
    LET hs == [handles EXCEPT ![p] = @ \cup {[obj |-> w, rights |-> Rights]}] IN
    /\ p \in alive
    /\ ~Exists(handles, offers, w)
    /\ Fits(hs, offers, p)
    /\ Commit(hs, offers)
    /\ UNCHANGED alive

Dup(p, f) ==
    /\ p \in alive /\ f \in handles[p]
    /\ \E r \in Narrowed(f.rights) :
          Commit([handles EXCEPT ![p] = @ \cup {[obj |-> f.obj, rights |-> r]}], offers)
    /\ UNCHANGED alive

Close(p, f) ==
    /\ p \in alive /\ f \in handles[p]
    /\ Commit([handles EXCEPT ![p] = @ \ {f}], offers)
    /\ UNCHANGED alive

\* (a) at birth. The parent keeps its own handles.
Spawn(p, q, fs) ==
    LET hs == [handles EXCEPT ![q] = fs] IN
    /\ p \in alive /\ q \notin alive
    /\ fs \subseteq handles[p]
    /\ Fits(hs, offers, q)
    /\ alive' = alive \cup {q}
    /\ Commit(hs, offers)

\* Under SENDER_RULE an exit ends the process's offers because it closes every
\* handle it has. Without the rule they stay, made by a process that is gone.
Exit(p) ==
    /\ p \in alive
    /\ alive' = alive \ {p}
    /\ Commit([handles EXCEPT ![p] = {}], offers)

\* (b) offer ...
Offer(p, s, items) ==
    LET x  == [by |-> p, at |-> Peer(s), items |-> items]
        os == offers \cup {x} IN
    /\ p \in alive
    /\ HasHandle(handles, p, s)
    /\ Exists(handles, offers, Peer(s))
    /\ LOOP_RULE => \A i \in items : i.obj \in Ends =>
          /\ ~\E y \in offers : InOffer(y, i.obj)
          /\ i.obj \notin {Peer(s)} \cup Outside(offers, Peer(s))
    /\ x \notin offers
    /\ Cardinality(os) <= MaxOffers
    /\ Commit(handles, os)
    /\ UNCHANGED alive

\* What p may put in an offer: any file it holds with "t", with that handle's
\* rights or fewer.
Offerable(p) ==
    UNION {{[obj |-> f.obj, rights |-> r] : r \in Narrowed(f.rights)} :
           f \in {g \in handles[p] : BUGGY_NO_TRANSFER_RIGHT \/ "t" \in g.rights}}
Groups(S) == IF MaxItems = 1 THEN {{i} : i \in S} ELSE {{i, j} : i, j \in S}

\* ... and claim: the whole group, each file with at most the rights offered.
Claim(q, x) ==
    \E part \in (IF BUGGY_CLAIM_PARTIAL THEN (SUBSET x.items) \ {{}} ELSE {x.items}),
       keep \in (IF NARROW THEN SUBSET Rights ELSE {Rights}) :
      LET fs == {[obj |-> f.obj,
                  rights |-> IF BUGGY_CLAIM_ELEVATES THEN keep ELSE f.rights \cap keep] : f \in part}
          hs == [handles EXCEPT ![q] = @ \cup fs]
          os == offers \ {x} IN
      /\ q \in alive /\ x \in offers
      /\ BUGGY_CLAIM_FROM_ANYWHERE \/ HasHandle(handles, q, x.at)
      /\ BUGGY_CLAIM_UNCHECKED \/ Fits(hs, os, q)
      /\ Commit(hs, os)
      /\ UNCHANGED alive

\* Either side: whoever made it, or a holder of the end it waits at.
Drop(p, x) ==
    /\ p \in alive /\ x \in offers
    /\ x.by = p \/ HasHandle(handles, p, x.at)
    /\ Commit(handles, offers \ {x})
    /\ UNCHANGED alive

Next ==
    \E p \in alive :
        \/ \E h \in Hyphae : MakeHypha(p, h)
        \/ \E w \in Waters : MakeWater(p, w)
        \/ \E f \in handles[p] : Close(p, f) \/ Dup(p, f)
        \/ \E q \in Procs \ alive, fs \in SUBSET handles[p] : Spawn(p, q, fs)
        \/ Exit(p)
        \/ \E s \in Ends, items \in Groups(Offerable(p)) : Offer(p, s, items)
        \/ \E x \in offers : Drop(p, x) \/ Claim(p, x)

Spec == Init /\ [][Next]_vars

------------------------------------------------------------------------------
TypeOk ==
    /\ alive \subseteq Procs
    /\ handles \in [Procs -> SUBSET Files]
    /\ \A x \in offers : x.by \in Procs /\ x.at \in Ends /\ x.items \subseteq Files /\ x.items # {}
    /\ \A p \in Procs \ alive : handles[p] = {}

\* What a living process can still reach: what it has a handle to, what waits at
\* an end that can be reached, and what it offered on an end it still holds.
RECURSIVE Reach(_)
Reach(S) ==
    LET more == {o \in Objs : \E x \in offers :
                    /\ InOffer(x, o)
                    /\ \/ x.at \in S
                       \/ x.by \in alive /\ HasHandle(handles, x.by, Peer(x.at))} \ S
    IN IF more = {} THEN S ELSE Reach(S \cup more)
Reachable == Reach({o \in Objs : \E p \in alive : HasHandle(handles, p, o)})

\* I-4's last sentence, twice: nothing exists that no living process can reach,
\* and (with no notion of reaching) nothing is left when every process is gone.
NoLeak == \A o \in Objs : Exists(handles, offers, o) => o \in Reachable
NothingOutlives == alive = {} => offers = {}

\* The receiving end's close ends what waits there.
OffersHaveReceiver == \A x \in offers : Exists(handles, offers, x.at)

\* Section 9: every object is held by a living process at every moment ...
Paid == \A o \in Objs : Exists(handles, offers, o) => \E p \in alive : Holds(handles, offers, p, o)
\* ... and nobody holds more than the limit.
WithinLimit == \A p \in alive : Held(handles, offers, p) <= HoldMax

\* Not a law: a run that violates it proves that two processes did offer two
\* hyphae into each other, so a NoLeak that held was not held by never trying.
NeverLooped == \A x, y \in offers :
    ~(x.by # y.by /\ x.at[1] # y.at[1] /\ InOffer(x, y.at) /\ InOffer(y, x.at))

------------------------------------------------------------------------------
\* The rest are action properties, over one step.

Gone == offers \ offers'
Gained(q) == handles'[q] \ handles[q]
Covers(fs, f) == \E g \in fs : g.obj = f.obj /\ f.rights \subseteq g.rights
Fresh(f) == ~Exists(handles, offers, f.obj)

\* I-4: a file enters a table because its owner made it or had it already, at
\* birth, or because it waited at an end its new owner holds.
CrossesOnlyByRule ==
    [][\A q \in Procs : \A f \in Gained(q) :
          \/ Fresh(f)
          \/ Covers(handles[q], f)
          \/ q \notin alive
          \/ \E x \in Gone : InOffer(x, f.obj) /\ HasHandle(handles, q, x.at)]_vars

\* I-6: with no right that its source did not have.
RightsOnlyShrink ==
    [][\A q \in Procs : \A f \in Gained(q) :
          \/ Fresh(f)
          \/ \E p \in alive : (p = q \/ q \notin alive) /\ Covers(handles[p], f)
          \/ \E x \in Gone : Covers(x.items, f)]_vars

\* An offer is made of files its maker holds and may pass on.
OffersCarryTransfer ==
    [][\A x \in offers' \ offers : \A i \in x.items :
          Covers({f \in handles[x.by] : "t" \in f.rights}, i)]_vars

\* Whoever gains anything from a group has all of it.
GroupsStayWhole ==
    [][\A x \in Gone : \A q \in alive \cap alive' :
          (\E i \in x.items : HasHandle(handles', q, i.obj) /\ ~HasHandle(handles, q, i.obj))
             => \A i \in x.items : HasHandle(handles', q, i.obj)]_vars
====
