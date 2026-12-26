---
id: abi-errno
type: abi
kind: registry
stability: append-only
title: "The errno registry — T_E_* and the POSIX-value contract"
pinned-by:
  - "_Static_assert per value (kernel/include/thylacine/errno.h, 49 asserts)"
mirrors:
  - "usr/lib/libthyla-rs/src/err.rs: enum Error + From<i32> + as_errno + Display"
  - "usr/lib/pouch/patches/0001-pouch-syscall-seam.patch: __syscall_ret (range contract, not a value list)"
created: 2026-08-02
updated: 2026-12-26
---
## The surface

Every syscall that fails returns `-T_E_<NAME>`. The registry's whole design
is one sentence: **each value is the AArch64 POSIX errno number**, so a
kernel return crosses into pouch's `errno` with no translation layer
anywhere.

| value | name | POSIX | meaning as used in this tree |
|---|---|---|---|
| 0 | `T_E_OK` | — | success (byte-count returners never name it) |
| 1 | `T_E_PERM` | EPERM | **never returned by a handler** — see the collision below |
| 2 | `T_E_NOENT` | ENOENT | walk miss, Spoor lookup miss, no such target Proc |
| 3 | `T_E_SRCH` | ESRCH | no such process — the `setpgid`/`getpgid`/`getsid` contour |
| 4 | `T_E_INTR` | EINTR | a blocking wait unwound to deliver a **caught** note (not death); a native caller re-issues, a Linux handler restarts iff `SA_RESTART` |
| 5 | `T_E_IO` | EIO | block-device failure, 9P `Rerror`, transport break |
| 7 | `T_E_2BIG` | E2BIG | the environment bounds only (`EXEC_ENV_MAX`); the ARGV bounds still answer `INVAL` — the asymmetry is tracked (#142), not accidental |
| 8 | `T_E_NOEXEC` | ENOEXEC | not a runnable image: the file resolved and may be executed, and this kernel cannot load it (empty, over `EXEC_FILE_MAX`, not an ELF, another machine's, malformed); `execve` and `SYS_SPAWN_FULL_ARGV`; never the answer for a read that failed, since a shell reads it as "run this as a script" |
| 9 | `T_E_BADF` | EBADF | empty slot, bad magic, wrong `KObj` kind for the op |
| 10 | `T_E_CHILD` | ECHILD | a wait names no matching child — every reap loop's termination condition (LINEAGE L-6b `wait4`) |
| 11 | `T_E_AGAIN` | EAGAIN | would block; note queue at depth without coalesce |
| 12 | `T_E_NOMEM` | ENOMEM | allocator or fixed-size table exhausted |
| 13 | `T_E_ACCES` | EACCES | **the "denied" code handlers actually use** |
| 14 | `T_E_FAULT` | EFAULT | a `uaccess` touch faulted on the supplied user VA |
| 16 | `T_E_BUSY` | EBUSY | per-Proc lock held and the op cannot wait; mount busy |
| 17 | `T_E_EXIST` | EEXIST | mount point taken; create collision -- answered before the parent's W check when the caller may search it (B-3b, Linux's order) |
| 18 | `T_E_XDEV` | EXDEV | a rename between two devices (two Devs, or two dev9p sessions), answered before the Dev's own op, its missing slot and its permission checks; Loom's RENAMEAT and LINK with a second handle on another session or Dev (vote M15, M17) |
| 19 | `T_E_NODEV` | ENODEV | the backing endpoint went away (any clean server-side close; Loom device-gone) |
| 20 | `T_E_NOTDIR` | ENOTDIR | X-search on a non-directory component — precedes the X-check, so 0755 and 0644 answer alike; distinct from `NOENT` ("safe to create") |
| 21 | `T_E_ISDIR` | EISDIR | write/create names a directory — the 9P server, or `SYS_OPEN_CREATE`'s lexical leaf rows |
| 22 | `T_E_INVAL` | EINVAL | structurally malformed argument |
| 23 | `T_E_NFILE` | ENFILE | a 9P session's fid table is at its cap (4096), or at the reserve boundary for a Proc that is not exempt, every slot bound or held for a `mkdir` in progress, and nothing owed would free one (ARCH 21.12; the kernel's own fids are given back first); the table is shared by every Proc on the session; also Stratum's answer, by value, to an attach past the 16,384 datasets numbered 0x8000 or above that one connection can hold |
| 24 | `T_E_MFILE` | EMFILE | a per-Proc table is full (the socket table `VIV_SOCK_MAX`); no free handle at or above a dup floor (HANDLE_DUP_TO's DUP_LOWEST, F_DUPFD); no slot for SYS_ACCOUNT CHILD's handle |
| 25 | `T_E_NOTTY` | ENOTTY | a `TC*`/`TIOC*` op on a non-tty fd; `isatty()` reads it via a failed `TIOCGWINSZ` |
| 27 | `T_E_FBIG` | EFBIG | file too large: a server's answer (the Mac app's `snarf` past 16 MiB), named at vote M15 |
| 28 | `T_E_NOSPC` | ENOSPC | bounded terminal interaction binding pool or identifier capacity exhausted; a memory account's child past the tree's depth |
| 30 | `T_E_ROFS` | EROFS | read-only file system: a server's answer (the Mac app's read-only shared folder, for a change the kernel's mode check passed on), named at vote M15 |
| 32 | `T_E_PIPE` | EPIPE | write to a closed read end |
| 34 | `T_E_RANGE` | ERANGE | in-range for the type, past an implementation limit |
| 36 | `T_E_NAMETOOLONG` | ENAMETOOLONG | file name too long: a server's answer, named at vote M15; `SYS_CHDIR`'s over-long path does not answer it yet |
| 37 | `T_E_NOLCK` | ENOLCK | `SYS_FILE_LOCK`: the Dev serves no locks, the server refuses (Rlock ERROR/GRACE/undefined status, a Tlock/Tgetlock Rlerror ENOSYS), or the Proc's lock-owner table is full (I-32) |
| 38 | `T_E_NOSYS` | ENOSYS | dispatch slot exists, handler is a placeholder |
| 39 | `T_E_NOTEMPTY` | ENOTEMPTY | an `rmdir` whose last component is `..` (the kernel, before any server is asked), or a server's answer for a directory that holds something; named at vote 223 |
| 40 | `T_E_LOOP` | ELOOP | a symlink chain past `STALK_MAX_FOLLOWS` (40), `O_NOFOLLOW` on a final symlink (DISTRO D-1), or a mount that would close a cycle in the mount graph (`SYS_MOUNT`, I-3) |
| 80 | `T_E_LIBBAD` | ELIBBAD | a good program whose interpreter is not a runnable image; `execve` answers it so a shell reports it instead of running a binary as a script (Linux's value; POSIX has none; operator vote 32) |
| 88 | `T_E_NOTSOCK` | ENOTSOCK | a socket call names an fd with no socktab entry |
| 90 | `T_E_MSGSIZE` | EMSGSIZE | a write to a hypha of more than its largest message; nothing was sent. Also the phenotype's `recvmsg` with more than 1024 entries (vote 223) |
| 93 | `T_E_PROTONOSUPPORT` | EPROTONOSUPPORT | a `SOCK_*`/`IPPROTO_*` the `/net` tree has no directory for |
| 95 | `T_E_OPNOTSUPP` | EOPNOTSUPP | appended at PTY-1d; emitted by `SYS_TTY_SIGNAL`'s stop class (PTY-1f) and `SYS_WSTAT` (a Dev with no metadata slot, dev9p's fidless cached open; G12) |
| 97 | `T_E_AFNOSUPPORT` | EAFNOSUPPORT | AF_INET6 and everything that is not AF_INET |
| 98 | `T_E_ADDRINUSE` | EADDRINUSE | netd refused an `announce` for this port — reported by `listen()`, not `bind()` |
| 103 | `T_E_CONNABORTED` | ECONNABORTED | an `accept()` whose connection the data open then refused |
| 106 | `T_E_ISCONN` | EISCONN | a second `connect()` on a connected entry |
| 107 | `T_E_NOTCONN` | ENOTCONN | `getpeername()`/`shutdown()` on an entry still FRESH |
| 110 | `T_E_TIMEDOUT` | ETIMEDOUT | a `tsleep`/`torpor_wait` deadline elapsed |
| 111 | `T_E_CONNREFUSED` | ECONNREFUSED | netd rejected the dial, or the data open failed after connect |
| 116 | `T_E_STALE` | ESTALE | the number that `SYS_HANDLE_DUP_TO` with `SYS_HANDLE_EXPECT` was to replace names another file by now, or none; the descriptor's file has died on its server (Stratum kills an unlinked file's fids and reuses the number), or a loose cached open's re-walk no longer reaches its file (renamed, unlinked or replaced since the open): `SYS_FILE_LOCK`, and `SYS_WSTAT` on such an open; also a server's answer for its own dead handle when its client must tell that from a lost link: `tapestryd`'s present on a dormant pixel generation and HIN1's `BadHandle` (vote 66), and its answer on graphics memory whose one export a stall used up, which the client allocates again (vote M128); and `SYS_ACCOUNT` or the spawn account tail naming an account by an incarnation that is not its own (vote 76) |
| 122 | `T_E_DQUOT` | EDQUOT | a server refused a write-behind run for quota: passed through as `T_E_NOSPC` is (vote M28); the kernel raises it nowhere else |
| 125 | `T_E_CANCELED` | ECANCELED | a Loom chain op cancelled by a failed predecessor |

The **socket family** (24 remapped to EMFILE for the socket table, and 88/93/97/98/103/106/107/111) was appended at VIVARIUM V-5, its values read directly from `third_party/musl/arch/generic/bits/errno.h` because a Linux guest's libc compares against exactly those numbers — collapsing them to `EINVAL` would make a guest retry a connection that can never succeed. `INTR` (4), `2BIG` (7), `CHILD` (10) and `NOTTY` (25) each landed under the same append-under-ratified-scripture precedent the `-1` and change-protocol sections describe.

Two distinctions the names do not carry on their face. `T_E_ACCES` is a
**per-handle or per-page** rights failure; `T_E_PERM` is a **Proc-wide
capability** failure — except that the latter is unreturnable, so in
practice capability refusals also come back as `ACCES`. And `T_E_NODEV` is
broader than its name: any clean server-side close qualifies, not only an
actual device removal.

## The `-1` collision — why `T_E_PERM` is defined but forbidden

`T_E_PERM` is 1, so `-T_E_PERM` is `-1` — and `-1` is the tree's *generic*
failure sentinel, the value every un-upgraded handler still returns. The
pouch boundary-line resolves the ambiguity in favour of the sentinel:
`__syscall_ret` tests `r == -1` **before** the range test and maps it to
`EIO`. A handler that returned `-T_E_PERM` meaning "permission denied"
would therefore surface in userspace as `EIO`, silently.

So the registry holds a value that no handler may produce. It stays for two
reasons: the number is fixed by POSIX and cannot be reassigned, and
kernel-side code that *translates inbound* POSIX errnos (a 9P client reading
an `Rlerror`) needs the symbol. **The constraint is on the
return-from-syscall direction only.**

The native mirror reaches the same conclusion independently:
`Error::from_syscall_return` maps `-1` to `Io`, not `NotPermitted`, and says
why — aliasing `-1` onto the loaded `NotPermitted` variant had mislabelled
every flat-error failure (a missing file, a denied write, a bad fd) as a
permission problem.

## Change protocol

**Append-only, and never renumber.** A new error takes the POSIX number it
needs; a retired one keeps its slot reserved rather than being reused for a
different meaning. Adding, removing or renumbering a value is an
audit-bearing change over every syscall surface that emits or interprets it.

The three ranges a return value can fall in, as the seam reads them:

- `>= 0` — success (often a byte count).
- `== -1` — the generic sentinel → `EIO`. Tested first, because `-1` also
  satisfies the range test below.
- `[-4095, -2]` — an explicit errno, passed through untranslated.

## Where the registry is mirrored, and where it has drifted

**`usr/lib/libthyla-rs/src/err.rs`** is the only value-by-value mirror. It
enumerates **33** of the 48 non-zero values (`as_errno`, re-derived 2026-12-25): 1, 2, 3, 5, 8, 9, 11,
12, 13, 14, 16, 17, 18, 20, 21, 22, 23, 24, 27, 28, 30, 32, 34, 36, 37, 38, 39, 40, 80, 95, 110, 111, 116. FT-2 added
`TooManyFilesInSystem` (23); `DQUOT` (122, vote M28) was appended past the mirror. Vote M15 added
`CrossesDevices` (18), `FileTooLarge` (27), `ReadOnlyFilesystem` (30) and `NameTooLong` (36); the ENOEXEC
chunk's `NotExecutable` (8) and `BadInterpreter` (80) had joined unrecorded here. Missing —
**15** — is dominated by the V-5 socket family: `INTR` (4), `2BIG` (7),
`CHILD` (10), `NODEV` (19), `NOTTY` (25), `NOTSOCK` (88), `MSGSIZE` (90),
`PROTONOSUPPORT` (93), `AFNOSUPPORT` (97), `ADDRINUSE` (98),
`CONNABORTED` (103), `ISCONN` (106), `NOTCONN` (107), `DQUOT` (122) and `CANCELED` (125).
B-3h's `NOLCK` (37, `NoLocks`) and `STALE` (116, `StaleFile`) landed with the
native lock wrappers in Boosty B-3h4.
`CONNREFUSED` (111) joined on 2026-09-24 as `ConnectionRefused`, because haul
now branches on it, per this page's own rule (last Prosecution bullet), and
`OPNOTSUPP` (95) on 2026-10-22 as `Unsupported`, once `SYS_WSTAT` answered it
to native `chmod` and `touch` (G12) and would otherwise have read "kernel error
(errno 95)". `SRCH` (3, `NoSuchProcess`) and `NOSPC` (28, `NoSpace`) had
joined earlier, unrecorded here until this count was re-derived from
`errno.h` and `as_errno`. The gap grew, not shrank, since this section last read
"missing four": the mirror gained `NotADirectory` (20), `IsADirectory` (21)
and `SymlinkLoop` (40), but the whole socket family plus INTR/2BIG/CHILD/NOTTY
appended past it.

This does not lose information: `Other(i32)` carries any unenumerated errno
through, deliberately, so unknown kernel errors stay observable. The cost is
that a native program cannot name them. A cancelled Loom chain op surfaces as
`Error::Other(125)`, displaying as `kernel error (errno 125)` and matchable only
against a magic number.

The asymmetry ran the other way once, too: `err.rs` named
`DirectoryNotEmpty` (39) from #80 on, a server's value that crossed by itself,
before `errno.h` had `T_E_NOTEMPTY` (vote 223).

**Nothing catches the lag.** The kernel's discipline is a `_Static_assert`
per value; the Rust side has no equivalent, and no test compares the two
lists. `tools/check-err-rs.py` (run by `tools/build.sh` since 2026-11-14) checks only that err.rs agrees with
itself -- each variant's errno decodes back to it and has a text -- because libthyla-rs runs on no host, so a
`#[test]` there would run nowhere; which values it should name is still this page's audit rule. Each append owed a mirror update by the audit rule above; the build
stayed green through every omission. Tracked as task #34.

**`usr/lib/libt`** deliberately holds no mirror — the C wrappers return the
raw negative and let the caller interpret it.

**Stratum** does not mirror this registry; it has its own `STM_E*` space and
the 9P layer translates.

## Prosecution

- A handler returning `-T_E_PERM` produces `EIO` in userspace. Use
  `-T_E_ACCES`.
- A handler returning a value below `-4095` falls outside the passthrough
  range; the native side saturates it to `Other(i32::MAX)` rather than
  wrap-casting, so the bug surfaces as a visible outlier instead of aliasing
  onto a real variant. The pouch side has no such guard.
- Renumbering any value breaks the no-translation property silently — the
  build passes, and userspace gets a different error than the kernel meant.
- A new value with no `err.rs` variant is *safe* but *unnameable*. If a
  native consumer must branch on it, the variant is owed.

## Referenced by

[[sub-pouch-seam]] · [[sub-pouch-fs]] · [[sub-kernel-ninep-client]] ·
[[abi-caps]] · [[moc-boundary]].

`T_E_NOSPC` (28) maps to Rust `Error::NoSpace` in both directions and in
Display. The C libt wrappers return it unchanged; pouch already passes -28
through its existing explicit-errno range. No slot is renumbered.
