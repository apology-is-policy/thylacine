---- MODULE handle_slots ----
(***************************************************************************)
(* Thylacine handle table -- descriptor NUMBERS under a call that can fail  *)
(* after it knows its number (kernel/handle.c reservations; vault           *)
(* dec-2026-10-14-descriptor-slot-reservation).                             *)
(*                                                                         *)
(* WHY A SEPARATE MODULE. handles.tla models a Proc's handles as a SET of   *)
(* records, with no slot numbers, so it cannot express a number being       *)
(* closed and reused by a peer thread between a call's install and its      *)
(* unwind. This module models only the numbers.                             *)
(*                                                                         *)
(* THE ACTORS. One call (`c`) takes a number for a new object, does work    *)
(* that may fail, and either keeps the descriptor or undoes it. A peer      *)
(* thread of the same Proc closes numbers, allocates the lowest free one,   *)
(* and dup3s onto any number -- everything EL0 can do to the table.         *)
(*                                                                         *)
(* THE TWO SHAPES. Correct: reserve, work, then install or unreserve (Linux *)
(* get_unused_fd_flags / fd_install / put_unused_fd). Buggy                  *)
(* (BUGGY_CLOSE_BY_NUMBER): install first, and undo a failure by closing     *)
(* the number -- the shape the twelve sites had. BUGGY_DUP3_TAKES_RESERVED: *)
(* dup3 overwrites a reserved number instead of answering EBUSY.           *)
(*                                                                         *)
(* GROWTH (vote M116). The table is made a block at a time. A number whose  *)
(* block is missing reads as free, and cannot be filled. Its page is        *)
(* allocated with the table's lock dropped, so a peer runs between the look *)
(* and the block's arrival. Correct: after the growth the call looks again, *)
(* at the free numbers and, for a dup, at its source, and fills in that     *)
(* hold. BUGGY_STALE_NUMBER fills the number found before the growth.       *)
(* BUGGY_STALE_SOURCE does not look the source up again.                    *)
(*                                                                         *)
(* WHAT THIS SPEC PINS                                                      *)
(*   NoForeignClose -- the call's undo never removes an object it did not    *)
(*     install (a peer's file at a reused number).                          *)
(*   FailedPublishesNothing -- a call that failed never had its object      *)
(*     visible as live at its number.                                       *)
(*   InstallFillsOwnReservation -- an install only ever fills this call's   *)
(*     own reservation (never a peer's object, never a free slot).          *)
(*   NoPeerOverwritten -- a take only ever fills a free number.             *)
(*   SourceLiveAtTake -- a dup takes its number while its source still      *)
(*     names the object it copies.                                          *)
(*   MissingReadsFree -- no number of a missing block holds anything.       *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS N, BLOCK, BUGGY_CLOSE_BY_NUMBER, BUGGY_DUP3_TAKES_RESERVED,
          BUGGY_STALE_NUMBER, BUGGY_STALE_SOURCE

Slots == 0..(N-1)
BlockOf(i) == i \div BLOCK
Blocks == {BlockOf(i) : i \in Slots}
States == {"free", "reserved", "mine", "peer"}

\* published: the call's object has been live at its number (set by the
\* writes of "mine", wherever they happen, never by a failure action).
\* made: the blocks that stand. cdup: the call copies number 0, which a peer's
\* object holds at the start. srcok: number 0 still names the object the call
\* last looked at. overwrote, deadsrc: a take filled a number that was not free,
\* or copied a source that was gone.
VARIABLES slot, cpc, cnum, foreign_closed, published,
          made, cdup, srcok, overwrote, deadsrc

vars == <<slot, cpc, cnum, foreign_closed, published,
          made, cdup, srcok, overwrote, deadsrc>>

Here(i) == BlockOf(i) \in made
SrcLive == ~cdup \/ slot[0] = "peer"

LowestFree == IF \E i \in Slots : slot[i] = "free"
              THEN CHOOSE i \in Slots : slot[i] = "free" /\ \A j \in Slots : (j < i => slot[j] # "free")
              ELSE N

TypeOk ==
    /\ slot \in [Slots -> States]
    /\ cpc \in {"idle", "growing", "grown", "held", "published", "done", "failed"}
    /\ cnum \in Slots \cup {N}
    /\ foreign_closed \in BOOLEAN
    /\ published \in BOOLEAN
    /\ made \subseteq Blocks
    /\ cdup \in BOOLEAN
    /\ srcok \in BOOLEAN
    /\ overwrote \in BOOLEAN
    /\ deadsrc \in BOOLEAN

Init ==
    /\ cdup \in BOOLEAN
    /\ slot = [i \in Slots |-> IF cdup /\ i = 0 THEN "peer" ELSE "free"]
    /\ cpc = "idle"
    /\ cnum = N
    /\ foreign_closed = FALSE
    /\ published = FALSE
    /\ made = {0}
    /\ srcok = FALSE
    /\ overwrote = FALSE
    /\ deadsrc = FALSE

\* ---- the call ----
\* One hold: number i is taken for the call.
TakeAt(i) ==
    /\ cnum' = i
    /\ overwrote' = (overwrote \/ slot[i] # "free")
    /\ IF BUGGY_CLOSE_BY_NUMBER
          THEN /\ slot' = [slot EXCEPT ![i] = "mine"]
               /\ cpc' = "published"
               /\ published' = TRUE
          ELSE /\ slot' = [slot EXCEPT ![i] = "reserved"]
               /\ cpc' = "held"
               /\ UNCHANGED published
    /\ UNCHANGED <<foreign_closed, made, cdup, srcok>>

\* The look and the take share the hold.
CTake ==
    /\ cpc = "idle"
    /\ SrcLive
    /\ LowestFree < N
    /\ Here(LowestFree)
    /\ TakeAt(LowestFree)
    /\ UNCHANGED deadsrc

\* The lowest free number has no block: remember it and drop the lock.
CLook ==
    /\ cpc = "idle"
    /\ SrcLive
    /\ LowestFree < N
    /\ ~Here(LowestFree)
    /\ cnum' = LowestFree
    /\ cpc' = "growing"
    /\ srcok' = TRUE
    /\ UNCHANGED <<slot, foreign_closed, published, made, cdup, overwrote, deadsrc>>

\* A closed source is EBADF, at the first look or the second.
CBadSource ==
    /\ cpc = "idle"
    /\ ~SrcLive
    /\ cpc' = "failed"
    /\ UNCHANGED <<slot, cnum, foreign_closed, published, made, cdup, srcok, overwrote, deadsrc>>

\* The block arrives, the call's or a peer's that was there first.
CGrow ==
    /\ cpc = "growing"
    /\ made' = made \cup {BlockOf(cnum)}
    /\ IF BUGGY_STALE_NUMBER \/ BUGGY_STALE_SOURCE
          THEN cpc' = "grown" /\ UNCHANGED cnum
          ELSE cpc' = "idle" /\ cnum' = N
    /\ UNCHANGED <<slot, foreign_closed, published, cdup, srcok, overwrote, deadsrc>>

\* No page: ENOMEM, and the table is as it was.
CNoPage ==
    /\ cpc = "growing"
    /\ cpc' = "failed"
    /\ cnum' = N
    /\ UNCHANGED <<slot, foreign_closed, published, made, cdup, srcok, overwrote, deadsrc>>

\* Buggy shapes: the take after a growth trusts one half of the first look.
CTakeStale ==
    /\ cpc = "grown"
    /\ LET i == IF BUGGY_STALE_NUMBER THEN cnum ELSE LowestFree
       IN i < N /\ Here(i) /\ TakeAt(i)
    /\ IF BUGGY_STALE_SOURCE
          THEN deadsrc' = (cdup /\ ~srcok)
          ELSE SrcLive /\ UNCHANGED deadsrc

\* Correct shape: the fallible work ends in an install or an unreserve.
CInstall ==
    /\ cpc = "held"
    /\ slot[cnum] = "reserved"
    /\ slot' = [slot EXCEPT ![cnum] = "mine"]
    /\ cpc' = "done"
    /\ published' = TRUE
    /\ UNCHANGED <<cnum, foreign_closed, made, cdup, srcok, overwrote, deadsrc>>

CUnreserve ==
    /\ cpc = "held"
    /\ slot[cnum] = "reserved"
    /\ slot' = [slot EXCEPT ![cnum] = "free"]
    /\ cpc' = "failed"
    /\ UNCHANGED <<cnum, foreign_closed, published, made, cdup, srcok, overwrote, deadsrc>>

\* Buggy shape: the object was live from the take; a failure closes the NUMBER.
CSucceedPublished ==
    /\ cpc = "published"
    /\ cpc' = "done"
    /\ UNCHANGED <<slot, cnum, foreign_closed, published, made, cdup, srcok, overwrote, deadsrc>>

CFailByNumber ==
    /\ cpc = "published"
    /\ foreign_closed' = (slot[cnum] = "peer")
    /\ slot' = [slot EXCEPT ![cnum] = "free"]
    /\ cpc' = "failed"
    /\ UNCHANGED <<cnum, published, made, cdup, srcok, overwrote, deadsrc>>

\* ---- the peer thread (EL0's whole reach over the table) ----
PClose(i) ==
    /\ slot[i] \in {"mine", "peer"}  \* a reserved number answers EBADF
    /\ slot' = [slot EXCEPT ![i] = "free"]
    /\ srcok' = (srcok /\ i # 0)
    /\ UNCHANGED <<cpc, cnum, foreign_closed, published, made, cdup, overwrote, deadsrc>>

PAlloc ==
    /\ LowestFree < N
    /\ Here(LowestFree)
    /\ slot' = [slot EXCEPT ![LowestFree] = "peer"]
    /\ UNCHANGED <<cpc, cnum, foreign_closed, published, made, cdup, srcok, overwrote, deadsrc>>

PDup3(i) ==
    /\ Here(i)
    /\ BUGGY_DUP3_TAKES_RESERVED \/ slot[i] # "reserved"   \* else EBUSY
    /\ slot' = [slot EXCEPT ![i] = "peer"]
    /\ srcok' = (srcok /\ i # 0)
    /\ UNCHANGED <<cpc, cnum, foreign_closed, published, made, cdup, overwrote, deadsrc>>

\* Any block: a peer's dup3 onto a far number makes that number's block.
PGrow(b) ==
    /\ b \notin made
    /\ made' = made \cup {b}
    /\ UNCHANGED <<slot, cpc, cnum, foreign_closed, published, cdup, srcok, overwrote, deadsrc>>

Next ==
    \/ CTake \/ CInstall \/ CUnreserve \/ CSucceedPublished \/ CFailByNumber
    \/ CLook \/ CBadSource \/ CGrow \/ CNoPage \/ CTakeStale
    \/ \E i \in Slots : PClose(i) \/ PDup3(i)
    \/ \E b \in Blocks : PGrow(b)
    \/ PAlloc

Spec == Init /\ [][Next]_vars

NoForeignClose == ~foreign_closed
FailedPublishesNothing == (cpc = "failed") => ~published
InstallFillsOwnReservation == (cpc = "held") => slot[cnum] = "reserved"
NoPeerOverwritten == ~overwrote
SourceLiveAtTake == ~deadsrc
MissingReadsFree == \A i \in Slots : ~Here(i) => slot[i] = "free"
====
