// The thread that waits for the servers. It does one thing after the other, as it is told. What each of them is stands in pool/work.rs, and here the kernel's calls for it.

use alloc::vec::Vec;
use core::ptr::null;
use core::sync::atomic::{AtomicI64, AtomicU32, Ordering::{Acquire, Release}};

use board_read::pool::course::Job;
use board_read::pool::work::{how, Control, Kernel, Worker};
use board_read::{Session as _, SHUT};
use fshalt::carry::Answer;
use fshalt::device::FileServer;
use libthyla_rs::err::Error;
use libthyla_rs::sync::Mutex;
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::torpor::{self, WaitResult};
use libthyla_rs::{t_attach_9p_srv, t_burrow_attach, t_close, t_fstat, t_fsync, t_open, t_open_create, t_pread, t_pwrite, t_readdir, t_rename, t_unlink, t_wstat_size, thread};

use crate::machine::Machine;

const _: () = {
    use libthyla_rs as k;
    assert!(how::READ == k::T_OREAD && how::WRITE == k::T_OWRITE && how::BOTH == k::T_ORDWR && how::PATH == k::T_OPATH && how::NEW == k::T_OEXCL);
    assert!(how::DIR == k::T_WALK_CREATE_DMDIR && how::REMOVE_DIR == k::T_UNLINK_REMOVEDIR && how::ROOT == k::T_WALK_OPEN_FROM_ROOT && how::LOOSE == k::T_ATTACH_9P_LOOSE);
};

const STACK: u64 = 64 * 1024;
const TENTH: Duration = Duration::from_millis(100);

/// Whose the desk is: the worker's while something is asked for, and the other thread's else.
const FREE: u32 = 0;
const ASKED: u32 = 1;
const DONE: u32 = 2;

struct Desk {
    turn: AtomicU32,
    /// What is asked for, the answer, and the bytes that go with either.
    paper: Mutex<(Job, i64, Vec<u8>)>,
    /// The partition that is open, or a number below 0.
    part: AtomicI64,
}

static DESK: Desk = Desk { turn: AtomicU32::new(FREE), paper: Mutex::new((Job::Close, 0, Vec::new())), part: AtomicI64::new(SHUT) };

/// Whether the thread was started. Once in a program's life.
pub fn start() -> bool {
    // SAFETY: the kernel picks the address.
    let stack = unsafe { t_burrow_attach(STACK) };
    // SAFETY: the stack is that thread's alone and is never unmapped, and `works` never returns.
    stack >= 0 && unsafe { thread::spawn_raw(works as *const () as u64, stack as u64 + STACK, 0, 0) }.is_ok()
}

pub fn begin(job: Job, room: Vec<u8>) {
    *DESK.paper.lock() = (job, 0, room);
    DESK.turn.store(ASKED, Release);
    let _ = torpor::wake_one(&DESK.turn);
}

/// The answer, waited for a tenth of a second and no longer. Whoever counts these waits has to get whole ones.
pub fn answer() -> Option<(i64, Vec<u8>)> {
    let done = || DESK.turn.load(Acquire) == DONE;
    if !done() && !matches!(torpor::wait(&DESK.turn, ASKED, Some(TENTH)), Ok(WaitResult::TimedOut)) && !done() {
        let _ = sleep(TENTH);
    }
    done().then(|| {
        let mut paper = DESK.paper.lock();
        DESK.turn.store(FREE, Release);
        (paper.1, core::mem::take(&mut paper.2))
    })
}

pub fn part() -> i64 {
    DESK.part.load(Acquire)
}

extern "C" fn works(_: u64) -> ! {
    let mut worker = Worker::new(Calls(Machine::new()));
    loop {
        let turn = DESK.turn.load(Acquire);
        if turn != ASKED {
            if torpor::wait(&DESK.turn, turn, None).is_err() {
                let _ = sleep(TENTH);
            }
            continue;
        }
        let (job, mut room) = {
            let mut paper = DESK.paper.lock();
            (core::mem::replace(&mut paper.0, Job::Close), core::mem::take(&mut paper.2))
        };
        let n = worker.does(&job, &mut room);
        DESK.part.store(worker.part(), Release);
        {
            let mut paper = DESK.paper.lock();
            (paper.1, paper.2) = (n, room);
        }
        DESK.turn.store(DONE, Release);
        let _ = torpor::wake_one(&DESK.turn);
    }
}

struct Calls(Machine);

// SAFETY of the calls below: each pointer goes with the length of its own slice, and each descriptor is this thread's or below 0, which the kernel refuses.
impl Kernel for Calls {
    type Control = Halt;
    fn card(&mut self) -> [&mut i64; 4] {
        let Machine { parts: [two, three], session: [connection, root], .. } = &mut self.0;
        [two, three, root, connection]
    }
    fn attach_card(&mut self) -> bool {
        self.0.attach()
    }
    fn take(&mut self, which: usize, how: u32) -> Option<u64> {
        self.0.take(which, how)
    }
    fn card_says(&mut self, room: &mut [u8]) -> Option<usize> {
        self.0.card_says(room)
    }
    fn attach(&mut self, connection: i64, how: u64) -> i64 {
        unsafe { t_attach_9p_srv(connection, null(), 0, 0, how) }
    }
    fn open(&mut self, at: i64, path: &str, how: u32) -> i64 {
        unsafe { t_open(at, path.as_ptr(), path.len(), how) }
    }
    fn create(&mut self, at: i64, path: &str, how: u32, mode: u32) -> i64 {
        unsafe { t_open_create(at, path.as_ptr(), path.len(), how, mode) }
    }
    fn close(&mut self, fd: i64) -> i64 {
        unsafe { t_close(fd) }
    }
    fn write(&mut self, fd: i64, from: &[u8], at: u64) -> i64 {
        unsafe { t_pwrite(fd, from.as_ptr(), from.len(), at as i64) }
    }
    fn read(&mut self, fd: i64, into: &mut [u8], at: u64) -> i64 {
        unsafe { t_pread(fd, into.as_mut_ptr(), into.len(), at as i64) }
    }
    fn length(&mut self, fd: i64, size: u64) -> i64 {
        unsafe { t_wstat_size(fd, size) }
    }
    fn sync(&mut self, fd: i64) -> i64 {
        unsafe { t_fsync(fd, 0) }
    }
    fn stat(&mut self, fd: i64, record: &mut [u64; 11]) -> i64 {
        unsafe { t_fstat(fd, record.as_mut_ptr().cast()) }
    }
    fn list(&mut self, fd: i64, into: &mut [u8]) -> i64 {
        unsafe { t_readdir(fd, into.as_mut_ptr(), into.len()) }
    }
    fn rename(&mut self, (here, old): (i64, &str), (there, new): (i64, &str)) -> i64 {
        unsafe { t_rename(here, old.as_ptr(), old.len(), there, new.as_ptr(), new.len()) }
    }
    fn remove(&mut self, at: i64, name: &str, how: u32) -> i64 {
        unsafe { t_unlink(at, name.as_ptr(), name.len(), how) }
    }
    fn control(&mut self) -> Result<Halt, i64> {
        FileServer::new().map(Halt).map_err(errno)
    }
}

struct Halt(FileServer);

fn errno(e: Error) -> i64 {
    -(e.as_errno() as i64)
}

impl Control for Halt {
    fn pid(&self) -> Result<Option<u32>, i64> {
        self.0.pid().map_err(errno)
    }
    fn halt(&self) -> Result<(), i64> {
        match self.0.halt() {
            Answer::Saved => Ok(()),
            Answer::Wedged => Err(errno(Error::ReadOnlyFilesystem)),
            Answer::Failed(e) | Answer::Other(e) => Err(errno(e)),
        }
    }
}
