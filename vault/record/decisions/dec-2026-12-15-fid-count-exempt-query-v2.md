---
id: dec-2026-12-15-fid-count-exempt-query-v2
type: dec
title: "The account's fid count includes exempt Procs' slots, and ACCOUNT_QUERY version 2 adds one class triple for them"
date: 2026-12-15
status: standing
decided-by: user-vote
affects: [abi-memory-account, inv-i32]
created: 2026-12-15
---
## Fork

FT-3a2 lands the per-Proc fid share and the account's fid count (`dec-2026-12-10-fid-table-share`,
`dec-2026-12-14-fid-count-staging`). Two points were open. ARCH 21.12 part 6 says an exempt Proc's
walk is not counted against a share and says the account's count is charged with the share, while
SHARED-MEMORY-ACCOUNTING sections 14 and 15 charge every slot to the binder's account and count an
exempt payer without refusing it. And vote M88 put the count in a new `ACCOUNT_QUERY` record
version without fixing its layout, which is frozen ABI once a library carries it.

## Research

- MM-1's classes count every payer, the TCB's included, and refuse none; the pool counts
  `PRINCIPAL_SYSTEM` charges and never refuses them (ARCH I-32, "Capacity").
- Linux's memory cgroups charge root's pages too; privilege bypasses a limit, not the count.
- The query record is 168 bytes, frozen by `tools/test-account-abi.py` against libt's and
  libthyla-rs's copies; the handler accepts version 1 only, and section 13 leaves the version and
  size fields for later records.

## Options

- Exempt slots: counted in the account figure, the share alone skipping them; or counted only
  where the share counts, so the TCB's slots show nowhere.
- Version 2: version 1 followed by one `struct account_class` for the slots (192 bytes); version 1
  plus one u64 count (176 bytes, the ceiling a version 3); version 1 plus a count and a limit
  (184 bytes).

## The call

The operator, 2026-12-15 (asked 10:20:25Z with no lease held or queued; answered by 16:03:16Z),
each as recommended: M96, "Count them": every walk with a Proc charges its account's fid figure,
exempt Procs included, and only the share of 1024 skips them. M97, "v1 + fid triple": version 2
is version 1's 168 bytes followed by one `struct account_class` for the slots, 192 bytes, `used`
the slots of the account and its descendants, `reserved` 0, `limit` `ACCOUNT_LIMIT_NONE` until
FT-3b; a version-1 caller keeps the 168-byte record. ARCH 21.12 and SHARED-MEMORY-ACCOUNTING
section 15 say so.

## Rationale

The account is the figure that shows who holds a shared session's slots, and the TCB's are part of
that answer; counting them refuses nothing, now or at FT-3b, which never refuses an exempt payer.
The triple has the page classes' shape, so FT-3b fills in its limit without a third version.
