---
id: sub-kernel-pipe
type: sub
parent: moc-kernel-ipc-wake
title: "pipe — the connected Spoor pair over a shared ring"
code: ["kernel/pipe.c", "kernel/include/thylacine/pipe.h", "kernel/test/test_pipe.c"]
audit: hard
guarded-by: [inv-i9]
validated-by: [spec-pipe, gate-smp]
locks: [lock-pipe-ring, lock-poll-list]
created: 2026-08-01
updated: 2026-12-29
---
## Purpose

Plan 9 `pipe(fd[2])`: two Spoors over one kernel ring, FIFO bytes,
blocking both directions, EOF propagation on close. The shell
pipeline primitive, the `SYS_PIPE` (= 8) substrate, and the
byte-transport under the 9P spoor-transport adapter.

## Contract

- `pipe_create_charged(exempt, &rd, &wr)` — all-or-nothing; both Spoors ref=1, ring
  ref=2 (one per endpoint). `SYS_PIPE` installs both as `KOBJ_SPOOR`
  handles with `R|W|TRANSFER` on BOTH ends — the wrong-end gate lives
  in the Dev (`is_read_end`), not the rights.
- **read**: drains 1..n when data is buffered; **blocks on the
  `poll_list`** when empty and the write end is open; returns 0 (EOF)
  when empty and `write_eof`; `-EAGAIN` when empty, open, and `CNONBLOCK`
  (placed after the drain and EOF checks, so it converts only the
  would-block case and never registers a hook); -1 on wrong end /
  `SLEEP_INTR` (#811 death); `-EINTR` when a caught note interrupts a
  Linux reader's wait (ARCH 8.8.3), nothing read.
- **`pipe_read_now`** (2026-10-06, LOOM.md 8.6 S-3): the same read that
  never sleeps, whatever the end's `CNONBLOCK` -- `-EAGAIN` when empty and
  open. For the 9P transport's `recv_now`: EL0 attaches the rx pipe and may
  keep the end, so its `O_NONBLOCK` is EL0's and the kernel does not set it.
  `-T_E_BADF` for anything but a pipe.
- **write**: a write of n ≤ `PIPE_BUF_SIZE` (4096) proceeds only when
  all n fit — the POSIX PIPE_BUF atomicity, so two writers sharing a pipe
  (`make -j | tee`) never interleave mid-write (holotype F4). A larger
  write takes what room there is and goes on until all of it is in, as
  write(2) and Plan 9's pipe have it; other writers' bytes may come between
  its parts. Until 2026-12-23 it returned short after the first part (B-3k
  audit R2K-1). It **blocks on the
  `poll_list`** when it cannot proceed and the read end is open. What stops
  it answers for it only when nothing went in, else the count does:
  `-EAGAIN` instead of the wait when `CNONBLOCK`; `-T_E_PIPE` (EPIPE) when `read_eof`
  or `write_eof` (a hung-up write end refuses like a closed read end: EOF is
  final, so no byte may follow it), and it synthesizes the `pipe` note to
  the writing Proc (with the refusal only, never beside a count: write(2)
  asks for the rest of a long write, and two refusals of one call were two
  notes; 13a; the note is
  informational, and the return is the load-bearing EPIPE, a flat -1 that
  reached a guest as EIO or EPERM until #100). A mounted queue posts no
  note: the `CNBFRAME` arm, which only the 9P transport's tx takes, refuses
  with EPIPE alone (ARCH 10.3; Plan 9's `pipewrite` posts none for a
  `CMSG` queue), because its writer is the kernel speaking for a session,
  on whichever thread sent the request. Until 2026-10-05 it posted the
  note, so a Proc whose 9P operation rode a pipe-mounted session got a
  SIGPIPE-shaped note when the server died;
  `-EINTR` when a caught note interrupts a Linux writer's wait. A write
  blocks only before it moves a byte, so an interrupted write never
  discards a count.
- **close**: sets the EOF flag under `r->lock`, drops it, then wakes the
  poll list once — every hook, pollers and blocked readers and writers
  alike; the close is a readiness edge (surviving read end → POLLHUP;
  write end → POLLERR). Then the atomic ring-ref drop; last one frees.
- **hangup** (`pipe_hangup_write`, ARCH 10.3; the 9P client's death
  hangup, ARCH 21.10): the close discipline without the ref drop.
  `write_eof` is set under `r->lock`, then the one wake. The reader drains
  what was written and then reads EOF, every later write to the end is
  refused, and the end polls POLLERR, never POLLOUT. The endpoint and its
  ring ref stay with their holder, whose close still frees once. Spinlock
  and wake only, so it is legal under the 9P client's `c->lock`
  ([[lock-9p-client-c-lock]]). It returns false, doing nothing, for
  anything but a pipe's write end.
- `.poll` (`devpipe_poll`): sample + register atomically under
  `r->lock` — the canonical register-then-observe implementation.
  Read end: POLLIN on bytes, POLLHUP on `write_eof`. Write end:
  POLLOUT on room with neither EOF flag set, POLLERR on `read_eof` or
  `write_eof`.
- `.stat_native` (#96, [[chg-2026-07-29-96-pipe-fstat]]):
  `T_S_IFIFO | 0600`, size 0 (a buffered-count report would invite a
  read sized against it, racing the peer by construction), blksize
  4096, and a monotonic `qid.path` stamped into BOTH ends at create
  (one pipe, one inode; starts at 1 so the historical unset 0 stays
  distinguishable). `.seekable` stays false — fstat-able ≠ seekable
  (RW-4 R2-F2 decoupling, pinned by `sys_prw.pipe_not_seekable`).
- `.may_back_mapping` unset (2026-11-13, audit round 30 F1; file mapping is
  opt-in since vote 113): both mapping cores answer `ENODEV` for a pipe end, as Linux does for a FIFO. A file mapping is
  kept in the Image cache with a Spoor reference, past the mapper and past
  every close, so a mapped end would keep its ring alive: up to 65536 uncharged
  rings per address space. A pipe has no bytes at an offset to map.
  `pipe.backs_no_mapping` asks both cores through a Proc's handles and requires
  the ring freed at the second close.

## Mechanism

Read and write are lock→check→act-or-sleep loops. The sleeping arm
registers a `poll_waiter` on `poll_list` under `r->lock`
(`poll_block_locked`, [[sub-kernel-poll]], which the hypha shares since
2026-12-22), then drops the lock and sleeps on a private Rendez; on wake
it unregisters and reads the verdict — `SLEEP_OK` means re-sample
(another waiter may have taken the edge, so the loop re-checks under the
lock), `SLEEP_INTR` means a death-interrupt and the op returns -1,
`SLEEP_NOTEINTR` means a caught note and the op returns `-T_E_INTR`
without sleeping again (the note's claim lasts until the EL0-return
tail, so a second sleep would unwind at once and spin). The acting arm
drops `r->lock` BEFORE
`poll_waiter_list_wake`, which walks every hook — pollers and blocked I/O
alike — under the list lock. The sleep's cond, `poll_waiter_ready`, is the
hook's `ready` flag, which the walk sets under the list lock that orders
the producer's mutation before it; the loop then re-samples the ring under
`r->lock` (a reader proceeds on `count > 0 || write_eof`, a writer on room,
`read_eof` or `write_eof`). The five wakes -- after a read, after a write,
in each close, and in the hangup -- each map onto a buggy config of
[[spec-pipe]]: delete one and its NoStuck invariant produces the
counterexample.

**Which waits a caught note may end** (ARCH 8.8.3). `poll_block_locked`
sleeps with `sleep_noteintr` unless the caller is an elected 9P reader
(`stop_no_park`) whose receive its client did not opt in
(`recv_caught_ok` false): the byte-pipe transport
([[sub-kernel-ninep-transport]]) receives through this wait, and a
send-path pump that unwound would drain nothing and spin its retry — the
rule `srvconn_client_recv` applies to the same reader. Opting in is only
an offer: `thread_caught_note_unwinds` ends the wait only for a
Linux-phenotype thread inside a call on signal(7)'s list
(`note_interruptible`), outside a handler, whose family claim it wins
([[sub-kernel-notes]]). A native reader — the `ut` shell's `$(cmd)`
capture, which does not retry EINTR — still rides a caught note out, and
only death ends its wait. Handles close at exit before the parent's
`child_exit` note is posted, so a Linux parent reading a pipe sees the
child's EOF before its SIGCHLD, as on Linux.

Ring ops are two-segment mod-arithmetic copies; `count`/`head`/`tail`
only ever move under `r->lock`.

`pipe_create_charged`'s rollback ladder is deliberately asymmetric at the
last rung: if the second Spoor alloc fails, the first Spoor's `aux`
is DETACHED before `spoor_clunk` so `devpipe_close` sees no priv and
never decrements the ring ref — then everything is freed manually.
A partial-failure path never exercises the close path's ref logic.

## Data structures

`struct pipe_ring` — **152-byte header + 4096 buf, size-pinned**:
magic, atomic `ref`, count/head/tail, two EOF flags, `r->lock`, the
embedded `poll_waiter_list` `poll_list` (offset 40) — every poller and
blocked reader/writer — and its deferred-walk record `poll_owed` (offset
56), then the `room_list` (offset 96) and its record `room_owed` (offset
112), which hold only the 9P transport's room hooks (vote M66). (It was an
88-byte header with two single-waiter Rendezes until the multi-waiter lift
replaced both with the 16-byte list; the records came in at 96, the room
list at 152.) The ring is a block of its own, 4248 bytes in an **order-1
(8 KiB) allocation**, ~4 KiB slack per live pipe. It is user memory
(`alloc_user_pages`; mm/phys.h): the pool counts it until the second end closes,
whoever keeps the ends, and refuses it when full to all but the system's own
(`exempt`, SYS_PIPE's caller's `proc_resource_exempt`). It was a `kmalloc` that
nothing counted, and Loom rings that keep a pipe's ends could take the system's
reserve with it (audit round 2, B2-1). SYS_PIPE answers a refusal with ENOMEM (vote 22). Witness:
`sys_pipe.ring_comes_out_of_the_pool`.
`struct pipe_endpoint` — 24 B, SLUB-cached, `{magic, ring,
is_read_end}`. Diagnostics: `pipe_total_allocated/freed` (ring-level; tests build only).

## Concurrency

- **A `CNBFRAME` write tells the pollers** of the read end as every other write does
  (`pipe.a_frame_tells_the_reader`).
- **`pipe_frame_fits(write_end, need, pw)`** (vote M65, 2026-12-02): the 9P
  transport's room sample for a pipe-backed mount's tx. Under `r->lock` it
  answers whether a whole frame of `need` bytes fits (`PIPE_BUF_SIZE - count
  >= need`, the `CNBFRAME` write's own test) or the next write fails at once
  (either end hung up or closed, or not a pipe's write end), and files `pw` on
  `r->room_list` with the sample, so a read that frees room after it walks
  the hook. True for a frame larger than the ring, whose write fails at once: a no would be
  one that no drain can turn. The 9P client asks for no such frame (its message size is the
  pipe's). A 9P request asks before it is built, and one that is told no waits on the hook
  beside reply progress
  ([[sub-kernel-ninep-client]]).
- **The room list** (vote M66, 2026-12-03): `r->room_list` holds only those
  room hooks, and only what frees room or fails the next write at once walks
  it -- a read that drains bytes, either end's close and the hang-up, each
  `poll_wake_deferred(&r->room_owed)` beside the `poll_list` walk -- never a
  write, so a frame waiting for room sleeps through the stream queued ahead
  of it (Plan 9's `Queue` keeps writers on `q->wr`, readers on `q->rr`).
  `room_owed` is REF-owned like `poll_owed`. Witnesses (the 9P client's
  back-pressure over two pipes): `spoor_transport.backpressured_send_wakes_on_room` and its `_self_pump`, `_observe_park` and `_observe_pump` twins, `spoor_transport.backpressured_send_fails_once_the_server_stops_reading` and
  `spoor_transport.backpressured_self_pump_ends_at_a_death` (the hang-up's walk
  and the client's own both reach a self-pumping sender at a death),
  `pipe.tx_with_no_reader_is_a_gone_peer` (the write's `-EPIPE` tells the
  client its server went, not that the stream broke), and
  `poll.pipe_room_walk_under_a_client_lock_is_owed` (the hang-up's and the
  write end's close's room walks owed under `c->lock`, each holding a ring
  reference); test accessors `pipe_room_hooks_for_test`,
  `pipe_bytes_for_test`, `pipe_ring_refs_for_test`; `pipe_fail_creates_for_test(n)`
  refuses the next `n` creations as a failed allocation would; `pipe_create`
  is the tests' exempt form.
- **The ring's list walk is a REF-owned deferred record** (the poll chunk,
  2026-10-28, [[chg-2026-10-28-poll-hook-walks]]): all five `r->poll_list` walks are
  `poll_wake_deferred(&r->poll_owed)`. A pipe that is a 9P transport's tx is
  written (`CNBFRAME`) and hung up under the client's `c->lock`; there the walk
  is owed and holds a ring reference (`pipe_defer_tryget`, CAS inc-not-zero)
  until the drain drops it with `pipe_ring_unref`, factored from
  `devpipe_close` -- so a ring whose ends both close under the lock outlives
  them until it is walked (test
  `poll.pipe_hangup_under_a_client_lock_owes_its_walk`). The ring header grew
  by the 40-byte record (56 -> 96).

- The ring ref is `__atomic` ACQ_REL (r15-b F234,
  [[fnd-r15b-f234]]): two CPUs closing the two endpoints
  concurrently raced the plain `--` — lost-update or both-see-zero
  (double-free). `fetch_sub` pre == 1 owns the free; pre <= 0
  extincts.
- **Multi-waiter, on one list (the single-waiter lift).** Every blocked
  reader and writer registers a `poll_waiter` on the ring's `poll_list`
  — the SAME list pollers use — so any number may sleep on either
  direction. This replaced two single-waiter Rendezes whose "a second
  sleeper extincts" rule was fine while pipes were kernel-only and became
  an **unprivileged EL0 crash** the moment two threads of an EL0 Proc
  blocked on the same end (the object-embedded-Rendez hazard: a "fine
  in-kernel" primitive is a crash the day the object is EL0-shared). The
  wake is one `poll_waiter_list_wake` per edge, rousing pollers and
  blocked I/O together.
- The poll-list wake runs AFTER `r->lock` drops on every edge —
  the register/sample side holds `r->lock`, so a concurrent register
  either precedes the mutation (the wake finds its hook) or follows
  it (the sample sees the new state).

## Invariants enforced

[[inv-i9]] specialized to the two-direction state machine —
[[spec-pipe]]'s `NoStuckReader`/`NoStuckWriter`, now carried on the
multi-waiter `poll_list` rather than a single-rendez slot. `EofMonotonic`
pins EOF ordering, and `NoByteAfterEof` (2026-10-05) pins the hangup's
finality: once the write end is hung up, no byte joins the ring. The old `SingleWaiter` invariant is **retired** by the
multi-waiter lift: the property it named — never two sleepers on one slot
— was the very constraint the lift removed, not one to keep proving.

## Error paths

-1: NULL/corrupt priv (endpoint magic extincts — UAF, not an error),
wrong end, negative len, `SLEEP_INTR`. `-EAGAIN`: a `CNONBLOCK` read/write
that would have blocked. `-EINTR` (`-T_E_INTR`): a caught note ended a
Linux caller's wait, nothing moved. 0: EOF (read) or len ≤ 0. Close
extincts on ref underflow or corrupt ring magic.

## Performance

O(n) byte copies, mandatory. One ring-lock pair per op, plus a
poll-list walk whenever bytes move or an end closes (the list lock, then
each woken hook's Rendez lock); a blocked op adds its hook's register and
unregister.

## Prosecution

- Every mutation that can enable a waiter must keep its wake — the
  spec's buggy configs are the executable list.
- Both write arms must refuse on `write_eof` as well as `read_eof`, and
  the `CNBFRAME` arm must post no note. Witnesses:
  `pipe.hangup_write_ends_the_stream` (drain, then EOF; a later write
  refused; POLLERR and POLLHUP; the ring freed once, at the second close),
  `pipe.cnbframe_refusal_posts_no_note` (the same refusal without
  `CNBFRAME` posts the note, one variable away),
  `pipe_blocking.hangup_wakes_reader_with_eof` and
  `pipe_blocking.hangup_wakes_writer_with_epipe`.
- The close-order (flag under lock → drop → poll-list wake → ref
  drop) must hold; waking before the flag is visible loses the edge,
  and dropping the ref before the wake frees the ring, and the list
  embedded in it, under the waker.
- A blocked op that sees `SLEEP_NOTEINTR` returns; it never re-enters
  the wait in the same call.
- `.seekable` must stay false and `size` must stay 0 (#96's two
  pinned properties).
- The rollback ladder's aux-detach must precede the clunk.
- `.may_back_mapping` must stay unset: a mapped end outlives every close.

## Seams

- **`SA_RESTART` is the kernel's, since item 11c.** A pipe wait a caught note unwinds
  with nothing moved answers `-T_E_INTR`, and the kernel re-issues the call under
  `SA_RESTART`, for a Linux guest and a native table alike ([[sub-kernel-notes]]). A
  native read or write of a pipe opts in by `native_note_class`. A write that moved
  bytes returns its count. The item-11 seam this section carried (a pipe wait that only
  death ended) closed with [[chg-2026-10-05-signal7-list]].

The pouch `pipe(2)` translation landed long ago. The "multi-waiter
direction queues (never needed — poll covers it)" this section once
claimed was wrong twice over: it WAS needed (the EL0-shared crash above)
and it is now BUILT (the single-waiter lift).

## Caveats

- `docs/reference/51-pipe.md` (absorbed) shows the pre-blocking
  struct fields, pins the size at 72+4096 in prose, and reports the
  allocation as "order-2 = 16 KiB, 12 KiB waste" — three eras of
  wrong for a pinned struct (actual 56+4096 since the multi-waiter
  lift, 88+4096 before it; order 1, ~4 KiB slack), while `72-poll.md`
  next door documented the 88 of its day correctly. Its
  Performance section still says "No locking at v1.0 (single-CPU)"
  two screens above the Status row recording the lock. And
  `kernel/include/thylacine/pipe.h`'s OWN header block still
  describes the P5-pipe non-blocking semantics ("neither end blocks")
  as current with blocking as future — a code header inverted by the
  next chunk, never updated.
- `52-sys-pipe.md` (absorbed) is frozen at P5-fd-pipe: "userspace can
  `pipe()` but can't actually use the fds", "`uaccess_store_u32`
  doesn't yet exist", `PROC_HANDLE_MAX = 64`. The table went 64 → 256 → 1024
  and now grows on demand to a limit ([[sub-kernel-handle]]); that limit, and a
  page that cannot be had, are what `sys_pipe_for_proc`'s `handle_alloc`
  failure arm reports, two fds at a time.

## Provenance

[[chg-2026-05-14-p5-pipe]] (primitive → blocking + [[spec-pipe]]) →
[[chg-2026-05-14-r15b-atomic-refs]] (F234) →
[[chg-2026-05-20-p5-poll]] (`.poll` + the wake callouts) → 13a
(`notes_post_pipe`) → #811 INTR arms →
[[chg-2026-07-29-96-pipe-fstat]] (fstat + qid identity, the CL-5
build-storm door) →
[[chg-2026-09-06-pipe-multiwaiter]] (the single→multi-waiter lift that
retired the two Rendezes for one `poll_waiter_list`, closing the
EL0-shared crash; `CNONBLOCK`/EAGAIN; the item-11→11c caught-note seam) →
[[chg-2026-10-05-signal7-list]] (the caught-note EINTR for a Linux
caller, kept off an elected 9P reader's un-opted receive) →
[[chg-2026-10-06-haul-p3b]] (the hangup, and no note from a mounted
queue).
