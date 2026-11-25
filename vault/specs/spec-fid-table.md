---
id: spec-fid-table
type: spec
title: "fid_table.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-session]
pins: []
cfgs:
  - "fid_table.cfg -- clean: INVARIANTS TypeOK + SlotsFit; PROPERTY WalkProgress -- a walk that wants a slot gets one, fails ENFILE with every slot bound, or is killed, with files held, used and closed at the program's whim; three sync issuers, one Loom issuer, Cap = 2"
  - "fid_table_buggy_refuse_at_once.cfg -- buggy, temporal: WalkProgress violated (the as-built kernel: a walk that finds the table full fails EIO and reads nothing)"
  - "fid_table_buggy_wait_no_read.cfg -- buggy, temporal: WalkProgress violated (the walk waits but reads nothing; a Loom walk's reply and a Tclunk's are owed and nobody reads them -- the measured wedge)"
gate: "Re-run specs/check-fid-table.sh for any change to fid-slot admission (P9_SESSION_MAX_FIDS, slot_available, what reserves a slot), to who reads replies (the elected reader, the slot wait), or to what a full table answers."
created: 2026-11-25
updated: 2026-11-25
---
## Abstraction

One session with `Cap` fid slots, counted rather than named. A slot is bound,
or reserved by a request on the wire that may leave a fid bound when it ends:
a walk naming a new fid, and a Tclunk until its Rclunk is read. Three sync
issuers walk, hold the fid as long as they like (no fairness on closing: a
process may hold its files forever), may use it with a sync op, and close it
with a Tclunk they do not wait for. One Loom issuer walks only when a slot is
free and has no thread to read with. Replies are read only while a reader is
active: a sync walk on the wire, a sync op on a bound fid, or (the voted rule) a
walk waiting for a slot. Written 2026-11-25 for [[dec-2026-11-25-fid-table]]
(ARCH 21.12) before the code, because the defect it fixes was a liveness
failure: after one process filled the table and exited, no walk ever got a
slot again.

Deliberately outside: fid identity ([[spec-9p-client]], I-11); the tags a
request also needs ([[spec-tag-pool]]); a server that does not answer (it holds
every op on its session regardless); debugger stops (a stopped waiter parks
holding nothing and reading nothing, which is a thread that has not begun);
the shared table's growth and per-Proc charge (ARCH 21.12, staged FT-3).

## Action-site map

| Spec action | Impl |
|---|---|
| `Take(s)` | `p9_session_send_walk` / `p9_session_send_walkgetattr` reserving the slot (`slot_reserve`), behind the wait for a free slot in `p9_client_walk` / `p9_client_walkgetattr` (FT-2) |
| `Refuse(s)` | the wait's ENFILE when no slot is reserved (FT-2); `BUGGY_REFUSE_AT_ONCE` is the as-built `if (!slot_available(s)) return -1;` mapped to `-P9_E_IO` |
| `Waiting(s)` in `ReaderActive` | the wait pumping replies as the elected reader, or parking until the reader makes progress (`client_pump_or_park_locked`, as `client_drain_until_free_tag` does) |
| `ReplyWalk(s)` | the walk's own Rwalk: `slot_bind`, or `clear_outstanding` -> `slot_release` on a refusal |
| `Close(s)` / `ReadClunk(s)` | `p9_client_clunk_nowait` / `_async` (the send-time `fid_unbind` + `slot_reserve`) / the ownerless Rclunk in `demux_frame_locked` -> `clear_outstanding` |
| `Use(s)` | any sync op on a bound fid (`client_run` electing its thread reader) |
| `ASubmit(a)` / `AReadWalk(a)` | the Loom walk's build (`loom_private_wire_build`), retryable `EAGAIN` with no free slot / its reply in the async arm of the demux |

Checker: `specs/check-fid-table.sh` (each cfg's verdict by name, the counts
pinned; a copy with a wrong clean pin and a clean cfg listed as buggy both
fail it). TLC 2026-11-25: clean 1164 distinct states; `BUGGY_REFUSE_AT_ONCE`
fails `WalkProgress` (1212), `BUGGY_WAIT_NO_READ` fails it (1164).
