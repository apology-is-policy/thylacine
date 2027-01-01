// The thread that waits for the servers. It does one thing after the other, as it is told, and knows nothing of the course (pool/course.rs).

use alloc::vec::Vec;
use core::ptr::null;
use core::sync::atomic::{AtomicI64, AtomicU32, Ordering::{Acquire, Release}};

use board_read::pool::course::Job;
use board_read::Session as _;
use fshalt::carry::Answer;
use fshalt::device::FileServer;
use libthyla_rs::err::Error;
use libthyla_rs::sync::Mutex;
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::torpor::{self, WaitResult};
use libthyla_rs::{
    t_attach_9p_srv, t_burrow_attach, t_close, t_fstat, t_fsync, t_open, t_open_create, t_pread, t_pwrite, t_readdir, t_rename, t_unlink, t_wstat_size, thread, T_ATTACH_9P_LOOSE, T_OEXCL, T_OPATH,
    T_ORDWR, T_OREAD, T_OWRITE, T_UNLINK_REMOVEDIR, T_WALK_CREATE_DMDIR, T_WALK_OPEN_FROM_ROOT,
};

use crate::machine::{Machine, SHUT};

const FILES: &str = "/srv/stratum-fs";
const STACK: u64 = 64 * 1024;
const TENTH: Duration = Duration::from_millis(100);
const IO: i64 = -5;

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
    let mut open = Open { card: Machine::new(), pool: SHUT, file: SHUT };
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
        let n = open.does(&job, &mut room);
        DESK.part.store(open.card.parts.into_iter().find(|fd| *fd >= 0).unwrap_or(SHUT), Release);
        {
            let mut paper = DESK.paper.lock();
            (paper.1, paper.2) = (n, room);
        }
        DESK.turn.store(DONE, Release);
        let _ = torpor::wake_one(&DESK.turn);
    }
}

/// All that this thread has open, or SHUT.
struct Open {
    card: Machine,
    /// The root of the session with the pool's server.
    pool: i64,
    file: i64,
}

/// What the last one of a name's users hears of it. Nobody else does.
fn close(fd: &mut i64) -> i64 {
    match core::mem::replace(fd, SHUT) {
        // SAFETY: a descriptor of this thread's, and this was its only name.
        fd if fd >= 0 => unsafe { t_close(fd) },
        _ => 0,
    }
}

/// A new descriptor, or an errno. Only the first is kept: 0, or that errno.
fn keep(place: &mut i64, fd: i64) -> i64 {
    if fd >= 0 {
        *place = fd;
    }
    fd.min(0)
}

/// The first one that is no good answer.
fn worst(all: impl IntoIterator<Item = i64>) -> i64 {
    all.into_iter().find(|n| *n < 0).unwrap_or(0)
}

// SAFETY of the calls below: each pointer goes with the length of its own slice, and each descriptor is this thread's or below 0, which the kernel refuses.
impl Open {
    fn does(&mut self, job: &Job, room: &mut [u8]) -> i64 {
        match job {
            Job::Card => if self.card.attach() { 0 } else { IO },
            Job::Part { which, write } => match self.card.take(*which, if *write { T_ORDWR } else { T_OREAD }) {
                Some(bytes) => bytes as i64,
                None => self.card.parts[*which].min(IO),
            },
            Job::PartClose => worst(self.card.parts.each_mut().map(close)),
            Job::Health => self.card.card_says(room).map_or(IO, |n| n as i64),
            Job::CardClose => {
                let parts = worst(self.card.parts.each_mut().map(close));
                let [server, root] = &mut self.card.session;
                worst([parts, close(root), close(server)])
            }
            Job::Pool => {
                let mut server = self::open(T_WALK_OPEN_FROM_ROOT, FILES, T_ORDWR);
                let n = match server {
                    0.. => keep(&mut self.pool, unsafe { t_attach_9p_srv(server, null(), 0, 0, T_ATTACH_9P_LOOSE) }),
                    n => n,
                };
                worst([n, close(&mut server)])
            }
            Job::Create { path, dir, mode } => {
                let (how, mode) = if *dir { (T_OREAD, mode | T_WALK_CREATE_DMDIR) } else { (T_OWRITE | T_OEXCL, *mode) };
                let path = below(path);
                keep(&mut self.file, unsafe { t_open_create(self.pool, path.as_ptr(), path.len(), how, mode) })
            }
            Job::Open { path, write } => keep(&mut self.file, self::open(self.pool, below(path), if *write { T_OWRITE } else { T_OREAD })),
            Job::Write(at) => unsafe { t_pwrite(self.file, room.as_ptr(), room.len(), *at as i64) },
            Job::Read(at) => unsafe { t_pread(self.file, room.as_mut_ptr(), room.len(), *at as i64) },
            Job::Length(size) => unsafe { t_wstat_size(self.file, *size) },
            Job::Sync => unsafe { t_fsync(self.file, 0) },
            Job::Stat => {
                // The kernel wants its record at a multiple of eight.
                let mut record = [0u64; 11];
                let n = unsafe { t_fstat(self.file, record.as_mut_ptr().cast()) };
                room.chunks_exact_mut(8).zip(record).for_each(|(to, from)| to.copy_from_slice(&from.to_le_bytes()));
                n
            }
            Job::List => unsafe { t_readdir(self.file, room.as_mut_ptr(), room.len()) },
            Job::Close => close(&mut self.file),
            Job::Rename(from, to) => {
                let ((mut here, old), (mut there, new)) = (self.folder(from), self.folder(to));
                let n = match worst([here, there]) {
                    0 => unsafe { t_rename(here, old.as_ptr(), old.len(), there, new.as_ptr(), new.len()) },
                    n => n,
                };
                worst([n, close(&mut here), close(&mut there)])
            }
            Job::Remove { path, dir } => {
                let (mut folder, name) = self.folder(path);
                let n = match folder {
                    0.. => unsafe { t_unlink(folder, name.as_ptr(), name.len(), if *dir { T_UNLINK_REMOVEDIR } else { 0 }) },
                    n => n,
                };
                worst([n, close(&mut folder)])
            }
            Job::PoolClose => worst([close(&mut self.file), close(&mut self.pool)]),
            Job::Halt(pid) => halt(*pid).unwrap_or_else(|e| IO.min(-(e.as_errno() as i64))),
        }
    }

    /// The folder that the last part of `path` is in, to work in and not to read, and that part.
    fn folder<'a>(&self, path: &'a str) -> (i64, &'a str) {
        let (folder, name) = path.rsplit_once('/').unwrap_or(("", path));
        (self::open(self.pool, below(folder), T_OPATH), name)
    }
}

/// A path of the pool's as its root has it.
fn below(path: &str) -> &str {
    match path.trim_start_matches('/') {
        "" => ".",
        path => path,
    }
}

fn open(at: i64, path: &str, how: u32) -> i64 {
    unsafe { t_open(at, path.as_ptr(), path.len(), how) }
}

/// It is asked once, and only when it is the one that was started here.
fn halt(pid: u32) -> Result<i64, Error> {
    let server = FileServer::new()?;
    if server.pid()? != Some(pid) {
        return Err(Error::NoSuchProcess);
    }
    match server.halt() {
        Answer::Saved => Ok(0),
        Answer::Wedged => Err(Error::ReadOnlyFilesystem),
        Answer::Failed(e) | Answer::Other(e) => Err(e),
    }
}
