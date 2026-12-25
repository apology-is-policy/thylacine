// kaua::source -- the event loop's input side + the Loom seam (KAUA.md 4.4).
//
// `EventSource` abstracts "produce the next Event"; v1.0 has exactly one
// implementation, `PollSource`: a poll over fd 0 (the pollable cons, LS-8a, or a
// pts's ready sibling) and a one-byte read, driven by kaua::intake, which owns
// the decode and the reason for reading one byte at a time. A future
// `LoomSource` (input as a multishot LOOM_OP_READ draining a CQ) implements the
// SAME trait with zero change to the output `Terminal` or any widget/app code --
// that decoupling is the seam.
//
// Input lives HERE, separate from the output `Terminal`, precisely so the seam
// is real: swapping in a LoomSource replaces the input half without touching the
// diff->fd1 output half. Backend-gated (the only-fd-touching layers, with term).
//
// The console read is #811 death-interruptible, so a dying app unwinds cleanly.

use alloc::vec::Vec;

use libthyla_rs::err::{Error, Result};
use libthyla_rs::io::{stdin, Read, Stdin};
use libthyla_rs::ninep::P9_DATA_NOWAIT;
use libthyla_rs::notes::{NoteClass, PollNote};
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::t_pread;
use libthyla_rs::time::monotonic_ns;

use crate::event::Event;
use crate::intake::{Burst, Byte, Fd0, Holdoff, Intake, Readiness, Wait};

// F2 -- the pts readiness fd. The per-pts `/dev/pts/<n>ready` file (PTY item 10,
// a QTPOLL file) reports the slave's readiness, so the source waits on THAT and
// reads fd 0. It dates from when a poll of the slave itself was always readable;
// ptyfs marks the slave too now, and both answer from the same queue. Since #98 a
// zero-timeout poll of it answers from a fresh SNAPSHOT, never a cache, so the
// app's own mux and this source may both poll it (NoFalseNotReady /
// NoFalseReady, sub-kernel-ninep-dev9p-poll). Ported from libutopia
// console.rs::pts_slave_n_of_fd0 + repl.rs's item-10 ready open.
const PTS_QID_FLAG: u64 = 1 << 40;
const PTS_FK_SLAVE: u64 = 2;

/// A caught note ended the call, and nothing was read.
const EINTR: i32 = 4;

/// fd 0's `/dev/pts/<n>ready` sibling, closed when dropped. The launch probe
/// (kaua::query) opens it and the source keeps it (`PollSource::with_probe`), so
/// a program holds one ready fid, the one ptyfs's per-pts budget counts.
pub(crate) struct ReadyFd(i32);

impl ReadyFd {
    pub(crate) fn raw(&self) -> i32 {
        self.0
    }
}

impl Drop for ReadyFd {
    fn drop(&mut self) {
        // SAFETY: t_close SVC wrapper on an fd this value alone owns.
        unsafe {
            libthyla_rs::t_close(self.0 as i64);
        }
    }
}

/// fd 0's pts number if it is a pts SLAVE; `None` on the console / a pipe / a
/// file / a pts master. The two-gate discrimination: S_IFCHR first (keeps a
/// netd `/net` fd 0, which also carries bit 40 but reports S_IFREG, out), then
/// the qid flag + filekind.
pub(crate) fn pts_slave_n() -> Option<u32> {
    let mut st = [0u8; 88]; // t_stat ABI is 88 bytes (#100)
                            // SAFETY: t_fstat is the SYS_FSTAT wrapper; st is a valid 88-byte t_stat.
    if unsafe { libthyla_rs::t_fstat(0, st.as_mut_ptr()) } != 0 {
        return None;
    }
    let mut w = [0u8; 4];
    w.copy_from_slice(&st[40..44]); // t_stat.mode @40
    if (u32::from_le_bytes(w) & 0o170000) != 0o020000 {
        return None; // not a character device
    }
    let mut q = [0u8; 8];
    q.copy_from_slice(&st[8..16]); // t_stat.qid_path @8
    let qid = u64::from_le_bytes(q);
    if qid & PTS_QID_FLAG == 0 || (qid & 0xff) != PTS_FK_SLAVE {
        return None;
    }
    Some(((qid >> 8) & 0xff_ffff) as u32)
}

/// If fd 0 is a pts SLAVE, open its `/dev/pts/<n>ready` fd. `None` on the
/// console / a pipe / a file / a pts master -- the caller then polls fd 0 (the
/// console path, unchanged). A pts slave whose ready file will not open is also
/// `None`, and said on the diagnostic UART: fd 0 then polls as always readable,
/// so the app's timeout never lapses and a lone Escape waits for the next key.
pub(crate) fn pts_ready_fd() -> Option<ReadyFd> {
    let n = pts_slave_n()?;
    let rpath = alloc::format!("/dev/pts/{}ready", n);
    // SAFETY: t_open SVC wrapper; rpath is a valid NUL-free byte slice.
    let fd = unsafe {
        libthyla_rs::t_open(
            libthyla_rs::T_WALK_OPEN_FROM_ROOT,
            rpath.as_ptr(),
            rpath.len(),
            libthyla_rs::T_OREAD,
        )
    };
    if fd >= 0 {
        return Some(ReadyFd(fd as i32));
    }
    // The errno cannot say why: a walk ptyfs refuses for a full fid table
    // reaches the caller as ENOENT, as a pts that has gone does.
    libthyla_rs::t_putstr(&alloc::format!(
        "kaua: {} will not open (the pts is gone, or ptyfs's fid table is full): fd 0 polls as always readable\n",
        rpath
    ));
    None
}

/// The loop's event producer.
pub trait EventSource {
    /// The next Event, waiting up to `timeout` for it; `None` when the timeout
    /// lapsed with none. Never reads fd 0 past the byte that completes it.
    fn next(&mut self, timeout: PollTimeout) -> Result<Option<Event>>;

    /// The fd an app's own mux should poll for fd-0 input readiness: the
    /// pollable cons itself (fd 0) on the console, or the `/dev/pts/<n>ready`
    /// sibling on a pts slave (F2). Default 0 for sources without a distinct
    /// readiness fd.
    fn poll_fd(&self) -> i32 {
        0
    }

    /// True once the input stream reported EOF / HUP -- the loop's quit signal.
    fn is_eof(&self) -> bool;
}

/// The v1.0 `EventSource`: a `poll(2)` over the readiness fd and a one-byte
/// read of fd 0, feeding kaua::intake.
pub struct PollSource {
    poll: PollSet,
    inp: Stdin,
    intake: Intake,
    /// The fd the readiness wait polls: the `/dev/pts/<n>ready` fd when fd 0 is
    /// a pts slave (F2), else 0 (the console). The data is always read from fd 0.
    rfd: i32,
    _ready: Option<ReadyFd>,
    /// `tty:winch`, of a program that follows its terminal's size.
    winch: Option<PollNote>,
    /// A size that the program has not been told yet.
    owed: Option<(u16, u16)>,
    holdoff: Holdoff,
}

impl PollSource {
    /// A source for a program that ran no launch size probe.
    pub fn new() -> Self {
        Self::build(Vec::new(), pts_ready_fd())
    }

    /// Construct the source a launch size probe leads into: the bytes the probe
    /// read that were not its reply (`kaua::query::terminal_size`'s type-ahead)
    /// are replayed through the VT parser first, and on a pts the ready fd the
    /// probe polled is kept, not opened again.
    #[cfg(feature = "backend")]
    pub fn with_probe(probe: crate::query::ProbeResult) -> Self {
        Self::build(probe.pending, probe.ready)
    }

    fn build(pending: Vec<u8>, ready: Option<ReadyFd>) -> Self {
        let mut poll = PollSet::new();
        let rfd = match &ready {
            Some(r) => {
                poll.add_raw(r.raw(), PollEvents::READ);
                r.raw()
            }
            None => {
                poll.add(&stdin(), PollEvents::READ);
                0
            }
        };
        PollSource {
            poll,
            inp: stdin(),
            intake: Intake::new(pending),
            rfd,
            _ready: ready,
            winch: None,
            owed: None,
            holdoff: Holdoff::default(),
        }
    }

    /// From here on a `tty:winch` is an `Event::Resize` with the size in the terminal's
    /// file (`kaua::query::read_winsize`). `drawn` is the size the program draws at: if
    /// the terminal has another by now, that is the first event.
    ///
    /// For a program that has not opened its note queue, and stays one that a hangup or
    /// `term` ends. While it follows, those of the terminal's own notes are held between
    /// two waits (`libthyla_rs::notes::PollNote`), so a program that waits for a child
    /// calls `leave_size` first.
    pub fn follow_size(&mut self, drawn: (u16, u16)) {
        // One watch at a time: the end of an older one would undo this one.
        self.leave_size();
        // A pts without its ready file always polls readable, and then the program waits in
        // the read, where nothing of this class would reach it.
        if self.rfd != 0 || pts_slave_n().is_none() {
            self.winch = PollNote::catch("tty:winch", NoteClass::Tty).ok();
        }
        if self.winch.is_none() {
            libthyla_rs::t_putstr("kaua: this program will not hear that its terminal is resized\n");
        }
        self.owed = crate::query::read_winsize().filter(|&size| size != drawn);
    }

    /// The end of `follow_size`: every note has its default action again.
    pub fn leave_size(&mut self) {
        self.winch = None;
        self.owed = None;
    }

    /// One run of events to handle before painting: the first waits up to
    /// `timeout`, the rest take only what fd 0 already holds (kaua::intake::
    /// Burst). Stop pulling at an event that may end the app or hand the
    /// terminal to a child; nothing typed behind it has been read.
    pub fn burst(&mut self, timeout: PollTimeout) -> Burst<'_, Fd0Poll<'_>> {
        let fd = Fd0Poll {
            poll: &mut self.poll,
            inp: &mut self.inp,
            rfd: self.rfd,
            timeout,
            winch: self.winch.as_ref(),
            owed: &mut self.owed,
            holdoff: &mut self.holdoff,
        };
        Burst::new(&mut self.intake, fd)
    }
}

impl Default for PollSource {
    fn default() -> Self {
        Self::new()
    }
}

impl EventSource for PollSource {
    fn next(&mut self, timeout: PollTimeout) -> Result<Option<Event>> {
        let mut fd = Fd0Poll {
            poll: &mut self.poll,
            inp: &mut self.inp,
            rfd: self.rfd,
            timeout,
            winch: self.winch.as_ref(),
            owed: &mut self.owed,
            holdoff: &mut self.holdoff,
        };
        self.intake.next(&mut fd, Wait::Caller)
    }

    fn poll_fd(&self) -> i32 {
        self.rfd
    }

    fn is_eof(&self) -> bool {
        self.intake.is_eof()
    }
}

/// fd 0 as kaua::intake sees it: a readiness wait on the readiness fd, and a
/// one-byte read.
///
/// On a pts the read does not wait. A key that made the terminal ready may be the
/// shell's: this program is behind it then, and the read stops it (PTY-DESIGN 4.2).
/// After `fg` that key is gone, and a read that waited for the next one would keep
/// the program from its timeout and from its terminal's size.
pub struct Fd0Poll<'a> {
    poll: &'a mut PollSet,
    inp: &'a mut Stdin,
    rfd: i32,
    timeout: PollTimeout,
    winch: Option<&'a PollNote>,
    owed: &'a mut Option<(u16, u16)>,
    holdoff: &'a mut Holdoff,
}

impl Fd0 for Fd0Poll<'_> {
    type Error = Error;

    fn ready(&mut self, wait: Wait) -> Result<Readiness> {
        // One deadline, however often a note ends the poll before it.
        let until = match (wait, self.timeout) {
            (Wait::Holdoff, _) => Some(self.holdoff.end(monotonic_ns())),
            (Wait::Caller, PollTimeout::Millis(ms)) => {
                Some(monotonic_ns().saturating_add(u64::from(ms) * 1_000_000))
            }
            _ => None,
        };
        if wait != Wait::Holdoff {
            self.holdoff.over();
        }
        let mut r = Readiness::default();
        r.size = self.owed.take();
        while r.size.is_none() {
            let t = match (until, wait) {
                (Some(end), _) => {
                    let left = end.saturating_sub(monotonic_ns()).div_ceil(1_000_000);
                    PollTimeout::Millis(u32::try_from(left).unwrap_or(u32::MAX))
                }
                (None, Wait::Zero) => PollTimeout::Zero,
                (None, _) => self.timeout,
            };
            let found = match self.winch {
                Some(note) => self.poll.poll_or_note(t, note)?,
                None => Some(self.poll.poll(t)?),
            };
            let Some(found) = found else {
                r.size = crate::query::read_winsize();
                if r.size.is_none() {
                    // The answer comes on fd 0, as an `Event::Resize` too.
                    crate::query::request_resize_probe();
                }
                continue;
            };
            for ev in found {
                if ev.fd == self.rfd {
                    r.readable |= ev.is_readable();
                    r.hup |= ev.is_hup() || ev.is_err();
                }
            }
            break;
        }
        Ok(r)
    }

    fn read_byte(&mut self) -> Result<Byte> {
        self.holdoff.over();
        let mut found = self.take();
        if let (Err(Error::Io), Some(note)) = (&found, self.winch) {
            // From behind another job the kernel refuses a read whose thread holds the
            // terminal's notes. Let in, the note stops this program, as it would one
            // that follows nothing.
            found = note.let_in(|| self.take());
            // Others have written on the terminal, and a resize in there ended no poll.
            *self.owed = crate::query::read_winsize();
        }
        match found {
            Ok(None) => Ok(Byte::End),
            Ok(Some(b)) => Ok(Byte::Is(b)),
            Err(Error::WouldBlock | Error::Other(EINTR)) => Ok(Byte::Gone),
            Err(e) => Err(e),
        }
    }
}

impl Fd0Poll<'_> {
    fn take(&mut self) -> Result<Option<u8>> {
        take_byte(self.inp, self.rfd != 0)
    }
}

/// One byte of fd 0, or None at the end of input. Readiness is no promise: on a pts
/// (`pts`) another job may have had the byte since, and the read then says `WouldBlock`
/// where it would wait for the next key.
pub(crate) fn take_byte(inp: &mut Stdin, pts: bool) -> Result<Option<u8>> {
    let mut b = [0u8; 1];
    let n = if pts {
        // SAFETY: SVC wrapper over this frame's own buffer.
        let rc = unsafe { t_pread(0, b.as_mut_ptr(), b.len(), P9_DATA_NOWAIT as i64) };
        Error::from_syscall_return(rc)? as usize
    } else {
        inp.read(&mut b)?
    };
    Ok((n != 0).then_some(b[0]))
}
