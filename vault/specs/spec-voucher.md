---
id: spec-voucher
type: spec
title: "voucher.tla"
models: [sub-kernel-voucher]
pins: [inv-i32]
cfgs:
  - "voucher.cfg -- clean: Conserved, UsedIsBlocks, WithinLimit, NoneAfterEnd, OneNumber"
  - "voucher_buggy_room_forgets_reserved.cfg, voucher_buggy_spend_in_two.cfg -- WithinLimit"
  - "voucher_buggy_spend_keeps_reserved.cfg, voucher_buggy_rest_lost.cfg, voucher_buggy_rest_twice.cfg, voucher_buggy_rest_to_number.cfg, voucher_buggy_close_gives_drawn.cfg -- Conserved"
  - "voucher_buggy_enter_after_end.cfg -- NoneAfterEnd"
  - "voucher_buggy_number_taken.cfg -- OneNumber"
  - "voucher_reach_home_again.cfg, voucher_reach_outlived.cfg, voucher_reach_anothers_now.cfg, voucher_reach_full_twice.cfg -- must go red: the states the design is hard in are reached"
gate: "any change to the order in which pages move between a voucher, a draw, an account's reserved and its used, or to what ends a voucher"
created: 2026-12-24
updated: 2026-12-25
---
## Status

Written on December 24. Since a limit binds what a program allocates for itself, an account's own pages move in
it too; run again on December 25, every cfg has the verdict above. `specs/check-voucher.sh` runs them and pins the
clean count, 9,874,588 states, which one worker walks in about six minutes.

## Abstraction

Two payers, two vouchers, two server's calls and two numbers on one connection, with a limit of three
pages. The voucher list's lock and the account tree's are never held together, so a step is one hold
of one of them, and what moves pages between the two is two steps.

## What it cannot see

The walk up an account's chain, a program's bound (`struct voucher_maker`), the capacity pool and the
bounds on how many vouchers there are: the host model compares those. The memory order of
`kernel/voucher.c`. A caller that forgets to end a draw, which the kernel tests cover.

## Action-site map

- `Reserve` -- `account_reserve`, from `voucher_make`. `Enter` -- `voucher_enter`.
- `Draw` -- `voucher_draw`. `Spend` -- `funding_spend`. `End`, `GiveBack` -- the halves of `funding_end`.
- `Refused` -- `sys_allocate_funded_for_proc` without the pages, or without room for the handle.
- `Close` -- `voucher_close`, `voucher_take_maker`. `ConnectionEnds` -- `voucher_list_close`.
- `VoucherEnds` -- `vouchers_end`. `Free` -- `account_release_block`.
