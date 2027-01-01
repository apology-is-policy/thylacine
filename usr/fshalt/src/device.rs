//! The machine that is shut down, as the driver has it that carries it through (`power-key`). The driver runs from the initial
//! /bin, so nothing that is touched after the file server stops comes from that server.

extern crate alloc;

use crate::carry::{request, Answer, Event, Heard, Machine, Saved, Unsaved};
use crate::{pid, state, End, State};
use alloc::boxed::Box;
use alloc::format;
use alloc::sync::Arc;
use core::fmt;
use libthyla_rs::err::{Error, Result};
use libthyla_rs::fs::{self, File, OpenOptions};
use libthyla_rs::handle::Rights;
use libthyla_rs::io::{Read, Write};
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::pipe;
use libthyla_rs::sync::Mutex;
use libthyla_rs::time::{sleep, Duration, Instant};
use libthyla_rs::{procs, t_attach_9p_srv, t_burrow_attach, t_putstr, thread, T_OREAD, T_OWRITE};

const POWER: &str = "/ctl/power";
const SERVER: &str = "/srv/stratum-ctl";
const FILES: &str = "/srv/stratum-fs";
const HALT: &str = "halt";
const PACE: Duration = Duration::from_millis(50);
const STACK: u64 = 64 * 1024;

type Said = core::result::Result<Saved, Unsaved<Error>>;

pub struct Here {
    power: File,
    bell: Option<File>,
    since: Instant,
    /// A byte asks the other thread to have the file server save and stop.
    ask: File,
    /// A byte says that `answer` is there.
    answered: File,
    answer: Arc<Mutex<Option<Said>>>,
    owed: bool,
}

/// What the other thread has. Only it waits for the file server, which may hang.
struct Errand {
    asked: File,
    done: File,
    answer: Arc<Mutex<Option<Said>>>,
}

impl Here {
    /// `power` is /ctl/power, open for both. Each press is a byte in `bell`; None: there is no button.
    pub fn new(power: File, bell: Option<File>) -> Result<Here> {
        let ((asked, ask), (answered, done)) = (pipe()?, pipe()?);
        let answer = Arc::new(Mutex::new(None));
        let errand = Box::leak(Box::new(Errand {
            asked,
            done,
            answer: answer.clone(),
        }));
        // SAFETY: SVC wrapper; the kernel picks the address.
        let stack = Error::from_syscall_return(unsafe { t_burrow_attach(STACK) })?;
        // SAFETY: the stack is this thread's alone and never unmapped, the leaked Errand is reached
        // through no other pointer from here on, and the entry never returns.
        unsafe {
            thread::spawn_raw(
                errands as *const () as u64,
                stack as u64 + STACK,
                errand as *mut Errand as u64,
                0,
            )
        }?;
        Ok(Here {
            power,
            bell,
            since: Instant::now(),
            ask,
            answered,
            answer,
            owed: false,
        })
    }
}

extern "C" fn errands(arg: u64) -> ! {
    // SAFETY: the Errand leaked in Here::new, this thread's alone.
    let e: &mut Errand = unsafe { &mut *(arg as *mut Errand) };
    while matches!(e.asked.read(&mut [0u8; 1]), Ok(1)) {
        let said = halt();
        *e.answer.lock() = Some(said);
        if e.done.write_all(&[1]).is_err() {
            break;
        }
    }
    thread::exit_self()
}

/// Have the file server write out what it holds and stop.
fn halt() -> Said {
    let server = FileServer::new().map_err(Unsaved::Silent)?;
    let pid = server.pid().map_err(Unsaved::Silent)?.ok_or(Unsaved::NoPid)?;
    // The connection ends here with `server`: the other side need not hold it for its grace.
    request(pid, || server.halt())
}

/// The root of the file server's control tree. Each call asks for one thing, once.
pub struct FileServer(File);

impl FileServer {
    pub fn new() -> Result<FileServer> {
        let conn = OpenOptions::new().read(true).write(true).open(SERVER)?;
        // SAFETY: SVC wrapper; `conn` is open across the call, and the attach holds its own reference.
        let root = unsafe { t_attach_9p_srv(conn.as_raw_fd() as i64, core::ptr::null(), 0, 0, 0) };
        let root = Error::from_syscall_return(root)?;
        // SAFETY: a descriptor the kernel just made, owned by nothing else.
        Ok(FileServer(unsafe { File::from_raw_fd(root as i32, Rights::READ | Rights::WRITE) }))
    }

    /// By its own word. None: that names no process.
    pub fn pid(&self) -> Result<Option<u32>> {
        let mut text = [0u8; 32];
        let n = self.0.open_at(HALT, T_OREAD).and_then(|mut f| f.read(&mut text))?;
        Ok(pid(&text[..n]))
    }

    /// It writes out what it holds, and stops.
    pub fn halt(&self) -> Answer<Error> {
        match self.0.open_at(HALT, T_OWRITE).and_then(|mut f| f.write_all(b"halt")) {
            Ok(()) => Answer::Saved,
            Err(Error::ReadOnlyFilesystem) => Answer::Wedged,
            Err(Error::Io) => Answer::Failed(Error::Io),
            Err(e) => Answer::Other(e),
        }
    }
}

/// Whether there is something to read, now.
fn ready(file: &File) -> Result<bool> {
    let mut set = PollSet::with_capacity(1);
    set.add(file, PollEvents::READ);
    let ready = set.poll(PollTimeout::Zero)?.next().is_some();
    Ok(ready)
}

impl Machine for Here {
    type Error = Error;

    fn button(&self) -> bool {
        self.bell.is_some()
    }

    /// /ctl/power is there to read once a shutdown has begun, and to write once the start is over.
    fn wait(&mut self, asked: bool, up: bool) -> Result<Event> {
        let mut set = PollSet::with_capacity(2);
        if let Some(bell) = &self.bell {
            set.add(bell, PollEvents::READ);
        }
        match (asked, up) {
            (true, true) => set.add(&self.power, PollEvents::READ | PollEvents::WRITE),
            (true, false) => set.add(&self.power, PollEvents::READ),
            (false, true) => set.add(&self.power, PollEvents::WRITE),
            (false, false) => {}
        }
        loop {
            let (mut pressed, mut closing, mut started) = (false, false, false);
            for event in set.poll(PollTimeout::Block)? {
                if event.is_err() {
                    return Err(Error::Io);
                }
                if event.fd == self.power.as_raw_fd() {
                    started = up && event.is_writable();
                    closing = asked && event.is_readable();
                } else {
                    pressed = true;
                }
            }
            if started {
                return Ok(Event::Up);
            }
            if let (Some(bell), true) = (&mut self.bell, pressed) {
                bell.read(&mut [0u8; 64])?;
                return Ok(Event::Press);
            }
            if closing {
                return Ok(Event::Asked);
            }
        }
    }

    fn forget(&mut self) -> Result<()> {
        if let Some(bell) = &mut self.bell {
            while ready(bell)? {
                bell.read(&mut [0u8; 64])?;
            }
        }
        Ok(())
    }

    fn say(&mut self, line: fmt::Arguments<'_>) {
        let _ = t_putstr(&format!("shutdown: {}\n", line));
    }

    fn now(&mut self) -> Duration {
        self.since.elapsed()
    }

    fn pause(&mut self) {
        let _ = sleep(PACE);
    }

    /// The file is opened for each look: a second read of one open file is at its end, and the files
    /// of /ctl cannot be read at a place of one's choice.
    fn state(&mut self) -> Result<State> {
        let mut buf = [0u8; 64];
        let n = File::open(POWER)?.read(&mut buf)?;
        state(&buf[..n]).ok_or(Error::Io)
    }

    fn until_up(&mut self) -> Result<()> {
        let mut set = PollSet::with_capacity(1);
        set.add(&self.power, PollEvents::WRITE);
        let _ = set.poll(PollTimeout::Block)?.next();
        Ok(())
    }

    fn hangup(&mut self, end: End) -> Result<()> {
        self.power.write_all(end.hangup())
    }

    fn halt(&mut self) -> Result<()> {
        // One that came after it was waited for: a save stands, and a failure is asked about anew.
        if self.owed && ready(&self.answered)? && !matches!(*self.answer.lock(), Some(Ok(_))) {
            self.answered.read(&mut [0u8; 1])?;
            self.owed = false;
        }
        if !self.owed {
            self.ask.write_all(&[1])?;
            self.owed = true;
        }
        Ok(())
    }

    fn heard(&mut self, limit: Option<Duration>) -> Heard<Error> {
        let mut set = PollSet::with_capacity(2);
        set.add(&self.answered, PollEvents::READ);
        if let (Some(bell), None) = (&self.bell, limit) {
            set.add(bell, PollEvents::READ);
        }
        let limit = limit.map_or(PollTimeout::Block, |d| {
            PollTimeout::Millis(d.as_millis() as u32)
        });
        let (mut answered, mut pressed) = (false, false);
        match set.poll(limit) {
            Ok(events) => {
                for event in events {
                    if event.fd == self.answered.as_raw_fd() {
                        answered = true;
                    } else {
                        pressed = true;
                    }
                }
            }
            Err(e) => return Heard::Answer(Err(Unsaved::Silent(e))),
        }
        if answered {
            let _ = self.answered.read(&mut [0u8; 1]);
            self.owed = false;
            return Heard::Answer(
                self.answer
                    .lock()
                    .take()
                    .unwrap_or(Err(Unsaved::Silent(Error::Io))),
            );
        }
        if let (Some(bell), true) = (&mut self.bell, pressed) {
            let _ = bell.read(&mut [0u8; 64]);
            return Heard::Press;
        }
        Heard::Nothing
    }

    fn no_server(&mut self) -> bool {
        [SERVER, FILES]
            .iter()
            .all(|name| matches!(fs::metadata(name), Err(Error::NotFound)))
    }

    /// A process that has ended and is not reaped yet runs no longer. One that cannot be looked at is
    /// taken for running: whoever waits for it has a bound.
    fn runs(&mut self, pid: u32) -> bool {
        match procs::row(pid) {
            Ok(None) => false,
            Ok(Some(row)) => row.state != procs::State::Zombie,
            Err(_) => true,
        }
    }

    fn end(&mut self, end: End) -> Option<Error> {
        Some(self.power.write_all(end.word()).err().unwrap_or(Error::Io))
    }
}
