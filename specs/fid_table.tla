---- MODULE fid_table ----
(***************************************************************************)
(* The 9P client's fid table: why a walk that finds no free slot ends with *)
(* a slot, with ENFILE or with ENOMEM, and why each refusal is true (ARCH  *)
(* 21.12, dec-2026-11-25-fid-table; the shared table, votes M76/M77).      *)
(*                                                                         *)
(* One session. Its table grows on demand, Chunk slots at a time, up to    *)
(* Cap, and never shrinks; alloc is the slots allocated so far. A slot is  *)
(* BOUND (a fid the server holds) or RESERVED by a request that may leave  *)
(* a fid bound when it ends: a walk naming a new fid, and a Tclunk until   *)
(* its Rclunk is read (FID-LIFECYCLE section 9). The build reserves the    *)
(* slot before the push, so a reservation is STAGED (its frame off the     *)
(* wire: the sender stopped or back-pressured between the two) or ON THE   *)
(* WIRE. A staged request is owed no reply; killed there, it is taken back *)
(* with no frame. A close sends its Tclunk and does not wait (FID-LIFECYCLE*)
(* 3.1), or hands its fid to the kernel (the dir-fid cache, the image      *)
(* cache): PARKED, still bound, charged to nobody. A Tclunk taken back     *)
(* before its push leaves the fid bound and QUEUED to the closer kthread,  *)
(* which sends it -- or, when the queue entry cannot be allocated, LEAKED: *)
(* bound until the session ends, reported. Replies are read only           *)
(* by a thread waiting in the client for a frame (ARCH 21.10, the elected  *)
(* reader): a sync walk on the wire, a sync op on a fid already bound, and *)
(* a walk waiting for a slot, which elects itself reader and blocks in the *)
(* transport until a frame arrives ("recv").                               *)
(*                                                                         *)
(* A walker's LIMIT is Cap, or Cap - Reserve unless its Proc is exempt     *)
(* (proc_resource_exempt): the last Reserve slots are the TCB's.           *)
(*                                                                         *)
(* The rules, each with a buggy cfg that removes it:                       *)
(*                                                                         *)
(*   Wait -- a walk with no free slot waits while any slot is reserved,    *)
(*           and reads while it waits.                                     *)
(*           BUGGY_REFUSE_AT_ONCE: the kernel before FT-2 -- the walk      *)
(*           fails EIO whenever it finds no slot and reads nothing.        *)
(*           BUGGY_WAIT_NO_READ: the walk waits but never reads, so it     *)
(*           waits on Rclunks nobody reads.                                *)
(*   Read only what is owed -- the waiter reads only while some            *)
(*           reservation is on the wire; with every one staged it parks,   *)
(*           and a push or a take-back wakes it (FT-2 audit F1).           *)
(*           BUGGY_PUMP_STAGED: it reads whenever a slot is reserved, so   *)
(*           it blocks in the transport for a frame that a take-back never *)
(*           sends.                                                        *)
(*   Grow -- every allocated slot in use, under the walker's limit: a      *)
(*           chunk is allocated at the reservation. One that cannot be had *)
(*           with no reply owed and nothing to reclaim is ENOMEM.          *)
(*           BUGGY_ENOMEM_WHILE_OWED: ENOMEM though a reply is owed, which *)
(*           would free a slot or bind one without memory.                 *)
(*   Reclaim -- before a wait or refusal, a walker drops every parked fid  *)
(*           (one pass): their Tclunks go on the wire, so the slots are    *)
(*           owed and the wait reads the Rclunks that free them. A fid     *)
(*           queued to the closer is owed already: the walker waits for    *)
(*           the closer's push, as for a staged reservation.               *)
(*           BUGGY_NO_RECLAIM: ENFILE while the kernel parks or queues a   *)
(*           fid it will give back.                                        *)
(*   Reserve -- a walk from a Proc that is not exempt takes no slot past   *)
(*           Cap - Reserve.                                                *)
(*           BUGGY_NO_RESERVE: such a walk may take the reserve.           *)
(*   The reserve boundary -- a walk from a Proc that is not exempt, with   *)
(*           Cap - Reserve slots in use, waits only for replies owed to    *)
(*           requests of Procs that are not exempt (each reservation       *)
(*           carries its Proc's class; a reclaim's Tclunks are its         *)
(*           walker's) and needs one reclaim pass while it waits, its own  *)
(*           or another walk's. Exempt traffic that never pauses cannot    *)
(*           hold it there.                                                *)
(*           BUGGY_WAIT_ON_TCB: the rule at the cap applies at the         *)
(*           boundary too -- wait while any reply is owed, reclaim again   *)
(*           whatever is parked -- and two exempt walks that overlap       *)
(*           forever hold the walk forever.                                *)
(*   ENFILE -- with every slot up to the walker's limit bound, nothing     *)
(*           owed, parked or queued, the walk fails at once; at the        *)
(*           reserve boundary, once nothing is owed to a request of a Proc *)
(*           that is not exempt, nothing is queued for one, and the walk   *)
(*           has seen a reclaim pass (or nothing is parked).               *)
(*                                                                         *)
(* WalkProgress is the liveness claim: a walk that wants a slot gets one,  *)
(* is refused ENFILE or ENOMEM, or is killed. Truthful is the safety       *)
(* claim on the refusals: ENFILE only at the walker's limit with nothing   *)
(* owed, parked or queued -- at the reserve boundary, nothing owed to or   *)
(* queued for a Proc that is not exempt and a reclaim pass seen -- and     *)
(* ENOMEM only with nothing owed, parked or queued. ReserveHolds: the      *)
(* slots held by Procs that are not exempt never pass Cap - Reserve.       *)
(* (BUGGY_REFUSE_AT_ONCE's shortest lasso is one EIO answer given while a  *)
(* slot was owed, then idling; the measured wedge -- every later walk EIO  *)
(* too -- is the same step repeated.)                                      *)
(*                                                                         *)
(* Abstractions, said so a green reads no larger:                          *)
(*   - Slots are counted, not named: 9p_client.tla owns fid identity       *)
(*     (I-11) and tag_pool.tla the tags a request also needs. Recycled fid *)
(*     numbers are 9p_client.tla's (NumberExclusive).                      *)
(*   - The per-Proc share (EMFILE) and the account's count are outside:    *)
(*     the share refuses at once, before the table is read, and is         *)
(*     uncharged at the Tclunk build, so no wait here depends on it.       *)
(*   - A chunk's size does not change the logic; the cfgs use Chunk = 1 so *)
(*     a small Cap still reaches growth, the limit and the reserve. A      *)
(*     chunk that cannot be allocated is a Grow step not taken: TLC tries  *)
(*     every interleaving of growth with waiting and refusing.             *)
(*   - A reclaimed fid's Tclunk reaches the wire in the reclaim's step;    *)
(*     one back-pressured would be a staged reservation, which the wait    *)
(*     already handles, because a walker that waits beside another's pass  *)
(*     keeps Take and Recv. A parked fid reused by a later walk (a cache   *)
(*     hit) only lowers parked: not modelled.                              *)
(*   - The server answers what reaches it (fairly). A server that answers  *)
(*     nothing holds every op on its session regardless.                   *)
(*   - A reader reads every reply on the wire in order, so a reply is read *)
(*     if readers are active infinitely often (strong fairness on reads).  *)
(*   - A sender stopped after its build is eventually resumed or killed    *)
(*     (weak fairness on push-or-take-back). One stopped forever holds its *)
(*     slot forever, and a waiter waits for it, killably.                  *)
(*   - Strong fairness on a waiter's exits (Take, Refuse, NoMem: each one  *)
(*     ends the wait, so one condition over the three is as strong as one  *)
(*     each for WalkProgress): the code has no queue, and under steady     *)
(*     contention one waiter can lose every race to walkers that find a    *)
(*     slot free (the tag wait shares this, ARCH 21.11). Weak fairness on  *)
(*     Grow and Reclaim: leaving a state where the waiter could grow       *)
(*     passes through one where it can take a slot, and a reclaimed fid's  *)
(*     Rclunk, once read, frees a slot or leaves it at its limit with      *)
(*     nothing owed (or, at the reserve boundary, nothing owed to its      *)
(*     class), where it can refuse; so neither is enabled on and off       *)
(*     forever with no exit enabled. One strong-fairness condition per     *)
(*     action made TLC's tableau too large to build (each is a disjunction *)
(*     it multiplies out: 25 of them exhausted a 2.5 GB heap).             *)
(*   - A debugger stop parks a WAITER holding nothing and reading nothing  *)
(*     (ARCH 21.11 part 3); a stopped waiter is one that has not begun.    *)
(*     A stopped SENDER is the staged state above.                         *)
(*   - Holding a fid, using it, closing it, parking it and beginning a     *)
(*     walk are a program's or the kernel's choices: no fairness. A        *)
(*     process that holds its files forever is what ENFILE answers.        *)
(*   - A fid queued to the closer is sent eventually (weak fairness on     *)
(*     KClose): FID-LIFECYCLE section 9's claim that no session waits on   *)
(*     another session's server, taken here, not checked. A queue entry    *)
(*     that carries a close job (a write-behind flush ahead of its Tclunk) *)
(*     is the same wait. A LEAKED fid has no entry: bound until the        *)
(*     session ends, which ENFILE answers.                                 *)
(*   - ReaderActive counts every thread owed a reply (sent, using, recv)   *)
(*     as a reader, and ReplyWalk/UseDone assume each reads its own. In    *)
(*     the code a debugger-stopped sync op gives up the reader role and    *)
(*     reads nothing while stopped; the slot waiter then elects itself     *)
(*     and reads. The code is at least as live, but the model's Recv       *)
(*     guard is not the code's (!c->reader_active): a waiter reading a     *)
(*     stopped op's reply is the 8c-3 stop rules' claim, unchecked here.   *)
(*   - The model's reader wakes on frames alone. The code's (ARCH 21.13    *)
(*     part 3) also wakes on progress that another thread makes: the       *)
(*     closer's push, a slot held for a mkdir and given back with no       *)
(*     reply. Held slots are bound ones here, and that wake is             *)
(*     send_room.tla's (BUGGY_READER_DEAF).                                *)
(*   - Loom walks run only on private sessions, where no sync walk runs    *)
(*     and READY holds a queued walk back while a slot is owed so that IO  *)
(*     reads the reply: outside this model.                                *)
(*                                                                         *)
(* Checked by specs/check-fid-table.sh (counts pinned).                    *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Sync, Exempt, Cap, Chunk, Reserve, MaxParked,
          BUGGY_REFUSE_AT_ONCE, BUGGY_WAIT_NO_READ, BUGGY_PUMP_STAGED,
          BUGGY_ENOMEM_WHILE_OWED, BUGGY_NO_RECLAIM, BUGGY_NO_RESERVE,
          BUGGY_WAIT_ON_TCB

Bugs == <<BUGGY_REFUSE_AT_ONCE, BUGGY_WAIT_NO_READ, BUGGY_PUMP_STAGED,
          BUGGY_ENOMEM_WHILE_OWED, BUGGY_NO_RECLAIM, BUGGY_NO_RESERVE,
          BUGGY_WAIT_ON_TCB>>

ASSUME Chunk \in Nat \ {0} /\ Cap \in Nat \ {0} /\ Cap % Chunk = 0
ASSUME Reserve \in Nat /\ Reserve < Cap
ASSUME Exempt \subseteq Sync
ASSUME MaxParked \in Nat
ASSUME \A i \in 1..7 : Bugs[i] \in BOOLEAN
\* One rule removed at a time.
ASSUME Cardinality({i \in 1..7 : Bugs[i]}) <= 1

\* kclN, kclX: reclaimed Tclunks on the wire, by the class of the walker that
\* reclaimed them (not exempt, exempt). swept[s]: a reclaim pass has run
\* while s waited, its own or another walk's.
VARIABLES st, alloc, parked, kclN, kclX, swept

vars == <<st, alloc, parked, kclN, kclX, swept>>

States == {"idle", "want", "recv", "wstaged", "sent", "bound", "using",
           "cstaged", "kbound", "leaked", "closing", "enfile", "enomem",
           "eio", "gone"}

Count(S) == Cardinality({s \in Sync : st[s] \in S})
KClosing == kclN + kclX
Bound    == Count({"bound", "using", "kbound", "leaked"}) + parked
\* Bound, but queued to the closer, which will send the Tclunk: owed.
Queued   == Count({"kbound"})
Staged   == Count({"wstaged", "cstaged"})
OnWire   == Count({"sent", "closing"}) + KClosing
Reserved == Staged + OnWire
Used     == Bound + Reserved

\* The same, for requests of Procs that are not exempt: their walks and
\* Tclunks, the Tclunks of their reclaims, and their fids queued to the
\* closer.
CountNE(S) == Cardinality({s \in Sync \ Exempt : st[s] \in S})
ReservedNE == CountNE({"wstaged", "cstaged", "sent", "closing"}) + kclN
QueuedNE   == CountNE({"kbound"})

Limit(s)   == IF s \in Exempt \/ BUGGY_NO_RESERVE THEN Cap ELSE Cap - Reserve
\* No free slot for s: at its limit, or every allocated slot in use.
NoRoom(s)  == Used >= Limit(s) \/ Used >= alloc
\* Every allocated slot in use, under s's limit, and the table below Cap.
CanGrow(s) == Used < Limit(s) /\ Used >= alloc /\ alloc < Cap
\* s is not exempt and its limit, below Cap, is reached: the reserve boundary.
AtReserve(s) == s \notin Exempt /\ Limit(s) < Cap /\ Used >= Limit(s)
\* The boundary's own rule applies (the buggy cfg applies the cap's).
Boundary(s)  == AtReserve(s) /\ ~BUGGY_WAIT_ON_TCB

\* Some thread waits in the client for a frame, so replies are read.
ReaderActive == \E s \in Sync : st[s] \in {"sent", "using", "recv"}

\* The slots a Proc that is not exempt holds: its walks, its fids, its
\* Tclunks and what the closer took back from it.
NonExemptHeld ==
    Cardinality({s \in Sync \ Exempt :
                    st[s] \in {"wstaged", "sent", "bound", "using",
                               "cstaged", "kbound", "leaked", "closing"}})

TypeOK ==
    /\ st \in [Sync -> States]
    /\ alloc \in {k * Chunk : k \in 1..(Cap \div Chunk)}
    /\ parked \in 0..MaxParked
    /\ kclN \in 0..Cap
    /\ kclX \in 0..Cap
    /\ swept \in [Sync -> BOOLEAN]

Init ==
    /\ st = [s \in Sync |-> "idle"]
    /\ alloc = Chunk
    /\ parked = 0
    /\ kclN = 0
    /\ kclX = 0
    /\ swept = [s \in Sync |-> FALSE]

Set(x, v)   == st' = [st EXCEPT ![x] = v] /\ UNCHANGED <<alloc, parked, kclN, kclX, swept>>
\* The walk ends its wait: its reclaim pass is forgotten.
End(x, v)   == /\ st' = [st EXCEPT ![x] = v]
               /\ swept' = [swept EXCEPT ![x] = FALSE]
               /\ UNCHANGED <<alloc, parked, kclN, kclX>>
\* A frame is read: x moves to v, and a waiter blocked in the transport for
\* a frame wakes to look at the table again.
Wake        == [s \in Sync |-> IF st[s] = "recv" THEN "want" ELSE st[s]]
Frame(x, v) == /\ st' = [Wake EXCEPT ![x] = v]
               /\ UNCHANGED <<alloc, parked, kclN, kclX, swept>>

Begin(s)     == st[s] = "idle" /\ Set(s, "want")

\* A free slot: the build reserves it; the frame is not on the wire yet.
Take(s)      == st[s] = "want" /\ ~NoRoom(s) /\ End(s, "wstaged")
WPush(s)     == st[s] = "wstaged" /\ Set(s, "sent")
\* Killed between the build and the push: taken back, the slot free, no frame.
WTakeBack(s) == st[s] = "wstaged" /\ Set(s, "gone")

\* The table grows at the reservation, a chunk at a time, never past Cap.
Grow(s) ==
    /\ st[s] = "want"
    /\ CanGrow(s)
    /\ alloc' = alloc + Chunk
    /\ UNCHANGED <<st, parked, kclN, kclX, swept>>

\* No chunk could be had: ENOMEM, only with no reply owed, nothing parked and
\* nothing queued (a reply owed frees or binds a slot without memory; a
\* parked fid can be reclaimed; a queued one will be sent). Otherwise the
\* walker waits, as below.
NoMem(s) ==
    /\ st[s] = "want"
    /\ CanGrow(s)
    /\ (BUGGY_ENOMEM_WHILE_OWED \/ (Reserved = 0 /\ parked = 0 /\ Queued = 0))
    /\ End(s, "enomem")

\* Before a wait or refusal: every parked fid is dropped, its Tclunk sent in
\* the walker's class. The slots are now owed, and the wait reads the
\* Rclunks that free them. At the reserve boundary a walk needs one pass
\* while it waits; another walk's counts, since it gave back the same fids
\* (a walk that waited for its own could lose that race forever).
Reclaim(s) ==
    /\ st[s] = "want"
    /\ NoRoom(s)
    /\ parked > 0
    /\ ~BUGGY_NO_RECLAIM
    /\ (~Boundary(s) \/ ~swept[s])
    /\ parked' = 0
    /\ IF s \in Exempt
          THEN kclX' = kclX + parked /\ kclN' = kclN
          ELSE kclN' = kclN + parked /\ kclX' = kclX
    /\ swept' = [w \in Sync |-> IF st[w] \in {"want", "recv"} THEN TRUE ELSE swept[w]]
    /\ UNCHANGED <<st, alloc>>

\* Every slot up to the walker's limit bound: ENFILE. Before FT-2: EIO
\* whenever no slot was free.
Refuse(s) ==
    /\ st[s] = "want"
    /\ NoRoom(s)
    /\ IF BUGGY_REFUSE_AT_ONCE
          THEN End(s, "eio")
          ELSE /\ Used >= Limit(s)
               /\ IF Boundary(s)
                     THEN /\ ReservedNE = 0
                          /\ ((QueuedNE = 0 /\ (parked = 0 \/ swept[s]))
                                 \/ BUGGY_NO_RECLAIM)
                     ELSE /\ Reserved = 0
                          /\ ((parked = 0 /\ Queued = 0) \/ BUGGY_NO_RECLAIM)
               /\ End(s, "enfile")

\* The wait reads: with no reader active it elects itself and blocks in the
\* transport until a frame arrives -- only while a reply is owed on the wire.
\* With every reservation staged it parks ("want"), and the push or the
\* take-back changes what it sees. A walker whose chunk could not be had
\* waits the same way while a reply is owed, and one that meets a fid
\* queued to the closer parks until the closer's push. At the reserve
\* boundary it waits only while a request of its class is owed, and reads
\* whatever frame comes.
Recv(s) ==
    /\ st[s] = "want"
    /\ NoRoom(s)
    /\ IF Boundary(s) THEN ReservedNE > 0 ELSE Reserved > 0
    /\ ~ReaderActive
    /\ ~BUGGY_REFUSE_AT_ONCE
    /\ ~BUGGY_WAIT_NO_READ
    /\ (BUGGY_PUMP_STAGED \/ OnWire > 0)
    \* The reclaim comes before the wait (ARCH 21.12, the order at a reservation).
    /\ (parked = 0 \/ BUGGY_NO_RECLAIM \/ (Boundary(s) /\ swept[s]))
    /\ Set(s, "recv")

\* The wait is killable, parked or in the transport.
Quit(s)      == st[s] \in {"want", "recv"} /\ End(s, "gone")

\* The walker reads its own Rwalk: the fid binds, or the server refused the
\* walk and the slot is free.
ReplyWalk(s) == st[s] = "sent" /\ (Frame(s, "bound") \/ Frame(s, "idle"))

\* A sync op on a fid already bound: its thread waits for the reply, so it
\* reads while it waits.
Use(s)       == st[s] = "bound" /\ Set(s, "using")
UseDone(s)   == st[s] = "using" /\ Frame(s, "bound")

\* The close builds its Tclunk (the fid unbound, the slot reserved), pushes
\* it and returns; the slot stays reserved until the Rclunk is read.
Close(s)     == st[s] = "bound" /\ Set(s, "cstaged")
CPush(s)     == st[s] = "cstaged" /\ Set(s, "closing")
\* Killed between the build and the push: taken back, no frame; the fid is
\* bound again and queued to the closer kthread (FID-LIFECYCLE section 9),
\* which sends its Tclunk -- or, with no queue entry to be had, it stays
\* bound until the session ends (leaked, reported).
CTakeBack(s) == st[s] = "cstaged" /\ (Set(s, "kbound") \/ Set(s, "leaked"))
KClose(s)    == st[s] = "kbound" /\ Set(s, "closing")

\* A close that hands its fid to a kernel cache: it stays bound, charged to
\* nobody, until a reclaim drops it.
Park(s) ==
    /\ st[s] = "bound"
    /\ parked < MaxParked
    /\ st' = [st EXCEPT ![s] = "idle"]
    /\ parked' = parked + 1
    /\ UNCHANGED <<alloc, kclN, kclX, swept>>

\* An ownerless Rclunk is read only while some reader is active.
ReadClunk(s) == st[s] = "closing" /\ ReaderActive /\ Frame(s, "idle")
KReadN ==
    /\ kclN > 0
    /\ ReaderActive
    /\ kclN' = kclN - 1
    /\ st' = Wake
    /\ UNCHANGED <<alloc, parked, kclX, swept>>
KReadX ==
    /\ kclX > 0
    /\ ReaderActive
    /\ kclX' = kclX - 1
    /\ st' = Wake
    /\ UNCHANGED <<alloc, parked, kclN, swept>>

Finish(s)    == st[s] \in {"enfile", "enomem", "eio"} /\ Set(s, "idle")

\* The waiter's steps that end its wait: a slot, ENFILE or ENOMEM.
Exit(s)      == Take(s) \/ Refuse(s) \/ NoMem(s)

Next ==
    \/ KReadN \/ KReadX
    \/ \E s \in Sync :
        \/ Begin(s) \/ Take(s) \/ WPush(s) \/ WTakeBack(s) \/ Grow(s)
        \/ NoMem(s) \/ Reclaim(s) \/ Refuse(s) \/ Recv(s) \/ Quit(s)
        \/ ReplyWalk(s) \/ Use(s) \/ UseDone(s) \/ Close(s) \/ CPush(s)
        \/ CTakeBack(s) \/ KClose(s) \/ Park(s) \/ ReadClunk(s) \/ Finish(s)

\* The server answers; a waiter keeps trying; a reader reads what is on the
\* wire; a stopped sender is resumed or killed. No fairness on Begin, Use,
\* Close, Park, Quit (choices). The closer sends what is queued to it.
Fairness ==
    /\ SF_vars(KReadN)
    /\ SF_vars(KReadX)
    /\ \A s \in Sync :
        /\ SF_vars(Exit(s))
        /\ WF_vars(Grow(s))
        /\ WF_vars(Reclaim(s))
        /\ SF_vars(Recv(s))
        /\ WF_vars(WPush(s) \/ WTakeBack(s))
        /\ WF_vars(CPush(s) \/ CTakeBack(s))
        /\ WF_vars(KClose(s))
        /\ WF_vars(ReplyWalk(s))
        /\ WF_vars(UseDone(s))
        /\ SF_vars(ReadClunk(s))
        /\ WF_vars(Finish(s))

Spec == Init /\ [][Next]_vars /\ Fairness

----
\* Safety.

\* Bound + reserved never pass what is allocated, so a bind in the reader
\* never allocates; the table never passes Cap.
SlotsFit == Used <= alloc /\ alloc <= Cap

\* The last Reserve slots are never held by a Proc that is not exempt.
ReserveHolds == NonExemptHeld <= Cap - Reserve

\* Each refusal says what is true when it is given.
Truthful ==
    [][\A s \in Sync :
        /\ (st'[s] = "enfile" /\ st[s] # "enfile")
               => /\ Used >= Limit(s)
                  /\ IF AtReserve(s)
                        THEN ReservedNE = 0 /\ QueuedNE = 0 /\ (parked = 0 \/ swept[s])
                        ELSE Reserved = 0 /\ parked = 0 /\ Queued = 0
        /\ (st'[s] = "enomem" /\ st[s] # "enomem")
               => (Reserved = 0 /\ parked = 0 /\ Queued = 0)]_vars

\* The table never shrinks.
NeverShrinks == [][alloc' >= alloc]_vars

\* Liveness: a walk that wants a slot gets one (its build reserved it), is
\* refused ENFILE or ENOMEM, or is killed.
WalkProgress ==
    \A s \in Sync : st[s] = "want" ~> st[s] \in {"wstaged", "sent", "enfile", "enomem", "gone"}
====
