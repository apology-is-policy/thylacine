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
updated: 2026-12-25
---
## Purpose

The `/net` 9P2000.L server: the Plan 9 dial surface (`clone` → ctl
verbs → `data`) over a refcounted connection table that owns the
smoltcp sockets, plus the resolver front door (`/net/cs`, `/net/dns`,
the compiled-in ndb), interface config (`/net/ipifc`, `/net/ndb`),
observability (`stats`, `/net/summary`), the readiness file (`ready` —
the dev9p.poll bridge's server half), and the weft zero-copy drive
(`Tweft`/`Tweftio`). Its signature mechanism is the **deferred 9P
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
name /net can dial" is intended. `FK_LISTEN` reports FILE_RW (**#239**:
the accept opens `listen` ORDWR because its fid is REBOUND onto the
accepted connection's rw ctl; an RO mode fails the kernel's A-3
perm_check before the Tlopen ever arrives — latent until the first
over-the-mount accept because the direct-method E2Es bypass perm_check).

**The clone idiom.** Opening `clone` MINTS connection N and rebinds the
opened fid onto `N/ctl` (the kernel dev9p client accepts the differing
Rlopen qid); reading ctl yields N. A connection is refcounted by the
fids naming its subtree; the LAST clunk frees N and detaches its Weft mapping.
An established/closing TCP socket transfers to private retirement metadata,
carrying only its handle, NIC/loopback stack identity and a 30-second absolute
deadline. The serve loop discards abandoned RX, drives queued TX/FIN and
TIME-WAIT, then removes Closed sockets. Expiry aborts/removes and increments
`close-timeouts`; it never counts as delivery proof. At most 64 TCP transports
(public plus retiring) and 16 public slots exist. Clone and accept replacement
check admission before allocating. Metadata is preallocated; public slot reuse
cannot reach an old transport. TCP loopback migration moves the existing socket.
`stats` distinguishes `active`, `transports`, `retiring`, `close-timeouts` and
`timewait-yielded`.

**A peer that owes an answer is asked for it** (`ask_what_is_owed`, before every pass, for
slots and retirees). A window that was closed is opened by one packet, and smoltcp sends no
zero-window probe: with that packet lost, neither side ever spoke again and an upload stood
still for good. While bytes of ours wait for the peer, the socket has a keep-alive of 10 s
(`PROBE`), and none else, so an idle conversation costs no packet. A FIN needs no room and
is sent until it is answered. There is no limit
to the asking yet: how long a silent peer is kept is the socket branch's.

**A TIME-WAIT retiree yields to admission; nothing else does**
([[dec-2026-09-21-timewait-yields-to-admission]]). Both admission paths go
through `tcp_admit`: below the bound it is a plain yes; AT the bound it releases
the oldest retiree whose state is TIME-WAIT (removed without an abort, so no RST)
and says yes; with none, it says no and the caller refuses with ENOMEM as before.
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
unread RX, FIN, same-number/new-generation reuse, immediate Weft detach and
normal TIME-WAIT reaping. A separate bound control verifies both admission
paths, retained queued bytes, capacity recovery, exact expiry and handshake
close. These are real smoltcp sockets, with isolated test clock advancement.

**ctl verbs** (`ctl_write`): `connect a.b.c.d!port` (ICMP: a bare IPv4;
TCP active-open + the #293 deadline arm; UDP ephemeral-bind + record
remote; ICMP record target) · `hangup` (TCP FIN / UDP unbind / ICMP
no-op) · `announce *!port | ip!port` (TCP only → LISTEN; records
`listen_ep` for re-arm + `local` for the Plan 9 read-local-after-listen
sequence — the go-net fix) · `nonblock [0|1]` (**#52**: an
empty-but-open `data` read answers `E_AGAIN` instead of parking — the
try-and-EAGAIN nonblocking primitive that never touches the readiness
bridge, chosen because the poll-before-read alternative churned the
shared session's tag pool to exhaustion) · anything else `E_OPNOTSUPP`,
honestly.

**A write to `data`** (`data_put`; a `Tweftio` TX too) answers the count that the socket
took. 0 is a full window, and the writer waits for POLLOUT on `ready`. A TCP connection
that sends no more (`slot_is_mute`: Closed, FinWait1/2, Closing, LastAck, TimeWait) is
`E_PIPE`, so a writer that was told it may write is not told 0 for ever. Until 2026-12-24
both were 0. A connection still connecting, one with no socket and a listener answer 0.
A datagram longer than one packet holds is `E_INVAL` (Caveats).
Witness: `ready_legs` legs 2 and 4.

**The `ready` file** (net-6b; the SAMPLE/ARM split,
[[dec-2026-09-28-poll-sample-arm-split]]): a read carries the requested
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
`qid_of` marks it
`P9_QTPOLL` — the central qid builder (walk/lopen/getattr all route
through it) so the kernel's cached qid always carries the bit; only a
QTPOLL file is ever probed by the kernel bridge.

**The fd that gets polled is not the fd that gets read**, and the Linux
phenotype's poll translator is where that becomes visible. A socket's
descriptor names the `data` file — an *ordinary* remote file, which the
9P device reports as **always ready**: correct for a file, useless for a
socket. So the translation is entirely a descriptor substitution: open
the sibling `ready`, poll **that**, and put the caller's own descriptor
number back in the result.

**The readiness split is not an implementation detail of this server; it
is a fact every consumer has to model.** A layer that polls the obvious
descriptor gets a permanently-ready answer and a busy loop, and nothing
reports an error.

**And the caching decision differs between the two consumers for a reason
that does not transfer.** The ported-libc boundary caches the readiness
descriptor; the kernel translator opens it **per call**. Caching there
would place a descriptor the guest never asked for into **the guest's own
number space** — where the guest can close it, leaving a cached number
naming whatever was allocated next, and where it violates the
lowest-available-descriptor guarantee. In the ported libc that hazard is
absent, because there the readiness descriptor **is** a guest descriptor
its own library opened.

Same optimization, sound in one layer and unsound in the other, and the
discriminator is *who owns the number space* — not anything visible at
the call site.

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

**qid encoding.** Static nodes occupy `[0, 19)`; a connection node is
`CONN_FLAG(bit 40) | proto<<32 | N<<8 | filekind` — one stable qid per
node, and a walk resolves a connection qid ONLY while its slot is live
and of the matching proto (`walk_child` filters numeric names per
protocol dir), so a stale or forged connection qid is unreachable.

**The slot pool.** One shared `slots: [Slot; MAX_SLOTS=16]` array
serves all three protocols; `Slot.proto` is the discriminator every
typed smoltcp access (`get::<tcp::Socket>` vs udp vs icmp) dispatches
on — a mismatched typed get PANICS in smoltcp, and a netd panic is a
whole-network DoS ([[haz-driver-panic-dos]]), so proto-dispatch
completeness is the standing memory-safety obligation (all typed-get
sites enumerated + matched at net-3d/net-4d). Mint sites: `tcp_clone` /
`udp_clone` (reserve the socket at clone — the ALLOCATED state) /
`icmp_clone` (bind the rotating Echo ident BEFORE `sockets.add`, so a
bind failure leaks nothing) / `accept_swap`. `clone_rollback` undoes a
mint whose Rlopen build failed (unref + uncount `opened`).

**The mint-generation guard (net-3d F1).** Every mint stamps
`Slot.gen` from a monotonic `next_gen()` (never 0 — 0 marks a free
slot); a deferred accept records its listener's gen, and `poll_accepts`
drops any pending whose slot is no longer the SAME live TCP slot
(proto arm: no typed-get panic on a cross-proto re-mint; gen arm: no
same-proto re-mint confusion). The listener KEEPS its gen across the
`accept_swap` re-arm — required so a sibling pending on the same N is
not falsely dropped. Four complementary layers close the F1 strand
class: the gen+proto guard, `cancel_accept_fid` on clunk, the
FK_LISTEN busy-mark (`opened=true` blocks walk-from/double-defer while
`complete_accept`'s rebind deliberately ignores `opened`), and the
teardown/Tversion `cancel_accepts_for_conn`.

**The five deferred-reply engines** (+ the cs/dns deferred read):

| pending | parked when | delivered by | reply |
|---|---|---|---|
| `PendingAccept` | `open(listen)` on an ANNOUNCED slot | `poll_accepts` → `accept_swap` mints M (taking N's established socket; N re-armed listening) → `complete_accept` rebinds the fid onto M/ctl | held Rlopen |
| `PendingRead` | `data` Tread, rx empty but open (blocking mode) | `poll_data` re-attempts the dequeue | held Rread (bytes; 0 on EOF) |
| `PendingReady` | `ready` Tread, mask unsatisfied | `poll_ready` re-runs `check_ready` | held Rread (revents u32) |
| `PendingConnect` | `data` Tlopen while the TCP handshake is in flight (**#257** — an immediate Rlopen let clients write into a SynSent socket; loopback's ~0 RTT masked it) | `poll_connects`: ESTABLISHED → Rlopen; failed → the slot's `dial_failure` ecode (`E_CONNREFUSED` for a RST, `E_TIMEDOUT` for a deadline drop); its own deadline → abort + `E_TIMEDOUT` | held Rlopen / Rlerror |
| `PendingWeftRead` | `Tweftio(READ)`, rx empty but open | `poll_weftio` recvs in place into the ring | held Rweftio (count) |
| `Query.deferred` | cs/dns Tread while the DNS query is in flight | `poll_dns` | held Rread (the formatted answer) |

Each engine is bounded (`MAX_PENDING_ACCEPTS=16`; the others by
`MAX_FIDS` per Conn — the #65 floor; 64 since NP-5, derived below) and carries the SAME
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
seeded from the lease's resolver; no resolver → the empty answer, fail
closed fast). An unresolvable/malformed dial fills the EMPTY answer —
the Plan 9 "no reachable path" signal, never an error frame. The
smoltcp query lifetime is the central hazard: `get_query_result` FREES
the slot on a result and PANICS on a freed slot, so the handle lives
in exactly one place (`Query.query`), is nulled the instant a result
is observed, and `dns_cancel` runs only on a still-pending handle —
the single-completion discipline (net-4d, verified against smoltcp
source). The net-4d F1 guards keep the single `deferred` slot sound
against concurrent multiplexed reads: a second read on a deferred fid
gets an empty Rread (the first keeps its answer) and a re-write while
deferred is rejected `E_PROTO`.

A client-facing footgun falls out of the numeric-first resolution order: a
resolve issued for the IP only must still pass a **non-zero service**, because a
`0` service is not special-cased — it falls through to an ndb lookup of the
literal `"0"` and misses. The native `net::resolve` front door and the tools
built on it (`nslookup`, `ping`) pass a valid numeric service (80) even when the
port is immaterial, precisely to stay on the numeric path.

**The #293 connect bound.** `tcp_connect` arms
`connect_deadline_ms = now + 15 s`; `sweep_stale_connects` (every
tick) DROPS a slot still handshaking past it — `tcp_drop_stuck_connect`
REMOVES the socket from the set rather than `abort()` (an abort makes
smoltcp send a RST, which to an UNREACHABLE peer needs the same
unresolved neighbor, so the socket re-ARPs forever; smoltcp's single
GLOBAL ARP rate-limit then starves every other lookup once its cache
entry expires — the live bug: the M6 boot probe's abandoned dial killed
DNS at the 60 s neighbor expiry). The slot stays allocated while fids
ref it; `err` is set so `check_ready` reports POLLERR (completing a
stranded readiness probe); `slot_unref` later finds `socket == None` —
no double-remove. This bounds EVERY outbound connect, not only the
deferred-open path.

**A caller that falls silent halfway** holds the listener's one socket, and nobody else is
heard meanwhile: one SYN from an address nobody has closed a port for good. The same sweep
gives such a caller `HALF_OPEN_MS` (5 s, in which our answer goes out six times) and then
listens anew (`sweep_silent_caller`). The time is the caller's (`Slot.caller`), because one
can go and the next come between two sweeps. A `hangup` ends the announcement, so that a
dial on the same conversation has a dial's deadline. An established call that waits for its accept is not
half open, however long it waits. One that its caller resets before anybody took it leaves the
socket Closed, and the sweep listens anew at once: until 2026-12-25 one connection and one reset,
as a port scan sends them, closed the port until the server announced it again.

**The dial verdict (2026-09-24).** `Slot.dial` records how an outbound dial
ended: `None`, `InFlight`, `Refused` or `TimedOut`. The socket cannot say this
itself: a RST leaves it Closed, a #293 drop leaves no socket, and a slot that
never dialed also reads Failed.

The transitions:
- `tcp_connect` sets `InFlight`.
- The sweep sets `None` on ESTABLISHED, and `Refused` on Failed while still
  `InFlight`.
- `tcp_drop_stuck_connect` and `tcp_abort_connect` set `TimedOut`.

`data_open_verdict` is the answer `h_lopen` gives a `data` open:
- Pending → Hold.
- Failed, with a failed dial → `Refuse(dial_failure)`: `E_CONNREFUSED` for
  `InFlight`/`Refused`, `E_TIMEDOUT` for `TimedOut`.
- Failed with `Dial::None`, and everything else → Open.

`poll_connects`' Failed arm answers the same `dial_failure` ecode. So a failed
dial gets one answer whether its RST landed before the client's Tlopen or while
the open was held.

A `hangup` on an `InFlight` dial resets it to `None`: the client ended its own
dial, which is no refusal.

One window remains. `dial` leaves `InFlight` only when the sweep observes the
slot, and the sweep runs once per serve-loop pass. So a peer that completes the
handshake and resets before the next sweep reads as `Refused`.

Two bugs came from this missing record:
- Before it, only Pending was held, so a RST that beat the Tlopen got a LIVE
  Rlopen on a dead connection. A refused connect then "succeeded" on whichever
  side of that race it fell (haul, and pouch's `connect()`, which reads the data
  open as the verdict).
- Separately, the sweep runs before `poll_connects` each tick and fires on the
  SLOT's deadline, which is never later than the held open's. So a dial nobody
  answered reached `poll_connects` as Failed and was reported `E_CONNREFUSED`.
  The held open's own `E_TIMEDOUT` arm is now rarely reached. Two things still
  reach it: the two deadline reads straddling a millisecond, and a slot deadline
  re-armed by a hangup plus a re-connect.

A never-dialed, listening or accepted slot keeps the old answer (Open).

**The resident loopback routing (net-8a).** `Net.lo:
Option<LoStack>` is a second, isolated smoltcp stack (own `Loopback`
device + iface + set, 127.0.0.1/8) — isolation is load-bearing: a lo
address sharing the NIC set mis-routes (the NIC default route steals
127.x egress; proven from smoltcp source at net-3d). Every dial and
announce puts the slot's socket on the stack its address belongs to
(`on_stack`), in either direction: a 127.x one on the loopback, any other
on the card. A TCP socket is moved only while it is not open (Closed, or in
TIME-WAIT, which a dial ends on one stack too), and otherwise the verb is
refused ("connect rejected", "announce rejected") and nothing moves. One that
dials is no listener any more, whatever becomes of its call.
A UDP socket keeps its port and leaves what it had queued, both ways; an ICMP
one is made anew under the same identifier. Every subsequent socket touch
routes through `set_ref`/`set_mut` on `Slot.lo` (a handle is
set-specific; a wrong-set typed get panics). A `*` announce stays
NIC-only (the wildcard-spans-both refinement is v1.x). In the
E2E single-stack config (`lo == None`, the primary stack IS loopback)
`on_stack` no-ops true, keeping the audited paths byte-identical.

**Frame handling.** `Conn::service` reads once per readable event,
assembles COMPLETE frames (header-checked; size outside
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
256-byte `Content` cap). `h_readdir` uses the ordinal resume cookie
(first entry 1, never 0) under `rreaddir_budget` (count ∧ msize minus
the 11-byte Rreaddir overhead — the net-2d F1 parity with `h_read`).

## Data structures

- `Slot { used, refs, proto, socket: Option<SocketHandle>, local,
  remote, err, listen_ep, icmp_ident, gen, lo, weft:
  Option<WeftFlow>, connect_deadline_ms, nonblock }` × `MAX_SLOTS=16`.
- `WeftFlow { ring_va, ring_size, share_id }` — netd's own mapping of
  the 256 KiB / 64-entry per-flow ring; detached at the last unref
  (the ShareBoundedByFlow netd half).
- `Net { iface, sockets, base, next_local_port, slots, per-proto
  active/opened counters, next_icmp_ident, icmp_seq, mint_seq,
  pending: Vec<PendingAccept>, dns: Option<SocketHandle>, dhcp:
  Option<SocketHandle>, ifc: IfConfig, lo: Option<LoStack> }`.
- `Conn { handle, version_done, msize, fids: [Option<Fid>; MAX_FIDS],
  in_buf, out_buf, defer, queries: Vec<Query>, pending_reads,
  pending_ready, pending_connects, pending_weftio }`; `Fid { fid, path,
  opened }`.
- Buffers: `SRV_MSIZE=32 KiB` (Weft-0), TCP rx/tx 64 KiB (the window),
  UDP 8×4 KiB + metadata, ICMP 4×2 KiB, `DATA_CHUNK=32 KiB` recv
  scratch (heap — a 32 KiB stack array would overflow netd's 256 KiB
  stack), `Content[256]` (net-4d F2; `push` min-clamps — truncate,
  never OOB), `DecName[10]`.
- Ephemeral ports rotate 49152..=65535 (peek-then-commit — a rejected
  connect burns no port; liveness-unchecked, the documented v1.x
  refinement, like the ICMP ident rotation).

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
  re-minted N cannot satisfy a stale pending (the gen guard); a held
  fid pins its slot live.
- **Proto-dispatch completeness** — no typed smoltcp access without a
  matching discriminator (the panic = network-DoS class).
- **Fail-closed parsing.** Every dial/announce/mask/ndb/ctl parser is
  bounded + checked; malformed → the empty answer or an honest
  Rlerror, never a silent accept, never a panic (`parse_mask` rejects
  >32 so smoltcp's `Ipv4Cidr` assert is unreachable).
- **No address reaches smoltcp that would panic it** (`is_host`): it asserts that an
  interface address and a next hop are unicast, and netd is one process for the box.
  `ipifc` refuses others, a lease of one is no lease (`is_ours`), and a lease's router that
  is none is dropped (`is_gate`). Both also refuse the first and the last address of the
  network, which mean the network and everybody on it: no panic, but a machine nobody can
  answer. What packets could end the stack otherwise is patched in the crate
  (NET-DESIGN 14). Until 2026-12-25 `add 224.0.0.1 24` written to `/net/ipifc/0/ctl`, which
  anyone may write, ended netd.
- **A count that is full stays full** (`opened` of each protocol): the device's programs are
  built with overflow checks, so the conversation after the 2^32nd ended netd.
- **The security trio** on every Rgetattr (A-3 X-search compatibility).

## Error paths

- Handlers: unknown fid `E_BADF`; opened-fid walk / unopened read /
  re-open `E_PROTO`; dir Tread `E_ISDIR`; non-dir Treaddir `E_NOTDIR`;
  full tables `E_NOMEM` (clone-mint ENFILE-class, fid table, pending
  tables); unannounced listen `E_INVAL`; malformed ctl/ipifc verbs
  `E_INVAL`; unsupported verbs/ops `E_OPNOTSUPP`/`E_NOSYS`; nonblock
  empty read `E_AGAIN` (#52); a failed dial's `data` open, held or not,
  `E_CONNREFUSED` (RST) / `E_TIMEDOUT` (deadline) via `data_open_verdict`
  (#257 + 2026-09-24).
- cs/dns: unresolvable → the EMPTY answer (0-byte read), by design not
  an error.
- A reply write failure (inline or held) marks the Conn's peer gone: srvconn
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
  stray frame on the Deferred path; the gen+proto guard intact; the
  listener's gen preserved across re-arm.
- **Refcount balance**: `fid_set` ref-new-before-unref-old;
  `slot_unref` the only free; `free_orphan_mint`/`discard_accept` only
  on refs==0; `clone_rollback` uncounts; the accept moves the count
  N→M without transiting 0.
- **The DNS single-completion**: the handle nulled on every result
  arm; cancel only while pending; the F1 guards (second-read empty,
  re-write reject) intact.
- **The set routing**: every slot-keyed socket touch through
  `set_ref`/`set_mut`; direct `self.sockets` only for the DNS/DHCP
  sockets and the clone mints; `stack_set` for `on_stack` and the retired.
- **Weft windows**: `[off, off+len)` re-bounded against netd's own
  geometry before any raw slice; the single-threadedness INVARIANT
  notes stay with the raw sites.
- **Fail-ordering of the parsers** + the getattr trio + the QTPOLL bit
  riding every qid path (`qid_of` stays the single builder).
- **#293**: the sweep must DROP (remove), never abort; the deadline
  disarms on every resolution arm.
- **The dial verdict**: every `Slot` literal starts `Dial::None` (a reused
  index must not inherit a verdict). Attack a slot that sits Failed with
  `InFlight` between two sweeps, a second `connect` on a failed slot, and an
  established-then-reset dial.

## Seams

- [[seam-56-netd-cancelled-tag]] — cancelled parked reads drop their
  held tag without a terminal reply (clunk/Tversion paths; the Tflush
  path is correct). The fix is netd-side Rlerror-on-cancel.
- [[seam-220-netd-listener-poll]] — `check_ready`'s POLLIN cannot report
  accept-readiness on a LISTEN socket (readable = can_recv or
  terminal-recv states only), so poll(listener) never wakes on a
  pending call; the blocking `open(listen)` is the working path.
- Backlog-of-1: a second SYN arriving before the accept re-arms the
  listener is RST'd (documented; a real backlog is a net-8-era note).
- The wildcard announce not spanning loopback; the UDP
  receive-from-any (bind without remote); large-datagram truncation
  (`Err(Truncated)` → an empty read); per-proto ndb services — all
  recorded v1.x refinements.
- Weft #289 (a transient `SYS_WEFT_MAP` failure pins a flow byte-copy
  — the consumed-id idempotence; the kernel-side `SYS_WEFT_UNSHARE` GC
  is the fix) — carried here until the weft sweep mints its own note.

## Caveats

- **Cross-session liveness** (net-2d SF4): any session that can name
  `/net/<proto>/N` holds it live — the Plan 9 shared-namespace model
  bounded by MAX_SLOTS and the I-1 firewall.
- **The announce-fd idiom** (net-3d SA-3): clunking the announce/ctl
  fid keeping only `listen` means a completed accept (which moves the
  listen fid onto M) unrefs N to 0 — the re-armed listener frees. The
  announce fd must stay open to keep listening; semantically the
  Plan 9 contract.
- **Treaddir cross-call coherency** (net-2d F4): a slot freed between
  paginated reads renumbers the ordinals; no stale resolution (the
  walk filter re-validates), a dir-read atomicity snapshot is v1.x.
- **The dns `queries` Vec** is a bounded reused high-water
  (≤ MAX_CONNS×MAX_FIDS), not a leak (net-4d F3).
- **A datagram goes whole or not at all** (`datagram_most`: what the socket's buffer and,
  over the card, the link's MTU hold): a longer one is refused with `E_INVAL` before a
  packet is made of it. netd sends nothing in pieces, so a UDP datagram over the MTU was told
  as sent and never left; and a mapped ring brings up to 255 KiB in one write, more than
  smoltcp's checksum can add up in 32 bits, which ended netd.
- On loopback an echo conversation hears its own request beside the answer, so its receive
  buffer holds twice what it sends. A non-EchoReply consumed while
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

**On the host** (`tools/host-tests/netd`, run by `tools/test-rust.sh`): the whole server
compiled against a stand-in for the kernel's calls, its `Net` driven directly, with frames
made by hand or a second smoltcp stack at the other end of the cable. There is a test for
each way the network or a program could end netd or keep it busy, and
`nothing_that_comes_ends_the_machine` sends 30,000 frames a stranger might (`NETD_FRAMES`,
`NETD_SEED`). The 9P half is not driven there.

In the guest: the [[sub-netd-nic]] battery
drives THIS module's real methods (`loopback_e2e`/`echo_e2e`/
`lo_establish_pair` drive clone/announce/connect/`poll_accepts`/
`accept_swap`; `recv_blocking_e2e`/`ready_e2e` drive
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
- established, swept and then reset → Rlopen (the sweep's Ready → `None`).

`tools/test.sh` fails the boot once netd is up if netd prints any FAIL line, never
serves, or omits the dial-verdict PASS line. Before 2026-09-24 no gate read these
verdicts. Consumer-side: joey's per-chunk PROBE lines, the net-echo
over-the-mount TCP/TLS/weft E2Es, the go-net Stage-3c listen/dial
round-trip (the regression for the announce-`local` fix).

## MAX_FIDS is derived from MAX_SLOTS (2026-09-29, NP-5)

`MAX_FIDS` was 32 per Conn, and the whole box reaches `/net` over one kernel
session, so that one table serves every Proc. It is now `MAX_SLOTS * 4` (64).
A pouch socket holds three fids (its ctl, data and ready fds, shared by every
Proc that inherits them); a vivarium socket holds one ctl-or-data fid, shared
the same way, plus one `ready` fid per Proc that polls it (the kernel caches one
per connection per Proc, shared by the socket's dups, [[sub-kernel-vivarium]]);
and the fourth per slot covers the walks and short-lived opens in flight -- so
the slot table binds first while at most two Procs poll each socket. The table
is a pool, not a per-client quota: one Proc holding many `/net` files can still
fill it, and nothing in netd bounds a client's share (queued in OPEN-BUGS). At
32, sixteen polled vivarium sockets would have
needed 33 fids with the attach root, and eleven polled pouch sockets already
filled it, so the fid table ran out before the slot table it was meant to sit
behind. A full table still answers a Twalk `E_NOMEM`. The bounds that hang off
`MAX_FIDS` (the pending-read, pending-ready, pending-connect and pending-Weft
queues, and the dns `queries` high-water) scale with it.
