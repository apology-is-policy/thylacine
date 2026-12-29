---
id: sub-kernel-jobctl
type: sub
title: "Job control — the second owner of the stop park, the catchability gate, and the POSIX orphan rule"
parent: moc-kernel-execution
code: [kernel/proc.c, kernel/include/thylacine/proc.h, usr/susp-mask-child/src/main.rs, usr/pouch-hello/pouch-hello-susp.c]
audit: hard
guarded-by: [inv-i20, inv-i39, inv-i9, inv-i19]
validated-by: [spec-pty-stop, spec-pty-stop-post, spec-pty-stop-left, spec-pty-stop-pair, spec-debug-stop, prose, gate-smp]
locks: [lock-proc-table, lock-wait]
hazards: []
abis: []
design: ["docs/PTY-DESIGN.md section 4"]
created: 2026-08-03
updated: 2026-12-29
---
## Purpose

Ctrl-Z. A foreground process group stops; the shell takes the terminal back;
`fg` resumes it. The machinery is about three hundred lines inside the process
file, and it exists because the debugger got there first.

The debugger already had a stop: a per-Proc flag, threads parking at their
EL0-return checkpoint, a resume that clears the flag. Job control needs the
same park for an entirely unrelated reason. The whole difficulty is that
**one park now has two independent owners**, and the obvious implementation —
one flag — is wrong in a way no single-owner test can detect.

## Contract

**Session-leader exit (2026-09-17).** `proc_arm_session_hangup` marks the
login session leader whose death must hang up the remaining session peers and whatever
else the session started, a program that left it with `setsid` included ([[sub-kernel-death]]).
Once the
machine is closing it refuses, and the spawn that asked ends the child before its first
instruction ([[sub-kernel-power]]).
`proc_session_hangup_if_leader` runs at the ZOMBIE transition under the process
table lock. This cooperates with, but does not replace, membership-based
Imperium scope revocation in [[sub-kernel-caps]]. The hangup note is distinct
from an interactive Ctrl-C.


| Function | Contract |
|---|---|
| `proc_job_stop_pgrp(pgid)` | the suspend fan: per member, decide caught-vs-stop, return the affected count |
| `proc_job_cont_pgrp(pgid)` | the continue fan: post the note, run the caught-note wake, and resume every alive member |
| `proc_job_stop_proc(m)` / `proc_job_cont_proc(m)` | the single-target `/proc` verbs — **unconditional**, no note, no gate |
| `proc_orphan_rule_locked(dying)` | at every death, hangup-then-continue any group this death newly orphans |
| `proc_pgrp_in_session(pgid, sid)` | the membership gate the terminal calls run *before* locking |
| `proc_job_read_behind(t, sp)` | a read of the caller's terminal from the background: the suspend fan with `tty:ttin` for the reader's own group, then the reader's park. 0 to ask again, or the error the read ends with |
| `proc_job_stop_self(m, name)` | the **self-stop**: apply a *caught* suspend's default STOP to the caller — no note, no re-run of the catchability gate, gated instead on freshness + not-orphaned |

The two fans are called from the terminal seam ([[sub-kernel-pts]]); the two
single-target calls from `/proc/<pid>/ctl` ([[sub-kernel-devproc]]); the orphan
rule from the zombie chokepoint ([[sub-kernel-death]]); the self-stop from the
note path ([[sub-kernel-notes]]) — both `SYS_NOTED(NDFLT)` on a suspend note and
the delivery of a `tty:susp` a masking process opted to receive.

## Mechanism

### Two owners, two flags

A thread parks iff `debug_stop_req | job_stop_req`, and **each resume clears
only its own flag**. A continue can never run a debugger-stopped thread; a
detach can never release a Ctrl-Z.

The job flag physically occupies the padding slot after the debug flag — same
cache line, so the return-tail fast path that reads both pays for one line.
That is a deliberate placement, asserted at its offset, and it means adding
the second stop owner cost the Proc structure nothing.

Neither flag propagates across `rfork`. A spawned child is neither being
debugged nor Ctrl-Z'd.

[[spec-pty-stop]] exists for exactly this composition, with a buggy
configuration whose only fault is a resume that clears both flags.

### The catchability gate

A suspend character does not simply stop the group. Per member:

- **Caught** — the member has an async handler, or manages its own notes via
  a notes fd, or every one of its threads masks the terminal note family. The
  note is posted and delivered on the member's terms; **no stop**. The poster
  runs the caught-note wake too, so a handler-bearing member already asleep in
  an interruptible wait takes the note now rather than at its next wake
  ([[sub-kernel-notes]]).
- **Uncaught and resumable** — the default stop fires, and *consumes* the
  signal. No note is posted.
- **Uncaught and orphaned** — discarded entirely. Nothing posted, nothing
  stopped.

The first branch is not a nicety. Terminal multiplexers and shells catch
suspend to save terminal state before yielding it, and an uncatchable suspend
would fail the project's own terminal-emulator goal.

The third branch is POSIX's stop-suppression rule and its reasoning is
mechanical: an orphaned group has no process left that could resume it, so
stopping it is stopping it forever.

**The gate runs at post time, not at the return tail** — which is the reverse
of the uncaught-interrupt terminate, whose decision is deferred to delivery.
The asymmetry is because the stop is *applied* by the poster and the terminate
is applied by the target.

**The gate is asked twice when its first answer is "note".** A member whose
threads all mask the family gets the note, and the stop is applied where a
thread lets the family in, at its return tail. A thread that enters a wait with
a mask of its own does that without reaching its tail: `notes_wait_mask_begin`
puts the mask in, looks at the queue once, and the call sleeps. If the fan read
the old mask and the look came before the fan's post, the thread would sleep
over a stop its mask lets in, since a queued default stop arms no latch and
wakes nobody. So `job_stop_cb` asks again *after* the post. The look and the
post both hold the queue's lock, hence a look that found nothing was made with a
mask the second answer sees. When that answer is "stop", the fan takes the note
back (`notes_discard_name`) and applies the stop itself. Two cases it tells
apart: a thread at its tail may have taken the note first, and then the stop is
that thread's and the fan applies none; and a full queue may have refused the
post, and then the second answer alone decides. One stop stands for every
suspend note that was queued, as a second Ctrl-Z does nothing to a stopped job.
The fan is the same for `tty:ttin`, and takes back only the note it was called with.
[[spec-pty-stop-post]] is the model.

**A disposition that changes asks the same question** (`proc_job_stop_queued`,
called by `notes_disposition_reread`). A suspend posted to a handler lies in the
queue; when the handler goes, it is a default stop that nobody was told of. If a
thread lets the family in, the change takes the queued notes and stops the Proc
by `proc_job_stop_self`'s rules: not for an orphaned group, and not after a cont.
It asks for each stop note of the table by its name (`notes_stop_name`), takes all that
it may, and hands them to the self-stop as one set.

**Two stop notes are one stop** ([[spec-pty-stop-pair]]). Whoever lets them out (the tail,
the start of a wait, this change) hands over all that it took, as a set of
`notes_stop_bit`. `proc_job_stop_self_locked` applies one stop, by the first of them, in
the table's order, that no continue has overtaken. So an old note does not hide a fresh
one, and of two fresh ones the stop is the suspend's whichever was queued first; the wait
word tells the parent which (`notes_stop_signal`).

Three others ask it too ([[sub-kernel-notes]]): a wait for notes that takes a fatal note,
for which a peer may have left a stop, a read of a notes fd that takes one, and a wait that
puts a stop back.

**A thread that lets a fatal note in as well does not count here**
(`notes_lets_a_fatal_in`). It has left the stop for that note, and it dies or looks
again when its mask changes. The question goes thread by thread, since a peer may
sleep with the stop alone let in, and then the stop is applied whatever the other
lets in. Nothing is decided for a thread that is not the caller: the change of a
disposition ends no peer, whether it sleeps, runs or is stopped. The fan does not ask
for a fatal note (DEBUG-FS-DESIGN 5g). A thread that has exited, or that an exec has
doomed, stays on the list until its last switch-out and looks at no note again, so
neither the fan nor this question reads its mask. `proc_job_stop_one_locked` refuses a
Proc whose death is committed, as it refuses one whose group is exiting.
[[spec-pty-stop-left]] is the model.

A handler registered concurrently with the decision orders before or after it,
indistinguishable from the signal arriving a moment earlier — the ordinary
POSIX signal race, and the reason the reads here are lock-free.

### One reschedule for the whole group

Setting the flag is not enough: a member running at EL0 on another CPU has to
trap somewhere to notice. Each member's *own* sleepers are woken as it is
stopped, but the cross-CPU kick is a **broadcast**, so the fan issues exactly
one after the walk rather than one per member — and only if a member actually
stopped, since a pure note fan needs no kick.

The periodic tick is the floor if the kick is missed, which is the same
delivery argument the group-termination path rests on.

### A read from the background

The second thing that stops a job (2026-12-25, PTY-DESIGN 4.2, [[dec-2026-12-25-background-read]]). `dev9p_read`
([[sub-kernel-ninep-dev9p]]) asks the terminal registry who is in front, and a reader that is not calls
`proc_job_read_behind`. The fan is the suspend's, `job_stop_fan_locked`, which takes the note's name; the member's gate,
the orphan rule and the one reschedule are the same code. Whether the reader is behind at all is asked again first
(`pts_reader_of`, table lock then `g_pts_lock`): `fg` moves the terminal and then continues, and its continue does nothing
to a job that is not stopped yet, so a stop on the old answer would stand with nobody to end it
(`tty_read.fg_beats_the_stop`). What is the reader's alone comes next, in the same hold of the process-table lock: an ignored note, the reading thread's own mask, or an orphaned group end the read with EIO, and
no note goes out. After the fan:

- the default stop: the reader parks here and not at its tail, for its read is not over, and returns 0;
- a handler: EINTR, marked so that a call that may start again does;
- a Proc that reads its own notes: the note, and EIO. Nothing else would end a loop that reads again.

**A continue wakes every sleeper**, where it used to wake only the parked. The stop's wake reaches a reader that sleeps on
the terminal; one that is back in its sleep before it looked is not in its park when the continue comes, and would sleep on
as if in front. The resume sets `Thread.job_continued` on each thread, then lifts the stop, then walks, and that wait ends at
the mark. In that order, since a reader that is about to send looks at the stop and then at the mark and has to see one of
them (`tty_read.resume_marks_first`). To any
other sleeper the wake is a hint: it looks and sleeps again.

### The wake that must not complete

Waking a stopped process's sleepers is not the same as waking a dying one's.

The death cascade fabricates a *completed* wait — harmless for a Proc that is
about to stop existing. Applied to a stop it was a real bug: the fabricated
success rode back to EL0 at resume and made every timed wait *finish* instead
of continue, so a resumed `sleep` exited, `fg` reported the job done, and a
second Ctrl-Z found no job at all.

The stop path therefore uses a **non-completing** wake: the waiter is roused,
finds its wait unsatisfied, re-loops into the stop detour, and parks with the
wait preserved. On resume it re-registers with its original deadline. Parks
and re-parks — the same shape Linux uses for a stop over a futex wait.

The walk passes a thread already in its stop park by: a second stop, a job stop
over a debugger's or the reverse, changes nothing that park waits on, so the
wake could only be absorbed, and a thread run to absorb it would read as
unsettled to a debugger holding the other stop (DEBUG-FS-DESIGN 5g). A stop park
is woken by a resume or by death alone.

### The report latches

A parent waiting with the untraced or continued options learns about a stop or
a resume without reaping. Two fields on the Proc: `stop_report`, the signal the stop is reported by (20 for a
suspend, 21 for a read from the background, 0 for none), and the boolean `cont_report_pending`. Both are set under the process-table
lock, consumed by the wait scan under that same lock — so the register-then-
observe argument is the zombie wake's, unchanged.

**Each latch supersedes the other.** A stop clears any unreported continue and
vice versa, so a parent that missed an edge sees the *current* state rather
than a queue of stale ones. And a second suspend on an already-stopped process
is discarded without re-arming the latch, which is POSIX.

**A dying child reports neither.** The wait's report arm skips a child whose
group is dying, so a stop latched before the kill and a continue after it stay
in their latches, and the child's zombie reports the death. POSIX reports a
child that is stopped, and a dying one is not; Linux's group exit clears the
stopped state and ignores a later continue (DEBUG-FS-DESIGN 5g).

### The `/proc` verbs are a different animal

`proc_job_stop_proc` and its resume take a single Proc and are **unconditional**:
no note, no catchability gate. A `/proc` stop is Plan 9's `stop` — uncatchable
exactly as the `/proc` kill beside it is uncatchable, and authorized by the
same two-axis gate, on the argument that stopping is strictly weaker than the
killing that gate already permits.

They share the per-member primitives with the terminal fan, so the report
latches still fire and the parent still sees the edge — correct, because
whoever stops a process, it is the *parent* whose wait reports it.

### The self-stop — a process that caught the suspend and asked for it anyway

The catchability gate's *caught* branch posts the suspend note and stops
nothing; the process now holds the note and decides. A shell that catches it to
save terminal state, having saved it, then wants the default action — the stop
it dodged. It gets there by `SYS_NOTED(NDFLT)` (or, for a process that merely
masks the family and opted to receive the note, the note's own delivery), and
that lands in `proc_job_stop_self` — a **third stop source** distinct from both
the terminal fan and the `/proc` verbs, called from [[sub-kernel-notes]].

Its defining property is what it must *not* do: **it does not re-run the
catchability gate.** The gate's question — "does this process catch the note?" —
is already answered *yes*; re-asking it here would read the handler address,
conclude "caught", and refuse the very stop the handler just requested. That is
the ignore bug the `#15` work names explicitly.

So the self-stop replaces the gate with two premises of its own, both read under
the process-table lock so a continue cannot land between the check and the stop:

- **Freshness** (`susp_stop_armed`, the `#240` guard): a bit for each stop note, set by
  its post. A continue that overtook this stop cleared them all, so a stale `NDFLT`
  arriving after the job was already resumed stops nothing, and neither does a post of
  the other note since then: that sets its own bit alone. This is the self-path analog of the report
  latches' mutual supersession — a disposition decided at *post* time, applied
  at *noted* time, and the world may have moved in between.
- **Not orphaned** (`pgrp_orphaned_locked`): the same POSIX stop-suppression the
  fan applies, re-checked here because the fan's check was at post time and the
  group may have been orphaned since — carrier loss (the terminal gone though
  the shell lives) as well as shell death.

If it stops, it reuses `proc_job_stop_one_locked` — so the report latches fire
exactly as the fan's do — and issues the one reschedule broadcast for peers
running at EL0 on other CPUs (the caller itself parks a few instructions later,
at its own EL0-return tail).

### The orphan rule

POSIX 2.4.3: when a process group becomes newly orphaned and has stopped
members, each member gets a hangup followed by a continue. It runs at the
zombie chokepoint, **before** the reparent, with the dying Proc excluded from
every walk as already-dead — so the question asked is "orphaned once I am
gone", which is precisely what the reparent to init is about to make true.

A death can newly-orphan two disjoint things, and both are checked:

- **Each distinct group among its alive children** — but only if the dying
  Proc itself anchored that group. A non-anchoring parent's death changes
  nothing, and re-signalling an already-orphaned group would deliver a
  spurious and possibly lethal hangup.
- **Its own group**, if its own parent edge was that group's anchor.

*Anchored* means: some alive member has an alive parent in the same session
and a different group — a shell-shaped process that could still resume it.
*Has stopped members* means a member job-stopped and not dying: a dying one
takes no stop and will never need the continue (DEBUG-FS-DESIGN 5g), and
counting it would send its group's running members a hangup POSIX never
sends — Linux's group exit clears the stopped state, so `has_stopped_jobs`
is false there too.

Children are deduplicated by first-sibling-with-this-group, without allocating,
which the child cap makes safe. The walks are linear in the process count per
candidate; death is not a hot path and the fan is the rare case.

The per-member order is hangup, then the terminate wake, then continue, then
the caught-note wake, then the job resume: POSIX's order for a newly orphaned
stopped group (SIGHUP, then SIGCONT). A member that dies of the hangup records
`SIGHUP` for its parent's packed wait (gcpark-b, 2026-10-12; [[sub-kernel-death]]).
The hangup arms `tty:hup`'s terminate latch (`PROC_FLAG_HUP_TERMINATE_PENDING`;
`tty:quit` has its own since 2026-11-09), and
the wake unwinds the member's blocked threads to die at their tails. The
caught-note wake comes after **both** posts because a member may ignore the
hangup and still catch the continue; a wake between them would find nothing
armed. Both wakes pass a stop-parked thread by, and it stays stopped
(DEBUG-FS-DESIGN 5g). The job resume then lets it run, and it meets the hangup
at its next note checkpoint: a nested sleeper at once, as its own wait unwinds
for the latch; a thread parked at a synchronous or birth tail as the park
returns, in the notes leg that follows it; and a thread parked at the IRQ tail,
which delivers no notes, at its next syscall's tail (DEBUG-FS-DESIGN 4.2). A
caught continue waits for the resume the same way.

**Death wins from inside a stop** — the same clause the debugger's stop must
satisfy, restated against the second owner. Without it, killing a Ctrl-Z'd job
would hang forever. Group death clears neither flag, so the park predicate reads
false once the group's exit message is published (`proc_stop_requested`), and so it
does once the Proc's death is committed (ARCH 8.8.2, [[sub-kernel-notes]]): the
dying Proc's last thread, which reads no death while it closes its handles,
never parks for the stop, and one parked while its group lived leaves when it
dies. The flags a stop set before the kill stay set, because the tail reads
them (below). **No stop parks an exec either** (thread-model C5, SF-1): the park
predicate also reads false while another thread's exec holds the process
(`exec_task`, [[sub-kernel-proc]]), as Linux's group stop refuses while
`group_exec_task` is set. Otherwise the execer's death-only claim wait took the
sleep path's stop detour, parked with the claim held while its doomed peers
were exiting, and devproc read the target as fully stopped under the dying
threads' final switch ([[sub-kernel-devproc]]); the stop stands, and the new
image meets it. A dying Proc takes no new stop: `proc_job_stop_one_locked`
refuses it under the table lock (the terminate's lock), so a Ctrl-Z or
`/proc` `suspend` after the kill sets no flag and latches no report for the
parent — `pty_stop.tla`'s `StopJob` is guarded so — and `/ctl/procs` shows a
dying Proc's own state, never STOPPED. The tail reads the flags themselves (`proc_stop_owned`), so
a thread killed after its die check still dies inside the park.

Since 2026-09-29 the shared park checks death a second time, after its wake
condition passes ([[sub-kernel-death]]). A job resume that lands just after a
group termination would otherwise let a stopped thread that had passed the
first check read "no owner holds me" and `eret` into a dying group. The gap was
found in the debugger's model, but the loop is shared, so this owner gets the
same close.

## Data structures

No structures of its own. Four fields on the Proc — the job stop flag, the
freshness guard the self-stop reads (`susp_stop_armed`), and the two report
latches — plus five small stack-allocated walk contexts. All four sit in the
same tail-pad region as the debugger's stop flag, so the second stop owner cost
the structure nothing. Every walk is a callback over the process tree under one
lock hold, with no allocation anywhere on the path.

## Concurrency

Everything runs under [[lock-proc-table]], which pins group membership, the
parent edges, and the thread lists for the duration of a fan. The per-thread
[[lock-wait]] nests under it for the wake walks — the established order, shared
with the death cascade.

The stop and resume flags are release-stored and acquire-loaded, matching the
debugger's flag discipline exactly, because the park predicate reads both (and,
when either is set, `group_exit_msg`, acquire-loaded too).

The catchability gate reads the handler address, the process flags, and each
thread's note mask lock-free. The thread walk holds the member's thread lock, taken per member under the fan's `g_proc_table_lock` ([[lock-proc-threads]]);
the mask is owner-written, so the cross-thread load is a benign race made
explicit.

**One predicate, two polarities.** The self-managing-notes query fails closed
toward *not* self-managing, and its comment justifies that as the safe default
for the uncaught-interrupt terminate — an unverifiable Proc must not dodge
being terminated. Here the same answer pushes toward *stopping*. Both land on
"act on it", so the default is safe in both, but only one of the two reasons is
written down. A fail-closed default is closed relative to a particular
question, and this predicate now answers two.

## Invariants enforced

[[inv-i20]]'s stop leg, and it is the composition rather than the stop that is
load-bearing: `StopCompatI39` — a debug stop persists until its own resume, and
a job resume never clears it, and the converse.

[[inv-i39]] survives unchanged: a job stop confers no debug readability, and
the debugger's fully-stopped predicate deliberately still means *debug*-stopped
only.

[[inv-i9]] on both the wake cascade and the report latch — register-then-
observe under the same lock the observer re-scans under.

[[inv-i19]] on the note posts, which run through the ordinary delivery path.

## Error paths

The fans do not fail. They return counts — members affected, members visited —
and a zero group id returns zero. The single-target calls are idempotent by
their guards: a second stop or a resume of a running Proc is a no-op, and the
boot Proc is never a stop target.

The membership gate returns a plain boolean and treats a zero group as absent.

## Performance

Every fan is a full process-tree walk under the global lock. The orphan rule
is worse — up to two walks per candidate group per death. Both are justified by
their frequency: a suspend is a keystroke, and the orphan fan requires a death
that newly orphans a group *with stopped members*, which is rare.

The one place frequency was engineered is the reschedule broadcast, hoisted out
of the per-member loop.

## Prosecution

- The two stop flags must stay separate, and each resume must clear only its
  own. This is the invariant the sibling model exists to hold.
- Death must keep winning from inside a stop, on every path, including a
  resume that lands after the terminate (the park's second death check).
- The catchability gate's three outcomes must stay exhaustive and mutually
  exclusive — in particular, the uncaught-and-orphaned branch must keep
  discarding rather than falling through to a stop.
- The orphan rule must keep excluding the dying Proc from every walk, and must
  keep firing only for *newly* orphaned groups — re-signalling an
  already-orphaned group is a spurious and possibly lethal hangup. A dying
  member must not count as a stopped one, for the same reason.
- Every reader that asks "is this Proc stopped" must answer no for a dying
  one: the stop delivers, the orphan rule's stopped test, the STOPPED column,
  the wait's report arm.
- The stop wake must stay non-completing. A completing wake is the shape that
  silently finishes timed waits.
- The report latches must keep superseding each other rather than queueing.

## Seams

**A group stopped through a terminal and then displaced from the foreground**
— the ordinary sequence after a Ctrl-Z, since the shell re-seats itself — is
not tracked by provenance. It is covered by composition: the shell receives
the teardown hangup; if it dies, the orphan rule reaches its newly-orphaned
stopped groups; if it survives, its slave fd still resolves and the resume
path still works. Once the terminal entry is freed, that last leg dies with
it, and the hangup-surviving-shell-with-stopped-jobs corner needs a
kill-authority continue.

## Caveats

**The design's motivation and the built mechanism differ on leader death.**
See [[sub-kernel-pts]]'s caveats and task #68 — the orphan rule is what exists,
and it is narrower than the POSIX rule the design cites.

**Only the terminal path consults the catchability gate.** The other two stop
sources bypass it, for opposite reasons. The `/proc` verb never asks because a
`/proc` stop is unconditional by design. The self-stop never asks because the
gate was *already* asked and answered yes — re-asking would read the live
handler, conclude "caught", and refuse the very stop the caller requested via
`NDFLT`. All three reuse the same per-member helper, so the choice of shape is
not derivable from the primitives: a fourth stop source would have to make it
afresh, exactly as the self-stop did when it chose freshness-plus-orphan over
the gate.

## Process membership versus cleanup lifetime (AS-2a)

Kernel descriptor pins are not Procs and never join a session or process group.
The AddrSpace owner/total split in [[sub-kernel-addrspace]] leaves job-control
membership, stop ownership, wait reports and orphan decisions on their existing
Proc-table paths. An ownerless accounting descriptor can outlive reaping without
creating a live group member. The fresh CPU1 boot includes the existing job-control
tests; this prerequisite makes no new stop-protocol or graphical qualification.

## Provenance

[[arc-pty]] sub-chunks PTY-1e (the report latches and the wait selectors) and
PTY-1f (the stop, the catchability gate, the orphan rule, the resume), with the
single-target verbs arriving from the process-monitor tool. The suspend-over-
timed-wait fix is later, from the terminal arc's own shakedown.

## Tests

`tty_read.*` (kernel/test/test_tty_read.c) drives the stop from the read: the whole group stops and is reported as 21, a
continue in the background stops it again, one in front lets the read go on, and a continue reaches a reader that never
parked. The group of 21 in the wait word is `proc.wait_pid_for_report_not_reap`'s.

`proc.job_stop_owner_algebra` is the composition — the two flags and the four
combinations of stop and resume. `proc.job_steps_tell_the_waiters` holds the
wakes: a stop and a continue each tell the parent's `child_waiters`, a continue
the member's own too. `proc.job_stop_park_report_cont_live` and
`proc.wait_pid_for_report_not_reap` / `proc.wait_pid_syscall_untraced_flag`
cover the latches; the report test's last leg gives a dying child both latches
and it reports neither, where the same child alive reports its continue. `proc.job_stop_preserves_torpor_wait` is the
non-completing-wake regression, and it is the sharpest test here: it asserts a
timed wait *survives* a stop, which is the property whose absence produced a
visible shell bug rather than a crash.

`proc.job_stop_orphan_rule` carries both polarities in one body — a suspend on
an orphaned group affects nobody and posts nothing, and then the *same*
suspend on the same group, once re-homed under an anchoring parent, stops it.
Two outcomes from one stimulus with only the anchoring changed, which is what
makes it a test of the rule rather than of the fan. Its death leg orphans two
more groups with the same anchor's death: in one the stopped member lives and
its running peer is hupped, in the other the stopped member is dying and its
running peer is not.

`notes.susp_crosses_a_masked_wait` runs a function before the fan's post and in
the window between the post and the second answer (`proc_test_set_job_stop_window`),
where it opens a mask, takes the note as a tail would, or makes the start of a
real wait. Its legs: a mask that stays, one that opens, a tail that was first, two
keys and one stop, a full queue, a handler, an orphaned group, a wait's own look
ahead of the post, a handler that goes between the answers, and a second thread
that lets the family in where the first holds it.
`notewait.poll_a_stop_that_crossed_the_mask` does it to a thread that really
sleeps, in a poll and in a suspend: it parks for the stop, waits on after the
continue, and is ended by a caught note. `notes.a_disposition_lets_a_stop_out` and
`notewait.a_stop_let_out_reaches_a_sleeper` are the change of the disposition, on
its decision and on a sleeper; the first has the legs of two threads, where one lets the
fatal note in and the other does not, and of a thread that has exited.
`notewait.who_bares_a_stop_looks_for_it` is the wait for notes.
`tty_read.from_behind_asks_again` and `notes.a_queued_stop_has_its_own_name` are the
second answer and the queued stop for `tty:ttin`. `tools/interactive/pty-susp-wait.exp` is the guest's leg: a
key held behind a mask stops the program as soon as a wait's own mask lets it in,
for a native program with no note table (`susp-mask-child wait`) and for a Pouch
one (`pouch-hello-susp ppoll`), and the wait still ends at its deadline after `fg`.

`proc.dying_takes_no_stop` pairs a dying Proc with a live one, one variable
apart: the live one takes the job stop (with its report) and the debug stop
and shows `STOPPED`; the dying one takes neither, gets no report, and is not
shown `STOPPED` even with a flag set before the kill.

From the terminal side, `pts.tty_tstp_stop_cont_seam` and
`pts.teardown_hup_cont` drive the same machinery through the real entry
points.

**The delivered stop has two witnesses in the guest, and neither types its key
on a clock.** `jc-probe`'s `maskstop` rung, which joey hosts on every boot,
runs `/susp-mask-child`. The child masks the terminal family, so the fan posts
the suspend where it would have stopped. The child reads the queued note back
with `SYS_NOTE_WAIT`'s pending form, which takes nothing off the queue, writes
`MASKHELD`, keeps ticking a counted number of times, and unmasks; the stop
lands on that syscall's return to EL0, in `proc_job_stop_self`. The unmask
follows the note by the child's own count, so no interval orders the driver's
`^Z` against it: a driver held up for any time short of its watchdog finds the
child still masked.
`tools/interactive/pty-susp-pouch.exp` stops a Pouch program
(`pouch-hello-susp`) with `^Z` and proves the stop by the absence of the
program's lines, bracketed by advancing lines. The program writes a counted
line every 250 ms whoever holds the terminal, because the shell takes the
terminal back as soon as a stop is reported: a program that wrote only while
it held the terminal would be silent after `Stopped` whether or not it was
ever parked. At most one line may follow `Stopped`: the program parks at its
next return to EL0, so one write can still complete after the latch, the one
it was inside or one it entered on another CPU before the stop reached it.
After `fg` the scenario reads two lines, since the first may carry a `held`
worked out before the stop. The program installs no handler, so this leg is
the default stop of a Proc whose dispositions the kernel reads from the Pouch
note table; the stop taken later at the EL0 return tail is the mask rung's.
The line says `held` only while the
program leads a group of its own and that group is the terminal's foreground
group (`tcgetpgrp`), and the scenario types its key after reading one, so the
key is typed at a job that can take it. A foreground job of ut's is born in its
own group with the terminal (`SPAWN_EXT_JOB`, `docs/PTY-DESIGN.md` 4.1), so its
first line says `held`; `pty-4.exp` and `item10-ctrlc.exp` wait the same way on
`debug-child fgtick` (`lc_expect_fgtick`). The group must be the program's own
for a shell that places a job after starting it: there "my group is the
foreground group" is true before the handoff, false in the middle of it and
true after it, and a tick from the first of those would be followed by a key
typed in the second. `pty-4.exp` holds the token to
its meaning with a job started in the background, which must write none until
`fg`. The shell gives a background job a pipe for fd 0, so `debug-child fgtick`
asks the terminal through the first of fd 0, 1 and 2 that reaches it, and
says `FGNOTTY` when none does. A slave answers only members of its session,
so a slave that answers is the controlling terminal; a master would answer
anyone, and a job has none on those three; the query needs read rights on
the fd, which the terminal fds a job inherits from the shell carry. Both
waits of that leg before `fg` fail on `FGNOTTY`, because a job that refused
is as quiet as one that waits.

## Referenced by

[[sub-kernel-pts]] (the suspend and continue fans arrive from there) ·
[[sub-kernel-death]] (the orphan rule hooks the zombie chokepoint) ·
[[sub-kernel-proc]] (the session and group fields, and the wait scan that
consumes the latches) · [[sub-kernel-devproc]] (the single-target verbs) ·
[[inv-i20]] · [[spec-pty-stop]].

[[chg-2026-08-15-stale-by-cotenancy]] re-verified this dossier without changing it.
Its two files moved ~1440 lines in the interval; a word-bounded diff over every
job-control token found **zero semantic changes**. `kernel/proc.c` had none at
all, and every hit in `proc.h` was an offset shift — the session and group ids
moved from 336/340 to 304/308 because the address-space extraction shrank the
struct out from under them.

One detail from that shift is worth keeping, because it inverts the usual
lesson: a *summary* assertion message that had spelled the offsets out
numerically was rewritten to name the fields without the numbers, while the
individual per-field asserts were updated to the new values. Dropping a number
is normally how a proof goes stale — here it removed the only copy that had to
be maintained by hand, three lines above the copies that are checked by the
compiler.

**2026-08-16: flagged by co-tenancy, nothing owed.** `kernel/proc.c` and its
header moved ~37 lines and this dossier was flagged for it. Checked by hunk
context against the function set it owns — sessions, process groups, the group
note fan, the terminal seam, the job-control stop: **none was touched.** Every
hunk landed in `proc_exec_alone` / `proc_exec_replace` /
`proc_exec_reset_dispositions`, which are [[sub-kernel-proc]]'s
([[chg-2026-08-16-proc-exec-ledger]]). The same disposition
[[chg-2026-08-15-stale-by-cotenancy]] recorded for the capability surface,
which shares the same file.

**2026-09-05: post-08-16 churn borrowed; a pre-existing self-stop gap closed
([[chg-2026-09-05-jobctl-self-stop]]).** `proc.c` moved ~1097 lines since and the
dossier was flagged again. The owned entry-point set was checked function by
function against the current tree with git's function-aware `-L`: all six are
unchanged since 2026-08-14, predating the last update. The one adjacent
post-08-16 change is `proc_mark_self_managing_notes` gaining a Design-D
exec-clear (the mark is the image's, dropped at every execve) — that is the
mark's *lifecycle*, owned by [[sub-kernel-proc]] / [[sub-kernel-exec]]; this
dossier describes only the *read polarity* of the query, which is unchanged.
Borrowed, exactly as the two entries above.

But the surface review found a gap that *predated* the dossier: the `#15`/`#240`
self-stop (`proc_job_stop_self` + the `susp_stop_armed` freshness guard) landed
2026-08-13/14, days before this dossier's first write, and was never captured —
the Contract listed six entry points where there were seven, and Data-structures
read "three fields" for four. The dossier's own third-stop-source caveat
anticipated it abstractly while the source already existed. Added the entry
point, the field, a Mechanism subsection, and rewrote the caveat. A coverage gap,
not drift — but the currency bar is the same.

One code-comment drift was surfaced and left for its owner: `proc.h` still reads
"struct Proc stays 352" beside `debug_exitkill`, while the live
`_Static_assert(sizeof(struct Proc) == 392)` is correct — VIVARIUM's phenotype
fields grew the struct after that comment was written. The compile-time assert is
sound; only the prose comment drifted, so this is a [[sub-kernel-vivarium]]-arc
code fix, not a vault edit.

**2026-10-08: flagged by co-tenancy, nothing owed.** `kernel/proc.c` and its
header moved ~174 lines since the last update: exitclose (the close at exit and
the kill that forces it), B-2b (the image join's code count, [[chg-2026-10-07-b2-jit]])
and [[chg-2026-10-08-image-holder-record]] (the image's record of departed
holders). Checked by hunk context: every hunk lands in `proc_free`,
`proc_image_join_locked`, `proc_exec_replace`, the exit and group-termination
paths, or the first line of the ZOMBIE transition, which now records the
departing holder in its space before the legate teardown and the orphan rule run.
None touches sessions, process groups, the group note fan, the terminal seam or
the job-control stop.
## Interaction epochs on membership changes

Successful setsid/setpgid invalidates any nomination of the changing process
before publishing new sid/pgid, under lifecycle then pts. Successful terminal
ACQUIRE/SET_FG also advances the pts epoch, including redundant calls. These
operations never wait for compositor acknowledgement. Interaction CHECK samples
membership and epoch together; the ordinary signal/foreground snapshot behavior
is unchanged. See [[sub-kernel-pts]].

## AS-2b admission (October 4)

Private service identity capture uses the existing process-table walk lock and
returns values only. It does not change foreground groups, signals or stopping.
Exact address-space matching distinguishes an exec successor from the creator
image even when stripes remains unchanged. No new sharing guard is active yet.

## Private ring sharing and fork exclusion

RFMEM's proc_alloc_in path now refuses while the source AS has a private-ring
guard. Admission is serialized with setup under the AS lock, not a racy owner
count precheck. Ordinary fork omits tagged ring VMAs; job-control semantics stay
unchanged. Private mode is still unavailable to userspace.

## Private worker budget lifetime

ProcSqpollTicket serializes its charge/refund under the existing lifecycle lock,
without a signal, wake, allocation or scheduler callback. Admission uses the
ordinary thread-plus-SQPOLL limit and refuses a group already terminating. The
private owner must invoke it outside Loom/protocol locks. This does not alter
job-control ownership or stop/resume behavior; see [[sub-kernel-proc]].

## 2026-10-07: flagged by co-tenancy, nothing owed (AS-R9)

`kernel/proc.c` moved +6 lines since this dossier's date and `quaestor stale`
flagged it, as it flags every owner of that file -- churn is measured per FILE,
not per surface ([[chg-2026-08-15-stale-by-cotenancy]], which recorded the same
disposition for this surface once before).

The entire delta is ONE hunk: `handle_private_exec_latch(p)` plus its five-line
comment inside `proc_exec_replace`. Checked by bounded token count against this
dossier's own material rather than by eye:

    proc_exec_replace        1 mention, in this dossier's own 2026-08-16 co-tenancy entry -- not in its material
    handle_private_exec_latch / private_exec   0
    close_on_exec                              0

The single hit is this dossier's own prior record of the same disposition, which is the third time the same file has flagged it. Sessions, process groups, the group note fan, the terminal seam and the job-control stop are all untouched by the hunk. The fact is owed by [[sub-kernel-proc]], which owns
`proc_exec_replace`, and it is recorded there. Dated current rather than left
flagged, so the next session does not redo this check.
