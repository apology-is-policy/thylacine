//! The kernel's side of the C library's system calls, for the threads of one process on a
//! machine of wire.rs: descriptors, open files, the marks of kernel/dev9p.c.
use super::wire::*;
use super::*;
use std::cell::RefCell;
use std::collections::VecDeque;
use std::sync::atomic::{AtomicBool, AtomicU64, Ordering};
use std::sync::{Arc, Mutex, MutexGuard};
use std::time::Duration as Wait;

const ASK: u64 = p9::P9_DATA_ASK;
const NOWAIT: u64 = p9::P9_DATA_NOWAIT;
/// What a frame of 32 KiB carries, after the header of an Rread and of a Twrite.
const READ_MAX: usize = 32768 - 11;
const WRITE_MAX: usize = 32768 - 23;
const OINTR: u32 = 0x2000;
const PATIENCE: Wait = Wait::from_secs(10);

const ENOENT: i64 = -2;
const EINTR: i64 = -4;
const EIO: i64 = -5;
const EBADF: i64 = -9;
const EAGAIN: i64 = -11;
const EINVAL: i64 = -22;
const EMFILE: i64 = -24;
const ENOTSOCK: i64 = -88;
const EMSGSIZE: i64 = -90;

/// A socket that is no conversation: an end of a pair, or a connection that accept(2) gave
/// for AF_UNIX. The test is the other side.
#[derive(Default)]
pub struct End {
    pub accepted: bool,
    pub largest: u32,
    pub came: VecDeque<Vec<u8>>,
    pub sent: Vec<Vec<u8>>,
}

struct Open {
    fid: u32,
    end: Option<End>,
    /// The server answers for its readiness (QTPOLL).
    asks: bool,
    /// A note may end a read or write of it, once that is known.
    slow: Option<bool>,
    omode: u32,
    nonblock: bool,
    at: u64,
    /// What was mounted at /net when it was opened.
    dev: u64,
}

struct Fd {
    open: Arc<Mutex<Open>>,
    cloexec: bool,
}

pub struct Kernel {
    pub us: Box9,
    /// The machine at the other end of the cable, and whether it stands still.
    pub them: Option<Box9>,
    pub still: bool,
    /// What stands at /net/dns is another server's, and says this. It answers a write once
    /// it is not busy.
    pub other: Option<&'static [u8]>,
    pub busy: bool,
    fds: Vec<Option<Fd>>,
    /// The numbers of opens that are under way.
    taken: Vec<usize>,
    /// How many descriptors the process may have.
    pub limit: usize,
    /// The device number of what is mounted at /net.
    pub mount: Option<u64>,
    /// Its server is gone.
    pub dead: bool,
    /// Mappings and system calls, for the tests that count them.
    pub mapped: i32,
    pub calls: Vec<&'static str>,
    /// What another thread does just before the next open of a path with this end, or the
    /// next "read", "write", "stat" of a descriptor, or "nonblock".
    pub before: Option<(&'static str, Box<dyn FnOnce(&Proc)>)>,
}

/// Its parts share memory without locks; they never leave the one mutex.
pub struct Whole(pub Kernel);
unsafe impl Send for Whole {}

#[derive(Clone)]
pub struct Proc {
    whole: Arc<Mutex<Whole>>,
    /// A note is there for this thread.
    pub note: Arc<AtomicBool>,
    /// How often it has looked in vain at what it waits for.
    looks: Arc<AtomicU64>,
    /// Somebody asked for its end: pthread_cancel(3).
    pub cancelled: Arc<AtomicBool>,
}

thread_local! {
    static HERE: RefCell<Option<Proc>> = const { RefCell::new(None) };
}

/// This thread's own.
pub fn here() -> Proc {
    HERE.with(|h| h.borrow().clone())
        .expect("this thread is of no process")
}

impl Kernel {
    pub fn turn(&mut self) {
        self.us.turn();
        if let (Some(t), false) = (&mut self.them, self.still) {
            t.turn();
        }
    }

    fn open_of(&self, fd: i32) -> Option<Arc<Mutex<Open>>> {
        let f = self.fds.get(usize::try_from(fd).ok()?)?.as_ref()?;
        Some(f.open.clone())
    }

    fn free(&mut self, from: usize) -> Option<usize> {
        let i = (from..self.limit)
            .find(|i| !self.taken.contains(i) && self.fds.get(*i).is_none_or(|f| f.is_none()))?;
        while self.fds.len() <= i {
            self.fds.push(None);
        }
        Some(i)
    }

    fn put(&mut self, fd: usize, f: Fd) {
        if let Some(old) = self.fds[fd].replace(f) {
            self.drop_fd(old);
        }
    }

    fn drop_fd(&mut self, f: Fd) {
        if let Some(o) = Arc::into_inner(f.open) {
            let o = o.into_inner().unwrap();
            if o.end.is_none() {
                self.us.close(o.fid);
            }
        }
    }

    pub fn open_fds(&self) -> usize {
        self.fds.iter().flatten().count()
    }

    pub fn cloexec(&self, fd: i32) -> bool {
        self.fds[fd as usize].as_ref().unwrap().cloexec
    }
}

impl Proc {
    /// Each of its threads passes netd's time, so that is everybody's.
    pub fn new(us: Box9, them: Option<Box9>) -> Proc {
        libthyla_rs::time::go_on();
        libthyla_rs::random_from_the_machine();
        let k = Kernel {
            us,
            them,
            still: false,
            other: None,
            busy: false,
            fds: (0..3).map(|_| None).collect(),
            taken: Vec::new(),
            limit: 1024,
            mount: Some(7),
            dead: false,
            mapped: 0,
            calls: Vec::new(),
            before: None,
        };
        let p = Proc {
            whole: Arc::new(Mutex::new(Whole(k))),
            note: Arc::default(),
            looks: Arc::default(),
            cancelled: Arc::default(),
        };
        p.enter();
        p
    }

    /// This thread is one of the process' from now on, with notes of its own.
    pub fn enter(&self) {
        HERE.with(|h| *h.borrow_mut() = Some(self.clone()));
    }

    pub fn thread<T: Send + 'static>(
        &self,
        f: impl FnOnce() -> T + Send + 'static,
    ) -> (Proc, std::thread::JoinHandle<T>) {
        let p = Proc {
            whole: self.whole.clone(),
            note: Arc::default(),
            looks: Arc::default(),
            cancelled: Arc::default(),
        };
        let q = p.clone();
        let t = std::thread::spawn(move || {
            q.enter();
            f()
        });
        (p, t)
    }

    /// Until this thread, another's, stands in a wait and has looked in vain at what there is
    /// now: the first of the two looks may have begun before.
    pub fn waits(&self) {
        let (t0, n) = (Instant::now(), self.looks.load(Ordering::SeqCst));
        while self.looks.load(Ordering::SeqCst) < n + 2 {
            assert!(t0.elapsed() < PATIENCE, "it does not wait");
            std::thread::sleep(Wait::from_micros(100));
        }
    }

    /// The flag and nothing else: the kernel has no note for SIGCANCEL, so a wait goes on.
    pub fn cancel(&self) {
        self.cancelled.store(true, Ordering::SeqCst);
    }

    pub fn lock(&self) -> MutexGuard<'_, Whole> {
        self.whole.lock().unwrap_or_else(|e| e.into_inner())
    }

    /// Let time pass until `f` holds.
    pub fn until(&self, what: &str, mut f: impl FnMut(&mut Kernel) -> bool) {
        let t0 = std::time::Instant::now();
        loop {
            let mut w = self.lock();
            w.0.turn();
            if f(&mut w.0) {
                return;
            }
            drop(w);
            assert!(t0.elapsed() < PATIENCE, "it never came true: {what}");
            std::thread::sleep(Wait::from_micros(100));
        }
    }

    pub fn turns(&self, n: usize) {
        for _ in 0..n {
            self.lock().0.turn();
        }
    }

    /// The kernel's file_is_slow: by its type, the file is a socket, a FIFO or a
    /// character device.
    fn slow(&self, f: &Mutex<Open>) -> bool {
        let mut o = f.lock().unwrap();
        let fid = o.fid;
        *o.slow.get_or_insert_with(|| {
            let mode = self.lock().0.us.mode(fid);
            [0o140000, 0o010000, 0o020000].contains(&(mode & 0o170000))
        })
    }

    /// The answer of a request that may take a while. A note ends the wait by a flush,
    /// unless the answer beat it.
    fn answer(&self, tag: u16, notes: bool) -> Result<Vec<u8>, i64> {
        let t0 = std::time::Instant::now();
        loop {
            let mut w = self.lock();
            let k = &mut w.0;
            k.turn();
            let mut got = k.us.answer(tag);
            let mut ends = false;
            if got.is_none() && notes && self.note.swap(false, Ordering::SeqCst) {
                k.us.flush(tag);
                got = k.us.answer(tag);
                ends = true;
            }
            drop(w);
            if let Some(r) = got {
                return r.map_err(|e| -(e as i64));
            }
            if ends {
                return Err(EINTR);
            }
            assert!(t0.elapsed() < PATIENCE, "a system call never returned");
            self.looks.fetch_add(1, Ordering::SeqCst);
            std::thread::sleep(Wait::from_micros(100));
        }
    }

    /// A descriptor for a socket of the other kind.
    pub fn open_end(&self, end: End) -> i32 {
        let k = &mut self.lock().0;
        let slot = k.free(0).unwrap();
        let open = Open {
            fid: u32::MAX,
            end: Some(end),
            asks: false,
            slow: None,
            omode: 2,
            nonblock: false,
            at: 0,
            dev: 3,
        };
        let open = Arc::new(Mutex::new(open));
        k.put(
            slot,
            Fd {
                open,
                cloexec: false,
            },
        );
        slot as i32
    }

    pub fn end<T>(&self, fd: i32, f: impl FnOnce(&mut End) -> T) -> T {
        f(self.file(fd).unwrap().lock().unwrap().end.as_mut().unwrap())
    }

    /// A descriptor for a file that is no conversation.
    pub fn open_plain(&self, path: &str) -> i32 {
        self.open(path, 0).unwrap() as i32
    }

    fn file(&self, fd: i32) -> Result<Arc<Mutex<Open>>, i64> {
        self.lock().0.open_of(fd).ok_or(EBADF)
    }

    fn between(&self, what: &str) {
        let f = {
            let k = &mut self.lock().0;
            let now = matches!(&k.before, Some((end, _)) if what.ends_with(end));
            k.before.take_if(|_| now)
        };
        if let Some((_, f)) = f {
            f(self);
        }
    }

    /// An open has its number before the server hears of it.
    fn open(&self, path: &str, omode: u32) -> Result<i64, i64> {
        self.between(path);
        let mut w = self.lock();
        w.0.calls.push("open");
        let slot = w.0.free(0).ok_or(EMFILE)?;
        let rel = path.strip_prefix("/net/").ok_or(ENOENT)?;
        let dev = w.0.mount.ok_or(ENOENT)?;
        if w.0.dead {
            return Err(EIO);
        }
        let (fid, tag) = w.0.us.start_open(rel, omode & 3).map_err(|e| -(e as i64))?;
        w.0.taken.push(slot);
        drop(w);
        let r = self.answer(tag, omode & OINTR != 0);
        let k = &mut self.lock().0;
        k.taken.retain(|&t| t != slot);
        if let Err(e) = r {
            k.us.close(fid);
            return Err(e);
        }
        let open = Open {
            fid,
            end: None,
            asks: r.unwrap()[0] & p9::P9_QTPOLL != 0,
            slow: None,
            omode: omode & 3,
            nonblock: false,
            at: 0,
            dev,
        };
        let open = Arc::new(Mutex::new(open));
        k.put(
            slot,
            Fd {
                open,
                cloexec: false,
            },
        );
        Ok(slot as i64)
    }

    /// What a request at `at` says to the server: `None` for one that ends here.
    fn offset(o: &Open, at: Option<u64>, n: usize) -> Result<Option<u64>, i64> {
        let at = at.unwrap_or(o.at);
        if at >= ASK && !o.asks {
            return Err(ENOTSOCK);
        }
        if n == 0 && at < ASK {
            return Ok(None);
        }
        Ok(Some(if o.asks && o.nonblock {
            at | NOWAIT
        } else {
            at
        }))
    }

    fn read(&self, fd: i32, b: &mut [u8], at: Option<u64>) -> Result<i64, i64> {
        self.between("read");
        let f = self.file(fd)?;
        let (fid, asks, off) = {
            let mut o = f.lock().unwrap();
            let Some(off) = Proc::offset(&o, at, b.len())? else {
                return Ok(0);
            };
            let nonblock = o.nonblock;
            if let Some(end) = &mut o.end {
                assert!(at.is_none(), "a pread of a pair's end");
                let Some(m) = end.came.front_mut() else {
                    assert!(nonblock, "a read would wait for ever");
                    return Err(EAGAIN);
                };
                let n = m.len().min(b.len());
                b[..n].copy_from_slice(&m[..n]);
                m.drain(..n);
                if m.is_empty() {
                    end.came.pop_front();
                }
                return Ok(n as i64);
            }
            (o.fid, o.asks, off)
        };
        if let Some(text) = self.lock().0.other {
            let rest = &text[text.len().min(off as usize)..];
            let n = rest.len().min(b.len());
            b[..n].copy_from_slice(&rest[..n]);
            return Ok(n as i64);
        }
        let n = b.len().min(READ_MAX) as u32;
        let slow = self.slow(&f);
        let tag = {
            let k = &mut self.lock().0;
            k.calls.push("read");
            k.us.start_read(fid, off, n)
        };
        let r = self.answer(tag, slow)?;
        let got = &r[4..];
        assert!(got.len() <= n as usize);
        b[..got.len()].copy_from_slice(got);
        if at.is_none() {
            f.lock().unwrap().at += got.len() as u64;
        }
        Ok(got.len() as i64)
    }

    fn write(&self, fd: i32, b: &[u8], at: Option<u64>) -> Result<i64, i64> {
        self.between("write");
        let f = self.file(fd)?;
        let (fid, asks, mut off) = {
            let mut o = f.lock().unwrap();
            if b.is_empty() {
                return Ok(0);
            }
            let off = Proc::offset(&o, at, b.len())?.unwrap();
            if let Some(end) = &mut o.end {
                assert!(at.is_none(), "a pwrite of a pair's end");
                if !end.accepted && b.len() > end.largest as usize {
                    return Err(EMSGSIZE);
                }
                end.sent.push(b.to_vec());
                return Ok(b.len() as i64);
            }
            (o.fid, o.asks, off)
        };
        let slow = self.slow(&f);
        if self.lock().0.other.is_some() {
            // A note takes the request back: it was never done.
            while self.lock().0.busy {
                if slow && self.note.swap(false, Ordering::SeqCst) {
                    return Err(EINTR);
                }
                self.looks.fetch_add(1, Ordering::SeqCst);
                std::thread::sleep(Wait::from_micros(100));
            }
            f.lock().unwrap().at += b.len() as u64;
            return Ok(b.len() as i64);
        }
        let mut done = 0;
        loop {
            let piece = &b[done..b.len().min(done + WRITE_MAX)];
            let tag = {
                let k = &mut self.lock().0;
                k.calls.push("write");
                k.us.start_write(fid, off, piece)
            };
            match self.answer(tag, slow) {
                Ok(r) => done += count(&r),
                Err(e) if done == 0 => return Err(e),
                Err(_) => break,
            }
            if done == b.len() || !asks || off & NOWAIT != 0 {
                break;
            }
            off = if off < ASK { 0 } else { off } | ASK | p9::P9_DATA_REST;
        }
        if at.is_none() {
            f.lock().unwrap().at += done as u64;
        }
        Ok(done as i64)
    }

    fn stat(&self, fd: i32, path: Option<&str>, st: &mut [u8; 88]) -> Result<i64, i64> {
        if path.is_none() {
            self.between("stat");
        }
        let file = match path {
            None => Some(self.file(fd)?),
            Some(_) => None,
        };
        if let Some(f) = &file {
            let o = f.lock().unwrap();
            if let Some(end) = &o.end {
                let first = end.came.front().map_or(0, |m| m.len()) as u64;
                st[..8].copy_from_slice(&if end.accepted { 0 } else { first }.to_le_bytes());
                st[8..16].copy_from_slice(&(fd as u64 + 0x100).to_le_bytes());
                st[40..44].copy_from_slice(&0o140600u32.to_le_bytes());
                st[56..60].copy_from_slice(&end.largest.to_le_bytes());
                st[80..88].copy_from_slice(&o.dev.to_le_bytes());
                return Ok(0);
            }
        }
        let k = &mut self.lock().0;
        k.calls.push("stat");
        if k.dead {
            return Err(EIO);
        }
        let fid = match (&file, path) {
            (Some(f), _) => f.lock().unwrap().fid,
            (_, p) => {
                let rel = p.unwrap().strip_prefix("/net/").ok_or(ENOENT)?;
                k.mount.ok_or(ENOENT)?;
                k.us.walk(rel).map_err(|e| -(e as i64))?
            }
        };
        let r = k.us.stat(fid);
        st[..8].copy_from_slice(&r[49..57]);
        st[8..16].copy_from_slice(&r[13..21]);
        st[40..44].copy_from_slice(&r[21..25]);
        st[52] = r[8];
        // A descriptor keeps the device it was opened on.
        let dev = match &file {
            Some(f) => f.lock().unwrap().dev,
            None => k.mount.unwrap(),
        };
        st[80..88].copy_from_slice(&dev.to_le_bytes());
        if path.is_some() {
            k.us.close(fid);
        }
        Ok(0)
    }

    fn poll(&self, p: &mut [PollFd], ms: i32) -> Result<i64, i64> {
        let t0 = std::time::Instant::now();
        loop {
            let mut hits = 0;
            {
                let k = &mut self.lock().0;
                k.calls.push("poll");
                k.turn();
                for f in p.iter_mut() {
                    f.revents = match k.open_of(f.fd) {
                        None => POLLNVAL,
                        Some(o) => {
                            let (fid, asks) = {
                                let o = o.lock().unwrap();
                                (o.fid, o.asks)
                            };
                            let now = if asks {
                                k.us.ready(fid)
                            } else {
                                POLLIN | POLLOUT
                            };
                            now & (f.events | POLLERR | POLLHUP)
                        }
                    };
                    hits += (f.revents != 0) as i64;
                }
            }
            if hits > 0 || (ms >= 0 && t0.elapsed() >= Wait::from_millis(ms as u64)) {
                return Ok(hits);
            }
            if self.note.swap(false, Ordering::SeqCst) {
                return Err(EINTR);
            }
            assert!(t0.elapsed() < PATIENCE, "a poll never returned");
            self.looks.fetch_add(1, Ordering::SeqCst);
            std::thread::sleep(Wait::from_micros(200));
        }
    }

    fn dup(&self, fd: i32, to: i64, flags: i64) -> Result<i64, i64> {
        let k = &mut self.lock().0;
        let open = k.open_of(fd).ok_or(EBADF)?;
        let to = usize::try_from(to).map_err(|_| EINVAL)?;
        let slot = if flags & 2 != 0 {
            k.free(to).ok_or(EMFILE)?
        } else {
            assert!(to < k.fds.len());
            to
        };
        let cloexec = flags & 1 != 0;
        k.put(slot, Fd { open, cloexec });
        Ok(slot as i64)
    }
}

pub const POLLNVAL: u16 = 0x20;

#[repr(C)]
pub struct PollFd {
    pub fd: i32,
    pub events: u16,
    pub revents: u16,
}

// ---- the way in from ../pouch-net.c

fn flat(r: Result<i64, i64>) -> i64 {
    r.unwrap_or_else(|e| e)
}

unsafe fn text<'a>(p: *const u8, n: usize) -> &'a str {
    std::str::from_utf8(std::slice::from_raw_parts(p, n)).unwrap()
}

#[no_mangle]
unsafe extern "C-unwind" fn k_open(path: *const u8, n: usize, omode: u32) -> i64 {
    flat(here().open(text(path, n), omode))
}

#[no_mangle]
extern "C-unwind" fn k_close(fd: i32) -> i64 {
    let p = here();
    let k = &mut p.lock().0;
    k.calls.push("close");
    let f = usize::try_from(fd)
        .ok()
        .and_then(|i| k.fds.get_mut(i)?.take());
    match f {
        Some(f) => {
            k.drop_fd(f);
            0
        }
        None => EBADF,
    }
}

#[no_mangle]
unsafe extern "C-unwind" fn k_read(fd: i32, b: *mut u8, n: usize, at: i64, positioned: i32) -> i64 {
    let mut none = [0u8; 1];
    let b = if n == 0 {
        &mut none[..0]
    } else {
        std::slice::from_raw_parts_mut(b, n)
    };
    flat(here().read(fd, b, (positioned != 0).then_some(at as u64)))
}

#[no_mangle]
unsafe extern "C-unwind" fn k_write(
    fd: i32,
    b: *const u8,
    n: usize,
    at: i64,
    positioned: i32,
) -> i64 {
    let b = if n == 0 {
        &[][..]
    } else {
        std::slice::from_raw_parts(b, n)
    };
    flat(here().write(fd, b, (positioned != 0).then_some(at as u64)))
}

#[no_mangle]
unsafe extern "C-unwind" fn k_stat(fd: i32, path: *const u8, n: usize, st: *mut [u8; 88]) -> i64 {
    let path = (!path.is_null()).then(|| text(path, n));
    flat(here().stat(fd, path, &mut *st))
}

#[no_mangle]
unsafe extern "C-unwind" fn k_poll(p: *mut PollFd, n: usize, ms: i32) -> i64 {
    // No entries is a sleep, and may come with no array.
    let p = if n == 0 {
        &mut []
    } else {
        std::slice::from_raw_parts_mut(p, n)
    };
    flat(here().poll(p, ms))
}

#[no_mangle]
extern "C-unwind" fn k_nonblock(fd: i32, on: i32) -> i64 {
    here().between("nonblock");
    match here().file(fd) {
        Ok(f) => {
            f.lock().unwrap().nonblock = on != 0;
            0
        }
        Err(e) => e,
    }
}

#[no_mangle]
extern "C-unwind" fn k_dup(fd: i32, to: i64, flags: i64) -> i64 {
    flat(here().dup(fd, to, flags))
}

/// `set` is the new close-on-exec flag, or -1 to ask.
#[no_mangle]
extern "C-unwind" fn k_flags(fd: i32, set: i64) -> i64 {
    let p = here();
    let k = &mut p.lock().0;
    let Some(o) = k.open_of(fd) else {
        return EBADF;
    };
    let f = k.fds[fd as usize].as_mut().unwrap();
    if set >= 0 {
        f.cloexec = set != 0;
        return 0;
    }
    let o = o.lock().unwrap();
    f.cloexec as i64 | (o.omode as i64) << 8 | if o.nonblock { 0x400 } else { 0 }
}

#[no_mangle]
extern "C-unwind" fn k_devclass(fd: i32) -> i64 {
    match here().file(fd) {
        Ok(f) => match &f.lock().unwrap().end {
            Some(end) => if end.accepted { b's' } else { b'y' }.into(),
            None => b'9'.into(),
        },
        Err(e) => e,
    }
}

/// Who is at the other end: the kernel says -1 to whatever is no /srv connection.
#[no_mangle]
unsafe extern "C-unwind" fn k_peer(fd: i32, info: *mut [u32; 10]) -> i64 {
    match here().file(fd) {
        Ok(f) if f.lock().unwrap().end.as_ref().is_some_and(|e| e.accepted) => {
            *info = [77, 0, 0, 0, 0, 1, 1000, 1001, 0, 0];
            0
        }
        _ => -1,
    }
}

#[no_mangle]
extern "C-unwind" fn k_cancelled() -> i32 {
    here().cancelled.load(Ordering::SeqCst) as i32
}

#[no_mangle]
extern "C-unwind" fn k_unknown(n: i64) -> i64 {
    panic!("the harness has no system call {n}");
}

#[no_mangle]
extern "C-unwind" fn k_now() -> i64 {
    static T0: std::sync::OnceLock<std::time::Instant> = std::sync::OnceLock::new();
    let t0 = T0.get_or_init(std::time::Instant::now);
    1_000_000_000 + t0.elapsed().as_nanos() as i64
}

#[no_mangle]
extern "C-unwind" fn k_mapped(by: i32) {
    here().lock().0.mapped += by;
}
