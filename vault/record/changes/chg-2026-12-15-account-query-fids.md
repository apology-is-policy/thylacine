---
id: chg-2026-12-15-account-query-fids
type: chg
title: "The memory account counts its fid slots, and ACCOUNT_QUERY version 2 reports them"
date: 2026-12-15
arc: arc-mac-runner
commits: ["*(pending)*"]
touched:
  - abi-memory-account
  - sub-kernel-accounts
  - sub-kernel-syscall-dispatch
  - sub-kernel-syscall-abi
  - sub-substrate-kernel-suite
established: []
closed: []
opened: []
mirrors-checked:
  - "kernel/include/thylacine/account.h: ACCOUNT_QUERY_VERSION2 and struct account_query2 (192 bytes, fids at 168), asserted; ACCOUNT_VERSION stays 1"
  - "kernel/include/thylacine/syscall.h: unchanged -- SYS_ACCOUNT stays 140"
  - "usr/lib/libt/include/thyla/account.h: T_ACCOUNT_QUERY_VERSION2 and struct t_account_query2, asserted"
  - "usr/lib/libt/include/thyla/syscall.h: unchanged -- it carries no account record"
  - "usr/lib/libthyla-rs/src/account.rs: ACCOUNT_QUERY_VERSION2 and AccountQuery2, const-asserted"
  - "usr/lib/libthyla-rs/src/lib.rs: unchanged -- T_SYS_ACCOUNT stays 140, and the query wrappers send version 1"
  - "tools/test-account-abi.py: the hand-packed record, the C fixtures and the Rust build carry both query versions"
depth: skeletal
created: 2026-12-15
---
FT-3a2's account half, by votes M96 and M97 ([[dec-2026-12-15-fid-count-exempt-query-v2]]): each memory account counts the 9P fid slots charged to it and its descendants, and `ACCOUNT_QUERY` reports the count in a second version of its record. The count refuses nothing; the 9P side's charge sites are the other half of FT-3a2.

**Mechanism.** `struct MemoryAccount` gains `fids`, in slots, outside the pool and the classes. `account_fid_charge` adds one to the account and each ancestor; `account_fid_refund` takes one by compare-and-swap, and one past zero is counted in `account_unpaired` and goes no further up, as `account_refund` does. An account dying with `fids` nonzero is counted there too. Version 2 is version 1's 168 bytes followed by one `struct account_class` (192 bytes): `used` the slots, `reserved` 0, `limit` `ACCOUNT_LIMIT_NONE`. `account_record_version` gives each operation's version by record size (the query 1 at 168 and 2 at 192, the others 1) and serves both the handler's size gate and `account_rec_hdr_ok`, the header check, so the error order is unchanged and a version-1 caller gets exactly the 168 bytes it knew. `/proc/<pid>/account` still renders the version-1 fill.

**Witnesses.** `account.query_v2_reports_the_fid_triple`, `account.fid_count_is_the_subtree_sum`, `account.query_v1_writes_no_byte_past_168` and `account.query_version_pairs_with_size`; the oracle freezes both records. LEASE-PENDING: the suite, the oracle and each test's mutant.

**Not reached by a test.** The syscall's copy-out of either version and its header check on a real record: a test thread has no user memory, so its call stops at the range check, and the header predicate is tested directly. capacity-probe has no version-2 leg yet.

**Not run:** written only, not compiled; the full SMP matrix (held since 2026-11-02), the interactive fleet.
