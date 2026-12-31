---
id: sub-kernel-syscall-abi
type: sub
parent: moc-kernel-entry
title: "The syscall ABI — the number space, the argument records, and the three copies of both"
code:
  - kernel/include/thylacine/syscall.h
  - kernel/include/thylacine/errno.h
  - usr/lib/libt/include/thyla/syscall.h
  - usr/lib/libt/include/thyla/poll.h
  - usr/lib/libt/include/thyla/loom_service.h
  - usr/lib/libt/include/thyla/loom.h
  - usr/lib/libt/src/start.S
  - usr/lib/libthyla-rs/src/lib.rs
  - usr/lib/libthyla-rs/src/pty_interaction.rs
  - kernel/include/thylacine/account.h
  - usr/lib/libt/include/thyla/account.h
  - usr/lib/libthyla-rs/src/account.rs
audit: hard
guarded-by: [inv-i5, inv-i13, inv-i32]
validated-by: [prose, gate-smp, gate-interactive]
locks: []
abis: [abi-t-stat, abi-handle-rights, abi-errno, abi-pty-interaction, abi-memory-account]
design:
  - "docs/ARCHITECTURE.md section 13"
created: 2026-08-03
updated: 2026-12-31
---
## The hardware creates answer an errno per cause (2026-12-14, operator votes M84, M89, M90, M91)

A behaviour change on existing numbers 2, 3, 6, 76, 99, 106 and 122: every
refusal that answered the flat -1 answers an errno -- -22 EINVAL for a bad
argument or an inadmissible kind, -16 EBUSY for a resource another owner holds,
-19 ENODEV for no such PCI function, -28 ENOSPC for a full claim table or BAR
window, -5 EIO for a PCI function that fails its setup, -12 ENOMEM, and for
the seat import -13 EACCES (not the seat service), -9 EBADF (not its
connection) and -2 ENOENT (one answer for an unregistered, dead or other
peer's share). An MMIO range of no bytes, or one past the top of the address
space, is EINVAL whatever the caller's allowance, and a BAR whose size or
address no claim can hold is EIO, the function's fault (2026-12-21). No caller changes behaviour:
each tests `< 0`. libthyla-rs reads
ENODEV as `Error::Other(19)`; it has no variant for it. The kernel `syscall.h`,
libt and libthyla-rs doc comments and ERRORS.md's rows say the answers. The
mechanism: [[sub-kernel-syscall-dispatch]].

## A plain DMA buffer on a board whose devices do not reach all memory (2026-12-28)

SYS_DMA_CREATE (6) keeps its arguments and its answers. On such a board the buffer comes from the
devices' own memory ([[sub-kernel-devmem]]): not cacheable, given out once, 4 MiB in one piece for a
Proc whose allowance is as large, and -T_E_NOMEM when that memory is used up. SYS_DMA_MAP (7)
answers SYS_DMA_MAP_PA_SCATTERED, and 112 -1, for a surface or a GPU's buffer there, and on every board for a caller whose allowance has no registers (the compositor). On every board both can answer -T_E_NOMEM, to a driver whose
device the kernel may be unable to stop, when 64 MiB have gone that way. A program without registers counts as one for a plain buffer, and not for a surface or a GPU's buffer. The comment at
number 6 in `syscall.h` is what a driver's author reads.

## The hardware creates answer EACCES for a refused authority (2026-12-14, operator vote M83)

A behaviour change on existing numbers 2, 3, 6, 76, 99, 106 and 122 (the MMIO,
IRQ and DMA creates, the PCI claim, the weave and GPU-BO mints, the seat
import): no `CAP_HW_CREATE`, a resource outside the caller's narrowed
allowance, and a revoke that wins the race to the commit answer -13
(`T_E_ACCES`) where they answered -1, as 115 has since vote M78; a full handle
table answers -24 since vote M75. Every caller in the tree tests `< 0` (43 raw
call sites, 34 through the typed wrappers, Lictor's inline import), so none
changes behaviour, and `hw_error` now yields `PermissionDenied` for a refusal
([[sub-libthyla-rs]]). The kernel `syscall.h`, libt and libthyla-rs doc
comments say so; ERRORS.md's EACCES row names the eight calls. The mechanism:
[[sub-kernel-syscall-dispatch]].

## T_E_NFILE (FT-0/FT-2, 2026-11-30)

`T_E_NFILE` = 23, POSIX `ENFILE`: a 9P session's fid table holds only bound fids, so a walk
naming a new fid finds no slot, and no reply owed would free one (ARCH 21.12;
`docs/ERRORS.md`). `_Static_assert(T_E_NFILE == 23)` pins it; the client's `P9_E_NFILE`
equals it (an assert in dev9p), and libthyla-rs maps it to `TooManyFilesInSystem`
([[abi-errno]]).

## Session registry factory ABI

Native syscall 134 is SRV_REGISTRY_NEW: boot O_PATH fd, route pointer, count,
zero flags. It was 127 until vote 13 (2026-10-19): 127..133 belong to syscalls
other branches assigned first (main's 127/128, b3's 129..133), so the number
no longer depends on landing order. Since the join with main (2026-11-03) this
tree carries every one of those numbers, and 134 sits between them. Each
route is 40 bytes (u32 length, u32 reserved, 32 name bytes). Public spawn bit
11 delegates the dedicated factory role. Kernel C, libt C and Rust wrappers
agree under tools/test-srv-registry-abi.py; the native ceiling advances to
134, and the Linux rows it newly covers (128..134) are argued per number in
vivarium.c ([[sub-kernel-vivarium]]). No Linux-number translation row or
Imperium capability is introduced. See [[sub-kernel-devsrv]].

## SYS_FILE_LOCK 137 (B-3h2, 2026-10-29)

A range reaching 2^64 answers `-T_E_INVAL`. `SYS_WSTAT` on dev9p's loose cached open of a
file that moved since its open answers `-T_E_STALE`.

`file_lock(fd, op, start, len, out)` = 137 (operator votes 34-35,
`dec-2026-10-29-b3h-file-locks`, ARCH 9.6.11; the full contract is in
[[sub-kernel-filelock]]).
- `op` is a type (`SYS_FILE_LOCK_RD` 0, `_WR` 1, `_UN` 2) plus the flags
  `_WAIT`, `_TEST` and `_PROC`. Any other bit, type 3, `_TEST|_UN`,
  `_TEST|_WAIT`, or a range whose end would reach 2^64 is `-T_E_INVAL`.
- `_TEST` writes a `struct t_file_lock` (32 bytes,
  `_Static_assert`ed: type, start, len, pid = -1) to `out`. An `out` outside the
  user half is `-T_E_FAULT` before the server is asked.
- The errnos are EBADF, ENOLCK (`T_E_NOLCK` 37), ESTALE (`T_E_STALE` 116),
  EAGAIN, EINTR and EFAULT.

`tools/check-flag-words.py` holds the op flags (the type values excluded)
under its no-collision rule. `tools/test-native-handle-query.py` pins
`SYS_FILE_LOCK = 137`. Linux rt_sigtimedwait shares the number
([[sub-kernel-vivarium]]). The libthyla-rs and libt mirrors landed with their
wrappers in B-3h4: `T_SYS_FILE_LOCK`, `T_FILE_LOCK_*`, `struct t_file_lock` and
`TFileLock` (32 bytes, asserted each side), and `t_file_lock`.
`tools/check-prot-mirror.py` holds the op words across all three in a FILE_LOCK
family, and `tools/test-native-handle-query.py` pins 137 in libt, libthyla-rs and
Pouch's 0065. Pouch's host checker parses the same values from this header.

## SYS_FSTAT answers an errno (2026-10-20, ERRORS.md ER-2)

The times it tells of a file are those behind every byte that the open's writes took (S29-806): it asks the
Dev's `stat_landed` where there is one. `SYS_FSTAT` (50; handle, stat_va) answers 0 or a -errno, where it answered a
bare -1 for every refusal. A handle that names no Spoor (empty, closed, out of
range, or another kind) is -EBADF, the answer `docs/ERRORS.md`'s table already
gave it. A stat_va that is not user memory, or that faults during the copy-out,
is -EFAULT, checked before the handle. Otherwise the Dev's refusal crosses: its
-errno as itself, or -EIO from a Dev with no `stat_native` or a flat failure.
A Dev's -EBADF reads -EIO too, since the handle is live, so -EBADF from
SYS_FSTAT always means the handle names nothing. No number, record or layout
changes.

`SYS_NAME_IS_PATH` (`(u64)-2`, beside `SYS_WALK_OPEN_FROM_ROOT`'s `-1`) in the
directory argument of 54, 57 and 58 makes the name a whole path (vote 216,
2026-12-22; IDENTITY-DESIGN 9.3.1); 54 is then mkdir and answers 0, no handle.
Mirrors: `T_NAME_IS_PATH` in libt and libthyla-rs, `POUCH_NAME_IS_PATH` in
Pouch's `_pouch_fs.h` (0082). An older kernel answers `EINVAL` or `EBADF`. No
number, record or layout changes. SYS_OPEN_CREATE answers `ENOENT` for an empty
path and `ENAMETOOLONG` for one too long, where it said `EINVAL`.

The calls that take a directory by a descriptor (34, and 54, 57 and 58 without a whole
path) meet what is mounted on that directory as a path from there does: 34 finds what
SYS_OPEN finds for the same name, a union included, and the others change the mounted
root, or the union's member that holds the name, for a create the one that takes creates
(`EACCES` without one). Before, 34 saw the first member of a union alone, and the others
changed the directory under a mount made after their descriptor was opened. 34 answers
`ELOOP` for a link without `T_OPATH`. No number, record or layout changes
([[sub-kernel-syscall-dispatch]]).

A 9P server's EBADF reads -EIO on every call that reaches a server (operator
vote 2026-10-21 #16; `docs/ERRORS.md`: only the kernel's handle gate answers
EBADF). The 9P client folds it where an Rlerror ecode becomes an errno, so
every call a server's errno reaches answers -EIO where it answered -EBADF:
among them read, write, fsync and close on an open file, the resolver's calls
(SYS_OPEN, SYS_STAT, SYS_LSTAT, SYS_READLINK, the create arm), SYS_UNLINK and
SYS_RENAME, a Loom 9P operation's CQE, and SYS_ATTACH_9P /
SYS_ATTACH_9P_SRV. Every other
server errno crosses as itself. No number, record or layout changes.

Mirrors: the libt and Rust wrapper comments say 0 / -errno, and libthyla-rs's
`Error::from_syscall_return` reads -9 as `BadHandle`. Pouch's `fstat` passes
the errno through (0061, [[sub-pouch-fs]]), and the phenotype's fstat returns
it to a Linux guest ([[sub-kernel-syscall-dispatch]]). The Go fork decodes it
as `Errno(9)`, EBADF, unchanged; its assembly comment that the legacy file
calls answer a generic -1 read as EPERM is stale for fstat until the fork next
moves (corona's pin).

## SYS_READLINK 135 and SYS_LSTAT 136 (B-3f', 2026-10-20)

Two native symlink reads, by operator vote
([[dec-2026-10-20-native-lstat-readlink]]). Each is a thin entry over a core
the phenotype already calls.

- `SYS_READLINK` (135; path_va, path_len, buf_va, bufsiz) copies
  min(target length, bufsiz) bytes of the final link's target to buf_va, writes
  no NUL and answers the count, as readlink(2) does. bufsiz 0 is -EINVAL, and
  so is a final component that is not a link or is one on a Dev with no
  `.readlink`. An unwritable buf_va is -EFAULT, and a failed read of the target
  answers the Dev's own errno.
- `SYS_LSTAT` (136; path_va, path_len, stat_va) is SYS_STAT's no-follow twin:
  the same walk-query, one RPC and no handle on a walk_attrs Dev, filling the
  88-byte struct t_stat ([[abi-t-stat]]) with the final component's own
  record, so a link reports `T_S_IFLNK`. An unwritable stat_va is -EFAULT,
  checked before the walk.

Both resolve the path as SYS_STAT does: absolute from root_spoor, relative
joined with the LS-4 cwd, contained at root_spoor (I-28). Neither follows the
final component; a link earlier in the path is followed. Their path checks are
SYS_OPEN_CREATE's: an empty or over-long path or an embedded NUL is -EINVAL and
an unreadable one -EFAULT, where SYS_STAT answers a bare -1. A path that does
not resolve answers the resolver's errno. A relative path whose cwd join
outgrows SYS_OPEN_PATH_MAX answers a bare -1, which Pouch reads as EIO
(OPEN-BUGS 2026-10-20). Neither takes a capability; the walk's per-component
X-search gates both, as it gates SYS_STAT.

Mirrors: libt and Rust carry no wrapper, since no native program calls either
yet. Pouch reaches both through 0059 (`SYS_thyla_readlink`, `SYS_thyla_lstat`;
[[sub-pouch-fs]]), and the phenotype's readlinkat and newfstatat call the same
cores ([[sub-kernel-vivarium]]). Linux 134, 135 and 136 are rt_sigaction
(VIV_TIER2), rt_sigprocmask (VIV_TIER2) and rt_sigpending (VIV_ENOSYS), each
consumed before native dispatch; `VIV_NATIVE_CEILING` is 136 and each
collision is pinned per number. 134 is a hole held for corona's
SYS_SRV_REGISTRY_NEW (vote 2026-10-19), which is assigned on its own branch.
`tools/test-native-handle-query.py` pins the kernel and 0059 numbers, the
ceiling and the collision asserts.

## SYS_UMASK 133 (B-3e M8, 2026-10-19)

`SYS_UMASK` (133, mask) sets the calling Proc's creation mask and returns the
previous one ([[dec-2026-10-19-create-mode-bound-and-umask]]; the operator's
vote signed off the addition). A mask with any bit outside 0777, anywhere in
the 64-bit register, is -EINVAL and changes nothing, as SYS_WSTAT refuses stray
mode bits; the POSIX front ends pass `mask & 0777`, so their umask cannot fail.
Registers only: no user memory, no capability. There is no read-only form, so a
reader exchanges twice, as POSIX's umask has it. The Proc's threads share the
mask and a child inherits it ([[sub-kernel-proc]]); every create applies it
([[sub-kernel-syscall-dispatch]]).

Mirrors: libt `T_SYS_UMASK` and `t_umask`, Rust `T_SYS_UMASK` and `t_umask`.
Pouch reaches it through 0058 (`SYS_thyla_umask`, [[sub-pouch-seam]]), the
phenotype through Linux umask 166 ([[sub-kernel-vivarium]]), and go-thylacine's
`syscall.Umask` (mask & 0o777) calls it directly. Linux 133 is rt_sigsuspend, a
VIV_ENOSYS row consumed before native dispatch, and the collision is pinned per
number. `tools/test-native-handle-query.py` pins the kernel, libt, Rust and 0058
numbers and the collision asserts.

## Native descriptor calls 129-131 and SYS_GETPPID 132 (B-3b, 2026-10-15)

Three operator-approved descriptor calls, designed by Astra on codex/astra
(her 128-130) and numbered 129-131 on main (main's 128 is
`SYS_ICACHE_SYNC_SPACE`); all take registers only, read no user memory and
confer no authority.

- `SYS_HANDLE_FLAGS_GET` (129, fd) returns a word read under one table-lock
  hold: bit0 `SYS_HANDLE_CLOSE_ON_EXEC`, and the open-file status F_GETFL
  reports (B-3b, vote 7) -- `SYS_HANDLE_STATUS_OMODE` (omode & 3) at bits 8-9,
  `SYS_HANDLE_STATUS_NONBLOCK` bit 10, `SYS_HANDLE_STATUS_APPEND` bit 11. A
  non-Spoor kind reports no status. -EBADF for an out-of-range (full-width) or
  absent slot, -EINVAL without a current Proc. An instant observation, not a
  pin against close and reuse.
- `SYS_HANDLE_FLAGS_SET` (130, fd, flags) returns 0. Only bit0 is accepted;
  the status bits are read-only and a static assert keeps them disjoint from
  every SET and DUP_TO flag.
- `SYS_HANDLE_DUP_TO` (131, source, target, flags) returns the new index.
  Flags are bit0 (the copy's close-on-exec) and `SYS_HANDLE_DUP_LOWEST` (2,
  B-3b): without it x1 is the exact target, replaced atomically; with it x1 is
  a floor and the copy goes to the lowest free index at or above it (dup is
  floor 0, F_DUPFD the caller's). Errno order: unknown flags EINVAL, source
  out of range EBADF; then the exact form checks the target's range (EBADF)
  and distinct indices (EINVAL) before the lock, and under one table-lock
  hold a non-live source EBADF and a forbidden alias kind EACCES; the lowest
  form decides everything else under the hold -- a non-live source EBADF (a
  closed fd outranks a bad floor, as on Linux), the floor's range EINVAL, a
  forbidden alias EACCES, no free index at or above the floor EMFILE. Rights
  are copied verbatim, never widened. `SYS_HANDLE_EXPECT` (8, exact form only) reads x3 and x4 as
  the devno and the qid path of the one file that may be replaced; a target that is free, names another
  or is a /srv listener or a 9P session's root is ESTALE. Without the bit the two registers are not read.
- `SYS_GETPPID` (132, vote 6) returns the parent's pid through
  `proc_parent_pid` under `g_proc_table_lock`: 0 when the parent is kproc
  (pid 0 -- init, and an orphan adopted while init is not alive) and for
  kproc itself. It never fails for a Proc, as `SYS_GETPID` does not.

No call returns EPERM. Linux 129-131 (kill, tkill, tgkill) are Vivarium TIER2
rows and Linux 132 (sigaltstack) a VIV_ENOSYS row, all consumed before native
dispatch; each carries a per-number collision pin in `vivarium.c`
([[sub-kernel-vivarium]]). The C (libt) and Rust
mirrors carry all four (`t_handle_flags_get/_set`, `t_handle_dup_to`,
`t_getppid`); Pouch reaches them through patches 0053-0057
([[sub-pouch-fs]], [[sub-pouch-process]]). `tools/test-native-handle-query.py`
pins the query's mirrors, the ceiling and the collision asserts; designs and
qualification: `docs/NATIVE-HANDLE-QUERY-PROPOSAL.md`,
`docs/NATIVE-DESCRIPTOR-OPERATIONS-PROPOSAL.md` and its REVIEW.

## Purpose

The contract half of the userspace boundary. [[sub-kernel-exception]] defines
*where* a crossing happens; this defines *what* crosses — the syscall numbers,
the register convention, the argument records copied across, and the bounds
every one of them is checked against.

C/kernel, C/libt and Rust mirror this contract. A focused check
(`tools/test-native-handle-query.py`) holds every syscall number libt,
libthyla-rs and Pouch's patches name to the kernel enum, by name, with a floor
per mirror and the 138..141 region required in each, so a search that read
nothing fails. Every Pouch define of a syscall number must be read or be an
ENOSYS stub (0xFFFF), so a form the read misses fails too. Its `mirror` mutant
moves NOTE_WAIT in Rust and in Pouch's 0072. It also pins the native
ceiling and the phenotype's collision asserts. build.sh runs it before every
target and `tools/test-host-boundaries.sh` runs its mutants. The numbers are
derived; other mirrored values (flag words, records) have their own checkers or
none.

## Contract

**`SPAWN_DEBUG_HELD` (the birth hold, 2026-09-29).** The spawn record's last
forward-compat slot, `_pad_spawn2` at offset 100, becomes `debug_flags`, with
`SPAWN_DEBUG_HELD = 1 << 0` and the mask `SPAWN_DEBUG_FLAGS_ALL`. A bit outside
the mask is refused with -1, at the record validator and again at the top of
the spawn body. The record stays 104 bytes and a caller that zero-fills it is
unchanged, so this is additive, not an ABI break. The in-tree mirrors rename the
slot in the same commit: libt's `T_SPAWN_DEBUG_HELD`, libthyla-rs's
`TSpawnArgs.debug_flags` with `T_SPAWN_DEBUG_HELD` and `Command::debug_held`,
and the pouch process patch. The Go fork's `spawnArgs` waits on the operator,
with wiring `SysProcAttr` to the flag. What the flag does is
[[sub-kernel-birth-hold]]'s.

**`ext_flags` and the cwd tail (2026-10-06).** The record's `_pad_envp` word at
offset 44, which had to be 0, becomes `ext_flags`. Each bit announces a tail
after the 104-byte record, in bit order, and the kernel reads only the tails it
is told of; a bit outside `SPAWN_EXT_FLAGS_ALL` is refused with -1, as before.
`SPAWN_EXT_CWD` (bit 0) announces a `struct sys_spawn_ext_cwd` at the record's
address + 104: `cwd_va` (u64), `cwd_len` (u32, 1..`SYS_OPEN_PATH_MAX`) and
`cwd_flags` (u32, must be 0). The record no longer grows: the Go fork, shared by
every tree, carries a copy the mirror check holds to each tree's own kernel
header, so a grown record breaks whichever tree it does not match until that
tree merges. A tail moves only the trees that use it. The in-tree mirrors rename
the word (libt, libthyla-rs, the pouch patch) and declare the tail (libt
`T_SPAWN_EXT_CWD` + `struct t_sys_spawn_ext_cwd`; libthyla-rs `TSpawnExtCwd` and
`Command::current_dir`); the fork needs no change until it sends one. What the
tail does is [[sub-kernel-syscall-dispatch]]'s (STALK-DESIGN 4.3).
`SPAWN_EXT_THREADS` (bit 1, thread-model C6) announces a `struct
sys_spawn_ext_threads` after the cwd tail when bit 0 is set too, else at +104:
`thread_budget` (u32, 1..the hard maximum; 0 is EINVAL) and `threads_flags`
(u32, must be 0), 8 bytes. Mirrors: libt `T_SPAWN_EXT_THREADS` + `struct
t_sys_spawn_ext_threads`, libthyla-rs `T_SPAWN_EXT_THREADS` +
`TSpawnExtThreads`; no library helper sends it yet (joey builds the record by
hand). The authority to raise it, `SPAWN_PERM_MAY_RAISE_THREAD_BUDGET` (bit
10), is in `SPAWN_PERM_ALL` and, like bit 4, mirrored in neither library: no
native caller confers it. What the tail does is
[[sub-kernel-syscall-dispatch]]'s (ARCH 7.3.5).
`SPAWN_EXT_ENV` (bit 2, 2026-10-28, [[dec-2026-10-28-spawn-env]], restated in
[[dec-2026-10-29-spawn-env-r2]]) announces a
`struct sys_spawn_ext_env` after the cwd and thread tails whose bits are set,
else at +104 (a static assert in `kernel/syscall.c` pins that offset to those
two lower tails): `env_va` (u64; may be 0 when the length is), `env_len` (u32,
0..`SYS_SPAWN_ENV_DATA_MAX`, 32768 bytes, past it `T_E_2BIG`) and `env_flags`
(u32, must be 0), 16 bytes. The block is the argv packing, NUL-terminated
`NAME=VALUE` records, and it is the child's whole environment: nothing of the
spawner's carries over, and a length of 0 is an empty one. The bound is
`EXEC_ENV_DATA_MAX`, asserted equal in `kernel/syscall.c`, because exec projects
the group onto the child's stack and refuses a larger one; a tail that admitted
more would make a child exec could not start. Mirrors: libt `T_SPAWN_EXT_ENV`,
`T_SYS_SPAWN_ENV_DATA_MAX` + `struct t_sys_spawn_ext_env`; libthyla-rs
`T_SPAWN_EXT_ENV`, `T_SYS_SPAWN_ENV_DATA_MAX` + `TSpawnExtEnv`, sent by
`Command::env`, `env_remove` and `env_clear` ([[sub-libthyla-rs]]);
`tools/check-spawn-args-mirrors.py` holds both to the kernel's layout. Both
libraries also mirror `SPAWN_EXT_FLAGS_ALL` (`T_SPAWN_EXT_FLAGS_ALL`), and the
same check holds their `T_SPAWN_EXT_*` members to the kernel's names and bits
and each mask to exactly those members, proving each rule on a mutation (a
member dropped, a mask missing one, a kernel member no mirror has). The Go
fork and pouch do not send it yet: the fork is shared by every tree, and a
kernel without bit 2 refuses the bit, so it waits until every tree carries
the kernel half. What the tail does is [[sub-kernel-syscall-dispatch]]'s and
[[sub-kernel-content]]'s (ARCH 9.7).

`SPAWN_EXT_ACCOUNT` (bit 3, 2026-11-04, operator vote 58) announces a `struct
sys_spawn_ext_account` after the cwd, thread and environment tails whose bits are set, else
at +104: `account_h` (u32, a `KOBJ_ACCOUNT` handle in the caller's table) and `account_flags`
(u32, must be 0), 8 bytes. Mirrors: libt `T_SPAWN_EXT_ACCOUNT` + `struct
t_sys_spawn_ext_account`, libthyla-rs `T_SPAWN_EXT_ACCOUNT` + `TSpawnExtAccount`, sent by
`Command::account`; joey builds the record by hand. What the tail does is
[[sub-kernel-syscall-dispatch]]'s.

`SPAWN_EXT_ROOT` (bit 4, B-4 vote 7, `docs/BROWSER-IPC-DESIGN.md` 10.3) announces a `struct
sys_spawn_ext_root` after every lower tail whose bit is set: `root_fd` and `root_flags` (u32
each; `SPAWN_ROOT_NONE` is bit 0, `SPAWN_ROOT_CONFINED` bit 1 since 2026-12-31, vote 247, and both together are
`-T_E_INVAL`), 8 bytes. Mirrors: libt `T_SPAWN_EXT_ROOT` and the two `T_SPAWN_ROOT_*` +
`struct t_sys_spawn_ext_root`, libthyla-rs the same constants +
`TSpawnExtRoot`, sent by `Command::root`, `confined_root` and `no_root`, and Pouch's (0090,
[[sub-pouch-process]]). The go fork does not send it. `tools/check-spawn-args-mirrors.py` holds the flags and
their mask to the kernel's in each.

`SPAWN_EXT_JOB` (bit 5, operator vote 101, [[dec-2026-11-13-spawn-job]]) announces a `struct
sys_spawn_ext_job` after every lower tail whose bit is set: `pgid`, `job_flags`
(`SPAWN_JOB_MINT_IF_GONE` bit 0, `SPAWN_JOB_FOREGROUND` bit 1), `tty_fd` and `job_reserved`
(u32 each), 16 bytes. Mirrors: libt `T_SPAWN_EXT_JOB`, the two `T_SPAWN_JOB_*` flags +
`struct t_sys_spawn_ext_job`, libthyla-rs the same constants + `TSpawnExtJob`, sent by
`Command::job`. The go fork does not send it. `tools/check-flag-words.py` holds the flags'
word, and `tools/check-spawn-args-mirrors.py` the bit, the size and the offsets.

**Behaviour changes on existing numbers (B-4, 2026-12-22, votes 14, 15 and 17;
[[dec-2026-12-22-b4-confinement]]).** No number and no record changed.

- A Proc started confined (`SPAWN_ROOT_NONE`, and `SPAWN_ROOT_CONFINED` since 2026-12-31) gets `-T_E_ACCES` from `SYS_RFORK` and `SYS_PUTS`, and
  from a spawn whose program it can look up at all. `SYS_RFORK`'s other failures are `-T_E_AGAIN` as before.
- The same Proc gets `-T_E_ACCES` from `SYS_ATTACH_9P` (13) and `SYS_ATTACH_9P_SRV` (52), and
  `SYS_LOOM_REGISTER` (67) answers `-T_E_INVAL` for a file that is not a 9P server's, to every
  program (votes 18 and 19, [[dec-2026-12-22-b4-sessions-and-rings]]).
- `SYS_SET_NONBLOCK` (123) on an end of a hypha sets the mode of that handle alone. Every other
  file keeps it for the open file, and bit 10 of `SYS_HANDLE_FLAGS_GET` answers whichever holds.
- The spawn calls look the program up before the files they are to hand over, so with both wrong
  the answer is the program's. The calls that take files pass up `-T_E_NOMEM` (the child may not
  hold their memory) and `-T_E_OPNOTSUPP` (a `/srv` file).
- `poll` on a hypha whose other end is closed answers `POLLIN` and `POLLOUT`, each if asked for,
  with `POLLHUP`.

**`T_CAP_TCB_DIAL` (U, 2026-09-23).** Bit 14 joins the `T_CAP_*` mirror set in
both userspace copies -- `usr/lib/libthyla-rs/src/lib.rs` and
`usr/lib/libt/include/thyla/syscall.h` -- alongside the kernel's `CAP_TCB_DIAL`
in `kernel/include/thylacine/caps.h`. It is a capability constant, not a new
syscall or argument record: the syscall number space and every argument shape
are unchanged, so this is an additive mirror update, not an ABI break. The
authoritative partition (fork-grantable vs elevation-only) lives in [[abi-caps]];
the gate it feeds is in [[sub-kernel-devsrv]].

**`T_CAP_POWER` (vote M124, 2026-12-25).** Bit 15 joins the same two copies in the same
way. Its gate is [[sub-kernel-power]].

**`T_SPAWN_PERM_SEAL` ((U) F1, 2026-09-23; renamed from `T_SPAWN_PERM_NOTRACE` and widened to stamp NODUMP as well by F5, 2026-09-24, before the bit was ever pushed; its NODUMP half acquired REAL EFFECT 2026-09-24).**

**What the bit now means for a caller, which is an ABI-doc change and not only an
implementation one.** `NODUMP` stopped being forward-compat scaffolding: while set, it
refuses every `/proc/<pid>` file that hands out something the Proc holds -- environ, maps,
ns, cwd, exe, cmdline, and reads of mem/regs/fpregs/kregs -- to every OTHER Proc,
`CAP_HOSTOWNER` included (DEBUG-FS-DESIGN 3.2; widened to the whole image by the seal's
round-2 re-audit). `status`, `sched` and `imperium` stay readable -- the kernel's record,
not image content. It does NOT refuse control, so it does not stand against a peer that
may still drive the Proc; guarding a secret takes `SYS_SET_TRACEABLE(0)` too. Both
setters and the `SPAWN_PERM_SEAL` stamp write through `proc_seal`, under
`g_proc_table_lock`. So `SYS_SET_DUMPABLE(0)`, which is UNGATED and one-way, is now a
caller choosing permanent opacity of its image to the whole machine rather than only arming a future dump refusal, and TWO callers
(`usr/corvus/src/main.rs`, `usr/login/src/main.rs`) were already invoking it as hygiene
on the strength of the older wording. All four copies of that wording -- this header,
`proc.h`, libt and libthyla-rs -- were corrected in the same commit; the libthyla-rs
`t_set_dumpable` doc was the sharpest, having called a live irreversible switch a no-op.
Note also that `syscall.h`'s reason SEAL is the one UNGATED perm ("strictly REDUCES what
may be done to the child") never weighed that it now also reduces what a THIRD PARTY may
learn; that argument still holds for the child but is no longer the whole story.
 Bit 9 joins the
`T_SPAWN_PERM_*` mirror set in the same two userspace copies, alongside the
kernel's `SPAWN_PERM_SEAL` in `kernel/include/thylacine/syscall.h`, and is
added to `SPAWN_PERM_ALL` -- which is the part that matters for the mirrors,
because a bit outside that mask is rejected outright at the entry gate, so a
kernel that does not know the bit refuses the spawn rather than ignoring it.
Additive: no syscall number moves and no argument record changes shape, and a
parent that never sets the bit is unaffected. The `perm_flags` field is `u32` on
the wire (`TSpawnArgs`) while the Rust mirror types the constant as `u64` and
narrows at the call (`self.perm_flags as u32`), so the mirror has 32 bits of
headroom the ABI does not, so a future bit above 31 is a real hazard -- now
refused rather than truncated (see the next paragraph).
The gate's placement and the reason this one bit is ungated are in
[[sub-kernel-syscall-dispatch]]; what it protects is in [[sub-stratum-session]].

**The narrowing is now CHECKED, not silent (round 2).** `Command::spawn` refuses
`perm_flags > u32::MAX` instead of truncating. The old `as u32` failed OPEN in the
caller's eyes: a future bit >= 32 would be dropped and the spawn would SUCCEED
without it, so login would believe it had sealed the proxy when it had not. The
kernel cannot catch that on this path either -- its `& ~SPAWN_PERM_ALL` rejection
only ever sees the low 32 bits (the legacy `SYS_SPAWN_WITH_PERMS` handler does check
the full u64, so the two entry points differed). joey's C-side `(unsigned int)` cast
has the same shape and is the remaining instance.

**The bit's own comment was overstated and is now accurate.** It claimed the stamp
makes the debug surface refuse an attach "for the whole of its life". It does not:
`rfork` publishes the child before the thunk runs, so a window exists in which
`proc_flags` is still 0. What closes that window for the case that matters is the
identity/seam ordering described in [[sub-kernel-devproc]], not the stamp's timing
alone. All three copies (kernel header, libt, libthyla-rs) say so now.

**The bit's WHY was stale in the same block, and the audit caught it (F2,
2026-09-24).** It still explained the seal as the answer to a debug surface that
"separates on identity", which stopped being true the moment the owner axis
gained capability cover -- and the commit that added cover said so in its body
while touching neither this header nor `caps.h`. Both now state that the seal is
the SECOND of two independent answers: cover refuses the shell's attach on
authority (it lacks `CAP_TCB_DIAL`), and the seal is kept because it is the one
that still holds between peers of EQUAL authority -- a caps-0 native fork of the
proxy is covered by every same-principal peer while still holding the parent's
handles. Lesson for this dossier's own class of prose: a comment that explains
WHY a bit exists is invalidated by a change to the mechanism it names, and
nothing in the build fails when it rots.


**Imperium integration (2026-09-17).** Reserved numbers 110 and 111 are
now implemented as SYS_CONSOLE_EPISODE and SYS_CAP_GRANT_IMPERIUM. Main's
SYS_DMA_SEGMENTS stays 112; later PCI appends now put SYS__NATIVE_TOP at 124. No existing syscall
was renumbered. Native C and Rust mirrors include the new operations and
CAP_POST_SERVICE at bit 13. The console operation accepts ARM=1 or END=2;
unknown operations fail closed.

**B-1a append (2026-09-23).** `SYS_BURROW_RESERVE` = 124 and
`SYS_BURROW_PROTECT` = 125; `SYS__NATIVE_TOP` is 126 and `VIV_NATIVE_CEILING`
125. Re-measured on this tree, not incremented: **123** live numbers, the span
runs to 125 with the same three holes (26, 30, 43), `syscall_dispatch` has
exactly 123 arms, and both set differences are empty. The section at the end
of this dossier carries the two records.

**B-1d append (2026-09-24).** `SYS_BURROW_MAP_FILE` = 126; `SYS__NATIVE_TOP` is
127 and `VIV_NATIVE_CEILING` 126. Re-measured on this tree (2026-09-25), not
incremented: **124** live numbers, the span runs to 126 with the same three
holes, `syscall_dispatch_body` has exactly 124 arms, and both set differences
are empty.

**B-2b append (2026-10-07).** `SYS_JIT_CREATE_SEALED` = 127; `SYS__NATIVE_TOP`
is 128 and `VIV_NATIVE_CEILING` 127. Re-measured on this tree, not
incremented: **125** live numbers, the span runs to 127 with the same three
holes, `syscall_dispatch_body` has exactly 125 arms, and both set differences
are empty. The section at the end of this dossier carries the record.

**B-2e2 append (2026-10-13).** `SYS_ICACHE_SYNC_SPACE` = 128 (no arguments;
`dec-2026-10-13-icache-sync-space`); `SYS__NATIVE_TOP` is 129 and
`VIV_NATIVE_CEILING` 128. Re-measured on this tree, not incremented: **126**
live numbers, the span runs to 128 with the same three holes (26, 30, 43),
`syscall_dispatch_body` has exactly 126 arms, and both set differences are
empty. It is the first native number that is also a Linux arm64 number above
the old ceiling (`restart_syscall`); [[sub-kernel-vivarium]] carries its
per-number collision argument. The Rust mirror gains
`T_SYS_ICACHE_SYNC_SPACE` and `t_icache_sync_space`; libt carries no JIT call,
the subset rule below. The C JIT header `usr/lib/thylajit/thyla_jit.h`
(owned by [[sub-dosbox]], consumed by JavaScriptCore too) gains
`THYLA_SYS_ICACHE_SYNC_SPACE` and `thyla_jit_icache_sync_space`, and its
`THYLA_JIT_REGION_MAX` follows the kernel's `JIT_REGION_MAX` to 128 MiB.

**B-3b append (2026-10-15).** `SYS_HANDLE_FLAGS_GET` = 129,
`SYS_HANDLE_FLAGS_SET` = 130, `SYS_HANDLE_DUP_TO` = 131 and `SYS_GETPPID` =
132; `SYS__NATIVE_TOP` is 133 and `VIV_NATIVE_CEILING` 132. Re-measured on this
tree after the last append, not incremented: **130** live numbers, the span
runs 0-132 with the same three holes (26, 30, 43), `syscall_dispatch_body` has
exactly 130 arms, and both set differences are empty. The section at the top
of this dossier carries the contracts.

**M8 append (2026-10-19).** `SYS_UMASK` = 133; `SYS__NATIVE_TOP` is 134 and
`VIV_NATIVE_CEILING` 133. Re-measured on this tree, not incremented: **131**
live numbers, the span runs 0-133 with the same three holes (26, 30, 43),
`syscall_dispatch_body` has exactly 131 arms, and both set differences are
empty. Of the mirrors, the libt enum names 95 kernel numbers and the Rust
mirror 124, and neither disagrees with the kernel on a value. The script that
counted reproduced main's recorded 126 and 126 on main's tree, and caught a
planted missing arm and a planted wrong Rust value.

**B-3f' append (2026-10-20).** `SYS_READLINK` = 135 and `SYS_LSTAT` = 136, with
134 held for corona's SYS_SRV_REGISTRY_NEW; `SYS__NATIVE_TOP` is 137 and
`VIV_NATIVE_CEILING` 136. Re-measured on this tree, not incremented: **133**
live numbers, the span runs 0-136 with four holes (26, 30, 43 and 134),
`syscall_dispatch_body` has exactly 133 arms, and both set differences are
empty. The mirrors are unchanged: the libt enum names 95 kernel numbers and the
Rust mirror 124, and neither disagrees with the kernel on a value. The script
that counted reproduced M8's 131, 95 and 124 on the M8 tree, and caught a
planted missing arm and a planted wrong Rust value.


**Vote 13 (2026-10-19).** `SYS_SRV_REGISTRY_NEW` = 134 (the D7 append, first
minted at 127); `SYS__NATIVE_TOP` is 135 and `VIV_NATIVE_CEILING` 134.
Measured on this tree, not incremented: **125** live numbers, the span runs to
134 with holes at 26, 30, 43 and 127..133, the native switch (now
`syscall_native_switch`) has exactly 125 arms, and both set differences are
empty. The 127..133 hole is deliberate and pinned
(`syscall.native_holes_unassigned`, then named `native_gap_unassigned`,, which counts each of the seven into the
native switch's unknown arm through `syscall_unknown_count()` rather than
trusting the -1 many handlers also return): those numbers belong to other
branches.

**Private Loom register records (2026-11-03).** `sys_loom_register_private` copies a record
of up to 64 bytes onto the stack, so REAP, ABORT, QUERY and RETURN are not refused for
memory; only TARGET and POOL allocate.

**The memory account call (2026-11-03, operator votes 47 and 48).**
`SYS_ACCOUNT` = 140: handle or `ACCOUNT_SELF`, operation, record pointer, record size.
Reserved at MM-0 as a number and a layout; MM-1b gave it an arm, which serves the query
on the caller's own account ([[abi-memory-account]]). On corona's tree `SYS__NATIVE_TOP`
was 141 and `VIV_NATIVE_CEILING` 140; the aux join made them 142 and 141 (the note waits,
below). The live count below does not move. [[abi-memory-account]]
holds the records. Operation 7, `ACCOUNT_WATCH`, and the query's version 3 (2026-12-26) take no number either.

**Thread-directed notes (2026-11-02, operator vote 14).** `SYS_POSTNOTE_TID` = 138:
tid, name pointer, name length. Tid 0 is the calling thread, and the call reaches the
caller's own Proc only, so it grants nothing a post to self does not. A name a program
may not post is EINVAL, judged before the tid; a thread that has gone is ESRCH. A
`snare:*` name is the caller's own death, as in `SYS_POSTNOTE`'s self arm, and `kill`
goes through that arm's cascade. A fourth argument to `SYS_POSTNOTE` was not an option:
x3 is unzeroed for old callers. `SYS__NATIVE_TOP` is 139 and `VIV_NATIVE_CEILING` 138.
Measured on this tree: **128** live numbers, the span runs to 138 with holes at 26, 30,
43, 129..133 and 135..137, `syscall_native_switch` has exactly 128 arms, and both set
differences are empty. `syscall.native_holes_unassigned`, then named `native_gap_unassigned`, counts the eight holes above 128.
libt has `t_postnote_tid`, libthyla-rs the same name.

**`SYS_NOTED` = 46 knows three answers**: 0 goes on, 1 takes the note's default action, 2 (NINTR, operator vote 233,
2026-12-26) goes on and lets the interrupted code's next system call answer `-EINTR` where it would wait
([[sub-kernel-notes]]). Any other is -1, and the handler runs on.

**The note table (2026-11-03, operator votes 18 and 20).** `SYS_NOTE_DISPOSE` = 139:
name pointer, name length, disposition (`NOTE_DISP_DEFAULT` 0, `_IGNORE` 1, `_CAUGHT` 2),
flags (`NOTE_DISP_RESTART` 1, on a caught row only). A name with no row (`sak`, any
snare) and `kill` are EINVAL, as is a caught row with no handler and no notes fd. The
first call governs the Proc until its next exec ([[sub-kernel-notes]]). Linux's 139 is
`rt_sigreturn`, which `viv_linux_dispatch` intercepts ahead of the table.
`SYS__NATIVE_TOP` is 140 and `VIV_NATIVE_CEILING` 139. `SYS_WALK_OPEN_OINTR` (0x2000) is
an omode bit `SYS_OPEN` alone admits, outside `SYS_WALK_OPEN_OMODE_VALID`, and is stripped
before a Dev sees it. `T_S_IFSOCK` 0140000 is the stat type of a socket's data or listen
file. `SYS_POLL` admits `nfds` 0. libt and libthyla-rs have `t_note_dispose` and `T_OINTR`. Pouch's `0070` carries `__NR_note_dispose`.

**The peer's child (2026-12-26, operator vote 238).** `SYS_SRV_PEER_CHILD` = 147: `connection_handle`,
`child_pid`, `out_va`. It answers `SYS_SRV_PEER`'s record (`struct srv_peer_info`, unchanged) for a living
direct child of the connection's peer, for the service's poster only. `console` is the child's mark now, where
`SYS_SRV_PEER` gives the peer's at the mint. It answers errnos where `SYS_SRV_PEER` answers -1: EBADF, EINVAL
(0, or a pid past 0x7FFFFFFF: never cut), ESRCH (one answer for nobody's pid, another's child, a dead one and a
peer that is gone), EFAULT; and EACCES before all but a range that cannot be the caller's memory, for a caller
without `CAP_GRANT_CLEARANCE`, because a child, unlike a peer, did not show itself to the service. libthyla-rs has `t_srv_peer_child`; libt mirrors neither
call. `SYS__NATIVE_TOP` is 148 and `VIV_NATIVE_CEILING` 147.

**One transfer over several buffers (2026-12-25, operator vote 225).** `SYS_VECTOR_IO` = 146:
`fd`, an array of `struct t_vec` (`base`, `len`; 16 bytes, a Linux iovec's layout), `count` up
to `SYS_VECTOR_MAX` = 1040, `off`, `flags` (`SYS_VECTOR_WRITE` 1, `SYS_VECTOR_AT` 2). It answers
what `SYS_READ`, `SYS_WRITE`, `SYS_PREAD` or `SYS_PWRITE` would for one buffer as long as all of
them together. An `off` without `SYS_VECTOR_AT` is EINVAL. 1040 is POSIX's IOV_MAX (1024) and
sixteen entries that a library may put around its caller's own: a header in front, and behind it
room for the end of a message that is longer than the caller asked for. The array is judged
whole before a byte moves, and the order of the refusals is flags and `off`, then the
descriptor, then the count, then the lengths of all entries, then the memory they name. The call is
[[sub-kernel-syscall-dispatch]]'s "Staging". libt and libthyla-rs have `t_vector_io`; Pouch's readv, writev, preadv, pwritev and socket
calls are on it (0085).

**The commit (2026-12-26, `dec-2026-12-26-heap-commit`).** `SYS_BURROW_COMMIT` = 148: `vaddr` (x0, page-aligned), `length`
(x1, rounded up to a page). 0: every page of the range is there and charged, and no touch of it can
be refused until the program changes the range itself. `-T_E_INVAL`: a zero or absurd length, an
unaligned address, a hole, or anything but plain lazy memory that may be written. `-T_E_NOMEM`: a limit or the
machine has no room, and only that. `-T_E_IO`: the thread is to die. Unlike the decommit it answers an errno and is
not confined to the burrow window. libthyla-rs has `t_burrow_commit`; its heap and its `memory` module use it
([[sub-libthyla-rs]]). `SYS__NATIVE_TOP` is 149 and `VIV_NATIVE_CEILING` 148; 147 is held for
`SYS_SRV_PEER_CHILD`.

**Offer and claim (2026-12-22, B-4 vote 5).** `SYS_OFFER` = 144: `end`, an array of
`struct t_offer_file` (`fd`, `rights`; 8 bytes), `count` 1 to 256, `flags` 0; answers a positive
number. `SYS_CLAIM` = 145: `end`, `number`, an array of `struct t_claim_file` (`kinds`, `rights`,
`size`, `fd`, reserved; 24 bytes, read and overwritten), `count`, `flags`
(`SYS_HANDLE_CLOSE_ON_EXEC`, or `SYS_CLAIM_DROP` = 2 alone, with no array). Kinds are
`SYS_OFFER_HYPHA` 1 and `SYS_OFFER_WATERHOLE` 2. The contract is [[sub-kernel-mycelium]]'s.
`SYS__NATIVE_TOP` was 146 then and `VIV_NATIVE_CEILING` 145. libt and libthyla-rs have `t_offer` and
`t_claim`; Pouch has nothing yet.

**The waterhole (2026-12-22, B-4 vote 5).** `SYS_WATERHOLE` = 143: `size`, `flags`
(`SYS_HANDLE_CLOSE_ON_EXEC` or 0), one fd. `BURROW_MAP_SHARED` = 2 is a flag of
`SYS_BURROW_MAP_FILE` (126), for a waterhole and nothing else, and does not go with
`BURROW_MAP_FIXED`. `SYS_WSTAT` of the size sizes one made with 0. The contract is
[[sub-kernel-waterhole]]'s. `SYS__NATIVE_TOP` was 144 then. libt and libthyla-rs have `t_waterhole`
and `t_map_shared`; Pouch has nothing yet.

**The hypha (2026-12-22, B-4 vote 5).** `SYS_HYPHA` = 142: `flags` (`SYS_HANDLE_CLOSE_ON_EXEC`
or 0), `queue_bytes`; answers its two ends in x0 and x1, as `SYS_PIPE` does, but a refusal
keeps its errno. The contract is [[sub-kernel-hypha]]'s. `SYS__NATIVE_TOP` was 143 then and
`VIV_NATIVE_CEILING` 142. The same vote gave 143 to the waterhole and 144 and 145 to offer
and claim. libt and libthyla-rs have `t_hypha`; Pouch has nothing yet.
ENOMEM is also the held limit's answer (I-32, [[sub-kernel-handle]]): from SYS_HYPHA, and
from every spawn whose child may not hold the memory of the files it is given. A call in an
end whose last descriptor another thread closes answers EBADF.
`T_E_MSGSIZE` = 90 came with it ([[abi-errno]]).

**A read of the terminal from the background (2026-12-25, operator votes 10 to 12, PTY-DESIGN 4.2).** No call is
new. A read may stop its caller's group by `tty:ttin` or answer EIO; the wait word of such a stop is `0x157f`, 21 where a
suspend has 20; a take word names the note by `NOTE_TAKE_TTY_TTIN`, bit 21. libt has `WAIT_STATUS_STOPPED_BY`, `WAIT_STOPSIG` and
`T_NOTE_TAKE_TTY_TTIN`, libthyla-rs `t_wait_status_stopped_by`, `t_wait_stopsig` and the take row, Pouch the take row
and SIGTTIN (0086); its `WSTOPSIG` is musl's own.

**A word with two groups in it (2026-12-26, operator vote 7 of that day, PTY-DESIGN 4.3).** No call is added.
`SYS_TTY_SET_FG` takes the group in the low half of its second word, and in the high half, which was refused unless it was
zero, the group that must be in front for the call to seat anything (`TTY_SET_FG_IF`; `-T_E_BUSY` otherwise). libthyla-rs has
it as `t_tty_set_fg_if`; libt has only the old form, which nothing in C has outgrown.

**The note waits (2026-11-03, operator vote 24; 2026-11-04, vote 28).** `SYS_NOTE_WAIT` = 141:
`how` (`NOTE_WAIT_SUSPEND` 0, `NOTE_WAIT_TAKE` 1, `NOTE_WAIT_POLL` 2, `NOTE_WAIT_PENDING` 3),
`set`, `rec_va`, `timeout_ns`, and `x4` = `nfds`, read by the poll form alone. The poll form's
`set` is a mask, `rec_va` a `pollfd *` and zero `nfds` sleeps. It answers the ready count. The
pending form wants the other three zero and answers a take word. A suspend's set
is a mask, with `rec_va` 0 and a negative timeout or EINVAL. A take's is a word: `1 <<
NOTE_BIT_*` for a family, `NOTE_TAKE_TTY_WINCH`, `_SUSP`, `_CONT`, `_QUIT`, `_HUP` in bits
16..20 for one row of the tty family; `kill` and the snares are EINVAL. `rec_va` is a
`struct note_record *` or 0, and a timeout of 0 polls. The call answers 0, or `-EINTR`,
`-EAGAIN`, `-EINVAL`, `-EFAULT` (the note stays queued). `SYS_NOTE_DISPOSE`'s flags word
gained `NOTE_DISP_RESETHAND` 2, `NOTE_DISP_NODEFER` 4 and `NOTE_DISP_MASK(m)` in bits 16..31,
without a fifth register, since the refusal of unknown bits already made the word
extensible. A native handler's `x2` is the row's flags. `SYS__NATIVE_TOP` was 142 and
`VIV_NATIVE_CEILING` 141 then. 140 is `SYS_ACCOUNT` since the aux join brought corona/async-memory
(2026-11-05). libt and
libthyla-rs have `t_note_wait`. Pouch's `0072` carries `__NR_note_wait`. The poll form takes a fifth
register, `nfds` in `x4`: libthyla-rs has `t_note_poll` for it, and `t_notify` for `SYS_NOTIFY`.

**A queued stop under these calls (2026-12-26).** No call and no word is added. A wait under a mask of its own
(`NOTE_WAIT_SUSPEND`, `NOTE_WAIT_POLL`) does not sleep over a queued `tty:susp` or `tty:ttin` that this mask lets in: the
program stops before a descriptor is looked at, and after the cont the wait goes on, unless a fatal note beside the stop
comes first. `SYS_NOTED(NDFLT)` for a stop does not return where the mask that is back lets in a queued note whose default
ends the program: it dies of that note instead of stopping, as at the return of any call. The rule and its mechanism are in
[[sub-kernel-notes]] and [[sub-kernel-jobctl]].

**Merge of main (2026-10-21).** corona/async-memory merged main `cba52ec9f`, so
the three appends above meet: `SYS_JIT_CREATE_SEALED` = 127,
`SYS_ICACHE_SYNC_SPACE` = 128, `SYS_SRV_REGISTRY_NEW` = 134; `SYS__NATIVE_TOP`
is 135 and `VIV_NATIVE_CEILING` 134. Measured on the merged tree, not added up:
**127** live numbers, the span runs to 134 with holes at 26, 30, 43 and
129..133, `syscall_native_switch` has exactly 127 arms, and both set
differences are empty. The deliberate hole is now 129..133 (b3's numbers), and
`syscall.native_holes_unassigned`, then named `native_gap_unassigned`, counts those five.


**The join with main (2026-11-03).** Both lines' appends meet: 129-133 and 135-137 from main, 134 and 138 from this line. Measured on the merged tree, not added up: **136** live numbers, the span runs 0-138 with holes 26, 30 and 43; `SYS__NATIVE_TOP` is 139 and `VIV_NATIVE_CEILING` 138. `syscall.native_holes_unassigned` counts the three holes through the unknown arm, which answers ENOSYS (vote 2026-10-22) and still counts them.


`x8` carries the syscall number, `x0..x5` the arguments, `x0` the result —
deliberately Linux's AArch64 convention, so a ported libc's syscall stub needs
renumbering and nothing else. Userspace issues `svc #0`; the immediate is
ignored at v1.0 and reserved as a future class selector.

Numbers are **append-only and never reused** — with one bounded exception, a
pre-merge collision between two branches, argued under Mechanism. Three of the
110 slots below the span are holes: `SYS_POST_SERVICE` (26), `SYS_SRV_CONNECT`
(30), and `SYS_POST_SERVICE_BYTE` (43), all retired when `/srv` moved from
dedicated syscalls to ordinary namespace operations (stalk-3c). The
device-class-query slot that the last sweep recorded as reserved-but-unbuilt is
now filled: `SYS_FD_DEVCLASS` (80, H-1a) returns a Dev's class character, so
is-a-terminal is `dc == 'c'` (the console) OR `dc == 't'` (a pts slave, H-4d) --
`libthyla-rs::stdout_is_terminal()` is the one wrapper that folds both, since a
program in a session tile is on a terminal exactly as one on `/dev/cons` is. Each
hole carries a comment naming what used to be there. An unknown number returns `-T_E_NOSYS` (`ENOSYS`) rather than terminating the
caller.

Return values follow two conventions and the split is per-syscall, not
per-family: older calls return a bare `-1` for every failure; newer ones return
a negative errno. The errno registry deliberately keeps `T_E_PERM` at 1 so that
`-T_E_PERM` and the bare sentinel are the same value — which means an errno-
returning syscall can never distinguish "permission denied" from "generic
failure", and the header says so, steering POSIX-EPERM contours to
`T_E_ACCES` instead.

`T_E_NOEXEC` is 8, POSIX's `ENOEXEC`, since operator vote 26: a file that resolved and may run
and is not something this kernel can load. It is never the answer for a read that failed
([[sub-kernel-exec]]).

## Mechanism

The ordinary userspace virtual counter fast path omits ISB by default.
Counter values alone do not order adjacent speculative reads. The
device clock in [[sub-libdriver-grant]] selects an ordered read in
[[sub-libthyla-rs]]. Private board builds also select it for sleep.
This introduces no new syscall or change to the shared time page.

### The number space is coherent, and that is verifiable

**123** numbers are live (re-measured 2026-09-23; this section was written at
107 and the appends since are the dated sections at the end);
`syscall_dispatch`'s switch has exactly **123** arms; the two sets are equal
with **both** differences empty. Every mirrored number
agrees across all three copies — there is no case where a name means one number
to the kernel and another to a library. (Re-measured this sweep against the enum
and the dispatch body: each set difference is empty, and no name overlapping a
mirror and the kernel disagrees on its value.)

Compare the *sets*, not the counts. Two lists of equal length can disagree
about their members, so a count match passes vacuously; the empty
difference in each direction is the claim worth making.

That is worth stating precisely because it is *not* guaranteed by anything. It
is the current state, maintained by hand.

The allocated span runs to **125** with **three holes** — 26, 30 and 43, all
`/srv` retirements (it ran to 109 when this section was written; 110..125 are
the Imperium, DMA-segments, PCI, trusted-seat, nonblock and B-1a appends
below).

Four numbers moved the census since the 103-live sweep, and this refresh folded
them in by **re-measuring**, not incrementing — the same "measure, don't guess"
discipline that caught the Rust `T_SYS_` bounds-constant trap below. Three were
appends past the top: **107** (`SYS_BURROW_FROM_HOSTMEM`, V-2) and **108**
(`SYS_HOSTMEM_REFCOUNT`, V-3b-1c-2b; a read-only VA-keyed query returning
[[sub-kernel-burrow]]'s `burrow_total_refs`) from the Warp host-visible-ring arc,
then **109** (`SYS_OPEN_CREATE`, the #50 path-mutation family). The fourth did
not extend the span at all: `SYS_FD_DEVCLASS` (H-1a) took the reserved slot at
**80**, so what the last sweep recorded as four holes is now three. None of the
three appends has a C consumer; the Rust mirror carries all three, the C mirror
none — the subset rule below, visibly holding rather than asserted.

### The libraries are subsets, not copies

Neither mirror carries the whole set, and neither is expected to: the C library
exposes **77** numbers, the Rust library **100**, and each omits what its
consumers do not call. So the invariant that matters is not "the mirrors are
complete" but "where they overlap, they agree" — which holds (re-verified this
sweep on both intersections: no name means one number to a library and another
to the kernel).

**Counting the Rust mirror has a trap in it, and it caught this sweep.** The
Rust side spells *bounds constants* with the same `T_SYS_` prefix as syscall
numbers — the argv count and data caps sit in the same namespace as the calls —
so a census keyed on the prefix returns **102** and two of those —
`T_SYS_SPAWN_ARGV_MAX` and `T_SYS_SPAWN_ARGV_DATA_MAX` — are not syscalls.
The kernel keeps the two categories apart by **form** (an enum for numbers, a
`#define` for bounds); the Rust mirror flattens both into `pub const`, and the
prefix no longer discriminates. Intersect against the kernel's enum rather than
trusting the prefix.

### Nothing pins a mirror to the kernel

The kernel header carries **111** compile-time assertions; the C mirror **50**;
the Rust mirror **43**. Every one of them constrains **its own file**. Across
the mirrors the word "mirror" appears on **84** lines, **23** of them as some
casing of "must mirror". Neither phrase is a mechanism.

(State the method with the figure: those counts are case-insensitive line
counts across the two mirrors plus the poll header. A case-*sensitive* count of
`MUST mirror` gives 11, which read against a case-insensitive predecessor looks
like the phrase halving. It did not — nothing in this census shrank.)

**One record is now pinned (2026-09-29).** `tools/check-spawn-args-mirrors.py`,
run by `tools/build.sh` before any target, lays the spawn record out from the
kernel's field list, cross-checks that layout against the header's own offset
and size assertions, and requires every mirror to match: libt, libthyla-rs and
the pouch patch by name, offset and size, and the Go fork by offset and size
when it is present. It stops the build on a mismatch, on a field without an
offset assertion, on a mirror it cannot parse, and on any Rust repr but one
plain `#[repr(C)]`, however it is spelled (one inside `cfg_attr`, on one line
or several, counts). It also proves it can fail before it passes, by mutating each
source in memory and requiring the comparison to catch every mutation. It was
built because this record had already drifted: the aux-2 merge grew it to 104
bytes, and a mirror left at 96 passed its own assertion while the kernel read
eight bytes past it (#100). The Go fork's committed copy is still that 96-byte
record, and its builds are right only because they compile an uncommitted fix.
Every other record on this surface is pinned by nothing but its comments. Since
2026-10-06 the same check holds the record's tails (`EXT_TAILS`): each kernel
tail struct's offsets asserted, its 8-byte fields named `*_va`, and its in-tree
mirrors matched by name, offset and size, with the same mutations proving it.
The `_va` mutation is generic since thread-model C6: a tail with an address
field has it renamed, and one without (the threads tail) gains an asserted,
sized 8-byte field with no suffix, which the u64 rule must report.

### And the hazard is not only drift; it is concurrent allocation

The sharpest demonstration is a collision that did happen. Two branches
independently allocated the same two numbers — one for the process-creation
pair, one for the JIT pair — both live, both with real consumers.

**Duplicate enum values are legal C.** The merge would have compiled *silently*
and stayed silent until two dispatch cases collided; and fixing the collision is
not fixing the bug, because every mirror carries its own copy of the number.

Which side moved was decided on measured edit cost, not seniority: one side
embedded the literal once, in-tree; the other embedded it three times inside
**patch files** against an out-of-tree dependency rebuilt remotely, each beside
a comment naming the syscall it would no longer be. Editing a patch file is the
riskiest edit in this tree — `patch` trusts the hunk header and silently drops
added lines past it.

**It took five sites, and the fifth is the one that generalizes.** Four were
findable: the kernel enum, the two Rust constants, and a naked `mov x8, #N` in
assembly. The fifth was a constant defined as *"the highest assigned native
syscall number"* — and **it contains no syscall number to grep for.** It is a
*semantic* mirror, invalidated by a renumber of the top because the renumber
moves what it is defined against. Both agents' censuses missed it, and neither
was looking for that kind of thing.

The consequence would have been silent and security-shaped: the phenotype
collision argument is keyed to that ceiling, so a stale ceiling voids the
argument for every row at or below the new value, with nothing failing.

**What caught it was a `_Static_assert` written at the point of the hazard**,
whose message says what to do and why — left by someone who had already lived
the same failure, since the header records that this constant "was previously
written out as a literal in four places and was stale in all four." The
re-check the message demands is itself mechanized: the ceiling-dependent rows
each assert individually, so the compiler adjudicates a bump rather than a hand
scan. This is the one place on this surface where the enforcement is a
mechanism rather than an instruction to a person.

**And the append-only rule survives the apparent violation.** A renumber is
exactly what that rule forbids — but append-only is a property of the
**shipped** number space, and two unmerged branches do not have one shipped
space between them. The rule binds allocation *from* a released ABI; it cannot
adjudicate two branches that allocated concurrently from the same free list.
Nothing prevents the recurrence except that the free list is now shorter.

Apart from the spawn record's check, there is no generator, no shared header,
and no build step that reads one file and checks the other. For every other
record, the enforcement is that a human wrote MUST in a comment.

The clearest statement of this is the poll ABI's slim header, which is worth
quoting because it is entirely correct and draws no conclusion:

> MUST mirror the kernel side; the kernel's `_Static_assert`s pin the layout
> **there**. Drift here would surface as a SYS_POLL ABI mismatch at runtime —
> keep them in lockstep.

It names the asymmetry ("there"), names the consequence (runtime, not build),
and names the remedy as an instruction to a person. The file contains no
assertion of its own. The Rust mirror's `pollfd` says the same thing in the same
shape — the kernel's asserts "pin the kernel side" — and also carries none. Both
happen to be correct today because both spell the fields with types that give
the same C layout.

### Growth is by appended field into a reserved slot, and it has worked

The spawn argument record has grown five times — an identity block, a hardware
allowance block, a page budget, a phenotype-flags word, a debug-flags word —
from 56 bytes to 104,
and every existing caller kept working, because each growth either appended past
the end or claimed a field that was already reserved and required to be zero. The
page budget is the best case: it took over the tail padding slot (`_pad_allow`,
offset 92), so the struct did **not** grow, and every caller that zero-fills the
struct gets the historical behaviour by construction rather than by a
compatibility branch. Twenty offset assertions pin the result, and the one on the
reused slot spends its message explaining that reuse rather than restating the
offset.

**The fourth growth is where the two hazards on this surface meet.** The
phenotype-flags word (VIVARIUM V-1b) was authored at offset 92 — the *same*
`_pad_allow` slot the page budget had already claimed — on a different branch.
That is the concurrent-allocation collision from the number space replayed one
level down, at a struct offset: two branches drawing the last reserved field from
the same free slot, both compiling, the merge the place it surfaces. It was
resolved the same way the number collision was — the aux-2 merge moved the
phenotype word to 96 (growing the struct to 104) and opened a fresh forward-compat
pad at 100 — and the offset assertion on it records that history verbatim, so a
reader is not surprised by a struct that is 104 rather than 96. A `_Static_assert`
at the point of the hazard, again, is the whole mechanism.

**The fifth growth spent the last reserved slot (2026-09-29).** The debug-flags
word of the birth hold took the pad the aux-2 merge had opened at offset 100, so
the struct stayed 104 bytes and a zero-filling caller keeps the old behaviour.
There is no reserved slot left. The next field was to append past the end and
grow the struct, and every mirror with it; instead the record stopped growing
(2026-10-06): `_pad_envp` became `ext_flags`, and a new field rides a tail the
flags announce.

`t_stat` is the same story in the other growth mode. It has grown twice — uid+gid
(A-2a) took it from 72 to 80, then a per-instance device number plus pad (#100)
from 80 to 88 — both **appended past the end**, because a stat result is written
into the caller's buffer and there was no reserved slot to reuse. The device
number is 64 bits, laid over what was the pad after it, so no offset moved and
a reader of the low 32 bits at 80 reads what it always did
([[dec-2026-09-28-t-stat-devno-u64]]); a width assertion pins it. Its size
assertion is unusually loud about the consequence of a growth: the kernel writes
`sizeof(88)` bytes, so a mirror left short *overflows the caller's buffer*, and
the message names the copies that must change in lockstep — libt, libthyla-rs,
the four pouch patches that read the record, and the go-thylacine `Stat_t`
([[abi-t-stat]] keeps the list). The drift hazard is wider here than anywhere
else on the surface, and nothing but that comment binds them.

### The all-or-nothing rule, stated twice and broken once

Oversize arguments get one of two dispositions, and the file is explicit about
which is right for which kind of call.

**Go on** is correct for byte I/O: read, write, pread and pwrite move a longer call
in steps of the 128 KiB transfer maximum ([[sub-kernel-syscall-dispatch]]). A write
returns once all of it is taken. Only the call's whole length is clamped, at
0x7ffff000 as on Linux. Until 2026-12-23 one step was the call, and the caller was to
loop, which a program that takes a short write for a full disk does not.

**Refuse** is correct where a short result is meaningless or dangerous, and the
header argues this twice, in two separate chunks, about two different fields.
The secret-scrub primitive rejects an oversize length with a comment that says
"do NOT silently cap — for a secret-scrub primitive, capping and returning
success would silently retain the tail of the buffer", and names its precedent
set: the console write and the directory read, which reject the same way. The
page budget refuses an over-cap request "never clamped — a silent clamp would
hand back a budget the caller did not ask for and hide the misconfiguration".

The CSPRNG read clamps. See Caveats.

**The accounts behind `SYS_ACCOUNT` (MM-1).** `kernel/account.c` now holds the account tree and its ledger, which [[sub-kernel-accounts]] owns in substance. The call is live for `ACCOUNT_QUERY` on `ACCOUNT_SELF`, and the wrappers are `t_account` in libt and `t_account` and `t_account_query` in libthyla-rs.

**The query's second version (vote M97).** `ACCOUNT_QUERY_VERSION2` (2) names a 192-byte record, the 168-byte query and one `struct account_class` for the fid count at 168 (`struct account_query2`; libt's `T_ACCOUNT_QUERY_VERSION2` and `struct t_account_query2`, libthyla-rs's `ACCOUNT_QUERY_VERSION2` and `AccountQuery2`). Every other record stays version 1. The voucher record (48 bytes) and the funded record (96) came with their operations (MM-2c); libthyla-rs sends them with `t_voucher_create`, `t_voucher_close` and `t_allocate_funded`. All three copies pin the size and the offset, and `tools/test-account-abi.py` compares their bytes ([[abi-memory-account]]).

## Data structures

Thirteen argument and result records cross the boundary, each pinned by size and
per-field offset assertions on the kernel side: the spawn arguments (twenty
offset assertions plus the size assertion, the most-grown record at 104 bytes),
the stat result (88 bytes after two growths), the hardware allowance descriptor,
the PCI info block and its two sub-records, the debug register frames, the peer
identity record, a timespec, and a JIT region descriptor.

The JIT region descriptor and the three JIT numbers (101-103) did not change
when B-2a (2026-10-07) made the region a reservation, but one answer did: a
create no longer allocates or charges anything, so its `-ENOMEM` reports a VMA,
gap or slab failure and never the size of the region. Memory is charged when
a page is first touched, so a JIT over its budget is refused at that touch,
which terminates the Proc as any demand-zero overcommit does (I-32), rather
than at the create ([[sub-kernel-syscall-dispatch]]).

One is pinned only transitively. The hardware window — a base/size pair — has no
assertion naming it, but the descriptor that contains an array of eight of them
asserts that the following field sits at offset 128, which forces each window to
be exactly 16 bytes. That is real pinning, just indirect.

The bounds constants are the other half of the ABI: a 128 KiB transfer step,
a 4 KiB stack-scratch bound that three calls are deliberately held at, a 1 KiB
path maximum, a 256-byte binary name, 512 argv entries in 64 KiB of data, 16
inheritable descriptors.

## Concurrency

`SYS_THREAD_EXIT` (`thread_exit_self`): the `THREAD_EXITING` commit, under
the Proc's thread lock, precedes the clear-child-tid store, and the store cannot
sleep ([[lock-proc-threads]], [[seam-exiting-tails-never-sleep]]).

None owned. These are declarations; the file defines no state and takes no
locks. Concurrency lives in the handlers.

The one ABI-level concurrency statement is negative and worth keeping: the
argument records are copied out of user memory before validation, so a
concurrent peer thread scribbling the same buffer cannot make a checked field
change afterwards. That property belongs to the handlers, but it is what makes
these records safe to describe as records rather than as pointers.

## Invariants enforced

None directly — a header enforces nothing. It *declares* the shapes through
which four invariants are enforced elsewhere:

**I-2** (capability monotonic reduction — still unminted as a note, cited bare
here as [[sub-kernel-caps]] cites it) — the spawn record's capability mask is
documented as advisory: the kernel ANDs it with the parent's own set, so a mask
requesting more than the parent holds is clamped rather than refused, and
monotonic reduction holds structurally rather than by a check. Note that this is
a *deliberate* clamp, in a file that argues twice against silent clamping: it is
sound because the clamp is toward less authority, which is the direction the
invariant wants, and because the caller cannot have been relying on the excess.

**[[inv-i5]]** — the descriptor-inheritance list is documented as accepting only
file handles, precisely because hardware handles must not cross a process
boundary.

**[[inv-i13]]** — every user pointer in every record is a value to be validated,
never dereferenced from the declaration.

**[[inv-i32]]** — the page budget field is the per-process page cap's spawn-time
entry point.

## Error paths

Two conventions, per-syscall. The bare `-1` set predates the errno set, and the
error rollout (`docs/ERRORS.md`, ER-1 to ER-4) converts it call by call; the
header documents which each call uses, individually, in its enum comment. A
caller cannot tell from the number which convention applies.

The unknown-number arm returns `-T_E_NOSYS` (`ENOSYS`, as on Linux) and lets
userspace decide.

## Performance

Not a runtime surface. The one performance-relevant ABI decision is the 128 KiB
transfer maximum, raised from 4 KiB when the measured read ceiling turned out to
be one 4 KiB staging buffer per round trip.

## Prosecution

- **A new syscall appends. It never fills a hole.** The three retired numbers
  and the one reserved number stay unallocated; reuse would silently redirect a
  stale binary's call.
- **A new argument record field appends, or claims a reserved slot that is
  already required to be zero.** Both are proven patterns here; anything else
  breaks a caller that zero-fills.
- **Every appended field gets an offset assertion, not just a size assertion.**
  A size assertion alone passes on a field reorder.
- **A mirror change must be made in all three files in the same commit**, because
  nothing else will catch it. The mirrors are subsets, so "not present" is
  legitimate and indistinguishable from "forgotten". The spawn record is the one
  exception: its mirror check stops the build on a mirror that disagrees.
- **A new spawn-record field needs its own offset assertion.** The mirror check
  takes the layout from those assertions and refuses a field that has none.
- **Enumerate mirrors by what they MEAN, not by what they CONTAIN.** A census
  that greps for the value cannot find a constant that holds the value only by
  *definition* — "the highest assigned number", "one past the last", "the same
  as X". Those are mirrors and they carry no token to search for. The five-site
  renumber found four by grep and the fifth by an assert.
- **A number allocated on an unmerged branch is not allocated.** Duplicate enum
  values compile, so two branches drawing from the same free list collide
  silently and the merge is where it surfaces — after both sides have
  consumers. Check the far branch's tip before taking the next number.
- **Count against the kernel enum, not against the `T_SYS_` prefix.** The Rust
  mirror puts bounds constants in that namespace too.
- **A new oversize bound must choose clamp or refuse deliberately**, and the
  choice is semantic: clamp iff a short result is a complete answer the caller
  can loop on. Refuse otherwise.
- **A bound documented in a mirror must be cited by the right constant name.**
  See Caveats — one is not, and correcting the mirror by looking up the name it
  cites would change the value by 32x.

## Seams

- **The two return conventions converge call by call.** New syscalls use errno,
  and the old `-1` calls move to it in the error rollout's stages
  (`docs/ERRORS.md`, ER-2 and ER-3). Most of SYS_READDIR's and SYS_CHDIR's
  refusals and SYS_STAT's path checks still answer a bare -1 (OPEN-BUGS
  2026-10-20 08:24Z); SYS_WSTAT converted on 2026-10-22. Until a call
  converts, a caller handling both must know which is which per call. One exception, 2026-10-13 (operator vote 6):
  Loom's ENTER and REGISTER answer a descriptor that names no ring with
  `-T_E_BADF`, and an unknown REGISTER op with `-T_E_INVAL`. Since vote 7 the
  same day every Loom refusal is an errno (LOOM.md 8.2a), as the comments on
  libthyla-rs's raw `t_loom_*` wrappers now say.
- **A too-wide argument is refused, never truncated (operator vote 8,
  2026-10-13; ERRORS.md principle 6).** Loom conformed first; a sweep the same
  day brought every native handler in `kernel/syscall.c` under the rule, and
  `tools/check-arg-width.py`, run by `build.sh` on every ramfs bake, fails the
  build on a cast of a raw argument to a narrower type that no full-width
  check precedes. A handler reads an argument in one of four ways. A
  descriptor goes through `sys_hidx_arg`: a value wider than an index becomes
  -1, so the handler gives its own answer for a descriptor that names nothing,
  after any check that precedes its lookup. An unsigned 32-bit word (a count,
  a whence, a protection, wstat's fields, a signal class, rfork's flags) with
  a high bit set answers `-T_E_INVAL`. A signed one (a pid, poll's timeout) goes through
  `sys_s32_arg`, which accepts exactly the sign-extension an `int` binding
  produces, so -1 still means "any child" and "wait forever". Torpor's
  expected value goes through `sys_word32_arg`, which accepts either
  extension: pouch passes it as `int` (musl's lock words are negative) and
  libt as `unsigned int`, and both name the same word. Two narrowings stay on
  purpose, each marked `// width:` where it happens: exits and exit_group
  keep the status's low byte, as Linux does, and pci_claim's high word is the
  ordinal. The Linux phenotype keeps Linux's truncation in the phenotype: a
  T1 row narrows the words Linux's prototype declares 32-bit before the
  renumber, and a T2 shell narrows its own (see [[sub-kernel-vivarium]]).
  `/bin/argwidth-probe` (kernel test `syscall.argwidth_probe`) makes each
  covered call twice, one bit apart, from EL0.
  Before the vote, Loom's handlers cast `loom_fd` to `hidx_t` and `op`, `nargs`
  and ENTER's counts and flags to `u32`, so a high word was ignored: op
  `0x1_0000_0002` routed as op 2, and descriptor `0x1_0000_0005` named the
  caller's own descriptor 5. The other handlers differed. Some refused a high
  word (the PCI IRQ handle bound in `sys_pci_irq_create_handler`, the PTY
  interaction fds in `sys_pty_register_for_proc`, the srv registry's
  `source_fd`, the console episode op, `pci_map_range`'s protection); 37
  descriptor reads in 32 functions and nineteen other words cast it away. A
  postnote to pid `2^32 + self` posted to the caller itself. No authority
  crossed a Proc through a cast (each alias was in the caller's own table or the
  caller itself), but a caller that built an argument wrongly got a different,
  successful request instead of a refusal.
- **The `svc` immediate is unused.** Reserved as a class selector; nothing reads
  it.
- **Environment pass-through at spawn was reserved and never built.** The
  reserved slot is still there, still required to be zero — the environment
  arrived instead as a per-process filesystem, so the slot now guards a design
  that was superseded rather than deferred.
- **The blocking mode of the CSPRNG read does not exist.** See Caveats.

## Caveats

- **libthyla-rs's `host-test` feature (2026-11-04).** Every stub's instruction goes through
  `svc!()` or `svc_noreturn!()`. With the feature, a call answers ENOSYS and a call that
  cannot return stops the test; `_start`, the rfork trampoline and the panic handler are
  compiled out. A build for the guest target with the feature is a compile error. Without
  it the expansion is the old literal: hello-rs's and capacity-probe's guest `.text` are
  byte-identical to the tree before.

- **`stack_base()` (2026-11-04).** libthyla-rs's auxv walk also keeps `AT_STACK_BASE`, for
  the shell's recursion check ([[sub-utopia-parser]]). 0 where no exec said so.

- **The CSPRNG read is the one call that silently caps, and four documents say
  otherwise.** An oversize request is clamped to the 4 KiB scratch bound and
  returns 4096; it is not refused. The header states the bound as a precondition
  without saying what violating it does. The C mirror lists the failure causes
  and omits oversize — accidentally the most accurate of the four. The Rust raw
  wrapper states outright that the kernel returns -1 on an oversized length, and
  the safe wrapper repeats that claim in a comment while separately enforcing the
  bound itself before the call. So the guarantee the documentation describes is
  real — it is just implemented in the library, one layer above the kernel that
  is credited with it.

  What makes this more than a documentation slip is the neighbourhood. The
  secret-scrub primitive twenty-eight lines earlier refuses an oversize length
  and carries a comment explaining that capping a security primitive and
  returning success is the wrong disposition — a comment that cites *the Rust
  wrapper's documented behaviour* as part of its justification, and enumerates
  the sibling calls that reject the same way. The CSPRNG read is not in that
  enumeration, and it is the file's other secret-handling call. The page-budget
  field, added by a much later chunk, argues the same principle again from
  scratch. The rule is stated twice in this one file and the exception is the
  entropy source.

  Nothing is broken today. The only native consumer that calls the raw wrapper
  is the TLS entropy backend, and it checks that the returned count equals the
  requested length — a check that is redundant *against the documentation* and
  load-bearing *against the kernel*. It is the only thing between a large request
  and a partially-randomized buffer, and to a reader who trusts the wrapper's
  documentation it looks like dead code.

- **A constant is correct and its stated source is wrong, in the direction that
  punishes checking.** The Rust CSPRNG module's per-call limit is 4096, which is
  right, and is documented twice as mirroring the transfer maximum, which is
  128 KiB. The bound it actually mirrors is the stack-scratch constant. Anyone
  verifying the mirror against the constant it names would raise it to 131072 and
  land squarely in the silent-cap path above.

- **The blocking mode of the CSPRNG read is documented and unimplemented.** The
  header describes a flags argument where zero blocks until the generator is
  seeded and one returns immediately. The handler range-checks the argument and
  never reads it; an unseeded generator always fails. The handler's own comment
  is honest about this; the header, which is what a userspace author reads, is
  not. The non-blocking constant is defined in two headers, described three
  incompatible ways across four files, and read by nothing.

- **Three enum comments state a name bound of 64 bytes; it has been 256 since
  the on-device toolchain needed absolute paths.** Both mirrors carry 256
  correctly. The stale copies are in the kernel header's own prose, describing
  the calls the bound applies to.

## Internal ownership prerequisite (AS-2a)

Spawn's existing budget stamp now distinguishes process owners from kernel
AddrSpace pins. This changes no syscall number, argument record, errno, grant
or cap: the internal AddrSpace grows from72 to80 bytes with existing offsets
preserved. The private Loom encodings remain reserved and setup remains refused;
[[abi-loom-service]] is still the boundary contract for their later activation.

## Provenance

[[chg-2026-08-03-syscall-abi-sweep]], [[chg-2026-09-05-syscall-abi-census]].

2026-10-28 (vote 28): `SPAWN_EXT_ENV` (bit 2) + `sys_spawn_ext_env` +
`SYS_SPAWN_ENV_DATA_MAX`, and `T_E_2BIG`'s emitter list in `errno.h` names the
tail. No number changed; the record stays 104 bytes.

2026-10-29 (thread-model C7): `SYS_THREAD_SPAWN` starts a thread with its
creator's note mask (operator vote; a semantics change with no number or record
change), and the `SYS_NOTE_MASK` comment says a new thread starts with its
creator's mask and a native exec clears it. libthyla-rs's startup comment now
says every thread inherits main's `pipe` mask. C7-0 added a compile-time check
that `SPAWN_PERM_ALL` is the union of the named bits, none aliasing another.

2026-10-27 (thread-model C6): `SPAWN_EXT_THREADS` + `sys_spawn_ext_threads`
and `SPAWN_PERM_MAY_RAISE_THREAD_BUDGET` (bit 10); `SYS_THREAD_SPAWN` answers
ENOMEM when the user pool refuses the thread's kernel memory. No number
changed; the record stays 104 bytes.

2026-09-16: `SYS_BURROW_DETACH`'s documented `-1` list (syscall.h and the
libthyla-rs `t_burrow_detach` mirror) now states the window refusal it always
had, and the identity arm ARCH 6.5 added: a DMA- or MMIO-backed mapping is
detachable wherever the driver placed it. No number, argument or record changed;
the result for that class of call went from `-1` to `0`.

## Protected PCI windows (2026-09-17)

[[abi-pci-windows]] appends `PCI_MAP_WINDOW` 113 and `PCI_WINDOWS` 114 in kernel,
C and Rust, raising the native ceiling to 114. Linux clock_gettime 113 is handled by the
existing phenotype Tier-2 translator before native dispatch; its former ceiling
assertion is replaced by an explicit collision pin. The old PCI_INFO record and
four-argument whole-BAR map remain unchanged; protected whole-BAR maps now fail.

## PCI endpoint append (2026-09-17)

[[abi-pci-irq]] appends calls 115..120; with the trusted-seat/nonblocking append after them the native ceiling reached 123, with SYS__NATIVE_TOP
124. Kernel/C/Rust records pin event 32 bytes and info 48 bytes. Clock_gettime's
113 collision remains consumed by its Tier-2 phenotype row. Remaining ceiling
assertions compile. MSI-X mode currently fails ENODEV; backend implementation
must precede any support claim.

## Trusted-seat and nonblocking append

[[abi-trusted-seat]] pins native 121/122 and [[abi-native-nonblock]] pins 123.
They took the ceiling to 123 and SYS__NATIVE_TOP to 124. Existing call numbers and Linux
phenotype translation retain their meanings. The 2026-09-21 review changed no
number and no envelope: `seat.h` gained names for the six chord key codes, and
RESTORED is now also accepted in the failed phase ([[abi-trusted-seat]]).

## Behaviour changes on existing numbers (B-0, 2026-09-21)

No number, record or errno changed; three existing calls changed what they
DO, and `syscall.h`'s comments say so. `SYS_CHROOT` and `SYS_PIVOT_ROOT` now
REMOVE every mount entry whose point the new root cannot reach, under the same
lock hold (the #80 mount-table shed, ARCH 9.6.10, [[sub-kernel-territory]]):
nothing resolved from the new root changes, an fd-relative walk from a
directory fd opened before the swap can. Both refuse a non-directory with the
flat -1 -- `SYS_CHROOT` newly (a bad pivot used to wedge resolution until the
caller pivoted back; with the shed it would strip the table for good) -- and
`SYS_PIVOT_ROOT` also refuses a caller with no current root, which is
`SYS_CHROOT`'s to install. Since 2026-12-26 both take a directory that is open
for reading as well as an `O_PATH` one: the root is the same directory, not
opened. Before, the call answered 0 and a 9P server refused every lookup from
that root. The `SYS_PWRITE` O_APPEND note changed with pouch
0040: ports pass the kernel's `OAPPEND` omode bit instead of emulating append
with one seek at open.

## B-1d-v: SYS_MOUNT names one errno (2026-09-25)

No number or record changed. `SYS_MOUNT` (14), a flat -1 call, now also answers
`-T_E_NOTDIR` for Plan 9's `Emount` cases
([[dec-2026-09-25-mrepl-only-at-a-file]], which replaced
[[dec-2026-09-25-sys-mount-emount]]; ARCH 9.6.1): a source whose type differs
from the mount point's, under any flag, and any mount without `MREPL` at a
point that is not a directory. A flagless mount appends here, where Plan 9's
flag 0 is `MREPL`, so at a file it is refused with `MBEFORE` and `MAFTER`. The
final component is never followed, so a symbolic link is a point that is not a
directory; a trailing `/` follows it to its target, unless a file is mounted
on the link itself (the mount wins, and the path is refused). Every other
refusal is still -1, so the call now mixes the two conventions, and its enum
comment in
`syscall.h` (mirrored in libt's `syscall.h` and in `libthyla_rs`) lists which
cause gets which. A caller that tested `rc < 0` is unaffected;
`libthyla_rs::territory::mount` passes the errno through as `NotADirectory` and
keeps mapping -1 to `InvalidArgument`.

## B-1a: SYS_BURROW_RESERVE 124 and SYS_BURROW_PROTECT 125 (2026-09-23)

Two new numbers rather than flags on `SYS_BURROW_ATTACH_LAZY`, per the
2026-06-23 blast-radius precedent; both answer `-T_E_*`, never a bare -1. The
pair took the ceiling to 125 and `SYS__NATIVE_TOP` to 126 (`vivarium.c`'s static assert pins
`VIV_NATIVE_CEILING == SYS__NATIVE_TOP - 1`). Linux `mprotect` is 226, above
the ceiling, so its collision argument is discharged by construction.

`SYS_BURROW_RESERVE(length x0, prot x1, align_log2 x2) -> vaddr / -errno`: a
demand-zero anonymous reservation in the burrow-attach window, minted at
`prot` in {none, R, RW} under a ceiling of RW, its base aligned to
`2^align_log2` (0 = page; else 12..30, `BURROW_RESERVE_ALIGN_MIN/MAX_LOG2`).
Same page rounding and I-32 posture as `SYS_BURROW_ATTACH_LAZY` (pages charged
at fault, the VMA count at reserve; `BURROW_RESERVE_MAX` = the burrow window
since B-1a', spelled numerically in `syscall.h` and pinned equal to
`EXEC_USER_BURROW_TOP - EXEC_USER_BURROW_BASE` by a `_Static_assert` in
`kernel/syscall.c`). Refused: a
prot with X (`-EACCES`, first), W-without-R / other bits / an alignment out of
range / length 0 (`-EINVAL`), over the max / no aligned gap / OOM / the VMA cap
(`-ENOMEM`).

`SYS_BURROW_PROTECT(vaddr x0, length x1, prot x2, flags x3) -> 0 / -errno`:
move every page of the range to `prot` in {none, R, RW} under each mapping's
ceiling; `BURROW_PROTECT_SEAL` (the only flag) also lowers the ceiling to
`prot`, irrevocably. No window confinement and no capability: what may be
protected is decided by the mapping, not by its address or the caller's caps
(attenuation creates no authority; `CAP_JIT` gates the creation of code).
All-or-nothing across several mappings. Refused: X (`-EACCES`, before any
lookup -- so `protect(X)` over an unmapped range is EACCES where `protect(R)`
is ENOMEM, which is how the boundary order is observable), other bits /
W-without-R / unknown flags / an unaligned `vaddr` / length 0 (`-EINVAL`), a
hole or a guard in the range or no room for the split (`-ENOMEM`), a shared-in
/ CODE / hardware mapping or a prot above the ceiling (`-EACCES`).

The prot word is `BURROW_PROT_NONE/READ/WRITE/EXEC` = 0/1/2/4 -- the kernel's
own `VMA_PROT_*` and, by construction, Linux's `PROT_*`; `kernel/syscall.c`
pins all three equal with a `_Static_assert`, which is what lets the phenotype
`mprotect` row pass its word straight through. `EXEC` is named only so its
refusal can be spelled.

Mirrors: the Rust mirror carries both numbers and the constants
(`T_SYS_BURROW_RESERVE` / `T_SYS_BURROW_PROTECT`,
`T_BURROW_PROT_NONE/READ/WRITE`, `T_BURROW_PROTECT_SEAL`; `t_burrow_reserve` /
`t_burrow_protect` in `usr/lib/libthyla-rs/src/lib.rs`), deliberately WITHOUT a
`T_BURROW_PROT_EXEC` -- a constant nobody may pass is not worth mirroring, and
the probe that watches X refused spells it as a literal. The C mirror carries
neither (no C consumer; the subset rule above, still holding visibly).
Consumers: `/protect-probe`, `/protect-guard-child`
([[sub-kernel-protect-witness]]) and the phenotype `mmap` / `mprotect` rows,
which are the first production callers.

## B-1a': behaviour changes on existing numbers -- 38, 83, 84 (2026-09-23)

No number, argument record or errno value moved; three existing numbers
answer differently, and the header comments plus the Rust mirror's doc
comments carry the new contracts.

`SYS_BURROW_DETACH` (38) is the Linux `munmap` form inside the burrow window:
`[vaddr, vaddr + round_up(length))` is removed whatever it cuts -- a mapping
wholly inside goes, one cut at an end is trimmed, one the range lies strictly
inside is split around it (one new mapping), holes are fine, and a range that
maps nothing answers 0 (the exact-match form answered -1 to a wrong base, a
wrong length and a second detach; all three are served or 0 now). The
refusals, still `-1` with nothing changed: the shape (a zero length, an
unaligned base, a span leaving user VA); an out-of-window span that is not a
DMA / MMIO map covered exactly; a JIT code alias anywhere in the range; a
shared-in mapping the range CUTS (whole is fine); no `PROC_VMA_MAX` headroom
or slab for the mapping a split adds. Any length up to the window.

`SYS_BURROW_ATTACH_LAZY` (83) admits any length up to `BURROW_RESERVE_MAX`,
which is the whole burrow window (it was 1 GiB): an untouched reservation
costs nothing, so its size is not the resource. `SYS_BURROW_DECOMMIT` (84)
may span the pieces a protect cut, but every mapping in the range must be a
plain ANON_LAZY one and there may be no hole -- else -1 with nothing changed;
the pagemap's nodes emptied by the release are freed and uncharged with the
pages. The spawn record's `page_budget` is bounded by the user pool
(`proc_page_budget_hard_max()`) rather than a constant, and a `PROC_PAGE_MAX`
/ `PROC_PAGE_HARD_MAX` no longer exists in `syscall.h`'s comments.

Mirrors: `t_burrow_detach` and `t_burrow_attach_lazy` in
`usr/lib/libthyla-rs/src/lib.rs` carry the new doc comments (the range
semantics, the refusal list, the window-sized `BURROW_RESERVE_MAX`); no
constant changed, so the C mirror is untouched. Consumers: `/capacity-probe`
([[sub-kernel-protect-witness]]) is the first caller of the range form from
EL0, and netd's retirement self-test could no longer use a second detach as
its "gone" oracle ([[sub-netd-server]]).

## The identity cape: an x5 flags word and one perm bit ((L), 2026-09-23)

No number changed and no record grew; the operator voted the additive shape
(IDENTITY-DESIGN 3.2, HAUL-DESIGN 4.7). The native ceiling stays 125.

- `SYS_ATTACH_9P` (13) reads **x5 flags**, under the #112 discipline: every
  caller passes it, and the wrappers take it explicitly (libt
  `t_attach_9p(tx, rx, aname, len, n_uname, flags)`, libthyla-rs the same
  with `in("x5")`), so a stale caller cannot leave a register's garbage in
  it silently. The one bit is `SYS_ATTACH_9P_CAPE` (0x2, mirrored as
  `T_ATTACH_9P_CAPE` in both libraries): the session reports the attaching
  principal as every file's owner and its primary gid as the group, keeps
  the server's mode, and sends nothing identity-bearing. `SYS_ATTACH_9P_LOOSE`
  (0x1) stays `SYS_ATTACH_9P_SRV`-only and is refused here with the flat -1,
  like any unknown bit. Every in-tree caller was checked, and no sibling
  tree (the Go port, the libc port, pouch's patches) issues the call raw.
- `SYS_ATTACH_9P_SRV` (52) refuses `SYS_ATTACH_9P_CAPE` in its x4 like any
  unknown bit and admits LOOSE alone: over `/srv` the cape is the poster's
  decision, and only a conn from a DMSRVCAPE service is caped. (B,
  2026-09-24: an operator decision taken before the flag was ever pushed. It
  had been admitted beside LOOSE for a day, and no caller passed it.)
- `SYS_WALK_CREATE_DMSRVCAPE` (0x00800000, bit 23; libthyla-rs
  `T_WALK_CREATE_DMSRVCAPE`) marks a `/srv` service post caped, and is
  admitted ONLY beside `DMSRVBYTE`. `SYS_WALK_CREATE_DMSRV_BITS` (BYTE | BULK
  | CAPE) is the derived mask all three refusals share -- the post branch's
  "only DMSRV bits", and the fd-based and path-based creates' "no DMSRV bit
  on a regular create" (-EINVAL) -- and `SYS_WALK_CREATE_PERM_VALID` derives
  from it, so a fourth bit cannot reach one site and miss another. A static
  assert pins that bit 23 collides with no other perm bit.
- The rules live in two tested predicates beside
  `sys_attach_9p_ends_are_pipes`: `sys_attach_9p_flags_ok(flags, srv)` and
  `sys_srv_post_perm_ok(perm)` (`srv_client.cape_admission` drives both bit
  by bit, including a bit above 32 that a truncation would lose).
- Two handler inners joined `sys_open_create_kpath_for_proc` as
  test-callable entries, the handler thinning to its user-copy:
  `sys_walk_create_kname_for_proc` and `sys_attach_9p_srv_for_proc`. Their
  checks repeat the handlers', so the syscall's answers and precedence are
  unchanged ([[sub-kernel-syscall-dispatch]]).

## Terminal interaction operations and errno

SYS_PTY_REGISTER implements suboperations 16..21 without moving any syscall
number or ceiling. [[abi-pty-interaction]] pins all three mirrors, the 80-byte
state, 24-byte input, offsets, alignments and signed-ID ceiling. The independent
200-byte compiled oracle checks layout; [[sub-kernel-pts]] owns the implemented
role, epoch and watch contract. No live clipboard is supplied by the kernel ABI.

`kernel/include/thylacine/errno.h` is also owned here: each value is pinned by a
static assertion and uses its POSIX number. [[abi-errno]] owns the full registry
and mirror obligations. ENOSPC=28 distinguishes bounded interaction-capacity
exhaustion from allocator failure; libthyla-rs maps it to `Error::NoSpace`. EXDEV=18 (a rename between two
devices), EFBIG=27, EROFS=30 and ENAMETOOLONG=36 joined with the operator's signoff (vote M15,
`dec-2026-11-14-exdev-and-names`); the last three name values servers already sent by value, so they mint no new
ABI value. libthyla-rs maps them to `CrossesDevices`, `FileTooLarge`, `ReadOnlyFilesystem` and `NameTooLong`.
The explicit error range passes unchanged through pouch and libt.

The boot suite's native-marshaller wrapper and counter-boundary injection are
KERNEL_TESTS-only kernel symbols, not added operations or exported user ABI.
The native operation range, record sizes and mirrors remain unchanged. Faulting
STATE/ACK/CHECK pointers and malformed lengths are covered through the actual
marshaller; positive EL0 record transfer remains a distinct qualification step.

The native Rust `pty_observer` adapter consumes these existing records and subops
without reserving new ABI. [[sub-libthyla-rs]] describes locator validation,
explicit revocation and RAII watcher ownership. Runtime application integration
is distinct from compiling that adapter.

The native Rust library now supplies T_SYS_DUP=12 and t_dup, matching the existing
kernel and C ABI. File::try_clone requests its existing rights; the kernel's
subset check remains authoritative. This adds a client wrapper, not a new syscall.

## B-1d: SYS_BURROW_MAP_FILE 126 (2026-09-24)

`SYS_BURROW_MAP_FILE(fd x0, offset x1, length x2, prot x3, flags x4, addr x5)
-> vaddr / -errno`: the native form of DISTRO D-3's three file-map arms, for
the dynamic loader (ARCH 6.5 "Dynamic loading"; the `addr` argument is the
operator's second vote of 2026-09-24, [[dec-2026-09-24-b1d-loader-shape]]).
One flag, `BURROW_MAP_FIXED` = 1; `addr` is read only under it.

- **Without FIXED:** `length` bytes of the file from `offset`, R or R|X, at an
  address the kernel chooses in the burrow window, demand-paged through the
  Image cache. `addr` is not a hint: a nonzero one is `-EINVAL`, because a
  quietly ignored hint is what lets musl ask for an `ET_EXEC` address and fail
  later. fd -1 is `-EBADF`; W is `-EACCES` (there is no writable file
  mapping, [[inv-i36]]).
- **With FIXED:** `[addr, addr + length)` inside the burrow window is mapped
  over whatever the caller held there (a CODE alias or a cut shared-in mapping
  refuses, as munmap does; a refusal changes no mapping and leaves nothing
  charged). An R or R|X file window rides the Image cache; an
  RW file window is an eager private copy; fd -1 is an anonymous demand-zero
  window at none, R or RW (X is `-EACCES`: anonymous code comes only from the
  JIT syscalls, I-42; a nonzero offset is `-EINVAL`).
- **Refused before any lookup:** W|X and X on the anonymous window
  (`-EACCES`); unknown prot or flag bits, W without R, a file map without R
  (`-EINVAL`). Then the arms' own answers: an unaligned offset or addr and
  length 0 (`-EINVAL`), a bad fd (`-EBADF`), a directory, symlink, append-only
  or `O_PATH` handle or a Dev with no read (`-EINVAL`), an unknown file size
  (`-EIO`), a window outside the burrow window or over the length cap, no gap,
  OOM, the VMA cap (`-ENOMEM`), and executable bytes from a Dev that does not
  vouch or a mount marked `MNOEXEC` (`-EACCES`, [[inv-i12]]). The phenotype's
  cores answer Linux's `-EPERM` there; returned natively, `-T_E_PERM` is
  Pouch's flat `-1` and decodes as `EIO` (the `errno.h` rule above), so the
  native entry maps it to `-T_E_ACCES`, POSIX's `mmap` answer.

The prot word is `BURROW_PROT_*` = Linux's `PROT_*`, and `kernel/syscall.c`
pins it equal to `VIV_PROT_*` with a `_Static_assert`, which is what lets the
native entry hand its word to the phenotype's cores unconverted.

Mirrors: Pouch's `src/internal/_pouch_mman.h` (patch 0047) carries
`SYS_thyla_burrow_map_file 126` and `POUCH_BURROW_MAP_FIXED`, pinned by the
sysroot seam check in `tools/build.sh`. libt carries neither the number nor the
flag (no native C consumer; the subset rule), and gains `T_MNOEXEC` (0x10), the
mount flag the deny paths use. The Rust mirror is unchanged.
Consumers: musl's loader through 0047 (`libc.so`), and the device prover
`/pouch-hello-dlopen` ([[sub-pouch-seam]]).

## LR-1: the remote declaration, one attach bit and one perm bit (2026-09-28)

No number changed and no record grew. The operator voted the carrier: the 9P
session, in the cape's shape (HAUL-DESIGN 4.8,
[[dec-2026-09-28-remote-label-carrier-r2]]). The native ceiling is unchanged.

- `SYS_ATTACH_9P_REMOTE` (0x4) on `SYS_ATTACH_9P`'s x5: the attacher declares
  that the session's transport leaves the machine, and `/proc/<pid>/ns` ends
  the line of every mount sourced from the session in ` remote`. Mirrored as
  `T_ATTACH_9P_REMOTE` in both libraries. `SYS_ATTACH_9P_SRV` (52) refuses it
  in x4 like any unknown bit: over `/srv` the poster declares.
- `SYS_WALK_CREATE_DMSRVREMOTE` (0x00400000, bit 22, the next free bit below
  DMSRVCAPE; libthyla-rs `T_WALK_CREATE_DMSRVREMOTE`; libt carries no DMSRV
  bit, by the subset rule) marks a `/srv` service post remote in EITHER mode.
  It joins `SYS_WALK_CREATE_DMSRV_BITS`, so `SYS_WALK_CREATE_PERM_VALID` and
  all three refusals follow without an edit, which is what the derived mask
  was built for. A static assert pins that bit 22 collides with no other perm
  bit, and `srv_client.remote_admission` pins both values.
- It grants nothing. Besides the label, one decision reads it, and only to
  narrow: the resolver contains a link the session serves beneath its mount
  (DISTRO 4.6, 2026-10-06; [[sub-kernel-stalk]]). Nothing that checks
  permission, caches or vouches for exec consults it, and the comments on both
  bits, in the kernel header and in both libraries, say so.
- Callers: Haul, on both paths ([[sub-haul]]), and `/attach-probe`, whose
  real attach now passes CAPE|REMOTE. Its unknown-bit probe moved from 0x4,
  now admitted, to 0x8. Every other in-tree `t_attach_9p` caller passes 0.

The origin (2026-09-29, operator vote 1 of 09-28,
[[dec-2026-09-28-ns-session-root-names]]): both attach calls name the root
they mint by the file its session came over, for `/proc/<pid>/ns` alone.
`SYS_ATTACH_9P_SRV` stamps its connection's namespace name (`/srv/NAME`),
`SYS_ATTACH_9P` its transmit pipe's device spec, `#|`, since a pipe has no
name. No argument, flag or return changed; where each inner stamps is
[[sub-kernel-syscall-dispatch]]'s, what the root carries
[[sub-kernel-ninep-dev9p]]'s.

## SYS_CHDIR's stored name; SYS_ATTACH_9P's ends (2026-10-06)

No number, register or record changed; two operator votes changed what the
calls mean ([[dec-2026-10-06-chdir-physical]],
[[dec-2026-10-06-9p-sessions-ends]]).

- `SYS_CHDIR` stores the name of where the walk landed, so `SYS_GETCWD`
  returns a name with no `.`, `..` or link component (POSIX `getcwd`), and
  `cd link/..` lands where `ls link/..` reads. A directory whose name does not
  walk back to it -- a node a union member shadows, reached through a served
  link in a later member -- fails the call, as a name past the buffer does
  ([[sub-kernel-syscall-dispatch]], [[sub-kernel-stalk]]).
- A session made by `SYS_ATTACH_9P` records the caller as its attaching end
  and an unknown server, so its `/ctl/9p-sessions` counters read as numbers
  only to the caller, the system principal and a hostowner; one made over
  `/srv` (`SYS_ATTACH_9P_SRV`) also shows them to the connection's server
  ([[sub-kernel-ninep-attach]], [[sub-kernel-devctl]]).

## B-2b: SYS_JIT_CREATE_SEALED 127; SYS_LOOM_REGISTER answers -errno (2026-10-07)

`SYS_JIT_CREATE_SEALED(src_va x0, length x1, out_va x2) -> 0 / -errno`
(CAP_JIT, checked first): the kernel copies `length` bytes (1 ..
`JIT_SEALED_MAX`, 1 MiB) from `src_va` into fresh pages, publishes them, and
maps ONE execute-only alias at a random address, written as a u64 to `out_va`
([[dec-2026-10-07-jit-sealed-thunk]]). Errors: `-EACCES`, `-EINVAL` (length),
`-EFAULT` (source unreadable, `out_va` unwritable), `-EAGAIN` (the CSPRNG is
unseeded), `-ENOMEM` (page budget -- a sealed region is charged at creation --
VMA cap, gap or allocator). 127 also named astra's unlanded
`SYS_SRV_REGISTRY_NEW` on her base; B-2 lands first and she renumbers at her
merge, the pre-merge-collision exception under Mechanism. It took the ceiling
to 127, so the next native append, 128, was the first that owed
`restart_syscall` a decision (Linux 128 is `restart_syscall`; [[sub-kernel-vivarium]]).

Existing numbers whose answers changed, no number or record moved:

- `SYS_JIT_CREATE` (101) also answers `-EAGAIN`: each alias goes at an
  independent random address, and none is drawn while the CSPRNG is unseeded.
- `SYS_JIT_DESTROY` (102) also takes a sealed region's VA, the base of its
  one alias; an exec alias of a writable region is still refused.
- `SYS_POSTNOTE` (47) moved from the bare -1 set to the errno set
  ([[dec-2026-10-14-postnote-errnos]]): `-ESRCH`, `-EACCES` (not the caller's
  child), `-EAGAIN`, `-EINVAL`, `-EFAULT`; the name is judged before the
  pid is looked for, so a refused name is `-EINVAL` whatever the target; a
  dead unreaped child answers 0 to a name it may be sent;
  and a self-post of `snare:segv`/`bus`/`ill`/`fpe`/`abort` does not return
  ([[dec-2026-10-14-self-death-snare]]).
- `SYS_LOOM_REGISTER` (67) moved from the bare -1 set to the errno set
  ([[dec-2026-10-07-loom-register-errno]]): `-EBADF` for a `loom_fd` or listed
  fd that is not open, `-EFAULT` for an argument array the kernel cannot read,
  a failed write-behind flush's errno (`-ENOSPC` or `-EDQUOT` when the server
  refused for space, `-EIO` for any other refusal, vote M28; a caught note's
  `-EINTR`, after which the run is still staged), `-EINVAL` for
  the rest. A caller that tested `rc < 0` is unaffected; `libthyla_rs`'s
  `register_handles` / `register_buffers` now map the value through
  `Error::from_syscall_return` instead of answering `InvalidArgument` for
  every failure. Mirrors: `thyla_jit.h`, `libthyla_rs` (`T_SYS_JIT_CREATE_SEALED`,
  `t_jit_create_sealed`, `jit::SealedRegion`).

## gcpark-b: `WAIT_PACKED` and the signalled wait word (2026-10-12)

`SYS_WAIT_PID` (22) takes a new flag bit, `WAIT_PACKED` (8): return the Linux
`wait(2)` word for an exit or a death, and report no stop or continue. The
word itself gained the signalled shape, `signal & 0x7f`, which the kernel now
records for every death by note (docs/ERRORS.md "The wait status";
[[sub-kernel-proc]], [[sub-kernel-death]]). Additive, not an ABI break: a
caller that passes no packing flag still reads the raw status, where a death
reads 1, and the kernel refuses an unknown bit with -1, so a new caller on an
old kernel fails loud instead of reading a raw word as packed. Mirrors: libt
`<thyla/syscall.h>` (`WAIT_PACKED`, `WAIT_IF_SIGNALED`, `WAIT_TERMSIG`),
`libthyla_rs` (`T_WAIT_PACKED`, `t_wait_if_signaled`, `t_wait_termsig`), and
Pouch's `POUCH_WAIT_PACKED` in 0026 ([[sub-pouch-process]]).
## Native C private Loom records

Owns the libt loom_service.h mirror, previously indexed only by the ABI pin.
It declares the same30 constants/10 records as kernel C and Rust, including
provided-buffer create/receipt/return/query layouts. Every field offset and size
is asserted; new pool records also assert eight-byte alignment. No wrappers or
syscall numbers are added, and no private mode is enabled. See [[abi-loom-service]]
and [[sub-kernel-loom]]; tools/check-loom-service-abi.py checks independent bytes.

## Native C Loom ring stubs and burrow stubs (NA-2a, 2026-10-12)

`thyla/loom.h` adds the native C mirror of the ring records in
[[abi-loom-ring]] (params 88, SQE 64, CQE 16, header 64, buffer registration
16). It asserts every field offset, not just the two the kernel pins. It also
adds the three Loom stubs, SETUP 66, REGISTER 67 and ENTER 68, with their
return contracts:
- On the legacy route, setup answers fd or -1.
- On the private route, it answers fd or -errno.
- A params block the kernel cannot read answers -1 before any route is chosen.

libt's `syscall.h` gains stubs for burrow ATTACH 37, DETACH 38, RESERVE 124 and
PROTECT 125. ATTACH answers a vaddr, -1 (a bad length, no free gap, a failed map)
or -ENOMEM (the page cap or the pool); DETACH answers 0 or -errno; RESERVE answers
a vaddr or -errno; PROTECT answers 0 or -errno. It also gains
the prot bits that mirror `BURROW_PROT_*`. Before this, native C reached none of
them. These declarations route nothing and enable nothing: the private routes
stay behind the kernel's qualification lever ([[sub-kernel-loom-bridge]]).
`loom-bridge-probe` is the first consumer, and the only check on these mirrors
against the kernel's own writes. `thyla/loom.h` also mirrors the full opcode list
(NOP 0 .. STATFS 18), which `tools/check-loom-service-abi.py` compares with the
kernel's.

**Width audit round 1 append (2026-10-14).** chroot, pivot_root, unlink and
rename now refuse a descriptor wider than an index like every other
descriptor argument (they had cast it down). A Linux guest's syscall number is
read by its low 32 bits, and a renumbered call returns its registers as Linux
does: only x0 changes.

**Width audit round 2 append (2026-10-14).** The fcntl arm and `viv_sock_row`
convert the descriptor through `(u32)` before `hidx_t`, so a high half above a
bounded low half is dropped by a defined conversion.

## Descriptor numbers in a failed call (2026-10-14, vote 10)

No answer a native caller sees changed. A failed pipe never installs a
descriptor, and SYS_PIPE answered -1 as before (ENOMEM since vote 22 of 2026-12-22, EMFILE
for a full table). For the Linux
phenotype, four answers follow Linux more closely:
- dup3 onto a number another thread's call holds reserved answers EBUSY
  (Linux's own dup2/dup3 errno for that race).
- socket and accept take their number before anything else that can fail,
  so a full table answers EMFILE: before the /net open, and before accept
  blocks. accept used to fail that way only after a peer had connected, and
  socket answered a bare -1.
- fchmodat and mkdirat no longer take a descriptor, so a full table does not
  refuse them.
- close of a reserved number answers EBADF, as it does on Linux.
- connect whose socket a peer thread closed during the handshake, putting
  its own file at the number, answers EIO and leaves that file in place.
  Before, the swap released the peer's file and connect answered 0. If the
  number names nothing a write can reach when the dial is about to be
  written, connect now answers EBADF (it was ECONNREFUSED, from the failed
  write by number).
- bind, listen, accept, connect, getsockopt, sendto, recvfrom and recvmsg on a
  number another call holds reserved answer EBADF. socket() and accept() claim
  their row before they install, so these used to find the row and answer as
  if the socket were there.

The rationale is in [[dec-2026-10-14-descriptor-slot-reservation]].


## SYS_MOUNT and SYS_UNMOUNT answer an errno per refusal (2026-10-19)

No number or record changed. `SYS_MOUNT` (14) and `SYS_UNMOUNT` (15) moved from
the bare -1 set to the errno set ([[dec-2026-10-19-mount-errnos]]; ERRORS.md
"Mount and unmount"). `SYS_MOUNT`: `-EINVAL` for an empty, over-long or
NUL-embedded path and for flags outside the set or naming two placements,
`-EFAULT` for a path the kernel cannot read, the resolver's errno for a point
that does not resolve, `-EBADF` for a source that is not a live readable Spoor
handle (an index of 2^32 or more no longer narrows onto a live handle),
`-ENOTDIR` as before, `-ELOOP` for a cycle and `-ENOSPC` for a full table.
`SYS_UNMOUNT`: the same path answers, and `-EINVAL` when nothing is mounted at
the point. `T_E_NOSPC` (28) joins `errno.h`. (`T_E_DQUOT`, 122, joined it on
2026-11-17, vote M28: a server's quota refusal of a write-behind run crosses
as itself, as ENOSPC does; no new value, Linux's.) A caller that tested `rc != 0` or
`rc < 0` is unaffected. Mirrors: libt's `t_mount` and `t_unmount` comments;
`libthyla_rs` gains `Error::NoSpace`, and `territory::unmount` maps the value
instead of answering `NotFound` for every failure; ut's `unmount` names the
cause, as `bind` and `mount` already did for any code but -1.

## SYS_MOUNT answers ENOMEM; its full table is 1024 entries (2026-10-19)

No number or record changed. The mount table is dynamic
([[dec-2026-10-19-mount-table-dynamic]]; ARCH 9.1): `SYS_MOUNT` answers
`-ENOMEM` (`T_E_NOMEM`, 12) when the kernel cannot allocate the mount's
entries, with the namespace unchanged, and its `-ENOSPC` now means the table
holds `PGRP_MOUNT_CAP` (1024) entries rather than 32. Mirrors: the kernel and
libt `syscall.h` comments and libthyla-rs's `territory::mount` doc
(`Error::NoMemory`, already in its errno map); ut prints the errno's text
(`out of memory`) as it does every other.

The order of the checks is part of the answer. `SYS_MOUNT` judges two
arguments' width before it resolves the point: flags past 32 bits answer
`-EINVAL`, and a source handle index at or above the table size `-EBADF`.
Every other refusal is judged after the point resolves, so a point that does
not resolve answers the resolver's errno even beside a closed handle in range
(ERRORS.md, "Mount and unmount"; audit round 1 F3, which also put the cycle
refusal among `T_E_LOOP`'s emitters and `-ENOMEM` in libthyla-rs's `t_mount`
doc).

## SYS_WALK_CREATE's group is the directory's (2026-10-19)

[[dec-2026-10-19-create-group-from-parent]] (IDENTITY-DESIGN 3.5 F-5): the
group a create sends is the parent directory's, not the caller's
`primary_gid`. The argument record is unchanged; the `SYS_WALK_CREATE` comment
in `kernel/include/thylacine/syscall.h` and libt's `t_walk_create` comment say
so. The mechanism is [[sub-kernel-syscall-dispatch]]'s.

## SYS_WSTAT sets times and answers errnos (2026-10-22)

[[dec-2026-10-22-wstat-times]]: SYS_WSTAT (59) gains `T_WSTAT_ATIME` /
`T_WSTAT_MTIME` (bits 4/5, the file server's clock) and `T_WSTAT_ATIME_SET`
/ `T_WSTAT_MTIME_SET` (bits 7/8, the caller's values), equal to 9P's
`P9_SETATTR_*`. Its argument record grows by one register: x6 points at a
`struct t_timespec[2]` (atime, mtime; the SYS_CLOCK_GETTIME record, 16 bytes
each), read only when a `_SET` bit asks in an otherwise well-formed mask (a
malformed mask is EINVAL before x6 is read). Bit 6 stays reserved. Every refusal
now answers its errno, never EPERM (the -1 alias); the list is in the
`SYS_WSTAT` comment in `kernel/include/thylacine/syscall.h` and in
`docs/ERRORS.md` ER-2. Old callers keep working: a mask without time bits
reads no x6, and a native caller testing `r < 0` sees the same sign. The
mechanism is [[sub-kernel-syscall-dispatch]]'s; the policy
[[sub-kernel-perm]]'s. The C mirror (`usr/lib/libt/include/thyla/syscall.h`)
carries the bits and a `t_wstat` without x6; the Rust mirror
(`usr/lib/libthyla-rs/src/lib.rs`) carries the bits, the same `t_wstat` and
`t_wstat_times`, which sets x6 ([[sub-libthyla-rs]]). Pouch's front end is patch
0063 and the vivarium's is Linux `utimensat` (88); go-thylacine follows in
G12-d.

## The shared anonymous cores are not ABI (2026-11-14, votes 117 + 119)

`syscall.h` declares three more in-kernel cores, `sys_mmap_anon_core`,
`sys_mmap_fixed_anon_core` and `sys_burrow_dontneed_core`, visible to the
phenotype's shell and (through `VISIBLE_IF_KERNEL_TESTS`) to the kernel tests.
None is a syscall: no number, native word or Linux row was added, and the
native `SYS_BURROW_RESERVE` / `SYS_BURROW_DECOMMIT` keep their words and their
-1 returns. Shared anonymous memory is reachable from the Linux phenotype only
([[sub-kernel-syscall-dispatch]], [[sub-kernel-vivarium]]).

## Memory that is there comes with its page tables (2026-12-27)

No number, record or argument changed. Every call that hands out memory which is there when it returns
now puts every last-level entry in before it does, or answers `-T_E_NOMEM` (-12) with nothing mapped
and nothing charged ([[sub-kernel-burrow]], `burrow_fill`; ARCH 6.5). Until then the page tables were
had at the first touch, which has nobody to answer: at an account's limit it ended the program.

| Call | Before | Now |
|---|---|---|
| `SYS_BURROW_ATTACH` (37) | the pages charged; tables at the touch | both charged; -12 for either, -1 for the rest as before |
| `SYS_WEFT_MAP` (82) | -1, or -12 for a refused claim | -12 for the tables too; the share is used up by it. Since 2026-12-29 -12 for all that is want of room: the page budget for what others share in, no VMA, no addresses, no memory for the binding (S29-699, S29-788). -1 is a share that is none |
| `SYS_LOOM_SETUP`, both kinds | -12 for the ring's pages | the same, and for its tables |
| `SYS_DMA_MAP`, `SYS_MMIO_MAP`, `SYS_PCI_MAP_BAR` and its range form, `SYS_BURROW_FROM_HOSTMEM` | -1 for every refusal | -12 for the tables, -1 for the rest |
| `SYS_JIT_CREATE_SEALED` (127) | -12 for the pages | the same, and for the tables |
| `SYS_BURROW_MAP_FILE` (126), a writable window at a fixed address, and the phenotype's `mmap` of that shape | -12 for the copy's pages, what was there kept | the same; and -12 for its tables, when what was there has gone |

A caller that tests `rc < 0` is unaffected. What a call costs is now the whole cost: a program that
compares its account before and after an attach sees up to three pages of tables more. Lazy memory, a
file's read-only mapping and a region that a JIT fills by writing keep their tables at the touch, because their pages
come there too; `SYS_BURROW_COMMIT` (148) is how such memory is had beforehand. Two handlers,
`sys_mmio_map_handler` and `sys_burrow_from_hostmem_handler`, are visible to the kernel's tests for
`mmio_map.comes_with_its_leaves`; the other witnesses are `sys_burrow.memory_comes_with_its_leaves`,
`weft.map_comes_with_its_leaves` and `long_loops.file_copy_has_its_leaves`.
