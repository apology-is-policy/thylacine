---
id: spec-send-room
type: spec
title: "send_room.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-transport]
pins: []
cfgs:
  - "send_room.cfg -- clean: INVARIANTS TypeOK + Cleared + RingHolds + PushFits + TagsHold; PROPERTY SyncProgress -- a thread that wants to send does, or is stopped for good or dies; three threads, two of them with large frames, one async op that may never be answered, a ring of 4 units, 3 tags"
  - "send_room_relay.cfg -- clean, with a server that answers a large request only once it has read a small one"
  - "send_room_tight_ends.cfg -- clean: a ring that one large frame fills, and small senders that stop in the end"
  - "send_room_tight.cfg -- temporal, violated as accepted: SyncProgress fails when small senders never stop, for there is no queue (ARCH 21.13 part 7)"
  - "send_room_buggy_ask_apart.cfg -- buggy: PushFits violated (a tag and room seen in two lock holds, the first not asked for again)"
  - "send_room_buggy_reply_only.cfg -- buggy, temporal: SyncProgress violated (a parked waiter that only a reply wakes, the form before vote M65)"
  - "send_room_buggy_pump_blocks.cfg -- buggy, temporal: SyncProgress violated (a reader that lacks room blocks in the transport)"
gate: "Re-run specs/check-send-room.sh for any change to what a 9P request waits for before it is built (client_await_frame_locked and the walk's form), to what wakes that wait (send_progress, the transport's room list), to what a waiter holds, or to a transport's send_ready."
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

One session's request ring, its tags and its reader's role. A thread wants to send, samples a
tag and room for its frame in one step, and either builds and pushes in that step or waits: as
the reader if nobody has the role, else parked. A parked waiter is woken by a freed tag, by a
reader's leaving, and by room if it lacked room; a reader that lacks room waits for a reply or
for room, whichever is first. The server reads its ring in order and answers what it has read
in any order, sync ops in the end, async ops perhaps never. One waiter may be stopped for good
or die, holding nothing. Written before the code of ARCH 21.13.

Deliberately outside: which tag (tags are counted; [[spec-9p-client]], I-10); the shares of the
tag table and its memory ([[spec-tag-pool]]); fid slots ([[spec-fid-table]]); a Tflush (sent if
it fits and given up if not, as an async op is); a queue, which the code has not either: the
strong fairness on `Send` says that a thread for whom there is room again and again takes it in
the end, and `send_room_tight.cfg` shows where there never is.

## Action-site map

| Spec action | Impl |
|---|---|
| `Send(t)` | `client_await_frame_locked` answers 0, then the build and `client_push_locked` in the same hold of `c->lock` (`BUGGY_ASK_APART`: the two looks in two holds) |
| `Wait(t)` | the same loop with something missing: `client_pump_or_park_locked`, `room` the frame's size when room is |
| `Read(t)` / `RoomFirst(t)` | `client_room_or_reply_locked`: `ROOM_READ` / `ROOM_RETRY` (`BUGGY_PUMP_BLOCKS`: a recv without that look) |
| `Wake(t)`, `WakeAll`, `WakeRoom` | `send_progress` and `send_waiters_list`; the hook `send_ready` files on the transport's room list (`BUGGY_REPLY_ONLY`: no such hook) |
| `SendAsync(a)` | `p9_client_submit_async`, which takes a refused frame back in the hold that built it |
| `Leave(t)` | a death, or a stop that never ends: `client_self_dying`, `client_debug_stop_park` |
| `PushFits` | `client_push_locked`: a push refused after room was seen ends the session |

Checker: `specs/check-send-room.sh` (each cfg's verdict by name, the counts pinned). TLC 2.19 on
thyla-pi, 2026-12-25: clean 106,558 distinct states; relay 106,558; tight_ends 110,357; tight 28,299;
ask_apart 1,947; reply_only 112,564; pump_blocks 106,558. With one send for each thread every verdict is
the same. Runtime regressions: ask_apart, `9p_client.slot_wait_asks_for_room_again` and
`9p_client.room_wait_comes_before_the_build`; reply_only,
`9p_srvconn_transport.backpressured_send_wakes_on_room` and its spoor twin; pump_blocks, their
`_self_pump` and `_observe_pump` legs.
