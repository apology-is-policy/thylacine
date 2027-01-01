---
id: sub-kernel-boot-sequence
type: sub
parent: moc-kernel-boot
title: "The boot sequence — an order that is the contract"
code:
  - kernel/main.c
  - arch/arm64/hwfeat.c
  - arch/arm64/hwfeat.h
  - kernel/canary.c
  - kernel/include/thylacine/canary.h
  - kernel/fault_test.c
  - kernel/include/thylacine/fault_test.h
  - tools/test-fault.sh
audit: hard
guarded-by: [inv-i15]
validated-by: [prose, gate-smp, gate-interactive]
locks: []
abis: [abi-boot-banner]
design:
  - "docs/TOOLING.md section 10"
created: 2026-08-02
updated: 2026-12-31
---
## Purpose

Bring roughly forty subsystems up in an order where almost every position is
load-bearing, print the banner that is the tooling's contract with the kernel,
run the in-kernel suite, and hand control to init.

The subject of this dossier is the **order**, not any one initializer. Each has
its own home; what lives here is why it sits where it does, and what breaks if it
moves.

## Contract

Entered from [[sub-kernel-boot-entry]] at the randomized high virtual address,
with a stack, cleared BSS, and PAC live. Never returns.

The externally-visible contract is the banner, defined by [[abi-boot-banner]]:
one success line, and a distinct prefix for a fatal fault. Everything else printed
is diagnostic. The success line is **not** printed at the end of this function —
it is printed when init explicitly signals that its own checks passed, which is a
consequence of init having become a process that never exits.

## Mechanism

### PCI interrupt initialization

After raw IRQ reservations and PCI enumeration, `kobj_pci_init` establishes
function claims, then `pci_irq_init` constructs the shared routing domains and
MSI backend. This precedes userspace driver claims and DMA publication. The
controller tables and source ownership are described by [[sub-kernel-pci-irq]];
initialization cannot be moved after drivers become runnable.

**The four phases.** Describe the machine (the tree is parsed and the console found already:
print what was found). Build the memory system (physical allocator, then the
allocator that sits on it, then relocate the tree into it). Arm the machine
(exception vectors, interrupt controller, timer, then unmask interrupts). Build
the process world (address-space groups, handle tables, memory objects, the
scheduler, then devices, then drivers).

Then: patch instructions, start secondaries, retire the identity map, install the
idle thread, start the kernel service threads, run the suite, enable SMP
behaviour, and exec init.

**The orderings that matter**, each recorded beside its call:

- **Instruction patching before secondaries.** The pass rewrites code with one
  CPU running and all exceptions masked; a second CPU executing a site mid-rewrite
  is the failure it is placed to avoid. See [[sub-kernel-alternatives]].
- **Identity-map retirement after secondaries.** Their bring-up trampoline runs
  through the identity map until it re-anchors to high addresses. Retiring
  earlier strands them.
- **The wall-clock anchor before SMP.** Written while one CPU runs, so every later
  reader finds one; what changes it at runtime is one word under the writers' lock
  ([[sub-kernel-timer]]). The thread that compares the clock with the
  chip (`clockwatch_start`) starts after the suite. It always sleeps with a
  deadline, and the tests of the timed sleepers count every one there is.
- **The kernel's own shared lines before the MSI frames.** The console's and the clock chip's are
  reserved (`console_line_reserve`, `clockwatch_reserve`) ahead of `pci_irq_init`, and handled long
  after it. A tree whose GICv2m frame claims one of them gives a frame that is not used; until
  2026-12-28 the frame came first, and the console's handler and the messages' shared a line.
- **The tree relocated after the allocator, before retirement.** It needs
  somewhere to go, and it must be somewhere durable before its original mapping
  is withdrawn.
- **Interrupt reservations before any driver can ask for one.** Kernel-owned
  interrupt numbers and memory ranges are claimed so that a userspace driver's
  later request cannot take one out from under the kernel.
- **The user pool sized last before the first Proc** (B-1a', 2026-09-23; moved
  there 2026-12-26). `capacity_init` reads `phys_free_pages()` right before
  `proc_init` to fix the TCB reserve and the pool, so that nothing the boot has
  taken for good is promised to programs, and
  `proc_init`'s kproc and every later `proc_alloc_in` seed their budget from it
  -- a Proc created earlier would carry a zero budget and refuse every charge,
  and the pool refuses every non-exempt charge until it is sized
  (fail-closed). A second call extincts, as does a machine that leaves no pool
  ([[sub-kernel-addrspace]]).
- **No userspace without a strong seed, decided before the suite**
  (2026-10-26, operator vote 18). Right after `virtio_init` the boot
  strong-reseeds the CSPRNG from the devices, a virtio-rng or the BCM2711's
  generator, and prints what each gave. If the pool is still unseeded -- neither
  RNDR (absent, or dry on every read) nor one of them gave it entropy -- the boot
  extincts, with a body that names no source, because which there are depends on the machine (tools match it;
  reworded by operator vote 40, 2026-12-28): `EXTINCTION: CSPRNG unseeded: no source gave the boot reseed
  entropy; refusing to start userspace`. It sits
  ahead of the suite, not just ahead of init, because the suite's probes are
  EL0 processes too and exec fails closed on an unseeded pool
  ([[sub-kernel-exec]]): a refusal after the suite would never print in a
  test build, which would die under failed probe execs instead. The pool
  never returns to unseeded ([[sub-kernel-content]]), so the check holds for
  every exec after it.
- **A bus error is asked for behind each step that touches a device for the first time** (2026-12-28,
  [[sub-kernel-exception]]): the memory, the console and the GIC; the generator and the clock; PCI; what ends the machine; the
  console's and the clock's interrupts.
- **The firmware's seeds wiped after their last reader and before the first
  program** (2026-12-28). `kaslr_init` and the CSPRNG's two boot collections read
  `/chosen`'s seeds; the second of those is the strong reseed above. Right after
  its check `dtb_wipe_seeds` ([[sub-kernel-dtb]]) takes them out of the tree that
  `/hw` shows. Earlier, the pool would be missing them; behind the suite, whose
  probes are programs, they would have been readable ([[inv-i16]]). A tree in
  which it cannot be done stops the boot.
- **The idle thread before the suite**, because tests block, and a blocking
  thread with nothing else runnable needs somewhere to go.
- **Console receive and the manager thread after the scheduler**, because the
  manager is a thread and the interrupt handler that feeds it can only wake
  things.
- **Buffered console output armed only once an interrupt can drain it**, or, for a console
  without one, a thread that looks at it every 2 ms while it has bytes, and that sleeps without a deadline
  until somebody leaves some there while it has none (`cons_tx_poll_main`, 2026-12-28; such a console had the direct path for good, 20 ms a byte and under its callers' locks when nobody read it). Every
  print before that point takes the direct path; the ring is empty at the moment
  of transition, so the change cannot reorder output.
- **The 9P closer's first thread before the suite and before any 9P session**
  (2026-09-29, `p9_closer_start`, next to the dev9p poll pump). A dying
  thread's Tclunk is handed to the closer pool, and the pool grows only from a
  closer that takes work, so the first closer must exist before the first
  hand-off. Failing to create it extincts the boot; the closer tests in the
  suite need it idle and asleep ([[sub-kernel-ninep-attach]]).

**Feature detection.** Identifier registers are read once and reduced to a
struct: which hardening features the silicon implements, how many debug
breakpoints it has, and a word in the format userspace expects. The struct is a
*report*, not a gate — the hardening is enabled unconditionally where the
architecture makes that harmless and gated where it does not.

The published word is deliberately Linux-shaped, so ported code's existing
feature detection works unmodified. Two of its fields are inverted sentinels
where zero means present, unlike every neighbouring field, and the code says so
at the site.

**The stack-canary cookie is seeded from the KASLR entropy, and the ordering is
the subtlety.** `__stack_chk_guard` — the global cookie every
`-fstack-protector-strong` prologue reads and epilogue re-checks — starts at a
non-zero **link-time magic**, so functions that complete *before* `canary_init`
runs still validate against a consistent value. `canary_init(seed)` overwrites it
with a runtime cookie derived from the KASLR seed; the calling frame is chosen so
that no function whose prologue sampled the old value reaches its epilogue after
the overwrite, and a compiler barrier forces the write to complete before
`canary_init` returns — so every frame sees exactly one cookie for its whole
lifetime. A frame that straddled the write would fail its own epilogue check on a
stack it never smashed. `__stack_chk_fail` routes a detected smash to
`extinction()`, the last-resort path any kernel invariant break takes; it is one
of the fourteen `tools/test-fault.sh` provokers that prove the protection actually
*fires* rather than merely compiling in.

**Those provokers are load-bearing precisely because they are fragile, and the
fragility is in the compiler, not the protection.** Each builds one kernel with
a single `THYLACINE_FAULT_TEST` provoker and PASSes iff *that* kernel EXTINCTIONs
with the provoker's expected message — the only evidence a protection fires under
attack rather than merely compiling in. Two rest on defeating the optimizer:
`canary_smash` writes past a stack array, but at `-O2` with
`-fstack-protector-strong` clang proves the writes are out-of-bounds UB and
elides them (the canary never arms — the array is "unused"), so an
`asm("":"+r"(p))` launder hides the pointer's provenance and forces all 64
stores; `bti_fault` calls a non-guarded target through a function pointer, but
clang devirtualizes `fp()` to a direct `bl`, which does not set `PSTATE.BTYPE`,
so the BTI check never runs — a `volatile` on the pointer forces the `blr` that
does. `wxe_violation` writes to `_kernel_start` (RX, no W) and the MMU raises the
permission fault. The four `wxe_install_*` variants (vote 22, 2026-10-27), one
per leaf encoder, have `mmu.c` encode a writable and executable leaf -- a kernel
page, an L2 and an L1 kernel block, each with an execute-never bit cleared, and
a user page asked for `W|X` past the install entries' refusal -- and pass only
on the encoder's own extinction body, which names the leaf kind (an L1 block
apart from an L2), so the permission-fault path cannot satisfy them; each also
fails if the provoker's own `FAIL: a W+X leaf was encoded` line appears ([[sub-kernel-mmu]]). `pac_mismatch` is deferred (forging a poisoned LR depends on
FEAT_FPAC specifics); v1.0 verifies PAC by asserting `SCTLR_EL1.EnIA` + a
non-zero APIA key, code-reviewing `paciasp/autiasp` emission, and the ARM-mandated
hardware enforcement. The matrix is only as good as its being *run*:
`test-fault.sh` sat in no gate for about a month, which is exactly how a
`recursive_kernel_fault` provoker that emitted *nothing at all* (#244) went
undetected — **a silent provoker is a protection that did not fire, and it reads
identically to a passing boot unless something asserts the EXTINCTION**.

**Per-CPU identity is handled differently from features.** The processor
identifier and cache line size are recorded *by each CPU, into its own slot*, at
its own bring-up, with a release store publishing validity last. The header
explains why: both registers genuinely differ on a heterogeneous machine, so a
boot-CPU-only read would be wrong precisely where the values matter.

**Two cache sizes are now decoded, and they answer different questions.** The
minimum data line is the smallest span a level will allocate — the maintenance
number, the one every cache-clean loop strides by. The **writeback granule** is
the largest span one eviction may write back, and it is the number that governs
**false sharing**; the architecture permits them to differ, and only the second
one tells you how far apart two hot per-CPU fields must sit
([[sub-kernel-gic]] is the consumer).

**A third field of the same register sets the I-cache policy (B-2a, 2026-10-07).**
`hw_cpu_ident_detect` also reads `CTR_EL0.L1Ip` on each CPU and, if any CPU
reports an I-cache that is not PIPT (`hw_ctr_icache_aliases`; VIPT, and the
VPIPT/AIVIVT encodings, are treated as aliasing, as Linux treats them), sets a
sticky flag that `arch_icache_sync_range` reads ([[sub-kernel-mmu]]). The flag
can be set after a by-VA sync already ran on another CPU without that sync
having missed anything on the late CPU: each CPU invalidates its whole I-cache
when it turns its MMU on (#214), before it records here.

**And `DCZID_EL0` the size of a wipe (2026-12-29).** The same function lowers `g_zva_block` to what this CPU says
one `DC ZVA` clears, or to 0 for good if it forbids the instruction. `hw_zva_block` is so the smallest of all that
came up, and [[sub-kernel-mm-phys]] steps by it: a wipe may start on one CPU and end on another. A secondary
lowers it before it runs a thread, and the CPU that starts it runs only that, so no wipe is under way with
the older value. Before the boot CPU has asked it is 0, by words. Witness: `phys.the_block_of_every_cpu`.

A granule field of zero is decoded as **zero, verbatim** — architecturally it
means "this part provides no writeback-granule information", which is a
different fact from "the granule is four bytes" and a different fact again from
the architectural maximum. Recording the raw distinction is what lets a consumer
apply its own policy instead of inheriting a fabricated one. Full emulation
reports zero.

The padding constant is a **compile-time** value because struct layout is, so it
cannot be the measured number; it is set to twice the largest granule any target
reports, on an asymmetry argument (over-padding wastes a fixed few hundred bytes
once; under-padding silently restores contention with no symptom a test can
catch). The recorded per-CPU value is what keeps that constant honest — a
registered test fails loudly if a target ever reports a granule the constant
does not cover.

**The falsification is recorded in the header and the falsified claim still
stands in the source file.** See Caveats — it is the clearest instance in this
vault of a correction landing only where it was noticed.

**The suite runs in a deliberately UP-like configuration.** Cross-CPU wakeup
notifications and secondary preemption are both off during the tests and enabled
immediately afterwards, because a secondary waking on a timer tick and stealing a
test's thread surfaced as a failure in a scheduler test. Preemption goes first,
notifications second. Until 2026-11-20 the order was the other way, and a
secondary armed only at its idle loop's top, so a thread placed on a
secondary between the two ran there with no tick until it blocked. This is a real narrowing
of what the suite can observe, taken knowingly, with the multi-boot gate as the
compensating control. Placement is UP-like too: with notifications off a woken
unpinned thread stays on the waking CPU, on a heterogeneous topology as well
(2026-12-14). The suite also reads each page that says it is clean before the allocator believes it, and stops doing so at its end;
the token `thylacine.doubt-clean` turns that on again right behind it, for the drivers and programs that start there
(`tools/run-vm.sh`, `THYLACINE_DOUBT_CLEAN=1`; [[sub-kernel-mm-phys]]).


The last thing `boot_mark_complete` does is `power_machine_up`: a shutdown that was asked for
during the start is waiting for it ([[sub-kernel-power]]).

### The boot-complete report carries a kernel-stack witness

`boot_mark_complete` prints `boot-kstack: peak=<bytes> usable=16384 pid=<n>
tid=<n>` immediately before the `Thylacine boot OK` banner, beside the existing
`boot-ms:` and `boot-wc:` diagnostics. It reads the whole-system watermark
after the full boot -- exec, 9P, the phenotype probes -- has driven the deep
paths, so it is the deepest any thread actually reached rather than a
worst-case estimate.

It exists because ARCH 8.12's static stack bound (`tools/check-kernel-stack.py`,
run by every kernel build) is as good as the call graph it walks. The
observation that would matter is a boot whose measured peak EXCEEDS that bound,
which would prove the graph missed an edge -- and an instrument reachable only
by hand is never reached (#245), so it is taken every boot. The kernel prints
it rather than anything reading `/ctl/kstack`, because that leaf is
CAP_HOSTOWNER-gated and a witness needing an elevation is a witness nothing
routine takes. The figure is each boot's own and is read in its log; ARCH 8.12
quotes one, with the commit it was measured on.

The banner contract [[abi-boot-banner]] is UNCHANGED: `Thylacine boot OK` and
the `EXTINCTION:` prefix are what it pins, and this is an additive diagnostic
line of the same class as its two neighbours. Each of the four is one push into the
console's ring (`cons_diag_line_say`, [[sub-kernel-cons]]), at most 256 bytes long.

### Service kernel threads started late, and why the retirer is one of them

`boot_main` starts a small number of permanently resident kernel threads on `kproc()` once
the subsystems they serve exist. The private-ring retirer joins the weft reaper
there: `loom_retire_init()` then a `thread_create(kproc(), loom_retirer_main)`
made `ready`, with an `extinction` on allocation failure because a boot that
cannot create its service threads has no sound state to continue into.
The teller of memory pressure (`pressure_teller_main`, MM-3a, [[sub-kernel-accounts]]) is made beside the console
manager, before the suite, whose polls on an account it ends.
The ager of the 9P client's held runs (`dev9p_wb_ager_main`, [[sub-kernel-ninep-dev9p]]) is made
behind the suite, whose tests count what is on the wire and look in its place themselves. With
`thylacine.commit-interval=0` on the command line it is not made at all.

WHY THE TEARDOWN NEEDS A THREAD AT ALL, since that is the part a reader will
question. A private Loom's last reference can be dropped by a thread that must
not block, but the teardown it triggers settles the ring's backing charge and
releases the address-space pin -- work that must happen under locks a dropping
thread may not be in a position to take. So the drop ENQUEUES and this thread
performs. It parks indefinitely while the queue is empty, and the queue needs no
admission control of its own because every entry on it is a ring that was
already charged on creation: the bound is the charge, not the queue.

This is an ordering constraint on boot, not merely a placement preference. The
retirer must exist before anything can create a private ring, which is why it is
started in `boot_main` rather than lazily on first use -- a lazily-created
retirer would have to be created by the dropping thread, which is exactly the
thread that cannot block. See [[sub-kernel-loom]] for the lifecycle it serves.

**`mycelium_init`** runs between `pipe_init` and `hypha_init`, for the slab cache of the
offer records; the Devs whose files can be offered register after it. [[sub-kernel-mycelium]].

**`account_init` (MM-1)** runs just before `proc_init`, for the slab cache of child accounts. The root and the system cache are static and work before it. [[sub-kernel-accounts]]. `retain_init` (MM-2) follows it, for the three slab caches of the retention claims ([[sub-kernel-retention]]), and `voucher_init`, for the vouchers' two ([[sub-kernel-voucher]]).

**A monitor** (2026-12-30, [[sub-kernel-fwscreen]]). `fwscreen_init` is the last thing before `phys_init`: the firmware is asked while one CPU runs with interrupts off, before there is a user of
the mailbox and before a page is given to anybody. `fwscreen_turn` stands before each step that a new board may hang in, so that what was printed before it is on the screen. Its thread starts
behind the suite, as the clock's look does and for the same reason: the tests of the timed sleepers count every one there is, and on a board with a picture they were red with it. Until then the runner paints behind each test's name.
From then on `boot_main` does not paint. Without the word in the boot settings all of it is nothing.

## Data structures

Almost none of its own: a one-shot completion flag, a painted boot stack for
depth measurement, and the feature struct plus the per-CPU identity array.

The stack painting is a nice small technique — fill the unused stack below the
live frame with a sentinel, scan afterwards for the deepest overwrite, and report
the high-water mark. It distinguishes a genuine depth overflow from a wild stack
pointer landing in the guard page, which look identical from the fault alone.

## Concurrency

Single CPU for most of its length. After secondaries start, this function is
still the only thing driving boot; the parallelism it enables is used by threads
it created.

The completion flag is a one-shot atomic exchange, so a second signal is a no-op.
The signalling syscall additionally requires the caller to hold the console, so a
spawned child cannot emit a premature success line — which would be a false pass
for every tool watching for it.

## Invariants enforced

- **[[inv-i15]]** — every hardware fact this function acts on comes from
  [[sub-kernel-dtb]]; the feature word is derived from identifier registers,
  which is the same principle applied to the CPU.

## Error paths

Almost every initializer that can fail is fatal, and deliberately so: there is no
degraded mode for a kernel without a physical allocator or an interrupt
controller. The exceptions are the ones with a defined fallback — no
power-management interface means running with one CPU, no entropy device means
keeping the boot seed on a CPU with RNDR (and refusing userspace on one without,
above), no real-time clock means an epoch of zero and a clock that
reads uptime.

The suite failing is fatal. Init exiting non-zero before signalling completion is
fatal, inside the init runner.

## Performance

Boot duration is measured from the counter read taken in the stub and reported in
one line, `boot-time:`, with three figures: until that line, until the banner's first line had gone to the
UART, and what the boot CPU waited for the serial wire in all (`uart_waited`, [[sub-kernel-uart]]). The
target of 500 ms in VISION 4.5 is the second one's; until 2026-12-31 the line named it beside the first. What the
firmware takes before the stub is in none of them. It comes along with a work-conservation summary for the boot itself —
how much idle time was spent parked while work was queued elsewhere. Both exist
because a boot-time regression is otherwise invisible until someone notices the
loop feels slow.

## Prosecution

- **Every reordering is a potential correctness change**, and the dependencies are
  recorded only as comments beside the calls. There is no graph and nothing
  mechanical. The five orderings listed above are the ones where a move is
  silently wrong rather than immediately fatal.
- **The success line and the fault prefix are ABI.** Changing either without the
  coordinated tooling update breaks every gate at once; see [[abi-boot-banner]].
- **The completion signal must stay one-shot and console-gated.** Both properties
  exist to prevent a false success.
- **The suite's UP-like configuration must stay bounded to the suite.** The two
  enables sit immediately after it; moving either earlier changes what the tests
  observe, and moving them later leaves the system without work-stealing.
- **The published feature word must be truthful.** A set bit whose instructions
  fault on this CPU is a delayed crash in every consumer; a clear bit is a
  fallback. It fails safe in one direction only.

## Seams

- [[seam-hwcap-boot-cpu-only]] — features are read from the boot CPU and used
  system-wide, while per-CPU identity is read per CPU.

## Caveats

**A measured falsification and its own falsified claim ship in the same commit,
in two files.** The header's constant records, honestly and in detail, that an
earlier draft asserted the development host's silicon reports a 128-byte
writeback granule, that **one boot falsified it** — the granule equals the
minimum line, at 64, under both hardware virtualization on that host and full
emulation — and that the constant now rests on a margin argument instead.

The decode site in the source file still says the opposite, as a parenthetical
supporting the (true) general point that the two sizes may differ: *a part may
allocate 64-byte lines while its coherency protocol moves 128 — this silicon
does exactly that.*

The general claim is correct and the instance cited is the one that was
measured and refuted. Worse, the header scopes its own correction to *"an
earlier draft of **this comment**"*, which reads as though the claim were
handled — and the surviving copy is a **different** comment that made the
**same** claim.

Two further points bound how it should be fixed:

- **A delete is not obviously right.** The measurement was taken *through* a
  hypervisor, and whether that path presents the silicon's own cache register
  or a synthesized one is itself unverified. So the parenthetical is not
  merely refuted — the claim is **unverified in both directions**, and the
  honest replacement says so rather than asserting the opposite.
- **Nothing depends on it.** The constant is a margin, the recorded value is
  raw, and the geometry test compares them. This is a reader hazard, not a
  correctness one — which is exactly why it survived: the sentence it lives in
  is load-bearing and true, and only its example is wrong.

[[seam-cwg-parenthetical-refuted]].

**The boot path's test is the boot.** Seven registered tests cover this whole area
— one for the entropy mix, three for the tree parser, two for the patcher, one for
feature detection — against roughly four thousand lines. That is not a coverage
gap so much as a description of the situation: if the ordering is wrong, the suite
does not run, so the suite running at all is the evidence. The consequence worth
holding onto is that **the evidence is configuration-specific**. It shows the boot
path works on the machine that booted, in the configuration that booted, and says
nothing about the paths that machine does not take.

**The audit-trigger table names a file that does not exist.** The boot row cites
a path under an `init/` directory in both copies of the table — and the two copies
name *different* files, neither of which is in the tree, which has no `init/`
directory at all. The initial-userspace process lives elsewhere and has done since
it was rewritten as a persistent supervisor. The table is the mechanism that
decides what gets an adversarial round, so a prosecutor scoping this area from it
would go looking for a file that was never there.

## Provenance

Read from `kernel/main.c` (932 lines) and `arch/arm64/hwfeat.c` (199) in full,
2026-08-02, during the boot sweep. The feature-detection call has exactly one
caller — this function, on the boot CPU — verified by census across the tree.

The writeback-granule decode, the compile-time padding constant, and the
refuted parenthetical are [[chg-2026-08-16-boot-cwg-parenthetical]]. The banner
emitter's writer role — the delivery half of [[abi-boot-banner]] — is
[[chg-2026-08-16-cons-writer-set]].

[[chg-2026-09-06-hardening-doc-absorb]] added `kernel/canary.c` (previously
unowned) — the `__stack_chk_guard` link-time-magic → KASLR-seeded-runtime-cookie
lifecycle, the barrier that keeps one cookie per frame, and `__stack_chk_fail` →
`extinction` — at the 12-hardening absorption.

**Fault variant append (2026-10-14).** `extinction_peer_chatter` pins a
chattering thread to every peer CPU (enabling notify itself, since
`fault_test_run` runs before main.c does) and extincts on cpu0;
tools/test-fault.sh requires the banner as a whole line.

The chatter threads stop after 5 s, so a kernel without the gate leaves a
small log to time out on. The provoker refuses to extinct with IRQs masked
(only a caller with IRQs on can tell a masked claim from an unmasked one), and
test-fault.sh forbids `console-claim: taken with irqs on` for the variant.

test-fault.sh lets the log stop growing (bounded, ~5 s) before it kills a
variant that printed its expected line: the whole-line and forbidden-line
checks read what the kernel prints after the banner, and a log cut short
would judge a late line absent.

test-fault.sh passes `THYLACINE_FAULT_BUILD_ARGS` (word-split) to build.sh
before the variant's define. A harness whose mutant fails a suite test, which
would extinct before the provoker, builds that variant with `--config default
--set TESTS=n`.

**Launch variant (2026-10-26).** `no_entropy` builds no provoker: its
`launch_env_for` entry boots it under TCG `-cpu cortex-a72` (no RNDR) with
`THYLACINE_NO_RNG=1`, and test-fault.sh requires the refusal's body with the
suite's first line, `  tests:`, absent -- a refusal printed once the suite
had started came too late.

**The board's memory is laid out before the banner's line on it (2026-12-28).**
The map is made from the device tree, and the console found, before the MMU is on
(`early_inventory`, [[sub-kernel-boot-entry]]); this sequence begins with both there. A board that
contradicts itself never gets here: it ends with a
line that says who lies where and why that cannot be, then `EXTINCTION: this board's
memory cannot be laid out`. The `uart:` line has the console's high address, or says why there is
none, and `early:` how long each part of that time took. The `mem:` line gives all RAM and the first bank's address, as
before for a board with one; with more, a `bank:` line each follows, and one more line when
not all of it is used. A `ram:` line says where the memory for the buffers of devices lies, or that there is none and
why, on a board whose devices do not reach everything ([[sub-kernel-devmem]]).

**Fault variant append (2026-12-28).** `seeds_left` has the wipe of the seeds
find no tree that was read, so it says that nothing was wiped. The boot must stop there, again with
`  tests:` absent: it is the one check that the answer of `dtb_wipe_seeds` is acted on.

**A variant for a monitor (2026-12-30).** `screen_of_qemu` has the firmware of QEMU's Raspberry Pi 4 answer as a board's does, for `tools/board-boots.py --screen` ([[sub-kernel-fwscreen]]); `screen_gone`, a fault, is in
`tools/test-fault.sh`.

**Two variants that are no faults (2026-12-28).** `machine_off` and `machine_reboot` write the word to
`power_write` as the kernel itself ([[sub-kernel-power]]). Such a kernel prints no extinction, so
`tools/test-fault.sh` has neither; `tools/board-boots.py --ends` asks the emulator how the machine
ended. Without PSCI `boot_main` looks for the board's power block behind `psci_init`, and the banner's
`power:` line says what it found.

**Fault variant append (2026-10-27).** `extinction_mmu_off` encodes a W+X kernel
page at the top of `mmu_build_first`, with stage 1 still off, so its
extinction must print through `extinction()`'s MMU-off path, which executes no
exclusive ([[sub-kernel-halls]]). It reuses the `PTE violates W^X at install
(kernel page)` body, so the matched set stays twelve bodies, and test-fault.sh's
new `require_for` names what the expected line cannot: the report line
`console-claim: skipped with the MMU off` and a symbolized `extinction+0x` frame
(before the MMU every code address is physical, and only the dump's rebase names
it). Without the fix the variant printed nothing, on HVF and on thyla-pi's KVM.
`kstack_overflow` requires the body only the vector's path prints, the dump naming the
thread's stack in the range (`HALLS: SP   0xffff9`) and `HALLS: --- end ---`, and it forbids
`(recursive on cpu`, what extinction prints when the dump itself faulted. Its siblings
`kstack_overflow_frame`, `_irq` and `_peer` take the shapes recursion does not reach
([[sub-kernel-exception]]), and `kstack_dump_at_top` the fault taken a line under the stack's
top, where a hexdump reading past its 16 bytes would lose the dump's end. `expected_for`
holds the prefix for all of them, so the matched set stays thirteen bodies.
It also requires a `  provoke_wxe_mmu_off+0x` frame: that function ends in
its call to `extinction`, so only a dump that names a return address at its call
names that frame for it ([[sub-kernel-halls]]).

**The vectors before the first C call (2026-10-27, later).** Arming the vector
table is no longer a step of this sequence: `start.S` installs it before
`kaslr_init` and again at the high VA before `boot_main`
([[sub-kernel-boot-entry]]), and the step that used to install it,
`exception_init`, became `exception_vectors_verify`, which extincts if the table
is not installed. Every step this note lists before it -- the DTB parse, the
console remap, the feature probes, the physical allocator, the DTB relocation,
the slab allocator -- used to fault into a reset-UNKNOWN vector base and hang
silently; now each prints. Three fault variants witness it, provoked from
`fault_test_unaligned_load` (`kernel/fault_test.c`) and the top of `boot_main`:
`vbar_pre_reloc` in `kaslr_init` before the relocation walk, `vbar_pre_mmu` at
the top of `mmu_build_first`, both `EXTINCTION: unhandled kernel alignment
fault` with the MMU off; `vbar_boot_main`, `EXTINCTION: PTE violates W^X` with the
banner forbidden (its text read from this file's banner line).
