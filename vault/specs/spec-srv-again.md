---
id: spec-srv-again
type: spec
title: "srv_again.tla"
models: [sub-kernel-ninep-attach]
pins: []
cfgs:
  - "srv_again.cfg -- clean: three walkers, three posts, two time limits, one broken connection; TypeOK + AtMostOne + GivenAlive + BusyIsSomebody + WaitHasSomebody + Honest + OneLine, and Ends (every walker comes to an end)"
  - "srv_again_four.cfg -- clean: four walkers, the same invariants, no liveness"
  - "srv_again_buggy_two.cfg -- buggy: AtMostOne violated (`busy` is not asked)"
  - "srv_again_buggy_no_life.cfg -- buggy: GivenAlive violated (`next` handed on without a look at its server)"
  - "srv_again_buggy_busy_leak.cfg -- buggy: BusyIsSomebody violated (a killed opener leaves `busy` set)"
  - "srv_again_buggy_kill_no_wake.cfg -- buggy: WaitHasSomebody violated (a killed opener wakes nobody)"
  - "srv_again_buggy_no_wake.cfg -- buggy: WaitHasSomebody violated (a finished opener wakes nobody)"
  - "srv_again_buggy_hand_all.cfg -- buggy: Honest violated (every failure is handed to the waiters, though the name was posted again meanwhile)"
  - "srv_again_buggy_hand_none.cfg -- buggy: OneLine violated (no failure is, so each waiter sits through the time limit in turn)"
gate: "Re-run specs/check-srv-again.sh for any change to struct p9_again, p9_attached_again, again_open, again_next or again_leave, to what devsrv_open_again answers, or to when p9_client_is_gone says so."
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

The record that all sessions made from one opened `/srv` name share, after the first of them has
died: the newest session (`next`), `busy`, and the walkers who wait. One action is one critical
section under the record's lock; the handshake lies between two of them. The service is posted,
dies with its poster, and one connection may break while its server lives. A walker may be killed
at every step.

A look that finds no service is folded into one action (`Elect`), though the code sets `busy` and
clears it again: nothing can come between that a waiter would see differently, since a waiter who
slept on it is woken and looks for itself.

Not in the model: the mount table (`mount_source_replace` is an unmount and a mount in one hold of
`ns_lock`, which [[spec-territory]]'s two actions reach), the life of the record (`again_leave`),
the identities ([[sub-kernel-devsrv]]), and sessions that follow each other faster than a walker
looks. Weak fairness holds for a walker's own steps alone; the service, an arrival and a kill owe
nothing.

## Action-site map

| action | code |
|---|---|
| `TakesNext` | `again_next` |
| `Sleeps` | `p9_attached_again`: `poll_waiter_list_register`, then `busy` under the lock, then `tsleep_noteintr` |
| `Elect` | the same look with `busy` clear |
| `ShakeOk`, `ShakeFails`, `ShakeLimit` | `again_open`, whose one way out sets `next` or counts a time limit, clears `busy` and wakes the list |
| `Killed` | `TSLEEP_INTR` / `TSLEEP_NOTEINTR` in the wait, or a handshake that returns early |
| `Post`, `Dies`, `Breaks` | `srv_commit`; `srv_proc_exit_notify`; `p9_client_is_gone` with the post still LIVE |
