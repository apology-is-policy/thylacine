---
id: spec-fid-table
type: spec
title: "fid_table.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-session]
pins: []
cfgs:
  - "fid_table.cfg -- clean: INVARIANTS TypeOK + SlotsFit; PROPERTY WalkProgress -- a walk that wants a slot gets one, fails ENFILE with every slot bound, or is killed, with files held, used and closed at the program's whim and senders stopped between build and push; three sync issuers, Cap = 2"
  - "fid_table_buggy_refuse_at_once.cfg -- buggy, temporal: WalkProgress violated (the as-built kernel: a walk that finds the table full fails EIO and reads nothing; the shortest lasso is one EIO answered while a slot was owed)"
  - "fid_table_buggy_wait_no_read.cfg -- buggy, temporal: WalkProgress violated (the walk waits but never reads, so it waits on Rclunks nobody reads)"
  - "fid_table_buggy_pump_staged.cfg -- buggy, temporal: WalkProgress violated (the walk reads whenever a slot is reserved: with the only reservation staged it blocks in the transport, and the take-back of the killed sender sends no frame -- round-1 audit F1)"
gate: "Re-run specs/check-fid-table.sh for any change to fid-slot admission (P9_SESSION_MAX_FIDS, slot_available, what reserves a slot, when a reservation counts as on the wire), to who reads replies (the elected reader, the slot wait, the stop park in client_send_flow), or to what a full table answers."
created: 2026-11-25
updated: 2026-11-30
---
## Abstraction

One session with `Cap` fid slots, counted rather than named. A slot is bound,
or reserved by a request that may leave a fid bound when it ends: a walk
naming a new fid, and a Tclunk until its Rclunk is read. The build reserves
before the push, so a reservation is staged (its sender stopped or
back-pressured between the two; owed no reply; taken back with no frame if the
sender is killed) or on the wire. Three sync issuers walk, hold the fid as long
as they like (no fairness on closing: a process may hold its files forever),
may use it with a sync op, and close it with a Tclunk they do not wait for. A
closer killed between build and push hands its fid to the closer kthread,
which no stop parks. Replies are read only while a reader is active: a sync
walk on the wire, a sync op on a bound fid, or a walk waiting for a slot, which
elects itself and blocks in the transport until a frame arrives -- the voted
rule, refined at the round-1 audit to "only while a reply is owed on the wire".
Written 2026-11-25 for [[dec-2026-11-25-fid-table]] (ARCH 21.12) before the
code, because the defect it fixes was a liveness failure: after one process
filled the table and exited, no walk ever got a slot again.

Deliberately outside: fid identity ([[spec-9p-client]], I-11); the tags a
request also needs ([[spec-tag-pool]]); a server that does not answer (it holds
every op on its session regardless); a sender stopped forever (weak fairness
on push-or-take-back: it holds its slot, and a waiter waits, killably);
queueing among waiters (strong fairness on Take and Refuse; the code has no
queue, so under steady contention one waiter can lose every race); debugger
stops of a waiter (it parks holding nothing and reading nothing); a stopped
sync op (the model counts it a reader; the code's gives the role up and the
slot waiter elects itself, so the code is at least as live -- the 8c-3 stop
rules' claim); the closer's resend of a taken-back fid (no fairness since
round 2: until sent, the slot counts as bound, which ENFILE answers); Loom walks
(private sessions only, where READY holds a walk back while a slot is owed);
the shared table's growth and per-Proc charge (ARCH 21.12, staged FT-3).

## Action-site map

| Spec action | Impl |
|---|---|
| `Take(s)` | `p9_session_send_walk` / `p9_session_send_walkgetattr` reserving the slot (`slot_reserve`, `slot_unsent`), behind the slot wait in `p9_client_walk` / `p9_client_walkgetattr` |
| `WPush(s)` / `CPush(s)` | the whole-frame push in `client_send_flow` (before a pending stop parks the sender) or `p9_client_submit_async`, then `client_frame_pushed_locked` -> `p9_session_mark_sent` (which turns the slot owed) + a progress signal |
| `WTakeBack(s)` / `CTakeBack(s)` / `KClose(s)` | `CLIENT_SEND_NEVER` -> `client_take_back_unsent_locked` (`abort_unsent` / `retract_unsent`) + a progress signal; the closer kthread's Tclunk for the handed fid |
| `Refuse(s)` | `client_await_slot_locked`'s `P9_SLOT_FULL` -> `-P9_E_NFILE`; `BUGGY_REFUSE_AT_ONCE` is the as-built `if (!slot_available(s)) return -1;` mapped to `-P9_E_IO` |
| `Recv(s)` | `P9_SLOT_OWED` -> `client_pump_or_park_locked`; `P9_SLOT_STAGED` -> `client_park_for_progress_locked` (no read); `BUGGY_PUMP_STAGED` pumps on STAGED |
| `ReplyWalk(s)` | the walk's own Rwalk: `slot_bind`, or `clear_outstanding` -> `slot_release` on a refusal |
| `Close(s)` / `ReadClunk(s)` | `p9_client_clunk_nowait` / `_async` (the send-time `fid_unbind` + `slot_reserve`) / the ownerless Rclunk in `demux_frame_locked` -> `clear_outstanding` |
| `Use(s)` / `UseDone(s)` | any sync op on a bound fid (`client_run` electing its thread reader) |

Checker: `specs/check-fid-table.sh` (each cfg's verdict by name, the counts
pinned; a copy with a wrong clean pin and a clean cfg listed as buggy both
fail it). TLC 2026-11-25: clean 1002 distinct states; `BUGGY_REFUSE_AT_ONCE`
fails `WalkProgress` (957), `BUGGY_WAIT_NO_READ` fails it (957),
`BUGGY_PUMP_STAGED` fails it (1137). Runtime regression for
`BUGGY_PUMP_STAGED`: `9p_client.full_fid_staged_slot_parks`.
