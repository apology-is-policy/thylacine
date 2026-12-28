---
id: sub-kernel-vivarium
type: sub
title: "The Linux phenotype: the syscall translation table"
parent: moc-kernel-entry
code: ["kernel/vivarium.c", "kernel/include/thylacine/vivarium.h", "kernel/test/test_viv_sock.c", "kernel/test/test_vivarium.c"]
audit: hard
guarded-by: [inv-i43]
validated-by: [prose, gate-smp]
locks: []
design: ["docs/VIVARIUM.md", "docs/LINEAGE.md"]
created: 2026-08-06
updated: 2026-12-26
---
## Native ceiling 147

The native ceiling is SYS_SRV_PEER_CHILD, at 147 since 2026-12-26 (operator vote 238). Linux's 147 is setresuid,
which has no row: a native program mis-declared as Linux reads ENOSYS, and the native call only reads.

SYS_VECTOR_IO is at 146 (operator vote 225). Linux's 146 is
setuid, a TIER2 row like setgid: consumed before the native switch, so a Linux Proc never reaches
the native call. A native program mis-declared as Linux has its fd read as a uid and gets EPERM,
or 0 when that number is its own uid; 0 says that no byte moved, and none did.

SYS_CLAIM is 145 since 2026-12-22 (Linux's 145 is setreuid, no row; [[sub-kernel-mycelium]]). SYS_OFFER is 144, Linux's setgid: a TIER2 row, consumed before the
native switch, so a Linux Proc offers nothing, and a native program mis-declared as Linux reads
EPERM or 0, neither of which is an offer's number. SYS_WATERHOLE is 143 (Linux's setregid, no
row; [[sub-kernel-waterhole]]). SYS_HYPHA is 142 ([[sub-kernel-hypha]]); Linux's 142
is reboot, which has no row. SYS_NOTE_WAIT holds 141 since vote 24 (2026-11-03); Linux's 141 is
getpriority, which has no row either. SYS_NOTE_DISPOSE takes 139 (vote 18, 2026-11-03), Linux
rt_sigreturn's number, which viv_linux_dispatch intercepts before the table.

SYS_ACCOUNT holds 140 under votes 47 and 48 (2026-11-03). It raised the ceiling over
rt_sigreturn and setpriority, each argued per number in vivarium.c. setpriority has no row,
so a Linux Proc takes ENOSYS before the native switch, reaches no account operation and is
charged without one, and a native program mis-declared as Linux loses the call, which
confers nothing. The rows above the ceiling need no argument of their own; the lowest is
setpgid (154).

POSTNOTE_TID held it at 138 from vote 14 (2026-11-02). The rows that
raise newly covers are argued per number in vivarium.c: rt_sigprocmask and rt_sigpending
meet READLINK and LSTAT (135, 136), rt_sigtimedwait meets FILE_LOCK (137), each consumed by
its own row before the native switch (rt_sigpending and rt_sigtimedwait are TIER2 rows since
votes 24 and 28, as is rt_sigsuspend, which meets UMASK at 133), and rt_sigqueueinfo
(138) collides with POSTNOTE_TID but is an ENOSYS row, so a Linux Proc never reaches
the post, and a native program mis-declared as Linux reads ENOSYS and is exposed to
nothing. SRV_REGISTRY_NEW held
the ceiling at 134 from vote 13 (2026-10-19), which moved it from 127 and left 127..133
to other branches' syscalls. Raising the
ceiling from 127 to 134 put seven signal-family rows below it, and the
ceiling assert stopped the build until each was argued on its own in
vivarium.c. rt_sigaction (134) collides with SRV_REGISTRY_NEW: its row is
TIER2, sound by the arm's reach -- it reads and writes only memory the
caller's own registers name and installs into the caller's own sigtab, the
pselect6 envelope -- so a native caller mis-declared as Linux can break itself
and reach nothing. A well-formed registry call never gets that far: its zero
flags word arrives as sigsetsize, which `vivarium_sigaction_decide` refuses
before anything is written. restart_syscall (128) meets
SYS_ICACHE_SYNC_SPACE, an ENOSYS row with its own collision assert. kill,
tkill, tgkill, sigaltstack and rt_sigsuspend (129..133) meet main's handle,
GETPPID and UMASK calls since the join (2026-11-03), each with its collision
assert, and each is consumed
before the native switch (the kill family is TIER2 through
`vivarium_kill_decide`, rt_sigsuspend is TIER2 on SYS_NOTE_WAIT's core, and sigaltstack
is an ENOSYS row), pinned by name in
`vivarium.rejects_are_deliberate`. There is no Linux phenotype factory operation; the
entry is native only and keeps the kernel role gate. See
[[sub-kernel-syscall-abi]].


## Native ceiling 137 (B-3h2, 2026-10-29)

`SYS_FILE_LOCK` lands at 137 (votes 34-35), which is Linux rt_sigtimedwait's
number. Its row is VIV_ENOSYS, and `viv_linux_dispatch` returns before the
native switch for every row that is not TRANSLATED, so a Linux Proc never
reaches the native lock call. test_vivarium pins the verdict (ENOSYS) after
the rt_sigpending pin. `vivarium.c` now argues the number on its own
(`VIV_LINUX_RT_SIGTIMEDWAIT == SYS_FILE_LOCK`). The lowest row still argued
by the ceiling is rt_sigqueueinfo (138, VIV_ENOSYS), and
`VIV_NATIVE_CEILING` is 137. A native program mis-declared as Linux loses
its locks to ENOSYS, which takes nothing. A change of the row to TRANSLATED
must re-argue this. `tools/test-native-handle-query.py` pins the ceiling and
both asserts; its ceiling mutant (137 to 136) is refused.

## utimensat (88), the time setter (G12, 2026-10-22)

The row is VIV_TIER2 over SYS_WSTAT's time bits ([[dec-2026-10-22-wstat-times]];
VIVARIUM 6.30). The shell copies the times in once, `vivarium_utimens_mask`
derives the mask (UTIME_OMIT out, UTIME_NOW the bit alone, a value the bit and
its _SET bit; both OMIT answers 0), and `vivarium_utimensat_decide` picks the
object in Linux's do_utimes order: the descriptor form (no flag), AT_EMPTY_PATH
with "" (the descriptor, or the cwd), a name under AT_FDCWD (resolved, O_NOFOLLOW
under AT_SYMLINK_NOFOLLOW), or a FORWARD for a name under a real dirfd. A name
resolves to a private Spoor and the wstat runs on it through
`sys_wstat_spoor_for_proc` ([[sub-kernel-syscall-dispatch]]), so no descriptor
is installed that a peer thread could close and reuse; fchmodat (53) moves to the
same core. The wstat's EACCES becomes EPERM for every request but the touch; a
walk's EACCES (a search denied on the way) stays EACCES, as fchmodat's open's
does (the G12 round's F1: the first shell folded it too). Native 88 is
SYS_STAT; its path_va's low 32 bits can read AT_FDCWD, so the collision
argument is the damage envelope (vivarium.h beside the row, a static assert in
vivarium.c). `vivarium.utimensat` covers the row, the collision, the mask and the
decide; `viv-run.exp` drives busybox `touch`, `cp -p` and a search-denied name
in a container.

## Native ceiling 136 (B-3f', 2026-10-20)

`SYS_READLINK` lands at 135 and `SYS_LSTAT` at 136
([[dec-2026-10-20-native-lstat-readlink]]), leaving 134 to corona's
SYS_SRV_REGISTRY_NEW (vote 2026-10-19). Linux 134, 135 and 136 are
rt_sigaction (VIV_TIER2), rt_sigprocmask (VIV_TIER2) and rt_sigpending
(VIV_ENOSYS). `viv_linux_dispatch` returns before the native switch for every
row that is not TRANSLATED, so a Linux Proc reaches neither native call, and
test_vivarium pins the three verdicts. `vivarium.c` argues each number on its
own: `VIV_LINUX_RT_SIGPROCMASK == SYS_READLINK`,
`VIV_LINUX_RT_SIGPENDING == SYS_LSTAT`, and
`VIV_LINUX_RT_SIGACTION == SYS_READLINK - 1` for the number below the ceiling
that this tree leaves unassigned; when SYS_SRV_REGISTRY_NEW lands, that
paragraph gives way to its own collision argument. A native program
mis-declared as Linux loses both calls. Its readlink arrives as rt_sigprocmask
with the path pointer as `how`, which the decider FORWARDs unless it is 0, 1
or 2, and even then the shell reads and writes only the caller's own mask and
memory. Its lstat arrives as rt_sigpending, which is ENOSYS. A change of either
row to TRANSLATED must re-argue this. The lowest row the ceiling argues for is
rt_sigtimedwait (137, VIV_ENOSYS).

The phenotype's readlinkat (78) and newfstatat (79) rows keep their shells.
readlinkat's calls the readlink shell it now shares with SYS_READLINK, over
`sys_readlink_target_for_proc` ([[sub-kernel-syscall-dispatch]]), and answers
as before. newfstatat has admitted AT_SYMLINK_NOFOLLOW since D-1; VIVARIUM
6.20's V-2c passage, which called the flag rejected, carries a note that D-1
superseded it.

## Native ceiling 133 (B-3e M8, 2026-10-19)

`SYS_UMASK` lands at 133 ([[dec-2026-10-19-create-mode-bound-and-umask]]), over
Linux rt_sigsuspend, a VIV_ENOSYS row consumed before the native switch, so a
Linux Proc's rt_sigsuspend never sets its creation mask. `vivarium.c` replaces
rt_sigsuspend's ceiling argument with a per-number collision pin
(`VIV_LINUX_RT_SIGSUSPEND == SYS_UMASK`), test_vivarium pins its ENOSYS
verdict, and rt_sigaction (134, VIV_TIER2) took the ceiling argument, which
B-3f' passed to rt_sigtimedwait (137).
Serving rt_sigsuspend must re-argue the collision.

Linux umask (166) is now a Tier-2 row (`VIV_LINUX_UMASK`) onto the native
accessor: `viv_umask` keeps `mask & 0777` and exchanges the Proc's one mask
([[sub-kernel-proc]]), so a Linux program and native code in the same Proc see
one mask, and it never fails, as Linux's does not; the native call refuses
stray bits instead. Before M8 the number had no row, so it went to the
supervisor as unclassified, a gap VIVARIUM called cosmetic; on storage several
principals share a created mode is authority, and VIVARIUM's "umask (corrected
2026-10-19)" says so. test_vivarium pins the T2 verdict;
`proc_identity.umask_syscall` drives `viv_umask_for_test`.

## Native ceiling 132 (B-3b, vote 6)

`SYS_GETPPID` lands at 132 (operator vote 2026-10-14 #6), over Linux
sigaltstack, a VIV_ENOSYS row consumed before the native switch, so a Linux
Proc's sigaltstack never reads its parent. `vivarium.c` replaces
sigaltstack's above-ceiling assertion with a per-number collision pin
(`VIV_LINUX_SIGALTSTACK == SYS_GETPPID`), test_vivarium's sigaltstack leg
already pins the ENOSYS verdict (which the 6.23 escape detector also leans
on), and rt_sigsuspend (133, VIV_ENOSYS) took the ceiling argument.
The getppid shell (Linux 173) stays a shell: it reads `proc_parent_pid`, the
accessor the native handler reads.

The fcntl shell's F_SETFL refuses what it cannot apply instead of dropping
it, as Pouch's 0056 does: flipping O_APPEND (it lives in the server's open of
the file), O_ASYNC, O_DIRECT and O_NOATIME are EINVAL; a restated O_APPEND is
served and O_LARGEFILE dropped. Its fd is narrowed to 32 bits before the range
check, as Linux declares it `unsigned int`.

## Native ceiling 131 (B-3b)

Astra's native descriptor calls land on main as HANDLE_FLAGS_GET (129),
HANDLE_FLAGS_SET (130) and HANDLE_DUP_TO (131) -- her 128-130 on
codex/astra, moved because main's 128 is `SYS_ICACHE_SYNC_SPACE`. They overlap
Linux kill, tkill and tgkill. Those rows are VIV_TIER2 (`vivarium_kill_decide`
+ `viv_kill`), and `viv_linux_dispatch` returns before the native switch for
every row that is not TRANSLATED, so a Linux kill-family call never reaches a
handle operation. The family's above-ceiling assertion is replaced by three
number-collision pins, test_vivarium checks the three TIER2 verdicts, and
sigaltstack (132, VIV_ENOSYS) took the ceiling argument.
Restart_syscall (128) keeps its ENOSYS row against `SYS_ICACHE_SYNC_SPACE`.
See [[sub-kernel-syscall-abi]] and `docs/NATIVE-DESCRIPTOR-OPERATIONS-PROPOSAL.md`.

The fcntl shell's F_DUPFD and dup arms now share the native lowest-free core
(`handle_dup_posix_checked`), which decides EBADF, EINVAL and EMFILE under the
table lock. Before, each arm re-queried the fd after a failed dup. F_GETFL
reports O_APPEND. `vivarium_fcntl_decide` narrows the F_DUPFD minimum to 32
bits, as the narrowing rule below requires: Linux's `do_fcntl` passes it as an
int, so 2^32 + 10 asks for 10, and a sign-extended -1 is past every table.
Before the fix it was kept whole, and both answered EINVAL.

## SIGTTIN has a note (2026-12-25)

Signal 21 is `tty:ttin`: catchable, default stop ([[sub-kernel-jobctl]]). It lies in the tty family, whose one mask bit
blocks six signals now, and all six are reported blocked. A guest's `kill` of it is refused, as for the rest of the
family. `VIV_SIGNOTE_TTY_TTIN` is the last row of the table.

## Purpose

A Linux binary issues Linux syscall numbers. This layer decides, for each
one, whether Thylacine can serve it **exactly** — and if it cannot, says so
rather than approximating. It is the decision half of the phenotype; the
uaccess, the handle table and the actual dispatch live in
[[sub-kernel-syscall-dispatch]].

The governing property is stated once and every function is shaped by it:

> the translator NEVER silently mistranslates; it either produces an
> exactly-equivalent call or declines.

Declining is always safe — the caller gets ENOSYS or a specific errno and
its own fallback runs. Accepting a flag we cannot honour is the failure
this whole surface exists to prevent, and the file's standard is that
**each admission is a claim about behaviour that has to be justified
individually**. "We ignore it and nothing seems to break" is not a
justification; it is the bug.

The file is **PURE**: no Proc, no user memory, no locks, no allocation, no
globals mutated. That is a constraint on the design, not a description of
what happened to be easy — it is what makes the whole decision layer
unit-testable against synthetic argument vectors with zero kernel
plumbing, and what keeps the auditable part separable from the part that
touches EL0.

## Contract

| Entry | Returns | Notes |
|---|---|---|
| `vivarium_translate(nr, args, out)` | `TRANSLATED` / `FORWARD` / `ENOSYS` / `TIER2` | `out` written **only** on TRANSLATED |
| `vivarium_openat_decide` | verdict + start_fd + omode + cloexec | measures no memory; the shell does the strnlen |
| `vivarium_openat_build` | void | the one place SYS_OPEN's argument order is written down |
| `vivarium_fstatat_decide` | verdict, and nothing else | the emptiness is the finding — see Mechanism |
| `vivarium_mmap_decide` | verdict | `len` deliberately not judged |
| `vivarium_clone_decide` | verdict + `share_mem` | the vfork shape vs the fork shape |
| `vivarium_wait4_decide` | verdict + `viv_wait_opts` | the bit-4 collision |
| `vivarium_{pipe2,dup3,fcntl,writev}_decide` | verdict + params | #150/#151/#155/#157 |
| `vivarium_{socket,listen}_decide`, the sockaddr/ctl codecs | bool + errno | V-5 |
| `vivarium_{sigaction,sigprocmask}_decide`, the note maps | verdict / mask | V-6 |
| `vivarium_{openat_create,mkdirat,unlinkat,renameat}_decide` | verdict + params | #50 path-mutation family (the create/remove decisions) |
| `vivarium_{mmap_file,mmap_fixed_file,mmap_fixed_anon}_decide` | verdict | DISTRO D-3 file-backed mmap; PROT_WRITE **refused** to keep I-36; the fixed-anon arm admits PROT_NONE since B-1a; both fixed arms are confined to the burrow window since B-1a' (`fixed_addr_ok`) |
| `vivarium_mmap_shared_anon_decide`, `vivarium_mmap_fixed_shared_anon_decide` | verdict | votes 117 + 119 (2026-11-14): exactly `MAP_SHARED\|MAP_ANONYMOUS` (and that with `MAP_FIXED`, window-confined by `fixed_addr_ok`), prot within READ\|WRITE, fd -1, offset 0; both are in `vivarium_mmap_arms_disjoint` |
| `vivarium_mprotect_decide` | verdict | B-1a: the prot word alone; `addr` / `len` are the shell's (a zero length succeeds, an unaligned address is EINVAL) |
| `vivarium_madvise_decide` | verdict + kind | B-1b: the advice word alone -- POPULATE_WRITE as POPULATE over the commit (since 2026-12-26), DONTNEED over the DONTNEED core (its own kind since 2026-11-14: it admits a shared range and only uninstalls there), FREE as RELEASE over the decommit core, HINT (eleven) answers 0 / ENOMEM and changes nothing, everything else declines; `addr` / `len` are the shell's |
| `vivarium_{ppoll,pselect6}_decide` | verdict + params | the poll family; `exceptfds`/POLLPRI is the load-bearing decline (Error paths). A mask is served since vote 28: `ppoll`'s size is judged here beside a mask, `pselect6`'s pair in `viv_pselect6`, and the mask goes in right before the wait, with everything that could still refuse the call behind it. A note that interrupts a socket's readiness open fails the whole call with EINTR, as a shortage does, and does not pose as a broken fd ([[fnd-note-wait-r2-f2]]) |
| `vivarium_clock_nanosleep_decide` | errno + clock + abstime | 6.29: EINVAL exactly where the gettime map refuses (derived), EOPNOTSUPP for MONOTONIC_RAW and both COARSE clocks; only `TIMER_ABSTIME` is read |
| `vivarium_sleep_req_ns`, `vivarium_sleep_verdict` | bool / verdict | 6.29: the request's validity and saturation; at the deadline the clock beats every wait outcome |
| `vivarium_clock_sleep` | 0 / `-EINTR` | 6.29: the one entry here that sleeps; a relative sleep counts on the monotonic clock, an absolute `CLOCK_REALTIME` one hooks the step list |
| `vivarium_{recvfrom,recvmsg,sendto}_decide` | bool + errno | V-5 socket data path |
| `vivarium_{faccessat,ioctl,futex,getsockopt}_decide` | verdict | the 6.26 git batch + misc |
| `vivarium_timespec_to_ms` | bool + ms / errno | the timeout of `ppoll` and `pselect6`, rounded up so that a short wait never becomes none; past 64 bits of milliseconds it saturates, which is beyond the end of the clock ([[sub-kernel-poll]]) |
| `vivarium_futex_wait_us`, `vivarium_futex_wait_answer` | bool + time + cut / answer | a `FUTEX_WAIT`'s time in microseconds, rounded up. torpor takes an hour at most ([[sub-kernel-torpor]]), so a longer time is cut, and the end of a cut wait is answered 0, the spurious wake that every caller has to expect. Passed on as ETIMEDOUT it told musl and Go that their own deadline was over |
| `vivarium_stat_to_linux`, `vivarium_build_sigframe`, `vivarium_uname_fill` | void | fully write `out`, pads included |
`vivarium.futex_wait_cut` makes the call itself, with `g_viv_futex_longest_us` (tests only) at 5 ms
in place of the hour, and asks for the answer and for how long it slept.

Every `_decide` **fails closed on a NULL out-param** — returning FORWARD or
ENOSYS, never TRANSLATED — so a caller that ignores the verdict cannot be
handed a dispatchable number.

The three struct-filling functions zero their whole output before writing.
That is an [[inv-i13]] obligation rather than tidiness: each buffer is
copied to a guest, so a word left unwritten ships a slice of the kernel
stack.

## Mechanism

**The admission rule** (VIVARIUM.md section 4, binding). A Linux call may
be a table row iff its translation is *total and stateless*: a pure
renumber plus an argument-order or flag-bit mapping onto exactly one
existing `sys_*_for_proc`, with no new kernel state, no new error
semantics, and no policy.

**"Total" is the word that does the work**, and it is easy to misread as
"the arguments line up". The file carries two worked counterexamples, and
they are the best short statement of what this layer is for:

- `munmap(addr, len)` and `SYS_BURROW_DETACH(vaddr, length)` take the same
  two words in the same order — and until B-1a' burrow_detach required an
  **exact VMA match** while Linux explicitly permits partial and
  multi-mapping unmaps *and succeeds on an unmapped range*, so a renumber
  was wrong in two directions for a legal class of inputs, with no error
  anywhere. Since B-1a' both are the range form over one core, and what
  still makes a renumber wrong is the ERROR CONVENTION (the native answers
  -1, the row must answer Linux's errno) and the WINDOW (a `munmap` below it
  is declined, never faked) -- which is why the row is a tier-2 shell rather
  than a renumber.
- `writev(fd, iov, iovcnt)` and `SYS_WRITE(fd, buf, len)` are three
  arguments each — and arg 1 is a **pointer to an array of pointers**, arg
  2 an **entry count**. The renumber would write `iovcnt` bytes of the
  guest's own iovec array to the fd.

**`readv` and `writev` are one transfer**, `sys_vector_io` (below).

`F_DUPFD_CLOEXEC(fd, min)` is the third and the sharpest on authority:
SYS_DUP's second argument is a **rights mask**, so a renumber would read
`10` as capability bits and hand back a descriptor with arbitrary
authority, silently, for a legal input.

**The four verdicts.** TRANSLATED (dispatch `out`), TIER2 (admissible but
needs a named translator — the dispatcher must invoke it), ENOSYS (no
counterpart exists at all), FORWARD (needs state or policy the kernel does
not own). Unclassified numbers default to **FORWARD**, not ENOSYS:
claiming "this does not exist" about a call nobody has reached yet would
be a lie the guest cannot distinguish from a real one.

**The reject table is data, deliberately.** A number never considered and
a number considered and rejected are different facts; collapsing them
loses the analysis. Each ENOSYS row carries its own reason, and the rule
for TIER2 is that **a row lands with its shell in the same commit** —
a TIER2 row whose shell is missing declares a capability the code does not
have, which the dispatcher's default arm treats as a table/shell
disagreement and fails closed.

**The argument domain** is V-2b's refinement and the tool the rest of the
surface is built from. A flag map is inherently partial, so a T2 row is
admitted over a *stated domain* and anything outside it declines. This is
stricter than the rule it refines, not looser: it replaces "openat is a
table row" with a per-call check.

Each admission belongs to exactly one of two shapes, and the file is
explicit about which:

- **the flag requests behaviour we already provide unconditionally**, so
  honouring it is both a no-op and correct — `O_NOCTTY` (a controlling
  terminal is only ever acquired through the explicit SYS_TTY_ACQUIRE),
  `O_LARGEFILE` (every offset is 64-bit), `AT_NO_AUTOMOUNT` (a Plan 9
  namespace is composed explicitly; nothing mounts as a side effect of
  traversal, and that is a property of the model rather than a v1.0 gap);
- **a stated fidelity degradation**, published in VIVARIUM.md section 9's
  DEGRADED tier rather than buried. The one example this bullet carried --
  `PROT_NONE` yields a *writable* mapping, so guard pages are not protective
  under this phenotype -- ENDED at B-1a (2026-09-23): the anon arm now mints
  the Linux prot exactly under an RW ceiling, and the section-9 row reads
  ENDED. The shape of the bullet stands for the next one.

`O_NOFOLLOW` and `AT_SYMLINK_NOFOLLOW` are the instructive rejects:
ignoring them is harmless **today** because symlinks do not exist, and
would become wrong the moment they land with nothing to catch it. *A flag
whose correctness depends on a feature being absent is a trap*, and
`AT_SYMLINK_NOFOLLOW` is rejected even though it costs every `lstat()`.

**`vivarium_fstatat_decide` returns a verdict and nothing else, and that
emptiness is a finding.** `openat` computes a rewritten start_fd because
SYS_OPEN takes one; SYS_STAT does not take a base at all — it is hardcoded
to the AT_FDCWD rule, and `sys_stat_for_proc` and `sys_open_handler`
perform that join through the same `territory_join_cwd` call, so the
correspondence is one implementation rather than two that agree. The
consequence cuts both ways: AT_FDCWD is free, and a real dirfd is not
merely unimplemented but **inexpressible**.

**The collision re-check.** A row's Linux number can equal an assigned
native number. Above `VIV_NATIVE_CEILING` the argument is discharged by
construction; below it, each row owes a per-number paragraph. The first
half is shared — a PHENO_LINUX Proc **cannot reach a native number at
all**, since every number it issues goes through this table — and the
second half asks what a *native program mis-declared as PHENO_LINUX* now
reaches. Every answer lands on "the caller's own memory, its own fds,
bounds-checked; never authority", which is the I-43 shape.

**The fd-freeing obligation** is the sharpest bug this family can have.
The socktab keys on the fd *number*, so a freed index whose `(proto, N)`
survives is handed to the next fd-creating call and a later `connect()`
writes its dial verb to a **stranger's connection**. It is discharged in
two different places, and the difference is not stylistic:

- `close` pays it in the **entry hook**, because a close whose fd carries
  an entry always proceeds;
- `dup3` pays it **inside its shell**, after every refusal and immediately
  before the install — it can be refused while `new` is a live socket, and
  an unconditional entry-time drop would destroy socket state on a call
  that failed.

`dup` and `close_range` are still FORWARD and still owe it, and each still
looks like a trivial renumber.

**The mmap decision fanned into four arms at D-3, and the file arms are an
allow-list guarding I-36.** `vivarium_mmap_decide` once judged a purely-anonymous
map; the phenotype now also serves file-backed and fixed maps through
`vivarium_mmap_file_decide` / `_fixed_file_decide` / `_fixed_anon_decide`. The
file arms admit a read/exec map that rides a shared `BURROW_TYPE_FILE` Burrow
demand-paged from the file (the I-36 generalization to phenotype mmap-time), and
**refuse `PROT_WRITE` outright** — that Burrow has no write-back path, so a
writable file map would either lose the guest's writes or leak them into the file
and into every other Proc sharing the Image. The refusal keeps "no userspace
writable file mapping exists" true by construction, and it is an allow-list
(`PROT_BTI`/`PROT_MTE`/`PROT_GROWSDOWN` fall outside it unenumerated) for the
same reason the anon arm is; `len` is still deliberately unjudged.

**One descriptor lookup, in Linux's order; `/dev/zero` is anonymous memory
(operator vote 115).** `viv_mmap` judges an unaligned offset (`EINVAL`) first;
`MAP_ANONYMOUS` drops the descriptor and the offset; any other call takes ONE
`sys_get_mapping_spoor` (`EBADF` for nothing or `O_PATH`; readability and,
since 2026-11-14, writability reported, not judged) and holds that Spoor through every arm, so the devzero decision and
the map are made on the same file. `MAP_HUGETLB` through any descriptor is `EINVAL`
right after it, as `ksys_mmap_pgoff` answers for a file that is not hugetlbfs before
`do_mmap` asks anything, and no file here is (`/dev/zero` included; audit round 39
F6, read from v6.12's mm/mmap.c). A zero length is `EINVAL` next. A readable
devzero becomes the anonymous call (flags gain `MAP_ANONYMOUS`, `fd` -1, offset
0, the Spoor released) and is served exactly where `MAP_ANONYMOUS` is, as
Linux's `mmap_zero` does; a write-only one is `EACCES`. The file arms run their
window (`mmap_file_window` / `mmap_fixed_file_window`, shared with the native
door), then `EACCES` for an unreadable descriptor, then the shared bodies
(`mmap_file_body` / `mmap_fixed_file_body`, which consume the Spoor). A shape no
arm serves is judged on the window first: a length past `BURROW_RESERVE_MAX` is
`ENOMEM`, because `do_mmap` finds the window (`__get_unmapped_area`) before its
file branch, as the anonymous side's order already had it (until 2026-11-14 the
unserved tail answered its type or access errno first, OPEN-BUGS
2026-11-14T14:50Z). Then its map type: one that is not shared,
shared-validate or private (`VIV_MAP_TYPE`) is `EINVAL` whatever the descriptor,
as `do_mmap`'s switch is (round 34 F5). Past that it answers `EACCES` for an
unreadable descriptor and `ENOSYS` for a readable one, before any device is
asked (round 32 F4: the scripture had said every such device answers
`ENODEV`). A `MAP_SHARED_VALIDATE` call with a flag Linux does not know is
declined that way where Linux says `EOPNOTSUPP`, a divergence VIVARIUM 6.21
records. `vivarium.mmap_dev_zero_is_anonymous`
drives the devzero cases through the dispatcher (read-write and read-only map a
lazy anonymous Burrow at the asked prot; `/dev/null` is the control, `ENOSYS`
and `ENODEV`; write-only `EACCES`, `O_PATH` `EBADF`), and
`vivarium.mmap_order_is_linux` pins the order, each refusal beside a call one
step later that answers the next step's errno, with the native door's
length-first order as a control; a call with no map type (`EINVAL`) sits beside
the same descriptor in a served type (`EACCES`), and three unserved calls past the
window (write-only, readable, typeless: `ENOMEM`) beside their in-window twins
(`EACCES`, `ENOSYS`, `EINVAL`), with the bound pinned from both sides (past the file
arm's own `BURROW_ATTACH_MAX`, and exactly `BURROW_RESERVE_MAX`: both `EACCES`; audit
round 39 F3), and `MAP_HUGETLB` (`EINVAL` before the access mode and the window,
after the descriptor's `EBADF`); `vivarium.mmap_dev_zero_is_anonymous` has its
`/dev/zero` row.

**Shared anonymous memory (operator votes 117 + 119, 2026-11-14; VIVARIUM
6.21).** `MAP_SHARED|MAP_ANONYMOUS` (and its `MAP_FIXED` form) mints a
`BURROW_TYPE_ANON_SHARED` Burrow, the memory a fork shares, paid by its
creator's payer record ([[sub-kernel-burrow]]); the two shared arms are judged
after the private ones and are disjoint from them, so neither shadows the
other. The anonymous call is judged on its map type before any arm, after the
length: Linux's anonymous switch knows `MAP_SHARED`, `MAP_DROPPABLE` and
`MAP_PRIVATE`, so every other type -- `MAP_SHARED_VALIDATE|MAP_ANONYMOUS` among
them -- is `EINVAL` (`ENOMEM` first for a length past the window, as
`get_unmapped_area` answers first); a typeless anonymous call used to decline
as `ENOSYS`. `MAP_DROPPABLE`, which Linux serves, falls through to the arms and
is declined (`ENOSYS`; round 35 F4).
`/dev/zero` follows `do_mmap`'s order: a length past the window is `ENOMEM`
first (`get_unmapped_area` answers ahead of the file switch), then the switch,
the type (not shared, shared-validate or private is `EINVAL`), then for a
shared type the descriptor's write mode (`PROT_WRITE` through a descriptor not
open for writing is `EACCES`), then readability for every type (`EACCES`).
`sys_get_mapping_spoor` reports writability beside readability for this. A
shared map through a writable descriptor is the shared anonymous call
(`MAP_SHARED_VALIDATE` rewritten to `MAP_SHARED`: what reaches here carries
only flags the anonymous arms judge exactly); one through a descriptor that
is not writable is a PRIVATE map whose ceiling is READ, as Linux clears
`VM_MAYWRITE` and `VM_SHARED`, so a later `mprotect` to RW is `EACCES`.
Witnesses: `vivarium.mmap_shared_domain` (the arms' domains and the
disjointness sweep, which gained the shared flag words),
`vivarium.mmap_shared_anon` (the dispatcher's mint and its type; a shared call
placed beside a private mapping mints its own Burrow, where a private call
beside the same mapping is served from it -- `lazy_reserve_core` never extends
for a shared call),
`vivarium.mmap_shared_dev_zero` (read-write shared mints shared memory;
read-only with `PROT_WRITE` is `EACCES`; read-only `PROT_READ` is a private map
with a READ ceiling, which never extends a private neighbour; past the window,
`ENOMEM` ahead of both), and pheno-probe legs L23u-L23zd on the device (a fork's
child writes, the parent reads it in the shared map and not in the private
control beside it; DONTNEED keeps the contents; FREE and
`MAP_SHARED_VALIDATE|MAP_ANONYMOUS` are `EINVAL`).

**The two anonymous arms changed at B-1a.** `vivarium_mmap_decide`'s allow-list
(`VIV_MMAP_PROT_ADMITTED` = R|W) is unchanged, but `PROT_NONE` inside it is now
minted EXACTLY rather than degraded: the shell mints the Linux prot through
`sys_burrow_reserve_for_proc` under an RW ceiling, so a `PROT_NONE` mapping
faults until `mprotect` raises it and a `PROT_READ` one is read-only. And
`vivarium_mmap_fixed_anon_decide` ADMITS `PROT_NONE` where it used to decline
-- a FIXED none window over an existing mapping is a guard, and the shell
mints it at none under an RW ceiling. Until the raise existed a decline was the
only honest answer: a writable page where a guard was asked for would have
been a hole, not a degradation. `PROT_NONE` still DECLINES on the FILE arm: a
none file window is a pure reservation with no raise path for file-backed
pages at v1.

**Both fixed arms are confined to the burrow window (B-1a').** `fixed_addr_ok`
refuses, beside NULL and a misaligned address, any `addr` outside
`[EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP)`: the `munmap` row is
window-confined, so a fixed mapping placed below the window could never be
unmapped and leaked for the life of the process (pheno-probe L21, every boot,
until this chunk). musl's `map_library` overlays land inside the reservation it
just made, which is in the window, so nothing served is lost; a request below
it is declined honestly (`VIV_FORWARD` -> ENOSYS + the unserved line) instead
of half-served, and the kernel's `mmap_fixed_window` bounds the same window
again ([[sub-kernel-syscall-dispatch]]). `vivarium.mmap_fixed_domain` pins both
arms' decline at `0x40001000`, and the arms-disjoint sweep gained
`0x100001000` beside it so a real page inside the window still reaches
admission.

**The #50 path-mutation family is the create/remove half of the layer.**
`openat`'s `O_CREAT` (`vivarium_openat_create_decide`), `mkdirat`, `unlinkat` and
`renameat` each map the Linux flag/mode word onto the native create/remove parent
resolution — the same "total or decline" bar as every other row, now applied to
the mutation verbs the coreutils and git issue. They are ordinary instances of
the admission rule, called out here only because the Contract table would
otherwise look frozen at the read-only surface it had before the
git-under-VIVARIUM work.

## Data structures

`struct viv_row` {linux_nr, thyla_nr, nargs} — `nargs` is never used to
copy (the whole six-word vector is copied verbatim, since a Linux caller
may leave unused words as garbage exactly as a native one does); it
records **which words the equivalence claim covers**, and the tests assert
on it.

`struct viv_sock` (32 B, pinned: 16 B until N-2a's recorded remote made it 24,
and the u64 claim epoch, the keyed writers' identity key, made it 32) — fd,
`/net` connection number, the remembered bind, the recorded remote, the epoch,
proto, state. `proto` is knowable only at `socket()` and
never mentioned again, and recovering it later would mean decoding netd's
qid layout — refused, because `/net` is a mount point that need not be
netd. **Remembering it is the whole reason the table exists.** There is
deliberately no `bound` flag: an unbound socket and one bound to
`0.0.0.0:0` are indistinguishable in every path the table feeds.

`struct viv_socktab` / `struct viv_sigtab` — per-Proc, lazily allocated,
CAS-installed, freed at `proc_free` **and nowhere else**, **not**
rfork-inherited. Since NP-5 the socktab also holds `ready[VIV_SOCK_MAX]`, each
row's cached readiness Spoor, beside the rows rather than inside `viv_sock` so
that no snapshot or copy of a row can carry a borrowed pointer; each row owns
one reference, a FREE row's is NULL, rows naming one connection (a socket and
its dups) share one Spoor, and the cache (not the table) is released at exit
(below). Since 17:09Z it also holds `ctl[VIV_SOCK_MAX]`, each socket()-born
row's ctl Spoor as an exact identity, one reference per row (the section of
that date). That sentence was incomplete when written — the table was also
freed at exec, unmentioned — and it became true by the other free site being
*deleted* rather than by the prose being edited (see Concurrency). `viv_sigtab`
is indexed by *note kind*, not by signal number, which is legitimate only
because `viv_signal_owns_note_exclusively` gates every write.

The ABI mirrors are byte-pinned with `_Static_assert` on size and every
offset: `viv_linux_stat` (128), `viv_ksigaction` (32), `viv_linux_siginfo`
(128), `viv_linux_mcontext_head` (296), `viv_linux_ucontext_head` (472),
`viv_sigframe_head` (600), `viv_linux_utsname` (390), `viv_linux_iovec`
(16). The mcontext offset carries its own warning, because it cost a
measurement: `sigcontext.__reserved` is 16-aligned so it begins at **288,
not 280**, and the layout is the *target's* — the same probe compiled with
the host cc gives 2328 where `--target=aarch64-linux-gnu` gives 4384.

## Concurrency

**No lock, and no longer "no mutation".** There is still no lock in this
file and no lock ordering to state, which is the point of the decide/build
split: the part that can race is the shell's, and it lives next door. But
the claim that every function here is *pure* is now false in one place —
`viv_sigtab_reset` mutates a table and carries a release fence. The
narrowing matters because purity was doing argumentative work below.

### The lock-free argument was refuted, and not at the edge it guarded

The recorded argument was a property of the clone row's argument domain
rather than of the tables: the clone decision admits exactly two flag words
by *exact equality*, neither carrying the thread-sharing bit, so a
Linux-phenotype process cannot obtain a peer thread and there is no peer to
race. The caveat attached to it said the argument *"evaporates the moment
the domain admits the thread set"*, and told a future reader to re-derive
it if the domain widened.

**The domain never widened, and the argument was refuted anyway.** The
readers that actually raced were never peer *threads* — they were other
**processes**, reaching in through the note-post path, which takes the
posting process as an explicit parameter and loads the target's table twice
with a bare acquire and no lock: once in the ignore-disposition hook, once
through the live-handler query on the interrupt-terminate arm. So an exec
racing a note post from *any* other process freed the table under a live
reader.

No-thread-sharing was never sufficient. The argument was already
insufficient the day it was written, and its stated trip-wire watches an
axis the defect does not travel on.

Enumerating the readers by *enclosing function* rather than by grep hit
finds **four** lock-free loads in the notes layer, not two: the two
cross-process ones above, plus the Linux delivery path's reset-handler arm
and the return-to-user-mode delivery entry. Both of those are genuinely
same-process, so exec's aloneness (its claim's wait and the swap's re-check,
[[sub-kernel-proc]]) really does cover them and the cross-process count stands
at two.

Stating the total matters more than it looks. A reader who greps finds four
and, handed an enumeration of two or three, cannot tell which of the
unaccounted sites was evaluated and which was missed — and **the one most
easily dropped is the one the original false comment was about**, since the
pre-fix text named the return-to-user-mode delivery entry as the sigtab's
"only reader". That is the shape that gets a closed finding re-opened.

### The same sentence is sound at one site and unsound at another

The delivery entry carries, in capitals, directly above its load:
*widening that domain to admit the thread-sharing flag voids this argument*
— the identical trip-wire as the refuted paragraph, on the identical axis.
**And there it is correct**, because that reader really is the target's own
thread, so peer threads really are the only racers and bounding them really
does the job.

So the generalization is stronger than "an argument can be precise about the
wrong scope":

> **The identical argument is sound at one site and unsound at another, so
> soundness cannot be inherited by copying the sentence — it has to be
> re-derived per reader.** Several copies are not evidence the claim was
> checked several times; they are several chances for one to be wrong, and
> the wrong one is indistinguishable from the right ones.

The prediction that follows — look for *other* sites restating the same
bound — was run, and it found two more, one of them live. The field's own
**declaration site** still carries the refuted sentence verbatim, and its
header records that the same paragraph has already been corrected twice
before (once for a wrong claim, once for a reason that expired while the
claim stayed). The socket table beside it then inherits its safety *by
pointing at that paragraph* — though its conclusion happens to survive for
a different and stronger reason: every one of its readers is same-process
**by construction**, because unlike the note-post path there is no
cross-process entry point to it at all. Task #179.

**The generalizable half:** *a safety argument can be precise about the
wrong scope.* The gate it rests on is real and correctly derived — the
clone domain genuinely does exclude peer threads — but it bounds *threads*
and was used to prove a claim about *processes*. A correct premise, a
correct derivation from it, and a conclusion that does not follow. That is
harder to catch than a wrong premise, because everything checkable checks
out. ([[sub-kernel-death]] records the same shape found independently on
the other side of the same fix, forty lines from a *valid* use of the same
gate.)

### The severity was escalated and then withdrawn, and the reporter was right

Worth recording because the correction runs **downward**, which almost never
gets written down.

The defect arrived from the other track as a **use-after-free read**. Verifying
it locally turned up two writer call sites, and on their strength the severity
was raised to "use-after-free *writes* — heap corruption".

**That escalation was wrong and was withdrawn.** Both writers run on a thread of
the target process, exactly like the two same-process readers, so exec's
aloneness really does exclude them. The reporter's narrower original read
was the correct one, and the ceiling is **a wrong disposition, not corruption**.

Two things generalize. **Finding more call sites is not the same as finding more
exposure** — the count went up and the reachable set did not, because the new
sites sat inside the gate that was already holding. And **a reporter who scoped
their own claim carefully deserves to have that scope tested before it is
widened**, since the widening here came from the verifier, not from the report.

The scope check itself was right to run: the report flagged one reader and said
plainly it had not audited this tree for others. This tree has seven sites.
Checking rather than trusting is what found the four readers enumerated above —
and also what produced the withdrawn escalation. **The same diligence produced
the real finding and the false one.**

### The fix, and why it is written per field

The exec path no longer frees the table; it **zeroes it in place**, so the
allocation lives until reap — the lifetime it had before the free was moved
forward to exec. Every accessor is null-safe, so an all-default table and a
null one answer identically, which is exactly why the free looked harmless.

The reset writes **per field** rather than as a block, and that is measured
rather than stylistic: under the kernel's freestanding, no-builtin build the
compiler cannot form a block store from a byte loop, and a byte loop emits
half-word stores — **torn writes under a lock-free cross-process reader**.
The store width is an ABI property here, not an optimisation detail.

The measured artefact is worth stating exactly, because the reasoning is the
reusable part. The byte loop compiled to an **unroll-by-two emitting 2-byte
stores** — precisely *because* `-ffreestanding -fno-builtin` are what stop the
compiler recognising the loop as a block fill. So each eight-byte handler was
written as **four independent halfword stores**, and a concurrent reader could
observe a handler value **no code ever wrote** — half an old address, half zero
— and pass the validity gate on it.

**The flags that make this a kernel are the flags that make the idiom unsafe.**
A byte loop is a perfectly good block fill in a hosted build, where the compiler
recycles it into one; here it is guaranteed not to be, which inverts the usual
intuition about which spelling is conservative.

A field-wise struct assignment gives paired register stores instead —
single-copy-atomic at the eight-byte granule, which is the granule every
accessor actually reads.

**What it deliberately does NOT promise**: a reader still sees an arbitrary
*mix* of pre- and post-reset entries. That is the POSIX exec-versus-signal race
and is fine, because every entry it sees is one that was genuinely installed or
the default. **The guarantee is per-field integrity, not a snapshot** — and
saying so is the difference between a bounded claim and one a later reader will
over-read into atomicity the code never had.

The memory-safety half is split into its own function so it can be unit
tested, with the exec-alone precondition stated on it.

### The test asserts pointer identity, and that is the only observable

Because the accessors are null-safe, no end-to-end test can distinguish the
fix from the defect: a freed-and-nulled table and a zeroed one behave
identically at every call site. **Behavioural invisibility.** So the
regression asserts that the table pointer is *unchanged* across the reset
(plus that every byte is zero), which looks like testing an implementation
detail and is not — it is testing the only thing that separates the two
states.

## Invariants enforced

- [[inv-i43]] — a phenotype confers ABI *shape*, never authority. Every
  per-number collision paragraph is an instance: what a mis-declared Proc
  reaches is always its own memory and its own descriptors.
- [[inv-i22]] — `vivarium_map_uid` reports PRINCIPAL_SYSTEM as 0 because
  raw pass-through would show `(uid_t)-2`, the historic *nobody*, which
  inverts the fact being asked about. It is safe by construction
  (PRINCIPAL_INVALID and GID_INVALID are both 0, so 0 is not assignable to
  any real principal) and **confers nothing**: every authority decision
  reads the real `principal_id` through perm_check or a CAP_* gate, so a
  container shell that believes it is root attempts privileged operations
  and is refused at the real gates exactly as before.
- [[inv-i12]] — `PROT_EXEC` is refused rather than degraded, as an
  allow-list of two bits rather than "everything except PROT_EXEC"
  (measured: aarch64 musl also defines PROT_BTI/PROT_MTE, and generic musl
  PROT_GROWSDOWN/GROWSUP, none honourable either).
- [[inv-i36]] — the D-3 file-backed mmap arms refuse `PROT_WRITE`, which is what
  keeps "no userspace writable file mapping exists" true on the phenotype path:
  the shared `BURROW_TYPE_FILE` Burrow they ride is demand-paged from the file
  with no write-back, so a writable map would lose or leak the guest's writes
  (and corrupt every other Proc sharing the Image). Read/exec file maps are
  admitted (I-36 generalized to mmap-time); the refusal is by allow-list, not by
  naming `PROT_WRITE`.
- [[inv-i13]] — every struct copied to a guest is zeroed whole before
  fill. The signal frame's 4088 untouched `__reserved` bytes are the
  guest's *own* stack below its own sp, so nothing crosses a boundary.
- [[inv-i19]] — the signal layer is a decode onto notes that already
  exist. `viv_signote_is_deliverable` is measured against `g_known_notes`,
  not assumed: the `snare:*` family is absent because
  `proc_fault_terminate` calls `exits()` directly without `notes_post`, so
  a SIGSEGV handler is refused rather than stored where nothing reads it.

## Error paths

The disposition is itself a decision, and the file distinguishes three:

- **ENOSYS** — the surface is absent. `brk` (no break pointer to move), a
  `munmap` or a fixed `mmap` below the burrow window (a mapping there is not
  the phenotype's to place or unmap; B-1a'), `sigaltstack`,
  `setsockopt`, and `getsockopt` beyond `(SOL_SOCKET, SO_ERROR)` (`/net`
  exposes no option surface; answering "success" to a TCP_NODELAY the stack
  ignores is the silent lie).
- **A reproduced Linux errno** — where our domain *equals* Linux's, an
  out-of-domain value is refused exactly as Linux refuses it. `dup3`'s
  flags word is EINVAL, not ENOSYS, because `ksys_dup3` rejects the same
  set; replacing a specific errno with "this surface is absent" would be
  false.
- **EPERM with one exception** — `setuid`/`setgid`. ENOSYS would be false
  (Thylacine has a full identity model, just not a mutable one), and
  `setuid(getuid())` **succeeds on Linux**, so the identity-preserving
  no-op succeeds and every other call is EPERM. The comparison is made in
  the *guest's* number space, because that is the only value it has been
  shown.

`exceptfds` is the one where declining is load-bearing: native poll has no
POLLPRI, so dropping the bit silently turns a pure-exceptfds wait into an
**infinite block**, and treating it as POLLIN would report ordinary data
as an exception. Both dishonest options are worse than the error.

**pselect6's sets are as long as the caller's table.** `nfds` is clamped to
`handle_table_span`, the numbers that the table has blocks for when the call is made, which is
Linux's `max_fds`: a bit past it names no open file. A Linux program may hold 1024, but one
that held more when it was a native program keeps them across the exec, so the span may pass
an `fd_set`. Then the three sets come from the heap, and a page that cannot be had is ENOMEM,
as in Linux's `core_sys_select`. The kernel reads and writes `vivarium_fdset_bytes(nfds)` bytes
of each set and no more, whichever buffer it uses. The device witness is `viv-pheno-probe`'s
`wide` mode, which joey runs at every boot: a native program holds a file at number 1500, becomes
a Linux program by `execve`, and asks `pselect6` about it.

**pselect6 waits for a bit.** `viv_select_wait` polls, and an fd that answers and sets no bit
leaves the wait (`vivarium_select_drop_answered`): it said `POLLHUP` alone to a writer, and no
hang-up is taken back (ARCH 23.3). The wait goes on for the others, and for what is left of the
time by the clock. Each round drops one fd at least, so there are at most `POLL_MAX_NFDS` of
them, whatever a server answers. The caller's signal mask holds over all rounds. Tests:
`poll.select_waits_past_a_hangup`, and `viv-pheno-probe` L375 and L376.

**A descriptor that cannot be made says why.** `socket`, `accept`, `dup`, `F_DUPFD`, `dup3` and
`pipe2` pass the table's own answer up: EMFILE at the limit, ENOMEM when no page is left for a
block ([[sub-kernel-handle]]). `dup` and `F_DUPFD` look the source up first when the reservation
fails, so a closed fd stays EBADF. `pipe2` keeps ENFILE for the pipe itself.

## Performance

Two linear scans over small constant tables (11 T1 rows, 73 reject rows)
per translated syscall; no allocation, no lock, no memory access outside
the caller's frame. The socktab scan is bounded by `VIV_SOCK_MAX` (64,
chosen to keep the table under a page; exhaustion is EMFILE, not an extinction).

Not a measured hot path. If it becomes one, the T1 table is a candidate
for a direct-indexed array — the numbers are dense enough below 300 —
but that would trade the reject table's explicitness for speed, which is
the wrong trade while the surface is still growing.

## Prosecution

What a change must re-establish:

- **the per-number collision argument, for its own number.** The ceiling
  argument is not transferable; the file says so and a new row below the
  ceiling owes its own paragraph;
- **the fd-freeing obligation, in the arm its refusal structure demands** —
  not by copying whichever site is nearer;
- **that a TIER2 row lands with its shell**, in one commit;
- **purity.** A `_decide` that reads user memory, takes a lock, or touches
  a Proc has moved into the shell's job and taken the shell's hazards with
  it;
- **the lock-free argument for the two per-Proc tables**, which is a
  statement about `vivarium_clone_decide`'s admitted words and must be
  re-derived if those change;
- **allow-lists, not deny-lists**, for every flag word. Measured, aarch64
  defines flags a deny-list silently admits;
- **no reach the native ABI lacks** (I-43). The kill family posts to
  another Proc only through `proc_for_each` + `postnote_walk_cb`, the gate
  before liveness and the post; a tid resolves to its Proc and meets the same
  gate; a `snare:*` death is the caller's own. A new cross-Proc row names the
  native gate it reuses, never a new one;
- **Linux's narrowing, in the shell.** A Tier-2 shell narrows each word its
  Linux prototype declares 32-bit (`kill`'s `pid` and `sig` are `int`): a
  guest may leave the high half unspecified, and Linux ignores it.

The strongest existing evidence is the file's own negative space: the
tests assert the *rejects* as well as the rows, so a row promoted without
its reasoning fails a test rather than passing quietly.

## Seams

- **`dup3` on a socket aliases, it does not share.** The alias rule
  (operator-voted, VIVARIUM 5.5.2) replaced the decline this seam used to
  name: `dup2(sockfd, 0)`, the inetd idiom, works, and the target number gets
  its OWN copy of the source's socktab row (replace-on-claim; a full table is
  EMFILE before any mutation). What Linux has and this does not is one
  shared description: a state mutation through one alias (`connect`, `bind`,
  `listen`, which also swap THAT handle ctl to data) is not seen through
  another (VIVARIUM 5.5.2; section 9 records the faithful resolution).
- **CLONE_THREAD** has a correct target already (SYS_THREAD_SPAWN) and
  should arrive with its own reasoning — and it invalidates the lock-free
  table argument when it does.

## Caveats

- **A guest's own `abort()` reads `SIGABRT` to its parent** (since S-2,
  2026-10-13). musl's `raise(SIGABRT)` is `tkill(gettid(), SIGABRT)`, and a
  self-directed SIGABRT ends the caller with `snare:abort`, as Pouch's
  `abort()` does. Before S-2 the call had no row, `raise` returned, `abort()`
  fell through to `a_crash()`'s NULL store, and the parent read `SIGSEGV`
  (gcpark-b audit F4).
- **The header's opening block describes a system that no longer exists,
  and it is the first thing a reader of this surface sees.** Its "WHAT IS
  DELIBERATELY ABSENT" paragraph states that nothing here is wired into
  `syscall_dispatch`, that nothing can set `Proc.phenotype` to
  PHENO_LINUX, that `PHENO_LINUX` is referenced nowhere outside its own
  enum, and therefore that "the dispatch branch would today be branching
  on a field that is provably always 0". All four are false: `syscall.c`
  branches on the phenotype and calls `viv_linux_dispatch`, the spawn
  thunk assigns PHENO_LINUX from the `SPAWN_PHENO_LINUX` ABI bit, notes.c
  reads the field, and **the same header's own body references
  `viv_linux_dispatch` twice**. V-1b and V-7 both landed. The sharp
  consequence is not untidiness: an auditor reading the top of an
  I-43-bearing file is told the surface is unreachable dead code. Tracked
  as task #163.
- **`VIV_NATIVE_CEILING`'s declaration comment used to repeat the number the
  symbol exists to stop repeating, and went stale seven times.** The constant
  is now **128** (`SYS_ICACHE_SYNC_SPACE`, B-2e2). The remedy was never going to be
  a person remembering: since the 2026-09-17 PCI rewrite the assert is pinned
  to the `SYS__NATIVE_TOP - 1` sentinel, which the compiler recomputes on every
  append, and the declaration comment narrates that drift history instead of a
  number -- so B-1a's append moved the sentinel, the assert failed until the
  constant was bumped with it, and no prose lagged. The `pselect6 72, ppoll 73`
  paragraph is still a two-row sample of a larger set: **forty-three**
  `VIV_LINUX_*` enum values lie below 125. Task #164's substance (the
  self-repeating number) is closed by the sentinel; the sample-size wording is
  what remains of it.
- **A dossier's file-level claims about wiring should be read against
  `syscall.c`, not against this file's prose.** Two of the three
  discrepancies above are of the same kind — a V-2-era snapshot preserved
  in a header whose body moved on — and the pattern is now well enough
  attested here to expect more.
- The `err` local in `vivarium_socket_decide` is assigned, never read, and
  suppressed with `(void)err`. Harmless; noted so a reader does not go
  looking for the path that consumes it.
- **`uname` claims release 4.4.0, and the choice is a real one.** No number
  is honest — ours is a subset of every version's — so the question is
  which direction to be wrong in, and low is safer. 4.4 is the newest
  kernel that promises nothing we lack (it predates statx, io_uring,
  clone3, openat2, faccessat2 and close_range) while clearing glibc's
  3.2 minimum, below which a glibc binary aborts before `main()`. The
  `version` field carries "Thylacine" on purpose, because programs do not
  parse it.

## Provenance
(generated -- incoming `touched` backlinks, newest first; never hand-written)

## Native ceiling 114 (2026-09-17)

The PCI mapping API raises the native ceiling to 114. Linux clock_gettime 113
now overlaps native PCI_MAP_WINDOW, so its old above-ceiling proof no longer
applies. The existing Tier-2 row consumes the Linux syscall and invokes the
CLOCK_GETTIME handler directly. A compile-time equality pin records this specific
collision; all remaining above-ceiling assertions still compile. [[abi-pci-windows]].

## Native ceiling 125 and the mprotect row (2026-09-23, B-1a)

B-1a moved `VIV_NATIVE_CEILING` to 125 (`SYS_BURROW_PROTECT`). The constant is
pinned to `SYS__NATIVE_TOP - 1` by `vivarium.c`'s static assert, so the append
moved the sentinel and the constant with it. Linux `mprotect` (226) is above the
ceiling; its collision argument is discharged by construction.

`{ VIV_LINUX_MPROTECT, VIV_TIER2 }` lands with its shell (the tier-2 rule):
`vivarium_mprotect_decide(addr, len, prot)` judges the prot word ALONE -- an
allow-list of `PROT_READ | PROT_WRITE | PROT_EXEC`, so `PROT_BTI` /
`PROT_MTE` / `PROT_GROWSDOWN` / `PROT_GROWSUP` decline without being
enumerated -- while `addr` / `len` are semantic questions the shell answers
exactly (a zero length succeeds having touched nothing; an unaligned address
is the target's EINVAL). `PROT_EXEC` is INSIDE the domain although it is
always refused: the refusal is the target's stated EACCES ("X is never a
target"), which a guest must see as that errno and not as ENOSYS. The two
prot words agree by `_Static_assert` (`BURROW_PROT_* == VIV_PROT_*` in
`kernel/syscall.c`), which is what lets the shell hand the word through. The
shell is [[sub-kernel-syscall-dispatch]]'s. `vivarium.mprotect_domain` pins the
domain; the two `test_vivarium` asserts that pinned 226 at ENOSYS now expect
TIER2, and the fixed-anon `PROT_NONE` assert that pinned a decline now expects
TRANSLATED -- the old legs were deliberate tripwires for the degradation, and
they fired as designed on the chunk's first boot.

The header's `mprotect` paragraph (the old "ENOSYS; musl tolerates it, glibc
would not") and the 6.21 degradation prose are rewritten; the "WHAT IS
DELIBERATELY ABSENT" block (task #163, the first caveat above) is not.

## B-1a': the fixed arms are window-confined; the munmap row is the range form (2026-09-23)

`fixed_addr_ok` gained the window test (Mechanism, above), and `vivarium.c`
includes `exec.h` for the two bounds. The `VIV_LINUX_MUNMAP` row's shell
([[sub-kernel-syscall-dispatch]]) now returns `sys_munmap_range_for_proc`'s
value as is after Linux's two argument errors: the native core's `-T_E_INVAL`
/ `-T_E_ACCES` / `-T_E_NOMEM` reach the guest as EINVAL / EACCES / ENOMEM, and
a range below the window as ENOSYS -- where the row used to answer ENOSYS for
every refusal including a boundary straddle, which Linux serves and the core
now serves too. The EL0 witnesses in `viv-pheno-probe` (`run_linux`): L21 maps
`MAP_FIXED | MAP_ANON` at `0x1_4000_0000` (a GiB into the window, above
anything the guest has mapped) and L21b writes and reads back through its last
page; L21c asserts its `munmap` answers 0 -- asserted rather than swallowed,
since a fixed mapping that cannot be unmapped is a leak per call; L21d asserts
a fixed request at `0x40000000` answers ENOSYS. The mprotect legs' "never
mapped" range stays `0x50000000` -- a range no leg has ever mapped is the only
honest unmapped. `test_vivarium.c`'s `mmap_fixed_domain` adds the two
below-window declines and its arms-disjoint sweep the in-window page. The
probe itself remains unowned ([[sub-kernel-protect-witness]] Seams).

## The madvise row (2026-09-23, B-1b)

`{ VIV_LINUX_MADVISE, VIV_TIER2 }` (233) lands with its shell, so a Linux
guest's allocator returns memory the way Pouch's and the native one do (ARCH
6.5 "Capacity"; VIVARIUM 6.28). `vivarium_madvise_decide(advice, &kind)` judges
the advice word ALONE, narrowed to 32 bits as the mprotect row's prot is:
`MADV_DONTNEED` (4) and `MADV_FREE` (8) are RELEASE; the twelve pure hints
(NORMAL, RANDOM, SEQUENTIAL, WILLNEED, HUGEPAGE, NOHUGEPAGE, DONTDUMP, DODUMP,
COLD, PAGEOUT, POPULATE_READ, POPULATE_WRITE) are HINT; the fork-semantic
quartet, KSM's pair, REMOVE, the poison testers and any unknown value decline
(the tier's rule: none can be given Linux's meaning here, and a false 0 is a
lie a later fork would expose). The shell ([[sub-kernel-syscall-dispatch]])
keeps Linux's argument order -- the advice first, an unaligned address EINVAL,
a zero length 0 -- and hands a RELEASE to `sys_burrow_decommit_core` (the
-errno form of `SYS_BURROW_DECOMMIT`, which the native 84 flattens to -1): a
hole ENOMEM, a mapping that is not plain anonymous memory of this space EINVAL.
The core is window-confined like the range detach, and the shell refines its
`-T_E_NOSYS` for a range outside the window with `vma_range_is_mapped_in`: an
UNMAPPED range is still ENOMEM (a hole is a hole wherever it lies -- the first
B-1b boot failed pheno-probe L23m, a hole at `0x50000000` answered ENOSYS), a
MAPPED one is ENOSYS with its bytes untouched (a false ENOMEM would tell an
allocator its own `.bss` is unmapped). A HINT is 0 over a mapped range and
ENOMEM over a hole. Three divergences are recorded, not served (holotype F6;
VIVARIUM 6.28): a RELEASE over a private FILE window is EINVAL (Linux drops
the private pages); a range mixing mapped and unmapped parts releases nothing
(Linux releases the mapped parts, then answers ENOMEM); a length past the
window is EINVAL before any hole is looked for (Linux: ENOMEM). I-43 holds: the
row confers no authority the native decommit does not gate. Witnesses: `vivarium.madvise_domain` (the three sets,
the narrowing, a NULL out-parameter declining), the tier asserts at both
sites, `vma.range_is_mapped`, and pheno-probe legs L23j-L23t (a written page
released and re-read zero; a hole ENOMEM for both kinds; DONTFORK ENOSYS; an
unaligned start EINVAL; a zero length 0; the probe's own data page declined
and intact). The sabotage `nodecommit` (the arm answers 0 without the core)
reddens L23l.

**DONTNEED split from FREE (2026-11-14, votes 117 + 119).** Linux's
`MADV_DONTNEED` over `MAP_SHARED` memory drops the caller's view and keeps the
contents; `MADV_FREE` refuses it. So `vivarium_madvise_decide` now answers
`VIV_MADVISE_DONTNEED` for advice 4 and keeps RELEASE for 8, and the shell
hands DONTNEED to `sys_burrow_dontneed_core` (the decommit core's shape checks,
with shared ranges admitted: over a shared mapping it only uninstalls this
space's leaves, releasing no page; [[sub-kernel-burrow]]) and FREE to the
decommit core as before, which refuses a shared range (`EINVAL`).
`vivarium.madvise_domain` expects the two kinds; `shared_anon.dontneed_keeps_contents`
drives both cores and the native call over one shared range.

**POPULATE_WRITE is a commit (2026-12-26, `dec-2026-12-26-heap-commit`).** Advice 23 was a hint and is now
`VIV_MADVISE_POPULATE`, which the shell hands to `sys_burrow_commit_for_proc` ([[sub-kernel-burrow]]). It
differs from Linux in two ways. It is whole or nothing, where Linux may leave a part. And over a mapping that a commit is not
for (a file's, a shared one, one that may not be written) it answers `EINVAL`, which is what a kernel before 5.14
answers to an advice it does not know; a program that asks has to touch the pages itself then.
POPULATE_READ (22) stays a hint.

## Native ceiling 126 (2026-09-24, B-1d)

At that checkpoint `VIV_NATIVE_CEILING` became 126 (`SYS_BURROW_MAP_FILE`), again moved by the
sentinel rather than by hand. No vivarium row lies at 126 or 127, and the
lowest row the ceiling argues for is `restart_syscall` (128), so the move voids
no row's argument. The phenotype's file-backed `mmap` rows and the new native
number now call the same three D-3 cores ([[sub-kernel-syscall-dispatch]]):
each entry decides its own word and hands the cores the same prot encoding, so
the phenotype's deciders did not change.

## Native ceiling 127 (2026-10-07, B-2b)

B-2b moved `VIV_NATIVE_CEILING` to 127 (`SYS_JIT_CREATE_SEALED`) with the
sentinel.
Of the table's 100 Linux numbers none lies between 120 and 127, so the move
voids no row's argument. 127 is the last number below `restart_syscall`
(128), so the next native append (B-2e2's, below) landed on that row and owed
it a per-number collision paragraph, as `pselect6` and `ppoll` have, before the
ceiling could move again. A sealed JIT region is native-only; the phenotype's `PROT_EXEC`
mappings stay readable, because `vma_alloc` promotes EXEC-alone to
`READ | EXEC` everywhere but a code Burrow ([[sub-kernel-vma]]).

## A zero-timeout ppoll is no longer widened (2026-09-28, #98 NP-4c)

`VIV_PPOLL_PROBE_MS` (10 ms) is gone from `vivarium.h`. It was the budget
`viv_poll_translated` gave a guest `ppoll` or `pselect6` whose timeout was 0
when a `/net` socket was in the set: the poll core answered a socket from a
cache that a freshly opened `ready` file did not have yet, so a strict
zero-timeout scan reported a writable socket not ready, and a guest polling
with timeout 0 in a loop made no progress. The core now asks netd for a
snapshot, which netd answers at once ([[sub-kernel-poll]],
[[sub-kernel-ninep-dev9p-poll]]), so the guest's 0 passes through unchanged and
still gets netd's verdict. The cost moved rather than vanished: every pass over
a socket is a netd round trip, timeout 0 included (VIVARIUM.md's DEGRADED row).
The deciders did not change. Two costs stay until NP-5 keeps ready Spoors
outside the guest's fd table: the Twalk+Tlopen+Tclunk each polled socket costs
per call, and the guest fd number each one borrows (V-5d F6). (Both closed by
NP-5, the next section.) The witness is
viv-pheno-probe L113, a ready socket polled at timeout 0.

## The readiness cache, private socket files, and netd's nonblocking mode (2026-09-29, NP-5)

**NP-5, the readiness cache.** `viv_poll_translated` (kernel/syscall.c) no
longer opens `/net/<proto>/N/ready` as a guest fd per socket per call. A
socket's first poll resolves it as a private Spoor (`sys_resolve_kpath_for_proc`,
the resolve half of `sys_open_kpath_for_proc`) and offers it to the row
(`viv_socktab_ready_install`, keyed on fd + epoch like every keyed write; a row
closed, recycled or filled meanwhile refuses, and the Spoor then serves that
call only). Later polls take a new reference from the row
(`viv_socktab_ready_get`). ONE Spoor per connection per table (NP-5 round-1
F1): a row whose connection another row caches -- a `dup` of a polled socket --
shares that Spoor with a reference of its own (`ready_get`'s sibling scan,
`socktab_conn_ready_locked`), and an install for a connection a sibling cached
first is refused and shares instead. Cached per ROW, as first written, one Proc
could hold 64 netd fids by polling a socket's 63 dups, and netd's fid table is
one pool for the whole box ([[sub-netd-server]]); the probe's L299/L300 are
that case. The poll core receives the Spoors pre-resolved
(`sys_poll_for_proc_spoors`, [[sub-kernel-poll]]); `kfds[i].fd` keeps the
guest's own number throughout, and V-5d F1's compaction moves the owned
`ready[]` with `kfds[]`, each reference to its entry's new place. The answers go
back high to low over `orig[]`, the caller's fds: its entries that are not
negative are the compacted ones in order. Above 64 entries the two arrays are the
user pool's, counted on the Proc (`proc_call_alloc`). `vivarium.poll_translated_long_and_short`. A
resolve that fails `T_E_NOMEM` fails the call ENOMEM; any other failure marks
that entry POLLNVAL. A full netd fid table lands in the second arm, because
stalk reports a failed device walk as ENOENT (a queued P3).

**Release.** Every path that clears a row detaches its Spoor under the leaf
spinlock and clunks it after the unlock (a last clunk is a Tclunk): drop (the
close hook), claim's replace-on-claim, an alias onto a cached number, reset
(native exec, and now exit), drop_cloexec (exec-alone, no lock) and free
(`proc_free`). A fork child's rows and a new alias row start uncached (the
alias then shares its source's Spoor on its first poll; a fork child opens its
own, so a socket polled by P Procs holds P readiness fids). The exit
reset (`proc_close_handles_at_exit`, [[sub-kernel-death]]) is load-bearing: fds
close at exit, and a cached ready fid holds netd's slot N (every fid under
`/net/<p>/N/` refs it), so a cache released only at reap kept a forked worker's
accepted connection open to its peer until the parent reaped.

**NP-5b, the private socket files.** The same by-number class lived in four
more arms: `connect` parked the data file on a temporary fd before
`handle_replace`; `accept` opened `listen`, `remote` and `data` as guest fds;
an unconnected UDP `sendto` and `recvmsg` each opened `data` as a transient fd.
Each is now a private Spoor (`viv_sock_resolve`), and its I/O goes through
`spoor_read_on` / `spoor_write_on` (the Spoor halves of `spoor_read_common` /
`spoor_write_common`, so a Spoor no fd names meets the same gates in the same
order) out of a `sys_stage`. accept's
final install answers a full table EMFILE, as Linux does (it was ECONNABORTED).

**NP-5c, the nonblocking mode reaches netd.** Found hunting the hang the NP-5b
probe legs first caused, where a blocking UDP recvmsg with nothing in flight
parked at netd (correct for a blocking socket). `O_NONBLOCK` on a socket set
only the Spoor's CNONBLOCK, which dev9p never reads, and netd parks an empty
`data` read unless its `nonblock` ctl verb has been written (#52). recvmsg's
N-1b mapping, 0 bytes -> EAGAIN on a nonblocking socket, rested on the pre-#52
premise that netd answered 0 on an empty socket; 0 is only end of stream, so a
closed peer read as EAGAIN while an empty socket blocked. Now `socket()`'s
SOCK_NONBLOCK and `F_SETFL` write the verb through a private ctl Spoor
(`viv_sock_sync_nonblock`). The verb carries the flag as read back after each
write lands and repeats while a peer thread moved it, so the Spoor's bit and
netd's mode agree once the setters stop, with no lock held across the RPC. A
failed verb puts the bit back (`F_SETFL`) or unwinds the socket (`socket()`),
answering ENOMEM for a shortage and EIO otherwise. recvmsg returns 0 for 0 bytes
whatever the mode. A nonblocking `connect` or `accept` still blocks (VIVARIUM.md
ceilings; queued).

**Witnesses.** Unit: `vivarium.socktab_ready_cache` (since round 1 also the
per-connection sharing: a dup's row shares, a racing install is refused and
shares, another n or the other protocol does not, a drop keeps the Spoor for the
rows left), `vivarium.socktab_ready_release_paths` and
`poll.pre_resolved_spoor`, each run red under its own sabotage. On device,
viv-pheno-probe's Linux run: L297/L298 (a socket behind a caller-disabled entry
waits, and answers at its own index), L299/L300 (a listener's 62 dups polled at
once all report POLLIN -- one readiness fid, where one per row overflows netd's
table and returns POLLNVAL); L278-L285
(while a peer thread blocks in ppoll, the lowest free fd stays free and a dup3
onto it survives the poll's end); L286-L290 (a nonblocking socket at end of
stream reads 0, and an empty one answers EAGAIN, whether born nonblocking or
made so by F_SETFL); L291-L296 (a peer thread takes the lowest free number over
and over while this thread sends, receives, sets the mode and dials, and every
copy lands on the same number).

## Only signal(7)'s slow calls are note-interruptible (2026-09-29)

`viv_linux_dispatch` now decides, once per call and from the Linux number
before it is renumbered, whether a caught note may interrupt it, and stores the
answer in the thread's `note_interruptible` ([[sub-kernel-notes]]).
`vivarium_intr_class` is the pure half, a switch beside the tables: accept,
accept4, connect, recvfrom, recvmsg, sendto, sendmsg, wait4, ppoll, pselect6,
futex, rt_sigsuspend and rt_sigtimedwait always; fcntl only for F_SETLKW and
F_OFD_SETLKW; read, readv, write, writev, pread64, pwrite64 and ioctl only on a
slow file; everything else never. A row added later defaults to never, so the
failure is a handler that runs late, never a spurious `EINTR`.
`viv_fd_is_slow` is the dispatcher's half: a socktab row is slow; any other file
is slow when its Dev's stat type is `S_IFIFO` or `S_IFCHR`, unless the Dev says
that its bytes are stored or made up (`Dev.stored`, asked first): such a file never
keeps a reader waiting and costs no stat. The answer is cached
per open file in two Spoor flag bits (`CSLOWKNOWN`, `CSLOW`,
[[sub-kernel-spoor]]), so a 9P file costs at most one Tgetattr per open file. A failed
stat answers "not slow" and is not cached, so a stat that a group exit cut short
cannot pin a fork-shared pts as uninterruptible. Before this every 9P-backed call
was interruptible, and NP-5's SMP gate caught `socket()` failing with `EINTR`
(3 boots in 50). Witnesses: the kernel tests `vivarium.intr_class` and
`vivarium.fd_is_slow_cached` (with a Dev whose files are stored and whose stat is
never asked), and viv-pheno-probe L301-L310 -- a socket read
that must return `EINTR` (the positive control, L305) and a loop of socket,
openat, read and newfstatat calls that must not while children exit on a
stagger (L309a-d). L305's interrupt is a child's exit, so it also rests on the
caught-note wake at the `child_exit` post ([[sub-kernel-death]]); without that
wake the read was interrupted only when unrelated traffic woke it, and L305
failed about half its boots. Pre-existing and owned: an EINTR'd 9P op still
discards a late original reply, where flush(5) says it must be honoured -- a
fix for the 9P client's abandon path
([[dec-2026-09-29-caught-signal-slow-calls]]).

Since 2026-10-12 a process-directed caught signal goes to one thread: the
posting thread, then main, then any running thread, and only then a sleeper in
an interruptible wait, main first ([[dec-2026-10-12-note-target]],
[[sub-kernel-notes]]). Linux also picks one thread, but its `complete_signal`
takes the target (main, for `kill`) whenever it can take the signal, so a
sleeping main is woken even while a worker runs; here a running thread is
preferred. Before, the walk woke
every sleeper and the first to claim unwound, so a child's `SIGCHLD` ended a
worker's `ppoll` with `EINTR` while main was running (L285). viv-pheno-probe
L331-L333 pin it: main spins with no syscall while a peer polls, and the
handler must run on main, at an IRQ return, with the poll undisturbed. L285's
retry stays, since POSIX lets any thread take the signal.

The socket calls keep Linux's shape at the boundary: a signal interrupts the
call's wait and nothing else. `accept`'s wait is netd's held `listen` open. Once
it returns, the connection is the guest's, and `viv_wait_is_over` clears the flag
so the reads and the `data` open that follow cannot hang it up. `connect`'s wait
is TCP's handshake, the held `data` open. `viv_sock_connect_dial` holds the note
off across the dial verb (`viv_note_hold`), because a `Twrite` abandoned for a
note may already have dialed, and gives it back for the `data` open only for TCP;
a UDP connect never waits. An interrupted handshake returns `-T_E_INTR` and
leaves the row `VIV_SOCK_CONNECTING`: `viv_socktab_begin_connect` recorded the
dialed peer when netd accepted the verb, so a retry waits on the dial already
made instead of writing the verb again, which netd refuses for a slot that has
dialed. The retry's own address is ignored, as Linux ignores it in
`SS_CONNECTING`. A failed `data` open resets the row to `FRESH`
(`viv_socktab_abort_connect`) and reports netd's verdict -- `ETIMEDOUT` for a
timed-out dial, `ECONNREFUSED` for the rest. A datagram `sendto` with an address
is one write of the datagram with its address header in front
(`vivarium_dgram_header_put`, NET-DESIGN 3.5) on a transient data fid, so one
socket talks to two name servers without either's answers being lost;
`recvmsg` takes the sender from the same header (`_get`). A `CONNECTING` row refuses a `sendto` with an address (`EISCONN`).
Witnesses: the `vivsock.*` kernel tests (`kernel/test/test_viv_sock.c`) drive the
real shells through dev9p and stalk against a loopback `/net` whose responder
records the caller's flag at each 9P op and fails a `data` open with a chosen
errno; `vivarium.socktab_connecting` pins the two row writers.

**An interrupted connect finishes on the socket's next use (2026-09-30).** POSIX
has a connection a signal interrupted "established asynchronously", so a guest
may poll for it and then use the socket without calling `connect()` again --
CPython does exactly that after `EINTR` (PEP 475). Linux's send and recv wait for
the handshake before they move data (`sk_stream_wait_connect`). So every call
that uses a `CONNECTING` socket finishes the connect first:
`viv_sock_finish_connect` runs the dial's wait half (the `data` open, the swap
onto data, `CONNECTED`), interruptible exactly when the calling call is, and
gives the call its flag back afterwards for the call's own wait. The send and
recv shells (`sendto`, `recvfrom`, `recvmsg`) call it after their row check.
`read`, `write`, their vector forms and the positioned pair reach whatever file
the fd names, which for a `CONNECTING` socket is still `ctl`, so
`viv_linux_dispatch` finishes the connect on their fd before it renumbers them
(`viv_sock_finish_before_io`, [[sub-kernel-syscall-dispatch]]); Linux answers
`ESPIPE` for positioned I/O on any socket, which waits on `T_E_SPIPE` being
registered (ERRORS.md ER-3's residual). `getsockopt(SO_ERROR)` must never block,
so on a `CONNECTING` row it reads netd's `status` file first -- through a private
Spoor (`viv_kpath_read`: the resolve core and `spoor_read_on` above, as every
/net file since NP-5b), never a descriptor of the guest's, because a full table
would otherwise read as a handshake in flight and a peer thread could see the
transient fd: `Syn-Sent` or
`Syn-Received`, or a file that cannot be read, is a handshake in flight and
answers 0, as Linux does while a connect is in progress; any other state means
the dial has resolved, the `data` open answers at once, and finishing the connect
turns a failed dial into the `ECONNREFUSED` or `ETIMEDOUT` a poll-then-`SO_ERROR`
caller must see. Before this arc a signal in the handshake laundered into
`ECONNREFUSED`, so the `CONNECTING` state -- and every way of using it but a
`connect()` retry or a poll -- is new with it. Witnesses:
`vivsock.send_recv_finish_connect`, `vivsock.read_write_finish_connect` and
`vivsock.positioned_io_finishes_connect` (through `viv_linux_dispatch` itself),
`vivsock.so_error_reports_the_dial` and `vivsock.so_error_needs_no_descriptor`
(the descriptor table filled to its ceiling). Owned and
open: a second thread connecting the same socket reads `ECONNREFUSED` where Linux
waits; `connect(AF_UNSPEC)` is unserved in every state; and `read` or `write` on a
socket that never connected still reaches `ctl`, where Linux says `ENOTCONN` or
`EPIPE`.

## The listed calls' own waits end for a caught note (2026-10-05)

`note_interruptible` is necessary, not sufficient: the kernel wait a listed call
blocks in must opt in too, and until [[chg-2026-10-05-signal7-list]] only the
two 9P waits did. A Linux `read` or `write` on a pipe or the console, `ppoll`,
`pselect6`, `pause()` (musl's `ppoll(NULL, 0, NULL, NULL)`), `wait4` and a
`FUTEX_WAIT` all rode a caught note out, so a `SIGCHLD` or `SIGALRM` handler ran
only when the call returned on its own, and `pause()` never returned for one.
Each of those waits now opts in ([[sub-kernel-notes]] lists them) and returns
`-EINTR` with nothing consumed; a pipe or console write that moved bytes returns
its count. `viv_wait4` maps `WAIT_PID_NOTEINTR` before its `ECHILD` line
([[sub-kernel-syscall-dispatch]]); the futex's `TORPOR_ERR_EINTR` is already
`-EINTR` numerically. Since item 11c (vote 19) the kernel restarts what signal(7)
restarts under `SA_RESTART`: `vivarium_call_restartable` is the positive list, and the
machinery is [[sub-kernel-notes]]'s. That closed the DEGRADED row of 6.22.

Witnesses: viv-pheno-probe L311-L318, which run under the counting `SIGCHLD`
handler L301-L310 installed (no `SA_RESTART`), block in each listed call -- a
pipe read, a write into a full pipe, `ppoll` with no fds and with one,
`pselect6`, `wait4` by pid, `FUTEX_WAIT` -- while a child exits mid-wait, and
require `EINTR` with the handler run. Every wait is bounded (its own timeout, or
a rescuer child that ends it after 10 s), so a kernel that rides the signal out
fails the leg instead of hanging the probe, and the legs report together
(`L31a`..`L31g`, each with a class letter for what came back). On the pre-change
kernel all seven fail. The same handler now interrupts the probe's own blocking
`wait4` calls when ANOTHER child exits first, which is Linux's behaviour too, so
every one of them goes through `wait4_r`, a bounded retry on `EINTR`; a probe
that called `wait4` once would read a sibling's exit as a failure of the leg.

## The sleep rows (2026-10-05, VIVARIUM 6.29)

`{ VIV_LINUX_NANOSLEEP, VIV_TIER2 }` (101) and `{ VIV_LINUX_CLOCK_NANOSLEEP,
VIV_TIER2 }` (115) land with their shells ([[sub-kernel-syscall-dispatch]]).
Until them both numbers FORWARDed to ENOSYS, and musl's `sleep()`, `usleep()`
and `nanosleep()` -- all three reach 101 on aarch64, and none checks the error
-- returned at once: `busybox sleep 1` did not sleep. Both numbers are below the
native ceiling (101 is `SYS_JIT_CREATE`, 115 `SYS_PCI_IRQ_CREATE`), so
`vivarium.h` carries their per-number collision paragraph.

The pure half. `vivarium_clock_nanosleep_decide(clk, flags, &clk_out, &abs)`
judges the clock in Linux's order: EINVAL for a clock
`vivarium_clock_gettime_map` refuses -- derived from that map, so the two calls
cannot disagree about which clocks exist -- and EOPNOTSUPP for MONOTONIC_RAW and
both COARSE clocks, which Linux reads but keeps no sleep for. Only
`TIMER_ABSTIME` is read from `flags`. The gettime map now reads the clock id's
low 32 bits (`clockid_t` is an int, and Linux reads it so), and the sleep's
decide inherits that. `vivarium_sleep_req_ns` is Linux's `timespec64_valid`
plus a length that saturates rather than wraps short.
`vivarium_sleep_verdict(ts, deadline, now, &rem)` is the deadline rule: the
clock first -- once `now` has reached the deadline the answer is 0, whatever
ended the wait -- then tsleep's outcome: a caught note before the deadline is
EINTR with what was left, and so is a death: its terminate latch can be revoked
before the thread's tail (a peer installs a handler or ignores the note), and a
thread that survives must not read a short sleep as a full one. Anything else
sleeps again. It is pure so
that the race a running kernel cannot be made to hit on demand, a note that
lands after the deadline and before the sleeper runs, is decided where a unit
test reaches it.

`vivarium_clock_sleep(wall, abstime, req_ns, &rem)` is the sleep, on the
calling thread -- the one entry in this file that sleeps. A relative sleep
counts on the monotonic clock whatever its clock: tsleep with a condition that
is never true, toward now plus the request. A deadline already past returns 0
before any wait, even with a note pending -- the opposite of
`sys_poll_sleep_for`, which `ppoll` with no fds reaches and which answers a
pending note with EINTR -- and a deadline of 0, tsleep's no-deadline sentinel,
never reaches tsleep. Every 0 for a deadline is the clock's verdict after the
wait, not tsleep's TIMEDOUT, because tsleep rounds the deadline down to a
counter value. An absolute sleep on `CLOCK_REALTIME` hooks the wall clock's
step list ([[sub-kernel-timer]]) before it reads the offset, sleeps toward the
derived monotonic deadline or a step (the condition is the hook's `ready`),
unhooks, and asks the verdict on the wall clock; a step wakes it to derive
again, so a step past the instant ends the sleep and a step back lengthens it.
Both rows join `vivarium_intr_class`'s ALWAYS arm. signal(7) lists the sleep
interfaces among the calls never restarted, so `vivarium_call_restartable` leaves
them out.

Witnesses: `vivarium.nanosleep_domain` (the clock verdicts against the gettime
map over 21 ids, the narrowing on both maps, the flag, the request's validity
and saturation, the verdict for every outcome), the tier asserts and
`vivarium.intr_class`, `clock.nanosleep_caught_note` (EINTR with the time left;
the native control rides the note out; a zero sleep with a note pending is 0;
an absolute deadline of 0 is not slept on), `clock.nanosleep_wall_step` (a step
past the instant ends the sleep, a step back does not, a relative sleep ignores
both), and viv-pheno-probe L319-L328, which report together: on a kernel
without the rows every leg reads ENOSYS.

## Native ceiling 128 (2026-10-13)

B-2e2 appends `SYS_ICACHE_SYNC_SPACE` at 128, the number Linux arm64 gives
`restart_syscall`, so that row's collision check leaves the ceiling argument:
`vivarium.c` now asserts `VIV_LINUX_RESTART_SYSCALL == SYS_ICACHE_SYNC_SPACE`
with the per-number paragraph, and the signal family's ceiling assert moves to
`kill` (129), its lowest number still above the ceiling. The argument:
`viv_linux_dispatch` consumes every phenotyped number that is not TRANSLATED
before the native switch, and 128's row is `VIV_ENOSYS`, so a Linux Proc never
reaches the sync; a native program mis-declared as Linux loses the sync, which
takes no argument and grants nothing. The row stays even though FORWARD would
also answer `ENOSYS`, because the per-number argument names it. An unlanded
peer branch numbers calls 127-131 and renumbers on its next merge (handoff 048;
operator vote 6 makes Linux kill/tkill/tgkill Tier-2 rows later, so an assert
pinning those rows' kind to ENOSYS would go stale).

## SIGUSR1 and SIGUSR2 get notes (2026-11-02)

`SIGUSR1` maps to `usr1` and `SIGUSR2` to `usr2` (`VIV_SIGNOTE_USR1`, `VIV_SIGNOTE_USR2`,
bits 8 and 9 in the guest's sigset conversions), each its own disposition and its own
default terminate, and both are in `vivarium_kill_decide`'s POST set. The enum values are
appended, so every earlier row keeps its number and `VIV_SIGNOTE_USR2` is the table's last
entry. SIGALRM is the example of a signal with no note: the deliberate refusal of SIGUSR1
and SIGUSR2 this page used to name is gone.

Since 2026-12-25 one row stands behind it, `VIV_SIGNOTE_THREADINT`, which is no signal's
(`viv_signal_note` never answers it, `viv_signote_to_signal` answers 0). The table is where
`SYS_NOTE_DISPOSE` keeps a native Proc's dispositions, and `threadint` is one of them
(operator vote 227, [[sub-kernel-notes]]).

## SIGTERM and SIGABRT get notes; the kill family (2026-10-13, S-2)

`SIGTERM` maps to `term` (`VIV_SIGNOTE_TERM`, bit 7 in the guest's sigset
conversions) since the note exists ([[dec-2026-10-13-term-note]]); V-6b had
evicted it from `interrupt` because one note cannot carry two dispositions,
and with its own note `sigaction(SIGTERM, ...)` is translated like any other
and `sigaction(SIGINT, SIG_IGN)` leaves it alone. `SIGABRT` maps to
`snare:abort` (`VIV_SIGNOTE_SNARE_ABORT`), translated at `SIG_DFL` only: a
`snare:*` death is never queued, so an ignore or a handler is forwarded and
refused. Both enum values were inserted mid-list; `TTY_CONT` stayed last, so
the count assertions held.

`kill` (129), `tkill` (130) and `tgkill` (131) are Tier-2 rows with one shell,
`viv_kill` ([[sub-kernel-syscall-dispatch]]), over a pure decision here:
`vivarium_kill_decide(sig, &name)` answers PROBE (signal 0), POST (a signal
whose note any program may post: `interrupt`, `term`, `usr1`, `usr2`, `kill`,
`pipe`, `child_exit`), SELF_DEATH (a signal a `snare:*` death carries: SIGABRT,
SIGSEGV, SIGBUS, SIGILL, SIGFPE, through `viv_signote_snare_death`) or REFUSE
(past `_NSIG`, a signal no note carries, a `tty:*` signal, which the line
discipline alone posts). The shell answers REFUSE with `EINVAL` before
anything else, then resolves the target: pid 0 is the caller, as
`SYS_POSTNOTE`'s sentinel makes it for Pouch; a negative pid is `EPERM`,
because the gate admits one Proc at a time and a group target would widen it;
a tid resolves to the Proc holding it. The caller's own Proc takes a post
through `postnote_self`, a probe as 0, and a SELF_DEATH through
`proc_fault_terminate` -- the death Pouch's `abort()` reaches by `brk`. Any
other Proc goes through `SYS_POSTNOTE`'s parent-gated walk, and a SELF_DEATH
aimed at it is `EINVAL`: a `snare:*` death is the kernel's to cause. So a
guest reaches exactly the Procs a Pouch program's `kill` reaches -- itself and
its own children, a dead one answering 0 until it is reaped -- and no third
gate exists ([[inv-i43]]: the phenotype
confers shape, never authority; [[dec-2026-10-13-phenotype-kill-family]]).
Generalizing the vote's SIGABRT to all five fault signals is this chunk's
call, stated in VIVARIUM 6.22: each is a death the caller could already reach
by faulting. Since S-3 (2026-10-14) the walk records the gate's refusal as the
native `EACCES`, which `viv_kill` turns back into Linux's `EPERM`, and the
native `SYS_POSTNOTE` self arm accepts the same five snares
([[dec-2026-10-14-self-death-snare]]), so the set lives in one table.

Tests: `vivarium.kill_decide` (the table), `notes.kill_family_gate` (the real
shell with an explicit caller: self, a child, a non-child, a missing pid, a
group, a dead child, the tid forms, the refusals), and `viv-pheno-probe` L334-L338 on the device
(a child's `tkill(gettid(), SIGABRT)` reads `SIGABRT`; a child killed with
`SIGTERM` reads `SIGTERM`; the probe's parent is `EPERM`; the refusals by
shape; a `SIGTERM` handler runs once per call while `SIGINT` is ignored).
## Linux's narrow words stay in the phenotype (2026-10-13, vote 8)

A Linux guest may leave junk in the high half of a word its prototype declares
`int` or `unsigned int`: AAPCS64 leaves those bits unspecified and Linux's
`SYSCALL_DEFINE` narrows them by construction. Since operator vote 8 the native
handlers refuse a word that does not fit (ERRORS.md principle 6,
[[sub-kernel-syscall-abi]]), so the phenotype narrows first and the truncation
stays Linux's. `struct viv_row` gains two masks, `u32_words` and `s32_words`
(bit n = word n), zero when a row omits them; `vivarium_translate` cuts a
`u32` word to its low half and sign-extends an `s32` word from it, and copies
every other word whole. The filled rows are read, write, close, pread64 and
pwrite64 (`unsigned int fd`), lseek (fd and `unsigned int whence`), and
getpgid and getsid (`pid_t`). exit_group stays whole: the native handler keeps
only the status byte. The T2 shells narrow their own words by their own
prototype: fsync and fdatasync, fstat and both mmap file arms pass the fd as
`unsigned int` (mmap reads it through `fget(unsigned int)`), getrandom drops
the high half of `unsigned int flags`, and readlinkat reads `int bufsiz`,
refusing a value that is not positive before the path, as Linux does. Until
then readlinkat passed bufsiz whole, so a negative bufsiz, or junk over a
positive one, copied the whole link target into a buffer the guest had sized
by the low half: an overrun inside the guest (the copy-out is still validated,
so no kernel memory was reached). getrandom's shell answered EAGAIN for a high
half Linux drops. Tests: `vivarium.t1_narrows_linux_widths` (every row's
words against Linux's prototypes; a `_Static_assert` on the table's row count
beside `VIV_T1_COUNT` makes a new row join the test's list) and
`vivarium.t2_shells_narrow_linux_widths` (readlinkat's bufsiz, getrandom's
flags).

**Width audit round 1 append (2026-10-14).** The narrowing is now pinned to
the table's derived count (`vivarium_t1_count_for_test`; the literal
`_Static_assert` is gone), and exit_group's row narrows its `int` status
(`s32_words` 0x1). Four more T2 shells hand Linux's fd to a native handler and
now narrow it first: readv and writev (`fdget_pos(unsigned int)`), sendto and
recvfrom (`int fd`). `viv_sock_row` and fcntl compare a Linux fd by its low
half. The dispatch reads x8 by its low 32 bits, as Linux's `int scno` does,
and a renumbered (T1) call returns the guest's x1-x5 and x8 untouched: the
renumber writes the native number and the narrowed words into the frame for
the native switch (`syscall_native_switch`, split out of
`syscall_dispatch_body`), and Linux hands back every register but x0, which
musl's asm relies on. Before, a guest that reused x8 after getpid issued 72,
Linux's pselect6. Tests: `vivarium.t1_keeps_guest_registers` (a child Proc
turned Linux guest, through the real dispatch) and writev/readv legs in
`vivarium.t2_shells_narrow_linux_widths`. sendto/recvfrom have no runtime leg:
no socket test drives either call.

**Width audit round 2 append (2026-10-14).** The guest's x1-x5 and x8 go back
when the native handler returns, not before: a debugger reading a Linux
guest's registers while that thread is stopped inside a T1 call (blocked in
read, say) sees the native number in x8 and the narrowed words in x1-x5. Every
return to EL0 sees the guest's own.

## Every phenotype unwind returns a reservation (2026-10-14, vote 10)

The T2 shells that could fail after their descriptor existed now reserve the
number first ([[sub-kernel-handle]]).
- **socket**: reserve, the private /net open, N read off the Spoor
  (`spoor_read_on`), the FRESH row on the reserved number, the nonblock bit
  and the netd verb on the Spoor, then install with SOCK_CLOEXEC in the same
  hold. `viv_sock_sync_nonblock_fd` is gone.
- **accept**: reserves before it blocks (Linux's order), so a full table
  never hangs up on a connected peer. It claims the CONNECTED row and copies
  out the peer address before the install. A fault drops the row keyed on its
  own number, returns the number, and clunks the data Spoor, which frees M.
- **dup and F_DUPFD**: reserve, copy the alias row onto the number, then
  `handle_dup_into_reserved`. A refused dup drops that row and returns the
  number.
- **pipe2**: copies the two numbers out between the reservation and the
  install. A full table answers EMFILE, a pipe that cannot be made ENFILE,
  Linux's own answer (`vivarium.pipe2_full_table_and_failed_pipe_answer_apart`).
- **openat** (both arms): installs close-on-exec in the install's hold, and
  checks O_DIRECTORY before any install.
- **mkdirat and fchmodat**: never take a descriptor. fchmodat's old shape
  looked its number up a second time for the wstat, so a peer that closed and
  reused the number in between would have had its own file's mode changed.
- **dup3** answers EBUSY onto a reserved number.
- **connect** takes the socket's ctl Spoor once, before it sleeps. The dial is
  written to it and its O_NONBLOCK bit is copied onto the private data Spoor,
  and `handle_replace_hooked` swaps only while the number still names that ctl. Before,
  the dial was written by number, the swap took whatever Spoor the number named
  once the TCP handshake ended, and the bit was set by number afterwards. A
  peer that closed the socket during the handshake and opened its own file at
  the number lost that file to the connection. Now connect answers EIO and the
  file stays. The witness is `vivsock.connect_keeps_a_reused_number`, whose /net
  stub stages the peer's close and reuse inside the data open.
- **close()**: its hook now calls `viv_socktab_drop_closing`, which keeps the
  row while the number is reserved: that row is the reserving call's own, and
  the close answers EBADF. The drop runs inside the handle-table hold that
  answers the question (`handle_locked_unless_reserved`), so no call can
  reserve the number between the answer and the drop. The socket-table lock
  nests inside that hold, as the fork snapshot nests it; the first version
  nested them the other way, a deadlock against a concurrent fork (audit r1
  F1). The socket-table lock is now a marked leaf (`socktab_lock`), and a
  handle-table acquire under it extincts. The witness is
  `vivarium.close_keeps_a_reserved_row`, through the real dispatcher.
  `vivarium.unwinds_publish_nothing` drives each failure past a reservation.
- **The socket arms** (`viv_sock_row`: bind, listen, accept, connect,
  getsockopt, sendto, recvfrom, recvmsg) ask the slot before the row. socket()
  and accept() claim their row while the number is still reserved, so a peer's
  bind on that number found a FRESH row and succeeded where Linux answers
  EBADF. The witness is the bind leg of `vivarium.close_keeps_a_reserved_row`,
  whose control is a live slot carrying the same row: it reaches bind's address
  copy (EFAULT for a NULL address), the one gate past the row and its state.

## The verb arms write only to the socket's own ctl (2026-10-19, 17:09Z)

**The window.** connect's dial and listen's announce each write netd a ctl verb,
and the connectionless datagram sendto needs the same ctl for its hold on
connection N (until B-3k it wrote a verb too, a `connect` per datagram). Each found the socket's
row by fd number and then reached the fd's Spoor by number in a second lookup.
`dup3` installs the new object before it drops the old row (the alias rule's
order, operator-voted), so a peer thread's `dup3(file, sockfd)` between the two
lookups left the socket's row over a slot that held the guest's file: the verb
was written into the file, and connect's ctl-keyed `handle_replace` could swap
the file out for a connection. The vote-10 pin-once defended only connect's
later sleep, not this first window.

**The identity.** `struct viv_socktab` gains `ctl[VIV_SOCK_MAX]`, parallel to
`ready[]` and kept out of `viv_sock` for the same reason: a row is snapshotted
and copied by value, and a copy must not carry a borrowed pointer. `ctl[i]` is
the ctl Spoor a socket()-born row was claimed with (`viv_socktab_claim`'s
`ctl` argument; accept passes NULL), one reference the row owns. It is NULL for
an accepted row (born CONNECTED: its fd is data), from connect's CONNECTED
commit on, and in a FREE slot. The reference is what makes the check exact:
while the row lives the Spoor cannot be freed, so no other object can appear at
its address. Rejected, each measured: a qid in the row (row 126 forbids
decoding netd's qid layout, and netd's ctl qid carries no generation), a bare
pointer (an ABA inside a dup3 window), a handle-slot generation (`struct
Handle` has none), `Spoor->path` (I-33), and reordering dup3's drop
(operator-voted).

**The check.** `viv_sock_pin_ctl` ([[sub-kernel-syscall-dispatch]]) pins the
fd with the right the write needs and asks `viv_socktab_ctl_is` -- under the
lock: the row is present, its epoch is the arm's snapshot, and `ctl[i]` is the
pinned Spoor -- before anything is written. A refusal answers what the number
earns now: EBADF if it is closed, ENOTSOCK if it is anything else. The one
exception is a row that is still the same socket and went CONNECTED meanwhile
(a peer thread's connect swapped the fd onto data): the arm answers as the
connected socket does -- connect EISCONN (0 for a CONNECTING snapshot, whose
wait is over), listen EINVAL, the datagram sendto EISCONN, the errnos
`vivarium_listen_decide` and `vivarium_sendto_decide` give a CONNECTED row.

**Lifecycle.** NP-5's release rule applies verbatim: every clear detaches
ready AND ctl under the lock and clunks both after the unlock
(`socktab_clear_slot` returns a `struct socktab_detached`, `socktab_release`
clunks it) -- replace-on-claim, drop, drop_closing, reset, the fork filter, an
alias onto an occupied number, and drop_cloexec; `viv_socktab_free` clunks both
directly. Unlike ready[], which is a cache and starts empty in a fork child or
an alias, ctl[] is identity: the fork snapshot (inside the hooked copy's hold)
and the alias COPY it with a reference of their own. The copied fd holds the
same Spoor, so the copied row and its fd agree as the source's did.

**The connected commit.** The check needs connect's swap and its CONNECTED
transition to be one step to a reader of both. As two holds, a peer pinning
just after the swap would see the fd on data while the row still read
CONNECTING, and refuse its legitimate verb ENOTSOCK.
`viv_socktab_connected_locked` records the peer, marks the row CONNECTED and
detaches its ctl (handed back for the caller to release), and connect runs it
inside the swap's own handle-table hold (`handle_replace_hooked`,
[[sub-kernel-handle]]): handle -> socktab, the order the fork snapshot and the
close hook take. The detach keeps netd at one fid per connection once the fd is
data. The commit lands on the row connect snapshotted (its epoch) or on a row a
peer re-made meanwhile with the same ctl identity: a dup of the socket dup3'd
back onto the number leaves the number's slot on ctl, so connect's swap goes
through, and the re-made row (a fresh epoch) is the same socket. Keyed on the
epoch alone, as first written, that row stayed CONNECTING over a data fd and
the number answered ENOTSOCK to every later use (audit r1 F1;
`vivsock.connect_commits_a_realiased_row`). `record_remote` lost its
`also_connect` flag; the datagram sendto is its only caller. A refused swap whose same-epoch row is now CONNECTED returns 0:
two threads can finish one interrupted connect (a read on the CONNECTING fd
while connect() is retried), and the loser's refusal used to answer EIO.

**Witnesses.** `vivsock.ctl_verbs_need_their_ctl` holds each arm's number at
dup3's window (the slot swapped to a writable /net file, the row untouched) and
requires ENOTSOCK with no byte written to the file, no verb to any ctl, no data
file opened and the file left at the number -- beside the control one variable
away: the same arms on unraced sockets write their verbs to ctl, a
socket()-made row holds ctl with a reference of its own, a connect gives it
up and releases the ctl fid, and the datagram sendto writes no verb but one
marked write of header and datagram. `vivsock.ctl_verbs_meet_a_racing_peer` runs a peer
thread's connect or close between the row read and the pin (a KERNEL_TESTS hook
at the top of `viv_sock_pin_ctl`) and derives the expected errnos from the
decides. `vivsock.ctl_identity_travels_with_the_fd` drives dup and fork with
exact reference counts, `vivsock.connect_finished_by_a_peer` stages the double
finish, and `vivsock.connect_commits_a_realiased_row` the re-made row. Each went
RED under its sabotage (work/oct19-1709z/mutate.py M1-M11). One property has no unit form: that the commit stays inside the swap's
hold needs an SMP interleaving, so it rests on the audit's reading.

The arms that open a /net file by path from the row's N (accept's listen walk,
recvmsg's data open) still trust the row; for them the socktab holotype's F2
gap stands (VIVARIUM.md 5.5.2), closed only by the socket object.


## fchmodat answers the wstat's errno; pipe2's collision proof re-read (2026-10-22, G12)

`fchmodat` (53) opens the path `O_PATH` and changes the mode through
`sys_wstat_for_proc`, which since [[dec-2026-10-22-wstat-times]] answers an
errno per refusal instead of a flat -1. The row turns the inner's EACCES,
the ownership denial, into Linux's -EPERM (a Linux caller reads -1 as
EPERM; only the Pouch seam reserves it) and passes every other refusal
as it is, so a server's ENOSPC or EROFS now reaches the program where every
refusal used to read EPERM. utimensat (88) is served the same way (above).

The pipe2 (59) paragraph in `vivarium.h` proves a mis-declared native
SYS_WSTAT call cannot pass pipe2's flag check: every legal wstat mask is
now in [1, 0x1BF] (bits 0-5 and 7-8, `T_WSTAT_VALID`), and pipe2's domain is
still only {0, O_CLOEXEC = 0x80000}, so the proof holds with the time bits.

## A vector is one transfer (2026-12-23, B-3k)

`writev` and `readv` were loops over the plain write and read, one per entry, and
`recvmsg` had a loop of its own. Three things were wrong with that, all of them
quiet:

- **readv on a pipe could sleep for good.** The loop ended at a short entry. A pipe
  that held exactly the first entry's bytes filled it, and the second read waited
  for a writer that had nothing more to say. Linux returns what is there.
- **writev on a datagram socket sent one datagram per entry**, where Linux sends
  one; on a pipe, a writev within PIPE_BUF was not atomic.
- **recvmsg cut a datagram without `MSG_TRUNC`**, at the vector's room or at 4 KiB,
  whichever came first. The program read a success.

Now what the entries hold together is one write and what they have room for one
read. `sys_vector_check` judges the whole array before a byte moves, as Linux's
`import_iovec` does (its span, the count, the sum, each entry's range; a length below
0 is EINVAL before any range is EFAULT, in whichever entries they stand), and keeps
nothing: 1024 entries are a kernel stack's worth. `sys_user_move`
([[sub-kernel-syscall-dispatch]], "Staging") reads them again and trusts none, so a
peer thread that rewrites the array between the two gets EFAULT or a short count,
never the kernel's memory and never the stage's old content on the wire.

`sys_vector_io` is both calls, and since 2026-12-25 the native SYS_VECTOR_IO too:

- The descriptor comes before the vector (a dead one is EBADF whatever the vector
  is), and the Spoor is held for the whole call. The loops looked it up by number
  for each entry, so a peer thread's close and open could put the second half of a
  writev into another file.
- The steps, and when one follows another, are `spoor_rw_user`'s, the plain calls'
  own ([[sub-kernel-syscall-dispatch]]): a writev goes on until all of it is taken, a
  readv only in a stored file. In its first form (the same day) a call ended at its
  first short step, which cut a writev of four 2 KiB entries on a pipe to 4 KiB and
  a readv of two warm pages to one (B-3k audit R2K-1).
- The entries may all name the same memory, so their sum bounds nothing: a call moves
  0x7ffff000 bytes at most, and a caller that is to die does so between two steps.
- On a file of whole messages a writev is one message and a readv reads from one
  (`sys_hypha.vectored_call_is_one_transfer`, `sys_hypha.long_vectored_call_ends`).

`viv_sock_recvmsg` asks the conversation for the room there is and, of a datagram,
one byte more: when that byte comes, the datagram was longer, the count is the room
and `msg_flags` says `MSG_TRUNC`. A datagram socket with no entries still takes its
datagram, as on Linux. The stage is the caller's to pay for like any other: without
room a datagram is ENOMEM, never a cut, and a stream does with a page. An unconnected
socket's `data` is opened by the conversation's number, so the call first pins the ctl
its row names, as the send does, and holds it to the end: the number stays this
socket's. A peer thread that closed the socket before the pin makes it EBADF; one that
connected it, a read of the connected socket (R2K-7). `msg_controllen` and `msg_flags` are written on
every success, the end of a stream included, where they used to keep what the
caller had put there; `msg_namelen` only beside a `msg_name`, and as the address's
own length. A stream names nobody, as on Linux; it used to name the peer.

More than 1024 entries in a `recvmsg` is EMSGSIZE and in a `readv` EINVAL, as on
Linux (vote 223). Known difference: no flag of `recvmsg` is served.

Witnesses: `vivarium.a_vector_is_one_transfer` runs the real arms on a thread with
user pages against a file that counts its calls and, from inside one, plays the
peer thread that shrinks the vector or points it at the kernel;
`vivsock.recvmsg_scatters_one_datagram` does the same for `recvmsg` over the `/net`
stub, with a peer at the pin; `vivarium.readv_writev_guard_iovec_array` keeps the
array's own span and the order of the refusals. On the device viv-pheno-probe's L300b to
L300h: the pipe, one longer than the ring, 200 KiB to a file and back, the most a call
moves, one datagram of three entries, and two answers of which the first is cut.
