---
id: chg-2026-12-24-vouchers
type: chg
title: "A client's account pays for what a server allocates for it: the three voucher operations"
date: 2026-12-24
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - abi-memory-account
  - sub-kernel-voucher
  - sub-kernel-accounts
  - sub-kernel-retention
  - sub-kernel-srvconn
  - sub-kernel-ninep-transport
  - sub-kernel-syscall-dispatch
  - sub-kernel-syscall-abi
  - sub-kernel-hwcap
  - sub-kernel-death
  - sub-stratum-boot
established: []
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/account.h: struct account_voucher_rec (48 bytes) and struct account_fund_rec (96), FUND_WEAVE 1 and FUND_GPU_BO 2, asserted; ACCOUNT_VERSION stays 1 and the operation numbers 4, 5 and 6 were reserved before"
  - "kernel/include/thylacine/syscall.h: SYS_ACCOUNT stays 140; its text describes the three operations that answered EOPNOTSUPP until now"
  - "usr/lib/libt/include/thyla/account.h: both records and the two kinds, asserted"
  - "usr/lib/libt/include/thyla/syscall.h: unchanged -- it carries no account record"
  - "usr/lib/libthyla-rs/src/account.rs: both records and the two kinds, const-asserted"
  - "usr/lib/libthyla-rs/src/lib.rs: T_SYS_ACCOUNT stays 140; three wrappers"
  - "tools/test-account-abi.py: packs both records by hand and compares kernel, C and Rust"
depth: skeletal
created: 2026-12-24
---
MM-2's step (c), by votes 47, 48, 65 and 77 and docs/SHARED-MEMORY-ACCOUNTING.md sections 5, 7, 13 and 17. `VOUCHER_CREATE` sets pages of the caller's account aside at its end of a /srv connection, `ALLOCATE_FUNDED` makes a DMA buffer at the server's end out of them, `VOUCHER_CLOSE` gives back what is left.

**Mechanism.** [[sub-kernel-voucher]]. The pages come out of the capacity pool when they are set aside, so what a client has a server allocate no longer comes out of the system's reserve. A program is bounded by its page budget over all its connections, and a connection holds 64 vouchers.

**Witnesses.** Six tests of the core, two in `devsrv` and `dma_handle`'s and `account`'s legs; [[spec-voucher]]; a host model of the accountant beside a plain one, with 69 planted faults; seven threads over the real files under ThreadSanitizer and AddressSanitizer.

**Not run when this was written:** the guest. The audit's round 3 is answered; round 4 over the answers comes with the merge of main, before this lands there.
