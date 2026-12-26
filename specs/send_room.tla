---- MODULE send_room ----
(***************************************************************************)
(* The 9P client's send: a request waits for a tag and for room in the     *)
(* ring to the server BEFORE it is built (ARCH 21.13). Build and push are  *)
(* one step, in the hold of the client's lock that saw both, so no built   *)
(* frame is ever off the wire while the lock is free, and nothing has to   *)
(* keep a copy of one.                                                     *)
(*                                                                         *)
(* One session. Threads send sync ops, small frames (1 unit) or big ones   *)
(* (Big units), Sends times each: they compete for the ring, and those     *)
(* that never stop (Endless) can keep another out for ever (accepted, ARCH *)
(* 21.13 part 7; send_room_tight).  Async ops (small) go at once or not,   *)
(* and the server may defer their replies for ever. The server reads the   *)
(* ring in order; what it has read it answers when it likes, sync ops in   *)
(* the end, and it may write the answer of an op in Parts in two parts.    *)
(* One thread at a time is the reader.                                     *)
(*                                                                         *)
(* A note may interrupt a sync op of a thread in Noted: the thread sends a *)
(* Tflush (1 unit) and waits for the Rflush, or for the op's own answer if *)
(* that comes before the Tflush is on the wire. It waits for room for the  *)
(* Tflush as any sender does, but holding its op's tag. The server need    *)
(* never answer an op in HeldBack; it answers a Tflush, and forgets the op.*)
(*                                                                         *)
(* A waiter samples what it lacks and then either parks or, with no reader *)
(* elected, takes the role. What wakes it:                                 *)
(*   - a freed tag, or a reader leaving: every parked waiter (progress);   *)
(*   - room freed in the ring, those that lack room (their hook on the     *)
(*     room list, filed with the sample).                                  *)
(* A waiter that has the reader's role waits for a reply and for what it   *)
(* lacks: room, or, with no lack of room, progress, which can make none    *)
(* (audit rounds 25 and 26). It reads only what is there. A frame that a   *)
(* server has begun stays with the client until the rest comes, whoever    *)
(* reads it.                                                               *)
(*                                                                         *)
(* Buggy cfgs:                                                             *)
(*   BUGGY_ASK_APART   -- the tag and the room are asked in two holds and  *)
(*                        the first is not asked again -> PushFits fails.  *)
(*   BUGGY_REPLY_ONLY  -- a waiter that lacks room wakes on replies alone  *)
(*                        (the form before vote M65) -> SyncProgress fails *)
(*                        when the server reads and holds its replies.     *)
(*   BUGGY_PUMP_BLOCKS -- the reader that lacks room blocks in recv        *)
(*                        -> SyncProgress fails the same way.              *)
(*   BUGGY_TO_THE_END  -- the reader that lacks room and finds the first   *)
(*                        part of a reply blocks in recv for the rest      *)
(*                        -> SyncProgress fails when the rest comes only   *)
(*                        after this thread's own request.                 *)
(*   BUGGY_READER_DEAF -- what another thread gives back with no reply     *)
(*                        wakes the parked alone -> SyncProgress fails.    *)
(*   BUGGY_FLUSH_DEAF  -- the wait for a Tflush's room wakes on replies    *)
(*                        alone -> FlushProgress fails.                    *)
(*                                                                         *)
(* lacks and woken say something only while their thread waits, and are    *)
(* cleared after, so that states which differ in nothing are one.          *)
(*                                                                         *)
(* Abstractions: tags are counted, not named (9p_client.tla: I-10); the    *)
(* share rules and memory are tag_pool.tla's; fid slots fid_table.tla's.   *)
(* A Tflush's tag is not counted: ops never hold more than their share, so *)
(* one is always there (tag_pool.tla). What a thread gives back with no    *)
(* reply is a fid slot in the code (a mkdir's, whose Tmkdir failed); here  *)
(* it is a tag (Kept), the only thing a waiter of this model can lack that *)
(* another thread holds. A thread that is stopped or dies while it waits   *)
(* to send holds nothing and is one that never comes back (Leave); one     *)
(* that waits to flush keeps its op's tag until the answer comes ("lost"). *)
(* A dying thread's Tflush is sent if it fits and given up if not, as an   *)
(* async op is. An op whose Tflush is on the wire ends with the Rflush     *)
(* here; its thread may return on the op's answer, but the tag is free     *)
(* only then. A server that begins a reply it will end only after another  *)
(* request must leave the client a tag for that one (Tags in               *)
(* send_room_torn): replies come in order, so none behind it frees one.    *)
(***************************************************************************)
EXTENDS Naturals, Sequences, FiniteSets, TLC

CONSTANTS Threads, BigThreads, AsyncOps, Sends, Endless, Cap, Big, Tags, AsyncTags,
          Parts, Noted, HeldBack, Kept,
          BUGGY_ASK_APART, BUGGY_REPLY_ONLY, BUGGY_PUMP_BLOCKS,
          BUGGY_TO_THE_END, BUGGY_READER_DEAF, BUGGY_FLUSH_DEAF

ASSUME BigThreads \subseteq Threads /\ Big <= Cap /\ AsyncTags < Tags
ASSUME Parts \subseteq (Threads \cup AsyncOps) /\ Noted \subseteq Threads
ASSUME HeldBack \subseteq Noted /\ Parts \cap HeldBack = {} /\ Kept \in {0, 1}

NoOne   == "none"
F(t)    == <<"flush", t>>            \* the Tflush for t's op, and its Rflush
Flushes == {F(t) : t \in Noted}
Frames  == Threads \cup AsyncOps \cup Flushes

VARIABLES
    st,       \* thread: "idle" "want" "parked" "reading" "sent" "gone", and with an
              \* interrupted op "fwant" "fparked" "freading" "flushed" "lost"
    lacks,    \* thread: what its last sample lacked, a subset of {"tag","room"}
    woken,    \* thread: its wait was ended
    saw,      \* thread: BUGGY_ASK_APART: a tag and room were seen, each once
    ring,     \* the frames in the ring, in order: threads, async ops, flushes
    held,     \* requests the server has read and not answered
    replies,  \* answers in the ring back, in order
    part,     \* the last of them lacks its second part
    kept,     \* tags that another thread holds and gives back with no reply
    aout,     \* async ops with a tag
    reader,   \* the thread with the reader's role, or NoOne
    broken,   \* a push that did not fit
    left      \* how often a thread, or an async op, is still sent (Endless: not counted)

vars == <<st, lacks, woken, saw, ring, held, replies, part, kept, aout, reader, broken, left>>

Size(x)  == IF x \in BigThreads THEN Big ELSE 1
RECURSIVE Sum(_)
Sum(s)   == IF s = <<>> THEN 0 ELSE Size(Head(s)) + Sum(Tail(s))
Free     == Cap - Sum(ring)
FWait    == {"fwant", "fparked", "freading"}
Parked   == {"parked", "fparked"}
Reading  == {"reading", "freading"}
Out      == {t \in Threads : st[t] \in {"sent", "flushed", "lost"} \cup FWait}
TagsUsed == Cardinality(Out) + Cardinality(aout) + kept
TagFree  == TagsUsed < Tags
Fits(x)  == Size(x) <= Free
\* What the thread waits to send, and what it lacks for it.
Ask(t)     == IF st[t] \in FWait THEN F(t) ELSE t
Missing(t) == (IF TagFree \/ st[t] \in FWait THEN {} ELSE {"tag"})
              \cup (IF Fits(Ask(t)) THEN {} ELSE {"room"})
\* The state in which it asks again.
Again(t)   == IF st[t] \in FWait THEN "fwant" ELSE "want"
\* A whole reply is there to be read.
Whole      == Len(replies) > 1 \/ (Len(replies) = 1 /\ ~part)

TypeOK ==
    /\ st \in [Threads -> {"idle", "want", "parked", "reading", "sent", "gone",
                          "flushed", "lost"} \cup FWait]
    /\ lacks \in [Threads -> SUBSET {"tag", "room"}]
    /\ woken \in [Threads -> BOOLEAN]
    /\ saw \in [Threads -> SUBSET {"tag", "room"}]
    /\ held \subseteq Frames
    /\ replies \in Seq(Frames)
    /\ part \in BOOLEAN /\ (part => replies # <<>>)
    /\ kept \in 0..Kept
    /\ aout \subseteq AsyncOps
    /\ reader \in Threads \cup {NoOne}
    /\ broken \in BOOLEAN
    /\ left \in [Threads \cup AsyncOps -> 0..Sends]

Init ==
    /\ st = [t \in Threads |-> "idle"]
    /\ lacks = [t \in Threads |-> {}]
    /\ woken = [t \in Threads |-> FALSE]
    /\ saw = [t \in Threads |-> {}]
    /\ ring = <<>> /\ held = {} /\ replies = <<>> /\ part = FALSE /\ aout = {}
    /\ kept = Kept
    /\ reader = NoOne /\ broken = FALSE
    /\ left = [x \in Threads \cup AsyncOps |-> Sends]

\* The reader's role given up, or a tag freed by the reader: the parked wake.
WakeAll(w) == [t \in Threads |-> w[t] \/ st[t] \in Parked]
\* Progress that another thread made: the parked, and a reader that has room.
WakeGiven(w) == [t \in Threads |->
    w[t] \/ st[t] \in Parked
         \/ (~BUGGY_READER_DEAF /\ st[t] \in Reading /\ "room" \notin lacks[t])]
\* Room: the hook of each parked waiter that lacked room at its sample. (That of
\* the waiter that reads is RoomFirst.)
WakeRoom(w) == [t \in Threads |->
    w[t] \/ (~BUGGY_REPLY_ONLY /\ st[t] \in Parked /\ "room" \in lacks[t])]

Spend(x) == left[x] > 0 /\ left' = IF x \in Endless THEN left ELSE [left EXCEPT ![x] = @ - 1]

Want(t) ==
    /\ st[t] = "idle" /\ Spend(t)
    /\ st' = [st EXCEPT ![t] = "want"]
    /\ saw' = [saw EXCEPT ![t] = {}]
    /\ UNCHANGED <<lacks, woken, ring, held, replies, part, kept, aout, reader, broken>>

\* The send: both seen in this hold, then built and pushed in it. A Tflush lacks
\* room alone.
Send(t) ==
    /\ st[t] \in {"want", "fwant"}
    /\ IF BUGGY_ASK_APART /\ st[t] = "want" THEN saw[t] = {"tag", "room"} ELSE Missing(t) = {}
    /\ IF Fits(Ask(t)) THEN ring' = Append(ring, Ask(t)) /\ broken' = broken
                       ELSE ring' = ring /\ broken' = TRUE
    /\ st' = [st EXCEPT ![t] = IF @ = "want" THEN "sent" ELSE "flushed"]
    /\ saw' = [saw EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, lacks, woken, held, replies, part, kept, aout, reader>>

AskApart(t) ==
    /\ BUGGY_ASK_APART /\ st[t] = "want"
    /\ \E r \in {"tag", "room"} : r \notin saw[t] /\ r \notin Missing(t)
                                  /\ saw' = [saw EXCEPT ![t] = @ \cup {r}]
    /\ UNCHANGED <<left, st, lacks, woken, ring, held, replies, part, kept, aout, reader, broken>>

\* Something is missing: park behind a reader, or take the role.
Wait(t) ==
    /\ st[t] \in {"want", "fwant"} /\ Missing(t) # {}
    /\ lacks' = [lacks EXCEPT ![t] =
                    IF BUGGY_FLUSH_DEAF /\ st[t] = "fwant" THEN {} ELSE Missing(t)]
    /\ woken' = [woken EXCEPT ![t] = FALSE]
    /\ IF reader = NoOne
         THEN /\ reader' = t
              /\ st' = [st EXCEPT ![t] = IF @ = "want" THEN "reading" ELSE "freading"]
         ELSE /\ reader' = reader
              /\ st' = [st EXCEPT ![t] = IF @ = "want" THEN "parked" ELSE "fparked"]
    /\ UNCHANGED <<left, saw, ring, held, replies, part, kept, aout, broken>>

\* A waiter whose wait was ended asks again; one that reads gives the role up.
Wake(t) ==
    /\ st[t] \in Parked \cup Reading /\ woken[t]
    /\ st' = [st EXCEPT ![t] = Again(t)]
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ reader' = IF reader = t THEN NoOne ELSE reader
    /\ woken' = [(IF reader = t THEN WakeAll(woken) ELSE woken) EXCEPT ![t] = FALSE]
    /\ UNCHANGED <<left, saw, ring, held, replies, part, kept, aout, broken>>

\* An op's own waiter reads when there is no reader.
Elect(t) ==
    /\ st[t] \in {"sent", "flushed"} /\ reader = NoOne
    /\ reader' = t
    /\ UNCHANGED <<left, st, lacks, woken, saw, ring, held, replies, part, kept, aout, broken>>

\* What a reply r makes of thread u's state.
Answers(r, u) ==
    IF r = F(u) THEN "idle"
    ELSE IF r # u THEN st[u]
    ELSE IF st[u] = "flushed" THEN "flushed"      \* the tag is free at the Rflush
    ELSE IF st[u] = "lost" THEN "gone"
    ELSE "idle"

\* The reader reads the first reply and applies it: its tag is free. It gives
\* the role up and tells the others (a sync op's waiter reads on until its own).
Read(t) ==
    /\ reader = t /\ Whole
    /\ LET r == Head(replies)
           s == [u \in Threads |-> IF u = t /\ st[t] \in Reading /\ Answers(r, t) = st[t]
                                   THEN Again(t) ELSE Answers(r, u)]
       IN /\ replies' = Tail(replies)
          /\ aout' = aout \ {r}
          /\ st' = s
          /\ reader' = IF s[t] \in {"sent", "flushed"} THEN t ELSE NoOne
          /\ woken' = [u \in Threads |-> s[u] \in Parked]
          /\ lacks' = [u \in Threads |-> IF s[u] \in Parked THEN lacks[u] ELSE {}]
    /\ UNCHANGED <<left, saw, ring, held, part, kept, broken>>

\* A reader that lacked room stops waiting for a reply when there is room.
RoomFirst(t) ==
    /\ reader = t /\ st[t] \in Reading /\ "room" \in lacks[t]
    /\ ~BUGGY_PUMP_BLOCKS /\ ~BUGGY_REPLY_ONLY
    /\ ~(BUGGY_TO_THE_END /\ replies # <<>>)
    /\ Fits(Ask(t))
    /\ st' = [st EXCEPT ![t] = Again(t)]
    /\ reader' = NoOne
    /\ woken' = [WakeAll(woken) EXCEPT ![t] = FALSE]
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, saw, ring, held, replies, part, kept, aout, broken>>

\* Async: at once or not at all; at most AsyncTags of them.
SendAsync(a) ==
    /\ a \notin aout /\ TagFree /\ Cardinality(aout) < AsyncTags /\ Fits(a)
    /\ Spend(a)
    /\ aout' = aout \cup {a}
    /\ ring' = Append(ring, a)
    /\ UNCHANGED <<st, lacks, woken, saw, held, replies, part, kept, reader, broken>>

\* A note interrupts an op that is with the server; its thread, if it is the
\* reader, gives the role up.
Note(t) ==
    /\ t \in Noted /\ st[t] = "sent"
    /\ st' = [st EXCEPT ![t] = "fwant"]
    /\ reader' = IF reader = t THEN NoOne ELSE reader
    /\ woken' = IF reader = t THEN WakeAll(woken) ELSE woken
    /\ UNCHANGED <<left, lacks, saw, ring, held, replies, part, kept, aout, broken>>

\* Another thread gives a tag back that no reply freed.
Give ==
    /\ kept > 0
    /\ kept' = kept - 1
    /\ woken' = WakeGiven(woken)
    /\ UNCHANGED <<left, st, lacks, saw, ring, held, replies, part, aout, reader, broken>>

\* A waiter is stopped for good or dies: it holds nothing, or the tag of the op
\* it was about to flush. As reader it gives the role up.
Leave(t) ==
    /\ st[t] \in {"want", "parked", "reading"} \cup FWait
    /\ Cardinality({u \in Threads : st[u] \in {"gone", "lost"}}) = 0
    /\ st' = [st EXCEPT ![t] = IF @ \in FWait THEN "lost" ELSE "gone"]
    /\ reader' = IF reader = t THEN NoOne ELSE reader
    /\ woken' = [(IF reader = t THEN WakeAll(woken) ELSE woken) EXCEPT ![t] = FALSE]
    /\ lacks' = [lacks EXCEPT ![t] = {}]
    /\ saw' = [saw EXCEPT ![t] = {}]
    /\ UNCHANGED <<left, ring, held, replies, part, kept, aout, broken>>

ServerReads ==
    /\ ring # <<>>
    /\ held' = held \cup {Head(ring)}
    /\ ring' = Tail(ring)
    /\ woken' = WakeRoom(woken)
    /\ UNCHANGED <<left, st, lacks, saw, replies, part, kept, aout, reader, broken>>

\* What the server has no more to answer once it answered x: an Rflush ends the
\* op it is for, whatever became of that.
Ends(x) == {x} \cup {t \in Noted : x = F(t)}
Begin(x, p) ==
    /\ x \in held /\ ~part
    /\ held' = held \ Ends(x)
    /\ replies' = Append(replies, x)
    /\ part' = p
    /\ UNCHANGED <<left, st, lacks, woken, saw, ring, kept, aout, reader, broken>>
Answer(x)     == Begin(x, FALSE)
AnswerHalf(x) == x \in Parts /\ Begin(x, TRUE)
AnswerRest ==
    /\ part
    /\ part' = FALSE
    /\ UNCHANGED <<left, st, lacks, woken, saw, ring, held, replies, kept, aout, reader, broken>>

Next ==
    \/ \E t \in Threads : Want(t) \/ Send(t) \/ AskApart(t) \/ Wait(t) \/ Wake(t)
                          \/ Elect(t) \/ Read(t) \/ RoomFirst(t) \/ Note(t) \/ Leave(t)
    \/ \E a \in AsyncOps : SendAsync(a)
    \/ Give \/ ServerReads \/ AnswerRest
    \/ \E x \in Frames : Answer(x) \/ AnswerHalf(x)

\* The server reads its ring. A sync op is answered once nothing it waits for is
\* missing: HoldsUntil says which op is answered only after another was READ (a
\* relay to a stopped peer); without it, always, but for the ops in HeldBack. A
\* reply that was begun is ended under the same rule, an async op's too. Async
\* ops else: no fairness.
CONSTANT HoldsUntil      \* a set of pairs <<x, y>>: x is answered only when y has been read
NoHold == {}
\* A thread of the big frames is answered only while a small request is with the server.
Relay  == {<<CHOOSE x \in BigThreads : TRUE, CHOOSE y \in Threads : y \notin BigThreads>>}
Answered     == {replies[i] : i \in 1..Len(replies)}
CanAnswer(x) == \A p \in HoldsUntil : p[1] = x => p[2] \in held \cup Answered

\* What a thread does by itself, but for the send. In each of its states every one
\* of these that is enabled leads out of it (or, for an op's own reader, takes one
\* reply), so one condition over all is as strong as one each.
Step(t) == AskApart(t) \/ Wait(t) \/ Wake(t) \/ Elect(t) \/ Read(t) \/ RoomFirst(t)

Fair ==
    /\ WF_vars(ServerReads)
    /\ WF_vars(Give)
    /\ WF_vars(part /\ CanAnswer(replies[Len(replies)]) /\ AnswerRest)
    /\ \A t \in Noted : WF_vars(Answer(F(t)))
    /\ \A t \in Threads \ HeldBack : WF_vars(CanAnswer(t) /\ Answer(t))
    /\ \A t \in Threads : SF_vars(Send(t)) /\ WF_vars(Step(t))

Spec == Init /\ [][Next]_vars /\ Fair

\* A thread that does not wait has nothing left over from its last wait.
Cleared    == \A t \in Threads : st[t] \notin Parked \cup Reading => lacks[t] = {} /\ ~woken[t]
RingHolds  == Sum(ring) <= Cap
PushFits   == ~broken
TagsHold   == TagsUsed <= Tags
\* What is waited for with no thread to notice: a parked waiter whose wake was lost.
SyncProgress == \A t \in Threads : (st[t] = "want") ~> (st[t] \in {"sent", "gone"})
\* An interrupted op's Tflush goes, or its own answer came, or its thread left.
FlushProgress == \A t \in Noted : (st[t] = "fwant") ~> (st[t] \notin FWait)
====
