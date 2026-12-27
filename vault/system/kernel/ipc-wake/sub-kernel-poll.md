---
id: sub-kernel-poll
type: sub
parent: moc-kernel-ipc-wake
title: "poll — one thread waiting on N readiness sources"
code: ["kernel/poll.c", "kernel/include/thylacine/poll.h", "kernel/test/test_poll.c"]
audit: hard
guarded-by: [inv-i9]
validated-by: [spec-poll, spec-poll-due, spec-poll-walk, spec-poll-owed, spec-poll-defer, spec-tsleep, gate-smp]
locks: [lock-poll-list, lock-rendez, lock-wait, lock-timerwait]
created: 2026-08-01
updated: 2026-12-26
---
## Purpose

`poll(fds, nfds, timeout_ms)` parks the caller until one of N fds is
ready or the timeout lapses. A `Rendez` is single-waiter and a thread
can wait on only ONE, so poll does not make Rendez multi-waiter: the
poller sleeps on its OWN private stack Rendez via `tsleep`, and
installs a lightweight `poll_waiter` hook on each polled object's
embedded hook list. Producers walk the list at every readiness edge.
This is the primitive under every select/poll-shaped consumer — the
`/srv` servers, netd's event loop via the pouch 0018 translation, the
dev9p.poll bridge's userside. Since #98 (NP-4c, 2026-09-28) an fd whose
readiness lives in a server is SAMPLED by a snapshot its server answers at
once and ARMED only when the call will park — the pass below settles every
snapshot before it decides ([[sub-kernel-ninep-dev9p-poll]]).
Since the poll chunk (2026-10-28, [[chg-2026-10-28-poll-hook-walks]]) a
producer's walk is bounded in SPAN -- at most 32 hooks per hold of the list
lock, behind a bookmark -- and no walk runs under its owner's lock: walks owed
under the process table lock begin at its release, walks reached under a 9P
client's lock are deferred past it (Concurrency below).

## Contract

- **Memory accounts** (MM-3a): `KOBJ_ACCOUNT` and `KOBJ_ACCOUNT_WATCH` go to `account_poll`, each with its own reader, POLLIN while the account's generation is not the
  one last read through the handle, and that read 10 ms old: before that it names the time as due ([[sub-kernel-accounts]]). All of them share one static hook list, walked by a kernel
  thread at most once in 10 ms, so a wake is often another account's and the pass finds nothing.
- **Interrupt handles** (2026-12-25, `dec-2026-12-25-pollable-waits`): `KOBJ_IRQ` goes to
  `kobj_irq_poll`, with `RIGHT_SIGNAL` or POLLNVAL. Its list is walked by an interrupt handler, so it
  takes one call's hook: `poll_waiter_list_register_sole` lists `pw` only on an empty list, answers
  true for a second hook of the same call (the Rendez names the call) and false for another call's,
  which `kobj_irq_poll` reports as POLLERR. One hook is less than a batch, so that walk never parks a
  bookmark. No other list is walked by a handler.
- **Readiness that falls due** (same decision): a `.poll` that finds a time instead of an event calls
  `poll_waiter_due(pw, ns)`. The park ends at the earliest of the due times of the pass
  (`poll_park.due_ns`), the retry timer and the call's deadline. Its end is a wake like the retry
  timer's: the next pass samples, and only the clock says that the call timed out. The hooks of a
  call share one `struct poll_park`, its rendez and that first time, and none keeps a time of its own:
  64 hooks stand in a frame of the deepest call chain, and 8 bytes in each were 512 of 16,384. A pass
  starts without a time, so one that no longer holds bounds no later park. The contract on the
  object: name the time only while it is ahead and the object is not ready, and walk the list when it
  moves EARLIER. A later time (a renewed seat deadline, a PCI ticket put back for a retry) or none
  owes no walk: the park ends at the old time, for nothing, and the next pass names the new one.
  `/dev/seat` and a PCI interrupt endpoint use it ([[spec-poll-due]]). Tests:
  `poll.the_first_due_time_ends_the_park` (three times, one that moves) and
  `poll.a_due_time_beside_the_deadline` (a later one, and a call without a deadline); their times
  count from the asking that names them, so a CPU that stands still leaves no asking out.

- `sys_poll_for_proc(p, kfds, nfds, timeout_ms)` → count of pollfds
  with `revents != 0`, or -1 (bad args). `timeout_ms < 0` blocks
  indefinitely, `== 0` is a non-blocking probe, `> 0` bounds the park.
  The timeout has 64 bits. `SYS_POLL`'s own is an int, but a Linux timespec and
  `SYS_NOTE_WAIT`'s nanoseconds reach further, and cut to an int of
  milliseconds a wait of more than 24.8 days answered the 0 that says that the
  caller's time is up. `poll_deadline_at(now, timeout_ms)`, pure, makes the
  deadline for this call, for the sleep below and for the phenotype's select: 0
  for a timeout <= 0 alone, and the end of the clock for a time past it.
  **It returns 0 only at its deadline** (and never for `timeout_ms < 0`):
  a wake that turns out to be for nothing the caller asked about is
  followed by another sleep, not by a return. Until 2026-09-21 it was
  followed by a return — see Mechanism step 5. A DYING caller returns 0
  from any pass (it dies at its EL0-return tail); a STOPPED caller parks
  inside the call and resumes the same poll against the same deadline --
  with no hook listed when the loop's own check catches the stop, STILL
  listed when `tsleep`'s detour catches it first (a walk then only sets a
  flag the resumed `tsleep` reads; this said "no hook listed" flat until
  audit round 5 F5). A caller kept awake by noise crosses a preemption
  point each re-loop (step 5), where its CPU takes every pending
  interrupt; it adds no latency of its own.
- **A caught note ends it with `-T_E_INTR`** for a Linux caller of `ppoll`
  or `pselect6` (ARCH 8.8.3, [[chg-2026-10-05-signal7-list]]): the park
  is a `noteintr` wait, and each pass's verdict asks for the note too.
  Readiness the pass found wins, then the note, then the deadline, as in
  Linux's `do_poll` and `do_select`: a note pending when the timeout
  lapses, or at timeout 0, returns `-EINTR`, not 0. A native caller, which
  never sets `note_interruptible`, rides the note out as before.
- `sys_poll_sleep_for(timeout_ms)` is the call with nothing to watch
  (`nfds == 0`, every entry inert, a `select` with empty sets): a
  `tsleep_noteintr` on a Rendez nothing signals, against the same deadline
  arithmetic. It returns 0 at the deadline, `-T_E_INTR` for a caught note
  (musl's `pause()` is `ppoll(NULL, 0, NULL, NULL)`, which only death
  ended before), and 0 on death (immaterial; the thread dies at its tail).
  Timeout 0 never sleeps; like a lapsed deadline it asks for the note
  last, so a pending one is `-EINTR`. The callers return a negative result
  before writing anything back.
- `poll_readable(sp)` (2026-12-25) is the same loop for one file, inside a read of a terminal
  ([[sub-kernel-ninep-dev9p]]): until `sp` may be read, hangs up or fails. It ends with 0 as well when a job stop of the
  caller's Proc has ended (`Thread.job_continued`). The loop is `poll_run`, and its caller gives it the slots of the
  frame: 64 for a poll, one here, for a read stands on more stack than a poll does.
- `sys_poll_for_proc_spoors(p, kfds, nfds, timeout_ms, pre)` (NP-5,
  2026-09-29) is the same poll over entries the caller has already resolved:
  where `pre[i]` is non-NULL, `poll_resolve_one` builds the Spoor Handle
  snapshot from it (`handle_snapshot_spoor`, the snapshot `handle_get` would
  have given, taking the reference each pass takes) and never looks
  `kfds[i].fd` up in the handle table; `kfds[i].fd` still names the entry for
  the caller. Everything after the snapshot, retention included, is the table
  path's. The caller keeps each `pre[i]` alive across the call. `pre == NULL`
  is `sys_poll_for_proc`, which is now a wrapper for exactly that. The
  vivarium polls a socket's cached readiness Spoor this way, so an object held
  outside the guest's fd table is polled without minting an fd for it
  ([[sub-kernel-vivarium]]).
- `nfds` ∈ [1, `POLL_MAX_NFDS` = 1024]: every descriptor a Linux program can
  have (`PROC_HANDLE_LIMIT_LINUX`, `_Static_assert`) and every bit of an
  `fd_set`. A native Proc's table grows further ([[sub-kernel-handle]]), and it
  asks about more in more than one call. The bound is on the array's LENGTH, so
  an entry named twice counts twice.
- What a call keeps for an entry is a `struct poll_slot` (its waiter, the
  snapshot; `slot_of`) and the held reference (`held_of`). For the first
  `POLL_FEW_NFDS` = 64 the slots stand on the frame of `pass_few` and the
  references on that of its caller (`pass_one` and one of each for the wait of a
  terminal's reader, `poll_readable`); for the others both stand in single pages, 46
  a page, which one page more names. The frame
  bound is what the stack allows: 88 bytes an entry, so 1024 of them would walk
  through a 16 KiB kernel stack into its guard. Two frames and not one, because the
  last reference of an object closes it, and the close of a hypha that carries a file
  with unwritten data goes 4,224 bytes deep: under the slots that was the deepest
  chain of the kernel, 14,240 of 16,384 bytes for a Linux `pselect6` (`(jh)`,
  2026-12-25). Nothing `poll_pass` calls drops an object reference. The pages, and the handler's copy
  of the caller's `pollfd`s above 64 entries, are the user pool's, and counted on the
  Proc as what its calls hold (`proc_call_alloc`, [[inv-i32]]), at most its
  `page_budget`: the call may sleep for ever, and 4096 threads each in the longest
  poll would else hold half a GiB that nobody answers for (B-3k audit K-F1; the review of
  the B-4 merge, F2). A longer call may answer `-T_E_NOMEM`, before it has hooked anything. The pages go back when the last pass
  has swept them and the references are dropped; a pass's slots are dead at its sweep
  in both homes, so `NoStaleHook` reads the same for them. From 2026-06-24 until B-3k the
  bound was 64 for every call ([[chg-2026-06-24-355-poll-decouple]]).
- Event bits are Linux-valued (`POLLIN` 0x001, `POLLOUT` 0x004, and
  output-only `POLLERR`/`POLLHUP`/`POLLNVAL`); `struct pollfd` is
  8 bytes, offset-pinned ABI.
- `POLLHUP` alone never answers a writer whose write would fail: a `.poll`
  adds `POLLOUT` (a socket) or `POLLERR` (a pipe), because `select` reads
  only those two for its write set (ARCH 23.3, "What a writer is told").
- Per-fd semantics: negative fd or dead handle ⇒ `POLLNVAL` (which
  COUNTS as ready — POSIX); a Dev with no `.poll` slot ⇒ always-ready
  for the requested bits (the regular-file answer); a Dev with
  `.poll_snapshot` ⇒ REMOTE, answered by its server's snapshot after the
  settle (below); a NULL-obj Spoor ⇒
  `POLLNVAL`, never always-ready (a buggy caller must not spin on fake
  readiness); `KOBJ_SRV` dispatches through `srv_handle_poll` (magic
  discriminates listener vs connection); every other kobj kind ⇒
  `POLLNVAL`. No `RIGHT_READ`/`RIGHT_WRITE` gate — polling asks about
  readiness, not access, and POSIX permits polling a write-only fd.
- The `Dev.poll` vtable op: `dev->poll(spoor, events, pw)` returns
  current revents and, iff `pw != NULL`, registers it — **atomically
  with the sample, under the object's own lock**. `sys_poll_for_proc`
  passes a hook on every pass that begins before the deadline (since
  audit round 4) and NULL on one past it — timeout 0, the pass after the
  park timed out — which returns whatever it finds (`ScanHooks`, NP-4c);
  NULL is also a pure sample for other in-kernel callers and tests. A
  `.poll` MAY choose which of its lists to register on by the state it
  samples (the console's episode list) — the choice holds for one pass.
- The remote slots (NP-4c; `dev.h`), filled INSTEAD of `.poll` by a Dev
  whose readiness lives in a server: `.poll_snapshot(c, events, s)` sends
  (or answers in the kernel) a snapshot into the core's `struct poll_snap`
  slot; `.poll_snapshot_release(c, s)` is the barrier after which no answer
  touches the slot and an unanswered one has been flushed;
  `.poll_arm(c, events, pw)` registers `pw`, then puts an arm on the wire,
  and returns 0 when a shortage left the fd uncovered.

## Mechanism

**`poll_block_locked(list, lock)`** (2026-12-22; it was the pipe's own) is the blocking
half of a Dev whose blocked readers and writers wait beside its pollers: the pipe and
the hypha. Entered with the object's lock held after a sample that found it not ready,
it puts a hook on in the same hold, drops the lock, sleeps on a Rendez private to the
call, takes the hook off and returns `sleep()`'s verdict. The rule for which waits a
caught note may end is [[sub-kernel-pipe]]'s. `poll_block_brief_locked` is the same for a wait
that only CPUs bound (`sleep_brief`, [[sub-kernel-rendez]]).


0. **Resolve** (`poll_resolve_one`, before each pass): a reference on the object of
   every entry a poll can wait for, held until the pass is over; an entry that names
   none — a bad fd, a Dev with no `.poll`, a kind without readiness — is answered
   here and holds nothing.
1. **Register scan**: `dev->poll(c, events, &waiters[i])` per fd —
   [[spec-poll]]'s `Register`. Install-then-sample under the object
   lock means no readiness edge between the sample and the park can
   miss the hook. A remote fd is sent its snapshot instead, and hooks
   nothing yet.
2. **Settle, collect, verdict** (NP-4c). With any remote fd,
   `poll_settle` waits until every snapshot of the pass is answered, and
   `poll_collect` releases them all and reads the answers (below). Then
   any ready ⇒ the sweep; a caught note this thread unwinds for
   (`thread_caught_note_unwinds`, which claims it) ⇒ the sweep with
   `-T_E_INTR`; `poll_expired` — timeout 0 always, else the clock past the
   deadline — ⇒ the sweep with 0. Otherwise each remote fd
   is ARMED, hook first (`poll_arm_remote`), and if any arm could not be
   sent the park's deadline becomes `min(deadline, now + 10 ms)`.
3. `tsleep_noteintr` on the private Rendez with cond `any waiter.ready` — the
   cond reads `pw->ready` without object locks; sound because the
   producer writes it under the list lock and then `wakeup` takes the
   same rendez lock the cond runs under (release/acquire).
4. `TSLEEP_INTR` (#811 death/terminate) ⇒ skip the re-sample — the
   thread dies at its EL0-return check — but the sweep still runs:
   the hooks are stack memory and MUST be unlisted. `TSLEEP_NOTEINTR`
   (a caught note) ⇒ the sweep with `-T_E_INTR`, no re-sample and no
   second park: the claim lasts until the EL0-return tail, so a second
   park would unwind at once.
5. **The re-arm** (2026-09-21; [[spec-poll]] `Rearm` → `LoopCheck` →
   `Resample` → `EvaluateWake`). A flag is a HINT, not a verdict: one
   hook list serves every poller of an object whatever each asked for (a
   SrvConn's list carries four readiness edges for two endpoints —
   [[sub-kernel-srvconn]]), and readiness is a LEVEL a competing reader
   can lower between the wake and the look. Each pass therefore
   RE-REGISTERS: `poll_sweep` takes every hook off its list and the pass
   returns; `sys_poll_for_proc_spoors` drops every ref; then the loop's own death
   and stop checks (below); then the entries are resolved anew and each fd's
   `.poll` runs WITH a clear hook
   again — the first scan's install-and-sample. An event before an fd's
   install is seen by its sample; one after reaches the fresh hook. EVERY
   `tsleep` return goes round, `TSLEEP_TIMEDOUT` included: since NP-4c the
   sleep may be the retry timer's rather than the call's, and whether the
   call has timed out is the clock's answer, never tsleep's (`poll`
   `buggy_retry_is_timeout`). The pass's verdict (step 2) decides: ready
   ⇒ the sweep; a caught note ⇒ the sweep with `-T_E_INTR`;
   `poll_expired` ⇒ the sweep with 0; otherwise
   `sched_yield_hint` (a noise pass bought nothing; queued work on this
   CPU runs first), arm, and park again **against the same absolute
   deadline**. The clock test is load-bearing: `tsleep` prefers a set flag
   to a passed deadline, so a producer that never stops walking a list
   would hold the poller past its timeout for ever (`PollTerminates`).
   *Why re-register, not re-sample* (audit round 4 F1): the first form of
   the re-arm kept every hook where the first scan put it and only
   re-sampled. That is sound for an object with one list and wrong for a
   Dev that chooses its list by state: the console files a frozen poller
   on `episode_poll_list`, and a hook left there after the episode ENDed
   never saw another keystroke — `poll(-1)` on the console hung until the
   next SAK ([[sub-kernel-cons]]; `cons_poll.tla` `BUGGY_NO_REREGISTER`).
   Re-registration also makes the fd re-resolve WITH its hook (a closed fd
   reports `POLLNVAL` at the next wake), where the re-sample had sampled a
   re-bound fd while sleeping on the old object's list.
   *The loop's own death and stop checks* (round 4 F2): `tsleep`'s #811
   die-check and its 8c-2 stop detour sit BEHIND its cond test, so a
   producer that sets a flag inside every re-sample window keeps every
   `tsleep` returning `AWOKEN` before either: a noise-driven `poll(-1)`
   was unkillable and unstoppable. Each pass checks `thread_die_pending`
   (⇒ the sweep, 0; a latch read there commits the death, ARCH 8.8.2, so a
   handler installed before the tail cannot leave the thread living with a
   0 meant for a dying one: `notes.poll_zero_is_a_death`) and parks on `proc_stop_sleeper_park` when a stop is
   pending — with every hook already off, so no producer walks to a
   parked poller; the park returns `SLEEP_INTR` on group death (DEATH
   WINS), never for a latch: a latch that lands while the poller is parked
   waits for the stop to clear, and the next pass's check sweeps it
   (DEBUG-FS-DESIGN 5g).
   *The verdict asks for the caught note itself* (2026-10-05), for the
   same reason: `tsleep`'s caught arm also sits behind its cond test, so
   a producer that keeps a flag set would keep a Linux `poll(-1)` from
   ever seeing the note. The order inside the verdict is Linux's, ready
   then note then deadline; [[spec-poll]] checks all three orders
   (`EintrNotOverReady`, `NoZeroOverCaught`, `CaughtTerminates`).
   *The preemption point lived here for part of one day, and is gone*
   (round 5 F1 + round-6 S1; operator decision 2026-09-22; removed by ARCH
   8.12 the same day). Worth keeping the shape, because the DEFECT it
   addressed was real and only its remedy changed: syscall bodies ran
   IRQ-masked end to end, so a noise-driven poll held its CPU's interrupts
   -- the SAK included -- for as long as the noise lasted, and an
   unprivileged pipe, a writer, a reader and an `events=0` poller were
   enough to make that noise. Round 4 filed it as the operator's
   preemption-model question on the premise that nothing unprivileged
   could drive it; the premise was false. Round 5 slept a bounded interval
   once a per-thread budget lapsed, but keyed on the THREAD while the
   obligation is the CPU's: two masked pollers on one CPU each really
   sleep and hand the CPU back and forth, still masked (round-6 S1).
   Round 6's answer was a point crossed on every re-loop. **ARCH 8.12's
   answer is that the body is never masked in the first place**, so the
   CPU is interruptible at every instruction of this loop rather than at
   one chosen spot in it, and `ASSERT_IRQS_ENABLED` in
   `syscall_dispatch_body` asserts it on every syscall of every boot
   instead of a bespoke witness sampling it once per run.

**The retain discipline** (RW-2 2C-F1, [[fnd-rw2-2cf1]]): a
registered hook lives on the OBJECT's embedded list across the whole
sleep, and a **sibling thread** sharing the handle table can close the
last handle mid-sleep — `spoor_clunk` frees the object and its
embedded list, leaving `pw->list` dangling and the unregister
spin-locking freed memory. So the register scan RETAINS the #844
`handle_get` obj ref whenever it actually registered
(`pw->list != NULL`), transferring it to `held[i]`; every re-arm pass and
the sweep release all of them after unregistering, and each re-register
scan takes them afresh. The retain is transitively
sufficient for both real registering paths (pipe ring and devsrv
connection — each frees its embedded list only at the Spoor's last
clunk). The **listener** snapshot now takes a covering registry ref through
`handle_acquire_obj`, released by `handle_put` after the unregister sweep
([[seam-poll-srv-registry-retain]]). Namespace removal and peer handle-close
therefore cannot free its embedded poll list mid-wait. A room list (the
SrvConn's, a pipe ring's) takes no sys_poll hook: only the kernel 9P client's
back-pressured senders file there, and the object rests on the transport's
reference until `p9_client_close`. The mortal registry
fixture in `devsrv.registry_lifecycle` covers this precise order. A REMOTE
fd's ref is retained too
(`snap->remote`): its snapshot is resent and released through the Spoor,
its arm hooks onto the Spoor's list later in the pass, and the release must
come before the Spoor's close can clunk the fid.

**Remote readiness: sample and arm are separate** (#98, NP-4c, 2026-09-28;
[[spec-poll]] `Remote` / `MayDecide` / `Arm` / `ScanHooks` / `SettleDeath` /
`RetryWake`, [[spec-net-poll]]). One deferred read used to be both the
sample and the wake, read back through a cache a fresh file did not have, so
a zero-timeout poll of a plainly writable socket returned 0. Now each pass
sends every remote fd a SNAPSHOT, which its server answers at once, and
`poll_settle` waits for all of them (`buggy_verdict_before_settle`: a local
fd ready at the scan must not end the pass before the socket's answer is in).
The settle's bound is FIXED — `POLL_SNAP_BOUND_NS`, 1 s from the scan's end,
shared by the pass — and never the call's deadline
(`buggy_settle_cut_by_deadline`): a poll may return late by one server round
trip, never early on a guess. A snapshot a shortage kept off the wire
(UNSENT) is resent every `POLL_SNAP_RESEND_NS` (1 ms) inside that bound. One
still out at the bound is released (flushed at its server), reported not
ready, counted in `poll_total_snap_failsafes`, and printed as a `poll:
FAILSAFE` line (the first 16), which `tools/test.sh` — and so the SMP gate —
fails on; the test knob that shortens the bound also quiets it, and the test
runner restores it after every test (POLL-KNOB). `poll_collect` releases
every snapshot BEFORE it reads one — the release is the barrier after which
no answer can touch the slot — and before any of the pass's refs drops, so a
close that follows never overtakes a read still out on the same fid. The
answer IS the verdict; an arm is only a wake, and the woken pass samples
again. Every exit's sweep releases the snapshots FIRST (a death mid-settle
leaves some out), then unhooks, then drops the refs
(`buggy_sweep_leaves_snapshot`).

## Data structures

`struct poll_waiter` — magic ("POLW") + `ready` + private-rendez
backref + `list` backpointer (set at register, cleared at unregister;
the sweep's route home without a Dev vtable op) + `next`.
`struct poll_waiter_list` — a spinlock + doubly-linked head (`prev` on every
element, so unregister is O(1) with both neighbour links checked), embedded in
the pollable object; a walk's stack bookmark is a `poll_waiter` carrying
`POLL_MARK_MAGIC`, skipped by every walk, by `poll_waiter_list_empty` and by the
count. `struct poll_owed` / `poll_owed_chain` -- a list's record for a walk
owed under the table lock, chained on `Thread.table_owed` (serialized by that
lock; the reap cancels). `struct poll_deferred` / `poll_defer_chain` /
`poll_defer_ops` -- a list's record for a walk deferred past a deferring lock:
`chain` under the LIST's lock, `next` the owning thread's, optional `ops`
{tryget, put} with an `owner` argument (a REF owner), NULL for a WAIT owner;
chained on `Thread.lock_owed`, counted by `Thread.defer_depth`. `struct pollfd` — the 8-byte pinned ABI.
Diagnostics, compiled only with the tests: `poll_total_slept`
counts "committed to the slow path", not "actually parked" (a
producer racing register-to-tsleep still increments it) —
and `poll_total_resleeps`: wakes whose re-sample found nothing asked
about, so the poller slept again. It is the tests' witness that a walk
for someone else's edge did not end a poll, and
`poll.devsrv_listener_unasked_parks` uses it for the case a full server
relies on: a listener left in the set and asked nothing does not report a
waiting connect, a second connect's wake sleeps again without returning,
and only the service's death (POLLHUP, reported unasked) ends the wait. `struct poll_snap` (NP-4c,
one per fd, beside its hook): the poller's `rendez`, the Dev's request `op`,
`revents`, an atomic `state` (NONE / UNSENT / SENT / ANSWERED / EXPIRED)
and `remote`. `poll_total_snap_failsafes` (zero on a healthy system) and
`poll_total_arm_retries` (parks the retry timer bounded);
`poll_test_set_snap_bound_ns` / `poll_test_snap_bound_release` the test
knob and the runner's release.

## Concurrency

**The walk in batches** ([[spec-poll-walk]], [[dec-2026-10-27-poll-walk-span]]).
`poll_walk` reaches up to `POLL_WAKE_BATCH` hooks per hold, then parks its stack
bookmark right behind the last hook reached and drops the lock (IRQs restored;
preemptible when the walker holds nothing else); the next hold resumes from
`mark->next`. Register pushes at the HEAD, so a parked walk meets only hooks
older than itself and always ends -- the shape Linux's 2017 bookmark lacked
(appended at the tail; removed in v6.7 for livelock). A walk steps over other
walks' bookmarks.

**Walks owed under the table lock** ([[spec-poll-owed]]). `g_proc_table_lock` is
IRQSAVE and is what keeps a Proc alive, so a walk under it cannot simply move
after the unlock. `proc_wake_or_owe` (the holder's call) chains the list's
`poll_owed` record on the holder's own chain, once; every
`proc_table_lock_release` -- the only release path; a release by a thread that
did not take the lock through `proc_table_lock_acquire` extincts -- pops each
record, lists a bookmark at the head while still holding the lock (the walk
BEGINS), drops it, walks from the bookmark, and retakes the lock for the next.
The bookmark pins the Proc: the reap cancels the Proc's records under the lock,
and `proc_free` extincts on a record still chained and waits until no bookmark
is on its lists. A release may retake the lock, so no caller holds a lock
ordered after it across a release.

**Walks deferred past a deferring lock** ([[spec-poll-defer]]). A 9P client's
`c->lock` (through `client_lock`/`client_unlock`) and `g_dev9p_poll_lock`
(`dpl_lock`/`dpl_unlock`, taken around it) count themselves in
`Thread.defer_depth`. `poll_wake_deferred` walks at once outside every deferring
lock, in an IRQ handler or with IRQs masked; inside one it owes: under the list
lock, nothing if the record is chained already or no hook is listed, else
`tryget` (a REF owner already in its free has no poller: walk at once) and chain.
The release that leaves the thread in none drains, holding nothing: per record,
in ONE hold of the list lock, unchain, clear the field and list the bookmark;
walk; then `put`. REF owners: the srvconn's four lists (both role lists, `poll_list`,
`room_list`), the pipe ring's two (`poll_list`, `room_list`) (CAS
inc-not-zero; the drainer's last put may free the owner, as
`p9_client_close`'s transport close needs). WAIT owners: the client's send and
role lists, a Loom's CQ list, the test loopback/mq -- each free calls
`poll_deferred_await` once nothing can post (spin until off every chain, then
until no bookmark; extincts inside a deferring lock or on a record its own chain
holds). Both locks, and `g_proc_table_lock` ([[sub-kernel-proc]]), are taken only
through their helpers: `tools/check-lock-helpers.py` (run by `build.sh`,
self-testing) fails any other mention of the two named locks (a `.value` read
and one boot init excepted), any `spin_*` call in `9p_client.c` outside
`client_lock` / `client_unlock`, and any `NAME->lock` of a client-typed name --
declared in the file, a header member, or a cast -- in any other kernel file or
header, because a raw
release after the helper's acquire leaves `defer_depth` raised and the walks the
thread defers after it never run. The corona join merged eighteen such sites
without a textual conflict ([[chg-2026-10-29-aux-corona-join]]).

**Every wait yields the CPU** (audit [[adt-pollwalk-r1]] F1). The walker of an
owed or deferred walk is preemptible and may sit runnable on a CPU's run tree
with its bookmark listed, while the waiter -- `proc_free` in wait_pid,
`loom_free` in close -- runs in a syscall body that the timer never preempts.
`poll_await_pause` is `sched_yield_hint()` (dispatch while anything else can
run here), the core hint only when nothing can.

Producer order inside `poll_waiter_list_wake`, load-bearing: write
`pw->ready = true` FIRST, then `wakeup(pw->rendez)` — the rendez-lock
release/acquire pair carries the flag to the woken cond. **The walk
wakes even a hook whose `ready` is already set, and must** (round 5 F6
proposed skipping it, "sound since ready only rises while listed"; it is
not): `ready` means something only to `sys_poll_for_proc`, whose cond
reads it. The one-shot role waiters that share the list type -- the
cons tx-role, episode and reader-slot waiters, the SrvConn role waiter,
the 9P send waiter -- sleep on a cond that reads the ROLE, not `ready`;
a spurious wake re-sleeps them with `ready` still set, and a deduped
walk would then skip the only wake the next release gives them. The full
chain: object lock → list lock → (the wake enters the wait chain:
rendez → runq). Unregister takes ONLY the list lock —
that asymmetry is what lets the sweep run without deadlocking against
a producer holding the object lock. **Every list op takes the lock
IRQSAVE** (audit round 4 F3, pre-existing): no IRQ handler enters the
list, but it nests under object locks IRQ handlers DO take
(`g_cons.lock` and `g_cons_drain.lock`, by the UART RX IRQ). Taken plain,
console_mgr — a kthread with IRQs on — could be interrupted inside its
walk by an RX IRQ spinning on `g_cons.lock` while another CPU held
`g_cons.lock` in `cons_poll` spinning on the list lock: CPU0 dead in IRQ
context, the other IRQ-masked, a guest wedge. The rule is lockdep's
"IRQ-unsafe lock nested under an IRQ-safe one": a lock taken while
holding a lock some IRQ takes is masked everywhere. The console still
relays its IRQ-side readiness to process context — that keeps the
per-byte IRQ's work O(1) — but no longer because the list forbids it.
No deterministic test exists (it needs an IRQ inside a list hold on one
CPU while another holds the object lock); the guard is the comment at
the list ops, the audit row, and the SMP gate.

Double-register, a stale magic mid-walk, or `pw->list` set but absent
from the list are all extinctions — corruption, not recoverable
states.

## Invariants enforced

[[inv-i9]] across N fds — `NoMissedPoll` in [[spec-poll]]: a poller
is never left asleep while a registered fd is ready. The single-fd
core is [[spec-scheduler]]'s NoMissedWakeup; the deadline leg is
[[spec-tsleep]]; poll adds the N-sources-behind-N-locks composition,
with the hook flag as the cross-lock handoff. `NoStaleHook` pins the
sweep; `NoSpuriousZero` the re-arm (0 only at the deadline);
`PollTerminates` its loop bound; `StableReadyReturns` replaces the
retired `PollReturnsWhenReady` ("a set flag leads to a return" is false
by design now); `DeathTerminates` and `StopHonoured` the loop's own
checks. `IrqLatencyBounded` is GONE with the point (ARCH 8.12): there is
no masked span left for this module to bound, and the CPU-level
obligation is [[spec-syscall-irqs]]'s `CpuGetsItsInterrupts`.
`specs/check-poll.sh` runs the eight clean + eleven buggy `poll.tla` cfgs
and asserts WHICH property each buggy one violates; since NP-2 every cfg but
`poll_local.cfg` polls a local fd beside a remote one, and the clean runs
measure 3562 / 1206 states. The remote half adds `NoFalseNotReady` (an fd
reported not ready was not ready at some instant of the pass that decided)
and `NoSnapshotOutlivesCall`. The list-choosing half of re-registration is
[[spec-cons-poll]]'s (`BUGGY_NO_REREGISTER`, `_CADENCE`).

## Error paths

-1 for `p`/`kfds` NULL or `nfds` > `POLL_MAX_NFDS`; `-T_E_NOMEM` when a call of
more than `POLL_FEW_NFDS` entries finds no memory for its pages. `SYS_POLL` with `nfds` 0 does not read `x0` and
sleeps for the timeout, `-T_E_INTR` for a caught note; before item 11c it refused. Per-fd
failures are
`POLLNVAL` in revents, never a call failure. The user-VA wrapper
(`sys_poll_handler`) validates the whole array range before copy-in
and scrubs partially-written revents on a writeback fault. `-T_E_INTR`
when a caught note ends a Linux caller's poll; the hooks, retained refs
and snapshots are swept as on every other exit.

## Performance

A walk's longest hold is `POLL_WAKE_BATCH` hooks whatever the list's length; the
total stays O(hooks), each hook a pool-charged thread's. O(nfds) lock pairs per scan; no allocation for a call of up to
`POLL_FEW_NFDS` entries, a page for each 46 of a longer one and one that names them, and
one block of one or two for its copy of the `pollfd`s. A pass with remote fds costs one server round trip whatever their
number: every snapshot is sent before the settle waits.

## Prosecution

- The end of a pass keeps its order: snapshots released → unregister →
  scribble → the frame popped → put. Each inversion is a distinct UAF/extinction.
- `poll_pass` and what it calls never drop an object reference, and the two frames it
  runs in, `pass_few` and `pass_one`, are `noinline`: either would put a last close under
  the slots again.
- A new registering path must either be reachable from a retained
  handle kind or add its own ref — the inert-listener caveat is the
  worked counterexample.
- `poll_resolve_one` holds every object whose Dev has a `.poll` or a
  `.poll_snapshot`, whether that then registers or not: a Dev that registers
  conditionally is covered, and one that never does (a server's plain file) is held
  through a sleep it takes no part in, so its last close waits for the poll;
  a Dev that registers on a DIFFERENT list than the one it samples
  breaks the atomicity argument.
- The INTR arm must never skip the sweep.
- The re-arm: every pass unhooks (unregister-all, THEN, the pass returned,
  put-all) before the next registers; the die and stop checks run on every
  pass, with no hook listed; `timeout_ms == 0` never enters it; the
  loop's own deadline test stays; nothing in a pass may sleep while a
  hook is listed except `tsleep` itself (the stop park runs unhooked).
- Interrupt service: no longer this loop's concern at all (ARCH 8.12).
  The syscall body runs interrupts-on throughout, so the CPU takes its
  interrupts at every instruction of the loop. Nothing here must be
  written as though it were masked.
  The point and its `poll_total_points` counter are both GONE -- the
  counter's declaration outlived its definition by one commit and was
  deleted in the ARCH 8.12 audit round (F4), where it would have been a
  link error for the next caller. What replaced the witness is not another
  counter but the unmask itself: `syscall_dispatch` asserts interrupts-on
  at the top of every syscall body, on every boot, so the property the
  point had to demonstrate with a bespoke test is now continuously
  asserted. `sched_yield_hint` remains in the re-loop and is still
  load-bearing -- interrupts-on is NOT preemption, so without it a noise
  loop would hold its CPU against a runnable peer indefinitely.
  `poll.death_ends_a_noise_driven_poll` / `poll.stop_parks_a_noise_
  driven_poll` pin the checks (a real Proc's thread on the busy Dev
  below), `cons.episode_frozen_poller_follows_end` /
  `cons.episode_prior_poller_not_woken_by_keys` the re-registration.
  `poll.timeout_survives_a_busy_list` is the deadline's device witness, and
  its first form did NOT discriminate: a send/recv producer on another
  thread lands a walk between a clear and the next `tsleep` only by luck,
  and with the deadline test removed the test still passed (measured).
  The producer is now the polled object itself — a test Dev whose `.poll`
  walks its own hook list on every sample and is never ready — so every
  re-sample re-flags the hook inside the window. The walking stops after
  1 s so a kernel without the test still returns; what separates the two
  is WHEN the last sample happened (at the 50 ms deadline, or when the
  producer went quiet) — measured from the FIRST sample since round 4
  F9, so a poller the scheduler starts late cannot read as one that
  returned late.
- The remote pass (NP-4c): no verdict before every snapshot of the pass is
  answered or expired; the bound is fixed and never the call's deadline;
  collect releases before it reads; the sweep releases before it unhooks;
  a pass past the deadline hooks and arms nothing; an uncovered park is
  bounded by the retry timer, whose expiry is a wake. Each has its `poll.tla`
  or `net_poll.tla` buggy cfg and a `dev9p.poll_*` test seen red.
- Register must push at the HEAD: a tail insert lets a parked walk meet newer
  hooks for ever ([[spec-poll-walk]] tail_insert).
- One hook per list per call (`poll_hook_once`) keeps the EARLIER hook: it was
  listed before the later entry's sample, so it covers every mutation that
  sample missed; keeping the later one loses a wake when two different objects
  share the list. `poll.dedupe_keeps_the_earlier_hook` puts two objects on one
  list and mutates the first between the two registrations (thread-model C7-0;
  [[seam-poll-dedupe-direction-test]], closed).
- The drain of a deferred record clears `chain` and lists the bookmark in ONE
  hold of the list lock; split, a WAIT owner's free sees neither and frees under
  the walk (split_pop).
- A new path to `g_proc_table_lock`, a 9P client's lock or `g_dev9p_poll_lock`
  goes through its wrapper; a raw release skips the drain (and the table lock's
  extincts).
- A wait for an owed or deferred walk yields the CPU; a spin is a same-CPU
  livelock from a syscall-body waiter ([[fnd-pollwalk-r1-f1]]).
- **A wake site may walk its list for ANY state change; what it may
  never do is fail to walk it for one.** That licence is what lets one
  list serve two endpoints, and it exists only because of the re-arm.

## Seams

[[seam-poll-srv-registry-retain]]. Closed: [[seam-poll-heap-waiters]] (B-3k),
[[seam-poll-hooks-per-list]] (2026-10-28, by the span),
[[seam-poll-dedupe-direction-test]] (2026-10-29, thread-model C7-0).

## Caveats

- `docs/reference/72-poll.md` (absorbed) still asserted "poll does
  NOT take a reference on the polled Spoors … no such path exists at
  v1.0" — a soundness argument inverted by the multi-thread lift and
  closed by the retain it says doesn't exist — and sized `waiters[]`
  by `PROC_HANDLE_MAX` throughout, the identity whose restoration
  would overflow the kstack.
- P5-poll F3 ([[fnd-poll-r1-f3]]) is this surface's origin story for
  the batch-8 lesson: a P1 "doc-fixed" by documenting a
  single-thread precondition that a later lift silently voided.

## Provenance

[[chg-2026-05-20-p5-poll]] (mechanism + devpipe + devsrv `.poll` +
the close [[adt-poll-r1]]) → #811 INTR arm →
[[chg-2026-06-10-rw2-poll-retain]] (the retain) → #844 snapshot API →
net-6b-2b `poll_waiter_list_empty` (the dev9p GC's atomic
emptiness probe) → [[chg-2026-06-24-355-poll-decouple]] → the re-arm
(2026-09-21, B-0 libc audit r3 F1/F2: spec extended first, scripture
`6684e7da`; five `poll.*` tests, incl.
`poll.devsrv_client_wakes_on_reply_only`, which pins `NoSpuriousZero`
on a real parked poller) → audit round 4 the same day (scripture
`e55b86ef`: re-registration, the loop's death/stop checks, the irqsave
list lock; two more poll tests and two cons tests) → audit round 5 (the
noise bound, spec first) and round 6 + the operator's "point now, model
next" (2026-09-22): the sleep backstop became the preemption point, which
ARCH 8.12 deleted the same day in favour of an interrupts-on syscall body
(so `IrqLatencyBounded`, `BUGGY_NO_POINT` and `sched_preempt_point` are
all gone, and the two point tests were retargeted onto the re-loop
counter they already had; every poller test entry parks terminally and
publishes its result with a release store) → #98 NP-4c (2026-09-28;
spec first at NP-2 / NP-4a, voted `dec-2026-09-28-poll-sample-arm-split`):
the remote pass — the settle, the fixed fail-safe, the arm, the retry
timer → NP-5 (2026-09-29): `sys_poll_for_proc_spoors`, pre-resolved entries
for the vivarium's readiness cache (witness `poll.pre_resolved_spoor`: an
fd number the table does not map, paired with a pipe's read Spoor, reports the
pipe's readiness while its unpaired neighbour reports POLLNVAL; the reference
count balances at every return, and a parked poll holds exactly one extra
reference until it wakes) → [[chg-2026-10-05-signal7-list]] (2026-10-05): a
caught note ends a Linux caller's `ppoll`/`pselect6`/`pause()` -- the
`noteintr` park, the verdict's own note check in Linux's order, and
`sys_poll_sleep_for`; witnesses `poll.caught_note_ends_park`,
`poll.caught_note_after_readiness_before_deadline` (the order: ready gives 1,
nothing gives EINTR, timeout 0 gives EINTR), `poll.caught_note_ends_a_noise_driven_poll`
(with its no-note twin) and `poll.caught_note_ends_pause` (timeout 0, a
bounded and a `-1` sleep).

The poll chunk: [[chg-2026-10-28-poll-hook-walks]] (votes 12 + 13; audit [[adt-pollwalk-r1]]).

B-3k (2026-12): calls of up to 1024 entries. `poll.max_nfds` answers every entry of
the longest call on the frame, the shortest in the heap and the longest there is;
`poll.long_call_sleeps_and_wakes` parks a call of 100 pipes, wakes it by the last,
and then writes into each pipe again, so a hook left behind would be walked in
memory that is gone. `poll.long_call_is_paid_for` counts the pool's pages during a
call, after it, and with one too few of them.

2026-12-26: the 64-bit timeout. `poll.long_timeout` holds `poll_deadline_at`'s
numbers, and parks a select, one of whose two pipes hangs up, and a sleep for 2^32 ms
and for 5 ms more. Cut to an int, the one is no wait at all and the other ends while
the test looks on. `poll.long_calls` has a thread make the calls themselves with 2^32 ms
(SYS_NOTE_WAIT's poll form, ppoll, pselect6), each of which sleeps until a note ends it, and
reads when that sleep would have ended by itself: 49.7 days on. A time that is cut to 32 bits
between the call and the core is no sleep there, and one that is held to 24.8 days is too short.
