---
id: sub-dgram
type: sub
title: "dgram — the datagram conversations behind /net/udp"
parent: moc-userspace-netd
code: [usr/lib/dgram/src/lib.rs, usr/lib/dgram/src/tests.rs]
audit: hard
guarded-by: []
validated-by: [prose]
locks: []
hazards: [haz-driver-panic-dos]
abis: []
design: ["docs/NET-DESIGN.md"]
created: 2026-12-23
updated: 2026-12-23
---
## Purpose

The state of every UDP conversation of `/net/udp/N`: its local port, perhaps a peer,
and the datagrams nobody has read. A crate of its own, without I/O, so that it is
tested on the host; netd owns the one `Table` and the network
([[sub-netd-server]]).

## Contract

`docs/NET-DESIGN.md` 3.5 has the verbs, the refusals and the header.

- `announce`, `connect`, `disconnect`, `hangup`: the verbs. `Host` says what this
  machine is at the moment of the call: the leased address, the largest datagram the
  network carries, and where the search for a free port starts.
- `send(n, header, data, host)` → `Way::Done` (it was for this machine and is dealt
  with) or `Way::Out { from, to }` (the caller hands it to the network).
- `arrive(from, to, data, host)`: what the network delivered.
- `has(n, at)`: whether the conversation has that end already, as it was announced; a
  `connect` from it takes no other.
- `recv(n, out, header, peek)`, and `recv_rest`, which leaves an error standing (for a
  request that has something to tell already); `level(n)`, `take_error(n)`; `nic_port(n)` says which
  port the network has to deliver here, `None` for a conversation only this machine can
  reach.

## Mechanism

**Two bound conversations never overlap** (same port, and one address or either on
every address), so a datagram has at most one taker and no order of search matters.
That is why `announce` refuses what BSD's most-specific-match rule would sort out.

**Local datagrams never leave.** A datagram for one of this machine's own addresses
goes from `send` into the receiver's queue. So a conversation on every address serves
the loopback and the network from one queue, and a closed port is known at once: the
sender, if connected, is told `ECONNREFUSED` by its next request.

**`connect` drops what strangers sent**: only what the new peer sent to the source
address the connection settled on stays in the queue, so a reader never sees a
stranger after it.

**Which source.** The address announced or connected from; else the destination
itself for a local one, `127.0.0.1` for a loopback one, the leased address for the
network. A write may name it (`laddr`), if it is this machine's and does not
contradict the one announced.

**`0.0.0.0` as a destination is this machine** (`named`), as in every BSD. All sixteen
bytes of the header's address zero mean "no destination", so the C library writes
`0.0.0.0` as `::ffff:0.0.0.0`; a destination with port 0 is `EINVAL`.

## Data structures

`Table { convs: Vec<Option<Conv>>, dropped }` under netd's conversation numbers;
`Conv { port, bound, source, peer, failed, hung_up, queue, queued }`;
`Packet { from, to, via, data }`; `Header`, Plan 9's `Udphdr` of 52 bytes.

## Concurrency

None: one `&mut Table` in a single-threaded server.

## Invariants enforced

- **Bounded queues**: `queued` counts every datagram's bytes and `PACKET_COST` = 256 more
  for it, up to `QUEUE_BYTES` = 212,992; empty datagrams cost memory too. A full queue
  drops the newcomer and `stats` counts it.
- **No forged local sender**: a datagram from the network that claims one of this
  machine's addresses, or one no host has (0/8, 224/3), or is sent to a loopback one, is
  dropped. An answer to `0.0.0.0` would go to a program of this machine's.
- **An error is told once**, to a connected conversation only, as with BSD sockets.
- **A refused write takes no port.**
- **A picked port cannot be guessed**: `ports` starts at `Host.random`; half of a forged
  answer is the port it has to hit.

## Error paths

`EINVAL`, `EADDRINUSE`, `EADDRNOTAVAIL`, `EAFNOSUPPORT` (a header that is not IPv4),
`ECONNREFUSED`, `EDESTADDRREQ`, `EISCONN`, `EMSGSIZE`, `ENETUNREACH`, `EPIPE`, as numbers
of `ninep`. No path panics on what a client or the network sends.

## Performance

A delivery looks at each conversation once. Every datagram is one allocation and one
copy in, one copy out.

## Prosecution

- `queued` against the queue after every path that takes from it (`connect`'s retain,
  `recv`, `hangup`).
- `takes`: the port, the address and, once connected, both ends.
- A `Header` from a client is data: every field checked, the ignored ones ignored.

## Seams

- An ICMP port-unreachable from the network does not reach `fail`: smoltcp does not
  hand it to a UDP socket.

## Caveats

- `MAX_PAYLOAD` = 32,512 is below what a 9P frame carries, so a write the kernel had to
  cut to the frame is still over it and is refused instead of sent short.

## Provenance

B-3k (2026-12-22, operator vote 218; `docs/NET-DESIGN.md` 3.5). Before
it a conversation could only connect, and took datagrams from any host that hit its
port.

## Tests

`usr/lib/dgram/src/tests.rs` (`tools/test-rust.sh dgram`, 21 tests); planted faults with
`tools/test-netd-faults.py dgram`; in the guest `pouch-hello-dgram`.
