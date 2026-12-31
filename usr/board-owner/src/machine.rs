// The Warden's side of the owner in a guest: its two pipes, its record and the console. /bin/board-owner and the made-up owner for
// QEMU (examples/qemu-owner) have it in common, so that a rehearsal runs this one and not a likeness.

use core::fmt::{self, Write as _};
use core::mem::ManuallyDrop;
use core::sync::atomic::{AtomicU64, Ordering};

use emc1::SIZE;
use libdriver::driver::Clock;
use libdriver::supervise::READY_WAIT_MS;
use libthyla_rs::service_worker::{Control, ServiceWorker};
use libthyla_rs::{t_close, t_open, t_poll, t_putstr, t_read, t_write, time, TPollFd, T_OREAD, T_POLLIN, T_WALK_OPEN_FROM_ROOT};

use crate::{Event, Task, World, SECOND, SETTLE};

/// More than an owner ever has on its stack.
pub const DEEP: usize = 32 * 1024;
const RECORD: i64 = 3;
/// So long the Warden waits for the word, from before this program is there. The two answers that it rests on have to fit, however slow the firmware is,
/// and a second for the start: else a slow board would be a refused one.
const _: () = assert!(2 * vcmail::LONGEST + SETTLE + SECOND < READY_WAIT_MS * 1_000_000);

struct Text {
    bytes: [u8; 240],
    len: usize,
}

impl fmt::Write for Text {
    /// What does not fit is left out.
    fn write_str(&mut self, s: &str) -> fmt::Result {
        for c in s.chars() {
            let mut one = [0; 4];
            let one = c.encode_utf8(&mut one).as_bytes();
            if self.len + one.len() > self.bytes.len() - 1 {
                return Err(fmt::Error);
            }
            self.bytes[self.len..self.len + one.len()].copy_from_slice(one);
            self.len += one.len();
        }
        Ok(())
    }
}

pub fn say(what: fmt::Arguments) {
    let mut text = Text { bytes: [0; 240], len: 0 };
    let _ = write!(text, "board-owner: {what}");
    text.bytes[text.len] = b'\n';
    if let Ok(line) = core::str::from_utf8(&text.bytes[..=text.len]) {
        let _ = t_putstr(line);
    }
}

fn write_all(fd: i64, bytes: &[u8]) -> bool {
    let mut at = 0;
    while at < bytes.len() {
        // SAFETY: the pointer and the length are the rest of the slice's.
        let n = unsafe { t_write(fd, bytes[at..].as_ptr(), bytes.len() - at) };
        if n <= 0 {
            return false;
        }
        at += n as usize;
    }
    true
}

/// The longest answer so far, in milliseconds.
static SLOWEST: AtomicU64 = AtomicU64::new(0);

/// The thread that vouches for nothing. It says how long an answer took, and may wait for the console as long as that takes: the Warden
/// gets its answers meanwhile.
fn tell(_: &(), control: &Control) -> Result<(), libthyla_rs::err::Error> {
    control.ready()?;
    let mut more = TPollFd { fd: control.stop_fd(), events: T_POLLIN, revents: 0 };
    let mut told = 0;
    loop {
        // SAFETY: one record of its own.
        unsafe { t_poll(&mut more, 1, -1) };
        control.drain_wake()?;
        let ms = SLOWEST.load(Ordering::Relaxed);
        if ms > told {
            told = ms;
            say(format_args!("the firmware took {ms} ms for an answer, longer than for any before"));
        }
    }
}

pub struct Warden<'a> {
    task: Task,
    clock: &'a Clock,
    /// Who vouches has one. Nobody waits for its end: this program's is the end of both.
    teller: Option<ManuallyDrop<ServiceWorker<()>>>,
}

impl<'a> Warden<'a> {
    /// To be made before the record is given away, whose descriptor `take_back` closes: nothing else may ever have that number.
    pub fn new(task: Task, clock: &'a Clock) -> Option<Self> {
        let teller = match task {
            Task::AskOnly => None,
            Task::Record => Some(ManuallyDrop::new(ServiceWorker::new((), tell).ok()?)),
        };
        Some(Warden { task, clock, teller })
    }
}

impl World for Warden<'_> {
    fn now(&mut self) -> u64 {
        self.clock.now()
    }
    fn wait(&mut self, until: u64) -> Event {
        loop {
            let left = until.saturating_sub(self.clock.now());
            if self.task == Task::AskOnly {
                if left > 0 {
                    let _ = time::sleep(time::Duration::from_nanos(left));
                    self.clock.after_timeout();
                }
                return Event::Time;
            }
            let mut input = TPollFd { fd: 0, events: T_POLLIN, revents: 0 };
            // SAFETY: one record of its own.
            let n = unsafe { t_poll(&mut input, 1, left.div_ceil(1_000_000).min(1_000) as i32) };
            if n < 0 {
                return Event::Gone;
            }
            if n > 0 {
                let mut one = [0];
                // SAFETY: the pointer and the length are the array's.
                let got = unsafe { t_read(0, one.as_mut_ptr(), 1) };
                return if got == 1 && one[0] == b'?' { Event::Asked } else { Event::Gone };
            }
            if left == 0 || self.clock.after_timeout() >= until {
                return Event::Time;
            }
        }
    }
    fn record(&mut self, bytes: &[u8; SIZE]) -> bool {
        // SAFETY: a handle that this program was born with, and nothing uses it any more.
        write_all(RECORD, bytes) && unsafe { t_close(RECORD) } == 0
    }
    fn ready(&mut self) -> bool {
        write_all(1, b"READY\n")
    }
    fn same(&mut self) -> bool {
        write_all(1, b"SAME\n")
    }
    fn take_back(&mut self) {
        // SAFETY: only `Task::Record` has a word to take back, and it was born with both handles. The second may be gone already.
        unsafe {
            t_close(1);
            t_close(RECORD);
        }
    }
    fn slowest(&mut self, ms: u64) {
        SLOWEST.store(ms, Ordering::Relaxed);
        if let Some(teller) = &self.teller {
            let _ = teller.wake();
        }
    }
    fn say(&mut self, what: fmt::Arguments) {
        say(what)
    }
}

/// A property of the machine's tree, whole, or nothing.
pub fn property<'a>(path: &str, into: &'a mut [u8]) -> Option<&'a [u8]> {
    // SAFETY: each pointer and length are those of a slice that is there.
    unsafe {
        let fd = t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_OREAD);
        if fd < 0 {
            return None;
        }
        let mut len = 0;
        let whole = loop {
            let n = t_read(fd, into[len..].as_mut_ptr(), into.len() - len);
            if n <= 0 {
                break n == 0;
            }
            len += n as usize;
            if len == into.len() {
                break false; // more than anybody expects here
            }
        };
        t_close(fd);
        whole.then_some(&into[..len])
    }
}
