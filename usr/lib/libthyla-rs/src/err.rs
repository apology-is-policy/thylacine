// libthyla-rs::err — Thylacine error type for native userspace.
//
// The foundational error type every libthyla-rs module reports through
// (and every native Thylacine Rust program propagates via `?`). Maps
// the kernel's T_E_* registry — pinned by `_Static_assert` in
// kernel/include/thylacine/errno.h, designed in docs/ERRORS.md — to a
// strongly-typed Rust enum, plus Thylacine-specific variants the
// registry doesn't yet cover.
//
// Foundation chunk: U-2a per docs/UTOPIA-SHELL-DESIGN.md §15. Every
// subsequent libthyla-rs module (t::handle, t::fs, t::process,
// t::notes, ...) reports through this type.
//
// CONVENTIONS:
//   - Each enumerated variant has a POSIX-aligned errno value; values
//     match kernel/include/thylacine/errno.h's `_Static_assert` pins.
//     The mapping is the single source of truth for libthyla-rs → kernel
//     errno round-tripping.
//   - `Other(i32)` carries any errno value not enumerated above so
//     unknown kernel errors stay observable instead of being silently
//     dropped.
//   - `From<i32>` maps a positive errno integer to a variant.
//   - `Error::from_syscall_return(rc: i64) -> Result<i64>` is the
//     canonical syscall-return decoder reused by every typed wrapper
//     module: rc ≥ 0 → Ok(rc); rc < 0 → Err(Error::from(-rc as i32)).
//
// no_std + no_alloc: variants are unit or carry a single i32; the
// Display impl uses static strings; no String, no Box, no heap.
//
// TRAPS:
//   - T_E_PERM (= 1) collides with the kernel's flat -1 GENERIC error
//     sentinel. The kernel forbids any handler returning -T_E_PERM
//     (errno.h: handlers use -T_E_ACCES = 13 for "denied"), so a -1 from
//     a syscall NEVER means EPERM -- it means "unspecified failure."
//     from_syscall_return() therefore maps -1 to `Io` (matching the pouch
//     boundary-line's -1 -> EIO choice), NOT to `NotPermitted` (RW-3
//     R4-F1: aliasing -1 onto NotPermitted mislabeled every flat-error
//     failure as a permission problem). `NotPermitted` is reachable only
//     via an explicit `Error::from(1)` (a real, non-kernel EPERM source).

use core::fmt;

/// A `Result` with `libthyla_rs::err::Error` as the error type.
///
/// Every fallible operation in libthyla-rs returns this alias. New
/// userspace Rust code is encouraged to `use libthyla_rs::err::Result;`
/// at the top of each module and use bare `Result<T>`.
pub type Result<T> = core::result::Result<T, Error>;

/// Errors reported by Thylacine syscalls and libthyla-rs operations.
///
/// Marked `#[non_exhaustive]` so the registry can grow without breaking
/// downstream `match` arms. Pattern-match with a `_ =>` arm to stay
/// forward-compatible.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
#[non_exhaustive]
pub enum Error {
    /// Operation not permitted — capability missing
    /// (e.g., `CAP_HW_CREATE` for `SYS_MMIO_CREATE`).
    /// Maps `T_E_PERM` = 1 (POSIX `EPERM`).
    NotPermitted,

    /// No such file, directory, or namespace entry.
    /// Maps `T_E_NOENT` = 2 (POSIX `ENOENT`).
    NotFound,

    /// No such process: a pid-addressed operation names no live Proc
    /// (a note posted to a pid nobody holds).
    /// Maps `T_E_SRCH` = 3 (POSIX `ESRCH`).
    NoSuchProcess,

    /// I/O error from a transport, block device, or 9P session.
    /// Maps `T_E_IO` = 5 (POSIX `EIO`).
    Io,

    /// Not a runnable image: the file resolved and may be executed, and it
    /// is not something this kernel can load.
    /// Maps `T_E_NOEXEC` = 8 (POSIX `ENOEXEC`).
    NotExecutable,

    /// A good program whose interpreter is not a runnable image.
    /// Maps `T_E_LIBBAD` = 80 (Linux `ELIBBAD`).
    BadInterpreter,

    /// Bad handle: handle table slot empty, magic-corrupted, or holds
    /// the wrong `KObj` kind for the requested operation.
    /// Maps `T_E_BADF` = 9 (POSIX `EBADF`).
    BadHandle,

    /// Resource temporarily unavailable (would-block on a non-blocking
    /// read, NoteQueue at depth without coalesce, etc.).
    /// Maps `T_E_AGAIN` = 11 (POSIX `EAGAIN`).
    WouldBlock,

    /// Out of memory: allocator or fixed-size table exhausted.
    /// Maps `T_E_NOMEM` = 12 (POSIX `ENOMEM`).
    NoMemory,

    /// Permission denied at the handle-rights or page-permission level
    /// (the rights mask blocks the op, or a PTE permission check fails).
    /// Distinct from `NotPermitted`: this is per-handle/per-page; that
    /// is Proc-wide capability.
    /// Maps `T_E_ACCES` = 13 (POSIX `EACCES`).
    PermissionDenied,

    /// Bad address: a user VA argument took a translation/permission
    /// fault under the kernel's `uaccess` checks.
    /// Maps `T_E_FAULT` = 14 (POSIX `EFAULT`).
    BadAddress,

    /// Resource busy: per-Proc lock held and the op can't wait, or a
    /// mount-busy rejection.
    /// Maps `T_E_BUSY` = 16 (POSIX `EBUSY`).
    Busy,

    /// Already exists: target path holds a mount or namespace entry.
    /// Maps `T_E_EXIST` = 17 (POSIX `EEXIST`).
    Exists,

    /// Not a directory: a path prefix component names something that is
    /// not a directory, so resolution could not continue through it
    /// (`/bin/ls/foo`). Distinct from `NotFound` -- that one means the
    /// component is absent and the path could exist later; this one means
    /// the path can never resolve as written.
    /// Maps `T_E_NOTDIR` = 20 (POSIX `ENOTDIR`).
    NotADirectory,

    /// Invalid argument: structurally malformed (NULL where non-NULL
    /// required, out-of-range integer, alignment violated, size
    /// exceeds bound).
    /// Maps `T_E_INVAL` = 22 (POSIX `EINVAL`).
    InvalidArgument,

    /// No space left: a mount into a namespace whose mount table is full, or
    /// a server's full store, which crosses by value.
    /// Maps `T_E_NOSPC` = 28 (POSIX `ENOSPC`).
    NoSpace,

    /// Broken pipe: pipe or socket write hit a closed read end.
    /// Maps `T_E_PIPE` = 32 (POSIX `EPIPE`).
    BrokenPipe,

    /// Numerical result out of range (in-range per type but exceeds
    /// an implementation limit, e.g., handle count over the bound).
    /// Maps `T_E_RANGE` = 34 (POSIX `ERANGE`).
    OutOfRange,

    /// No locks available: the file's service takes no byte-range locks, its
    /// server refused one, or the Proc's lock-owner table is full.
    /// Maps `T_E_NOLCK` = 37 (POSIX `ENOLCK`).
    NoLocks,

    /// Function not implemented: syscall slot is a placeholder or
    /// the code path is stubbed at v1.0.
    /// Maps `T_E_NOSYS` = 38 (POSIX `ENOSYS`).
    NotImplemented,

    /// Operation timed out: a `tsleep` or `torpor_wait` deadline
    /// elapsed without satisfying the wait condition.
    /// Maps `T_E_TIMEDOUT` = 110 (POSIX `ETIMEDOUT`).
    TimedOut,

    /// Connection refused: the dial reached the peer and it turned the call
    /// away (a RST), or netd rejected the dial.
    /// Maps `T_E_CONNREFUSED` = 111 (POSIX `ECONNREFUSED`).
    ConnectionRefused,

    /// Stale file: the descriptor's file has died on its server (Stratum
    /// ends an unlinked file's fids).
    /// Maps `T_E_STALE` = 116 (POSIX `ESTALE`).
    StaleFile,

    /// A rename whose two directories are on different devices: two
    /// services, or two 9P servers. `mv` reads it as "copy, then remove".
    /// Maps `T_E_XDEV` = 18 (POSIX `EXDEV`).
    CrossesDevices,

    /// A file grew past what its server holds (the Mac app's `snarf` past
    /// 16 MiB). Server-originated. Maps `T_E_FBIG` = 27 (POSIX `EFBIG`).
    FileTooLarge,

    /// A change to a file system served read-only. Server-originated.
    /// Maps `T_E_ROFS` = 30 (POSIX `EROFS`).
    ReadOnlyFilesystem,

    /// A name or a path past a bound. Server-originated. Maps
    /// `T_E_NAMETOOLONG` = 36 (POSIX `ENAMETOOLONG`).
    NameTooLong,

    /// A 9P session's fid table holds only bound fids, so an open or a walk
    /// could not take one (ARCH 21.12); the table is shared by every Proc on
    /// the session. Maps `T_E_NFILE` = 23 (POSIX `ENFILE`).
    TooManyFilesInSystem,

    /// The Proc's handle table has no free slot for the handle a call would
    /// install. Maps `T_E_MFILE` = 24 (POSIX `EMFILE`).
    TooManyOpenFiles,

    /// Target is a directory where a non-directory was required (e.g.
    /// `unlink` of a directory -- use `remove_dir`). POSIX `EISDIR` = 21.
    ///
    /// A SERVER verdict that crossed the syscall boundary by value (#80) before
    /// the kernel named it `T_E_ISDIR` (#50); `SYS_OPEN_CREATE` answers it too,
    /// for a lexical directory leaf. Maps `T_E_ISDIR` = 21.
    IsADirectory,

    /// Directory not empty: `remove_dir` on a populated directory (the server's
    /// answer, by value) or on a path that ends in `..` (the kernel's).
    /// Maps `T_E_NOTEMPTY` = 39 (POSIX `ENOTEMPTY`).
    DirectoryNotEmpty,

    /// Symlink resolution did not terminate, or terminated on a link the caller
    /// refused to follow. Two distinct emitters share the code, as on Linux
    /// (DISTRO D-1): the resolver exceeded `STALK_MAX_FOLLOWS` (a cycle, or a
    /// chain too deep), OR the final component is a symlink and the open passed
    /// `T_ONOFOLLOW` without `T_OPATH` -- the caller asked for not-a-symlink and
    /// got one.
    /// Maps `T_E_LOOP` = 40 (POSIX `ELOOP`).
    SymlinkLoop,

    /// The object's service has no such operation: a metadata change on a
    /// file whose service keeps no metadata (a kernel device such as `/dev/null`).
    /// Maps `T_E_OPNOTSUPP` = 95 (POSIX `EOPNOTSUPP`).
    Unsupported,

    /// Pass-through for errno values not enumerated above. The carried
    /// integer is the positive errno reported by the kernel (i.e.,
    /// `-rc` where `rc` was the syscall return). Lets unknown errors
    /// propagate instead of being dropped to a synthetic variant.
    Other(i32),

    // ---- library-only variants (no POSIX errno mapping) ----

    /// `read` returned `Ok(0)` (EOF) before `read_exact` could fill
    /// its buffer. Library-only; not produced by any kernel syscall.
    /// `as_errno()` returns `0`. Added at U-2c-io.
    UnexpectedEof,

    /// `write` returned `Ok(0)` before `write_all` could drain its
    /// buffer (the underlying writer stopped making progress while
    /// claiming success). Library-only; `as_errno()` returns `0`.
    /// Added at U-2c-io.
    WriteZero,
}

impl Error {
    /// Returns the POSIX-aligned errno integer for this error.
    ///
    /// Inverse of `From<i32>`. Useful when crossing a foreign interface
    /// (Linux syscall shim, JSON payload, etc.) that wants the raw
    /// errno number.
    #[inline]
    #[must_use]
    pub const fn as_errno(self) -> i32 {
        match self {
            Error::NotPermitted     => 1,
            Error::NotFound         => 2,
            Error::NoSuchProcess    => 3,
            Error::Io               => 5,
            Error::NotExecutable    => 8,
            Error::BadInterpreter   => 80,
            Error::BadHandle        => 9,
            Error::WouldBlock       => 11,
            Error::NoMemory         => 12,
            Error::PermissionDenied => 13,
            Error::BadAddress       => 14,
            Error::Busy             => 16,
            Error::Exists           => 17,
            Error::NotADirectory    => 20,
            Error::IsADirectory     => 21,
            Error::InvalidArgument  => 22,
            Error::NoSpace          => 28,
            Error::BrokenPipe       => 32,
            Error::OutOfRange       => 34,
            Error::NoLocks          => 37,
            Error::NotImplemented   => 38,
            Error::DirectoryNotEmpty => 39,
            Error::SymlinkLoop      => 40,
            Error::Unsupported      => 95,
            Error::TimedOut         => 110,
            Error::ConnectionRefused => 111,
            Error::StaleFile        => 116,
            Error::CrossesDevices   => 18,
            Error::FileTooLarge     => 27,
            Error::ReadOnlyFilesystem => 30,
            Error::NameTooLong      => 36,
            Error::TooManyFilesInSystem => 23,
            Error::TooManyOpenFiles => 24,
            Error::Other(e)         => e,
            // Library-only variants have no POSIX errno mapping.
            Error::UnexpectedEof    => 0,
            Error::WriteZero        => 0,
        }
    }

    /// Decode a raw syscall return value into a `Result<i64>`.
    ///
    /// The Thylacine syscall ABI returns non-negative values on
    /// success and `-T_E_<NAME>` (a small negative integer in the
    /// `[-4095, -1]` range) on failure. This helper does the dispatch
    /// in one place; every typed wrapper module in libthyla-rs reuses
    /// it so the convention is enforced from one call site, not
    /// scattered.
    ///
    /// Example (sketch):
    ///
    /// ```ignore
    /// use libthyla_rs::err::{Error, Result};
    ///
    /// fn read(fd: i32, buf: &mut [u8]) -> Result<usize> {
    ///     let rc = unsafe { t_read(fd as i64, buf.as_mut_ptr(), buf.len()) };
    ///     let n = Error::from_syscall_return(rc)?;
    ///     Ok(n as usize)
    /// }
    /// ```
    #[inline]
    pub fn from_syscall_return(rc: i64) -> Result<i64> {
        if rc >= 0 {
            Ok(rc)
        } else if rc == -1 {
            // RW-3 R4-F1: the kernel's flat -1 is its GENERIC error sentinel,
            // NOT EPERM. errno.h forbids any handler returning -T_E_PERM (=1)
            // -- handlers use -T_E_ACCES (13) for "denied" -- so a -1 never
            // means "operation not permitted." Map it to Io (matching the pouch
            // boundary-line's -1 -> EIO choice) rather than aliasing onto the
            // loaded `NotPermitted` variant, which mislabeled every flat-error
            // failure (missing file, denied write, bad fd) as a permission
            // problem. The per-cause -T_E_* upgrade across the kernel handlers
            // is the systemic fix (ERRORS.md rollout; the F7 re-vote).
            Err(Error::Io)
        } else {
            // POSIX errnos fit in i32. A kernel handler returning a
            // wildly out-of-range negative value (well below -i32::MAX)
            // is a bug; saturate to i32::MAX rather than wrap-cast so
            // the bug surfaces as a distinct (and visible) `Other(MAX)`
            // instead of silently aliasing onto a real variant.
            let errno = if rc < -(i32::MAX as i64) {
                i32::MAX
            } else {
                // rc is in [i32::MIN..-1]; -rc fits in i32 by the bound.
                (-rc) as i32
            };
            Err(Error::from(errno))
        }
    }
}

impl From<i32> for Error {
    #[inline]
    fn from(errno: i32) -> Self {
        match errno {
            1   => Error::NotPermitted,
            2   => Error::NotFound,
            3   => Error::NoSuchProcess,
            5   => Error::Io,
            8   => Error::NotExecutable,
            80  => Error::BadInterpreter,
            9   => Error::BadHandle,
            11  => Error::WouldBlock,
            12  => Error::NoMemory,
            13  => Error::PermissionDenied,
            14  => Error::BadAddress,
            16  => Error::Busy,
            17  => Error::Exists,
            20  => Error::NotADirectory,
            21  => Error::IsADirectory,
            22  => Error::InvalidArgument,
            28  => Error::NoSpace,
            32  => Error::BrokenPipe,
            34  => Error::OutOfRange,
            37  => Error::NoLocks,
            38  => Error::NotImplemented,
            39  => Error::DirectoryNotEmpty,
            40  => Error::SymlinkLoop,
            95  => Error::Unsupported,
            110 => Error::TimedOut,
            111 => Error::ConnectionRefused,
            116 => Error::StaleFile,
            18  => Error::CrossesDevices,
            27  => Error::FileTooLarge,
            30  => Error::ReadOnlyFilesystem,
            36  => Error::NameTooLong,
            23  => Error::TooManyFilesInSystem,
            24  => Error::TooManyOpenFiles,
            n   => Error::Other(n),
        }
    }
}

impl fmt::Display for Error {
    fn fmt(&self, f: &mut fmt::Formatter<'_>) -> fmt::Result {
        let msg: &'static str = match self {
            Error::NotPermitted     => "operation not permitted",
            Error::NotFound         => "no such file or namespace entry",
            Error::NoSuchProcess    => "no such process",
            Error::Io               => "I/O error",
            Error::BadHandle        => "bad handle",
            Error::WouldBlock       => "resource temporarily unavailable",
            Error::NoMemory         => "out of memory",
            Error::PermissionDenied => "permission denied",
            Error::BadAddress       => "bad address",
            Error::Busy             => "resource busy",
            Error::NotExecutable    => "not a runnable image",
            Error::BadInterpreter   => "its interpreter is not a runnable image",
            Error::Exists           => "already exists",
            Error::NotADirectory    => "not a directory",
            Error::IsADirectory     => "is a directory",
            Error::InvalidArgument  => "invalid argument",
            Error::NoSpace          => "no space left",
            Error::BrokenPipe       => "broken pipe",
            Error::OutOfRange       => "result out of range",
            Error::NoLocks          => "no locks available",
            Error::NotImplemented   => "function not implemented",
            Error::DirectoryNotEmpty => "directory not empty",
            Error::SymlinkLoop      => "too many levels of symbolic links",
            Error::Unsupported      => "operation not supported",
            Error::TimedOut         => "operation timed out",
            Error::ConnectionRefused => "connection refused",
            Error::StaleFile        => "stale file handle",
            Error::CrossesDevices   => "invalid cross-device link",
            Error::FileTooLarge     => "file too large",
            Error::ReadOnlyFilesystem => "read-only file system",
            Error::NameTooLong      => "file name too long",
            Error::TooManyFilesInSystem => "too many files open in system",
            Error::TooManyOpenFiles => "too many open files",
            Error::Other(_)         => "kernel error",
            Error::UnexpectedEof    => "unexpected end of file",
            Error::WriteZero        => "writer made no progress",
        };
        f.write_str(msg)?;
        if let Error::Other(n) = self {
            // Surface the raw errno so the caller can still see what
            // the kernel produced; without this the catch-all variant
            // would erase the distinguishing information.
            write!(f, " (errno {})", n)?;
        }
        Ok(())
    }
}
