---
id: sub-kernel-death
type: sub
title: "The death path: the ZOMBIE chokepoint and the universal death-wake"
parent: moc-kernel-execution
code: ["kernel/proc.c"]
audit: hard
guarded-by: [inv-i24, inv-i9, inv-i44]
validated-by: [spec-death-wake, gate-smp]
locks: [lock-proc-table]
design: ["docs/ARCHITECTURE.md", "docs/LINEAGE.md"]
created: 2026-08-01
updated: 2026-12-28
---
## Session registry retirement

`srv_proc_exit_notify` marks the Proc posting latch closed and detaches its
registry memberships under the posting lock. It then tombstones matching
services and drops covering refs outside that lock. Concurrent posting must
finish its reserve/install/commit before this detach, or observe the closed
latch and fail. Repeated notification is empty; proc_free covers paths that
skip ordinary exits. Neither the mutable namespace nor boot-only scanning
decides which registries are drained.

## Purpose

Terminating a Proc is a **cascade, not a call**. No Thread is ever torn down
from outside; a terminator sets a flag, wakes everything that could be
asleep, and kicks everything that could be running, and each Thread then
kills *itself* at its next EL0-return checkpoint. This dossier owns that
machinery: the flag, the wake, the checkpoint, the shared ZOMBIE chokepoint
every death path funnels through, and the close window that had to be
opened before it.

This is the most bug-prone lineage in the tree —
#788/#806/#807/#808/#860/#809/#811/#926/#68 — and the reason is structural.
Death is the one operation where a Proc's state is being dismantled while
other CPUs may still be reading it, where a wake that arrives a moment too
late is indistinguishable from a wake that never arrives, and where the
consequence of getting it wrong is a hang rather than a crash.

## Contract

| Entry | Caller state | Effect |
|---|---|---|
| `exits(msg)` | the Proc's own thread | terminate the *program*; with live peers, routes through the group cascade then self-exits; a thread another thread's exec has doomed leaves alone |
| `thread_exit_self()` | any thread | terminate *this Thread*; the last live one out zombies the Proc |
| `exits_signalled(sig, msg)` / `exits_note(name)` | the Proc's own thread | as `exits`, but a death by note: status 1 and the note's POSIX signal recorded (gcpark-b); `exits_note` on a name with no signal is an extinction |
| `proc_group_terminate(p, sig, msg)` | **holds [[lock-proc-table]]** | flag + wake + kick; does **not** wait; `sig` is the death signal the claim records (0 for an exit) |
| `el0_return_die_check()` | at every return-to-EL0 | if flagged, or another thread's exec holds the Proc, `thread_exit_self()` (noreturn); if the Proc's death is committed (ARCH 8.8.2), `exits_note()` of the note it names |
| `proc_fault_terminate(name, addr)` | EL0 unhandled fault; a snare death a Proc chooses for itself (`SYS_POSTNOTE`'s self arm, the phenotype's `kill`; `addr` is then the SVC's ELR) | diagnose (`user fault:`, the line the gates watch; it ends `-- terminating thread (an exec holds the Proc)` for a doomed thread) + `exits_note(snare:*)`; noreturn |

`proc_group_terminate`'s lock precondition is not stylistic: the cascade
walks `p->threads`, and that list is mutated only under the table lock, so a
lockless walk races `thread_free` into a use-after-free. Holding it also
*serializes every group termination*, which is why the set-once CAS on
`group_exit_msg` only has to guard idempotency, never a genuine race.

## Mechanism

**Scope and session cleanup (2026-09-17).** The imported Imperium teardown
closes the publish-after-sweep race through the child insertion check in
[[sub-kernel-proc]]. Process exit now releases the process's Territory at exit,
rather than leaving namespace/session references pinned until reaping. This
allows a login waiting on its home server to complete after shell exit.
`proc_session_hangup_if_leader` delivers the session hangup to eligible peers
when an armed leader dies; its table walk follows the existing held-lock death
protocol. The cross-user arm of `tools/interactive/ls-imperium.exp` verifies
that michael can abdicate/log out and cora can log in afterward.


**The four steps of a cascade** (`proc_group_terminate`):

1. Revoke the hardware allowance first (I-34) — folding it here makes
   "killgrp the driver" revoke-then-terminate atomically, so an in-flight
   `SYS_*_CREATE` observes `revoked` at its commit re-check.
2. CAS `group_exit_msg` (RELEASE, first msg wins).
3. Wake: the **#811 universal death-wake** — walk `p->threads`, take each peer's
   `wait_lock`, read `rendez_blocked_on`, `wakeup()` it. A futex sleeper is reached
   this way too, on its private rendez.
4. `smp_resched_others()` so a peer running at EL0 on another CPU traps to
   its IRQ-from-EL0 die-check without waiting for a tick. The periodic
   timer is the floor if the IPI is missed.

**Why step 3 is the crux.** The flag is set *before* the walk, and the
sleeper's registration and its re-check of the flag both happen *under its
own `wait_lock`* — the same lock the cascade takes to read
`rendez_blocked_on`. The two critical sections are mutually exclusive, so
every Thread either observes the flag in its register-then-observe and dies
without sleeping, or is found SLEEPING by the walk and woken. There is no
third interleaving. [[spec-death-wake]] is the machine-checked statement of
exactly this, and its buggy cfg is the version where the sleeper checks the
flag *before* registering and outside the lock — which reproduces the
#809-audit F1 **non-reaping hang**.

`wait_lock` is held **across** `wakeup()` (Option A). That is a lifetime
pin, not a lock-order accident: `rendez_blocked_on` can point into a
sleeping peer's *kernel stack frame* (a torpor waiter's `w.rendez`), and the
peer cannot pop that frame because its own resume must re-acquire
`wait_lock` before returning.

**The ZOMBIE chokepoint.** `proc_become_zombie_locked` is the single point
every live Proc's ALIVE→ZOMBIE transition passes through, from both
`exits()` and `thread_exit_self()`. Putting the following there rather than
in `exits()` alone is what makes them fire on *every* death path — a clean
exit and a kill alike:

- first, the image's departure record (2026-10-08,
  [[dec-2026-10-08-image-holder-record]]): `addrspace_record_holder` ORs this
  Proc's caps and seal/taint bits into its address space, so an RFMEM sharer
  that outlives it is still weighed against what it held. It runs here, under
  `g_proc_table_lock`, because this is before any reap can unlink the Proc out
  of the image join's walk ([[sub-kernel-proc]]); witness
  `devproc.zombie_records_departure`;
- the A-4a legate-scope teardown if this Proc is a legate root (audit F1);
- **the arm-6 session hangup** (`proc_session_hangup_if_leader`, IDENTITY-DESIGN
  9.9.1): if this Proc is a `PROC_FLAG_SESSION_HANGUP`-armed session leader
  (`sid == pid`), `proc_group_terminate` every OTHER ALIVE Proc sharing its
  `sid`, or started in its login session (`login_sid`, which a `setsid` leaves as
  it is, [[dec-2026-12-25-logout-ends-all]]). The structural sibling of the legate teardown, placed here for the same
  reason — so logout reclaims the user's session on *every* leader death path (a
  clean `exit`, a kill alike), and no orphaned session Proc keeps the per-user
  encrypted-home mount pinned (with Part D below, each terminated member releases
  its mount ref at its own exit). It is kernel-driven session-*lifecycle*
  termination, not a userspace cross-Proc kill — login lacks CAP_KILL by design,
  so I-26 is untouched. Its isolation (only genuine session members match) rests
  on pids never recycling (`proc_id_alloc`'s one id space is monotonic and
  refuses past `PROC_ID_LAST`; an exec moves a pid between threads of one Proc,
  never to another, [[sub-kernel-proc]]); the
  legate it mirrors keys on a dedicated non-reusable `legate_scope_id` instead —
  an implicit-vs-local dependency recorded at `session_hangup_cb` (arm-6 audit F1).
  `proc_sessions_close` ends every armed leader at once, and with them what is outside any
  login session; when it is asked again it uses `proc_group_kill`, which forces a final close
  that is under way ([[sub-kernel-power]]);
- clearing `g_console_owner`, `g_console_trusted_proc`, `g_console_renderer`
  and `g_init_proc` if this Proc held them, so none ever dangles;
- the graphical seat's three arms, before the trusted-proc clear: the seat
  SERVICE's death fails the seat and then returns it to NORMAL at a new generation, since nothing
  replaces the service ([[dec-2026-10-29-seat-service-death]],
  [[dec-2026-11-02-seat-failure-retires-generation]]); the compositor CLIENT's death fails it only
  mid-episode and otherwise just clears the slot; corvus's death fails it when
  an episode is in progress. A seat failure closes a console episode only when
  the seat opened it ([[sub-kernel-proc]]). The client and service arms are
  driven through this chokepoint by REAL deaths (an `rfork` child takes the
  role, an episode opens over it, it exits and is reaped):
  `cons.graphical_seat_deadline_and_death`,
  `cons.graphical_seat_service_death` and
  `cons.graphical_seat_service_death_grant`;
- the POSIX 2.4.3 orphan rule, **before** the reparent (the children list is
  consumed there) — [[sub-kernel-jobctl]] owns it, and the ordering is the
  whole trick: it asks "orphaned once I am gone" while the answer is still
  computable;
- the launcher rule (`proc_launcher_rule_locked`), also **before** the reparent and for
  the same reason: every ALIVE child whose birth hold is still set, neither converted by
  a debugger's `stop` nor released, and every confined child ([[sub-kernel-proc]];
  operator vote 15 of B-4, 2026-12-22) is group-terminated with "launcher exited"
  ([[sub-kernel-birth-hold]]; operator vote 2026-09-29). A held child whose
  launcher died would otherwise sit parked, adopted by init, forever;
- reparenting orphans to init, else `kproc` — and NAMING each one on the
  uart (#80): `proc: orphan pid=N name="X" (parent pid=M name="Y" exiting)
  -> adopted by pid=A`. This is the one point where the kernel still holds
  BOTH Procs, and joey's later reap sweep sees only a pid, so without the
  pair the sweep's report is undecidable from the log alone. Adoption is
  rare and notable by construction — Thylacine has no daemonize idiom, so it
  means some Proc exited with a live child, and a **kproc**-adopted one
  (`adopted by pid=0`, init not yet up) is never reaped at all. The direct
  `uart_puts` path is deliberate: bounded FIFO, no TX ring, no sleep, no
  lock, therefore safe under the table lock;
- capturing status/msg, flipping to ZOMBIE;
- the parent's side, `proc_exit_notify_parent_locked`, all **under the
  lock**: wake the parent's `child_waiters`, post the synthetic `child_exit`
  note, and run the caught-note walk (`proc_caught_note_wake`), which picks
  the parent's thread that takes it -- a running one first, so a polling peer
  is not interrupted -- and wakes or kicks it ([[sub-kernel-notes]]). There is
  no terminate wake: `child_exit` defaults to ignore and never arms that latch.

The wake-under-lock is the R5-H F75 close: between releasing the lock and
waking, the parent could be reaped and freed by the *grandparent*'s
`wait_pid_for`, and the wake would touch freed memory.

**A peer Thread's own exit carries the pthread-join wakeup.** `thread_exit_self`
runs `thread_clear_child_tid_handoff` before it departs: if the Thread registered
a `clear_child_tid` word (via `SYS_SET_TID_ADDRESS`, which stores the tidptr on the
Thread), the kernel atomically zeroes `*clear_child_tid` and `torpor_wake`s
`UINT32_MAX` waiters on that VA — the futex a joining pthread parks on. This is the
kernel half of `pthread_join`, and it fires for **every** exiting Thread, not only
the last one out (that one additionally zombies the Proc through the chokepoint
above). An unmapped or unwritable tidptr **silently skips** both the store and the
wake — via the `uaccess_store_u32` fixup ([[sub-kernel-uaccess]]) — rather than
extincting: a departing Thread must not be able to crash the box with a bad address
it registered earlier. The departed Thread itself is freed by the resume path of its
last switch-out ([[sub-kernel-thread]], a thread's end of life; [[inv-i48]]).

**The exit byte is the real one now (#91).** The ZOMBIE chokepoint captures
`exit_status` **verbatim** — the byte a userspace `t_exits(42)` or a phenotype
`exit_group(42)` passed — not the 0/1 collapse it was before #91, which lost every
real status at two kernel points (`sys_exits_handler`, `sys_exit_group_handler`).
The collapse survives only for the ~dozen in-kernel `exits("msg")` callers,
through a deliberate split: `exits(msg)` maps `"ok"`→0 / else→1 and calls
`exits_code(code, msg)`, while the syscall entries call `exits_code` directly with
the real byte. So `group_exit_msg` still gates the death and carries the msg,
while the numeric status lives in the separate `exit_status` field the parent's
wait packs (`WAIT_STATUS_EXITED`, in [[sub-kernel-proc]]'s `wait_pid_for`). The
two-field split is the point: the flag that says "die" and the byte that says
"with what status" are no longer one datum.

**A death by note records its signal (gcpark-b, 2026-10-12).** Operator votes
"snare:abort" and "every note death records a signal" (docs/ERRORS.md is the
binding table). `exits_code`, `exits_signalled` and `exits_note` share one body,
`exits_term(code, sig, msg)`: an exit passes sig 0, a death by note passes
status 1 and the note's signal (`notes_death_signal`, in [[sub-kernel-notes]]).
The signal rides every path the status rides: the single-thread zombie
(`proc_become_zombie_locked(p, status, sig, msg)` sets `Proc.term_sig`), the
live-peer cascade (`group_terminate(p, code, sig, msg, kill)`), and the claim:
`group_term_sig` is written in the same set-once CAS-winner branch as
`group_exit_code`, and `thread_exit_self` hands both to the chokepoint. So the
first claim decides the signal as it decides the status -- an `exit_group(7)`
that a kill then finds reaps as an exit of 7, a kill first reaps SIGKILL, and a
fault taken in an already-dying group keeps the group's claim (its SIGBUS would
otherwise read as 7, the same raw value as the exit). The callers name their
signals: `proc_group_kill` SIGKILL, `proc_group_terminate_code` 0, a legate
scope's end SIGKILL, a session leader's death SIGHUP to its session, a held
child's dead launcher SIGKILL, a debugger's EXITKILL SIGKILL. The wait reads
the field only when the caller asked for the packed word ([[sub-kernel-proc]]).
Witnesses: `proc.wait_packed_signalled`, `proc.group_claim_decides_signal`,
`proc.fault_in_dying_group_reaps_exited_packed`,
`proc.note_death_with_live_peer_reaps_signalled`.

**A late `exits()` leaves as a peer (I-24).** The group's status is decided
once, by the first claim. A thread that reaches `exits_code` after
`group_exit_msg` is set -- an `exit_group` or kill it had not yet seen, or a
fault it took while the group was dying -- finds the claim under the Proc's
thread lock and leaves through `thread_exit_self`, as a peer does, so
the last thread out reaps with the claimed `exit_status`. `exits_code`'s own
last-thread path used to record its code and msg over the claim. B-2c's
`ls-jsc` showed the trigger (a JIT thread's page-in abandoned by jsc's own clean
exit reported `snare:bus`); when that thread is the last out, the group's
status became its 1. The witnesses construct that order and reaped 1 instead
of the claimed 7 before the fix. The check runs under the
same hold as the `PROC_FLAG_EXIT_CLOSING` mark, so a kill lands either before it
(the kill's claim wins, Linux's `do_group_exit` precedent) or after the mark
(it forces the close, and the exit keeps its own status, Linux's `PF_EXITING`
shape). `thread_exit_self`'s last-out follows the same rule
([[dec-2026-10-13-exit-wins-final-close]]): it reads the claim when it decides
it is the last thread, under the Proc's thread lock, and publishes
`PROC_FLAG_EXIT_CLOSING` in the same hold before it unlocks for the close; with
no claim, the `SYS_THREAD_EXIT` convention (status 0, "ok") stands, and a later
kill only forces the close. It used to read the claim after the close, so a kill
there reaped as `SIGKILL`, and to mark the close only inside
`proc_close_handles_at_exit`, outside the lock, so a kill between the unlock and
that store took the first claim, found no mark and forced nothing: a wedged
server then held the dying Proc until a second kill. Witnesses
`p9_closer.kill_in_final_close_keeps_exit` (a real child holds a staged dev9p
file whose flush meets a full ring; a kill while the close sleeps forces it, and
the child reaps as its exit, 5 by `exits_code` or 0 by the last
`SYS_THREAD_EXIT`) and `p9_closer.kill_at_final_close_start_forces_it` (the kill
lands on the exiting thread between the commit's unlock and the close, through a
`KERNEL_TESTS`-only window hook; the close must end before the server answers).
Witnesses of the claim itself: `proc.exits_in_dying_group_keeps_group_status`,
`proc.fault_in_dying_group_keeps_group_status`. The fault side, which stopped
the false `snare:bus` itself, is [[sub-kernel-fault]]'s `FAULT_USER_DYING`.

**A doomed thread leaves alone (thread-model C5, operator vote 2026-10-26).**
While another thread's exec holds the Proc (`Proc.exec_task`, ARCH 7.3.3,
[[sub-kernel-proc]]), every thread but the execer is doomed:
`proc_exec_dooms(p, t)` -- a pointer compare, never a dereference -- sits beside
`group_exit_msg` in `thread_die_pending`, `thread_group_death_pending`, the
EL0-return die-check and the stop park's two death checks. A doomed thread that
ends itself leaves as a peer does, as Linux's `do_group_exit` does while
`group_exec_task` is set: `exits_term` reads the claim, in the same thread-lock
hold as the group claim, like a claim already made; `sys_exit_group_handler`
reads it and makes no group claim (a claim taken just after that read is then
abandoned by the exit_group's group death, as a kill during a claim abandons
it -- the order of an exit_group that came first); and `proc_fault_terminate`'s line names the thread
(operator vote 2026-10-27, docs/ERRORS.md). Such a thread is never the last live
one -- the execer stays live until it swaps, and only a group death, read first,
ends a claim early -- so it never publishes the ZOMBIE without a group claim.

**What the last thread owes.** `proc_exit_last_out(p, close)` runs on both exit
paths, in the window below, by the last live thread only: the Proc's /srv
services are tombstoned and their backlogs drained to EOF
([[sub-kernel-devsrv]]),
then its handles close, then the vouchers it made on connections that outlive it end
([[sub-kernel-voucher]]; an exec ends them too), then the weft shares the kernel never claimed are
released with their pins ([[sub-kernel-weft]]) -- after the close, whose first
step quiesces the Proc's devices, because a pin can be a DMA Burrow's last
reference. Before C5 `exits()` ran the three departures at its very top, before
deciding anything, and `thread_exit_self` after the ZOMBIE publish; under "leave
alone" the first would have tombstoned the services of a Proc that lives on.
Witnesses: `proc.exec_claim_survives_a_doomed_exit` (an exit, a fault and an
exit_group by doomed threads; the claim returns, the service stays posted, the
fault line is captured) and `proc.exec_claim_abandoned_on_group_death` (the
killed Proc's last thread out tombstones its service).

**The close-at-exit window** (#926, completed by #68). A Proc's fds must
close when the *process* terminates, not when its parent later reaps it —
otherwise a shell draining `$(cmd)`'s stdout to EOF hangs forever, because
EOF needs the reap, the reap needs the parent's wait, and the wait is
waiting on EOF. So the last live Thread out deliberately opens a window
**before** the ZOMBIE flip: drop the lock, `proc_exit_last_out` (the
departures, `proc_close_handles_at_exit`, the weft release), re-take, assert the determination held. Three properties make it sound:

- `t` is still RUNNING, so a **sleep-capable** close hook (a 9P clunk's
  Tclunk/Rclunk wait) is legal — sleeping while EXITING trips `sched()`'s
  assert;
- `t` has not committed, so nothing frees the closer mid-close (only the
  resume path of its last switch-out frees it), and `p` is still ALIVE, so
  `wait_pid_for` cannot free the Proc;
- `live_peers == 0` means every peer has committed EXITING (whose residual
  execution never touches the handle table) and no new peer can spawn
  without a RUNNING thread.

The window runs under `Thread.exit_close_active`, which makes
`thread_die_pending()` read **false** for the closer. That flag is #68's
whole finding: `group_exit_msg` is set on *every* `SYS_EXIT_GROUP` — a clean
`exit_group(0)` included — so without it the orderly final close read as
"dying" and every sleep-capable hook short-circuited, silently dropping the
dev9p write-behind flush and skipping the close-time Tclunk.

The close is as long as what the Proc holds, and a thread that dies on its way back to
EL0 comes to it with interrupts masked. Since 2026-12-25 it runs as a syscall body does
(ARCH 8.12): interrupts served, `in_syscall` set so that no switch comes but the frees' own
offers ([[sub-kernel-sched]], `sched_loop_offer`), and both put back at its end
(`sched_body_begin`, `sched_body_end`; `long_loops.exit_close`; audit round 28, F4).

A second kill ends that hold (ARCH 7.9.1 part B, `dec-2026-10-07-exit-close`).
`proc_group_kill` -- the `kill` note's cascade (syscall.c), the `/proc` ctl
`kill` (devproc.c) and a second `proc_sessions_close`, never a session's hangup, `EXITKILL` or a legate scope's end, which
keep the string wrapper -- runs the same core as every termination, and when
its CAS on `group_exit_msg` loses (the group is already terminating), or the
Proc carries `PROC_FLAG_EXIT_CLOSING` (set by `proc_close_handles_at_exit`, so
an `exits()` close, which sets no group exit message, counts as terminating;
`exits()` publishes it first, under the thread lock (inside `g_proc_table_lock`) before it drops the
lock for the close, so no kill falls between the exit's commitment and the
mark -- witness `p9_closer.first_kill_forces_exits_close`),
it ORs `PROC_FLAG_EXIT_CLOSE_FORCED` into `proc_flags` (RELEASE) before the
wake loop.
notes.c's `thread_death_held` then reads the hold as lifted: the final close's
send is refused, its wait unwinds through Tflush, and what it could not finish
goes to the closer ([[sub-kernel-ninep-dev9p]], part C). A plain Proc's first kill
never forces, so an orderly exit close still has its flush reply before the parent's
`wait` returns (I-38). A confined Proc's always does: `group_terminate` forces the
close of a `proc_confined` Proc on every `NOTE_SIG_KILL`, the launcher rule's
included, because the server it would wait for may never answer and nobody would kill
it twice (audit round 2, A2-1: with a server of its own, which vote 18 has refused it
since, it hung `view` in its `wait`). Its own exit, and a
hangup, leave it orderly. Witnesses: `spawn_root.goes_when_ended` (a Proc that
serves itself a file over two pipes, holds a lock on it and answers no more, ended
by one kill and by its parent's end; a plain one waits for the second) and
`proc.kill_forces_final_close`. `loom_free`'s SQPOLL join does not ride
`exit_close_active` any more: it sets `death_held`, which holds every death,
forced or not ([[sub-kernel-loom]]). So does a thread that has to change its space
as it dies and finds a fork copying it (`addrspace_lock_to_finish`,
[[sub-kernel-addrspace]]). Neither waits for a server.

Because the closer reads no death, a stop must not park it either: group death
clears no stop owner, and a closer parked for a stop would hold the dying Proc
until the stop cleared (read from the code: a `kill` of a Ctrl-Z'd job with a
dirty 9P file would live on until `tty:cont`, and a debugger that killed its
stopped target and waited for the exit before closing its ctl fd would
deadlock with it). So the park predicate, `proc_stop_requested`, reads false
once `group_exit_msg` is set, and the closer's sleeps never detour into a stop
park (DEBUG-FS-DESIGN 5g). A closer that parked while its group still lived,
as an `exits()` close honours a stop, leaves the park when the group dies: the
death cascade's wake finds the predicate false. A dying Proc is not stopped to
anything else either: both stop delivers refuse it, a parent's wait reports
neither its stop nor its continue, `stop`, `waitstop` and a step's wait read it
as gone, the orphan rule does not count it as a stopped member, and
`/ctl/procs` does not show it STOPPED ([[sub-kernel-jobctl]],
[[sub-kernel-devproc]]).

**The address space goes in the same window, before the territory** (S29-526, operator
vote 2026-12-26; ARCH 7.9). Until then a dead Proc kept its whole memory until its parent
waited for it. `proc_leave_space_at_exit` does the last thread's own clear-child-tid
handoff while there is memory to write it to, waits until every peer is freed
(`proc_wait_alone`, exec's wait: a peer's tail writes that memory too), leaves the space
under [[lock-proc-table]] (`proc_leave_space_locked`, [[sub-kernel-proc]]) and, when it was
the last owner, runs `addrspace_destroy` with no lock held and interrupts served. The
dying thread goes on with `sched_leave_addrspace`'s translation, a kernel thread's, which
maps nothing: the pointer and the translation change in one masked hold, for a switch
between them would bring the thread back on an ASID that a rollover may have given away.
From there on nothing may touch user memory (a uaccess is refused by its fixup), and
`Proc.as` is NULL on a Proc still `ALIVE`: devproc's `mem`, `maps` and `status`, weft's
reaper and clunk, and the image join take that for an answer.
`proc_become_zombie_locked` extincts on a Proc that still has a space.

**The territory release rides the same window** (arm-6 Part D, IDENTITY-DESIGN
9.9.1; extends #926/#68 from the handle table to the namespace). A Proc's
Territory — its per-Proc mounts + name-based cwd — was released only at reap
(`proc_free`), so a zombie or orphan kept a `spoor_ref` on every mount it
inherited, a per-user encrypted-home `--single-session` 9P proxy mount included;
login's synchronous `proxy.wait()` at logout then deadlocked on an orphan the
kernel could not reap in time (joey blocked in `wait(login)`; login blocked in
`proxy.wait`). `proc_release_territory_at_exit` releases it in the SAME
last-live-thread window as the handle close, and like it with interrupts served
(`sched_body_begin`; a namespace holds up to 1,024 mounts, and their release offers the CPU;
audit round 29, F5), with one added subtlety: devproc's
ns read (which takes a weak ref on the Territory there) and `format_cwd` read
`p->territory` under [[lock-proc-table]] (the #66c envelope), so the free cannot
run lock-free the way the handle-table free does. It is a
**detach-under-lock + free-outside-lock split** — NULL `p->territory` under the
table lock (a concurrent devproc reader then renders empty, and an ns read that
took its weak ref first renders from the struct it holds, then answers the
empty file when its second look finds NULL; [[sub-kernel-devproc]]), then
`territory_unref` the detached pointer with the lock dropped (its `spoor_clunk`
may sleep on a `Tclunk`). That unref is the last STRONG one, so the release,
and any wait a 9P clunk in it makes, runs here, at the instant of death, on the
exiting thread: an ns reader that took its ref before the detach holds a WEAK
ref, which keeps only the struct, and its drop at most frees it
([[sub-kernel-territory]]; OPEN-BUGS SA-5, the holotype round's F1, closed by
strong/weak refs).
Idempotent with `proc_free`'s later `territory_unref(NULL)`. Since fork
DEEP-COPIES the territory ([[sub-kernel-proc]]'s `territory_clone`; RFNAMEG
sharing is unsupported at v1.0), no sibling shares it and I-1 is trivially
preserved.

**The vfork park, and why death pays nothing for it.** A fork that shares the
parent's address space suspends the parent until the child leaves it, and the
child leaving is one of three events — it exec'd, it died, or it is gone from
the children list. The park reuses the parent's `child_waiters` list, which is
what makes **the death release free**: the ZOMBIE chokepoint already wakes that
list, so a vfork child dying releases its parent through machinery that predates
vfork by months. Only the exec release needed a new wake, and it is one line
under the same lock at the address-space swap.

The design principle is stated in the source and is worth carrying, because it
is the same one the [[dec-2026-08-15-cutover]] decision rests on:

> The release condition is not a *record* of the release, it **is** the release.

"The child is off my frame" means "the child no longer maps my address space",
and that is a fact already written down — the child's address-space pointer. A
flag would have been the obvious design and is strictly worse: it records the
release somewhere other than where the release happens, so a third release path
added later would silently strand every vfork parent. The pointer comparison
cannot drift from reality because it *is* reality.

Three properties keep it sound:

- **The comparison is not an ABA** only because the parent still holds a
  reference to the shared address space, so the outgoing object cannot be freed
  and its address cannot be recycled underneath the comparison. That is a
  direct dividend of the extraction having moved the VMA drain into the address
  space's last drop.
- **"Gone from the list" counts as released, deliberately.** It would mean some
  path removed the child without passing either release site, and the only two
  dispositions available are "resume" and "hang forever". A parent that resumes
  early corrupts a frame the child has already stopped using; a parent that
  hangs looks unkillable and never recovers. It fails toward the one that
  terminates.
- **A parent killed while parked returns `SLEEP_INTR` and does not loop** —
  re-sleeping would re-interrupt forever — and leaves nothing behind, because it
  registered no state anywhere but its own stack. The park re-initialises its
  waiter on every iteration so a wake left over from the previous pass cannot
  make it spin.

The exec-side wake is unconditional rather than tested against "is anyone
suspended", and the reason is this dossier's recurring one: a test would be a
second place that has to agree with the park about who is waiting. A spurious
wake costs a re-scan.

**The held spawn shares the park, and is the exception to its principle
(2026-09-29).** A spawn asked with `SPAWN_DEBUG_HELD` suspends its caller until
the child has parked in front of its first instruction
([[sub-kernel-birth-hold]]). The waiting discipline now lives once, in
`await_child_release`, and the vfork suspend and the birth wait differ only in
the release predicate each passes. Death releases both for free, through the
same chokepoint wake. Here the release condition *is* a record, because
nothing already written down says "the child has finished loading": the
child's birth-hold mark. The principle above is kept by the next best means.
Every write of that mark goes through one setter pair that wakes
`child_waiters` under the lock, so no path out of UNBORN can skip the wake.
Since 2026-09-30 the park sleeps in `sleep_death_only` (DEBUG-FS-DESIGN 5g),
so only the caller's group death returns it early. Its own terminate latch is
revocable, since a peer can install a handler or open the notes file, and a
parent that returned on it could live on with a vfork child still on its stack
or a held child still loading.

**The stop park.** Two independent owners can park a thread —
`debug_stop_req` (I-39) and `job_stop_req` (I-20) — and they share one park
(`el0_return_stop_check`, the `sleep`/`tsleep` detour, and each Thread's own
`debug_rendez`). Each resume clears **only its own owner**; the park
predicate is the disjunction, false in a dying group and in a Proc whose death is
committed ([[sub-kernel-notes]], "A latch's unwind commits the death"). Death overrides both:
the stop-check runs *after* the die-check at the tail (and before the notes
leg, so a stop in turn wins over a note), and reads the owners'
flags (`proc_stop_owned`), not the predicate, so a thread killed between the
two still enters the park; the park loop re-checks `group_exit_msg` on every
wake, so a kill racing a stop terminates the thread inside the park rather
than eret-ing to EL0. Only death does: the park
sleeps in `sleep_death_only`, so a terminate latch's wake is absorbed and a
stopped thread stays stopped. Once a resume lets it run, it meets the note as
the park returns, in the notes leg that follows on the synchronous and birth
tails; a park on the IRQ tail, which delivers no notes, leaves it to the next
checkpoint (DEBUG-FS-DESIGN 4.2, 5g). The second owner and its fans are
[[sub-kernel-jobctl]]; [[spec-pty-stop]] is the composition.

The loop checks death twice per pass since 2026-09-29: at the top, and again
after the wake condition passes. The second check is for a release that
follows a terminate. The debugger's exitkill release terminates the group and
only then clears the stop, and a `start` sent after a `kill` clears after the
kill. A thread that passed the top check just before the terminate would read
the cleared flags and `eret` into a group already dying. Both clears are
RELEASE stores ordered after the terminate's, so the ACQUIRE re-check sees it.
The held model of [[spec-debug-stop]] found the gap on its first run, and it
was never specific to the birth hold. The birth park runs the same loop with
its own wake condition. The model's action property `NoEretIntoDeath` states
the rule for both parks, and two buggy cfgs remove the check, one at each
park: `no_death_recheck` at the birth park and `no_death_recheck_tail` at the
stop park.

## Data structures

`Proc.group_exit_msg` — NULL means no termination; non-NULL is the die flag
**and** the last-out msg string. Set once by CAS, never cleared. Read ACQUIRE at
every die-check. Since #91 the numeric status is a **separate** field,
`Proc.exit_status` (int): the real exit byte, stored verbatim, no longer the
`"ok"`→0/else→1 collapse derived from the msg. `group_exit_msg` decides *whether*
the Proc dies and carries the msg; `exit_status` decides *what status* the
parent's wait reads. `Proc.term_sig` (u8, gcpark-b) is the death signal beside
it, 0 for an exit; `group_term_sig` is its set-once claim twin beside
`group_exit_code`. Both sit in the pad after `supp_gid_count`, moved there on
2026-11-02 when `note_caught` outgrew its u16 and took their old slot whole, so
`struct Proc` keeps its size. A death by the `term` note (2026-10-13) records
SIGTERM, 15; by `usr1` or `usr2` (2026-11-02), 10 or 12.

`Proc.debug_stop_req` / `job_stop_req` — the two stop owners, deliberately
in the same cache line so the tail's fast path reads both in two ACQUIRE
loads. `Thread.debug_rendez` is per-Thread, so a multi-thread target parks
each thread on its own single-waiter rendez.

`Proc.stop_report` (the signal, 0 for none) / `cont_report_pending` — the PTY-1e latches a
`WAIT_UNTRACED`/`WAIT_CONTINUED` wait reports and consumes, without reaping.

## Concurrency

Lock order, exhaustively:
`g_proc_table_lock → p->threads_lock → wait_lock → a timer base's lock → r->lock → cs->lock`,
plus the torpor leg `p->threads_lock → a bucket's lock → r->lock`
([[lock-proc-threads]], thread-model C3). The exit decision is one hold of the
thread lock: a non-last thread commits there and takes nothing else; the last
thread reads the claim, marks the close, drops every lock for the handle close,
then commits under the thread lock nested in `g_proc_table_lock` and publishes
ZOMBIE in that same global hold, so `wait_pid_for` never sees a ZOMBIE with a
thread still live (`thread_reap.tla` `ZombieImpliesAllExiting`). The
clear-child-tid store follows the commit and cannot sleep: the FILE page-in
refuses a thread that is not RUNNING ([[sub-kernel-fault]],
[[seam-exiting-tails-never-sleep]]). So the thread holds forks' copies off
from before the commit until it is made (`addrspace_hold_copies`, [[sub-kernel-addrspace]]).
A death that the delivery of a note comes upon gives back, first of all, the hold that the
delivery had (`notes_let_copies` in `exits_term`, [[sub-kernel-notes]]).
A bucket's lock and `wait_lock` never nest (torpor drops its lock before
`tsleep`). `smp_resched_others` and the IPI handler take no locks. No ABBA.

Acyclicity rests on one asymmetry: only the **owner** writes
`rendez_blocked_on`; the cascade only reads it. Every waker→sleeper edge is
therefore read-only, and no path takes a rendez lock and then reaches for
the table lock.

Double-wake is idempotent — a futex WAKE and the rendez walk can both target
the same waiter, and the second `wakeup()` no-ops on `waiter == NULL`.

## Invariants enforced

- [[inv-i24]] — group termination is atomic (one CAS), exactly-once (the
  last-out determination is unique under the lock, and a late `exits()` never
  records its status over the claim), and no Thread runs at EL0 after ZOMBIE.
- [[inv-i9]] — the death-wake generalization: no wake lost between a
  sleeper's cond-check and its sleep, for **every** rendez sleep. Extended
  by LS-5 to the terminate-disposition `interrupt` latch, which is read
  lock-free by the sleep predicate precisely because the sleep path can
  never take the notes-queue lock. For the same reason a read that finds a
  latch commits the death by a lock-free swap, not under that lock (vote 35):
  the commit then acts as group death does at the die-check, at the stop
  predicate, at exec's claim and at rfork's parent re-check. The five death-only waits read group death
  alone and register for the death wake exactly as every other sleep does.
- I-39/I-20 compatibility (`StopCompatI39`): neither resume may clear the
  other's owner.
- #713 composition: the die-check runs *before* the DAIF-masked
  ELR-set..eret window, and the die path is noreturn, so it never enters it.
- [[inv-i1]] (arm-6 Part D) — releasing the Territory at exit preserves per-Proc
  namespace isolation: fork deep-copies it (`territory_clone`; RFNAMEG
  unsupported), so a Proc's exit-time `territory_unref` decrements a count no
  other Proc holds. The arm-6 session hangup composes with I-24 above — every
  terminated member rides the same exactly-once cascade, and the leader's own
  hangup is idempotent under the set-once `group_exit_msg` CAS.

## Error paths

Death has no error returns — it extincts or it proceeds. `exits` extincts on
a corrupted thread/proc, on kproc, on a non-ALIVE Proc (double exits), and
on "a peer appeared during handle close" (structural corruption, since
EXITING is one-way and no spawner exists). `proc_fault_terminate` guards its
`name` against NULL — a latent case today, but the value is passed straight
to `uart_puts` and `strcmp`.

The one genuinely soft path: the clear-child-tid handoff is **best-effort**.
An unmapped tidptr skips the wake without extincting (a userspace bug), and
an unaligned one is refused up front because the fault-fixup table does not
catch alignment faults — an unguarded unaligned store would extinct the
kernel.

## Performance

Death is not a hot path and the code says so where it costs something (the
orphan rule's O(procs)-per-candidate walks). The cascade is O(threads) plus
one broadcast IPI, bounded by `ncpus-1`. The close window's cost is one
extra lock round-trip on the exit path.

## Prosecution

The #811 audit's **verified-sound set** is the do-not-re-prosecute preamble
for this surface: both I-9 interleavings, the Option-A stack pin, lock-order
acyclicity, `on_cpu`-spin termination, the walk-vs-`thread_free` UAF
closure, double-wake idempotency, the `exits`/self-kill lock balance, the
torpor `TSLEEP_INTR → TORPOR_OK` absorption, and all nine `*_INTR` arms
(each releases its lock before blocking and returns directly on INTR — no
re-sleep livelock). Re-prosecute only what a change touches.

What a change **must** re-establish:

- the flag-set-before-walk order and the register-then-observe pairing;
- `wait_lock` held across `wakeup` (delete it and a stack rendez can be
  popped under the waker);
- every `proc_group_terminate` caller holding the table lock;
- the ZOMBIE chokepoint's completeness — anything that must fire on *every*
  death path belongs in `proc_become_zombie_locked`, not in `exits()`;
- the close window's three properties, and that `exit_close_active` stays
  owner-set, bounded to the one close pass, and checked *first* in
  `thread_die_pending` (through `thread_death_held`);
- that only a kill sets `PROC_FLAG_EXIT_CLOSE_FORCED` -- on a lost CAS or a
  set `PROC_FLAG_EXIT_CLOSING`, or any `NOTE_SIG_KILL` termination of a confined
  Proc -- and before the wake loop (a close that re-checks after the wake must
  see it);
- death winning over both stop owners at every branch, the exit close
  included (a dying group is never asked to park).

## Seams

- [[seam-exiting-tails-never-sleep]] — the recorded property a future
  anon-COW/pageout must re-establish. Its preempt half is enforced since
  2026-10-20: an IRQ return does not switch out a thread that is not RUNNING
  ([[sub-kernel-sched]]), so a tail on a kthread-shaped path runs to its own
  `sched()`. Exec's wait for its peers to leave their CPUs
  ([[sub-kernel-proc]]) is the newest dependent on both halves.
- [[seam-close-flush-unbounded]] — a server that never answers held a flagged
  close; parts A-C (2026-10-07) bound it: the clunk never waits, and a second
  kill forces the close and hands the rest to the closer.
- [[seam-death-cascade-smp-harness]] — the 3-way interleaving no
  deterministic test reaches.

## Caveats

- **A kill during the final close** (resolved 2026-10-13, sig S-1): both
  last-out paths read the claim once, under the hold that marks the close, and
  a kill that lands after it forces the close and leaves the exit's status
  (operator vote, [[dec-2026-10-13-exit-wins-final-close]]; gcpark-b audit F5).
  The window between the commit and the close is a few instructions with no
  sleep: a kill from another CPU can land there, but it has no runtime witness
  except through the `KERNEL_TESTS` hook, the only way a test can put a kill
  there. A Proc with no handle table publishes no mark, and its exit still wins:
  the rule is the commit's claim read, the mark only what a kill forces.
- **The multi-thread `exits()` gate is gone.** `exits()` with live peers is
  no longer an extinction — since #811 it routes through the same cascade as
  `exit_group` and then self-exits. The absorbed reference doc still said
  otherwise, *four lines above* a paragraph describing the machinery in
  detail.
- **`group_exit_msg` set does not mean "killed".** A clean `exit_group(0)`
  sets it too. Treating the two as the same was #68 R1-F1
  ([[fnd-68-r1-f1]]) and cost silent data loss.
- **The re-admitted strand breaks on a second kill, not on the first.**
  `exit_close_active` suppresses both death legs, so a server that never
  answers holds the final close until a kill forces it (part B); the first
  kill, an `exit_group`, a hangup or `EXITKILL` never force. A confined Proc is
  the exception: every `NOTE_SIG_KILL` forces its close, the first one too, whoever
  sends it (`proc_confined`; above). A forced exit's
  parent can read the file before the closer's write lands: the I-38 window
  the second kill buys.
- The interrupt-terminate wake deliberately omits `smp_resched_others`,
  because the IRQ-from-EL0 tail evaluates only `group_exit_msg`, so an IPI
  cannot accelerate an interrupt-death. The no-IPI shape is also what lets
  the unit test drive the real waker on the single-CPU harness.
- **Nothing that a login session started outlives it**, also not on purpose. A
  program that is to go on after the logout has no door today.

- **A single-thread guarantee bounds threads, and says nothing about other
  processes.** exec resets the signal dispositions, and for one release it did so
  by *freeing* the table — reasoning from exec running alone that there could be
  only one reader. That guarantee bounds the *threads of this process*. It says
  nothing whatever about other processes, and the note-post path reaches this
  process's table with somebody else as the poster on essentially every call: the
  child-exit note to a parent, an explicit post, the process-group fan, the
  console interrupt, a terminal hangup. Those readers load the pointer with a
  bare acquire and hold no lock of exec's. So the free was a use-after-free
  across CPUs — one loads the pointer, this one frees it, the first dereferences
  freed slab.

  The fix resets **in place** and never frees; the allocation lives until reap,
  which is the lifetime it had before the free was moved forward to exec. Zeroing
  is byte-identical to the freshly-allocated table, so the dispositions really are
  back to default.

  Worth carrying as a shape, not just an incident: the wrong comment was not
  vague, it was *precise about the wrong scope*, and it cited a real guarantee
  that really does hold. The same exec path clears the hardware breakpoint and
  watchpoint slots under the same guarantee — and there the reasoning is sound,
  because a debugger can only have armed them while the target was fully stopped
  and this is the only live thread. Same guarantee, one valid use and one invalid one,
  forty lines apart. A third use is valid for the same reason: exec clears the
  caught-note claim (2026-09-30; a sub-field of `proc_flags` until S-2 moved it
  to the high byte of `Proc.note_caught`), and a claim is taken
  only by a thread of this process for its own wait, so with exec alone the clear
  is a guard, not a repair -- posters from other processes set caught bits, never
  claims ([[sub-kernel-notes]]). Since 2026-10-12 a posting walk can also take a
  claim on a thread's behalf (a designation), so exec clears the claim, the
  designation and the claim byte under the thread's `wait_lock`, where a walk
  designates: one made after the clear carries its claim bit too. A thread that
  exits drops its claim and its designation at the `THREAD_EXITING` commit
  (`notes_exit_drop_locked`, under the process-table lock), and the walk runs
  again if a family's note is still queued.

## Descriptor retention after last process (AS-2a)

Last-driver VMA quiescence counts AddrSpace process owners, excluding kernel
cleanup pins. A pin cannot suppress MMIO reset before the driver's mappings
are drained. The last owner retains a total reference while VMA teardown may
sleep; subsequent private-service cleanup can retain the exact descriptor and
independent anonymous buffers without retaining the process or its file VMAs.
ZOMBIE/death-wake ordering is unchanged. [[sub-kernel-addrspace]] owns the split;
ASYNC-SERVICE-SELF-REVIEW.md records native device and post-death refund tests.

## Provenance

[[chg-2026-08-15-proc-lineage]] is the re-sweep after the LINEAGE arc: the
vfork park that rides the existing child-waiter wake, and the exec-time
disposition reset that had to stop being a free.

**2026-08-16: flagged by co-tenancy, nothing owed.** The interval's `proc.c`
churn is entirely the exec path — the disposition reset this dossier already
records as having stopped being a free, plus its audit follow-up on store width.
The group-termination cascade, the zombie transition and the death-wake legs are
untouched. Checked by hunk context, not by reading the diff for anything
familiar; the exec-side content is on [[sub-kernel-proc]] and
[[sub-kernel-vivarium]].

[[chg-2026-09-05-death-exit-byte]] is the next earned interval: #91 (`f557beb2`)
made the ZOMBIE chokepoint capture the real exit byte in `exit_status` verbatim
instead of collapsing it to 0/1 — the exit-status half of self-hosting's C1 floor.

[[chg-2026-09-06-sys-thread-doc-absorb]] folds the `thread_clear_child_tid_handoff`
pthread-join wakeup absorbed from docs/reference/81: a peer Thread's exit atomically
zeroes its registered `clear_child_tid` and `torpor_wake`s joiners, silently
skipping a bad tidptr.

**2026-09-09: arm-6 — territory-at-exit (Part D, `8bcc2e3f`) + the kernel session
hangup (A1, `6758a1bd`); arc close `b1b68eaa`.** Part D moved the Territory
release from reap to the last-live-thread exit window (the detach-under-lock +
free-outside split), extending the #926/#68 close-at-exit discipline to the
namespace so a zombie/orphan stops pinning its inherited per-user home mount.
A1 added the session-leader-exit hangup to the ZOMBIE chokepoint (the
legate-teardown sibling), realizing A-5 decision (3)'s "no orphaned session
Proc" — kernel-driven because login lacks CAP_KILL (I-26 untouched). Scripture:
`564de51c` (IDENTITY-DESIGN 9.9.1). Formal audit (holotype-reviewer, Opus
fallback — Fable out of credits): SOUND 0/0/0/2 P3 — F1 fixed (the `sid==pid`
isolation's dependency on non-recycling pids documented at `session_hangup_cb`),
F2 tracked (the `setsid`-daemon residual, closed on 2026-12-25 by `login_sid`). SMP gate
40 boots, 0 corruption; ls-imperium arms 0-6 PASS.

2026-10-29 (thread-model C7): `el0_return_die_check` now runs on every first entry as well -- a spawned, forked or exec'd thread's first entry takes the EL0-return tail -- so "at every return-to-EL0" above has no exception left ([[sub-kernel-exception]]).

## PCI claims retained by register mappings (2026-09-17)

The device-quiesce VMA sweep now recognizes the PCI owner retained by ordinary
MMIO Burrows. Even after the PCI handle closes, the last address-space holder
quiesces DMA before draining mappings and DMA buffers. Live hostmem aliases keep
memory decoding enabled through the existing DMA-only quiesce rule. This extends
the existing mmap-then-close death protection to PCI register mappings; it is not
yet the approved interrupt-endpoint revocation path.

## PCI endpoints as the final owner (2026-09-17)

The handle sweep also resolves a PCI endpoint's retained function. It therefore
quiesces DMA and revokes delivery even if both parent handle and register mappings
were closed while an IRQ endpoint survived. Owner quiescence's terminal flag
prevents concurrent ARM/COMPLETE from restoring delivery during teardown.

## Terminal observers at death

`proc_become_zombie_locked` retires terminal interaction bindings where the dying
process is binder or observer and invalidates its controller nomination before
publishing death. Wake references protect retired poll lists through the later
wake; no Proc pointer is retained. The existing death, reparenting and wait
semantics remain unchanged. See [[sub-kernel-pts]].

## The exit close releases the phenotype's socket cache (2026-09-29, NP-5)

`proc_close_handles_at_exit` now also resets the Linux socket table
(`viv_socktab_reset`), right after `handle_table_free` and inside the same
`exit_close_active` window, for the same reason the handle table closes there
rather than at reap. NP-5 made each socket row hold a cached readiness Spoor, an
open fid at netd, and every fid under `/net/<proto>/N/` holds netd's slot N: a
cache released only at reap kept a socket the exiting process had closed open to
its peer (a forked worker's accepted connection, say) until the parent reaped the
zombie. The reset's clunks are close-time Tclunks, legal here for the same
reasons as the handle table's (the thread is still RUNNING, the Proc still
ALIVE). The table itself is still freed at `proc_free`
([[sub-kernel-proc]]); the reset is NULL-safe (a native Proc has no table).
`proc_close_handles_at_exit_for_test` drives the close on a Proc a test built
(`vivarium.socktab_ready_release_paths`).

## The device quiesce waits out a reaper unmap (2026-10-08, vmaguard)

The device-quiesce VMA sweep reads the address space's list without its lock,
in the exit close's RUNNING + ALIVE window and again at `proc_free`, which then has the console say what the
  driver's devices may still write to (`devmem_say`, [[sub-kernel-devmem]]). Every
peer has committed to EXITING by then, so the one other writer of that list is
the weft orphan reaper, which unmaps a stale framebuffer mapping cross-Proc
under the space's lock ([[sub-kernel-weft]]). The sweep now takes and drops
that lock before walking, which waits out an unmap already under way, and the
reaper no longer starts on a Proc that is non-ALIVE, or that carries
`PROC_FLAG_EXIT_CLOSING`, read under the same lock, while holding its space
alone (the only case the sweep walks). Both close sites
set the flag before the quiesce, so a reaper that takes the lock after the
barrier sees it. Before this, a reaper unmap could free a VMA the sweep was
about to step through. The reaper also holds the space by its lock rather than
a reference, because this sweep reads a reference count of 1 as "no other
holder": a transient reaper reference would have skipped a dying driver's
device reset (vmaguard audit r2 F1).
Both halves of the reaper's side changed on 2026-11-14 (next section).

## The reaper's skip is read from the space (2026-11-14, corona)

The quiesce's barrier now SETS `as->quiesced` under the space's lock instead of
only taking and dropping it, and the reaper reads that flag under the same lock:
it unmaps only while the flag is clear. The skip used to be read from the Proc,
`PROC_FLAG_EXIT_CLOSING` and a lifetime `ref` of 1, while this sweep decides to
walk on one OWNER (`addrspace_owner_count`); a kernel pin raises `ref` and not
`owners` -- a loom private ring holds one through the close, since the quiesce
runs before the handles close -- so a sole owner with a private ring walked
unlocked while the reaper read 2 and unmapped under the walk (OPEN-BUGS
2026-11-14T19:39:35Z, pre-existing since the reaper's check, 2026-10-08). The
reaper now holds the space by a pin, taken under the table lock and used after
it ([[sub-kernel-weft]]); the pin counts in `ref` only, so this sweep's owner
read never sees it. Every caller of the walk sets the flag: the exit close and
the reap (one owner) and the last owner's drain (none), so the flag means "a death
path owns the list" and is never cleared. `weft.reap_skips_a_pinned_sole_owner`
is the witness.


## Exec resets the image's devices; the last reference resets what is mapped (2026-10-08, execquiesce)

Exec used to drain the old address space with no device reset. A driver that
mapped a DMA buffer and closed its descriptor holds the buffer only by the
mapping, so exec's drain freed it while the device it had been handed to could
still be armed, and the device then wrote into recycled memory: RW-7 R3-F1 on
exec instead of death. By the operator's vote (2026-10-08), exec now resets the
devices of the image it leaves. `proc_exec_replace` drops its reference to the
old space with `addrspace_release`, and when that drop is the last it runs the
handle-table walk (`quiesce_fd_devices`) before `addrspace_destroy` drains the
space. A holder that remains -- a vfork parent, an RFMEM sibling -- keeps the
mappings and may still be driving the device, and the drain frees nothing. Deciding by
the drop rather than by reading the count first matters: a sharer's reap racing
the exec could otherwise take the last reference after the exec read two. The
close-on-exec sweep runs after the replace, so the walk still sees a descriptor
about to close. A device whose descriptor survives into the new image arrives
reset: a virtio-mmio device initializes again from status 0; a PCI function is
revoked (`pci_quiesce` is terminal), and its claim frees for a new one only once
the new image has closed that descriptor and every IRQ descriptor of the
function (each holds a reference) and no hostmem client still maps one of its
BARs (each hostmem Burrow holds one too).

The mapped-device walk moved too. A dying holder reads the space's count at its
exit close and drops its reference later, so
two holders leaving at once can each read the other's reference and both skip
the walk, and the last drop then drained with the device armed. `addrspace_unref` now runs the
walk (`addrspace_quiesce_mapped_devices`, [[sub-kernel-addrspace]]) at the last
reference, before the drain, so the reset cannot be missed however the holders
left. The exit close keeps its own sole-gated walk: a DMA buffer held only by a
handle frees at that close, before any drain. A device reset twice is reset
once; `status = 0` and a revoked PCI function are both idempotent.

Residual, by the vote: an exec whose drop is not the last resets nothing. Two
classes of buffer can then free under an armed device: one a close-on-exec
descriptor held alone, which the exec's own close-on-exec sweep frees at once,
and one left mapped in the shared space, which frees when the last holder leaves
(that drain resets only what the space maps). Death has no such gap -- its
handle-table walk runs ungated, before the handles close -- because a dying
Proc's descriptors go regardless, while a shared exec's sharer may still be
driving the device through a mapping. Setting close-on-exec on a DMA descriptor
the device holds is the driver releasing what the device still uses. A sibling that has exited but is not yet reaped still holds
the space, so it counts as a holder although it cannot drive anything; that is a
deliberate over-approximation of "held alone" (a gate on live holders, like the
image join's zombie count, would be the precise form). A device armed but
reachable only through a descriptor has had its registers unmapped by its own
driver, and was stopped then: since 2026-12-28 the last reference to a register
range resets the transports in it ([[sub-kernel-hwcap]]), which closes that half of the R3-F1
residual. What stays of it is a buffer that a driver releases under registers it still holds. Witnesses: `devmem.registers_that_go_stop_their_device`, `virtio.exec_quiesces_devices`
(a shared exec resets nothing; a sole exec resets the device its descriptor
claims, by its own walk, before the drain -- a teardown stamp orders the two --
and the device only its mapping claims, by the drain's)
and `virtio.last_unref_quiesces_mapped_device` (a holder that saw a second
reference skipped, then a bare last drop: the drain resets).

(`vivarium.socktab_ready_release_paths`). Since 17:09Z (2026-10-19) each
socket()-born row also holds a reference to its ctl Spoor, the identity its
verb arms check ([[sub-kernel-vivarium]]); that is the fid the fd holds, and
the same reset releases the row's reference, so the ctl fid closes with the fds
rather than at reap.

## AS-2b admission (October 4)

Asynchronous admission snapshots never retain a Proc pointer. The table-locked
ALIVE+stripes+exact-AddrSpace check refuses zombie/reaped creators and the old
image after exec; only values escape. This prerequisite adds no death hook or
retirement worker yet. The eventual scope latch must close admission before
owner cleanup, and descriptor/buffer pins must outlive pending local borrows.

## Private ring sharing and fork exclusion

A private-ring guard is a descriptor pin, not a process owner. Last-owner death
still drains VMAs; the guard's eventual local-retirement release can destroy the
remaining descriptor without a second drain or a dead Proc pointer. Guard hooks
for the private Loom consumer are pending; no new death sweep is active.

## Private worker refund after reap

The pending private owner uses ProcSqpollTicket, not a saved Proc pointer.
Release consumes the ticket under lifecycle lock even after the creator has
been reaped; only a still-present matching stripes identity has its count
decremented. ZOMBIE retains a counter, exec retains that same process counter,
and replacement descriptors are untouched. Actual worker retirement must precede
release. This adds no active death/close hook yet; see [[sub-kernel-proc]].

## 2026-10-07: flagged by co-tenancy, nothing owed (AS-R9)

`kernel/proc.c` moved +6 lines since this dossier's date and `quaestor stale`
flagged it, as it flags every owner of that file -- churn is measured per FILE,
not per surface ([[chg-2026-08-15-stale-by-cotenancy]], which recorded the same
disposition for this surface once before).

The entire delta is ONE hunk: `handle_private_exec_latch(p)` plus its five-line
comment inside `proc_exec_replace`. Checked by bounded token count against this
dossier's own material rather than by eye (word-bounded: the first pass of the 08-15 sweep reported churn that did not exist because `sid` matched inside `ASID`):

    proc_exec_replace        0 mentions in this dossier
    handle_private_exec_latch / private_exec   0
    close_on_exec                              0

This dossier never names the exec-replace path at all, and the hunk touches no part of the death path -- not the ZOMBIE chokepoint, not the universal death-wake, not reaping. Nothing of its material moved. The fact is owed by [[sub-kernel-proc]], which owns
`proc_exec_replace`, and it is recorded there. Dated current rather than left
flagged, so the next session does not redo this check.
