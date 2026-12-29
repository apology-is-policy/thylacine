//! The input thread. It moves raw reports from every eventq into one bounded queue, so a
//! serve loop held in a synchronous GPU wait leaves no ring undrained (vote 72, GPU-DESIGN
//! 4.5.15). Seat logic stays on the serve thread: this thread never calls the seat
//! endpoint, never prints, and never decides what a key means.
//!
//! The thread sleeps until a device interrupts or the serve loop asks for a sweep
//! (`ask`), however long that is, and wakes the serve loop with what it moved.
//!
//! An eventq holds 64 reports, and a report the device cannot place is lost. The queue
//! holds 4096, and an entry that finds it full is lost too, but counted: the serve thread
//! learns which device lost one, at the point in the order where it was lost, and releases
//! that device's held keys there.
use super::input::{InputDev, Report};
use alloc::{boxed::Box, collections::VecDeque, vec::Vec};
use core::{
    sync::atomic::{AtomicBool, AtomicI64, AtomicU64, Ordering},
    time::Duration,
};
use libthyla_rs::{
    sync::Mutex, t_burrow_attach, t_pipe, t_poll, t_read, t_set_nonblock, t_write, thread, TPollFd, T_POLLIN,
};

pub const CAPACITY: usize = 4096;
/// As many as the backend has input windows for (main.rs).
pub const MAX_DEVICES: usize = 3;
const _: () = assert!(MAX_DEVICES == crate::news::INPUTS, "each device has a news queue");
/// How often a device is read whose interrupt has failed. An eventq of 64 overruns only
/// past 16,000 reports a second at this cadence.
const DEAF_MS: i32 = 4;
/// How soon a lamp is looked at again that waits for its keyboard: twice as long after each
/// look, up to about a second, for a device that never reads what it is told.
const LAMP_MS: i32 = 4;
const LAMP_DOUBLINGS: u32 = 8;
const STACK: u64 = 64 * 1024;

pub enum Entry {
    Report(Report),
    /// The device may have dropped a report before this point: the eventq ran dry.
    Overran,
}

struct Queue {
    entries: VecDeque<(u8, Entry)>,
    /// The queue was full when this device had something to add. Set only while full and
    /// taken with the entries, so the loss always follows everything taken with it.
    lost: [bool; MAX_DEVICES],
}

static QUEUE: Mutex<Queue> = Mutex::new(Queue {
    entries: VecDeque::new(),
    lost: [false; MAX_DEVICES],
});

/// The sweeps asked for, and the last of them a finished sweep answers: one that began
/// after it was asked, and so moved everything the devices had placed before.
static ASKED: AtomicU64 = AtomicU64::new(0);
static ANSWERED: AtomicU64 = AtomicU64::new(0);

/// Whether the keyboard's Caps Lock lamp is to be lit. Off until the first press, which a
/// keyboard that outlived the last Lictor has to be told.
static LAMP: AtomicBool = AtomicBool::new(false);

/// The write end of the serve loop's wake pipe: a byte for each batch queued and for each
/// sweep that answers an ask.
static WAKE: AtomicI64 = AtomicI64::new(-1);
/// The write end of this thread's own, which `ask` writes.
static KICK: AtomicI64 = AtomicI64::new(-1);

struct Reader {
    devices: Vec<InputDev>,
    batch: Vec<(u8, Entry)>,
    kicked: i64,
    /// How many sweeps one after another have found a lamp still to be told, and its keyboard
    /// not to have read the last.
    lamp_waits: u32,
}

/// A pipe with both ends nonblocking: a full one already wakes its reader, and a drain
/// must not park.
fn wake_pipe() -> Result<(i64, i64), libdriver::Error> {
    // SAFETY: plain descriptor calls on a pair this function owns.
    let (r, w) = unsafe { t_pipe() };
    if r < 0 || unsafe { t_set_nonblock(r, true) } != 0 || unsafe { t_set_nonblock(w, true) } != 0 {
        return Err(libdriver::Error::Hardware);
    }
    Ok((r, w))
}

fn ring(end: &AtomicI64) {
    // Refused only when the pipe is full, and then a byte already waits.
    // SAFETY: one byte from a static to the nonblocking write end.
    unsafe { t_write(end.load(Ordering::Acquire), [1u8].as_ptr(), 1); }
}

/// Hand the devices to a new thread that drains them for the life of the process, and
/// return the read end of its wake pipe for the serve loop to poll. Nothing joins the
/// thread: `t_exit_group` ends it with the process, and no device memory is released
/// before then.
pub fn start(devices: Vec<InputDev>) -> Result<i64, libdriver::Error> {
    if devices.is_empty() || devices.len() > MAX_DEVICES {
        return Err(libdriver::Error::Hardware);
    }
    let (wake_r, wake_w) = wake_pipe()?;
    WAKE.store(wake_w, Ordering::Release);
    let (kicked, kick) = wake_pipe()?;
    KICK.store(kick, Ordering::Release);
    QUEUE.lock().entries.reserve_exact(CAPACITY);
    // SAFETY: a fresh anonymous region of STACK bytes, owned by the thread for its life.
    let stack = unsafe { t_burrow_attach(STACK) };
    if stack < 0 {
        return Err(libdriver::Error::Hardware);
    }
    // AAPCS64 wants the stack top 16-aligned: the region is page-aligned and STACK a
    // page multiple.
    let sp = stack as u64 + STACK;
    let reader = Reader {
        devices,
        batch: Vec::with_capacity(2 * crate::eventq::DEPTH_MAX as usize),
        kicked,
        lamp_waits: 0,
    };
    let arg = Box::into_raw(Box::new(reader)) as u64;
    // SAFETY: `read` is a C-ABI function of one u64 that never returns; `arg` is the
    // leaked Box, which only that thread reads from here on.
    match unsafe { thread::spawn_raw(read as *const () as u64, sp, arg, 0) } {
        Ok(_) => Ok(wake_r),
        Err(_) => {
            // The thread never ran, so nothing else reaches the Box.
            drop(unsafe { Box::from_raw(arg as *mut Reader) });
            Err(libdriver::Error::Hardware)
        }
    }
}

/// Everything queued since the last call, in order, swapped into `into`, which must be
/// empty; and per device, whether a report was lost after all of it.
pub fn take(into: &mut VecDeque<(u8, Entry)>) -> [bool; MAX_DEVICES] {
    debug_assert!(into.is_empty());
    // The deque handed back is the one the thread fills next: give it room so the
    // thread does not allocate.
    if into.capacity() < CAPACITY {
        into.reserve_exact(CAPACITY);
    }
    let mut queue = QUEUE.lock();
    core::mem::swap(&mut queue.entries, into);
    core::mem::take(&mut queue.lost)
}

/// Ask for a sweep that begins after this call. `answered` reaches the number returned
/// once it is done, and the wake pipe is readable then.
pub fn ask() -> u64 {
    // Before the byte, so whoever drains the byte finds the ask.
    let asked = ASKED.fetch_add(1, Ordering::AcqRel) + 1;
    ring(&KICK);
    asked
}

/// Light the keyboard's Caps Lock lamp, or put it out.
pub fn lamp(on: bool) {
    // Before the byte, so whoever drains the byte finds the state.
    LAMP.store(on, Ordering::Release);
    ring(&KICK);
}

/// The last ask answered. Read before `take`, it bounds what that take holds: every entry
/// of the sweep that answered is in it or was taken earlier.
pub fn answered() -> u64 {
    ANSWERED.load(Ordering::Acquire)
}

/// Empty a wake pipe. Read before the next `take`, which then holds every batch whose
/// byte this drained.
pub fn drain_wake(fd: i64) {
    let mut bytes = [0u8; 64];
    // SAFETY: a nonblocking read into a local buffer; it stops at EAGAIN or EOF.
    while unsafe { t_read(fd, bytes.as_mut_ptr(), bytes.len()) } > 0 {}
}

extern "C" fn read(arg: u64) {
    // SAFETY: `arg` is the Box leaked by `start` for this thread alone.
    let reader = unsafe { &mut *(arg as *mut Reader) };
    #[cfg(feature = "test-mode")]
    if test::deaf_declared() {
        reader.devices.iter().for_each(InputDev::test_fail_interrupt);
    }
    // The first sweep takes what came before the endpoints were armed.
    let mut raised = [false; MAX_DEVICES];
    loop {
        // What a stopped sweep would have taken stays where it is: the tickets and the
        // byte of an ask keep the poll ready until the thread goes on.
        #[cfg(feature = "test-mode")]
        if test::stopped() {
            let _ = libthyla_rs::time::sleep(Duration::from_millis(1));
            continue;
        }
        reader.sweep(raised);
        raised = reader.wait();
    }
}

impl Reader {
    /// Everything the devices have placed, moved to the queue. `raised`: whose interrupt
    /// the last wait reported.
    fn sweep(&mut self, raised: [bool; MAX_DEVICES]) {
        // The byte before the count: an ask whose byte this takes is counted, and one
        // counted later leaves a byte.
        drain_wake(self.kicked);
        let asked = ASKED.load(Ordering::Acquire);
        let lamp = LAMP.load(Ordering::Acquire);
        let mut lamp_waits = false;
        for (index, device) in self.devices.iter_mut().enumerate() {
            let batch = &mut self.batch;
            batch.clear();
            let ticket = if raised[index] { device.take_interrupt() } else { Ok(None) };
            let overran = device.drain(|report| batch.push((index as u8, Entry::Report(report))));
            let failed = match ticket {
                Ok(Some(ticket)) => device.complete(ticket).is_err(),
                Ok(None) => false,
                Err(()) => true,
            };
            lamp_waits |= !device.lamp(lamp);
            if overran {
                batch.push((index as u8, Entry::Overran));
            }
            if failed {
                device.deafen();
                batch.push((index as u8, Entry::Report(Report::Deaf)));
            }
            // Stop at the sweep that read the key: what that sweep read is queued, and
            // what comes later stays in the ring.
            #[cfg(feature = "test-mode")]
            let key_at = test::stop_at_key(batch);
            if !batch.is_empty() {
                let accepted = push(batch);
                // After the push, so the woken loop's take finds it.
                ring(&WAKE);
                #[cfg(feature = "test-mode")]
                test::dropped_key(key_at, accepted);
                #[cfg(not(feature = "test-mode"))]
                let _ = accepted;
            }
        }
        self.lamp_waits = if lamp_waits { self.lamp_waits.saturating_add(1) } else { 0 };
        if ANSWERED.swap(asked, Ordering::AcqRel) != asked {
            ring(&WAKE);
        }
    }

    /// Sleep until a device interrupts or a sweep is asked for, and say whose interrupt.
    fn wait(&self) -> [bool; MAX_DEVICES] {
        let mut poll = [TPollFd { fd: self.kicked as i32, events: T_POLLIN, revents: 0 }; MAX_DEVICES + 1];
        let mut entry = [None; MAX_DEVICES];
        let mut entries = 1;
        for (index, device) in self.devices.iter().enumerate() {
            if let Some(fd) = device.irq_fd() {
                poll[entries].fd = fd;
                entry[index] = Some(entries);
                entries += 1;
            }
        }
        let timeout = if entries - 1 != self.devices.len() {
            DEAF_MS
        } else if self.lamp_waits > 0 {
            LAMP_MS << (self.lamp_waits - 1).min(LAMP_DOUBLINGS)
        } else {
            -1
        };
        // SAFETY: `entries` of the array's records are filled in.
        if unsafe { t_poll(poll.as_mut_ptr(), entries, timeout) } < 0 {
            // Nothing is known of any device, so all are read, on the clock.
            let _ = libthyla_rs::time::sleep(Duration::from_millis(DEAF_MS as u64));
        }
        // An endpoint that failed is reported too, and its ticket says so.
        entry.map(|at| at.is_some_and(|at| poll[at].revents != 0))
    }
}

/// How many of the batch's leading entries were queued: nothing leaves the queue
/// meanwhile, so once it is full the rest of the batch is lost.
fn push(batch: &mut Vec<(u8, Entry)>) -> usize {
    let mut queue = QUEUE.lock();
    let mut accepted = 0;
    for (index, entry) in batch.drain(..) {
        if queue.entries.len() < CAPACITY {
            queue.entries.push_back((index, entry));
            accepted += 1;
        } else if !matches!(
            entry,
            Entry::Report(Report::Low { .. } | Report::Malformed { .. } | Report::Deaf)
        ) {
            // A lost note is a lost line of diagnostics; a lost event or overrun is a
            // release that may never come.
            queue.lost[index as usize] = true;
        }
    }
    accepted
}

/// ls-graphical-keys-overrun's lever, input half. Under the armed latch, the blind key
/// stops this thread at the pass that read it, as a synchronous wait stopped the serve
/// loop when the serve loop drained the rings; the serve loop resumes it when its own
/// stop ends (`Device::test_blind_loop`). The held restore stops it too, until the seat's
/// return has drained the tail (`Resume`).
#[cfg(feature = "test-mode")]
pub mod test {
    use super::{Entry, Report};
    use crate::backend::input::EV_KEY;
    use core::sync::atomic::{AtomicBool, Ordering};

    /// F8.
    pub const BLIND_KEY: u16 = 66;
    static ARMED: AtomicBool = AtomicBool::new(false);
    static STOPPED: AtomicBool = AtomicBool::new(false);
    static DEAF: AtomicBool = AtomicBool::new(false);

    /// Every device's interrupt fails at the start (`TEST_DEAF_WORD`). Set before `start`.
    pub fn declare_deaf(declared: bool) {
        DEAF.store(declared, Ordering::Release);
    }
    pub(super) fn deaf_declared() -> bool {
        DEAF.load(Ordering::Acquire)
    }

    pub fn arm() {
        ARMED.store(true, Ordering::Release);
    }
    pub fn resume() {
        STOPPED.store(false, Ordering::Release);
    }
    pub fn stop() {
        STOPPED.store(true, Ordering::Release);
    }
    /// Resumes the thread when dropped, on every way out of the arm that stopped it.
    pub struct Resume;
    impl Drop for Resume {
        fn drop(&mut self) {
            resume();
        }
    }
    pub(super) fn stopped() -> bool {
        STOPPED.load(Ordering::Acquire)
    }
    /// Set before the batch is queued, so the serve loop, which resumes this thread only
    /// after it has read the key, can never resume it first.
    pub(super) fn stop_at_key(batch: &[(u8, Entry)]) -> Option<usize> {
        if !ARMED.load(Ordering::Acquire) {
            return None;
        }
        let at = batch.iter().position(|(_, entry)| matches!(entry,
            Entry::Report(Report::Event(e)) if e.etype == EV_KEY && e.code == BLIND_KEY && e.value == 1));
        if at.is_some() {
            STOPPED.store(true, Ordering::Release);
        }
        at
    }
    /// The full queue lost the key, so the serve loop, which alone resumes this
    /// thread, never sees it: the thread resumes itself.
    pub(super) fn dropped_key(at: Option<usize>, accepted: usize) {
        if at.is_some_and(|at| at >= accepted) {
            resume();
        }
    }
}
