// libthyla-rs::notes — Thylacine note delivery, fd-shaped.
//
// `Notes` is RAII over a SYS_NOTE_OPEN fd. `read` blocks for the next
// deliverable note; `try_read` returns immediately if the queue is
// empty. `send` (free fn) posts a note to self or to a child Proc.
// `mask` / `with_mask` adjust the calling Thread's note_mask (Plan 9
// signal-blocking semantics, per-Thread).
//
// Foundation chunk: U-2e per docs/UTOPIA-SHELL-DESIGN.md §15.6.6.
// Designed for the shell's main loop, which polls one notes fd per
// child plus its own and dispatches synchronously when the kernel
// wakes us. Mask-then-poll is safe — kernel post-then-wake serializes
// under the queue lock; sub-chunk 13a audited the wakeup contract.
//
// FD vs HANDLER:
//   The async-handler path (SYS_NOTIFY / SYS_NOTED) is the libc-compat
//   opt-in (pouch wraps that path for musl). Native Thylacine programs
//   should use the fd-shaped path here — no async-cancel-safety hell,
//   no signal-restart torture, the same poll() loop everything else
//   uses. NOVEL.md §3.1 documents the choice. `PollNote` below uses the
//   handler path with a handler that does nothing, for a program that
//   wants one note and leaves the others their default action.
//
// PERMISSION GATE:
//   `send` accepts NoteTarget::SelfProc unconditionally and
//   NoteTarget::Pid(p) only when p is a child of the calling Proc.
//   v1.0 has no CAP_KILL; v1.x will extend the gate.
//
// `snare:` PREFIX:
//   `snare:*` names are reserved for kernel-synthetic fault posters. The
//   kernel refuses a userspace SYS_POSTNOTE of one to another Proc, and a
//   self-post of segv, bus, ill, fpe or abort ENDS the caller with that
//   snare instead of queueing it (operator vote 2026-10-14) -- the path
//   Pouch's raise(SIGSEGV) takes. `send` returns, so it refuses every
//   `snare:` name with Error::InvalidArgument before the kernel sees it.

use crate::err::{Error, Result};
use crate::handle::{Handle, Rights};
use crate::poll::AsFd;
use crate::{
    t_note_dispose, t_note_mask, t_note_open, t_notify, t_postnote, t_read, t_poll, TNoteRecord, TPollFd,
    T_NOTE_BIT_CHILD_EXIT, T_NOTE_BIT_INTERRUPT, T_NOTE_BIT_KILL, T_NOTE_BIT_PIPE,
    T_NOTE_BIT_SAK, T_NOTE_BIT_SNARE, T_NOTE_BIT_TERM, T_NOTE_BIT_TTY, T_NOTE_BIT_USR1,
    T_NOTE_BIT_THREADINT, T_NOTE_BIT_USR2, T_NOTE_MASK_SUPPORTED,
    T_NOTE_DISP_CAUGHT, T_NOTE_DISP_DEFAULT, T_NOTE_DISP_IGNORE, T_NOTE_DISP_RESTART,
    T_NOTE_NAME_MAX, T_NOTED_NCONT,
    T_POLLIN, T_POSTNOTE_SELF_PID, T_SYS_NOTED,
};
use alloc_crate::string::String;
use core::mem;

/// Process identifier. Mirrors the kernel's `pid_t` (i32).
pub type Pid = i32;

// =============================================================================
// Note + NoteTarget + NoteClass.
// =============================================================================

/// One note delivered to the calling Proc.
///
/// `name` is the note class (e.g. "interrupt", "kill", "child_exit",
/// "pipe", or a user-defined name). `arg` is a small int slot that
/// kernel-synthetic posters use to pack additional data — `child_exit`
/// packs `(child_pid << 16) | (status & 0xffff)`; user-posted notes
/// carry `arg == 0` at v1.0 (SYS_POSTNOTE doesn't accept an arg yet).
/// `from` is the sender's pid, or `None` if the kernel synthesized
/// the note (proc-exit, pipe-EPIPE).
#[derive(Clone, Debug)]
pub struct Note {
    /// Note name; mask-routable via `NoteClass`.
    pub name: String,
    /// Sender-supplied or kernel-packed argument.
    pub arg: u32,
    /// Sender's pid, or None for kernel-synthetic.
    pub from: Option<Pid>,
    /// Monotonic kernel time at post.
    pub timestamp_ns: u64,
}

impl Note {
    /// `true` iff this note's name is `"kill"`. `kill` is the special
    /// non-catchable note; the kernel removes it from fd consumption
    /// in `notes_dequeue_for_fd_locked` (R2-F1 audit), so a Note
    /// observed through `Notes::read` is NEVER a kill — but `is_kill`
    /// is still useful for code that consumes the kernel's fd via
    /// some other route (`stratumd` byte-mode SrvConn, future
    /// `t::process::Child::wait_kill_or_exit`).
    #[must_use]
    pub fn is_kill(&self) -> bool {
        self.name == "kill"
    }

    /// `true` iff the name has the `snare:` prefix (kernel-synthetic
    /// fault family — segv / bus / align / bti / brk / ill / fpe).
    /// Notes::send rejects userspace posts of `snare:*` at the
    /// kernel boundary; this predicate is for read-side classification.
    #[must_use]
    pub fn is_snare(&self) -> bool {
        self.name.starts_with("snare:")
    }
}

/// Who to send a note to.
///
/// At v1.0, `Pid(p)` is only allowed if `p` is a child of the calling
/// Proc OR equals the caller's own pid. SelfProc is the canonical
/// self-post (maps to the kernel's `pid == 0` self-post sentinel).
/// Future v1.x adds process groups + CAP_KILL.
#[derive(Copy, Clone, Debug)]
pub enum NoteTarget {
    /// Send the note to the calling Proc. Always allowed.
    SelfProc,
    /// Send to a specific Proc by pid. Caller must be the target's
    /// parent or be the target itself.
    Pid(Pid),
}

impl NoteTarget {
    #[inline]
    fn to_kernel_pid(self) -> i64 {
        match self {
            NoteTarget::SelfProc => T_POSTNOTE_SELF_PID,
            NoteTarget::Pid(p) => p as i64,
        }
    }
}

/// One of the kernel's mask-routable note classes. Surfaces the
/// `NOTE_BIT_*` positions as a typed enum so callers don't pass raw
/// integers around. Bit position is exposed via `bit()`.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub enum NoteClass {
    /// `interrupt` — Ctrl-C / SIGINT analogue.
    Interrupt,
    /// `kill` — non-catchable; the mask bit is reserved but the
    /// kernel ignores it for kill delivery (N-4 invariant).
    Kill,
    /// `pipe` — write-to-closed analogue (SIGPIPE).
    Pipe,
    /// `child_exit` — a child Proc reaped (SIGCHLD analogue).
    ChildExit,
    /// `snare:*` family — kernel-synthetic fault notes. The mask bit
    /// is reserved at v1.0 (proc_fault_terminate bypasses notes_post)
    /// and becomes load-bearing in v1.x.
    Snare,
    /// `tty:*` family — winch / susp / cont / quit / hup, ONE bit for
    /// all five (per-kind masking is a v1.x extension). Masking it
    /// defers `^Z`: the kernel's post-time decider sees no thread
    /// willing to take the stop, so it POSTS the note instead, and the
    /// deferred stop lands at the EL0-return tail once the mask lifts.
    Tty,
    /// `sak` — the trusted-path note (IM-1): a serial BREAK opened a
    /// trusted episode and the receiver (the trusted login authority) is
    /// its consumer. Kernel-synthetic-only; default IGNORE.
    Sak,
    /// `term` — a request to end (SIGTERM). Catchable; default terminate.
    Term,
    /// `usr1` — SIGUSR1: the program's own. Catchable; default terminate.
    Usr1,
    /// `usr2` — SIGUSR2: the program's own. Catchable; default terminate.
    Usr2,
    /// `threadint` — a process ends a wait of one of its own threads. Only the
    /// process itself posts it, to one thread. Catchable; default IGNORE.
    ThreadInt,
}

impl NoteClass {
    /// The `NOTE_BIT_*` bit position for this class.
    #[inline]
    #[must_use]
    pub const fn bit(self) -> u8 {
        match self {
            NoteClass::Interrupt => T_NOTE_BIT_INTERRUPT,
            NoteClass::Kill => T_NOTE_BIT_KILL,
            NoteClass::Pipe => T_NOTE_BIT_PIPE,
            NoteClass::ChildExit => T_NOTE_BIT_CHILD_EXIT,
            NoteClass::Snare => T_NOTE_BIT_SNARE,
            NoteClass::Tty => T_NOTE_BIT_TTY,
            NoteClass::Sak => T_NOTE_BIT_SAK,
            NoteClass::Term => T_NOTE_BIT_TERM,
            NoteClass::Usr1 => T_NOTE_BIT_USR1,
            NoteClass::Usr2 => T_NOTE_BIT_USR2,
            NoteClass::ThreadInt => T_NOTE_BIT_THREADINT,
        }
    }

    /// Every class, in bit order. The one place a new variant has to be
    /// added for `MASK_SUPPORTED_COVERS_EVERY_CLASS` below to see it.
    pub const ALL: [NoteClass; 11] = [
        NoteClass::Interrupt,
        NoteClass::Kill,
        NoteClass::Pipe,
        NoteClass::ChildExit,
        NoteClass::Snare,
        NoteClass::Tty,
        NoteClass::Sak,
        NoteClass::Term,
        NoteClass::Usr1,
        NoteClass::Usr2,
        NoteClass::ThreadInt,
    ];
}

/// Compile-time: the class set and `T_NOTE_MASK_SUPPORTED` agree.
///
/// What it catches: a `NoteClass` variant added without widening the mask
/// constant, or the constant widened past the classes. That is the drift
/// that actually happened -- the tty bit went live in the kernel, the enum
/// never grew a variant, and the constant sat at 0x1f with no consumer to
/// notice.
///
/// What it CANNOT catch, stated so the check is not read as more than it is:
/// the kernel adding a bit this crate has never heard of. Both operands live
/// in this crate, so it only reports INTERNAL disagreement -- a checker that
/// derives its reference from the thing under test. The kernel side of that
/// gap is a real hole with no guard today.
const _: () = {
    let mut bits = 0u64;
    let mut i = 0;
    while i < NoteClass::ALL.len() {
        bits |= 1u64 << NoteClass::ALL[i].bit() as u32;
        i += 1;
    }
    assert!(
        bits == T_NOTE_MASK_SUPPORTED,
        "NoteClass set and T_NOTE_MASK_SUPPORTED disagree"
    );
};

// =============================================================================
// NoteMask — bitflag set of NoteClass.
// =============================================================================

/// Per-Thread mask of deferred notes.
///
/// Bit set = the corresponding class is deferred (held back from
/// delivery). Compose with `|`; query with `contains`; subtract with
/// `without`. POSIX `pthread_sigmask` semantics: the mask is per-
/// Thread, NOT per-Proc. Multi-thread Procs (Phase 6 sub-chunk 9a)
/// can have different threads accept different notes.
#[derive(Copy, Clone, PartialEq, Eq, Debug, Default)]
pub struct NoteMask(u64);

impl NoteMask {
    /// Empty mask — every note is delivered.
    pub const NONE: NoteMask = NoteMask(0);

    /// Construct from raw bits.
    #[inline]
    #[must_use]
    pub const fn from_bits(bits: u64) -> Self {
        Self(bits)
    }

    /// Raw bits.
    #[inline]
    #[must_use]
    pub const fn bits(self) -> u64 {
        self.0
    }

    /// Construct a mask containing one class.
    #[inline]
    #[must_use]
    pub const fn just(class: NoteClass) -> Self {
        Self(1u64 << class.bit() as u32)
    }

    /// `true` iff `class` is deferred by this mask.
    #[inline]
    #[must_use]
    pub const fn contains(self, class: NoteClass) -> bool {
        self.0 & (1u64 << class.bit() as u32) != 0
    }

    /// `true` iff every bit in `other` is set in `self`.
    #[inline]
    #[must_use]
    pub const fn contains_mask(self, other: NoteMask) -> bool {
        self.0 & other.0 == other.0
    }

    /// `true` iff no classes are deferred.
    #[inline]
    #[must_use]
    pub const fn is_empty(self) -> bool {
        self.0 == 0
    }

    /// Add `class` to the deferred set.
    #[inline]
    #[must_use]
    pub const fn with(self, class: NoteClass) -> Self {
        Self(self.0 | (1u64 << class.bit() as u32))
    }

    /// Remove `class` from the deferred set.
    #[inline]
    #[must_use]
    pub const fn without(self, class: NoteClass) -> Self {
        Self(self.0 & !(1u64 << class.bit() as u32))
    }
}

impl core::ops::BitOr for NoteMask {
    type Output = Self;
    #[inline]
    fn bitor(self, rhs: Self) -> Self {
        Self(self.0 | rhs.0)
    }
}

impl core::ops::BitAnd for NoteMask {
    type Output = Self;
    #[inline]
    fn bitand(self, rhs: Self) -> Self {
        Self(self.0 & rhs.0)
    }
}

impl From<NoteClass> for NoteMask {
    #[inline]
    fn from(class: NoteClass) -> Self {
        NoteMask::just(class)
    }
}

// =============================================================================
// Notes — RAII handle on the per-Proc notes fd.
// =============================================================================

/// A handle on the calling Proc's note queue.
///
/// `open_self` mints a fresh fd; multiple `Notes` open against the
/// same Proc share the same kernel-side queue (N-5 invariant — the
/// queue lives with the Proc, not the fd). Closing one fd doesn't
/// affect notes the queue still holds.
///
/// Implements `AsFd` for use with `t::poll::PollSet`.
pub struct Notes {
    handle: Handle,
}

impl Notes {
    /// Open the calling Proc's note queue. Mints a fresh handle table
    /// slot; multiple opens are independent fds against the same
    /// underlying queue.
    ///
    /// Errors:
    ///   - `Error::OutOfRange`: handle table is full.
    ///   - `Error::InvalidArgument`: defense-in-depth on a kernel
    ///     return value that doesn't fit in i32 (should not happen).
    pub fn open_self() -> Result<Notes> {
        // SAFETY: SYS_NOTE_OPEN takes no args and only mutates the
        // calling Proc's handle table.
        let rc = unsafe { t_note_open() };
        if rc < 0 {
            // Kernel collapses every failure to -1 at v1.0; "handle
            // table full" is the only realistic cause (devnotes_open
            // is structurally infallible). Surface as OutOfRange
            // until the kernel exposes a finer-grained errno.
            return Err(Error::OutOfRange);
        }
        if rc > i32::MAX as i64 {
            return Err(Error::InvalidArgument);
        }
        // The kernel grants RIGHT_READ on the minted Spoor (the read
        // side of the note queue). We mirror that here.
        Ok(Notes {
            handle: Handle::from_raw(rc as i32, Rights::READ),
        })
    }

    /// Block until the next deliverable note arrives, then return it.
    ///
    /// Errors:
    ///   - `Error::UnexpectedEof`: the kernel returned a 0-byte read
    ///     (fd EOF; only happens if the Proc is in tear-down).
    ///   - `Error::InvalidArgument`: kernel returned a short read
    ///     other than 0 (defense-in-depth; ABI is one record per
    ///     read at v1.0).
    pub fn read(&self) -> Result<Note> {
        let mut buf = [0u8; mem::size_of::<TNoteRecord>()];
        // SAFETY: buf is writable for size_of::<TNoteRecord>() bytes
        // in our own stack frame.
        let n = unsafe { t_read(self.handle.raw() as i64, buf.as_mut_ptr(), buf.len()) };
        if n < 0 {
            // t_read returns -1 on bad fd / bad buf / fault. Map
            // through the canonical syscall-return decoder so the
            // errno is preserved.
            let decoded = Error::from_syscall_return(n);
            return Err(decoded.err().unwrap_or(Error::Io));
        }
        if n == 0 {
            return Err(Error::UnexpectedEof);
        }
        if (n as usize) != buf.len() {
            return Err(Error::InvalidArgument);
        }
        Ok(parse_note_record(&buf))
    }

    /// Return the next note if one is immediately available; `None`
    /// if the queue is empty.
    ///
    /// Uses `poll(timeout=0)` to probe readiness without blocking;
    /// if POLLIN is set, follows with a `read`. Errors propagate
    /// from the underlying read.
    ///
    /// SINGLE-CONSUMER ONLY (concurrency caveat): the poll-then-read is not
    /// atomic. If a SECOND consumer of the same per-Proc queue (a peer Thread,
    /// or another `Notes` fd -- per N-5 all opens share ONE queue) drains the
    /// note between the poll and the read, the following `read()` -- which
    /// BLOCKS -- has nothing to return and parks. So `try_read` is truly
    /// non-blocking only for a single-consumer queue (the shell's main loop,
    /// the v1.0 use). A non-blocking multi-consumer probe needs a kernel
    /// non-blocking note-read (v1.x).
    pub fn try_read(&self) -> Result<Option<Note>> {
        let mut pollfd = TPollFd {
            fd: self.handle.raw(),
            events: T_POLLIN,
            revents: 0,
        };
        // SAFETY: pollfd is a single writable TPollFd in our stack frame.
        let nready = unsafe { t_poll(&mut pollfd as *mut TPollFd, 1, 0) };
        if nready < 0 {
            return Err(Error::InvalidArgument);
        }
        if nready == 0 {
            return Ok(None);
        }
        if (pollfd.revents & T_POLLIN) == 0 {
            // Some other event (ERR / HUP / NVAL) — treat as empty
            // queue at this layer; a subsequent read() would surface
            // the underlying error.
            return Ok(None);
        }
        self.read().map(Some)
    }
}

impl AsFd for Notes {
    #[inline]
    fn as_raw_fd(&self) -> i32 {
        self.handle.raw()
    }
}

// =============================================================================
// Free functions — send + mask.
// =============================================================================

/// Send a note to `target` with class `name`.
///
/// `name` is 1..=15 bytes of printable ASCII (`0x20..=0x7e`); the
/// kernel rejects empty, oversized, non-printable, or NUL-bearing
/// names. The `snare:` prefix is reserved for kernel-synthetic
/// posters; userspace `send` with a `snare:`-prefixed name returns
/// `Error::InvalidArgument`.
///
/// Permission gate (v1.0): SelfProc always allowed; `Pid(p)`
/// requires the caller to be the target's parent OR equal to `p`.
///
/// Errors, each the kernel's own answer (operator vote 2026-10-14):
///   - `Error::InvalidArgument`: bad name (length / chars / `snare:`
///     prefix), or a name that is no note a program may post (unknown,
///     `tty:*`, `sak`).
///   - `Error::NoSuchProcess`: no Proc holds the target pid.
///   - `Error::PermissionDenied`: caller is not the target's parent.
///   - `Error::WouldBlock`: target's note queue is full (best-effort
///     retry; coalesce is kernel-synthetic-only).
///
/// A child that has died and is not yet reaped accepts a note it may be
/// sent: it is still a process, and nothing receives it. A name the kernel
/// refuses is `Error::InvalidArgument` whatever the target's state.
pub fn send(target: NoteTarget, name: &str) -> Result<()> {
    if name.is_empty() {
        return Err(Error::InvalidArgument);
    }
    if name.len() >= T_NOTE_NAME_MAX {
        return Err(Error::InvalidArgument);
    }
    if name.starts_with("snare:") {
        return Err(Error::InvalidArgument);
    }
    let bytes = name.as_bytes();
    // SAFETY: bytes points to name.len() readable bytes in the
    // caller's user-VA memory (a &str borrows that).
    let rc = unsafe { t_postnote(target.to_kernel_pid(), bytes.as_ptr(), bytes.len()) };
    Error::from_syscall_return(rc).map(|_| ())
}

/// What one note does to this Proc: a row in the kernel's per-note table.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Disposition {
    /// The note's default action. It never reaches a handler.
    Default,
    /// The note is dropped at the post.
    Ignore,
    /// The note is delivered: to the `SYS_NOTIFY` handler, or left queued for a
    /// notes fd. It may interrupt a blocking call, which returns
    /// `Error::Other(4)` (EINTR). With `restart`, a handler's return re-issues
    /// the call instead, if the call is one signal(7) lists as restartable. A
    /// notes-fd reader always sees the error: it drains the fd and re-issues.
    Caught { restart: bool },
}

/// Write this Proc's row for the note `name`.
///
/// The first call makes the table govern the Proc until its next exec: every
/// note whose row is `Default` then gets the kernel's default, so a program
/// using a catch-all `SYS_NOTIFY` handler must write a row for each note it
/// wants. Rows and the handler cross a fork. They do not cross an exec.
///
/// Make that first call before a second thread waits. A wait that began
/// without the table is not interrupted by a caught note. The next one is.
///
/// Errors:
///   - `Error::InvalidArgument`: a name with no row (a name the kernel does not
///     know, or `kill`), or `Caught` with neither a handler registered nor a
///     notes fd open to take the note.
///   - `Error::NoMemory`: the kernel could not allocate the table.
pub fn dispose(name: &str, disposition: Disposition) -> Result<()> {
    if name.is_empty() || name.len() >= T_NOTE_NAME_MAX {
        return Err(Error::InvalidArgument);
    }
    let (word, flags) = match disposition {
        Disposition::Default => (T_NOTE_DISP_DEFAULT, 0),
        Disposition::Ignore => (T_NOTE_DISP_IGNORE, 0),
        Disposition::Caught { restart: false } => (T_NOTE_DISP_CAUGHT, 0),
        Disposition::Caught { restart: true } => (T_NOTE_DISP_CAUGHT, T_NOTE_DISP_RESTART),
    };
    let bytes = name.as_bytes();
    // SAFETY: bytes points to name.len() readable bytes in the
    // caller's user-VA memory (a &str borrows that).
    let rc = unsafe { t_note_dispose(bytes.as_ptr(), bytes.len(), word, flags) };
    Error::from_syscall_return(rc).map(|_| ())
}

/// Set the calling Thread's note mask and return the previous mask.
///
/// Bits outside `T_NOTE_MASK_SUPPORTED` are tolerated (no-op) so
/// future kernel-known notes don't break old userspace.
///
/// Errors:
///   - `Error::InvalidArgument`: should not happen — SYS_NOTE_MASK
///     can only fail if `old_mask_out_va` is bogus, and we pass our
///     own stack pointer.
pub fn set_mask(mask: NoteMask) -> Result<NoteMask> {
    let mut old: u64 = 0;
    // SAFETY: &mut old is a writable u64 in our stack frame.
    let rc = unsafe { t_note_mask(mask.bits(), &mut old as *mut u64) };
    if rc < 0 {
        return Err(Error::InvalidArgument);
    }
    Ok(NoteMask::from_bits(old))
}

/// Apply `mask` and return a guard that restores the previous mask
/// when dropped. Idiomatic for "block these notes for the duration of
/// this scope" — e.g. defer `interrupt` while writing a multi-line
/// prompt that must complete atomically.
///
/// ```ignore
/// // pseudocode shape
/// let _g = t::notes::with_mask(NoteMask::just(NoteClass::Interrupt))?;
/// // ... section with interrupt deferred ...
/// // _g drops here -> previous mask restored
/// ```
pub fn with_mask(mask: NoteMask) -> Result<MaskGuard> {
    let prev = set_mask(mask)?;
    Ok(MaskGuard {
        prev,
        active: true,
    })
}

/// RAII guard returned by `with_mask`. Restores the prior mask on
/// drop unless `forget` is called.
pub struct MaskGuard {
    prev: NoteMask,
    active: bool,
}

impl MaskGuard {
    /// Skip the restore on drop. Useful when the caller has already
    /// adjusted the mask further and doesn't want the original
    /// restored.
    pub fn forget(mut self) {
        self.active = false;
    }
}

impl Drop for MaskGuard {
    fn drop(&mut self) {
        if self.active {
            // Restore best-effort; nothing to do on error (we can't
            // panic from Drop and the kernel only fails on bogus
            // user-VA, which we don't pass here).
            let _ = set_mask(self.prev);
        }
    }
}

// =============================================================================
// PollNote — one note that ends a poll, while the others keep their defaults.
// =============================================================================

/// One note that ends this thread's [`PollSet::poll_or_note`](crate::poll::PollSet::poll_or_note),
/// while every other note keeps its default action.
///
/// A program that opens its note queue ([`Notes::open_self`]) takes all of them on
/// itself, and `interrupt`, `term` or a hangup no longer end it. This one stays an
/// ordinary program. The note has a row in the table and a handler that does nothing.
/// Its class is masked on this thread but for the time inside the poll, so a note that
/// comes while the program works is not lost: it ends the next poll that finds no fd
/// ready. A ready fd is answered first, and with an fd that always is, the note is never
/// seen.
///
/// What else has the note's class is masked with it: with `tty:winch` a hangup, a stop
/// and a quit of the terminal wait for the next poll too, and a stop that comes just as
/// it begins can wait until it ends. A program that will wait for something else, a
/// child for instance, drops the `PollNote` first.
///
/// One at a time, and in a program with no note handler of its own. Notes go to the
/// whole Proc, so make it before other threads start: they inherit the mask.
pub struct PollNote {
    name: &'static str,
    outside: NoteMask,
    inside: NoteMask,
    /// The mask is the thread's.
    _thread: core::marker::PhantomData<*const ()>,
}

/// Ends at once: the note has done its work by ending the poll.
extern "C" fn note_done() -> ! {
    // SAFETY: SYS_NOTED puts back the context that the note came in on, so nothing
    // after it runs in a handler.
    unsafe {
        core::arch::asm!(
            svc_noreturn!(),
            "brk #1",
            in("x0") T_NOTED_NCONT,
            in("x8") T_SYS_NOTED,
            options(noreturn)
        )
    }
}

impl PollNote {
    /// Catch the note `name`, whose class is `class`.
    ///
    /// Errors: as [`dispose`]. The thread has its mask back then, and `name` its default
    /// action.
    pub fn catch(name: &'static str, class: NoteClass) -> Result<PollNote> {
        // The mask can only be read by a swap, so for a moment every note waits.
        let outside = set_mask(NoteMask::from_bits(T_NOTE_MASK_SUPPORTED))?;
        let caught = set_mask(outside.with(class))
            // This row makes the table govern the Proc. From here on the handler is
            // entered for a caught row only, and there is none yet.
            .and_then(|_| dispose(name, Disposition::Default))
            // SAFETY: note_done ends with SYS_NOTED and touches nothing.
            .and_then(|()| Error::from_syscall_return(unsafe { t_notify(note_done as *const () as u64) }))
            .and_then(|_| dispose(name, Disposition::Caught { restart: false }));
        if let Err(e) = caught {
            let _ = set_mask(outside);
            return Err(e);
        }
        Ok(PollNote {
            name,
            outside,
            inside: outside.without(class),
            _thread: core::marker::PhantomData,
        })
    }

    /// Runs `f` with the mask this thread had before [`catch`](Self::catch): what has
    /// waited comes first, and the class does in there what it does by default. The note
    /// itself can come too, and then it ends no poll later: look again at what it is about.
    pub fn let_in<R>(&self, f: impl FnOnce() -> R) -> R {
        let held = set_mask(self.outside);
        let r = f();
        if let Ok(held) = held {
            let _ = set_mask(held);
        }
        r
    }

    pub(crate) fn mask_inside(&self) -> NoteMask {
        self.inside
    }
}

impl Drop for PollNote {
    /// The note has its default action again, and the thread its mask. The handler
    /// stays registered: with no caught row nothing enters it.
    fn drop(&mut self) {
        let _ = dispose(self.name, Disposition::Default);
        let _ = set_mask(self.outside);
    }
}

// =============================================================================
// Internal — parse the 32-byte note_record into a Note.
// =============================================================================

fn parse_note_record(buf: &[u8; 32]) -> Note {
    // Layout (mirrors kernel struct note_record):
    //   [0..16)  name (NUL-terminated within)
    //   [16..20) arg (u32 LE)
    //   [20..24) sender_pid (u32 LE)
    //   [24..32) timestamp_ns (u64 LE)
    let name_end = buf[..T_NOTE_NAME_MAX]
        .iter()
        .position(|&b| b == 0)
        .unwrap_or(T_NOTE_NAME_MAX);
    let name_bytes = &buf[..name_end];
    // Note names are constrained to printable ASCII at post time
    // (kernel-side validation); core::str::from_utf8 is safe and
    // total here.
    let name = match core::str::from_utf8(name_bytes) {
        Ok(s) => String::from(s),
        Err(_) => {
            // Defense-in-depth: fall back to a lossy decode (replace
            // invalid bytes). Pre-allocate the result.
            let mut s = String::with_capacity(name_bytes.len());
            for &b in name_bytes {
                if b.is_ascii() {
                    s.push(b as char);
                } else {
                    s.push('?');
                }
            }
            s
        }
    };
    let arg = u32::from_le_bytes([buf[16], buf[17], buf[18], buf[19]]);
    let sender_pid = u32::from_le_bytes([buf[20], buf[21], buf[22], buf[23]]);
    let timestamp_ns = u64::from_le_bytes([
        buf[24], buf[25], buf[26], buf[27], buf[28], buf[29], buf[30], buf[31],
    ]);
    let from = if sender_pid == 0 {
        None
    } else {
        Some(sender_pid as Pid)
    };
    Note {
        name,
        arg,
        from,
        timestamp_ns,
    }
}

