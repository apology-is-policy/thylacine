---
id: sub-kernel-srvconn
type: sub
title: "srvconn — the /srv per-connection byte transport"
parent: moc-kernel-srv
code: [kernel/srvconn.c, kernel/include/thylacine/srvconn.h, kernel/test/test_srvconn.c, tools/test-srvconn-admission.py]
audit: hard
guarded-by: [inv-i9]
validated-by: [prose, gate-smp]
locks: [lock-srvconn-chan-lock, lock-srv-admission]
hazards: [haz-single-waiter-rendez, haz-death-path-wake]
abis: []
design: []
created: 2026-07-31
updated: 2026-12-29
---
## Admission (October 1, D7)

One admission lock reserves all applicable counters before allocation:
96 credits per session, 192 for sessions combined, and 256 globally.
Default connections cost one credit (128 KiB of rings); bulk connections cost
four (512 KiB). Counts remain separate from credits. The charge is captured
before allocation and retained independently of later protocol negotiation.
Boot/internal connections use the global bound only. At most 16 session
domains may remain retained. Constructors in flight and torn but referenced
transports count; teardown never releases their tickets. Allocation rollback
and final destruction return tickets only after storage is freed.

A registry owns a refcounted `SrvDomain`; each admitted connection owns another
reference. Connections do not retain the registry, so no registry/backlog cycle
is introduced. The last domain reference returns its domain slot. A routed
resident connection charges the requesting private view, not its boot provider.
`/ctl/9p-sessions` exposes each connection's class (session or boot) with its
own domain's live count and credits on the connection's row
(`srvconn_ctl_row.domain_used`, `.domain_credits`), and the aggregate, global
and retained-domain figures once, on the file's summary line; they are
observations, not authorization inputs.

The predecessor CAS reserved only the global count. The new single-lock
transaction replaces it so an over-limit session cannot reserve boot margin,
even transiently. No allocation, storage free or final domain release occurs
under the admission lock. The diagnostic list lock may precede admission;
admission never enters the list or a registry lock.

The actual-source host fixture checks all allocation failures, reentrant
construction, independent session quotas, aggregate and global saturation,
rollback and retained teardown, and that a connection carries both ends'
principals (distinct values; a server principal stamped from the peer's is a
mutant). The focused fixture includes weighted mixed-class boundaries and intended
mutants for bulk charging and exact final return. Real kernel
fixtures cover domain retirement and route charging. These are focused
functional checks, not a new SMP/sanitizer qualification.

The October 3 implementation is qualified by 50 clean boots across default
SMP1/4/8 and UBSan SMP4/8, eleven intended source-fixture mutants, and native
service/media/SAK checks. No total-memory, clipboard, Pi or ASan claim follows.

## Weighted admission (October 3)

The ratified contract is `docs/HALCYON-INTERACTION-CONNECTION-BUDGET.md`.
Global and combined ring ceilings remain 32/24 MiB; one session may consume
12 MiB. These are ring bounds, not total kernel memory. At least one credit per
connection also bounds object counts; the service's independent slot/handshake
limits still apply. Compile-time assertions tie charges to both ring classes.

`srv_domain_snapshot` samples counts, credits and retained domains under one
admission lock. `srv_domain_counts` (tests build only) preserves its count-only interface; production reads `srv_domain_snapshot`. The
connection captures `credit_charge`; final destruction copies it before freeing
the object and returns it only after all transport storage is freed. Partial
construction returns the identical reserved charge after rollback. Saturation
returns ENOSPC before allocation, including a bulk request with only three
credits left. Boot may borrow unused global credits; sessions cannot consume
the 64-credit protected margin. No namespace or privilege semantics change.

## Event-loop I/O

`srvconn_io_nonblock` shares the same rings and channel locks as blocking
transport. It refuses a busy same-direction I/O role, returns a short prefix
when only part fits, EAGAIN when no progress is possible, EOF after a drained
closed read, and EPIPE for a closed write. It wakes the opposite Rendez and
the conn's poll list after unlocking (since 2026-09-21 every ring mutator
does; this one was, for a while, the only one that walked the list for all
four edges).
A POLLOUT result alone guarantees neither a complete frame nor a full buffer;
[[sub-lictor]] therefore uses explicit nonblocking mode. The kernel test
`srvconn.nonblocking_backpressure` covers that exact short-space condition,
empty reads, role contention and teardown. `s2c_frames` counts completed
requested server buffers; a partial nonblocking prefix does not increment it.
`srvconn_io_nonblock_user` is the same call for an EL0 op (devsrv's
`CNONBLOCK` arms): its client arms answer -1, the ring untouched, once the
kernel 9P client has taken the conn, read under the channel lock (**The
take**); the kernel client's own progress ops call `srvconn_io_nonblock`.

## Purpose

A `SrvConn` is one kernel-minted `/srv` connection: a bidirectional byte
transport plus the kernel-stamped identity of both ends, captured **by
value** at mint. It is pure transport + identity — since stalk-3b-β
retired the embedded per-connection 9P client, a 9P-mode connection is
driven by a separate caller-owned kernel client wrapping these rings
through the srvconn transport backend ([[sub-kernel-ninep-transport]]),
and a byte-mode connection is a POSIX-shaped stream (the pouch AF_UNIX
face). [[sub-kernel-devsrv]] is the policy layer that mints, enqueues,
and closes SrvConns; this dossier owns the rings, the flow control, the
role machinery, and teardown.

Two independent heap rings carry the bytes: `c2s` (kernel client → the
server Proc) and `s2c` (server → kernel client), each sized **2× the
connection's msize class** so a whole msize frame always fits an empty
ring with a second in flight (the #841 pipeline headroom). A frame that
cannot fit an EMPTY ring is a protocol violation (torn down); a frame
that transiently cannot fit a BUSY ring is **back-pressure, absorbed by
blocking** — the #348/#349/CF-3B arc that made all three producers and
both consumers block instead of failing.

## Contract

Declarations in `kernel/include/thylacine/srvconn.h`.

**Lifecycle** — `srvconn_create_in(domain, err, peer_stripes, peer_pid,
peer_principal, peer_console, server_stripes, server_principal, msize)` (born
LIVE, ref 1; rejects any msize outside the two-point class set
`{SRVCONN_MSIZE, SRVCONN_BULK_MSIZE}` (`-T_E_INVAL`); reserves the class's
credits against the global, domain and session budgets before it allocates
(`srvconn_reserve`, `-T_E_NOSPC`); NULL with `*err` set on any refusal or OOM,
with no partial state; `srvconn_create` is the tests' domain-less wrapper) · `srvconn_ref`/`srvconn_unref` (atomic; last
unref = teardown + magic-clobber + free the rings + the struct; extincts
on underflow/corrupt magic) · `srvconn_teardown` (LIVE→TORN, idempotent;
EOF both rings + wake everything) · `srvconn_is_live` ·
`srvconn_msize` (fail-closes to the default class so a defensive caller
never proposes past the rings).

**Identity accessors** — `srvconn_peer_stripes` / `srvconn_peer_console`
/ `srvconn_server_stripes`: immutable value copies; each revalidates
`SRV_CONN_MAGIC` and fail-closes (0/false) so a torn or freed-object
read never yields a fabricated tag.

**Mode/attach one-way setters** — `srvconn_set_byte_mode` (at mint,
before publication; flipping a kernel-attached conn extincts — a mode
flip on a published conn would corrupt a live 9P session) ·
`srvconn_set_kernel_attached` / `srvconn_is_kernel_attached`
(release/acquire pair; once set, a userspace close of the client
endpoint must NOT tear the rings down — they are load-bearing for the
kernel client; teardown migrates to the transport adapter's close; the set
is the take, which ends the EL0 client's I/O in flight -- **The take**,
below) ·
`srvconn_set_cape` / `srvconn_cape` (the service's DMSRVCAPE mark,
IDENTITY-DESIGN 3.2: set at mint before publication with
`set_byte_mode`'s contract, RELEASE; read with ACQUIRE, false on a NULL or
corrupted conn; marking a NULL, corrupted or kernel-attached conn
extincts. The conn only CARRIES the mark: the attach helper decides what
it means, and honours it only on a byte conn —
[[sub-kernel-ninep-attach]]) ·
`srvconn_set_remote` / `srvconn_remote` (the service's DMSRVREMOTE mark,
LR-1, HAUL-DESIGN 4.8: the cape's contract exactly -- set at mint before
publication, RELEASE; read with ACQUIRE, false on a NULL or corrupted conn;
marking a NULL, corrupted or kernel-attached conn extincts. The helper
stamps it on the session in either mode, because it is a label).

**Deadline** — `srvconn_set_client_deadline(cn, abs_ns)` (0 = none), read
back by `srvconn_client_deadline(cn)` (both extinct on a bad conn). The
deadline bounds the WHOLE client recv, role wait included, and through the
transport's `deadline` op the kernel client's handshake room wait too (vote
M70, [[sub-kernel-ninep-transport]]). Callers arm it
per-op (handshake: `SRVCONN_HANDSHAKE_DEADLINE_NS` = 5 s); the steady-state
kernel client deliberately runs deadline-0 (block until reply/EOF/death
— the #841 posture; see [[sub-kernel-ninep-transport]]). The
`client_timed_out` flag and its accessor `srvconn_client_timed_out`, which
told a lapse from an error, went 2026-10-06 with their only reader, the
transport's `recv_timed_out` op; a lapse is now a plain `-1`.

**Readiness** — the 9P transport's mandatory `recv_ready` op is
`srvconn_poll(cn, /*client=*/true, POLLIN, pw)`: s2c bytes or the torn
conn's HUP/ERR, with the hook filed on `poll_list` under both chan locks
([[sub-kernel-ninep-transport]]). It is called under the 9P client's
`c->lock`, so `c->lock` ranks above `c2s.lock`; every s2c fill already
walks `poll_list`, so no new wake site was needed.

**Room** — the transport's `send_ready` op (vote M65, 2026-12-02) is
`srvconn_client_send_ready(cn, need, pw)`: c2s free space >= `need`, or a
send that fails at once (c2s at EOF, `need` past the ring), with the hook
filed on the conn's `room_list` under `c2s.lock` -- the lock every c2s drain
holds while it consumes, before its walk -- so room freed after the sample
finds the hook. The 9P client's back-pressured sender waits on it beside
reply progress ([[sub-kernel-ninep-client]]): a server may read requests and
hold their replies. The room list (vote M66, 2026-12-03) holds only those
hooks and is walked only where c2s room appears or the send fails at once:
devsrv's three server reads of c2s (`srvconn_server_recv`,
`srvconn_server_recv_blocking`, `srvconn_io_nonblock` reading c2s), each
`poll_wake_deferred(&cn->room_owed)` beside the `poll_list` walk, and the
teardown; `poll_list` would wake a parked sender on every ring mutation.
`room_owed` is REF-owned like `poll_owed`. Witnesses: `9p_srvconn_transport.backpressured_send_wakes_on_room` (the park, drained by a 9P-mode read), `..._blocking_drain` and `..._nonblock_drain` (the park, drained by a byte-mode blocking read and by an `O_NONBLOCK` read), `..._self_pump` (no reader elected: a reply read with c2s still full, then the drain), `..._observe_park` and `..._observe_pump`.

**The take** (vote M67, 2026-12-07). `srvconn_set_kernel_attached` runs in
`srvconn_attach_dev9p_root` as the adapter commits, before the Tversion
([[sub-kernel-ninep-attach]]). devsrv refuses EL0 I/O on a kernel-attached
client endpoint at entry, but that check reads the flag once, outside any ring
lock, so an op already past it could touch a ring after the attach: a byte
write parked on a full c2s put its tail into the kernel session's stream once
the server drained, and a read could take a reply the kernel client waits for.
The take is a test-and-set holding `c2s.lock` then `s2c.lock` (the
`srvconn_poll` order). A conn taken already answers false, and the attach
refuses with the bare -1 before any byte or deadline write, without tearing
the first mount down (vote M68: a second kernel client would share its tags
and its server's fids). A take that sets the flag wakes `c2s.wrendez`,
`s2c.rendez`, both `role_owed` lists and `poll_list`, and every EL0
ring touch re-reads the flag under the lock of the ring it touches. The kernel
9P client calls `srvconn_client_recv` and `srvconn_io_nonblock` itself
(`9p_srvconn_transport.c`), so EL0 has its own names: `srvconn_client_recv_user`,
`srvconn_io_nonblock_user` (its client arms) and `srvconn_client_send_blocking`,
which only devsrv calls. After the take a parked EL0 write returns the bytes it
wrote before it (-1 if none; those bytes are the attacher's own prefix, like
bytes left in c2s before the attach), an EL0 read returns -1 with s2c unread,
an EL0 client op takes no role and queues behind none (`CHAN_ROLE_TAKEN`; an
EL0 contender's role condition reads the flag, so one queued before the take,
even behind the kernel's reader, ends at it), and a client poller finds the
endpoint `POLLNVAL` (`devsrv_poll` re-reads the flag after its sample, for a
poller whose registration the take overtook). No new errno. One wait remains
(vote M69): an EL0 role holder stopped in its wait keeps the role until it
resumes, so the attach's handshake can wait for it up to its 5 s deadline,
then fail and tear the conn down -- no power a sharer of the handle lacks,
since writing before the attach fails it too. Every other wait of the
handshake reads that deadline as well: the recv, and since vote M70 the
Tattach's wait for room in c2s ([[sub-kernel-ninep-client]]).
Plan 9's mount(2) and Linux's trans=fd leave the descriptor usable after the
mount; devsrv's refusal (stalk-3b-E F1) is stricter, and the take makes it
hold for ops in flight. Witnesses ([[sub-kernel-devsrv]]):
`devsrv.kernel_attach_ends_a_parked_write`, `..._ends_a_parked_read`,
`..._refuses_ops_past_the_entry_check`,
`..._never_queues_el0_behind_the_kernel_reader`,
`..._wakes_the_client_pollers`, `..._ends_el0_role_waits`,
`..._answers_a_poll_registering_after_it`; the refusal,
`9p_srvconn_transport.second_attach_refused` ([[sub-kernel-ninep-attach]]).

**Transport calls** (sentinel returns, not -EXXX):

| Call | Blocking? | >0 | 0 | −1 |
|---|---|---|---|---|
| `srvconn_client_send` | no | bytes accepted | ring full | torn / bad args |
| `srvconn_client_send_frame` | no | whole frame written | no room (all-or-nothing back-pressure) | bad args / frame > ring (framing bug); a torn conn answers `-T_E_PIPE` (2026-12-21), which the 9P transport reads as the peer's going |
| `srvconn_client_send_blocking` (EL0's only) | yes (c2s room) | whole n, or partial then EOF or the take | — | EOF or the take before any byte / bad args / death |
| `srvconn_client_recv` | yes (s2c data) | bytes read | EOF (torn + drained) | deadline / death / bad args |
| `srvconn_client_recv_user` (EL0) | yes (s2c data) | bytes read | EOF (torn + drained) | the take (s2c unread) / deadline / death / bad args |
| `srvconn_client_recv_now` | no (2026-10-06, the 9P `recv_now`) | bytes read | EOF (torn + drained) | bad args; `-T_E_AGAIN` when s2c is empty or another reader holds the role |
| `srvconn_server_send` | no | bytes accepted | ring full | torn / bad args |
| `srvconn_server_send_blocking` | yes (s2c room) | whole n, or partial-then-EOF | — | EOF before any byte / bad args / death |
| `srvconn_server_recv` | no | bytes read | empty-but-live (poll again) | EOF |
| `srvconn_server_recv_blocking` | yes (c2s data) | bytes read | EOF | death / bad args |

Note the deliberate EOF asymmetry: the blocking reads return **0** at
EOF (POSIX); the non-blocking server read returns **−1** at EOF and 0
for empty-but-live (the corvus poll-then-read shape).

**Poll** — `srvconn_poll(cn, client, events, pw)`, BOTH endpoints since
2026-09-21 (ARCH 23.3). An endpoint READS one channel and WRITES the
other, and the two rows are mirror images:

| Endpoint | reads | writes | `POLLIN` | `POLLOUT` | `POLLHUP` | `POLLERR` |
|---|---|---|---|---|---|---|
| server (`client = false`) | c2s | s2c | c2s has bytes | s2c live + room | c2s.eof | s2c.eof |
| client (`client = true`) | s2c | c2s | s2c has bytes | c2s live + room | s2c.eof | c2s.eof |

Pipe-like on purpose: **no `POLLIN` at a drained EOF**; both EOFs latch
together, so either endpoint sees `POLLHUP|POLLERR` on the same edge, with
`POLLIN` beside them while bytes remain. The POSIX stream-socket shape
(`POLLIN|POLLHUP`, no `POLLERR`, on an orderly close) is NOT the kernel's
to supply — the native 9P servers are written to these rows — and is added
once, at the boundary line, by pouch's `poll()` ([[sub-pouch-net]], 0041).
Atomic sample+register under both chan locks (c2s → s2c); `pw == NULL` is
a pure sample (sys_poll passes a hook on every pass since its round-4
re-registration).

**Readiness is the RING's, not the I/O role's** (B-0 audit round 4 F7).
`srvconn_io_nonblock` answers `EAGAIN` while a blocking reader or writer of
the same channel holds its role, though this sample says ready: an event
loop polls, tries, gets `EAGAIN`, polls again. The spin is bounded by the
holder's progress (a reader holds its role over bytes it is taking, a
writer over room it is filling) and a userspace poller re-enters through
the EL0 tail, where the tick preempts it for the holder — Linux's shape
for a socket one thread reads blocking while another polls it. The role is
not folded into the sample: it is per-operation serialization, not a
readiness level, and a role-aware `POLLIN` would need a walk at every role
release.

**ONE `poll_list`, FOUR edges, TWO endpoints.** Every ring mutation walks
`cn->poll_list` after dropping the channel lock it mutated under:

| Edge | Whose readiness | Walked by |
|---|---|---|
| c2s fill | server `POLLIN` | `srvconn_client_send` / `_send_frame` / `_send_blocking` (per chunk) |
| s2c fill | client `POLLIN` | `srvconn_server_send` / `_send_blocking` (per chunk) |
| s2c drain | server `POLLOUT` | `srvconn_client_recv` |
| c2s drain | client `POLLOUT` | `srvconn_server_recv` / `_recv_blocking` |
| all four | | `srvconn_io_nonblock` |
| teardown | both `POLLHUP\|POLLERR` | `srvconn_teardown` |

So a walk is a real edge for some pollers on the list and noise for the
rest. That is sound ONLY because `sys_poll_for_proc` re-arms and sleeps
again on an empty re-sample ([[sub-kernel-poll]], the re-arm) — the two
landed together and must not be separated. Each row has a kernel witness;
the c2s-drain walk in `srvconn_server_recv_blocking` got its own only at
round 4 F9 (`poll.devsrv_client_pollout_wakes_on_server_blocking_drain` --
deleting the walk had passed every kernel test). `_send_blocking`'s
per-chunk walks are witnessed by the sockets prover alone. The cost of one
list for four edges is a walk of every endpoint's pollers on every 9P
reply frame (round 4 F8, tracked: split per endpoint). Until 2026-09-21 only the first
row and the last walked the list: a client poller was never woken by its
reply, and — the half nobody had asked about — a nonblocking SERVER that
polled `POLLOUT` after `EAGAIN` was never woken by a blocking client drain.
The per-chunk walk in both blocking sends is the [[fnd-cf3b-r1-f1]]
argument applied symmetrically: the poller is the drainer the send may be
about to park waiting for.

**Diagnostics** — `srvconn_total_created`/`_freed`, compiled only with the
tests (the difference is the live count). Admission does not read them: it is
`srvconn_reserve`'s credits.

## Mechanism

**The ring** (`chan_ring_write`/`chan_ring_read`, caller holds the chan
lock): two-segment wrap-aware copies via `chan_copy` — word-wise 8-byte
strides with a byte tail through an `aligned(1) may_alias` u64 typedef
(ring offsets drift to arbitrary alignment; kernel unaligned access is
architecturally fine with `SCTLR_EL1.A == 0`, and the typedef makes it
well-defined C rather than UB — a CF-3 B pre-audit self-find). Every FS
byte crosses these rings twice, so at the 128 KiB bulk frame size the
per-byte loop was real cost.

**Produce/consume/EOF**: `chan_produce` appends what fits (−1 once EOF
latched) and wakes the consumer rendez outside the lock;
`chan_consume_nonblock` drains and wakes `wrendez` (the producer side)
on every drain — the #348 drain-wake; `chan_set_eof` latches + wakes.
The wait predicates (`chan_cond_readable` = `count > 0 || eof`,
`chan_cond_writable` = `count < cap || eof`) read the fields WITHOUT the
chan lock: `tsleep` evaluates them under the rendez lock, and every
producer mutates under the chan lock then wakes through that same rendez
lock — the happens-before that makes the lockless read sound (the
`kernel/pipe.c` discipline). `chan_cond_writable`'s `|| eof` means "stop
blocking", never "room": a woken producer re-runs `chan_produce`,
observes EOF, and fails — it never writes a full-and-torn ring.

**The roles (#354, CF-3 B)**: `reading`/`writing` are single-holder
ROLES per direction, not refusals. The holder is the only thread that
may park on that direction's `rendez`/`wrendez` — so each rendez keeps
exactly ONE possible waiter and the single-waiter convention holds
structurally ([[haz-single-waiter-rendez]] cannot fire). A CONTENDER
parks in `chan_role_acquire` on the chan's `role_waiters` list, each on
its OWN stack Rendez via a `poll_waiter` (the #349 send_waiters_list
pattern): hook registered under the chan lock BEFORE tsleep re-samples
the flag under the waiter's rendez lock — register-then-observe, no lost
wake ([[inv-i9]]); the hook is unregistered before the frame pops (no
stale hook). The acquire honors a deadline (used by the client recv) and
is death-interruptible; TIMEDOUT/INTR return WITHOUT the role. It answers
its own codes (`CHAN_ROLE_HELD`, `_TIMEDOUT`, `_INTR`, `_TAKEN`), not
tsleep's: `TSLEEP_TIMEDOUT` is 0, and until 2026-12-07 a contender timed out
at the role wait read that 0 as the role held, went on as the holder and
released the sleeping holder's role, so a third reader could sleep on the
same single-waiter `rendez` (witness
`srvconn.role_timeout_keeps_the_holders_role`). An EL0 client op on a taken
conn gets `CHAN_ROLE_TAKEN` (**The take**); an EL0 contender's role
condition reads the flag, so the take ends its wait.
`chan_role_release` clears the flag under the lock then wakes the whole
list. The role conds deliberately carry NO `|| eof` term (CF-3 B F2 —
[[fnd-cf3b-r1-f2]]): a contender woken by teardown while the unwinding
holder still held the role would busy-spin; liveness rests instead on
the holder's GUARANTEED release (teardown wakes the holder; every holder
exit path releases; the release wakes the contenders). Semantics:
concurrent blocking READS serialize per call; concurrent blocking WRITES
serialize per BUFFER — the role spans the whole multi-chunk delivery, so
two writers' bytes never interleave (frame/call atomicity;
`srvconn.role_park_second_writer` pins A-then-B).

**The three blocking producers** (the #348/#349 family — a POSIX
`write_full` treats a 0 return as EPIPE and closes, so a blocking write
must never return 0 on a live connection):

- `srvconn_server_send_blocking` (#348) — the server Proc's reply path
  (`devsrv_write`'s server arm). Parks on `s2c.wrendez` when full; the
  kernel client's recv drain wakes it. Closed the go-build snare:bus:
  stratumd's Rread replies filled s2c under a concurrent-fault Tread
  burst, its `write_full` saw 0 → EPIPE → closed the kernel-attached
  mount mid-build. **A server that waits for a reader** (2026-12-23,
  docs/SRV-DRAIN-DESIGN.md, `specs/srv_drain.tla`): the kernel's client
  has no reader of its own, so answers nobody waits for (a Loom ring that
  is never entered, threads killed or stopped inside a read) stay in the
  ring, and a server with one thread stood here for every client it has.
  On a kernel-attached conn a wait longer than `SRVCONN_STARVED_GRACE_NS`
  (1 ms) now marks a ring that is still full `starved`, adds to the global
  count and rings the bell that the poll layer registered
  (`srvconn_set_starved_bell`); [[sub-kernel-ninep-dev9p-poll]]'s thread
  reads for it. The mark falls in `chan_ring_read` with the last byte,
  whoever reads it, or at the teardown: one grace buys a whole ring, not
  one answer. A byte-mode conn never asks: its reader is a program. The bell
  (`srvconn_ring_bell`) rings after a mark went up, after a teardown took one
  down, and from the attach of a session whose server asked before it was
  listed ([[sub-kernel-ninep-attach]]).
- `srvconn_client_send_blocking` (CF-3 B) — the byte-mode CLIENT write
  (`devsrv_write`'s CSRVCLIENT arm; the per-user stratumd proxy forwards
  whole Tmsg frames upstream with `write_full`). Parks on `c2s.wrendez`;
  the server recv paths wake it on every drain. **Every accepted chunk
  fires the conn poll list** ([[fnd-cf3b-r1-f1]] — deferring the POLLIN
  edge to end-of-delivery was a circular wait against a poll-then-read
  server: the send needs the drain, the drainer needs the edge).
- The kernel 9P client's c2s send — NOT here: `srvconn_client_send_frame`
  is deliberately non-blocking ALL-OR-NOTHING (a partial frame on the
  shared stream would desync it — [[haz-shared-stream-desync]]); its 0
  return maps to `P9_TRANSPORT_EAGAIN`. The client asks for room before it builds a frame
  (`srvconn_client_send_ready`, ARCH 21.13), so only its async submit and a dying
  thread's Tflush meet that 0; the wait lives in [[sub-kernel-ninep-client]]. The
  free-space check reads `ch->cap` (the CF-3 B wedge: a stale
  compile-time `SRVCONN_RING_CAP` bound made the first bulk frame "never
  fit" — an eternal-EAGAIN boot wedge; [[fnd-cf3b-self-freeb]]).

**The two blocking consumers**: `srvconn_client_recv` (role → loop:
drain [+ wrendez drain-wake] / EOF → 0 / tsleep on `rendez` bounded by
`client_deadline_ns`; TIMEDOUT returns -1) and
`srvconn_server_recv_blocking` (the c2s twin, deadline 0 — added at
P6-pouch-sockets F1: the non-blocking read's 0 was a spurious EOF to a
POSIX server racing the client's first write across CPUs).

**Teardown** (`srvconn_teardown`): flip `state` LIVE→TORN under
`cn->lock` (idempotent), release; latch BOTH `eof` flags inside ONE
dual-lock (c2s → s2c) critical section so a concurrent `srvconn_poll`
can never observe POLLHUP without POLLERR; then — outside all chan locks
— wake both consumer rendezes, both producer wrendezes, both role lists,
and the conn poll list. Residual buffered bytes still drain before EOF
surfaces to a reader.

Teardown has two callers in the kernel client's adapter
([[sub-kernel-ninep-transport]]): its close, at the last attach-session
unref, and since 2026-10-05 its hangup, when the 9P session dies (ARCH
21.10). The hangup runs under the 9P client's `c->lock`, so everything
teardown takes nests there: `cn->lock` around the one store (nothing
outside this file takes it), then `c2s.lock` and `s2c.lock` in
`srvconn_poll`'s order, with every wake outside the channel locks
([[lock-9p-client-c-lock]]). Nothing srvconn.c does under those locks
calls back into the client. Teardown frees nothing of the connection, so the
adapter's ref stays for the close. It does end the vouchers its clients left
(`voucher_list_close`, [[sub-kernel-voucher]]): the list's lock, then the account
tree's, then the slab's and the pool's, one after another and none of them held
while another part of srvconn runs.

**Free** (`srvconn_unref` last drop): teardown (idempotent) → clobber
magic → free both ring buffers → free the struct. Sound because every
blocking op's call chain holds a conn ref across its park (no thread can
be inside a ring copy at the last unref) and teardown has already
unparked every blocked party.

**The ring counters + the `/ctl` registry** (#210, the reply-loss
discriminator). Each `srvconn_chan` carries lifetime `produced` /
`consumed` byte totals mutated **only** inside `chan_ring_write` /
`chan_ring_read`, both of which document holding `ch->lock` as a
precondition — so the conservation law `produced == consumed + count`
holds under the lock **by construction** rather than by audit, and a
violation is therefore a memory-safety symptom, not an accounting one.
`SrvConn.s2c_frames` counts whole server reply buffers delivered by
`srvconn_server_send_blocking`; the plain relaxed increment is sound
because the #354 writer role already serializes producers to one at a
time.

Every live conn is linked into `g_srvconn_ctl_head` at create and
unlinked **on the last unref, before teardown or free**, which is the
whole lifetime argument: `srvconn_ctl_iterate` holds
`g_srvconn_ctl_lock` across its entire walk, so it can never reach a
conn whose free has begun. Order is **registry → `ch->lock`**, and the
unlink path takes only the registry lock, so there is no inversion to
find. Surfaced at `/ctl/9p-sessions`, where a row's counters are shown only
to its two ends, the system principal and a hostowner
([[dec-2026-10-06-9p-sessions-ends]]): the walk copies `peer_principal` and
`server_principal` into each `srvconn_ctl_row` beside the counters, and
[[sub-kernel-devctl]] decides.

**What the counters are FOR is the part worth keeping**: they exist to
tell three indistinguishable failures apart — a reply that was never
produced, one produced and never consumed, and one consumed by the
wrong party. Before them, all three presented as "the client is
parked". `produced > consumed` with the attached client parked is the
signature of the second, and it is the one a conservation law can
prove rather than suggest. Pinned by `srvconn.ctl_counters`
(conservation + the frame count + unlink-on-free).

## Data structures

`vouchers`, the memory its clients set aside for its server ([[sub-kernel-voucher]]),
is the one member that is not the transport's. `srvconn_vouchers_end(maker)` takes a
Proc's off every connection, under the registry lock.

`struct SrvConn`: `magic` @0 (`SRV_CONN_MAGIC`, `_Static_assert`-pinned
— the first-u64 discriminator the KObj_Srv release path and
`devsrv_conn_of` read; cleared at free as UAF defense) · atomic `ref`
(W1.5 LSE-patchable `t_atomic_*` ops) · `lock` + `state` (LIVE/TORN,
one-way) · the by-value identity six (`peer_stripes`, `peer_pid`,
`peer_principal`, `peer_console`, `server_stripes`, `server_principal` —
no raw `Proc *`/`SrvService *`, so a peer exit or a tombstone-rebind never
turns a read into a UAF; the two principals are the conn's ends in
`/ctl/9p-sessions`, the connector's at the connect and the poster's at the
post) · `msize`
(immutable class) · `client_deadline_ns` · two
`struct srvconn_chan` (`c2s`, `s2c`) · the conn-wide `poll_list` ·
`byte_mode` (release/acquire) · `kernel_attached` (release/acquire) ·
`cape` (release/acquire; one-way, set at mint).

`struct srvconn_chan`: `lock`, `cap`, `count`/`head`/`tail`, `eof`,
`reading`/`writing` (the roles), `starved` (written under `lock`, read
without it), `rendez` (consumer) + `wrendez`
(producer — physically separate so reader and writer never share a
single-waiter slot), `role_waiters`, `buf` (heap, `cap` bytes, owned by
the SrvConn).

Constants: `SRVCONN_MSIZE` 32 KiB (default class) · `SRVCONN_BULK_MSIZE`
128 KiB (the DMSRVBULK class; = `SYS_RW_MAX`, so one max byte-I/O
syscall maps to one RPC) · ring cap = 2× class (2×64 KiB default,
2×256 KiB bulk — heap, owned by the conn, NOT #65-charged; bounded by
`SRV_MAX_CONNS` instead) · `SRVCONN_HANDSHAKE_DEADLINE_NS` 5 s (the
only client deadline: the steady-state client runs none, #841; the 30 s
`SRVCONN_OP_DEADLINE_NS` it replaced is gone) · `SRVCONN_PATH_MAX` 64
· `SRVCONN_ROOT_FID` 1. Kernel-internal struct — no size assert; only
the magic offset is pinned.

## Concurrency

**The conn's three hook lists are REF-owned deferred records** (the poll chunk,
2026-10-28, [[chg-2026-10-28-poll-hook-walks]]): every walk of `poll_list` and of either channel's
`role_waiters` is `poll_wake_deferred` on `poll_owed` / `role_owed`. Outside a
deferring lock it walks at once; under a 9P client's `c->lock` (the client's
`srvconn_client_send_frame`, and the transport's hangup and close, which run
`srvconn_teardown`) it owes the walk and takes a conn reference
(`srvconn_defer_tryget`, CAS inc-not-zero), dropped by the drain after the walk
(`srvconn_unref`). `p9_client_close` tears the conn down and drops the
transport's reference under `c->lock`; the owed walks keep the conn alive and the
drain's last put frees it after the lock (test
`poll.srvconn_close_under_a_client_lock_outlives_its_walks`: all four lists'
walks owed, `room_list`'s too, each holding a reference). A teardown inside
the last unref finds the count at zero and walks its (empty) lists at once.

Locks: [[lock-srvconn-chan-lock]] (two instances; the dual-lock pair) +
the conn `state` lock. Rendez/list locks never nest inside a chan lock
(wakes after release); registers nest by design (register-then-observe).
No lock is held across any sleep.

Deadlock-freedom of the blocking mesh: a full `s2c` always gets a reader
(the kernel client's elected reader drops `c->lock` across every recv; when
the client is itself back-pressured on c2s, the #349 self-pump drains s2c;
when nobody waits for an answer, the starved mark brings the poll pump
thread); a full `c2s` is drained by the server's read
loop. The one un-drained composition — BOTH rings full with a peer that
never reads — is the classic full-duplex application deadlock POSIX
AF_UNIX shares; teardown / #811 death still unwinds both parked parties.

Every park is death-interruptible (#811, [[haz-death-path-wake]]):
`TSLEEP_INTR` unwinds role waits and data waits alike, returning
partial-or-−1 so the dying thread reaches its EL0-return die-check; a
partial return after INTR is safe by construction — the dying Proc
unwinds before any `write_full` retry can re-enter
([[fnd-348-r1-f2]]).

## Invariants enforced

![[inv-i9#Statement]]

On this surface: the role park's register-then-observe
(`chan_role_acquire`) · the cond/wake happens-before pairing at all five
blocking loops · the drain-wakes (`chan_consume_nonblock`,
`srvconn_client_recv`, `srvconn_server_recv_blocking` each wake
`wrendez` on every drain) · teardown's wake-everything (six wakes + the
poll list, all after the EOF latch) · the per-chunk POLLIN edge in the
blocking client send.

## Error paths

The sentinel table under Contract is exhaustive; beyond it: `srvconn_create_in`
returns NULL on OOM (struct or either ring — partial allocations freed)
or a non-class msize; `srvconn_ref`/`unref`/`teardown`/`set_*` extinct
on a NULL/corrupted conn (accessors and `is_live`/`msize`
fail-close instead — queries degrade, mutations trap).

## Performance

Word-wise ring copies (~8× over the byte loop at bulk frame sizes); one
lock round-trip per produce/consume; wakes are no-ops when nothing is
parked. Memory: ~2×64 KiB per default conn, ~2×256 KiB per bulk conn
(+ the small struct), heap-owned; the worst-case exposure is bounded by
[[sub-kernel-devsrv]]'s `SRV_MAX_CONNS` (≈32 MiB if all 64 were bulk —
realistically only the FS mounts are). Ring sizing is the reason a
whole-frame send never blocks against an empty ring, which in turn is
why the elected reader is interruptible only at frame boundaries.

## Prosecution

What an auditor attacks here (the CLAUDE.md CF-3 B row absorbed):

- **Ring lifetime**: every blocking op must hold a conn ref across its
  park; the buffers free ONLY at the last unref, after teardown has
  unparked everyone. A path that parks without a ref, or frees with a
  copy in flight, is a UAF.
- **Role-park I-9**: register-then-observe on the role list;
  release-clears-then-wakes; a TIMEDOUT/INTR role wait must leak neither
  the role nor a stale hook (poll.tla NoStaleHook). The role conds must
  stay eof-free (re-adding `|| eof` re-opens the F2 busy-spin); the
  chan conds must KEEP their `|| eof` (removing it strands a producer at
  teardown).
- **Role/deadline composition**: the client recv's role wait honors
  `client_deadline_ns`; a lapse there and a lapse in the data wait both
  release the role and return -1.
- **Frame atomicity**: the writing role spans the whole delivery; the
  all-or-nothing `send_frame` must never partial-write (desync) and its
  free-space bound must read `ch->cap`, never a compile-time constant
  (the freeb wedge class).
- **The class policy**: `srvconn_create_in` rejects any msize outside the
  two-point set — an arbitrary ring_msize is an arbitrary kernel-memory
  demand.
- **Teardown atomicity**: the dual-lock EOF latch (a poller observing
  HUP-without-ERR is the bug); the wake set must stay COMPLETE (a missed
  wrendez/role/poll wake strands a parked party forever).
- **The starved mark** stands only over bytes: up over a full ring, down with
  the last byte or the conn, both under the ring's lock, the bell after it. A
  mark without a bell strands the server; one that outlives its bytes would
  send the pump thread round an empty ring. A teardown that takes one down
  rings too, after its own wakes: the thread may have looked between TORN and
  the mark's fall, over a client that is dead and hooked nowhere, and would
  hold the session for good. The bell may ring under a 9P client's lock (its
  death hangs the conn up), so what it calls wakes and does not sleep.
- **The one-way flags**: `kernel_attached`'s release/acquire pairing vs
  the userspace-close race (the close either sees the flag or the
  syscall has not yet returned the fd); `set_byte_mode` on a published
  conn must extinct, and so must `set_cape` on a kernel-attached one (a
  late mark would cape a session whose stats the Larder already holds
  uncaped).
- **The take**: `kernel_attached` flips under both ring locks, and every
  EL0 ring touch re-reads it under the lock it mutates under; a check outside
  the lock is the window the take closed. Its wake set must reach every
  parked EL0 party (`c2s.wrendez`, `s2c.rendez`, both role lists,
  `poll_list`), and the take must test before it writes (a second attach is
  refused and the first mount left alone).
- **Identity fail-closure**: every accessor revalidates magic — a freed
  conn must degrade to "no identity", never a stale tag.

## Seams

None open on this surface. One adjacent item is deliberately a caveat,
not debt: the future server-side deadline (below) is an unbuilt feature
with no v1.0 consumer, fail-closed by construction — not owed work. (The
client-side poll story sat beside it under the same label until
2026-09-21; it WAS owed — pouch 0039 gave it a consumer and the ci fleet
went red on it the same day.) The devsrv-side seams
([[seam-srv-registry-lifecycle]], [[seam-srv-9p-connect-unit]]) bound
this surface's blast radius but live there.

## Caveats

- **"Client-side poll is fail-closed, not built" — this dossier said so
  until 2026-09-21, and only the second half was true.** The fail-closed
  guard (`srv_handle_poll` → `POLLNVAL`) sits on the `KObj_Srv` path, and
  no client has held a `KObj_Srv` connection since stalk-3b moved the
  client endpoint to a `CSRVCLIENT` Spoor. On the path clients actually
  hold, `devsrv_poll` sent them to the SERVER-endpoint sample: `POLLIN`
  from the client's own unread request (the following read then blocked),
  no wake on the reply. A guard on a dead path reads exactly like a guard.
  Built now (Poll, above); the 9P hot path pays for it with one
  uncontended list-lock pair per recv and per reply.
- **A new ring mutator without a list walk is a lost wake for ONE
  endpoint that the OTHER endpoint's tests cannot see.** Enumerate
  `chan_ring_write` / `chan_ring_read` call sites when touching this file.
- **A future server-side deadline needs a signal**: the TIMEDOUT
  branches in the deadline-0 blocking sends are defense-in-depth dead
  code; arming a real deadline there requires a caller-visible
  `server_timed_out` analog or `write_full` just re-parks
  ([[fnd-348-r1-f4]]).
- The deadline field is read locklessly — the set-before-op discipline
  (one serialized op-driving thread) is the soundness argument.
- The non-blocking `srvconn_client_send` / `srvconn_server_send` have
  ZERO production callers post-CF-3B (devsrv routes both endpoints to
  the blocking variants; the 9P client uses `send_frame`) — they remain
  as test surface and as the poll-edge reference semantics.
- The threaded tests wait on the OBSERVABLE (`SC_YIELD_UNTIL` budgets),
  never on a single `sched()` — the bare-yield shape stopped holding
  under SMP placement (a woken peer can land on another CPU; surfaced
  as a 1-in-10 ubsan-smp8 failure of `teardown_wakes_blocked`,
  2026-07-20). A genuinely lost wake still fails: the budget expires and
  the unchanged assert fires (revert-probed by deleting the teardown
  wake). Task #77 tracks the same pattern suite-wide.

## Provenance

(generated from incoming `touched` edges — shaped by
[[chg-2026-05-19-srv-birth]] (the a3a transport + a3c identity),
[[chg-2026-05-26-16c-attach-srv]] (`kernel_attached`),
[[chg-2026-06-03-stalk3b-open-connect]] (embedded-client retirement →
pure transport), [[chg-2026-06-24-348-s2c-blocking]] (the s2c blocking
send), [[chg-2026-06-24-349-flow-control]] (the EAGAIN contract on
`send_frame`), [[chg-2026-07-08-cf3b-bulk-ring]] (heap rings + classes +
the role park + the blocking client send), and (L) the Haul identity
cape (`cape`).)

## Tests

Each move of a byte tells the other side's pollers and its blocked reader or writer
(`srvconn.each_move_tells_the_pollers`, `srvconn.a_try_wakes_a_blocked_reader`), and a writer on a
full c2s ring ends with the connection (`srvconn.what_ends_a_clients_write`).

The poll contract's tests live with the real `sys_poll_for_proc` in
`kernel/test/test_poll.c`: `poll.devsrv_client_row` (every bit of the
client row against the server row on one connection, incl. the defect
itself — a client is NOT readable because its own request is unread),
`poll.devsrv_client_wakes_on_reply_only` (a parked client poller sleeps
THROUGH the c2s-fill and c2s-drain walks — `poll_total_resleeps` moves —
and wakes on the reply), `poll.devsrv_server_pollout_wakes_on_client_drain`,
`poll.devsrv_client_kernel_attached_pollnval`,
`poll.timeout_survives_a_busy_list`.

`kernel/test/test_srvconn.c` — 17 `srvconn.*` cases (roster verified
against `kernel/test/test.c`, 2026-12-28): `create_destroy` · `roundtrip` ·
`nonblocking_backpressure` · `ring_capacity` · `recv_blocks_then_wakes` ·
`server_send_blocks_then_drain_wakes` (#348; non-vacuous — pre-fix
returned 0, no park) · `recv_deadline_timeout` · `teardown_eofs` ·
`teardown_wakes_blocked` (revert-probed against the teardown wake) ·
`bulk_ring_class` (CF-3 B; carries the freeb-wedge big-frame regression)
· `client_send_blocking_backpressure` · `a_blocking_read_wakes_a_blocked_client`
· `client_send_blocking_poll_edge`
(the F1 regression — a poller parked on the empty ring must wake WHILE
the >cap send is in flight) · `role_park_second_writer` (A-then-B frame
atomicity) · `role_park_second_reader` ·
`role_timeout_keeps_the_holders_role` (a contender timed out at the role
wait leaves the role with its sleeping holder) · `ctl_counters` · plus the
srv_client byte-mode
suite exercising these rings end-to-end (listed under
[[sub-kernel-devsrv]] Tests). The remote mark's carry is covered there
(`srv_client.remote_post`: a remote service mints marked conns, a plain one
plain conns) and at the attach (`9p_srvconn_transport.remote_attach`,
[[sub-kernel-ninep-attach]]). Threaded cases use the cooperative harness
+ the #109 terminal-park reap handshake + `SC_YIELD_UNTIL` observable
waits.


## Private progress witness (AS-1)

The nonblocking-backpressure kernel test also drives a fresh, exclusively owned
connection through the real p9_srvconn_progress_ops adapter: byte-at-a-time
version/attach, busy reader-role refusal, captured principal, full-response-only
readiness, terminal abort and a peer reference surviving local release. The
adapter reuses srvconn_io_nonblock and srvconn_teardown; it acquires/releases no
reference itself. This preserves the ordinary final-reference charge rule.
Private Loom admission/retirement is not activated by the fixture; progress
and qualification are tracked in docs/ASYNC-SERVICE-STATUS.md.
