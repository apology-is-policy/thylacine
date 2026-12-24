---- MODULE hypha ----
(***************************************************************************)
(* One direction of a hypha: whole messages in a queue of fixed size, and  *)
(* who is woken when it changes (I-9).                                     *)
(* docs/BROWSER-IPC-DESIGN.md section 4. Offers are specs/mycelium.tla.    *)
(*                                                                         *)
(* What is new against specs/pipe.tla: a pipe's sleeping writers all wait  *)
(* for the same thing, one free byte. Here each waits for room for its own *)
(* message, and a poller waits for room for the largest. So the state in   *)
(* which one waiter can go on and another cannot is ordinary, and a wake   *)
(* given to the wrong one is lost. The rule is the pipe's: every change    *)
(* that could let ANY waiter go on wakes ALL of them, and each looks again *)
(* before it acts.                                                         *)
(*                                                                         *)
(* Modeling decisions:                                                     *)
(*   - Threads have a side. The other direction is the same model with the *)
(*     sides swapped, and shares no state with this one but the closes.    *)
(*   - Look-then-sleep is one step: scheduler.tla and poll.tla own that.   *)
(*   - Leave is a close and a death: the thread gives up its hold on the   *)
(*     end, from sleep too. The last one to leave closes the end. That a   *)
(*     death reaches a sleeper is death_wake.tla's.                        *)
(*   - Shut is a close while calls are still running: the end's last       *)
(*     descriptor closes and its threads, asleep in a call or not, are     *)
(*     still there. Each finds the end closed (EBADF), so each must wake.  *)
(*   - `ret` is what a read returned in this step: 0 is the end, as in the *)
(*     system call, and NONE says that this step was not a read.           *)
(*   - Not modelled: non-blocking calls (they change nothing), the empty   *)
(*     message (never sent), and fairness. A large message can be passed   *)
(*     by small ones for as long as they keep coming, as on a pipe.        *)
(***************************************************************************)
EXTENDS Integers, Sequences, FiniteSets, TLC

CONSTANTS
    Writers, Readers,       \* threads, by the side whose end they hold
    CAP,                    \* bytes in the queue
    MAXMSG,                 \* the largest message
    BUGGY_WAKE_ONE_WRITER,      \* a read wakes one waiting writer
    BUGGY_SHORT_READ_NO_WAKE,   \* only a finished message wakes writers
    BUGGY_WRITE_NO_WAKE,        \* a write wakes nobody
    BUGGY_READER_CLOSE_NO_WAKE, \* the reading end's close wakes nobody
    BUGGY_WRITER_CLOSE_NO_WAKE, \* the writing end's close wakes nobody
    BUGGY_SHUT_OWN_NO_WAKE,     \* a close wakes the other end's threads only
    BUGGY_NO_RECHECK,           \* a woken writer writes without looking
    BUGGY_PARTIAL_WRITE,        \* a message that does not fit is sent in part
    BUGGY_READ_JOINS,           \* a read goes on into the next message
    BUGGY_READ_CUTS,            \* a short read throws the rest away
    BUGGY_EOF_EARLY             \* a close hides what was already sent

NONE == -1
Threads == Writers \cup Readers
ASSUME Writers \cap Readers = {}
\* The largest message is at most half the queue (section 4), so an emptied
\* queue always satisfies a poller.
ASSUME CAP \in Nat /\ MAXMSG \in Nat \ {0} /\ CAP >= 2 * MAXMSG

VARIABLES
    queue,      \* Seq of [by : Writers, left : 1..MAXMSG]
    state,      \* [Threads -> States]
    want,       \* [Writers -> 0..MAXMSG], the message a writer is stuck on
    shut,       \* the sides whose end was closed under their threads
    ret

vars == <<queue, state, want, shut, ret>>
States == {"RUN", "SLEEP", "POLL", "WOKEN", "GONE"}
Symmetry == Permutations(Writers) \cup Permutations(Readers)

RECURSIVE Bytes(_)
Bytes(q) == IF q = <<>> THEN 0 ELSE Head(q).left + Bytes(Tail(q))
Free == CAP - Bytes(queue)

Has(side, st) == \E t \in side : st[t] # "GONE"
Open(side) == side \notin shut /\ Has(side, state)
Asleep(side, st) == {t \in side : st[t] \in {"SLEEP", "POLL"}}
WakeAll(side, st) == [t \in Threads |-> IF t \in Asleep(side, st) THEN "WOKEN" ELSE st[t]]
Awake(t) == state[t] \in {"RUN", "WOKEN"}

\* What each waiter waits for. A call on a closed end has its answer too.
CanRead == queue # <<>> \/ ~Open(Writers) \/ Readers \in shut
CanWrite(n) == Free >= n \/ ~Open(Readers) \/ Writers \in shut

Init ==
    /\ queue = <<>>
    /\ state = [t \in Threads |-> "RUN"]
    /\ want = [w \in Writers |-> 0]
    /\ shut = {}
    /\ ret = NONE

------------------------------------------------------------------------------
\* The writing side. A woken writer still has its message in hand.
Sizes(w) == IF want[w] = 0 THEN 1..MAXMSG ELSE {want[w]}

Write(w, n) ==
    LET fits == Free >= n
        blind == BUGGY_NO_RECHECK /\ state[w] = "WOKEN" /\ want[w] # 0
        part == BUGGY_PARTIAL_WRITE /\ Free > 0
        sent == IF fits \/ blind THEN n ELSE Free
        st == [state EXCEPT ![w] = "RUN"] IN
    /\ Awake(w) /\ n \in Sizes(w) /\ Writers \notin shut
    /\ Open(Readers)
    /\ fits \/ blind \/ part
    /\ queue' = Append(queue, [by |-> w, left |-> sent])
    /\ state' = IF BUGGY_WRITE_NO_WAKE THEN st ELSE WakeAll(Readers, st)
    /\ want' = [want EXCEPT ![w] = 0]
    /\ ret' = NONE
    /\ UNCHANGED shut

WriteSleep(w, n) ==
    /\ Awake(w) /\ n \in Sizes(w)
    /\ ~CanWrite(n)
    /\ state' = [state EXCEPT ![w] = "SLEEP"]
    /\ want' = [want EXCEPT ![w] = n]
    /\ ret' = NONE
    /\ UNCHANGED <<queue, shut>>

\* EPIPE, or EBADF: nothing is sent, and the writer is done with its message.
WriteRefused(w) ==
    /\ Awake(w)
    /\ ~Open(Readers) \/ Writers \in shut
    /\ state' = [state EXCEPT ![w] = "RUN"]
    /\ want' = [want EXCEPT ![w] = 0]
    /\ ret' = NONE
    /\ UNCHANGED <<queue, shut>>

\* A poll for "writable" sleeps until the largest message would fit. A poller
\* that was woken is awake with nothing in hand, like any other thread.
PollWritable(w) ==
    /\ Awake(w) /\ want[w] = 0
    /\ ~CanWrite(MAXMSG)
    /\ state' = [state EXCEPT ![w] = "POLL"]
    /\ ret' = NONE
    /\ UNCHANGED <<queue, want, shut>>

------------------------------------------------------------------------------
\* The reading side: at most one message; a short read leaves the rest.
AfterRead(b) ==
    LET h == Head(queue) IN
    IF b >= h.left
    THEN IF BUGGY_READ_JOINS /\ Len(queue) > 1 /\ b > h.left
         THEN LET k == queue[2]
                  more == b - h.left
              IN IF more >= k.left THEN SubSeq(queue, 3, Len(queue))
                 ELSE <<[k EXCEPT !.left = @ - more]>> \o SubSeq(queue, 3, Len(queue))
         ELSE Tail(queue)
    ELSE IF BUGGY_READ_CUTS THEN Tail(queue)
         ELSE <<[h EXCEPT !.left = @ - b]>> \o Tail(queue)

Read(r, b) ==
    LET q == AfterRead(b)
        st == [state EXCEPT ![r] = "RUN"]
        cut == b < Head(queue).left IN
    /\ Awake(r) /\ queue # <<>>
    /\ ~(BUGGY_EOF_EARLY /\ ~Open(Writers))
    /\ queue' = q
    /\ ret' = IF cut THEN b ELSE IF BUGGY_READ_JOINS THEN Bytes(queue) - Bytes(q) ELSE Head(queue).left
    /\ \/ BUGGY_SHORT_READ_NO_WAKE /\ cut /\ state' = st
       \/ ~(BUGGY_SHORT_READ_NO_WAKE /\ cut) /\ ~BUGGY_WAKE_ONE_WRITER /\ state' = WakeAll(Writers, st)
       \/ /\ BUGGY_WAKE_ONE_WRITER
          /\ IF Asleep(Writers, st) = {} THEN state' = st
             ELSE \E w \in Asleep(Writers, st) : state' = [st EXCEPT ![w] = "WOKEN"]
    /\ UNCHANGED <<want, shut>>

ReadEnd(r) ==
    /\ Awake(r) /\ Readers \notin shut
    /\ ~Open(Writers)
    /\ queue = <<>> \/ BUGGY_EOF_EARLY
    /\ state' = [state EXCEPT ![r] = "RUN"]
    /\ ret' = 0
    /\ UNCHANGED <<queue, want, shut>>

\* EBADF: not the end of the messages, so not 0.
ReadRefused(r) ==
    /\ Awake(r) /\ Readers \in shut
    /\ state' = [state EXCEPT ![r] = "RUN"]
    /\ ret' = NONE
    /\ UNCHANGED <<queue, want, shut>>

ReadSleep(r) ==
    /\ Awake(r)
    /\ ~CanRead
    /\ state' = [state EXCEPT ![r] = "SLEEP"]
    /\ ret' = NONE
    /\ UNCHANGED <<queue, want, shut>>

------------------------------------------------------------------------------
\* A thread gives up its end, awake or asleep. The last one closes it, which
\* wakes everybody on the other side; a closed reading end drops the queue.
Leave(t) ==
    LET mine == IF t \in Writers THEN Writers ELSE Readers
        theirs == Threads \ mine
        st == [state EXCEPT ![t] = "GONE"]
        last == Open(mine) /\ ~Has(mine, st)
        quiet == IF t \in Writers THEN BUGGY_WRITER_CLOSE_NO_WAKE ELSE BUGGY_READER_CLOSE_NO_WAKE IN
    /\ state[t] # "GONE"
    /\ state' = IF last /\ ~quiet THEN WakeAll(theirs, st) ELSE st
    /\ queue' = IF last /\ t \in Readers THEN <<>> ELSE queue
    /\ want' = IF t \in Writers THEN [want EXCEPT ![t] = 0] ELSE want
    /\ ret' = NONE
    /\ UNCHANGED shut

\* The end's last descriptor closes with calls still running in it. Everybody
\* wakes, on both sides.
Shut(side) ==
    /\ Open(side)
    /\ shut' = shut \cup {side}
    /\ state' = WakeAll(IF BUGGY_SHUT_OWN_NO_WAKE THEN Threads \ side ELSE Threads, state)
    /\ queue' = IF side = Readers THEN <<>> ELSE queue
    /\ ret' = NONE
    /\ UNCHANGED want

Next ==
    \/ \E w \in Writers : \/ \E n \in 1..MAXMSG : Write(w, n) \/ WriteSleep(w, n)
                          \/ WriteRefused(w) \/ PollWritable(w)
    \/ \E r \in Readers : (\E b \in 1..MAXMSG : Read(r, b)) \/ ReadEnd(r) \/ ReadSleep(r)
                          \/ ReadRefused(r)
    \/ \E t \in Threads : Leave(t)
    \/ \E side \in {Writers, Readers} : Shut(side)

Spec == Init /\ [][Next]_vars

------------------------------------------------------------------------------
TypeOk ==
    /\ queue \in Seq([by : Writers, left : 1..MAXMSG])
    /\ state \in [Threads -> States]
    /\ want \in [Writers -> 0..MAXMSG]
    /\ shut \subseteq {Writers, Readers}
    /\ ret \in NONE..MAXMSG

\* I-9: nobody sleeps while what it waits for is there.
NoStuckReader == \A r \in Readers : state[r] = "SLEEP" => ~CanRead
NoStuckWriter == \A w \in Writers : state[w] = "SLEEP" => ~CanWrite(want[w])
NoStuckPoller == \A w \in Writers : state[w] = "POLL" => ~CanWrite(MAXMSG)

WithinQueue == Bytes(queue) <= CAP

\* Not a law: a run that violates it proves that a writer did sleep on a large
\* message while a smaller one had room, which is what is new here.
NeverMixed == \A v, w \in Writers :
    state[v] = "SLEEP" /\ state[w] = "WOKEN" /\ want[w] # 0 => ~(want[w] <= Free /\ Free < want[v])

\* Action properties. A message enters whole, at the back, or not at all.
WholeOrNothing ==
    [][Len(queue') > Len(queue) =>
          /\ SubSeq(queue', 1, Len(queue)) = queue
          /\ Len(queue') = Len(queue) + 1
          /\ LET m == queue'[Len(queue')] IN want[m.by] \in {0, m.left}]_vars

\* A read takes from the first message only, and returns all that it took.
OneMessagePerRead ==
    [][ret' > 0 =>
          /\ Bytes(queue) - Bytes(queue') = ret'
          /\ \/ queue' = Tail(queue)
             \/ Len(queue') = Len(queue) /\ Tail(queue') = Tail(queue)]_vars

\* Nothing but a read, or the reading end's close, takes bytes out.
OnlyReadsTake == [][Bytes(queue') < Bytes(queue) => ret' > 0 \/ ~Open(Readers)']_vars

\* 0 means that everything was read and nobody is left to write.
ZeroIsTheEnd == [][ret' = 0 => queue = <<>> /\ ~Open(Writers)]_vars
====
