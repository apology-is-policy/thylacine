//! The worker that keeps the session's clipboard and the Mac's at one text (docs/MAC-RUNNER.md 4.4): `across` over
//! the file, and `outside` to the service. It writes nothing to the console, where a write stands for as long as a
//! trusted episode does.
use core::sync::atomic::{AtomicBool, Ordering};
use halcyond::across::{Across, Mac, Why};
use halcyond::outside::{work, Mail};
use libthyla_rs::err::{Error, Result};
use libthyla_rs::fs::{metadata, File, OpenOptions};
use libthyla_rs::io::{Read, Write};
use libthyla_rs::service_worker::{Control, ServiceWorker};
use libthyla_rs::sync::{Mutex, MutexGuard};
use libthyla_rs::{t_poll, TPollFd, T_POLLIN};

const SNARF: &str = "/mnt/mac/snarf";
/// The line to the Mac, which the kernel answers for: a look at it never waits.
const LINE: &str = "/srv/mac";

/// One open of the file is one text: the read from its start takes the pasteboard's, and the others go on in it.
#[derive(Default)]
struct Snarf {
    reading: Option<File>,
}

fn why(e: Error) -> Why {
    match e {
        Error::PermissionDenied => Why::Denied,
        Error::FileTooLarge => Why::TooLong,
        Error::NoMemory => Why::NoMemory,
        _ => Why::Failed,
    }
}

impl Mac for Snarf {
    fn version(&mut self) -> u32 {
        metadata(SNARF).map_or(0, |m| m.qid_vers())
    }
    fn read(&mut self, at: usize, to: &mut [u8]) -> core::result::Result<usize, Why> {
        if at == 0 {
            self.reading = Some(File::open(SNARF).map_err(why)?);
        }
        let got = self.reading.as_mut().ok_or(Why::Failed)?.read(to).map_err(why);
        if !matches!(got, Ok(1..)) {
            self.reading = None;
        }
        got
    }
    fn write(&mut self, text: &[u8]) -> core::result::Result<(), Why> {
        OpenOptions::new().write(true).truncate(true).open(SNARF).and_then(|mut f| f.write_all(text)).map_err(why)
    }
}

struct State {
    mail: Mutex<Mail>,
    /// The Mac has the worker, for as long as it likes.
    held: AtomicBool,
}

impl State {
    fn at_the_mac<T>(&self, f: impl FnOnce() -> T) -> T {
        self.held.store(true, Ordering::Release);
        let done = f();
        self.held.store(false, Ordering::Release);
        done
    }
}

fn run(state: &State, control: &Control) -> Result<()> {
    // First of all: whoever starts the worker waits for this, and not for the Mac.
    control.ready()?;
    let (mut across, mut mac) = (Across::default(), Snarf::default());
    if state.at_the_mac(|| metadata(SNARF)).is_ok() {
        state.mail.lock().found();
        control.notify()?;
    }
    while !control.stopping() {
        let job = state.mail.lock().next();
        if let Some(job) = job {
            if let Some(theirs) = state.at_the_mac(|| work(job, &mut across, &mut mac)) {
                state.mail.lock().answer(theirs);
                control.notify()?;
            }
            continue;
        }
        let mut wake = TPollFd { fd: control.stop_fd(), events: T_POLLIN, revents: 0 };
        Error::from_syscall_return(unsafe { t_poll(&mut wake, 1, -1) })?;
        control.drain_wake()?;
    }
    Ok(())
}

/// The service's handle on it.
pub struct MacSide(Option<ServiceWorker<State>>);

impl MacSide {
    /// None without a line to a Mac, and without the memory: the session's clipboard is its own then.
    pub fn new() -> Option<Self> {
        metadata(LINE).ok()?;
        let state = State { mail: Mutex::new(Mail::default()), held: AtomicBool::new(false) };
        ServiceWorker::new(state, run).ok().map(|w| Self(Some(w)))
    }
    pub fn mail(&self) -> Option<MutexGuard<'_, Mail>> {
        Some(self.0.as_ref()?.state().ok()?.mail.lock())
    }
    /// Readable when there is an answer, or a Mac.
    pub fn notice_fd(&self) -> i32 {
        self.0.as_ref().map_or(-1, |w| w.notice_fd())
    }
    /// The notices so far are heard. False: the worker has ended, and nobody may wait for it.
    pub fn heard(&self) -> bool {
        self.0.as_ref().is_some_and(|w| w.check().is_ok())
    }
    pub fn wake(&self) -> bool {
        self.0.as_ref().is_some_and(|w| w.wake().is_ok())
    }
}

impl Drop for MacSide {
    /// The end of the session does not wait for a person at the Mac. The kernel ends the thread with the program,
    /// and until then it keeps what it uses.
    fn drop(&mut self) {
        let held = self.0.as_ref().and_then(|w| w.state().ok()).is_some_and(|s| s.held.load(Ordering::Acquire));
        if held {
            core::mem::forget(self.0.take());
        }
    }
}
