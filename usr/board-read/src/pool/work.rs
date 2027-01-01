//! What the other thread does of each thing that it is asked for (pool/course.rs): which of the kernel's calls it makes, with what, and what their answers come to. It has both
//! sessions, and knows nothing of the course.

use super::course::Job;
use crate::SHUT;

/// How a name is opened, made or removed, and a session begun: the kernel's own numbers. Whoever makes the calls holds them beside those (src/worker.rs).
pub mod how {
    pub const READ: u32 = 0;
    pub const WRITE: u32 = 1;
    pub const BOTH: u32 = 2;
    /// A folder to work in, and not to read.
    pub const PATH: u32 = 0x80;
    /// A name that is there already is an error.
    pub const NEW: u32 = 0x1000;
    /// Among the rights of a name that is made.
    pub const DIR: u32 = 0x8000_0000;
    pub const REMOVE_DIR: u32 = 0x200;
    /// This one's own files, where a folder is asked for.
    pub const ROOT: i64 = -1;
    /// Each read asks the server.
    pub const LOOSE: u64 = 1;
}

const FILES: &str = "/srv/stratum-fs";
const IO: i64 = -5;
const NOBODY: i64 = -3;

/// The kernel's calls as they are, each with its own answer, and what is there for the card already (src/machine.rs).
pub trait Kernel {
    type Control: Control;
    /// The two partitions, then the root of the session with the card's server, then the connection: what is closed first stands first.
    fn card(&mut self) -> [&mut i64; 4];
    /// The session with the card's server, into the last two of these.
    fn attach_card(&mut self) -> bool;
    /// A partition, into its place, and an errno as well: how many bytes it has.
    fn take(&mut self, which: usize, how: u32) -> Option<u64>;
    fn card_says(&mut self, room: &mut [u8]) -> Option<usize>;
    fn attach(&mut self, connection: i64, how: u64) -> i64;
    fn open(&mut self, at: i64, path: &str, how: u32) -> i64;
    fn create(&mut self, at: i64, path: &str, how: u32, mode: u32) -> i64;
    fn close(&mut self, fd: i64) -> i64;
    fn write(&mut self, fd: i64, from: &[u8], at: u64) -> i64;
    fn read(&mut self, fd: i64, into: &mut [u8], at: u64) -> i64;
    fn length(&mut self, fd: i64, size: u64) -> i64;
    fn sync(&mut self, fd: i64) -> i64;
    fn stat(&mut self, fd: i64, record: &mut [u64; 11]) -> i64;
    fn list(&mut self, fd: i64, into: &mut [u8]) -> i64;
    fn rename(&mut self, from: (i64, &str), to: (i64, &str)) -> i64;
    fn remove(&mut self, at: i64, name: &str, how: u32) -> i64;
    /// The control tree of the pool's server, over a connection that goes with it.
    fn control(&mut self) -> Result<Self::Control, i64>;
}

/// An error is an errno below 0.
pub trait Control {
    /// By its own word. None: that names no process.
    fn pid(&self) -> Result<Option<u32>, i64>;
    /// It saves everything, and stops.
    fn halt(&self) -> Result<(), i64>;
}

/// All that the other thread has open, or SHUT.
pub struct Worker<K: Kernel> {
    pub kernel: K,
    /// The root of the session with the pool's server.
    pool: i64,
    file: i64,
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

/// A path of the pool's as its root has it.
fn below(path: &str) -> &str {
    match path.trim_start_matches('/') {
        "" => ".",
        path => path,
    }
}

impl<K: Kernel> Worker<K> {
    pub const fn new(kernel: K) -> Worker<K> {
        Worker { kernel, pool: SHUT, file: SHUT }
    }

    /// The partition that is open, or SHUT.
    pub fn part(&mut self) -> i64 {
        let [two, three, ..] = self.kernel.card();
        [*two, *three].into_iter().find(|fd| *fd >= 0).unwrap_or(SHUT)
    }

    pub fn does(&mut self, job: &Job, room: &mut [u8]) -> i64 {
        match job {
            Job::Card => if self.kernel.attach_card() { 0 } else { IO },
            Job::Part { which, write } => match self.kernel.take(*which, if *write { how::BOTH } else { how::READ }) {
                Some(bytes) => bytes as i64,
                None => (*self.kernel.card()[*which]).min(IO),
            },
            Job::PartClose => self.of_card(2),
            Job::Health => self.kernel.card_says(room).map_or(IO, |n| n as i64),
            Job::CardClose => self.of_card(4),
            Job::Pool => {
                let connection = self.kernel.open(how::ROOT, FILES, how::BOTH);
                if connection < 0 {
                    return connection;
                }
                let root = self.kernel.attach(connection, how::LOOSE);
                worst([keep(&mut self.pool, root), self.kernel.close(connection)])
            }
            Job::Create { path, dir, mode } => {
                let (how, mode) = if *dir { (how::READ, mode | how::DIR) } else { (how::WRITE | how::NEW, *mode) };
                let fd = self.kernel.create(self.pool, below(path), how, mode);
                keep(&mut self.file, fd)
            }
            Job::Open { path, write } => {
                let fd = self.kernel.open(self.pool, below(path), if *write { how::WRITE } else { how::READ });
                keep(&mut self.file, fd)
            }
            Job::Write(at) => self.kernel.write(self.file, room, *at),
            Job::Read(at) => self.kernel.read(self.file, room, *at),
            Job::Length(size) => self.kernel.length(self.file, *size),
            Job::Sync => self.kernel.sync(self.file),
            Job::Stat => {
                // The kernel wants its record at a multiple of eight.
                let mut record = [0; 11];
                let n = self.kernel.stat(self.file, &mut record);
                room.chunks_exact_mut(8).zip(record).for_each(|(to, from)| to.copy_from_slice(&from.to_le_bytes()));
                n
            }
            Job::List => self.kernel.list(self.file, room),
            Job::Close => self.close_file(),
            Job::Rename(from, to) => {
                let ((here, old), (there, new)) = (self.folder(from), self.folder(to));
                let n = match worst([here, there]) {
                    0 => self.kernel.rename((here, old), (there, new)),
                    n => n,
                };
                worst([n, self.close(here), self.close(there)])
            }
            Job::Remove { path, dir } => {
                let (folder, name) = self.folder(path);
                let n = if folder < 0 { folder } else { self.kernel.remove(folder, name, if *dir { how::REMOVE_DIR } else { 0 }) };
                worst([n, self.close(folder)])
            }
            Job::PoolClose => {
                let file = self.close_file();
                let pool = core::mem::replace(&mut self.pool, SHUT);
                worst([file, self.close(pool)])
            }
            Job::Halt(pid) => self.halt(*pid).map_or_else(|errno| IO.min(errno), |()| 0),
        }
    }

    /// What the last one of a name's users hears of it. Nobody else does.
    fn close(&mut self, fd: i64) -> i64 {
        if fd < 0 { 0 } else { self.kernel.close(fd) }
    }

    fn close_file(&mut self) -> i64 {
        let fd = core::mem::replace(&mut self.file, SHUT);
        self.close(fd)
    }

    /// The first so many of them are closed.
    fn of_card(&mut self, many: usize) -> i64 {
        let mut first = 0;
        for i in 0..many {
            let fd = core::mem::replace(self.kernel.card()[i], SHUT);
            first = worst([first, self.close(fd)]);
        }
        first
    }

    /// The folder that the last part of `path` is in, and that part.
    fn folder<'a>(&mut self, path: &'a str) -> (i64, &'a str) {
        let (folder, name) = path.rsplit_once('/').unwrap_or(("", path));
        (self.kernel.open(self.pool, below(folder), how::PATH), name)
    }

    /// It is asked once, and only when it is the one that was started here.
    fn halt(&mut self, pid: u32) -> Result<(), i64> {
        let server = self.kernel.control()?;
        if server.pid()? != Some(pid) {
            return Err(NOBODY);
        }
        server.halt()
    }
}
