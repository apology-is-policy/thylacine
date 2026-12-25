---- MODULE send_room ----
(***************************************************************************)
(* The 9P client's send: a request waits for a tag and for room in the     *)
(* ring to the server BEFORE it is built (ARCH 21.13). Build and push are  *)
(* one step, in the hold of the client's lock that saw both, so no built   *)
(* frame is ever off the wire while the lock is free, and nothing has to   *)
(* keep a copy of one.                                                     *)
(*                                                                         *)
(* One session. Threads send sync ops, small frames (1 unit) or big ones   *)
(* (Big units), Sends times each: they compete for the ring, and those that *)
(* never stop (Endless) can keep another out for ever (accepted, ARCH      *)
(* 21.13 part 7; send_room_tight).  Async ops (small) go at once or not,   *)
(* and the server may defer their replies for ever. The server reads the   *)
(* ring in order; what it has read it answers when it likes, sync ops in   *)
(* the end. One thread at a time is the reader.                            *)
(*                                                                         *)
(* A waiter samples what it lacks and then either parks or, with no reader *)
(* elected, takes the role. What wakes it:                                 *)
(*   - a freed tag, or a reader leaving: every parked waiter (progress);   *)
(*   - room freed in the ring, those that lack room (their hook on the     *)
(*     room list, filed with the sample).                                  *)
(* A reader that lacks room waits for a reply or room, whichever is first; *)
(* one that lacks a tag alone reads.                                       *)
(*                                                                         *)
(* Buggy cfgs:                                                             *)
(*   BUGGY_ASK_APART   -- the tag and the room are asked in two holds and  *)
(*                        the first is not asked again -> PushFits fails.  *)
(*   BUGGY_REPLY_ONLY  -- a waiter that lacks room wakes on replies alone  *)
(*                        (the form before vote M65) -> SyncProgress fails *)
(*                        when the server reads and holds its replies.     *)
(*   BUGGY_PUMP_BLOCKS -- the reader that lacks room blocks in recv        *)
(*                        -> SyncProgress fails the same way.              *)
(*                                                                         *)
(* lacks and woken say something only while their thread waits, and are     *)
(* cleared after, so that states which differ in nothing are one.          *)
(*                                                                         *)
(* Abstractions: tags are counted, not named (9p_client.tla: I-10); the    *)
(* share rules and memory are tag_pool.tla's; fid slots fid_table.tla's.   *)
(* A thread that is stopped or dies while it waits holds nothing and is    *)
(* one that never comes back (Leave). A dying thread's Tflush is sent if   *)
(* it fits and given up if not, as an async op is.                         *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS Threads, BigThreads, AsyncOps, Sends, Endless, Cap, Big, Tags, AsyncTags,
          BUGGY_ASK_APART, BUGGY_REPLY_ONLY, BUGGY_PUMP_BLOCKS

ASSUME BigThreads \subseteq Threads /\ Big <= Cap /\ AsyncTags < Tags

NoOne == "none"

VARIABLES
    st,       \* thread: "idle" "want" "parked" "reading" "sent" "gone"
    lacks,    \* thread: what its last sample lacked, a subset of {"tag","room"}
    woken,    \* thread: its park was ended
    saw,      \* thread: BUGGY_ASK_APART: a tag and room were seen, each once
    ring,     \* the frames in the ring, in order: threads and async ops
    held,     \* requests the server has read and not answered
    replies,  \* answers in the ring back, in order
    aout,     \* async ops with a tag
    reader,   \* the thread with the reader's role, or NoOne
    broken,   \* a push that did not fit
    left      \* how often a thread, or an async op, is still sent (Endless: not counted)

vars == <<st, lacks, woken, saw, ring, held, replies, aout, reader, broken, left>>

Size(x)  == IF x \in BigThreads THEN Big ELSE 1
RECURSIVE Sum(_)
Sum(s)   == IF s = <<>> THEN 0 ELSE Size(Head(s)) + Sum(Tail(s))
Free     == Cap - Sum(ring)
Out      == {t \in Threads : st[t] = "sent"}
TagsUsed == Cardinality(Out) + Cardinality(aout)
TagFree  == TagsUsed < Tags
Fits(x)  == Size(x) <= Free
Missing(t) == (IF TagFree THEN {} ELSE {"tag"}) \cup (IF Fits(t) THEN {} ELSE {"room"})

TypeOK ==
    /\ st \in [Threads -> {"idle", "want", "parked", "reading", "sent", "gone"}]
    /\ lacks \in [Threads -> SUBSET {"tag", "room"}]
    /\ woken \in [Threads -> BOOLEAN]
    /\ saw \in [Threads -> SUBSET {"tag", "room"}]
    /\ held \subseteq (Threads \cup AsyncOps)
    /\ replies \in Seq(Threads \cup AsyncOps)
    /\ aout \subseteq AsyncOps
    /\ reader \in Threads \cup {NoOne}
    /\ broken \in BOOLEAN
    /\ left \in [Threads \cup AsyncOps -> 0..Sends]

Init ==
    /\ st = [t \in Threads |-> "idle"]
    /\ lacks = [t \in Threads |-> {}]
    /\ woken = [t \in Threads |-> FALSE]
    /\ saw = [t \in Threads |-> {}]
    /\ ring = <<>> /\ held = {} /\ replies = <<>> /\ aout = {}
    /\ reader = NoOne /\ broken = FALSE
    /\ left = [x \in Threads \cup AsyncOps |-> Sends]

\* Progress: a tag freed, or the reader's role given up.
WakeAll(w) == [t \in Threads |-> w[t] \/ st[t] = "parked"]
\* Room: the hook of each parked waiter that lacked room at its sample.
WakeRoom(w) == [t \in Threads |->
    w[t] \/ (~BUGGY_REPLY_ONLY /\ st[t] = "parked" /\ "room" \in lacks[t])]

Spend(x) == left[x] > 0 /\ left' = IF x \in Endless THEN left ELSE [left EXCEPT ![x] = @ - 1]

Want(t) ==
    /\ st[t] = "idle" /\ Spend(t)
    /\ st' = [st EXCEPT ![t] = "want"]
    /\ saw' = [saw EXCEPT ![t] = {}]
    /\ UNCHANGED <<lacks, woken, ring, held, replies, aout, reader, broken>>

\* The send: both seen in this hold, then built and pushed in it.
Send(t) ==
    /\ st[t] = "want"
    /\ IF BUGGY_ASK_APART THEN saw[t] = {"tag", "room"} ELSE Missing(t) = {}
    /\ IF Fits(t) THEN ring' = Append(ring, t) /\ broken' = broken
                  ELSE ring' = ring /\ broken' = TRUE
    /\ st' = [st EXCEPT ![t] = "sent"]
    /\ saw' = [saw EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, lacks, woken, held, replies, aout, reader>>

AskApart(t) ==
    /\ BUGGY_ASK_APART /\ st[t] = "want"
    /\ \E r \in {"tag", "room"} : r \notin saw[t] /\ r \notin Missing(t)
                                  /\ saw' = [saw EXCEPT ![t] = @ \cup {r}]
    /\ UNCHANGED <<left, st, lacks, woken, ring, held, replies, aout, reader, broken>>

\* Something is missing: park behind a reader, or take the role.
Wait(t) ==
    /\ st[t] = "want" /\ Missing(t) # {}
    /\ lacks' = [lacks EXCEPT ![t] = Missing(t)]
    /\ woken' = [woken EXCEPT ![t] = FALSE]
    /\ IF reader = NoOne
         THEN reader' = t /\ st' = [st EXCEPT ![t] = "reading"]
         ELSE reader' = reader /\ st' = [st EXCEPT ![t] = "parked"]
    /\ UNCHANGED <<left, saw, ring, held, replies, aout, broken>>

Wake(t) ==
    /\ st[t] = "parked" /\ woken[t]
    /\ st' = [st EXCEPT ![t] = "want"]
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ woken' = [woken EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<left, saw, ring, held, replies, aout, reader, broken>>

\* An op's own waiter reads when there is no reader.
Elect(t) ==
    /\ st[t] = "sent" /\ reader = NoOne
    /\ reader' = t
    /\ UNCHANGED <<left, st, lacks, woken, saw, ring, held, replies, aout, broken>>

\* The reader reads the first reply and applies it: its tag is free. It gives
\* the role up and tells the others (a sync op's waiter reads on until its own).
Read(t) ==
    /\ reader = t /\ replies # <<>>
    /\ LET r == Head(replies) IN
         /\ replies' = Tail(replies)
         /\ aout' = aout \ {r}
         /\ LET s1 == IF r \in Threads THEN [st EXCEPT ![r] = "idle"] ELSE st
                s2 == IF st[t] = "reading" THEN [s1 EXCEPT ![t] = "want"] ELSE s1
            IN st' = s2
         /\ reader' = IF st[t] = "sent" /\ r # t THEN t ELSE NoOne
         /\ woken' = WakeAll(woken)
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, saw, ring, held, broken>>

\* A reader that lacked room stops waiting for a reply when there is room.
RoomFirst(t) ==
    /\ reader = t /\ st[t] = "reading" /\ "room" \in lacks[t]
    /\ ~BUGGY_PUMP_BLOCKS /\ ~BUGGY_REPLY_ONLY
    /\ Fits(t)
    /\ st' = [st EXCEPT ![t] = "want"]
    /\ reader' = NoOne
    /\ woken' = WakeAll(woken)
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, saw, ring, held, replies, aout, broken>>

\* Async: at once or not at all; at most AsyncTags of them.
SendAsync(a) ==
    /\ a \notin aout /\ TagFree /\ Cardinality(aout) < AsyncTags /\ Fits(a)
    /\ Spend(a)
    /\ aout' = aout \cup {a}
    /\ ring' = Append(ring, a)
    /\ UNCHANGED <<st, lacks, woken, saw, held, replies, reader, broken>>

\* A waiter is stopped for good or dies: it holds nothing. As reader it gives
\* the role up.
Leave(t) ==
    /\ st[t] \in {"want", "parked", "reading"}
    /\ Cardinality({u \in Threads : st[u] = "gone"}) = 0
    /\ st' = [st EXCEPT ![t] = "gone"]
    /\ reader' = IF reader = t THEN NoOne ELSE reader
    /\ woken' = [(IF reader = t THEN WakeAll(woken) ELSE woken) EXCEPT ![t] = FALSE]
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, saw, ring, held, replies, aout, broken>>

ServerReads ==
    /\ ring # <<>>
    /\ held' = held \cup {Head(ring)}
    /\ ring' = Tail(ring)
    /\ woken' = WakeRoom(woken)
    /\ UNCHANGED <<left, st, lacks, saw, replies, aout, reader, broken>>

Answer(x) ==
    /\ x \in held
    /\ held' = held \ {x}
    /\ replies' = Append(replies, x)
    /\ UNCHANGED <<left, st, lacks, woken, saw, ring, aout, reader, broken>>

Next ==
    \/ \E t \in Threads : Want(t) \/ Send(t) \/ AskApart(t) \/ Wait(t) \/ Wake(t)
                          \/ Elect(t) \/ Read(t) \/ RoomFirst(t) \/ Leave(t)
    \/ \E a \in AsyncOps : SendAsync(a)
    \/ ServerReads
    \/ \E x \in Threads \cup AsyncOps : Answer(x)

\* The server reads its ring. A sync op is answered once nothing it waits for is
\* missing: HoldsUntil says which op is answered only after another was READ (a
\* relay to a stopped peer); without it, always. Async ops: no fairness.
CONSTANT HoldsUntil      \* a set of pairs <<x, y>>: x is answered only when y has been read
NoHold == {}
\* A thread of the big frames is answered only while a small request is with the server.
Relay  == {<<CHOOSE x \in BigThreads : TRUE, CHOOSE y \in Threads : y \notin BigThreads>>}
Answered     == {replies[i] : i \in 1..Len(replies)}
CanAnswer(x) == \A p \in HoldsUntil : p[1] = x => p[2] \in held \cup Answered

Fair ==
    /\ WF_vars(ServerReads)
    /\ \A t \in Threads :
         /\ WF_vars(CanAnswer(t) /\ Answer(t))
         /\ SF_vars(Send(t))
         /\ WF_vars(AskApart(t)) /\ WF_vars(Wait(t)) /\ WF_vars(Wake(t))
         /\ WF_vars(Elect(t)) /\ WF_vars(Read(t)) /\ WF_vars(RoomFirst(t))

Spec == Init /\ [][Next]_vars /\ Fair

\* A thread that does not wait has nothing left over from its last wait.
Cleared    == \A t \in Threads : /\ st[t] \notin {"parked", "reading"} => lacks[t] = {}
                                 /\ st[t] # "parked" => ~woken[t]
RingHolds  == Sum(ring) <= Cap
PushFits   == ~broken
TagsHold   == TagsUsed <= Tags
\* What is waited for with no thread to notice: a parked waiter whose wake was lost.
SyncProgress == \A t \in Threads : (st[t] = "want") ~> (st[t] \in {"sent", "gone"})
====
