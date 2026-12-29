---
id: sub-kernel-ninep-client
type: sub
title: "The 9P client (shared elected-reader core)"
parent: moc-kernel-ninep
code:
  - kernel/9p_client.c
  - kernel/9p_session.c
  - kernel/9p_transport.c
  - kernel/9p_srvconn_transport.c
  - kernel/9p_transport_mq.c
  - kernel/9p_attach.c
  - kernel/include/thylacine/9p_client.h
  - tools/test-9p-client-progress.py
  - tools/host-tests/9p-client-progress.c
  - kernel/fid_payer.c
  - kernel/include/thylacine/fid_payer.h
  - kernel/test/test_fid_payer.c
  - kernel/test/test_9p_client.c
  - kernel/test/private_client_fixture.h
  - usr/pouch-hello/pouch-hello-fdfull.c
audit: hard
guarded-by: [inv-i9, inv-i10, inv-i11]
validated-by: [spec-9p-client, spec-reader-frame, spec-tag-pool, spec-fid-table, spec-send-room, gate-smp]
locks: [lock-9p-client-c-lock]
hazards: [haz-shared-stream-desync, haz-single-waiter-rendez, haz-death-path-wake]
abis: []
design: ["docs/ARCHITECTURE.md sections 21 + 21.10 to 21.13 + 8.8.1.1"]
created: 2026-07-31
updated: 2026-12-29
---
## The reclaim (FT-3a3, 2026-12-15; ARCH 21.12 part 7)

`client_await_slot_locked` gives the kernel's fids back before it waits or refuses: with no free
slot it calls the client's `reclaim` hook (`p9_client_set_reclaim`, installed with the orphan sink
by `p9_attached_root_spoor`) with `c->lock` dropped, in the walk's class, then decides again. A pass
that gave a fid back leaves its number in `c->reclaim_gave`. At the reserve boundary one pass while the walk
waits is enough, its own or another walk's (`reclaim_gave` is past the number the walk began at, so the pass was begun since), so no walk
is kept from its refusal by racing others for the same fids; elsewhere a refusal needs a pass begun
since the walk last waited, or since a new park (`park_events`), and a walk that is owed a reply is
done with one since it asked: were each wait to earn another, the signal that ends one walk's pass
would wake the next into its own (audit round 15, `9p_client.slot_waiters_pass_once`). The hand-over entry points
take `c->lock`: `p9_client_fid_keep`, `_queue(fid, exempt)` and `_unqueue` (with a progress signal,
so a walk parked on the closer looks again). The parked directory fids' table (`dirfid`) is under
that lock too, so a fid's mark and its entry are one fact: `p9_client_dirfid_put` enters and parks
it, `_take` removes it, unparks it and charges it to the calling Proc as its walk's would be
(`-P9_E_MFILE` at its share), and `_drop` and `_drain` remove what a mutation or a reclaim lets go. A
fid that leaves for a Tclunk, an evicted or refused one too, is marked queued in the hold that removes
it, so a walk in the gap before the Tclunk's build waits for it instead of answering ENFILE.
`p9_client_walk_hold` takes the slot of a walk to come, by the share and the tag and slot waits of a
sync walk; `_held` sends the walk into it and ends the hold whatever comes of the walk, and `_unhold`
gives back the slot of a walk that will not be made: for an op that changes the
server before its own walk ([[sub-kernel-ninep-dev9p]]'s mkdir); a walk at its limit is refused
beside a hold and does not wait for it. One pass runs at a time (`reclaiming`; `reclaims` counts the
passes begun), since an image's fid is in no count between the entry's end and its Tclunk's build. A
walk is therefore refused only once a pass begun after it asked has ended, its own or another walk's;
the one it found running may have looked too soon and does not serve. The loop looks at the table on
every turn, a running pass or not: a free slot is taken, an owed reply read, and only with nothing to
wait for does the walk park for the pass, whose Tclunks and whose end each signal progress. An orphan
the sink takes is queued in its walk's class. An image's idleness is not
under `c->lock`: one that goes idle between a pass and the refusal is given back to the next walk,
and one pushed out by an install closes with no pass around it.
Witnesses: `9p_client.full_fid_reclaim_rescues_walk` (one pass at the boundary rescues the walk; the
control, with no reclaim, is refused at once), `9p_client.full_fid_reclaim_one_pass_at_boundary`
(after a pass that gave a fid back, the walk's own or one counted for another walk while it waited
for the closer's push, no second pass; the control, a pass that gave nothing back, passes again
after the wait), `9p_client.full_fid_reclaim_no_repeat` (a pass that gave nothing back is not
repeated without a wait or a park; the control, a fid parked as the pass ran, earns a second that
gives it back), `9p_client.dev9p_reclaim_clunks_parked`, `9p_client.dirfid_marks_follow_the_table`,
`9p_client.dirfid_take_recharges`, `9p_client.walk_hold`,
`9p_client.walk_unhold_wakes_a_waiter` (and a walk beside the hold is refused at once),
`9p_client.reclaim_under_way_is_waited_for` (beside a running pass a walk is not refused, is given the
slot of the pass's first Tclunk with the pass still running, ends at a kill, runs a pass of its own
after one that began before it asked, and none after one begun since),
`9p_client.dirfid_pushed_out_or_refused_is_queued`,
`dev9p.create_dir_refused_gives_the_slot_back`, `9p_client.unsent_clunk_is_not_waited_for`, and
`dev9p.dirfid_reissue_at_the_share` (a walker one slot below its share is re-issued the parked
fid with nothing on the wire; at the share it reads `EMFILE`, its own walk is refused before the
wire too, and the fid taken for it is clunked).

## The share (FT-3a2, 2026-12-15; ARCH 21.12 part 5; votes M76, M77, M96)

`struct FidPayer` (`kernel/fid_payer.{c,h}`) is a Proc's record for fid slots: `refs`, the
share's `count`, the Proc's incarnation (`stripes`) and a reference on its memory account.
`proc_fid_payer(p)` makes it at the Proc's first walk (a CAS install on `Proc.fid_payer`,
whose reference `proc_free` drops); each charged slot holds another, so a fid that outlives
its binder is uncharged from the record it was charged to, and the share lapses with the
Proc. A walk naming a new fid gets the caller's record before taking `c->lock`
(`client_caller_payer`: none with no Proc, `-P9_E_NOMEM` when it cannot be made), refuses
`-P9_E_MFILE` (24, `T_E_MFILE`) at once if `fid_payer_at_share` -- before the table is read
-- then after the slot wait charges (`fid_payer_charge(fp, !exempt)`: a CAS that refuses at
`PROC_FID_SHARE` = 1024 and re-decides, plus the account's fid count always, an exempt
walk's too, vote M96) and settles (`client_charge_settle_locked`: the slot takes the charge,
or a failed build undoes it). Sites: `p9_client_walk`, `p9_client_walkgetattr`'s bind form,
and the Loom build ([[sub-kernel-loom]]). An exempt walk is never counted against a share.
`client_mark_dead_locked` drops the session's charges. An async build's `-P9_E_MFILE`
completes the op as the other shortages do. Witnesses: `fid_payer.made_once_per_proc`,
`fid_payer.share_refuses_at_the_share` (`kernel/test/test_fid_payer.c`),
`9p_client.fid_share_walk_past_share_is_emfile` (with the table also at the walker's limit:
EMFILE, not ENFILE; a partial walk and a close's build give the charge back; the destroy
drops the rest), `9p_client.fid_share_ends_with_the_session` (an exempt slot outside the
share; the death drops the charges) and `9p_client.async_walk_charges_its_payer` (a Loom
walk's slot is the wire's payer's, not the building thread's: taken at the build, given back
by a build that fails after it and by the Tclunk, `EMFILE` at the share with nothing built).

## The walk takes its number; the class (FT-3a1, 2026-12-15; ARCH 21.12 parts 3, 4, 6)

`p9_client_walk(c, src, &new_fid, ..)` and `p9_client_walkgetattr(c, src, &new_fid or
NULL, ..)` no longer take a caller's number: the session takes the lowest FREE slot at
the reservation ([[sub-kernel-ninep-session]]) and `*new_fid` is the bound number, or
`P9_NOFID` when nothing bound. `p9_client_alloc_fid` and `c->next_fid` are gone. The walk
is for the calling thread's Proc: `p9_client_caller_exempt()` (`proc_resource_exempt` of
`current_thread()->proc`) is the class its reservation records. `client_await_slot_locked(c,
exempt)` asks `p9_session_fid_room`, which grows the table first: FREE proceeds, OWED
pumps, STAGED parks, FULL is `-P9_E_NFILE`, NOMEM is `-P9_E_NOMEM` (`P9_E_NOMEM` = 12); and
`client_await_walk_locked` re-asks the tag, the room and the slot after either wait. A Tclunk is
for the caller (`p9_client_clunk_async`, `_nowait`, `p9_client_clunk`) or for a named
class (`p9_client_clunk_async_for`, the closer's). The orphan sink takes the binding walk's
class (`p9_orphan_sink_fn(arg, fid, exempt)`, from `p9_dispatch_result.bound_exempt`). An
async build's `-P9_E_NOMEM` completes the op as `-P9_E_AGAIN` and `-P9_E_NFILE` do.
Witness: `9p_client.full_fid_boundary_skips_tcb_replies`. A walker in a Proc that is not
exempt, at the reserve boundary with only the TCB's Rclunks owed, is `-ENFILE` at once and
reads none of them; once a user's close is owed the same walk waits, reads the replies and
binds a slot.

## A walk that finds the fid table full (FT-2, 2026-11-30; ARCH 21.12)

A walk naming a new fid needs a tag, room for its frame and a fid slot under one lock hold.
`p9_client_walk`, and `p9_client_walkgetattr` when it names a new fid, call
`client_await_walk_locked`: the wait of every op (ARCH 21.13), then
`client_await_slot_locked`, then all three again, since either wait may drop the lock. The slot wait asks the session for its room
(`p9_session_slot_room`, [[sub-kernel-ninep-session]]) and acts on the answer. FREE
proceeds. FULL, every slot bound and none reserved, returns `-P9_E_NFILE` (23, `ENFILE`)
at once, because only a close can free a slot. OWED, some reservation's frame on the
wire, reads the reply itself or parks behind the elected reader
(`client_pump_or_park_locked`), as the tag wait does. STAGED, no reply owed and a fid queued
to the closer, parks without reading (`client_park_for_progress_locked`), and the closer's push
wakes it. A slot that another thread gives back with no reply wakes the waiter in either state. The checks run in the order
dead, the caller's death, the room, then a pending stop (a debugger's or ^Z), which parks
the waiter holding nothing. Until this a walk that found bound plus reserved at the cap failed `EIO`
at its build, and a close's Tclunk kept its slot until some other request read the
Rclunk: one process opening 1018 files wedged every open in the system (ARCH 21.12, "As
built until now").

A reservation is on the wire as soon as the lock is free again: build and push are one step,
in one hold of `c->lock` (ARCH 21.13; **Room before the frame** below).
`client_frame_pushed_locked`, called by `client_push_locked`, `p9_client_submit_async` and the
dying thread's Tflush sends, calls `p9_session_mark_sent`, which records the frame on the
wire and turns its slot owed, and signals send progress when the slot turned. So a STAGED
answer means that a fid queued to the closer is all that could free a slot: its Tclunk's
push, or the closer's giving it up, ends the wait. One kind of request is not made at all after a stop:
`p9_client_read_unless_stopped` (a terminal's read, whose right to be made can end while its
Proc is stopped). `client_await_frame_locked` with `stop_ends` asks, in the hold that would build it, for a stop that is
pending and then for the mark of one that is over (`client_stop_came`, `job_continued`), and answers
`P9_CLIENT_STOPPED` with nothing built. A Tflush of such a read goes like any other. The private progress
engine alone builds a frame and sends it in pieces with the lock free between them. It
marks a frame the same way at its last byte (the cursor, and the handshake for
its Tattach; R21), so a private walk on the wire reads OWED. No sync walk waits on a
private session (`p9_client_walk` refuses one before the wait), and the async build
reads STAGED as `EAGAIN`, like OWED ([[sub-kernel-loom]]). `tools/test-9p-client-progress.py` slices
`client_frame_pushed_locked` with `p9_client_submit_async`.

Tests: `9p_client.full_fid_walk_reads_owed_clunks`, `full_fid_table_is_enfile`,
`full_fid_async_walk_refusals`, `full_fid_walkgetattr_reads_owed_clunk`,
`full_fid_staged_slot_parks`, `full_fid_push_wakes_staged_walk` (the push's own signal is a
staged waiter's only wake), and the waiter's own exits: `full_fid_slot_wait_stop_parks` (stopped, it leaves
the send list, sends nothing, and on the resume reads an owed reply),
`full_fid_slot_wait_session_death` and `full_fid_slot_wait_caller_death` (each answers
`EIO` at once, nothing sent) (`kernel/test/test_9p_client.c`).
`full_fid_walk_reads_owed_clunks` walks only once its control holds (the clunks' slots
owed), as `full_fid_walkgetattr_reads_owed_clunk` does, so a lost owed mark fails at the
control instead of parking the suite (R23). Those two walks and `full_pool_sync_op_gets_a_tag`'s
run on a thread of their own, bounded by the suite's soft budget and killed past it, so a
slot wait that parks on owed replies instead of reading them, or a sync op's tag wait that
parks on a full share instead of draining, fails at the witness's "returns" verdict instead
of parking the suite (R24). The runner's thread sweep kills and reaps that thread with the other
op threads before the release destroys the client (`9p_client.release_sweeps_the_walker`); one its
kill does not end, the suite's ender marks both shared clients device-gone
(`9p_client.release_ends_a_kill_deaf_walker`), and one that outlives that too stops the suite
([[sub-substrate-kernel-suite]]). The bound
covers those two waits only: the tables are filled, and the full-pool burst sent, by the
suite's own thread through the shared pump and drain, so a regression there still parks the
suite, which test.sh's timeout reports. The device witness
`tools/interactive/ls-fid-table.exp` drives `usr/pouch-hello/pouch-hello-fdfull.c` in two
legs. The share: one process holds 700 cached opens of a file, one fid each, and asks for a
lock, which takes a fid for its owner, and before which each of the opens binds a second; that
passes 1024, so the lock reads errno 37 and gives its owner's fid back. Exactly one open for
writing fits then, a lookup taking no fid on its way through a mount, and the next reads 24;
one just after 8 closes reads 0, since a close gives its share back when it is sent. (A lock for each open would never get there: a granted lock drops the file
from the cache, and every later open holds one fid.) The table: three holders
open 950 files each and run the filler as the last one's child, waiting in `waitpid`, which
sends nothing on the session; the filler meets the limit of a Proc that is not exempt (3840)
before its own, must read errno 23, closes 8 and reopens at once with errno 0, so only its own
walk can have read the owed replies; after all exit the session recovers. The models are
[[spec-fid-table]] (the slots and the wait) and [[spec-9p-client]] (the recycled numbers).
A sender stopped forever before its push holds no slot; one stopped after it is owed a reply,
which any reader reads.

## Tlock and Tgetlock (B-3h, 2026-10-29)

`p9_client_lock(c, fid, type, flags, start, length, client, client_len, &status)` and
`p9_client_getlock(c, fid, type, start, length, client, client_len, &out)` follow
`p9_client_fsync`'s shape. A conflict is a status (`P9_LOCK_BLOCKED`), not an
error: the server never waits. The session sends the fid as `proc_id` and an
empty client id. Stratum keys its owner on the fid and ignores both. An Rlerror
maps through `map_error`, which folds a server EBADF to `-P9_E_IO`. The
callers are [[sub-kernel-ninep-dev9p]]'s lock slots.

**Nothing is sent again.** A Tlock UNLCK waits for a tag and for room as every op does (ARCH
21.13), so on a live session it fails only on the server's answer, a caught note's flush, or
the caller's death; no memory of the kernel's is asked for on the way. The same holds for
the Tgetattr by which a close learns the file's identity before its whole-file unlock.
Until 2026-12-25 a frame that met a full ring needed a copy, and one whose copy found no
memory came back unsent, so both had a loop that sent them again, with a bound for each
caller and an errno of its own. Legs in [[sub-kernel-ninep-attach]]'s file:
`p9_closer.unlock_waits_for_room`, `close_unlock_waits_for_room`,
`closer_unlock_waits_for_room`, `lock_ident_waits_for_room`,
`exit_close_unlock_killed_stays_owed`, `exit_close_refused_unlock_is_answered`,
`closer_refused_unlock_is_answered` and `unlock_ends_when_its_session_dies`.

## The session's create ends (2026-10-19, B-3e M7)

`struct p9_client` gains `client_end` and `server_end`, two principals
([[dec-2026-10-18-create-speaks-for-a-session-end]]): the one the server
authenticates (a `/srv` conn's opener, or a caller-supplied transport's
attacher) and the `/srv` poster (PRINCIPAL_INVALID for a caller-supplied
transport). `p9_client_set_ends(c, client_end, server_end)` is their one stamp,
made by the attach paths on the still-private client before the root Spoor
publishes, under the cape's rule: plain fields, never flipped, ordered against
every later op by the handle publication. `p9_client_init` resets both to
PRINCIPAL_INVALID, so a client struct re-initialized in place never carries its
last life's ends, and a client never stamped admits no create. The client only
holds them: the attach layer decides them ([[sub-kernel-ninep-attach]];
SYS_ATTACH_9P in [[sub-kernel-syscall-dispatch]]) and `dev9p_create_admits`
consults them ([[sub-kernel-ninep-dev9p]]). `dev9p.client_init_clears_ends`
pins the reset.

## Purpose

A client whose owner must not allocate later, a private Loom session, calls
`p9_session_reserve_tags` before use, so asking for a tag never grows the table.

The kernel's 9P2000.L client: consolidates the wire codec, the session state
machine, and the transport byte-pipes into one op-per-function API
(`p9_client_*`), and is the single object a dev9p mount hands to EVERY Proc
whose territory resolves through it. It is therefore not a per-caller
convenience but a **multi-Proc-shared, internally-locked, pipelined**
component: the SYSTEM Stratum mount, the per-user home mounts, corvus, and
netd's `/net` each ride one instance, concurrently, from different CPUs.
That sharing is what makes every design decision here a whole-system
availability decision ([[lin-9p-client]] lesson 1).

Layering: `syscall / dev9p` → **p9_client** → `p9_session` (state machine) +
`p9_transport` (byte pipe: srvconn, spoor, loopback, mq-test) → `p9_wire`
(codec).

## Contract

One function per op, `0` on success / `-errno` on failure:

- **Lifecycle**: `p9_client_init` (caller provides the recv buffer sized to
  msize; the struct is ~50 KiB — never stack-allocate), `p9_client_destroy`,
  `p9_client_close`.
- **Handshake**: `p9_client_handshake` (Tversion + Tattach; runs on a
  still-private client with `HANDSHAKE_DEADLINE`, then steady state blocks
  with no per-op deadline — death-interruptible instead).
- **Path**: `p9_client_walk` / `walk_one` / `walkgetattr` (POUNCE fused) /
  `clunk` / `clunk_async` (fire-and-forget; ownerless Rclunk drain). Both
  wait for a tag and for room before the build, and both return `-P9_E_AGAIN` when
  the caller is dying on a live session: nothing was built and the fid is STILL BOUND, so
  the caller hands it to the closer ([[sub-kernel-ninep-attach]]).
  `clunk_nowait` is `clunk_async` for a caller no death can pull out of a
  wait (a kernel thread, an exit close; `dec-2026-10-07-exit-close`, part A):
  `client_await_frame_locked` with `may_wait` false answers `-P9_E_AGAIN` where it would
  pump or park, for want of a tag or of room, again with nothing built.
  `p9_client_fid_held(c, fid)` (live, OPEN, bound) is the leak test a failed
  clunk is judged by; `p9_client_set_orphan_sink` installs where an
  ownerless late walk reply's fid goes.
- **I/O**: `lopen` / `lcreate` / `read` / `write` — reads and writes clamp a
  single op to the negotiated msize payload and return SHORT
  (`client_max_read_count` = msize − 11; `client_max_write_payload` =
  `client_frame_cap` − 23, the message size or the buffer, whichever is less); callers loop per POSIX short-op
  discipline.
  A reply that claims more than its request carried, an Rread, Rreaddir,
  Rwrite or Rweftio count past the op's, fails that op with `-EIO` and leaves
  the session up: the caller subtracts the count from what it has left, and so
  does the program behind `write(2)`.
- **Metadata / mutation**: `getattr` / `setattr` / `readdir` / `statfs` /
  `fsync` / `symlink` / `mknod` / `rename` / `readlink` / `link` / `mkdir` /
  `renameat` / `unlinkat`.
- **Weft**: `p9_client_weft` (Tweft → share_id + ring geometry) /
  `p9_client_weftio` (the zero-copy data drive).
- **Async front-end** (the Loom completion seam): `p9_client_submit_async`
  (`p9_rpc.on_complete` = WAKE_RENDEZ vs POST_CQE),
  `p9_client_reader_pump_ready` (LOOM.md 8.6, 2026-10-06: read ONE frame,
  over a ready stream only -- under `c->lock` a dead session, or one whose
  transport is closed, is DEAD (a closed transport samples ready while a
  backend that does not own its ends still reads the live stream, where
  `recv_now` finds nothing: a pumper would loop; round 2, P3-3, and the hook
  refuses both with `-P9_E_IO`), a held role BUSY, a transport whose `recv_ready` says no IDLE; otherwise take the
  role, read what is waiting with the transport's `recv_now` (never sleeping),
  demux a whole frame (PROGRESS), release and hand on. A frame found in part
  stays with the client and the pump is IDLE (2026-10-06, the self-audit's
  S-3): the one dev9p poll kthread reads pipe-served sessions too, whose
  server or another holder of the read end must not be able to hold it. No
  stop or death unwinds it, and it leaves the stop latches alone),
  `p9_client_reader_hook` / `_unhook` (file ONE
  `struct p9_reader_hook` to learn when pumping could progress: a HELD role
  on `role_waiters_list`, a FREE role with nothing to read on the transport's
  readiness list, never both; dead -> `-EIO`, a frame on a free role -> 0 and
  nothing filed, hooked -> 1), `p9_client_handoff_reader` (tests build only), and
  `p9_client_abandon_async`. The fan-in waiters -- the Loom `ENTER`, the
  SQPOLL kthread ([[sub-kernel-loom]]) and the dev9p poll kthread
  ([[sub-kernel-ninep-dev9p-poll]]) -- pump and hook every client they wait
  on through these two.

Error convention: `-EINVAL` bad args/magic · `-EBUSY` not-OPEN · `-EIO`
lower-layer failure · `-<ecode>` the server's Rlerror ecode, **bounded to
`[1,4095]` (Linux `MAX_ERRNO`) before negation** and otherwise collapsed to
`-EIO` (`map_error`), except EBADF, which reads `-EIO` (only the kernel's
handle gate answers EBADF); callers of Stratum-extension surfaces may still need
to translate the in-range `STM_E*` codes. `-P9_E_INTR` (EINTR) means a caught
note interrupted the op AND the server's `Rflush` confirmed it cancelled, so
the op had no effect (flush(5)); an op whose reply beat that `Rflush` returns
its result instead.

## Mechanism

**Elected-reader pipelining** (Plan 9 `devmnt`/`mountio`). Each op allocates
a stack `struct p9_rpc`, registers it on its tag's session entry
(`client_register` -> `p9_session_set_owner`, which must take: a registration
that did not would leave the op waiting for a reply that drains ownerless, so
it is an `ASSERT_OR_DIE`; the entry's `owner` replaced
the client's `inflight[]` array on 2026-10-07, so freeing a tag drops its
registration) under `c->lock`, sends its frame, then enters `client_wait`: a submitter
with no reply yet becomes THE reader (one at a time via `c->reader_active`),
drops the lock, `reader_recv_frame`s one frame, retakes the lock, demuxes it
by tag to the owning rpc (APPLIED there -- `client_apply_reply_locked`
dispatches it from the transport's buffer into the op's `out`, freeing its tag,
and `client_fill_into_locked` copies its variable part to the op's `into` --
then the owner's rendez woken), and repeats until its own
reply lands; everyone else sleeps on their OWN rpc rendez. The reader applies
every reply it reads, sync or async (one on a tag whose frame is not yet on
the wire kills the session instead, below), so a tag is free when its reply is read,
not when its owner next runs (ARCH 21.11 part 4, 2026-10-07,
[[dec-2026-10-07-tag-pool]]): until then a sync reply was stored and its
owner dispatched it, so a stopped owner held its tag until its resume, and a
tag drainer had to tell that "owed" tag apart (`client_tag_owed_locked`,
deleted). A departing reader hands the role off
(`client_handoff_reader_locked`, walking only the sync-owned entries through
`p9_session_next_sync_owned`) to one still-pending rpc — skipping
an rpc whose thread is parked for a stop (`rpc->stop_parked`, which the thread
sets itself in `client_debug_stop_park` under `c->lock` for exactly the park's
span; the Proc's stop flags are not read, because a resume-then-re-stop flips
them while the thread never runs) so the role lands on a runnable survivor, and
skipping an rpc still `sending` (registered, but its thread is still getting a
frame onto the wire: a flush(5) waiter that lacks room for its Tflush, or a private
frame in its cursor's hands). A dying thread
is never stop-parked: `client_stop_pending` asks `thread_stop_requested`, which
answers false once the group's exit message is published, so it does not park,
and a park its group's death finds ends at once and clears the flag. Its op
takes the role like any other: `client_wait` bounces the role on if the thread
is dying outside its exit close, and a closer in its exit close keeps it and
reads its own reply (DEBUG-FS-DESIGN 5g). Nor is a thread with `stop_held` (dev9p's flusher of held writes, DEBUG-FS-DESIGN 5c.8): to every wait and loop
of the client it is one that nobody stops, it may be the elected reader meanwhile, and it parks behind its op.
The handoff sets `be_reader` as a
pure advisory wake-hint (election
is gated solely by `reader_active` under the lock, so two readers are
impossible regardless of how many carry the hint). A sending thread sleeps on
the send list, where neither the handoff's wake nor its `be_reader` check
reaches it, so a designation there waited for an unrelated wake; and a death
or a stop there (including the stop detour inside that sleep) took the role
with it, leaving a survivor in `client_wait` with no reader (flush(5) round 2
F2, 2026-09-30).
It needs no designation: every departure signals the send list first, and a
woken sender self-elects; a waiter that lacks a tag is woken the same way, because the
reader that applies a reply signals the send list as it frees the tag. `client_wait` clears `sending` on entry, so every
rpc a designation can reach is one that can act on it.

**Room before the frame (ARCH 21.13, 2026-12-25; [[spec-send-room]]).** A transiently-full
c2s ring is back-pressure, never death, and an op meets it before it has built anything.
`client_await_send_locked(c, vary)` is every sync op's first step: it asks for a tag AND for
room for a frame of the op's size, and returns only when one hold of `c->lock` has seen both.
The caller builds and pushes in that hold (`client_push_locked`), so no built frame is off the
wire while the lock is free, nothing copies one, and a waiter holds no tag, no slot and no
memory. (Two come with something that no other answer needs: mkdir's walk with the slot held
for it, a flush(5) waiter with its op's tag.) The size asked is `client_frame_most(c, vary)`: `P9_FRAME_FIXED` (128, the fixed part
of any op, pinned by a `_Static_assert`) plus the bytes of the op's names or data, and never
more than `client_frame_cap(c)`, the session's message size or the buffer's if that is less.
Every build gets the same cap, so a request whose names would make a longer frame is refused
at the build (`-EIO`). The cap is the message size and not the buffer's because an empty ring
takes a message for certain: a pipe mount's message is the whole 4096-byte pipe, and a wait
for more than that would never end (`spoor_transport.longest_write_waits_for_an_empty_pipe`;
`syscall.c` pins the two sizes to each other).
`client_await_frame_locked(c, how, bytes, may_wait)` is the loop below it, which the clunks
call directly, with a Tclunk's 11 bytes and a closer's memory class. Each turn looks for the
session's death, then the caller's, then for tag and room; a stop parks it role-free
(`client_debug_stop_park`); a caught note does not end it. A walk that names a new fid needs
a slot too: `client_await_walk_locked` asks for each again after the other's wait and
returns when one look has seen all three (`9p_client.slot_wait_asks_for_room_again`).
A push that finds no room after all has a stranger writing into the client's ring. srvconn
lets nobody (votes M67 to M69); on a pipe mount the attacher can, whose own stream that
breaks, and its session dies (`9p_client.stranger_in_the_ring_ends_the_session`). A kernel
with tests dies on a frame longer than its op asked for (`room_asked`), and
`9p_client.every_op_asks_for_its_room` drives every op past it.

The wait itself, `client_pump_or_park_locked`: (1) if no reader is active, the waiter takes
the role and waits for **a reply's bytes or for what it lacks**, whichever comes first
(`client_reply_or_need_locked`): room for its frame (vote M65) or, with no lack of room, progress
that another thread made (a slot or a fid given back; audit round 25). A sender that lacks room
does not hear progress, which cannot make any (round 26). Its three hooks, on the transport's readiness list, its
room list and the senders' list, share one rendez, and it counts in `send_waiters` as a parked
sender does, so `/ctl/9p-sessions` shows it. Of a reply it takes only the bytes that are there
(`do_reader_recv_frame`, `now` = true): with a frame still short it waits on, and what it has
read stays in the client's buffer for whoever reads next. So no sender ever sleeps in the
transport's recv, where neither room nor progress would reach it; `client_wait`'s elected
reader alone does. A whole frame is applied (another op's, or for a flush(5) waiter perhaps its
own), room or progress ends the turn unread; then the role is released, progress signalled and the role handed off; (2) else it
**parks** on `c->send_waiters_list` — a multi-waiter `poll_waiter_list`, each
sender on its own stack rendez ([[haz-single-waiter-rendez]]) — with a second
hook on the transport's room list (`p9_transport_send_ready`), until
`client_send_progress_signal` (fired per demux and on reader departure), room
for the frame, or death; then the loop asks again. Room, not a reply, is what
frees c2s: a server may read requests and hold their replies (the Mac
line's relay to a stopped app, OPEN-BUGS 2026-12-02T07:37Z), and #349's wait
for a reply alone left such a sender asleep over an empty ring (ARCH 21.10,
M65). Only a drain or a close walks a room list (vote M66: the writers' list
apart from the readers', Plan 9's `q->wr`), so a woken park retries into room
unless another sender took it first, and a woken pump samples both hooks
again instead of trusting a flag. On srvconn the reply hook shares its list with every
mutation of the rings, so a wake may be for another edge (ARCH 21.10 M66): the pump samples and
sleeps again, and never spins. A waiter that lacks a tag or a fid slot alone passes no room: a reply frees what
it needs, or another thread gives it back.
There is no queue: small frames that never stop can keep a large one out (part 7 of ARCH
21.13 says why that is accepted, and `send_room_tight.cfg` shows it). Until the session is OPEN the pump's wait also ends at
the transport's deadline (vote M70, `p9_transport_deadline`): a handshake whose
server answered Tversion before reading the bytes an EL0 client left in c2s,
and then went quiet, would otherwise hold its Tattach there for ever, though
the recv beside it is bounded. The lapse latches the still-private client dead,
as the recv's does, so the send loop finds it dead and the attach fails -EIO
([[sub-kernel-ninep-attach]]); an OPEN session takes no deadline there (#841).
Witnesses `9p_srvconn_transport.handshake_room_wait_ends_at_the_deadline` (the
real attach) and `9p_srvconn_transport.backpressured_open_session_takes_no_deadline`.
The session cannot turn OPEN under that wait: an Rattach read before the
Tattach is built names a tag no op holds, so it answers nobody, and the attach ends at its
deadline (`9p_srvconn_transport.handshake_early_rattach_is_no_attach`).
Witnesses: `9p_srvconn_transport.backpressured_send_wakes_on_room` (the park, drained by a 9P-mode read), `..._blocking_drain` and `..._nonblock_drain` (the park, drained by a byte-mode blocking read and by an `O_NONBLOCK` read), `..._self_pump` (no reader elected: a reply read with c2s still full, then the drain), `..._observe_park` and `..._observe_pump` over a SrvConn, and
`spoor_transport.backpressured_send_wakes_on_room` and its `_self_pump`, `_observe_park` and `_observe_pump` twins, `spoor_transport.backpressured_send_fails_once_the_server_stops_reading` and
`spoor_transport.backpressured_self_pump_ends_at_a_death` (a death with no
drain and no reply: the tx hang-up's room walk and the senders' list reach the pump) over
two pipes (ARCH 21.10 M66). Of the reader's part: `9p_srvconn_transport.room_wakes_a_reader_inside_a_frame`
and its spoor twin (the server stops inside a reply, then drains c2s),
`9p_client.slot_given_back_wakes_a_reading_walk` (a held slot given back while a walk reads for
want of one), `9p_srvconn_transport.progress_leaves_a_reader_that_lacks_room` (the same slot, and
a reader that lacks room keeps the role and signals nobody). Of the wait itself: `9p_client.waiting_sender_holds_nothing` (tags, slots and
the free memory stand as before while a large write waits),
`9p_client.room_wait_comes_before_the_build` and `9p_client.stopped_waiting_sender_is_passed`
(a sender stopped for good keeps nobody else out).

**A Tclunk the caller cannot send leaves its fid bound (2026-09-29,
FID-LIFECYCLE section 9).** A dying thread sends nothing: `client_await_frame_locked` looks
for its death before it looks for a tag and room, so its Tclunk is never built and the fid
stays bound. The clunk returns `-P9_E_AGAIN` and the caller hands the fid to the closer.
Every other op answers `-P9_E_IO` there, since `P9_E_AGAIN` is EAGAIN, which a read must never
surface for a death. Before 2026-09-29 the build unbound the fid, the send was refused, and the
server kept the fid until the session ended: gopls's kill of a `go` child in its spawn thunk
did it three times a boot. The one op that fails for want of memory is a walk, whose fid slot
may need a new chunk of the table: `-P9_E_NOMEM`, which a union takes for a shortage and no
hole ([[sub-kernel-stalk]]; `dev9p.no_memory_is_told`). A dead session keeps
`-P9_E_IO`: its fids died with it. Tests, each seen red by a sabotage:
`9p_client.clunk_dying_keeps_fid_bound`, `.clunk_killed_while_parked`,
`.clunk_killed_in_tag_drain`, `.clunk_dying_waiter_sends_no_flush`,
`.flushed_walk_late_reply_to_sink`, `.abandoned_walk_late_reply_kept`,
`.abandoned_async_clunk_not_flushed`, `.clunk_rlerror_drains_as_clunk`, and
the fail-closed trio `.clunk_malformed_reply_fails_closed`,
`.abandoned_walk_malformed_late_reply_fails_closed` and
`.flush_malformed_reply_fails_closed` (the recording responder answers one
T-type with a 9-byte reply no parser accepts); the dying thread is
`test_dying` (kernel/test/test.c), killed the way the group-terminate cascade
kills each peer.

**An async submit cannot wait, so a shortage is its retryable error (NP-4b,
2026-09-28).** `p9_client_submit_async` checks the async share and the op
share BEFORE it builds (ARCH 21.11 part 2: async ops -- Loom ring ops, the
dev9p poll arm -- hold at most a quarter of the table's tags, marked with
`p9_session_mark_async` after the build; one with `rpc.awaited`, a poll's snapshot,
asks for the op share alone, so 16 parked reads do not keep a poll from its answer:
`9p_client.parked_ops_in_a_full_pool`; its memory is its thread's, `client_grow_class`,
`9p_client.snapshot_has_its_threads_memory`). With no room it first reads the replies that have
come (`p9_client_reader_pump_ready`, 64 at most, never under `no_wait`): a clunk's sender does not
wait for its reply, and a ring with nothing in flight reads for no session
(`9p_client.refused_submit_reads_first`). On a send that meets a full ring
(`P9_TRANSPORT_EAGAIN`) it drops the registration and takes the op back whole with
`p9_session_retract_unsent` (the tag, and the fid a Tclunk unbound at
build). Either way the op completes with `-P9_E_AGAIN` (== T_E_AGAIN), and
the shared session stays live. Before, a full ring latched the WHOLE session
dead (every op of every Proc on the mount failed) and a full pool read as
`-EIO`, which dev9p's poll reported as a socket error. A resubmitted op goes
out (`9p_client.async_send_eagain_keeps_session_alive`,
`9p_client.async_full_tag_pool_is_eagain`, both seen red first).

**A sync op waits for a tag (ARCH 21.11 part 3, 2026-10-07,
[[dec-2026-10-07-tag-pool]]).** The wait of **Room before the frame** covers both. It
fails only when the session dies or the caller is dying (`-EIO`, nothing
built). Until then a full pool failed every sync op but the clunks with
`-EIO` at the build (against ARCH 21.5), and nothing above the client
retries: a write-behind flush that met a full pool dropped its data, with no
close to report it. The wait ends because the reader frees a tag when it
reads the reply (part 4 above). Where memory alone keeps the table from growing
(`p9_session_wants_memory`) the wait has a deadline of 100 ms and asks again: `again` in
`client_pump_or_park_locked`, which a parked waiter passes to its sleep and the reader to
`client_reply_or_need_locked`, so that it does not sleep where no reply will come. A lapse
leaves the reader's role unread and signals progress. The slot wait asks the same way
where the table is below the walker's limit. Whose memory: a Proc of the TCB is not
refused it for a sync op; a clunk is, and so is a thread of kproc's (a closer writes and
unlocks for whoever closed). Witnesses: `9p_client.tag_wait_asks_for_memory`,
`.fid_wait_asks_for_memory`, `.tag_wait_for_memory_ends_at_a_death`,
`p9_closer.waits_for_memory_as_a_user`. An async submit with `no_wait` set (a poll's arm, under
`g_dev9p_poll_lock`) lets the table grow out of free memory alone, and
`p9_client_async_prepare` makes room before that lock: `9p_client.async_growth_under_a_lock`.

**Where the payer has a limit** (2026-12-26, S29-546) the tables do not grow under `c->lock`, and
`client_grow_asking` makes the next piece with the lock let go ([[sub-kernel-ninep-session]]). Four places
call it: the tag wait, the slot wait, `p9_client_async_prepare`, and `p9_client_submit_async` when its
submitter may let go (`no_wait` unset). Each looks at everything anew afterwards, whatever the answer, since a
reply may have come and signalled meanwhile; and each asks once and then again only after a wait, so a refusal
is a wait of 100 ms and no loop. A clunk that may not wait asks too: that is no wait for the server. A walk with
nothing owed hears `-P9_E_NOMEM`. The TCB's requests pass a full pool and not a limit. Witnesses:
`9p_client.table_waits_under_a_limit` (a tag behind the reader and as it, the TCB's, a clunk's, a slot; one page
short it waits on), `.async_growth_under_a_limit`, and `.a_late_piece_under_a_limit`, where a peer brings the
directory in the middle of the making.
Witness of the wait: `9p_client.full_pool_sync_op_gets_a_tag`
(the op share lowered to 64; an async-clunk burst of 70 fills it; a sync walk
then gets a tag; RED before, `-EIO`). Since TP-3 the table grows past 64 and a
burst alone fills nothing (`9p_client.tag_table_grows`: 70 clunks hold 70
tags in two chunks, none drained); the share is what a sync op can still find
full, and `9p_client.async_share_leaves_sync_tags` shows deferred async ops
cannot fill it for the sync ops.

**Abandon on death.** A Proc dying mid-op drops its registration, and sends `Tflush(oldtag)`; the tag stays reserved
(`awaiting_flush`) until its Rflush — never freed by a late original reply.
A Tclunk is never flushed (flush(5)): a flush the server honours would cancel
the clunk, and the fid, unbound at the build, would stay live on the server
with nobody to clunk it. A sync clunk whose waiter dies or is interrupted
leaves the Tclunk in flight without an owner, like an async one, and returns
0; `p9_client_abandon_async` leaves an async Tclunk the same way. A flushed or
abandoned WALK's late reply binds its new fid (the session's
`honour_late_walk`, or the normal arm for an abandoned tag); the demux hands
that fid to the orphan sink, only when the dispatch succeeded (`client_orphan_fid_locked`: `orphan_handed`, or
`orphan_kept` when there is no sink or it cannot take the fid, and the fid
then dies with the session). A late Rweft names a share that nobody will claim: the same arm hands its
identifier to the share sink (`p9_client_set_share_sink`, `client_orphan_share_locked`:
`shares_handed`, or `shares_kept`, and then it is the server's until it takes it back
itself; one of a session is said on the console, and `share_told` says that the line had room there:
`9p_client.kept_share_is_told_once`). A session whose server the kernel does not
know, as a pair of pipes, has none. The `9p: op abandoned` line says which of
`flush sent` / `flush rolled back` / `flush send failed` / `no flush staged`
happened; before 2026-09-29 a rolled-back flush read "flush sent".
The flush sends are EAGAIN-aware WITHOUT pumping (a dying thread must not
park): on EAGAIN or a failed build, `p9_session_flush_rollback` /
`p9_session_mark_abandoned` fall back to the ownerless reclaim (the
`abandoned` bit: the late original reply frees the tag; the victim is
excluded from `any_outstanding_on_fid` so a cancel-then-close Tclunk still
sends). Only a genuine transport break latches the session.

**A caught note flushes and waits (flush(5), 2026-09-30; ARCH 8.8.3 and
21.10).** A caught note that interrupts a Linux-phenotype op's wait
(`CLIENT_WAIT_NOTEINTR`, 11b-9p) leaves the thread alive, so the death abandon
above is wrong for it: flush(5) says a reply that arrives before the Rflush
must be honoured. From 11b-9p until this fix, an interrupted socket or pts
read lost the bytes the server had consumed, and a write that had completed
reported EINTR. `client_flush_wait` now marks the rpc `noted`: the note stays
pending until the EL0-return tail, so every later wait for the op is killable
only (`sleep`, and `reader_recv_frame` with `caught_ok=false`), or it would
only interrupt again (the claim is the thread's to re-take). The rpc KEEPS
registration. Then it asks for room for a Tflush (9 bytes, `P9_TFLUSH_LEN`) and for a flush tag (the
headroom of ARCH 21.11 part 2 always has one but in a reserved table that is full). With
either missing it makes one unit of
progress at a time and looks at its own reply after each, because this op is
on the wire and a pump can demux its answer, so a loop that waited only for what the flush
lacks would read on past it. A unit is a pump
(`client_pump_or_park_locked`): the reply it reads is applied at once, so a
tag it frees is free when the pump returns. With both there it builds and pushes the Tflush in
that lock hold, marks the op `owner_waits` in
the session and itself `flushing`, and waits in `client_wait` for the
first answer:
- **The original reply first.** The demux applies it at once, in wire order,
  with `client_apply_reply_locked` -> `p9_session_dispatch_flushed_rmsg`: the
  whole reply, fid state included, into the caller's `out`, with the tag still
  reserved until the Rflush (I-10 unchanged). It drops the registration. The
  call returns its result, and the Rflush drains ownerless later
  (`demux_orphan_flush`). A reply that lands before the Tflush is built is an
  ordinary one: the demux applies it, both waits end at `rpc->done`, and no flush is owed.
- **The Rflush first.** The orphan-flush arm reads the victim registered on
  the flush's `flush_oldtag` before dispatching; the dispatch frees both tags
  and drops that registration with the victim's entry, in the same critical
  section, so the tag cannot be reused under it, and the arm sets `flushed`. The call returns
  `-P9_E_INTR` (`CLIENT_WAIT_FLUSHED`). A registered owner whose Tflush is not
  yet on the wire means the server answered a flush it never got: the tag's
  `sent` check refuses that Rflush first, and the arm keeps the test as
  fail-closed defence.
- **A death in the flush wait** drops the registration and returns `-P9_E_IO`
  (`9p: op abandoned (tag N, death, in its flush wait)`); both frames drain
  ownerless, as after the #845 abandon. The arm also clears `owner_waits`, so
  the dead owner's fid goes to the closer before the Rflush lands. The #845 arm
  cannot do that: its second `send_flush` is refused on an `awaiting_flush`
  tag and `mark_abandoned` skips one, so falling through would leave the fid
  held until the Rflush and refuse the closer's clunk (#294). The two arms
  must stay separate.
- **A Tflush that cannot be built** (a flush tag is free and the session refuses the op) leaves
  the op to wait for its reply, killable only; the note delivers after the call. A push that
  breaks the stream has marked the session dead, which `client_wait` answers.
While the owner waits, the session counts its flushed op LIVE for the fid
exclusion (`owner_waits`, set when the Tflush is staged): a reply that beats
the Rflush is applied in full, so the op may yet act on its fid, and a clunk
of that fid is refused. The honour clears the bit (the op has acted), and so
does a death in the flush wait (the fid is the closer's, before the Rflush);
the #845 abandon never sets it (flush(5) round 3 F4).
`c->flush_honoured` / `c->flush_cancelled` count the two outcomes. A Tclunk is
never flushed, here as on death. The orphan-flush arm fails the session closed
on a registered victim that is async or not yet `flushing`: every other flusher
drops its registration before its Tflush, so only a server answering a flush
it never received can produce one. The tag's `sent` check now refuses every
such Rflush first (flush(5) builds and pushes its Tflush and sets `flushing` in one lock hold); the arm's test stays as defence. Tests, each seen RED on the pre-fix client:
`9p_client.note_flush_honours_late_read`, `.note_flush_rflush_first_cancels`
(the read's fid is not clunked while its owner waits, and clunks once the
Rflush has cancelled the read),
`.note_flush_death_abandons` (whose fid the closer can clunk before the
Rflush) and `.note_flush_reader_honours_walk` (the flush
wait holds the reader role and honours its own Rwalk: the caller gets the fid,
not the closer), `.note_flush_full_pool_own_reply` (a full pool: the pump for a
tag demuxes the op's own reply, and the op stops there) and
`.note_flush_pump_wakes_parked_flush` (below), `.note_flush_reader_rflush_first`
(the flush wait holds the reader role and reads its own Rflush: `-EINTR`, and
it stops reading there) and `.note_flush_reply_beats_unsent_flush` (the
Tflush meets a full send ring; the op's own reply, demuxed while it waits for room,
completes the call and no Tflush is built),
`.note_flush_handoff_skips_staging` and `.handoff_skips_send_parked` (a
departing reader does not designate the op parked on the send list with the
lower tag), `.note_flush_staging_takes_pumped_tag` and
`.async_clunk_drain_takes_pumped_tag` (a drainer whose pump completed a sync
op sends on the tag that freed, not after a second frame; on the mq loopback a
second read is an EOF that kills the session), and
`9p_session.flush_owner_waits_keeps_fid_live`. Each mechanism has a sabotage
that turns its test RED. They run a Linux-phenotype
`test_dying` thread whose SIGCHLD is caught and post a real child_exit through
the exit path.

**Every freed tag that somebody can have seen taken, and every pump's departure, signals send
progress (2026-09-30, the flush(5) round-1 F1).** A sender parked in
`client_pump_or_park_locked` -- on back-pressure, or draining a full tag pool --
sleeps on the multi-waiter send list and wakes only on
`client_send_progress_signal` or death. Before, only `client_wait`'s reader (per
demux, and on departure) and the self-pump signalled, so a tag freed anywhere else woke
no waiter, and one parked on a full pool could sleep on with a free tag in the table.
Worse, the kthreads' pumps of then departed without signalling,
so every sender that parked while a pump held the role slept until an
unrelated op arrived. Those sites signal: a hold given back, a fid unqueued, every departure. A tag taken and given
back in ONE hold of `c->lock` does not (a Tflush that does not fit, rolled back by the death
abandon or `p9_client_abandon_async`; an async submit's retract): no waiter can have seen it
taken, and until 2026-12-25 such a submit in a loop woke every waiting sender of the session
(audit round 25 F4). Each runs under `c->lock`; `CLIENT_UNLOCK_RET` evaluates its
value AFTER the unlock, so a `*_locked` call written as its argument would run unlocked
(flush(5) round 2 F1, a P1). The regressions are
`.note_flush_pump_wakes_parked_flush`, a flush that waits on a full pool,
and `.note_flush_reply_beats_unsent_flush`, one that waits on a full send ring (its other end is
`.flush_goes_once_there_is_room`: the server reads and answers nothing, and the Tflush goes):
each is woken only by the departure of the pump that demuxed its op's own reply.

**The recv unwinds at any byte** (ARCH 8.8.1.1, since 2026-10-06).
`reader_recv_frame` (thin wrapper over `do_reader_recv_frame`) holds
`stop_no_park` and `stop_unwinds` for the whole recv tenure, so a death, a
debug/job stop or a caught note unwinds a blocking reader wherever it is in a
frame, waiting for the server or not. The frame's bytes are the client's
(`rx_got`): the departing reader leaves what it read, and the next reader --
a handed-off waiter, a self-pumping sender, or the waiters' pump -- resumes the
frame. Each event then takes the path a boundary unwind always took: a death
the #845 abandon (Tflush, the tag reserved until the Rflush; the op's reply,
possibly the partial frame itself, drains ownerless), a stop the role-free park
and re-election, a caught note flush(5). Until 2026-10-06 the reader blocked
through mid-frame (`thread_reader_blocks_death`), because the bytes were then
the reader's and an unwind lost them ([[haz-shared-stream-desync]]); a server
that stopped inside a frame held the reader until it died
([[seam-90-hung-server]], closed by
[[dec-2026-10-06-seam90-unwind-any-byte]]). A stop-unwind is classified via
the stable per-Thread `stop_unwound` latch (set by the detour, reset at recv
entry, read by the same thread) — never by re-reading `debug_stop_req`, which
an async resume can clear. A stop never marks the session dead; death always
wins over a stop at every branch.

**Fail-close.** `client_mark_dead_locked` is the SOLE `c->dead` setter
(transport EOF/error, or a demux-level protocol violation — malformed
header, out-of-range tag, oversize); it fails every in-flight rpc and
wakes both the per-rpc rendezes and the parked-sender list. A dead session
rejects all subsequent ops; there is no reconnect (destroy + re-init above).
The sync (WAKE_RENDEZ) front-end and the boot path fail every op `-EIO`;
the *async* (POST_CQE / Loom) path carries one more distinction (below).
The Larder is not emptied by a death: what it holds still answers a caller that asks the
server nothing. Nor does a server's going latch `dead`: a send or a recv does, so a session
with nothing in flight does not know. `p9_client_is_gone` is for the caller that must
([[sub-kernel-ninep-dev9p]]'s `dev9p_lends`): dead, or the transport says that a send would
fail now ([[sub-kernel-ninep-transport]]'s `gone`). It sends nothing and latches nothing.

**A death hangs up (ARCH 21.10, 2026-10-05).** On the false-to-true edge of
`c->dead`, and only there, `client_mark_dead_locked` calls
`p9_transport_hangup` under `c->lock`, so the server learns of the death now
rather than at the mount's last close: a pipe-mounted server (haul, a posted
srv) reads EOF once it has drained what was sent, and a srvconn server's
worker leaves its serve loop ([[sub-kernel-ninep-transport]]). Before, a
session the kernel had killed -- a reply with a tag it never issued, an
oversize frame -- left the server serving a dead mount that told no one. Every
later call finds the session already dead, so the hangup runs once. The NOTAG
version exchange in `client_run` is not a death: a refused Rversion fails the
attach through `map_error` before there is a session to kill, and hangs up
nothing. Witness: `9p_client.death_hangs_up_once` (two deaths, one hangup;
then the dead session's close reaches the transport and is not counted as a
hangup).

**The device-gone death reason ([[inv-i29]] device-gone extension, Menagerie
step 4).** `client_mark_dead_locked(c, bool devgone)` takes a reason. A server's
going reaches a client two ways, and which it meets first is a race: the
reader's **clean EOF** (`recv` returned 0; the three reader sites,
`client_wait`'s elected-reader loop, the self-pump and
`p9_client_reader_pump_ready`, pass `rr == 0`), and a send the closed end
refuses (`P9_TRANSPORT_HUNGUP`, [[sub-kernel-ninep-transport]]; every send
site passes it: `client_push_locked`, the async submit and the two Tflush sends of an
abandon). Both map the session's async ops to
the device-gone `-T_E_NODEV` (ENODEV), while a `recv` error, a malformed frame
or any other send failure keeps the transport `-T_E_IO`. `c->devgone` keeps the
FIRST death's reason for the session's life
(`client_death_status_locked`), and an op submitted after the death completes
with it too (vote M107): a ring that had nothing in flight learns the reason
from its next op. A private client's reason is its cursor's alone (`hungup`, operator, 2026-12-25; not
booted yet): there a refused send ends nothing, and the reader finds the end after the replies that came
before it. `p9_client_progress_step` answers with the reason, on every later visit too. `pc_hangup` in
`private_client_fixture.h` cuts a reply at each byte with another request unsent, and has the send and the
reader meet the end first in turn. Until 2026-12-21 the send sites passed no reason and a late
submit always answered `-EIO`, so a compositor's death could read as a broken
stream, by who took `c->lock` first. Witnesses
`9p_srvconn_transport.sender_meets_the_gone_server_async`, `..._sync` (nothing
pumps the reader: the send is the first to meet the death) and
`..._late_submit_answers_the_reason`, whose control is a broken stream. Before
step 4 both
collapsed to `-1`. So a driver group-terminated by a `DeviceRemoved` tears down
its served endpoint → the consumer's rings EOF → its reader sees `recv 0` → its
in-flight Loom ops complete `-ENODEV`, the whole chain automatic with **no
warden code on the consumer's client**. `p9_client_mark_devgone(c)` is the
explicit secondary entry (a device-teardown hook that holds the client),
idempotent — the first death's reason stands; no production code calls it
yet, so it is compiled only with the tests, and production marks devgone only
through the automatic chain. The reason rides only the async
path because it is a Loom-completion (I-29) property the sync ABI does not
expose; the audited #841 synchronous surface is untouched. Exactly-once holds
by the demux dropping the registration **before** completing, so a reply and a
death never both terminate one op — a late reply on a death-completed op
dispatches ownerless (the `demux_orphan_late` taxonomy below) and is
discarded, never a second terminal CQE. Spec: `loom_devgone.tla`
(`NoDoubleTerminal` / `DeathResultFaithful` / `DeathReasonFaithful`, which
binds the reason to the peer's going and not to who saw it /
`SessionDeathCompletes`).

**Buffers.** Tmsgs build in the two-tier `out_buf` (inline 32 KiB, or an
msize-sized kmalloc for a `DMSRVBULK` 128-KiB session; OOM degrades to
inline — shorter writes, still correct). Replies are read into the
transport's one `recv_buf`, and an op that waits holds no memory for its answer
(2026-12-24). The submitter says where the variable part goes: `struct
p9_reply_into`, one place and its bound: a read's or readdir's bytes, a link's target,
or a walk-getattr's records. (`struct p9_rpc` is part of each Loom op too, and a ring pays
for its ops in pages, so what a sync op alone needs is kept small: `LOOM_OPS_PER_PAGE`.)
The reader puts it there as it applies the reply, under
the lock hold that read the frame, drops what lies past the bound (the op then
refuses the count) and clears the result's aliases into `recv_buf`, which takes the
next frame. The submitter's registration is gone before it returns, on every path,
so no reader writes to a frame that has returned. Until then each op held a zeroed
`kmalloc(recv_cap)` from before its send, 128 KiB on a bulk session, counted
nowhere, and the client kept the last one (`done_reply_buf`). Tests:
`9p_client.waiting_call_holds_no_memory`, `reply_stays_in_what_was_asked`,
`reader_delivers_anothers_bytes`, and `late_reply_finds_no_memory` (a killed reader's).

**A reply to an op whose frame is off the wire** (R19 and R20, 2026-12-08). The tag's session
entry records `sent` at the push (`client_frame_pushed_locked`, in the push's own `c->lock`
hold; the private engine's cursor and handshake at a frame's last byte), and the demux
latches the session dead on a reply to an active tag without it, owned or
not. Applied, such a reply would free a tag whose frame is still to go out: a
later op could take the tag and put a second request on the wire under it (I-10). Since ARCH
21.13 only the private engine has such tags: a blocking sender builds and pushes in one hold,
so a reply that guesses the tag of an op that still waits names a tag nobody holds. It
answers nobody: it is counted in the residue below, the session lives, and the op is sent
and answered as if it had not come. The private engine marks only a frame's last byte, which
makes the check exact. R21's witnesses are in the private-client fixture
(`kernel/test/private_client_fixture.h`, run by the kernel suite inside
`9p_client.async_op_posts_cqe` and natively by the host driver): `pc_ready`
asserts the Tattach's entry is sent once its frame is on the wire, and
`pc_cursor_marks_walk` drives a clone walk a byte at a time -- its slot unsent
until the last byte, then the entry sent and the slot owed. The fixture's
malformed-reply legs reach each refusal on its own (R22): a reply on an
in-table idle tag dies at the progress arm's no-owner test, one past the table
at the missing entry. The two stray legs check where their tags land, and
every leg has its own verdict, so a red names the refusal (R23); the host driver's `stray-owner` and
`drop-past-table` mutants turn each of the two red.
Witnesses of a guess at a waiting op's tag:
`9p_srvconn_transport.backpressured_guessed_reply_answers_nobody`,
`9p_srvconn_transport.handshake_early_rattach_is_no_attach`,
`9p_client.guessed_reply_to_a_waiting_clunk_answers_nobody`,
`9p_client.note_guessed_reply_to_a_waiting_flush_answers_nobody`.

**The demux counter suite + the ownerless taxonomy** (#210).
`demux_frame_locked` is the sole mutation site for six per-client
counters, all under `c->lock`: `frames_rx` (every steady-state frame that
reached the demux), `demux_owned` / `demux_wakes` (frames with a live
registered submitter, and sync wakeups actually issued), and a
**three-way split of the ownerless case**.

The split is the whole point, and it encodes the #214-F1 conflation
lesson: "ownerless" is not one pathology, it is one pathology wearing
three by-design flows as camouflage.

| Counter | Why a frame legitimately arrives unowned |
|---|---|
| `demux_orphan_clunk` | `p9_client_clunk_async` never registers an owner, so **every** async Rclunk is ownerless — constant background; so is a Tclunk whose owner died or abandoned it. Classified from the session's tag table (the entry `p9_session_entry(tag)`: `active && kind == P9_TCLUNK`), so an Rlerror answering a clunk counts here, and an Rclunk on any other tag falls to the residue |
| `demux_orphan_flush` | the #845 abandon path sends its Tflush ownerless, so every abandon's Rflush lands here — death-driven. Classified from the session's tag table (the entry `p9_session_entry(tag)`: `active && kind == P9_TFLUSH`): an Rflush on any other tag falls to the residue |
| `demux_orphan_late` | an abandoned op's late ORIGINAL reply, classified from the session's tag table (the entry `p9_session_entry(tag)`: `active && (awaiting_flush \|\| abandoned)`) under the same `c->lock`; a walk's bind goes to the orphan sink, an Rweft's share to the share sink |
| `demux_orphan` | **the residue** — a frame no living mechanism accounts for |

The three named flows dispatch against a tag in flight
(`ownerless_dispatch_locked`), and a dispatch that fails -- a reply no parser
accepts, or of the wrong type -- left that tag and its slot held, so the
session fails closed (`client_mark_dead_locked`), as it does for an owned
reply. A reply on an `awaiting_flush` tag never fails: dispatch absorbs it
whatever its shape (`honour_late_walk` binds only a well-formed walk), and the
Rflush frees the tag. In the late arm only an `abandoned` (flush-less, #53)
op's reply can fail. The residue's dispatch is best effort and never fatal.

Only the last is a defect signal, and it reads **zero on every healthy
boot including death flows**, which is what makes it usable: a
single-digit non-zero is a misroute, tag corruption, or genuine loss
surfacing. The first four per client that the console's ring had room for are logged
(`demux_orphan_told`), each as one push that never waits. Collapsing any of the
three named flows back into the residue would restore the original
condition, where a constant stream of legitimate async Rclunks buried
the one frame that mattered.

The snapshot (`p9_client_ctl_snapshot`, surfaced at `/ctl/9p-sessions`)
also carries up to `P9_CTL_INFLIGHT_MAX` (8) in-flight tags — per tag the
done/async flags plus the sent T-type and primary target fid, read from
the session's tag table (`p9_session_next_active`) under the same lock. The design choice worth naming: a
parked op is identified by **what it waits on**, not by which thread
holds it, because the thread is the thing you cannot see from `/ctl`.
Only `p9_attached` sessions are listed (the sole production funnel); raw
test clients carry the counters unlisted.
Since 2026-10-06 a listed session's counters and tags read as numbers only to
the principals at its two ends, the system principal and a hostowner
([[sub-kernel-devctl]], [[dec-2026-10-06-9p-sessions-ends]]).

`p9_client_server_starved` says whether the session's server asked for a reader
and has answers left unread (the transport's `server_starved`, no lock). The elected
reader exists only while a caller waits; a server held up while nobody does gets
the poll pump thread ([[sub-kernel-ninep-dev9p-poll]], docs/SRV-DRAIN-DESIGN.md).

## Data structures

- `struct p9_client` (~50 KiB): embedded session (the fid table and the tag
  table's inline chunk; each tag's entry holds the registered rpc), transport
  vtable, the inline 32 KiB `out_buf`, `c->lock`, `reader_active`,
  `send_progress` + `send_waiters` + `send_waiters_list` (every waiting sender, the one that
  has the reader's role too), `role_waiters` +
  `role_waiters_list` (hooks waiting for the reader role itself, not a
  reply: the fan-in waiters' role hooks), `dead`. Magic `P9_CLIENT_MAGIC` (`_Static_assert`-pinned).
- `struct p9_wb_losses wb_loss` (votes M27, M30a, M31): dev9p's lost
  write-behind runs, at most `P9_WB_LOSS_MAX` (16) records of a file's qid path
  and generation (`has_gen`: the server reported one), sequence, errno and
  whether an open has been told, under a leaf spinlock; zeroed and
  initialised in `p9_client_init_storage` beside `dirfid`, as storage is not
  zeroed. The client holds only the table; dev9p keeps the policy
  ([[sub-kernel-ninep-dev9p]]'s **Lost runs**).
- The dev9p poll kthread's intrusive collect entry in each client:
  `poll_next`, `poll_pin` (the session ref the kthread holds across its pump,
  hook and park), `poll_hook`, `poll_listed`. One kthread needs one hook per
  client, so the entry lives here and the kthread collects with no cap and no
  allocation; its fields are the kthread's alone (no lock).
- `struct p9_reader_hook`: a `poll_waiter` plus `place` (NONE / ROLE /
  READY), which list the hook went on, so the unhook takes the right lock:
  `c->lock` for the role list, the backend's own for readiness.
- The per-session policy bits, all stamped on the still-private client
  before the root Spoor publishes and never flipped: `loose` (the B1 I-38
  opt-in) and the identity cape `cape` / `cape_uid` / `cape_gid`
  (IDENTITY-DESIGN 3.2: on a caped session every stat reports `cape_uid` as
  owner and `cape_gid` as group, keeping the server's mode).
  `p9_client_set_cape(c, uid, gid)` is the one stamp; `p9_client_init`
  resets all three (a reused client struct must not inherit a cape -- the
  kernel tests reuse one). The client only HOLDS them: the attach layer
  decides ([[sub-kernel-ninep-attach]]) and dev9p and Loom consult them
  ([[sub-kernel-ninep-dev9p]], [[sub-kernel-loom]]). The remote declaration
  `remote` (LR-1, HAUL-DESIGN 4.8) is a fourth, under the same rule:
  `p9_client_set_remote(c)` is its one stamp, made by either attach path
  before the root publishes, and `p9_client_init` resets it. It only
  NARROWS: `dev9p_spoor_remote` reads it for `territory_format_ns` and, as
  dev9p's `remote` slot, for the resolver, which contains a link the session
  serves beneath its mount (DISTRO 4.6, [[sub-kernel-stalk]]); nothing that
  checks permission, caches or vouches for exec consults it. The create ends
  `client_end` / `server_end` (M7) follow the same rule with their own stamp,
  `p9_client_set_ends`, and the same reset (the 2026-10-19 section). So does
  `server_stripes`, the serving Proc (`p9_client_set_server`; 0 when the kernel
  does not know it), which SYS_WEFT_MAP's claim reads ([[sub-kernel-weft]]).
- `struct p9_rpc` (stack-allocated per op): tag, `done`/`dead`/`be_reader`
  flags, `sending` (registered, not yet waiting in `client_wait`: the
  handoff skips it), its OWN single-waiter rendez, `on_complete` (the
  async seam), `stop_parked` (its thread is parked for a stop inside the
  client: the handoff skips it), `out`, `into` and `apply_rc` (the result the reader
  applies a sync reply into, where its variable part goes, and its status), and the flush(5) state of a
  sync op a caught note interrupted: `noted` (later waits killable only),
  `flushing` (its Tflush is on the wire), `flushed` (the Rflush came first). Async containers are
  zero-allocated, so all of these read false there.
- Tag-table entry states (`struct p9_outstanding`, found by `p9_session_entry`): active · `awaiting_flush`
  (reserved until Rflush) · `abandoned` (owner gone, no flush in flight —
  freed by the late reply; excluded from `any_outstanding_on_fid`).
- Per-Thread latches (in `struct Thread`): `stop_no_park`, `stop_unwinds`,
  `stop_unwound` — owner-written only, same-call-stack read.

## Concurrency

**`c->lock` is a DEFERRING lock** (the poll chunk, 2026-10-28, [[chg-2026-10-28-poll-hook-walks]]): every
acquire and release goes through `client_lock` / `client_unlock`, which count it
in the thread's `defer_depth` ([[spec-poll-defer]]). A hook walk reached while
it is held -- the client's own send and role lists (`client_mark_dead_locked`,
the reader handoff, the send-progress signal), its transport endpoint's list
(a srvconn's, a pipe ring's, the test loopback/mq's), and a Loom's CQ list from
an async completion -- is owed, and the release that leaves the thread in no
deferring lock runs it, holding nothing. `client_unlock` drops the spinlock
BEFORE the drain. The client is the WAIT owner of its two records:
`p9_client_destroy` calls `poll_deferred_await` on both after its own
`client_unlock`. Test `9p_client.transport_walk_runs_after_the_client_lock`
reads `c->lock` between two batches of the transport's walk. The private-progress
paths (`p9_client_progress_bind` / `_abort` / `_step` and `submit_async`'s
progress branches) take it the same way since the corona join
([[chg-2026-10-29-aux-corona-join]]), and `tools/check-lock-helpers.py` holds every
`spin_*` call in `9p_client.c` to the two helpers and fails a client's `->lock`
named anywhere else, through any declared name, header member or cast.

A retired closer kthread commits `THREAD_EXITING` through
`thread_kthread_retire` (under kproc's thread lock, [[lock-proc-threads]]) with
IRQs masked to its final switch, before the idle closer reaps it.

`p9_closer_jobs_left` is the number of close jobs queued and not finished, counted under the closer's own
lock. The end of the machine waits for them ([[sub-kernel-power]]): each is the last write of a program
that is gone.

The discipline lives in [[lock-9p-client-c-lock]]; load-bearing here:

- `c->lock` is NEVER held across the blocking recv or any sleep.
- Every park is register-then-observe: the per-rpc rendez re-checks
  `done`/`dead`; the send park registers its hook + snapshots
  `send_progress` under the lock and re-checks under its own rendez lock
  (the poll.tla shape). No lost wake — [[inv-i9]].
- `out_buf` holds a frame only within one hold of the lock: its sender has waited for a tag
  and for room before it builds (ARCH 21.13). The exceptions are the NOTAG handshake on a
  still-private client and the private engine's cursor.
- The bytes of a frame being read are the CLIENT's (`rx_got`, written only by
  the role holder), not the reader's -- Plan 9's devmnt keeps them in the
  mount's queue, Linux's `trans_fd` in the connection. Every reader resumes
  there (`do_reader_recv_frame`), and every exit without a whole frame leaves
  what it read there, so any reader may depart at any byte.
- The reader role is released across a death, a debug/job stop or a caught
  note at any byte; the one blocking `reader_active` site (the election)
  handles a stop-unwound recv without latching the session, and the other two, a waiting
  sender's turn and `p9_client_reader_pump_ready`, never sleep in a recv; `client_await_frame_locked`, the slot
  wait and the flush(5) wait park a stopped thread at the top of their loop, holding nothing,
  so a stop can't spin or hang.
- No client waiter parks in place for a stop (DEBUG-FS 5c.6, the
  2026-09-30 waiters-and-stops amendment). Every client sleep sets
  `stop_unwinds` -- the reader recv for its whole tenure, the non-reader rpc
  sleep, the send/tag progress park -- so a stop returns `SLEEP_INTR` and the
  caller's loop parks the thread in `client_debug_stop_park`, bracketed by
  `rpc->stop_parked` under `c->lock`; on resume it re-runs the election. Two
  exceptions, both in a handshake, whose client nobody shares yet: a Tversion
  (`client_run_ex`'s NOTAG branch) parks where it sleeps; and a caller that
  others wait for (`Thread.stop_gives_up`, vote 226) does not park at all: its
  Tversion unwinds, and `client_debug_stop_park` marks its session dead instead
  (`client_stop_gives_up`), so the handshake fails and says why. A
  waiter parked in place re-slept on resume without re-electing, after a
  departing reader had skipped it as stopped.
- A handoff that leaves the role free and undesignated wakes
  `role_waiters_list`, as does the session's death
  (`9p_client.death_tells_the_role_waiters`). Its hooks are registered
  under `c->lock` against a `reader_active` sample taken there, and every
  release of the role runs the handoff under `c->lock`: register-then-observe.
  A hook on a FREE role goes on the transport's readiness list instead, filed
  by `recv_ready` with its sample (still under `c->lock`, the backend lock
  nested inside): an arrival after the sample walks that list. ONE list per
  hook: a held role hooked on readiness would miss its holder leaving over a
  frame that had already arrived (`loom_role.tla` BUGGY_READY_HOOK_WHEN_HELD).
- kproc threads (SQPOLL, dev9p_poll pump) are stop-immune not via
  `t->proc == NULL` but because `proc_debug_stop_deliver` rejects kproc —
  `debug_stop_req` is always 0 there.
- The completion seam (`on_complete`) runs under `c->lock`: no sleep, no
  poll-state lock, no `p9_client_*` re-entry, atomics only.
- The death hangup runs under `c->lock` too. Its op is spinlocks and wakes
  whose locks nest after `c->lock`, and neither pipe.c nor srvconn.c calls
  the client, so nothing ranks above it ([[lock-9p-client-c-lock]]).
  `p9_client_close` closes the transport under the same lock, so a hangup
  and the close never overlap, and the hangup skips a CLOSED transport.

## Invariants enforced

![[inv-i9#Statement]]

![[inv-i10#Statement]]

![[inv-i11#Statement]]

Enforcement sites: the register-then-observe parks + `client_mark_dead_locked`'s
total wake (I-9); `alloc_tag`/`clear_outstanding` + the
`awaiting_flush`/`abandoned`/`retract_unsent` retirement discipline (I-10), and build and push
in one hold of `c->lock`, so a tag in the table is a request on the wire;
`p9_session_send_clunk`'s send-time unbind + a number handed out only while its slot is
FREE (I-11).

## Error paths

- `-EINVAL` NULL/magic mismatch · `-EBUSY` before handshake · `-EIO`
  send/recv failure, malformed frame, fid conflict (never a full tag pool:
  a sync op waits for a tag, ARCH 21.11) ·
  `-<ecode>` the server's Rlerror, **its wire ecode bounded to `[1,4095]`
  HERE in `map_error` before negation** (`ecode == 0 || ecode > 4095 ->
  -EIO`) — which closes the signed-overflow UB of `-(int)0x80000000` (a
  kernel halt reachable by ANY hostile `Rlerror` on ANY op, not just attach;
  it traps under `-fsanitize=undefined`) and folds the malformed
  `Rlerror(ecode=0)`-as-success corner into `-EIO`. I-14's hostile-ecode
  bound is realised here, not deferred to dev9p (the A-3c audit F1 fix; the
  sibling wire codec [[sub-kernel-ninep-wire]] asserts the same bound).
  **A server's EBADF (ecode 9) reads `-EIO`** (operator vote 2026-10-21 #16,
  `docs/ERRORS.md`'s binding rule "only the kernel's handle gate answers
  EBADF"). The server means its own fid, while the caller's descriptor is
  live, so passed through it would read as the handle gate's verdict. Every
  server errno reaches an errno at `map_error` and nowhere else, at all three
  sites (the sync op, the handshake, the async completion), so one test
  covers every path, among them read, write, fsync and close on an open
  file, the resolver's calls (open, stat, lstat, readlink, create), the name
  ops that forward the server's verdict (unlink, rename), a Loom 9P op's CQE
  and the attach beside a srv fd. The closer's bounded retry of a close
  job's -EIO now covers a server's EBADF too ([[sub-kernel-ninep-attach]]). `9p_client.rlerror_ebadf_reads_eio` reads ecode 9 as
  `-EIO` and its neighbours 8 and 10 as themselves;
  `p9_attached.handshake_rlerror_ebadf_reads_eio` and
  `dev9p.wb_server_ebadf_reads_eio` (a flush Twrite answered EBADF: the
  fsync and the close read EIO) cover the attach and an open file.
- Congestion is NOT an error path: no tag or no room → pump or park, then ask again; a
  stopped reader → role release, no latch; a dying owner → Tflush or the
  abandoned-bit reclaim; a caught note → Tflush and a killable wait for the
  first answer (flush(5)). Only a genuine break (or demux violation) latches
  `c->dead`, which fails everything `-EIO` including parked senders.
- `p9_client_walk` and `p9_client_walkgetattr` copy `r.nwqid` elements into the
  caller's arrays, which the walk's `nwname` sizes; the session has refused a reply
  naming more, and the session goes dead with it.
- A partial walk (`nwqid < nwname`) succeeds at this layer with the elements it
  got, and the caller reads the short count (`co_bind` and the resolver's pounce
  decide what it means).
- `p9_client_lock` and `p9_client_getlock` carry `client_id` from their caller (operator vote 38). Like every other synchronous operation they refuse a progress client with `-P9_E_INVAL`.
- A live owner whose reply beat its Rflush left no abandoned op: its mark clears at that
  reply, so the Rflush forgets nothing (audit round 4, leg
  `9p_client.note_flush_live_mutator_keeps_larder`). A death in the flush wait forgets at
  once (leg `9p_client.note_flush_death_forgets_larder`).
- **An abandoned mutator** (B-3h audit round 3, 2026-11-02): an op marked `mutates`
  in the session whose caller a death pulled out can still land, and its caller's
  own invalidate never runs. `client_abandon_forgets_locked` runs
  `larder_forget_all` in both died arms of the send and receive, and the demux runs
  it for a late reply to such an op and for a lone Rflush that answers for one
  ([[sub-kernel-larder]]). Leg: `9p_client.dying_mutator_forgets_larder`.

## Performance

Per op: 1 send + ≥1 recv + one copy of the reply's variable part (reader →
owner's memory); no allocation, whatever the ring looks like. The wait costs a send that finds
room one sample of the ring (`send_ready`) before its push. Payload clamps bound every frame to the negotiated
msize (32 KiB default; 128 KiB bulk FS sessions — the write clamp is
load-bearing, the read clamp is belt). The struct is ~50 KiB, mostly the
inline out_buf + session tables.

## Prosecution

What an auditor attacks here (the single home of the trigger-row content for
this surface):

- **Tag/fid lifecycle** (I-10/I-11): any new retirement path must be one of
  reply / Rflush / never-sent / abandoned-late-reply — a misclassified
  partial-push reclaim breaks the stream AND I-10; `retract_unsent` must stay
  fail-soft and is for a frame refused in the hold that built it, with zero bytes pushed
  (the async submit; verify the
  per-transport all-or-nothing contract for any new backend).
- **The shared-session latch set**: `client_mark_dead_locked` must remain
  the sole `c->dead` setter and must remain reachable ONLY from genuine
  breaks — every congestion-class event (EAGAIN, stop, dying self) must
  dispose without latching. Prosecute every NEW send/recv error arm against
  this rule; three chunks independently got it wrong before the rule was
  named.
- **Room before the frame** (ARCH 21.13): a new sync op waits with
  `client_await_send_locked` (or the walk's form) and builds and pushes in the hold it
  returns in, with no lock drop between; `vary` counts every name and byte of data its frame
  carries, and `client_frame_cap` bounds the build as well as the ask. An ask no empty ring
  can take waits for ever. A waiter must hold nothing: no tag, slot, memory or lock of a
  caller's that the server's answer to another op needs. A transport's `send_ready` that says
  yes where its send then refuses kills the session, and one that says no for ever hangs its
  senders.
- **The partial frame survives every exit**: no exit of the frame reader may
  reset or lose `rx_got` without a whole frame (`reader_frame_buggy.cfg`, and
  `9p_srvconn_transport.reader_unwinds_mid_frame_*` RED), and no transport recv
  may copy bytes and then return an error. Any new interrupt/unwind path out of
  the reader recv routes through the latches (`stop_unwinds`/`stop_no_park`) —
  never a fresh flag; classification must use the stable `stop_unwound` latch,
  never a re-read of `debug_stop_req` (an async resume races it);
  DeathWinsOverStop at every branch.
- **Role-release completeness**: all three `reader_active` sites (the
  election, the self-pump, `p9_client_reader_pump_ready`) must handle
  stop/death without stranding the role or the session; the handoff must
  skip an rpc parked for a stop (`stop_parked`, set only inside
  `client_debug_stop_park`; a dying thread never parks, and
  `client_stop_pending` and the park it enters must agree, or the loops that
  park on it spin) AND rpcs still `sending`, AND re-hand-off on a DIED return
  gated on `be_reader`; a handoff that designates nobody wakes the role-waiter
  list. A new place a registered rpc's thread can sleep outside `client_wait`
  must set `sending`.
- **Park machinery**: every park on shared-reachable state uses the
  multi-waiter list ([[haz-single-waiter-rendez]]); register-then-observe
  under the documented lock order; no stale hook survives a return.
- **A reply's variable part**: a new op whose result aliases the frame needs its
  arm in `client_fill_into_locked`; nothing may read the alias after the reader
  lets `c->lock` go. The destination is kernel memory of the submitter's, good
  until its registration is dropped, and the bound is what the op asked for.
- **The progress signal** (2026-09-30): a new path that frees a tag in a later hold of
  `c->lock` than the one that took it, or a new
  reader that departs, must call `client_send_progress_signal`, or a sender
  parked for a tag or ring space sleeps on beside a free one. A new path
  that reads a sync reply must apply it then (`client_apply_reply_locked`),
  not store it for its owner: a stored reply's tag is freed by no frame, so a
  waiter that reads for it sleeps on until unrelated
  traffic comes, and a stopped owner would hold it (OPEN-BUGS 2026-09-30 11:01Z, the
  #349 root; ARCH 21.11 part 4). One word a frame is enough, and it is the
  reader's: behind the demux, in the same hold of `c->lock`, for whatever the frame
  gave back. A private session owes none, since an op that would have to wait for a
  tag, a fid slot or room is refused there. Tests:
  `9p_client.a_reader_that_leaves_tells_who_waits`,
  `9p_client.a_pump_that_leaves_tells_who_waits`, and for the role itself
  `9p_client.a_named_reader_that_leaves_names_another`: an op that was named reader
  while it died, was stopped or took a note names the next.
- **The flush(5) arm** (2026-09-30): a reply on a flushing owner's tag must be
  applied BEFORE any later frame (the Rflush frees the tag); the owner may
  never touch its tag's registration after DONE or `flushed` (the tag may already
  belong to another op), and builds no Tflush after it; every wait after `noted` must be killable
  only (a pending caught note would spin a note-interruptible one); death
  must still win in the flush wait; the Rflush-first hand-off must land in
  the dispatch's own critical section; the wait for a Tflush's room or tag must look at its
  op's own reply after every lock drop, for a flush built after it would name a tag that may
  be another op's (`dispatch_rmsg` absorbs a reply on an `awaiting_flush`
  tag: the call would succeed with an empty result, a read's false EOF); a living owner's
  flushed op must count live for the fid exclusion until it has acted, and the
  death-in-flush-wait arm must clear that before the Rflush.

- **Stops vs the reader role and the tag pool** (DEBUG-FS 5c.6, the
  2026-09-30 waiters-and-stops amendment): a new sleep inside the client must
  set `stop_unwinds` and return to a loop that parks via
  `client_debug_stop_park`, or a stopped waiter parks in place and re-sleeps on
  resume without re-electing. `rpc->stop_parked` is written only by the parked
  thread under `c->lock`; the handoff reads it and never the Proc's stop
  flags, and the park clears it when it returns. Every
  `reader_active = false` site must run the handoff, whose
  no-designee exit is the Loom ENTER's only wake when a foreign sync reader
  leaves its async reply unread. Witnesses:
  `9p_client.stopped_waiter_elects_on_resume`, `.resumed_waiter_is_designated`,
  `.stopped_owner_reply_frees_tag`, `.note_flush_stopped_staging_reply_frees_tag`,
  `.handoff_skips_restopped_owner`, `.handoff_skips_stop_parked`,
  `.reader_hook_contract`, `.loom_enter_wakes_when_role_frees`; the
  readiness-gated pump `.pump_ready_idle`, `.pump_ready_data_progresses`,
  `.pump_ready_chunked_frame_completes`, `.pump_ready_busy_when_reader_active`,
  `.pump_ready_eof_is_dead`, `.pump_ready_never_waits_inside_a_frame`; the
  fan-in `.loom_enter_reads_every_client`, `.loom_enter_partial_set_rescans`,
  `.loom_sqpoll_parks_on_a_held_role`, `.loom_enter_sees_a_sibling_submit`
  (`.loom_enter_reads_every_client`, `.loom_enter_partial_set_rescans` and
  `.loom_sqpoll_parks_on_a_held_role` also bound the waiter's kstack
  watermark, the fan-in set being a fixed ~3.6 KiB frame). Model:
  `specs/loom_role.tla`, the handoff with both stop rules and the role-waiter
  wake, generalised 2026-10-06 to N clients and the readiness hook
  (`NoMissedWake`, `NoBlindRecv`, `EnterReturns`). Known and tracked: a stop-parked owner holds its
  tag until resumed (the tag-pool design entry in OPEN-BUGS).

## Seams

Open: [[seam-841-mi-harness]] · [[seam-350-async-eagain]] ·
[[seam-845-untrusted-server]] · [[seam-56-netd-cancelled-tag]]. Closed, kept
for the record: [[seam-90-death-half]] · [[seam-90-hung-server]] (2026-10-06:
the reader unwinds at any byte).

## Caveats

1. `struct p9_client` is ~50 KiB — never on a stack frame.
2. `read`/`readdir`/`readlink` are COPY semantics at the public API; the
   internal zero-copy alias ends inside the demux.
3. A partial walk succeeds at this layer; `nwqid` says how far it got.
4. Rlerror ecodes are bounded to `[1,4095]` here (`map_error`) before
   negation — NOT passed through unbounded — yielding the `[-4095,-1]`
   passthrough window; a zero or out-of-range ecode collapses to `-EIO`
   (A-3c F1, closing the `-(int)0x80000000` signed-overflow UB), and so
   does EBADF (vote 2026-10-21 #16: only the kernel's handle gate answers
   it).
5. No retry/reconnect — a dead session stays dead until destroy + re-init.
6. Callers do NOT serialize (the old serial client's external-serialization
   contract is retired); the client serializes internally.
7. The one-reply-per-tag trust envelope ([[seam-845-untrusted-server]]).
8. An abandoned walk's late Rwalk binds a fid its dead Proc cannot clunk.
   Since 2026-09-29 the orphan sink hands it to the closer, which clunks it;
   a test client without a sink keeps it bound until the session ends
   (`orphan_kept`).

## Provenance

(generated — incoming `touched` backlinks, newest first; never hand-written.
Until the renderer emits this section, walk the backlinks of this id in
`record/changes/`: the [[lin-9p-client]] members are the curated spine.)


## Private progress foundation (AS-1)

The existing shared client's blocking/elected-reader behavior is unchanged.
The same underlying transport/session modules now provide exclusive nonblocking
frame cursors and native-root handshake helpers, documented in
[[sub-kernel-ninep-transport]]. They are not a second protocol engine and are not
yet bound to live private Loom scopes. The shared session validator rejects
unsupported Rversion dialects and framing-impossible sizes before VERSIONED;
legacy handshakes inherit that correction. AS-2 supplies owner/slot/retirement
bindings before these helpers become userspace-accessible.

## Exclusive native request progress

p9_client_progress_bind attaches caller-owned progress storage to a fresh,
unpublished client and queues native version/attach without I/O. The scope must
retain both until client destruction and cannot export the client as a Spoor.
The regular async submission builds into out_buf and retains it across partial
TX, refusing another build with EAGAIN until that borrow ends. Progress alternates
TX/RX, one backend call per visit, and reuses the ordinary session and demux.
Unknown or not-yet-sent reply tags abort this private stream. Blocking builders
and reader pumps refuse private clients before accessing that buffer.

Terminal paths clear TX ownership before callbacks; each inflight slot is removed
before its callback can free the RPC. Explicit abort has no peer-dependent wait.
Private abandon suppresses its one RPC callback as before, then terminally aborts
the exclusive stream. Whole-ring consumers must detach delivery before discarding
completions; scope consumers use abort. This helper does not implement Loom's
completion reservations, slots, deadline scheduling or retirement owner.

Host actual-source ASan/UBSan/fourteen mutations and the shared native fixture
qualify partial framing, duplex fairness, every byte cancellation, hostile replies
and callbacks freeing their storage. With the tag pool the fixture extracts the
registration helpers (`client_owner`, `client_register`, `client_unregister`),
`client_apply_reply_locked` and `client_await_send_locked`; the session's tag
table allocates through host `kmalloc`/`kfree` doubles that own and leak-check
it, and the sync tag wait, like `client_run`, fails the run if reached. Fresh CPU1 boot1830/1830 and existing
9p_client197states/five mutants pass. No new broad/graphics/private ABI activation.

## Preallocated private transport storage

`p9_client_init_preallocated` initializes the same client/session/transport using
caller-owned RX and TX regions large enough for the proposed msize. It does not
allocate a bulk transmit buffer; these regions and the client itself belong to
the future charged private scope. They must be mutually disjoint, exclusively
owned and retained through destroy and its abort callbacks. The constructor
checks capacities before publication; it does not establish ring authority or
perform an accounting transaction.

The internal `out_buf_owned` flag records only an allocation made by the legacy
initializer. Destroy frees that allocation once, clears the flag and pointer,
and leaves supplied storage to its owner. The original initializer retains its
heap-allocation/inline-fallback bulk behavior. Shared native/host private-client
fixtures use provided storage through partial progress, malformed replies and
abort; bulk/reinit checks, five additional storage mutants, existing eight
progress mutants and native1830/1830 pass. Existing9p_client model197states/five
counterexamples pass. Broad qualification and charged private-owner integration
remain owed; no new userspace ABI is activated.

## Private operation abort and TX ownership (October10)

The integrated progress-mode abort now clears the sending RPC's TX hold after
handshake/transport cursor abort and before completion callbacks can settle or
free the RPC. This also covers an early-replied RPC removed from inflight[] but
still borrowed by the TX cursor. The legacy blocking sender retains its existing
ownership. The actual-client defect was reproduced and repaired in Astra's
retirement-draft, then carried unchanged into coherent async integration.
Host actual-source sanitizer/mutation controls exercise this transition; native
1855/D7/20cycle integration passes with source hashes. Native general operation
and provided-payload traffic/full Mac gates remain owed. Public private ENTER
stays disabled; single-agent self-review is not an independent audit.
