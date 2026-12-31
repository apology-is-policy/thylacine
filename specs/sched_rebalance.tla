---------------------------- MODULE sched_rebalance ----------------------------
(***************************************************************************)
(* Push-on-overload rebalance -- work-conservation under tickless idle      *)
(* (TI-4; the I-9 / work-conservation generalization).                      *)
(*                                                                         *)
(* Model-first for TI-4 (docs/TICKLESS-IDLE.md TI-4; ARCH 8.6 / 8.10).      *)
(* Surfaced by the TI-3 regression: NO_HZ_IDLE stopped the 1 kHz tick that   *)
(* was silently the work-stealing RE-POLL -- an idle CPU re-ran try_steal     *)
(* every tick, so any work-arrival the best-effort single-kick missed was     *)
(* pulled within 1 ms. Tickless removed that re-poll; queued work stranded    *)
(* on a busy CPU until the 100 ms backstop -> a 2.4x boot slowdown.           *)
(*                                                                         *)
(* The SOTA fix (Linux NO_HZ_IDLE push model + FreeBSD ULE + Zircon, all      *)
(* primary-source-confirmed): a BUSY CPU -- which is STILL ticking, since      *)
(* tickless only stops the IDLE tick -- detects it has surplus queued work    *)
(* AND an idle peer, and PUSHES (kicks) the peer to take the work. This       *)
(* sibling models exactly that one new mechanism: the busy-side overload      *)
(* kick + its register-then-observe obligation (the kick must lift a parked   *)
(* peer's park, or the work is lost -- the I-9 leg).                          *)
(*                                                                         *)
(* WHERE THIS SITS (the sched_oncpu / sched_alpha / sched_tickless sibling    *)
(* precedent -- a focused new module, NOT a mutation of a landed spec whose   *)
(* cfgs would ripple):                                                        *)
(*   - sched_alpha.tla   : proves SAFETY of placement under an ARBITRARY      *)
(*                         target CPU (Place picks the target                 *)
(*                         non-deterministically) -- so push-PLACEMENT (place *)
(*                         a waking thread on an IDLE CPU) is already inside   *)
(*                         its proven envelope; TI-4 adds no placement model. *)
(*   - sched_tickless.tla : proves the idle-enter arm-race (register-then-     *)
(*                         observe: no work-ARRIVAL wake lost across the park).*)
(*   - sched_rebalance.tla: THIS -- the busy-side push of ALREADY-QUEUED work  *)
(*                         to an idle peer, the leg the periodic tick used to  *)
(*                         cover by pull-polling. The new liveness mechanism.  *)
(*                         Since 2026-11-20 also the idle side's own look:     *)
(*                         Pull, the newidle pull in sched_idle_park (an idle  *)
(*                         CPU steals a busy peer's surplus before it parks).  *)
(*                         Optional and unfair, so the kick stays the only     *)
(*                         GUARANTEED rebalance and BUGGY_NO_KICK still        *)
(*                         strands.                                            *)
(*                         Since 2026-12-14 surplus is the STEALABLE queued    *)
(*                         work only: work pinned to its CPU (a kthread, a     *)
(*                         pinned test thread) is its own variable, which      *)
(*                         neither the kick nor the pull counts -- the kick's  *)
(*                         predicate is try_steal's, not the band head.        *)
(*                                                                         *)
(* The re-poll backstop (defense-in-depth vs a dropped kick) is, as in        *)
(* sched_tickless, deliberately NOT modeled -- so BUGGY_NO_KICK is a clean     *)
(* stranded-work counterexample (the regression in model form) rather than a  *)
(* masked latency hiccup that a modeled backstop would eventually heal.       *)
(*                                                                         *)
(* CONSTANTS                                                               *)
(*   CPUs               -- the set of CPUs (>= 2). Init designates one as the  *)
(*                         producer (running, holding surplus queued work);    *)
(*                         the rest start idle.                               *)
(*   BUGGY_NO_KICK      -- TRUE disables Overload (no busy-side kick) -> the    *)
(*                         surplus strands: the EventuallyParallelized         *)
(*                         liveness counterexample (= the TI-3 regression).    *)
(*   BUGGY_KICK_NO_LIFT -- TRUE makes Overload migrate work to a peer WITHOUT  *)
(*                         lifting its park -> NoLostWake violated (the kick    *)
(*                         that forgets register-then-observe).                *)
(*   BUGGY_KICK_PINNED  -- TRUE makes Overload fire on pinned queued work too  *)
(*                         (the band-head predicate, which counts a pinned     *)
(*                         head) -> a kick wakes a peer that can take nothing: *)
(*                         NoFutileKick violated.                              *)
(*   BUGGY_LATE_MARK    -- TRUE lets the peer that emptied an idle CPU's queue *)
(*                         clear its mark in a later step, not under the same  *)
(*                         hold of the queue's lock -> that CPU has marked     *)
(*                         itself again and parked meanwhile, and sleeps where *)
(*                         nobody looks: ParkedImpliesRegistered violated.     *)
(*                                                                         *)
(* SAFETY                                                                  *)
(*   NoLostWake             -- ~(parked /\ pending): a CPU with work pushed    *)
(*                             onto it is never left parked. The kick's I-9    *)
(*                             obligation (the BUGGY_KICK_NO_LIFT target).     *)
(*   PendingImpliesNotRunning-- pushed-but-not-yet-run work implies the target *)
(*                             is not already running (migration sanity).      *)
(*   SurplusImpliesRunning  -- surplus exists only on a running CPU (sanity).  *)
(*   ParkedImpliesRegistered-- a parked CPU registered first (carried over),   *)
(*                             and nobody clears its mark while it sleeps, but *)
(*                             with an IPI under way, which lifts the park      *)
(*                             (the BUGGY_LATE_MARK target).                    *)
(*   RunningImpliesNotParked-- a CPU running work is not parked: Dispatch and   *)
(*                             Pull only start work on an unparked CPU.        *)
(*   PinnedImpliesRunning   -- pinned queued work exists only on a running CPU *)
(*                             (sanity: Block waits for it to drain).          *)
(*   NoFutileKick           -- no kick finds nothing a peer can take: Overload *)
(*                             fires on stealable surplus, never on pinned     *)
(*                             work alone (the BUGGY_KICK_PINNED target). The  *)
(*                             kick here is atomic; in the kernel a race (the  *)
(*                             work runs locally between the look and the IPI) *)
(*                             can still waste one kick, never one per tick.   *)
(* LIVENESS                                                                *)
(*   EventuallyParallelized -- surplus[c] ~> ~surplus[c]: queued surplus on a  *)
(*                             busy CPU, with an idle peer, is eventually       *)
(*                             taken off it -- work-conservation. The property  *)
(*                             the busy-side kick restores (the BUGGY_NO_KICK   *)
(*                             target).                                        *)
(***************************************************************************)
EXTENDS Naturals

CONSTANTS CPUs, BUGGY_NO_KICK, BUGGY_KICK_NO_LIFT, BUGGY_KICK_PINNED, BUGGY_LATE_MARK

VARIABLES
    running,     \* [CPUs -> BOOLEAN] -- executing a (non-idle) work thread
    surplus,     \* [CPUs -> BOOLEAN] -- has queued runnable work a peer may steal
    registered,  \* [CPUs -> BOOLEAN] -- idle_in_wfi announced (the "register")
    parked,      \* [CPUs -> BOOLEAN] -- in WFI, one-shot armed
    pending,     \* [CPUs -> BOOLEAN] -- work pushed here, runnable, awaiting dispatch
    pinned,      \* [CPUs -> BOOLEAN] -- has queued work only this CPU may run
    futile,      \* BOOLEAN -- history: some kick found nothing a peer could take
    owed         \* [CPUs -> BOOLEAN] -- emptied by a peer that has not cleared its mark yet

vars == <<running, surplus, registered, parked, pending, pinned, futile, owed>>

TypeOK ==
    /\ running    \in [CPUs -> BOOLEAN]
    /\ surplus    \in [CPUs -> BOOLEAN]
    /\ registered \in [CPUs -> BOOLEAN]
    /\ parked     \in [CPUs -> BOOLEAN]
    /\ pending    \in [CPUs -> BOOLEAN]
    /\ pinned     \in [CPUs -> BOOLEAN]
    /\ futile     \in BOOLEAN
    /\ owed       \in [CPUs -> BOOLEAN]

(* The producer: one CPU that starts running WITH surplus queued work. The   *)
(* rest start idle. The only ways the producer's surplus clears are Overload *)
(* (the kick -> migrate to an idle peer) or DrainLocally (it runs the work    *)
(* itself -- UNFAIR, a CPU-bound producer need not yield). No re-production:  *)
(* surplus is set only at Init, so EventuallyParallelized is an unconditional *)
(* leads-to in the clean case (no saturation where every peer is busy).       *)
(* The producer may also hold pinned work (both cases are explored), which     *)
(* only it can run (DrainPinned).                                              *)
Producer == CHOOSE c \in CPUs : TRUE

Init ==
    /\ running    = [c \in CPUs |-> c = Producer]
    /\ surplus    = [c \in CPUs |-> c = Producer]
    /\ registered = [c \in CPUs |-> FALSE]
    /\ parked     = [c \in CPUs |-> FALSE]
    /\ pending    = [c \in CPUs |-> FALSE]
    /\ pinned     \in {[c \in CPUs |-> c = Producer /\ p] : p \in BOOLEAN}
    /\ futile     = FALSE
    /\ owed       = [c \in CPUs |-> FALSE]

(* Block(c): a running CPU with no queued work finishes/blocks -> goes idle.   *)
Block(c) ==
    /\ running[c]
    /\ ~surplus[c]
    /\ ~pinned[c]
    /\ running' = [running EXCEPT ![c] = FALSE]
    /\ UNCHANGED <<surplus, registered, parked, pending, pinned, futile, owed>>

(* DrainLocally(c): a running CPU runs its OWN queued surplus (no migration). *)
(* UNFAIR -- a CPU-bound producer need not yield, so this models "the surplus  *)
(* MIGHT drain locally" without guaranteeing it. The worst case the kick must  *)
(* cover is the producer that never drains -- so NO fairness on this action.   *)
DrainLocally(c) ==
    /\ running[c]
    /\ surplus[c]
    /\ surplus' = [surplus EXCEPT ![c] = FALSE]
    /\ UNCHANGED <<running, registered, parked, pending, pinned, futile, owed>>

(* DrainPinned(c): a running CPU runs its own pinned queued work. UNFAIR, as   *)
(* DrainLocally: nothing claims it ever does.                                  *)
DrainPinned(c) ==
    /\ running[c]
    /\ pinned[c]
    /\ pinned' = [pinned EXCEPT ![c] = FALSE]
    /\ UNCHANGED <<running, surplus, registered, parked, pending, futile, owed>>

(* Register(c) / Park(c): the tickless idle-enter (carried from              *)
(* sched_tickless). The ~pending guard is the "observe" half -- a CPU with     *)
(* work pushed onto it (pending) cannot park, so an UNregistered idle target   *)
(* never sleeps through a push.                                               *)
Register(c) ==
    /\ ~running[c] /\ ~registered[c] /\ ~parked[c] /\ ~pending[c]
    /\ registered' = [registered EXCEPT ![c] = TRUE]
    /\ UNCHANGED <<running, surplus, parked, pending, pinned, futile, owed>>

Park(c) ==
    /\ ~running[c] /\ registered[c] /\ ~parked[c] /\ ~pending[c]
    /\ parked' = [parked EXCEPT ![c] = TRUE]
    /\ UNCHANGED <<running, surplus, registered, pending, pinned, futile, owed>>

(* Overload(b, i): the BUSY-side push -- the TI-4 mechanism. A running CPU b   *)
(* with surplus queued work kicks an idle peer i, migrating the work. The     *)
(* kick lifts i's park exactly as sched_tickless's PlaceWork does             *)
(* (register-then-observe): if i registered (idle_in_wfi), the kick IPI is    *)
(* observed and the park lifts; if i is not yet registered, the ~pending      *)
(* guard on Park keeps it from sleeping. BUGGY_KICK_NO_LIFT drops the lift ->  *)
(* a parked peer keeps pending work asleep (NoLostWake violated).             *)
(* BUGGY_NO_KICK disables the whole action -> the surplus strands             *)
(* (EventuallyParallelized violated).                                         *)
(* Pinned work on b is not surplus: try_steal walks past it, and so does the   *)
(* kick's predicate (cpu_has_surplus_for_kick). BUGGY_KICK_PINNED restores     *)
(* the band-head predicate, which counts it: with only pinned work queued the  *)
(* kick still wakes the peer (lifting its park) and moves nothing.             *)
KickSees(b) == surplus[b] \/ (BUGGY_KICK_PINNED /\ pinned[b])

Overload(b, i) ==
    /\ ~BUGGY_NO_KICK
    /\ b # i
    /\ running[b] /\ KickSees(b)
    /\ ~running[i] /\ ~pending[i]
    /\ IF surplus[b]
         THEN /\ surplus' = [surplus EXCEPT ![b] = FALSE]
              /\ pending' = [pending EXCEPT ![i] = TRUE]
              /\ UNCHANGED futile
         ELSE /\ futile' = TRUE
              /\ UNCHANGED <<surplus, pending>>
    /\ parked'  = [parked EXCEPT ![i] =
                     IF (registered[i] /\ ~BUGGY_KICK_NO_LIFT) THEN FALSE ELSE @]
    /\ UNCHANGED <<running, registered, pinned, owed>>

(* Dispatch(i): the kicked idle CPU observes the pushed work and runs it      *)
(* (becomes busy). Requires ~parked -- so a BUGGY_KICK_NO_LIFT-parked peer     *)
(* never dispatches (the work is doubly stuck: parked AND pending).           *)
Dispatch(i) ==
    /\ pending[i] /\ ~parked[i] /\ ~running[i]
    /\ running'    = [running    EXCEPT ![i] = TRUE]
    /\ pending'    = [pending    EXCEPT ![i] = FALSE]
    /\ registered' = [registered EXCEPT ![i] = FALSE]
    /\ UNCHANGED <<surplus, parked, pinned, futile, owed>>

(* Pull(i, b): the newidle pull (2026-11-20) -- the IDLE side's steal. An     *)
(* idle CPU i that has registered (idle_in_wfi is set at the top of           *)
(* sched_idle_park) but not yet parked, with no work pushed onto it, looks     *)
(* before it parks and steals busy peer b's surplus: i runs it, and that       *)
(* dispatch clears idle_in_wfi (sched()'s idle_in_wfi = (next == idle)).        *)
(* OPTIONAL and UNFAIR: the pull can meet a contended peer lock or pinned      *)
(* work, and work can arrive after the look, so Park keeps no "looked first"   *)
(* guard and the kick stays the only guaranteed rebalance. It touches neither  *)
(* parked nor pending, so NoLostWake and register-then-observe are untouched.  *)
Pull(i, b) ==
    /\ i # b
    /\ registered[i] /\ ~parked[i] /\ ~running[i] /\ ~pending[i]
    /\ running[b] /\ surplus[b]
    /\ surplus'    = [surplus    EXCEPT ![b] = FALSE]
    /\ running'    = [running    EXCEPT ![i] = TRUE]
    /\ registered' = [registered EXCEPT ![i] = FALSE]
    /\ UNCHANGED <<parked, pending, pinned, futile, owed>>

(* Fetch(i, b): what was pushed onto idle CPU b is taken by idle CPU i before  *)
(* b has come (2026-12-31, docs/TICKLESS-IDLE.md 9.12; steal_from). b was told,*)
(* so its park is lifted or it cannot park; what it loses is its mark, for it  *)
(* has not come. It registers again before it parks. OPTIONAL and UNFAIR, as   *)
(* Pull. That a BUSY CPU takes it when no idle one comes is sched_deaf.tla's.  *)
(* The mark goes in the same hold of b's queue lock as the work, and b sets it *)
(* under that lock: one step here. BUGGY_LATE_MARK makes it two.               *)
Fetch(i, b) ==
    /\ i # b
    /\ registered[i] /\ ~parked[i] /\ ~running[i] /\ ~pending[i]
    /\ pending[b]
    /\ pending'    = [pending    EXCEPT ![b] = FALSE]
    /\ running'    = [running    EXCEPT ![i] = TRUE]
    /\ registered' = [registered EXCEPT ![i] = FALSE, ![b] = BUGGY_LATE_MARK /\ @]
    /\ owed'       = [owed       EXCEPT ![b] = BUGGY_LATE_MARK]
    /\ UNCHANGED <<surplus, parked, pinned, futile>>

LateMark(b) ==
    /\ owed[b]
    /\ owed'       = [owed       EXCEPT ![b] = FALSE]
    /\ registered' = [registered EXCEPT ![b] = FALSE]
    /\ UNCHANGED <<running, surplus, parked, pending, pinned, futile>>

Next ==
    \/ \E c \in CPUs    : Block(c)
    \/ \E c \in CPUs    : DrainLocally(c)
    \/ \E c \in CPUs    : DrainPinned(c)
    \/ \E c \in CPUs    : Register(c)
    \/ \E c \in CPUs    : Park(c)
    \/ \E b, i \in CPUs : Overload(b, i)
    \/ \E c \in CPUs    : Dispatch(c)
    \/ \E i, b \in CPUs : Pull(i, b)
    \/ \E i, b \in CPUs : Fetch(i, b)
    \/ \E c \in CPUs    : LateMark(c)

Spec == Init /\ [][Next]_vars

(* Liveness: WF on the kick (a busy CPU's still-running tick reliably runs    *)
(* the overload check) and on Dispatch (a non-parked CPU with pending work    *)
(* runs it). NO fairness on DrainLocally / DrainPinned / Block / Pull / Fetch   *)
(* / LateMark -- a                                                             *)
(* producer need not yield, so with an idle peer present the only GUARANTEED   *)
(* way surplus clears is the kick.                                             *)
Fairness ==
    /\ \A b, i \in CPUs : WF_vars(Overload(b, i))
    /\ \A c \in CPUs    : WF_vars(Dispatch(c))

Spec_Live == Spec /\ Fairness

(* ---- Safety ---- *)
NoLostWake               == \A c \in CPUs : ~(parked[c] /\ pending[c])
PendingImpliesNotRunning == \A c \in CPUs : pending[c] => ~running[c]
SurplusImpliesRunning    == \A c \in CPUs : surplus[c] => running[c]
ParkedImpliesRegistered  == \A c \in CPUs : parked[c] => registered[c]
RunningImpliesNotParked  == \A c \in CPUs : running[c] => ~parked[c]
PinnedImpliesRunning     == \A c \in CPUs : pinned[c] => running[c]
NoFutileKick             == ~futile

(* ---- Liveness ---- *)
EventuallyParallelized   == \A c \in CPUs : surplus[c] ~> ~surplus[c]

=============================================================================
