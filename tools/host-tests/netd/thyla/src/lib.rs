//! What netd's server takes from libthyla-rs, on a development machine.
#![allow(clippy::missing_safety_doc)]

pub use ninep;

#[path = "../../../../../usr/lib/libthyla-rs/src/weft.rs"]
pub mod weft;

pub mod time {
    pub use core::time::Duration;

    thread_local! {
        static STOPPED: std::cell::Cell<Option<std::time::Instant>> =
            const { std::cell::Cell::new(None) };
    }

    /// From now on this thread's time stands still but for what this passes of it.
    pub fn pass(ms: u64) {
        let now = Instant::now().0;
        STOPPED.set(Some(now + std::time::Duration::from_millis(ms)));
    }

    /// It goes on by itself again.
    pub fn go_on() {
        STOPPED.set(None);
    }

    #[derive(Copy, Clone)]
    pub struct Instant(std::time::Instant);

    impl Instant {
        /// The same moment as seen from `secs` later, for a test of a deadline.
        pub fn earlier(self, secs: u64) -> Instant {
            Instant(self.0 - std::time::Duration::from_secs(secs))
        }

        pub fn now() -> Instant {
            Instant(STOPPED.get().unwrap_or_else(std::time::Instant::now))
        }

        pub fn elapsed(&self) -> Duration {
            Instant::now().0 - self.0
        }
    }

    pub fn sleep(d: Duration) -> Result<(), ()> {
        match STOPPED.get() {
            Some(t) => STOPPED.set(Some(t + d)),
            None => std::thread::sleep(d),
        }
        Ok(())
    }
}

mod c {
    extern "C" {
        pub fn accept(fd: i32, addr: *mut u8, len: *mut u32) -> i32;
        pub fn fcntl(fd: i32, cmd: i32, ...) -> i32;
        pub fn poll(fds: *mut super::TPollFd, n: usize, ms: i32) -> i32;
        pub fn pipe(fds: *mut i32) -> i32;
        pub fn close(fd: i32) -> i32;
        pub fn read(fd: i32, buf: *mut u8, len: usize) -> isize;
        pub fn write(fd: i32, buf: *const u8, len: usize) -> isize;
    }
}

const ENOSYS: i64 = -38;
const PAGE: usize = 4096;

pub const T_BURROW_PROT_READ: u64 = 1;
pub const T_BURROW_PROT_WRITE: u64 = 2;
pub const T_GID_SYSTEM: u32 = 0;
pub const T_PRINCIPAL_SYSTEM: u32 = 0;
pub const T_OPATH: u32 = 0x80;
pub const T_OREAD: u32 = 0;
pub const T_WALK_OPEN_FROM_ROOT: i64 = -1;

pub unsafe fn t_pipe() -> (i64, i64) {
    let mut fds = [-1i32; 2];
    if c::pipe(fds.as_mut_ptr()) != 0 {
        return (-1, -1);
    }
    (fds[0] as i64, fds[1] as i64)
}

pub unsafe fn t_close(fd: i64) -> i64 {
    c::close(fd as i32) as i64
}

/// EAGAIN has Thylacine's number; no other failure is told apart here.
fn told(n: isize) -> i64 {
    let again = std::io::ErrorKind::WouldBlock;
    if n < 0 && std::io::Error::last_os_error().kind() == again {
        return -11;
    }
    n as i64
}

pub unsafe fn t_read(fd: i64, buf: *mut u8, len: usize) -> i64 {
    told(c::read(fd as i32, buf, len))
}

pub unsafe fn t_write(fd: i64, buf: *const u8, len: usize) -> i64 {
    told(c::write(fd as i32, buf, len))
}

pub unsafe fn t_set_nonblock(fd: i64, on: bool) -> i64 {
    let flag = if cfg!(target_os = "macos") { 4 } else { 0o4000 };
    c::fcntl(fd as i32, 4, if on { flag } else { 0 }) as i64
}

pub unsafe fn t_srv_accept(fd: i64) -> i64 {
    told(c::accept(fd as i32, std::ptr::null_mut(), std::ptr::null_mut()) as isize)
}

/// The kernel's record of a peer, but for what netd does not read.
#[derive(Copy, Clone, Default, Debug)]
pub struct TSrvPeerInfo {
    pub alive: u32,
    pub principal_id: u32,
}

thread_local! {
    static PEERS: std::cell::RefCell<std::collections::VecDeque<Option<(u32, u32)>>> =
        const { std::cell::RefCell::new(std::collections::VecDeque::new()) };
}

/// What the kernel says of the next peers it is asked about, in that order: (alive, principal),
/// or nothing at all. After those each is the system.
pub fn peers(who: &[Option<(u32, u32)>]) {
    PEERS.with(|p| p.borrow_mut().extend(who));
}

/// # Safety
/// `out` is a record to write to.
pub unsafe fn t_srv_peer(_handle: i64, out: *mut TSrvPeerInfo) -> i64 {
    let next = PEERS.with(|p| p.borrow_mut().pop_front());
    match next.unwrap_or(Some((1, T_PRINCIPAL_SYSTEM))) {
        Some((alive, principal_id)) => {
            *out = TSrvPeerInfo {
                alive,
                principal_id,
            };
            0
        }
        None => -1,
    }
}

/// As poll(2)'s own.
#[repr(C)]
#[derive(Copy, Clone, Default, Debug)]
pub struct TPollFd {
    pub fd: i32,
    pub events: i16,
    pub revents: i16,
}

pub const T_POLLIN: i16 = 0x001;
pub const T_POLLOUT: i16 = 0x004;
pub const T_POLLERR: i16 = 0x008;
pub const T_POLLHUP: i16 = 0x010;
pub const T_POLLNVAL: i16 = 0x020;

thread_local! {
    static SLEPT: std::cell::Cell<i32> = const { std::cell::Cell::new(0) };
}

/// How long the last poll of this thread would have slept.
pub fn slept() -> i32 {
    SLEPT.get()
}

/// It never sleeps: a test passes the time itself.
pub unsafe fn t_poll(fds: *mut TPollFd, n: usize, ms: i32) -> i64 {
    let r = c::poll(fds, n, 0);
    SLEPT.set(if r == 0 { ms } else { 0 });
    r as i64
}

thread_local! {
    static ALWAYS: std::cell::Cell<Option<u8>> = const { std::cell::Cell::new(None) };
    static FROM: std::cell::Cell<Option<u64>> = const { std::cell::Cell::new(None) };
}

/// From now on this thread's random bytes follow from `seed`, which is not 0.
pub fn random_from(seed: u64) {
    ALWAYS.set(None);
    FROM.set(Some(seed));
}

/// Its random bytes are the machine's again.
pub fn random_from_the_machine() {
    ALWAYS.set(None);
    FROM.set(None);
}

/// From now on every random byte of this thread is `b`: two random picks then meet.
pub fn random_is(b: u8) {
    ALWAYS.set(Some(b));
}

pub unsafe fn t_getrandom(buf: *mut u8, len: usize, _flags: u32) -> i64 {
    use std::hash::{BuildHasher, Hasher};
    for i in 0..len {
        if let Some(b) = ALWAYS.get() {
            *buf.add(i) = b;
            continue;
        }
        if let Some(mut x) = FROM.get() {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            FROM.set(Some(x));
            *buf.add(i) = (x >> 32) as u8;
            continue;
        }
        let h = std::collections::hash_map::RandomState::new();
        *buf.add(i) = h.build_hasher().finish() as u8;
    }
    len as i64
}

fn pages(len: u64) -> std::alloc::Layout {
    std::alloc::Layout::from_size_align(len as usize, PAGE).unwrap()
}

static MAPPED: std::sync::Mutex<Vec<(u64, u64)>> = std::sync::Mutex::new(Vec::new());

pub unsafe fn t_burrow_attach(len: u64) -> i64 {
    let va = std::alloc::alloc_zeroed(pages(len)) as u64;
    MAPPED.lock().unwrap().push((va, len));
    va as i64
}

/// As the kernel's: a range that maps nothing is 0 too.
pub unsafe fn t_burrow_detach(va: u64, len: u64) -> i64 {
    let mut m = MAPPED.lock().unwrap();
    if let Some(i) = m.iter().position(|r| *r == (va, len)) {
        m.swap_remove(i);
        std::alloc::dealloc(va as *mut u8, pages(len));
    }
    0
}

/// 0 for a live mapping, ENOMEM for a hole: the server's self-test asks it so.
pub unsafe fn t_burrow_protect(va: u64, len: u64, _prot: u64, _flags: u64) -> i64 {
    let live = MAPPED.lock().unwrap().contains(&(va, len));
    if live {
        0
    } else {
        -12
    }
}

/// The shares that no guest has claimed, and the next one's number.
static SHARES: std::sync::Mutex<(Vec<u64>, u64)> = std::sync::Mutex::new((Vec::new(), 1));

/// As the kernel's: only what is mapped whole can be shared.
pub unsafe fn t_weft_share(va: u64, len: u64) -> i64 {
    if !MAPPED.lock().unwrap().contains(&(va, len)) {
        return -1;
    }
    let mut s = SHARES.lock().unwrap();
    let id = s.1;
    s.1 += 1;
    s.0.push(id);
    id as i64
}

/// 0 for a share taken back, and -1 for one that is not there: claimed, or taken back before.
pub unsafe fn t_weft_unshare(id: u64) -> i64 {
    if claim(id) {
        0
    } else {
        -1
    }
}

/// What a guest's mapping does with a share. Is it still there?
pub fn claim(id: u64) -> bool {
    let mut s = SHARES.lock().unwrap();
    let at = s.0.iter().position(|&i| i == id);
    at.map(|i| s.0.swap_remove(i)).is_some()
}

/// Nothing here posts a service.
pub unsafe fn t_open(_base: i64, _path: *const u8, _len: usize, _mode: u32) -> i64 {
    ENOSYS
}

pub unsafe fn t_walk_create(
    _at: i64,
    _name: *const u8,
    _len: usize,
    _mode: u32,
    _perm: u32,
) -> i64 {
    ENOSYS
}
