---- MODULE capacity ----
(***************************************************************************)
(* Thylacine -- the I-32 page-accounting conservation law (B-1a', 2026-09-23) *)
(* and the anonymous-mapping merge that reuses offsets (B-3e, 2026-10-19)    *)
(*                                                                         *)
(* One address space, one lazy reservation ("old") that a MAP_FIXED window  *)
(* ("new") may be overlaid into, and the page_count that charges it.        *)
(* ARCH 6.5 "Capacity" states the bar in prose: memory a program            *)
(* relinquishes RETURNS to the system, so its footprint shrinks. The kernel  *)
(* half of that bar is an accounting law, and this module is that law       *)
(* written down where a model checker can break it:                         *)
(*                                                                         *)
(*   ChargeConserved  page_count == the number of resident slots, always.   *)
(*   NoOrphan         a resident slot is always reachable through a live    *)
(*                    mapping -- because the ONLY refund paths (a detach, a  *)
(*                    decommit) walk MAPPINGS, and burrow_free_internal is   *)
(*                    Proc-agnostic: it frees a resident page but cannot     *)
(*                    uncharge it. A slot that loses its mapping while still *)
(*                    resident is therefore charged for the rest of the      *)
(*                    address space's life. That is exactly the B-1a audit's *)
(*                    F5, and exactly the pre-B-1a piece-detach bug before   *)
(*                    it.                                                    *)
(*                                                                         *)
(* B-3e (ARCH 6.5 "Adjacent anonymous mappings merge") adds the one         *)
(* operation that maps an offset of a LIVE Burrow again after it was        *)
(* unmapped: a fresh reservation that extends a neighbour's Burrow instead  *)
(* of minting one. Two more laws say when that is sound:                    *)
(*                                                                         *)
(*   NoAlias          no offset of a Burrow is mapped at two addresses. An  *)
(*                    alias is a page in two places: the detach of one       *)
(*                    releases the page while the other still maps it.       *)
(*                    The extension keeps it by the ONE-BIAS rule -- every   *)
(*                    mapping of an anonymous lazy Burrow places offset 0 at *)
(*                    one address, so a free address names an offset no     *)
(*                    mapping covers.                                       *)
(*   ZeroRead         at a free address, no live Burrow holds a page at the *)
(*                    offset that address names -- so whatever Burrow an    *)
(*                    extension reuses, the new mapping reads zero. It      *)
(*                    follows from NoOrphan plus the bias, and it is what    *)
(*                    the kernel's own pre-extension check asserts.          *)
(*                                                                         *)
(* A long unmap (2026-12-25) takes its range from the addresses in one     *)
(* step and gives the pages back afterwards, a piece at a time with the    *)
(* lock free. What it has still to give back is `leaving`: mappings that   *)
(* no address names any more, which hold their pages, their charge and     *)
(* their Burrow until ReleaseLeft. So a page is reachable through an       *)
(* address OR through what is leaving, and an extension must not map an    *)
(* offset whose page is on its way out: the release would take the new     *)
(* mapping's page.                                                         *)
(*                                                                         *)
(* A commit (SYS_BURROW_COMMIT, 2026-12-26) pays for pages before they are  *)
(* there: all that a range lacks in one step, then the pages one by one    *)
(* with the lock free in between. So the first law has a second term,      *)
(* `held`, and four more say what the call promises:                       *)
(*                                                                         *)
(*   WholeOrNothing   once it has paid, nothing it still needs can be       *)
(*                    refused, unless the program itself gives back a part  *)
(*                    of the range meanwhile.                               *)
(*   PutIsThere       what it has passed is resident: the 0 is true.        *)
(*   NoLostWrite      no page that a thread wrote to is taken out by the    *)
(*                    kernel's own doing. A commit that undid itself would.  *)
(*   UnderLimit       nothing is charged past the limit.                    *)
(*                                                                         *)
(* Modeling decisions:                                                     *)
(*                                                                         *)
(*   The window's pages are the set Slots, which is ALSO each Burrow's     *)
(*   offset set: both Burrows sit at bias 0, so address a names offset a.  *)
(*   `at[a]` is what address a maps -- <<b, s>>, or Free. A VMA piece is a  *)
(*   run of addresses; the range detach, the protect split and the D-3b    *)
(*   replace all reduce to "which addresses map which offsets", which is   *)
(*   all the accounting can see. Pieces, merges of pieces and prots are    *)
(*   below this model, and so is ADJACENCY: an Extend may reuse ANY live   *)
(*   Burrow, which over-approximates the kernel (a neighbour only) and is  *)
(*   sound for these safety properties.                                    *)
(*                                                                         *)
(*   The Burrow frees when its LAST mapped address goes (mapping_count ->  *)
(*   0, handle_count already 0: the Tier-1 shape). The free drops every     *)
(*   resident page -- and leaves `charge` alone, which is the load-bearing  *)
(*   fact: burrow_free_internal has no Proc to refund. So every path that   *)
(*   unmaps a slot MUST release it first (free + uncharge), or the charge   *)
(*   outlives the page.                                                     *)
(*                                                                         *)
(*   Metadata (the pagemap's node pages, and the nodes an extension's       *)
(*   growth adds) is charged and released by the same paths and is not     *)
(*   modeled separately: it rides the slot it indexes.                      *)
(*                                                                         *)
(* Buggy-config matrix (executable documentation):                         *)
(*                                                                         *)
(*   capacity.cfg                          all flags FALSE -- all hold.     *)
(*   capacity_buggy_replace_orphans.cfg    BUGGY_REPLACE_KEEPS_ORPHANS --   *)
(*       the window's slots of the OLD Burrow stay resident + charged after *)
(*       the swap (B-1a audit F5). NoOrphan violated at the Replace.        *)
(*   capacity_buggy_detach_no_refund.cfg   BUGGY_DETACH_NO_REFUND -- a      *)
(*       detach unmaps a resident slot without releasing it (the shape the  *)
(*       B-1a lazy-piece refund replaced). NoOrphan violated at the Detach. *)
(*   capacity_buggy_extend_alias.cfg       BUGGY_EXTEND_ALIAS -- the        *)
(*       extension maps WHATEVER offset it is handed, not the one the       *)
(*       Burrow's bias names (a second bias: an mremap, or a map of the     *)
(*       same Burrow at another address). NoAlias violated at the Extend,   *)
(*       with ChargeConserved, NoOrphan and ZeroRead all HOLDING -- the     *)
(*       accounting cannot see an alias.                                    *)
(*   capacity_buggy_extend_over_leaving.cfg  BUGGY_EXTEND_OVER_LEAVING --  *)
(*       the extension takes a Burrow of which something is leaving.        *)
(*       NoAlias violated at the Extend, the others HOLDING.                *)
(*                                                                         *)
(*   capacity_commit.cfg                   COMMITS, three slots, a limit   *)
(*       that can refuse -- all hold. The others have COMMITS FALSE and     *)
(*       their old state counts.                                            *)
(*   capacity_buggy_commit_pays_as_it_goes.cfg, _undoes.cfg,                *)
(*   _keeps_surplus.cfg                    WholeOrNothing, NoLostWrite and  *)
(*       ChargeConserved violated, in that order of names.                  *)
(*                                                                         *)
(* Maps to the code (specs/SPEC-TO-CODE.md, "capacity.tla"):               *)
(*   Touch    -> arch/arm64/fault.c, the ANON_LAZY miss (charge, alloc,    *)
(*               pagemap_install)                                           *)
(*   Decommit -> kernel/burrow.c::release_in_pieces (SYS_BURROW_DECOMMIT)  *)
(*   Detach   -> kernel/vma.c::vma_detach_range_in, phase 3: the ANON_LAZY  *)
(*               release (burrow_release_lazy_range_in) BEFORE the          *)
(*               geometry change; the free is vma_free_deferred's last drop *)
(*   Replace  -> kernel/vma.c::vma_replace_range_in = detach the window,    *)
(*               then insert the new mapping (F5 closed by construction)    *)
(*   Unmap, ReplaceLeft -> kernel/vma.c::detach_in without at_once, from    *)
(*               vma_unmap_in and vma_replace_gone_in: past the first 256   *)
(*               pages a mapping goes to vma_gone.leaving as it is          *)
(*   ReleaseLeft -> kernel/vma.c::vma_leaving_piece_in, by burrow_gone_end, *)
(*               and by a fork and another long unmap (burrow.c, ready_in)  *)
(*   Extend   -> kernel/vma.c::vma_extend_anon_in, reached from the lazy    *)
(*               reservation core (SYS_BURROW_RESERVE, _ATTACH_LAZY); the  *)
(*               bias is the Burrow's lazy_va0, stamped and checked in      *)
(*               vma_insert_in (a second bias bars the Burrow from any      *)
(*               Extend); ZeroRead is its pre-extension empty check         *)
(*   CommitPay, CommitMore -> kernel/burrow.c::burrow_commit (count, pay,  *)
(*               fetch); CommitPut -> its piece under as->lock, through the  *)
(*               ANON_LAZY fault arm, handed the stock; CommitEnd -> the    *)
(*               stock's return                                             *)
(***************************************************************************)
EXTENDS Naturals, FiniteSets

CONSTANTS
    Slots,                          \* the window's pages = each Burrow's offsets (>= 1)
    BUGGY_REPLACE_KEEPS_ORPHANS,    \* BOOLEAN
    BUGGY_DETACH_NO_REFUND,         \* BOOLEAN
    BUGGY_EXTEND_ALIAS,             \* BOOLEAN
    BUGGY_EXTEND_OVER_LEAVING,      \* BOOLEAN
    COMMITS,                        \* BOOLEAN: programs commit, and write
    Limit,                          \* the most that may be charged
    BUGGY_COMMIT_PAYS_AS_IT_GOES,   \* BOOLEAN
    BUGGY_COMMIT_UNDOES,            \* BOOLEAN
    BUGGY_COMMIT_KEEPS_SURPLUS      \* BOOLEAN

ASSUME Cardinality(Slots) >= 1
ASSUME BUGGY_REPLACE_KEEPS_ORPHANS \in BOOLEAN
ASSUME BUGGY_DETACH_NO_REFUND \in BOOLEAN
ASSUME BUGGY_EXTEND_ALIAS \in BOOLEAN
ASSUME BUGGY_EXTEND_OVER_LEAVING \in BOOLEAN
ASSUME COMMITS \in BOOLEAN
ASSUME Limit \in Nat
ASSUME BUGGY_COMMIT_PAYS_AS_IT_GOES \in BOOLEAN
ASSUME BUGGY_COMMIT_UNDOES \in BOOLEAN
ASSUME BUGGY_COMMIT_KEEPS_SURPLUS \in BOOLEAN

Burrows == {"old", "new"}

Free == <<"free", "free">>          \* an address no mapping covers

VARIABLES
    live,       \* [Burrows -> BOOLEAN]: the Burrow exists (a mapping holds it)
    at,         \* [Slots -> (Burrows \X Slots) \cup {Free}]: what each address maps
    leaving,    \* SUBSET (Burrows \X Slots): what an unmap took and still holds
    resident,   \* [Burrows -> [Slots -> BOOLEAN]]: offset holds a page
    charge,     \* Nat: the address space's page_count
    range,      \* SUBSET Slots: what the commit under way was asked for; {} is none
    todo,       \* SUBSET range: what of it has not been put in yet
    held,       \* Nat: pages that commit has paid for and not put in
    put,        \* SUBSET (Burrows \X Slots): what it has put in
    gave,       \* BOOLEAN: the program has given back some of the range meanwhile
    wrote       \* SUBSET (Burrows \X Slots): offsets the program has written to

vars == <<live, at, leaving, resident, charge, range, todo, held, put, gave, wrote>>
commit == <<range, todo, held, put>>

TypeOk ==
    /\ live \in [Burrows -> BOOLEAN]
    /\ at \in [Slots -> (Burrows \X Slots) \cup {Free}]
    /\ leaving \in SUBSET (Burrows \X Slots)
    /\ resident \in [Burrows -> [Slots -> BOOLEAN]]
    /\ charge \in Nat
    /\ range \in SUBSET Slots
    /\ todo \in SUBSET range
    /\ held \in Nat
    /\ put \in SUBSET (Burrows \X Slots)
    /\ gave \in BOOLEAN
    /\ wrote \in SUBSET (Burrows \X Slots)

(* The addresses that map offset s of Burrow b, and whether b is mapped at  *)
(* all in a given `at`.                                                     *)
Mappers(m, b, s) == {a \in Slots : m[a] = <<b, s>>}
MapsAny(m, b) == \E a \in Slots : m[a] # Free /\ m[a][1] = b

(* Whether anything of b is leaving, and whether anything holds b: a       *)
(* mapping that is leaving counts in mapping_count as it always did.       *)
LeavesAny(l, b) == \E s \in Slots : <<b, s>> \in l
Held(m, l, b) == MapsAny(m, b) \/ LeavesAny(l, b)

(***************************************************************************)
(* Init: the reservation is mapped whole, at bias 0, untouched; no window. *)
(***************************************************************************)
Init ==
    /\ live = [b \in Burrows |-> b = "old"]
    /\ at = [a \in Slots |-> <<"old", a>>]
    /\ leaving = {}
    /\ resident = [b \in Burrows |-> [s \in Slots |-> FALSE]]
    /\ charge = 0
    /\ range = {} /\ todo = {} /\ held = 0 /\ put = {} /\ gave = FALSE
    /\ wrote = {}

(* The program takes the page or the mapping of address a away by itself: *)
(* what was written there is given up, and a commit whose range has a may *)
(* find something missing that it did not count.                         *)
GivesBack(a) ==
    /\ gave' = (gave \/ a \in range)
    /\ wrote' = {m \in wrote : resident'[m[1]][m[2]]}
    /\ UNCHANGED commit
NotCommit == UNCHANGED <<range, todo, held, put, gave, wrote>>

ResidentCount == Cardinality({<<b, s>> \in Burrows \X Slots : resident[b][s]})

(***************************************************************************)
(* Touch(a) -- the demand-zero fault at address a: a page is allocated for *)
(* the offset a maps, and charged (page_count == true RSS).                *)
(***************************************************************************)
Touch(a) ==
    LET m == at[a] IN
    /\ m # Free
    /\ live[m[1]] /\ ~resident[m[1]][m[2]]
    /\ charge < Limit
    /\ resident' = [resident EXCEPT ![m[1]][m[2]] = TRUE]
    /\ charge' = charge + 1
    /\ UNCHANGED <<live, at, leaving>>
    /\ NotCommit

(***************************************************************************)
(* Decommit(a) -- madvise(DONTNEED): the page under a mapped address is    *)
(* freed and uncharged; the mapping stays.                                 *)
(***************************************************************************)
Decommit(a) ==
    LET m == at[a] IN
    /\ m # Free
    /\ live[m[1]] /\ resident[m[1]][m[2]]
    /\ resident' = [resident EXCEPT ![m[1]][m[2]] = FALSE]
    /\ charge' = charge - 1
    /\ UNCHANGED <<live, at, leaving>>
    /\ GivesBack(a)

(***************************************************************************)
(* The two-step every unmapping path is built from: release the offset's   *)
(* page and its charge, then unmap the address. The Burrow frees when no   *)
(* address maps it any more and nothing of it is leaving: its remaining    *)
(* resident pages are dropped                                              *)
(* (burrow_free_internal walks the pagemap) but `charge` is NOT touched -- *)
(* the free has no Proc.                                                   *)
(***************************************************************************)
ReleaseCost(b, s) == IF resident[b][s] THEN 1 ELSE 0

(* The free that follows a Burrow's last unmap, applied to a `resident`     *)
(* function that may already have had the unmapped offset released.        *)
FreeIfLast(b, m2, l2, res) ==
    IF Held(m2, l2, b) THEN res ELSE [res EXCEPT ![b] = [t \in Slots |-> FALSE]]

(***************************************************************************)
(* Detach(a) -- the range detach over one address: release the page of     *)
(* the offset it maps (free + uncharge) BEFORE the geometry changes, then  *)
(* unmap; if that was the Burrow's last mapped address the Burrow frees.   *)
(*                                                                         *)
(* BUGGY_DETACH_NO_REFUND skips the release: the offset is unmapped        *)
(* resident and charged, and nothing can ever refund it.                   *)
(***************************************************************************)
Detach(a) ==
    LET m == at[a] IN
    /\ m # Free
    /\ live[m[1]]
    /\ LET b        == m[1]
           s        == m[2]
           m2       == [at EXCEPT ![a] = Free]
           released == IF BUGGY_DETACH_NO_REFUND
                       THEN resident
                       ELSE [resident EXCEPT ![b][s] = FALSE]
           cost     == IF BUGGY_DETACH_NO_REFUND THEN 0 ELSE ReleaseCost(b, s)
       IN /\ at' = m2
          /\ resident' = FreeIfLast(b, m2, leaving, released)
          /\ charge' = charge - cost
          /\ live' = [live EXCEPT ![b] = Held(m2, leaving, b)]
          /\ UNCHANGED leaving
          /\ GivesBack(a)

(***************************************************************************)
(* Replace(a) -- the D-3b MAP_FIXED window over one address of the old     *)
(* reservation: the "new" Burrow takes the address over, at bias 0. As     *)
(* built at B-1a', this is a detach of the window followed by an insert,   *)
(* so the old Burrow's offset is released before it stops being mapped.   *)
(*                                                                         *)
(* The kernel mints a Burrow for each window. Here one name stands for all *)
(* of them, so it is not mapped again while some of it is leaving.         *)
(*                                                                         *)
(* BUGGY_REPLACE_KEEPS_ORPHANS is the D-3b surgery as it stood before       *)
(* B-1a': the old VMA is cut around the window and the old Burrow's slots   *)
(* under it stay resident and charged (only their PTEs went). The B-1a      *)
(* audit's F5.                                                              *)
(***************************************************************************)
Replace(a) ==
    LET m == at[a] IN
    /\ m # Free
    /\ m[1] = "old"
    /\ live["old"]
    /\ ~LeavesAny(leaving, "new")
    /\ LET s        == m[2]
           m2       == [at EXCEPT ![a] = <<"new", a>>]
           released == IF BUGGY_REPLACE_KEEPS_ORPHANS
                       THEN resident
                       ELSE [resident EXCEPT !["old"][s] = FALSE]
           cost     == IF BUGGY_REPLACE_KEEPS_ORPHANS THEN 0 ELSE ReleaseCost("old", s)
       IN /\ at' = m2
          /\ resident' = FreeIfLast("old", m2, leaving, released)
          /\ charge' = charge - cost
          /\ live' = [live EXCEPT !["old"] = Held(m2, leaving, "old"), !["new"] = TRUE]
          /\ UNCHANGED leaving
          /\ GivesBack(a)

(***************************************************************************)
(* Unmap(a) -- the long form of Detach: the address is free at once, and   *)
(* the mapping leaves with its page, its charge and its hold on the        *)
(* Burrow. ReplaceLeft(a) is the same under a MAP_FIXED window.            *)
(***************************************************************************)
Unmap(a) ==
    /\ at[a] # Free
    /\ at' = [at EXCEPT ![a] = Free]
    /\ leaving' = leaving \cup {at[a]}
    /\ UNCHANGED <<live, resident, charge>>
    /\ GivesBack(a)

ReplaceLeft(a) ==
    /\ at[a] # Free
    /\ at[a][1] = "old"
    /\ ~LeavesAny(leaving, "new")
    /\ at' = [at EXCEPT ![a] = <<"new", a>>]
    /\ leaving' = leaving \cup {at[a]}
    /\ live' = [live EXCEPT !["new"] = TRUE]
    /\ UNCHANGED <<resident, charge>>
    /\ GivesBack(a)

(***************************************************************************)
(* ReleaseLeft(m) -- one step of the giving back: the page and its charge, *)
(* then the hold on the Burrow, which frees with the last of its holders.  *)
(***************************************************************************)
ReleaseLeft(m) ==
    /\ m \in leaving
    /\ LET b  == m[1]
           l2 == leaving \ {m}
       IN /\ leaving' = l2
          /\ resident' = FreeIfLast(b, at, l2, [resident EXCEPT ![b][m[2]] = FALSE])
          /\ charge' = charge - ReleaseCost(b, m[2])
          /\ live' = [live EXCEPT ![b] = Held(at, l2, b)]
          /\ wrote' = {w \in wrote : resident'[w[1]][w[2]]}
          /\ UNCHANGED <<at, range, todo, held, put, gave>>

(***************************************************************************)
(* Extend(a, b) -- a fresh reservation lands at the free address a and is  *)
(* served by extending the LIVE Burrow b instead of minting one (the       *)
(* neighbour's Burrow, in the kernel). Nothing is charged: a reservation   *)
(* is free, and the page comes at the first Touch.                         *)
(*                                                                         *)
(* The offset is the one b's bias names for a -- offset a, at bias 0 --    *)
(* and the kernel checks it holds no page before mapping it (the guard is  *)
(* a precondition here; in the kernel a page there is an extinction).      *)
(* BUGGY_EXTEND_ALIAS takes WHATEVER offset it is handed: a second bias.   *)
(*                                                                         *)
(* A Burrow of which something is leaving is not extended: it has more     *)
(* mappings than the space's list shows. BUGGY_EXTEND_OVER_LEAVING does    *)
(* not look.                                                               *)
(***************************************************************************)
Extend(a, b) ==
    /\ at[a] = Free
    /\ live[b]
    /\ BUGGY_EXTEND_OVER_LEAVING \/ ~LeavesAny(leaving, b)
    /\ \E s \in Slots :
        /\ IF BUGGY_EXTEND_ALIAS THEN TRUE ELSE s = a
        /\ ~resident[b][s]
        /\ at' = [at EXCEPT ![a] = <<b, s>>]
    /\ UNCHANGED <<live, leaving, resident, charge>>
    /\ NotCommit

(***************************************************************************)
(* Write(a) -- the program, or a sibling thread of the one that commits,   *)
(* writes to a page that is there. No step of the kernel's may lose it.    *)
(***************************************************************************)
Write(a) ==
    /\ COMMITS
    /\ at[a] # Free /\ resident[at[a][1]][at[a][2]]
    /\ wrote' = wrote \cup {at[a]}
    /\ UNCHANGED <<live, at, leaving, resident, charge, range, todo, held, put, gave>>

(***************************************************************************)
(* A commit (SYS_BURROW_COMMIT): all of a mapped range, or nothing. It     *)
(* pays for what the range lacks in one step, puts the pages in one at a   *)
(* time with the lock free in between, and gives back what it did not use. *)
(* While it runs `held` pages are charged and not resident.                *)
(*                                                                         *)
(* A payment past the limit is no step at all: refused, nothing changed.   *)
(* The kernel looks for room in all three places first and charges then;   *)
(* only a race between the two lets a refused one hold anything, and that  *)
(* moment is not a state here.                                             *)
(* BUGGY_COMMIT_PAYS_AS_IT_GOES starts with nothing paid.                  *)
(***************************************************************************)
Lacks(R) == {a \in R : at[a] # Free /\ ~resident[at[a][1]][at[a][2]]}

CommitPay(R) ==
    /\ COMMITS
    /\ range = {} /\ R # {}
    /\ \A a \in R : at[a] # Free
    /\ LET n == IF BUGGY_COMMIT_PAYS_AS_IT_GOES THEN 0 ELSE Cardinality(Lacks(R))
       IN /\ charge + n <= Limit
          /\ charge' = charge + n
          /\ held' = n
    /\ range' = R /\ todo' = R /\ put' = {} /\ gave' = FALSE
    /\ UNCHANGED <<live, at, leaving, resident, wrote>>

(* One address: a page of the call's goes in if there is none yet. What a *)
(* sibling touched or unmapped meanwhile is passed over.                  *)
CommitPut(a) ==
    /\ a \in todo
    /\ todo' = todo \ {a}
    /\ IF a \in Lacks(todo)
       THEN /\ held > 0
            /\ held' = held - 1
            /\ resident' = [resident EXCEPT ![at[a][1]][at[a][2]] = TRUE]
            /\ put' = put \cup {at[a]}
       ELSE UNCHANGED <<held, resident, put>>
    /\ UNCHANGED <<live, at, leaving, charge, range, gave, wrote>>

(* The call has fewer pages than the rest lacks, and pays for one more.   *)
CommitMore ==
    /\ held < Cardinality(Lacks(todo))
    /\ charge < Limit
    /\ charge' = charge + 1 /\ held' = held + 1
    /\ UNCHANGED <<live, at, leaving, resident, range, todo, put, gave, wrote>>

(* The end: all is in, or a further payment is refused. What is held goes *)
(* back; what is in stays. BUGGY_COMMIT_UNDOES takes it out again on a     *)
(* refusal, to have changed nothing. BUGGY_COMMIT_KEEPS_SURPLUS forgets    *)
(* what a sibling's touch left over.                                       *)
CommitEnd ==
    /\ range # {}
    /\ LET refused == held < Cardinality(Lacks(todo)) /\ charge >= Limit
           back    == IF refused /\ BUGGY_COMMIT_UNDOES
                      THEN {m \in put : resident[m[1]][m[2]]} ELSE {}
       IN /\ todo = {} \/ refused
          /\ resident' = [b \in Burrows |-> [s \in Slots |-> resident[b][s] /\ <<b, s>> \notin back]]
          /\ charge' = charge - Cardinality(back)
                       - (IF BUGGY_COMMIT_KEEPS_SURPLUS THEN 0 ELSE held)
    /\ range' = {} /\ todo' = {} /\ held' = 0 /\ put' = {} /\ gave' = FALSE
    /\ UNCHANGED <<live, at, leaving, wrote>>

Next ==
    \/ \E a \in Slots : Touch(a)
    \/ \E a \in Slots : Decommit(a)
    \/ \E a \in Slots : Detach(a)
    \/ \E a \in Slots : Replace(a)
    \/ \E a \in Slots, b \in Burrows : Extend(a, b)
    \/ \E a \in Slots : Unmap(a)
    \/ \E a \in Slots : ReplaceLeft(a)
    \/ \E m \in Burrows \X Slots : ReleaseLeft(m)
    \/ \E a \in Slots : Write(a)
    \/ \E R \in SUBSET Slots : CommitPay(R)
    \/ \E a \in Slots : CommitPut(a)
    \/ CommitMore
    \/ CommitEnd

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* ============================== INVARIANTS ============================== *)
(***************************************************************************)

(* Every resident page is charged, and so is each that a commit holds and *)
(* has not put in; nothing else is. With no commit page_count == RSS.      *)
ChargeConserved == charge = ResidentCount + held

(* A commit that nobody gave pages away under has all it needs in hand, so *)
(* nothing after its payment can be refused: it is whole, or was nothing.  *)
WholeOrNothing == ~gave => held >= Cardinality(Lacks(todo))

(* And what it has passed is there: the 0 it answers is true.              *)
PutIsThere == ~gave => Lacks(range \ todo) = {}

(* What the program wrote stays until the program gives it back.           *)
NoLostWrite == \A m \in wrote : resident[m[1]][m[2]]

UnderLimit == charge <= Limit

(* A resident page is always reachable, through a mapped address or        *)
(* through what is leaving, so a detach, a decommit or a ReleaseLeft can   *)
(* still refund it. The moment this fails the page is charged for the      *)
(* address space's life -- the F5 shape.                                   *)
NoOrphan == \A b \in Burrows, s \in Slots :
    resident[b][s] => Mappers(at, b, s) # {} \/ <<b, s>> \in leaving

(* A live Burrow is mapped or something of it is leaving; a dead one has   *)
(* neither, and no pages.                                                  *)
LiveIsMapped == \A b \in Burrows : live[b] <=> Held(at, leaving, b)

(* No offset is mapped at two addresses, nor at one while it is leaving.   *)
NoAlias == \A b \in Burrows, s \in Slots :
    Cardinality(Mappers(at, b, s)) + (IF <<b, s>> \in leaving THEN 1 ELSE 0) <= 1

(* A free address names, in every live Burrow an extension may take, an    *)
(* offset that holds no page: it reads zero whichever Burrow it reuses.    *)
ZeroRead == \A a \in Slots, b \in Burrows :
    (at[a] = Free /\ live[b] /\ ~LeavesAny(leaving, b)) => ~resident[b][a]

Invariants ==
    /\ TypeOk
    /\ ChargeConserved
    /\ NoOrphan
    /\ LiveIsMapped
    /\ NoAlias
    /\ ZeroRead
    /\ WholeOrNothing
    /\ PutIsThere
    /\ NoLostWrite
    /\ UnderLimit

====
