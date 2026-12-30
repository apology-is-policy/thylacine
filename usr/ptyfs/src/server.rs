// The ptyfs 9P2000.L server -- pseudoterminal master/slave (PTY-2, I-20).
//
// A native libthyla-rs 9P server (the netd/corvus device-less precedent) owning
// the pts pairs: the two byte rings + (PTY-2b) the per-pts line discipline. The
// KERNEL owns the session/pgrp/controlling-terminal state (the PTY-1 kernel arc,
// docs/reference/135-pty-kernel.md); ptyfs's ONLY signal authority is the
// pts-scoped SYS_TTY_SIGNAL. It cannot name a process group -- the I-1/I-22
// bound.
//
// The tree -- a Linux-devpts-shaped directory joey mounts at /dev/pts (a devdev
// synthetic mount-point child, the devhw /hw/pci precedent):
//   /              (P_ROOT, dir)   { ptmx, <n> } -- the devpts directory.
//   /ptmx          (P_PTMX, file)  open = the Plan 9 clone: mint pts N, rebind
//                                  the opened fid onto the master endpoint. Reached
//                                  as /dev/pts/ptmx; the POSIX /dev/ptmx master
//                                  path is a PTY-3 concern (a symlink or file-mount,
//                                  deferred until symlinks -- union-mount walking is
//                                  Phase 5+, so /dev/pts is one dir mount).
//   /<n>           (SLAVE n, file) the slave byte channel (/dev/pts/<n>).
//   <master n>     (MASTER n, file) the master byte channel, minted by clone
//                                  (not a walkable/readdir node).
//
// The master writes INPUT toward the slave (m2s); the slave writes OUTPUT toward
// the master (s2m). A read on an empty-but-open ring DEFERS (the netd
// PendingRead / Disp::Deferred / poll_reads mechanism -- a multi-waiter SET, not
// the cons single-reader).
//
// The per-pts line discipline (PTY-2b -- the de-globalized LS-8 cooking, the
// kernel cons.c reference algorithm reimplemented per-pts): a master write runs
// the INPUT cook (ICRNL -> ISIG -> ICANON | raw; echo toward the master through
// the OUTPUT transform, gated at the single echo() chokepoint -- the ECHO-off
// hard no-leak guarantee); a slave write runs the OUTPUT cook (ONLCR). ISIG
// raises via the pts-scoped SYS_TTY_SIGNAL -- the kernel resolves
// pts -> ct_sid -> fg_pgid; ptyfs can never name a process group (I-1/I-22).
// A fresh pts is FULL COOKED (TIO_DEFAULT -- the Linux fresh-pts posture); the
// per-pts ctl surface to change it is PTY-2c.
//
// Refcounts: a fid bound to a MASTER/SLAVE node holds the pts slot LIVE (`refs`);
// separately, OPENED master/slave fds are counted (`n_master`/`n_slave`) so a
// read sees EOF when the OTHER end has fully closed. The slot frees when no fid
// names it (refs == 0) -- the only free path -- and the kernel registry entry is
// released via SYS_PTY_REGISTER(FREE).
//
// ptyfs is single-threaded (one Proc, one serve loop): every 9P frame across
// every session is processed sequentially, so the pts table needs no lock, and
// I-9 (no lost read wake) holds because poll_reads runs at the loop top before
// any blocking t_poll (a write in a prior frame is always drained before the loop
// parks) -- the netd single-threaded argument.

use alloc::collections::VecDeque;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, Ordering};   // #95: the drop-report gate + latch

use libthyla_rs::ninep as p9;
use libthyla_rs::utf8;
use libthyla_rs::{
    t_close, t_open, t_pty_register, t_putstr, t_tty_signal, t_walk_create, T_GID_SYSTEM, T_OPATH, T_OREAD,
    T_PRINCIPAL_SYSTEM, T_PTY_REG_FREE, T_PTY_REG_MINT, T_PTY_REG_SLAVE, T_TTY_SIG_HUP,
    T_TTY_SIG_INT, T_TTY_SIG_QUIT, T_TTY_SIG_TSTP, T_TTY_SIG_WINCH, T_WALK_OPEN_FROM_ROOT,
};

/// Max concurrent 9P connections the accept loop tracks. In practice joey's one
/// /dev mount drives ONE kernel-client session; the headroom covers a future
/// direct open=connect consumer.
pub const MAX_CONNS: usize = 8;

/// Per-connection fid-table size: one fid per open file/dir the client holds.
/// joey's single /dev/pts mount is ONE kernel-client session, so this table caps
/// the TOTAL fids across every Proc sharing the mount. The ceiling covers PTS_MAX
/// pts at FIDS_PER_PTS each plus the attach root and transient walk fids --
/// otherwise the fid table, not PTS_MAX, becomes the binding concurrent-pts limit
/// and a ready-open failure degrades a native poller to polling fd 0, which a pts
/// always reports readable (the item-10 F1/F3 cluster; kaua says so on the
/// diagnostic UART). Scales with PTS_MAX.
const MAX_FIDS: usize = PTS_MAX * FIDS_PER_PTS + FID_SLACK;

/// Fids that live for one call. A layout change resizes every tile at once: each host
/// opens its ctl to write the size, and each program opens it to read the size.
const FID_SLACK: usize = 2 * PTS_MAX + 16;

/// A live pts's fids, as the code opens them: the master; the slave once per
/// stdio slot (ptyhold::spawn_on_slave opens it three times, and the hosted
/// program holds all three for its life); the shell's ctl and item-10 ready
/// files; the ready file of the kaua program it runs (one per program: the
/// launch probe hands its fd to the source). The ctl open of a winsize write, or
/// of a kaua program's winsize read, is transient and rides the slack. A shell run from the shell adds two more, a
/// kaua program run by another one more. The selftest binds this set.
const FIDS_PER_PTS: usize = 7;

/// The per-connection ceiling on parked reads and on parked writes, kept apart
/// from the fid table so the table can grow without growing it. A raw protocol
/// peer needs this server-side bound; the kernel client's own is its shared
/// tag pool.
const MAX_PENDING: usize = 80;

/// Max live pts pairs. A bound, not headroom: an unbounded pts table is a DoS
/// vector (#65 resource floor), so clone-minting fails (ENFILE) past this.
const PTS_MAX: usize = 16;

/// Server-negotiated msize -- matches the kernel client's SRVCONN_MSIZE proposal
/// (both land at min = 32 KiB), so a full data frame crosses in one op.
const SRV_MSIZE: u32 = 32768;
const SRV_MSIZE_USIZE: usize = SRV_MSIZE as usize;

/// Per-direction byte-ring capacity (m2s / s2m). A pts is a terminal, not a bulk
/// pipe: 4 KiB each way is the classic tty buffer size. A full ring back-pressures
/// via a short Rwrite (the writer retries). Two exceptions, both counted: the echo
/// (best-effort; the kernel cons posture -- see echo_unit), and a mode write's flush,
/// which has no writer to refuse (deliver_partial_line).
const RING_CAP: usize = 4096;

// =============================================================================
// The line discipline (PTY-2b). The five LS-8 flags -- the kernel cons.c bit
// values, so the 2c per-pts ctl grammar speaks the same +name/-name set.
// =============================================================================

const TIO_ICANON: u32 = 0x01;
const TIO_ECHO: u32 = 0x02;
const TIO_ISIG: u32 = 0x04;
const TIO_ICRNL: u32 = 0x08;
const TIO_ONLCR: u32 = 0x10;

/// A fresh pts is FULL COOKED (the Linux fresh-pts default; PTY-DESIGN section 5
/// "CONS_ICANON-default"). The kernel CONSOLE boots ISIG-only, but that is a
/// boot-console posture -- a pts serves a terminal emulator + a shell, where
/// cooked is the POSIX expectation. The 2c ctl flips any flag per-pts.
const TIO_DEFAULT: u32 = TIO_ICANON | TIO_ECHO | TIO_ISIG | TIO_ICRNL | TIO_ONLCR;

/// ICANON line-assembly bound, as N_TTY's: a whole line and its newline fit an
/// empty ring. Overflow drops the byte un-echoed (the cons contract); NL always
/// flushes what is assembled, so a longer line runs truncated.
const LINE_MAX: usize = RING_CAP - 1;
// A flush goes whole or not at all, so a line longer than the ring holds could never go.
const _: () = assert!(LINE_MAX < RING_CAP);

/// The entry of `m2s` that is no byte: the input ends here.
const INPUT_END: u16 = 0x100;

/// What a line mode refused of a master write, if a ^D is among it: so many bytes, with
/// this sum. Its writer holds it and offers it again, first, so a write that begins with
/// those bytes is that offer. A ^D in it goes with the line mode that refused it: `gone`
/// bytes were refused by one that has been left since. A writer that has dropped them
/// sends others. One that takes its reader for deaf keeps the first `CUT` bytes and drops
/// the rest, so a longer offer has the sum of those too.
#[derive(Clone, Copy, Default)]
struct Refused {
    len: usize,
    sum: u64,
    cut_sum: u64,
    gone: usize,
}

impl Refused {
    /// `ptyhold::typed::HELD_MAX`, the console's `CONS_FEED_KEPT`.
    const CUT: usize = 4096;

    fn new(bytes: &[u8], gone: usize) -> Refused {
        if !bytes.contains(&CH_EOF) {
            return Refused::default();
        }
        let (front, rest) = bytes.split_at(bytes.len().min(Refused::CUT));
        let cut_sum = byte_sum(SUM_START, front);
        Refused { len: bytes.len(), sum: byte_sum(cut_sum, rest), cut_sum, gone: gone.min(bytes.len()) }
    }

    /// How much of `data`, at its front, a line mode refused that is over.
    fn gone_of(&self, data: &[u8]) -> usize {
        let begins = |len: usize, sum| data.get(..len).is_some_and(|d| byte_sum(SUM_START, d) == sum);
        if self.gone == 0 {
            0
        } else if begins(self.len, self.sum) {
            self.gone
        } else if self.len > Refused::CUT && begins(Refused::CUT, self.cut_sum) {
            self.gone.min(Refused::CUT)
        } else {
            0
        }
    }
}

/// FNV-1a, to know a write again (`Refused`).
const SUM_START: u64 = 0xcbf2_9ce4_8422_2325;
fn byte_sum(sum: u64, bytes: &[u8]) -> u64 {
    bytes.iter().fold(sum, |sum, &b| (sum ^ u64::from(b)).wrapping_mul(0x100_0000_01b3))
}

/// The cooked signal classes collected per master write, as a 3-bit SET
/// (bit `class-1`: INT->b0, QUIT->b1, TSTP->b2). A set, not an array: it
/// dedups repeats on collect (the kernel note-bit delivery dedups anyway)
/// AND can never overflow -- so a distinct class is never lost behind a
/// same-class run (PTY-2e audit F2). Raised in ascending class order.
fn sig_class_bit(class: u64) -> u8 {
    if class >= 1 && class <= 3 {
        1u8 << (class - 1)
    } else {
        0
    }
}

// The cooked control characters (the standard VINTR/VQUIT/VSUSP set -- the
// kernel console cooks only Ctrl-C, a boot-console limit, not the pty contract;
// the kernel signal classes INT/QUIT/TSTP exist for exactly this ldisc).
const CH_INTR: u8 = 0x03; // Ctrl-C  -> TTY_SIG_INT
const CH_QUIT: u8 = 0x1c; // Ctrl-\  -> TTY_SIG_QUIT
const CH_SUSP: u8 = 0x1a; // Ctrl-Z  -> TTY_SIG_TSTP
/// VEOF. In line mode it ends a read and is no byte; raw, it is a key (PTY-DESIGN 5).
const CH_EOF: u8 = 0x04;
const CH_BS: u8 = 0x08;
const CH_DEL: u8 = 0x7f;
const CH_NL: u8 = 0x0a;
const CH_CR: u8 = 0x0d;

// The per-pts ctl grammar (PTY-2c; the LS-8b consctl grammar + the winsize op).
const CTL_FLAGS: [(&[u8], u32); 5] = [
    (b"icanon", TIO_ICANON),
    (b"echo", TIO_ECHO),
    (b"isig", TIO_ISIG),
    (b"icrnl", TIO_ICRNL),
    (b"onlcr", TIO_ONLCR),
];
/// Render bound: 5 "+name " tokens (34) + "winsize " + two u16 decimals + NL.
const CTL_RENDER_MAX: usize = 64;
/// Ops per ctl write (bounded parse; more tokens than this rejects).
const CTL_MAX_OPS: usize = 16;
/// Winsize band (the Linux unsigned-short winsize).
const WINSZ_MAX: u32 = 65535;

#[derive(Copy, Clone)]
enum CtlOp {
    Flag(u32, bool), // (bit, set)
    Winsize(u32, u32),
}

fn put_bytes(out: &mut [u8], w: &mut usize, s: &[u8]) {
    if *w + s.len() <= out.len() {
        out[*w..*w + s.len()].copy_from_slice(s);
        *w += s.len();
    }
}

const P9_VERSION_9P2000_L: &[u8] = b"9P2000.L";

const S_IFDIR: u32 = 0o040000;
const S_IFREG: u32 = 0o100000;
const S_IFCHR: u32 = 0o020000;
const DIR_MODE: u32 = S_IFDIR | 0o555;
// The master + slave + ctl endpoints are read/write byte channels. HONEST
// v1.0 POSTURE (PTY-2e audit F1/F5): the mode is 0666 SYSTEM-owned, so slave
// and ctl I/O is gated ONLY by this world-rw mode -- the kernel dev9p
// perm_check passes any principal as "other" with rw. The pts registry gates
// ONLY the controlling-terminal syscalls (SYS_TTY_ACQUIRE/SET_FG/CONT), NOT
// slave/ctl open/read/write. So on the shared /dev/pts mount, any Proc that
// can name a live pts can read/inject/re-termios it -- an I-1 gap that is
// inert at single-session v1.0 but goes live under A-5b concurrent multi-user
// (task #13: per-pts owner + 0600, the Unix pts model, needs per-session
// submounts or per-op principal forwarding since the shared kernel mount
// arrives as SYSTEM).
const FILE_RW: u32 = S_IFREG | 0o666;
// PTY-3: ptmx + master + slave report S_IFCHR (the Linux pts posture -- a pts
// node IS a character device). This is the pouch isatty()/ptsname()
// discriminator: t_stat.mode flows VERBATIM ptyfs Rgetattr -> kernel
// t_stat_from_p9_attr -> pouch st_mode, so S_ISCHR(st_mode) + the PTS_FLAG qid
// decode identifies a pts endpoint soundly. Load-bearing against qid-shape
// collisions: netd's /net qids also use bit 40 (CONN_FLAG) but netd reports
// S_IFREG, so a socket fd can never pass the pouch is-a-tty check. The ctl
// file stays S_IFREG (a control file, not a terminal -- isatty(ctl) is false).
// The S_IFMT bits sit above the 9 rwx bits, so the kernel dev9p perm_check /
// X-search (which mask the low 9) are unaffected.
const CHR_RW: u32 = S_IFCHR | 0o666;

const P9_GETATTR_SIZE: u64 = 0x200;

// =============================================================================
// qid encoding. Static skeleton nodes occupy the small fixed range [0, 2); a pts
// endpoint encodes PTS_FLAG | (n << 8) | filekind. The ranges never collide
// (PTS_FLAG is bit 40). qid 0 (P_ROOT) is the dev9p attach root -- the kernel
// reserves it, and every pts endpoint qid is != 0 (PTS_FLAG set), so no pts qid
// collides with the reserved attach-root the pts registry rejects.
// =============================================================================

const P_ROOT: u64 = 0; // / -- the devpts directory (joey mounts it at /dev/pts)
const P_PTMX: u64 = 1; // /ptmx  (the clone file; reached as /dev/pts/ptmx)

const PTS_FLAG: u64 = 1 << 40;
const FK_SHIFT: u64 = 8;
const FK_MASK: u64 = 0xff;
const N_MASK: u64 = 0x00ff_ffff; // 24-bit pts number

// Endpoint file kinds (the filekind low byte). 0 is unused so a bare PTS_FLAG|
// (n<<8) is never a valid endpoint (defensive). FK_CTL is the per-pts ctl file
// /dev/pts/<n>ctl (PTY-2c; the Plan 9 suffix-ctl idiom -- eia0/eia0ctl -- so
// the flat Linux-devpts slave names stay POSIX-intact): the termios grammar +
// winsize, server-served and kernel-opaque (they carry no security routing --
// PTY-DESIGN section 4). A ctl fid holds the slot LIVE (refs) but is NOT an
// EOF-counted endpoint (n_master/n_slave count master/slave DATA fds only).
const FK_MASTER: u64 = 1;
const FK_SLAVE: u64 = 2;
const FK_CTL: u64 = 3;
// The per-pts poll-readiness file /dev/pts/<n>ready (item 10; the netd
// /net/<proto>/N/ready precedent, net-6b-2b). A QTPOLL node: dev9p.poll reads it
// with a Tread whose offset carries the poll mask, and it replies the LE revents
// as p9::ready_answer decides (a snapshot at once, an arm when satisfiable). It
// reports the SLAVE's readiness. The slave DATA file is a QTPOLL node too and
// answers the same request there, told from a read by P9_DATA_READY; this file is
// for a poller that holds no slave fd of its own to ask. Not an EOF-counted
// endpoint; a hidden companion (walkable, not in readdir).
const FK_READY: u64 = 4;

// The poll event bits the `<n>ready` file speaks (item 10; the kernel poll.h
// values, so the 4-byte revents bitmap is what dev9p_poll_revents_of parses).
const POLLIN: u16 = 0x001;
const POLLOUT: u16 = 0x004;
const POLLERR: u16 = 0x008;
const POLLHUP: u16 = 0x010;

fn is_pts(path: u64) -> bool {
    path & PTS_FLAG != 0
}

fn make_pts(n: u32, filekind: u64) -> u64 {
    PTS_FLAG | ((n as u64) << FK_SHIFT) | filekind
}

fn pts_n(path: u64) -> u32 {
    ((path >> FK_SHIFT) & N_MASK) as u32
}

fn pts_filekind(path: u64) -> u64 {
    path & FK_MASK
}

fn is_master_path(path: u64) -> bool {
    is_pts(path) && pts_filekind(path) == FK_MASTER
}

fn is_slave_path(path: u64) -> bool {
    is_pts(path) && pts_filekind(path) == FK_SLAVE
}

fn is_ctl_path(path: u64) -> bool {
    is_pts(path) && pts_filekind(path) == FK_CTL
}

fn is_ready_path(path: u64) -> bool {
    is_pts(path) && pts_filekind(path) == FK_READY
}

/// A master/slave DATA endpoint -- the opened-fd EOF counts (n_master/n_slave)
/// track exactly these. A ctl fid is NOT an endpoint: gating every open_dec on
/// this keeps an opened ctl from corrupting the peer-closed EOF signal.
fn is_endpoint_path(path: u64) -> bool {
    is_pts(path) && (pts_filekind(path) == FK_MASTER || pts_filekind(path) == FK_SLAVE)
}

/// May this Tread or Twrite of a slave's data file wait? (PTY-DESIGN 4.2.) Its
/// offset carries the marks of `p9::data_ask`: the kernel reads a controlling
/// terminal only with P9_DATA_NOWAIT, so that no read of a stopped job is here when
/// the next line is typed, and marks what goes on with a long write. A terminal has
/// no sender's address, no two ends and nothing to peek at.
fn slave_may_wait(offset: u64) -> Result<bool, u32> {
    let ask = p9::data_ask(offset).ok_or(p9::E_INVAL)?;
    if ask.addr || ask.peek || ask.ends {
        return Err(p9::E_NOTSOCK);
    }
    Ok(!ask.nowait)
}

/// The pts number a path names (a master or slave endpoint), or None for a static
/// node. The refcount key: every fid bound here holds pts N live.
fn path_pts_n(path: u64) -> Option<u32> {
    if is_pts(path) {
        Some(pts_n(path))
    } else {
        None
    }
}

/// The outcome of draining one ring on a read (the netd RecvOutcome shape). The
/// EOF-vs-no-data-yet distinction is load-bearing: a bare 0 is ambiguous, so a
/// blocking read must tell "the other end closed" (EOF) from "open but empty"
/// (WouldBlock -> park).
enum RecvOutcome {
    Data(usize),
    Eof,
    WouldBlock,
}

/// The outcome of a slave write. A count of 0 is no answer to one: some programs end on
/// it as if the disk were full, others try again, which with no master left is for ever.
#[derive(PartialEq)]
enum SendOutcome {
    Took(usize),
    /// No room yet -> park.
    Full,
    /// Nobody will read it: the terminal is gone.
    Gone,
}

// =============================================================================
// The pts table.
// =============================================================================

struct Pts {
    live: bool,
    /// The kernel pts id from SYS_PTY_REGISTER(MINT). 0 = not registered (the
    /// in-server selftest mints a local pts with no kernel entry).
    pts_id: i64,
    /// master -> slave (the child reads): bytes, and `INPUT_END` where a ^D ended the
    /// line. Only line mode has those (`leave_line_mode`).
    m2s: VecDeque<u16>,
    /// What a line mode refused of the last master write.
    refused: Refused,
    s2m: VecDeque<u8>, // slave -> master (the emulator reads)
    /// Bound fids naming this pts (master or slave). The slot frees when this hits
    /// 0 (the only free path).
    refs: u32,
    /// OPENED master / slave fds. The EOF signal: a slave read sees EOF when
    /// n_master == 0 (the master fully closed); a master read when n_slave == 0
    /// -- but only once a slave has EVER opened (`slave_opened_once`): a master
    /// read before the slave side comes up PARKS, not EOF (the Linux
    /// master-blocks-until-the-slave-opens semantic -- EOF means the slave side
    /// is GONE, which requires it to have existed; without the latch, an
    /// emulator that reads for the child's first output races the child's
    /// slave open and gets a spurious 0). The master needs no latch: it is
    /// born open (the mint IS its open), so n_master == 0 implies it existed.
    n_master: u32,
    n_slave: u32,
    slave_opened_once: bool,
    /// The per-pts line discipline (PTY-2b): the five-flag termios word + the
    /// ICANON assembly line + the signal classes the input cook collected
    /// (drained by h_write, which raises them via SYS_TTY_SIGNAL -- keeping the
    /// syscall OUT of the pure cook, so the selftest asserts classes directly).
    tio: u32,
    line: [u8; LINE_MAX],
    line_len: usize,
    /// The cooked signal classes the input cook collected, as a 3-bit set
    /// (see `sig_class_bit`). Drained + raised by h_write's master arm.
    sig_set: u8,
    /// Per-pts winsize (PTY-2c). 0x0 until the emulator sets it (the Linux
    /// fresh-pts posture; openpty sets it at once in practice).
    winsz_cols: u32,
    winsz_rows: u32,
    /// #95: bytes this pts DROPPED, per site. A dropped input byte truncates a
    /// command that then runs anyway -- #95 saw `sleep 30` arrive as `sleep 3`
    /// -- and until now every one of these sites discarded `ring_push`'s return
    /// value, so the loss left nothing behind to find. `drop_line` is assembly
    /// overflow past LINE_MAX; `drop_echo` is the deliberate best-effort echo
    /// drop toward the master (documented at `echo_unit`), counted and never
    /// reported, since no input is lost. `drop_modeflush`
    /// is the site that carries COMMAND bytes: a ctl write clearing ICANON
    /// delivers the pending line into m2s, there is no writer to refuse, and
    /// what a full m2s cannot take is a real drop (a short mode-flush loses the
    /// tail and the terminator then arrives raw, so the truncated command RUNS
    /// -- #95's exact shape). A cooked flush cannot drop: it is refused whole.
    drop_line: u32,
    drop_echo: u32,
    drop_modeflush: u32,
}

/// #95: the loud-report gate + one-shot latch.
///
/// ARMED is false until `arm_drop_report()` -- called by main AFTER the selftest
/// passes -- because the selftest DELIBERATELY drops a byte (battery step 9
/// pushes `B` past LINE_MAX to prove it is not echoed). Ungated, every boot
/// would print an alarming INPUT DROP line from the selftest and, far worse,
/// would SPEND the one-shot latch, so a real drop during real serving would
/// print nothing: the instrument disarmed by its own test. Counting is
/// unconditional; only the report is gated.
static DROP_REPORT_ARMED: AtomicBool = AtomicBool::new(false);
static DROP_REPORTED: AtomicBool = AtomicBool::new(false);

/// Arm the #95 drop report. Called once, after the selftest, before serving.
pub fn arm_drop_report() {
    DROP_REPORT_ARMED.store(true, Ordering::Relaxed);
}

/// True iff the #95 report has already fired (the one-shot latch is spent).
/// Only the selftest reads this -- to prove the gate holds while it is dropping
/// bytes on purpose.
fn drop_reported() -> bool {
    DROP_REPORTED.load(Ordering::Relaxed)
}

/// Record `n` dropped bytes at `site` and, once per process, say so out loud.
/// The site NAME is the decisive datum: the sites have entirely different
/// causes, and a report that only said "a byte was lost" would leave the next
/// occurrence as unexplained as #95 itself.
fn note_drop(site: &mut u32, n: u32, what: &str) {
    *site = site.saturating_add(n);
    if DROP_REPORT_ARMED.load(Ordering::Relaxed) && !DROP_REPORTED.swap(true, Ordering::Relaxed) {
        t_putstr("ptyfs: INPUT DROP (#95) at ");
        t_putstr(what);
        t_putstr(" -- a pts lost bytes; further drops counted silently\n");
    }
}

pub struct Ptys {
    slots: [Option<Pts>; PTS_MAX],
}

impl Ptys {
    pub fn new() -> Ptys {
        Ptys {
            slots: [const { None }; PTS_MAX],
        }
    }

    /// Mint a fresh pts pair; returns its index N (refs 0, no open fds, empty
    /// rings), or None if the table is full (#65 floor -> ENFILE at the caller).
    fn mint(&mut self) -> Option<usize> {
        let n = self.slots.iter().position(|s| s.is_none())?;
        self.slots[n] = Some(Pts {
            live: true,
            pts_id: 0,
            m2s: VecDeque::new(),
            refused: Refused::default(),
            s2m: VecDeque::new(),
            refs: 0,
            n_master: 0,
            n_slave: 0,
            slave_opened_once: false,
            tio: TIO_DEFAULT,
            line: [0; LINE_MAX],
            line_len: 0,
            sig_set: 0,
            winsz_cols: 0,
            winsz_rows: 0,
            drop_line: 0,
            drop_echo: 0,
            drop_modeflush: 0,
        });
        Some(n)
    }

    fn slot(&self, n: u32) -> Option<&Pts> {
        self.slots.get(n as usize).and_then(|s| s.as_ref())
    }

    fn slot_mut(&mut self, n: u32) -> Option<&mut Pts> {
        self.slots.get_mut(n as usize).and_then(|s| s.as_mut())
    }

    fn live(&self, n: u32) -> bool {
        self.slot(n).map(|p| p.live).unwrap_or(false)
    }

    fn set_pts_id(&mut self, n: u32, id: i64) {
        if let Some(p) = self.slot_mut(n) {
            p.pts_id = id;
        }
    }

    fn pts_id(&self, n: u32) -> i64 {
        self.slot(n).map(|p| p.pts_id).unwrap_or(0)
    }

    /// Ref a fid binding onto `path`. A static node has no pts ref.
    fn ref_path(&mut self, path: u64) {
        if let Some(n) = path_pts_n(path) {
            if let Some(p) = self.slot_mut(n) {
                p.refs += 1;
            }
        }
    }

    /// Unref a fid binding off `path`. If the pts's last binding drops, FREE it
    /// (drop the rings, mark dead) and return its kernel pts_id so the caller can
    /// SYS_PTY_REGISTER(FREE). A static node -> None.
    fn unref_path(&mut self, path: u64) -> Option<i64> {
        let n = path_pts_n(path)?;
        let p = self.slot_mut(n)?;
        if p.refs > 0 {
            p.refs -= 1;
        }
        if p.refs == 0 {
            let id = p.pts_id;
            self.slots[n as usize] = None;
            Some(id)
        } else {
            None
        }
    }

    /// A master/slave fd was OPENED (the EOF-tracking count). A slave open
    /// also latches `slave_opened_once` (the master-read EOF gate).
    fn open_inc(&mut self, n: u32, master: bool) {
        if let Some(p) = self.slot_mut(n) {
            if master {
                p.n_master += 1;
            } else {
                p.n_slave += 1;
                p.slave_opened_once = true;
            }
        }
    }

    /// An opened master/slave fd was clunked. Returns true on the LAST-master
    /// edge (n_master 1 -> 0) -- the carrier-loss event the caller answers
    /// with TTY_SIG_HUP (PTY-2d). A slave close is never a hup edge (POSIX:
    /// no SIGHUP on slave close -- the master just reads EOF).
    fn open_dec(&mut self, n: u32, master: bool) -> bool {
        if let Some(p) = self.slot_mut(n) {
            if master {
                let was = p.n_master;
                p.n_master = was.saturating_sub(1);
                return was == 1;
            }
            p.n_slave = p.n_slave.saturating_sub(1);
        }
        false
    }

    /// Push bytes onto a ring up to RING_CAP; returns the count accepted (a short
    /// push is back-pressure at the raw/output writers).
    fn ring_push(ring: &mut VecDeque<u8>, data: &[u8]) -> usize {
        let room = RING_CAP.saturating_sub(ring.len());
        let k = room.min(data.len());
        ring.extend(&data[..k]);
        k
    }

    /// The pending line and its end into m2s, whole or not at all.
    fn commit_line(p: &mut Pts, end: u16) -> bool {
        if RING_CAP.saturating_sub(p.m2s.len()) < p.line_len + 1 {
            return false;
        }
        let line = &p.line[..p.line_len];
        p.m2s.extend(line.iter().map(|&b| u16::from(b)));
        p.m2s.push_back(end);
        p.line_len = 0;
        true
    }

    /// Whether a byte of a canonical line echoes as ^X (N_TTY's ECHOCTL). Written
    /// raw, an arrow key would move the cursor and Alt-] would leave a terminal
    /// emulator in an OSC.
    fn echoes_as_caret(b: u8) -> bool {
        b < 0x20 && b != b'\t'
    }

    fn echo_line_byte(p: &mut Pts, b: u8) {
        if Ptys::echoes_as_caret(b) {
            Ptys::echo_unit(p, &[b'^', b ^ 0x40]);
        } else {
            Ptys::echo(p, b);
        }
    }

    /// The single echo chokepoint (PTY-2b): EVERY echo staging passes here,
    /// gated on ECHO -- the LS-8b ECHO-off hard no-leak guarantee, per-pts:
    /// clear means NOTHING reaches the master, cooked erase/redraw included
    /// (the password mask). A unit goes into s2m whole or not at all, since half
    /// a caret or half an erase shows a line the reader will not get, and it
    /// drops on full (echo is best-effort -- a keystroke echo cannot back-pressure
    /// the writer). A drop is counted and not reported: only echo was lost, and a
    /// report here would spend the one-shot that a lost input byte needs.
    fn echo_unit(p: &mut Pts, unit: &[u8]) {
        if p.tio & TIO_ECHO == 0 {
            return;
        }
        if RING_CAP.saturating_sub(p.s2m.len()) < unit.len() {
            p.drop_echo = p.drop_echo.saturating_add(unit.len() as u32);
            return;
        }
        let _ = Ptys::ring_push(&mut p.s2m, unit);
    }

    /// An echoed byte rides the OUTPUT transform (ONLCR; echo IS output, the
    /// Linux model).
    fn echo(p: &mut Pts, b: u8) {
        if b == CH_NL && p.tio & TIO_ONLCR != 0 {
            Ptys::echo_unit(p, b"\r\n");
        } else {
            Ptys::echo_unit(p, &[b]);
        }
    }

    /// The INPUT line discipline (a master write = the terminal emulator's
    /// keystrokes) -- the kernel cons_rx_input algorithm per-pts, in the LS-8
    /// order: ICRNL first -> ISIG (collect the class + CONSUME the byte: never
    /// enqueued, never echoed -- pty.tla CookSignal / SignalXorByte) -> ICANON
    /// (erase / line assembly / NL flush, the line INCLUDING its newline / ^D
    /// flush, the line alone) ->
    /// raw (pty.tla CookData). Echo goes toward the master via echo().
    ///
    /// Returns the count of input bytes CONSUMED (the Rwrite count). An assembled
    /// byte past LINE_MAX drops un-echoed (tty input overrun, the cons contract).
    /// Otherwise a full m2s stops consumption and returns the short count, and
    /// the writer re-offers: raw at the byte, cooked at the newline or ^D of a line
    /// that does not fit whole (the console's #129 rule). Only a signal byte
    /// reads past a held byte: it must not wait on a reader that may never come,
    /// and it discards what was typed before it and not yet delivered, as it
    /// discards a pending line.
    fn master_write(&mut self, n: u32, data: &[u8]) -> usize {
        let p = match self.slot_mut(n) {
            Some(p) => p,
            None => return 0,
        };
        let mut consumed = 0usize;
        let mut held = false;
        let gone = p.refused.gone_of(data);
        for (at, &raw) in data.iter().enumerate() {
            let mut b = raw;
            // 1. ICRNL: CR -> NL on input.
            if b == CH_CR && p.tio & TIO_ICRNL != 0 {
                b = CH_NL;
            }
            // 2. ISIG: a signal-class control char raises + CONSUMES (no byte
            //    reaches the slave, no echo -- SignalXorByte).
            if p.tio & TIO_ISIG != 0 {
                let class: u64 = match b {
                    CH_INTR => T_TTY_SIG_INT,
                    CH_QUIT => T_TTY_SIG_QUIT,
                    CH_SUSP => T_TTY_SIG_TSTP,
                    _ => 0,
                };
                if class != 0 {
                    p.sig_set |= sig_class_bit(class); // dedup-on-collect; never overflows
                    // POSIX NOFLSH-clear: INTR/QUIT/SUSP discard the pending
                    // canonical assembly (PTY-DESIGN "ISIG characters DISCARD
                    // the pending line" -- an I-20 disposition like an erase,
                    // not a counted drop; the ring and s2m are NOT flushed).
                    // The old mode-write reset masked this: type-ahead + ^C
                    // was thrown away by the shell's re-arm by accident, and
                    // delivery made `rm -rf x` + ^C arrive as pre-typed input.
                    // A refused newline's line is still that assembly, and what
                    // this write held behind it was never committed.
                    if p.tio & TIO_ICANON != 0 {
                        p.line_len = 0;
                    }
                    held = false;
                    consumed = at + 1;
                    continue;
                }
            }
            if held {
                continue;
            }
            if b == CH_EOF && at < gone {
                consumed = at + 1;
                continue;
            }
            if p.tio & TIO_ICANON != 0 {
                // 3. ICANON line assembly.
                if b == CH_DEL || b == CH_BS {
                    // Erase: drop the last unflushed letter, all its bytes; echo
                    // "\b \b" per column it took.
                    if p.line_len > 0 {
                        p.line_len -= utf8::last_letter(&p.line[..p.line_len]);
                        let erase: &[u8] = if Ptys::echoes_as_caret(p.line[p.line_len]) {
                            b"\x08 \x08\x08 \x08"
                        } else {
                            b"\x08 \x08"
                        };
                        Ptys::echo_unit(p, erase);
                    }
                } else if b == CH_NL || b == CH_EOF {
                    // The line flushes to the slave: with its newline, which is
                    // echoed (ONLCR-aware), or up to a ^D, which is not. A flush
                    // that does not fit is refused and changes nothing, so the
                    // line stays assembled, and what the screen shows is still
                    // what the reader will get. A short flush lost the tail and
                    // the newline, and the head ran on into the next line, which
                    // the echo had shown apart from it.
                    let end = if b == CH_NL { u16::from(b) } else { INPUT_END };
                    if !Ptys::commit_line(p, end) {
                        held = true;
                        continue;
                    }
                    if b == CH_NL {
                        Ptys::echo(p, b);
                    }
                } else if p.line_len < LINE_MAX {
                    p.line[p.line_len] = b;
                    p.line_len += 1;
                    Ptys::echo_line_byte(p, b);
                } else {
                    // Overflow -- dropped, NOT echoed (the cons contract). #95:
                    // counted, because "Enter still delivers what fits" IS the
                    // truncated-command shape and was previously silent.
                    note_drop(&mut p.drop_line, 1, "line assembly (past LINE_MAX)");
                }
                consumed = at + 1;
            } else {
                // 4. Raw: straight to the slave; back-pressure on full (the
                //    byte is NOT consumed -- the writer retries). A signal behind
                //    it waits its turn: there is no assembly for it to discard,
                //    and counting past this byte would leave a hole in the stream
                //    the reader cannot see (pty.tla's CookData + SignalXorByte).
                if p.m2s.len() >= RING_CAP {
                    break;
                }
                p.m2s.push_back(u16::from(b));
                Ptys::echo(p, b);
                consumed = at + 1;
            }
        }
        let gone = gone.max(consumed);
        let left = if p.tio & TIO_ICANON != 0 { data.len() } else { gone };
        p.refused = Refused::new(&data[consumed..left], gone - consumed);
        consumed
    }

    /// The OUTPUT line discipline (a slave write = the application's output):
    /// ONLCR expands NL -> CR NL toward the master (pty.tla SlaveWrite).
    /// Back-pressure: an expansion that does not fully fit stops BEFORE its
    /// input byte and returns the short count of INPUT bytes consumed (never a
    /// torn CR-NL pair -- a retry would double the CR).
    fn slave_write(&mut self, n: u32, data: &[u8]) -> usize {
        let p = match self.slot_mut(n) {
            Some(p) => p,
            None => return 0,
        };
        let mut consumed = 0usize;
        for &b in data {
            if b == CH_NL && p.tio & TIO_ONLCR != 0 {
                if RING_CAP.saturating_sub(p.s2m.len()) < 2 {
                    break;
                }
                let _ = Ptys::ring_push(&mut p.s2m, b"\r\n");
            } else if Ptys::ring_push(&mut p.s2m, &[b]) == 0 {
                break;
            }
            consumed += 1;
        }
        consumed
    }

    /// A slave's non-empty write, answered. The ring of a terminal without a master may have
    /// room still, and what went into it would be lost with the writer told that it was written.
    fn slave_send(&mut self, n: u32, data: &[u8]) -> SendOutcome {
        if self.master_gone(n) {
            return SendOutcome::Gone;
        }
        match self.slave_write(n, data) {
            0 => SendOutcome::Full,
            k => SendOutcome::Took(k),
        }
    }

    /// Drain the collected signal-class SET (bits per `sig_class_bit`). h_write
    /// raises the set members via the pts-scoped SYS_TTY_SIGNAL AFTER the ring
    /// work (the syscall stays out of the pure cook, so the selftest asserts
    /// the set directly -- its local pts has no kernel entry to signal).
    /// #95: this pts's (line, echo, modeflush) drop counts. Selftest-only.
    fn drops(&mut self, n: u32) -> (u32, u32, u32) {
        match self.slot_mut(n) {
            Some(p) => (p.drop_line, p.drop_echo, p.drop_modeflush),
            None => (0, 0, 0),
        }
    }

    fn take_sigs(&mut self, n: u32) -> u8 {
        match self.slot_mut(n) {
            Some(p) => {
                let out = p.sig_set;
                p.sig_set = 0;
                out
            }
            None => 0,
        }
    }

    /// Deliver the half-assembled canonical line to the slave, as raw bytes,
    /// no newline appended -- what a mode write that CLEARS ICANON owes the
    /// reader (PTY-DESIGN "Mode writes deliver, never discard": Plan 9's rawon
    /// pushes kbd.line to the reader, Linux's n_tty makes the partial line
    /// readable as-is; the previous posture zeroed it -- TCSAFLUSH -- and
    /// dropped the head of a type-ahead line, echoed, while its tail ran as a
    /// different command). A short push into a full m2s is a real drop under
    /// its OWN counter, `drop_modeflush` (PTY-DESIGN: "a mode-change delivery
    /// into a full ring is a real drop and gets its own counter" -- the #95
    /// rule; the kernel twin is `rx_drop_modeflush`).
    fn deliver_partial_line(p: &mut Pts) {
        let len = p.line_len;
        if len == 0 {
            return;
        }
        let took = len.min(RING_CAP.saturating_sub(p.m2s.len()));
        p.m2s.extend(p.line[..took].iter().map(|&b| u16::from(b)));
        if took < len {
            note_drop(&mut p.drop_modeflush, (len - took) as u32, "mode-change flush (m2s full)");
        }
        p.line_len = 0;
    }

    /// ICANON is cleared. An end of input that nobody has read goes with the line mode it
    /// was typed in: the raw reader is a shell's prompt, where ^D is the key that ends the
    /// session, and the next line mode is another job's (PTY-DESIGN "The mark goes with
    /// line mode"). So does one that its writer still holds.
    fn leave_line_mode(p: &mut Pts) {
        p.refused.gone = p.refused.len;
        p.m2s.retain(|&e| e != INPUT_END);
        Ptys::deliver_partial_line(p);
    }

    /// Set the per-pts termios word (the 2c ctl surface + the selftest). A
    /// change that CLEARS ICANON delivers the pending line to the slave; any
    /// other change leaves the assembly alone (a raw->canonical change has
    /// nothing pending by construction).
    fn set_tio(&mut self, n: u32, tio: u32) {
        if let Some(p) = self.slot_mut(n) {
            let was_canon = p.tio & TIO_ICANON != 0;
            p.tio = tio;
            if was_canon && tio & TIO_ICANON == 0 {
                Ptys::leave_line_mode(p);
            }
        }
    }

    /// Render the per-pts ctl read-back: the five +/-name tokens (the kernel
    /// consctl order) + the winsize, one line -- e.g.
    /// "+icanon +echo +isig +icrnl +onlcr winsize 80 24\n". Returns the length
    /// written (out should hold CTL_RENDER_MAX).
    fn ctl_render(&self, n: u32, out: &mut [u8]) -> usize {
        let p = match self.slot(n) {
            Some(p) => p,
            None => return 0,
        };
        let mut w = 0usize;
        for (name, bit) in CTL_FLAGS {
            put_bytes(out, &mut w, if p.tio & bit != 0 { b"+" } else { b"-" });
            put_bytes(out, &mut w, name);
            put_bytes(out, &mut w, b" ");
        }
        put_bytes(out, &mut w, b"winsize ");
        let mut d = [0u8; 12];
        let l = fmt_dec(p.winsz_cols, &mut d).len();
        put_bytes(out, &mut w, &d[..l]);
        put_bytes(out, &mut w, b" ");
        let l = fmt_dec(p.winsz_rows, &mut d).len();
        put_bytes(out, &mut w, &d[..l]);
        put_bytes(out, &mut w, b"\n");
        w
    }

    /// Parse + apply a ctl write (the tcsetattr-atomic posture: ALL tokens are
    /// validated BEFORE ANY is applied -- one malformed token rejects the whole
    /// write with the mode unchanged, the kernel consctl contract). Grammar:
    /// whitespace-separated tokens; "+name"/"-name" over the five LS-8 flags;
    /// "winsize <cols> <rows>" (decimal, <= 65535; canonical -- no leading
    /// zeros). Ops apply in order; a write that CLEARS ICANON delivers the
    /// pending line to the slave (deliver_partial_line), any other write leaves
    /// the assembly untouched. Returns Ok(winsize_changed) -- the caller raises
    /// TTY_SIG_WINCH iff the size actually changed (the Linux TIOCSWINSZ
    /// behavior); Err(()) on any malformed token.
    fn ctl_apply(&mut self, n: u32, data: &[u8]) -> Result<bool, ()> {
        // Tokenize (bounded).
        let mut toks: [&[u8]; CTL_MAX_OPS + 8] = [b""; CTL_MAX_OPS + 8];
        let mut ntok = 0usize;
        for t in data.split(|&b| b == b' ' || b == b'\t' || b == b'\r' || b == b'\n') {
            if t.is_empty() {
                continue;
            }
            if ntok >= toks.len() {
                return Err(());
            }
            toks[ntok] = t;
            ntok += 1;
        }
        // Pass 1: validate ALL into ops.
        let mut ops: [CtlOp; CTL_MAX_OPS] = [CtlOp::Flag(0, false); CTL_MAX_OPS];
        let mut nops = 0usize;
        let mut i = 0usize;
        while i < ntok {
            let t = toks[i];
            let op = if t == b"winsize" {
                if i + 3 > ntok {
                    return Err(()); // arity: needs two following tokens
                }
                let c = parse_dec(toks[i + 1]).ok_or(())?;
                let r = parse_dec(toks[i + 2]).ok_or(())?;
                if c > WINSZ_MAX || r > WINSZ_MAX {
                    return Err(());
                }
                i += 2;
                CtlOp::Winsize(c, r)
            } else if t.len() > 1 && (t[0] == b'+' || t[0] == b'-') {
                let set = t[0] == b'+';
                let name = &t[1..];
                let mut bit = 0u32;
                for (fname, fbit) in CTL_FLAGS {
                    if name == fname {
                        bit = fbit;
                        break;
                    }
                }
                if bit == 0 {
                    return Err(()); // unknown flag name
                }
                CtlOp::Flag(bit, set)
            } else {
                return Err(()); // unknown token shape
            };
            if nops >= CTL_MAX_OPS {
                return Err(());
            }
            ops[nops] = op;
            nops += 1;
            i += 1;
        }
        // Pass 2: apply in order.
        let p = self.slot_mut(n).ok_or(())?;
        let was_canon = p.tio & TIO_ICANON != 0;
        let mut winch = false;
        for op in ops.iter().take(nops) {
            match *op {
                CtlOp::Flag(bit, set) => {
                    if set {
                        p.tio |= bit;
                    } else {
                        p.tio &= !bit;
                    }
                }
                CtlOp::Winsize(c, r) => {
                    if (c, r) != (p.winsz_cols, p.winsz_rows) {
                        p.winsz_cols = c;
                        p.winsz_rows = r;
                        winch = true;
                    }
                }
            }
        }
        // The one thing a mode write does to the assembly: canonical->raw hands
        // the reader what was typed. It used to zero line_len on ANY flag write
        // (TCSAFLUSH) -- and lost the head of every type-ahead line that landed
        // between a foreground job's last output and ut's PROMPT-mode re-arm.
        if was_canon && p.tio & TIO_ICANON == 0 {
            Ptys::leave_line_mode(p);
        }
        Ok(winch)
    }

    /// Drain up to buf.len() bytes toward the slave (from m2s). A canonical read
    /// ends at its line, so a reader that takes one line leaves the next for
    /// whoever reads after it. An `INPUT_END` is taken with what stands before it,
    /// also when that has filled `buf`, and alone it is Data(0). Empty + master
    /// closed -> Eof; empty + master open -> WouldBlock.
    fn slave_read(&mut self, n: u32, buf: &mut [u8]) -> RecvOutcome {
        let p = match self.slot_mut(n) {
            Some(p) => p,
            None => return RecvOutcome::Eof,
        };
        if p.m2s.is_empty() {
            return if p.n_master == 0 {
                RecvOutcome::Eof
            } else {
                RecvOutcome::WouldBlock
            };
        }
        let line = p.tio & TIO_ICANON != 0;
        let mut k = 0usize;
        while let Some(&entry) = p.m2s.front() {
            let byte = u8::try_from(entry).ok();
            if byte.is_some() && k == buf.len() {
                break;
            }
            p.m2s.pop_front();
            let Some(b) = byte else { break };
            buf[k] = b;
            k += 1;
            if line && b == CH_NL {
                break;
            }
        }
        RecvOutcome::Data(k)
    }

    /// Drain up to buf.len() bytes toward the master (from s2m). Empty + slave
    /// GONE (opened once, now fully closed) -> Eof; empty + slave open OR not
    /// yet arrived -> WouldBlock (the master blocks until the slave side comes
    /// up -- see the slave_opened_once field note).
    fn master_read(&mut self, n: u32, buf: &mut [u8]) -> RecvOutcome {
        match self.slot_mut(n) {
            Some(p) => {
                let other = if p.slave_opened_once { p.n_slave } else { 1 };
                Ptys::ring_drain(&mut p.s2m, buf, other)
            }
            None => RecvOutcome::Eof,
        }
    }

    /// Peek whether a parked read on this endpoint would complete NOW (Data or
    /// Eof) vs WouldBlock -- so poll_reads only allocates a drain buffer when
    /// there is something to deliver (a long-parked read otherwise churns the
    /// allocator every 1 s poll; PTY-2e audit note). A pure read mirror of the
    /// master_read/slave_read ring + EOF logic (which stay authoritative for
    /// the actual drain).
    fn read_ready(&self, n: u32, master: bool) -> bool {
        match self.slot(n) {
            Some(p) => {
                let (empty, other_open) = if master {
                    let slaves = if p.slave_opened_once { p.n_slave } else { 1 };
                    (p.s2m.is_empty(), slaves)
                } else {
                    (p.m2s.is_empty(), p.n_master)
                };
                !empty || other_open == 0
            }
            None => true, // slot gone -> the drain returns Eof; deliver it
        }
    }

    /// The poll revents for a SLAVE poller of pts `n` (item 10; the netd
    /// check_ready convention -- POLLIN/POLLOUT masked to the request, POLLHUP
    /// and POLLERR always reported). Non-consuming: it only reads ring state.
    /// POLLIN mirrors read_ready (a line queued OR the master gone => the slave
    /// read is non-blocking, EOF-as-readable included); POLLOUT is s2m room, or
    /// the master gone, when a write returns at once whatever the ring holds.
    /// POLLHUP is carrier loss (n_master == 0), and POLLERR goes with it, as on
    /// Linux: `select` takes a POLLHUP into its read set only, so a writer
    /// waiting on a full ring would sleep on without it.
    fn ready_revents(&self, n: u32, mask: u16) -> u16 {
        let mut revents = 0u16;
        if mask & POLLIN != 0 && self.read_ready(n, false) {
            revents |= POLLIN;
        }
        let gone = self.master_gone(n);
        if mask & POLLOUT != 0 && (gone || self.slave_writable(n)) {
            revents |= POLLOUT;
        }
        if gone {
            revents |= POLLHUP | POLLERR;
        }
        revents
    }

    /// Room for whatever byte comes first: a newline becomes two (ONLCR). With less, a
    /// writer that does not wait would be told "writable" and EAGAIN by turns.
    fn slave_writable(&self, n: u32) -> bool {
        match self.slot(n) {
            Some(p) => RING_CAP.saturating_sub(p.s2m.len()) >= 2,
            None => false, // slot gone: nothing to write into
        }
    }

    fn master_gone(&self, n: u32) -> bool {
        match self.slot(n) {
            Some(p) => p.n_master == 0,
            None => true, // slot gone: the peer is definitively gone
        }
    }

    fn ring_drain(ring: &mut VecDeque<u8>, buf: &mut [u8], other_open: u32) -> RecvOutcome {
        if !ring.is_empty() {
            let k = buf.len().min(ring.len());
            for b in buf.iter_mut().take(k) {
                *b = ring.pop_front().unwrap();
            }
            RecvOutcome::Data(k)
        } else if other_open == 0 {
            RecvOutcome::Eof
        } else {
            RecvOutcome::WouldBlock
        }
    }

    fn is_dir(&self, path: u64) -> bool {
        path == P_ROOT
    }

    /// Resolve one walk step. A pts slave/ctl resolves only while its slot is
    /// LIVE, so a stale/forged qid is unreachable (the netd live-slot property).
    fn walk_child(&self, cur: u64, name: &[u8]) -> Option<u64> {
        if cur != P_ROOT {
            return None; // only the devpts root has children
        }
        if name == b"ptmx" {
            return Some(P_PTMX);
        }
        // "<n>ctl" resolves to the live per-pts ctl (the suffix-ctl idiom).
        if name.len() > 3 && name.ends_with(b"ctl") {
            let n = parse_dec(&name[..name.len() - 3])?;
            return if self.live(n) {
                Some(make_pts(n, FK_CTL))
            } else {
                None
            };
        }
        // "<n>ready" resolves to the live per-pts poll-readiness file (item 10;
        // the netd ready-sibling idiom). Disjoint from the "ctl" suffix.
        if name.len() > 5 && name.ends_with(b"ready") {
            let n = parse_dec(&name[..name.len() - 5])?;
            return if self.live(n) {
                Some(make_pts(n, FK_READY))
            } else {
                None
            };
        }
        // A decimal name resolves to a live slave (a stale/forged N is unreachable,
        // the netd live-slot property).
        let n = parse_dec(name)?;
        if self.live(n) {
            Some(make_pts(n, FK_SLAVE))
        } else {
            None
        }
    }

    /// Enumerate a directory's children (name, child qid.path, is_dir). Used by
    /// Treaddir. The child order is stable across a paginated read (the ordinal
    /// resume cookie relies on it).
    fn for_each_child<F: FnMut(&[u8], u64, bool)>(&self, path: u64, mut f: F) {
        if path != P_ROOT {
            return;
        }
        f(b"ptmx", P_PTMX, false);
        for n in 0..PTS_MAX as u32 {
            if self.live(n) {
                let mut buf = [0u8; 12];
                let len = fmt_dec(n, &mut buf).len();
                f(&buf[..len], make_pts(n, FK_SLAVE), false);
                // The suffix-ctl sibling: "<n>ctl".
                let mut cbuf = [0u8; 15];
                cbuf[..len].copy_from_slice(&buf[..len]);
                cbuf[len..len + 3].copy_from_slice(b"ctl");
                f(&cbuf[..len + 3], make_pts(n, FK_CTL), false);
            }
        }
    }
}

/// Parse a decimal ASCII slave name (no leading zeros beyond "0"; bounded to the
/// pts number range). Returns None on any non-digit / overflow / empty.
fn parse_dec(name: &[u8]) -> Option<u32> {
    if name.is_empty() || name.len() > 10 {
        return None;
    }
    if name.len() > 1 && name[0] == b'0' {
        return None; // no leading zeros -> one canonical name per pts
    }
    let mut v: u32 = 0;
    for &c in name {
        if !c.is_ascii_digit() {
            return None;
        }
        v = v.checked_mul(10)?.checked_add((c - b'0') as u32)?;
    }
    Some(v)
}

/// Format `n` as decimal ASCII into `buf`, returning the used slice.
fn fmt_dec(n: u32, buf: &mut [u8; 12]) -> &[u8] {
    if n == 0 {
        buf[0] = b'0';
        return &buf[..1];
    }
    let mut tmp = [0u8; 12];
    let mut i = 0;
    let mut v = n;
    while v > 0 {
        tmp[i] = b'0' + (v % 10) as u8;
        v /= 10;
        i += 1;
    }
    for j in 0..i {
        buf[j] = tmp[i - 1 - j];
    }
    &buf[..i]
}

// =============================================================================
// The connection + its fid table (the netd Conn shape, stripped to the pts tree).
// =============================================================================

#[derive(Copy, Clone)]
struct Fid {
    fid: u32,
    path: u64,
    opened: bool,
}

enum Disp {
    Reply(usize),
    Deferred,
    Fatal,
}

/// A blocking master/slave read holding its Rread. Parked on an empty-but-open
/// ring; completed by poll_reads when bytes arrive (or 0 on EOF). A flat Vec (the
/// net-6a-1 multi-waiter discipline), so two peer threads' concurrent reads on one
/// fd drain in order -- NOT the cons single-reader.
#[derive(Copy, Clone)]
struct PendingRead {
    fid: u32,
    slot_n: u32,
    master: bool, // reading the master endpoint (drain s2m) vs the slave (m2s)
    tag: u16,
    cap: usize,
    // A held readiness ARM (item 10; NET-DESIGN 12.2), not a data read. When true,
    // poll_reads recomputes the revents bitmap (never drains) and delivers the
    // first `cap` bytes of it once (revents & effective_mask) != 0; `mask` is the
    // requested poll events (POLLIN|POLLOUT) from the arm's offset. Sharing the one
    // Vec means the clunk/Tflush/teardown cancel sites cover a held arm too.
    probe: bool,
    mask: u16,
}

/// A blocking SLAVE write holding its Rwrite, parked on a FULL s2m ring -- the
/// output-side analog of PendingRead. A native slave writer (nora/prowl/quarry
/// via kaua's write_all) treats a 0-count Rwrite as a fatal WriteZero (this
/// killed nora's first frame in a tile -- s7), so ptyfs must never reply 0 to a
/// non-empty write. It parks until the master (kaua-term) drains s2m; poll_writes
/// then replies the count that fit (>=1) and the guest's write_all loops on the
/// remainder. It holds the un-acked INPUT bytes: slave_write re-runs the ONLCR
/// cook and its back-pressure on retry, so parking the input is correct. It is
/// not Copy (owns a Vec), so poll_writes indexes and removes rather than copying
/// the way poll_reads does.
struct PendingWrite {
    fid: u32,
    slot_n: u32,
    tag: u16,
    data: Vec<u8>,
}

pub struct Conn {
    handle: i64,
    version_done: bool,
    msize: u32,
    fids: [Option<Fid>; MAX_FIDS],
    in_buf: Vec<u8>,
    out_buf: Vec<u8>,
    defer: bool,
    pending_reads: Vec<PendingRead>,
    pending_writes: Vec<PendingWrite>,
}

impl Conn {
    pub fn new(handle: i64) -> Conn {
        Conn {
            handle,
            version_done: false,
            msize: SRV_MSIZE,
            fids: [None; MAX_FIDS],
            in_buf: Vec::new(),
            out_buf: Vec::new(),
            defer: false,
            pending_reads: Vec::new(),
            pending_writes: Vec::new(),
        }
    }

    pub fn handle(&self) -> i64 {
        self.handle
    }

    /// Free a pts kernel-registry entry (SYS_PTY_REGISTER(FREE)) if `freed` names
    /// a registered id. ptyfs is the minting server, so FREE is authorized.
    fn free_pts(freed: Option<i64>) {
        if let Some(id) = freed {
            if id > 0 {
                unsafe {
                    let _ = t_pty_register(T_PTY_REG_FREE, id as u64, 0, 0);
                }
            }
        }
    }

    /// Close an OPENED endpoint fid's count -- and on the LAST-master edge
    /// raise TTY_SIG_HUP (PTY-2d: carrier loss; the kernel routes tty:hup
    /// dual-target to the fg pgrp + the session leader -- PTY-1d). Reached
    /// from every opened-endpoint drop: the normal clunk, a connection
    /// teardown, and a Tversion reset (a dying emulator connection IS carrier
    /// loss). HupAtMostOnce is BY CONSTRUCTION: exactly one master fd per pts
    /// can ever exist (masters are mint-only -- no walk resolves a master
    /// path, 9P forbids walking FROM an opened fid so the master fid cannot
    /// be cloned, and a walk to an existing newfid is rejected) -- so the
    /// n_master 1 -> 0 edge fires at most once per pts lifetime. The raise
    /// PRECEDES the caller's unref (the slot + pts_id must still be live).
    /// A ctl fid is not an endpoint: no count, no edge.
    fn close_endpoint(ptys: &mut Ptys, path: u64) {
        if !is_endpoint_path(path) {
            return;
        }
        let n = pts_n(path);
        if ptys.open_dec(n, is_master_path(path)) {
            let pid = ptys.pts_id(n);
            if pid > 0 {
                unsafe {
                    let _ = t_tty_signal(pid as u64, T_TTY_SIG_HUP);
                }
            }
        }
    }

    /// Drop every reference this connection holds before it is closed (the serve
    /// loop calls this before removing a dead Conn), so a session teardown frees
    /// the pts pairs only this session held open and releases their kernel entries.
    pub fn teardown(&mut self, ptys: &mut Ptys) {
        for slot in self.fids.iter_mut() {
            if let Some(f) = slot.take() {
                if f.opened {
                    Conn::close_endpoint(ptys, f.path);
                }
                Conn::free_pts(ptys.unref_path(f.path));
            }
        }
        self.pending_reads.clear(); // the held Rreads die with the connection
        self.pending_writes.clear(); // and the held Rwrites die with it too
    }

    fn fid_find(&self, fid: u32) -> Option<usize> {
        self.fids
            .iter()
            .position(|f| matches!(f, Some(e) if e.fid == fid))
    }

    /// Bind `fid` -> `path` (a walk result; unopened). Refs the NEW pts first, then
    /// unrefs the OLD (a within-connection rebind never transits refs==0). Returns
    /// false only if the fid table is full (a fresh bind, no free slot).
    fn fid_set(&mut self, ptys: &mut Ptys, fid: u32, path: u64) -> bool {
        if let Some(i) = self.fid_find(fid) {
            let old = self.fids[i].unwrap();
            ptys.ref_path(path);
            self.fids[i] = Some(Fid {
                fid,
                path,
                opened: false,
            });
            if old.opened {
                Conn::close_endpoint(ptys, old.path);
            }
            Conn::free_pts(ptys.unref_path(old.path));
            return true;
        }
        if let Some(i) = self.fids.iter().position(|f| f.is_none()) {
            ptys.ref_path(path);
            self.fids[i] = Some(Fid {
                fid,
                path,
                opened: false,
            });
            return true;
        }
        false
    }

    fn fid_clunk(&mut self, ptys: &mut Ptys, fid: u32) -> bool {
        if let Some(i) = self.fid_find(fid) {
            let f = self.fids[i].take().unwrap();
            self.pending_reads.retain(|pr| pr.fid != fid);
            self.pending_writes.retain(|pw| pw.fid != fid);
            if f.opened {
                Conn::close_endpoint(ptys, f.path);
            }
            Conn::free_pts(ptys.unref_path(f.path));
            return true;
        }
        false
    }

    /// Read available bytes and dispatch every COMPLETE 9P frame. False to close
    /// the connection (EOF, framing violation, or write failure). One t_read per
    /// call; a partial frame waits for the next readable event.
    pub fn service(&mut self, ptys: &mut Ptys) -> bool {
        let cur = self.in_buf.len();
        if cur >= SRV_MSIZE_USIZE {
            return false; // a full msize buffered with no complete frame
        }
        let want = SRV_MSIZE_USIZE - cur;
        self.in_buf.resize(cur + want, 0);
        let n =
            unsafe { libthyla_rs::t_read(self.handle, self.in_buf.as_mut_ptr().add(cur), want) };
        if n <= 0 {
            self.in_buf.truncate(cur);
            return false;
        }
        self.in_buf.truncate(cur + n as usize);

        loop {
            if self.in_buf.len() < p9::P9_HDR_LEN {
                return true;
            }
            let hdr = match p9::peek_header(&self.in_buf) {
                Ok(h) => h,
                Err(_) => return false,
            };
            let size = hdr.size as usize;
            if !(p9::P9_HDR_LEN..=SRV_MSIZE_USIZE).contains(&size) {
                return false;
            }
            if self.in_buf.len() < size {
                return true;
            }
            let frame: Vec<u8> = self.in_buf[..size].to_vec();
            match self.dispatch(ptys, &frame, hdr) {
                Disp::Fatal => return false,
                Disp::Deferred => {}
                Disp::Reply(rlen) => {
                    if !self.send_all(rlen) {
                        return false;
                    }
                }
            }
            self.in_buf.drain(..size);
        }
    }

    fn dispatch(&mut self, ptys: &mut Ptys, tmsg: &[u8], hdr: p9::Header) -> Disp {
        let tag = hdr.tag;
        self.out_buf.clear();
        self.out_buf.resize(SRV_MSIZE_USIZE, 0);
        let r = match hdr.mtype {
            p9::P9_TVERSION => self.h_version(ptys, tmsg, tag),
            p9::P9_TATTACH => self.h_attach(tmsg, tag),
            p9::P9_TWALK => self.h_walk(ptys, tmsg, tag),
            p9::P9_TLOPEN => self.h_lopen(ptys, tmsg, tag),
            p9::P9_TREAD => self.h_read(ptys, tmsg, tag),
            p9::P9_TWRITE => self.h_write(ptys, tmsg, tag),
            p9::P9_TREADDIR => self.h_readdir(ptys, tmsg, tag),
            p9::P9_TGETATTR => self.h_getattr(ptys, tmsg, tag),
            p9::P9_TCLUNK => self.h_clunk(ptys, tmsg, tag),
            p9::P9_TFLUSH => self.h_flush(tmsg, tag),
            _ => self.err(tag, p9::E_NOSYS),
        };
        if self.defer {
            self.defer = false;
            return Disp::Deferred;
        }
        let len = r.unwrap_or_else(|_| {
            self.out_buf.clear();
            self.out_buf.resize(SRV_MSIZE_USIZE, 0);
            p9::build_rlerror(&mut self.out_buf, tag, p9::E_PROTO).unwrap_or(0)
        });
        if len == 0 {
            Disp::Fatal
        } else {
            Disp::Reply(len)
        }
    }

    fn send_all(&mut self, rlen: usize) -> bool {
        let mut sent = 0usize;
        while sent < rlen {
            let w = unsafe {
                libthyla_rs::t_write(self.handle, self.out_buf.as_ptr().add(sent), rlen - sent)
            };
            if w <= 0 {
                return false;
            }
            sent += w as usize;
        }
        true
    }

    fn err(&mut self, tag: u16, code: u32) -> Result<usize, ()> {
        p9::build_rlerror(&mut self.out_buf, tag, code)
    }

    fn qid_of(&self, ptys: &Ptys, path: u64) -> p9::Qid {
        let mut kind = if ptys.is_dir(path) {
            p9::P9_QTDIR
        } else {
            p9::P9_QTFILE
        };
        // P9_QTPOLL: this file answers readiness requests and reads the marks at the
        // top of an offset; dev9p sends them to no other (9p_wire.h). Single source
        // for walk + getattr qids, so both agree.
        if is_ready_path(path) || is_slave_path(path) {
            kind |= p9::P9_QTPOLL;
        }
        p9::Qid {
            kind,
            version: 0,
            path,
        }
    }

    fn h_version(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_tversion(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let negotiated = a.msize.min(SRV_MSIZE);
        self.drop_all_fids(ptys);
        self.msize = negotiated;
        let ver: &[u8] = if a.version == P9_VERSION_9P2000_L {
            self.version_done = true;
            P9_VERSION_9P2000_L
        } else {
            self.version_done = false;
            b"unknown"
        };
        p9::build_rversion(&mut self.out_buf, tag, negotiated, ver)
    }

    fn drop_all_fids(&mut self, ptys: &mut Ptys) {
        for slot in self.fids.iter_mut() {
            if let Some(f) = slot.take() {
                if f.opened {
                    Conn::close_endpoint(ptys, f.path);
                }
                Conn::free_pts(ptys.unref_path(f.path));
            }
        }
        self.pending_reads.clear();
        self.pending_writes.clear();
    }

    fn h_attach(&mut self, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        if !self.version_done {
            return self.err(tag, p9::E_PROTO);
        }
        let a = match p9::parse_tattach(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        if a.afid != p9::P9_NOFID {
            return self.err(tag, p9::E_OPNOTSUPP); // no auth fid (trusted local transport)
        }
        if a.fid == p9::P9_NOFID || self.fid_find(a.fid).is_some() {
            return self.err(tag, p9::E_INVAL);
        }
        // The root is a static node (no pts ref) -- bind directly.
        if let Some(i) = self.fids.iter().position(|f| f.is_none()) {
            self.fids[i] = Some(Fid {
                fid: a.fid,
                path: P_ROOT,
                opened: false,
            });
        } else {
            return self.err(tag, p9::E_NOMEM);
        }
        let q = p9::Qid {
            kind: p9::P9_QTDIR,
            version: 0,
            path: P_ROOT,
        };
        p9::build_rattach(&mut self.out_buf, tag, &q)
    }

    fn h_walk(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_twalk(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let src = match self.fid_find(a.fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let src_fid = self.fids[src].unwrap();
        if src_fid.opened {
            return self.err(tag, p9::E_PROTO); // 9P forbids walking from an opened fid
        }
        if a.newfid == p9::P9_NOFID {
            return self.err(tag, p9::E_INVAL);
        }
        if a.newfid != a.fid && self.fid_find(a.newfid).is_some() {
            return self.err(tag, p9::E_INVAL);
        }

        let mut cur = src_fid.path;
        let mut qids: [p9::Qid; p9::P9_MAX_WALK] = [p9::Qid::default(); p9::P9_MAX_WALK];
        let mut nwalked = 0usize;
        for i in 0..(a.nwname as usize) {
            match ptys.walk_child(cur, a.names[i]) {
                Some(next) => {
                    cur = next;
                    qids[nwalked] = self.qid_of(ptys, next);
                    nwalked += 1;
                }
                None => break,
            }
        }
        if a.nwname > 0 && nwalked == 0 {
            return self.err(tag, p9::E_NOENT);
        }
        // newfid binds to the last walked element ONLY on a full walk (nwqid ==
        // nwname). A partial walk leaves newfid untouched; nwname==0 is a clone.
        if nwalked == a.nwname as usize && !self.fid_set(ptys, a.newfid, cur) {
            return self.err(tag, p9::E_NOMEM);
        }
        p9::build_rwalk(&mut self.out_buf, tag, &qids[..nwalked])
    }

    fn h_lopen(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_tlopen(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let i = match self.fid_find(a.fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let f = self.fids[i].unwrap();
        if f.opened {
            return self.err(tag, p9::E_PROTO);
        }
        let _ = a.flags;

        // The Plan 9 clone idiom: opening /ptmx MINTS a pts and rebinds THIS fid
        // onto the master endpoint (the kernel dev9p client accepts the differing
        // Rlopen qid). The master is registered with the kernel pts registry keyed
        // on (this connection, master_qid) -- SYS_TTY_* on the master fd resolves
        // there. Ref/register-before-build so a build failure rolls back cleanly.
        if f.path == P_PTMX {
            let n = match ptys.mint() {
                Some(n) => n as u32,
                None => return self.err(tag, p9::E_NOMEM), // table full (ENFILE-class)
            };
            let master = make_pts(n, FK_MASTER);
            // MINT(conn_fd, master_qid, 0) -> pts_id > 0. Requires MAY_POST_SERVICE
            // + a server-endpoint conn Spoor (both hold: ptyfs is spawned with the
            // service bit, and self.handle is the t_srv_accept product).
            let pid = unsafe { t_pty_register(T_PTY_REG_MINT, self.handle as u64, master, 0) };
            if pid <= 0 {
                ptys.slots[n as usize] = None; // roll the mint back
                // Propagate the kernel errno (T_E_* == POSIX == the 9P ecode):
                // EAGAIN (registry full) / EACCES (gate) etc.
                let code = if pid < 0 { (-pid) as u32 } else { p9::E_NOMEM };
                return self.err(tag, code);
            }
            ptys.set_pts_id(n, pid);
            ptys.ref_path(master); // refs 0 -> 1 (this fid owns the pts)
            ptys.open_inc(n, true); // n_master 0 -> 1
            let q = self.qid_of(ptys, master);
            match p9::build_rlopen(&mut self.out_buf, tag, &q, 0) {
                Ok(len) => {
                    self.fids[i] = Some(Fid {
                        fid: a.fid,
                        path: master,
                        opened: true,
                    });
                    Ok(len)
                }
                Err(()) => {
                    ptys.open_dec(n, true);
                    Conn::free_pts(ptys.unref_path(master)); // refs 1 -> 0 -> freed + FREE
                    Err(())
                }
            }
        } else if is_ctl_path(f.path) || is_ready_path(f.path) {
            // The per-pts ctl (/pts/<n>ctl) and the poll-readiness file
            // (/pts/<n>ready, item 10): both open plainly -- no registration, no
            // EOF count (neither is a data endpoint); the bound fid already holds
            // the slot ref. Must precede the slave branch (a ready path is
            // is_pts && !master, which would otherwise register as a slave).
            let q = self.qid_of(ptys, f.path);
            let mut nf = f;
            nf.opened = true;
            self.fids[i] = Some(nf);
            p9::build_rlopen(&mut self.out_buf, tag, &q, 0)
        } else if is_pts(f.path) && !is_master_path(f.path) {
            // A slave open (/pts/<n>): register the slave binding, mark opened.
            let n = pts_n(f.path);
            let pid = ptys.pts_id(n);
            // SLAVE(conn_fd, slave_qid, pts_id) -> 0. pid is the mint's id; a slot
            // reached via a live walk always carries a registered id in the real
            // path (mint registers before the slave is walkable). A 0 pid (the
            // selftest-local pts, never walked over 9P) cannot reach here.
            let rc =
                unsafe { t_pty_register(T_PTY_REG_SLAVE, self.handle as u64, f.path, pid as u64) };
            if rc < 0 {
                return self.err(tag, (-rc) as u32);
            }
            ptys.open_inc(n, false); // n_slave += 1
            let q = self.qid_of(ptys, f.path);
            let mut nf = f;
            nf.opened = true;
            self.fids[i] = Some(nf);
            p9::build_rlopen(&mut self.out_buf, tag, &q, 0)
        } else {
            // A directory (P_ROOT) open, for Treaddir.
            let q = self.qid_of(ptys, f.path);
            let mut nf = f;
            nf.opened = true;
            self.fids[i] = Some(nf);
            p9::build_rlopen(&mut self.out_buf, tag, &q, 0)
        }
    }

    fn h_read(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_tread(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let i = match self.fid_find(a.fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let f = self.fids[i].unwrap();
        if !f.opened {
            return self.err(tag, p9::E_PROTO);
        }
        if ptys.is_dir(f.path) {
            return self.err(tag, p9::E_ISDIR); // a dir listing is Treaddir
        }
        if is_ctl_path(f.path) {
            // The ctl read-back: a small offset-served file (the kernel consctl
            // read shape) -- NOT a stream, never defers.
            let mut lb = [0u8; CTL_RENDER_MAX];
            let len = ptys.ctl_render(pts_n(f.path), &mut lb);
            let off = a.offset as usize;
            if off >= len {
                return p9::build_rread(&mut self.out_buf, tag, &[]);
            }
            let k = (len - off).min(a.count as usize);
            return p9::build_rread(&mut self.out_buf, tag, &lb[off..off + k]);
        }
        let slave = is_slave_path(f.path);
        if is_ready_path(f.path) || (slave && a.offset & p9::P9_DATA_READY != 0) {
            // The NON-consuming readiness read (item 10; the netd ready-file shape),
            // of the ready file or of the slave itself,
            // decided by p9::ready_answer: a SNAPSHOT is answered at once, 0
            // included; an ARM is answered at once if the slave is already ready,
            // else held until poll_reads sees it ready -- level-triggered, so a
            // native poller that requested POLLIN wakes exactly when the slave
            // becomes readable, and a ^C (a NOTE, not data) never wakes it.
            let n = pts_n(f.path);
            let level = |mask| ptys.ready_revents(n, mask);
            return match p9::ready_answer(a.offset, a.count, self.msize, level) {
                p9::ReadyAnswer::Reply { revents, len } => {
                    let bytes = (revents as u32).to_le_bytes();
                    p9::build_rread(&mut self.out_buf, tag, &bytes[..len])
                }
                p9::ReadyAnswer::Refuse(ecode) => self.err(tag, ecode),
                p9::ReadyAnswer::Defer { mask, len } => {
                    if self.pending_reads.len() >= MAX_PENDING {
                        return self.err(tag, p9::E_PROTO);
                    }
                    self.pending_reads.push(PendingRead {
                        fid: a.fid,
                        slot_n: n,
                        master: false, // the readiness asked about is the SLAVE's
                        tag,
                        cap: len,
                        probe: true,
                        mask,
                    });
                    self.defer = true;
                    Ok(0) // ignored: dispatch returns Disp::Deferred
                }
            };
        }
        if !is_pts(f.path) {
            return self.err(tag, p9::E_INVAL); // no readable static file (ptmx is open-only)
        }
        let n = pts_n(f.path);
        let master = is_master_path(f.path);
        // A pts is a byte STREAM: the Tread offset is no position. A slave's says
        // whether the read may wait.
        let waits = if slave {
            match slave_may_wait(a.offset) {
                Ok(waits) => waits,
                Err(ecode) => return self.err(tag, ecode),
            }
        } else {
            true
        };
        let cap = (self.msize as usize)
            .saturating_sub(p9::P9_HDR_LEN + 4)
            .min(a.count as usize)
            .min(RING_CAP);
        if cap == 0 {
            // POSIX: a 0-count read returns 0 at once; never park (an empty drain
            // is Data(0), which would otherwise look like WouldBlock forever).
            return p9::build_rread(&mut self.out_buf, tag, &[]);
        }
        let mut scratch = alloc::vec![0u8; cap];
        let outcome = if master {
            ptys.master_read(n, &mut scratch[..cap])
        } else {
            ptys.slave_read(n, &mut scratch[..cap])
        };
        match outcome {
            RecvOutcome::Data(k) => p9::build_rread(&mut self.out_buf, tag, &scratch[..k]),
            RecvOutcome::Eof => p9::build_rread(&mut self.out_buf, tag, &[]),
            RecvOutcome::WouldBlock if !waits => self.err(tag, p9::E_AGAIN),
            RecvOutcome::WouldBlock => {
                if self.pending_reads.len() >= MAX_PENDING {
                    return self.err(tag, p9::E_PROTO);
                }
                self.pending_reads.push(PendingRead {
                    fid: a.fid,
                    slot_n: n,
                    master,
                    tag,
                    cap,
                    probe: false,
                    mask: 0,
                });
                self.defer = true;
                Ok(0) // ignored: dispatch returns Disp::Deferred
            }
        }
    }

    fn h_write(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_twrite(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let i = match self.fid_find(a.fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let f = self.fids[i].unwrap();
        if !f.opened || !is_pts(f.path) {
            return self.err(tag, p9::E_INVAL);
        }
        if is_ctl_path(f.path) {
            // The ctl write (PTY-2c): the atomic grammar apply. A winsize
            // CHANGE raises TTY_SIG_WINCH via the pts-scoped seam -- the
            // kernel routes tty:winch to the fg pgrp (ptyfs never names one).
            let n = pts_n(f.path);
            return match ptys.ctl_apply(n, a.data) {
                Ok(winch) => {
                    if winch {
                        let pid = ptys.pts_id(n);
                        if pid > 0 {
                            unsafe {
                                let _ = t_tty_signal(pid as u64, T_TTY_SIG_WINCH);
                            }
                        }
                    }
                    p9::build_rwrite(&mut self.out_buf, tag, a.data.len() as u32)
                }
                Err(()) => self.err(tag, p9::E_INVAL),
            };
        }
        let n = pts_n(f.path);
        let waits = if is_slave_path(f.path) {
            match slave_may_wait(a.offset) {
                Ok(waits) => waits,
                Err(ecode) => return self.err(tag, ecode),
            }
        } else {
            true
        };
        // PTY-2b: a master write runs the INPUT cook (toward m2s + the echo);
        // a slave write runs the OUTPUT cook (ONLCR toward s2m).
        let pushed = if is_master_path(f.path) {
            let consumed = ptys.master_write(n, a.data);
            // Raise the collected signal-class SET via the pts-scoped seam: the
            // KERNEL resolves pts -> ct_sid -> fg_pgid and routes -- ptyfs can
            // never name a process group (the I-1/I-22 bound). pts_id 0 = a
            // local/unregistered pts (the selftest) -- nothing to signal.
            // Ascending class order (INT, QUIT, TSTP).
            let sig_set = ptys.take_sigs(n);
            let pts_id = ptys.pts_id(n);
            if pts_id > 0 && sig_set != 0 {
                for class in [T_TTY_SIG_INT, T_TTY_SIG_QUIT, T_TTY_SIG_TSTP] {
                    if sig_set & sig_class_bit(class) != 0 {
                        unsafe {
                            let _ = t_tty_signal(pts_id as u64, class);
                        }
                    }
                }
            }
            consumed
        } else if a.data.is_empty() {
            0
        } else {
            // A native slave writer
            // (nora/prowl/quarry via kaua's write_all) turns a 0-count Rwrite into
            // a fatal WriteZero -- the s7 "one frame then exit" (a first frame >
            // the 4 KiB ring). So PARK the write (defer the Rwrite) when the ring
            // is full now, OR when an earlier write is already queued for this
            // slot -- parking behind it keeps writers FIFO (F2): letting a later
            // write take freed room ahead of a parked earlier one inverts the
            // order two writers on one pts observe. Do NOT slave_write when a
            // prior write is parked (that IS the overtake). poll_writes drains the
            // queue in order once the master (kaua-term) drains s2m; a partial fit
            // (>=1) is a legal short write the guest loops on.
            let behind = self.pending_writes.iter().any(|pw| pw.slot_n == n);
            let sent = if behind && !ptys.master_gone(n) {
                SendOutcome::Full
            } else {
                ptys.slave_send(n, a.data)
            };
            if sent == SendOutcome::Full && !waits {
                return self.err(tag, p9::E_AGAIN);
            }
            if sent == SendOutcome::Full {
                // The binding bound is the SHARED kernel 9P tag pool, NOT this
                // per-Conn MAX_PENDING: a parked write holds its tag until
                // poll_writes replies, and every Proc shares ONE /dev/pts
                // client. Since ARCH 21.11 an op waits for a tag rather than
                // failing, and the op share (P9_OPS_MAX, 32767) takes that many
                // parked threads to fill (F1 -- the parked-READ class).
                // MAX_PENDING caps only THIS Conn's contribution.
                if self.pending_writes.len() >= MAX_PENDING {
                    return self.err(tag, p9::E_PROTO);
                }
                self.pending_writes.push(PendingWrite {
                    fid: a.fid,
                    slot_n: n,
                    tag,
                    data: a.data.to_vec(),
                });
                self.defer = true;
                return Ok(0); // dispatch returns Disp::Deferred (no reply yet)
            }
            match sent {
                SendOutcome::Took(k) => k,
                // A closed tile has no terminal, and its ring never drains.
                _ => return self.err(tag, p9::E_IO),
            }
        };
        p9::build_rwrite(&mut self.out_buf, tag, pushed as u32)
    }

    fn h_readdir(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_treaddir(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let i = match self.fid_find(a.fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let f = self.fids[i].unwrap();
        if !f.opened {
            return self.err(tag, p9::E_PROTO);
        }
        if !ptys.is_dir(f.path) {
            return self.err(tag, p9::E_NOTDIR);
        }
        let budget = rreaddir_budget(a.count, self.msize);
        let mut data: Vec<u8> = Vec::new();
        let mut ord: u64 = 0;
        let mut full = false;
        ptys.for_each_child(f.path, |name, child, is_dir| {
            ord += 1;
            if full || ord <= a.offset {
                return;
            }
            let entry_len = p9::dirent_len(name.len());
            if data.len() + entry_len > budget {
                full = true;
                return;
            }
            let mut scratch = [0u8; 64 + p9::P9_QID_LEN + 8 + 1 + 2];
            let q = p9::Qid {
                kind: if is_dir { p9::P9_QTDIR } else { p9::P9_QTFILE },
                version: 0,
                path: child,
            };
            let dtype = if is_dir { p9::DT_DIR } else { p9::DT_REG };
            if let Ok(used) = p9::pack_dirent(&mut scratch, 0, &q, ord, dtype, name) {
                data.extend_from_slice(&scratch[..used]);
            } else {
                full = true;
            }
        });
        p9::build_rreaddir(&mut self.out_buf, tag, &data)
    }

    fn h_getattr(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let fid = match p9::parse_tgetattr(tmsg) {
            Ok(f) => f,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        let i = match self.fid_find(fid) {
            Some(i) => i,
            None => return self.err(tag, p9::E_BADF),
        };
        let f = self.fids[i].unwrap();
        let (mode, nlink) = if ptys.is_dir(f.path) {
            (DIR_MODE, 2u64)
        } else if f.path == P_PTMX || is_endpoint_path(f.path) {
            (CHR_RW, 1u64) // ptmx + master + slave: char devices (PTY-3)
        } else {
            (FILE_RW, 1u64) // the per-pts ctl: a plain control file
        };
        // The security trio (mode/uid/gid) MUST be filled: the kernel's dev9p
        // per-component X-search reads them; an unfilled trio fails closed and the
        // /dev/pts walk is DENIED.
        let valid = p9::P9_GETATTR_MODE
            | p9::P9_GETATTR_NLINK
            | p9::P9_GETATTR_UID
            | p9::P9_GETATTR_GID
            | P9_GETATTR_SIZE;
        let q = self.qid_of(ptys, f.path);
        p9::build_rgetattr(
            &mut self.out_buf,
            tag,
            valid,
            &q,
            mode,
            T_PRINCIPAL_SYSTEM,
            T_GID_SYSTEM,
            nlink,
            0, // a stream/terminal has no meaningful size
        )
    }

    fn h_clunk(&mut self, ptys: &mut Ptys, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_tclunk(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        if !self.fid_clunk(ptys, a.fid) {
            return self.err(tag, p9::E_BADF);
        }
        p9::build_rclunk(&mut self.out_buf, tag)
    }

    /// Tflush: the kernel client abandoned an in-flight request (a death-interrupt
    /// on a thread blocked in a master/slave read). Cancel any held Rread under
    /// oldtag -- no late reply -- then Rflush. Per 9P the client reuses oldtag only
    /// after this Rflush (I-10), so the held tag is reclaimed cleanly.
    fn h_flush(&mut self, tmsg: &[u8], tag: u16) -> Result<usize, ()> {
        let a = match p9::parse_tflush(tmsg) {
            Ok(a) => a,
            Err(_) => return self.err(tag, p9::E_PROTO),
        };
        self.pending_reads.retain(|pr| pr.tag != a.oldtag);
        self.pending_writes.retain(|pw| pw.tag != a.oldtag);
        p9::build_rflush(&mut self.out_buf, tag)
    }

    /// Complete any blocking read whose ring now has bytes (or EOF): the serve-loop
    /// analog of netd's poll_data, called at the loop top before the blocking
    /// t_poll. For each parked read, re-attempt the drain: Data/Eof sends the held
    /// Rread (removing the pending); WouldBlock keeps waiting. FIFO over the slot.
    /// False on a held-Rread write failure (the session is dead -> tear down). I-9:
    /// ptyfs is single-threaded, so a write that filled a ring (a prior serviced
    /// frame) is always drained here before the loop parks -- no wake is lost.
    pub fn poll_reads(&mut self, ptys: &mut Ptys) -> bool {
        let mut i = 0;
        while i < self.pending_reads.len() {
            let pr = self.pending_reads[i];
            if pr.probe {
                // A held readiness arm (item 10): recompute revents (no drain, no
                // consume) and deliver the reply once satisfiable. ready_revents
                // already masks to the request + always-report HUP, so a non-zero
                // value is exactly "deliver now" (else keep holding it).
                let revents = ptys.ready_revents(pr.slot_n, pr.mask);
                if revents != 0 {
                    self.pending_reads.remove(i);
                    if !self.deliver_read(pr.tag, &(revents as u32).to_le_bytes()[..pr.cap]) {
                        return false;
                    }
                } else {
                    i += 1;
                }
                continue;
            }
            if !ptys.read_ready(pr.slot_n, pr.master) {
                i += 1;
                continue; // still WouldBlock -- do not allocate a drain buffer
            }
            let mut scratch = alloc::vec![0u8; pr.cap];
            let outcome = if pr.master {
                ptys.master_read(pr.slot_n, &mut scratch[..pr.cap])
            } else {
                ptys.slave_read(pr.slot_n, &mut scratch[..pr.cap])
            };
            match outcome {
                RecvOutcome::WouldBlock => i += 1,
                RecvOutcome::Data(k) => {
                    self.pending_reads.remove(i);
                    if !self.deliver_read(pr.tag, &scratch[..k]) {
                        return false;
                    }
                }
                RecvOutcome::Eof => {
                    self.pending_reads.remove(i);
                    if !self.deliver_read(pr.tag, &[]) {
                        return false;
                    }
                }
            }
        }
        true
    }

    fn deliver_read(&mut self, tag: u16, data: &[u8]) -> bool {
        self.out_buf.clear();
        self.out_buf.resize(SRV_MSIZE_USIZE, 0);
        match p9::build_rread(&mut self.out_buf, tag, data) {
            Ok(rlen) => self.send_all(rlen),
            Err(()) => false,
        }
    }

    /// Complete any parked SLAVE write whose s2m ring now has room -- the
    /// output-side analog of poll_reads, called at the same loop top (main.rs).
    /// Re-run slave_send per parked write: what it took sends the held Rwrite
    /// (the guest's write_all loops on the remainder); a full ring keeps it parked
    /// (transient back-pressure); a master that is GONE unparks it with EIO (the
    /// ring will never drain -- a closed tile has no terminal). FIFO over the Vec.
    /// False on a held-Rwrite send failure (session dead -> tear down). I-9: single-
    /// threaded, so the master read that freed s2m room is fully processed before
    /// the loop parks -- the write wake is never lost.
    pub fn poll_writes(&mut self, ptys: &mut Ptys) -> bool {
        let mut i = 0;
        while i < self.pending_writes.len() {
            let slot_n = self.pending_writes[i].slot_n;
            let sent = ptys.slave_send(slot_n, &self.pending_writes[i].data);
            if sent == SendOutcome::Full {
                i += 1; // room still zero, master present -- keep parked
                continue;
            }
            let pw = self.pending_writes.remove(i);
            if !self.deliver_write(pw.tag, sent) {
                return false;
            }
        }
        true
    }

    fn deliver_write(&mut self, tag: u16, sent: SendOutcome) -> bool {
        self.out_buf.clear();
        self.out_buf.resize(SRV_MSIZE_USIZE, 0);
        let built = match sent {
            SendOutcome::Took(k) => p9::build_rwrite(&mut self.out_buf, tag, k as u32),
            _ => self.err(tag, p9::E_IO),
        };
        match built {
            Ok(rlen) => self.send_all(rlen),
            Err(()) => false,
        }
    }
}

fn rreaddir_budget(count: u32, msize: u32) -> usize {
    (count as usize).min((msize as usize).saturating_sub(p9::P9_HDR_LEN + 4))
}

/// Post /srv/ptyfs (9P-mode; perm 0). Requires PROC_FLAG_MAY_POST_SERVICE (joey
/// spawns ptyfs with T_SPAWN_PERM_MAY_POST_SERVICE, the corvus precedent). The
/// returned listener fd is accepted in the serve loop.
pub fn post_srv_ptyfs() -> Result<i64, ()> {
    let srv = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH) };
    if srv < 0 {
        return Err(());
    }
    let listener = unsafe { t_walk_create(srv, b"ptyfs".as_ptr(), 5, T_OREAD, 0) };
    let _ = unsafe { t_close(srv) };
    if listener < 0 {
        return Err(());
    }
    Ok(listener)
}

// =============================================================================
// In-server selftest (PTY-2a rings + PTY-2b cooking): deterministic and
// mount-independent (the netd echo_e2e analog). Proves the master/slave byte
// round-trip, the EOF-vs-WouldBlock discipline, and the full ldisc truth table
// without a real client. The 9P server path + the kernel registration are
// exercised by the in-guest /dev/pts boot probe.
// =============================================================================

/// Returns Ok(()) or a stage name on failure.
/// Exercise the actual binding/refcount table at the ordinary terminal shape.
/// No kernel registrations: these local pairs have pts_id == 0, so teardown
/// cannot emit real terminal signals or unregister someone else's terminal.
fn selftest_fid_capacity() -> Result<(), &'static str> {
    let mut ptys = Ptys::new();
    let mut conn = Conn::new(-1);
    for _ in 0..2 {
        // Two retained roots are present in the real shared mount witness; the
        // rest of the slack covers transient walks and temporary opens.
        let slack = FID_SLACK as u32;
        for fid in 0..slack {
            if !conn.fid_set(&mut ptys, fid, P_ROOT) {
                return Err("fid-headroom");
            }
        }
        let mut fid = slack;
        // The FIDS_PER_PTS set: the shell's ready file and its kaua program's.
        let tile = [FK_MASTER, FK_SLAVE, FK_SLAVE, FK_SLAVE, FK_CTL, FK_READY, FK_READY];
        if tile.len() != FIDS_PER_PTS {
            return Err("fid-tile-shape");
        }
        for _ in 0..PTS_MAX {
            let n = ptys.mint().ok_or("fid-pair-mint")? as u32;
            for kind in tile {
                if !conn.fid_set(&mut ptys, fid, make_pts(n, kind)) {
                    return Err("fid-terminal-capacity");
                }
                fid += 1;
            }
        }
        if ptys.mint().is_some() {
            return Err("fid-pair-bound");
        }
        if conn.fid_set(&mut ptys, fid, P_ROOT) {
            return Err("fid-table-unbounded");
        }
        // A refused bind must not damage retained state. Reclaim one entry,
        // reuse it, then drop the whole connection and prove all pairs freed.
        if !conn.fid_clunk(&mut ptys, 0) || !conn.fid_set(&mut ptys, fid, P_ROOT) {
            return Err("fid-slot-reuse");
        }
        conn.teardown(&mut ptys);
        if ptys.slots.iter().any(Option::is_some) || conn.fids.iter().any(Option::is_some) {
            return Err("fid-teardown-reclaim");
        }
    }
    Ok(())
}

/// Drive the real three parking arms through their historic eighty-operation
/// ceiling. Enlarging the fid table must not enlarge retained payload queues.
fn selftest_pending_capacity() -> Result<(), &'static str> {
    for (kind, write) in [(FK_SLAVE, false), (FK_READY, false), (FK_SLAVE, true)] {
        let mut ptys = Ptys::new();
        let n = ptys.mint().ok_or("pending-mint")? as u32;
        ptys.open_inc(n, true);
        ptys.open_inc(n, false);
        ptys.set_tio(n, 0);
        let mut conn = Conn::new(-1);
        if !conn.fid_set(&mut ptys, 1, make_pts(n, kind)) {
            return Err("pending-fid");
        }
        let i = conn.fid_find(1).ok_or("pending-find")?;
        conn.fids[i].as_mut().unwrap().opened = true;
        if write && ptys.slave_write(n, &alloc::vec![b'x'; RING_CAP]) != RING_CAP {
            return Err("pending-fill");
        }
        // Actual Tread/Twrite payload (the handlers parse the complete frame).
        let mut frame = alloc::vec![0u8; if write { 24 } else { 23 }];
        let frame_len = frame.len() as u32;
        frame[0..4].copy_from_slice(&frame_len.to_le_bytes());
        frame[4] = if write { p9::P9_TWRITE } else { p9::P9_TREAD };
        frame[7..11].copy_from_slice(&1u32.to_le_bytes());
        if kind == FK_READY { frame[11..19].copy_from_slice(&(POLLIN as u64).to_le_bytes()); }
        frame[19..23].copy_from_slice(&(if kind == FK_READY { 4u32 } else { 1u32 }).to_le_bytes());
        if write { frame[23] = b'y'; }
        for tag in 0..=80 {
            frame[5..7].copy_from_slice(&(tag as u16).to_le_bytes());
            let hdr = p9::peek_header(&frame).map_err(|_| "pending-header")?;
            match (tag < 80, conn.dispatch(&mut ptys, &frame, hdr)) {
                (true, Disp::Deferred) => {}
                (false, Disp::Reply(n)) if n > 0 && conn.out_buf[4] == p9::P9_RLERROR => {}
                (true, _) => return Err("pending-early-refusal"),
                (false, _) => return Err("pending-ceiling-expanded"),
            }
        }
        let held = if write { conn.pending_writes.len() } else { conn.pending_reads.len() };
        if held != 80 { return Err("pending-count"); }
        conn.teardown(&mut ptys);
        if !conn.pending_reads.is_empty() || !conn.pending_writes.is_empty() || ptys.live(n) {
            return Err("pending-teardown");
        }
    }
    Ok(())
}

/// One Tread, or Twrite when there is data, for fid 1 through the real dispatcher.
/// `Err` is the Rlerror's code, `Ok(None)` a held request, else the reply's bytes: what
/// was read, or the count taken.
fn selftest_ask(
    conn: &mut Conn,
    ptys: &mut Ptys,
    offset: u64,
    count: u32,
    data: Option<&[u8]>,
) -> Result<Option<Vec<u8>>, u32> {
    let body = data.unwrap_or(&[]);
    let mut frame = alloc::vec![0u8; 23];
    frame.extend_from_slice(body);
    let len = frame.len() as u32;
    frame[0..4].copy_from_slice(&len.to_le_bytes());
    frame[4] = if data.is_some() { p9::P9_TWRITE } else { p9::P9_TREAD };
    frame[5..7].copy_from_slice(&7u16.to_le_bytes());
    frame[7..11].copy_from_slice(&1u32.to_le_bytes());
    frame[11..19].copy_from_slice(&offset.to_le_bytes());
    let n = if data.is_some() { body.len() as u32 } else { count };
    frame[19..23].copy_from_slice(&n.to_le_bytes());
    let hdr = p9::peek_header(&frame).map_err(|_| u32::MAX)?;
    match conn.dispatch(ptys, &frame, hdr) {
        Disp::Fatal => Err(u32::MAX),
        Disp::Deferred => Ok(None),
        Disp::Reply(rlen) => {
            let word = u32::from_le_bytes([
                conn.out_buf[7], conn.out_buf[8], conn.out_buf[9], conn.out_buf[10],
            ]);
            match conn.out_buf[4] {
                p9::P9_RLERROR => Err(word),
                p9::P9_RREAD if rlen == 11 + word as usize => Ok(Some(conn.out_buf[11..rlen].to_vec())),
                p9::P9_RWRITE => Ok(Some(word.to_le_bytes().to_vec())),
                _ => Err(u32::MAX),
            }
        }
    }
}

/// What a slave's data file answers to the marks at the top of an offset
/// (PTY-DESIGN 4.2): a request that may not wait is never held, readiness takes
/// nothing, and an unknown request is refused before it moves a byte.
fn selftest_marks() -> Result<(), &'static str> {
    const NOWAIT: u64 = p9::P9_DATA_NOWAIT;
    const MORE: u64 = p9::P9_DATA_ASK | p9::P9_DATA_REST;
    const SAMPLE: u64 = p9::P9_DATA_READY | p9::P9_POLL_SNAPSHOT;
    let took = |n: u32| Ok(Some(n.to_le_bytes().to_vec()));
    let says = |rv: u16| Ok(Some((rv as u32).to_le_bytes().to_vec()));

    let mut ptys = Ptys::new();
    let n = ptys.mint().ok_or("marks-mint")? as u32;
    ptys.open_inc(n, true);
    ptys.open_inc(n, false);
    let mut conn = Conn::new(-1);
    for (kind, marked) in [(FK_SLAVE, true), (FK_READY, true), (FK_MASTER, false), (FK_CTL, false)] {
        if (conn.qid_of(&ptys, make_pts(n, kind)).kind & p9::P9_QTPOLL != 0) != marked {
            return Err("marks-qid");
        }
    }
    if !conn.fid_set(&mut ptys, 1, make_pts(n, FK_SLAVE)) {
        return Err("marks-fid");
    }
    let i = conn.fid_find(1).ok_or("marks-find")?;
    conn.fids[i].as_mut().unwrap().opened = true;

    // Nothing typed: EAGAIN, a sample of 0, and neither is held.
    if selftest_ask(&mut conn, &mut ptys, NOWAIT, 16, None) != Err(p9::E_AGAIN)
        || selftest_ask(&mut conn, &mut ptys, SAMPLE | POLLIN as u64, 4, None) != says(0)
        || !conn.pending_reads.is_empty()
    {
        return Err("marks-empty-nowait");
    }
    // One that may wait is held, and so is an arm, which will drain nothing.
    if selftest_ask(&mut conn, &mut ptys, 0, 16, None) != Ok(None)
        || conn.pending_reads.pop().map(|pr| pr.probe) != Some(false)
        || selftest_ask(&mut conn, &mut ptys, p9::P9_DATA_READY | POLLIN as u64, 4, None) != Ok(None)
        || conn.pending_reads.pop().map(|pr| (pr.probe, pr.mask)) != Some((true, POLLIN))
    {
        return Err("marks-empty-held");
    }

    // A line typed: readiness says so and leaves it, a refused request leaves it, and
    // the read that does not wait takes it.
    if ptys.master_write(n, b"ls\n") != 3 {
        return Err("marks-type");
    }
    for _ in 0..2 {
        if selftest_ask(&mut conn, &mut ptys, SAMPLE | POLLIN as u64, 4, None) != says(POLLIN) {
            return Err("marks-line-sample");
        }
    }
    for (mark, code) in [
        (p9::P9_DATA_PEEK, p9::E_NOTSOCK),
        (p9::P9_DATA_ADDR | NOWAIT, p9::E_NOTSOCK),
        (p9::P9_DATA_ASK | p9::P9_DATA_ENDS, p9::E_NOTSOCK),
        (p9::P9_DATA_ASK | 1, p9::E_INVAL),
    ] {
        if selftest_ask(&mut conn, &mut ptys, mark, 16, None) != Err(code)
            || selftest_ask(&mut conn, &mut ptys, mark, 0, Some(b"no")) != Err(code)
        {
            return Err("marks-refused");
        }
    }
    if selftest_ask(&mut conn, &mut ptys, NOWAIT, 16, None) != Ok(Some(b"ls\n".to_vec())) {
        return Err("marks-line-read");
    }
    let mut echo = [0u8; 16];
    match ptys.master_read(n, &mut echo) {
        RecvOutcome::Data(4) if &echo[..4] == b"ls\r\n" => {} // the echo, and no "no"
        _ => return Err("marks-refused-wrote"),
    }

    // Output. The rest of a long write is a write; room for one byte is none for a
    // newline, so the file is not writable; past that only a write that may wait is held.
    let fill = alloc::vec![b'x'; RING_CAP - 1];
    if selftest_ask(&mut conn, &mut ptys, MORE, 0, Some(&fill)) != took(RING_CAP as u32 - 1)
        || selftest_ask(&mut conn, &mut ptys, SAMPLE | POLLOUT as u64, 4, None) != says(0)
        || selftest_ask(&mut conn, &mut ptys, NOWAIT, 0, Some(b"\n")) != Err(p9::E_AGAIN)
        || !conn.pending_writes.is_empty()
        || selftest_ask(&mut conn, &mut ptys, MORE, 0, Some(b"\n")) != Ok(None)
        || conn.pending_writes.len() != 1
    {
        return Err("marks-full");
    }
    // Room again, with a write still queued: one that does not wait does not pass it.
    let mut sink = alloc::vec![0u8; RING_CAP];
    if !matches!(ptys.master_read(n, &mut sink), RecvOutcome::Data(k) if k == RING_CAP - 1)
        || selftest_ask(&mut conn, &mut ptys, NOWAIT, 0, Some(b"late")) != Err(p9::E_AGAIN)
    {
        return Err("marks-overtaken");
    }
    conn.pending_writes.clear();
    if selftest_ask(&mut conn, &mut ptys, SAMPLE | POLLOUT as u64, 4, None) != says(POLLOUT)
        || selftest_ask(&mut conn, &mut ptys, NOWAIT, 0, Some(b"ok")) != took(2)
    {
        return Err("marks-room");
    }

    // The master gone: end of input, not EAGAIN.
    ptys.open_dec(n, true);
    if selftest_ask(&mut conn, &mut ptys, NOWAIT, 16, None) != Ok(Some(Vec::new())) {
        return Err("marks-hangup");
    }
    conn.teardown(&mut ptys);
    Ok(())
}

/// A slave write is answered with what the ring took while there is a master, parked ones in
/// their order, and with EIO once there is none: with room in the ring, with a full one, and for
/// a write that was parked before.
fn selftest_gone_master() -> Result<(), &'static str> {
    const SLAVE: u32 = 1;
    fn write(
        conn: &mut Conn,
        ptys: &mut Ptys,
        tag: u16,
        data: &[u8],
    ) -> Result<Disp, &'static str> {
        let mut frame = alloc::vec![0u8; 23];
        frame[0..4].copy_from_slice(&(23 + data.len() as u32).to_le_bytes());
        frame[4] = p9::P9_TWRITE;
        frame[5..7].copy_from_slice(&tag.to_le_bytes());
        frame[7..11].copy_from_slice(&SLAVE.to_le_bytes());
        frame[19..23].copy_from_slice(&(data.len() as u32).to_le_bytes());
        frame.extend_from_slice(data);
        let hdr = p9::peek_header(&frame).map_err(|_| "gone-header")?;
        Ok(conn.dispatch(ptys, &frame, hdr))
    }
    // A reply: what it is, whose, and the number behind its header (a count, or an error). Nobody
    // is at this connection's end, so what `poll_writes` sends is looked at where it is built, and
    // it stops after each.
    let said = |conn: &Conn| {
        let b = &conn.out_buf;
        (
            b[4],
            u16::from_le_bytes([b[5], b[6]]),
            u32::from_le_bytes([b[7], b[8], b[9], b[10]]),
        )
    };
    let ring = |ptys: &Ptys, n: u32| ptys.slot(n).map_or(0, |p| p.s2m.len());
    for full in [false, true] {
        let mut ptys = Ptys::new();
        let n = ptys.mint().ok_or("gone-mint")? as u32;
        ptys.open_inc(n, true);
        ptys.open_inc(n, false);
        ptys.set_tio(n, 0);
        let mut conn = Conn::new(-1);
        if !conn.fid_set(&mut ptys, SLAVE, make_pts(n, FK_SLAVE)) {
            return Err("gone-fid");
        }
        let i = conn.fid_find(SLAVE).ok_or("gone-find")?;
        conn.fids[i].as_mut().unwrap().opened = true;
        // With a master the same write is taken.
        match write(&mut conn, &mut ptys, 1, b"seen")? {
            Disp::Reply(k) if k > 0 && said(&conn) == (p9::P9_RWRITE, 1, 4) => {}
            _ => return Err("gone-not-with-a-master"),
        }
        if full {
            while ptys.slave_write(n, &[b'y'; 64]) != 0 {}
            match write(&mut conn, &mut ptys, 2, b"parked")? {
                Disp::Deferred if conn.pending_writes.len() == 1 => {}
                _ => return Err("gone-not-parked"),
            }
            let mut d = [0u8; 64];
            if !matches!(ptys.master_read(n, &mut d), RecvOutcome::Data(64)) {
                return Err("gone-room");
            }
            // There is room, but one waits: a later write waits behind it.
            let before = ring(&ptys, n);
            match write(&mut conn, &mut ptys, 3, &[b'z'; 64])? {
                Disp::Deferred if conn.pending_writes.len() == 2 && ring(&ptys, n) == before => {}
                _ => return Err("gone-overtaken"),
            }
            let _ = conn.poll_writes(&mut ptys);
            if conn.pending_writes.len() != 1 || said(&conn) != (p9::P9_RWRITE, 2, 6) {
                return Err("gone-first-parked");
            }
            let _ = conn.poll_writes(&mut ptys);
            if !conn.pending_writes.is_empty() || said(&conn) != (p9::P9_RWRITE, 3, 58) {
                return Err("gone-second-parked");
            }
            // The ring is full again. One more waits, and then there is room but no master.
            match write(&mut conn, &mut ptys, 4, b"left")? {
                Disp::Deferred if conn.pending_writes.len() == 1 => {}
                _ => return Err("gone-left-not-parked"),
            }
            if !matches!(ptys.master_read(n, &mut d), RecvOutcome::Data(64)) {
                return Err("gone-room-again");
            }
        }
        ptys.open_dec(n, true);
        let held = ring(&ptys, n);
        match write(&mut conn, &mut ptys, 5, b"lost")? {
            Disp::Reply(k) if k > 0 && said(&conn) == (p9::P9_RLERROR, 5, p9::E_IO) => {}
            _ => return Err("gone-write-taken"),
        }
        if full {
            let _ = conn.poll_writes(&mut ptys);
            if !conn.pending_writes.is_empty() || said(&conn) != (p9::P9_RLERROR, 4, p9::E_IO) {
                return Err("gone-parked-taken");
            }
        }
        if ring(&ptys, n) != held {
            return Err("gone-ring-grew");
        }
        // Nothing to write is no error.
        match write(&mut conn, &mut ptys, 6, b"")? {
            Disp::Reply(k) if k > 0 && said(&conn) == (p9::P9_RWRITE, 6, 0) => {}
            _ => return Err("gone-empty-write"),
        }
        conn.teardown(&mut ptys);
    }
    Ok(())
}

/// ^D in line mode (PTY-DESIGN 5): a read ends there without it, and on an empty line
/// reads nothing, once; unread, it goes with line mode; raw, it is a key. `n` is
/// canonical with echo, a master open and nothing pending, and is left so.
fn selftest_input_end(ptys: &mut Ptys, n: u32) -> Result<(), &'static str> {
    let mut buf = [0u8; 16];
    let mut read = |ptys: &mut Ptys, len: usize| match ptys.slave_read(n, &mut buf[..len]) {
        RecvOutcome::Data(k) => Some(buf[..k].to_vec()),
        _ => None,
    };
    let typed = |ptys: &mut Ptys, keys: &[u8]| ptys.master_write(n, keys) == keys.len();

    if !typed(ptys, &[CH_EOF]) || ptys.ready_revents(n, POLLIN) != POLLIN {
        return Err("eof-alone-unready");
    }
    if read(ptys, 16).as_deref() != Some(b"") || read(ptys, 16).is_some() {
        return Err("eof-alone-not-once");
    }
    if !typed(ptys, b"ab\x04c\n") || read(ptys, 16).as_deref() != Some(b"ab") {
        return Err("eof-after-text");
    }
    if read(ptys, 16).as_deref() != Some(b"c\n") {
        return Err("eof-next-line");
    }
    // A buffer as long as the text: the end goes with it, and nobody meets it later.
    if !typed(ptys, b"ab\x04") || read(ptys, 2).as_deref() != Some(b"ab") {
        return Err("eof-exact");
    }
    if read(ptys, 2).is_some() {
        return Err("eof-exact-left-an-end");
    }
    if !typed(ptys, b"abc\x04") || read(ptys, 2).as_deref() != Some(b"ab") {
        return Err("eof-short-read");
    }
    if read(ptys, 2).as_deref() != Some(b"c") || read(ptys, 2).is_some() {
        return Err("eof-short-rest");
    }
    let mut echo = [0u8; 16];
    match ptys.master_read(n, &mut echo) {
        RecvOutcome::Data(10) if &echo[..10] == b"abc\r\nababc" => {}
        _ => return Err("eof-echoed"),
    }

    // Unread ends go with line mode; the text stays, and a raw ^D is a key.
    if !typed(ptys, b"x\n\x04ab\x04\x04cd") || ptys.ctl_apply(n, b"-icanon -echo").is_err() {
        return Err("eof-flip");
    }
    if read(ptys, 16).as_deref() != Some(b"x\nabcd") || read(ptys, 16).is_some() {
        return Err("eof-outlived-line-mode");
    }
    if !typed(ptys, &[CH_EOF]) || read(ptys, 16).as_deref() != Some(&[CH_EOF][..]) {
        return Err("eof-raw-key");
    }
    if ptys.ctl_apply(n, b"+icanon").is_err() || !typed(ptys, &[CH_EOF]) {
        return Err("eof-alone-flip");
    }
    if ptys.ctl_apply(n, b"-icanon").is_err() || ptys.ready_revents(n, POLLIN) != 0 {
        return Err("eof-alone-outlived-line-mode");
    }

    // One that does not fit is refused with its line, as a newline is.
    let fill = alloc::vec![b'.'; RING_CAP];
    if !typed(ptys, &fill) || ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("eof-fill");
    }
    if ptys.master_write(n, b"ab\x04") != 2 {
        return Err("eof-not-refused");
    }
    let mut sink = alloc::vec![0u8; RING_CAP];
    if !matches!(ptys.slave_read(n, &mut sink), RecvOutcome::Data(RING_CAP)) {
        return Err("eof-drain");
    }
    if !typed(ptys, &[CH_EOF]) || read(ptys, 16).as_deref() != Some(b"ab") {
        return Err("eof-refused-line");
    }

    // One that waits with its writer goes with line mode too, also behind a newline that
    // did not fit; what the writer sends after it is raw, and a ^D there is a key.
    if !typed(ptys, b"-") || ptys.ctl_apply(n, b"-icanon").is_err() {
        return Err("eof-held-start");
    }
    let fill = alloc::vec![b'.'; RING_CAP - 1];
    if !typed(ptys, &fill) || ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("eof-held-fill");
    }
    if ptys.master_write(n, b"\n\x04") != 0 || ptys.ctl_apply(n, b"-icanon").is_err() {
        return Err("eof-held-not-refused");
    }
    if !matches!(ptys.slave_read(n, &mut sink), RecvOutcome::Data(RING_CAP)) {
        return Err("eof-held-drain");
    }
    if !typed(ptys, b"\n\x04k\x04") || read(ptys, 16).as_deref() != Some(b"\nk\x04") {
        return Err("eof-held-outlived-line-mode");
    }
    if !typed(ptys, b"\n\x04") || read(ptys, 16).as_deref() != Some(b"\n\x04") {
        return Err("eof-held-eats-the-next");
    }
    // A writer that has dropped what was refused sends other bytes: its ^D is a key.
    if !typed(ptys, &fill) || !typed(ptys, b".") || ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("eof-dropped-fill");
    }
    if ptys.master_write(n, b"\n\x04") != 0 || ptys.ctl_apply(n, b"-icanon").is_err() {
        return Err("eof-dropped-not-refused");
    }
    if !matches!(ptys.slave_read(n, &mut sink), RecvOutcome::Data(RING_CAP)) {
        return Err("eof-dropped-drain");
    }
    if !typed(ptys, b"l\x04") || read(ptys, 16).as_deref() != Some(b"l\x04") {
        return Err("eof-dropped-eats-a-key");
    }
    // One that waits with its writer over a raw prompt does not end the next job's input.
    if !typed(ptys, &fill) || !typed(ptys, b".") || ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("eof-next-fill");
    }
    if ptys.master_write(n, b"\n\x04") != 0
        || ptys.ctl_apply(n, b"-icanon").is_err()
        || ptys.ctl_apply(n, b"+icanon").is_err()
        || ptys.master_write(n, b"\n\x04\x04") != 0
    {
        return Err("eof-next-not-refused");
    }
    if !matches!(ptys.slave_read(n, &mut sink), RecvOutcome::Data(RING_CAP)) {
        return Err("eof-next-drain");
    }
    if !typed(ptys, b"\n\x04\x04z\n") || read(ptys, 16).as_deref() != Some(b"\n") {
        return Err("eof-next-line");
    }
    // The second ^D was typed at the second job, and that one ends its input: once.
    if read(ptys, 16).as_deref() != Some(b"") || read(ptys, 16).as_deref() != Some(b"z\n") {
        return Err("eof-next-not-its-own");
    }
    if ptys.ctl_apply(n, b"-icanon").is_err() {
        return Err("eof-next-raw");
    }
    // One that raw mode refused is a key when it is offered again, whatever was between.
    if !typed(ptys, &fill)
        || !typed(ptys, b".")
        || ptys.master_write(n, &[CH_EOF]) != 0
        || ptys.ctl_apply(n, b"+icanon").is_err()
        || ptys.ctl_apply(n, b"-icanon").is_err()
    {
        return Err("eof-raw-not-refused");
    }
    if !matches!(ptys.slave_read(n, &mut sink), RecvOutcome::Data(RING_CAP)) {
        return Err("eof-raw-drain");
    }
    if !typed(ptys, &[CH_EOF]) || read(ptys, 16).as_deref() != Some(&[CH_EOF][..]) {
        return Err("eof-raw-refused-is-gone");
    }
    // A long offer, with a ^D in the part that every writer keeps and one behind it, both
    // refused by a line mode that ends. The writer offers all of it again, or it has cut it
    // to what it keeps, or it has dropped it and sends as much that is new.
    let mut long = alloc::vec![b'l'; Refused::CUT + 100];
    long[0] = b'\n';
    long[7] = CH_EOF;
    long[Refused::CUT + 99] = CH_EOF;
    let mut new = long.clone();
    new[6] = b'n';
    for (offer, keys, why) in [
        (&long[..], 0, "eof-long-outlived-line-mode"),
        (&long[..Refused::CUT], 0, "eof-cut-outlived-line-mode"),
        (&new[..], 2, "eof-long-eats-a-key"),
        (&new[..Refused::CUT], 1, "eof-cut-eats-a-key"),
    ] {
        if !typed(ptys, &fill) || !typed(ptys, b".") || ptys.ctl_apply(n, b"+icanon").is_err() {
            return Err("eof-long-fill");
        }
        if ptys.master_write(n, &long) != 0 || ptys.ctl_apply(n, b"-icanon").is_err() {
            return Err("eof-long-not-refused");
        }
        let (mut at, mut read_keys) = (0, 0);
        loop {
            // The full ring of dots first, then what is taken of the offer.
            let got = match ptys.slave_read(n, &mut sink) {
                RecvOutcome::Data(got) => got,
                _ => return Err("eof-long-drain"),
            };
            read_keys += sink[..got].iter().filter(|&&b| b == CH_EOF).count();
            if at == offer.len() {
                break;
            }
            at += ptys.master_write(n, &offer[at..]);
        }
        if read_keys != keys {
            return Err(why);
        }
    }
    if ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("eof-held-restore");
    }
    if ptys.ctl_apply(n, b"+echo").is_err() {
        return Err("eof-restore");
    }
    match ptys.master_read(n, &mut echo) {
        RecvOutcome::Data(7) if &echo[..7] == b"x\r\nabcd" => Ok(()),
        _ => Err("eof-echo-left"),
    }
}

pub fn selftest() -> Result<(), &'static str> {
    selftest_fid_capacity()?;
    selftest_pending_capacity()?;
    selftest_marks()?;
    selftest_gone_master()?;
    let mut ptys = Ptys::new();
    let n = ptys.mint().ok_or("mint")? as u32;
    // Simulate both ends open (a real pts opens the master via clone + the slave
    // via /pts/<n>).
    ptys.open_inc(n, true); // master open
    ptys.open_inc(n, false); // slave open

    // ---- The RAW battery (tio = 0: the 2a ring semantics, byte-transparent).
    ptys.set_tio(n, 0);

    // Empty + both open -> WouldBlock, not EOF.
    let mut buf = [0u8; 16];
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("empty-slave-not-wouldblock"),
    }

    // master -> slave.
    if ptys.master_write(n, b"hi") != 2 {
        return Err("master-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"hi" => {}
        _ => return Err("slave-read"),
    }
    // Drained.
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("slave-drained-not-wouldblock"),
    }

    // slave -> master (the other direction).
    if ptys.slave_write(n, b"yo") != 2 {
        return Err("slave-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"yo" => {}
        _ => return Err("master-read"),
    }

    // FIFO order across two writes.
    let _ = ptys.master_write(n, b"AB");
    let _ = ptys.master_write(n, b"CD");
    let mut one = [0u8; 1];
    for &expect in b"ABCD" {
        match ptys.slave_read(n, &mut one) {
            RecvOutcome::Data(1) if one[0] == expect => {}
            _ => return Err("fifo-order"),
        }
    }

    // Raw + no-echo transparency: signal chars + CR are DATA with tio = 0.
    if ptys.master_write(n, &[CH_INTR, CH_CR]) != 2 {
        return Err("raw-transparent-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if buf[0] == CH_INTR && buf[1] == CH_CR => {}
        _ => return Err("raw-transparent-read"),
    }
    if ptys.take_sigs(n) != 0 {
        return Err("raw-no-sigs");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {} // no echo staged with ECHO clear
        _ => return Err("raw-no-echo"),
    }

    // ---- The COOKED battery (PTY-2b: the ldisc truth table vs the cons.c
    // reference). Nothing is pending here (the raw battery drained), so this
    // raw->canonical set_tio touches no assembly (a mode write delivers on
    // ICANON-clear and otherwise leaves the line alone).
    ptys.set_tio(n, TIO_DEFAULT);

    // (1) ICRNL + ICANON flush + ECHO + ONLCR in one stroke: "hi\r" -> the CR
    // folds to NL -> the line flushes WITH its newline -> slave "hi\n"; the
    // echo is "hi" + NL-> "\r\n" (echo rides the output transform).
    if ptys.master_write(n, b"hi\r") != 3 {
        return Err("cooked-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"hi\n" => {}
        _ => return Err("cooked-icrnl-flush"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(4) if &buf[..4] == b"hi\r\n" => {}
        _ => return Err("cooked-echo-onlcr"),
    }

    // (2) Assembly holds until NL: no flush -> the slave sees nothing yet.
    if ptys.master_write(n, b"ab") != 2 {
        return Err("assembly-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("assembly-no-flush"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"ab" => {} // the echo IS immediate
        _ => return Err("assembly-echo"),
    }

    // (3) Erase: DEL pops the 'b'; the echo is "\b \b"; the flushed line is "ac\n".
    if ptys.master_write(n, &[CH_DEL]) != 1 {
        return Err("erase-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(3) if buf[0] == CH_BS && buf[1] == b' ' && buf[2] == CH_BS => {}
        _ => return Err("erase-echo"),
    }
    if ptys.master_write(n, b"c\n") != 2 {
        return Err("erase-refill");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"ac\n" => {}
        _ => return Err("erase-flush"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"c\r\n" => {}
        _ => return Err("erase-refill-echo"),
    }

    // (3b) A letter of two bytes and one of three go with one erase each, by one column.
    if ptys.master_write(n, "a\u{11b}\u{20ac}".as_bytes()) != 6 {
        return Err("letter-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(6) if &buf[..6] == "a\u{11b}\u{20ac}".as_bytes() => {}
        _ => return Err("letter-echo"),
    }
    if ptys.master_write(n, &[CH_DEL, CH_BS]) != 2 {
        return Err("letter-erase-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(6) if &buf[..6] == b"\x08 \x08\x08 \x08" => {}
        _ => return Err("letter-erase-echo"),
    }
    if ptys.master_write(n, b"\n") != 1 {
        return Err("letter-flush-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"a\n" => {}
        _ => return Err("letter-erase-flush"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"\r\n" => {}
        _ => return Err("letter-flush-echo"),
    }

    // (4) Erase on an empty line: a no-op, NOT echoed.
    if ptys.master_write(n, &[CH_DEL]) != 1 {
        return Err("erase-empty-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("erase-empty-no-echo"),
    }

    // (5) ISIG: the VINTR/VQUIT/VSUSP trio raises + CONSUMES -- never a byte
    // toward the slave, never an echo (SignalXorByte). The set holds all three.
    if ptys.master_write(n, &[CH_INTR, CH_QUIT, CH_SUSP]) != 3 {
        return Err("isig-write");
    }
    let want = sig_class_bit(T_TTY_SIG_INT)
        | sig_class_bit(T_TTY_SIG_QUIT)
        | sig_class_bit(T_TTY_SIG_TSTP);
    if ptys.take_sigs(n) != want {
        return Err("isig-classes");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("isig-not-a-byte"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("isig-not-echoed"),
    }

    // (5b) F2: a DISTINCT class overflowing behind a same-class run is NOT
    // lost (the set dedups repeats + never overflows). 8x INT then 1x QUIT:
    // the set carries BOTH.
    let mut burst = alloc::vec![CH_INTR; 8];
    burst.push(CH_QUIT);
    if ptys.master_write(n, &burst) != 9 {
        return Err("isig-overflow-write");
    }
    if ptys.take_sigs(n) != (sig_class_bit(T_TTY_SIG_INT) | sig_class_bit(T_TTY_SIG_QUIT)) {
        return Err("isig-overflow-distinct-class-lost");
    }

    // (6) ECHO off: the typed line still cooks toward the slave; NOTHING --
    // data echo or erase echo -- reaches the master (the hard no-leak
    // guarantee, the password mask).
    ptys.set_tio(n, TIO_DEFAULT & !TIO_ECHO);
    if ptys.master_write(n, b"pw") != 2 || ptys.master_write(n, &[CH_DEL]) != 1 {
        return Err("echo-off-write");
    }
    if ptys.master_write(n, b"x\n") != 2 {
        return Err("echo-off-nl");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"px\n" => {}
        _ => return Err("echo-off-cooks"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("echo-off-no-leak"),
    }

    // (7) Raw + ISIG (the boot-console-style mode): bytes flow transparently,
    // the signal chars still cook.
    ptys.set_tio(n, TIO_ISIG);
    if ptys.master_write(n, &[b'k', CH_INTR]) != 2 {
        return Err("raw-isig-write");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(1) if buf[0] == b'k' => {}
        _ => return Err("raw-isig-data"),
    }
    if ptys.take_sigs(n) != sig_class_bit(T_TTY_SIG_INT) {
        return Err("raw-isig-class");
    }

    // (8) Output ONLCR: the slave's "a\nb" reaches the master as "a\r\nb".
    ptys.set_tio(n, TIO_DEFAULT);
    if ptys.slave_write(n, b"a\nb") != 3 {
        return Err("onlcr-write");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(4) if &buf[..4] == b"a\r\nb" => {}
        _ => return Err("onlcr-read"),
    }

    // (9) Line-overflow: the byte past LINE_MAX drops un-echoed; NL still
    // flushes the assembled LINE_MAX + the newline.
    {
        let fill = alloc::vec![b'A'; LINE_MAX];
        if ptys.master_write(n, &fill) != LINE_MAX {
            return Err("overflow-fill");
        }
        let mut sink = alloc::vec![0u8; LINE_MAX + 8];
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::Data(k2) if k2 == LINE_MAX => {} // the fill echoed
            _ => return Err("overflow-fill-echo"),
        }
        if ptys.master_write(n, b"B") != 1 {
            return Err("overflow-byte"); // consumed...
        }
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::WouldBlock => {} // ...but dropped: NOT echoed
            _ => return Err("overflow-not-echoed"),
        }
        if ptys.master_write(n, b"\n") != 1 {
            return Err("overflow-nl");
        }
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(k2)
                if k2 == LINE_MAX + 1
                    && sink[LINE_MAX - 1] == b'A'
                    && sink[LINE_MAX] == b'\n' => {}
            _ => return Err("overflow-flush"),
        }
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"\r\n" => {} // the NL echo
            _ => return Err("overflow-nl-echo"),
        }

        // #95: the drop this battery step just performed on purpose (the `B`
        // past LINE_MAX) must be COUNTED, and counted at the LINE site -- an
        // instrument that cannot register a drop it is staring at would make a
        // future zero reading meaningless. And it must NOT have reported: the
        // arm gate exists so the selftest's deliberate drop cannot cry wolf, nor
        // spend the one-shot latch that a real drop needs.
        let (dl, de, dm) = ptys.drops(n);
        if dl != 1 {
            return Err("overflow-not-counted");
        }
        if de != 0 || dm != 0 {
            return Err("overflow-miscounted");
        }
        if drop_reported() {
            return Err("overflow-reported-too-early");
        }
    }

    // (10) A canonical read ends at its line; a raw read does not.
    {
        let mut sink = [0u8; 32];
        if ptys.master_write(n, b"one\ntwo\n") != 8 {
            return Err("lines-write");
        }
        let _ = ptys.master_read(n, &mut sink); // their echo
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(4) if &sink[..4] == b"one\n" => {}
            _ => return Err("line-first"),
        }
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(4) if &sink[..4] == b"two\n" => {}
            _ => return Err("line-second"),
        }
        // Shorter than the line: the rest stays for the next read.
        if ptys.master_write(n, b"abc\n") != 4 {
            return Err("line-short-write");
        }
        let _ = ptys.master_read(n, &mut sink);
        match ptys.slave_read(n, &mut sink[..2]) {
            RecvOutcome::Data(2) if &sink[..2] == b"ab" => {}
            _ => return Err("line-short-head"),
        }
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"c\n" => {}
            _ => return Err("line-short-tail"),
        }
        ptys.set_tio(n, TIO_DEFAULT & !TIO_ICANON);
        if ptys.master_write(n, b"a\nb\n") != 4 {
            return Err("raw-lines-write");
        }
        let _ = ptys.master_read(n, &mut sink);
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(4) => {}
            _ => return Err("raw-read-stops-at-a-line"),
        }
        ptys.set_tio(n, TIO_DEFAULT);
    }

    // (11) A control byte in a canonical line echoes as ^X and erases as two
    // columns; a tab stays a tab.
    {
        let mut sink = [0u8; 32];
        if ptys.master_write(n, &[0x1b]) != 1 {
            return Err("caret-write");
        }
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"^[" => {}
            _ => return Err("caret-echo"),
        }
        if ptys.master_write(n, &[CH_DEL]) != 1 {
            return Err("caret-erase-write");
        }
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::Data(6) if &sink[..6] == b"\x08 \x08\x08 \x08" => {}
            _ => return Err("caret-erase-echo"),
        }
        if ptys.master_write(n, b"\t") != 1 {
            return Err("tab-write");
        }
        match ptys.master_read(n, &mut sink) {
            RecvOutcome::Data(1) if sink[0] == b'\t' => {}
            _ => return Err("tab-echo"),
        }
        if ptys.master_write(n, b"\n") != 1 {
            return Err("caret-nl");
        }
        let _ = ptys.master_read(n, &mut sink);
        match ptys.slave_read(n, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"\t\n" => {}
            _ => return Err("caret-line"),
        }
    }

    // (12) A line that does not fit whole is refused whole: nothing moves, nothing
    // echoes, and the writer re-offers the newline once the reader has made room.
    {
        let c = ptys.mint().ok_or("refuse-mint")? as u32;
        ptys.open_inc(c, true);
        ptys.open_inc(c, false);
        let mut sink = alloc::vec![0u8; RING_CAP + 8];
        // Room for four, and the line wants five.
        ptys.set_tio(c, 0);
        if ptys.master_write(c, &alloc::vec![b'.'; RING_CAP - 4]) != RING_CAP - 4 {
            return Err("refuse-fill");
        }
        ptys.set_tio(c, TIO_DEFAULT);
        if ptys.master_write(c, b"abcd\n") != 4 {
            return Err("refuse-short-count");
        }
        match ptys.master_read(c, &mut sink) {
            RecvOutcome::Data(4) if &sink[..4] == b"abcd" => {}
            _ => return Err("refuse-echoed-the-newline"),
        }
        if ptys.master_write(c, b"\n") != 0 || ptys.master_write(c, b"\r") != 0 {
            return Err("refuse-reoffer-consumed");
        }
        match ptys.master_read(c, &mut sink) {
            RecvOutcome::WouldBlock => {}
            _ => return Err("refuse-reoffer-echoed"),
        }
        // Room for exactly the line, and it goes.
        match ptys.slave_read(c, &mut sink[..1]) {
            RecvOutcome::Data(1) => {}
            _ => return Err("refuse-make-room"),
        }
        if ptys.master_write(c, b"\r") != 1 {
            return Err("refuse-exact-fit");
        }
        match ptys.master_read(c, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"\r\n" => {}
            _ => return Err("refuse-newline-echo"),
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP && &sink[k - 5..k] == b"abcd\n" => {}
            _ => return Err("refuse-line-not-whole"),
        }
        // The longest line fits an empty ring, so no line waits for ever.
        if ptys.master_write(c, &alloc::vec![b'L'; LINE_MAX]) != LINE_MAX {
            return Err("refuse-longest-line");
        }
        let _ = ptys.master_read(c, &mut sink);
        if ptys.master_write(c, b"\n") != 1 {
            return Err("refuse-longest-line-newline");
        }
        let _ = ptys.master_read(c, &mut sink);
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP && sink[k - 1] == b'\n' => {}
            _ => return Err("refuse-longest-line-read"),
        }
        // A reader that never comes does not hold ^C up: it discards the held line.
        ptys.set_tio(c, 0);
        if ptys.master_write(c, &alloc::vec![b'.'; RING_CAP]) != RING_CAP {
            return Err("refuse-fill2");
        }
        ptys.set_tio(c, TIO_DEFAULT);
        if ptys.master_write(c, b"zz\n") != 2 {
            return Err("refuse-held-line");
        }
        if ptys.master_write(c, &[CH_INTR]) != 1 || ptys.take_sigs(c) != sig_class_bit(T_TTY_SIG_INT) {
            return Err("refuse-intr");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP => {}
            _ => return Err("refuse-drain2"),
        }
        if ptys.master_write(c, b"\n") != 1 {
            return Err("refuse-empty-line");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(1) if sink[0] == b'\n' => {}
            _ => return Err("refuse-intr-kept-the-line"),
        }
        // A signal byte behind the refused newline, in the same write, is not held up.
        // It discards the line and what came between, and what follows it cooks.
        let _ = ptys.master_read(c, &mut sink);
        ptys.set_tio(c, 0);
        if ptys.master_write(c, &alloc::vec![b'.'; RING_CAP]) != RING_CAP {
            return Err("refuse-fill3");
        }
        ptys.set_tio(c, TIO_DEFAULT);
        if ptys.master_write(c, b"x\n") != 1 {
            return Err("refuse-behind-control");
        }
        if ptys.master_write(c, &[b'\n', CH_INTR]) != 2
            || ptys.take_sigs(c) != sig_class_bit(T_TTY_SIG_INT)
        {
            return Err("refuse-signal-last");
        }
        if ptys.master_write(c, b"x\n") != 1 {
            return Err("refuse-behind-control2");
        }
        if ptys.master_write(c, &[b'\n', b'w', CH_INTR, b'y']) != 4
            || ptys.take_sigs(c) != sig_class_bit(T_TTY_SIG_INT)
        {
            return Err("refuse-signal-held-up");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP => {}
            _ => return Err("refuse-drain3"),
        }
        if ptys.master_write(c, b"\n") != 1 {
            return Err("refuse-after-signal");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(2) if &sink[..2] == b"y\n" => {}
            _ => return Err("refuse-signal-kept-the-line"),
        }
        // Behind a raw byte the ring cannot take, a signal waits its turn: counting past
        // that byte would leave a hole in the stream. Alone, it goes.
        let _ = ptys.master_read(c, &mut sink);
        ptys.set_tio(c, TIO_ISIG);
        if ptys.master_write(c, &alloc::vec![b'.'; RING_CAP]) != RING_CAP {
            return Err("refuse-fill4");
        }
        if ptys.master_write(c, &[b'q', CH_INTR]) != 0 || ptys.take_sigs(c) != 0 {
            return Err("raw-signal-past-a-held-byte");
        }
        if ptys.master_write(c, &[CH_INTR]) != 1 || ptys.take_sigs(c) != sig_class_bit(T_TTY_SIG_INT) {
            return Err("raw-signal-alone-held-up");
        }
        match ptys.slave_read(c, &mut sink[..1]) {
            RecvOutcome::Data(1) => {}
            _ => return Err("raw-make-room"),
        }
        // Room for one: the byte and the signal behind it go, and the count stops at the next.
        if ptys.master_write(c, &[b'q', CH_INTR, b'r']) != 2
            || ptys.take_sigs(c) != sig_class_bit(T_TTY_SIG_INT)
        {
            return Err("raw-count-at-the-held-byte");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP && sink[k - 1] == b'q' => {}
            _ => return Err("raw-drain"),
        }
        if ptys.master_write(c, b"r") != 1 {
            return Err("raw-reoffer");
        }
        match ptys.slave_read(c, &mut sink) {
            RecvOutcome::Data(1) if sink[0] == b'r' => {}
            _ => return Err("raw-hole-in-the-stream"),
        }
        ptys.set_tio(c, TIO_DEFAULT);
        if ptys.drops(c) != (0, 0, 0) {
            return Err("refuse-counted-as-a-drop");
        }
        // An echo goes whole or not at all, and a lost echo spends no report.
        if ptys.slave_write(c, &alloc::vec![b'.'; RING_CAP - 1]) != RING_CAP - 1 {
            return Err("echo-fill");
        }
        DROP_REPORT_ARMED.store(true, Ordering::Relaxed);
        let caret_taken = ptys.master_write(c, &[0x1b]);
        let erase_taken = ptys.master_write(c, &[CH_DEL]);
        DROP_REPORT_ARMED.store(false, Ordering::Relaxed);
        if caret_taken != 1 || erase_taken != 1 {
            return Err("echo-full-consumed");
        }
        if drop_reported() {
            return Err("echo-spent-the-report");
        }
        if ptys.drops(c) != (0, 8, 0) {
            return Err("echo-unit-count");
        }
        match ptys.master_read(c, &mut sink) {
            RecvOutcome::Data(k) if k == RING_CAP - 1 => {}
            _ => return Err("echo-unit-torn"),
        }
        let _ = ptys.open_dec(c, true);
        let _ = ptys.open_dec(c, false);
        ptys.ref_path(make_pts(c, FK_SLAVE));
        if ptys.unref_path(make_pts(c, FK_SLAVE)) != Some(0) {
            return Err("refuse-free");
        }
    }

    // ---- The ctl battery (PTY-2c: the per-pts termios grammar + winsize).
    ptys.set_tio(n, TIO_DEFAULT);

    // (a) The render format (fresh winsize is 0x0 until set).
    let mut cbuf = [0u8; CTL_RENDER_MAX];
    let l = ptys.ctl_render(n, &mut cbuf);
    if &cbuf[..l] != b"+icanon +echo +isig +icrnl +onlcr winsize 0 0\n" {
        return Err("ctl-render");
    }

    // (b) Atomic reject: one malformed token rejects the WHOLE write (mode
    // unchanged -- the tcsetattr-atomic posture).
    if ptys.ctl_apply(n, b"-echo").is_err() {
        return Err("ctl-apply-simple");
    }
    if ptys.ctl_apply(n, b"+echo +bogus").is_ok() {
        return Err("ctl-atomic-accepted");
    }
    let l = ptys.ctl_render(n, &mut cbuf);
    if !cbuf[..l].starts_with(b"+icanon -echo") {
        return Err("ctl-atomic-mutated"); // the valid +echo must NOT have applied
    }
    if ptys.ctl_apply(n, b"+echo").is_err() {
        return Err("ctl-reapply");
    }

    // (c) winsize: raise iff CHANGED (the Linux TIOCSWINSZ behavior); band +
    // arity + shape rejects.
    match ptys.ctl_apply(n, b"winsize 132 43") {
        Ok(true) => {}
        _ => return Err("winsize-set"),
    }
    match ptys.ctl_apply(n, b"winsize 132 43") {
        Ok(false) => {}
        _ => return Err("winsize-same-no-winch"),
    }
    let l = ptys.ctl_render(n, &mut cbuf);
    if !cbuf[..l].ends_with(b"winsize 132 43\n") {
        return Err("winsize-render");
    }
    if ptys.ctl_apply(n, b"winsize 1").is_ok()
        || ptys.ctl_apply(n, b"winsize 70000 1").is_ok()
        || ptys.ctl_apply(n, b"winsize x 1").is_ok()
    {
        return Err("winsize-reject");
    }

    // (d) Mixed flag + winsize in one atomic write.
    match ptys.ctl_apply(n, b"-onlcr winsize 80 24") {
        Ok(true) => {}
        _ => return Err("ctl-mixed"),
    }
    let l = ptys.ctl_render(n, &mut cbuf);
    if &cbuf[..l] != b"+icanon +echo +isig +icrnl -onlcr winsize 80 24\n" {
        return Err("ctl-mixed-render");
    }
    if ptys.ctl_apply(n, b"+onlcr").is_err() {
        return Err("ctl-restore");
    }

    // (e) A mode write DELIVERS the pending line, never discards it (PTY-DESIGN
    // "Mode writes deliver, never discard"; the TCSAFLUSH posture this leg
    // used to pin dropped the head of a type-ahead line -- LS-CI pty-4).
    // (e1) canonical->canonical (+echo, ICANON untouched) leaves "zz" assembled:
    // the following NL flushes "zz\n", not an empty line.
    if ptys.master_write(n, b"zz") != 2 {
        return Err("modeflush-type");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) => {} // drain the "zz" echo
        _ => return Err("modeflush-echo"),
    }
    if ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("modeflush-apply-canon");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {} // still assembling: NOTHING delivered yet
        _ => return Err("modeflush-canon-leaked"),
    }
    if ptys.master_write(n, b"\n") != 1 {
        return Err("modeflush-nl");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"zz\n" => {} // the WHOLE line
        _ => return Err("modeflush-canon-kept"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"\r\n" => {}
        _ => return Err("modeflush-nl-echo"),
    }
    // (e2) canonical->raw (-icanon) DELIVERS the pending "yy" to the slave at
    // once, as raw bytes, no newline appended -- the type-ahead case: the head
    // of the next line, typed while the previous job's cooked mode was still
    // on, reaches the raw editor instead of vanishing.
    if ptys.master_write(n, b"yy") != 2 {
        return Err("modeflush-type2");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) => {} // drain the "yy" echo
        _ => return Err("modeflush-echo2"),
    }
    let (_, _, dm0) = ptys.drops(n);
    if ptys.ctl_apply(n, b"-icanon").is_err() {
        return Err("modeflush-apply-raw");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"yy" => {} // delivered, no NL
        _ => return Err("modeflush-raw-delivered"),
    }
    let (_, _, dm1) = ptys.drops(n);
    if dm1 != dm0 {
        return Err("modeflush-counted-a-drop"); // it fit; nothing was lost
    }
    // ...and the next raw byte follows in order, after the delivered fragment.
    if ptys.master_write(n, b"q") != 1 {
        return Err("modeflush-raw-type");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(1) if buf[0] == b'q' => {}
        _ => return Err("modeflush-raw-order"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(1) if buf[0] == b'q' => {} // raw echo of q
        _ => return Err("modeflush-raw-echo"),
    }
    // (e3) raw->canonical (+icanon) has nothing pending: nothing is delivered
    // and nothing prepends the next line -- the LS-8b F1 hazard, closed by
    // delivery rather than by discard: type "cd\n" and get exactly "cd\n".
    if ptys.ctl_apply(n, b"+icanon").is_err() {
        return Err("modeflush-apply-canon2");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::WouldBlock => {}
        _ => return Err("modeflush-canon2-leaked"),
    }
    if ptys.master_write(n, b"cd\n") != 3 {
        return Err("modeflush-type3");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"cd\n" => {} // no stranded prefix
        _ => return Err("modeflush-no-prepend"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(4) if &buf[..4] == b"cd\r\n" => {}
        _ => return Err("modeflush-echo3"),
    }

    // (e4) An ISIG character DISCARDS the pending canonical line (PTY-DESIGN,
    // the ccb597b8 round's F5, operator-voted): a committed "x\n" (unread, in
    // m2s), then "ab" (pending, in line[]), then VINTR, then "cd\n" -> the
    // slave reads exactly "x\ncd\n" (the COMMITTED line survived, the pending
    // "ab" did not); the INT class was raised; the ^C itself was neither
    // delivered nor echoed (SignalXorByte); the two earlier echoes are still
    // sitting unread in s2m afterwards (s2m is NOT flushed -- the d3a11c8e
    // round's F5: without the committed line and the unread echo, an
    // over-broad discard that also cleared m2s/s2m passed this leg); no drop
    // counter moved (a disposition, not a loss). Then the CONTROL one variable
    // away (-isig): the same 0x03 is a data byte, buffered, echoed and
    // delivered -- "ab\x03cd\n" -- so the discard is gated on ISIG-consumption,
    // not on the byte value.
    if ptys.ctl_apply(n, b"+isig +icanon").is_err() {
        return Err("isigflush-apply");
    }
    let _ = ptys.take_sigs(n); // clear any class collected by earlier legs
    if ptys.master_write(n, b"x\n") != 2 {
        return Err("isigflush-commit"); // "x\n" committed into m2s, echo "x\r\n" left in s2m
    }
    if ptys.master_write(n, b"ab") != 2 {
        return Err("isigflush-type"); // "ab" pending in line[], echo "ab" left in s2m
    }
    let (dl0, de0, dm0) = ptys.drops(n);
    if ptys.master_write(n, &[CH_INTR]) != 1 {
        return Err("isigflush-intr");
    }
    if ptys.take_sigs(n) & sig_class_bit(T_TTY_SIG_INT) == 0 {
        return Err("isigflush-not-raised");
    }
    match ptys.master_read(n, &mut buf) {
        // The two earlier echoes, intact and in order; NOTHING for the ^C.
        RecvOutcome::Data(5) if &buf[..5] == b"x\r\nab" => {}
        _ => return Err("isigflush-s2m-flushed-or-intr-echoed"),
    }
    if ptys.master_write(n, b"cd\n") != 3 {
        return Err("isigflush-type2");
    }
    // The committed line survived the discard; the pending "ab" did not.
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"x\n" => {}
        _ => return Err("isigflush-m2s-flushed"),
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(3) if &buf[..3] == b"cd\n" => {}
        _ => return Err("isigflush-not-discarded"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(4) if &buf[..4] == b"cd\r\n" => {}
        _ => return Err("isigflush-echo2"),
    }
    if ptys.drops(n) != (dl0, de0, dm0) {
        return Err("isigflush-counted"); // a disposition, never a drop
    }
    // The control: ISIG clear, same bytes, nothing lost.
    if ptys.ctl_apply(n, b"-isig").is_err() {
        return Err("isigflush-ctl-apply");
    }
    if ptys.master_write(n, b"ab") != 2 {
        return Err("isigflush-ctl-type");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) => {}
        _ => return Err("isigflush-ctl-echo"),
    }
    if ptys.master_write(n, &[CH_INTR]) != 1 {
        return Err("isigflush-ctl-byte");
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"^C" => {} // echoed as any control byte
        _ => return Err("isigflush-ctl-byte-echo"),
    }
    if ptys.master_write(n, b"cd\n") != 3 {
        return Err("isigflush-ctl-type2");
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(6) if &buf[..6] == b"ab\x03cd\n" => {} // kept, in order
        _ => return Err("isigflush-ctl-kept"),
    }
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Data(4) => {}
        _ => return Err("isigflush-ctl-echo2"),
    }
    if ptys.ctl_apply(n, b"+isig").is_err() {
        return Err("isigflush-restore");
    }

    selftest_input_end(&mut ptys, n)?;

    // (f) The walk grammar: "<n>ctl" resolves while live; degenerate shapes do
    // not ("ctl" bare, a leading-zero prefix, a suffix mismatch).
    if ptys.walk_child(P_ROOT, b"0ctl") != Some(make_pts(n, FK_CTL)) {
        return Err("walk-ctl"); // n == 0: the fresh-table first mint
    }
    if ptys.walk_child(P_ROOT, b"ctl").is_some()
        || ptys.walk_child(P_ROOT, b"00ctl").is_some()
        || ptys.walk_child(P_ROOT, b"0ctlx").is_some()
    {
        return Err("walk-ctl-degenerate");
    }

    // ---- Back-pressure on a SECOND fresh pts (its own rings; freed after):
    // a write past RING_CAP is a SHORT push, never a drop.
    {
        let b = ptys.mint().ok_or("mint2")? as u32;
        // The slave_opened_once latch (PTY-2e): a master read BEFORE any slave
        // open PARKS (WouldBlock), never EOF -- the emulator's read for the
        // child's first output must not race the child's slave open.
        match ptys.master_read(b, &mut buf) {
            RecvOutcome::WouldBlock => {}
            _ => return Err("master-read-before-slave-not-park"),
        }
        let big = alloc::vec![0x5au8; RING_CAP + 100];
        if ptys.slave_write(b, &big) != RING_CAP {
            return Err("backpressure-short-push");
        }
        ptys.ref_path(make_pts(b, FK_SLAVE));
        if ptys.unref_path(make_pts(b, FK_SLAVE)) != Some(0) {
            return Err("backpressure-free");
        }
    }

    // ---- The mode-flush drop site, DRIVEN (the ccb597b8 round, F1/F2), on a
    // third fresh pts: a canonical->raw ctl write delivering into a FULL m2s
    // is a real drop, counted under drop_modeflush and under nothing else,
    // and the report gate holds (the selftest is not armed). Without this
    // the site's counter had only a negative -- an instrument that cannot be
    // shown to fire makes a later zero meaningless (the #95 rule).
    {
        let c = ptys.mint().ok_or("mint3")? as u32;
        ptys.open_inc(c, true); // master open: an empty m2s reads WouldBlock, not Eof
        ptys.set_tio(c, 0); // raw, no echo
        let fill = alloc::vec![0x5bu8; RING_CAP + 8];
        // Raw into an empty m2s: back-pressure at RING_CAP -- the ring is now
        // exactly full and nothing was dropped.
        if ptys.master_write(c, &fill) != RING_CAP {
            return Err("modeflush-fill");
        }
        ptys.set_tio(c, TIO_ICANON); // raw->canonical: nothing pending
        if ptys.master_write(c, b"yy") != 2 {
            return Err("modeflush-full-type"); // assembled in line[], not in the ring
        }
        let (dl0, de0, dm0) = ptys.drops(c);
        ptys.set_tio(c, 0); // canonical->raw: deliver "yy" into a full ring
        let (dl1, de1, dm1) = ptys.drops(c);
        if dm1 != dm0 + 2 {
            return Err("modeflush-drop-not-counted");
        }
        if dl1 != dl0 || de1 != de0 {
            return Err("modeflush-drop-miscounted");
        }
        if drop_reported() {
            return Err("modeflush-drop-reported-too-early");
        }
        // The ring held exactly the filler: RING_CAP bytes, then WouldBlock --
        // no delivered byte overwrote anything, none is stranded.
        let mut dbuf = alloc::vec![0u8; 512];
        let mut drained = 0usize;
        loop {
            match ptys.slave_read(c, &mut dbuf) {
                RecvOutcome::Data(k) => drained += k,
                RecvOutcome::WouldBlock => break,
                RecvOutcome::Eof => return Err("modeflush-drain-eof"),
            }
        }
        if drained != RING_CAP {
            return Err("modeflush-drain-count");
        }
        let _ = ptys.open_dec(c, true);
        ptys.ref_path(make_pts(c, FK_SLAVE));
        if ptys.unref_path(make_pts(c, FK_SLAVE)) != Some(0) {
            return Err("modeflush-free");
        }
    }

    // ---- The teardown tail (PTY-2d; raw so writes are transparent).
    ptys.set_tio(n, 0);

    // Queued bytes SURVIVE the master close: drain-then-EOF (pty.tla
    // TeardownDrainsThenEof) -- the slave reads the queued bytes, THEN Eof.
    // The close is the LAST-master edge (the HUP raise point).
    if ptys.master_write(n, b"XY") != 2 {
        return Err("teardown-queue");
    }
    if !ptys.open_dec(n, true) {
        return Err("hup-edge"); // n_master 1 -> 0 MUST report the edge
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Data(2) if &buf[..2] == b"XY" => {}
        _ => return Err("teardown-drain-first"),
    }
    match ptys.slave_read(n, &mut buf) {
        RecvOutcome::Eof => {}
        _ => return Err("master-close-not-eof"),
    }

    // The edge fires at most once (a saturated re-dec is not an edge), and a
    // slave close is NEVER a hup edge.
    if ptys.open_dec(n, true) {
        return Err("hup-double-edge");
    }
    if ptys.open_dec(n, false) {
        return Err("slave-close-not-hup");
    }
    // Symmetry: with the slave closed, the master's (empty) drain is EOF too.
    match ptys.master_read(n, &mut buf) {
        RecvOutcome::Eof => {}
        _ => return Err("slave-close-not-eof"),
    }

    // The last binding drop frees the slot (refs discipline).
    ptys.ref_path(make_pts(n, FK_SLAVE)); // simulate one bound fid
    let freed = ptys.unref_path(make_pts(n, FK_SLAVE));
    if freed != Some(0) {
        return Err("free-on-last-unref");
    }
    if ptys.live(n) {
        return Err("slot-not-freed");
    }

    // ---- The poll-readiness battery (item 10; ready_revents = read_ready +
    // request-masking + the always-reported POLLHUP, non-consuming). A fresh
    // raw pts so the accumulated state above cannot color it.
    {
        let r = ptys.mint().ok_or("ready-mint")? as u32;
        ptys.open_inc(r, true); // master open (n_master 0 -> 1)
        ptys.open_inc(r, false); // slave open
        ptys.set_tio(r, 0); // raw: a byte lands in m2s without cooking

        // Empty + both open: a POLLIN poller sees no POLLIN (it would park).
        if ptys.ready_revents(r, POLLIN) & POLLIN != 0 {
            return Err("ready-empty-pollin-set");
        }
        // A master write makes the slave readable -> POLLIN.
        if ptys.master_write(r, b"x") != 1 {
            return Err("ready-mw");
        }
        if ptys.ready_revents(r, POLLIN) & POLLIN == 0 {
            return Err("ready-data-pollin-clear");
        }
        // POLLIN is masked to the request: a POLLOUT-only poll never reports it.
        if ptys.ready_revents(r, POLLOUT) & POLLIN != 0 {
            return Err("ready-pollin-not-masked");
        }
        // Drain -> POLLIN clears (level-triggered; a re-poll re-parks).
        let mut d = [0u8; 8];
        match ptys.slave_read(r, &mut d) {
            RecvOutcome::Data(1) => {}
            _ => return Err("ready-drain"),
        }
        if ptys.ready_revents(r, POLLIN) & POLLIN != 0 {
            return Err("ready-drained-pollin-set");
        }
        // POLLOUT: s2m has room -> set when requested.
        if ptys.ready_revents(r, POLLOUT) & POLLOUT == 0 {
            return Err("ready-pollout-clear");
        }
        // A full ring: a POLLOUT poller would park.
        while ptys.slave_write(r, &[b'y'; 64]) != 0 {}
        if ptys.ready_revents(r, POLLOUT) != 0 {
            return Err("ready-full-ring-pollout-set");
        }
        // Master gone: POLLHUP always reported, and the slave read is then
        // EOF-readable (POLLIN set even on an empty ring). This is the ^C-idle
        // teardown edge -- ut wakes on the ready file and its fd-0 read EOFs.
        ptys.open_dec(r, true); // n_master 1 -> 0
        let rv = ptys.ready_revents(r, POLLIN);
        if rv & POLLHUP == 0 {
            return Err("ready-hup-clear-on-master-gone");
        }
        if rv & POLLIN == 0 {
            return Err("ready-eof-not-readable");
        }
        // And the writer wakes, though the ring is as full as before.
        if ptys.ready_revents(r, POLLOUT) != POLLOUT | POLLHUP | POLLERR {
            return Err("ready-hup-writer-not-woken");
        }
    }

    // ---- The fid budget (I-32). One Conn -- joey's /dev/pts session, which
    // every Proc shares -- must hold PTS_MAX pts at the set a hosted tile
    // really opens (FIDS_PER_PTS spells it out) plus the attach root, through
    // the real fid_set; and the bind past MAX_FIDS must be refused, so this
    // check can fail.
    {
        let mut tp = Ptys::new();
        let mut conn = Conn::new(-1);
        if !conn.fid_set(&mut tp, 0, P_ROOT) {
            return Err("fid-budget-root");
        }
        let mut fid: u32 = 1;
        let tile = [
            FK_MASTER, FK_SLAVE, FK_SLAVE, FK_SLAVE, FK_CTL, FK_READY, FK_READY,
        ];
        for _ in 0..PTS_MAX {
            let n = tp.mint().ok_or("fid-budget-mint")? as u32;
            for fk in tile {
                if !conn.fid_set(&mut tp, fid, make_pts(n, fk)) {
                    return Err("fid-budget-short");
                }
                fid += 1;
            }
        }
        while (fid as usize) < MAX_FIDS {
            if !conn.fid_set(&mut tp, fid, P_ROOT) {
                return Err("fid-budget-slack");
            }
            fid += 1;
        }
        if conn.fid_set(&mut tp, fid, P_ROOT) {
            return Err("fid-budget-unbounded");
        }
    }

    Ok(())
}
