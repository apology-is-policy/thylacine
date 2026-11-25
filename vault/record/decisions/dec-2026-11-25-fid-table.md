---
id: dec-2026-11-25-fid-table
type: dec
title: "A walk that finds the fid table full waits while replies are owed, a table full of open files is ENFILE, and the shared table grows with a per-Proc charge"
date: 2026-11-25
status: standing
decided-by: user-vote
affects: []
created: 2026-11-25
---
## Fork

One unprivileged process opening about 1018 files filled a 9P session's fid table
(`P9_SESSION_MAX_FIDS`, 1024), and once it exited the session never recovered: every open
and mkdir in the system failed `EIO` until reboot. Measured 2026-11-24/25 on the aux-3 tip
and on main alike (OPEN-BUGS 23:24Z to 00:08Z; probes p-fclock2, p-fid3b, p-fid4). The
kernel's counts after the exit: 4 fids bound, 1020 slots reserved.

Every close sends its Tclunk without waiting (FID-LIFECYCLE 3.1) and keeps the fid's slot
reserved until its Rclunk is read (FID-LIFECYCLE section 9). Only a thread waiting for its
own reply reads replies (ARCH 21.10). A walk that found bound plus reserved at the cap was
refused before it was sent, with `EIO`, and so read nothing. A full tag pool, by contrast,
makes a sync op wait and read replies until a tag frees (ARCH 21.11 part 3). Probe p-fid4
showed the mechanism: after the exhaustion, one write and fsync on a file already open (a
round trip that needs a tag but no slot) drained the reserved slots, and mkdir worked.

## Research

- Plan 9 (`port/devmnt.c`, `port/chan.c`): `mntclunk` waits for the Rclunk in `mountrpc`,
  and so does `closeproc`, the kernel process `ccloseq` hands a deferred close to. Fids come
  from a kernel-wide counter (`chanalloc.fid`) with no cap. Any process waiting in
  `mountio` reads replies and delivers them to the others (`mountmux`).
- Linux (`net/9p`): `p9_client_clunk` waits for the Rclunk (`p9_client_rpc`). Fids come from
  an IDR up to `P9_NOFID - 1`, with no per-client cap. Replies complete in the virtqueue
  callback (`req_done`) or a workqueue reader (`p9_read_work`), never through a waiter.
  When the system file table is full (`file-max`), opens fail `ENFILE`.
- Stratum's server caps a session at 4096 fids (`STM_9P_MAX_FIDS`).
- Thylacine is the one design in which a close does not wait and replies are read only by
  waiters, so a request that is refused before it is sent is the one that must read.

## Options

Wedge (vote M50): (1) a walk that finds the table full waits as a sync op waits for a tag,
reading replies, while any slot is reserved; (2) a per-session reader, replies completed
with no waiter (Linux's model; replaces ARCH 21.10's elected reader); (3) the closer threads
take the reader role while unread Rclunks are owed.

Shared cap (vote M51): grow the table to the server's 4096 and charge each slot to the Proc
that bound it; grow only; charge only; track only.

Errno of a full table (vote M52): `ENFILE` (a new row); `EMFILE`; keep `EIO`.

Order (vote M49): fix both the coreutils listing regression and this wedge before the
aux-3-mac-trust promotion, then one full fleet; or the coreutils fix first and this after;
or promote as is.

## The call

The operator, 2026-11-25 (answered by 06:45Z), each as recommended:
- M49: fix both before the promotion, then one fleet on the final tip.
- M50: option 1, with a model of the fid capacity and a buggy cfg that reproduces the wedge.
  The option named `specs/9p_client.tla`; the model lands as `specs/fid_table.tla`, beside
  `tag_pool.tla`, which proves the tag wait, because `9p_client.tla` models no reader and no
  liveness (ARCH 21.12, Model).
- M51: grow to 4096 and charge per Proc. Many Procs of one user could still fill it; a
  per-user quota would be the full answer, and was not voted.
- M52: `ENFILE`, a new `docs/ERRORS.md` row.

## Rationale

Option 1 is ARCH 21.11 part 3 applied to the one sync op that could not wait: Plan 9's
rule that any waiter reads for all. It keeps the async close (the round trip it removed is
the reason it exists) and the elected reader, and it changes two call sites. `ENFILE` tells
a program that a shared table is full, which is a capacity limit it can report or retry,
where `EIO` reads as a device fault (fontconfig's lock cleanup treated it so, and left its
lock directory behind). The table's growth and the per-Proc charge are staged after, as
their own sub-chunk, because the charge needs a design: the share, the owner of fids the
kernel holds, and inheritance across fork.

ARCH 21.12 holds the design; FID-LIFECYCLE section 9 and `docs/ERRORS.md` carry it.
