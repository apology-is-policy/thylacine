---
id: sub-kernel-timer
type: sub
parent: moc-kernel-devices
title: "The timebase — one counter, three clocks, and no seqlock"
code:
  - arch/arm64/timer.c
  - arch/arm64/timer.h
  - arch/arm64/rtc.c
  - arch/arm64/rtc.h
  - kernel/clockwatch.c
  - kernel/include/thylacine/clockwatch.h
  - kernel/test/test_clock.c
audit: hard
guarded-by: [inv-i15, inv-i17]
validated-by: [prose, gate-smp]
locks: []
abis: []
design:
  - "docs/ARCHITECTURE.md section 22.6"
  - "docs/PORTABILITY.md section 5"
  - "docs/TICKLESS-IDLE.md"
created: 2026-08-02
updated: 2026-12-28
---
## Purpose

Provide the machine's sense of time: a free-running counter, a periodic
interrupt that drives preemption, a single-shot arm that lets an idle CPU stop
taking that interrupt, and the offset that turns the counter into a wall-clock
date.

The real-time clock chip is folded in here because that is all it does: it seeds
that offset at boot, and once a minute it tells whether the counter has missed
some time.


**The virtual timer's interrupt is the device tree's** (2026-12-28): `timer_init` asks
`dtb_timer_ppi` for it, the third entry of the first `arm,armv8-timer` node that is on, and stops
the boot when the tree does not say. Every user takes it from `timer_intid()`. It was the number
27, which is what every machine so far has. A node with `interrupt-names` is refused: with names
the order is the tree's own, and nothing reads them ([[sub-kernel-dtb]]).

## Contract

The counter is monotonic, per-machine, and readable from userspace once
bring-up has enabled that. The periodic interrupt is per-CPU: every CPU must arm
its own, and does so in its own handler on every fire. Two derived clocks are
published — one that only ever moves forward, and one that a privileged caller
may step.

**A step reaches the sleepers that count on the wall clock.** Every wait in the
kernel counts on the monotonic counter, so a sleep whose deadline is an instant
on the wall clock (the Linux phenotype's absolute `clock_nanosleep` on
`CLOCK_REALTIME`, [[sub-kernel-vivarium]]) holds a monotonic deadline derived
through the offset. Such a sleeper hooks itself on the wall clock's step list
(`timer_wallclock_step_register`) before it reads the offset, and the runtime
setter walks the list after it publishes a new offset, so every sleeper derives
its deadline again (VIVARIUM 6.29). The boot anchor does not walk it: no process
can sleep on the wall clock that early.

**The wall clock catches up with a machine that stood still** (operator vote
M146). A stopped virtual machine's counter stands and the clock chip runs on.
Within a minute of going on, and at once after a stop of more than a minute, the
wall clock is stepped by what the chip ran alone, right to the chip's one second.
The counter's own clock does not count the time away.

**Which timer.** The architecture provides two, and this uses the *virtual*
one. Not a preference: under the hypervisor this is developed on, the physical
timer is reserved by the host, and a guest write to its control register comes
back as an undefined instruction. The virtual timer works on the emulator, under
the hypervisor, and on bare metal alike, so choosing it keeps one timebase
everywhere rather than a per-substrate branch — and userspace is pointed at the
matching virtual counter, because under a hypervisor the two counters differ by
an offset and a kernel and a program disagreeing about which they read would be
worse than either choice alone.

The interrupt number is fixed by the architecture; a compile-time assertion
pins it, so a regression in the number-mapping helper fails the build rather
than silently arming an interrupt nobody handles.

`timer_enable_el0_counter_access`, on every CPU, lets programs read the two counters and gives them nothing else:
`CNTKCTL_EL1` is written whole (2026-12-28). It was OR-ed until then, and of the bits that a loader may have left there one is
a program's access to the virtual timer, which is this kernel's tick: a program that turned that off and went on
computing had its CPU for good ([[inv-i8]]). `hardening.nothing_inherited` sets the bits and wants them gone.

**Before `timer_init`** the boot has two reads that need no state: `timer_get_counter`, and `timer_read_hz`, which is CNTFRQ_EL0 as the register
has it and may be 0. The questions to a board's firmware come then ([[sub-kernel-fwscreen]]) and bound their waits with these; `timer_now_ns` is still 0.

## Mechanism

**Bring-up.** Read the counter frequency; ending the world if firmware left it
unset, because everything downstream would divide by zero. Reject a requested
tick rate faster than the counter itself. Compute the reload count once and
cache it. Then arm the boot CPU.

**Per-CPU arming.** The countdown and control registers are banked per-CPU, so
arming on the boot CPU does nothing for anyone else. Each secondary arms itself
during bring-up. A CPU that never arms takes no timer interrupt, so a
compute-bound thread there is never preempted and its co-runnable peers starve —
which is a scheduling-fairness failure with no error path, exactly the
observerless class this area is built around.

**The handler** re-arms this CPU's own countdown, increments the tick counter
*only if it is the boot CPU*, and calls the scheduler tick. The boot-CPU
restriction is deliberate: once every CPU began ticking, a shared counter
incremented by all of them would be a multi-writer read-modify-write race, and
the counter's consumers want a single-writer timebase at the original rate more
than they want a total across CPUs.

In a kernel with the test suite the handler also keeps, on CPU 0, the longest time
between two of its ticks. `timer_longest_gap_ms_for_test` answers it, with the time since
the last tick counted in, and begins again; the runner prints it
([[sub-substrate-kernel-suite]]). It reads the last tick's time first and the counter
second. The other way round a tick between the two reads lies ahead of the counter, and
the difference is one of 2^64 counts (`harness.a_tick_beside_the_look_is_no_stop`).

**The one-shot.** An idle CPU does not need a periodic interrupt; it arms a
single shot at the nearest thing it is waiting for and parks, so a genuinely
idle CPU takes no timer interrupts at all. This closes a pathology in which the
never-stopping tick caused an exit to the hypervisor a thousand times a second
on an idle machine. The periodic path is byte-unchanged for a CPU that is
running something, so the scheduling slice model and every tick-coupled test are
untouched.

The delta computation is **split out as a pure function** so the clamping can be
unit-tested without touching a live timer — the arming wrapper is three lines
around it.

**The clamp** bounds every reload, periodic and single-shot alike. A floor,
because a reload of one fires every counter tick and no handler can keep up — so
the floor caps the interrupt rate. A ceiling at the register's signed width,
because a larger value truncates and fires *sooner* than asked rather than
later. Both bounds are public, not private, precisely because they are a
contract a caller relies on: a target already in the past clamps up to the floor
and fires immediately, and a target beyond the horizon clamps down and the idle
loop simply re-arms.

**Counter to nanoseconds.** Done as separate whole-units and remainder terms
rather than multiplying and then dividing. A flat multiply would overflow within
a few minutes of uptime at the reference counter frequency. The split keeps the
whole-units term small for centuries and bounds the remainder term well below
the overflow point.

**The wall clock is one number.** A single offset, added to the monotonic clock.
Not a pair of anchor values, and that is the design's whole point: **there is no
second field to tear against, so no lock and no seqlock is needed.** A concurrent
reader gets either the old offset or the new one, each internally consistent,
and since stepping the clock is a deliberate discontinuity, sub-microsecond skew
at the instant of the step is meaningless. This is what makes a *runtime* clock
setter safe on a multiprocessor by construction rather than by argument. Every
publish also mirrors the offset into the page userspace reads directly, so a
program's syscall-free clock tracks the same value.

Both publishing paths — the boot anchor and the runtime step — fail soft to
zero on an implausible epoch, which leaves the wall clock equal to the monotonic
clock: 1970 plus uptime, the honest "there is no wall clock here" signal rather
than a fabricated plausible date.

**The clock chip.** The first one in the tree that is on, or none: its registers must be
word-aligned and as long as the kernel uses. The mapping of the boot read is kept, and the
looks and the alarm use it. Without one nothing is compared, the thread is not started
and the boot says so. The value is accepted only inside
a plausibility window of about eighty years. The window has *two* sides on
purpose: a floor rejects the zero an absent device reads as, and a ceiling
rejects the all-ones an undriven bus floats to, which would otherwise decode as
a date early in the twenty-second century and look plausible enough to keep.

**Userspace counter access** is enabled for both counters, though the kernel and
userspace agree to use the virtual one.

**The look.** Setting the wall clock marks how far the chip is ahead of the
counter. `timer_wallclock_look` measures that distance again; a change of more
than two seconds is a step of the offset by the change, and a new mark. A
smaller change leaves the mark alone. That is what makes short stops add up,
and what keeps the chip's whole seconds from adding up: the offset less the mark
is the same number after every step, so the error stays below one second however
many steps there were. A mark that moved at every look would lose both. The step
is the change and never the chip's time, so a clock that somebody set keeps its
difference. Setting the clock marks anew, so a jump that no look has seen yet,
which the setter's time has in it, is not added a second time.

**Who looks.** `kernel/clockwatch.c` is one thread of the kernel's own process. The chip's line is
reserved early (`clockwatch_reserve`) and handled later (`clockwatch_init`).
It sets the chip's alarm a minute ahead and sleeps on the alarm's interrupt or
61 seconds of the counter. The alarm rings by the chip's time, so it is over the
moment the machine goes on after a longer stop. The deadline is for the alarm
that does not come: a tree that names no interrupt, a line that is taken, or a
restored machine, where QEMU computes an alarm whose time has passed modulo
2^32 seconds. The handler clears the line, sets a flag and wakes the thread. The
step itself walks a list of sleepers without a bound, so it is not the
handler's. The thread takes the flag back before it sets the alarm; the other
order would lose a ring between the two. It sets the alarm only while the line is
handled here: on a chip whose line somebody else has, or nobody, it would be raised
and never lowered (`clock.polling_leaves_the_alarm_alone`; found by Astra, 2026-12-28). One turn of the thread is a function
(`clockwatch_turn`). The suite runs before the thread starts, so a test drives
turns itself: with the alarm, and with its interrupt withheld.

**The clock chip is accessed in a fixed form.** Every access to the PL031's
registers goes through `arch/arm64/mmio.h`, like every kernel device access:
under a hypervisor it traps, and only a load or store of one general register with no
writeback carries the syndrome the emulation needs ([[sub-kernel-gic]]).

## Data structures

Six file-scope values and one list. The frequency and the reload count are
written once on the boot CPU before any secondary exists, and read
unsynchronized everywhere after — safe because the bring-up barrier orders the
writes before any secondary's first read. The tick counter is `volatile` and
boot-CPU-only. The wall-clock offset is a single aligned machine word accessed
with atomic load and store. Beside it stand the mark, the chip's distance from the
counter when the wall clock was last set or stepped, and whether there is one;
both belong to `g_wall_lock`. The step list (`g_wallclock_step_waiters`) is a
`poll_waiter_list` of hooks that live on their sleepers' stacks
([[sub-kernel-poll]]).

## Concurrency

Reading a clock takes no lock. Three different justifications, each stated at its
site:

- Frequency and reload: written once before secondaries exist; ordered by the
  bring-up barrier. A future dynamic reprogrammer would need to add ordering.
- Tick counter: single-writer by restriction to the boot CPU.
- Wall-clock offset: a single aligned word, so a store is atomic and a reader
  sees one value or the other.

Its writers do take one, `g_wall_lock`, a leaf with interrupts off. A look adds
to the offset that it has read, and a setter between the read and the store
would be undone. The step list is walked after the lock is dropped.

The countdown and control registers are banked per-CPU, so every arm is local
by construction.

The step list has the one lock, internal to the list. Its correctness is an
order, the one poll's producers keep: the setter stores the offset, then walks
the list; a sleeper hooks itself, then reads the offset. A step whose walk
precedes the hook released the list lock after its store, so the sleeper's read,
which follows its own acquire of that lock, sees the new offset; a walk that
follows the hook finds it and wakes the sleeper (I-9). A sleeper unhooks before
its frame dies, and the walk holds the list lock across each wakeup, so no walk
touches a dead hook.

## Invariants enforced

**[[inv-i15]]** — the frequency comes from a system register, the clock chip's
address and its line from one node of the tree. There is no fallback since 2026-12-28.

**[[inv-i17]]** — the timer interrupt is what makes preemption happen at all.
This area supplies the mechanism; the scheduling bound itself is
[[sub-kernel-sched]]'s.

## Error paths

Ending the world: a zero counter frequency at bring-up; arming before bring-up
has computed the reload.

Returning false: a zero or too-fast requested tick rate; a computed reload
outside the clamp.

Failing soft to zero: no clock chip in the tree, or one whose registers cannot be used
(`kobj_mmio_map_kernel`); a clock reading outside the plausibility window; an implausible epoch
at either publish path; any time conversion called before bring-up.

## Performance

The counter read carries an instruction barrier so a prior store has retired
before the timestamp is taken. Everything else is a register write or two.

The one-shot's purpose is entirely performance: it took an idle machine under
the hypervisor from a third of a CPU spent on nothing to approximately none.

## Prosecution

- The periodic path must stay byte-unchanged for a running CPU — the slice model
  and every tick-coupled test depend on the rate.
- Every CPU must arm its own timer, and re-arm in its own handler. A missing arm
  produces silent unfairness, not an error.
- The tick counter must stay single-writer; widening it to all CPUs
  reintroduces a read-modify-write race and changes its rate.
- The wall-clock offset must stay one word. A second field makes the lock-free
  read wrong, and the runtime setter is what makes that reachable.
- Every writer of the offset holds `g_wall_lock` from its read of the chip to the
  store, and every setter marks the chip. A setter that does not mark leaves the
  old mark, and the next look adds the jump to a clock that has it.
- The setter takes its caller's time for one that was measured now. A time that
  was measured before the machine stood still and is set after it leaves the
  clock behind by the stop, with a mark that hides it, until it is set again
  (a time server's answer that the machine slept on).
- The chip's registers and its line come from the same node, and the alarm's
  registers are written only while that line is handled here.
- The mark moves only with a set or a step. Moving it at every look loses each
  stop that is shorter than two seconds, and lets the chip's rounding walk.
- The runtime setter walks the step list after it publishes, never before; a
  walk first can wake a sleeper that then reads the old offset and sleeps on
  toward the instant's old place. Any new path that changes the offset at
  runtime must walk the list too.
- The nanosecond conversions must keep the split form; a flat multiply overflows
  within minutes. The conversion to a counter value saturates
  (`timer_ns_to_counter_at`): above a 1 GHz counter, which a 32-bit CNTFRQ
  allows, a far deadline would otherwise wrap to a near one, and a saturated
  sleep request would spin.
- The clamp bounds are a public contract; the single-shot arm relies on them.
- The plausibility window needs both sides — the ceiling is the one that is easy
  to drop and hard to notice missing.

## Seams

None open. The wall clock's settability, once a recorded gap, is closed by the
runtime setter.

## Caveats

- **Two accessors publish the same frequency, one lossy.** A narrower one
  truncates the value to half a machine word; a wider one returns it whole. The
  distinction is recorded only in a comment at the one call site that must have
  the wide form — the page userspace reads, where the two disagreeing would make
  a program's clock differ from the kernel's. The narrow one survives in a boot
  banner, a benchmark and two tests, all measurement rather than correctness,
  but nothing at its definition says so. Truncation is unreachable below a
  counter frequency of about four gigahertz.
- What the counter does while the computer under the machine sleeps has not been
  measured; the look finds the difference if there is one. The scenario stops the
  machine instead (`tools/interactive/ls-clock-still.exp`).
- The counter is thirty-two bits at the source, so the wall clock read at boot
  cannot represent dates past the early twenty-second century. The plausibility
  ceiling sits at that boundary for a different reason, and the two are easy to
  confuse.
- The file header describes the reload arithmetic in terms of the *physical*
  timer's registers in one place, a leftover from before the switch; the
  surrounding text and all the code are virtual.

## Provenance

Read from `arch/arm64/timer.c` (321 lines), `arch/arm64/timer.h` (193),
`arch/arm64/rtc.c` (52) and `arch/arm64/rtc.h` (43), 2026-08-02, at `f109477e`.
Cross-checked: both frequency accessors' call sites, the interrupt-number
assertion, the reservation entry for the clock chip, and the registered tests.

Absorbed `docs/reference/11-timer.md`.
