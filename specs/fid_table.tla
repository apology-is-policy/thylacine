---- MODULE fid_table ----
(***************************************************************************)
(* The 9P client's fid table: why a walk that finds it full ends with a    *)
(* slot or with ENFILE (ARCH 21.12, dec-2026-11-25-fid-table).             *)
(*                                                                         *)
(* One session with Cap fid slots. A slot is BOUND (a fid the server       *)
(* holds) or RESERVED by a request on the wire that may leave a fid bound  *)
(* when it ends: a walk naming a new fid, and a Tclunk until its Rclunk is *)
(* read (FID-LIFECYCLE section 9). A close sends its Tclunk and does not   *)
(* wait (FID-LIFECYCLE 3.1). Replies are read only by a thread waiting for *)
(* its own (ARCH 21.10, the elected reader): a sync walk on the wire, a    *)
(* sync op on a fid already bound ("using"), and -- the rule this model    *)
(* exists for -- a walk waiting for a slot.                                *)
(*                                                                         *)
(* Issuers:                                                                *)
(*   Sync  -- a thread that walks to a new fid, holds it as long as it     *)
(*            likes (perhaps forever), may use it, and closes it.          *)
(*   Async -- a Loom walk: it takes a slot only when one is free (else the *)
(*            retryable EAGAIN, no step), and no thread waits on it.       *)
(*                                                                         *)
(* The voted rules, each with a buggy cfg that removes it:                 *)
(*                                                                         *)
(*   Wait -- a sync walk that finds bound + reserved = Cap waits while any *)
(*           slot is reserved, and while it waits it reads replies.        *)
(*           (BUGGY_REFUSE_AT_ONCE: the as-built kernel -- the walk fails  *)
(*           EIO whenever the table is full and reads nothing; after a     *)
(*           process's closes, nothing reads their Rclunks.                *)
(*           BUGGY_WAIT_NO_READ: the walk waits but does not read, so it   *)
(*           waits on replies nobody reads. Both -> WalkProgress fails.)   *)
(*   ENFILE -- with every slot bound, the walk fails at once with ENFILE.  *)
(*                                                                         *)
(* WalkProgress is the claim: a walk that wants a slot gets one, fails     *)
(* ENFILE because every slot is bound, or is killed.                       *)
(*                                                                         *)
(* Abstractions, said so a green reads no larger:                          *)
(*   - Slots are counted, not named: 9p_client.tla owns fid identity       *)
(*     (I-11) and tag_pool.tla the tags a request also needs.              *)
(*   - The server answers walks, clunks and sync ops (fairly). A server    *)
(*     that answers nothing holds every op on its session regardless.      *)
(*   - A reader reads every reply on the wire in order, so a reply is read *)
(*     if readers are active infinitely often (strong fairness on Read).   *)
(*   - A debugger stop parks a waiter holding nothing and reading nothing  *)
(*     (ARCH 21.11 part 3); a stopped thread is one that has not begun.    *)
(*   - Holding a fid, using it, closing it and beginning a walk are a      *)
(*     program's choices: no fairness. A process that holds its files      *)
(*     forever is what ENFILE answers.                                     *)
(*                                                                         *)
(* Checked by specs/check-fid-table.sh (counts pinned).                    *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Sync, Async, Cap, BUGGY_REFUSE_AT_ONCE, BUGGY_WAIT_NO_READ

ASSUME Cap \in Nat \ {0}
ASSUME ~(BUGGY_REFUSE_AT_ONCE /\ BUGGY_WAIT_NO_READ)

VARIABLES st,   \* per sync issuer
          ast   \* per async issuer

vars == <<st, ast>>

SyncStates  == {"idle", "want", "sent", "bound", "using", "closing",
                "enfile", "eio", "gone"}
AsyncStates == {"idle", "sent", "bound", "closing"}

Bound    == Cardinality({s \in Sync : st[s] \in {"bound", "using"}})
          + Cardinality({a \in Async : ast[a] = "bound"})
Reserved == Cardinality({s \in Sync : st[s] \in {"sent", "closing"}})
          + Cardinality({a \in Async : ast[a] \in {"sent", "closing"}})
Full     == Bound + Reserved >= Cap

\* A walk waiting for a slot (the fixed rule).
Waiting(s) == st[s] = "want" /\ Full /\ Reserved > 0

\* Some thread is in the client waiting for its own reply, so replies are read.
ReaderActive ==
    \/ \E s \in Sync : st[s] \in {"sent", "using"}
    \/ (~BUGGY_REFUSE_AT_ONCE /\ ~BUGGY_WAIT_NO_READ /\ \E s \in Sync : Waiting(s))

TypeOK ==
    /\ st \in [Sync -> SyncStates]
    /\ ast \in [Async -> AsyncStates]

Init ==
    /\ st = [s \in Sync |-> "idle"]
    /\ ast = [a \in Async |-> "idle"]

Set(s, v)  == st' = [st EXCEPT ![s] = v] /\ UNCHANGED ast
ASet(a, v) == ast' = [ast EXCEPT ![a] = v] /\ UNCHANGED st

Begin(s)  == st[s] = "idle" /\ Set(s, "want")

\* A free slot: the walk reserves it and goes on the wire.
Take(s)   == st[s] = "want" /\ ~Full /\ Set(s, "sent")

\* Every slot bound: ENFILE. As built: EIO whenever the table is full.
Refuse(s) ==
    /\ st[s] = "want"
    /\ Full
    /\ IF BUGGY_REFUSE_AT_ONCE
          THEN Set(s, "eio")
          ELSE Reserved = 0 /\ Set(s, "enfile")

\* The wait is killable.
Quit(s)   == st[s] = "want" /\ Set(s, "gone")

\* The walker reads its own Rwalk: the fid binds, or the server refused the
\* walk and the slot is free.
ReplyWalk(s) == st[s] = "sent" /\ (Set(s, "bound") \/ Set(s, "idle"))

\* A sync op on a fid already bound (a read, a write, an fsync): its thread
\* waits for the reply, so it reads while it waits.
Use(s)    == st[s] = "bound" /\ Set(s, "using")
UseDone(s) == st[s] = "using" /\ Set(s, "bound")

\* The close sends its Tclunk and returns; the slot stays reserved.
Close(s)  == st[s] = "bound" /\ Set(s, "closing")

\* An ownerless Rclunk is read only while some reader is active.
ReadClunk(s) == st[s] = "closing" /\ ReaderActive /\ Set(s, "idle")

Finish(s) == st[s] \in {"enfile", "eio"} /\ Set(s, "idle")

\* A Loom walk: a free slot or the retryable EAGAIN (no step).
ASubmit(a)    == ast[a] = "idle" /\ ~Full /\ ASet(a, "sent")
AReadWalk(a)  == ast[a] = "sent" /\ ReaderActive /\ (ASet(a, "bound") \/ ASet(a, "idle"))
AClose(a)     == ast[a] = "bound" /\ ASet(a, "closing")
AReadClunk(a) == ast[a] = "closing" /\ ReaderActive /\ ASet(a, "idle")

Next ==
    \/ \E s \in Sync :
          \/ Begin(s) \/ Take(s) \/ Refuse(s) \/ Quit(s) \/ ReplyWalk(s)
          \/ Use(s) \/ UseDone(s) \/ Close(s) \/ ReadClunk(s) \/ Finish(s)
    \/ \E a \in Async : ASubmit(a) \/ AReadWalk(a) \/ AClose(a) \/ AReadClunk(a)

\* The server answers; a waiter keeps trying; a reader reads what is on the
\* wire. No fairness on Begin, Use, Close, Quit, ASubmit, AClose (choices).
Fairness ==
    /\ \A s \in Sync :
          /\ SF_vars(Take(s))
          /\ SF_vars(Refuse(s))
          /\ WF_vars(ReplyWalk(s))
          /\ WF_vars(UseDone(s))
          /\ SF_vars(ReadClunk(s))
          /\ WF_vars(Finish(s))
    /\ \A a \in Async :
          /\ SF_vars(AReadWalk(a))
          /\ SF_vars(AReadClunk(a))

Spec == Init /\ [][Next]_vars /\ Fairness

----
\* Safety.

\* A sanity check of the counting (no buggy cfg removes a guard it needs).
SlotsFit == Bound + Reserved <= Cap

\* Liveness: a walk that wants a slot gets one, is refused ENFILE, or is
\* killed.
WalkProgress == \A s \in Sync : st[s] = "want" ~> st[s] \in {"sent", "enfile", "gone"}
====
