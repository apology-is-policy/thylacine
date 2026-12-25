---
id: spec-fid-table
type: spec
title: "fid_table.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-session]
pins: []
cfgs:
  - "fid_table.cfg -- clean: INVARIANTS TypeOK + SlotsFit + ReserveHolds; PROPERTIES WalkProgress + Truthful + NeverShrinks -- a walk that wants a slot gets one, fails ENFILE or ENOMEM, or is killed, and each refusal is true when given; three walkers, two of them exempt, Cap = 2, Chunk = 1, Reserve = 1, MaxParked = 1: an exempt walker meets a full table, and the one that is not meets the reserve boundary while exempt walks overlap"
  - "fid_table_reserve.cfg -- clean, the same checks with one exempt walker: two walkers that are not exempt meet the reserve boundary together, and one's reclaim pass counts for the other"
  - "fid_table_buggy_refuse_at_once.cfg -- buggy, temporal: WalkProgress violated (the as-built kernel: a walk that finds the table full fails EIO and reads nothing; the shortest lasso is one EIO answered while a slot was owed)"
  - "fid_table_buggy_wait_no_read.cfg -- buggy, temporal: WalkProgress violated (the walk waits but never reads, so it waits on Rclunks nobody reads)"
  - "fid_table_buggy_pump_staged.cfg -- buggy, temporal: WalkProgress violated (the walk reads whenever a slot is reserved: with the only reservation staged it blocks in the transport, and the take-back of the killed sender sends no frame -- round-1 audit F1)"
  - "fid_table_buggy_wait_on_tcb.cfg -- buggy, temporal: WalkProgress violated (the cap's wait applied at the reserve boundary: two exempt walks that overlap without a pause keep a reply owed, and a walk that is not exempt waits forever -- the remodel's first clean run, vote M95)"
  - "fid_table_buggy_enomem_while_owed.cfg -- buggy, safety: Truthful violated (ENOMEM for want of a chunk while a reply is owed)"
  - "fid_table_buggy_no_reclaim.cfg -- buggy, safety: Truthful violated (ENFILE while the kernel parks or queues a fid it will give back)"
  - "fid_table_buggy_no_reserve.cfg -- buggy, safety: ReserveHolds violated (a walk from a Proc that is not exempt takes the reserve)"
gate: "Re-run specs/check-fid-table.sh for any change to fid-slot admission (P9_SESSION_MAX_FIDS, slot_available, what reserves a slot, when a reservation counts as on the wire), to who reads replies (the elected reader, the slot wait, the stop park of a waiter), or to what a full table answers; and for the table's growth, the reclaim of the kernel's fids, the closer's queue, the reserve boundary and the class each reservation records (ARCH 21.12 parts 3 to 7)."
created: 2026-11-25
updated: 2026-12-25
---
## Abstraction

One session with `Cap` fid slots, counted rather than named. A slot is bound,
or reserved by a request that may leave a fid bound when it ends: a walk
naming a new fid, and a Tclunk until its Rclunk is read. The build reserves
before the push, so in the model a reservation is staged (its sender stopped or
back-pressured between the two; owed no reply; taken back with no frame if the
sender is killed) or on the wire. Since ARCH 21.13 the code has no step between the two but in
a private session's engine: the model allows what the code no longer does, and is kept so,
as its closer's queue and the engine still need the staged state. Three sync issuers walk, hold the fid as long
as they like (no fairness on closing: a process may hold its files forever),
may use it with a sync op, and close it with a Tclunk they do not wait for. A
closer killed between build and push hands its fid to the closer kthread,
which no stop parks. Replies are read only while a reader is active: a sync
walk on the wire, a sync op on a bound fid, or a walk waiting for a slot, which
elects itself and blocks in the transport until a frame arrives -- the voted
rule, refined at the round-1 audit to "only while a reply is owed on the wire". (The code's
waiter also wakes on what another thread gives back, [[spec-send-room]]'s `Give`; so it is at
least as live.)
Written 2026-11-25 for [[dec-2026-11-25-fid-table]] (ARCH 21.12) before the
code, because the defect it fixes was a liveness failure: after one process
filled the table and exited, no walk ever got a slot again.

Deliberately outside: fid identity ([[spec-9p-client]], I-11); the tags a
request also needs ([[spec-tag-pool]]); a server that does not answer (it holds
every op on its session regardless); a sender stopped forever (weak fairness
on push-or-take-back: it holds its slot, and a waiter waits, killably);
queueing among waiters (one strong-fairness condition over a waiter's exits,
Take, Refuse and NoMem; the code has no queue, so under steady contention one
waiter can lose every race); debugger
stops of a waiter (it parks holding nothing and reading nothing); a stopped
sync op (the model counts it a reader; the code's gives the role up and the
slot waiter elects itself, so the code is at least as live -- the 8c-3 stop
rules' claim); the closer's resend of a taken-back fid (no fairness since
round 2: until sent, the slot counts as bound, which ENFILE answers); Loom walks
(private sessions only, where READY holds a walk back while a slot is owed);
the per-Proc share and the account's count, which refuse before the table is
read and wait for nothing.

Since FT-3 ([[dec-2026-12-10-fid-table-share]], remodelled 2026-12-15 before
the code) the table grows `Chunk` slots at a time up to `Cap` at the
reservation and never shrinks; a chunk that cannot be had is ENOMEM only with
nothing owed, parked or queued. A close may park its fid with the kernel (the
dir-fid and image caches: bound, charged to nobody), and a walk with no slot
drops every parked fid in one pass, their Tclunks read like any other. A
taken-back Tclunk is queued to the closer (sent under weak fairness: FID-
LIFECYCLE section 9's claim, taken, not checked) or leaked when no queue entry
could be had. A walker's limit is `Cap`, or `Cap - Reserve` unless it is
exempt. At that reserve boundary ([[dec-2026-12-15-fid-reserve-boundary]]) a
walker that is not exempt waits only while a request of its class is owed or
queued -- each reservation, and each reclaimed Tclunk, carries the class of
the walk it is for -- and needs one reclaim pass while it waits, its own or
another walk's; otherwise it is refused. The first clean run found both
halves: with the cap's wait at the boundary, two exempt walks that overlap
hold such a walker forever (`wait_on_tcb` keeps it); with a pass that had to
be the walker's own, another walk's pass could win that race forever. One
strong-fairness condition per action (25 at four walkers) made TLC's tableau
too large to build in a 2.5 GB heap, so the exits share one, and growth and
reclaim take weak fairness (the spec's header argues why that suffices).
Eleven throwaway reachability probes show no claim passes vacuously.

## Action-site map

| Spec action | Impl |
|---|---|
| `Take(s)` | `p9_session_send_walk` / `p9_session_send_walkgetattr` taking the lowest FREE slot below the walker's limit (`walk_slot`) as the fid's number and reserving it (`slot_reserve`, `slot_unsent`, `slot_exempt`), behind the slot wait in `p9_client_walk` / `p9_client_walkgetattr`; a Loom walk's build in `loom_private_wire_build` |
| `WPush(s)` / `CPush(s)` | the whole-frame push in `client_push_locked` or `p9_client_submit_async`, in the hold that built the frame, then `client_frame_pushed_locked` -> `p9_session_mark_sent` (which turns the slot owed) + a progress signal |
| `WTakeBack(s)` / `CTakeBack(s)` / `KClose(s)` | a dying caller: `client_await_frame_locked` / `client_await_slot_locked` refuse it before the build, so nothing is staged and a close's fid goes to the closer still bound; an async submit's `retract_unsent`, in the hold that built it, so nobody saw the slot taken; the closer kthread's Tclunk for the handed fid |
| `Refuse(s)` | `client_await_slot_locked`'s `P9_SLOT_FULL` -> `-P9_E_NFILE`: `slot_room` at the walker's limit with nothing it may wait for -- at the cap no reservation, at the reserve boundary (`P9_FID_RESERVE`, a Proc not `proc_resource_exempt`) no reservation of such a Proc (`n_reserved_nonexempt`); `BUGGY_WAIT_ON_TCB` is the cap's count used at the boundary; `BUGGY_REFUSE_AT_ONCE` is the pre-FT-2 `if (!slot_available(s)) return -1;` mapped to `-P9_E_IO`. The parked and queued terms land with part 7's code |
| `Grow(s)` / `NoMem(s)` | `p9_session_fid_room`: `P9_SLOT_GROW` -> `fid_grow` (a chunk of `P9_FID_CHUNK` under `c->lock`, kept until destroy); a chunk not had is `slot_wait` over every reservation (`P9_SLOT_OWED` / `P9_SLOT_STAGED`) and `P9_SLOT_NOMEM` -> `-P9_E_NOMEM` with none; `fid_alloc_limit` caps it (`p9_session_reserve_fids` for a private session; tests). The parked and queued terms land with part 7's code |
| `Park(s)` / `Reclaim(s)` / `KReadN` / `KReadX` | PENDING, FT-3a's code (part 7): the dir-fid and image-cache hand-overs; the pass that drops this session's parked dir fids, then its idle image entries; their ownerless Rclunks; the session's pass count each waiter samples |
| `Recv(s)` | `P9_SLOT_OWED` -> `client_pump_or_park_locked`; `P9_SLOT_STAGED` -> `client_park_for_progress_locked` (no read); `BUGGY_PUMP_STAGED` pumps on STAGED. OWED needs a frame of any class on the wire; at the reserve boundary it also needs a reservation of a Proc that is not exempt |
| `ReplyWalk(s)` | the walk's own Rwalk: `slot_bind`, or `clear_outstanding` -> `slot_release` on a refusal |
| `Close(s)` / `ReadClunk(s)` | `p9_client_clunk_nowait` / `_async` / `_async_for` (the send-time unbind: the fid's slot BOUND -> RESERVED + `slot_reserve` in the Tclunk's class) / the ownerless Rclunk in `demux_frame_locked` -> `clear_outstanding` -> `slot_release` (the number FREE) |
| `Use(s)` / `UseDone(s)` | any sync op on a bound fid (`client_run` electing its thread reader) |

Checker: `specs/check-fid-table.sh` (each cfg's verdict by name, the counts
pinned; a copy with a wrong clean pin and a clean cfg listed as buggy both
fail it). TLC 2026-11-25: clean 1002 distinct states; `BUGGY_REFUSE_AT_ONCE`
fails `WalkProgress` (957), `BUGGY_WAIT_NO_READ` fails it (957),
`BUGGY_PUMP_STAGED` fails it (1137). Runtime regression for
`BUGGY_PUMP_STAGED`: `9p_client.full_fid_staged_slot_parks`. The FT-3 remodel,
TLC 2.19 on thyla-pi (Raspberry Pi 5) (2026-12-15, the same flags): `fid_table.cfg` clean,
6351 distinct states; `fid_table_reserve.cfg` clean, 4765;
refuse_at_once 6358, wait_no_read 4797, pump_staged 7015 and wait_on_tcb
6917 fail `WalkProgress`; enomem_while_owed 34 and no_reclaim 227 fail
`Truthful`; no_reserve 71 fails `ReserveHolds`.
