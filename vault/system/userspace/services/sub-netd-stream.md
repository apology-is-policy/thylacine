---
id: sub-netd-stream
type: sub
title: "netd/stream — TCP conversations: the verbs, the listeners and their ears"
parent: moc-userspace-netd
code: [usr/netd/src/stream.rs]
audit: hard
guarded-by: [inv-i9]
validated-by: [prose]
locks: []
hazards: [haz-driver-panic-dos]
abis: []
design: ["docs/NET-DESIGN.md", "docs/NET-CLOSE-DESIGN.md"]
created: 2026-12-23
updated: 2026-12-23
---
## Purpose

What a TCP conversation of `/net/tcp/N` is beside what its smoltcp socket knows:
the end a verb took, how a dial ended, the calls a listener holds, the bytes left
when the connection is over, and what a read, a write and a poll of `data` get in
each of those states. The rest of `impl Net`, the 9P side and the held requests are
[[sub-netd-server]]'s.

## Contract

`docs/NET-DESIGN.md` 3.6 is the contract: the verbs, their refusals, the table of
what a read and a write get in each state, and readiness. The functions here answer
in errnos and never in text; `Slot.err` has the words.

- `tcp_bind`, `tcp_announce`, `tcp_connect`, `tcp_hangup`, `tcp_shutdown`: the verbs.
- `tcp_put(n, data, rest, wait)` → `Put`, `tcp_take(n, out, ask)` → `RecvOutcome`,
  `tcp_events(n)` → every event that stands. They never wait: `Full` and
  `WouldBlock` are the server's to hold.
- `tcp_tend(lo)` after a stack took or lost something, `tcp_settle(lo, late)` after
  its packets (`late`: after its clock): `Net::poll` calls both.
- `tcp_accept(n)`: the first waiting call of a listener as a conversation with
  refs 0, which whoever asked for it refs.

## Mechanism

**`Stage` is the truth of a conversation**, not the socket's state: `Idle`,
`Dialing(until)`, `Listening`, `Open` (here the socket decides) and
`Over(bytes, read)`. A conversation holds a socket in `Dialing` and `Open` only.

**A dial.** `tcp_connect` finds the source address, a route and a free port, makes
sure that no other connection has the same two ends (one in TIME-WAIT makes room,
anything else is `EADDRINUSE`), asks for admission and only then allocates.
`tcp_settle_one` ends it: established → `Open`; closed → `ECONNREFUSED`; past
`CONNECT_TIMEOUT_MS` = 15 s → `ETIMEDOUT`. A failed dial leaves the conversation
`Idle` with the port it had bound, so it may dial again, and its errno stands twice:
in `refused` for the next open of `data`, and in `tell` for the next request.

**Ears.** smoltcp's listening socket becomes the connection of its first caller and
has no queue. So a listener owns sockets of its own, never its slot's: on each stack
it can be called on one idle ear and up to `BACKLOG` = 16 calls. `tcp_arm` keeps
that true: it drops ears that lost their caller, and makes a new idle one when a
caller took the last. smoltcp gives a segment to the FIRST socket of its set that
takes it, and an idle ear takes any SYN for its port, the repeated SYN of a call
that is already there too; it would open a second connection and then take the
first one's segments. So the idle ear stands behind every other socket of its port
(`add_behind` fills the free places before it while it is added), and the ear a
call just took moves into the first free place, so that the set does not grow with
every call. `HALF_OPEN` = 20 s bounds a caller that goes silent in the handshake.

**The end.** `tcp_over` runs when both FINs are exchanged or the connection was
reset: what nobody has read moves into `Over`, and the transport goes to the private
owner of NET-CLOSE-DESIGN. It must not wait for the reader: smoltcp drops unread
bytes when TIME-WAIT ends. A reset leaves its errno in `tell`, `ETIMEDOUT` when the
clock ended it (`late`), `ECONNRESET` when a packet did. A reset after the peer's FIN
leaves none: the end was told already, reads stay at end of file and writes get `EPIPE`.

**A peer that owes an answer** (`ask_what_is_owed`, from `tcp_settle_one`): while bytes of ours or our FIN are
unanswered, `SILENCE` runs and `PROBE` asks every 10 seconds. smoltcp has no probe of a
closed window, and without one a reader that pauses looks like a peer that is gone.

A question is one byte under the number before the next one to be acknowledged. smoltcp sent
it under the last number used, which after a lost FIN is the FIN's: the peer read a zero byte
and acknowledged the end with it (audit round 4 of B-3k). With patch 0004 of the crate the
retransmission timer runs whenever something is in flight (RFC 6298), so a question goes
only when nothing is.

`ask_what_is_owed` sets both clocks, and stops both when all is answered (patch 0006: smoltcp
sent one more question all the same); `reap_retired` calls it too, for a transport whose
conversation was closed in the same breath as its last write, before any settling.
`fin_is_owed` tells whether our end is answered: at its deadline only a transport that still
owes it is reset ([[sub-netd-server]]).

**Both ends on loopback** (`tcp_connect`, `tcp_ports_used`): the end that closed first
outlives the other in the same socket set, in front of the listener's ear. A dial
releases it if it is in TIME-WAIT, and no free port is picked that such an end names.

**A forged caller** (`tcp_arm`): one from the network with an address of this machine
loses its ear without a reset, as `dgram` drops its datagrams.

**`news` is the same for a dial that went through**: until a request was told, another
`connect` succeeds and dials nothing (a `connect(2)` made again after `EINTR`). A write, an
open of `data`, a hangup and a read of no bytes with a mark tell it (`tcp_told`).

**`tell` is told once** (`tcp_tell`), by whichever request asks first, `SO_ERROR`
included. A request marked `P9_DATA_REST` is refused with it and leaves it standing:
its caller hears only how much went.

**Room.** A write waits until `ROOM` = 16 KiB fit, or all of it if it is shorter, and
`POLLOUT` promises the same amount, so a program that is told it may write is not
made to wait for it. A write that may not wait takes what fits.

**Silence.** smoltcp's timeout also counts while nothing is asked of the peer, so it
is set (`SILENCE` = 924 s, Linux's patience) only while bytes of ours are unanswered.

## Data structures

`Stream { stage, bound, refused, tell, news, deaf }` in every `Slot`; `Listener { n, at,
ears }` in `Net.listeners`, the ears in the order they were made and so in the order
the calls came; `Ear { h, lo }`.

## Concurrency

netd is single-threaded ([[sub-netd-server]]). What stands in for a lock is the order
inside `Net::poll`: one packet, then `tcp_tend`, then the next packet. A second SYN
looked at before the new ear exists would be refused.

## Invariants enforced

- **One socket per conversation, and it belongs to one owner**: slot, ear or retiree.
  `tcp_transports` counts all three; admission precedes every allocation.
- **On each stack at most one idle ear per listener, behind every socket of its port.**
- **[[inv-i9]]'s userspace analog**: every change of a stage happens inside `Net::poll`
  or a verb, and the serve loop looks at every held request after both.
- **A port is taken by `bind` or `announce` only** (`Stream.bound`), so a server that
  starts again finds its port free while old connections close.

## Error paths

Errnos as in NET-DESIGN 3.6. No admission: a dial answers `ENOBUFS`; a listener
without any ear refuses its `announce` with `ENOBUFS`, one with some goes on with them
and tries again on every pass. A refused `announce` gives back a port it took itself.

## Performance

`tcp_arm` walks the listener's ears and the stack's sockets; both are bounded by
`MAX_TCP_TRANSPORTS`. Nagle's algorithm is off: it costs a pair of small writes 40 ms
and more with a peer that delays its acknowledgements.

## Prosecution

- A `Stage` left behind by a path that takes the socket away, and the reverse.
- An ear added in front of a socket of its port; an ear index used after `tcp_arm`.
- `tell` lost (taken by a request that then answers something else) or told twice.
- The bytes of `Over`: a peek must not count as a read, and `tcp_unread` and
  `POLLIN` must agree with what a read gives.
- A socket removed from the wrong stack: every handle goes with its `lo`.

## Seams

- A full backlog refuses with a reset; Linux drops the SYN and lets the caller try
  again.
- `SO_KEEPALIVE` has no verb yet.

## Caveats

- smoltcp sends a reset only when it next looks at the socket, so an aborted ear is
  kept for `RESET_MS`.
- `add_behind` puts empty UDP sockets into the free places for a moment: a
  `SocketSet` offers no way to choose a place.

## Provenance

B-3k (2026-12-22): `docs/NET-DESIGN.md` 3.6, operator votes 218 and 221 (221 is asked
and built as recommended). Before it a listener's own socket was its only ear
(`accept_swap`), a full window answered a write with 0 bytes, and the dial's end lived
in `Slot.dial` ([[sub-netd-server]]).

## Tests

`tools/host-tests/netd` (the server through 9P frames, the C library's sockets through
the server) and its planted faults; in the guest the selftests of [[sub-netd-server]]
and `pouch-hello-stream`.
