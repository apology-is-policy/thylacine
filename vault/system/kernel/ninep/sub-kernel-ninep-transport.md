---
id: sub-kernel-ninep-transport
type: sub
title: "9P transport core + backends"
parent: moc-kernel-ninep
code: [kernel/9p_transport.c, kernel/9p_spoor_transport.c, kernel/9p_srvconn_transport.c, kernel/9p_transport_loopback.c, kernel/9p_transport_mq.c, kernel/include/thylacine/9p_transport.h, kernel/include/thylacine/9p_srvconn_transport.h, kernel/test/test_9p_srvconn_transport.c, tools/test-9p-progress.py, tools/host-tests/9p-progress.c]
audit: hard
guarded-by: []
validated-by: [prose, gate-smp]
locks: []
hazards: [haz-shared-stream-desync]
abis: []
design: []
created: 2026-07-31
updated: 2026-12-26
---
## Purpose

The frame-aware byte pipe between [[sub-kernel-ninep-session]] and whatever
carries the bytes. The core (`9p_transport.c`) does framing validation and
partial-read aggregation; a backend vtable (`struct p9_transport_ops`)
supplies `send`/`recv`/`close`, a mandatory readiness op `recv_ready`, a
NULL-permitted room sample `send_ready`, and a `hangup`, a `gone` and a `deadline`, all
NULL-permitted. Four backends exist: **srvconn** (the production one — every live mount:
Stratum system FS, per-user homes, netd `/net`, corvus), **spoor** (a
Spoor-pair adapter; the SYS_ATTACH_9P pipe path), **loopback** (the
single-slot synchronous test responder), **mq** (the multi-in-flight
byte-FIFO test transport, Loom-6c — the harness the single-slot loopback
structurally could not provide).

## Contract

```
struct p9_transport_ops {
    int  (*send)(void *ctx, const u8 *buf, size_t len);
    int  (*recv)(void *ctx, u8 *buf, size_t cap);
    int  (*close)(void *ctx);
    bool (*recv_ready)(void *ctx, struct poll_waiter *pw);  // MANDATORY
    int  (*recv_now)(void *ctx, u8 *buf, size_t cap);       // MANDATORY
    bool (*send_ready)(void *ctx, size_t need, struct poll_waiter *pw); // NULL-permitted
    void (*hangup)(void *ctx);                              // NULL-permitted
    bool (*gone)(void *ctx);                                // NULL-permitted
    u64  (*deadline)(void *ctx);                            // NULL-permitted
    bool (*server_starved)(void *ctx);                      // NULL-permitted
    void *ctx;
};
```

- `send` contract: satisfy the full request or fail — with ONE sanctioned
  exception: `P9_TRANSPORT_EAGAIN` (**-11**) means *transient all-or-nothing
  back-pressure, zero bytes pushed* (#349). The core's `do_send` accepts
  EAGAIN only at `sent == 0`; a mid-frame EAGAIN latches ERROR (a stranded
  fragment would desync the shared stream). A failure has two names:
  `P9_TRANSPORT_HUNGUP` (**-32**, 2026-12-21) when the other end closed (a torn
  srvconn, a pipe with no reader), `-1` for the rest. It latches ERROR as `-1`
  does and only names the reason, which the client's death carries on
  ([[sub-kernel-ninep-client]], [[inv-i29]]).
- `recv` contract: read(2)-like — partial reads allowed; `0` = EOF; `-1` =
  error (srvconn: also its handshake deadline, the one caller-set deadline).
- `recv_ready` (LOOM.md 8.6, 2026-10-06): whether a recv now would not block
  -- bytes are waiting, or the next recv returns at once with an EOF or an
  error. With `pw` non-NULL it files `pw` on the backend's readiness list in
  the same critical section as the sample (register-then-observe, I-9), and
  every arrival walks that list, so a byte that lands after the sample finds
  the hook. It is called under `c->lock` ([[sub-kernel-ninep-client]]), so it
  must not sleep and may take only locks ordered after `c->lock`, as `hangup`.
  The caller unregisters `pw` before the backend is freed. It is what lets a
  waiter with no reply of its own read only over a ready stream: the fan-in
  waiters (the Loom `ENTER`, the SQPOLL kthread, the
  [[sub-kernel-ninep-dev9p-poll]] kthread) pump a client only when it says
  ready and otherwise sleep on the hook. `p9_transport_init` refuses an ops
  table without it; `p9_transport_recv_ready` is the core's forwarder.
- `send_ready` (vote M65, 2026-12-02; mandatory since 2026-12-25): whether a send of one
  whole frame of `need` bytes would not back-pressure now -- the frame fits,
  or the next send fails at once (a torn or closed backend). With `pw` it
  files the hook on the backend's room list in the same critical section as
  the sample; every drain of the client->server direction walks that list,
  as does whatever fails the next send at once, and nothing else does (vote
  M66, 2026-12-03). Called under `c->lock`, like `recv_ready`. Every sender asks it before it
  builds (ARCH 21.13), and one that is told no waits on the hook beside reply progress
  ([[sub-kernel-ninep-client]]): a server
  may read requests and hold their replies, and the room it frees is
  announced by no reply. Its yes binds: the push comes in the same hold of `c->lock`, and a
  refusal then ends the session as a stranger's bytes in the stream. So a backend that fails
  the next send at once says yes, and so does one that takes every frame (the loopback, the
  Loom protocol client's unused table, a spoor transport whose tx is no pipe). The mq double
  files the hook too, on a list of its own that `p9_mq_loopback_make_room` walks: a server that
  reads and answers nothing.
  `p9_transport_init` refuses an ops table without it. `p9_transport_send_ready` forwards it
  (a CLOSED transport is ready).
- `recv_now` (LOOM.md 8.6, the 2026-10-06 S-3 amendment): read what is
  waiting, never sleeping -- `1..cap`, `0` EOF, `-1` error, or
  `P9_TRANSPORT_EAGAIN` when nothing is. A sender that waits as the reader reads with it alone
  (audit round 25; it must agree with `recv_ready`, or that sender spins or sleeps), and so does
  the pump, so no
  server that stops inside a frame, and no other holder of a pipe's read end
  that takes the bytes a readiness sample saw, can hold a waiter in a recv.
  srvconn: `srvconn_client_recv_now` (s2c without its parks; EAGAIN also while
  another reader holds the role). Spoor: `pipe_read_now` on a pipe (the read
  end's `O_NONBLOCK` is EL0's, left alone); any other Dev is refused (`-1`):
  its read may sleep, and its poll, absent or coarser than the read, cannot
  promise otherwise (round 2, P3-2; such a transport is kernel-internal and
  reads with `recv`). Loopback / mq: an empty stage or FIFO is EAGAIN
  where their `recv` reads it as EOF. `p9_transport_init` refuses an ops table
  without it.
- `hangup` (ARCH 21.10, "A death hangs up", 2026-10-05): hang up the
  client-to-server direction of a session that has died, so the server reads
  EOF once it has drained what was sent. The 9P client calls it once, on the
  edge of its death, under `c->lock` ([[sub-kernel-ninep-client]]), so it must
  not sleep and may take only locks ordered after `c->lock`. It is idempotent
  and reference-neutral: recv and close still work after it. The core's
  `p9_transport_hangup` skips a NULL op and a CLOSED transport, whose backend
  has already let go of what it would hang up. An ERROR transport still hangs
  up: ERROR is the core's verdict on the stream, not a release of the backend.
- `gone` (2026-12-24; NULL-permitted): whether an op sent now is lost, because the send
  fails at once or because nobody is left to answer it, asked without sending. For a client about to answer from its cache, which would not find
  out ([[sub-kernel-ninep-client]]'s `p9_client_is_gone`). A ring with no room is not
  gone. A backend without the op reads as gone, the answer that costs a walk and is
  never wrong; `p9_transport_gone` says the same of any transport that is not OPEN.
  Same lock rule as `hangup`.
- `deadline` (vote M70, 2026-12-07; NULL-permitted): the instant
  (`timer_now_ns`) at which the backend's blocking recv gives up, 0 for none.
  While the session is not yet OPEN, the 9P client's wait for room
  ends there too ([[sub-kernel-ninep-client]]), so a server that answers
  Tversion before it reads its requests and then goes quiet cannot hold the
  handshake past its recv's deadline, nor can one that answers a Tattach not yet sent.
  Called under `c->lock`: it must not sleep or take a lock.
  `p9_transport_deadline` answers 0 for a NULL op and for a CLOSED transport,
  whose next send fails at once. Only srvconn has one; spoor, loopback and mq
  set NULL, and the designated-initializer tables zero it.
- `server_starved` (2026-12-23; NULL-permitted): whether bytes stand in the
  backend that a server waited in vain to have read. True from the end of its
  grace over a full backend until the last byte is read or the backend hangs
  up, also after the server's own write has ended: the pump thread takes the
  false for "nothing left to read" and lets the session go. Called under the session
  registry's lock: no sleep and no lock. Of the real ones only srvconn has one
  (`srvconn_server_starved`, one atomic read); the mq loopback's reads a flag that
  a test sets (`p9_mq_loopback.starved`). The four builders fill their
  table field by field over an uninitialised struct, so a new op must be set in
  each.
- Core API: `p9_transport_init/destroy/close` (close idempotent; destroy
  clobbers `P9_TRANSPORT_MAGIC` and does NOT call the backend close),
  `p9_transport_send` (validates `header.size == len` first),
  `p9_transport_recv` (aggregates exactly one frame into the caller-provided
  `recv_buf`), `round_trip`, `exchange` (send+recv+session-dispatch — the
  pre-#841 synchronous composition, still used by tests).

## Mechanism

**Frame aggregation** (`do_recv`): phase 1 loops `ops->recv` until the
7-byte header is in hand; peeks `size`; rejects `size < 7` and
`size > recv_cap`; phase 2 loops until `size` bytes total. Any `≤ 0` from
the backend mid-frame latches ERROR — a half-consumed frame is unrecoverable
on a shared stream ([[haz-shared-stream-desync]]). The ERROR state is
sticky: no automatic recovery; the owner destroys and re-establishes at a
higher layer.

**The srvconn backend** (production; wraps a byte-mode `struct SrvConn`'s
c2s/s2c rings):

- `send` → `srvconn_client_send_frame`: ALL-OR-NOTHING (whole frame or
  nothing — with #841 pipelining the c2s ring can transiently hold an
  undrained prior frame, and a partial write would strand a fragment).
  `0` (full-but-alive ring) maps to `P9_TRANSPORT_EAGAIN`; `-T_E_PIPE` (the
  conn is torn) to `P9_TRANSPORT_HUNGUP`; any other `< 0` (framing) to `-1`.
- `recv` → `srvconn_client_recv`: BLOCKING; `0` = EOF (conn torn, no
  residual bytes), `-1` = deadline lapse or bad args. **Deliberately NO
  auto-arm of a per-op deadline** — the 16c R1-F2 auto-arm was REMOVED at
  #841: with the pipelined elected reader, a per-op recv timeout abandons
  one in-flight op and desyncs the byte stream shared by every Proc (the
  stalk-3c root cause). The deadline is caller-set: the handshake arms
  `SRVCONN_HANDSHAKE_DEADLINE_NS`, then [[sub-kernel-ninep-attach]] clears
  it to 0 (block until reply / EOF / death; death-interruptible per #811).
- `close`: `srvconn_teardown` + `srvconn_unref` — EOFs both rings so the
  server-side worker (stratumd's per-conn thread) wakes and exits. Runs at
  the LAST attach-session unref (with `kernel_attached` set, a userspace
  close of the KOBJ_SRV handle skips teardown — the rings are load-bearing
  for the kernel client; the adapter's close is the one legitimate
  teardown site). `p9_srvconn_transport_destroy` clobbers magic but does
  NOT unref — close-before-destroy is the discipline.
- `recv_ready` → `srvconn_poll(cn, client, POLLIN, pw)`: ready on s2c bytes or
  the torn conn's HUP/ERR, sampled under `c2s.lock` + `s2c.lock` with the hook
  filed on `cn->poll_list`, which every ring mutation walks. Only the teardown
  sets `eof`, and it sets both rings' together, so ERR never reports a stream
  whose recv would still block. Witness:
  `9p_srvconn_transport.recv_ready_tracks_s2c`.
- `send_ready` → `srvconn_client_send_ready(cn, need, pw)`: c2s free space
  >= `need` (or c2s at EOF, or `need` past the ring: the send fails at once),
  sampled under `c2s.lock` with the hook filed on `cn->room_list`, which
  devsrv's three server reads of c2s (`srvconn_server_recv`,
  `srvconn_server_recv_blocking`, `srvconn_io_nonblock`) and the teardown
  walk. Witnesses: `9p_srvconn_transport.backpressured_send_wakes_on_room` (the park, drained by a 9P-mode read), `..._blocking_drain` and `..._nonblock_drain` (the park, drained by a byte-mode blocking read and by an `O_NONBLOCK` read), `..._self_pump` (no reader elected: a reply read with c2s still full, then the drain), `..._observe_park` and `..._observe_pump`, and `9p_srvconn_transport.room_wakes_a_reader_inside_a_frame`.
- `deadline` → `srvconn_client_deadline(cn)`: the conn's client deadline, the
  one its recv reads (the attach arms the handshake's and clears it once the
  session is OPEN). A bad adapter answers 1, a past instant, which ends the wait
  at once.
- `hangup` → `srvconn_teardown` alone: EOF on both rings and every party
  woken, so the server's worker leaves its serve loop at the death rather
  than at the last unref. It frees nothing; the adapter's ref stays for
  `close`, whose own teardown is then a no-op. The teardown takes `cn->lock`
  around one store, then `c2s.lock` and `s2c.lock` nested, and wakes outside
  the channel locks ([[lock-9p-client-c-lock]]). Witness:
  `9p_srvconn_transport.death_tears_down_the_conn`.
- `gone` → `srvconn_poll`'s POLLERR, the c2s EOF that a send meets first. The
  teardown sets it under the channel lock whichever end tore the conn, replies left to
  read or not. Witness: `9p_srvconn_transport.gone_when_the_server_goes`.
- `p9_srvconn_transport_conn(client)`: the magic-gated downcast the pts
  registry, SYS_SRV_PEER and a voucher's client use (the last takes a reference
  of its own while the caller's file keeps the session) — every transport ctx struct leads with a
  distinct u32 magic at offset 0, so a non-srvconn backend fails the check
  instead of mis-casting (both properties are `_Static_assert`-pinned in
  `9p_attach.c`: magics distinct, magic at offset 0 in both adapter types).

**`gone` on the spoor backend** is POLLERR on the tx pipe (no reader) or POLLHUP on the rx
pipe (no writer): haul's down pump closes the reply side and leaves the other open. Replies
still in the rx ring answer ops already sent. Anything but two pipes reads as gone. Witness:
`pipe.tx_with_no_reader_is_a_gone_peer`.

**The spoor backend**: routes `send` → `tx_spoor->dev->write` (looping on
short writes) and `recv` → `rx_spoor->dev->read`, offset 0 throughout
(stream semantics). `owns_spoors` decides whether close clunks the pair
(idempotent: pointers cleared before clunking; `rx != tx` guarded for the
duplex case). Its `recv_ready` asks the rx Spoor's own Dev `poll` (POLLIN,
or the HUP/ERR of a closed writer, whose recv returns EOF at once); EL0
attaches pipes only (`sys_attach_9p_ends_are_pipes`), whose poll files the
hook with its sample under the ring lock. A Dev with no `poll` cannot say, so
it reads as ready: an op's own reader waits in its recv, and a sender that waits as the
reader ends the session, since `recv_now` refuses such a Dev (the tests' mocks only). Its `send_ready` asks the tx pipe whether the
whole frame fits (`pipe_frame_fits`, the `CNBFRAME` write's own test under the
ring lock, the hook filed on the ring's room list with the sample; votes M65,
M66); a tx that is not a pipe
(a kernel-internal caller's non-blocking mock) takes every frame, so the answer is yes.
Its `hangup` calls
`pipe_hangup_write` on the tx, so the server's reader drains what was sent
and then reads EOF while the endpoint stays with the transport until close
([[sub-kernel-pipe]]). The hang-up's walk of the tx room list wakes a
self-pumping sender at a death from another thread (its reply hook is on
the rx ring), as the client's own walk of the waiting senders does: witness
`spoor_transport.backpressured_self_pump_ends_at_a_death`; of the hang-up's walk alone,
`poll.pipe_room_walk_under_a_client_lock_is_owed`. Only a pipe can be hung up without closing it; any
other tx (the tests' mock) is left alone, and its server learns of the death
at the close. Witness: `pipe.client_death_hangs_up_the_tx_pipe`. Its `gone` is the tx
pipe's POLLERR, no reader left; any other tx cannot say and reads as gone.

**The loopback backend** (test): `send` invokes a responder function that
synthesizes the reply into a caller-provided staging buffer; `recv` drains
it in `chunk_size` pieces (forcing the partial-read paths); refuses a send
while a prior response is undrained (a test-discipline check real backends
don't have); `p9_loopback_force_eof` drops the staged reply to simulate peer
death. Readiness is a staged reply, a forced EOF or a close: an empty
loopback models a real transport's blocking recv and reports not ready. The
`ready_list` is walked where a reply is staged, at a forced EOF, at the close
and at the destroy. Its `hangup` only counts
(`lb->hangups`), so a test can require one hangup per death however many
paths find the session dead.

**The mq backend** (test, Loom-6c): a spinlocked linear byte-FIFO staging N
replies concurrently — the multi-in-flight harness. Knobs the audits lean
on: `eagain_budget`, a ring that is full and alive. While it lasts `send_ready` says no,
files no hook, and counts the refusal (`refusals`); it falls by one with each reply read
after such a no, so a sender that asks waits for N replies, and with each push refused
(`P9_TRANSPORT_EAGAIN`, nothing synthesized), so one that does not ask is refused N times (a real full ring
drops nothing). Both decrement it under the mq lock, so a test sets and
reads it through `p9_mq_loopback_set_eagain_budget` /
`p9_mq_loopback_eagain_budget`, which take that lock; only a responder,
already under it, stores it directly. A plain store from a test thread can
be overwritten by a send in flight: the closer tests' unstall stored 0
while a closer's job was sending, the decrement left the budget near 2^32,
the next send met EAGAIN and self-pumped an empty FIFO (EOF here), and the
session died (2026-10-14: `p9_closer.kill_in_final_close_keeps_exit`'s
smp8 red, about one trial in 6,000). The other knob the audits lean on is
the **#375 scribble knob** (`scribble_buf`/`len`/`arm`, armed through
`p9_mq_loopback_arm_scribble` and read through
`p9_mq_loopback_scribble_armed`, as a recv decrements it under the same
lock): on the next recv — which runs inside the client's pump/park window
where `c->lock` is dropped — overwrite the given buffer with 0x5A,
deterministically modeling a peer rebuilding the shared `out_buf`;
`9p_client.room_wait_comes_before_the_build` is built on it: a frame built before the wait
would go out scribbled.
A read of either knob on a loopback that is not live dies: every value is
one a test may arm, so none can stand for "not live". The destroy takes
the lock too, as a test whose wait for its closer ran out destroys the
loopback while that closer may be inside a send or recv. The ring resets
head/tail to 0 on full drain. Readiness is `closed` or a
non-empty FIFO, sampled under its lock with the hook filed on `ready_list`,
which every append, the close and the destroy walk; a test that appends a
reply by hand must walk it too, or a fan-in waiter sleeps over it
(`np_inject_rread` / `mq_inject_rread`). It has no `hangup`, and nor
does the closer test's stall wrapper, whose inner op would take the
wrapper's ctx.

## Data structures

`struct p9_transport`: magic `0x50395452` "P9TR", state
(INIT/OPEN/CLOSED/ERROR), ops (by value — the ctx pointer must outlive the
transport), recv_buf/cap (caller-provided, sized to the negotiated msize by
the attach layer), last_recv_len, counters. Adapters: `p9_spoor_transport`
(magic "P9ST", tx/rx Spoor pointers, owns flag), `p9_srvconn_transport`
(magic "P9SC"-class value, one SrvConn pointer + one srvconn_ref),
`p9_loopback` (magic "LBK0"), `p9_mq_loopback` (magic "MQL0"-class,
`P9_MQ_RING_CAP` ring + scratch + knobs).

## Concurrency

**A backend's list walk under the client's lock is deferred** (the poll chunk,
2026-10-28, [[chg-2026-10-28-poll-hook-walks]]): the loopback and mq backends' `ready_list` walks (send,
close, forced EOF) go through `poll_wake_deferred(&ready_owed)`, which owes the
walk while the caller holds `c->lock` and walks at once otherwise
([[spec-poll-defer]]). Both are WAIT owners: their destroys walk the list
themselves and then `poll_deferred_await` the record. The srvconn and pipe
backends' endpoint lists are REF owners ([[sub-kernel-srvconn]],
[[sub-kernel-pipe]]).

The core is lock-free and single-caller by contract — the client serializes
sends under `c->lock` and gives the recv side to exactly one elected reader
at a time ([[sub-kernel-ninep-client]]). The mq backend carries its own
spinlock because the multi-in-flight tests drive it from concurrent
contexts. The srvconn backend's blocking recv inherits srvconn's
rendez/deadline machinery ([[sub-kernel-srvconn]] documents it — the
transport only forwards). `recv_ready` runs under `c->lock` and takes the
backend's own locks under it: srvconn's `c2s.lock` -> `s2c.lock` -> the
`poll_list` lock, the pipe's ring lock, the loopbacks' list lock (the mq's
under its spinlock).

## Invariants enforced

None directly — the transport upholds the *framing* precondition the
session's I-10/I-11 reasoning rests on (a frame boundary is never split or
merged), and the EAGAIN-at-zero-bytes contract is the premise that makes
the session's `retract_unsent` (#52) I-10-safe. Both are prose + test
validated; the spec models neither (below the abstraction —
[[spec-9p-client]]).

## Error paths

Core: `-1` + ERROR latch on backend failure (`P9_TRANSPORT_HUNGUP` when the
backend named it so), header.size mismatch (send),
short/oversize frames (recv), mid-frame EAGAIN, backend over-claiming
(`n > requested` — a backend bug check on both directions). EAGAIN
propagates ONLY from `p9_transport_send` at zero-bytes-pushed. Close is
idempotent; ops on a non-OPEN transport refuse.

## Performance

Send: one backend call per frame in the common case. Recv: ≥ 2 backend
calls (header + body) against srvconn's ring — absorbed by the ring sizes
(CF-3 B: 2× the msize class, so a whole frame fits; the reader is
interruptible only at frame boundaries because a whole frame never blocks
mid-way against a live server).

## Prosecution

- **The EAGAIN classification boundary**: EAGAIN accepted anywhere past
  `sent == 0` (core) or returned for a partial ring accept (backend) breaks
  the all-or-nothing premise → stream desync AND unsound #52 tag reclaim.
- **Deadline auto-arm regressions**: re-introducing a recv-side per-op
  deadline in the srvconn backend re-creates the stalk-3c shared-stream
  desync the #841 restore fixed (the 16c R1-F2 fix was deliberately
  REVERSED — see Caveats).
- **kernel_attached teardown asymmetry**: userspace close suppressed,
  server-side close honored, adapter close = the one teardown site; a
  change that tears down on the userspace path EOFs a load-bearing mount
  (the 16c smoking gun), one that suppresses the server path hides a dead
  peer behind an unbounded block.
- **The readiness contract**: a `recv_ready` that samples before it files
  the hook, or a backend arrival path that does not walk the list, loses the
  wake of a fan-in waiter asleep over a now-ready stream (I-9); one that
  reports an EOF or an error as not ready leaves a waiter hooked on a dead
  stream; one that reports ready over a stream whose recv would block puts
  that waiter in a blind recv (`NoBlindRecv`, `specs/loom_role.tla`).
- **The magic-downcast contract**: every new adapter type MUST lead with a
  distinct u32 magic at offset 0 (the `_Static_assert` pair in
  `9p_attach.c` enforces both halves for the current two).
- **Adapter/ctx lifetime**: the ops struct captures `ctx` by value-pointer;
  an adapter freed before its transport is a dangling vtable
  (`attached_destroy_inner` orders destroy-before-kfree for exactly this).

## Seams

- The 16c-F6-class multi-thread territory race and the F11/F13 hygiene
  items recorded at the 16c round live on the attach/territory surfaces,
  not here (see [[sub-kernel-ninep-attach]]).
- A hung TRUSTED server now blocks a steady-state caller indefinitely
  (death-interruptible) by design; the untrusted/remote-server story
  (deadlines, reconnect) is the same v1.x envelope as
  [[seam-845-untrusted-server]] / [[seam-90-hung-server]].

## Caveats

- **History note the code carries**: `srvconn_transport_recv` once
  auto-armed `OP_DEADLINE_NS` (16c R1-F2, refined at 16c R2-F1R2). #841
  removed it wholesale — the fix that was correct for the serial client
  became the bug under pipelining. The Record plane holds both moments;
  today's truth is caller-set deadlines only.
- **The Loom-4 deadline ops are gone (2026-10-06).** `set_recv_deadline` /
  `recv_timed_out` (NULL-permitted) let the SQPOLL and dev9p poll kthreads
  pump with a frame-boundary deadline, and `p9_client_recv_is_deadline_capable`
  gated an SQPOLL ring's registration on them. A waiter that reads only over
  a ready stream never blocks at a boundary, so `recv_ready` replaced them and
  a pipe-attached mount may now back an SQPOLL ring.
- ERROR is sticky; `p9_transport_exchange` is the legacy synchronous
  composition (tests only — the client's engine bypasses it).
- The loopback's staged-response + refuse-second-send discipline makes it
  structurally single-in-flight; multi-in-flight coverage REQUIRES the mq
  backend ([[seam-841-mi-harness]] tracks the still-owed cross-Proc SMP
  variant).

## October 4 broad qualification

The fresh AS-1/TLS matrix on8542dbb4b completed50/50 clean boots: ten each
at default CPU1/4/8 and kernel-UBSan CPU4/8. Every row records zero corruption,
external-kill, inject-miss, timing and other classifications. The wrapper exited0,
restored all four protected drafts, released Mac, and the separate log/pin
check verified every individual boot, five summaries, original source hashes
and empty index. Evidence: work/oct4-async-service/as-r3/matrix-fixed/verified.json
and smp.log. This qualifies the transport helpers and TLS correction, not private
Loom runtime, clipboard activation or a fresh graphical/Pi/min-display run.

## Provenance

(generated from incoming `touched` edges — shaped by P5-transport,
P5-spoor-transport, 16c [[chg-2026-05-26-16c-attach-srv]], #841/#349/#375
on the srvconn arm, Loom-4 deadlines, Loom-6c mq, CF-3 B ring classes; the
2026-10-06 multi-client Loom chunk replaced the deadlines with `recv_ready`.)

## Tests

`kernel/test/test_9p_transport.c` (~10 cases: lifecycle, round-trip,
framing rejections, partial-read aggregation via chunk_size=3,
backend-error latch, idempotent close, exchange-driven handshake/walk,
`9p_transport.loopback_recv_ready`, and an init refusal of a NULL
`recv_ready`) +
`kernel/test/test_9p_spoor_transport.c` (~10: routing, ownership-close
semantics, transport-core composition, the end-to-end
session+transport+spoor handshake) + the srvconn arm's coverage riding
`test_9p_srvconn_transport.c` (`second_attach_refused`: a second attach on a
taken conn writes nothing and leaves the first mount intact;
`kernel_attached_skips_teardown_on_handle_close`
incl. the 16c-F8 part-3 adapter-close leg, `recv_ready_tracks_s2c`) and the
client suites
(`9p_client.send_backpressure_*`, `9p_client.loom_multi_inflight_*` — the
mq consumers). The death hangup has one witness per backend that has one:
`9p_client.death_hangs_up_once` (loopback),
`9p_srvconn_transport.death_tears_down_the_conn` (srvconn) and
`pipe.client_death_hangs_up_the_tx_pipe` (spoor over a real pipe). A send that
meets a closed end: `pipe.tx_with_no_reader_is_a_gone_peer` (spoor, `-EPIPE`
from the pipe, a frame accepted before as its control) and
`9p_srvconn_transport.sender_meets_the_gone_server_async` / `..._sync`.
mq consumers).


## Private nonblocking progress (AS-1)

`p9_transport_progress` adds resumable frame cursors to this same transport
layer. It accepts only a fresh OPEN transport and transitions it to PROGRESS;
legacy I/O and close refuse that mode. A dedicated try-vtable has partial byte
counts, EAGAIN, EOF and terminal errors; it cannot hide a blocking callback.
One step invokes at most one callback, copying no more than negotiated msize.
TX storage is borrowed unchanged through completion/abort. RX reads exactly one
header/body, preserving partial offsets across EAGAIN and leaving coalesced
successor frames in the pipe. Oversize/EOF/error aborts the entire private stream.

How it ended is kept (`hungup`; operator, 2026-12-25; the kernel half not booted yet): an EOF between two
frames answers `P9_TRANSPORT_HUNGUP`, one inside a frame -1. A send that the peer's going refused is
`P9_TRANSPORT_HUNGUP` and ends nothing: it sets `peer_gone`, the backend's send is not called again, and the
reader takes what the peer had sent before and then says how the stream ended. A backend with nothing to say
after such a refusal is at its end too, so a driver cannot wait for ever. The handshake has nothing owed to
read while it sends, so there a refused send is the clean end at once: `-T_E_NODEV`, a torn reply `-T_E_IO`,
and a refusal keeps the server's errno, ENODEV included, with `hungup` clear.

`p9_handshake_progress` composes those cursors with the existing session engine.
It uses native empty uname/aname and a captured principal, shares version/tag/fid
validation, and reaches READY only on complete Rattach. When a frame's last byte
goes it records the frame on the wire (`p9_session_mark_sent`, the tag peeked from its
output buffer; a no-op for the Tversion's NOTAG), as every push does (R21, 2026-12-08),
though it reads its own replies and never reaches the client's demux. Deadline is absolute.
Abort is local and idempotent; it sends no Tflush/Tclunk, never drops storage or
pretends retained server endpoint references disappeared. SrvConn's adapter uses
srvconn_io_nonblock and srvconn_teardown. Caller supplies exclusive ownership,
serialization and pinned lifetimes; public private-scope admission is not enabled.

`tools/test-9p-progress.py` links actual sources and exercises every partial byte
boundary, malformed/coalesced frames, cancellation, deadlines, captured identity
and errno limits, a peer that goes at every byte of a reply and of the handshake. It detects 20 intended source mutations, each matching one
site (EAGAIN's send and receive arms are separate mutants). --sanitize accepts
CC/CFLAGS for a working host sanitizer toolchain. The session's tag table
allocates through host `kmalloc`/`kfree` doubles, and `mm/slub.h` reaches
`atomic_lse.h` through the host-env double ([[sub-substrate-gates]]). The fixture's
backend supplies the mandatory `recv_ready` and `recv_now` as sentinels that fail
when called, since the byte-boundary engine reads only through its try ops. The
`version:` mutants compile a mutated copy of `9p_session.c` from a temporary
directory, so its quoted includes resolve through `-iquote kernel`. The real-channel guest witness
is the expanded srvconn.nonblocking_backpressure test. These are bounded fixture
claims, blind to future Loom table admission/retirement and full concurrent use.
See docs/ASYNC-SERVICE-STATUS.md for measured qualification and remaining work.

## Request-driver integration and zero deadline

The private p9_client driver now owns resumable framing through version/attach
and subsequent RPCs, alternating TX/RX visits. Its client lock serializes progress
with abort; no shared legacy session is terminally cancelled through this path.
Handshake deadline0 means none (AS-R6 correction); a nonzero absolute deadline
still expires regardless of partial peer progress. Host framing12mutants and
zero-deadline control pass; native request fixture covers the same handshake.
No private Loom activation or global transport policy change follows.
