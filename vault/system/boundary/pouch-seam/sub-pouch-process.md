---
id: sub-pouch-process
type: sub
parent: moc-pouch-seam
title: "Process lifecycle — posix_spawn, wait, pipe, the environ populate, the terminators"
code:
  - usr/lib/pouch/patches/0026-pouch-process.patch
  - usr/lib/pouch/patches/0052-pouch-spawn-action-sources.patch
  - usr/lib/pouch/patches/0053-pouch-spawn-source-query.patch
  - usr/lib/pouch/patches/0054-pouch-dup2-self-query.patch
  - usr/lib/pouch/patches/0055-pouch-descriptor-operations.patch
  - usr/lib/pouch/patches/0057-pouch-kill-probe-getppid.patch
  - usr/pouch-hello/pouch-hello-descriptor-ops.c
  - usr/pouch-hello/pouch-hello-dup2-self.c
  - usr/pouch-hello/pouch-hello-handle-query.c
  - usr/lib/pouch/patches/0064-pouch-spawn-env.patch
  - usr/lib/pouch/patches/0076-pouch-spawn-cwd.patch
  - usr/lib/pouch/patches/0077-pouch-spawn-group.patch
  - usr/lib/pouch/patches/0090-pouch-spawn-root.patch
  - usr/lib/pouch/patches/0093-pouch-spawn-account.patch
  - usr/lib/pouch/patches/0088-pouch-cancel.patch
  - usr/lib/pouch/patches/0089-pouch-dead-numbers.patch
  - usr/pouch-hello/pouch-hello-spawn.c
  - usr/lib/pouch/patches/0043-pouch-identity-calls.patch
  - usr/pouch-hello/pouch-hello-identity.c
  - usr/pouch-hello/pouch-hello-spawn-actions.c
  - usr/lib/pouch/patches/0025-pouch-env.patch
  - usr/lib/pouch/patches/0011-pouch-abort.patch
  - usr/lib/pouch/patches/0012-pouch-mallocng-crash.patch
  - usr/lib/pouch/patches/0013-pouch-mallocng-diag.patch
audit: hard
guarded-by: [inv-i24]
validated-by: [prose, gate-smp]
locks: []
design: ["docs/POUCH-DESIGN.md", "docs/LLVM-DESIGN.md"]
created: 2026-08-01
updated: 2026-12-31
---
## Descriptor operations checkpoint (October 11; main B-3b)

Patch0055 (codex/astra 0052) consumes approved native 130/131 for public F_SETFD
and exact-target dup2/dup3; F_GETFD uses 129. Self-dup preserves flags. Live tagged sockets remain
explicit ENOSYS for unsupported flag/target operations; invalid tags are EBADF.
The current spawn interpreter tracks child flags and applies final exclusion
after actions; self-DUP2 actions clear the child flag. OPEN with O_CLOEXEC is
rejected before temporaries; sparse lists still fail. Raw internal SYS_fcntl
callers and general inheritance remain gaps. See `docs/NATIVE-DESCRIPTOR-OPERATIONS-REVIEW.md` for actual-source tests, audit reasoning and source-matched qualification limits.

Patch0056 (B-3b) completes the family: `dup` is DUP_TO with DUP_LOWEST and
floor 0; fcntl's F_DUPFD / F_DUPFD_CLOEXEC pass their floor (a negative one
widens and the kernel refuses it after a closed fd's EBADF); F_GETFL decodes
FLAGS_GET's status word; F_SETFL changes O_NONBLOCK only (native 123),
accepts a restated O_APPEND and refuses a flipped one; `pipe2` now honours
O_CLOEXEC (FLAGS_SET) and O_NONBLOCK (123) on both ends; a set that fails
fails the call and closes both ends, except an end whose own set answered
EBADF (a peer thread closed it, and its number may already be another
thread's; round 2). Astra's four guest witnesses (descriptor-ops, dup2-self, handle-query,
spawn-actions) were built and run by nothing on main; B-3b compiles them into
`/bin` and `tools/interactive/ls-descriptors.exp` runs each as uid 1000.
dup2-self and handle-query set close-on-exec before they read it. As written,
both read only a clear flag, and a CI image whose FLAGS_GET hid the flag from
uid 1000 passed them; descriptor-ops alone turned red (2026-10-15).
With that image and a posix_spawn whose addclose did nothing for uid 1000, all
four turned red (2026-10-18), but spawn-actions only where the skipped close
left a hole in the child's table, which posix_spawn refuses with EINVAL. The
child gets only stdio and the slots its actions establish (the F7 inheritance
gap), so closing any other descriptor is a no-op, and a skipped close that
leaves the table dense is invisible from the parent. The child now checks that
each slot it was told to close answers EBADF, and established-close-dense
closes a slot established directly above stdio.

The round-1 close (2026-10-15): `pipe2`'s failure unwind closes with the raw
`__syscall(SYS_close)`, as `popen` does, never the cancellable
`close()`. The descriptor-ops witness reads a std stream's FLAGS_GET word as
the flag bit plus status (a console stream is ORDWR, word 0x200), testing
bit0 alone. With `pipe2(O_CLOEXEC)` flagging both ends, a `popen("r")` whose
caller has fd 0 closed gets its read end at fd 0, which spawn's final
exclusion then removes from the child, leaving a hole at child fd 0: spawn
refuses it EINVAL (the approved sparse-spawn contract) where it used to hand
the child the read end as its stdin (a Caveat below; OPEN-BUGS).

## Identity — the calls that could not report failure (A-6)

A program's own identity belongs here with the rest of what it knows about
itself, and until 2026-09-22 Pouch lied about it.

musl's `getuid` / `geteuid` / `getgid` / `getegid` are **cannot-fail by
contract** — each is literally `return __syscall(SYS_x);` with no error path.
The seam parks their numbers at the unimplemented-syscall sentinel, so the
sentinel's `-ENOSYS` was cast straight to `uid_t` and every Pouch program was
told its uid was `0xFFFFFFDA`. Not an error it could check: a **lie it could
not detect**.

**This is a second SHAPE of sentinel defect, and the distinction is why no
sweep had found it.** The known family — the unchecked-wrapper patches — is
*a call whose return is IGNORED and whose out-struct the caller then reads*,
and the sweep that found them was scoped, in its own words, to "a wrapper over
a sentinel whose return value is ignored". Here the return is not ignored:
**the return IS the lie.** A sweep scoped to ignored returns is structurally
blind to it. The shape-2 sweep — parse the patched number table into parked vs
real, find every `return __syscall(` on a parked number, then judge each by
whether the CALLER can tell — found nine sites; four were these, and the rest
are recorded with the residue.

The kernel had the truthful answers throughout, and the **native** substrate
already used them, so the asymmetry this closed was precise: the native
substrate told the truth and the POSIX boundary-line lied.

`effective == real` here is a **finding, not a shortcut**: there is no
`setuid`, no `seteuid` and no effective-uid field anywhere in the kernel, which
is the no-ambient-authority invariant holding by construction. A future change
that made `geteuid()` diverge would be an invariant violation before it was an
ABI change.

`getppid` was **left parked** here -- the only one of the five with no kernel
call behind it, returning the sentinel's -38 as a pid. Vote 6 (2026-10-14)
gave it native `SYS_GETPPID` (132); patch 0057 points it there, as `getpid`
points at 72, and `pouch-hello-signals`' `probe` leg checks a child's
`getppid()` against the pid its parent handed it.

The witness is `pouch-hello-identity`, and it deliberately does **not** assert a
literal principal — that would pass for the wrong reason the moment the boot
principal changed, and would never prove the call reaches the kernel at all.
It reads the same Proc's identity back through devproc's independent
`principal:<N> gid:<M>` channel and demands the two agree. Measured both ways:
with the patch removed the probe reports the sentinel by name and the boot
fails; with it applied the two channels agree.

## Purpose

Making one program start, wait for, and talk to another on a kernel with
no `fork` and no `execve` — plus the two adjacent surfaces that decide
how a program *ends* (the abort/assert terminators) and what it *knows*
at startup (the environment). The anonymous-memory backend lives here
too: `malloc` is a process-lifecycle concern on a system where the heap
is a Burrow.

## Contract

- `posix_spawn(res, path, fa, attr, argv, envp)` →
  `SYS_SPAWN_FULL_ARGV` (49) after resolving `fa` statically.
  `posix_spawnp` PATH-searches first. `envp` is the child's whole
  environment, sent as the `SPAWN_EXT_ENV` tail (0064); a NULL `envp` is an
  empty one. A CHDIR action names the directory the child is born in, sent as the
  `SPAWN_EXT_CWD` tail (0076). The SETPGROUP attribute names its process group, sent
  as the `SPAWN_EXT_JOB` tail (0077). `posix_spawnattr_setroot_np(attr, fd)` gives it a root of its own, the
  directory the caller holds at `fd`, or none for -1 (the `SPAWN_EXT_ROOT` tail), and
  `posix_spawnattr_setconfinedroot_np(attr, fd)` that directory and the confinement of a child without a root;
  `posix_spawnattr_setcaps_np(attr, mask)` cuts the caller's capabilities to the mask (`cap_mask`) (0090).
  `posix_spawnattr_setaccount_np(attr, handle, incarnation)` has the child's memory counted in an account that the
  caller made for it (the `SPAWN_EXT_ACCOUNT` tail, 0093).
- `waitpid` / `wait4` → `SYS_WAIT_PID` (22), with flag and status-word
  translation; `wait4`'s `rusage` is zero-filled. `waitpid`, and `wait` and
  `system` on it, are cancellation points (0088, [[sub-pouch-thread]]); `wait3`,
  `wait4` and `pclose` are none, as in musl. A cancelled wait has reaped nobody; with
  asynchronous cancellation the thread may end behind a wait that did, and the status
  with it. A cancelled `system` ends and reaps its shell and puts SIGINT and SIGQUIT
  back. `posix_spawn` is none either: its closes are raw calls (0088).
  `pclose` waits through the same `__pouch_wait` (0089): by its Linux number it
  was always ENOSYS and left its child. `waitid` still is ENOSYS. So are `times`,
  `sbrk(0)` and an aio request that ends with a signal, which gave the raw -38 back or
  lost the signal before (0089); a cleared `sigevent` asks for signal 0, which is none.
  `sync` does nothing and cannot say so. Host test `tools/test-pouch-wait.py`.
- `pipe` / `pipe2` → `SYS_PIPE` (8) through a bespoke two-register asm
  shim. `dup2`/`dup3` onto a chosen target are native `DUP_TO` (0055).
- `abort()` → one `brk #0xab06`, which the kernel turns into the fault note
  `snare:abort`: the Proc dies signalled, `WTERMSIG == SIGABRT`. mallocng's
  internal `assert` calls `abort()`. `_Exit(127)` follows the `brk` only as a
  fallback that a kernel honouring the immediate never reaches.
- `waitpid` reports the POSIX status word: `WIFEXITED`/`WEXITSTATUS` for an
  exit, `WIFSIGNALED`/`WTERMSIG` for a death by note (gcpark-b, 2026-10-12).
- `__pouch_env_init()` populates `__environ` from `/env` before the ctors.
- `mmap` / `munmap` / `mprotect` / `madvise`: the memory seam, [[sub-pouch-mem]]
  (0003, made exact at B-1b by 0044). `brk` stays a sentinel here.

## Mechanism

**`posix_spawn` resolves file_actions STATICALLY.** Upstream clones with
`CLONE_VM|CLONE_VFORK` into a child that runs the actions and then
`execve`s — impossible here, because a Thylacine Proc cannot
clone-and-replace its image. `SYS_SPAWN_FULL_ARGV` instead installs an
explicit *positional* fd list (`fd_list[i]` → child fd `i`, contiguous,
lowest-free), so pouch interprets the action list against a MODEL of the
child's fd table and emits that list. `FDOP_DUP2` resolves its source
through the model (a source not in the model is a raw parent fd);
`FDOP_OPEN` opens in the parent and records the fd; `FDOP_CLOSE` clears
the slot. The dominant toolchain pattern (open a redirect, dup2 it onto
0/1/2, close the temp) resolves to `{0,1,2}`. Slots 0/1/2 are seeded by
asking for the flags of the parent's std fds (0053) — a parent lacking stderr
must not list a non-existent fd and fail the whole spawn. A seeded slot that
holds no file, a socket that listens above all (0084), is taken as flagged
close-on-exec: the kernel hands such an object to nobody, and one entry of
the list that it refuses fails the spawn. An action that names it still
does, with `EIO` (`tools/test-pouch-spawn-order.py`, the `listener` cases).

**The child's directory is text until the kernel resolves it (0076).**
`posix_spawn` keeps one path while it reads the actions: an absolute
`FDOP_CHDIR` replaces it, a relative one is joined to it, and a relative
`FDOP_OPEN` is joined to what it is at that point. Joining is enough because
the kernel walks the whole: `a` then `../b` goes as `a/../b` and climbs out of
where `a` leads, as two `chdir`s do. The final path goes in the cwd tail, which
the kernel resolves as `SYS_CHDIR` does. **A relative program name goes as it
is**: with a cwd tail the kernel joins it to the child's directory
([[dec-2026-10-06-spawn-cwd]]), and a join here as well would do it twice.

The kernel judges only the last directory, so each action is asked for when
its turn comes, by a `stat` of `dir/.`, which needs what `chdir` needs: a
directory that may be searched. Without it a bad directory that a later action
leaves would pass, and an `FDOP_OPEN` after it would create its file.
`posix_spawnp` follows the same actions before it searches, because an empty or
relative `PATH` element means the child's directory. `FDOP_FCHDIR` answers
`ENOSYS`: the kernel takes a path, and nothing gives an fd's.

**The attributes (0077).** Until then every one of them was ignored in silence.

| Attribute | What the child gets |
|---|---|
| SETPGROUP | the group, in the kernel, before anybody can see the child; 0 is a new one |
| SETSID | nothing: the spawn fails with `ENOSYS`, because no spawn makes a session |
| SETSIGDEF, RESETIDS | what they ask for, as every child does: default dispositions, and no set-id exists |
| SETSIGMASK | nothing: a spawned child starts with no signal blocked (ARCH 7.6) |
| SETSCHEDPARAM, SETSCHEDULER | nothing: their setters answer `ENOSYS` already |

SETSIGMASK does not fail the spawn, although it is not done. `system()` asks for the caller's
mask with it, so an error would break `system()` in every program that has a signal blocked,
and a caller that does not set the attribute loses its mask as well (OPEN-BUGS 2026-12-22).

**A root of the child's own, or none (0090).** The setters write into what was padding of
`posix_spawnattr_t` and mark in `__more` what was asked for, so a cleared attribute asks for neither and the
struct keeps its size. The number is the caller's when it spawns, whatever the actions put there for the child.
The program and the actions' paths are looked up in the caller's tree. A CHDIR beside a root is `EINVAL` and a
number that holds nothing `EBADF`, both before an action opens or truncates anything; the second look also keeps
the number from the temporary of an OPEN. That the descriptor is no directory is found out by the spawn
(`ENOTDIR`). A child without a root is the kernel's confined child (BROWSER-IPC-DESIGN.md section 10); it cannot
reach `/env`, so its `environ` stays what `exec` laid on its stack: every variable that it was sent. Who wants it to
know none sends none; the probe has a child for each. `posix_spawnattr_setconfinedroot_np` (2026-12-31) gives a child
both, the root and the confinement (`SPAWN_ROOT_CONFINED`); a negative number is `EINVAL` there, for there is no
directory it could mean, and of the two root setters the last call counts. It is a call of its own, and not a flag that
a kernel or a library could pass over: whoever asks for confinement gets it or no child. A capability mask of 0 holds beside a root, an account and in
any order of the setters. A program whose interpreter is not in the child's root is spawned and ends with status 1,
since the interpreter is the child's own load.

**A memory account for the child (0093).** The kernel counts a child where its spawn record says and moves no program
that runs, so a budget has to be named at the birth. The setter keeps the handle that the caller holds of the account
([[sub-kernel-accounts]]) and its incarnation, both as the kernel gave them, in what was padding too. The account lies
below the caller's own: the child may use no more than the caller, and it has a budget once a limit is set on the
account (`ACCOUNT_SET_LIMITS`). Beyond it a mapping made whole is refused (`ENOMEM`); memory that is reserved, as
`malloc`'s is, is counted page by page as it is touched, and the page that is refused ends the child (`SIGSEGV`). A negative number (`EBADF`) and no incarnation
(`EINVAL`) are refused by the setter; a number that holds nothing (`EBADF`) before an action opens or truncates
anything; one that holds something else (`EBADF`) and an account other than the one meant (`ESTALE`) by the spawn, when
the actions have run: `ACCOUNT_QUERY` would tell earlier, but it counts as its holder's look at the account and would take
a change of level from a thread that polls the handle. The
tails go in the kernel's order: cwd, environment, account, root, job.

**EPERM and EACCES.** The kernel answers `T_E_ACCES` for a group that nobody in the caller's
session is in, as `SYS_SETPGID` does, and for a program the child may not run. POSIX calls the
first `EPERM`. The kernel judges the program first, so after an `EACCES` with a group to join,
`posix_spawn` opens the program for execution (`POUCH_OEXEC`): when that works, it was the
group. `access()` would not do, since it reads the owner's bits alone. Three refusals the open does
not see are called `EPERM` with the group: a mount that refuses execution, an image the kernel
refuses for what is in it (a segment both writable and executable, an executable stack), and a server
that refuses the directory that is to be the root. `setpgid`
and `setsid` have no second meaning to separate, and say `EPERM` for every `T_E_ACCES`.

A negative group is `EINVAL` before any file action runs. That a group has ended is found out by
the spawn itself, after an `O_TRUNC` action has emptied its file: no call asks for a group alone
(OPEN-BUGS 2026-12-24).

**Action history and temporary descriptor provenance (0052).** A source
closed by an earlier child action cannot fall back to the parent's live fd.
The nearest earlier CLOSE/OPEN/DUP2 decides whether that source was removed
or reestablished. This check runs before opening parent-side temporaries.
Each newly opened fd is then checked against every original-parent source
mentioned in the action list, including aliases later closed or overwritten.
A collision proves that original source was absent: reject EBADF after
registering the temporary for cleanup. An explicitly child-created source
continues to resolve through the existing model. No additional R/W existence
probes or shared state are introduced; concurrent parent fd close/reuse stays
outside the existing supported envelope. The final kernel list still validates
original sources, with its existing errno collapse; a discarded invalid
original source without a temporary collision remains a tracked gap.
See `docs/POUCH-SPAWN-ACTION-REVIEW.md` for single-agent self-review, host
baseline/mutant evidence and the native14-case ordinary-user witness. The
full official sysroot rebuild includes static/shared libc; runtime7's static
probe verifies child bytes/wait/errors and exits0 with clean harness shutdown.
The witness measures an identical O_CREAT open to locate its temporary slot:
the parent-directory handle means /dev/null predicts a different slot. The
initial wrong-slot run is preserved as a failed fixture, not a code regression.
Existing Ninja and dynamic-loader behavior are not requalified by this probe.

**Contiguity is a hard requirement, not a nicety.** The kernel installs
the list at consecutive lowest-free slots, so a HOLE (`{0,2}`) cannot be
expressed and is `EINVAL`.

**The wait option word is translated; the status word is not.** The
kernel's `WAIT_CONTINUED` is 4 while musl's `WCONTINUED` is 8, and the
kernel REJECTS unknown flag bits — so the option word is mapped
bit-by-bit, never passed raw. `__pouch_wait` then always adds
`POUCH_WAIT_PACKED` (8, the kernel's `WAIT_PACKED`), so the kernel returns
the Linux `wait(2)` word for every wait: `(code << 8)` for an exit,
`signal & 0x7f` for a death by note, the stopped and continued shapes when
asked. That word goes to the caller verbatim. Before gcpark-b a plain wait
returned the RAW status (0/1) and this patch repacked it `(raw & 0xff) << 8`
— so a child killed by a fault or a note read as `WIFEXITED` with status 1,
and an `abort()` read as exit 127. The kernel now records the signal
([[sub-kernel-death]]), and only the packed word can carry it.

**`pipe` needs its own `svc`.** `SYS_PIPE` returns the read fd in `x0`
and the write fd in `x1`; musl's `__syscall` captures only `x0`, so
`__pouch_pipe` is a hand-written two-register shim (the native `t_pipe`
shape). It is therefore OUTSIDE the seam's sentinel guard by
construction — correct only because it names a real number.

**`dup2` onto a target** was ENOSYS until patch0055 (DUP_TO); `dup` until
patch0056 (DUP_TO's DUP_LOWEST). Patch0054 validates `old == new`
using native129 for a kernel descriptor or the existing locked Pouch socket
resolver for a tagged socket, including fresh sockets without kernel handles.
Absent slots return EBADF; historical native unknown-call -1 maps to ENOSYS.
Self-dup allocates nothing, acquires no object reference and preserves flags.
It observes validity at one instant; it does not pin concurrent close/reuse.
The12-case actual-source host suite and native uid1000 probes cover both
owners, table exhaustion and old-kernel refusal. See
`docs/POUCH-DUP2-SELF-REVIEW.md` for exact evidence and limits.

**`abort()` dies of `snare:abort`; mallocng's `assert` calls it.** musl's
`abort()` and mallocng's internal `assert` both ended in `a_crash()` — a
deliberate NULL store. When an EL0 fault extincted the kernel, that made
every `assert()` a whole-boot kill, so 0011 and 0012 routed both to
`_Exit(127)`: an orderly exit, but one a parent could not tell from a
program that returned 127. Since gcpark-b (2026-10-12) 0011's `abort()`
executes one `brk #0xab06`. The kernel's EL0 `brk` handler reads the
immediate ([[sub-kernel-exception]]), and `0xab06` (the kernel's
`SNARE_ABORT_BRK_IMM`) names `snare:abort`, so the Proc dies like any fault: the console prints
the `user fault: ... reason="snare:abort"` line with the program counter,
the group terminates, and the parent's `waitpid` reads `WIFSIGNALED` with
`SIGABRT`. A dedicated immediate rather than a NULL store, because a store
would read as `snare:segv` and a stray `brk #0` (a compiler trap) as
`snare:brk`. `_Exit(127)` stays after the `brk` as an unreachable fallback.
SIGABRT handlers do not run: there is no signal delivery to run them
(`raise(SIGABRT)` still answers `EINVAL`; [[sub-pouch-signal]]). 0012 now
makes mallocng's `assert` call `abort()` instead of `a_crash()`, so a heap
corruption reports as an abort. They are separate patches deliberately:
0012 touches a macro every mallocng allocation instantiates, so a future
audit can reason about the hot-path change alone. 0013 adds an opt-in
(`POUCH_MALLOCNG_DIAG`) dump of the corruption pattern *before* the
assertion fires, written with a direct `SYS_write` so it survives a
corrupted heap.

**The environment lives in `/env`, and pouch reads it there.** `exec`
projects a program's `/env` onto its stack as `envp` (#140), but
`__pouch_env_init` — called from `__libc_start_main` after `__init_libc`
(malloc + TLS up) and before the ctors (so a constructor's `getenv` sees
it) — readdirs `/env`, reads each value, and builds its own `"NAME=value"`
vector for `__environ`. Fail-soft: a missing `/env` leaves `__environ` as the
projected `envp`, which holds the same variables. `/env` stays the source of
truth. A later `setenv` mutates only this in-process copy, and it reaches a
child only through the `envp` the child is spawned with. A variable whose name
holds `=` or whose value holds a NUL is left out of the copy, as exec leaves it
out of every envp: `NAME=VALUE` cannot carry it, and spawning with `environ`
would otherwise hand the child a different variable. `tools/test-pouch-env-init.py`
runs the series' own `__pouch_env_init` over a mocked `/env` and holds both
skips; each of its two mutants drops one and fails only that skip's cases.

**`posix_spawn` sends `envp` (env-c, 2026-10-28).** It packs `envp` the way
it packs `argv`, as NUL-terminated records, and always announces the tail, so
a `struct pouch_spawn_ext_env` directly follows the record. The child's
`/env` is exactly those records, built by the spawner's kernel before rfork
([[dec-2026-10-28-spawn-env]]). A later record for a name replaces an earlier
one, which is not Linux's reading: there the child keeps both and `getenv`
finds the first, so the idiom of putting an override such as `LANG=C` ahead of
`environ`'s entries loses the override here. Nothing of the parent's `/env`
carries over. A NULL `envp` is an
empty environment, as Linux's `execve` takes it, rather than an inherited
one. A caller that passes `environ` therefore hands its child whatever
`setenv` changed, which closes the seam's second half.

**The memory seam lives in [[sub-pouch-mem]] since B-1b.** Here `mmap` was
one argument wide (0003: the anonymous subset only, demand-zero RW whatever
the prot, `MAP_FIXED` refused) and mallocng's `PROT_NONE`-then-`mprotect`
metadata idiom survived on its `&& errno != ENOSYS` guard; 0044 mints at the
prot asked for and routes `mprotect` / `madvise` / `MAP_FIXED` to the kernel.
What stays here is `brk`: a sentinel, so mallocng's first `brk(0)` fails, it
sets `ctx.brk = -1`, and metadata allocation routes through mmap permanently
— a documented mallocng fallback.

## Data structures

`struct pouch_spawn_args` — a hand-mirrored **104-byte** copy of the
kernel's `sys_spawn_args`, pinned by **twenty-one** `_Static_assert`s: one
on the size and **one per field offset**. `struct __dirstream` (unchanged)
for the `/env` scan. `struct pouch_spawn_ext_env` (0064) mirrors the kernel's
16-byte `sys_spawn_ext_env`, its size and every offset pinned, and
`struct pouch_spawn_env_rec` is the record with that tail at offset 104.

**A size assert cannot see a field-order mismatch, and that is why the
offsets exist.** Swap two same-width fields and the struct is still the
right size, still compiles, and a caller then fills the wrong one — here,
a page budget written into the phenotype word, which the kernel reads as
an unknown-bit phenotype request and refuses. The failure surfaces at
runtime, in the kernel, as a validation error naming neither field.

**The struct grew 96 → 104 because two branches each authored against the
same reserved slot.** A page budget and a phenotype word were independently
placed in the one `_pad_allow`, so the merge could not let either quietly
take the other's bytes and had to grow the struct instead. **A reserved pad
slot is a cross-branch collision point**, invisible on either branch alone
— each is a correct, size-preserving use of documented slack. The offset
asserts are what make the *next* claimant disagree with the kernel loudly,
at build time, rather than in a refused syscall.

**The last reserved slot is spent, and the build now checks this mirror
(2026-09-29).** The birth hold renamed the pad at offset 100 from `_pad_spawn2`
to `debug_flags` ([[sub-kernel-birth-hold]]). The size and every offset are
unchanged, so no pouch caller moves, and the patch's offset assert names the
new field. Pouch zero-fills the record and never sets the bit: a ported program
has no way to ask for a held spawn. `tools/check-spawn-args-mirrors.py` now
compares this struct with the kernel's on every build, field by field, reading
it straight out of the patch ([[sub-kernel-syscall-abi]]). That closes the half
of the next section's lesson a build step can close, the header against the
kernel. The other half, the header against the archive that gets linked, still
has nothing checking it.

**`_pad_envp` is `ext_flags` (2026-10-06).** The record's word at offset 44
announces tails after the record ([[sub-kernel-syscall-abi]]); the patch renames
it. Since 0064 pouch sets one bit in it, `SPAWN_EXT_ENV`, and
`tools/check-spawn-args-mirrors.py` reads the tail struct out of 0064, holds
`POUCH_SPAWN_EXT_ENV` to the kernel's bit, and fails if any other patch in the
series edits a pouch spawn mirror (it reads patches, not the series' result).

**The tails follow in bit order (0076).** `SPAWN_EXT_CWD` is bit 0 and `SPAWN_EXT_ENV` bit 2, so the env tail sits at
offset 104 without a directory and at 120 with one. `SPAWN_EXT_JOB`, bit 5, comes after both (0077), and
`SPAWN_EXT_ROOT`, bit 4, before it (0090). The root's tail is eight bytes, the others sixteen. `struct
pouch_spawn_rec` is the record with room for all of them, and `posix_spawn` writes each announced tail right after the one
before it, stepping by that one's size. The checker holds each tail's struct and bit to the kernel.

### The asserts all held and the binaries were wrong anyway

Worth recording in full, because it is the sharpest available statement of
what a compile-time assertion buys.

Landing the offset pins exposed an unrelated defect: a workaround elsewhere
was a **blind directory overlay** that reverted the sysroot's C archive to a
day-old snapshot. Twenty-five ported binaries relinked against the **old
96-byte** struct, and the kernel's 104-byte validator refused their spawns.

**Both sets of assertions held throughout.** The new offset asserts were
compiled into the header the fresh build used and were correct about it. The
stale archive carried its own then-correct 96-byte assert and was correct
about *itself*. Two artifacts, two true self-descriptions, one broken link.

**A per-artifact assert certifies that artifact, never that the artifact in
the link is the one you just built.** Compile-time checking cannot reach
across a build-system substitution, because the substituted object was
compiled — correctly — at a different time against a different truth. The
gap is not in the assertions; it is that nothing compares the *thing you
built* to the *thing that got linked*.

The patch's own hunk header had to move 81 → 108 for the added lines,
counted **from the hunk body** rather than derived from the delta — `patch`
trusts the stated count and silently drops added lines past it, so an
arithmetic slip there removes content while reporting success.

## Concurrency

`posix_spawn` runs entirely in the parent (no vfork child), so the
internal-allocator remapping in `fdop.h` is undone and the plain
allocators are used. The `opened[]` array is bounded independently of the
slot count, because many opens can target the same bounded slot.

## Native source validation (October 11)

Patch0050 queries each original-parent DUP2 source before temporary opens,
including sources whose child aliases are later closed or overwritten. Earlier
child assignments still use the ordered child model. Standard streams are
seeded with the same nonallocating, rights-independent native128 query: EBADF
means absent; other errors stop spawn. A full parent table no longer makes a
live stream appear absent. Historical kernels return raw -1 for an unknown native call; this query alone
normalizes that value to ENOSYS and the new libc fails closed before publishing
a child. Explicit -ENOSYS is also passed through. Kernel and libc must therefore ship together.
Close-history and temporary-origin guards remain. Parent close/reuse and action
edits must still be serialized by the caller; this query does not pin a handle.

The maintained real-source host suite now has25 cases and close/query/legacy-error mutants;
the native spawn witness has16 cases. The dedicated metadata witness covers
narrowed aliases, rights-independent access and saturated tables, with a
separate old-kernel mode. Qualification is recorded in
`docs/NATIVE-HANDLE-QUERY-PROPOSAL.md`. General inheritance, F_GETFD/F_SETFD,
spawn attributes and signal policy remain separate unfinished contracts.

## Invariants enforced

- **[[inv-i24]] (consumer side).** An `abort()` from any thread kills the
  whole group: the `brk` lands in `proc_fault_terminate`, which terminates
  the group exactly once and records `SIGABRT` with the first claim, so a
  peer dying in the same group cannot replace it. The `_Exit(127)` fallback
  routes through `__NR_exit_group` → `SYS_EXIT_GROUP`, the same cascading
  terminate. Before #809 both overrides carried a safe-use envelope
  ("reachable only pre-thread-spawn or post-join") because `SYS_EXITS` with
  live peers extincted the kernel; the patch prose no longer describes it.
- **P-3** — `FDOP_FCHDIR`, and the `mmap` forms [[sub-pouch-mem]] refuses, fail
  loud rather than approximating.

## Error paths

A failed spawn returns the kernel's errno as it is: the walk's reason for the binary, with
`ENOENT` only for a real miss (ERRORS.md ER-2), and `ENOEXEC` for a file that is no image
(operator vote 26). `posix_spawnp`'s `PATH` search goes on past
`ENOENT`, `ENOTDIR` and `EACCES`, as upstream's `__execvpe` does, and any other failure is its
answer. A CHDIR action fails with what `chdir` answers there: `ENOENT`, `ENOTDIR`, `EACCES`, or
`ENAMETOOLONG` for a joined path past 1024 bytes. `E2BIG` for argv overflow; `EMFILE` for fd-list overflow.
`pipe` answers `EMFILE` for a full table and `ENFILE`, as Linux does, when the kernel had no memory for the pipe
(vote 22, patch 0073).
A refused env tail returns the kernel's errno as it is too: `EINVAL` for a record
with no `=`, an empty name, a name of 64 bytes or more, a `/` in a name, or
a name that is `.` or `..`;
`E2BIG` for a value past 4096 bytes or a 65th name; `EFAULT`; `ENOMEM`. Pouch
refuses a block past 32 KiB with `E2BIG` before the call. These are the
kernel's negative T_E values, which docs/ERRORS.md defines as the Linux
errnos: a `_Static_assert` pins this libc's `E2BIG`, `ENOMEM`, `EFAULT` and
`EINVAL` to the Linux numbers, and `tools/check-spawn-args-mirrors.py` holds
the kernel's four `T_E_*` to the same ones. A flat `-1`, a refusal the kernel has no code for
(a listed fd not a Spoor, an unknown flag), reads `EIO`;
`ECHILD` for every wait failure. A failed assertion or `abort()` is not an
error return: the program dies of `snare:abort` and its parent reads
`SIGABRT`. `MAP_FAILED` + `ENOSYS` for the refused
mmap forms.

## Performance

A spawn is one syscall plus one parent-side open per `FDOP_OPEN`. The
`/env` populate is one readdir batch plus one open+read per variable, once
per process. Every `malloc` past mallocng's first is userspace-only.

## Prosecution

- The fd model's contiguity check and the `PSPAWN_MAXSLOT` bounds must
  hold for a crafted `file_actions` list (the `opened[]` guard exists
  precisely because open count is not bounded by slot count).
- The wait flag translation (bit-by-bit, plus `POUCH_WAIT_PACKED` on every
  call) — a raw musl flag word is rejected loud, but dropping
  `POUCH_WAIT_PACKED` is silent: every death would read as an exit.
- `__pouch_pipe`'s hand-rolled `svc` must name a real number; it is
  outside the sentinel guard.
- `abort()`'s `brk` immediate must equal the kernel's
  `SNARE_ABORT_BRK_IMM`; any other immediate dies as `snare:brk` (SIGTRAP).
  The patch writes the immediate as an asm literal, which no compile-time
  check can compare with a kernel header, so the pin is at run time:
  pouch-hello-signals' `abort` leg requires `SIGABRT` and fails on `SIGTRAP`. mallocng's
  `assert` must keep calling `abort()`, not `a_crash()` (which reads as
  `snare:segv`).
- The four tails go in bit order, each right after the last one announced. A tail written at a fixed
  place is read as another one when a lower bit is clear.
- `__pouch_env_init` must stay fail-soft and stay ordered after
  `__init_libc` and before the ctors.
- The 104-byte spawn-args mirror against the KERNEL's struct — **size AND
  every field offset**. A size-only pin is blind to a field-order swap, and
  the reserved slot is where independent branches collide. The build's mirror
  check reads the struct out of this patch, so a hunk that renames or moves a
  field must keep the struct parseable.
- **An assert certifies its own artifact, not the link.** A stale archive
  substituted into the sysroot carries its own correct assert for its own
  older layout, so a mismatched binary can ship with every assertion in the
  tree holding. Whatever compares built-to-linked has to live outside the
  compiler.
- **A patch hunk header's line count is authoritative and unchecked**: it is
  trusted, and added lines past it are dropped silently. Count the body.

## Seams

[[seam-pouch-dup2-target]] (freopen / login_tty / daemon / wordexp are
non-functional). Closed: [[seam-pouch-spawn-envp]] (0064).

## Caveats

- **A close-on-exec descriptor at fd 0 or 1 makes a stdio-inheriting spawn
  fail `EINVAL`** (since 0056) when a higher standard stream is open. A
  process with fd 0 (or 1) closed that opens anything O_CLOEXEC -- open,
  fopen "e", opendir, shm_open, mkostemp, the loader's opens, Rust std's
  File::open, the read end of `popen("r")`'s pipe -- gets it there flagged;
  spawn's final exclusion drops it from the child, and the hole is the
  sparse list spawn refuses. A listener there makes the same hole. Linux would
  give the child a closed fd 0, or the listener. Before
  0056 open ignored O_CLOEXEC and the child inherited the descriptor.
  OPEN-BUGS 2026-10-15 owns the inheritance model this belongs to.

- A child in a group of its own no longer gets the terminal's `^C`, and
  `kill(-pgid)` and `killpg` are refused `EPERM` ([[sub-pouch-signal]]), so a program
  that ends its children that way has to end each one by its pid.
- `pipe2` sets its flags after SYS_PIPE creates the ends, so a peer
  thread's spawn between the two steps can see an unflagged end (Linux's one
  call cannot).
- The `/env` populate caps at 512 variables / 256-byte names /
  8 KiB values, and silently skips a variable removed between readdir and
  open.

## Provenance

[[chg-2026-05-23-p6-mem-b]] (0003, mallocng over the burrow syscalls;
retargeted to `SYS_BURROW_ATTACH_LAZY` at #321) →
[[chg-2026-05-25-16b-gamma-mount-close]] (0011, the abort override) →
[[chg-2026-05-26-16bg-hardening-3b]] (0012) +
[[chg-2026-05-26-16bg-hardening-3c]] (0013) →
[[chg-2026-07-23-cl1b0-env]] (0025) →
[[chg-2026-07-23-cl1b-process]] (0026) →
gcpark-b (2026-10-12: 0011 `brk #0xab06`, 0012 assert → `abort()`, 0026
`POUCH_WAIT_PACKED` and the verbatim status word) →
[[chg-2026-10-28-spawn-env]] (0064, `envp` as the `SPAWN_EXT_ENV` tail).

The 104-byte widening, the twenty offset pins, and the stale-archive
relink are [[chg-2026-08-16-pouch-offset-pins]].
