---
id: sub-netd-nic
type: sub
title: "netd/nic — the driver, the stack bring-up, and the serve loop"
parent: moc-userspace-netd
code: [usr/netd/src/main.rs, usr/netd/src/clients.rs, usr/netd/Cargo.toml, usr/ports/smoltcp/patches/0001-one-request-a-second-for-each-address.patch]
audit: hard
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
hazards: [haz-driver-panic-dos]
abis: []
design: ["docs/NET-DESIGN.md", "docs/NET-THROUGHPUT.md", "docs/NET-CLOSE-DESIGN.md"]
created: 2026-07-31
updated: 2026-12-25
---
## Purpose

The driver half of netd: the warden-bound `libdriver::Driver` that
claims the `virtio-pci:1` NIC, wraps it as a smoltcp `phy::Device`,
brings the link up by DHCP, runs the boot selftest battery, posts
`/srv/net`, and then runs the resident serve loop that multiplexes the
smoltcp stack with the `/net` 9P server for the life of the box. The 9P
protocol machine itself is [[sub-netd-server]]; this dossier owns
everything that decides WHEN it runs — the poll cadence, the delivery
passes, and the accept/service/teardown choreography.

## Contract

Netd runs on libthyla-rs's growable heap ([[sub-thyla-heap]]; an explicit 16 MiB
lazy heap until B-1c): the 64 admitted TCP transports' RX/TX buffers take at
most 8 MiB, beside bounded 9P connections, non-TCP buffers, stack metadata and
DNS. Private retirement is driven by
`Net::poll` before and after stack progress; `poll_delay_ms` also includes
retirement expiry. The new deterministic close controls fail startup if
queued data, admission, mapping cleanup or deadline invariants fail -- and,
since 2026-09-21, if a retiree other than a TIME-WAIT one ever yields to
admission or a TIME-WAIT one fails to. See
[[sub-netd-server]] and `docs/NET-CLOSE-DESIGN.md`.

- **`NetD::probe(res)`** — fail-closed identity gate: the grant's
  `compatible` must parse to exactly `DeviceId::VirtioPci(1)`; any other
  bind is a manifest error refused BEFORE touching hardware
  (`Error::NoMatch`). Then `VirtioNetPci::open()` (claim + BAR map +
  VIRTIO init — [[sub-netdev]], audited at net-1).
- **`NetD::serve(self, res)`** — never returns on success. Ordering
  contract: `Net::new` → `Net::first_lease` (5 s at most; without a lease the
  start goes on and the client goes on asking) → `enable_loopback` → the selftest
  battery (PASS/FAIL boot lines). The resident-lo and TCP-retirement FAILs end
  netd; the others log and proceed ([[seam-242-selftest-nonfatal]]). Since
  2026-09-24, any of them fails the `tools/test.sh` boot gate, which keys on
  netd starting, not serving. → `post_srv_net` (fail-closed: a
  post failure means netd never signals READY) → the `READY` line on
  stdout LAST (so READY also means "`/srv/net` is up" — joey's
  post-warden mount is guaranteed to find it) → the resident loop.
- **Diagnostics** go to the console (`t_putstr` via the `say!` macro): a
  warden-spawned driver's stderr is `/dev/null`. Exactly one `READY`
  line ever reaches stdout (the warden's readiness pipe).

## Mechanism

**The phy::Device (`NicDevice`).** The classic no-alias token pattern:
`NicRxToken` OWNS its received bytes (a `Vec` copied out of the RX ring
inside `receive`, no device borrow) while `NicTxToken` holds the single
`&mut VirtioNetPci`; `receive` can therefore hand back both tokens from
one `&mut self`. `capabilities()` reports `Medium::Ethernet` and
`max_transmission_unit = netdev::MAX_FRAME` — the largest L2 frame
`nic.send` accepts, so smoltcp never builds a frame the NIC would drop
and the derived IP MTU (`MAX_FRAME − 14`) is exact. `TxToken::consume`
clamps `len` to `MAX_FRAME`. `transmit` gives no token while the TX ring is
full (`VirtioNetPci::can_send`), so a packet that finds no room stays with its
socket, and the next pass goes on there (smoltcp patch 0005). Only the answer
to a frame just received can meet a full ring and be dropped: the peer asks
again. Until 2026-12-25 `transmit` never refused, and what a pass sent beyond
the ring's 16 frames was gone, though the stack counted it as sent.

**DHCP bring-up.** `Net::first_lease` is the resident loop in small: the same
`poll` and `poll_dhcp`, with a rest of 10 ms (none while frames wait), for
`FIRST_LEASE_MS` (5 s) at most. slirp answers in a few passes. A network
whose server is slow, silent or wrong is no reason to have no `/net`: loopback
and an address set by hand work without it. Until 2026-12-25 netd ended there, and
after four starts the warden gave up. `poll_dhcp` installs the address + default route
and folds the lease into the `IfConfig` snapshot (address/prefix/gateway/primary
resolver + `dynamic=true`) — the net-4c "lease into ipifc/ndb" path. The
interface seed (`config.random_seed`, the source of the DHCP and DNS transaction
ids and of TCP's initial sequence numbers) comes from the kernel CSPRNG, and
netd does not start without it. The call needs `CAP_CSPRNG_READ`, which the
warden confers on a driver whose manifest says `caps = ["csprng"]`. Until
2026-12-22 the manifest did not say it and the refusal was dropped, so the seed was
0 on every boot of every device; host tests could not see it, since their stand-in
for the call always answers. The programs that want `/net` wait meanwhile, and the
warden gives a start 10 s (`READY_WAIT_MS`): the 5 s and the battery have to fit.

**A pass has an end.** `Net::poll` takes at most `INGRESS_STEPS` (64) frames from the card
and sends at most `EGRESS_STEPS` (32) packets a socket. `Net::hurry_ms` says how soon the
card needs the next one: at once when there may be more, after 1 ms when it refused a packet,
and not by the stack's hint: what the card refused stays due, so for as long as it refuses
the hint is 0. The refusal is noted where it happens (`Card`,
around the device for the egress of a pass): a card asked afterwards may have room again, and
what is left would wait for the next timer. A card that takes nothing is asked again after as
long as it has taken nothing (`Net.stuck_since`), at most 50 ms (`CARD_STUCK_MS`): by the
clock, because passes come as often as programs ask. `Net::rest_ms` takes the smaller of that
and the time the stack and the waiting programs need, so a card that is stuck slows nobody on
the loopback; what the answers of this pass left to send is looked at after 1 ms. `Clients`
asks it. The loop serves the programs in between. Until 2026-12-25 a pass went on while frames came, so
whoever sent them faster than netd took them kept every program waiting.

**Neighbours.** netd builds smoltcp patched (`usr/ports/smoltcp/patches`, applied by
`tools/patch-crates.py`; the crate in `third_party/rust` stays as published). The
published one asks for a hardware address once a second for the WHOLE interface, and the
first waiting socket of the set gets that request. So one address nobody answers for, a
half-open call's for 20 s or a vanished peer's for 924, kept every other from being found,
and at the 60 s expiry of its entry the router's too: DNS died of it once (#293, where
only the dials were cured), and the first audit round of B-3k found the other two ways
in. The clock is now kept for each address. Its list has the cache's size; when full, the
address asked for longest ago gives way, because a refusal would let 256 strangers who
ping from addresses nobody has do what one could before. What bounds the requests then is
that every socket still waits a second after each, and that a stranger's packet brings one
at most. The cache itself holds 256 neighbours (`iface-neighbor-cache-count-256`, in both
manifests: a host test compares them), one for each conversation; with the crate's eight,
nine busy peers on one network push each other out, and each then waits out its second.

**DHCP re-apply (the resident twin — #293-adjacent, landed with it).**
The DHCP socket stays in the set, and smoltcp drives the RENEW/REBIND
exchange inside `iface.poll` — but the resulting `Configured`/
`Deconfigured` EVENTS are only delivered via the socket's `poll()`, and
the bring-up apply ran once. `Net::poll_dhcp` (called every loop tick)
drains + re-applies them: a renewed lease rewrites the address/route/
snapshot and reseeds the resolver iff the DNS server changed
(`reseed_resolver` keeps the in-flight per-fid query table intact); a
lost lease (expiry/NAK) clears the address + route and marks the link
down until smoltcp re-DISCOVERs. On slirp the lease silently
auto-renews (no event — a no-op there), but a real DHCP server's expiry
would otherwise kill the link at T1. `dhcp_renew` (the `ipifc` `renew`
ctl verb → `ipconfig renew`) forces a fresh DISCOVER by resetting the
client; the next `poll_dhcp` re-applies the result.

**A lease this machine cannot take** (`server::is_ours`: its address is no one
machine's, or is the network's own) is refused and said so on the console. The address
from before is given up with it, because the client knows only the new lease and nobody
would tell of the old one's end, and the client asks anew. An address set by hand is no
lease's and stays (`lease_gone`), here and when a lease ends. A router packets cannot go by (`server::is_gate`) is dropped from an
otherwise good lease: smoltcp panics at the first packet for one that is no host.

**No answer sets the pace of the questions** (smoltcp patch 0009). After a NAK, a refusal
or the end of a lease the next DISCOVER goes no sooner than the client's `discover_timeout`
(10 s) after the last one. Before, a server that offered and then said no, or gave leases of
0 seconds, had an answer to every question and a question for every answer. An OFFER is taken
only for a DISCOVER that went (`DiscoverState.asked`): the number of the last REQUEST fitted
one too, so a server could answer each REQUEST with a no and the next offer. A lease is
renewed ten seconds after it was given at the soonest (`MIN_RENEW_DURATION`), or after half of
a shorter one, whatever the server says of the time. An ACK or a NAK is an answer only while a
REQUEST stands (`RenewState.asked`): the first one's number was broadcast, and until the
renewal whoever had heard it could end the lease or change the address. `renew` by hand is due
at once. A DISCOVER sent again keeps its number, and so does the REQUEST after an OFFER, so
that a start, which asks once a second, takes the answer of a server that needs longer than
that; a renewal sent again, a minute later or more, has a new one.

**An address set by hand ends the client** (`dhcp_stop`, by `add` and `remove`): it stays
until somebody writes `renew`, which makes a new one. Before, the end of a lease from
hours ago took it away.

**The resident serve loop** (the order is load-bearing — it IS the
no-lost-wakeup argument, see Concurrency). `main.rs` holds the network and the
lease; the programs' side is `Clients` in `clients.rs`, a part of the server
module, which the host tests run as it is (`Box9::round` is the same four calls):

1. `net.poll(device)` — TX flush + RX drain on BOTH stacks (NIC + the
   net-8a resident loopback). Dials past their deadline are seen to here
   ([[sub-netd-stream]]).
2. `net.poll_dhcp()` — the lease re-apply above (delta logged).
3. `clients.answer(net)`: `poll_accepts()`, each completed accept routed to the
   issuing `Conn` by handle (a vanished issuer's mint is discarded,
   `discard_accept`); then `Conn::answer_held` for each Conn, iterated BACKWARD so
   a removal cannot shift an unvisited index: the held requests whose condition
   landed this tick ([[sub-netd-server]]). A reply that cannot be built ends the Conn.
4. `clients.wait(net)`: the poll-delay decision (below), then `t_poll` over
   `[listener] + conns`. A Conn is asked for requests (`POLLIN`), or for room
   (`POLLOUT`) while its peer has none. The listener is asked about only while
   the table has room: at `MAX_CONNS` a waiting connect would otherwise end every
   poll at once with nothing accepted. `/bin/srvfull-probe` holds this on the
   device ([[sub-stratum-boot]]). `rc < 0` → a full-idle-period sleep (a
   persistent poll error cannot busy-spin, the #108 discipline). Then at most one
   new connection is accepted, and each Conn that came up is serviced, BACKWARD.
   **A Conn with a whole request in its buffer counts as come up** (`has_request`):
   its bytes are here already, so no poll tells of them; it is what the peer had no
   room for the answers of. The timeout is 0 while there is one.
   A Conn whose peer hung up (POLLHUP, POLLERR) is first marked gone, its held
   listen opens let go (vote M63), and is then serviced too, so every request its
   peer sent runs before the read finds the end (vote M58); only POLLNVAL ends it at
   once.
5. `net.poll(device)` again if anybody was served — flush what the dispatch just
   enqueued so a SYN/data egresses THIS tick.

Held requests before new ones is the fairness of `/net`: the kernel's one
connection carries every program, and `service` alone could fill the reply ring for
ever. For some hours on 2026-12-23 it did, in the first form of the handles that do not
wait: the passes of step 3 skipped a full Conn, and `service` filled it again before
they came round.

**The poll-cadence policy (#221 trim / the in-code #291 constant).**
The `t_poll` timeout (`Net::rest_ms`, server.rs) is smoltcp's `poll_delay`
hint clamped into one of two bands, or `hurry_ms` where that is sooner: with NO pending probe, `[IDLE_POLL_MIN_MS=50,
IDLE_POLL_MAX_MS=1000]` (idle netd wakes ~1/s; ≤50 ms RX latency under
load); with something due at once (the answers of the pass left it, and the card is not
stuck), or with ANY pending probe (a deferred read/readiness/accept/
connect/weftio on any Conn), `[1, ACTIVE_POLL_MAX_MS=2]`. The active
band exists because the event that completes a held reply (an inbound
SYN, RX data, a DNS answer, a TCP window-update) arrives on the NIC —
not on any pollable fd — so only a timeout-driven `net.poll` can
observe it; on loopback the window-update that unblocks a parked bulk
sender is entirely `net.poll`-driven and smoltcp exposes no prompt
timer for it, so the old flat 50 ms floor capped bulk loopback at
~2.4 MiB/s (the #290 "readiness stall"); the 2 ms cap lifted it ~6× to
~14 MiB/s. The 1 ms floor forecloses a `Some(0)` hint becoming a 0 ms
`t_poll` busy-spin. Tradeoff: a long-lived idle blocked-reader
connection re-polls at up to ~500 Hz (bounded by `MAX_CONNS`; benign in
the v1.0 workload); the loopback-vs-NIC-aware cap is the recorded v1.x
refinement (only the lo stack needs the fast re-poll).

**The boot selftest battery** (all in [[sub-netd-server]]; wired +
asserted here — each prints a `netd: <name> PASS/FAIL` line): the
deterministic set is `loopback_e2e` (net-3d: TCP-accept + UDP + ICMP
over an isolated 127/8 stack), `resident_lo_selftest` (net-8a: the
dual-stack migrate/accept/data/no-leak proof — the primary stack is
10.0.0.1/24 so 127.x MUST migrate), `recv_blocking_e2e` (net-6a:
WouldBlock/Data/Eof), `echo_e2e` (net-6a-3: ≥2-concurrent accept +
bidirectional echo), `ready_e2e` (net-6b: POLLOUT/POLLIN/EOF-readable),
`ipifc_e2e` (net-4c), `connect_sweep_selftest` (#293 disposal),
`dial_verdict_selftest` (a failed dial's `data` open, refused or timed out),
`proto_selftest` + `dns_defer_guard_selftest` + `dns_loopback_e2e`
(net-4d). The host-coupled BEST-EFFORT probes (`udp_dns_probe`,
`icmp_ping_probe`, `dns_live_probe`) are logged, never asserted — slirp
forwards DNS to the host resolver and may not answer a guest echo, so a
round-trip is not a sound boot gate.

## Data structures

- `NetD { nic: VirtioNetPci }` — the driver.
- `NicDevice { nic }`, `NicRxToken { frame: Vec<u8> }`,
  `NicTxToken<'a> { nic: &'a mut VirtioNetPci }` — the phy tokens.
- The loop locals: `conns: Vec<server::Conn>` (the accepted 9P
  connections) + `pollfds: [TPollFd; 1 + MAX_CONNS]` (listener first).
- Constants: `VIRTIO_ID_NET=1`, `ETHERNET_HEADER=14`. Those of the delay
  (`IDLE_POLL_MIN_MS=50`, `IDLE_POLL_MAX_MS=1000`, `ACTIVE_POLL_MAX_MS=2`,
  `CARD_FULL_MS=1`, `CARD_STUCK_MS=50`) are
  server.rs's, beside `Net::rest_ms`.

## Concurrency

netd is SINGLE-THREADED (verified: no `thread_spawn` in `usr/netd/`).
The serve loop is the whole concurrency story:

- **The I-9-analog ordering.** `net.poll` (observe every edge delivered
  this tick) runs BEFORE the `poll_*` delivery passes and BEFORE any
  dispatch that could park a new pending — so between a handler's
  empty-observe (which parks a pending) and the next tick's re-observe,
  no edge can be lost: the loop is sequential, and the park is
  re-checked against fresh state every iteration. This is the
  register-then-observe of [[spec-net-poll]] realized by LOOP ORDER
  rather than by a lock — it holds only while netd stays
  single-threaded (the [[haz-driver-panic-dos]] sibling obligation; a
  concurrency lift must add real synchronization).
- **Backward iteration vs removal.** Both the delivery passes and the
  service pass iterate `conns` backward so `remove(i)` never shifts an
  unvisited element; the accept appends only, leaving the serviced
  `[0, nc)` range stable within a pass.
- **`device` aliasing.** `device` stays owned by the serve loop; only
  `net.poll(&mut device)` borrows it, and the resident lo stack owns
  its OWN `Loopback` device inside `Net` (disjoint fields — no alias).

## Invariants enforced

- **The probe identity gate** (I-34/I-5 composition): a grant carrying
  any identity other than `virtio-pci:1` is refused before hardware is
  touched; the claimer runs the stack (handles non-transferable).
- **READY-last**: every console diagnostic and the `/srv/net` post
  precede the single READY line, so the warden's "left running" implies
  the service is reachable.
- **Fail-closed post**: a `post_srv_net` failure (most likely a missing
  `MAY_POST_SERVICE`) means no READY — the warden logs gave-up and the
  box boots without `/net`, never with a half-up netd.
- **Bounded bring-up**: the wait for a lease ends by the clock, each pass in it is
  bounded like any other, and a boot without a lease serves. The client asks once a second
  in it (`FIRST_LEASE_ASK`): its own ten seconds are more than the start waits, and one lost
  frame would be a start without a lease. joey leaves its `/net` probes out where the
  address is not the one QEMU gives, and `tools/test.sh` fails such a boot.

## Error paths

- `probe`: mis-bind → `Error::NoMatch`; NIC open failure →
  `Error::Hardware` (both logged).
- `serve`: `post_srv_net` Err → `Error::Hardware` (no READY); no random numbers, the same.
  No lease is no error: a line on the console, and the probes of what lies beyond the card
  are left out.
- `Clients::take`: a handle that cannot be made non-blocking is closed again.
- Loop: a Conn whose peer is full is asked for room (`T_POLLOUT`) instead of requests;
  after a pass that left frames behind the poll does not wait. `t_poll` rc<0 → backoff sleep + continue (never exit, never
  spin); a Conn's end, a read error, a framing violation or a reply
  that cannot be built → that Conn torn down + closed + removed (never
  fatal to netd); a write failure only marks its peer gone; selftest FAIL → logged line,
  loop still entered ([[seam-242-selftest-nonfatal]]).

## Performance

- Bulk loopback throughput ~14 MiB/s (M2 byte-copy 2370 →
  ~14300 KiB/s; MW weft 2436 → ~14000–15000 KiB/s) after the #221
  cadence trim — the serve-loop poll floor was ~95% of the stall, not
  the kernel pump or the weft mechanism (the #290 correction).
- Idle wakeup ~1/s (the 1000 ms idle clamp; post-lease the hint is the
  DHCP renew deadline). A hint of 0 is worth a pass in 1 ms, so a socket that has nothing
  to send must not give one: smoltcp's did, after a neighbour that never answered (patch
  0010). While any probe is pending: up to ~500 Hz (the
  2 ms cap) — the documented tradeoff.
- The NIC path's RX latency is bounded by the 50 ms idle floor under
  load; a pollable NIC-IRQ fd (a kernel ABI surface — `SYS_IRQ_WAIT`
  blocks, it is not pollable) is the deferred alternative.

## Prosecution

On any change, prosecute:

- The serve-loop ORDER: `net.poll` must precede the delivery passes and
  the park-capable dispatch (the I-9-analog rests on it); the
  post-dispatch flush `net.poll` must remain (else a SYN/data waits a
  full timeout).
- The poll-delay bands: the active band must keep a nonzero floor (a
  0 ms `t_poll` is a busy-spin); the `pending` predicate must cover
  EVERY pending-kind (a missed kind stalls its completion at the idle
  cadence — the pre-#221 shape).
- The backward-iteration discipline at every `conns.remove` site.
- probe's fail-closed identity gate; READY-last; post-before-READY.
- The DHCP re-apply's coherence: `poll_dhcp` must mutate the iface,
  the route, the snapshot, AND the resolver together (a partial apply
  desyncs the ipifc/ndb views from the live stack).
- Every selftest stays deterministic (no host coupling in an ASSERTED
  test — the no-host-load line the best-effort probes exist to
  respect).

## Seams

- [[seam-242-selftest-nonfatal]] — a selftest FAIL logs + proceeds;
  redundant with the net-echo boot gate today, fail-closed at its own
  layer is the v1.x posture (#242).
- The loopback-vs-NIC-aware active poll cap (v1.x; the #221/#291
  tradeoff note).
- A pollable NIC-IRQ fd for RX-driven wakeups (a kernel ABI surface;
  deferred — the timeout poll is correct, just not minimal).
- The `*`-announce does not span the loopback stack (recorded at
  [[sub-netd-server]]; surfaced here because the serve loop is where a
  wildcard listener's calls arrive).

## Caveats

- The commit that landed the cadence trim is titled `netd #221` while
  the in-code constant comment says `#291` — two task numbers for the
  same facet family (the kernel pump half stayed #221 and remains open:
  [[seam-221-idle-pump-wake]]).
- `resident_lo_selftest` mutates a THROWAWAY `Net`, never the live
  config (as do all the battery tests) — the live opt-in is the single
  `net.enable_loopback()` call in `serve`.
- **netd never stops its device, and is right not to — but not for the
  reason its transport documents.** [[sub-netdev]]'s `quiesce()` is
  documented on both transports as an obligation on any long-lived
  driver, since the warden's teardown is a forced group-terminate that
  skips `Drop` and would otherwise leave a live device writing into
  pages the reap frees. netd is exactly that driver and never calls it.
  It is safe because releasing the `KObj_PCI` handle clears the
  function's bus-master bit before releasing anything else — a kernel
  fence written to protect the BAR ranges, which stops device transfers
  as a side effect, and which lands before the ring pages are freed only
  because handles are released in ascending slot order and `open()`
  claims the function before allocating its three DMA regions. Nothing
  states that dependency at either end; see [[sub-netdev]]'s caveats
  before rearranging `probe`.

## Provenance

Landed across [[chg-2026-06-17-net2-netd-birth]] (probe/DHCP/persistent
lifecycle/serve loop), [[chg-2026-06-18-net6a-blocking-reads]] +
[[chg-2026-06-18-net4-cs-dns-ipifc]] + [[chg-2026-06-17-net3-server-side]]
(the battery accretion), [[chg-2026-06-19-net8-resident-lo]] (the
dual-stack + enable_loopback), [[chg-2026-06-21-netd-221-poll-cadence]]
(the active band), [[chg-2026-06-21-netd-293-connect-sweep]] (the sweep
pass + poll_dhcp + renew). Audited by [[adt-net2d-r1]] (the loop +
probes in scope), [[adt-net3d-r1]]/[[adt-net3d-r2]],
[[adt-net4d-r1]]/[[adt-net4d-r2]], [[adt-net8d-r1]] (the dual-poll +
battery). The gate-smp witness: every SMP-gate boot runs the full
battery + the DHCP bring-up.

## Tests

On the host, `tools/host-tests/netd` compiles the server and drives its `Net`
([[sub-netd-server]]); main.rs itself, the driver and the loop, has none. The in-guest
roster, asserted as boot lines
every boot: `net-3d loopback E2E` · `net-8a resident lo E2E` ·
`net-6a recv-blocking E2E` · `net-6a-3 echo E2E` · `net-6b ready E2E` ·
`net-4c ipifc E2E` · `#293 connect-sweep selftest` · `dial-verdict
selftest` · `net-4d proto
selftest` · `net-4d dns defer-guard` · `net-4d dns loopback E2E`; plus
the logged best-effort `net-3b` UDP/DNS, `net-3c` ICMP, `net-4b` live
DNS probes; plus joey's boot-fatal `/net` mount + per-chunk PROBE lines
(net-2c-1 … net-4a) and the net-echo/go-net over-the-mount E2Es on the
consumer side.
