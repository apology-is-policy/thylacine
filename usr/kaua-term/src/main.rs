// /bin/kaua-term -- the Halcyon per-tile terminal process (KT-1).
//
// halcyond spawns one of these per tile and wires two channels to it via the
// standard stdio slots (no extra-fd inheritance needed):
//   fd 0  = the DOWN channel: framed Input records (Key / Resize) from halcyond.
//   fd 1  = the UP channel:   framed cell records (CellDiff/ScrollOff/Control/
//                             Mode) to halcyond, which it reaps on its per-tile
//                             Loom ring (H-3c-2 pattern; the ring is halcyond's
//                             side, KT-1.5). fd 2 stays stderr for diagnostics.
// The pts is INTERNAL: the kaua-term mints it (ptyhold), spawns the app (default
// /bin/ut) on the slave as fd 0/1/2, and holds the master. The app never sees
// the halcyond channels -- spawn installs only the three slave slots (the same
// non-inheritance ptyhost relies on for drain-then-EOF).
// The pts ADVERTISES its host's render tier (KAUA-TERM.md R1; H-4d): `--beacon
// <none|cells|rich>` is written to this process's /env/BEACON before the spawn,
// so the app inherits it and (with its stdout answering 't' to SYS_FD_DEVCLASS)
// emits the markup its host renders. Absent = none, fail-closed: a host that
// declared nothing renders no frames, so the app must not emit them.
// The host also DECLARES ITS THEME the same way (HALCYON-THEME 3.1):
// `--palette <18 RRGGBB>` is the palette cells are born in, because the seam
// ships resolved RGB and cannot be re-themed downstream. Absent = the vt
// default -- a kaua-term nobody themed is just a terminal.
//
// Two threads, like ptyhost, because the pts master is non-QTPOLL:
//   - OUTPUT (this thread): master -> the vt parser -> the record producer ->
//     encode -> fd 1. Ends deterministically at the app's exit (drain-then-EOF).
//   - INPUT  (spawned): fd 0 -> decode Input -> encode Key to the master;
//     Resize -> pts winsize (kernel SIGWINCH to the fg pgrp) + flag the output
//     thread to resize its vt; Rebind -> a fresh interaction binding, announced
//     on fd 1. What the pts refuses it holds and offers again (ptyhold::typed), and
//     goes on listening.
// The two directions share exactly two lock-free flags (DECCKM state + a pending
// resize), benign-racy by terminal-mux convention: a mode/size flip observed one
// key or frame late is cosmetic and self-corrects. Both write fd 1, each whole
// frame under its lock, because a quiet program leaves the output thread parked
// in its master read and a rebind's announcement cannot wait for it.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::boxed::Box;
use alloc::vec::Vec;
use core::sync::atomic::{AtomicBool, AtomicU32, AtomicU64, Ordering};
use kaua_term::cmdline;
use kaua_term::wire::{encode_record, parse_input, FrameDecoder, Input};
use kaua_term::{encode_key, terminal, Control, Producer, Record, Room, READ_BYTES};
use ptyhold::typed::{Offer, Typed, Wait};
use ptyhold::{set_winsize, Master};
use vt::Vt;

use libthyla_rs::identity;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::sync::Mutex;
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::{
    env, memory, t_burrow_attach_lazy, t_burrow_commit, t_close, t_exit_group, t_putstr, t_read, t_wait_pid_for, t_write, thread,
    torpor,
};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

// The binding's observer is the compositor posted at /srv/tapestry now; its
// death retires the binding. The owner revokes explicitly; copied locators
// never carry this lifetime.
fn bind_interaction(master: i64) -> Option<u64> {
    let peer = libthyla_rs::fs::File::open("/srv/tapestry").ok()?;
    libthyla_rs::pty_observer::BindingId::bind(
        i32::try_from(master).ok()?, peer.as_raw_fd(),
    ).ok().map(|b| b.locator())
}

fn unbind_interaction(id: u64) {
    if let Ok(b) = libthyla_rs::pty_observer::BindingId::from_locator(id) {
        let _ = b.unbind();
    }
}

const DOWN_FD: i64 = 0;
const UP_FD: i64 = 1;
const PUMP_STACK: u64 = 64 * 1024;
/// How much deeper this thread's calls may go: its frames, and those of a panic that says why.
const STACK_AHEAD: usize = 64 * 1024;
/// A size that there was no memory for is tried again so often.
const RETRY_MS: u32 = 500;

// A blocking (parking) mutex, the 3-state futex pattern: 0 = free, 1 = held with
// no waiters, 2 = held with possible waiters. It keeps the two threads' frames on
// fd 1 whole: a rebind's announcement comes from the input thread. The holder may
// park mid-write, so a waiter must park too, not burn a core.
struct WriteLock(AtomicU32);

impl WriteLock {
    const fn new() -> WriteLock {
        WriteLock(AtomicU32::new(0))
    }
    fn lock(&self) {
        if self
            .0
            .compare_exchange(0, 1, Ordering::Acquire, Ordering::Relaxed)
            .is_ok()
        {
            return;
        }
        // Contended: claim as "held, maybe-waiters" and park until free.
        while self.0.swap(2, Ordering::Acquire) != 0 {
            let _ = torpor::wait(&self.0, 2, None);
        }
    }
    fn unlock(&self) {
        if self.0.swap(0, Ordering::Release) == 2 {
            let _ = torpor::wake_one(&self.0);
        }
    }
}

/// Posted by the input thread for the output thread, which owns the vt.
#[derive(Default)]
struct Resize {
    /// Columns and rows.
    to: Option<(u16, u16)>,
    /// The memory for that size, if the terminal has not enough.
    room: Option<Room>,
}

// The state the two threads share. mfd + n are immutable after mint; the two
// atomics + the write lock are the only mutable cross-thread state (file header).
struct Shared {
    mfd: i64,
    n: u64,
    /// The hosted program's pid: the input thread hangs it up when the
    /// down channel goes (halcyond's teardown, or halcyond's own death).
    app_pid: i64,
    app_cursor: AtomicBool,
    resize: Mutex<Resize>,
    // What the terminal's memory is enough for at first: cells and rows.
    room_for: (usize, usize),
    // HALCYON-INSTRUMENT 9.4 (I-7): a live theme change posted by the input
    // thread; applied by the output thread (which owns the vt). 18 colours
    // (bg, fg, the ANSI sixteen) + a flag, so a whole Palette crosses without
    // a lock -- read only when the flag is set, which is set last.
    palette_pending: AtomicBool,
    pending_palette: [AtomicU32; 18],
    // What the master has not taken. Its lock serializes the master's TWO writers: the
    // output thread's terminal replies (CPR/DSR/DA) and the input thread's re-encoded
    // keys. Without it a reply written during a keystroke could interleave mid-sequence
    // and corrupt the app's stdin (ut/kaua emits [6n for its size handshake, so this is
    // live). A thread that finds it held parks: a master write can block server-side.
    typed: Mutex<Typed>,
    // Whole frames on fd 1 from both threads (a rebind's announcement).
    up_write: WriteLock,
    // Spawned with `--interaction`: only then is a Rebind answered.
    interaction: bool,
    // The live interaction binding's locator, 0 for none. The input thread
    // replaces it on a Rebind; the output thread revokes it at exit.
    binding: AtomicU64,
}

/// A zero-count write is back-pressure, not an error: a pts master accepts
/// what fits and replies 0 when its ring is full. Retry briefly so a
/// key's bytes stay whole; give up (and drop the rest) only when the ring
/// stays full past the bound or the fd errors.
const WRITE_ZERO_RETRIES: u32 = 200;

fn write_all(fd: i64, buf: &[u8]) {
    let mut off = 0usize;
    let mut zeros = 0u32;
    while off < buf.len() {
        // SAFETY: SVC wrapper over this thread's own buffer.
        let w = unsafe { t_write(fd, buf.as_ptr().add(off), buf.len() - off) };
        if w < 0 {
            break;
        }
        if w == 0 {
            zeros += 1;
            if zeros > WRITE_ZERO_RETRIES {
                break;
            }
            let _ = libthyla_rs::time::sleep(libthyla_rs::time::Duration::from_millis(1));
            continue;
        }
        zeros = 0;
        off += w as usize;
    }
}

// Types `buf` at the app, behind what the master has refused so far. Only the input
// thread leaves something held, for it is the one that offers again.
fn type_in(sh: &Shared, buf: &[u8]) {
    let mut typed = sh.typed.lock();
    typed.push(buf);
    // SAFETY: SVC wrapper over the bytes the callee was handed.
    if let Offer::Cut(n) = typed.offer(&mut |b| unsafe { t_write(sh.mfd, b.as_ptr(), b.len()) }) {
        drop(typed);
        t_putstr(&alloc::format!("kaua-term: {} typed bytes dropped: the program does not read\n", n));
    }
}

// The terminal's own reply. With nothing held it goes out by itself: the input thread may be
// asleep then, and would not offer the rest.
fn reply_in(sh: &Shared, buf: &[u8]) {
    let mut typed = sh.typed.lock();
    if typed.is_empty() {
        write_all(sh.mfd, buf);
    } else {
        typed.push(buf);
    }
}

fn write_up(sh: &Shared, buf: &[u8]) {
    if buf.is_empty() {
        return;
    }
    sh.up_write.lock();
    write_all(UP_FD, buf);
    sh.up_write.unlock();
}

fn announce_binding(sh: &Shared, id: u64) {
    let mut frame = Vec::new();
    encode_record(&Record::Control(Control::TerminalBinding(id)), &mut frame);
    write_up(sh, &frame);
}

/// The compositor restarted (vote M101): its death retired the binding, so
/// revoke it, bind afresh against the new one and announce, as at spawn.
fn rebind(sh: &Shared) {
    if !sh.interaction {
        return;
    }
    let old = sh.binding.swap(0, Ordering::AcqRel);
    if old != 0 {
        unbind_interaction(old);
    }
    match bind_interaction(sh.mfd) {
        Some(id) => {
            sh.binding.store(id, Ordering::Release);
            announce_binding(sh, id);
        }
        None => {
            t_putstr("kaua-term: interaction unavailable after the compositor restart; ordinary terminal remains active\n");
        }
    }
}

/// Apply a posted resize to the vt + producer and emit the full redraw: the rows a shrink pushes off
/// the top, then the ack and the screen, all now (a quiet app would otherwise never surface them).
/// halcyond settles its own reflow's guess on them.
fn apply_resize(sh: &Shared, vt: &mut Vt, prod: &mut Producer) {
    let Resize { to, room } = core::mem::take(&mut *sh.resize.lock());
    if let Some(room) = room {
        prod.move_to(vt, room);
    }
    if let Some((cols, rows)) = to {
        prod.resize(vt, cols as usize, rows as usize, &mut |b| write_up(sh, b));
    }
}

/// The tile has another size. The terminal and its programs hear of it once there is memory for it: until
/// then they keep the one they have, and halcyond drops what lies outside the tile. False: not yet.
fn resize_to(sh: &Shared, have: &mut (usize, usize), (cols, rows): (u16, u16)) -> bool {
    let (cells, lines) = (cols as usize * rows as usize, rows as usize);
    let mut room = None;
    if cells > have.0 || lines > have.1 {
        let need = (cells.max(have.0), lines.max(have.1));
        room = Room::take(need.0, need.1);
        if room.is_none() {
            return false;
        }
        *have = need;
    }
    {
        let mut r = sh.resize.lock();
        r.to = Some((cols, rows));
        if room.is_some() {
            // One that the output thread has not fetched is smaller, and freed below.
            core::mem::swap(&mut r.room, &mut room);
        }
    }
    drop(room);
    // The output thread is told BEFORE the winsize is set, so the app's SIGWINCH redraw is already
    // processed at the new size when the output thread wakes on it.
    if !set_winsize(sh.n, cols, rows) {
        t_putstr("kaua-term: the tile's size could not be set (ptyfs's fid table is full?): its programs keep the old one\n");
    }
    true
}

/// Apply a posted live theme change (I-7): re-theme the vt in place and
/// re-emit the changed cells, so the seam's next diff carries the new
/// colours. The flag is read with Acquire to pair the input thread's Release.
fn apply_palette(sh: &Shared, vt: &mut Vt, prod: &mut Producer) {
    if sh.palette_pending.swap(false, Ordering::Acquire) {
        let bg = sh.pending_palette[0].load(Ordering::Relaxed);
        let fg = sh.pending_palette[1].load(Ordering::Relaxed);
        let mut ansi = [0u32; 16];
        for (i, a) in ansi.iter_mut().enumerate() {
            *a = sh.pending_palette[2 + i].load(Ordering::Relaxed);
        }
        vt.set_palette(vt::Palette { bg, fg, ansi });
        prod.reemit(vt, &mut |b| write_up(sh, b));
    }
}

// The INPUT thread: fd 0 -> Input -> the master / winsize.
extern "C" fn pump_in(arg: u64) {
    // SAFETY: `arg` is the &'static Shared pointer the main thread passed.
    let sh = unsafe { &*(arg as *const Shared) };
    let mut dec = FrameDecoder::new();
    let mut rbuf = [0u8; 1024];
    let mut kbuf: Vec<u8> = Vec::new();
    let mut down = PollSet::new();
    down.add_raw(DOWN_FD as i32, PollEvents::READ);
    let mut have = sh.room_for;
    // The tile's size, while there is no memory for it.
    let mut wanted: Option<(u16, u16)> = None;
    'down: loop {
        let wait = sh.typed.lock().wait();
        let heard = match wait {
            Wait::Idle if wanted.is_some() => down.poll(PollTimeout::Millis(RETRY_MS)).map_or(true, |mut r| r.next().is_some()),
            Wait::Idle => true,
            // An error is the read's to report.
            Wait::Listen(ms) => down.poll(PollTimeout::Millis(ms)).map_or(true, |mut r| r.next().is_some()),
            Wait::Rest(ms) => {
                let _ = sleep(Duration::from_millis(u64::from(ms)));
                false
            }
        };
        if !heard {
            if wait != Wait::Idle {
                type_in(sh, &[]);
            }
            wanted = wanted.filter(|&size| !resize_to(sh, &mut have, size));
            continue;
        }
        // SAFETY: SVC wrapper over this thread's own stack buffer.
        let n = unsafe { t_read(DOWN_FD, rbuf.as_mut_ptr(), rbuf.len()) };
        if n <= 0 {
            break; // halcyond closed the down channel
        }
        dec.push(&rbuf[..n as usize]);
        loop {
            match dec.next_frame() {
                Some(Ok((tag, payload))) => match parse_input(tag, &payload) {
                    Ok(Input::Key(ev)) => {
                        kbuf.clear();
                        encode_key(&ev, sh.app_cursor.load(Ordering::Relaxed), &mut kbuf);
                        type_in(sh, &kbuf);
                    }
                    // H-4d: a chosen verb's command line, as typed.
                    Ok(Input::Text(b)) => type_in(sh, &b),
                    // I-7: a live theme change -- post it to the output thread
                    // (the vt is its). The flag is set LAST, after every
                    // colour, so the reader never sees a half-written palette.
                    Ok(Input::Palette(pal)) => {
                        sh.pending_palette[0].store(pal.bg, Ordering::Relaxed);
                        sh.pending_palette[1].store(pal.fg, Ordering::Relaxed);
                        for (i, c) in pal.ansi.iter().enumerate() {
                            sh.pending_palette[2 + i].store(*c, Ordering::Relaxed);
                        }
                        sh.palette_pending.store(true, Ordering::Release);
                    }
                    Ok(Input::Resize { cols, rows }) => {
                        let waits = wanted.is_some();
                        wanted = Some((cols, rows)).filter(|&size| !resize_to(sh, &mut have, size));
                        if wanted.is_some() && !waits {
                            t_putstr("kaua-term: memory is short: the terminal keeps its size until there is enough for the tile's\n");
                        }
                    }
                    Ok(Input::Rebind) => rebind(sh),
                    // halcyond is trusted; a bad frame is a bug, not an attack --
                    // drop the record rather than tearing the tile down.
                    Err(_) => {}
                },
                // An oversize frame is unrecoverable stream desync: the channel
                // is gone for good (reading on would only grow the buffer with
                // every key dropped), so end the kaua-term as on EOF.
                Some(Err(_)) => break 'down,
                None => break,
            }
        }
    }
    // Down channel gone: halcyond hung up on this tile (a teardown, or its
    // own death). HANG UP the app ourselves and reap it -- the app's zombie
    // is OURS to collect, never joey's: an orphaned zombie keeps its
    // namespace (the user's home mount) until init reaps it, and init cannot
    // while login waits on the session -- the logout stall measured at
    // HALCYON-INSTRUMENT I-4. Then this process ends, whoever still holds the
    // slave: a tag's program and a command in the foreground are the app's
    // children, and what they wait for is the end of the master. It is their
    // hangup (`tty:hup`, and the end of their input).
    hangup_app(sh.app_pid);
    if let Some(status) = reap_app(sh) {
        unbind(sh);
        // SAFETY: `!`-returning SVC.
        unsafe { t_exit_group(status as i64) }
    }
    // The output thread has reaped it and is at its own end.
    // SAFETY: `!`-returning SVC; this thread alone ends.
    unsafe { libthyla_rs::t_thread_exit() }
}

/// Wait for the app's end. None: the other thread has reaped it, or reaps it now.
fn reap_app(sh: &Shared) -> Option<i32> {
    let mut status: i32 = 0;
    // SAFETY: SVC wrapper; &mut status is a valid writable i32.
    let reaped = unsafe { t_wait_pid_for(sh.app_pid as i32, 0, &mut status as *mut i32) };
    (reaped == sh.app_pid).then_some(status)
}

/// Retire the binding, once. A rebind that races this is retired by the process's own death.
fn unbind(sh: &Shared) {
    let id = sh.binding.swap(0, Ordering::AcqRel);
    if id != 0 {
        unbind_interaction(id);
    }
}

/// `killgrp` on `/proc/<pid>/ctl` (the owner axis: the app is ours). A
/// refusal -- the app already gone -- is inert, but SAID: this is the one
/// step of the hangup chain that performs it, and a silence here read the
/// same as the app ignoring an uncatchable kill (r2 C-F9). NOTE the scope:
/// `killgrp` ends the app's THREAD group, not its process group: a job the
/// app spawned hears of the end from the terminal, when the master closes.
fn hangup_app(pid: i64) {
    use libthyla_rs::io::Write as _;
    if pid <= 0 {
        return;
    }
    let path = alloc::format!("/proc/{}/ctl", pid);
    match libthyla_rs::fs::OpenOptions::new().write(true).open(&path) {
        Ok(mut f) => {
            if let Err(e) = f.write_all(b"killgrp") {
                t_putstr("kaua-term: hangup: killgrp write refused ");
                t_putstr(&alloc::format!("{:?}\n", e));
            }
        }
        Err(e) => {
            t_putstr("kaua-term: hangup: proc ctl open refused ");
            t_putstr(&alloc::format!("{:?}\n", e));
        }
    }
}

fn write_env_beacon(tier: &str) -> bool {
    use libthyla_rs::io::Write as _;
    match libthyla_rs::fs::File::create("/env/BEACON") {
        Ok(mut f) => f.write_all(tier.as_bytes()).is_ok(),
        Err(_) => false,
    }
}

/// Which terminal began without all that it may need, in one write that asks for no memory.
fn say_short(pid: u32) {
    let mut line = [0u8; 96];
    let mut n = 0;
    let mut put = |b: u8| {
        line[n] = b;
        n += 1;
    };
    b"kaua-term: pid ".iter().for_each(|&b| put(b));
    let digits = pid.checked_ilog10().unwrap_or(0);
    (0..=digits).rev().for_each(|d| put(b'0' + (pid / 10u32.pow(d) % 10) as u8));
    b": memory is short: this terminal ends if it is refused more\n".iter().for_each(|&b| put(b));
    t_putstr(core::str::from_utf8(&line[..n]).unwrap_or(""));
}

fn run() -> i64 {
    // The whole argv contract is `cmdline` -- pure logic, host-tested against
    // the args halcyond actually builds (KT/HALCYON-THEME 3.1). This function
    // owns only the I/O the parse cannot do.
    let argv0_skipped: Vec<&[u8]> = env::args().skip(1).collect();
    let cmd = match cmdline::parse(&argv0_skipped) {
        Ok(c) => c,
        Err(e) => {
            t_putstr(e.message());
            return 2;
        }
    };
    let (cols, rows, argv) = (cmd.cols, cmd.rows, cmd.argv);
    // A kaua-term nobody themed is just a terminal: it takes the vt default
    // rather than guessing at a compositor's colours.
    let palette = cmd.palette.unwrap_or(vt::BONFIRE);

    // The advertisement precedes the spawn: the app's env is a deep copy of
    // ours at that instant.
    if !write_env_beacon(cmd.tier.as_str()) {
        t_putstr("kaua-term: /env/BEACON write failed (the app inherits the caller's tier)\n");
    }

    // What printing takes is had before there is a program: at its account's limit a page that is refused
    // to this process would end the terminal, and the program with it (SHARED-MEMORY-ACCOUNTING 21).
    // Cells are born in the host's palette (HALCYON.md 14.12): the seam ships resolved RGB, so
    // halcyond cannot re-theme downstream -- the tile grid must composite coherently with the
    // transcript beside it.
    let (c, r) = (cols.max(1) as usize, rows.max(1) as usize);
    let room = Room::take(c * r, r);
    let room_for = if room.is_some() { (c * r, r) } else { (0, 0) };
    // The input thread's stack.
    let stack = unsafe { t_burrow_attach_lazy(PUMP_STACK) };
    let own = room.is_some()
        && stack >= 0
        && unsafe { t_burrow_commit(stack as u64, PUMP_STACK) } == 0
        && memory::have_own(STACK_AHEAD, 0);
    if !own {
        say_short(identity::pid());
    }
    let (mut vt, mut prod) = terminal(c, r, palette, room);

    // Mint the pts, seed its size to the tile, host the app on the slave.
    let master = match Master::mint() {
        Ok(m) => m,
        Err(_) => {
            t_putstr("kaua-term: pts mint failed\n");
            return 2;
        }
    };
    master.seed_winsize(cols, rows);
    let binding = if cmd.interaction { bind_interaction(master.mfd) } else { None };
    if cmd.interaction && binding.is_none() {
        t_putstr("kaua-term: interaction unavailable; ordinary terminal remains active\n");
    }
    // No other writer of fd 1 exists yet.
    if let Some(id) = binding {
        let mut frame = Vec::new();
        encode_record(&Record::Control(Control::TerminalBinding(id)), &mut frame);
        write_all(UP_FD, &frame);
    }
    let child = match master.spawn_on_slave(&argv) {
        Ok(c) => c,
        Err(_) => {
            t_putstr("kaua-term: spawn failed\n");
            if let Some(id) = binding {
                unbind_interaction(id);
            }
            let _ = unsafe { t_close(master.mfd) };
            return 2;
        }
    };
    let pid = child.pid();
    let mfd = master.mfd;

    let sh: &'static Shared = Box::leak(Box::new(Shared {
        mfd,
        n: master.n,
        app_pid: pid as i64,
        app_cursor: AtomicBool::new(false),
        resize: Mutex::new(Resize::default()),
        room_for,
        palette_pending: AtomicBool::new(false),
        pending_palette: core::array::from_fn(|_| AtomicU32::new(0)),
        typed: Mutex::new(Typed::new()),
        up_write: WriteLock::new(),
        interaction: cmd.interaction,
        binding: AtomicU64::new(binding.unwrap_or(0)),
    }));

    // The input thread. A spawn failure degrades to output-only (the tile still
    // renders; it just cannot be typed at) -- reported, not fatal.
    if stack < 0
        || unsafe {
            thread::spawn_raw(
                pump_in as *const () as u64,
                stack as u64 + PUMP_STACK,
                sh as *const Shared as u64,
                0,
            )
        }
        .is_err()
    {
        t_putstr("kaua-term: input thread spawn failed (output-only)\n");
    }

    // The output thread (this one): master -> producer -> records -> fd 1.
    let mut buf = [0u8; READ_BYTES];
    loop {
        // Apply a pending resize before processing new output, so the CellDiff
        // is computed against the correct geometry.
        apply_resize(sh, &mut vt, &mut prod);
        // Apply a pending theme change too (I-7): a bare palette change emits
        // no master bytes, so this is the only place its redraw ships.
        apply_palette(sh, &mut vt, &mut prod);
        // SAFETY: SVC wrapper over this thread's own stack buffer.
        let n = unsafe { t_read(mfd, buf.as_mut_ptr(), buf.len()) };
        if n <= 0 {
            break; // app exited: drain-then-EOF on the master
        }
        // The resize is posted while this read is parked, and the bytes it
        // returns are usually the app's SIGWINCH repaint at the NEW size: apply
        // it again here, or that repaint is parsed at the old geometry.
        apply_resize(sh, &mut vt, &mut prod);
        apply_palette(sh, &mut vt, &mut prod);
        prod.feed_into(&mut vt, &buf[..n as usize], &mut |b| write_up(sh, b));
        sh.app_cursor.store(vt.app_cursor(), Ordering::Relaxed);
        // The terminal's own replies (CPR etc.) go back to the app on the master,
        // under the lock so they never interleave with an input-thread key write.
        if !vt.reply.is_empty() {
            reply_in(sh, &vt.reply);
            vt.reply.clear();
        }
        // The aurora-config OSC channel is not a tile concern; drop it.
        vt.settings_req.clear();
    }

    // Reap the app, forward its exit as a Control record, then tear down (process
    // exit closes the master -> tty:hup inward + unwinds the input thread).
    let code = reap_app(sh).unwrap_or(2);
    let mut exit = Vec::new();
    encode_record(&Record::Control(Control::Exit(code)), &mut exit);
    write_up(sh, &exit);
    unbind(sh);
    let _ = unsafe { t_close(mfd) };
    code as i64
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run()
}
