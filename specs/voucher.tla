---- MODULE voucher ----
(***************************************************************************)
(* Thylacine memory accounts -- vouchers (MM-2,                            *)
(* docs/SHARED-MEMORY-ACCOUNTING.md sections 5 and 13, kernel/voucher.c).  *)
(*                                                                         *)
(* A client sets pages of its account aside at its end of a connection,    *)
(* and the server at the other end allocates from them. The pages are      *)
(* RESERVED on the account until a block takes them, when they are USED,   *)
(* or until they are given back. A server's call draws pages from the      *)
(* voucher first, allocates, spends what it allocated and ends the draw;   *)
(* meanwhile the voucher may be closed by its maker, by the maker's exit   *)
(* or exec, or by the end of the connection.                               *)
(*                                                                         *)
(* The voucher list's lock and the account tree's are never held together, *)
(* so whatever moves pages between the two is two steps, and each step     *)
(* below is one hold of one lock. The account's other pages are the ones   *)
(* its programs allocate for themselves (section 16, step (f)): one step,  *)
(* the question and the charge in one hold of the tree lock.               *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*   Conserved -- what an account has reserved is what its vouchers and    *)
(*       the draws from them still hold: nothing lost, nothing twice.      *)
(*   UsedIsBlocks -- what it uses is the blocks that were paid for and     *)
(*       the pages its programs took themselves.                           *)
(*   WithinLimit -- reserved and used together stay within the limit, so   *)
(*       pages set aside are there when they are needed.                   *)
(*   NoneAfterEnd -- a connection that has ended has no voucher.           *)
(*   OneNumber -- a number names one voucher of a connection.              *)
(*                                                                         *)
(* EACH BUGGY_* FLAG HAS A CFG THAT GOES RED.                              *)
(*                                                                         *)
(* ABSTRACTIONS. One connection and one class. Numbers are drawn from a    *)
(* set small enough to be drawn again, which 64 random bits never are in   *)
(* practice: that is what the comparison of accounts in End stands for.    *)
(* An account's chain is one account; the walk up is retain.tla's subject  *)
(* and the host model's (vouchers' model.c compares every level). The      *)
(* limit stands from the start: one that is set later leaves what was      *)
(* charged before it, and account_admit's look without the lock is that.   *)
(***************************************************************************)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS
    Payers,                     \* accounts
    Slots,                      \* voucher records
    Calls,                      \* a server's calls
    Numbers,
    Limit,                      \* pages an account may have
    BUGGY_ROOM_FORGETS_RESERVED,\* a reservation looks only at what is used
    BUGGY_SPEND_IN_TWO,         \* reserved goes down in one hold, used up in the next
    BUGGY_SPEND_KEEPS_RESERVED, \* a spent block stays set aside as well
    BUGGY_REST_LOST,            \* what a draw did not spend is forgotten
    BUGGY_REST_TWICE,           \* it goes to the voucher and to the account
    BUGGY_REST_TO_NUMBER,       \* it goes to whoever has the number now
    BUGGY_CLOSE_GIVES_DRAWN,    \* a close gives back what a call has drawn too
    BUGGY_ENTER_AFTER_END,      \* a voucher enters a connection that has ended
    BUGGY_NUMBER_TAKEN,         \* a live number is given again
    BUGGY_OWN_FORGETS_RESERVED  \* a program's own page looks only at what is used

VARIABLES
    reserved, used,             \* [Payers -> Int]
    self,                       \* [Payers -> Int]: pages its programs took themselves
    slot,                       \* [Slots -> {"none", "made", "on", "off"}]
    own, num, left, was,        \* per slot: payer, number, pages, pages at first
    step,                       \* [Calls -> {"idle", "drawn", "between", "ending", "giving"}]
    payer, from, pages,         \* per call: struct funding
    block,                      \* per call: pages of the block it made
    ended                       \* the connection is gone

Same == Permutations(Slots) \cup Permutations(Calls)

vars == <<reserved, used, self, slot, own, num, left, was, step, payer, from, pages, block, ended>>
fund == <<payer, from, pages>>
rec  == <<own, num, left, was>>

AnyPayer  == CHOOSE p \in Payers : TRUE
AnyNumber == CHOOSE n \in Numbers : TRUE

Init ==
    /\ reserved = [p \in Payers |-> 0]
    /\ used     = [p \in Payers |-> 0]
    /\ self     = [p \in Payers |-> 0]
    /\ slot     = [s \in Slots |-> "none"]
    /\ own      = [s \in Slots |-> AnyPayer]
    /\ num      = [s \in Slots |-> AnyNumber]
    /\ left     = [s \in Slots |-> 0]
    /\ was      = [s \in Slots |-> 0]
    /\ step     = [c \in Calls |-> "idle"]
    /\ payer    = [c \in Calls |-> AnyPayer]
    /\ from     = [c \in Calls |-> AnyNumber]
    /\ pages    = [c \in Calls |-> 0]
    /\ block    = [c \in Calls |-> 0]
    /\ ended    = FALSE

(* account_reserve, before the voucher can be found *)
Reserve(s, p, n) ==
    /\ slot[s] = "none"
    /\ n + used[p] + (IF BUGGY_ROOM_FORGETS_RESERVED THEN 0 ELSE reserved[p]) <= Limit
    /\ reserved' = [reserved EXCEPT ![p] = @ + n]
    /\ slot'     = [slot EXCEPT ![s] = "made"]
    /\ own'      = [own EXCEPT ![s] = p]
    /\ left'     = [left EXCEPT ![s] = n]
    /\ was'      = [was EXCEPT ![s] = n]
    /\ UNCHANGED <<self, used, num, step, fund, block, ended>>

(* voucher_enter *)
Enter(s, n) ==
    /\ slot[s] = "made"
    /\ IF ended /\ ~BUGGY_ENTER_AFTER_END
         THEN slot' = [slot EXCEPT ![s] = "off"] /\ UNCHANGED num
         ELSE /\ BUGGY_NUMBER_TAKEN \/ \A t \in Slots : slot[t] = "on" => num[t] # n
              /\ slot' = [slot EXCEPT ![s] = "on"]
              /\ num'  = [num EXCEPT ![s] = n]
    /\ UNCHANGED <<self, reserved, used, own, left, was, step, fund, block, ended>>

(* voucher_draw *)
Draw(c, s, n) ==
    /\ step[c] = "idle" /\ block[c] = 0
    /\ slot[s] = "on" /\ left[s] >= n
    /\ left'  = [left EXCEPT ![s] = @ - n]
    /\ step'  = [step EXCEPT ![c] = "drawn"]
    /\ payer' = [payer EXCEPT ![c] = own[s]]
    /\ from'  = [from EXCEPT ![c] = num[s]]
    /\ pages' = [pages EXCEPT ![c] = n]
    /\ UNCHANGED <<self, reserved, used, slot, own, num, was, block, ended>>

(* No memory, or no room for the handle. *)
Refused(c) ==
    /\ step[c] = "drawn"
    /\ step' = [step EXCEPT ![c] = "ending"]
    /\ UNCHANGED <<self, reserved, used, slot, rec, fund, block, ended>>

(* funding_spend: account_sponsor_reserved, one hold of the tree lock. The  *)
(* block may be smaller than the draw.                                      *)
Spend(c, n) ==
    /\ step[c] = "drawn" /\ pages[c] >= n
    /\ reserved' = IF BUGGY_SPEND_KEEPS_RESERVED THEN reserved
                   ELSE [reserved EXCEPT ![payer[c]] = @ - n]
    /\ used'     = IF BUGGY_SPEND_IN_TWO THEN used ELSE [used EXCEPT ![payer[c]] = @ + n]
    /\ pages'    = [pages EXCEPT ![c] = @ - n]
    /\ block'    = [block EXCEPT ![c] = n]
    /\ step'     = [step EXCEPT ![c] = IF BUGGY_SPEND_IN_TWO THEN "between" ELSE "ending"]
    /\ UNCHANGED <<self, slot, rec, payer, from, ended>>
SpendRest(c) ==
    /\ step[c] = "between"
    /\ used' = [used EXCEPT ![payer[c]] = @ + block[c]]
    /\ step' = [step EXCEPT ![c] = "ending"]
    /\ UNCHANGED <<self, reserved, slot, rec, fund, block, ended>>

(* A call at rest forgets what it held, so equal situations are one state;  *)
(* a block keeps its payer.                                                 *)
Rest(c, blk) ==
    /\ pages' = [pages EXCEPT ![c] = 0]
    /\ from'  = [from EXCEPT ![c] = AnyNumber]
    /\ payer' = IF blk = 0 THEN [payer EXCEPT ![c] = AnyPayer] ELSE payer

(* funding_end, first under the list's lock: back to the voucher if it is   *)
(* still there ...                                                          *)
End(c) ==
    LET here == {s \in Slots : slot[s] = "on" /\ num[s] = from[c]
                                 /\ (own[s] = payer[c] \/ BUGGY_REST_TO_NUMBER)}
    IN
    /\ step[c] = "ending"
    /\ step' = [step EXCEPT ![c] = "giving"]
    /\ IF here = {}
         THEN UNCHANGED <<self, left, pages>>
         ELSE /\ left'  = [left EXCEPT ![CHOOSE s \in here : TRUE] = @ + pages[c]]
              /\ pages' = IF BUGGY_REST_TWICE THEN pages ELSE [pages EXCEPT ![c] = 0]
    /\ UNCHANGED <<self, reserved, used, slot, own, num, was, payer, from, block, ended>>
(* ... and otherwise to the account. *)
GiveBack(c) ==
    /\ step[c] = "giving"
    /\ reserved' = IF BUGGY_REST_LOST THEN reserved
                   ELSE [reserved EXCEPT ![payer[c]] = @ - pages[c]]
    /\ step'  = [step EXCEPT ![c] = "idle"]
    /\ Rest(c, block[c])
    /\ UNCHANGED <<self, used, slot, rec, block, ended>>

(* The block's last holder lets go: account_release_block. *)
Free(c) ==
    /\ step[c] = "idle" /\ block[c] > 0
    /\ used'  = [used EXCEPT ![payer[c]] = @ - block[c]]
    /\ block' = [block EXCEPT ![c] = 0]
    /\ Rest(c, 0)
    /\ UNCHANGED <<self, reserved, slot, rec, step, ended>>

(* voucher_close and voucher_take_maker: off the list ... *)
Close(s) ==
    /\ slot[s] = "on"
    /\ slot' = [slot EXCEPT ![s] = "off"]
    /\ UNCHANGED <<self, reserved, used, rec, step, fund, block, ended>>
(* voucher_list_close *)
ConnectionEnds ==
    /\ ~ended
    /\ ended' = TRUE
    /\ slot'  = [s \in Slots |-> IF slot[s] = "on" THEN "off" ELSE slot[s]]
    /\ UNCHANGED <<self, reserved, used, rec, step, fund, block>>
(* ... and then, with no lock held, vouchers_end. *)
VoucherEnds(s) ==
    /\ slot[s] = "off"
    /\ reserved' = [reserved EXCEPT ![own[s]] = @ - (IF BUGGY_CLOSE_GIVES_DRAWN THEN was[s] ELSE left[s])]
    /\ slot' = [slot EXCEPT ![s] = "none"]
    /\ left' = [left EXCEPT ![s] = 0]
    /\ was'  = [was EXCEPT ![s] = 0]
    /\ own'  = [own EXCEPT ![s] = AnyPayer]
    /\ num'  = [num EXCEPT ![s] = AnyNumber]
    /\ UNCHANGED <<self, used, step, fund, block, ended>>

(* account_admit, and the free of what it charged. *)
Own(p, n) ==
    /\ n + used[p] + (IF BUGGY_OWN_FORGETS_RESERVED THEN 0 ELSE reserved[p]) <= Limit
    /\ used' = [used EXCEPT ![p] = @ + n]
    /\ self' = [self EXCEPT ![p] = @ + n]
    /\ UNCHANGED <<reserved, slot, rec, step, fund, block, ended>>
OwnFree(p) ==
    /\ self[p] > 0
    /\ used' = [used EXCEPT ![p] = @ - self[p]]
    /\ self' = [self EXCEPT ![p] = 0]
    /\ UNCHANGED <<reserved, slot, rec, step, fund, block, ended>>

Next ==
    \/ \E s \in Slots, p \in Payers, n \in 1..Limit : Reserve(s, p, n)
    \/ \E s \in Slots, n \in Numbers : Enter(s, n)
    \/ \E c \in Calls, s \in Slots, n \in 1..Limit : Draw(c, s, n)
    \/ \E c \in Calls : Refused(c) \/ SpendRest(c) \/ End(c) \/ GiveBack(c) \/ Free(c)
    \/ \E c \in Calls, n \in 1..Limit : Spend(c, n)
    \/ \E s \in Slots : Close(s) \/ VoucherEnds(s)
    \/ ConnectionEnds
    \/ \E p \in Payers : OwnFree(p) \/ \E n \in 1..Limit : Own(p, n)

Spec == Init /\ [][Next]_vars

RECURSIVE Sum(_, _)
Sum(f, S) == IF S = {} THEN 0 ELSE LET x == CHOOSE x \in S : TRUE IN f[x] + Sum(f, S \ {x})

Conserved == \A p \in Payers :
    reserved[p] = Sum(left, {s \in Slots : slot[s] # "none" /\ own[s] = p})
                  + Sum(pages, {c \in Calls : step[c] # "idle" /\ payer[c] = p})
UsedIsBlocks == \A p \in Payers :
    used[p] = self[p] + Sum(block, {c \in Calls : step[c] # "between" /\ payer[c] = p})
WithinLimit == \A p \in Payers :
    reserved[p] >= 0 /\ reserved[p] + used[p]
        + Sum(block, {c \in Calls : step[c] = "between" /\ payer[c] = p}) <= Limit
NoneAfterEnd == ended => \A s \in Slots : slot[s] # "on"
OneNumber    == \A s, t \in Slots : slot[s] = "on" /\ slot[t] = "on" /\ num[s] = num[t] => s = t

Invariants == Conserved /\ UsedIsBlocks /\ WithinLimit /\ NoneAfterEnd /\ OneNumber

(* What the clean run must be able to get to; each is an invariant that a   *)
(* cfg of its own shows false.                                              *)
Names(c) == {s \in Slots : slot[s] = "on" /\ num[s] = from[c]}
Unspent(c) == step[c] = "ending" /\ pages[c] > 0
NeverHomeAgain   == ~ \E c \in Calls : Unspent(c) /\ \E s \in Names(c) : own[s] = payer[c]
NeverOutlived    == ~ \E c \in Calls : Unspent(c) /\ Names(c) = {}
NeverAnothersNow == ~ \E c \in Calls : Unspent(c) /\ \E s \in Names(c) : own[s] # payer[c]
NeverFullTwice   == ~ \A p \in Payers : reserved[p] + used[p] = Limit
NeverAllThree    == ~ \E p \in Payers : reserved[p] > 0 /\ self[p] > 0 /\ used[p] > self[p]
====
