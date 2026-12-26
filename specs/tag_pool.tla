---- MODULE tag_pool ----
(***************************************************************************)
(* The 9P client's tag pool: who may hold a tag, and why a sync op that    *)
(* waits for one gets it (ARCH 21.11, dec-2026-10-07-tag-pool).            *)
(*                                                                         *)
(* One session. A tag is held by an OP (any T-message but Tflush) or by a  *)
(* Tflush. Ops come from two kinds of issuer:                              *)
(*                                                                         *)
(*   Sync  -- a thread that sends one op and waits for its reply. The      *)
(*            server answers it (fairly); a stop may hold the THREAD       *)
(*            forever; a death abandons the op (the #845 Tflush). A poll's *)
(*            snapshot is one: a thread waits, and the server owes the     *)
(*            answer at once.                                              *)
(*   Async -- a Loom ring op or a dev9p poll arm: no thread waits on it,   *)
(*            and the server may defer its reply forever.                  *)
(*                                                                         *)
(* The table starts with one chunk and may grow, a chunk at a time, when a *)
(* share is full. Memory may refuse it, forever: Grow has no fairness, and *)
(* everything below must hold in a table that never grows.                 *)
(*                                                                         *)
(* The voted rules, each with a buggy cfg that removes it:                 *)
(*                                                                         *)
(*   OpsMax   -- ops may hold at most OpsMax tags, half of the table as it *)
(*               stands, and a Tflush takes any                            *)
(*               free tag. Each op has at most one Tflush and keeps its    *)
(*               tag until that Rflush, so Flushes <= Ops, and with        *)
(*               Limit >= 2 * OpsMax a Tflush always finds a tag.          *)
(*               (BUGGY_NO_FLUSH_HEADROOM: ops take any free tag ->        *)
(*               FlushAlwaysFits fails: an abandon finds the pool full.)   *)
(*   AsyncMax -- async ops hold at most AsyncMax < OpsMax of the op share, *)
(*               a quarter of the table as it stands.                      *)
(*               (BUGGY_NO_ASYNC_CAP: deferred async ops take the whole    *)
(*               share -> SyncProgress fails.)                             *)
(*   D        -- the reader that reads a sync reply applies it, so the tag *)
(*               is free when the reply is read. (BUGGY_WAITER_APPLIES:    *)
(*               the tag stays held until the waiter runs; a stopped       *)
(*               waiter holds it forever -> SyncProgress fails.)           *)
(*   Shares follow the table -- both are of the chunks it has, not of what *)
(*               it may grow to. (BUGGY_WHOLE_SHARES: shares of the whole, *)
(*               the first form: refused memory, deferred async ops hold   *)
(*               every tag there is -> SyncProgress fails, and ops leave a *)
(*               Tflush none -> FlushAlwaysFits fails.)                    *)
(*                                                                         *)
(* A sync op that finds no op tag waits (rule B); SyncProgress is the      *)
(* claim that the wait ends.                                               *)
(*                                                                         *)
(* Abstractions, said so a green reads no larger:                          *)
(*   - Tags are counted, not named: 9p_client.tla owns tag identity (I-10) *)
(*     and the fid lifecycle.                                              *)
(*   - Sync replies are fair. A sync op the server defers (a read on an    *)
(*     empty pipe) is a thread that waits by design; it holds one tag, so  *)
(*     exhausting the op share beyond AsyncMax takes OpsMax - AsyncMax     *)
(*     such threads on one session (16383 at P9_OPS_MAX / P9_ASYNC_MAX;    *)
(*     16 for each chunk of a table that memory does not let grow).        *)
(*   - A thread in a poll is one Sync op for each snapshot it waits for    *)
(*     (at most 64). One it gives up when its second is over is a Sync op  *)
(*     that dies, and the next one a new op.                               *)
(*   - A stop matters only to a thread that holds a tag or a stored        *)
(*     reply: a waiter with no tag parks holding nothing, so Stop is       *)
(*     enabled only from "sent"/"stored"/"done".                           *)
(*   - A caught note's flush(5) holds the same two tags as a death's       *)
(*     abandon (op + Tflush, both until the Rflush); Die models both.      *)
(*   - Take is strongly fair: a waiter woken on every freed tag eventually *)
(*     wins one that stays free long enough to take (the wake-all          *)
(*     send-progress list; no FIFO).                                       *)
(*                                                                         *)
(* Checked by specs/check-tag-pool.sh (counts pinned).                     *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Sync, Async, OpsPart, AsyncPart, Chunk, ChunksMax,
          BUGGY_NO_ASYNC_CAP, BUGGY_WAITER_APPLIES, BUGGY_NO_FLUSH_HEADROOM,
          BUGGY_WHOLE_SHARES

\* What one chunk adds: Chunk tags, room for OpsPart ops, AsyncPart of them async.
ASSUME OpsPart \in Nat \ {0} /\ AsyncPart \in Nat /\ AsyncPart < OpsPart
ASSUME Chunk \in Nat /\ (~BUGGY_NO_FLUSH_HEADROOM => Chunk >= 2 * OpsPart)
ASSUME ChunksMax \in Nat \ {0}

VARIABLES st,       \* per sync thread: where its op is
          stopped,  \* per sync thread: a stop holds the thread
          ast,      \* per async issuer: "idle" or "held"
          chunks    \* how many the table has

vars == <<st, stopped, ast, chunks>>

Limit    == Chunk * chunks
ShareOf  == IF BUGGY_WHOLE_SHARES THEN ChunksMax ELSE chunks
OpsMax   == OpsPart * ShareOf
AsyncMax == AsyncPart * ShareOf

SyncStates == {"idle", "want", "sent", "stored", "done",
               "flushing", "noflush", "gone"}

\* An op holds its tag from the send until it is answered: a sync op while
\* sent, while its reply waits unapplied (buggy), and after an abandon until
\* the Rflush (or, flush-less, the late original reply).
HoldsOp(s) == st[s] \in {"sent", "stored", "flushing", "noflush"}
SyncOps    == Cardinality({s \in Sync : HoldsOp(s)})
AsyncOps   == Cardinality({a \in Async : ast[a] = "held"})
Ops        == SyncOps + AsyncOps
Flushes    == Cardinality({s \in Sync : st[s] = "flushing"})
Used       == Ops + Flushes

\* Admission for an op. With the headroom rule, Ops < OpsMax already implies
\* Used < Limit (Flushes <= Ops) where the shares follow the table.
OpRoom == IF BUGGY_NO_FLUSH_HEADROOM THEN Used < Limit
          ELSE Ops < OpsMax /\ (BUGGY_WHOLE_SHARES => Used < Limit)

TypeOK ==
    /\ st \in [Sync -> SyncStates]
    /\ stopped \in [Sync -> BOOLEAN]
    /\ ast \in [Async -> {"idle", "held"}]
    /\ chunks \in 1..ChunksMax

Init ==
    /\ st = [s \in Sync |-> "idle"]
    /\ stopped = [s \in Sync |-> FALSE]
    /\ ast = [a \in Async |-> "idle"]
    /\ chunks = 1

\* Memory was to be had. A chunk stays until the session's end.
Grow == chunks < ChunksMax /\ chunks' = chunks + 1 /\ UNCHANGED <<st, stopped, ast>>

Set(s, v) == st' = [st EXCEPT ![s] = v]

Begin(s)   == st[s] = "idle" /\ Set(s, "want") /\ UNCHANGED <<stopped, ast, chunks>>

\* Rule B: a sync op with no tag waits; it takes one when the share has room.
Take(s)    == st[s] = "want" /\ OpRoom /\ Set(s, "sent") /\ UNCHANGED <<stopped, ast, chunks>>

\* The wait is killable: a killed waiter leaves holding nothing.
Quit(s)    == st[s] = "want" /\ Set(s, "gone") /\ UNCHANGED <<stopped, ast, chunks>>

\* Rule D: the reader applies the reply at once; the tag is free. Buggy: the
\* reply is stored and the tag waits for the waiter.
ReplySync(s) ==
    /\ st[s] = "sent"
    /\ Set(s, IF BUGGY_WAITER_APPLIES THEN "stored" ELSE "done")
    /\ UNCHANGED <<stopped, ast, chunks>>

Apply(s)   == st[s] = "stored" /\ ~stopped[s] /\ Set(s, "done") /\ UNCHANGED <<stopped, ast, chunks>>

Finish(s)  == st[s] = "done" /\ ~stopped[s] /\ Set(s, "idle") /\ UNCHANGED <<stopped, ast, chunks>>

\* A death abandons the op: a Tflush on a free tag, or, with none, the
\* flush-less abandon whose tag only the late original reply frees.
Die(s) ==
    /\ st[s] = "sent"
    /\ Set(s, IF Used < Limit THEN "flushing" ELSE "noflush")
    /\ UNCHANGED <<stopped, ast, chunks>>

\* The Rflush frees the op's tag and the flush's together.
Rflush(s)    == st[s] = "flushing" /\ Set(s, "gone") /\ UNCHANGED <<stopped, ast, chunks>>

\* A flush-less abandon of an op the server defers may never be answered.
LateReply(s) == st[s] = "noflush" /\ Set(s, "gone") /\ UNCHANGED <<stopped, ast, chunks>>

Stop(s) ==
    /\ ~stopped[s]
    /\ st[s] \in {"sent", "stored", "done"}
    /\ stopped' = [stopped EXCEPT ![s] = TRUE]
    /\ UNCHANGED <<st, ast, chunks>>

Resume(s) ==
    /\ stopped[s]
    /\ stopped' = [stopped EXCEPT ![s] = FALSE]
    /\ UNCHANGED <<st, ast, chunks>>

\* An async submit past its share completes with the retryable EAGAIN:
\* nothing is held, so the refusal is no step at all.
Submit(a) ==
    /\ ast[a] = "idle"
    /\ OpRoom
    /\ (BUGGY_NO_ASYNC_CAP \/ AsyncOps < AsyncMax)
    /\ ast' = [ast EXCEPT ![a] = "held"]
    /\ UNCHANGED <<st, stopped, chunks>>

ReplyAsync(a) == ast[a] = "held" /\ ast' = [ast EXCEPT ![a] = "idle"] /\ UNCHANGED <<st, stopped, chunks>>

Next ==
    \/ \E s \in Sync :
          \/ Begin(s) \/ Take(s) \/ Quit(s) \/ ReplySync(s) \/ Apply(s)
          \/ Finish(s) \/ Die(s) \/ Rflush(s) \/ LateReply(s)
          \/ Stop(s) \/ Resume(s)
    \/ \E a \in Async : Submit(a) \/ ReplyAsync(a)
    \/ Grow

\* The server answers sync ops and flushes; a waiter keeps trying; a thread
\* that is not stopped runs. No fairness on: async replies (a server may
\* defer them forever), Grow (memory may stay short), Resume (a stop may last
\* forever), a flush-less op's
\* late reply, Die, Quit, Begin, Submit.
Fairness ==
    \A s \in Sync :
        /\ SF_vars(Take(s))
        /\ WF_vars(ReplySync(s))
        /\ WF_vars(Apply(s))
        /\ WF_vars(Rflush(s))

Spec == Init /\ [][Next]_vars /\ Fairness

----
\* Safety.

TagsFit == Used <= Limit

\* Every abandon finds a tag for its Tflush: no op is left holding a tag that
\* only a reply the server may never send can free.
FlushAlwaysFits == \A s \in Sync : st[s] # "noflush"

Safety == TypeOK /\ TagsFit /\ FlushAlwaysFits

\* Liveness: a sync op waiting for a tag gets one (or is killed).
SyncProgress == \A s \in Sync : st[s] = "want" ~> st[s] # "want"
====
