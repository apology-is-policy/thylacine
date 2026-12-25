---
id: spec-send-room
type: spec
title: "send_room.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-transport]
pins: []
cfgs:
  - "send_room.cfg -- clean: INVARIANTS TypeOK + Cleared + RingHolds + PushFits + TagsHold; PROPERTY SyncProgress -- a thread that wants to send does, or is stopped for good or dies; three threads, two of them with large frames, one async op that may never be answered, a ring of 4 units, 3 tags; every reply may come in two parts"
  - "send_room_relay.cfg -- clean, with a server that answers a large request only once it has read a small one"
  - "send_room_torn.cfg -- clean, with a server that stops inside the reply to a large request until it has read a small one; 4 tags"
  - "send_room_flush.cfg -- clean, PROPERTY FlushProgress too: a note interrupts a call whose reply the server holds, and its Tflush goes, or its answer came, or its thread left; a ring of 3 units"
  - "send_room_torn_flush.cfg -- clean, FlushProgress too: a note interrupts a call whose reply comes in two parts, before, between and after them; a ring of 3 units"
  - "send_room_given_back.cfg -- clean: 2 tags, one of which another thread holds and gives back with no reply"
  - "send_room_tight_ends.cfg -- clean: a ring that one large frame fills, and small senders that stop in the end"
  - "send_room_tight.cfg -- temporal, violated as accepted: SyncProgress fails when small senders never stop, for there is no queue (ARCH 21.13 part 7)"
  - "send_room_buggy_ask_apart.cfg -- buggy: PushFits violated (a tag and room seen in two lock holds, the first not asked for again)"
  - "send_room_buggy_reply_only.cfg -- buggy, temporal: SyncProgress violated (a parked waiter that only a reply wakes, the form before vote M65)"
  - "send_room_buggy_pump_blocks.cfg -- buggy, temporal: SyncProgress violated (a reader that lacks room blocks in the transport)"
  - "send_room_buggy_to_the_end.cfg -- buggy, temporal: SyncProgress violated (a reader that lacks room and has the first part of a reply blocks for the rest)"
  - "send_room_buggy_reader_deaf.cfg -- buggy, temporal: SyncProgress violated (what another thread gives back wakes the parked waiters alone)"
  - "send_room_buggy_flush_deaf.cfg -- buggy, temporal: FlushProgress violated (the wait for a Tflush's room wakes on replies alone)"
gate: "Re-run specs/check-send-room.sh for any change to what a 9P request waits for before it is built (client_await_frame_locked and the walk's form), to what wakes that wait, parked or reading (send_progress, the transport's room list, a reply's bytes), to how much of a reply a waiting reader takes, to what a waiter holds, to the flush(5) waiter, or to a transport's send_ready."
created: 2026-12-25
updated: 2026-12-25
---
## Abstraction

One session's request ring, its tags and its reader's role. A thread wants to send, samples a
tag and room for its frame in one step, and either builds and pushes in that step or waits: as
the reader if nobody has the role, else parked. A parked waiter is woken by a freed tag, by a
reader's leaving, and by room if it lacked room. A waiter that reads is woken by a whole reply,
by room if it lacked room, and else by what another thread gives back; the first part of a
reply stays with the client and holds nobody. The server
reads its ring in order and answers what it has read in any order, sync ops in the end, async
ops perhaps never, a reply whole or in two parts. A note may interrupt a request that is with
the server: its thread waits for room for a Tflush holding the request's tag, until the Tflush
goes or the answer comes. One waiter may be stopped for good or die, holding nothing, or the
tag of the request it was about to flush. Written before the code of ARCH 21.13; the parts of
a reply, the flush and the tag given back with no reply were added after audit round 25, whose
findings F1, F2 and F6 the first form could not show, and a torn reply to an interrupted request
after round 26.

Deliberately outside: which tag (tags are counted; [[spec-9p-client]], I-10); the shares of the
tag table and its memory ([[spec-tag-pool]]); fid slots ([[spec-fid-table]]: what a thread gives
back with no reply is a slot in the code and a tag here); the Tflush of a dying thread or for an
async op let go of (sent if it fits and given up if not, as an async op is) and a flush's own
tag, which is always there; a return on the op's answer after its Tflush went (the tag is free
only at the Rflush, where the model ends the op); a queue, which the code has not either: the
strong fairness on `Send` says that a thread for whom there is room again and again takes it in
the end, and `send_room_tight.cfg` shows where there never is.

## Action-site map

| Spec action | Impl |
|---|---|
| `Send(t)` | `client_await_frame_locked` answers 0, then the build and `client_push_locked` in the same hold of `c->lock` (`BUGGY_ASK_APART`: the two looks in two holds) |
| `Wait(t)` | the same loop with something missing: `client_pump_or_park_locked`, `room` the frame's size when room is |
| `Read(t)` / `RoomFirst(t)` | `client_reply_or_need_locked`: `NEED_READ`, then `do_reader_recv_frame` with `now` until a frame is whole / `NEED_ASK` with room (`BUGGY_PUMP_BLOCKS`: a recv without that look; `BUGGY_TO_THE_END`: a recv that blocks for the rest) |
| `Wake(t)`, `WakeAll`, `WakeRoom` | `send_progress` and `send_waiters_list`; the hook `send_ready` files on the transport's room list (`BUGGY_REPLY_ONLY`: no such hook) |
| `Give`, `WakeGiven` | `p9_session_drop_held` or `p9_session_fid_unqueue`, then `client_send_progress_signal`, heard by the parked and by one that reads and does not lack room (`BUGGY_READER_DEAF`: by the parked alone) |
| `Note(t)`, `Send(t)` from `fwant` | a caught note ends `client_wait`; `client_flush_wait` asks for `P9_TFLUSH_LEN`, builds and pushes in one hold, or waits in `client_pump_or_park_locked` (`BUGGY_FLUSH_DEAF`: with `room` 0) |
| `SendAsync(a)` | `p9_client_submit_async`, which takes a refused frame back in the hold that built it |
| `Leave(t)` | a death, or a stop that never ends: `client_self_dying`, `client_debug_stop_park`; from the flush wait the tag stays with the request |
| `PushFits` | `client_push_locked`: a push refused after room was seen ends the session |

Checker: `specs/check-send-room.sh` (each cfg's verdict by name, the counts pinned). TLC 2.19 on
thyla-pi, 2026-12-25, distinct states: clean @send_room@; relay @send_room_relay@; torn @send_room_torn@; flush @send_room_flush@;
torn_flush @send_room_torn_flush@; given_back @send_room_given_back@; tight_ends @send_room_tight_ends@; tight @send_room_tight@; ask_apart @send_room_buggy_ask_apart@; reply_only @send_room_buggy_reply_only@;
pump_blocks @send_room_buggy_pump_blocks@; to_the_end @send_room_buggy_to_the_end@; reader_deaf @send_room_buggy_reader_deaf@; flush_deaf @send_room_buggy_flush_deaf@.
Runtime regressions: ask_apart, `9p_client.slot_wait_asks_for_room_again` and
`9p_client.room_wait_comes_before_the_build`; reply_only,
`9p_srvconn_transport.backpressured_send_wakes_on_room` and its spoor twin; pump_blocks, their
`_self_pump` and `_observe_pump` legs; to_the_end, `9p_srvconn_transport.room_wakes_a_reader_inside_a_frame`
and its spoor twin; reader_deaf, `9p_client.slot_given_back_wakes_a_reading_walk`; flush_deaf,
`9p_client.flush_goes_once_there_is_room`.
