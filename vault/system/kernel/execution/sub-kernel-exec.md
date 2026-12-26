---
id: sub-kernel-exec
type: sub
parent: moc-kernel-execution
title: "Exec — turning a forked Proc into a running program, by three paths that are not the ones the docs describe"
code: [kernel/exec.c, kernel/include/thylacine/exec.h]
audit: hard
guarded-by: [inv-i36, inv-i12, inv-i32, inv-i33, inv-i44]
validated-by: [prose, gate-smp]
locks: []
hazards: []
abis: []
design: ["docs/EXEC-LOAD-DESIGN.md", "docs/ARCHITECTURE.md", "docs/LINEAGE.md"]
created: 2026-08-03
updated: 2026-12-26
---
## Purpose

`rfork` makes an empty Proc. Exec fills it: parse an ELF, install a VMA per
loadable segment, add a stack and a guard page and the shared clock page, write
the System V startup frame a C runtime expects, and hand back an entry PC and a
stack pointer. It never transitions to userspace itself — the caller does that.

The caller's transition is `userland_enter` for every spawn but one kind. A
child spawned with `SPAWN_DEBUG_HELD` has its thunk call `userland_enter_held`,
declared beside it in `exec.h` (2026-09-29, [[sub-kernel-birth-hold]]). Both
build the same EL0 frame from the entry PC and stack pointer that exec handed
back and take the EL0-return tail over it (thread-model C7; [[sub-kernel-exception]]
has the frame); the held one parks the child in front of the first instruction
until the debugger that launched it takes it over. Exec's
output is the same either way. The load is finished before the hold matters,
which is why a held spawn can return with the image loaded and none of it
executed, and why an exec failure still reaches the spawner as the child's exit
status.

Creation in this tree is two steps, and this is the second one.

## Contract

Five entry points over **three paths**, and which is which matters more than the
count:

| entry | source | target | who calls it |
|---|---|---|---|
| `exec_setup` | a whole ELF already in memory | the Proc | **the boot path** — `joey.c` loads init this way — and the kernel tests |
| `exec_setup_with_argv` | same, plus argv | the Proc | nothing today |
| `exec_setup_from_spoor` | a pinned file, header only | the Proc | every `SYS_SPAWN_*` |
| `exec_load_into` | a pinned file, header only | **a detached address space** | `execve` |
| `exec_stage_env` | the caller's own environment | call pages of that Proc, as long as the environment ([[inv-i32]]) | `execve`'s native front end and every spawn thunk |

The fourth is the fork arc's addition and it is what closed the
replace-in-place seam — see Mechanism. The fifth is not a loader at all: it
projects a process's environment into kernel memory so the *new* image's stack
can carry it, which has to happen before the commit that would otherwise make
the source unreachable.

What a load holds while the file's server answers is call pages of the Proc whose thread loads
([[inv-i32]]): the 16 KiB of `exec_read_header`, freed by `exec_drop_header`, also for the
spawner's own look (`exec_image_check`), and the argument block `exec_interp_argv` builds for an
interpreter, which `exec_load_into` frees by its length. Both came from the kernel heap, counted
on nobody, until 2026-12-24.

The header describes the blob path as *"retained for the kernel test suite"*, and
the audit-trigger row calls it *"kept test-only"*. Both are wrong: `kernel/joey.c`
is compiled unconditionally, contains no test guard, and loads the first user
Proc in the system through `exec_setup`. See Caveats — the error is worth more
than a correction, because the two paths have genuinely different properties and
a reader told "test-only" will not prosecute the one that boots the machine.

All five share the same failure contract: **on any error the target is left
partially built and the caller must dispose of it.** Nothing here unwinds — and
for the detached-target loader that is not a caveat but the design: the caller's
only reference is the one it is about to release.

**Since Design D (VIVARIUM 13.10) the phenotype is a parameter, not a Proc
field this file reads.** `exec_load_into` takes a `u32 pheno` — the phenotype
the image being loaded was *decided* to have (`phenotype_decide` at the
resolve, before the load) — and threads it to `exec_load_body`. The spawn
wrapper `exec_setup_from_spoor` passes `p->phenotype` (the spawn thunk stamped
it before EL0); `execve` passes a value decided into a local and never reads
`nsp->phenotype` (see Mechanism). The resolver has a phenotype-reporting twin:
`exec_resolve_from_namespace_ex` reports why it failed through an optional `*errp`: the
walk's reason (`ENOENT` only for a miss, ERRORS.md ER-2), `EACCES` for a file the mount or
the Dev will not execute, a failing stat's errno, and `ENOEXEC` for an empty or oversized
image. `execve` and `SYS_SPAWN_FULL_ARGV` return it; the four older spawn calls pass NULL
and keep their flat `-1`. The PT_INTERP resolve goes through `exec_resolve_interp`, so a
missing interpreter reads the walk's reason, as execve(2) has it. It reports,
via an optional `*pheno_out`, whether
the resolution walk crossed an `MPHENO_LINUX` mount (`/viv/bin`) — the
by-location half of the decision. Only `SYS_SPAWN_FULL_ARGV` passes non-NULL;
the plain `exec_resolve_from_namespace` passes NULL.

## Mechanism

Every path runs the same spine — validate, map each `PT_LOAD`, map the stack,
map the vDSO, build the frame — and they differ in where segment bytes come
from and what they build *into*.

### Replace-in-place was built, and not the way this dossier expected

The recorded seam said there is no `exec(2)`: both bodies reject a target that
already has mappings, so exec is spawn-only. `execve` now exists, and **the
reject did not move.** `exec_load_into` still refuses a non-empty target — the
comment on the line reads *clean target only* — because the target is no longer
the process. It is a **freshly allocated, detached address space**, and the swap
happens one layer up ([[sub-kernel-proc]]) after the load has completely
succeeded.

**A refused allocation travels as `-T_E_NOMEM`** (2026-09-23; B-1a' audit
F15). Both segment mappers return it from their allocation arms -- a creator
that returned NULL, a refused `burrow_lazy_populate`, a refused VMA -- and
`exec_setup_argv_body`'s segment loop and `exec_load_body`'s PT_LOAD arm pass
it up unchanged. Before this a Proc that ran out of pool during exec was told its
binary was malformed.

**What the load says (operator vote 26, [[dec-2026-11-04-noexec]]).** `-T_E_NOEXEC` is the
file's fault: empty or over `EXEC_FILE_MAX`, a header `elf_load` refuses, a degenerate
segment or two sharing a page, a segment over another or over the stack, a file shorter
than its headers say. A read that FAILED travels as `stalk_err_code` has it, because a
shell reads `ENOEXEC` as "run this as a script" and a binary must not become a script on
an `EIO`. `-1` is left for the caller's own bad block and a frame that would not build,
which `sys_execve_core` reads as `EINVAL`. `exec_setup_from_spoor` stays flat for the
spawn thunks, which have already handed back a pid.

So `SYS_SPAWN_FULL_ARGV` takes its look before the rfork: `exec_image_check` reads the
header and asks `elf_load`, at the cost of one header read per spawn. That is all it
covers. An image with PT_INTERP passes, since its interpreter is the child's load to
resolve, and so does one whose segments the mapper would refuse: those read a pid and exit
1. The child's load still decides: a file can change after the look.

A refused Vma is not the file's doing: `burrow_map_in` asks `vma_args_ok` first, so a NULL
past it is the slab's and travels as `-T_E_NOMEM`. A good program whose interpreter is
itself no image reads `T_E_LIBBAD`, Linux's `ELIBBAD`: `execve.interpreter_says_why`. A
malformed `PT_INTERP` is the program's own fault and stays `ENOEXEC`. An image with a W+X
segment or an executable stack reads `T_E_ACCES`, whoever's image it is: it may not run,
which is not the same as being no image (`dec-2026-11-05-policy-refusal`). A dynamic program
whose own segments break those rules passes here, because `elf_load` stops at its `PT_INTERP`:
its interpreter maps it.

A slab shortfall on a segment's, the stack's or its guard's Vma reads `-T_E_NOMEM` on
both arms: `exec.vma_refused_says_enomem` walks each on the boot blob's arm and
`exec.load_vma_refused_says_enomem` on the file's, the one `sys_execve` takes, with the
slab's own lever, and `exec.setup_says_nomem_on_a_refused_vma` refuses at `vma_alloc`. A
refused header buffer says ENOMEM too; it sits above the slab, so no lever drives it. The
vDSO stays best-effort.
`execve.load_refuses_nomem_at_the_pool_edge` parks the pool full and loads.

That is worth stating as a shape rather than a fact, because it is the better
answer to the problem the seam described. Teaching exec to replace in place
would have meant tearing down a live image *while* building its successor, with
a failure in the middle leaving neither. Keeping "clean target only" and
supplying a clean target instead means a failed load has touched nothing the
caller can observe: the detached space is the only reference, and releasing it
drains whatever got mapped.

**And the prediction attached to that seam came true exactly.** This dossier's
Concurrency section recorded that nothing rejects an exec on a Proc that already
has threads — the clean-address-space test excludes the multi-thread case only
*as a side effect* — and warned that this is "a real guarantee arrived at
sideways ... exactly the guarantee replace-in-place removes." It did remove it,
and two explicit checks replaced it: the exec-alone gate in the syscall's shared
core (since thread-model C5 not a refusal but a claim that dooms the peers and
waits until the caller is the only live thread, [[sub-kernel-proc]]), and a
re-check of the live-peer count *inside the same critical section as
the swap*, which extincts if a peer appeared. The second exists because proving
the property at the moment it matters is cheaper than asking a future reader to
reconstruct why no peer could have appeared.

**The blob path** copies each segment out of the in-memory image into a fresh
anonymous Burrow through the kernel direct map. Simple, and bounded by however
big the caller's buffer is.

**The file-backed path** ([[arc-revenant]]) reads only the ELF header and
program-header table — 16 KiB, whatever the binary's size — and then routes each
segment by a three-part gate:

```
file_shareable = PF_R  &&  !PF_W  &&  round_up(vaddr+filesz) == round_up(vaddr+memsz)
```

Each conjunct is a different argument, and none is decoration:

- **`PF_R`** keeps a no-access (`flags == 0`) segment on the eager path. It can
  never be read or faulted, so caching it would pin an Image slot and a Spoor
  ref forever in exchange for nothing.
- **`!PF_W`** is [[inv-i36]]'s fourth condition. A writable file-backed mapping
  is the thing this design refuses; writable data terminates in private
  anonymous memory or not at all.
- **The rounded-end equality** says every mapped page has a file page behind it.
  A segment whose `memsz` runs a whole page past its `filesz` has a bss page the
  fault arm could not fill from anywhere, so it takes the eager path and gets
  its tail from `KP_ZERO`.

Shareable segments go through the [[sub-kernel-image]] cache and are demand-paged
by the fault handler's FILE arm ([[sub-kernel-fault]]). Everything else is read
eagerly into a private anonymous Burrow, in a loop, because a single `dev->read`
can return short.

Since #45 this is **not** a text-vs-data split but a writable-vs-not split:
read-only rodata — roughly half a Go binary — rides the same shared, demand-paged
path as text.

### A segment no longer has to be page-aligned, and that changed the arithmetic everywhere

A real-world binary arrived whose `PT_LOAD` did not start on a page boundary,
and ELF does not require one. The mapping now starts at the **page-aligned floor
below** the segment's address, carrying an intra-page `lead` offset; the end
still rounds up. So the Burrow's offset 0 is the floor, and the segment's own
bytes land `lead` into it, with `[0, lead)` keeping its zero fill.

That single change propagates into four separate calculations, each of which had
silently assumed alignment, and the source marks all four: the copy destination
(`+ lead`), the file-page count inside a sparse backing (`lead + filesz`, which
is why the populated run always starts at slot 0), the instruction-cache span
(deliberately taken from the Burrow base rather than the copy pointer, *because*
that pointer is `lead`-offset), and the demand-paging fault arm — which still
**requires** offset 0 to equal the segment address, so the eager and file-backed
arms now differ in a property they used to share.

### Non-executable segments are sparsely backed

The eager-data cost has been partly lifted, and the reason is a measurement:
init's writable segment is 8 bytes of data behind 345 KiB of zero, and the
identity daemon's is 128 bytes behind 24 MiB. Eagerly allocating *and zeroing*
all of that at every exec was pure waste, so a non-executable segment now gets a
lazy backing populated only over the pages its file bytes cover; the rest
demand-zeroes on first touch.

An eager segment is paid for whole, before its memory is taken: `exec_segment_whole` charges
`burrow_backing_pages(size)` to the space being built, and each failure behind it gives that back
through `lazy_populate_unwind`, which is told what was paid (2026-12-24; until then only the lazy
paths charged, [[inv-i32]]).
The mapping says so (`vma_paid_whole_in`), and a program that detaches the segment gets the
block's pages back with its last piece ([[sub-kernel-burrow]]).

Executable segments stay eager, and the reason is the instruction-cache
maintenance: the coherency sweep runs over the whole page-rounded segment from
the Burrow base, which is only a valid pointer because the allocation is eager.
The source says so at the sync site — widening the sparse gate to admit
executable segments would run that sweep over a lazily-populated Burrow. The
gate and the sweep are two hundred lines apart and each names the other, which
is what makes the coupling checkable.

Either way `[filesz, size)` reads as zero. Only *when* the page is allocated
differs.

### The load no longer reads the phenotype at all (B-1d)

Design D (VIVARIUM 13.10.4) threaded the decided phenotype into
`exec_load_into`/`exec_load_body` as a `pheno` parameter, because the PT_INTERP
dispatch was gated `pheno == PHENO_LINUX` and `execve` commits
`nsp->phenotype` only after the load. B-1d (ARCH 6.5 "Dynamic loading") lifted
the gate: a native program's interpreter is Pouch's `/lib/libc.so`, resolved
the same way, because the loader is the same object under both ABIs. Nothing in
the load depends on the phenotype any more, so the parameter went with the
gate. The review found three consumers of the phenotype during `execve`, each
unsound in a different way if it read the live field — and one of the three
was this file's:

- **Leg C was here, and has nothing left to mislead.** The dispatch is now
  `if (r == ELF_LOAD_HAS_INTERP && nsp)`; a stale field has no branch to steer.
  Which loader a program gets is its namespace's answer to the path the
  program names, and the phenotypes name different paths (`/lib/libc.so`,
  `/lib/ld-musl-aarch64.so.1`), so a namespace holding both hands neither
  program the other's.
- **Leg B is why the loader never *writes* `nsp->phenotype`.** A failed load
  returns to the surviving old image (built detached), and an already-flipped
  phenotype would leave that image decoding its own calls under the wrong ABI.
  The `p->phenotype` commit lives one layer up in [[sub-kernel-proc]], a RELEASE
  store inside the infallible region after the address-space swap.
- Leg A (the signal-state reset) is also [[sub-kernel-proc]]'s.

**The PT_INTERP rewrite (DISTRO D-4)** is what that dispatch enables: an exec
of a binary carrying `PT_INTERP` rewrites the argv to run the interpreter, so a
dynamic program runs by name — a stock musl binary in a vivarium, and since
B-1d a native one through `/lib/libc.so`. ONE level, structurally: the path is
straight-line, so an interpreter that itself carries `PT_INTERP` meets the
unchanged refusal. The interpreter's *own* resolution stays
phenotype-agnostic — it runs under the program's decided phenotype, which the
caller commits after the load; re-deciding by the interpreter's location (a
rootfs `ld-musl`, crossing no pheno-mount) would flip it native and break every
dynamic Linux binary. One asymmetry (F5): the register-argument spawn variants
thread no program name, which the rewrite needs, so a *dynamic* binary —
native or Linux — loads through `SYS_SPAWN_FULL_ARGV` (the shell,
`posix_spawn`, `execve`) and refuses loudly on the others. Native dynamic
binaries meet it since B-1d, which is why joey spawns the dlopen prover through
the argv form. The "dynamic Linux binary rejected" message now says where such
a binary's interpreter lives (a `PHENO_LINUX` vivarium's namespace), no longer
that native execs are static.

### Two execve front ends, one core, and the blob that belongs to the caller (L-6a)

`execve` has two entry shapes and one body. `sys_execve_core` takes arguments
**already copied into kernel memory**; the two front ends differ only in how they
get there. The native `sys_execve_handler` receives the Thylacine ABI — a single
pre-concatenated argv blob — and copies it out of user memory. `viv_execve`
receives the Linux ABI, an *array* of `char *` pointers, and repacks it into a
blob in kernel memory (there is no user VA it could hand the core, since the old
address space is about to vanish). One ordering, two shapes.

**The packing contract is validated once, in the core, below both builders** —
`exec_build_init_stack` extincts when the NUL count disagrees with `argc`, so a
mis-built blob becomes `-EINVAL` before the loader rather than a dead kernel, and
a bug in *either* front end is caught at the one chokepoint.

**The blob belongs to the caller on every path**, and getting that wrong was a
heap corruption, not a leak. The pre-split body freed the blob inside what became
the core; carrying those frees across the split double-freed on **every** execve,
and it surfaced as a mangled argv blob in an *unrelated later spawn*, nowhere near
execve — the signature of a stale comment that stated the ownership rule before
the body was adjusted to match it. The strv walk is also **two passes, the second
bounded by the first**: pass one measures, pass two copies capped by that count
and writes each terminator itself, so the blob has exactly `argc` of them whatever
the strings did in between — the [[inv-i30]] snapshot discipline, removing the
class rather than resting on "no concurrent writer exists today."

**envp's asymmetry is deliberate, and its former decline was a detector (#140).**
Before #140 a non-empty envp was *refused* — not a stub, but because the effect
could not be produced at any layer (musl does `__environ = envp`, and only `/env`
carried anything), so serving an empty envp exactly and refusing a non-empty one
made the gap a detector rather than a silent loss. It fired at #151: a busybox
`ash` synthesizes `SHLVL`, so its envp is non-empty even from an empty
environment. #140 built the frame half. The lasting asymmetry: the **native**
`SYS_EXECVE` has no envp argument and *preserves* — it projects the caller's own
`/env` onto the new stack; the **Linux** `viv_execve` follows POSIX, so an empty
envp now means an empty environment, not an inherited one.

A spawn's exec projects the child's own `/env` the same way, and since
2026-10-28 that group is either rfork's copy of the spawner's or the one a
`SPAWN_EXT_ENV` tail named, which the spawn thunk installs before it calls exec
([[sub-kernel-syscall-dispatch]], [[dec-2026-10-28-spawn-env]]). The projection
itself is unchanged; only the ordering in the thunk makes the frame carry the
named environment, and `spawn_env.child_gets_block` reads the frame to pin it.

## Data structures

No types of its own. It consumes `struct elf_image` from [[sub-kernel-elf]] and
produces VMAs and Burrows.

The one layout it owns is the **System V startup frame**, in two shapes. Shape A
is a fixed 224 bytes: argc, two NULL terminators, `EXEC_INIT_AUXV_COUNT` (11: up
to ten auxv entries and the terminator) slots of 16, and a 16-byte `AT_RANDOM`
block at the end. Shape B is variable — real argc, an argv
array pointing into a strings region, **an envp array between argv and auxv**,
the same auxv block, the same random block 16-aligned, then both strings regions.

The environment vector is the fork arc's addition and it is bounded on two axes
independently: a pointer count and a data size, because a caller can exhaust
either without the other. The frame's zero case is still exactly the fixed size —
asserted — which is what keeps shape A a special case of shape B rather than a
second layout.

Both shapes route through one auxv builder, deliberately, *"so the entry set
cannot diverge"* — which is the right instinct and the reason a reader can trust
that a binary sees the same auxiliary vector however it was spawned.

The frame always reserves room for all the auxv entries even though
`AT_VDSO_CLOCK` is written only when the clock page mapped. That is what keeps
the random block and strings region at stable offsets: a conditional entry that
*moved* everything after it would make the layout depend on a boot-time
allocation.

## Concurrency

**Exec runs in the execing Proc's own context, before it has a second thread**,
and the file leans on that in three places — the name stamp, the exe-path stamp,
and the whole VMA installation, which is why `exec_setup` is the documented
exemption from the `as->lock` discipline ([[lock-vma]]).

The claim is sound but it is a *precondition*, not a check: nothing rejects an
`exec_setup` on a Proc that already has threads. What stands in for the check is
the `p->vmas != NULL` reject at the top of both bodies — a Proc with a running
thread has an address space, so a clean-address-space test excludes the
multi-thread case as a side effect. That is a real guarantee arrived at
sideways, and worth knowing if replace-in-place is ever built, because it is
exactly the guarantee replace-in-place removes.

The one genuinely shared thing exec touches is the [[sub-kernel-image]] cache,
which carries its own lock and its own proof.

## Invariants enforced

[[inv-i36]] — conditions 3 and 4 are this file's dispatch gate; the rest live in
the fault arm, the Image cache, and Stratum.

[[inv-i12]] — by construction rather than by check. The gate admits only
non-writable segments to the shared path, and `vma_alloc` refuses `WRITE|EXEC`
for everything else, so no exec-created mapping can be both.

[[inv-i33]] — `proc_set_exe_path` is set last, only on success, and tolerates
NULL both ways: the boot blob path has no namespace name to record, and a #66
allocation failure leaves it empty. Neither fails an exec.

[[inv-i32]] — page charging happens in the map layer, not here.

[[inv-i43]] — exec is a *consumer* of the phenotype decision, never its
enforcer. Since B-1d the load's shape does not depend on the phenotype at all
— the interpreter is whatever the namespace answers for the path the program
names — and the file confers no authority from it and reads none — the
"shape, never authority" half of I-43 realized as "the image loads the way its
decided phenotype says, and nothing more." The enforcement that a phenotype
grants no extra privilege lives at the fork cap-strip ([[sub-kernel-proc]]);
this file's obligation is only that it reads the *parameter*, not
`nsp->phenotype` (Leg C above).

## Error paths

Every failure is `-1` with the Proc partially built. Three classes: argument
rejects at the top, ELF rejects from `elf_load`, and resource failures during
mapping.

The extinctions inside `exec_build_init_stack` are the interesting case. It
crashes the box on argc over bound, argv data over bound, an unterminated argv
buffer, or a NUL count that disagrees with argc. Those look reachable from a
syscall and are not: the spawn handler validates all four first, including
counting the NULs. They are deliberate defense-in-depth on an exported function
whose contract this file also owns — the right posture, and checked rather than
assumed.

## Performance

The file-backed path's whole point: the eager read is 16 KiB regardless of
binary size, and text arrives on demand in read-ahead clusters. A binary of any
size execs, which the retired whole-ELF slurp could not do.

The stack is NOT a standing cost, and this paragraph said it was until
2026-09-21. It read "the eager stack is the standing cost — 1 MiB committed per
Proc ... the Linux answer (a large lazy reservation) is a recorded seam" — a
sentence that was true when written and had been false since LINEAGE L-4a
(`c19ae8dc`, 2026-08-02), which made `exec_map_user_stack` a
`burrow_create_anon_lazy`: exec commits only the pages the argv/auxv frame
occupies at the top, and the rest demand-zeroes as the program descends.
`exec.h`'s two comment blocks carried the same stale claim and were corrected
in the same change. What the 8 MiB (1 MiB until B-1b) is now: a RESERVATION
and an I-32 ceiling for a runaway recursion, not memory. It was caught because pouch patch 0033
repeated the claim from the header, and the code was read before the patch
landed. The size HAD one mirror outside the kernel — the pouch libc's
`POUCH_MAIN_STACK_TOP` / `_SIZE` — until B-1b, when exec began STATING the
extent in the auxv pair `AT_STACK_BASE` / `AT_STACK_SIZE` and the libc derived
it (patch 0045; [[sub-pouch-thread]]): the kernel is the single source now.
What still makes a skew loud is
`/pouch-hello-threads`, which reads the `stack` row of `/proc/<pid>/maps`
(`format_maps`, keyed on `vaddr_start == EXEC_USER_STACK_BASE`) at run time
and requires libc's answer to equal it. The prover's first version compared
libc with the same two literals written again in the prover — a third mirror,
green through exactly the change it was for (audit r1 F3); it holds no
literal now.

## Prosecution

On any change: that the Spoor ref ledger balances on every path — the Image
lookup consumes a ref, the thunk keeps the borrow, and a NULL return consumed
nothing; that the dispatch gate keeps all three conjuncts, and in particular
that `PF_W` never becomes shareable; that a file-backed segment's Image
lookup passes `PF_X` as the exec class its mapping prot implies (`vma_args_ok`
refuses an executable map of any other FILE Burrow); that the I-cache sync stays over the
**page-rounded** span and stays ungated on `filesz > 0`, because a pure-bss
executable segment is exactly the case that has no copied bytes; that
`exec_read_header`'s phdr bound stays ahead of `elf_load`'s deref; that the
frame math keeps the auxv block ending at or before the random block in both
shapes; and that any new auxv entry bumps `EXEC_INIT_AUXV_COUNT` (see Caveats —
the assert does not enforce this).

## Seams

- ~~**No exec-replaces-in-place.**~~ **CLOSED**, by supplying a clean target
  rather than by relaxing the clean-target rule — see Mechanism. The reject is
  still there; what it guards moved from the process to a detached address
  space.
- **The blob path's whole-image slurp** survives for boot, bounded by its own
  init-blob cap rather than by the file-backed path's header read.
- **Anonymous copy-on-write data** is the recorded v1.x lift. **Partly
  overtaken**: a non-executable segment's zero tail is now demand-filled rather
  than eagerly allocated, which is a different lift from copy-on-write and
  removes most of the same waste. What remains owed is sharing a *written* data
  page between parent and child, which is the fork arc's business, not this
  file's.
- **Dynamic linking**: a `PHENO_LINUX` binary carrying `PT_INTERP` is admitted
  via the interpreter rewrite (DISTRO D-4 — see Mechanism), so a stock dynamic
  musl binary runs by name. What stays refused is a dynamic *interpreter* (one
  that itself carries `PT_INTERP`) and any dynamic *native* binary. The blanket
  "refused permanently" this seam once stated was overtaken by D-4.

## Caveats

**Two documents call the blob path test-only, and it is the boot path.** The
header says "retained for the kernel test suite"; the audit-trigger row says
"kept test-only". `joey.c` loads init through it, unconditionally. This is not a
tidiness complaint: the blob path slurps a whole image, never consults the Image
cache (so init's text is shared with nothing), and reads from memory rather than
through a death-interruptible `dev->read`. A prosecutor working from either
document would skip all of that. Task #63.

**`docs/REVENANT.md` does not exist and never did.** Five source files cite it,
six times, with section numbers. The sections resolve — in
`docs/EXEC-LOAD-DESIGN.md`, which is the same document under the name that was
actually committed. Task #64.

**The argv bounds exist in seven places and one is stale.** Two authoritative
macros, two hardcoded literals here, two more inside the frame-size macro, and
two prose statements — of which one says 4096 for a constant that is 65536, in
the same header that says 64 KiB seventy lines earlier. Nothing ties any copy to
any other. Task #65.

**The segment mapper's step list still describes the alignment rule that was
removed, and its own correction is four lines below.** The block heading
`exec_map_segment` says step 1 is *"round vaddr range up to page boundaries"* —
the start now rounds **down** — and the copy comment beneath it says *"vmaddr_start
corresponds to BURROW offset 0 (the segment is page-aligned)"*. The parenthetical
is exactly the assumption the page-floor change deleted, and `vmaddr_start` is a
variable that no longer exists; the geometry struct's `floor` replaced it.

The *conclusion* survives — the floor really does correspond to Burrow offset 0,
because the mapping is installed at the floor. Only its stated reason is false.
That is the sharper version of the defect, not the milder one: a reader checking
the justification finds it untrue and has no way to tell whether the claim above
it survived. The correcting comment sits four lines down and says the opposite in
plain terms, so the file contains both readings and does not mark which is
current. No behavioural risk; filed as task #178.

**The auxv-count assert pins the macro, not the writer.** It fixes
`EXEC_INIT_AUXV_COUNT` at 8 and its message enumerates the eight entries, but
nothing relates that number to how many entries `exec_fill_auxv` actually
writes. A ninth entry added without bumping the macro would overrun the
`AT_RANDOM` block in every process, and the assert would still pass. Correct
today; the coupling is a comment.

## AT_RANDOM is drawn before the frame, and a refused draw fails the exec (2026-10-26, vote 18)

The frame's sixteen `AT_RANDOM` bytes are musl's stack-protector canary and
mallocng's secret. `exec_build_init_stack` draws them from the kernel CSPRNG
before it allocates the frame scratch, so a refusal has nothing to give back,
and a refused draw fails the exec: the builder returns 0 with `*err_out` left
at -1 and a diagnostic line (`exec: the CSPRNG refused the AT_RANDOM draw,
bytes wanted 0x10`). execve reports that as EINVAL, its catch-all for every
load failure but a refused allocation; a spawned child exits `fail-exec`.
Until 2026-10-26 the draw discarded the refusal into a zeroed array, so a
process started on an unseeded pool ran with a zero canary.

The refusal is unreachable in a booted system: the boot refuses userspace on
an unseeded pool ([[sub-kernel-boot-sequence]]) and the pool never returns to
unseeded ([[sub-kernel-content]]). The check keeps the contract local to the
one place that hands entropy to a new image. A test build forces it with
`exec_random_refuse_for_test` (KERNEL_TESTS only; the production object
carries no such symbol): `exec.at_random_refusal_fails_exec` arms it,
releases it before any assert, and checks that the exec failed, that no frame
page was populated, and that the same exec succeeds once released.

Once copied into the frame, the bytes are scrubbed from the builder's stack
array, and the frame's copy is scrubbed before the scratch is freed, on the
populate-failure path too; a refused scratch allocation scrubs the stack
array before it returns. The slab does not zero an object on free, so an
unscrubbed copy would sit in freed memory until the object's next owner
overwrote it.

## The segments and the stack are user-pool allocations (2026-09-23; B-1a' round-1 close)

Exec's eager writable segments and its stack reservation pass exec's own
`exempt` into `burrow_create_anon` / `burrow_create_anon_lazy`, so every page
they mint comes from the physical user pool with the new image's exemption
and returns at `free_pages` ([[sub-kernel-mm-phys]]); the populate's pages
and the pagemap nodes under them charge the same way ([[sub-kernel-burrow]]).
Nothing else changed here.

B-1a' round 4 (2026-09-23; F18): the round-3 claim -- a refused allocation
inside the load travels as `-T_E_NOMEM` -- held for the two mappers'
allocation arms only. `burrow_map_in` returned -1 for everything, so the
"refused VMA" arm was dead and a Proc at `PROC_VMA_MAX` got EINVAL; and the
frame builder answered 0 on a refused populate, so at the pool's edge execve
reported ENOMEM or EINVAL depending on whether the refusal landed on a
segment's populate or on the startup frame's pages. Now `vma_insert_in`'s cap
refusal is `-T_E_NOMEM` ([[sub-kernel-vma]]), `burrow_map_in` propagates it
([[sub-kernel-burrow]]), and `exec_map_user_stack`, its guard,
`map_file_backed` and `exec_build_init_stack` (a new `int *err_out`:
`-T_E_NOMEM` when the frame's populate or its `kzalloc` is refused, -1
otherwise; 0 stays the unambiguous failed sp) carry it to `exec_load_into`
and the blob entry.

**A private image's payer is the space being built (operator vote 118,
2026-11-13).** `map_file_backed` passes `image_lookup_or_create` the detached
address space and its I-32 verdict, so a segment read from a file whose Dev
does not version its content ([[sub-kernel-image]]) charges every page a fault
mints into it to the image the exec builds, not to the caller's outgoing one.
A load that fails destroys that space, whose drain frees the image and whose
teardown lapses any record left ([[sub-kernel-burrow]]).

## B-1b: the 8 MiB stack and its extent in the auxv (2026-09-23)

`EXEC_USER_STACK_SIZE` is 8 MiB (decision 4 of the browser arc: JavaScriptCore
asks for 5, glibc and musl programs assume Linux's 8), the base 0x7f800000;
`ELF_PIE_LOAD_LIMIT` (0x60000000) still lies below the guard page, so no PIE
segment can meet the stack. `exec_fill_auxv` writes two more entries after
`AT_ENTRY` — `AT_STACK_BASE` (0x5342, the lowest usable VA) and
`AT_STACK_SIZE` (0x5353) — from `EXEC_USER_STACK_BASE` / `_SIZE`, the
constants that size the mapping, and BEFORE the optional `AT_VDSO_CLOCK`, so
the mandatory indices stay fixed whether or not the clock page mapped
(`EXEC_INIT_AUXV_COUNT` 9 → 11; the private tags sit above musl's `AUX_CNT` 38
like `AT_VDSO_CLOCK`). A libc DERIVES the extent from the pair and never
mirrors `exec.h` (pouch patch 0045 refuses a kernel that writes neither tag).
`test_exec.setup_auxv` pins the pair against the `stack` VMA the same exec
mapped (`vma_lookup(p, EXEC_USER_STACK_BASE)`), not against the constants; the
two "one node for the stack" pins moved to root + leaf, since 2048 slots need
two pagemap levels where 256 needed one. The sabotage `noauxv` (the pair
mis-tagged) reddens that test and the threads prover's stack query.

## Provenance

Born as the P3-Eb blob loader; grew argv at the pouch-stratumd boot chunk;
rebuilt as the file-backed path at [[arc-revenant]] R-4, which retired the
1 MiB whole-binary cap. #45 widened the shared path from text to all
non-writable segments. #107 fixed the I-cache span. The name and exe-path
stamps arrived with prowl and [[arc-vivarium]]. The fork arc added the
detached-target loader that closed the replace-in-place seam, the environment
vector in the frame, the page-floor mapping geometry, and sparse backing for
non-executable segments: [[chg-2026-08-15-exec-lineage]]. DISTRO D-4 added the
`PT_INTERP` interpreter rewrite that admits a dynamic Linux binary by name; the
`/viv/bin` pheno-mount gave `exec_resolve_from_namespace_ex` its optional
`*pheno_out` crossing report; and Design D (VIVARIUM 13.10) threaded the
phenotype as `exec_load_into`'s `pheno` parameter — the Leg-C dispatch reads
the parameter, never `nsp->phenotype`, and the loader never writes it (the
commit is [[sub-kernel-proc]]'s): [[chg-2026-09-05-exec-phenotype]].

[[chg-2026-09-06-execve-doc-absorb]] folds the L-6a execve-core front-end story
absorbed from docs/reference/147: the two front ends (`sys_execve_core` +
native/`viv_execve`), the caller-owns-the-blob double-free lesson, the two-pass
I-30 argv/envp bound, and the envp #140 decline-as-detector + the native-preserves
/ Linux-empty asymmetry.

## Tests

B-1a' round 3 (2026-09-23): `execve.load_refuses_nomem_at_the_pool_edge` --
the idle images evicted, the pool parked full, the RW segment's populate
refused: the load answers `-T_E_NOMEM`, not `-1`. Round 4:
`execve.load_refuses_nomem_on_the_frame` -- an ELF with no populated RW head
at a parked pool: the frame's pages are the refused allocation and the load
answers `-T_E_NOMEM`; CONTROLS: the text, the RW segment and the stack are
mapped, so the refusal was the frame's.

`exec.setup_*` covers both frame shapes, the auxv block with and without a
covering phdr segment, multi-segment loads, the constraint rejects, a lifecycle
round-trip that proves every page returns to the allocator, and the #107
bss-tail sync. `exec.setup_from_spoor` drives the file-backed path against a
synthetic file with no filesystem behind it.

## Referenced by

[[moc-kernel-execution]] · [[inv-i36]] · [[sub-kernel-elf]] ·
[[sub-kernel-image]] · [[sub-kernel-fault]] · [[sub-kernel-proc]]

## exec's failure diagnostics: one unit, and the cap is GLOBAL (2026-08-18)

`exec_report_fail` / `exec_say` emit ONE `cons_diag_line` unit each, under a
single global cap (`EXEC_FAIL_MAX_REPORTS`), spent only on a line that landed.
A refusal of memory has no line of its own where it happens. `exec_setup_from_spoor`'s
last line, the one with the pid, says it then: `no memory (its account, its budget or
the pool), terminating pid`, in place of `load failed` (S29-525: a program born under an
account with a limit of one page ended without a reason given). The same words stand for a refusal
of the copy of the environment, which comes first; what is too large says `environment does not fit`.

Two things about that are load-bearing:

- **Not raw `uart_*`.** They were five lock-free calls apiece, which takes
  neither the console writer role nor the TX ring lock -- so they bypassed the
  extinction ring claim and could land bytes inside a peer's `EXTINCTION:`
  line. The old comment defended the raw loop as "non-blocking, must not
  acquire the console role"; `cons_diag_line` satisfies both (it never spins
  and takes no role), so that reason no longer selects `uart_puts`.
- **The cap is GLOBAL, never per-Proc.** Every `SYS_SPAWN_*` thunk reaches exec
  through here and spawn carries no capability gate, so an unprivileged Proc
  can drive this path in a loop with a malformed ELF. A per-Proc bound is
  re-armed by spawning again, which IS the attack. This was the worse of the
  two EL0-triggerable console sites -- it had no dedupe and no cap at all while
  the one that got fixed first had both.

**Coverage caveat, stated because it is easy to assume otherwise**: no test
drives this path. `test_exec.c` asserts the SUCCESS case (`rc == 0`) and no
boot log in the tree contains an `exec: ` line. The conversion is
compile-verified only.
