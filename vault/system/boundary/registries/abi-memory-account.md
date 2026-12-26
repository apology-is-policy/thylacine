---
id: abi-memory-account
type: abi
title: "The memory account call: its number, operations and records"
kind: contract
stability: append-only
pinned-by: ["tools/test-account-abi.py"]
mirrors:
  - kernel/include/thylacine/account.h
  - kernel/include/thylacine/syscall.h
  - usr/lib/libt/include/thyla/account.h
  - usr/lib/libt/include/thyla/syscall.h
  - usr/lib/libthyla-rs/src/account.rs
  - usr/lib/libthyla-rs/src/lib.rs
created: 2026-11-03
updated: 2026-12-26
---
## Layout / semantics

**All seven operations are live.** The contract
is `docs/SHARED-MEMORY-ACCOUNTING.md` sections 13, 14, 15 and 17. `SYS_ACCOUNT` is 140. The self
selector is -1, sign-extended to the register. Every record is version 1 but the query's
second, version 2 (operator vote M97, 2026-12-15), and its third (vote 5 of 2026-12-26). Amounts are bytes, but for the fid slots.

The checks run in this order: `-EINVAL` for an operation outside 1 to 7 or a
`rec_size` other than the operation's records (QUERY's 168, 192 or 224, WATCH's 24, CHILD's 32, SET_LIMITS's 56,
the vouchers' 48, ALLOCATE_FUNDED's 96); `-EACCES` for SET_LIMITS on the self selector; `-EINVAL`
for ALLOCATE_FUNDED and WATCH on anything else; `-EBADF` for a
handle that is no `KOBJ_ACCOUNT` and no `KOBJ_ACCOUNT_WATCH`; `-EACCES` for anything but QUERY through a watch; `-EFAULT` for a record that is not memory the caller may
read, and for QUERY and CHILD write, after which any part of it may have been written; `-EINVAL`
for a version other than the one that `rec_size` carries (QUERY's 1 at 168, 2 at 192 and 3 at 224, so a
version 2 in 168 bytes or a version 1 in 192 is refused), a header size other than `rec_size`,
nonzero flags or pad, or an incarnation of 0 on a handle, since 0 is taken only with the self
selector; `-ESTALE` for an incarnation that is another account's (operator vote 76).

QUERY returns 0 and replaces the record. A class's `limit` is its nearest limit. `headroom`
reads each class up to that limit and no further, and the pool only for a RAM class that met none, so it can
overstate the room. `level`, `limiting`, `headroom` and `reclaim_target` speak of one limit, the one at the
highest level and among equals with the least room, and `limiting` is ALLOC for the pool. `reclaim_target` is what
would have to be freed there for NORMAL. `generation` is compared for equality only: another value than before
means that a level changed, a limit came or went, or a request was refused. It is the account's own count, so two
accounts under one limit differ, and it is never 0. `retained_after_exit` and `awaiting_device`
are 0. `poll` on the handle is POLLIN while the generation is not the one that the last QUERY through it returned and
that QUERY is 10 ms old, and before the first; a poll that comes sooner ends when it is. A version-2 query is
answered in version 2: the version-1 record, its header saying version 2 and 192 bytes, then the
fid triple, whose `used` is the 9P fid slots charged to the account and its descendants (a count,
not bytes), `reserved` 0, and `limit` `ACCOUNT_LIMIT_NONE` while the count refuses nothing
(SHARED-MEMORY-ACCOUNTING section 15). A version-1 query is answered in its 168 bytes and no
byte past them. A version-3 query is version 2's record, saying version 3 and 224 bytes, and then the room of each
class in bytes, with an ancestor's limit counted as `headroom` counts it.

WATCH returns a `KOBJ_ACCOUNT_WATCH` on the caller's own account, close-on-exec and with the right to read, and
replaces the record's incarnation with the account's. QUERY and `poll` answer through it as through the control
handle, and what was read through one handle is that handle's. It seals nobody, costs the account a page of META,
and answers `-ENOMEM` past a limit or with no pool or memory, `-EMFILE` with a full table, and `-EFAULT` having closed
the handle when the record cannot be written.

CHILD seals the caller against debuggers
(`NOTRACE`, one way, also when it then has no slot for the handle) and returns the new handle,
close-on-exec, with rights read and write, and replaces the record: the header's incarnation is the parent's and
`created` the child's. It answers `-ENOSPC` at depth 16, `-ENOMEM` with no pool or memory,
`-EMFILE` with a full table, and `-EFAULT` having closed the handle when the record cannot be
written. An exec closes the handle whatever its flag says. SET_LIMITS returns 0 having replaced
every limit, or `-EACCES` with none replaced when one is above an ancestor's. The
`SPAWN_EXT_ACCOUNT` tail is 16 bytes: the handle, flags that must be 0, and the account's
incarnation, `-EBADF`, `-EINVAL` and `-ESTALE` as for an operation, and never 0. A limit is rounded down to a page, and `ACCOUNT_LIMIT_NONE`, all
ones, clears it.

VOUCHER_CREATE returns 0 and writes the voucher's number, and nothing else of the record. `cls` is
ALLOC and `bytes` not 0, or `-EINVAL`. `conn` is the caller's end of a /srv connection, or a file of
a 9P session over one, or `-EBADF`. `-ENOMEM` past a limit, past the program's page
budget or with the pool full, `-ENOSPC` past 8 of a program's or 64 of
a connection's, `-EAGAIN` with no random source, `-EPIPE` when the connection has ended.
VOUCHER_CLOSE takes `conn` and `id`, with `cls` and `bytes` 0, and answers `-ESTALE` for a number
that is not this account's on this connection. ALLOCATE_FUNDED returns a `KOBJ_DMA` handle with
`rights`, which are not 0; `kind` is FUND_WEAVE 1 or FUND_GPU_BO 2 and `pad` is 0. It asks for
`CAP_HW_CREATE` and the driver's allowance as the two create calls do, answers `-EBADF` for a
descriptor that is no server's end, `-EACCES` for one of a service that another Proc posted,
`-ESTALE` for a dead number and `-ENOMEM` for too few pages left or none to be had. The outcome is
written when it is refused; a refusal for the record's own shape has reason 0.

Operations: QUERY 1, CHILD 2, SET_LIMITS 3, VOUCHER_CREATE 4, VOUCHER_CLOSE 5,
ALLOCATE_FUNDED 6, WATCH 7. Classes: ALLOC 0, RETAIN 1, META 2, DEVICE 3, four in all. Levels:
NORMAL 0, WARNING 1, CRITICAL 2. Reasons, in section 9's order from 1: AccountLimit,
RetentionLimit, PhysicalPressure, ContiguousUnavailable, DeviceBudget, MetadataLimit,
UnsupportedLayout, PermissionDenied, StaleGrant. Zero names no reason.

All little-endian and aligned to eight. The header is 24 bytes: version, size, flags, pad
(u32 at 0, 4, 8, 12), incarnation (u64 at 16). A class is 24: used, reserved, limit (u64).
The query is 168: header, generation (u64 at 24), level and limiting (u32 at 32, 36),
headroom, reclaim target, retained after exit, awaiting device (u64 at 40, 48, 56, 64),
four classes at 72. The version-2 query is 192: the version-1 query, then one class at 168
for the fid slots; its version is `ACCOUNT_QUERY_VERSION2` and its record `struct
account_query2` (libt's `T_ACCOUNT_QUERY_VERSION2` and `struct t_account_query2`,
libthyla-rs's `ACCOUNT_QUERY_VERSION2` and `AccountQuery2`). The version-3 query is 224: the version-2 query, then
four u64 at 192 (`account_query3`, `room`). A watch's record is the header. The child record is 32: header, created (u64 at 24). The limits record
is 56: header, four limits (u64 at 24). An outcome is 40: request id (u64 at 0), class and
reason (u32 at 8, 12), requested, available, limiting account (u64 at 16, 24, 32). A voucher
record is 48: header, conn (s32 at 24), class (u32 at 28), bytes and id (u64 at 32, 40). A funded
record is 96: header, conn (s32 at 24), kind, rights and pad (u32 at 28, 32, 36), id and size (u64
at 40, 48), an outcome at 56.

`tools/test-account-abi.py` compiles the real C headers to AArch64 ELF objects, extracts
a constant section, and compares it and a Rust build of the standalone `account` module
with one byte record packed by hand, the three query versions in it. The C fixture names its
fields, and no field is left zero, so a swap of two like fields shows. This checks numbers and layout, not behaviour.

## Change protocol

Update all six mirrors and the oracle in one commit, and record `abi-memory-account` in
the change note's mirrors-checked edge. No admission path consumes the query: section 4 has admission recheck live state.

The number's collision with Linux's setpriority is argued in [[sub-kernel-vivarium]],
and the number space is [[sub-kernel-syscall-abi]]'s.
