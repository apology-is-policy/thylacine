---
id: chg-2026-12-24-limits
type: chg
title: "A limit on a memory account refuses: the claim past it, whole, and nobody it binds can drive the holder of its control"
date: 2026-12-24
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - abi-memory-account
  - sub-kernel-accounts
  - sub-kernel-retention
  - sub-kernel-voucher
  - sub-kernel-hwcap
  - sub-kernel-handle
  - sub-kernel-burrow
  - sub-kernel-devproc
  - sub-kernel-syscall-dispatch
  - spec-retain
established: []
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/account.h: no number or record changes; REASON_RETENTION_LIMIT (2) was reserved before and is answered for the first time; CHILD's text names the seal"
  - "kernel/include/thylacine/syscall.h: SYS_ACCOUNT stays 140; its text names the seal"
  - "usr/lib/libt/include/thyla/account.h: numbers and records unchanged; CHILD's text names the seal"
  - "usr/lib/libt/include/thyla/syscall.h: unchanged -- it carries no operation's text"
  - "usr/lib/libthyla-rs/src/account.rs: numbers and records unchanged; CHILD's text names the seal"
  - "usr/lib/libthyla-rs/src/lib.rs: T_SYS_ACCOUNT stays 140; t_account_child's text names the seal"
  - "docs/ERRORS.md: ACCOUNT_CHILD's EMFILE and ENOSPC stand as they were; a claim past a limit answers ENOMEM, as want of memory does"
depth: skeletal
created: 2026-12-24
---
MM-2's steps (d) and (e), docs/SHARED-MEMORY-ACCOUNTING.md section 16.

**(d), forks.** Nothing new to pay. A fork's child is born under its parent's account, which pays for the shared pages already. One test and the reason.

**(e), the refusal.** `retain_take`, `retain`, `retain_from` and `retain_hold_new` refuse, before anything changes, when an account that would have to pay has no room under a limit that somebody set. An account that pays for the object already is not asked. Callers see want of memory.

**The seal.** `ACCOUNT_CHILD` sets `NOTRACE` on its caller, because the programs born under the new account have the caller's principal and could debug it, and with it lift their own limit.

**What stays.** The 128 MiB limit and the count of held objects, until the activation gates of section 10.

**Witnesses.** `retain.past_a_limit_is_refused_whole`, `dma_map.a_limit_refuses_a_buffer`, `account.holder_cannot_be_driven`, `shared_anon.one_account_pays_for_a_fork` and a leg in `devsrv`'s funding test; [[spec-retain]] with a limit, one fault and one reachability cfg more, run on the day.

**Not run when this was written:** the guest.
