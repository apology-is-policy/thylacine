---- MODULE fid_table ----
(***************************************************************************)
(* The 9P client's fid table: why a walk that finds it full ends with a    *)
(* slot or with ENFILE (ARCH 21.12, dec-2026-11-25-fid-table).             *)
(*                                                                         *)
(* One session with Cap fid slots. A slot is BOUND (a fid the server       *)
(* holds) or RESERVED by a request that may leave a fid bound when it      *)
(* ends: a walk naming a new fid, and a Tclunk until its Rclunk is read    *)
(* (FID-LIFECYCLE section 9). The build reserves the slot before the push, *)
(* so a reservation is STAGED (its frame off the wire: the sender stopped  *)
(* or back-pressured between the two) or ON THE WIRE. A staged request is  *)
(* owed no reply; killed there, it is taken back with no frame. A close    *)
(* sends its Tclunk and does not wait (FID-LIFECYCLE 3.1). Replies are     *)
(* read only by a thread waiting in the client for a frame (ARCH 21.10,    *)
(* the elected reader): a sync walk on the wire, a sync op on a fid        *)
(* already bound, and -- the rule this model exists for -- a walk waiting  *)
(* for a slot, which elects itself reader and blocks in the transport      *)
(* until a frame arrives ("recv").                                         *)
(*                                                                         *)
(* The voted rules, each with a buggy cfg that removes it:                 *)
(*                                                                         *)
(*   Wait -- a walk that finds bound + reserved = Cap waits while any slot *)
(*           is reserved, and reads while it waits.                        *)
(*           BUGGY_REFUSE_AT_ONCE: the as-built kernel -- the walk fails   *)
(*           EIO whenever the table is full and reads nothing.             *)
(*           BUGGY_WAIT_NO_READ: the walk waits but never reads, so it     *)
(*           waits on Rclunks nobody reads.                                *)
(*   Read only what is owed -- the waiter reads only while some            *)
(*           reservation is on the wire; with every one staged it parks,   *)
(*           and a push or a take-back wakes it (audit F1).                *)
(*           BUGGY_PUMP_STAGED: it reads whenever a slot is reserved, so   *)
(*           it blocks in the transport for a frame that a take-back never *)
(*           sends.                                                        *)
(*   ENFILE -- with every slot bound, the walk fails at once with ENFILE.  *)
(*                                                                         *)
(* WalkProgress is the claim: a walk that wants a slot gets one, fails     *)
(* ENFILE because every slot is bound, or is killed. Each buggy cfg        *)
(* violates it. (BUGGY_REFUSE_AT_ONCE's shortest lasso is one EIO answer   *)
(* given while a slot was owed, then idling: the answer itself breaks the  *)
(* claim; the measured wedge -- every later walk EIO too -- is the same    *)
(* step repeated.)                                                         *)
(*                                                                         *)
(* Abstractions, said so a green reads no larger:                          *)
(*   - Slots are counted, not named: 9p_client.tla owns fid identity       *)
(*     (I-11) and tag_pool.tla the tags a request also needs.              *)
(*   - The server answers what reaches it (fairly). A server that answers  *)
(*     nothing holds every op on its session regardless.                   *)
(*   - A reader reads every reply on the wire in order, so a reply is read *)
(*     if readers are active infinitely often (strong fairness on reads).  *)
(*   - A sender stopped after its build is eventually resumed or killed    *)
(*     (weak fairness on push-or-take-back). One stopped forever holds its *)
(*     slot forever, and a waiter waits for it, killably.                  *)
(*   - Strong fairness on Take and Refuse: the code has no queue, and      *)
(*     under steady contention one waiter can lose every race to walkers   *)
(*     that find a slot free (the tag wait shares this, ARCH 21.11).       *)
(*   - A debugger stop parks a WAITER holding nothing and reading nothing  *)
(*     (ARCH 21.11 part 3); a stopped waiter is one that has not begun.    *)
(*     A stopped SENDER is the staged state above.                         *)
(*   - Holding a fid, using it, closing it and beginning a walk are a      *)
(*     program's choices: no fairness. A process that holds its files      *)
(*     forever is what ENFILE answers.                                     *)
(*   - The closer's Tclunk for a taken-back fid (KClose) has no fairness:  *)
(*     the code keeps the fid bound when the hand-off is refused or its   *)
(*     entry cannot be allocated, and the closer's own send can be        *)
(*     back-pressured. Until it is sent, the slot counts as bound, which  *)
(*     ENFILE answers. (Round 2 F3: dropping that fairness left every     *)
(*     count and verdict unchanged.)                                      *)
(*   - ReaderActive counts every thread owed a reply (sent, using, recv)  *)
(*     as a reader, and ReplyWalk/UseDone assume each reads its own. In   *)
(*     the code a debugger-stopped sync op gives up the reader role and   *)
(*     reads nothing while stopped; the slot waiter then elects itself    *)
(*     and reads. The code is at least as live, but the model's Recv      *)
(*     guard is not the code's (!c->reader_active): a waiter reading a    *)
(*     stopped op's reply is the 8c-3 stop rules' claim, unchecked here.  *)
(*   - Loom walks run only on private sessions, where no sync walk runs    *)
(*     and READY holds a queued walk back while a slot is owed so that IO  *)
(*     reads the reply: outside this model.                                *)
(*                                                                         *)
(* Checked by specs/check-fid-table.sh (counts pinned).                    *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS Sync, Cap, BUGGY_REFUSE_AT_ONCE, BUGGY_WAIT_NO_READ, BUGGY_PUMP_STAGED

ASSUME Cap \in Nat \ {0}
ASSUME ~(BUGGY_REFUSE_AT_ONCE /\ BUGGY_WAIT_NO_READ)
ASSUME ~(BUGGY_REFUSE_AT_ONCE /\ BUGGY_PUMP_STAGED)
ASSUME ~(BUGGY_WAIT_NO_READ /\ BUGGY_PUMP_STAGED)

VARIABLE st

vars == st

States == {"idle", "want", "recv", "wstaged", "sent", "bound", "using",
           "cstaged", "kbound", "closing", "enfile", "eio", "gone"}

Count(S) == Cardinality({s \in Sync : st[s] \in S})
Bound    == Count({"bound", "using", "kbound"})
Staged   == Count({"wstaged", "cstaged"})
OnWire   == Count({"sent", "closing"})
Reserved == Staged + OnWire
Full     == Bound + Reserved >= Cap

\* Some thread waits in the client for a frame, so replies are read.
ReaderActive == \E s \in Sync : st[s] \in {"sent", "using", "recv"}

TypeOK == st \in [Sync -> States]

Init == st = [s \in Sync |-> "idle"]

Set(x, v)   == st' = [st EXCEPT ![x] = v]
\* A frame is read: x moves to v, and a waiter blocked in the transport for
\* a frame wakes to look at the table again.
Frame(x, v) == st' = [s \in Sync |-> IF s = x THEN v
                                     ELSE IF st[s] = "recv" THEN "want"
                                     ELSE st[s]]

Begin(s)     == st[s] = "idle" /\ Set(s, "want")

\* A free slot: the build reserves it; the frame is not on the wire yet.
Take(s)      == st[s] = "want" /\ ~Full /\ Set(s, "wstaged")
WPush(s)     == st[s] = "wstaged" /\ Set(s, "sent")
\* Killed between the build and the push: taken back, the slot free, no frame.
WTakeBack(s) == st[s] = "wstaged" /\ Set(s, "gone")

\* Every slot bound: ENFILE. As built: EIO whenever the table is full.
Refuse(s) ==
    /\ st[s] = "want"
    /\ Full
    /\ IF BUGGY_REFUSE_AT_ONCE
          THEN Set(s, "eio")
          ELSE Reserved = 0 /\ Set(s, "enfile")

\* The wait reads: with no reader active it elects itself and blocks in the
\* transport until a frame arrives -- only while a reply is owed on the wire.
\* With every reservation staged it parks ("want"), and the push or the
\* take-back changes what it sees.
Recv(s) ==
    /\ st[s] = "want"
    /\ Full
    /\ Reserved > 0
    /\ ~ReaderActive
    /\ ~BUGGY_REFUSE_AT_ONCE
    /\ ~BUGGY_WAIT_NO_READ
    /\ (BUGGY_PUMP_STAGED \/ OnWire > 0)
    /\ Set(s, "recv")

\* The wait is killable, parked or in the transport.
Quit(s)      == st[s] \in {"want", "recv"} /\ Set(s, "gone")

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
\* bound again and handed to the closer kthread (FID-LIFECYCLE section 9),
\* which may send its Tclunk, or not (no fairness): until it does the slot
\* is a bound fid.
CTakeBack(s) == st[s] = "cstaged" /\ Set(s, "kbound")
KClose(s)    == st[s] = "kbound" /\ Set(s, "closing")

\* An ownerless Rclunk is read only while some reader is active.
ReadClunk(s) == st[s] = "closing" /\ ReaderActive /\ Frame(s, "idle")

Finish(s)    == st[s] \in {"enfile", "eio"} /\ Set(s, "idle")

Next ==
    \E s \in Sync :
        \/ Begin(s) \/ Take(s) \/ WPush(s) \/ WTakeBack(s) \/ Refuse(s)
        \/ Recv(s) \/ Quit(s) \/ ReplyWalk(s) \/ Use(s) \/ UseDone(s)
        \/ Close(s) \/ CPush(s) \/ CTakeBack(s) \/ KClose(s) \/ ReadClunk(s)
        \/ Finish(s)

\* The server answers; a waiter keeps trying; a reader reads what is on the
\* wire; a stopped sender is resumed or killed. No fairness on Begin, Use,
\* Close, Quit (choices), nor on KClose (see the abstractions).
Fairness ==
    \A s \in Sync :
        /\ SF_vars(Take(s))
        /\ SF_vars(Refuse(s))
        /\ SF_vars(Recv(s))
        /\ WF_vars(WPush(s) \/ WTakeBack(s))
        /\ WF_vars(CPush(s) \/ CTakeBack(s))
        /\ WF_vars(ReplyWalk(s))
        /\ WF_vars(UseDone(s))
        /\ SF_vars(ReadClunk(s))
        /\ WF_vars(Finish(s))

Spec == Init /\ [][Next]_vars /\ Fairness

----
\* Safety.

\* A sanity check of the counting (no buggy cfg removes a guard it needs).
SlotsFit == Bound + Reserved <= Cap

\* Liveness: a walk that wants a slot gets one (its build reserved it), is
\* refused ENFILE, or is killed.
WalkProgress ==
    \A s \in Sync : st[s] = "want" ~> st[s] \in {"wstaged", "sent", "enfile", "gone"}
====
