# ERRORS.md — Thylacine error-code system

Binding. Describes how Thylacine encodes errors across its surfaces:
syscall returns, fault notes, exit statuses, extinction messages, and the
boundary-line translation into POSIX-compatible errno values for pouch
binaries.

This is scripture per CLAUDE.md. Updates require user signoff; the header
files referenced here (`kernel/include/thylacine/errno.h`,
`kernel/include/thylacine/notes.h`'s `snare:*` constants) are the
canonical sources for numeric values + string names.

## Why this exists

Before this scripture: the kernel returned a flat `-1` on most syscall
failures (boundary-line patch `0001-pouch-syscall-seam.patch` maps to
generic `EIO`); explicit `-errno` in `[-4095, -2]` passed through to
userspace; extinction messages were free-form strings; note names were
ad-hoc (`kill`, `interrupt`, `pipe`, `child_exit`); exit statuses
collapsed non-zero to `1`. The result was workable but unprincipled:
greppability was poor, cross-surface consistency required reading
multiple files, and the boundary-line patch had to assume the worst
(generic `EIO`) on the common path.

The user-authorized design (2026-05-26): a single registry that pins
*values* (numeric errno; thematic note names) so every surface that
emits or interprets an error references one source, ABI-stable from
v1.0 forward.

## Design principles

1. **Errno values match POSIX errno numbers.** A Thylacine syscall
   returning `-T_E_INVAL` produces POSIX `EINVAL` in pouch without
   translation. The boundary-line patch's existing
   `[-4095, -2] -> -errno` passthrough works unchanged; we only need to
   stop returning generic `-1`. The motivation: cross-project + POSIX-
   binary compatibility is free; we don't reinvent error semantics.

2. **Errno values are ABI-stable.** Once a value is assigned, it never
   changes. New errors append. Removed errors are reserved (the slot
   stays mapped to a forever-unused name; we don't reuse the number).
   Catches accidental ABI drift via `_Static_assert`.

3. **Fault notes are thematic (`snare:*` family).** Following CLAUDE.md
   §"Thematic naming" — `snare` is the trap/snare that catches the
   thylacine (mirrors how the kernel "catches" a userspace fault before
   the Proc terminates). The colon-separated suffix narrows the fault
   kind. Bounded to `NOTE_NAME_MAX = 16` bytes including NUL.

4. **One registry per category.** Errno values live in
   `kernel/include/thylacine/errno.h`. Fault names live in
   `kernel/include/thylacine/notes.h` (alongside the existing
   `NOTE_NAME_KILL` constant). Exit-status semantics live in
   `kernel/include/thylacine/proc.h` (`exit_status`, `term_sig` and
   the packed wait word); the table from a note to the signal its
   death records lives in `kernel/notes.c` (`notes_death_signal`).

5. **Stratum's `STM_E*` enum is NOT unified with Thylacine's errno.**
   Stratum is a separate project with its own ABI commitments
   (CLAUDE.md §"Stratum coordination"). Thylacine consumes Stratum
   errors via 9P (which translates them across the wire) or via
   Stratum's `libstratum-9p` C ABI (where `stm_status_t` stays as-is).
   The two systems coexist at the boundary; neither subsumes the other.

6. **An argument that does not fit its declared width is refused, never
   truncated** (operator vote, 2026-10-13). Every syscall argument
   arrives in a 64-bit register. libt's Loom wrappers declare `long` and
   `unsigned long` and libthyla-rs's declare `u64`, so the caller's
   whole value reaches the kernel. A handler that reads a 32-bit
   descriptor, count, op or flags word refuses a value whose high bits
   are set; it does not cast them away. A cast turns a caller's bug into
   a different, successful request: an entries count of 2^32+8 would
   make an 8-entry ring, and a descriptor of 2^32+5 would name the
   caller's descriptor 5. A descriptor that does not fit answers
   `-T_E_BADF`, as a descriptor that names nothing does (a handler that
   still answers a dead descriptor with ER-3's flat -1 answers a
   too-wide one the same way); every other argument answers
   `-T_E_INVAL`. A handler that checks something before its descriptor
   lookup keeps that order: the too-wide descriptor is turned into an
   index that names nothing, and the lookup refuses it. Linux, 9front
   and Zircon truncate instead; the C declaration there is the narrow
   type, which libt's is not. A wrapper that declares a narrower signed
   type sign-extends it, so a 32-bit word with bit 31 set arrives with
   its high bits set too. A signed argument (a pid, a timeout) is
   therefore accepted as exactly that sign-extension, and a 32-bit word
   compared bit for bit (torpor's expected value, which pouch passes as
   `int` and libt as `unsigned int`) in either extension. A negative
   descriptor sentinel a handler accepts (the walk-from-root -1) is
   compared at full width before the lookup. The sweep of 2026-10-13
   brought every native handler under the rule, and
   `tools/check-arg-width.py` fails the build on a narrowing cast of a
   raw argument that no full-width check precedes. The Linux phenotype
   keeps Linux's truncation: the vivarium narrows the words Linux
   declares 32-bit before a native handler sees them (VIVARIUM.md).

## Errno registry

The canonical source is `kernel/include/thylacine/errno.h`. The values
below are the v1.0 set; additions append (no renumbering).

| Name           | Value | POSIX equiv  | Meaning |
|---|---|---|---|
| `T_E_OK`        | 0     | (success)    | Operation succeeded |
| `T_E_PERM`      | 1     | `EPERM`      | Operation not permitted (capability check failed). **DO NOT RETURN FROM A SYSCALL HANDLER** — `-1` collides with pouch's flat-error sentinel; use `T_E_ACCES` instead. The name remains for translation-from-userspace code. See errno.h for the full rationale. |
| `T_E_NOENT`     | 2     | `ENOENT`     | No such file or namespace entry. Also `SYS_SEAT_IMPORT` of a share that is unregistered, already imported, a dead peer's or another peer's: one answer for all four, so the import never says which (operator vote M84, 2026-12-14) |
| `T_E_SRCH`      | 3     | `ESRCH`      | No such process (a pid-addressed op names no live Proc; the PTY-1 `setpgid`/`getsid` contour; `SYS_POSTNOTE` to a pid nobody holds) |
| `T_E_INTR`      | 4     | `EINTR`      | A blocking wait was interrupted by a deliverable **caught** note before its condition became true (item 11 / note-interruptible waits). Distinct from the terminate latch: `thread_die_pending` unwinds a wait to KILL the Thread, `T_E_INTR` unwinds it so a caught note (a Linux-phenotype `sigaction` handler, a Pouch handler, or a native self-managing notes-fd reader that declared the note) is delivered at the EL0-return tail while the Thread lives. The kernel re-issues a restartable call when the delivered note's row carries restart (`SA_RESTART`, or `NOTE_DISP_RESTART`), so that caller never sees it (operator vote 19, 2026-11-03). Otherwise the caller gets `EINTR`, and a self-managing reader always does, draining its fd and re-issuing the wait itself (ARCH 8.8.3, VIVARIUM 6.22). Slot 4 was the last free low errno; operator-ratified 2026-08-18 (Q3=A) |
| `T_E_IO`        | 5     | `EIO`        | I/O error (storage, device, network). Kernel-originated for a PCI function that fails its setup inside `SYS_PCI_CLAIM`: an undecodable BAR, a malformed capability list, a transport that does not reset, an MSI-X table that does not read back (operator vote M90, 2026-12-14) |
| `T_E_2BIG`      | 7     | `E2BIG`      | Argument list too long — the argv/envp asked for does not fit the new image's frame budget. Distinct from `EINVAL` in the way a caller acts on: `EINVAL` says the request was malformed and retrying it verbatim is pointless, `E2BIG` says it was well-formed and too large, so splitting it will work (which is what `xargs` exists to do). Appended for the LINEAGE L-6c envp projection (#140), the commit wiring its first consumer, under the 2026-08-03 signoff (#142). Emitted by the ENVIRONMENT bounds only (`EXEC_ENV_MAX` / `EXEC_ENV_DATA_MAX`, in both the `/env` projection and the vivarium `envp` walk, and the `SPAWN_EXT_ENV` spawn tail's: its block past `EXEC_ENV_DATA_MAX`, a value past `ENV_VALUE_MAX`, more than `ENV_MAX_ENTRIES` names); the neighbouring **argv** bounds still answer `T_E_INVAL`, because that is a landed native ABI (`SYS_EXECVE`, L-2a) whose error code is its own deliberate decision, reserved to the #142 rollout rather than changed as a side effect of adding envp |
| `T_E_NOEXEC`    | 8     | `ENOEXEC`    | Not a runnable image: the file resolved and may be executed, and it is not something this kernel can load (empty, over `EXEC_FILE_MAX`, not an ELF, another machine's, malformed, or shorter than its headers say). `execve` and `SYS_SPAWN_FULL_ARGV`. A shell reads it as "run this as a script", so it is **never** the answer for a read that failed, which travels as itself, nor for a refused allocation, nor for a well-formed image the kernel refuses by policy, which reads `T_E_ACCES` (operator vote 33, 2026-11-05). A well-formed image the loader cannot take for other reasons stays here: too many segments, a segment of zero size, a segment that is write-only. It is `T_E_LIBBAD` when the interpreter is at fault (operator vote 26, 2026-11-04) |
| `T_E_LIBBAD`    | 80    | `ELIBBAD`    | A good program whose interpreter is not a runnable image: empty, text, another machine's, or itself dynamic. `execve` answers it, and a shell reports it rather than run a binary as a script. A malformed `PT_INTERP` is the program's own fault and stays `T_E_NOEXEC`. Linux's value and name: POSIX has neither (operator vote 32, 2026-11-04) |
| `T_E_BADF`      | 9     | `EBADF`      | Bad handle / fd. Also the private Loom service's WALK whose source fid an LOPEN has opened: refused at submit, before any Tgetattr or Twalk reaches the server, because 9P walks only from a fid not opened for I/O (walk(5); operator vote 2026-10-15). Also `SYS_SEAT_IMPORT` naming a handle that is not the seat service's accepted connection (operator vote M84, 2026-12-14) |
| `T_E_CHILD`     | 10    | `ECHILD`     | No child processes — a wait names no matching child. The termination condition of every reap loop, which is why the near-miss answers will not do: a bare `-1` reads to a Linux guest as `EPERM`, the #100 class of wrong answer. Appended for the LINEAGE L-6b `wait4` row. `wait_pid_for`'s two `-1` conditions (no matching child; a #811 death-interrupted sleep) both map here — sound because the death path returns through the sync-from-EL0 tail, where `el0_return_die_check` is noreturn on the die branch, so no observer can tell them apart |
| `T_E_AGAIN`     | 11    | `EAGAIN`     | Resource temporarily unavailable (queue full, e.g. `SYS_POSTNOTE` to a full note queue; would block) |
| `T_E_NOMEM`     | 12    | `ENOMEM`     | Out of memory. `SYS_PIPE` answers it when there is none for the pipe, as `SYS_HYPHA` and `SYS_WATERHOLE` do (operator vote 2026-12-22); `SYS_DMA_CREATE` also when what a board keeps for its devices is used up or could not be had, and `SYS_DMA_MAP` and `SYS_DMA_SEGMENTS` when 64 MiB of buffers have been told to drivers whose device the kernel cannot stop (ARCH 6.3); Pouch's `pipe` and the phenotype's `pipe2` report that as `ENFILE`, as Linux does |
| `T_E_ACCES`     | 13    | `EACCES`     | Permission denied (rights check failed; W^X violation; an image with a W+X segment or an executable stack, from `execve` and `SYS_SPAWN_FULL_ARGV`, operator vote 33; `SYS_POSTNOTE` to a Proc that is not the caller's child, which Pouch's `kill` and the phenotype's report as `EPERM`; a file mapping of a descriptor not open for reading, as Linux's `mmap`, where one naming nothing or opened `O_PATH` is `EBADF`, natively and in the phenotype -- audit round 32, operator vote 116; a hardware create refused its authority -- `SYS_MMIO_CREATE`, `SYS_IRQ_CREATE`, `SYS_DMA_CREATE`, `SYS_DMA_CREATE_WEAVE`, `SYS_DMA_CREATE_GPU_BO`, `SYS_PCI_CLAIM`, `SYS_PCI_IRQ_CREATE` and `SYS_SEAT_IMPORT` with no `CAP_HW_CREATE`, a resource outside the caller's narrowed allowance, or a revoke of that allowance that wins the race to the handle's commit, 2026-12-14; and `SYS_SEAT_IMPORT` from a Proc that is not the designated seat service, operator vote M84) |
| `T_E_FAULT`     | 14    | `EFAULT`     | Bad address (uaccess fault on user VA) |
| `T_E_BUSY`      | 16    | `EBUSY`      | Resource busy (lock contention, e.g. `/proc/<pid>/mem` after its eight busy tries; mount-busy). Also a hardware resource another owner holds: an MMIO range that overlaps a claim, a kernel reservation included (`SYS_MMIO_CREATE`); an INTID already claimed or held by a PCI function's routing, the MSI pool or the kernel (`SYS_IRQ_CREATE`); a claimed PCI function (`SYS_PCI_CLAIM`) (operator votes M84 and M91, 2026-12-14). Also a terminal that another group than the one named has in front (`SYS_TTY_SET_FG`, PTY-DESIGN 4.3). Also a `SYS_RENAME` or `SYS_UNLINK` that resolved its names 40 times and each time found that another thread of its Proc had changed under it what they mean (a mount, the root, the working directory); nothing was changed |
| `T_E_EXIST`     | 17    | `EEXIST`     | Already exists (mount over existing point; create-excl) |
| `T_E_XDEV`      | 18    | `EXDEV`      | Cross-device link: a rename whose two directories are on different devices -- two Devs, or two dev9p sessions. `SYS_RENAME` answers it before the rename's own Dev op, before a Dev's missing rename slot (`EOPNOTSUPP`) and before its permission checks, as Linux refuses a cross-mount rename before it asks the file system; `mv` reads it as "copy, then remove". Loom's `RENAMEAT` and `LINK` answer it when the directory that the op takes (what is mounted on the handle's, LOOM.md 8.5.1) and the other one, or `LINK`'s file, are on two devices -- another session or Dev, whichever side it is -- before any change reaches the wire; the refusal of an SQPOLL ring and of a bad name stand before it. A server answers it too, by value (the Mac app, for a rename between two shared folders). Kernels before it answered `EINVAL`, or `EOPNOTSUPP` when the source directory's Dev had no rename slot (#80's seam). Operator vote M15, 2026-11-14 (`dec-2026-11-14-exdev-and-names`) |
| `T_E_NODEV`     | 19    | `ENODEV`     | The backing endpoint disappeared (the Loom device-gone terminal CQE; MENAGERIE §10): the answer to every Loom op in flight when the server went, and to every one submitted after it, on that server's handles or on a directory that has its tree mounted on it (operator votes M107 and M112, 2026-12-21; a synchronous call still answers `EIO`), and on a private service ring to every request and to the `CONNECT` itself when the server hung up between two frames (operator, 2026-12-25; a stream torn inside a frame answers `EIO`); also a file mapping of a file whose Dev backs none (`Dev.may_back_mapping` unset: Linux's answer for a driver with no mmap; operator vote 113) or of a terminal, a socket's data or a readiness file, for which Linux has no mmap either, except that the Linux phenotype maps `/dev/zero` as anonymous memory, as Linux does (vote 115). Also `SYS_PCI_CLAIM` of a device id no function carries, an over-large ordinal included (operator vote M84, 2026-12-14) |
| `T_E_NOTDIR`    | 20    | `ENOTDIR`    | A path prefix component is not a directory, so resolution cannot continue through it (`/bin/ls/foo`). Computed from the `QTDIR` bit BEFORE the X-search, so the answer does not turn on the meaningless x bit of a non-directory. Nine producers. Four share that rule: `stalk`'s real-component gate (#79); `stalk`'s `.`/`..` gate, since both are path components and the position they resolve in must be a directory too (#81); `stalk`'s trailing-slash gate, where the separator asserts the whole path names a directory (#82, POSIX 4.13 — three sites, since two success exits skip the quarry); and the calls that take a directory by a descriptor and one name in it (`SYS_WALK_OPEN`, `SYS_WALK_CREATE`, `SYS_UNLINK`, `SYS_RENAME`), on the type of the descriptor's file (#80, #81). The `.`/`..` gate reads the tip UNCROSSED and the trailing-slash gate the quarry CROSSED — they ask different questions (where resolution stands vs what the path names), see `docs/reference/104-stalk.md`. The fifth is `SYS_MOUNT`'s Plan 9 `Emount` (ARCH §9.6.1, operator votes 2026-09-25, as Linux answers a bind of a file over a directory): the source's directory-ness differs from the mount point's, or a mount without `MREPL` names a point that is not a directory. `SYS_MOUNT`'s other refusals are still `-1`, and that includes a trailing `/` on a point that is not a directory: `stalk`'s trailing-slash gate refuses the path before the type check runs, and a resolution failure is `-1` in this call. The sixth is `SYS_OPEN` and `SYS_OPEN_CREATE` with a starting handle that is not a directory, whatever the path (operator vote 2026-12-22): a path made of slashes used to open that file again, with new rights. The last three are the Linux phenotype's (VIVARIUM): a trailing `/` on an `unlinkat` without `AT_REMOVEDIR` or on either `renameat` path, `getdents64` on a descriptor that is not a directory, and `openat` with `O_DIRECTORY` on a file |
| `T_E_ISDIR`     | 21    | `EISDIR`     | Is a directory — the operation names a directory where a non-directory is required. Named with user signoff at #50 (2026-08-25); mints NO new ABI value: a server-side `EISDIR` (Stratum, on write-opening a directory) already reached EL0 through the `[-4095,-2]` Rlerror passthrough. Kernel producer: `SYS_OPEN_CREATE`'s lexical leaf rows — a create against a trailing-slash / `.` / `..` / root leaf (the Linux `open_last_lookups` rows), answered before any RPC |
| `T_E_INVAL`     | 22    | `EINVAL`     | Invalid argument. The hardware creates answer it for bad rights, a bad, out-of-bound or RAM range, a DMA size of 0 or past its envelope, an SGI, a PPI or an INTID past the GIC, a PCI device id past 16 bits, and an imported share of an inadmissible kind (operator votes M84 and M91, 2026-12-14) |
| `T_E_NFILE`     | 23    | `ENFILE`     | Too many files open in system: a 9P session's fid table is at its cap (4096), every slot bound, or held for the directory of a `mkdir` that the server has not answered yet (no walk waits for that slot, since the caller of the `mkdir` may be stopped), so a walk naming a new fid cannot take one: no reply owed would free one, no fid is queued to the closer, and the kernel's parked directory fids and idle image entries on the session were given back first; or, for a Proc that is not exempt, the slots in use reach the reserve boundary (4096 - 256) with no reply owed to, and no fid queued for, a request of a Proc that is not exempt, after one pass giving the kernel's fids back -- the TCB's own requests are not waited for, since they may keep the boundary busy without a pause (ARCH 21.12 parts 6 and 7; vote M52, `dec-2026-11-25-fid-table`, 2026-11-25; vote M76, 2026-12-10; vote M95, 2026-12-15; vote M114, 2026-12-22). The table is shared by every Proc on the session. It was `EIO` before, which programs read as a device fault. A server's own `ENFILE` crosses by value: Stratum answers an attach with it when that would give one connection more than 16,384 datasets numbered 0x8000 or above (their files' `qid.path` takes its prefix from a table of the connection). It is also the Linux phenotype's `pipe2` answer when the pipe itself cannot be made, as Linux answers (vote M81, 2026-12-14); a full handle table there stays `EMFILE`. |
| `T_E_MFILE`     | 24    | `EMFILE`     | Too many open files: the phenotype's per-Proc socket table (`VIV_SOCK_MAX`) is full, or no handle slot at or above a `SYS_HANDLE_DUP_LOWEST` floor is free (B-3b; dup, `F_DUPFD`), or `SYS_ACCOUNT`'s CHILD has no slot for its new handle, or a walk naming a new fid would pass its Proc's fid share (1024 over every 9P session, ARCH 21.12 part 5; vote M76, 2026-12-10). Every call that installs a handle answers it when the Proc's handle table has no free slot (operator vote M75, 2026-12-10): the opens, walks and creates, pipes, dups, the attaches and accepts, the hardware creates. A hardware create whose allowance was revoked answers `EACCES` instead, full table or not |
| `T_E_NOTTY`     | 25    | `ENOTTY`     | Not a terminal: the phenotype ioctl shell (C2-k1b) answers it for a `TC*`/`TIOC*` request on a non-tty fd and for any request the terminal surface does not serve; `isatty()` reads it as "not a tty" |
| `T_E_FBIG`      | 27    | `EFBIG`      | File too large. A server's `EFBIG` (the Mac app's `snarf` past 16 MiB) crossed by value before this name; named with signoff (vote M15, 2026-11-14), minting no new ABI value, as `T_E_ISDIR` |
| `T_E_NOSPC`     | 28    | `ENOSPC`     | No space left. Kernel-originated for these causes: a bounded resource capacity exhausted (HI-1 terminal interaction bindings, exhausted IDs, a private Loom ring's request book); a mount into a Territory whose mount table is at its cap (`SYS_MOUNT`, ARCH 9.1); a memory account's child past the tree's depth (`ACCOUNT_CHILD`, SHARED-MEMORY-ACCOUNTING 14); a full hardware claim table -- 32 MMIO ranges, 8 PCI functions -- or a used-up PCI BAR window (`SYS_MMIO_CREATE`, `SYS_PCI_CLAIM`; operator vote M89, 2026-12-14, as `srv_domain_create`'s limit). A server's ENOSPC (a full pool) crosses by value, as it always has. Named by the operator's vote of 2026-10-19 (`dec-2026-10-19-mount-errnos`) |
| `T_E_ROFS`      | 30    | `EROFS`      | Read-only file system. A server's `EROFS` (the Mac app's read-only shared folder, for the changes the kernel's own mode check passes on) crossed by value before this name; named with signoff (vote M15, 2026-11-14), minting no new ABI value |
| `T_E_NOSYS`     | 38    | `ENOSYS`     | Function not implemented (placeholder syscall slot or unimpl path), and the answer to a syscall number the kernel does not know (operator vote 2026-10-22, `dec-2026-10-22-unknown-syscall-enosys`; kernels before it answered a bare -1, see "Unknown syscall numbers") |
| `T_E_PIPE`      | 32    | `EPIPE`      | Broken pipe (write to closed pipe/socket) |
| `T_E_RANGE`     | 34    | `ERANGE`     | Numerical result out of range |
| `T_E_NAMETOOLONG` | 36  | `ENAMETOOLONG` | File name too long. A server's `ENAMETOOLONG` crossed by value before this name; named with signoff (vote M15, 2026-11-14), minting no new ABI value. `SYS_CHDIR`'s over-long path wants it and does not answer it yet (OPEN-BUGS 2026-10-20 08:24Z) |
| `T_E_NOLCK`     | 37    | `ENOLCK`     | No lock available for a reason other than another owner's lock: `SYS_FILE_LOCK` on a file whose Dev serves no locks, a Proc whose lock table is full (I-32), or a server that answered ERROR/GRACE or hit its own bound (B-3h, ARCH 9.6.11; operator votes 34-35, 2026-10-29), or a take when the server has no room for writes to the file that must land before it and the wait for some gave up (LARDER-DESIGN 12.6; they stay staged, and the take can be tried again; operator vote 54, 2026-12-30), or a lock that needs a fid of its own when the Proc's fid share is used or the session's table is full (ARCH 21.12; operator vote M113, 2026-12-21) |
| `T_E_NOTEMPTY`  | 39    | `ENOTEMPTY`  | Directory not empty. The kernel answers it for an `rmdir` whose last component is `..`, before any server is asked (IDENTITY-DESIGN 9.3.1); for any other directory it is the server's, which crossed by value before this name. Named with signoff (vote 223, 2026-12-25) |
| `T_E_LOOP`      | 40    | `ELOOP`      | Symlink resolution did not terminate, or terminated on a link the caller refused to follow. FOUR emitters share the code. Two are the resolver's, as on Linux (DISTRO D-1, user-signed-off 2026-08-05): (1) the resolver exceeded `STALK_MAX_FOLLOWS` (40) -- a cycle, or a chain deeper than the bound; (2) the final component is a symlink and the open passed `SYS_WALK_OPEN_NOFOLLOW`, or is `SYS_WALK_OPEN`, which never follows one, **without** `T_OPATH`, i.e. Linux `O_NOFOLLOW` semantics: the caller asked for not-a-symlink and got one, and a symlink cannot be opened for byte I/O. With `T_OPATH` the same flag instead RETURNS the link (the v1.0 `lstat` spelling) and no error is raised. A trailing `/` overrides the flag entirely (POSIX 4.13), so `link/` follows and can answer `T_E_NOTDIR` instead. (3) SYS_MOUNT refuses a mount that would close a cycle in the mount graph, I-3 (operator vote 2026-10-19; "Mount and unmount" below). (4) the resolver looked more than 40 times at what a peer thread's mounts and unmounts changed under one walk, each time between two of its looks |
| `T_E_NOTSOCK`   | 88    | `ENOTSOCK`   | Not a socket: a socket call names an fd with no socktab entry (a plain file, or a socket whose entry was dropped) |
| `T_E_MSGSIZE`   | 90    | `EMSGSIZE`   | Message too long: a write to a hypha of more than its largest message, which `fstat` reports as the block size. Nothing was sent. Named in the ratified `docs/BROWSER-IPC-DESIGN.md` section 4 (operator votes 2026-12-22). Also the phenotype's `recvmsg` with more than 1024 entries, as on Linux, where `readv` says `EINVAL` (vote 223) |
| `T_E_PROTONOSUPPORT` | 93 | `EPROTONOSUPPORT` | Protocol not supported: a `SOCK_*` type or `IPPROTO_*` the `/net` tree has no directory for |
| `T_E_OPNOTSUPP` | 95    | `EOPNOTSUPP` | Operation not supported. Reserved, append-only: its first emitter (`SYS_TTY_SIGNAL`'s stop class) became live at PTY-1f; `SYS_WSTAT` answers it for a Dev with no metadata slot (G12, 2026-10-22); kept for future not-yet-supported dispositions |
| `T_E_AFNOSUPPORT` | 97  | `EAFNOSUPPORT` | Address family not supported: everything that is not `AF_INET` (`AF_INET6` included) |
| `T_E_ADDRINUSE` | 98    | `EADDRINUSE` | Address in use: netd refused an `announce` for the port; reported by `listen()`, where the announce happens, not `bind()` |
| `T_E_CONNABORTED` | 103 | `ECONNABORTED` | Connection aborted before it was handed back: an `accept()` whose listen fid produced a connection the data open then refused |
| `T_E_ISCONN`    | 106   | `EISCONN`    | Already connected: a second `connect()` on a connected socket |
| `T_E_NOTCONN`   | 107   | `ENOTCONN`   | Not connected: `getpeername()` / `shutdown()` on a socket that never connected |
| `T_E_TIMEDOUT`  | 110   | `ETIMEDOUT`  | Operation timed out |
| `T_E_STALE`     | 116   | `ESTALE`     | Stale file handle: the file a fid named has died (Stratum answers it for an unlinked file's fid), or a fidless cached open's re-walk no longer reaches the same `qid.path` and generation, so `SYS_FILE_LOCK` or `SYS_WSTAT` cannot name its file (B-3h). Also what a server answers for its own dead handle when its client must tell that from a lost link: `tapestryd`'s present on a dormant pixel generation and HIN1's `BadHandle` (operator vote 2026-11-04 (66)), and `tapestryd`'s answer to a request on graphics memory that must be allocated again, because a stall of the GPU used up the one export the host gives it (operator vote 2026-12-24 (M128)). And a memory account named by an incarnation that is not its own, on `SYS_ACCOUNT` or the spawn account tail (operator vote 2026-11-05 (76)), where 0 on a handle stays `EINVAL`. Signed off with PX-22 (operator vote 2026-10-18 (28)); a server's ESTALE crosses by value |
| `T_E_CONNREFUSED` | 111 | `ECONNREFUSED` | Connection refused: netd rejected the dial, or the data open failed after the connect verb was accepted |
| `T_E_DQUOT`     | 122   | `EDQUOT`     | Disk quota exceeded. A server's `EDQUOT` crossed by value before this name; named with signoff (vote M28, 2026-11-17), minting no new ABI value, because a refused write-behind run reports it unchanged, as `ENOSPC` |
| `T_E_CANCELED`  | 125   | `ECANCELED`  | Operation canceled (Loom LINK-chain cancel: a CQE for a linked SQE dropped when an earlier link failed) |

The values follow Linux's errno numbering (which musl + glibc agree on
for AArch64). Pouch's `bits/errno.h` is unchanged; the boundary-line
patch's `__syscall_ret` already passes `-errno` in `[-4095, -2]`
through to set userspace `errno`.

**Adding a new errno** (per-chunk discipline):
1. Append to `errno.h` with the next-available value (don't gap-fill
   reserved slots; just pick the next POSIX errno number you need).
2. Append a row to the table above.
3. Update CLAUDE.md's audit-trigger row "Errno ABI surface" if the new
   code is referenced by a load-bearing surface.
4. The kernel-side syscall handler returns `-T_E_<NAME>` instead of
   `-1`; the boundary-line patch needs no change.

**Removing a name**: forbidden at v1.0. If a code stops being used,
delete it from the table but reserve the value in the header
(`/* reserved; was T_E_X */`).

## Fault-note naming — the `snare:*` family

The canonical source is `kernel/include/thylacine/notes.h`. Each name
fits within `NOTE_NAME_MAX = 16` bytes including the NUL terminator.

| Name              | Length | POSIX-equiv signal | Cause |
|---|---|---|---|
| `snare:segv`      | 10+1   | `SIGSEGV`          | EL0 data/instruction fault on a VA with no covering VMA, or W^X / permission violation |
| `snare:bus`       | 9+1    | `SIGBUS`           | EMITTED. (a) Since REVENANT R-2 (I-36 condition 6): a FILE page-in I/O error, or a fault wholly past the file's last page (#194), on a valid mapping -- `arch_fault_handle` returns `FAULT_USER_BUS` and the EL0 dispatcher posts this note. (b) Since B-1a' round 4 (F17, 2026-09-23): an abort no page install can resolve -- an alignment fault (an exclusive, an ordered or a Device access at an address the instruction cannot take; distinct from `snare:align`, which is the PC / SP alignment class) or a synchronous external abort -- on a mapped page, refused on its class before any lookup; before the fix the pager answered these as handled and the instruction re-faulted forever. (This row read "RESERVED -- no v1.0 emitter" until 2026-09-23, stale since REVENANT; the name and value never changed.) |
| `snare:align`     | 11+1   | `SIGBUS` (subset)  | EL0 PC or SP alignment fault |
| `snare:bti`       | 9+1    | `SIGILL` (subset)  | EL0 BTI fault (indirect branch to non-`bti j/c/jc` target on FEAT_BTI hardware) |
| `snare:brk`       | 9+1    | `SIGTRAP`          | EL0 `brk #imm` with any immediate but the abort one below (an assertion or debug trap) |
| `snare:abort`     | 11+1   | `SIGABRT`          | EL0 `brk #0xab06`, the one instruction Pouch's `abort()` executes (patch 0011; `SNARE_ABORT_BRK_IMM` in `notes.h`). The EL0 `brk` handler reads the immediate from ESR's ISS. Added 2026-10-12 (gcpark-b, operator vote). |
| `snare:ill`       | 9+1    | `SIGILL`           | EL0 unhandled sync exception (unknown EC) |
| `snare:fpe`       | 9+1    | `SIGFPE`           | EL0 floating-point exception. **RESERVED — no v1.0 path emits this**: the EL0 dispatcher in `arch/arm64/exception.c::exception_sync_lower_el` has no case for `EC_FP_ASIMD` / `EC_FP_TRAP_AARCH64` / `EC_SVE_TRAP`; any FP trap from EL0 currently falls through to the `default:` case and emits `snare:ill`. v1.x wires the FP ECs to `snare:fpe`. The constant is reserved so callers don't have to invent a name. (F6 audit close.) |

Since gcpark-b (2026-10-12) the POSIX column is not an analogy: it is the
signal the parent's packed wait word reports when the note kills a Proc
(§"Exit-status semantics").

The `snare:` prefix is reserved for kernel-synthetic fault notes. User
processes that want to define their own structured event names should
NOT use the `snare:` prefix: `notes_post` refuses a `snare:`-prefixed
`name` from a non-kernel-synthetic caller with `-T_E_INVAL`, so no
`snare:*` note is ever queued (`kernel/notes.c::notes_post`).

**A Proc may end itself with a fault snare** (operator vote 2026-10-14,
signal chunk S-3). A `SYS_POSTNOTE` of `snare:segv`, `snare:bus`,
`snare:ill`, `snare:fpe` or `snare:abort` whose target is the caller
itself (pid 0 or its own) does not post anything: the kernel ends the
caller through `proc_fault_terminate`, exactly as a real fault would, and
the parent reads that snare's signal. These are the five deaths the Linux
phenotype's `kill` gives a self-directed `SIGSEGV`, `SIGBUS`, `SIGILL`,
`SIGFPE` or `SIGABRT`, and Pouch's `raise()` and `kill(getpid(), ...)` of
the first four reach the same call (patch 0050; `SIGABRT` keeps `abort()`'s
`brk`). `snare:align`, `snare:bti` and `snare:brk` are not on the list:
two share a signal with `bus` and `ill`, and no signal names `brk` to the
phenotype. Sent to another Proc, every `snare:*` name is `-T_E_INVAL`: a
fault is never another Proc's to cause.

**Bit-position assignment in `note_mask`**: each `snare:*` shares the
existing `NOTE_BIT_*` block (extends with `NOTE_BIT_SNARE`). Setting
the bit defers delivery of EVERY `snare:*` (the v1.0 supported set
treats them as a single class for masking purposes; per-fault-kind
masking is a v1.x extension if a real need surfaces).

**Default action** for an unhandled `snare:*` note: terminate the
offending Proc, recording the note's signal (`exits_note(name)`). The kernel does NOT extinct on a
user-mode fault at v1.0 — the user binary dies cleanly, parent reaps
via `wait_pid`, kernel continues serving other Procs. (Prior to the
P6-pouch-stratumd-boot 16b-γ-mount-bind hardening pass the kernel
extincted on EL0 unhandled faults; the change documented here is
the close of the auditor's #3a recommendation.)

**Multi-thread Proc fault** (the prior v1.0 carve-out is now CLOSED --
RW-1 C-F1, commit `2891bf2`): a multi-thread Proc (`thread_count > 1`)
that faults at EL0 group-terminates the WHOLE Proc -- the kernel does
NOT extinct. `proc_fault_terminate` posts the `snare:*` cause and
cascades peer-Thread termination through the `SYS_EXIT_GROUP`
group-terminate machinery (ARCH 7.9.1 / I-24; the #809 / #811 universal
death-interruptible-sleep cascade), then the offending Proc dies and the
kernel keeps serving others. The earlier limitation -- a multi-thread
fault extincted the kernel with `EL0 fault in multi-thread Proc
(v1.x: cross-thread shootdown)` -- was retired when `SYS_EXIT_GROUP`
(syscall 60) landed; that message no longer exists. The single-thread
and multi-thread fault paths now both terminate only the offending Proc.
`proc_fault_terminate` still emits the uart diagnostic before
terminating, so test failures attribute correctly.

## The trusted-path note — `sak`

**Registered 2026-09-07 (operator signoff, fork F3 of `docs/IMPERIUM-DESIGN.md`
§11.9); LIVE since IM-1 (the same day).** A note NAME is ABI, hence the entry.

| Name  | Length | POSIX-equiv signal | Cause |
|---|---|---|---|
| `sak` | 3+1 | none (the NT/AIX secure-attention event) | Kernel-synthetic: `proc_console_sak` posts it to the trusted Proc (`g_console_trusted_proc`, corvus) when a serial BREAK (the SAK) opens a trusted EPISODE — which it does only if that Proc ARMED itself as the episode consumer beforehand (`SYS_CONSOLE_EPISODE` = 110, op ARM = 1; unarmed, a SAK is the A-4c-2 attach handoff alone and posts nothing) and no episode is already open. The signal that the console is corvus's alone to read and write until it ENDs the episode (op END = 2) (`TRUSTED-PATH.md` §2/§12, `IMPERIUM-DESIGN.md` §11.3). |

**Default action**: IGNORE (`NOTE_DFL_IGNORE`) — an uncaught `sak` never
terminates its target; corvus catches it. **Bit position**: `NOTE_BIT_SAK = 6`
(`NOTE_MASK_SUPPORTED` 0x3f -> 0x7f). Only the kernel may post it: `notes_post`
refuses the name from a non-kernel-synthetic caller (the `snare:*` rule applied
to a reserved name), so no program can fake the start of an episode.

## The terminate-request note — `term`

**Registered 2026-10-13 (operator vote, `dec-2026-10-13-term-note`).** A note
NAME is ABI, hence the entry.

| Name | Length | POSIX-equiv signal | Cause |
|---|---|---|---|
| `term` | 4+1 | `SIGTERM` (15) | Posted by a program: Pouch's `kill(pid, SIGTERM)`, the Linux phenotype's `kill`/`tkill`/`tgkill` with `SIGTERM`, or a native `SYS_POSTNOTE` that names it. A request to end, which the target may catch and act on. Plan 9's APE gives `SIGTERM` the same name. |

**Default action**: TERMINATE (`NOTE_DFL_TERMINATE`). An uncaught, unmasked
`term` on a Proc that is not self-managing ends it, and the death records
`SIGTERM`. **Bit position**: `NOTE_BIT_TERM = 7` (`NOTE_MASK_SUPPORTED` 0x7f ->
0xff), so a program masks or catches it apart from `interrupt`, and a
`SIGINT` set to `SIG_IGN` leaves `SIGTERM` at its own disposition. It is not
reserved to the kernel: any poster that passes `SYS_POSTNOTE`'s gate may send
it.

## The user-defined notes — `usr1` and `usr2`

**Registered 2026-11-02 (operator vote).** A note NAME is ABI, hence the entry.

| Name | Length | POSIX-equiv signal | Cause |
|---|---|---|---|
| `usr1` | 4+1 | `SIGUSR1` (10) | Posted by a program: Pouch's `kill` and `pthread_kill`, the Linux phenotype's `kill`/`tkill`/`tgkill`, or a native `SYS_POSTNOTE` or `SYS_POSTNOTE_TID`. Its meaning is the program's own. |
| `usr2` | 4+1 | `SIGUSR2` (12) | The same. |

**Default action**: TERMINATE (`NOTE_DFL_TERMINATE`). An uncaught, unmasked one on a
Proc that is not self-managing ends it, and the death records its signal. **Bit
position**: `NOTE_BIT_USR1 = 8`, `NOTE_BIT_USR2 = 9` (`NOTE_MASK_SUPPORTED` 0xff ->
0x3ff). Neither is reserved to the kernel: any poster that passes `SYS_POSTNOTE`'s
gate may send either.

## The note to a thread's wait -- `threadint`

**Registered 2026-12-25 (operator vote 227).** A note NAME is ABI, hence the entry.

| Name | Length | POSIX-equiv signal | Cause |
|---|---|---|---|
| `threadint` | 9+1 | none | A process ends a wait of one of its own threads: `SYS_POSTNOTE_TID` naming that thread. The C library's thread cancellation is what it is for (`SIGCANCEL`, which Linux gives a number and no name). |

**Who may post it**: the process itself, to a thread of its own, and nobody else.
`SYS_POSTNOTE` refuses the name with `-EINVAL`, the process's post to itself as a whole
included: at a process it would mean nothing, for no thread is named.

**A handler's third answer** (`SYS_NOTED(2)`, NINTR; operator vote 233) belongs to it: the interrupted
code's next system call answers `-T_E_INTR` where it would have waited (ARCH 7.6.4).

**Default action**: IGNORE (`NOTE_DFL_IGNORE`). It ends nobody and has no death signal.
It does something only where a handler takes it. In a process that reads its notes from
the fd it is dropped, because the fd reads for the process and one thread was meant.

**Bit position**: `NOTE_BIT_THREADINT = 10` (`NOTE_MASK_SUPPORTED` 0x3ff -> 0x7ff), a bit
of its own, so a thread that masks it holds back no other note. The Linux phenotype has
no signal for it.

## Exit-status semantics

*Rewritten 2026-10-12 (gcpark-b, operator votes "snare:abort" and "every note
death records a signal"). This section used to say that `sys_exits_handler`
collapsed every non-zero status to 1, which had been untrue since #91.*

A Proc ends in one of two ways, and a parent that asks can tell which.

**It exits.** `SYS_EXITS` and `SYS_EXIT_GROUP` record the low byte of the code
the program passed (#91), so a native `t_exits(N)`, a Pouch `exit(N)` and a
phenotype `exit_group(N)` all reach the parent as N. The in-kernel `exits(msg)`
keeps the Plan 9 string contract: 0 for "ok", 1 for any other string.

**It dies of a note.** A Proc that does not end by its own exit ends because of
a note: a fault (`snare:*`), a terminating note nobody caught, or a kill. The
kernel records that note's POSIX signal beside the exit status
(`Proc.term_sig`), and the exit status is 1. The signal is decided once for the
whole Proc, in the same set-once claim that decides the group's status (I-24):
a thread that faults while its group is already dying leaves with what the
group already claimed. One exit stands against a later claim: once a Proc's
last thread has committed to exit with no claim in place (it reads the claim
under the proc-table lock, in the hold that marks its final close), its own exit
is the status, and a kill arriving later only forces the close
(ARCHITECTURE 7.9.1 part B). That is Linux's rule for an exiting task, and it
holds whether the last thread left by `exits` or by `SYS_THREAD_EXIT`
(operator vote 2026-10-13).

| Death | Signal recorded |
|---|---|
| `snare:segv` | `SIGSEGV` (11) |
| `snare:bus`, `snare:align` | `SIGBUS` (7) |
| `snare:ill`, `snare:bti` | `SIGILL` (4) |
| `snare:brk` | `SIGTRAP` (5) |
| `snare:fpe` | `SIGFPE` (8) |
| `snare:abort` | `SIGABRT` (6) |
| an uncaught `interrupt` | `SIGINT` (2) |
| an uncaught `term` | `SIGTERM` (15) |
| an uncaught `usr1` | `SIGUSR1` (10) |
| an uncaught `usr2` | `SIGUSR2` (12) |
| an uncaught `pipe` | `SIGPIPE` (13) |
| an uncaught `tty:quit` | `SIGQUIT` (3) |
| an uncaught `tty:hup`; the end of a session whose leader died | `SIGHUP` (1) |
| `kill` (the note, or the `/proc/<pid>/ctl` verb); the end of a legate scope; a held child whose launcher died; a debugged Proc whose debugger exited with EXITKILL | `SIGKILL` (9) |

The numbers are Linux's aarch64 numbering, which is the numbering of the
packed wait word below, so the Pouch and phenotype boundary-lines pass them
through unchanged. The table is `notes_death_signal` in `kernel/notes.c`,
beside the note table whose terminating rows it covers; a note that cannot
kill (`child_exit`, `tty:winch`, `tty:susp`, `tty:ttin`, `tty:cont`, `sak`) has no signal
there.

A fault still announces itself on the console before the Proc dies:
```
user fault: pid=42 reason="snare:segv" addr=0x000000000123abcd pc=0x... lr=0x... -- terminating Proc
```
A thread that faults while another thread's exec holds the Proc dies alone,
and the Proc goes on into the new image (ARCHITECTURE.md 7.3.3), so its line
ends `-- terminating thread (an exec holds the Proc)` instead (operator
sign-off 2026-10-27).

## The wait status

`SYS_WAIT_PID` writes one of two words.

**The raw word**, when the caller passes no flag but `WAIT_WNOHANG`: the exit
status alone, so a death by note reads 1. The native callers that predate the
packed word keep it: joey's waits for the children it spawns and libthyla-rs's
`Child::wait`. joey's sweep of the orphans it adopts asks for
the packed word, so its line reads `signal=9` for a killed orphan and
`status=1` only for one that exited 1 (operator vote 2026-10-28).

**The packed word**, when the caller passes `WAIT_UNTRACED`, `WAIT_CONTINUED`
or `WAIT_PACKED`: the Linux `wait(2)` layout, so Pouch's `W*` macros decode it
as they stand.

| Event | Word | Decoders (`proc.h`) |
|---|---|---|
| exited with code N | `(N & 0xff) << 8` | `WAIT_IF_EXITED`, `WAIT_EXITSTATUS` |
| died of signal S | `S & 0x7f` | `WAIT_IF_SIGNALED`, `WAIT_TERMSIG` |
| job-stopped | `0x7f \| (20 << 8)` | `WAIT_IF_STOPPED` |
| continued | `0xffff` | `WAIT_IF_CONTINUED` |

The core-dump bit (0x80) is never set: Thylacine writes no core files.

`WAIT_PACKED` (8) asks for the packed word without asking for stop or continue
reports. Pouch's `waitpid` and the phenotype `wait4` always pass it, so a Pouch
or Linux parent sees `WIFSIGNALED` and `WTERMSIG` for a child that died of a
note. Go's `os/exec` passes it too (`syscall.WaitProcess`), so the `Waitmsg` a Go
parent gets from `ProcessState.Sys()` carries the signal. ut packs every wait: its job-control wait passes `WAIT_UNTRACED`, and
every other wait (a command substitution, a pipeline's members, a script or
`ut -c` without job control, `wait`, the background reaper) passes
`WAIT_PACKED`. So `$status` is the code for an exit and 128 plus the signal for
a death by note wherever ut sets it: 130 for an interrupted command, 137 for a
killed one (operator vote 2026-10-13, `dec-2026-10-13-ut-status-packed`).

## Extinction messages

`extinction()` and `extinction_with_addr()` take free-form strings.
Per CLAUDE.md §"Thematic naming", panic-level messages use the
`extinction` lexicon (extinction = ELE = Extinction Level Event). The
strings are NOT structured codes; they're human-readable diagnostics.

We do NOT plan to enumerate extinction codes at v1.0. Rationale: every
extinction is a kernel bug or a hardware fault that has bypassed
recovery; the diagnostic is already wired to the agentic-loop ABI
(`EXTINCTION:` prefix; see CLAUDE.md §"Boot banner contract"); adding
a code registry would obscure the actual cause without buying
machine-readability that anyone needs. The agentic-loop parser keys on
the prefix + the full message line.

## Boundary-line translation (pouch)

The existing patch `usr/lib/pouch/patches/0001-pouch-syscall-seam.patch`
maps Thylacine syscall returns to POSIX errno as follows:

| Return value `r`         | Pouch `errno`        |
|---|---|
| `r >= 0`                  | (no error; success path) |
| `r == -1`                 | `EIO` (generic — Thylacine signalled an error with no specific code) |
| `r in [-4095, -2]`        | `-r` (specific POSIX errno) |
| `r <= -4096`              | `EIO` (defense-in-depth on malformed return) |

With the new errno registry, Thylacine kernel code returns `-T_E_<NAME>`
instead of `-1` wherever the cause is known. Pouch sees the POSIX
errno number directly. No boundary-line patch change needed.

**`abort()` (patch 0011).** Pouch's `abort()` executes `brk #0xab06`, and the
Proc dies of `snare:abort`: the parent's `waitpid` sees `WIFSIGNALED` with
`WTERMSIG == SIGABRT`, and the console names the cause. A `SIGABRT` handler
does not run; Pouch has no `SIGABRT` disposition (`sigaction(SIGABRT)`
answers `EINVAL`), so the trap is all of `abort()`. Since the signal chunk's
S-2 (patch 0049) `raise(SIGABRT)` and a `kill` of the caller with `SIGABRT`
call `abort()`; before, they answered `EINVAL` and the program ran on past its
own abort. A `SIGABRT` to another process answers `EINVAL`: no note carries
it. mallocng's internal assert (patch 0012) calls `abort()`. Until gcpark-b both ended in `_Exit(127)`, which a parent
could not tell apart from a program that chose to exit 127.

**`waitpid` (patch 0026).** `__pouch_wait` always passes `WAIT_PACKED` and
forwards the word unchanged (§"The wait status").

**Two deaths that used to read back as another signal.** Until the signal
chunk's S-2, Pouch sent `SIGTERM` as the `interrupt` note, which `SIGINT`
shares, so a child killed with `kill(pid, SIGTERM)` read `WTERMSIG == SIGINT`.
It now posts `term`, whose death records `SIGTERM`. And a Linux-phenotype
guest's own `abort()` read `SIGSEGV`: the phenotype had no `tkill` row, so
musl's `raise(SIGABRT)` returned and `abort()` ended in `a_crash()`'s NULL
store, a `snare:segv` death. The `tkill` row now ends a self-directed `SIGABRT`
as `snare:abort`, the death Pouch's `abort()` dies (operator votes
2026-10-13).

**Rollout policy** (the retrospective sweep — *user-decided 2026-06-24,
the "errno-rollout arc"*).

The original policy below deferred the sweep ("A retrospective sweep is
NOT scheduled — incremental + per-touch is cheaper"). That deferral is
**reversed**: the GOOS=thylacine Go toolchain is the forcing function.
Go's runtime decodes a negative syscall return Linux-style (`CMN $4095`),
so a bare `-1` becomes `errno == EPERM` ("operation not permitted") — and
`os.IsNotExist`, the `O_CREATE` create-or-open fallback, and the build
cache's existence checks ALL depend on distinguishing `ENOENT` from a real
error. A `-1`-for-everything kernel makes a correct toolchain (and any
Linux-compat consumer) impossible. So the sweep is now scheduled.

The original staged policy still holds for NEW syscalls:
- Sub-chunks introducing NEW syscalls return `-T_E_<NAME>` from day one.
- The boundary-line patch's `EIO` fallback (the `-1` row) still covers any
  not-yet-swept callsite; fidelity improves monotonically as the sweep
  lands.

**Architecture (propagate the known cause; do not re-classify).** The real
errno almost always already exists at the failure source — it is only
*discarded* on the way up:
- The 9P client (`kernel/9p_client.c`) already returns `-(int)ecode` from
  an `Rlerror` (I-14 bounds the hostile ecode; `EBADF` reads `EIO`, per the
  binding rule below), and the errno values are
  POSIX-aligned (`T_E_NOENT == 2 == ENOENT == the 9P ecode`), so a
  Stratum `ENOENT`/`EEXIST` arrives intact — the Dev layer just dropped it
  by collapsing `dev9p_*` to `NULL`/`-1`.
- `stat_native` already returns `int`; `dev9p_stat_native` can return the
  real `-errno` instead of `-1`.
- `stalk()` already *knows* its own failure reason locally (walk-miss vs a
  `perm_check` X/RW denial vs a structural reject); it discards it by
  returning `NULL`. Threading an `int *errp` out-param recovers it.
- The ~700 `-1` sites in `kernel/syscall.c` are mostly *local* handler
  validations (handle-miss → `EBADF`, bad arg → `EINVAL`, missing right →
  `ACCES`, uaccess fault → `FAULT`) — a one-line errno swap at the site,
  no deep threading.

**The binding rules.**
- **NEVER return `-T_E_PERM` (== `-1`)** from a handler — it collides with
  the generic `-1` sentinel (errno.h warning). A capability/permission
  denial returns `T_E_ACCES` (13); reserve `T_E_PERM`'s *name* for the
  symbolic constant only.
- Reserve a bare `-1` for a *truly generic / unclassifiable* failure. When
  the cause is known, return the specific `-T_E_<NAME>`.
- **Only the kernel's handle gate answers `EBADF`** (operator vote
  2026-10-21 #16). `EBADF` tells the caller that its descriptor names
  nothing. A 9P server's `EBADF` is a verdict on the server's own fid, and
  the caller's descriptor is live, so the 9P client reads an `Rlerror` ecode
  9 as `-T_E_IO` (`map_error`, the one place an ecode becomes an errno).
  Every path a server's errno takes passes through it, among them `read`,
  `write`, `fsync` and `close` on an open file, every call the resolver
  runs (`SYS_OPEN`, `SYS_STAT`, `SYS_LSTAT`, `SYS_READLINK`, create), the
  name operations that forward the server's verdict (`SYS_UNLINK`,
  `SYS_RENAME`), a Loom 9P operation's completion, and `SYS_ATTACH_9P` /
  `SYS_ATTACH_9P_SRV` beside the caller's server descriptor. Every other
  server errno still crosses as itself. Plan 9 and Linux's v9fs pass a
  server's error through unchanged; this rule is Thylacine's own. No kernel
  or library code reads a server's `EBADF`; the closer's bounded retry of a
  close job's `EIO` now covers it as well. A server whose client must tell a
  dead handle from a lost link answers `ESTALE`, which crosses by value:
  `tapestryd`'s present on a dormant pixel generation and HIN1's `BadHandle`
  (operator vote 2026-11-04 (66)), and its answer on graphics memory that a
  stall spent, where `EAGAIN` would have the client ask for ever (vote M128).
  `tapestryd`'s other `EBADF` answers stay and read `EIO`.
- **Backward-compatible**: native `libthyla-rs`/`libt` callers test `r < 0`
  — a `-2`/`-17` is still `< 0`, so no native consumer regresses; pouch
  and Go observe the *correct* POSIX errno instead of `EIO`/`EPERM`.

**Key FS-path mappings** (the toolchain-load-bearing set):

| Operation | Failure | Returns |
|---|---|---|
| `SYS_OPEN` / `SYS_WALK_OPEN` | component not found | `-T_E_NOENT` (2) |
| `SYS_OPEN` / `SYS_WALK_OPEN` / `SYS_WALK_CREATE` / `SYS_SPAWN_FULL_ARGV` / `execve` | a walk failed for any other reason: the server's errno, a dead session or a malformed reply (`EIO`), an OOM (`ENOMEM`), the session's fid table at its cap or the reserve boundary, all of it bound (`ENFILE`, ARCH 21.12), the Proc's fid share used (`EMFILE`), no memory to grow the table (`ENOMEM`), a walk from an open fid or with bad arguments (`EINVAL`) | that errno by value; `-1` or one out of range reads `-T_E_IO` (5), as does a server's `ENOSYS` or `EOPNOTSUPP` to the base walk |
| `SYS_OPEN` / `SYS_OPEN_CREATE` | the starting handle is not a directory | `-T_E_NOTDIR` (20) |
| `SYS_OPEN` / X-search | `perm_check` denial | `-T_E_ACCES` (13) |
| `SYS_WALK_CREATE` | target already exists | `-T_E_EXIST` (17) |
| `SYS_WALK_CREATE` | missing parent component | `-T_E_NOENT` (2) |
| `SYS_WALK_CREATE` | not a directory | `-T_E_NOTDIR` (20) |
| `SYS_UNLINK` (rmdir) | directory not empty | the server's `ENOTEMPTY` (39), by value (#80, below); `-T_E_NOTEMPTY` from the kernel for a path that ends in `..` |
| `SYS_UNLINK` / `SYS_RENAME` / `SYS_WALK_CREATE` with a whole path (`SYS_NAME_IS_PATH`) | the last component is the root, `.` or `..`, or ends in `/`; the path is empty or too long | IDENTITY-DESIGN 9.3.1's table: `EISDIR`, `EBUSY`, `EINVAL`, `EEXIST`, `ENOTEMPTY`, `ENOTDIR`, `ENOENT`, `-T_E_NAMETOOLONG` (36) |
| `SYS_FSTAT` / `SYS_*` | bad / wrong-kind handle | `-T_E_BADF` (9) |
| `SYS_WSTAT` | not the owner (chmod, chown, a time), or no write permission (the touch: both times to "now") | `-T_E_ACCES` (13); the POSIX front ends answer `EPERM` for the owner-only kinds |
| `SYS_WSTAT` | the Dev has no metadata slot | `-T_E_OPNOTSUPP` (95) |
| `SYS_WSTAT` | the fd is dev9p's loose cached open of a file renamed, unlinked or replaced since its open | `-T_E_STALE` (116) |
| `SYS_CLOSE` | the close's write-behind flush failed, now or earlier on that open file (dev9p's sticky latch) | `-T_E_IO` (5), or `-T_E_NOSPC` (28) / `-T_E_DQUOT` (122) when the server refused for space (vote M28), the handle closed regardless (POSIX; ARCH 21.11, operator vote 2026-10-07) |
| `SYS_WRITE` / `SYS_FSYNC` | a write-behind run of the file was refused by the server: the open's own latch; for fsync also a run its leg flushed (vote M25), or a run of the file refused, or given up by a closer, since the open was last told, once per open (votes M27, M30a), and so is a Loom FSYNC whose Tfsync succeeded (vote M32) | `-T_E_IO` (5), or `-T_E_NOSPC` (28) / `-T_E_DQUOT` (122) when the server refused for space (vote M28: Linux's `mapping_set_error` rule; a server's `EINTR` or `EAGAIN` would invite a retry that returns 0) |
| any handler | structurally bad argument | `-T_E_INVAL` (22) |
| any handler | uaccess fault on a user VA | `-T_E_FAULT` (14) |

**Staging** (audit-bearing — the FS-mutation + resolution surfaces are
trigger surfaces; self + Fable audit before the arc closes):
- **ER-0** — this scripture (no code).
- **ER-1** — the resolution keystone: `stalk()` `int *errp` (walk-miss →
  `NOENT`, perm → `ACCES`, structural → `INVAL`, stat-fail → propagate) +
  `dev9p_stat_native` real `-errno` + `SYS_OPEN`/`SYS_WALK_OPEN` return
  `-errno`. Unblocks the Go build's `os.IsNotExist` + create-or-open.
- **ER-2** — FS mutation: `SYS_WALK_CREATE` → `EEXIST`/`NOENT`/`NOTDIR`,
  `SYS_UNLINK`/`SYS_RENAME` → `NOENT`/`NOTEMPTY`/..., `SYS_FSTAT`/`LSEEK`/
  `READDIR`/`FSYNC`/`WSTAT`/`CHDIR` → their specific errnos.
  **The name-op half LANDED at #80**: `Dev.rename`/`Dev.unlink` no longer
  flatten the server's verdict (no side-channel was needed — unlike
  `Dev.create`, those slots already return `int`; the value was simply being
  discarded), and `SYS_UNLINK`/`SYS_RENAME` forward it. **Measured on the live
  Stratum FS**: unlink-a-directory → `EISDIR` (21), rmdir-a-non-empty-directory
  → `ENOTEMPTY` (39). A server errno with no `T_E_*` name crosses BY VALUE, so
  neither needed a registry append — only kernel-ORIGINATED errnos must be
  named here. Of the `SYS_FSTAT`/`LSEEK`/`READDIR`/`FSYNC`/`WSTAT`/`CHDIR`
  half, `SYS_FSYNC` (Area-F) answers its errnos, `SYS_LSEEK` (#100) answers
  its errnos except the non-seekable refusal, still the flat `-1` (POSIX's
  `ESPIPE`, which this registry does not name; ER-3's residual), and
  **`SYS_FSTAT` LANDED 2026-10-20**: `-T_E_BADF` for a handle that names no
  Spoor, `-T_E_FAULT` for the destination, and a Dev's refusal mapped as the
  resolver maps it (a `-errno` in [-4095,-2] as itself, else `-T_E_IO`),
  except that a Dev's `-T_E_BADF` reads `-T_E_IO`: the handle is live, and
  `SYS_FSTAT`'s `EBADF` means only that the handle names nothing. (A 9P
  server's `EBADF` already arrives as `-T_E_IO`; the client folds it, per
  the binding rule above.)
  **`SYS_WSTAT` LANDED 2026-10-22** (G12, operator vote 18 of that day): it
  answers `-T_E_INVAL` for a mask or a value out of its domain (a `_SET` time
  bit without its time, a time before the epoch or an nsec outside
  [0, 999999999] among them), `-T_E_BADF` for a handle that names no Spoor
  and for a truncate through a handle not opened for writing or through an
  O_PATH handle, `-T_E_FAULT` for an unreadable times pointer,
  `-T_E_ACCES` for a permission denial, `-T_E_OPNOTSUPP` for a Dev with no
  metadata slot, `-T_E_STALE` for dev9p's loose cached open of a file that moved
  since its open, and a server's or a
  stat's errno by value (`EBADF` reading `-T_E_IO`, as for `SYS_FSTAT`).
  A denial is `EACCES`, never `EPERM`: `-EPERM` is the `-1` alias. The POSIX
  front ends answer `EPERM` where ownership is the only possible refusal
  (chmod, chown, any time but the touch), as POSIX asks, and leave `EACCES`
  where write permission would also have done (the touch, both times to
  "now"). `SYS_READDIR` and
  `SYS_CHDIR` still answer a bare `-1` at most refusals (OPEN-BUGS
  2026-10-20 08:24Z): `SYS_CHDIR`'s over-long path wants `ENAMETOOLONG`,
  which this registry names since vote M15 (`T_E_NAMETOOLONG`).
  **The walk half (operator vote, 2026-11-03):** only a miss reads `ENOENT`. A
  failed `Dev.walk` or `Dev.walk_attrs` used to read `ENOENT` for any cause, so a
  Stratum integrity `EIO` said the file was absent, and a program could recreate
  it. dev9p records the cause with `dev_walk_failed`, and `dev_walk` and
  `dev_walk_attrs` hand it to `stalk`, `SYS_WALK_OPEN` and `SYS_WALK_CREATE`, and
  from `stalk` it reaches `SYS_SPAWN_FULL_ARGV` and a Linux `execve` and `chdir`,
  which also answer `EACCES` for a file the mount or the Dev will not execute or an
  image I-12 or the NX rule refuses, `ENOEXEC` for a file that is not a runnable image,
  and, from `execve` alone, `ELIBBAD` for an interpreter that is none; the older spawn calls keep their flat
  `-1`. A
  union keeps Plan 9's skip: a member that cannot answer does not hide a name a
  later member holds, and its cause is reported only when no member holds the name.
  **A shortage is no such cause (operator vote 230, 2026-12):** `EMFILE`, `ENFILE` and
  `ENOMEM` say that a member was not asked, so skipping it would answer with a later
  member's file, and a removal would remove that one. The search, the open and the
  listing end with that error, whoever ran short, the caller or the member's server.
- **ER-3** — the rest of the surface: the local-validation `-1` sites
  (`EBADF`/`EINVAL`/`ACCES`/`FAULT`/...) across the syscall families.
  **The four FS name-op handlers LANDED at #80** (`SYS_WALK_OPEN`,
  `SYS_WALK_CREATE`, `SYS_RENAME`, `SYS_UNLINK` — every local reject now
  answers a specific code). The `!t`/`!p` preamble guards deliberately stay
  `-1`: they are structurally unreachable from EL0.
  **The byte-I/O family LANDED at #100** (`SYS_READ`, `SYS_WRITE`,
  `SYS_PREAD`, `SYS_PWRITE`, `SYS_CLOSE`, `SYS_LSEEK` — the handle, O_PATH,
  missing-vtable, user-buffer, whence and offset gates), together with the
  pipe Dev, where `T_E_PIPE` had been defined and ABI-pinned since this
  scripture landed **with no emitter anywhere in the tree**: a write to a
  closed pipe returned the flat `-1`, so EPIPE was unobtainable through
  *both* boundaries. That is the shape to watch for elsewhere in the
  rollout — a registered code with zero emitters is a contract stated and
  not kept, and four separate comments (in `pipe.c`, `sys_write_handler`,
  `0007-pouch-signals.patch`, and the Go fork's ABI header) asserted the
  behaviour the code did not implement.
  **RESIDUAL**: three sites mean POSIX `ESPIPE` and still return `-1`
  (`SYS_LSEEK` and the positioned `SYS_PREAD`/`SYS_PWRITE` arms on a
  non-seekable Dev). `T_E_SPIPE` (29) is not registered and appending it is
  signoff-bearing per CLAUDE.md, so they were left honest rather than given
  a plausible-but-wrong `EINVAL`. Tracked as task #106.
  The remaining syscall families are still owed.
- **ER-4** — pouch `__syscall_ret` rework (the `-1 -> EIO` special case is
  now reachable only by the residual truly-generic returns; verify pouch
  programs observe the correct errnos). Note #100 already moved the pouch
  boundary for the byte-I/O family without touching the patch: a specific
  `-T_E_*` lands in the `[-4095,-2]` window `__syscall_ret` already decodes,
  so pouch sees the real errno and the `-1` case is simply no longer taken.
  The rework is what finally REMOVES that case, and cannot land until the
  ER-3 sweep leaves no `-1`-returning handler behind it.
- **ER-5** — focused Fable + self audit over the swept surface, SMP gate,
  in-VM Go-build proof, close.

## Cross-project coordination

Stratum's `STM_E*` enum (`stratum/include/stratum/types.h`)
predates this design and is NOT subsumed. Thylacine consumes Stratum
errors via two surfaces:
- 9P wire (Stratum's server translates `stm_status_t` -> 9P `Tlerror`
  with a POSIX errno). Thylacine kernel sees the POSIX errno on the
  client side; no translation needed, except `EBADF`, which the client
  reads as `EIO` (the binding rule "Only the kernel's handle gate answers
  `EBADF`").
- `libstratum-9p` C ABI (Thylacine-userland tools link against this).
  `stm_status_t` constants pass through; the caller must include
  Stratum's header.

The two error registries (Thylacine's `T_E_*` and Stratum's `STM_E*`)
intersect at the POSIX errno layer. A future v2.x might unify them by
shared codepoints, but at v1.0 they coexist.

## Audit-trigger surface

A change to either header (`thylacine/errno.h` or the `snare:*`
constants in `thylacine/notes.h`) is audit-bearing per CLAUDE.md:
- Errno value renumbering is an ABI break; the audit prosecutor
  re-validates every syscall surface that returns the changed value.
- A new `snare:*` name affects the EL0-fault termination path
  (`proc_fault_terminate` + `exception_sync_lower_el`); the prosecutor
  re-validates the fault-classification logic.
- The signal a death records (`notes_death_signal`) and the packed wait
  word are ABI: every Pouch and phenotype parent decodes them, so a
  changed number or shape is a format break.

See CLAUDE.md §"Audit-triggering changes" for the row.

## Status

| Component                                  | Status   | Sub-chunk |
|---|---|---|
| `docs/ERRORS.md` (this file)               | LANDED   | scripture |
| `kernel/include/thylacine/errno.h`         | LANDED   | scripture |
| `snare:*` constants in `notes.h`           | LANDED   | scripture |
| CLAUDE.md scripture row + audit-trigger row| LANDED   | scripture |
| `proc_fault_terminate` impl + EL0 wiring   | LANDED   | #3a       |
| Deaths by note record a signal (`term_sig`, the packed signalled word, `WAIT_PACKED`, Pouch `waitpid`/`abort()`) | LANDED | gcpark-b |
| Pouch handlers for `snare:*` signals (`SIGSEGV`/`SIGBUS`/... catchable) | DEFERRED | v1.x |
| Retroactive `-T_E_*` rollout to old syscalls | DEFERRED | per-touch |
| Argument-width rule (principle 6)          | Loom: votes-7/8 chunk; other handlers: one sweep | 2026-10-13 vote |

### Imperium integration (2026-09-17)

The reserved native syscall slots are now implemented without renumbering
DMA_SEGMENTS (112) or the native-top sentinel (113):

| Syscall | Arguments | Result |
|---|---|---|
| CONSOLE_EPISODE (110) | op: ARM=1 or END=2 | 0 on success; -1 for unauthorized/invalid operations or END without an open episode |
| CAP_GRANT_IMPERIUM (111) | cap_mask, target_stripes, valid_for_ns, session_id, flags | 0 on registered grant; -1 for invalid/unauthorized grant, unknown flags, or an out-of-mask propagating request |

Flag 1 selects propagation. Flag 0 retains ordinary clearance behavior.
CAP_POST_SERVICE is bit 13 and follows elevation-only grant/redeem rules.
The existing `/srv` WALK_CREATE failure convention remains -1, including
missing post authority, occupied/protected names and exhausted admission quota.
Shell `mount`/`unmount` translate these failures to status 1 plus `$errstr`.

## Native handle metadata query (operator-approved, October 11)

`SYS_HANDLE_FLAGS_GET` (129) returns a nonnegative flag word: bit0
CLOSE_ON_EXEC, and the open-file status F_GETFL reports (B-3b) -- the access
mode (omode & 3) at bits 8-9, NONBLOCK at bit 10, APPEND (opened
SYS_WALK_OPEN_OAPPEND) at bit 11; a non-Spoor descriptor reports no status. The
word is read under one table-lock hold, so the flag and the status describe the
same occupant of the slot. It returns `-T_E_BADF` for a full-width out-of-range index
or absent slot, and `-T_E_INVAL` for a missing internal current thread/process.
No allocation or I/O is attempted. Native callers receive the raw negative
errno. Pouch spawn returns the positive errno to its caller. Historical native
kernels return legacy -1 for an unknown call; Pouch maps that one result to
ENOSYS for this query alone (the defined query failures exclude EPERM).
An explicit -ENOSYS also stops spawn before child publication. This does not alter the
existing translation of legacy -1 results. Linux kill at number 129
is answered by the Vivarium's kill translation rather than entering this handler.

### Native descriptor mutation (130/131)

HANDLE_FLAGS_SET(fd,flags) returns 0; HANDLE_DUP_TO(source,target,flags) returns
the target. FLAGS_SET accepts only close-on-exec bit0. In order: missing
Proc/thread EINVAL, unknown flag bits EINVAL, full-width index bounds EBADF,
same-index dup EINVAL, locked non-live source EBADF; prohibited duplication
aliases EACCES. No EPERM is returned. Failures do not mutate slots or flags.
Pouch alone maps legacy unknown-call raw-1 to ENOSYS at these boundaries;
native wrappers stay raw.

DUP_TO's exact form takes bit3 EXPECT (operator vote 234): x3 and x4 then name the
file, by the devno and qid path that FSTAT told, that alone may be replaced. A
target that is free by now or names something else (a /srv listener is no file
here) is ESTALE, after the source's EBADF, and nothing has changed. EXPECT beside
DUP_LOWEST is EINVAL.

DUP_TO also takes bit1 DUP_LOWEST (B-3b): `target` is then a floor and the
call returns the lowest free slot at or above it (F_DUPFD; dup is floor 0).
In order: unknown flag bits EINVAL, a source out of range EBADF, then under the
table lock a non-live source EBADF, a floor out of range EINVAL (a closed source
outranks a bad floor, as Linux looks the descriptor up first), a prohibited
alias EACCES, and no free slot at or above the floor EMFILE. A source may be
its own floor. The Linux phenotype's dup and F_DUPFD answer from the same
checked core (EACCES reads there as EMFILE: Linux has no "exists but cannot be
duplicated" answer).

### Pouch fcntl and dup (B-3b)

dup, dup2, dup3, F_DUPFD and F_DUPFD_CLOEXEC answer the DUP_TO errnos above.
F_GETFL returns O_RDONLY / O_WRONLY / O_RDWR from the access mode (Plan 9's
OEXEC reads as O_RDONLY) with O_NONBLOCK and O_APPEND. F_SETFL changes
O_NONBLOCK only (through SYS_SET_NONBLOCK, which sets it for the open file, or on
an end of a hypha for that descriptor alone); restating the current O_APPEND is
accepted, flipping it is EINVAL (the append lives in the server's open of the
file), O_ASYNC, O_DIRECT and O_NOATIME are EINVAL, and every other bit is
ignored, as Linux ignores it. A tagged Pouch socket answers these commands
ENOSYS. Other fcntl commands remain ENOSYS. The Linux phenotype's F_SETFL
refuses the same way: flipping O_APPEND, O_ASYNC, O_DIRECT and O_NOATIME are
EINVAL, a restated O_APPEND is served, O_LARGEFILE is dropped.

open and openat honour O_CLOEXEC by setting the descriptor flag once the open
has its number, so a peer thread's spawn in between sees the descriptor
unflagged (Linux's single call has no such window). pipe2(O_CLOEXEC) shares
the window; dup3 and F_DUPFD_CLOEXEC do not, since DUP_TO sets the flag in the
same call. A set that fails fails the open with the set's errno and
closes the descriptor, unless the set answered EBADF: a peer thread closed it
first, and the number may already be another thread's. fopen "e" is open's
O_CLOEXEC. fdopen "e" and freopen with no name and "e" set the flag too but,
as upstream musl, ignore a set that fails; a tagged Pouch socket is never
flagged (ENOSYS), so fdopen "e" leaves it unflagged. A flagged descriptor at
fd 0, 1 or 2 is left out of a posix_spawn child; if a lower standard stream is
then missing while a higher one is open, spawn refuses with EINVAL (the sparse
spawn contract), so a process that opens anything O_CLOEXEC with fd 0 or 1
closed cannot spawn a child that inherits its standard streams.

freopen with no name changes the status through fcntl's F_SETFL. The append bit
is fixed when the file is opened, so a mode other than "a" restates the
descriptor's own (an append descriptor keeps appending, where Linux would stop),
and "a" on a descriptor opened without O_APPEND is EINVAL and, as POSIX directs
for a failed freopen, closes the stream. Over a tagged Pouch socket the first
F_GETFL answers ENOSYS, so freopen with no name fails and closes that stream
too, as it did before B-3b, when every freopen with no name failed.

### Probe and parent (B-3b, vote 6)

SYS_POSTNOTE with an empty name is the probe kill(pid, 0) maps to: nothing is
posted and the name pointer is not read. Self (pid 0 or the caller's own)
answers 0; another pid answers the post's gate: 0 for the caller's child (dead
but unreaped included), -T_E_ACCES for any other Proc, -T_E_SRCH for no Proc.
A probe is never -T_E_INVAL or -T_E_AGAIN. A negative pid names no Proc
(-T_E_SRCH). Pouch's kill spells the EACCES as EPERM, as it does for every
signal, and refuses a negative pid (a process group, or every process) with
EPERM for every signal, 0 included, as the Linux phenotype does: the gate admits
one process at a time, so a group target is refused rather than widened, and
pid 0 (the caller's group in POSIX) reaches only the caller. SYS_GETPPID (132)
returns the parent's pid; it never fails. It is 0 when the parent is kproc --
init's case, and an orphan's adopted while init is not alive -- and for kproc
itself, which has none. init's pid is not fixed, so Linux's `getppid() == 1`
orphan test does not hold.

### Positioned I/O and create order (B-3b)

SYS_PREAD and SYS_PWRITE answer a buffer outside the user half (or NULL with a
nonzero length) -T_E_FAULT, as SYS_READ and SYS_WRITE do; they answered a flat
-1 before. An exclusive create or mkdir of a name that already exists answers
-T_E_EXIST even when the caller may not write the directory, provided it may
search it (X); without X it answers -T_E_ACCES and discloses nothing. The
existence probe does not follow a final symlink. A plain create (no
exclusive flag) through a dangling final symlink answers -T_E_NOENT: the
open finds nothing to open and the create does not create through the link;
it answered -T_E_EXIST before.

A create or mkdir through a 9P session answers -T_E_ACCES unless the caller
is at one of the session's two ends (IDENTITY-DESIGN 9.7 M7). The client
end is the identity the server authenticates: a `/srv` connection's opener,
or the attacher of a transport the caller supplies. The server end is the
service's poster. The directory's mode does not change the answer. An
authority that overrides every mode (CAP_DAC_OVERRIDE, which `imperium`
confers, or CAP_HOSTOWNER) does in one case: where both ends are the system,
its holder is admitted and the file is the system's (operator vote
2026-12-29). A name that already exists still answers -T_E_EXIST to a caller who may search the
directory, as above.

Loom's `MKDIR`, `MKNOD` and `SYMLINK` ask the same admission when they are
submitted and complete with -T_E_ACCES, whether or not the name exists:
Loom's gate makes no existence probe (operator vote 2026-10-19,
`dec-2026-10-19-loom-create-refusal-eacces`). An admitted op whose name
exists completes with the server's error, -T_E_EXIST from Stratum.

### The creation mask (operator votes 2026-10-19)

SYS_UMASK (133) sets the calling Proc's creation mask and returns the
previous one. A mask with a bit outside 0777 answers -T_E_INVAL and changes
nothing, as SYS_WSTAT refuses stray mode bits. The POSIX front ends pass
`mask & 0777`, so their umask never fails, as POSIX requires: Pouch's
`umask`, the phenotype's Linux `umask` (166) and go-thylacine's
`syscall.Umask`. The mask and the parent directory's bound (IDENTITY-DESIGN
9.7 M8) narrow a create's mode and never refuse one, so a create gains no
errno from them.

### Mount and unmount (operator vote 2026-10-19)

Operator vote 2026-10-19 (`dec-2026-10-19-mount-errnos`). Before it, SYS_MOUNT
answered -T_E_NOTDIR for a type mismatch and a bare -1 for every other
refusal, and SYS_UNMOUNT answered -1 for every refusal.

Both calls check their path as SYS_OPEN_CREATE does: an empty or over-long
path, or one with an embedded NUL, answers -T_E_INVAL, and a path buffer the
kernel cannot read answers -T_E_FAULT. A mount point that does not resolve
answers the resolver's errno (`stalk_err`), such as -T_E_NOENT,
-T_E_ACCES, -T_E_NOTDIR or -T_E_LOOP.

SYS_MOUNT judges the width of two arguments before it resolves the mount
point: flags past 32 bits answer -T_E_INVAL and a source handle index at or
above the table size answers -T_E_BADF. Every other refusal in the table below
is judged after the point resolves, so when the point does not resolve, a
closed handle in range answers the resolver's errno, not -T_E_BADF.

| Refusal | SYS_MOUNT answers |
|---|---|
| flags outside the supported set, or naming more than one of MREPL, MBEFORE and MAFTER | -T_E_INVAL |
| a source handle that is not live (an index at or above the table size, judged at full width, included), or lacks RIGHT_READ | -T_E_BADF |
| a source whose type differs from the point's, or an ordered mount at a file | -T_E_NOTDIR, as before |
| a mount that would close a cycle in the mount graph (I-3), a mount point on itself included, unless it is a directory and the flags are exactly MREPL and MCREATE (ARCH 9.5; operator vote 2026-12-29) | -T_E_LOOP |
| a union as the source that has the mount point's own directory among its members, or that is mounted at this very point, with the same exception (ARCH 9.5; operator vote 2026-12-31) | -T_E_LOOP |
| a mount table that has not the room for all entries of the mount: `PGRP_MOUNT_CAP` (1024) less what the mount takes away; a union's first mount adds one for the covered directory, and a union as the source one for each member (ARCH 9.1, 9.5) | -T_E_NOSPC |
| a mount point whose name leads to a covered directory that a mounted union took along (ARCH 9.5); SYS_UNMOUNT the same | -T_E_INVAL |
| no memory for the mount's entries; they are allocated before the table is touched, so nothing changed (ARCH 9.1) | -T_E_NOMEM |

SYS_UNMOUNT answers -T_E_INVAL when nothing is mounted at the point, as
Linux's umount2 does. ut's `bind`, `mount` and `unmount` name the errno
after their message, and libthyla-rs's `mount` and `unmount` return the
matching `Error`.

### Unknown syscall numbers (operator vote 2026-10-22)

Operator vote 2026-10-22 (`dec-2026-10-22-unknown-syscall-enosys`). A
syscall number the dispatcher does not know answers `-T_E_NOSYS`, as on
Linux. Kernels before the vote answered a bare -1, which reads as EPERM,
so a consumer that must also run on them cannot read -1 as "no such
call": Pouch maps the legacy -1 to ENOSYS at the boundaries named above,
and the Go fork decides once, by an lstat of "/", whether the kernel has
SYS_LSTAT and SYS_READLINK.

### Native lstat and readlink (operator vote 2026-10-20)

Operator vote 2026-10-20 (`dec-2026-10-20-native-lstat-readlink`). SYS_READLINK
(135) and SYS_LSTAT (136) resolve their path as SYS_STAT does and never
follow its final component. Both check the path as SYS_OPEN_CREATE does: an
empty or over-long path, or one with an embedded NUL, answers -T_E_INVAL,
and a path buffer the kernel cannot read answers -T_E_FAULT. A path that
does not resolve answers the resolver's errno (`stalk_err`), such as
-T_E_NOENT, -T_E_ACCES, -T_E_NOTDIR, or -T_E_LOOP for an intermediate link
that does not terminate. A relative path whose join with the cwd outgrows
`SYS_OPEN_PATH_MAX` answers a bare -1, as SYS_STAT's does.

SYS_LSTAT answers 0 and fills the 88-byte `struct t_stat` with the final
component's own record, so a link reports `T_S_IFLNK`; a stat buffer the
kernel cannot write answers -T_E_FAULT. SYS_READLINK answers the number of
target bytes it placed, at most `bufsiz`, and writes no NUL. It answers
-T_E_INVAL for a `bufsiz` of 0 and for a final component that is not a
link, or is one on a Dev that cannot read links; -T_E_FAULT for a
destination it cannot write; and the Dev's own errno, such as -T_E_INTR or
-T_E_IO, when the read of the target fails. These are the answers the
phenotype's `newfstatat` and `readlinkat` give, from the same cores.

Pouch (Boosty B-3f'): `lstat` and `fstatat(AT_SYMLINK_NOFOLLOW)` return
SYS_LSTAT's errno, and `readlink` SYS_READLINK's, except that the four
`/proc` link-shaped files still read as their contents (VIVARIUM 6.11).
Pouch answers `ENOENT` for an empty path and `ENAMETOOLONG` for one past
`SYS_OPEN_PATH_MAX` (1024 bytes, the kernel's path bound, below musl's
`PATH_MAX` of 4096) before the kernel sees it, and `EINVAL` for an `fstatat`
or `fchmodat` flag it does not know. `open` and `openat` answer `ELOOP` for
`O_NOFOLLOW` on a final link, `ENOTDIR` for `O_DIRECTORY` on anything but a
directory (any descriptor opened is closed first), `EISDIR` for
`O_DIRECTORY` with `O_TRUNC` on a directory, which is never truncated, and
`EINVAL` for `O_CREAT` with `O_DIRECTORY`, as Linux has since 6.4. One answer
differs from Linux: `O_DIRECTORY` with `O_NOFOLLOW`, without `O_PATH`, on a
final link answers the kernel's `ELOOP` where Linux answers `ENOTDIR`. `lchmod` and
`fchmodat(AT_SYMLINK_NOFOLLOW)` answer `EOPNOTSUPP` for a link and change
nothing, as musl's own `fchmodat` does on Linux.

### Hard links (operator vote 2026-10-21)

Operator vote 2026-10-21 (`dec-2026-10-21-pouch-link-eperm`). Thylacine makes
no hard links, and no native call creates one. Pouch's `link` and `linkat`
answer `EPERM` without a trap, which is Linux's errno for a filesystem that
cannot make hard links. Before the vote they reached the unimplemented-call
sentinel and answered `ENOSYS`. Ported code falls back on `EPERM`:
fontconfig's cache lock takes a directory lock instead (Boosty B-3g). Plan 9's
APE answers `EMLINK`. `EPERM` is the answer the ported code is tested against.

### File locks (operator votes 34-35, 2026-10-29)

Operator votes 34 and 35 (`dec-2026-10-29-b3h-file-locks`; ARCH 9.6.11).
SYS_FILE_LOCK (137) answers 0, or -T_E_AGAIN when another owner's lock is in
the way of a take without `LOCK_WAIT`. It answers -T_E_INVAL for an op bit it
does not know, a type past `LOCK_UN`, TEST with `LOCK_UN` or `LOCK_WAIT`, and a
range whose last byte would pass 2^64. It answers -T_E_BADF for a handle that
names no Spoor, a navigation-only (`T_OPATH`) descriptor, a `LOCK_RD` take on a
descriptor not open for reading or a `LOCK_WR` take on one not open for
writing, and a Proc lock granted after another thread closed its descriptor
(the lock is dropped again first). It answers -T_E_NOLCK for a Dev that serves
no locks, a Proc whose lock table is full, a server that answers ERROR or GRACE
or does not serve Tlock (`ENOSYS`/`EOPNOTSUPP`), a server that refuses the
zero-name clone a Proc lock needs, a take when the server has no room for writes
to the file that must land before it and the wait for some gave up (LARDER-DESIGN
12.6), and, until Boosty B-3h3, a fidless cached open. A TEST whose `out` cannot be written answers -T_E_FAULT, and a wait a
caught note ends answers -T_E_INTR (Linux phenotype only until ARCH 8.8.3's
item 11c). A server's errno crosses by value inside [-4095,-2], -T_E_STALE
for an unlinked file's fid among them, except its `EBADF`, which reads
-T_E_IO.

### The debug memory file (operator vote 134, 2026-11-16)

Operator vote 134 (audit round 40 F5; DEBUG-FS-DESIGN 3.2). A read or write of
`/proc/<pid>/mem` answers the bytes moved (0 for a hole, for a write to a
read-only page and for a read of an execute-only page), -T_E_ACCES for every
authority refusal (the 2026-10-06 rule, DEBUG-FS-DESIGN 3), -T_E_BUSY when the
target address space's lock was busy on all eight tries of the copy (vote 132's
trylock and wait), and the bare -1 for a target that is gone, not ALIVE or not
stopped. It asks no debug-owner question: any caller with the authority may read
or write a target somebody else holds stopped, which is why a write stamps the
debug taint itself. EBUSY says only that the copy did not get the lock: the target
was found stopped on every try, and a retry may succeed. Linux sleeps on the mm
lock and answers -EIO only when a fatal signal ends the wait; 9front sleeps on the
segment lock. Neither gives this answer.
