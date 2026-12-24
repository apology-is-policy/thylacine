---
id: spec-retain
type: spec
title: "retain.tla"
models: [sub-kernel-retention]
pins: [inv-i7, inv-i32]
cfgs:
  - "retain.cfg -- clean: TypeOK, NoUnchargedHolder, OncePerAccount, NoLeftover, AccountsLive, NoUseAfterFree, Paired, UnitsFreed"
  - "retain_unclaimed_fork_is_counted.cfg -- clean for NoUseAfterFree: with that reference, a path that forgot to claim is counted and not a use after free"
  - "retain_buggy_refund_before_drop.cfg -- NoUnchargedHolder"
  - "retain_buggy_dead_holder_keeps_claim.cfg -- NoLeftover"
  - "retain_buggy_alias_charged_twice.cfg -- OncePerAccount"
  - "retain_buggy_fork_from_zero.cfg -- NoUnchargedHolder; retain_buggy_fork_from_zero_unpaired.cfg -- Paired"
  - "retain_buggy_claim_in_object.cfg -- NoUseAfterFree"
  - "retain_buggy_foot_only.cfg -- NoUnchargedHolder"
  - "retain_buggy_member_no_ref.cfg -- AccountsLive"
  - "retain_buggy_name_leak.cfg -- UnitsFreed"
  - "retain_buggy_name_no_ref_unclaimed_fork.cfg -- NoUseAfterFree"
  - "retain_name_no_ref.cfg -- NoUseAfterFree: a claimer pays through the unit after the maker has settled and the object is gone"
  - "retain_buggy_install_unpaid.cfg -- NoUnchargedHolder: a claimer that has the file before it has paid"
  - "retain_buggy_miss_keeps_claim.cfg -- NoLeftover: a claimer that finds the offer gone and does not settle"
  - "retain_limit.cfg -- clean for every invariant and WithinLimit, with a limit that the objects together pass"
  - "retain_buggy_limit_at_foot.cfg -- WithinLimit: only the holder's own account is asked for room"
  - "retain_reach_settles_for_the_dead.cfg, retain_reach_shares_under_one_parent.cfg, retain_reach_pays_for_the_gone.cfg, retain_reach_refused.cfg -- must go red: the states the design is hard in are reached"
gate: "any change to the order of claim, reference, drop and settle, to who holds a reference on a unit, or to which accounts of a chain a claim charges or asks for room"
created: 2026-12-24
updated: 2026-12-24
---
## Status

Written on December 24 and green that day, every cfg with the verdict above. `specs/check-retain.sh`
runs them and pins the three clean counts: 130,144 states, 78,928 for the forgotten fork, which has
one object, and 90,670 with a limit that refuses (step (e)).

## Abstraction

Three holders, two objects of different sizes and a fixed tree of four accounts. A holder goes
through a kernel call's own reference, the claim, the published reference, the named claim, the
dropped reference and the settled claim. An offer's claimer goes another way: it looks (the name of
the maker's claim), pays from that name, then finds the offer again and has its reference, or does
not and settles. Every step under the account tree lock is one action. Each account has the same
limit for good. A claim has a guard: every account that would have to pay has room, and one that pays
already is not asked. Refused, the holder gives up as it does for want of memory.

## What it cannot see

The memory order of `kernel/retain.c`, whose names and frees take no lock. A caller that forgets
a step, but for the one fork it models. A limit lowered below what an account keeps, which the kernel
test `retain.past_a_limit_is_refused_whole` has.
That the offer the claimer finds is the one it looked at, which is [[sub-kernel-mycelium]]'s. The
claim that several references share (`struct retain_hold`): a cut mapping's pieces, a registered
buffer and its operations. The kernel tests and the host runs cover those.

## Action-site map

- `Take` -- `retain_take`, its guard `Fits` -- `chain_fits`. `Name` -- `retain_name`. `Settle` -- `retain_settle`.
- `ObjectGone` -- `retain_object_gone`, from `burrow_free_internal` and `kobj_dma_free_internal`.
- `Look`, `Install`, `Miss` -- the two looks of `mycelium_claim`. `From` -- `retain_from`.
- `GiveUp` -- `retain_prepare` or `retain_take` refused, or a call that failed before its claim.
