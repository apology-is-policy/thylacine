---
id: sub-netd-server
type: sub
title: "netd/server — the /net 9P server: connection table, deferred replies, dial surface"
parent: moc-userspace-netd
code: [usr/netd/src/server.rs, usr/netd/src/ndb.rs, usr/netd/ndb/local]
audit: hard
guarded-by: [inv-i9]
validated-by: [spec-net-poll, prose, gate-smp]
locks: []
hazards: [haz-driver-panic-dos]
abis: []
design: ["docs/NET-DESIGN.md", "docs/NET-THROUGHPUT.md", "docs/NET-CLOSE-DESIGN.md"]
created: 2026-07-31
updated: 2026-12-27
---
## Purpose

The `/net` 9P2000.L server: the Plan 9 dial surface (`clone` → ctl
verbs → `data`) over a refcounted connection table that owns the
smoltcp sockets, plus the resolver front door (`/net/cs`, `/net/dns`,
the compiled-in ndb), interface config (`/net/ipifc`, `/net/ndb`),
observability (`stats`, `/net/summary`), readiness (on `data`, and the older
`ready` file — the dev9p.poll bridge's server half), and the weft zero-copy drive
(`Tweft`/`Tweftio`). TCP conversations are [[sub-netd-stream]], datagrams [[sub-dgram]]; this
file holds what they share. Its signature mechanism is the **deferred 9P
reply**: a single-threaded server must never block in a handler (it
must keep polling the NIC to receive the very event that would unblock
it — self-deadlock), so every blocking semantic is a HELD reply parked
in a pending table and delivered by a serve-loop pass when the stack
transition lands. [[sub-netd-nic]] owns the loop that drives those
passes; this dossier owns the machine.

## Contract

**The tree.** `/net/{tcp,udp,icmp}/` each carry `clone` + `stats` + the
live numeric connection dirs `N/` (`ctl`,`data`,`local`,`remote`,
`status`,`err`,`ready`, and `listen` on TCP only); `/net/{cs,dns}` are
request/response files (the write IS the query, the read drains the
answer); `/net/ipifc/0/{ctl,status,local}` + `/net/ndb` are the
interface-config views; `/net/summary` is the rollup. Modes: dirs 0555,
control/data files 0666, introspection 0444, all SYSTEM-owned — the
namespace is the firewall (I-1/I-28), not file modes; "anyone who can
name /net can dial" is intended. `/net/ipifc/0/ctl` alone is 0644 (vote 224): it
changes the network of everybody, so the system writes it and the rest read it. The
kernel holds an open to the mode; netd does not ask who wrote. `FK_LISTEN` reports FILE_RW (**#239**:
the accept opens `listen` ORDWR because its fid is REBOUND onto the
accepted connection's rw ctl; an RO mode fails the kernel's A-3
perm_check before the Tlopen ever arrives — latent until the first
over-the-mount accept because the direct-method E2Es bypass perm_check).

**The clone idiom.** Opening `clone` MINTS connection N and rebinds the
opened fid onto `N/ctl` (the kernel dev9p client accepts the differing
Rlopen qid); reading ctl yields N. A connection is refcounted by the
fids naming its subtree; the LAST clunk frees N and detaches its Weft mapping.
An established/closing TCP socket transfers to private retirement metadata,
carrying only its handle, NIC/loopback stack identity and an absolute
deadline: 30 seconds, or one second for a socket that has only a reset to send. The serve
loop discards abandoned RX, asks about what is owed (`ask_what_is_owed`,
[[sub-netd-stream]]), drives queued TX/FIN and TIME-WAIT, then removes Closed sockets.
Expiry increments `close-timeouts`. It aborts a socket whose peer is still owed a byte or
our FIN (`fin_is_owed`) and leaves the reset its second; one in FIN-WAIT-2 or TIME-WAIT
goes without a word, for its peer has everything and may still be reading. Expiry never
counts as delivery proof. At most `MAX_TCP_TRANSPORTS` = 320 TCP sockets
(the conversations', the listeners' ears and the retirees) and `MAX_SLOTS` = 256
public slots of all protocols exist. A clone allocates no socket: `connect` and a
new ear do, after admission, so a conversation that never dials costs a slot
only. Metadata is preallocated; public slot reuse cannot reach an old transport.
`stats` distinguishes `active`, `transports`, `retiring`, `close-timeouts` and
`timewait-yielded`.

**BSD sockets in one open** (`FK_ACCEPT`, `P_TCP_SOCKET`, `P_UDP_SOCKET`,
`open_data`): `socket` is `clone`, and `N/accept` is `listen`, whose fid becomes the new
conversation's `data`. `accept` never holds its reply (`tcp_accept_now`): `EAGAIN`
without a call, `ENOBUFS` without a slot. `P9_DATA_ENDS` on a read gives both ends
(`Net::ends`), so whoever holds only the descriptor needs no name for them.

**What a client leaves in netd is bounded per conversation and in all**:
`MAX_HELD_WRITES_ONE`, `MAX_HELD_ONE` and `MAX_HELD` for held requests,
`MAX_UDP_LEAVING` for datagram sockets that still owe a packet.

**A retiree's peer that writes on is reset** (`reap_retired`, `RetiredTcp.lost`):
bytes that come after the last owner left are thrown away, and once the retiree is in
FIN-WAIT-2 (all of ours and our FIN acknowledged) the socket is aborted, so the writer
learns that nobody reads. Not earlier: a reset would cost the peer what is still on its
way to it. `retire_tcp` discards what had arrived before the close; that alone resets
nobody. Test: `who_writes_to_nobody_is_told`.

**A TIME-WAIT retiree yields to admission; nothing else does**
([[dec-2026-09-21-timewait-yields-to-admission]]). Both admission paths go
through `tcp_admit`: below the bound it is a plain yes; AT the bound it releases
the oldest retiree whose state is TIME-WAIT (removed without an abort, so no RST)
and says yes; with none, it says no: a dial answers ENOBUFS, a listener has one
ear fewer until something retires.
A retiree that still holds queued bytes or an unfinished close is never a
candidate -- that is the whole of the close design's integrity rule, and it is
what the bound self-test's two legs pin from both sides: a full bound with no
TIME-WAIT retiree refuses and the queued bytes are intact; the same bound with
one real TIME-WAIT retiree admits, exactly that retiree is gone, the one holding
queued bytes is untouched, and the next admission refuses again. Every OTHER
refusal is evaluated first (no free slot, no established call, no listen
endpoint), so a request that cannot succeed costs no retiree its quiet time.
Before this, the boot probe's 50-dial churn stalled 9.8 s on every boot and,
about one boot in eighty, the probe phase after it was refused and the boot
extincted.

The approved lifecycle decision is [[dec-2026-09-17-tcp-transport-retirement]].
The extended resident loopback selftest covers queued TX before last close,
unread RX, FIN, reuse of the slot under a new number, immediate Weft detach and
normal TIME-WAIT reaping. A separate bound control verifies both admission
paths, retained queued bytes, capacity recovery, exact expiry and handshake
close. These are real smoltcp sockets, with isolated test clock advancement.

**ctl verbs** (`ctl_write`; the contract and every refusal: NET-DESIGN 3.5, 3.6).
TCP: `bind`, `announce`, `connect`, `hangup`, `shutdown read|write|both`
([[sub-netd-stream]]). UDP: `announce`, `connect`, `disconnect`, `hangup`,
`shutdown both`, `headers` ([[sub-dgram]]). ICMP: `connect` with a bare IPv4
address; its `hangup` does nothing. All: `nonblock [0|1]` (**#52**: a request
that would wait answers `E_AGAIN`, for whoever has only `ctl`; a descriptor with
`O_NONBLOCK` says it per request instead). Anything else is `E_OPNOTSUPP`.

**What the offset of a request on `data` says** (operator vote 218; the bits are
[[sub-kernel-ninep-wire]]'s): `ninep` parses it into a `DataAsk` (`peek`, `rest`,
`nowait`, `addr`) or into a readiness request, and refuses a combination it does
not know. Without a mark the offset is the reader's cursor and is ignored. A
marked read of no bytes takes nothing and is told the standing error:
`SO_ERROR`.

**A write to `data`** (`data_put`; a `Tweftio` TX too) answers the count that was
taken, and one that finds no room waits, or is `E_AGAIN` for a socket that does not
wait. A TCP connection that sends no more is `E_PIPE`, and POLLOUT stands on it, so
a writer that was told it may write is not told to wait for ever.

**Readiness** (net-6b; the SAMPLE/ARM split,
[[dec-2026-09-28-poll-sample-arm-split]]): a read of `data` with `P9_DATA_READY`,
or of the older `ready` file, carries the requested
poll mask in the low 16 bits of the Tread OFFSET (POLLIN|POLLOUT
requestable; POLLERR|POLLHUP always reported; a TCP connection that sends no
more, by its own FIN or for good, is POLLOUT, because a write answers at once) and returns the satisfied
revents as a u32 LE, cut to the Tread's count and msize, WITHOUT consuming
socket data. `ninep::ready_answer` decides, and ptyfs calls the same
function, so the two servers cannot drift. Offset bit 16
(`P9_POLL_SNAPSHOT`) asks for a SNAPSHOT: answered at once, zero included,
because it is the kernel's only sample of the socket and a held one would
leave a poll with a deadline nothing true to report. Without it the read
is the ARM: answered at once if the socket is already ready, else held as
a `PendingReady` until `poll_ready` sees it ready. The level is asked on
ARRIVAL for both, since an arm sent after the rise must not wait for a
later one (`specs/net_poll.tla`'s `edge_arm`). Any other bit above the mask
is refused `EINVAL`, so a future bit is never read as part of a mask.
`qid_of` marks both files
`P9_QTPOLL` — the central qid builder (walk/lopen/getattr all route
through it) so the kernel's cached qid always carries the bit; only a
QTPOLL file is ever probed by the kernel bridge.

**The fd that is read is the fd that is polled** (B-3k). `data` carries
`P9_QTPOLL` itself, so a program polls the descriptor it reads and no layer has to
put another in its place. `ready` stays for its older users: the C library before
patch 0080 and the Linux phenotype, which keeps one cached Spoor of it per
connection, outside the guest's number space ([[sub-kernel-vivarium]], NP-5).

**Weft** (`Tweft`/`Tweftio` on an opened `data` fid of a live slot,
else fail-closed E_INVAL): `Tweft` lazily allocates the per-flow ring
(`weft_ensure`: burrow-attach → `init_ring` → `SYS_WEFT_SHARE`;
idempotent — one ring per flow, the stored share_id re-returned; any
failure → E_NOMEM and the flow stays byte-copy, never fatal).
`Tweftio(off,len,dir)` re-bounds the window against netd's OWN mapping
(defense in depth — a memory bound, NOT a per-op capability re-check),
then TX reads the payload in place from the ring into `data_put`, and
RX recvs in place into the ring (`weft_recv_into_ring`) with the
WEFT_READY_RX readiness-seq bump on real delivery — deferring like a
byte read when empty.

## Mechanism

**Who is connected.** netd serves 8 connections (`MAX_CONNS`). In practice one is in use, the
kernel's for the mount at `/net`, and any program may open `/srv/net` beside it. Peers other than
the system (`t_srv_peer`; one whom the kernel does not name, or who is gone, is none) may have 7
(`Clients::take`): the mount's session is opened again when netd is a new one, and would find them
all taken. While that place is free the listener is asked, so that nobody waits in front of the
system in a queue that does not move; a program that finds only that place is let go at once.
With all 8 taken the listener is not asked, and whoever comes waits. Host test:
`the_systems_place_is_not_a_programs`; in a guest `net-again`.

**qid encoding.** Static nodes occupy `[0, 19)`; a connection node is
`CONN_FLAG(bit 40) | proto<<32 | N<<8 | filekind` — one stable qid per
node, and a walk resolves a connection qid ONLY while its slot is live
and of the matching proto (`conn_named` looks for the number among the
protocol's connections), so a stale or forged connection qid is unreachable.

**N is a number, not a slot.** Inside this file a path has the SLOT where the
qid has N. `seen()` turns one into the other for every qid that leaves
(`qid_of`, also in the answer to an open of `listen`, and the listing), `conn_named`
for every name that comes in; `ctl`,
the listing and `/net/summary` print `Slot.number`. Numbers are given in turn
from 1, past the ones in use, and come round after 2^24 (`next_number`). A slot
is used again at once. Until B-3k N was the slot, so the lowest free number was
given first, and a client that had read N and opened `N/accept` a moment after
its listener was closed by another thread took a stranger's call, which cannot be
given back. A new site that prints or parses N must go through these.

**The slot pool.** One shared `slots: [Slot; MAX_SLOTS]` array
serves all three protocols; `Slot.proto` is the discriminator every
typed smoltcp access (`get::<tcp::Socket>` vs udp vs icmp) dispatches
on — a mismatched typed get PANICS in smoltcp, and a netd panic is a
whole-network DoS ([[haz-driver-panic-dos]]), so proto-dispatch
completeness is the standing memory-safety obligation (all typed-get
sites enumerated + matched at net-3d/net-4d). Mint sites: `tcp_clone` and
`udp_clone` (a slot, no socket), `icmp_clone` (bind the rotating Echo ident BEFORE
`sockets.add`, so a bind failure leaks nothing) and `tcp_accept`. `clone_rollback` undoes a
mint whose Rlopen build failed (unref + uncount `opened`).

**The number guard (net-3d F1).** Every mint gives `Slot.number` (never 0 — 0
marks a free slot); a deferred accept records its listener's number, and
`poll_accepts` drops any pending whose slot is no longer the SAME live TCP slot
(proto arm: no typed-get panic on a cross-proto re-mint; number arm: no
same-proto re-mint confusion). An accept leaves the listener's slot and its number
alone: the call was an ear's, never the slot's own socket. Four complementary layers close the F1 strand
class: the number+proto guard, `cancel_accept_fid` on clunk, the
FK_LISTEN busy-mark (`opened=true` blocks walk-from/double-defer while
`complete_accept`'s rebind deliberately ignores `opened`), and the
teardown/Tversion `cancel_accepts_for_conn`.

**The five deferred-reply engines** (+ the cs/dns deferred read):

| pending | parked when | delivered by | reply |
|---|---|---|---|
| `PendingAccept` | `open(listen)` on a listening slot | `poll_accepts` → `tcp_accept` mints M around the ear whose call came first → `complete_accept` rebinds the fid onto M/ctl; a listener hung up meanwhile → `E_INVAL` | held Rlopen |
| `PendingRead` | `data` Tread or `Tweftio(READ)` that would wait, or that finds an older read of the same conversation held (`read_waits`) | `poll_data`, those of one conversation in the order they came: the dequeue again, with the same `DataAsk` or in place into the ring (`ReadInto`) | held Rread (bytes; 0 on EOF) or Rweftio (count) / Rlerror |
| `PendingWrite` | `data` Twrite with no room: a stream without 16 KiB free (or the whole write), a datagram whose way out is full | `poll_writes`, the writes of one conversation in the order they came | held Rwrite (what was taken) / Rlerror |
| `PendingReady` | a readiness arm, mask unsatisfied | `poll_ready` re-runs `check_ready` | held Rread (revents u32) |
| `PendingConnect` | `data` Tlopen while the conversation dials (**#257** — an immediate Rlopen let clients write into a SynSent socket; loopback's ~0 RTT masked it) | `poll_connects`: connected → Rlopen; failed → the errno the dial left (`E_CONNREFUSED`, `E_TIMEDOUT`); hung up → `E_CONNABORTED` | held Rlopen / Rlerror |
| `Query.deferred` | cs/dns Tread while the DNS query is in flight | `poll_dns` | held Rread (the formatted answer) |

Each engine is bounded (`MAX_PENDING_ACCEPTS` = `MAX_SLOTS`; the others by
`MAX_FIDS` per Conn — the #65 floor, derived below) and carries the SAME
four-site cancel matrix: `fid_clunk` (per-fid retain), `teardown` +
`drop_all_fids`/Tversion (clear-all; accepts also
`cancel_accepts_for_conn`), and `h_flush(oldtag)` (per-tag retain +
`cancel_dns_flush`). Cancellation DROPS the held reply without
emitting a terminal frame — correct for Tflush (the Rflush retires the
kernel tag) but tag-stranding for the clunk/Tversion paths on a live
session ([[seam-56-netd-cancelled-tag]]).

**The cs/dns resolver.** `query_begin` (the write) resolves numeric →
static ndb (`ndb.rs`: the compiled-in ndb(6) subset — netd, a confined
I-34 leaf, cannot read `/lib/ndb/local`; the build bakes a
byte-identical copy there) → DNS (the shared `dns::Socket`
seeded from the lease's resolver). The answer is an `Addresses`: up to 16
addresses, a line each; none, when there is no such name or it has no IPv4
address, and for a malformed dial — the Plan 9 "no reachable path"
signal; or the errno of a question nobody could answer (`ETIMEDOUT`, `EIO`,
`ENETUNREACH` with no resolver, at once), which every read of it
gets. A read gives one line, or a piece of one: Go takes each read for a
line. An IPv6 address, which a listener on `[::1]:0` asks `cs` for, is no name:
no line, and nobody is asked. The two are kept apart because a program remembers the first for a
while (NET-DESIGN 5). smoltcp tells netd which it was by the port's patch
`0008`: a failing server is passed over, also one that says so with a header
alone, an alias's target is found wherever
in the answer it stands, names are compared without case, an answer cut
off before an address or led over more than 16 aliases is no answer, and only
the server that the question went to is heard. A question's port is drawn without a
look at the ports in use, so a datagram is offered to the questions first and
goes on to a conversation when it answers none. The
smoltcp query lifetime is the central hazard: `get_query_result` FREES
the slot on a result and PANICS on a freed slot, so the handle lives
in exactly one place (`Query.query`), is nulled the instant a result
is observed, and `dns_cancel` runs only on a still-pending handle —
the single-completion discipline (net-4d, verified against smoltcp
source). The net-4d F1 guards keep the single `deferred` slot sound
against concurrent multiplexed reads: a second read on a deferred fid
is refused `EBUSY` (the first keeps its answer; an empty Rread would tell the
second that there is no such name) and a re-write while deferred is rejected
`E_PROTO`. A Tflush lets go of the held read and not of the question: the
reader whom a signal took away comes back and waits on. It ends with the fid
or a new question.

**The random numbers.** `iface::Config.random_seed` is 32 bytes from
`t_getrandom`, the key of a ChaCha20 stream (the port's patch `0007`): the
number and port of a DNS question and a connection's first sequence number are
what a forged answer or segment must carry. smoltcp's own generator is a
counter with public constants whose output is half of its state, so two or three
numbers that a dialled server sees foretell all the later ones. The two loopback stacks take
fixed seeds, nobody but this machine being on them.

**What `cs` tells a listener.** `*` as the host is every address and is answered
as `*`, without a question to anybody; port 0 is any port. `announce` takes both.
Until 2026-12-25 `*` went to the name server and `0` to `ndb` as a service
name, and both read empty, on which Go's `net.Listen(":0")` crashed. A tool that
resolves a host alone (`nslookup`, `ping`) still passes port 80, which says
nothing.

**How a dial ends** is [[sub-netd-stream]]'s `Stage` (2026-12-22; before it a
`Slot.dial` record of 2026-09-24, and a deadline sweep of #293 beside it). What it
keeps of both: one dial has one answer, whether the client's Tlopen of `data`
comes before or after its end (`data_open_verdict`); and a dial nobody answers is
REMOVED, never aborted, because smoltcp would ask for ever for the neighbour it
needs for the reset (#293; what that did to every other lookup, and why it no
longer does: [[sub-netd-nic]], "Neighbours").

**The resident loopback routing (net-8a).** `Net.lo:
Option<LoStack>` is a second, isolated smoltcp stack (own `Loopback`
device + iface + set, 127.0.0.1/8) — isolation is load-bearing: a lo
address sharing the NIC set mis-routes (the NIC default route steals
127.x egress; proven from smoltcp source at net-3d). A dial to this machine (127.0.0.0/8 or the leased
address, `by_lo`) goes by it, a listener hears on every stack its address can be
called on, and an ICMP conversation gets an equal socket on the other stack when
its target changes sides (`icmp_move`). The lo stack answers for all of
127.0.0.0/8 (`any_ip`) and for the leased address, which `lo_follow` keeps
current: the NIC's stack would send what this machine says to itself out on the
wire. Datagrams between two local conversations enter neither ([[sub-dgram]]).
Every socket touch routes through `set_ref`/`set_mut` on `Slot.lo` (a handle is
set-specific; a wrong-set typed get panics). In the E2E single-stack config
(`lo == None`) the primary stack IS loopback.

**One packet at a time** (`Net::poll`, B-3k). The pass takes packets singly
(`poll_ingress_single`) and looks at the conversations after each that changed a
socket: datagrams leave smoltcp's buffer at once (`udp_take`), so the only queue
that can fill is the conversation's own, and a listener whose idle ear was just
taken gets a new one before the next SYN is looked at (`tcp_tend`). Then
`tcp_settle` records what became of each connection, egress runs up to
`EGRESS_STEPS` rounds, and the loopback stack goes through the same until it is
quiet, its packets having arrived when they are sent.

It takes `INGRESS_STEPS` (64) at most: frames that come as fast as they are taken
would leave no turn to a program or a timer. `Net.behind` says that some were left, or that
the `EGRESS_STEPS` rounds were not enough for what is to be sent, and the serve loop comes
back without waiting.

**A peer that takes no answers** (`Conn::unsent`, `held_up`). The 9P handles do not
wait. What a peer has no room for is kept, and until it is gone its `service` only sends
it, and the `poll_*` passes leave its held requests alone (they take
nothing from a socket for it either). So the peer costs one answer of memory, plus a
few bytes for each call that is handed to it meanwhile. Until 2026-12-23 `send_all`
waited in the kernel, in netd's only thread, for a peer that need not read: a Loom read
without a wait was enough to stop `/net`, DHCP and every timer.

**Whose turn it is** (`answer_held`, `service`). The held requests go before new ones:
a `service` that has sent the rest of the last answers returns, and the loop answers the
held ones first. The five passes take turns (`next_kind`): when one fills the peer's room
the next round begins with the one after it, and within a pass the oldest goes first, so a
held request is behind a bounded number of others. `has_request` tells the loop of a whole
request in `in_buf`, which no poll does. Host tests: `who_asks_without_end_holds_up_nobody`,
`every_kind_of_request_has_its_turn`, `a_request_that_is_here_is_not_forgotten`,
`reads_in_flight_keep_their_order`; the storm asks after every program now and then whether
each of its requests is answered or held.

**Frame handling.** `Conn::service` serves what is buffered,
reads once, assembles COMPLETE frames (header-checked; size outside
`[P9_HDR_LEN, msize]` or a full buffered msize with no frame = framing
violation → close), and dispatches; `Disp::Deferred` (the `defer` flag
set by a holding handler, cleared by dispatch) emits nothing;
handler build errors re-clear `out_buf` and emit `Rlerror(E_PROTO)`.
Tversion resets ALL session state (fids unref'd, accepts cancelled,
queries cancelled, every pending cleared, msize renegotiated
`min(theirs, SRV_MSIZE=32 KiB)`). `h_attach` rejects `afid != NOFID`
(no auth on the trusted transport) and a NOFID fid (net-2d F2);
`h_walk` rejects walking an opened fid, a NOFID newfid, an in-use
newfid; a partial walk binds nothing; first-component miss → ENOENT.
`h_getattr` fills the mode/uid/gid trio (the kernel's A-3 X-search
fails closed on an unfilled trio → the whole /net walk would be
DENIED) + size (`render_summary().len()` for the summary — its body is
a per-read Vec render, since a multi-connection table exceeds the
256-byte `Content` cap). The file type in the mode is what the kernel goes by
when a note comes during a read or a write (ARCHITECTURE 8.8.3): `data` is a
socket and `cs` and `dns` are character devices, where a wait may end;
everything else is a regular file, where it may not. `Net::mode` is the one
place that says so, and a listing's entry type is the same type.
`h_readdir` uses the ordinal resume cookie
(first entry 1, never 0) under `rreaddir_budget` (count ∧ msize minus
the 11-byte Rreaddir overhead — the net-2d F1 parity with `h_read`).

## Data structures

- `Slot { used, refs, proto, socket: Option<SocketHandle>, local, remote, err,
  tcp: Stream, icmp_ident, gen, lo, weft: Option<WeftFlow>, nonblock, headers,
  unsent }` × `MAX_SLOTS`. `Stream` is [[sub-netd-stream]]'s; a datagram
  conversation's state is in `Net.udp`, a [[sub-dgram]] `Table` under the same
  numbers, and `unsent` says what the network still owes it.
- `WeftFlow { ring_va, ring_size, share_id }` — netd's own mapping of
  the 256 KiB / 64-entry per-flow ring; at the last unref the share is taken
  back, if no guest claimed it, and the mapping detached (the
  ShareBoundedByFlow netd half; test `a_share_nobody_came_for_ends_with_its_flow`).
- `Net`: both stacks, the slots, `udp`, `listeners`, `retired`, `udp_leaving` (the
  sockets of closed conversations with datagrams still to send), the pending
  accepts, the DNS and DHCP sockets, `ifc: IfConfig`, the per-protocol counters.
- `Conn { handle, version_done, msize, fids: a map of at most MAX_FIDS,
  in_buf, out_buf, defer, queries: Vec<Query>, pending_reads,
  pending_writes, pending_ready, pending_connects, unsent, next_kind }`; `Fid { fid, path,
  opened }`.
- Buffers: `SRV_MSIZE=32 KiB` (Weft-0), TCP rx/tx 64 KiB (the window),
  UDP 4 KiB in and 24 KiB out of 16 datagrams, ICMP 4×2 KiB, `DATA_CHUNK=32 KiB` recv
  scratch (heap — a 32 KiB stack array would overflow netd's 256 KiB
  stack), `Content[256]` (net-4d F2; `push` min-clamps — truncate,
  never OOB), `DecName[10]`.
- Local ports nobody named come from 49152..=65535, from a random start, and only
  one that is free (`dgram::ports`).

## Concurrency

Single-threaded; the global `Net` + both socket sets are lockless by
construction. Three obligations a concurrency lift must re-establish
(each carries an in-code INVARIANT note from Weft-7 F4):

- The raw-pointer ring slices in `h_weftio`/`weft_recv_into_ring`: the
  VALUE safety (a vanished/shrunk ring yields Eof/E_INVAL, never OOB)
  holds unconditionally, but the mapping LIVENESS against a concurrent
  `slot_unref → t_burrow_detach` rests on the serve loop's
  synchronousness — a lift needs a per-slot guard keeping the ring
  mapped across the raw access.
- The deferred-reply no-lost-wakeup rests on serve-loop ordering
  ([[sub-netd-nic]] Concurrency; [[inv-i9]]'s userspace analog).
- `fid_set` refs the NEW slot before unref'ing the OLD, so a
  within-connection rebind never transits refs==0 (single-threaded
  today, but the ordering is what makes it lift-safe).

## Invariants enforced

- **[[inv-i9]] (userspace analog).** No held reply is silently lost or
  double-delivered: every park is re-observed each tick after
  `net.poll`; the net-4d F1 guards close the concurrent-read/re-write
  clobber; `Disp::Deferred` guarantees at most one reply per tag
  (either the inline build or the one delivery site).
- **Connection identity (the I-10/I-11 analog).** The last clunk is
  the only free path; a freed N is unnameable (the walk filter) and a
  re-minted slot cannot satisfy a stale pending (the number guard); a held
  fid pins its slot live.
- **Proto-dispatch completeness** — no typed smoltcp access without a
  matching discriminator (the panic = network-DoS class).
- **Fail-closed parsing.** Every dial/announce/mask/ndb/ctl parser is
  bounded + checked; malformed → the empty answer or an honest
  Rlerror, never a silent accept, never a panic (`parse_mask` rejects
  >32 so smoltcp's `Ipv4Cidr` assert is unreachable).
- **No address reaches smoltcp that would panic it** (`is_host`): it asserts that an
  interface address and a next hop are unicast, and netd is one process for the box.
  `ipifc` refuses others, a lease of one is refused and asked for anew (`is_ours`,
  [[sub-netd-nic]]), and a lease's router that is none is dropped (`is_gate`). Both also refuse the first and the last address of the
  network, which mean the network and everybody on it: no panic, but a machine nobody can
  answer. What packets could end the stack otherwise is patched in the crate
  (NET-DESIGN 14). Until 2026-12-25 `add 224.0.0.1 24` written to `/net/ipifc/0/ctl`, which
  anyone could write then, ended netd.
- **A count that is full stays full** (`opened` of each protocol): the device's programs are
  built with overflow checks, so the conversation after the 2^32nd ended netd.
- **The security trio** on every Rgetattr (A-3 X-search compatibility).

## Error paths

- Handlers: unknown fid `E_BADF`; opened-fid walk / unopened read /
  re-open `E_PROTO`; dir Tread `E_ISDIR`; non-dir Treaddir `E_NOTDIR`;
  full tables `E_NOMEM` (clone-mint ENFILE-class, fid table, pending
  tables); a listen on what does not listen `E_INVAL`; malformed ctl/ipifc verbs
  `E_INVAL`; unsupported verbs/ops `E_OPNOTSUPP`/`E_NOSYS`; a request that would
  wait, with `P9_DATA_NOWAIT` or `nonblock`, `E_AGAIN`; a failed dial's `data`
  open, held or not, the dial's errno. What a verb, a read and a write of `data`
  refuse in each state: NET-DESIGN 3.5 and 3.6, whose tables are the contract.
- cs/dns: no such name, or no name → the EMPTY answer (0-byte read), by design
  not an error; nobody who could say → the read's errno.
- A reply write that fails, except for want of room, marks the Conn's peer gone: srvconn
  answers EPIPE once the peer hung up. Its later replies are dropped and its
  requests still run, as Plan 9's lib9p serves each request it read before EOF
  (vote M58, 2026-12-01); the serve loop tears the Conn down when its read finds
  the end. Only a reply that cannot be built condemns the Conn at once.
- The serve loop marks the peer gone as soon as it sees the hang-up (POLLHUP or
  POLLERR), before the next pass's accepts (`Conn::hung_up`): the Conn's held
  listen opens are cancelled, and a listen open in its backlog is answered at once
  (`E_IO`, dropped), so no inbound call goes to a peer that cannot take it (vote
  M63). A peer that hangs up between one pass's poll and the next pass's accepts
  can still be handed one call, as before M58. No host test reaches it: netd is a
  binary whose I/O is raw syscalls.

## Performance

- One `data` Tread/Twrite moves up to a full 32 KiB msize payload
  (Weft-0 lifted 4→32 KiB payload + 64 KiB TCP window; the ring cap
  binds the ceiling at 32 KiB). The weft path moves large payloads
  in-place through the shared ring (zero 9P-body copy) — data-move ~2×
  fewer ops than byte-copy at equal per-op cost (#290 measurement).
- `/net/summary` re-renders per Tread (O(slots)); the per-protocol
  stats are O(1) counters.
- The ndb lookup is O(file) per query with no heap; DNS answers are
  bounded by smoltcp's ~10 s retransmit timeout (a held cs/dns read is
  bounded, never infinite).

## Prosecution

On any change, prosecute (the standing list, accreted across
net-2d/3d/4d/8d/weft-7):

- **Proto-dispatch completeness**: every `get::<T>`/`get_mut::<T>`
  reached only via a matching `slot_proto` dispatch or TCP-only by
  construction (enumerate; a miss is a remote panic → network DoS).
- **The pending lifecycle**: every engine cancelled at all FOUR sites
  (clunk/teardown/Tversion/Tflush); exactly one reply per held tag; no
  stray frame on the Deferred path; the number+proto guard intact; the
  listener's slot and number untouched by an accept.
- **Refcount balance**: `fid_set` ref-new-before-unref-old;
  `slot_unref` the only free; `free_orphan_mint`/`discard_accept` only
  on refs==0; `clone_rollback` uncounts; the accept moves the count
  N→M without transiting 0.
- **The DNS single-completion**: the handle nulled on every result
  arm; cancel only while pending; the F1 guards (second-read empty,
  re-write reject) intact.
- **The set routing**: every slot-keyed socket touch through
  `set_ref`/`set_mut`; direct `self.sockets` only for the DNS/DHCP
  sockets, the ICMP mint and the datagram sockets, which are the NIC's only.
- **Weft windows**: `[off, off+len)` re-bounded against netd's own
  geometry before any raw slice; the single-threadedness INVARIANT
  notes stay with the raw sites.
- **Fail-ordering of the parsers** + the getattr trio + the QTPOLL bit
  riding every qid path (`qid_of` stays the single builder).
- **The offset's marks**: every read and write arm of `data` takes its `DataAsk`
  along into its pending record, and every combination `ninep` lets through means
  something for every protocol or is refused.
- **A held write**: the order of one conversation's writes, the count of a partly
  taken one, and that no path answers a held write twice (its body is the
  server's own copy).

## Seams

- [[seam-56-netd-cancelled-tag]] — cancelled parked reads drop their
  held tag without a terminal reply (clunk/Tversion paths; the Tflush
  path is correct). The fix is netd-side Rlerror-on-cancel.
- [[seam-netd-host-tests]] — closed by B-3k: `tools/host-tests/netd` builds
  the server for the host.
- netd neither fragments nor reassembles IP: a datagram over the network is at
  most the MTU less 28 bytes (1,472), and an ICMP port-unreachable from the
  network is not told to the conversation. Per-protocol ndb services.
- Names: only the lease's first resolver is asked, nothing is cached, and there
  is no `ptr` and no `aaaa`.
- Weft #289 (a transient `SYS_WEFT_MAP` failure pins a flow byte-copy
  — the consumed-id idempotence: netd is not told whether a share was mapped, and
  one ring may have one mapping, so it does not share it again) — carried here until
  the weft sweep mints its own note. The same flow is left when its asker dies before
  the answer comes: the kernel gives that share back.

## Caveats

- **Cross-session liveness** (net-2d SF4): any session that can name
  `/net/<proto>/N` holds it live — the Plan 9 shared-namespace model
  bounded by MAX_SLOTS and the I-1 firewall.
- **The announce-fd idiom** (net-3d SA-3): a completed accept moves the listen
  fid onto M, so once the ctl fid is clunked as well N has no owner and stops
  listening. Whoever listens keeps a fid on N — semantically the Plan 9 contract.
- **Treaddir cross-call coherency** (net-2d F4): a slot freed between
  paginated reads renumbers the ordinals; no stale resolution (the
  walk filter re-validates), a dir-read atomicity snapshot is v1.x.
- **The dns `queries` Vec** is a bounded reused high-water
  (≤ MAX_CONNS×MAX_FIDS entries), not a leak (net-4d F3).
- **An echo request goes whole or is refused** (`E_MSGSIZE`: over the link's packet, or
  2 KiB on loopback), before a packet is made of it: through a mapped ring one write
  brings up to 255 KiB, more than smoltcp's checksum can add up in 32 bits, and that
  overflow was the end of netd. On loopback the conversation hears its own request beside
  the answer, so its receive buffer holds twice what it sends; a non-EchoReply consumed while
  waiting reads as WouldBlock (keep waiting). The client-side consequence
  is `ping`'s seam #256: an ICMP *error* (Destination Unreachable) that
  quotes our ident also makes the socket readable, so a `recv` that
  assumes the first readiness edge is the EchoReply consumes the error and
  waits for a reply that may never come — bounded only by the client's 1 s
  poll deadline. The v1.x fix is a per-`recv` deadline (composing the
  net-8d F2 lever).
- An ICMP ident wrap collision (65536 clones/boot) mis-delivers a ping
  reply, never panics (net-3d F3).
- The `h_lopen` open FLAGS are ignored (`let _ = a.flags`) — no
  O_TRUNC/append semantics exist on this tree.

## Provenance

The net-2b-2→2c skeleton-to-live arc
([[chg-2026-06-17-net2-netd-birth]]), the server side + UDP/ICMP
([[chg-2026-06-17-net3-server-side]]), the resolver + config surface
([[chg-2026-06-18-net4-cs-dns-ipifc]]), blocking reads
([[chg-2026-06-18-net6a-blocking-reads]]), the ready file (netd half of
[[chg-2026-06-18-net6b-poll-bridge]]), the summary
([[chg-2026-06-19-net7b-summary]]), the resident lo + #239 + #257
([[chg-2026-06-19-net8-resident-lo]]), the weft drive
([[chg-2026-06-20-weft6b-netd-drive]], [[chg-2026-06-20-weft0-payload-lift]],
[[chg-2026-06-20-weft6c2-readiness-edge]]), #293
([[chg-2026-06-21-netd-293-connect-sweep]]), the go-net local fix
([[chg-2026-06-23-gonet3c-net-over-net]]), nonblock
([[chg-2026-07-22-52-nonblock]]). Prosecuted by [[adt-net2d-r1]],
[[adt-net3d-r1]]→[[adt-net3d-r2]] (the F1 strand class),
[[adt-net4d-r1]]→[[adt-net4d-r2]] (the deferred-overwrite class),
[[adt-net8d-r1]] (the dual-stack routing), [[adt-weft7-r1]] (the ring
sites), [[adt-294-r1]] (the ready-fd clunk verification). The
do-not-re-report preamble: [[view-closed-sub-netd-server]].
[[chg-2026-08-16-seven-small-surfaces]] adds the phenotype poll
translator's readiness substitution and its per-call open.
[[chg-2026-09-06-net-utils-absorb]] folds two client-facing atoms absorbed from
docs/reference/124: the `/net/cs` 0-service resolve footgun (a client resolving
IP-only must still pass a non-zero service) into the resolver mechanism, and the
`ping` seam #256 (an ICMP-error recv fooled into waiting out its poll) named on
the existing ICMP caveat.

## Tests

**On the host** (`tools/host-tests/netd`, run by `tools/test-host-boundaries.sh`):
the whole server compiled against a stand-in for the kernel's calls, driven
through real 9P frames, with a second smoltcp stack as the network; and the C
library's socket layer linked against the same server, so a BSD call is followed
from its first line to netd's table. `tools/test-netd-faults.py` plants faults in
the server, in the C library and in the datagram crate, and wants each seen.

In the guest: the [[sub-netd-nic]] battery
drives THIS module's real methods (`loopback_e2e`/`echo_e2e`/
`lo_establish_pair` drive clone/announce/connect/`poll_accepts`/
`tcp_accept`; `recv_blocking_e2e`/`ready_e2e` drive
`data_recv_outcome`/`check_ready`; `dns_defer_guard_selftest` is the
net-4d F1 regression — fails on pre-fix code by construction;
`dns_loopback_e2e` drives the real resolver methods against a mock :53
responder; `proto_selftest` is the parser battery incl. ndb;
`connect_sweep_selftest` the #293 disposal; `resident_lo_selftest` the
migration). `resident_lo_selftest`'s close-retirement legs
(`close_retirement_legs`: unread-send / unread-arrival / queued-send /
weft-map / last-owner / weft-not-detached / reuse-clone / reuse-identity /
close-lost-data) changed one oracle at B-1a' (2026-09-23): "the Weft ring was
detached" used to be a SECOND `t_burrow_detach` of the ring's page being
refused, and the range detach inverts that -- an empty range answers 0, so a
second detach cannot tell gone from there. The leg now asks
`t_burrow_protect(va, 4096, T_BURROW_PROT_READ | T_BURROW_PROT_WRITE, 0) ==
-12`: a protect looks the range up and answers ENOMEM for a hole and 0 for a live RW ring (a no-op
reprotect), so it discriminates where the detach no longer can
([[sub-kernel-syscall-abi]]). It asks RW, not R: the first form asked R, which
a live eager RW ring ADMITS as a lowering, so the oracle's failure path
mutated the ring it was only meant to inspect (the B-1a' round-1 audit's F6).
It stays blind to VA reuse, as the old oracle was.

`dial_verdict_selftest` drives the REAL handlers. A Tlopen goes through `h_lopen`
and its reply is parsed. A held open is answered by the real `poll_connects`,
whose Rlerror lands in a pipe that is the test Conn's handle. It has seven legs,
all of which run:
- never-dialed → Rlopen;
- refused with the RST first → `h_lopen` ECONNREFUSED, fid left unopened;
- held then refused → ECONNREFUSED;
- held then swept → ETIMEDOUT;
- swept then opened → ETIMEDOUT;
- established → Rlopen;
- established and then reset → Rlopen.

`tools/test.sh` fails the boot once netd is up if netd prints any FAIL line, never
serves, or omits the dial-verdict PASS line. Before 2026-09-24 no gate read these
verdicts. Consumer-side: joey's per-chunk PROBE lines, the net-echo
over-the-mount TCP/TLS/weft E2Es, the go-net Stage-3c listen/dial
round-trip (the regression for the announce-`local` fix).

## MAX_FIDS is derived from MAX_SLOTS (2026-09-29, NP-5)

`MAX_FIDS` was 32 per Conn, and the whole box reaches `/net` over one kernel
session, so that one table serves every Proc. It is `MAX_SLOTS * 4`: 64 then,
1024 since B-3k made the slots 256. A pouch socket holds one fid, its `data`,
since patch 0080; before that it held three (its ctl, data and ready fds, shared by every
Proc that inherits them); a vivarium socket holds one ctl-or-data fid, shared
the same way, plus one `ready` fid per Proc that polls it (the kernel caches one
per connection per Proc, shared by the socket's dups, [[sub-kernel-vivarium]]);
and the fourth per slot covers the walks and short-lived opens in flight -- so
the slot table binds first while at most two Procs polled each socket. The table
is a pool, not a per-client quota: one Proc holding many `/net` files can still
fill it, and nothing in netd bounds a client's share (queued in OPEN-BUGS). At
32, sixteen polled vivarium sockets would have
needed 33 fids with the attach root, and eleven polled pouch sockets already
filled it, so the fid table ran out before the slot table it was meant to sit
behind. A full table still answers a Twalk `E_NOMEM`. The bounds that hang off
`MAX_FIDS` (the pending-read, pending-ready, pending-connect and pending-Weft
queues, and the dns `queries` high-water) scale with it.
