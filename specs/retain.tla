---- MODULE retain ----
(***************************************************************************)
(* Thylacine memory accounts -- the retention claim (MM-2,                 *)
(* docs/SHARED-MEMORY-ACCOUNTING.md section 16, kernel/retain.c).          *)
(*                                                                         *)
(* An object's memory lives while anybody holds a reference to it. Each    *)
(* account that can keep it alive pays for it once, however many ways it   *)
(* holds it, and so does every ancestor. A UNIT is the record of one       *)
(* object; a MEMBERSHIP joins a unit to an account and counts the claims   *)
(* under that account; the account is charged when the count leaves zero   *)
(* and refunded when it returns there.                                     *)
(*                                                                         *)
(* A holder goes through: a kernel call that has a reference of its own    *)
(* ("call"), the claim ("claimed"), the reference where others can find    *)
(* it ("held"), the claim named for settling ("named"), the reference      *)
(* dropped ("dropped"), the claim settled ("idle" again). The last         *)
(* reference frees the object, so the last two steps cannot be one.        *)
(*                                                                         *)
(* WHAT THIS PINS                                                          *)
(*   NoUnchargedHolder -- while a reference a holder was given exists, its *)
(*       account and every ancestor has a membership and has paid.         *)
(*   OncePerAccount -- a figure is the sum of the objects the account has  *)
(*       a membership of: an alias costs nothing, a parent pays the union. *)
(*   NoLeftover -- a membership has a holder below it.                     *)
(*   AccountsLive -- an account with a claim to settle still exists.       *)
(*   NoUseAfterFree -- no claim is settled through a freed unit.           *)
(*   Paired -- no settle finds a claim missing (account_count_unpaired).   *)
(*   UnitsFreed -- a unit whose object and claims are gone is freed.       *)
(*                                                                         *)
(* An offer's claimer pays before it has a reference (kernel/mycelium.c):  *)
(* it names the maker's claim under the lock ("looked"), makes its own     *)
(* from that name ("paid", retain_from), and looks again. By then the      *)
(* offer and the object may be gone, and the claim it began from settled.  *)
(*                                                                         *)
(* EACH BUGGY_* FLAG HAS A CFG THAT GOES RED. The reference that a name    *)
(* takes on the unit is what a claimer's second step stands on             *)
(* (BUGGY_NAME_NO_REF). A holder's own name could do without it, because   *)
(* its membership keeps the unit, unless some path forgot to claim: with   *)
(* BUGGY_FORK_FROM_ZERO that is a use after free without the reference,    *)
(* and only counted with it.                                               *)
(*                                                                         *)
(* ABSTRACTIONS. Every step under the account tree lock is one action.     *)
(* Setting the spares aside is part of "call", and failing to is GiveUp.   *)
(* A refused claim is GiveUp, or LookGiveUp for an offer's claimer. The     *)
(* tree is fixed: 0 is the root, 1 and 3 its children, 2 a child of 1, and  *)
(* every account has the same limit.                                       *)
(***************************************************************************)
EXTENDS Integers, FiniteSets, TLC

CONSTANTS
    Holders,
    NObjects,                       \* objects are 1..NObjects, and object o keeps o pages
    BUGGY_REFUND_BEFORE_DROP,       \* the claim is settled while the reference still stands
    BUGGY_DEAD_HOLDER_KEEPS_CLAIM,  \* a holder whose Proc is gone drops without settling
    BUGGY_ALIAS_CHARGED_TWICE,      \* every claim is charged, not only an account's first
    BUGGY_FORK_FROM_ZERO,           \* a child gets the parent's reference and no claim
    BUGGY_CLAIM_IN_OBJECT,          \* the unit is freed with the object
    BUGGY_FOOT_ONLY,                \* only the holder's own account, no ancestor
    BUGGY_MEMBER_NO_REF,            \* a membership does not keep its account
    BUGGY_NAME_LEAK,                \* settling forgets the reference the name took
    BUGGY_NAME_NO_REF,              \* naming takes no reference on the unit
    BUGGY_INSTALL_UNPAID,           \* a claimer gets its reference before it has paid
    BUGGY_MISS_KEEPS_CLAIM,         \* one that finds the offer gone does not settle
    Allowed,                        \* pages that an account may keep
    BUGGY_LIMIT_AT_FOOT             \* only the holder's own account is asked for room

Objects  == 1..NObjects
Pages(o) == o
Accounts == 0..3
Chain(a) == CASE a = 0 -> {0} [] a = 1 -> {0, 1} [] a = 2 -> {0, 1, 2} [] a = 3 -> {0, 3}
Walk(a)  == IF BUGGY_FOOT_ONLY THEN {a} ELSE Chain(a)

HolderSymmetry == Permutations(Holders)

VARIABLES
    obj,        \* [Objects -> {"none", "live", "dying", "gone"}]
    unit,       \* [Objects -> {"none", "live", "freed"}]
    urefs,      \* [Objects -> Int]: the object's, one per membership, one per named claim
    members,    \* [Objects -> [Accounts -> Nat]]: claims; 0 = no membership
    charged,    \* [Accounts -> Int]: CLASS_RETAIN
    proc,       \* [Accounts -> BOOLEAN]: a Proc still holds the account
    st, ob, ac, \* per holder: its step, its object, the account its container names
    nm,         \* per holder: the name found a unit
    bad         \* ghost: what a settle ran into

vars == <<obj, unit, urefs, members, charged, proc, st, ob, ac, nm, bad>>

Init ==
    /\ obj     = [o \in Objects |-> "none"]
    /\ unit    = [o \in Objects |-> "none"]
    /\ urefs   = [o \in Objects |-> 0]
    /\ members = [o \in Objects |-> [a \in Accounts |-> 0]]
    /\ charged = [a \in Accounts |-> 0]
    /\ proc    = [a \in Accounts |-> TRUE]
    /\ st      = [h \in Holders |-> "idle"]
    /\ ob      = [h \in Holders |-> 1]
    /\ ac      = [h \in Holders |-> 0]
    /\ nm      = [h \in Holders |-> FALSE]
    /\ bad     = {}

HasReference == {"call", "claimed", "held", "named", "refunded"}
References(o) == {h \in Holders : ob[h] = o /\ st[h] \in HasReference}

(* A holder at rest forgets what it held, so equal situations are one state. *)
Rest(h) ==
    /\ st' = [st EXCEPT ![h] = "idle"]
    /\ ob' = [ob EXCEPT ![h] = 1]
    /\ ac' = [ac EXCEPT ![h] = 0]
    /\ nm' = [nm EXCEPT ![h] = FALSE]

Start(h, o, a, step) ==
    /\ st[h] = "idle"
    /\ a # 0
    /\ proc[a]
    /\ st' = [st EXCEPT ![h] = step]
    /\ ob' = [ob EXCEPT ![h] = o]
    /\ ac' = [ac EXCEPT ![h] = a]
    /\ UNCHANGED <<unit, urefs, members, charged, proc, nm, bad>>

Create(h, o, a) ==
    /\ obj[o] = "none"
    /\ obj' = [obj EXCEPT ![o] = "live"]
    /\ Start(h, o, a, "call")

(* Another way to the object -- a second handle, a mapping, a fork, a claimed *)
(* offer -- always starts from a reference that somebody can be found by.     *)
Reach(h, o, a) ==
    /\ \E g \in Holders : ob[g] = o /\ st[g] \in {"held", "named"}
    /\ Start(h, o, a, "call")
    /\ UNCHANGED obj

ForkFromZero(h, o, a) ==
    /\ BUGGY_FORK_FROM_ZERO
    /\ \E g \in Holders : ob[g] = o /\ st[g] = "held"
    /\ Start(h, o, a, "held")
    /\ UNCHANGED obj

(* unit_claim: one more under h's account and each above it. `more` is what *)
(* else takes a reference on the unit now.                                  *)
Claim(h, more) ==
    LET o   == ob[h]
        w   == Walk(ac[h])
        new == {x \in w : members[o][x] = 0}
    IN
    /\ urefs'   = [urefs EXCEPT ![o] = @ + Cardinality(new) + more]
    /\ members' = [members EXCEPT ![o] = [x \in Accounts |->
                      IF x \in w THEN @[x] + 1 ELSE @[x]]]
    /\ charged' = [x \in Accounts |->
                      IF x \in new \/ (BUGGY_ALIAS_CHARGED_TWICE /\ x \in w)
                      THEN charged[x] + Pages(o) ELSE charged[x]]

(* Every account that would have to pay has room; one that pays already is  *)
(* not asked.                                                               *)
Fits(h) ==
    \A x \in (IF BUGGY_LIMIT_AT_FOOT THEN {ac[h]} ELSE Walk(ac[h])) :
        members[ob[h]][x] = 0 => charged[x] + Pages(ob[h]) <= Allowed

(* retain_take *)
Take(h) ==
    /\ st[h] = "call"
    /\ Fits(h)
    /\ st'   = [st EXCEPT ![h] = "claimed"]
    /\ unit' = [unit EXCEPT ![ob[h]] = "live"]
    /\ Claim(h, IF unit[ob[h]] = "none" THEN 1 ELSE 0)
    /\ UNCHANGED <<obj, proc, ob, ac, nm, bad>>

Publish(h) ==
    /\ st[h] = "claimed"
    /\ st' = [st EXCEPT ![h] = "held"]
    /\ UNCHANGED <<obj, unit, urefs, members, charged, proc, ob, ac, nm, bad>>

(* retain_name: at a close, an unmap, an exit, or when the operation failed *)
(* after its claim.                                                         *)
Name(h) ==
    LET o == ob[h] IN
    /\ st[h] \in {"claimed", "held"}
    /\ st'    = [st EXCEPT ![h] = "named"]
    /\ nm'    = [nm EXCEPT ![h] = unit[o] = "live"]
    /\ urefs' = IF unit[o] = "live" /\ ~BUGGY_NAME_NO_REF
                THEN [urefs EXCEPT ![o] = @ + 1] ELSE urefs
    /\ UNCHANGED <<obj, unit, members, charged, proc, ob, ac, bad>>

LoseReference(h) ==
    obj' = IF References(ob[h]) = {h} THEN [obj EXCEPT ![ob[h]] = "dying"] ELSE obj

(* The call failed before its claim: retain_prepare had no memory, say. *)
GiveUp(h) ==
    /\ st[h] = "call"
    /\ LoseReference(h)
    /\ Rest(h)
    /\ UNCHANGED <<unit, urefs, members, charged, proc, bad>>

Drop(h) ==
    /\ \/ st[h] = "named" /\ ~BUGGY_REFUND_BEFORE_DROP
       \/ st[h] = "refunded"
    /\ LoseReference(h)
    /\ IF st[h] = "refunded" \/ (BUGGY_DEAD_HOLDER_KEEPS_CLAIM /\ ~proc[ac[h]])
         THEN Rest(h)
         ELSE st' = [st EXCEPT ![h] = "dropped"] /\ UNCHANGED <<ob, ac, nm>>
    /\ UNCHANGED <<unit, urefs, members, charged, proc, bad>>

(* retain_object_gone, by whoever dropped the last reference *)
ObjectGone(o) ==
    /\ obj[o] = "dying"
    /\ obj' = [obj EXCEPT ![o] = "gone"]
    /\ IF unit[o] = "live"
         THEN /\ urefs' = [urefs EXCEPT ![o] = @ - 1]
              /\ unit'  = IF urefs[o] = 1 \/ BUGGY_CLAIM_IN_OBJECT
                          THEN [unit EXCEPT ![o] = "freed"] ELSE unit
         ELSE UNCHANGED <<unit, urefs>>
    /\ UNCHANGED <<members, charged, proc, st, ob, ac, nm, bad>>

(* retain_settle. The walk goes up from the holder's account and stops at   *)
(* the first account with no membership.                                    *)
Settle(h) ==
    LET o       == ob[h]
        w       == Walk(ac[h])
        found   == {x \in w : \A y \in w : x \in Chain(y) => members[o][y] > 0}
        last    == {x \in found : members[o][x] = 1}
        refund  == IF BUGGY_ALIAS_CHARGED_TWICE THEN found ELSE last
        left    == urefs[o] - Cardinality(last)
                     - (IF BUGGY_NAME_LEAK \/ BUGGY_NAME_NO_REF THEN 0 ELSE 1)
    IN
    /\ st[h] = (IF BUGGY_REFUND_BEFORE_DROP THEN "named" ELSE "dropped")
    /\ IF BUGGY_REFUND_BEFORE_DROP
         THEN st' = [st EXCEPT ![h] = "refunded"] /\ UNCHANGED <<ob, ac, nm>>
         ELSE Rest(h)
    /\ IF ~nm[h] \/ unit[o] = "freed"
         THEN /\ bad' = bad \cup {IF nm[h] THEN "freed unit" ELSE "unpaired"}
              /\ UNCHANGED <<unit, urefs, members, charged>>
         ELSE /\ bad'     = IF found = w THEN bad ELSE bad \cup {"unpaired"}
              /\ members' = [members EXCEPT ![o] = [x \in Accounts |->
                                IF x \in found THEN @[x] - 1 ELSE @[x]]]
              /\ charged' = [x \in Accounts |->
                                IF x \in refund THEN charged[x] - Pages(o) ELSE charged[x]]
              /\ urefs'   = [urefs EXCEPT ![o] = left]
              /\ unit'    = IF left = 0 THEN [unit EXCEPT ![o] = "freed"] ELSE unit
    /\ UNCHANGED <<obj, proc>>

(* An offer's claimer. The first look, under the lock that keeps the offer:  *)
(* retain_name of the claim that the maker's table has on the file.          *)
Look(h, o, a) ==
    /\ st[h] = "idle"
    /\ a # 0
    /\ proc[a]
    /\ \E g \in Holders : ob[g] = o /\ st[g] = "held"
    /\ st'    = [st EXCEPT ![h] = "looked"]
    /\ ob'    = [ob EXCEPT ![h] = o]
    /\ ac'    = [ac EXCEPT ![h] = a]
    /\ nm'    = [nm EXCEPT ![h] = unit[o] = "live"]
    /\ urefs' = IF unit[o] = "live" /\ ~BUGGY_NAME_NO_REF
                THEN [urefs EXCEPT ![o] = @ + 1] ELSE urefs
    /\ UNCHANGED <<obj, unit, members, charged, proc, bad>>

(* retain_unname *)
Unname(h) ==
    LET o    == ob[h]
        left == urefs[o] - (IF nm[h] /\ ~BUGGY_NAME_NO_REF THEN 1 ELSE 0)
    IN
    /\ urefs' = [urefs EXCEPT ![o] = left]
    /\ unit'  = IF unit[o] = "live" /\ left = 0 THEN [unit EXCEPT ![o] = "freed"] ELSE unit

(* retain_from had no memory, or no room *)
LookGiveUp(h) ==
    /\ st[h] = "looked"
    /\ Unname(h)
    /\ Rest(h)
    /\ UNCHANGED <<obj, members, charged, proc, bad>>

(* retain_from, under the tree lock and no other. From a claim that was     *)
(* never taken it makes none.                                               *)
From(h) ==
    /\ st[h] = "looked"
    /\ nm[h] => Fits(h)
    /\ IF nm[h] /\ unit[ob[h]] = "freed"
         THEN /\ bad' = bad \cup {"freed unit"}
              /\ Rest(h)
              /\ UNCHANGED <<urefs, members, charged>>
         ELSE /\ st' = [st EXCEPT ![h] = "paid"]
              /\ IF nm[h]
                   THEN Claim(h, 0) /\ UNCHANGED bad
                   ELSE bad' = bad \cup {"unpaired"} /\ UNCHANGED <<urefs, members, charged>>
              /\ UNCHANGED <<ob, ac, nm>>
    /\ UNCHANGED <<obj, unit, proc>>

(* The second look: the offer is there still, so the claimer gets a          *)
(* reference before the maker's goes, and its claim is that reference's.     *)
Install(h) ==
    /\ st[h] = "paid" \/ (BUGGY_INSTALL_UNPAID /\ st[h] = "looked")
    /\ \E g \in Holders : ob[g] = ob[h] /\ st[g] = "held"
    /\ st' = [st EXCEPT ![h] = "held"]
    /\ nm' = [nm EXCEPT ![h] = FALSE]
    /\ Unname(h)
    /\ UNCHANGED <<obj, members, charged, proc, ob, ac, bad>>

(* Or it is not. What was paid is settled as after any lost reference; where *)
(* no claim was made there is nothing to settle.                             *)
Miss(h) ==
    /\ st[h] = "paid"
    /\ IF nm[h] /\ ~BUGGY_MISS_KEEPS_CLAIM
         THEN st' = [st EXCEPT ![h] = "dropped"] /\ UNCHANGED <<unit, urefs, ob, ac, nm>>
         ELSE Unname(h) /\ Rest(h)
    /\ UNCHANGED <<obj, members, charged, proc, bad>>

(* The last Proc of an account goes. What it left in somebody else's hands,  *)
(* an unclaimed offer say, still retains the object for that account. A Proc *)
(* with a thread inside a call that takes a claim cannot go.                 *)
ProcGone(a) ==
    /\ a # 0
    /\ proc[a]
    /\ ~\E h \in Holders : ac[h] = a /\ st[h] \in {"call", "claimed", "looked", "paid"}
    /\ proc' = [proc EXCEPT ![a] = FALSE]
    /\ UNCHANGED <<obj, unit, urefs, members, charged, st, ob, ac, nm, bad>>

(* At rest nothing need happen; anywhere else a state with no step is a deadlock. *)
AtRest ==
    /\ \A h \in Holders : st[h] = "idle"
    /\ \A o \in Objects : obj[o] # "dying"
    /\ UNCHANGED vars

Next ==
    \/ \E h \in Holders :
          \/ Take(h) \/ Publish(h) \/ Name(h) \/ GiveUp(h) \/ Drop(h) \/ Settle(h)
          \/ LookGiveUp(h) \/ From(h) \/ Install(h) \/ Miss(h)
          \/ \E o \in Objects, a \in Accounts :
                Create(h, o, a) \/ Reach(h, o, a) \/ ForkFromZero(h, o, a) \/ Look(h, o, a)
    \/ \E o \in Objects : ObjectGone(o)
    \/ \E a \in Accounts : ProcGone(a)
    \/ AtRest

Spec == Init /\ [][Next]_vars

(***************************************************************************)
(* Invariants                                                              *)
(***************************************************************************)
RECURSIVE SumPages(_)
SumPages(S) == IF S = {} THEN 0
               ELSE LET o == CHOOSE o \in S : TRUE IN Pages(o) + SumPages(S \ {o})

(* A child account holds its parent, and a membership holds its account. *)
AccountLive(a) ==
    \/ a = 0
    \/ \E d \in Accounts :
          /\ a \in Chain(d)
          /\ \/ proc[d]
             \/ ~BUGGY_MEMBER_NO_REF /\ \E o \in Objects : members[o][d] > 0

HasClaim == {"claimed", "held", "named", "dropped", "paid"}

TypeOK ==
    /\ obj \in [Objects -> {"none", "live", "dying", "gone"}]
    /\ unit \in [Objects -> {"none", "live", "freed"}]
    /\ urefs \in [Objects -> Int]
    /\ members \in [Objects -> [Accounts -> Nat]]
    /\ charged \in [Accounts -> Int]
    /\ proc \in [Accounts -> BOOLEAN]
    /\ st \in [Holders -> {"idle", "dropped", "looked", "paid"} \cup HasReference]
    /\ ob \in [Holders -> Objects]
    /\ ac \in [Holders -> Accounts]
    /\ nm \in [Holders -> BOOLEAN]
    /\ bad \subseteq {"freed unit", "unpaired"}

NoUnchargedHolder ==
    \A h \in Holders : st[h] \in {"held", "named", "refunded"} =>
        \A x \in Chain(ac[h]) :
            members[ob[h]][x] > 0 /\ charged[x] >= Pages(ob[h])

OncePerAccount ==
    \A x \in Accounts : charged[x] = SumPages({o \in Objects : members[o][x] > 0})

NoLeftover ==
    \A o \in Objects, x \in Accounts : members[o][x] > 0 =>
        \E h \in Holders : ob[h] = o /\ st[h] \in HasClaim /\ x \in Chain(ac[h])

AccountsLive ==
    /\ \A h \in Holders : st[h] \in HasClaim => AccountLive(ac[h])
    /\ \A o \in Objects, x \in Accounts : members[o][x] > 0 => AccountLive(x)

NoUseAfterFree == "freed unit" \notin bad

WithinLimit == \A x \in Accounts : charged[x] <= Allowed

Paired == "unpaired" \notin bad

UnitsFreed ==
    \A o \in Objects :
        (obj[o] = "gone" /\ ~\E h \in Holders : ob[h] = o /\ st[h] # "idle")
            => unit[o] # "live"

Invariants ==
    /\ TypeOK
    /\ NoUnchargedHolder
    /\ OncePerAccount
    /\ NoLeftover
    /\ AccountsLive
    /\ NoUseAfterFree
    /\ Paired
    /\ UnitsFreed

(* Not invariants: each cfg that names one must go red, or the model never    *)
(* gets where the design is hard.                                             *)
NeverSettlesForTheDead ==
    ~\E h \in Holders : st[h] = "dropped" /\ obj[ob[h]] = "gone" /\ ~proc[ac[h]]

NeverSharesUnderOneParent ==
    ~\E g, h \in Holders :
        /\ st[g] = "held" /\ st[h] = "held" /\ ob[g] = ob[h]
        /\ ac[g] = 2 /\ ac[h] = 3
        /\ charged[0] = Pages(ob[g])

NeverRefused == \A h \in Holders : st[h] \in {"call", "looked"} => Fits(h)

NeverPaysForTheGone ==
    ~\E h \in Holders :
        /\ st[h] = "paid" /\ obj[ob[h]] = "gone"
        /\ members[ob[h]][0] = 1
====
