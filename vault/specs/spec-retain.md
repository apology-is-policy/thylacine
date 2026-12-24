---
id: spec-retain
type: spec
title: "retain.tla"
models: [sub-kernel-retention]
pins: [inv-i7, inv-i32]
cfgs:
  - "retain.cfg -- clean: TypeOK, NoUnchargedHolder, OncePerAccount, NoLeftover, AccountsLive, NoUseAfterFree, Paired, UnitsFreed"
  - "retain_name_no_ref.cfg -- clean: a claim's own membership keeps the unit, so the reference a name takes is not needed when every path claims"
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
  - "retain_reach_settles_for_the_dead.cfg, retain_reach_shares_under_one_parent.cfg -- must go red: the states the design is hard in are reached"
gate: "any change to the order of claim, reference, drop and settle, to who holds a reference on a unit, or to which accounts of a chain a claim charges"
created: 2026-12-24
updated: 2026-12-24
---
## Status

Written and parsed on December 24. TLC has not run it yet; `specs/check-retain.sh` does, and
its state counts are to be pinned after the first run.

## Abstraction

Three holders, two objects of different sizes and a fixed tree of four accounts. A holder goes
through a kernel call's own reference, the claim, the published reference, the named claim, the
dropped reference and the settled claim. Every step under the account tree lock is one action.

## What it cannot see

The memory order of `kernel/retain.c`, whose names and frees take no lock. A caller that forgets
a step, but for the one fork it models. A limit that refuses, which comes with MM-2's last step.
The list of holds in an address space, and an object that grows: the kernel tests and the host
runs cover those.

## Action-site map

- `Take` -- `retain_take`. `Name` -- `retain_name`. `Settle` -- `retain_settle`.
- `ObjectGone` -- `retain_object_gone`, from `burrow_free_internal` and `kobj_dma_free_internal`.
- `GiveUp` -- `retain_prepare` refused, or a call that failed before its claim.
