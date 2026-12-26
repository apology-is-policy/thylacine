//! The C library's socket calls (usr/lib/pouch/patches 0079, and 0073 beside it) over this netd: the
//! real C files, on proc.rs. Run by tools/test-pouch-net.py.
use super::proc::*;
use super::wire::*;
use super::*;
use std::sync::atomic::Ordering;
use std::sync::{Arc, Mutex};
use std::time::Duration as Wait;

const EINTR: i32 = 4;
const EAGAIN: i32 = 11;
const EFAULT: i32 = 14;
const ENODEV: i32 = 19;
const EBADF: i32 = 9;
const EINVAL: i32 = 22;
const EMFILE: i32 = 24;
const EPIPE: i32 = 32;
const ENOTSOCK: i32 = 88;
const EMSGSIZE: i32 = 90;
const ENOPROTOOPT: i32 = 92;
const EPROTONOSUPPORT: i32 = 93;
const EOPNOTSUPP: i32 = 95;
const EAFNOSUPPORT: i32 = 97;
const EADDRINUSE: i32 = 98;
const EADDRNOTAVAIL: i32 = 99;
const ENETDOWN: i32 = 100;
const ECONNRESET: i32 = 104;
const ECONNABORTED: i32 = 103;
const ENOBUFS: i32 = 105;
const EISCONN: i32 = 106;
const ENOTCONN: i32 = 107;
const ECONNREFUSED: i32 = 111;
const EALREADY: i32 = 114;
const EINPROGRESS: i32 = 115;

const STREAM: i32 = 1;
const DGRAM: i32 = 2;
const NONBLOCK: i32 = 0o4000;
const CLOEXEC: i32 = 0o2000000;

const OOB: i32 = 1;
const PEEK: i32 = 2;
const CTRUNC: i32 = 8;
const TRUNC: i32 = 0x20;
const DONTWAIT: i32 = 0x40;
const WAITALL: i32 = 0x100;
const WAITFORONE: i32 = 0x10000;
const NOSIGNAL: i32 = 0x4000;

const SOL_SOCKET: i32 = 1;
const SO_REUSEADDR: i32 = 2;
const SO_TYPE: i32 = 3;
const SO_ERROR: i32 = 4;
const SO_BROADCAST: i32 = 6;
const SO_SNDBUF: i32 = 7;
const SO_RCVBUF: i32 = 8;
const SO_KEEPALIVE: i32 = 9;
const SO_REUSEPORT: i32 = 15;
const SO_PEERCRED: i32 = 17;
const SO_ACCEPTCONN: i32 = 30;
const SO_PROTOCOL: i32 = 38;
const SO_DOMAIN: i32 = 39;
const IP: i32 = 0;
const IP_PKTINFO: i32 = 8;
const IP_MTU_DISCOVER: i32 = 10;
const TCP: i32 = 6;
const UDP: i32 = 17;
const TCP_NODELAY: i32 = 1;

const FIONREAD: i32 = 0x541B;
const FIONBIO: i32 = 0x5421;
const F_GETFL: i32 = 3;

const RDNORM: u16 = 0x40;
const WRNORM: u16 = 0x100;

const HERE: [u8; 4] = [127, 0, 0, 1];
const THERE: [u8; 4] = [10, 0, 0, 2];

#[repr(C)]
#[derive(Clone, Copy)]
struct Iov {
    base: *mut u8,
    len: usize,
}

/// musl's struct msghdr of a 64-bit little-endian machine.
#[repr(C)]
struct Msg {
    name: *mut u8,
    namelen: u32,
    iov: *mut Iov,
    iovlen: i32,
    pad1: i32,
    control: *mut u8,
    controllen: u32,
    pad2: i32,
    flags: i32,
}

/// struct addrinfo.
#[repr(C)]
struct Info {
    flags: i32,
    family: i32,
    kind: i32,
    proto: i32,
    len: u32,
    addr: *const [u8; 16],
    canon: *const u8,
    next: *const Info,
}

/// struct mmsghdr.
#[repr(C)]
struct Many {
    msg: Msg,
    len: u32,
}

extern "C-unwind" {
    fn ty_errno() -> i32;
    fn ty_socket(domain: i32, kind: i32, proto: i32) -> i32;
    fn ty_close(fd: i32) -> i32;
    fn ty_bind(fd: i32, a: *const u8, n: u32) -> i32;
    fn ty_connect(fd: i32, a: *const u8, n: u32) -> i32;
    fn ty_listen(fd: i32, backlog: i32) -> i32;
    fn ty_accept(fd: i32, a: *mut u8, n: *mut u32) -> i32;
    fn ty_accept4(fd: i32, a: *mut u8, n: *mut u32, flags: i32) -> i32;
    fn ty_getsockname(fd: i32, a: *mut u8, n: *mut u32) -> i32;
    fn ty_getpeername(fd: i32, a: *mut u8, n: *mut u32) -> i32;
    fn ty_getsockopt(fd: i32, level: i32, name: i32, v: *mut i32, n: *mut u32) -> i32;
    fn ty_setsockopt(fd: i32, level: i32, name: i32, v: *const i32, n: u32) -> i32;
    fn ty_shutdown(fd: i32, how: i32) -> i32;
    fn ty_send(fd: i32, b: *const u8, n: usize, flags: i32) -> isize;
    fn ty_recv(fd: i32, b: *mut u8, n: usize, flags: i32) -> isize;
    fn ty_sendto(fd: i32, b: *const u8, n: usize, flags: i32, a: *const u8, k: u32) -> isize;
    fn ty_recvfrom(fd: i32, b: *mut u8, n: usize, flags: i32, a: *mut u8, k: *mut u32) -> isize;
    fn ty_sendmsg(fd: i32, m: *const Msg, flags: i32) -> isize;
    fn ty_recvmsg(fd: i32, m: *mut Msg, flags: i32) -> isize;
    fn ty_sendmmsg(fd: i32, m: *mut Many, n: u32, flags: u32) -> i32;
    fn ty_recvmmsg(fd: i32, m: *mut Many, n: u32, flags: u32, t: *mut [i64; 2]) -> i32;
    fn ty_read(fd: i32, b: *mut u8, n: usize) -> isize;
    fn ty_write(fd: i32, b: *const u8, n: usize) -> isize;
    fn ty_poll(p: *mut PollFd, n: usize, ms: i32) -> i32;
    fn ty_select(n: i32, r: *mut u64, w: *mut u64, e: *mut u64, tv: *mut [i64; 2]) -> i32;
    fn ty_ioctl(fd: i32, req: i32, ...) -> i32;
    fn ty_fcntl(fd: i32, cmd: i32, ...) -> i32;
    fn ty_pthread_setcancelstate(new: i32, old: *mut i32) -> i32;
    fn ty_try(f: *const (), a: *const i64, r: *mut i64) -> i32;
    fn ty_getaddrinfo(
        node: *const u8,
        service: *const u8,
        hints: *const Info,
        res: *mut *const Info,
    ) -> i32;
    fn ty_freeaddrinfo(res: *const Info);
    fn ty_getnameinfo(
        a: *const u8,
        n: u32,
        node: *mut u8,
        nodelen: u32,
        service: *mut u8,
        servicelen: u32,
        flags: i32,
    ) -> i32;
    fn ty_ask(
        ip: *const [u8; 4],
        servers: i32,
        q: *const u8,
        ql: i32,
        a: *mut u8,
        room: i32,
    ) -> i32;
}

fn got(r: i64) -> Result<usize, i32> {
    if r >= 0 {
        Ok(r as usize)
    } else {
        assert_eq!(r, -1);
        Err(unsafe { ty_errno() })
    }
}

macro_rules! c {
    ($e:expr) => {
        got(unsafe { $e } as i64)
    };
}

/// A call that the thread may be cancelled in, and what it returned: `None` if it was.
macro_rules! ends {
    ($f:ident($($a:expr),*)) => {{
        let mut a = vec![$($a as i64),*];
        a.resize(6, 0);
        let mut r = 0i64;
        let ended = unsafe { ty_try($f as *const (), a.as_ptr(), &mut r) };
        (ended == 0).then_some(r as i32)
    }};
}

macro_rules! may {
    ($($call:tt)*) => {
        ends!($($call)*).map(|r| got(r as i64))
    };
}

fn addr(ip: [u8; 4], port: u16) -> [u8; 16] {
    let mut a = [0u8; 16];
    a[0] = 2;
    a[2..4].copy_from_slice(&port.to_be_bytes());
    a[4..8].copy_from_slice(&ip);
    a
}

type Name = ([u8; 4], u16);

fn name(a: &[u8; 16]) -> Name {
    assert_eq!(a[..2], [2, 0]);
    let ip = a[4..8].try_into().unwrap();
    (ip, u16::from_be_bytes([a[2], a[3]]))
}

fn socket(kind: i32) -> i32 {
    c!(ty_socket(2, kind, 0)).unwrap() as i32
}
fn close(fd: i32) {
    c!(ty_close(fd)).unwrap();
}
fn bind(fd: i32, ip: [u8; 4], port: u16) -> Result<usize, i32> {
    c!(ty_bind(fd, addr(ip, port).as_ptr(), 16))
}
fn connect(fd: i32, ip: [u8; 4], port: u16) -> Result<usize, i32> {
    c!(ty_connect(fd, addr(ip, port).as_ptr(), 16))
}
fn accept(fd: i32) -> Result<i32, i32> {
    c!(ty_accept(fd, std::ptr::null_mut(), std::ptr::null_mut())).map(|r| r as i32)
}
fn me(fd: i32) -> Result<Name, i32> {
    let (mut a, mut n) = ([0u8; 16], 16);
    c!(ty_getsockname(fd, a.as_mut_ptr(), &mut n)).map(|_| name(&a))
}
fn peer(fd: i32) -> Result<Name, i32> {
    let (mut a, mut n) = ([0u8; 16], 16);
    c!(ty_getpeername(fd, a.as_mut_ptr(), &mut n)).map(|_| name(&a))
}
fn option(fd: i32, level: i32, what: i32) -> Result<i32, i32> {
    let (mut v, mut n) = (-1i32, 4);
    c!(ty_getsockopt(fd, level, what, &mut v, &mut n)).map(|_| v)
}
fn set(fd: i32, level: i32, what: i32, v: i32) -> Result<usize, i32> {
    c!(ty_setsockopt(fd, level, what, &v, 4))
}
fn send(fd: i32, b: &[u8], flags: i32) -> Result<usize, i32> {
    c!(ty_send(fd, b.as_ptr(), b.len(), flags))
}
fn recv(fd: i32, n: usize, flags: i32) -> Result<Vec<u8>, i32> {
    let mut b = vec![0u8; n];
    let k = c!(ty_recv(fd, b.as_mut_ptr(), n, flags))?;
    b.truncate(k);
    Ok(b)
}
fn poll(fd: i32, events: u16, ms: i32) -> u16 {
    let mut p = PollFd {
        fd,
        events,
        revents: 0,
    };
    c!(ty_poll(&mut p, 1, ms)).unwrap();
    p.revents
}
fn waiting(fd: i32) -> Result<i32, i32> {
    let mut n = -1;
    c!(ty_ioctl(fd, FIONREAD, &mut n as *mut i32)).map(|_| n)
}
fn msg(v: &mut [Iov]) -> Msg {
    Msg {
        name: std::ptr::null_mut(),
        namelen: 0,
        iov: v.as_mut_ptr(),
        iovlen: v.len() as i32,
        pad1: 0,
        control: std::ptr::null_mut(),
        controllen: 0,
        pad2: 0,
        flags: -1,
    }
}
fn iov(b: &mut [u8]) -> Iov {
    Iov {
        base: b.as_mut_ptr(),
        len: b.len(),
    }
}
fn one() -> Proc {
    Proc::new(alone(), None)
}
fn pair() -> Proc {
    let (a, b) = two();
    Proc::new(a, Some(b))
}

/// A listener on this machine and its port.
fn listener() -> (i32, u16) {
    let l = socket(STREAM);
    bind(l, HERE, 0).unwrap();
    c!(ty_listen(l, 5)).unwrap();
    (l, me(l).unwrap().1)
}

/// A connection over loopback: the caller's end and the listener's.
fn connection() -> (i32, i32) {
    let (l, port) = listener();
    let a = socket(STREAM);
    connect(a, HERE, port).unwrap();
    let b = accept(l).unwrap();
    close(l);
    (a, b)
}

/// The other end of `fd` resets the connection.
fn reset(p: &Proc, fd: i32) {
    let k = &mut p.lock().0;
    let port =
        k.us.net
            .slots
            .iter()
            .position(|s| s.used && s.remote == Some((HERE, port_at(fd))));
    let n = port.expect("no such connection") as u32;
    let h = k.us.net.slot_socket(n).unwrap();
    k.us.net.set_mut(n).get_mut::<tcp::Socket>(h).abort();
}

thread_local!(static PORT: std::cell::Cell<u16> = const { std::cell::Cell::new(0) });
fn port_at(_: i32) -> u16 {
    PORT.with(|p| p.get())
}

#[test]
fn a_stream_socket_is_born() {
    let p = one();
    let s = socket(STREAM);
    assert_eq!(s, 0);
    assert_eq!(p.lock().0.open_fds(), 1);
    assert_eq!(option(s, SOL_SOCKET, SO_TYPE), Ok(STREAM));
    assert_eq!(option(s, SOL_SOCKET, SO_DOMAIN), Ok(2));
    assert_eq!(option(s, SOL_SOCKET, SO_PROTOCOL), Ok(TCP));
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
    assert_eq!(option(s, SOL_SOCKET, SO_ACCEPTCONN), Ok(0));
    assert_eq!(option(s, SOL_SOCKET, SO_SNDBUF), Ok(65536));
    assert_eq!(option(s, TCP, TCP_NODELAY), Ok(1));
    assert_eq!(option(s, SOL_SOCKET, SO_KEEPALIVE), Err(ENOPROTOOPT));
    assert_eq!(set(s, SOL_SOCKET, SO_REUSEADDR, 1), Ok(0));
    assert_eq!(set(s, TCP, TCP_NODELAY, 1), Ok(0));
    assert_eq!(set(s, SOL_SOCKET, SO_KEEPALIVE, 1), Err(ENOPROTOOPT));
    assert_eq!(recv(s, 9, 0), Err(ENOTCONN));
    assert_eq!(send(s, b"x", 0), Err(ENOTCONN));
    assert_eq!(peer(s), Err(ENOTCONN));
    assert_eq!(me(s), Ok(([0; 4], 0)));
    assert_eq!(accept(s), Err(EINVAL));
    for how in 0..3 {
        assert_eq!(c!(ty_shutdown(s, how)), Err(ENOTCONN));
    }
    assert_eq!(c!(ty_shutdown(s, 3)), Err(EINVAL));
    assert_eq!(poll(s, POLLIN, 0), POLLHUP);
    let t = socket(STREAM | NONBLOCK | CLOEXEC);
    assert_eq!(t, 1);
    assert!(p.lock().0.cloexec(t) && !p.lock().0.cloexec(s));
    assert_eq!(c!(ty_fcntl(t, F_GETFL)), Ok(0o4002));
    assert_eq!(c!(ty_fcntl(s, F_GETFL)), Ok(2));
    assert_eq!(c!(ty_socket(2, STREAM, 17)), Err(EPROTONOSUPPORT));
    assert_eq!(c!(ty_socket(2, DGRAM, TCP)), Err(EPROTONOSUPPORT));
    assert_eq!(c!(ty_socket(2, 3, 0)), Err(EPROTONOSUPPORT));
    assert_eq!(c!(ty_socket(10, STREAM, 0)), Err(EAFNOSUPPORT));
    assert_eq!(socket(DGRAM), 2);
    assert_eq!(c!(ty_listen(2, 5)), Err(EOPNOTSUPP));
    assert_eq!(accept(2), Err(EOPNOTSUPP));
    for fd in 0..3 {
        close(fd);
    }
    assert_eq!(c!(ty_close(0)), Err(9));
    assert!(p.lock().0.us.net.slots.iter().all(|s| !s.used));
}

#[test]
fn no_descriptor_is_left_behind() {
    let p = one();
    p.lock().0.limit = 1;
    let s = socket(STREAM);
    assert_eq!(c!(ty_socket(2, STREAM, 0)), Err(EMFILE));
    assert_eq!(p.lock().0.open_fds(), 1);
    assert_eq!(p.lock().0.us.net.slots.iter().filter(|s| s.used).count(), 1);
    close(s);
    p.lock().0.dead = true;
    assert_eq!(c!(ty_socket(2, STREAM, 0)), Err(ENETDOWN));
    p.lock().0.dead = false;
    p.lock().0.mount = None;
    assert_eq!(c!(ty_socket(2, STREAM, 0)), Err(ENETDOWN));
    assert_eq!(p.lock().0.open_fds(), 0);
}

#[test]
fn a_connection_over_loopback() {
    let p = one();
    let l = socket(STREAM);
    assert_eq!(bind(l, [10, 0, 0, 9], 80), Err(99));
    bind(l, [0; 4], 8000).unwrap();
    assert_eq!(bind(l, HERE, 8001), Err(EINVAL));
    c!(ty_listen(l, 1)).unwrap();
    c!(ty_listen(l, 9)).unwrap();
    assert_eq!(option(l, SOL_SOCKET, SO_ACCEPTCONN), Ok(1));
    let other = socket(STREAM);
    assert_eq!(bind(other, HERE, 8000), Err(EADDRINUSE));
    assert_eq!(poll(l, POLLIN, 0), 0);
    // A bind is a name and no more: nobody can call it, and it can be dialed from.
    bind(other, HERE, 8002).unwrap();
    assert_eq!(option(other, SOL_SOCKET, SO_ACCEPTCONN), Ok(0));
    connect(other, HERE, 8000).unwrap();
    assert_eq!(me(other), Ok((HERE, 8002)));
    assert_eq!(connect(other, HERE, 8000), Err(EISCONN));
    assert_eq!(poll(l, POLLIN, 5000), POLLIN);
    let (mut a, mut n) = ([0xffu8; 16], 16);
    let s = c!(ty_accept(l, a.as_mut_ptr(), &mut n)).unwrap() as i32;
    assert_eq!((s, n), (2, 16));
    assert_eq!(name(&a), me(other).unwrap());
    assert_eq!(peer(s), me(other));
    assert_eq!(peer(other), Ok((HERE, 8000)));
    assert_eq!(me(s), Ok((HERE, 8000)));
    // A short name is cut, and its length said.
    let (mut a, mut n) = ([0xffu8; 16], 4);
    c!(ty_getpeername(s, a.as_mut_ptr(), &mut n)).unwrap();
    assert_eq!((n, a[4]), (16, 0xff));
    assert_eq!(p.lock().0.open_fds(), 3);

    assert_eq!(send(other, b"question", NOSIGNAL), Ok(8));
    assert_eq!(poll(s, POLLIN, 5000), POLLIN);
    assert_eq!(waiting(s), Ok(8));
    assert_eq!(recv(s, 3, PEEK), Ok(b"que".to_vec()));
    assert_eq!(recv(s, 5, 0), Ok(b"quest".to_vec()));
    let mut b = [0u8; 9];
    assert_eq!(c!(ty_read(s, b.as_mut_ptr(), 9)), Ok(3));
    assert_eq!(&b[..3], b"ion");
    assert_eq!(waiting(s), Ok(0));
    assert_eq!(recv(s, 9, DONTWAIT), Err(EAGAIN));
    assert_eq!(send(s, b"", 0), Ok(0));
    assert_eq!(recv(s, 0, 0), Ok(vec![]));
    assert_eq!(send(s, b"x", 1), Err(EOPNOTSUPP));
    assert_eq!(recv(s, 9, TRUNC), Err(EOPNOTSUPP));
    // A stream names nobody, and an address changes nothing.
    let (mut a, mut n) = ([0xffu8; 16], 16);
    let to = addr([1, 2, 3, 4], 5);
    assert_eq!(
        c!(ty_sendto(s, b"answer".as_ptr(), 6, 0, to.as_ptr(), 16)),
        Ok(6)
    );
    let r = c!(ty_recvfrom(
        other,
        b.as_mut_ptr(),
        9,
        0,
        a.as_mut_ptr(),
        &mut n
    ));
    assert_eq!((r, n, &b[..6]), (Ok(6), 0, &b"answer"[..]));
    // Half of it ends, and then the rest.
    c!(ty_shutdown(other, 1)).unwrap();
    assert_eq!(send(other, b"x", 0), Err(EPIPE));
    assert_eq!(recv(s, 9, 0), Ok(vec![]));
    assert_eq!(c!(ty_write(s, b"last".as_ptr(), 4)), Ok(4));
    close(s);
    assert_eq!(recv(other, 9, 0), Ok(b"last".to_vec()));
    assert_eq!(recv(other, 9, 0), Ok(vec![]));
    close(other);
    close(l);
    assert_eq!(p.lock().0.open_fds(), 0);
}

#[test]
fn a_reader_is_let_go_by_shutdown() {
    let p = one();
    let (a, b) = connection();
    let (_, t) = p.thread(move || recv(a, 9, 0));
    std::thread::sleep(Wait::from_millis(20));
    assert!(!t.is_finished());
    c!(ty_shutdown(a, 2)).unwrap();
    assert_eq!(t.join().unwrap(), Ok(vec![]));
    assert_eq!(recv(b, 9, 0), Ok(vec![]));
    // A server that waits for calls is stopped the same way.
    let (l, _) = listener();
    let (_, t) = p.thread(move || accept(l));
    std::thread::sleep(Wait::from_millis(20));
    c!(ty_shutdown(l, 0)).unwrap();
    assert_eq!(t.join().unwrap(), Err(EINVAL));
}

#[test]
fn accept_takes_flags_and_loses_no_call() {
    let p = one();
    let (l, port) = listener();
    let a = socket(STREAM);
    connect(a, HERE, port).unwrap();
    let null = std::ptr::null_mut;
    assert_eq!(
        c!(ty_accept4(l, null(), std::ptr::null_mut(), 1)),
        Err(EINVAL)
    );
    // With no descriptor to spare the call stays where it is, and one is enough.
    p.lock().0.limit = 2;
    assert_eq!(accept(l), Err(EMFILE));
    assert_eq!(send(a, b"still here", 0), Ok(10));
    p.lock().0.limit = 3;
    let s = c!(ty_accept4(
        l,
        null(),
        std::ptr::null_mut(),
        NONBLOCK | CLOEXEC
    ))
    .unwrap() as i32;
    assert_eq!(s, 2);
    assert!(p.lock().0.cloexec(s));
    assert_eq!(c!(ty_fcntl(s, F_GETFL)), Ok(0o4002));
    assert_eq!(poll(s, POLLIN, 5000), POLLIN);
    assert_eq!(recv(s, 99, 0), Ok(b"still here".to_vec()));
    assert_eq!(recv(s, 99, 0), Err(EAGAIN));
    assert_eq!(p.lock().0.open_fds(), 3);
    p.lock().0.limit = 99;
    connect(socket(STREAM), HERE, port).unwrap();
    assert_eq!(accept(l), Ok(4));
    assert!(!p.lock().0.cloexec(4));
    assert_eq!(c!(ty_fcntl(4, F_GETFL)), Ok(2));
}

/// With every conversation of the machine in use, whoever waits is told so and does not wait.
#[test]
fn a_call_with_no_place_for_it() {
    let p = one();
    let (l, port) = listener();
    let a = socket(STREAM);
    connect(a, HERE, port).unwrap();
    let mut last = a;
    let full = loop {
        match c!(ty_socket(2, DGRAM, 0)) {
            Ok(s) => last = s as i32,
            Err(e) => break e,
        }
    };
    assert_eq!(full, ENOBUFS);
    for off in [0i32, 1] {
        c!(ty_ioctl(l, FIONBIO, &mut { off } as *mut i32)).unwrap();
        assert_eq!(poll(l, POLLIN, 0), POLLIN);
        assert_eq!(accept(l), Err(ENOBUFS));
    }
    close(last);
    assert_eq!(accept(l), Ok(last));
    assert_eq!(accept(l), Err(EAGAIN));
    drop(p);
}

#[test]
fn two_that_wait_for_calls() {
    let p = one();
    let (l, port) = listener();
    let (_, t) = p.thread(move || accept(l).unwrap());
    let (_, u) = p.thread(move || accept(l).unwrap());
    std::thread::sleep(Wait::from_millis(20));
    let a = socket(STREAM);
    connect(a, HERE, port).unwrap();
    p.until("one has the call", |_| t.is_finished() || u.is_finished());
    std::thread::sleep(Wait::from_millis(20));
    assert!(t.is_finished() != u.is_finished());
    let b = socket(STREAM);
    connect(b, HERE, port).unwrap();
    let (s, r) = (t.join().unwrap(), u.join().unwrap());
    let mut from = [peer(s).unwrap(), peer(r).unwrap()];
    let mut want = [me(a).unwrap(), me(b).unwrap()];
    from.sort();
    want.sort();
    assert_eq!(from, want);
}

/// The next conversation gets the number of the last one again, as after 2^24 of them.
fn again(p: &Proc) {
    p.lock().0.us.net.last_number -= 1;
}

/// Another thread closes the socket while a call is on its way to the conversation by name,
/// and a stranger gets the number.
#[test]
fn a_number_that_changed_hands() {
    let p = one();
    let odd = p.open_plain("/net/tcp/stats");
    let port = std::cell::Cell::new(4000);
    let calls: [(&'static str, &dyn Fn(i32) -> Result<usize, i32>); 5] = [
        ("/ctl", &|s| bind(s, HERE, 99)),
        ("/ctl", &|s| c!(ty_listen(s, 5))),
        ("/ctl", &|s| connect(s, HERE, 99)),
        ("/ctl", &|s| c!(ty_shutdown(s, 2))),
        ("/status", &|s| {
            option(s, SOL_SOCKET, SO_ACCEPTCONN).map(|_| 0)
        }),
    ];
    for (file, call) in calls {
        for reused in [None, Some(false), Some(true)] {
            let s = socket(STREAM);
            let stranger = Arc::new(Mutex::new(None));
            let his = stranger.clone();
            p.lock().0.before = Some((
                file,
                Box::new(move |p| {
                    close(s);
                    if reused.is_some() {
                        again(p);
                        *his.lock().unwrap() = Some(p.lock().0.us.socket("tcp").unwrap());
                    }
                    // The same descriptor may be another socket by now.
                    if reused == Some(true) {
                        assert_eq!(socket(STREAM), s);
                    }
                }),
            ));
            assert_eq!(call(s), Err(EBADF), "{file} {reused:?}");
            assert!(p.lock().0.before.is_none());
            if reused == Some(true) {
                close(s);
            }
            assert_eq!(p.lock().0.open_fds(), 1);
            let his = stranger.lock().unwrap().take();
            if let Some((n, fid)) = his {
                let k = &mut p.lock().0;
                assert!(k.us.cat(&format!("tcp/{n}/status")).starts_with("Closed"));
                assert_eq!(k.us.end("tcp", n, "local"), "");
                k.us.close(fid);
            }
        }
    }
    // The same with a call: it is the stranger's, and nobody here may have it. It is lost
    // only where the numbers have gone round.
    for reused in [None, Some(false), Some(true)] {
        let (l, _) = listener();
        port.set(port.get() + 1);
        let at = port.get();
        let his = Arc::new(Mutex::new(None));
        let set = his.clone();
        p.lock().0.before = Some((
            "/accept",
            Box::new(move |p| {
                close(l);
                if reused == Some(true) {
                    again(p);
                }
                let us = &mut p.lock().0.us;
                if reused.is_some() {
                    let (n, _) = us.socket("tcp").unwrap();
                    us.verb("tcp", n, &format!("announce 127.0.0.1!{at}"))
                        .unwrap();
                    let (m, _) = us.socket("tcp").unwrap();
                    us.verb("tcp", m, &format!("connect 127.0.0.1!{at}"))
                        .unwrap();
                    (0..20).for_each(|_| us.turn());
                    *set.lock().unwrap() = Some(n);
                }
            }),
        ));
        assert_eq!(accept(l), Err(EBADF), "{reused:?}");
        assert_eq!(p.lock().0.open_fds(), 1);
        let his = his.lock().unwrap().take();
        if let Some(n) = his {
            let call = p.lock().0.us.open(&format!("tcp/{n}/accept"));
            assert_eq!(call.is_ok(), reused == Some(false));
        }
    }
    close(odd);
}

/// A call that waited is about the socket it was given, whatever has its number by now.
#[test]
fn a_number_that_changed_hands_in_a_wait() {
    let p = pair();
    let (l, port) = listener();
    let (_, t) = p.thread(move || accept(l));
    std::thread::sleep(Wait::from_millis(20));
    close(l);
    let (other, his) = listener();
    assert_eq!(other, l);
    connect(socket(STREAM), HERE, his).unwrap();
    assert_eq!(poll(other, POLLIN, 5000), POLLIN);
    // The call that ends the wait is lost with its listener; the other one's stays.
    let _ = connect(socket(STREAM), HERE, port);
    assert_eq!(t.join().unwrap(), Err(EBADF));
    assert!(accept(other).is_ok());

    p.lock().0.still = true;
    let s = socket(STREAM);
    let (_, t) = p.thread(move || connect(s, THERE, 80));
    std::thread::sleep(Wait::from_millis(20));
    close(s);
    let u = socket(DGRAM);
    assert_eq!(u, s);
    connect(u, HERE, 9).unwrap();
    assert_eq!(send(u, b"x", 0), Ok(1));
    p.lock().0.still = false;
    assert_eq!(t.join().unwrap(), Err(EBADF));
    // What went wrong with this one is still to be told.
    assert_eq!(option(u, SOL_SOCKET, SO_ERROR), Ok(ECONNREFUSED));
}

/// A dial on a descriptor that does not wait, which is not over when connect(2) returns:
/// the other machine stands still until then.
fn dial(p: &Proc, s: i32) {
    p.lock().0.still = true;
    assert_eq!(connect(s, THERE, 80), Err(EINPROGRESS));
    p.lock().0.still = false;
}

#[test]
fn a_dial_that_does_not_wait() {
    let p = pair();
    let l = socket(STREAM | NONBLOCK);
    bind(l, [0; 4], 90).unwrap();
    c!(ty_listen(l, 5)).unwrap();
    assert_eq!(accept(l), Err(EAGAIN));
    let s = socket(STREAM | NONBLOCK);
    p.lock().0.still = true;
    assert_eq!(connect(s, THERE, 80), Err(EINPROGRESS));
    assert_eq!(connect(s, THERE, 80), Err(EALREADY));
    assert_eq!(poll(s, POLLOUT, 0), 0);
    assert_eq!(peer(s), Err(ENOTCONN));
    assert_eq!(me(s).unwrap().0, [10, 0, 0, 1]);
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
    assert_eq!(recv(s, 9, 0), Err(EAGAIN));
    assert_eq!(send(s, b"x", 0), Err(EAGAIN));
    // Nobody listens there: told once by SO_ERROR, and it may dial again.
    p.lock().0.still = false;
    assert_eq!(poll(s, POLLOUT, 5000), POLLOUT | POLLERR | POLLHUP);
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(ECONNREFUSED));
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
    p.lock().0.them.as_mut().unwrap().net.enable_loopback();
    {
        let k = &mut p.lock().0;
        let t = k.them.as_mut().unwrap();
        let (n, _) = t.socket("tcp").unwrap();
        t.verb("tcp", n, "announce *!80").unwrap();
    }
    dial(&p, s);
    assert_eq!(poll(s, POLLOUT, 5000), POLLOUT);
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
    assert_eq!(peer(s), Ok((THERE, 80)));
    assert_eq!(connect(s, THERE, 80), Err(EISCONN));
    // The flag can go, and a call can be taken without waiting.
    c!(ty_ioctl(s, FIONBIO, &mut 0i32 as *mut i32)).unwrap();
    assert_eq!(c!(ty_fcntl(s, F_GETFL)), Ok(2));
    // Or come while a call is about to wait.
    let (d, e) = (socket(STREAM), socket(STREAM));
    bind(e, [0; 4], 0).unwrap();
    c!(ty_listen(e, 5)).unwrap();
    let stop = |fd, call: &dyn Fn() -> Result<i32, i32>| {
        p.lock().0.still = true;
        p.lock().0.before = Some((
            "read",
            Box::new(move |_| {
                c!(ty_ioctl(fd, FIONBIO, &mut 1i32 as *mut i32)).unwrap();
            }),
        ));
        let r = call();
        p.lock().0.still = false;
        r
    };
    assert_eq!(
        stop(d, &|| connect(d, THERE, 81).map(|_| 0)),
        Err(EINPROGRESS)
    );
    assert_eq!(stop(e, &|| accept(e)), Err(EAGAIN));
    connect(socket(STREAM), [10, 0, 0, 1], 90).unwrap();
    assert!(accept(l).is_ok());
    assert_eq!(accept(l), Err(EAGAIN));
}

#[test]
fn a_failure_is_told_once() {
    let p = pair();
    let s = socket(STREAM | NONBLOCK);
    let (null, mut n) = (std::ptr::null_mut(), 4);
    for how in 0..3 {
        dial(&p, s);
        assert_eq!(poll(s, POLLOUT, 5000), POLLOUT | POLLERR | POLLHUP);
        // By SO_ERROR, unless there is nowhere to put it; or by the next connect, which
        // dials nothing then.
        if how == 0 {
            let r = c!(ty_getsockopt(s, SOL_SOCKET, SO_ERROR, null, &mut n));
            assert_eq!(r, Err(EFAULT));
        }
        if how < 2 {
            assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(ECONNREFUSED));
        } else {
            assert_eq!(connect(s, THERE, 80), Err(ECONNREFUSED));
        }
        assert_eq!(poll(s, POLLOUT, 0), POLLOUT | POLLHUP);
    }
    // That it went well is told once too: by SO_ERROR, or by the next connect, whoever
    // waited in between. The one after that finds the socket connected.
    {
        let k = &mut p.lock().0;
        let t = k.them.as_mut().unwrap();
        let (n, _) = t.socket("tcp").unwrap();
        t.verb("tcp", n, "announce *!80").unwrap();
    }
    for by_option in [true, false] {
        let s = socket(STREAM | NONBLOCK);
        dial(&p, s);
        assert_eq!(poll(s, POLLOUT, 5000), POLLOUT);
        if by_option {
            assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
        } else {
            assert_eq!(connect(s, THERE, 80), Ok(0));
        }
        assert_eq!(connect(s, THERE, 80), Err(EISCONN));
    }
    // One that is ended from here has no error of its own.
    p.lock().0.still = true;
    let d = socket(STREAM);
    let (_, t) = p.thread(move || connect(d, THERE, 80));
    std::thread::sleep(Wait::from_millis(20));
    assert_eq!(c!(ty_shutdown(d, 2)), Ok(0));
    assert_eq!(t.join().unwrap(), Err(ECONNABORTED));
}

#[test]
fn a_dial_that_waits() {
    let p = pair();
    let s = socket(STREAM);
    assert_eq!(connect(s, THERE, 80), Err(ECONNREFUSED));
    assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
    assert_eq!(poll(s, POLLIN, 0), POLLHUP);
    let family = |f: u8| [f, 0, 0, 80, 10, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0, 0];
    assert_eq!(
        c!(ty_connect(s, family(10).as_ptr(), 16)),
        Err(EAFNOSUPPORT)
    );
    assert_eq!(c!(ty_connect(s, family(2).as_ptr(), 15)), Err(EINVAL));
    assert_eq!(c!(ty_connect(s, std::ptr::null(), 16)), Err(EFAULT));
    assert_eq!(p.lock().0.open_fds(), 1);
    {
        let k = &mut p.lock().0;
        k.still = true;
        let t = k.them.as_mut().unwrap();
        let (n, _) = t.socket("tcp").unwrap();
        t.verb("tcp", n, "announce *!80").unwrap();
    }
    // A note ends the wait and not the dial; the next connect waits for the same one.
    let (q, t) = p.thread(move || {
        let first = connect(s, THERE, 80);
        (first, connect(s, THERE, 80), connect(s, THERE, 80))
    });
    std::thread::sleep(Wait::from_millis(20));
    q.note.store(true, Ordering::SeqCst);
    p.until("the note is taken", |_| !q.note.load(Ordering::SeqCst));
    std::thread::sleep(Wait::from_millis(20));
    assert!(!t.is_finished());
    p.lock().0.still = false;
    assert_eq!(t.join().unwrap(), (Err(EINTR), Ok(0), Err(EISCONN)));
    assert_eq!(p.lock().0.open_fds(), 1);
    // It may also have ended between the two.
    let s = socket(STREAM);
    p.lock().0.still = true;
    let (q, t) = p.thread(move || connect(s, THERE, 80));
    std::thread::sleep(Wait::from_millis(20));
    q.note.store(true, Ordering::SeqCst);
    assert_eq!(t.join().unwrap(), Err(EINTR));
    p.lock().0.still = false;
    assert_eq!(poll(s, POLLOUT, 5000), POLLOUT);
    assert_eq!(connect(s, THERE, 80), Ok(0));
    assert_eq!(connect(s, THERE, 80), Err(EISCONN));
}

/// What went wrong is told as it is, and a number is given back only while it is ours.
#[test]
fn a_look_that_fails() {
    let p = one();
    // The server dies while a command is on its way: at the look at the new file, and at
    // the second look at the socket.
    for looks in [1, 2] {
        let s = socket(STREAM);
        p.lock().0.before = Some(("/ctl", Box::new(move |p| dies_after(p, looks))));
        assert_eq!(bind(s, HERE, 99), Err(5), "{looks}");
        assert_eq!(p.lock().0.open_fds(), 1);
        p.lock().0.dead = false;
        close(s);
    }
    // Another thread closes a new number before the call that made it is done with it. By
    // now it may be anybody's.
    let (l, port) = listener();
    connect(socket(STREAM), HERE, port).unwrap();
    let null = std::ptr::null_mut;
    let listens = || option(l, SOL_SOCKET, SO_ACCEPTCONN).map(|_| 0);
    type Call<'a> = &'a dyn Fn() -> Result<usize, i32>;
    let calls: [(&'static str, Option<&'static str>, Call); 5] = [
        ("nonblock", None, &|| c!(ty_socket(2, STREAM | NONBLOCK, 0))),
        ("nonblock", None, &|| {
            c!(ty_accept4(l, null(), std::ptr::null_mut(), NONBLOCK))
        }),
        ("/ctl", Some("stat"), &|| c!(ty_listen(l, 5))),
        ("/ctl", Some("write"), &|| c!(ty_listen(l, 5))),
        ("/status", Some("read"), &listens),
    ];
    for (at, then, call) in calls {
        p.lock().0.calls.clear();
        p.lock().0.before = Some((
            at,
            Box::new(move |p| {
                if let Some(then) = then {
                    p.lock().0.before = Some((then, Box::new(|_| close(2))));
                } else {
                    close(2);
                }
            }),
        ));
        assert_eq!(call(), Err(EBADF), "{at} {then:?}");
        let calls = std::mem::take(&mut p.lock().0.calls);
        assert_eq!(calls.iter().filter(|c| **c == "close").count(), 1);
        assert_eq!(p.lock().0.open_fds(), 2);
    }
}

fn dies_after(p: &Proc, looks: i32) {
    let next: Box<dyn FnOnce(&Proc)> = match looks {
        1 => Box::new(|p| p.lock().0.dead = true),
        _ => Box::new(move |p| dies_after(p, looks - 1)),
    };
    p.lock().0.before = Some(("stat", next));
}

#[test]
fn a_wait_for_a_call_is_interrupted() {
    let p = one();
    let (l, port) = listener();
    let (q, t) = p.thread(move || (accept(l), accept(l)));
    std::thread::sleep(Wait::from_millis(20));
    // It holds nothing that a handler which jumps out of it would leave behind.
    assert_eq!(p.lock().0.open_fds(), 1);
    q.note.store(true, Ordering::SeqCst);
    p.until("the note is taken", |_| !q.note.load(Ordering::SeqCst));
    let a = socket(STREAM);
    connect(a, HERE, port).unwrap();
    let (first, second) = t.join().unwrap();
    assert_eq!(first, Err(EINTR));
    let s = second.unwrap();
    assert_eq!(send(a, b"x", 0), Ok(1));
    assert_eq!(recv(s, 9, 0), Ok(b"x".to_vec()));
    assert_eq!(p.lock().0.open_fds(), 3);
}

/// What `f` answers in a thread that was cancelled before.
fn doomed<T: Send + 'static>(p: &Proc, f: impl FnOnce() -> T + Send + 'static) -> T {
    let (_, t) = p.thread(move || {
        here().cancel();
        f()
    });
    t.join().unwrap()
}

/// What `f` answers in a thread that is cancelled while it waits, and then gets a signal:
/// the cancellation alone does not wake it.
fn ended<T: Send + 'static>(p: &Proc, f: impl FnOnce() -> T + Send + 'static) -> T {
    let (q, t) = p.thread(f);
    std::thread::sleep(Wait::from_millis(20));
    q.cancel();
    std::thread::sleep(Wait::from_millis(20));
    assert!(!t.is_finished());
    q.note.store(true, Ordering::SeqCst);
    t.join().unwrap()
}

#[test]
fn a_thread_is_cancelled() {
    let p = pair();
    let (l, port) = listener();
    let to = addr(HERE, port);
    // Where it waits: nothing stays open, and a dial goes on.
    assert_eq!(ended(&p, move || may!(ty_accept(l, 0, 0))), None);
    assert_eq!(p.lock().0.open_fds(), 1);
    {
        let k = &mut p.lock().0;
        let t = k.them.as_mut().unwrap();
        let (n, _) = t.socket("tcp").unwrap();
        t.verb("tcp", n, "announce *!80").unwrap();
        k.still = true;
    }
    let s = socket(STREAM);
    let far = addr(THERE, 80);
    let r = ended(&p, move || may!(ty_connect(s, far.as_ptr(), 16)));
    assert_eq!((r, p.lock().0.open_fds()), (None, 2));
    assert_eq!(c!(ty_ioctl(s, FIONBIO, &mut 1i32 as *mut i32)), Ok(0));
    assert_eq!(connect(s, THERE, 80), Err(EALREADY));
    p.lock().0.still = false;
    // Before what would not have waited: the call, the peer and the bytes are left alone.
    let (a, u) = (socket(STREAM), socket(DGRAM));
    for fd in [a, u] {
        let r = doomed(&p, move || may!(ty_connect(fd, to.as_ptr(), 16)));
        assert_eq!((r, peer(fd)), (None, Err(ENOTCONN)));
    }
    assert_eq!(poll(l, POLLIN, 0), 0);
    connect(a, HERE, port).unwrap();
    assert_eq!(poll(l, POLLIN, 5000), POLLIN);
    assert_eq!(doomed(&p, move || may!(ty_accept(l, 0, 0))), None);
    let b = accept(l).unwrap();
    assert_eq!(send(a, b"abc", 0), Ok(3));
    assert_eq!(poll(b, POLLIN, 5000), POLLIN);
    let r = doomed(&p, move || {
        let mut m = [0u8; 9];
        (may!(ty_recv(b, m.as_mut_ptr(), 9, 0)), m)
    });
    assert_eq!(r, (None, [0; 9]));
    assert_eq!(
        doomed(&p, move || may!(ty_send(b, b"x".as_ptr(), 1, 0))),
        None
    );
    assert_eq!(waiting(b), Ok(3));
    // With some bytes in its hand it tells them first, and ends at its next call.
    let r = ended(&p, move || {
        let mut m = [0u8; 9];
        let first = may!(ty_recv(b, m.as_mut_ptr(), 9, WAITALL));
        (first, m, may!(ty_recv(b, m.as_mut_ptr(), 9, WAITALL)))
    });
    assert_eq!(r, (Some(Ok(3)), *b"abc\0\0\0\0\0\0", None));
    // Two buffers are one call. Cancelled under way it is told whole if it need not wait,
    // and cut short if it does.
    let sent = move |len: usize, soon: bool| {
        let mut long = pattern(len);
        let (x, y) = long.split_at_mut(10);
        let mut v = [iov(x), iov(y)];
        let m = msg(&mut v);
        if soon {
            here().lock().0.before = Some(("write", Box::new(|p| p.cancel())));
        }
        let first = may!(ty_sendmsg(a, &m as *const Msg, 0));
        (first, may!(ty_send(a, b"x".as_ptr(), 1, 0)))
    };
    let r = p.thread(move || sent(100_000, true)).1.join().unwrap();
    assert_eq!(r, (Some(Ok(100_000)), None));
    assert_eq!(recv(b, 100_000, WAITALL).unwrap(), pattern(100_000));
    let (first, next) = ended(&p, move || sent(500_000, false));
    let k = first.unwrap().unwrap() as usize;
    assert!((11..500_000).contains(&k) && next.is_none());
    assert_eq!(recv(b, k, WAITALL).unwrap(), &pattern(500_000)[..k]);
    p.turns(5);
    assert_eq!((waiting(a), waiting(b)), (Ok(0), Ok(0)));
    // A thread that cannot be cancelled now goes on, and stays so.
    assert_eq!(send(a, b"abc", 0), Ok(3));
    let (_, t) = p.thread(move || {
        let (mut m, mut was) = ([0u8; 9], 9);
        assert_eq!(c!(ty_pthread_setcancelstate(1, &mut was)), Ok(0));
        here().lock().0.before = Some(("read", Box::new(|p| p.cancel())));
        let first = may!(ty_recv(b, m.as_mut_ptr(), 9, WAITALL));
        assert_eq!(
            (c!(ty_pthread_setcancelstate(0, &mut was)), was),
            (Ok(0), 1)
        );
        (first, m, may!(ty_accept(l, 0, 0)))
    });
    std::thread::sleep(Wait::from_millis(20));
    assert_eq!(send(a, b"defghi", 0), Ok(6));
    assert_eq!(t.join().unwrap(), (Some(Ok(9)), *b"abcdefghi", None));
    // The stage of a long datagram goes with the thread.
    let r = ended(&p, move || {
        let (mut m, mut from, mut n) = (vec![0u8; 9000], [0u8; 16], 16u32);
        let n = &mut n as *mut u32;
        may!(ty_recvfrom(
            u,
            m.as_mut_ptr(),
            9000,
            0,
            from.as_mut_ptr(),
            n
        ))
    });
    assert_eq!((r, p.lock().0.mapped), (None, 0));
    // Of many it tells those that came.
    bind(u, HERE, 0).unwrap();
    let (w, to) = (socket(DGRAM), me(u).unwrap());
    connect(w, to.0, to.1).unwrap();
    assert_eq!(send(w, b"me", 0), Ok(2));
    let r = ended(&p, move || {
        let mut b2 = [[0u8; 4]; 2];
        let mut v = b2.each_mut().map(|m| iov(m));
        let mut many = v.each_mut().map(|i| Many {
            msg: msg(std::slice::from_mut(i)),
            len: 99,
        });
        let first = may!(ty_recvmmsg(u, many.as_mut_ptr(), 2, 0, 0));
        let again = may!(ty_recvmmsg(u, many.as_mut_ptr(), 2, 0, 0));
        (first, many.map(|m| m.len), again)
    });
    assert_eq!(r, (Some(Ok(1)), [2, 99], None));
    // And of many to send those that went, with none behind them.
    let sent = move || {
        let mut b2 = [*b"one", *b"two"];
        let mut v = b2.each_mut().map(|m| iov(m));
        let mut many = v.each_mut().map(|i| Many {
            msg: msg(std::slice::from_mut(i)),
            len: 99,
        });
        here().lock().0.before = Some(("write", Box::new(|p| p.cancel())));
        let first = may!(ty_sendmmsg(w, many.as_mut_ptr(), 2, 0));
        let again = may!(ty_sendmmsg(w, many.as_mut_ptr(), 2, 0));
        (first, many.map(|m| m.len), again)
    };
    let r = p.thread(sent).1.join().unwrap();
    assert_eq!(r, (Some(Ok(1)), [3, 99], None));
    p.turns(5);
    assert_eq!(recv(u, 9, DONTWAIT), Ok(b"one".to_vec()));
    assert_eq!(recv(u, 9, DONTWAIT), Err(EAGAIN));
    // Nothing to do is no failure, and nothing done is one.
    let forever = std::ptr::null_mut();
    let r = c!(ty_recvmmsg(u, std::ptr::null_mut(), 0, 0, forever));
    assert_eq!(r, Ok(0));
    let mut one = Many {
        msg: msg(&mut []),
        len: 99,
    };
    let r = c!(ty_recvmmsg(u, &mut one, 1, DONTWAIT as u32, forever));
    assert_eq!(r, Err(EAGAIN));
}

#[test]
fn a_long_send_goes_whole() {
    let p = one();
    let (a, b) = connection();
    let long = pattern(700_000);
    let want = long.clone();
    let (_, t) = p.thread(move || {
        let mut all = Vec::new();
        while all.len() < 700_000 {
            all.extend(recv(b, 65536, 0).unwrap());
        }
        all
    });
    assert_eq!(send(a, &long, 0), Ok(700_000));
    assert!(t.join().unwrap() == want);
    // One that does not wait takes what fits, and says how much.
    // Bytes on their way make room again, until both ends are full.
    let (mut full, mut idle) = (0, 0);
    while idle < 3 {
        match send(a, &long[full..], DONTWAIT) {
            Ok(n) => (full, idle) = (full + n, 0),
            Err(e) => {
                assert_eq!(e, EAGAIN);
                std::thread::sleep(Wait::from_millis(20));
                idle += 1;
            }
        }
    }
    // A window of 64 KiB is told in units of two bytes: an odd one may stay free.
    assert!((131_071..=131_072).contains(&full), "{full}");
    assert_eq!(recv(b, full, WAITALL).unwrap(), &long[..full]);
}

#[test]
fn vectors_of_a_stream() {
    let p = one();
    let (a, b) = connection();
    let whole = pattern(300_000);
    let mut src = whole.clone();
    // Small pieces, empty ones, a large one, a small one behind it.
    let cuts = [0, 2, 2, 700, 4095, 4096, 250_000, 250_001, 250_001, 300_000];
    let mut v = Vec::new();
    for w in cuts.windows(2) {
        v.push(Iov {
            base: unsafe { src.as_mut_ptr().add(w[0]) },
            len: w[1] - w[0],
        });
    }
    let (_, t) = p.thread(move || {
        let mut back = vec![0u8; 300_000];
        let (x, y) = back.split_at_mut(10);
        let (y, z) = y.split_at_mut(5000);
        let mut v = [
            iov(x),
            Iov {
                base: std::ptr::null_mut(),
                len: 0,
            },
            iov(y),
            iov(z),
        ];
        let mut m = msg(&mut v);
        let mut from = [0u8; 16];
        m.name = from.as_mut_ptr();
        m.namelen = 16;
        let r = c!(ty_recvmsg(b, &mut m, WAITALL));
        (r, m.namelen, m.flags, back)
    });
    p.lock().0.calls.clear();
    assert_eq!(c!(ty_sendmsg(a, &msg(&mut v), NOSIGNAL)), Ok(300_000));
    let (r, namelen, flags, back) = t.join().unwrap();
    assert_eq!((r, namelen, flags), (Ok(300_000), 0, 0));
    assert!(back == whole);
    // The large pieces went from where they are, not through a stage of 4 KiB.
    let calls = std::mem::take(&mut p.lock().0.calls);
    assert!(calls.iter().filter(|c| **c == "write").count() < 40);
    // Two small pieces leave together, and are taken as far as they came.
    let (mut x, mut y) = (*b"\0\x05", *b"hello");
    p.lock().0.calls.clear();
    assert_eq!(
        c!(ty_sendmsg(a, &msg(&mut [iov(&mut x), iov(&mut y)]), 0)),
        Ok(7)
    );
    assert_eq!(p.lock().0.calls, ["write"]);
    assert_eq!(poll(b, POLLIN, 5000), POLLIN);
    let (mut x, mut y) = ([0u8; 2], [0u8; 99]);
    let r = c!(ty_recvmsg(b, &mut msg(&mut [iov(&mut x), iov(&mut y)]), 0));
    assert_eq!((r, x, &y[..5]), (Ok(7), *b"\0\x05", &b"hello"[..]));
    // What came first may end where a piece of the room does.
    assert_eq!(send(a, b"thyl", 0), Ok(4));
    assert_eq!(poll(b, POLLIN, 5000), POLLIN);
    p.lock().0.calls.clear();
    let (_, t) = p.thread(move || {
        let (mut x, mut y) = ([0u8; 4], [0u8; 5]);
        let mut v = [iov(&mut x), iov(&mut y)];
        (c!(ty_recvmsg(b, &mut msg(&mut v), WAITALL)), x, y)
    });
    p.until("it takes the first", |k| k.calls.contains(&"read"));
    std::thread::sleep(Wait::from_millis(20));
    assert_eq!(send(a, b"acine", 0), Ok(5));
    assert_eq!(t.join().unwrap(), (Ok(9), *b"thyl", *b"acine"));
    assert_eq!(p.lock().0.mapped, 0);
}

#[test]
fn an_error_after_some_bytes_is_told_next() {
    let p = one();
    let (a, b) = connection();
    PORT.with(|v| v.set(me(a).unwrap().1));
    assert_eq!(send(b, b"last words", 0), Ok(10));
    assert_eq!(poll(a, POLLIN, 5000), POLLIN);
    let (_, t) = p.thread(move || (recv(a, 99, WAITALL), recv(a, 99, 0), recv(a, 99, 0)));
    std::thread::sleep(Wait::from_millis(20));
    reset(&p, a);
    let (x, y, z) = t.join().unwrap();
    assert_eq!(x, Ok(b"last words".to_vec()));
    assert_eq!((y, z), (Err(ECONNRESET), Ok(vec![])));
    assert_eq!(send(a, b"x", 0), Err(EPIPE));
    // After an end there is no more to wait for.
    let (a, b) = connection();
    assert_eq!(send(b, b"last words", 0), Ok(10));
    assert_eq!(c!(ty_shutdown(b, 1)), Ok(0));
    assert_eq!(recv(a, 99, WAITALL), Ok(b"last words".to_vec()));
    // A long send that is cut short says how far it came, and why with the next call.
    let (a, b) = connection();
    PORT.with(|v| v.set(me(a).unwrap().1));
    let _ = b;
    let (_, t) = p.thread(move || {
        let long = pattern(500_000);
        (send(a, &long, 0), recv(a, 9, 0), recv(a, 9, 0))
    });
    std::thread::sleep(Wait::from_millis(100));
    reset(&p, a);
    let (x, y, z) = t.join().unwrap();
    assert!((1..500_000).contains(&x.unwrap()));
    assert_eq!((y, z), (Err(ECONNRESET), Ok(vec![])));
    // The same of two buffers, cut short in the second.
    let (a, b) = connection();
    PORT.with(|v| v.set(me(a).unwrap().1));
    let _ = b;
    let (_, t) = p.thread(move || {
        let mut long = pattern(500_000);
        let (x, y) = long.split_at_mut(10);
        let mut v = [iov(x), iov(y)];
        let sent = c!(ty_sendmsg(a, &msg(&mut v), 0));
        (sent, recv(a, 9, 0), recv(a, 9, 0))
    });
    std::thread::sleep(Wait::from_millis(100));
    reset(&p, a);
    let (x, y, z) = t.join().unwrap();
    assert!((11..500_000).contains(&x.unwrap()));
    assert_eq!((y, z), (Err(ECONNRESET), Ok(vec![])));
    // One of several steps that moves nothing is told it, and takes it.
    for out in [true, false] {
        let (a, _b) = connection();
        PORT.with(|v| v.set(me(a).unwrap().1));
        reset(&p, a);
        assert_eq!(poll(a, POLLIN, 5000) & POLLERR, POLLERR);
        let r = if out {
            send(a, &pattern(40_000), 0).map(|_| vec![])
        } else {
            recv(a, 99, WAITALL)
        };
        assert_eq!((r, recv(a, 9, 0)), (Err(ECONNRESET), Ok(vec![])));
    }
}

#[test]
fn a_note_cuts_a_long_send() {
    let p = one();
    let (a, b) = connection();
    // It stops in the middle of the kernel's one write.
    assert_eq!(send(a, &pattern(50_000), 0), Ok(50_000));
    let (q, t) = p.thread(move || send(a, &pattern(500_000), 0));
    std::thread::sleep(Wait::from_millis(100));
    assert!(!t.is_finished());
    q.note.store(true, Ordering::SeqCst);
    let k = t.join().unwrap().unwrap();
    assert!((1..500_000).contains(&k));
    assert_eq!(recv(b, 50_000, WAITALL).unwrap(), pattern(50_000));
    assert_eq!(recv(b, k, WAITALL).unwrap(), &pattern(500_000)[..k]);
}

#[test]
fn a_datagram_goes_and_comes() {
    let p = one();
    let (a, b) = (socket(DGRAM), socket(DGRAM));
    bind(a, HERE, 0).unwrap();
    let to = me(a).unwrap();
    let ta = addr(to.0, to.1);
    let say = |m: &[u8]| c!(ty_sendto(b, m.as_ptr(), m.len(), 0, ta.as_ptr(), 16));
    assert_eq!(say(b"one"), Ok(3));
    assert_eq!(say(b""), Ok(0));
    assert_eq!(say(&pattern(32512)), Ok(32512));
    assert_eq!(say(&pattern(32513)), Err(EMSGSIZE));
    assert_eq!(peer(b), Err(ENOTCONN));
    assert_eq!(poll(a, POLLIN, 5000), POLLIN);
    assert_eq!(waiting(a), Ok(3));
    let (mut m, mut from, mut n) = ([0u8; 2], [0u8; 16], 16);
    let r = c!(ty_recvfrom(
        a,
        m.as_mut_ptr(),
        2,
        PEEK | TRUNC,
        from.as_mut_ptr(),
        &mut n
    ));
    assert_eq!((r, &m, name(&from).1), (Ok(3), b"on", me(b).unwrap().1));
    let mut h = msg(&mut [iov(&mut m)]);
    h.name = from.as_mut_ptr();
    h.namelen = 16;
    let mut control = [0u8; 64];
    h.control = control.as_mut_ptr();
    h.controllen = 64;
    assert_eq!(c!(ty_recvmsg(a, &mut h, 0)), Ok(2));
    assert_eq!((h.flags, h.namelen, h.controllen), (TRUNC, 16, 32));
    assert_eq!(control[20..28], [127, 0, 0, 1, 127, 0, 0, 1]);
    assert_eq!(recv(a, 9, 0), Ok(vec![]));
    assert!(recv(a, 40000, 0).unwrap() == pattern(32512));
    assert_eq!(recv(a, 9, DONTWAIT), Err(EAGAIN));
    // Connected, only its peer is heard, and the peer's closed port is told once.
    connect(b, to.0, to.1).unwrap();
    assert_eq!(send(b, b"two", 0), Ok(3));
    assert_eq!(recv(a, 9, WAITALL), Ok(b"two".to_vec()));
    // write(2) has the same bound, and what is too long is refused whole.
    let long = pattern(32513);
    assert_eq!(c!(ty_write(b, long.as_ptr(), 32512)), Ok(32512));
    assert_eq!(c!(ty_write(b, long.as_ptr(), 32513)), Err(EMSGSIZE));
    assert!(recv(a, 40000, 0).unwrap() == pattern(32512));
    assert_eq!(recv(a, 9, DONTWAIT), Err(EAGAIN));
    close(a);
    assert_eq!(send(b, b"nobody", 0), Ok(6));
    p.turns(3);
    assert_eq!(option(b, SOL_SOCKET, SO_ERROR), Ok(ECONNREFUSED));
    assert_eq!(option(b, SOL_SOCKET, SO_ERROR), Ok(0));
    assert_eq!(c!(ty_connect(b, [0u8; 16].as_ptr(), 16)), Ok(0));
    assert_eq!(c!(ty_shutdown(b, 2)), Err(ENOTCONN));
    assert_eq!(p.lock().0.mapped, 0);
}

#[test]
fn the_other_end_of_a_name_must_be_the_same_net() {
    let p = one();
    let (l, port) = listener();
    connect(socket(STREAM), HERE, port).unwrap();
    // This process has another /net now, whose conversations have the same numbers.
    p.lock().0.mount = Some(8);
    assert_eq!(accept(l), Err(ENETDOWN));
    assert_eq!(c!(ty_listen(l, 1)), Err(ENETDOWN));
    p.lock().0.mount = None;
    assert_eq!(accept(l), Err(ENETDOWN));
    assert_eq!(c!(ty_listen(l, 1)), Err(ENETDOWN));
    // Its own ends the descriptor knows by itself, and with no other number to spare.
    p.lock().0.limit = 2;
    assert_eq!(me(l), Ok((HERE, port)));
    assert_eq!(peer(l), Err(ENOTCONN));
    p.lock().0.limit = 9;
    assert_eq!(p.lock().0.open_fds(), 2);
    p.lock().0.mount = Some(7);
    assert!(accept(l).is_ok());
}

#[test]
fn any_number_can_be_watched() {
    let p = one();
    let (a, b) = connection();
    let mut last = a;
    for _ in 0..90 {
        last = c!(ty_fcntl(b, 0, 0)).unwrap() as i32;
    }
    assert!(last > 64);
    let mut set = [0u64; 16];
    set[last as usize / 64] |= 1 << (last % 64);
    let want = set;
    let null = std::ptr::null_mut;
    let mut now = [0i64; 2];
    let r = c!(ty_select(
        last + 1,
        set.as_mut_ptr(),
        null(),
        null(),
        &mut now
    ));
    assert_eq!((r, set), (Ok(0), [0; 16]));
    assert_eq!(send(a, b"x", 0), Ok(1));
    set = want;
    let r = c!(ty_select(
        last + 1,
        set.as_mut_ptr(),
        null(),
        null(),
        std::ptr::null_mut()
    ));
    assert_eq!((r, set), (Ok(1), want));
    // And any number at once, each with its own answer.
    let mut many = [0u64; 16];
    (b..=last).for_each(|f| many[f as usize / 64] |= 1 << (f % 64));
    set = many;
    set[a as usize / 64] |= 1 << (a % 64);
    let r = c!(ty_select(
        last + 1,
        set.as_mut_ptr(),
        null(),
        null(),
        std::ptr::null_mut()
    ));
    assert_eq!((r, set), (Ok((last - b + 1) as usize), many));
    let ask = |fd| PollFd {
        fd,
        events: POLLIN,
        revents: 9,
    };
    let mut all: Vec<PollFd> = (0..1024)
        .map(|i| ask(if i % 2 == 1 { -1 } else { last }))
        .collect();
    assert_eq!(c!(ty_poll(all.as_mut_ptr(), 1024, -1)), Ok(512));
    assert!(all
        .iter()
        .enumerate()
        .all(|(i, f)| f.revents == [POLLIN, 0][i % 2]));
    all.push(ask(last));
    assert_eq!(c!(ty_poll(all.as_mut_ptr(), 1025, 0)), Err(EINVAL));
    // POLLIN and POLLOUT have a second name each, and whoever asks by it is answered by it.
    assert_eq!(poll(a, RDNORM, 0), 0);
    assert_eq!(poll(b, RDNORM, 0), RDNORM);
    assert_eq!(poll(b, RDNORM | POLLIN, 0), RDNORM | POLLIN);
    assert_eq!(poll(b, RDNORM | POLLOUT, 0), RDNORM | POLLOUT);
    assert_eq!(poll(a, RDNORM | WRNORM, 0), WRNORM);
    assert_eq!(poll(a, POLLIN | WRNORM, 0), WRNORM);
    assert_eq!(poll(socket(STREAM), WRNORM, 0), WRNORM | POLLHUP);
    drop(p);
}

#[test]
fn select_answers_what_was_asked() {
    let p = one();
    let (a, b) = connection();
    let bit = |f: i32| 1u64 << f;
    let mut now = [0i64; 2];
    let null = std::ptr::null_mut;
    assert_eq!(send(b, b"x", 0), Ok(1));
    // The answer is a number of bits: readable and writable is two.
    let (mut r, mut w, mut e) = (bit(a) | bit(b), bit(a), bit(a) | bit(b));
    let n = c!(ty_select(
        a.max(b) + 1,
        &mut r,
        &mut w,
        &mut e,
        std::ptr::null_mut()
    ));
    assert_eq!((n, r, w, e), (Ok(2), bit(a), bit(a), 0));
    // A set need not be longer than the number says.
    let (mut r, mut w, mut e) = ([bit(a), !0], [0, !0], [bit(b), !0]);
    let n = c!(ty_select(
        64,
        r.as_mut_ptr(),
        w.as_mut_ptr(),
        e.as_mut_ptr(),
        &mut now
    ));
    assert_eq!(n, Ok(1));
    assert_eq!((r, w, e), ([bit(a), !0], [0, !0], [0, !0]));
    let (mut r, mut e): (u64, u64);
    // No descriptor has an exceptional condition: to ask for one waits, whatever else
    // the descriptor has to say, and the time given is the time waited.
    let s = socket(STREAM);
    assert_eq!(poll(s, 0, 0), POLLHUP);
    (e, now[1]) = (bit(s), 60_000);
    let t0 = std::time::Instant::now();
    let n = c!(ty_select(s + 1, null(), null(), &mut e, &mut now));
    assert_eq!((n, e), (Ok(0), 0));
    assert!(t0.elapsed().as_millis() >= 60);
    // A number that names nothing fails the call, and the sets stay as they were.
    close(b);
    (r, e) = (bit(a), bit(b));
    let n = c!(ty_select(
        a.max(b) + 1,
        &mut r,
        null(),
        &mut e,
        std::ptr::null_mut()
    ));
    assert_eq!((n, r, e), (Err(EBADF), bit(a), bit(b)));
    (r, e) = (bit(b), 0);
    let n = c!(ty_select(
        b + 1,
        &mut r,
        null(),
        &mut e,
        std::ptr::null_mut()
    ));
    assert_eq!((n, r), (Err(EBADF), bit(b)));
    drop(p);
}

#[test]
fn a_file_is_no_socket() {
    let p = one();
    let f = p.open_plain("/net/tcp/stats");
    assert_eq!(send(f, b"x", 0), Err(ENOTSOCK));
    assert_eq!(recv(f, 9, 0), Err(ENOTSOCK));
    assert_eq!(recv(f, 9, WAITALL), Err(ENOTSOCK));
    assert_eq!(bind(f, HERE, 1), Err(ENOTSOCK));
    assert_eq!(connect(f, HERE, 1), Err(ENOTSOCK));
    assert_eq!(accept(f), Err(ENOTSOCK));
    assert_eq!(c!(ty_shutdown(f, 2)), Err(ENOTSOCK));
    assert_eq!(option(f, SOL_SOCKET, SO_ERROR), Err(ENOTSOCK));
    assert_eq!(waiting(f), Err(25));
    assert_eq!(waiting(55), Err(9));
    assert_eq!(accept(55), Err(9));
    assert_eq!(accept(-1), Err(9));
    // What is wrong with the transfer comes after what is wrong with the descriptor.
    let long = [0u8; 40000];
    for (fd, e) in [(55, EBADF), (f, ENOTSOCK)] {
        assert_eq!(send(fd, &long, 0), Err(e));
        assert_eq!(send(fd, b"x", OOB), Err(e));
        assert_eq!(recv(fd, 9, OOB), Err(e));
    }
    // So with what the C library refuses by itself; a socket is told that.
    let u = socket(DGRAM);
    let v6 = [10u8, 0, 0, 80, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0];
    for (fd, own) in [(55, Some(EBADF)), (f, Some(ENOTSOCK)), (u, None)] {
        let is = |e| Err(own.unwrap_or(e));
        let (mut m, mut odd) = ([0u8; 1], [0u8; 32]);
        odd[0] = 28;
        let (many, all) = (usize::MAX, m.as_mut_ptr());
        assert_eq!(c!(ty_send(fd, all, many, 0)), is(EINVAL));
        assert_eq!(c!(ty_recv(fd, all, many, 0)), is(EINVAL));
        let r = c!(ty_sendto(fd, all, 1, 0, v6.as_ptr(), 16));
        assert_eq!(r, is(EAFNOSUPPORT));
        assert_eq!(c!(ty_sendmsg(fd, std::ptr::null(), 0)), is(EFAULT));
        assert_eq!(c!(ty_recvmsg(fd, std::ptr::null_mut(), 0)), is(EFAULT));
        let mut v = [iov(&mut m)];
        let mut h = msg(&mut v);
        (h.name, h.namelen) = (v6.as_ptr() as *mut u8, 16);
        assert_eq!(c!(ty_sendmsg(fd, &h, 0)), is(EAFNOSUPPORT));
        (h.namelen, h.control, h.controllen) = (0, odd.as_mut_ptr(), 32);
        assert_eq!(c!(ty_sendmsg(fd, &h, 0)), is(EINVAL));
        h.iovlen = 1025;
        assert_eq!(c!(ty_sendmsg(fd, &h, 0)), is(EMSGSIZE));
        assert_eq!(c!(ty_recvmsg(fd, &mut h, 0)), is(EMSGSIZE));
        let none = std::ptr::null_mut;
        let r = c!(ty_accept4(fd, none(), std::ptr::null_mut(), 1));
        assert_eq!(r, is(EINVAL));
        for room in [none(), odd.as_mut_ptr()] {
            let r = c!(ty_getsockopt(
                fd,
                SOL_SOCKET,
                17, // SO_PEERCRED
                room.cast(),
                &mut 12
            ));
            assert_eq!(r, is(ENOPROTOOPT));
        }
        // Nothing to send or take is nothing to refuse, but for that.
        let nothing = own.map_or(Ok(0), Err);
        assert_eq!(c!(ty_sendmmsg(fd, std::ptr::null_mut(), 0, 0)), nothing);
        let r = c!(ty_recvmmsg(
            fd,
            std::ptr::null_mut(),
            0,
            0,
            std::ptr::null_mut()
        ));
        assert_eq!(r, nothing);
    }
    // One of another family is a socket until it is closed.
    let s = p.open_end(End {
        accepted: true,
        largest: 4096,
        ..End::default()
    });
    for want in [Ok(0), Err(EBADF)] {
        let null = std::ptr::null_mut();
        assert_eq!(c!(ty_sendmmsg(s, std::ptr::null_mut(), 0, 0)), want);
        assert_eq!(c!(ty_recvmmsg(s, std::ptr::null_mut(), 0, 0, null)), want);
        if want.is_ok() {
            close(s);
        }
    }
    assert_eq!(p.lock().0.open_fds(), 2);
}

/// The other kinds of socket are the same calls': _pouch_pair.h's rules hold for them.
#[test]
fn an_end_of_a_pair_is_told_from_a_conversation() {
    let p = one();
    for (accepted, largest) in [(false, 16384), (false, 32768), (true, 4096)] {
        let s = p.open_end(End {
            accepted,
            largest,
            ..End::default()
        });
        let packets = largest == 32768;
        let kind = if packets { 5 } else { STREAM };
        assert_eq!(option(s, SOL_SOCKET, SO_TYPE), Ok(kind));
        assert_eq!(option(s, SOL_SOCKET, SO_DOMAIN), Ok(1));
        assert_eq!(option(s, SOL_SOCKET, SO_PROTOCOL), Ok(0));
        assert_eq!(option(s, SOL_SOCKET, SO_ERROR), Ok(0));
        assert_eq!(option(s, SOL_SOCKET, SO_ACCEPTCONN), Ok(0));
        let room = option(s, SOL_SOCKET, SO_RCVBUF);
        assert_eq!(
            room,
            if accepted {
                Err(ENOPROTOOPT)
            } else {
                Ok(largest as i32 * 2)
            }
        );
        assert_eq!(option(s, TCP, TCP_NODELAY), Err(ENOPROTOOPT));
        assert_eq!(set(s, SOL_SOCKET, SO_SNDBUF, 9), Ok(0));
        assert_eq!(set(s, SOL_SOCKET, SO_BROADCAST, 1), Err(ENOPROTOOPT));
        assert_eq!(set(s, SOL_SOCKET, SO_REUSEADDR, 1), Err(ENOPROTOOPT));
        assert_eq!(set(s, TCP, TCP_NODELAY, 1), Err(ENOPROTOOPT));
        assert_eq!(set(s, IP, IP_PKTINFO, 1), Err(ENOPROTOOPT));
        assert_eq!(
            c!(ty_setsockopt(s, SOL_SOCKET, SO_SNDBUF, &9, 3)),
            Err(EINVAL)
        );

        let (mut who, mut n) = ([0i32; 3], 12);
        let r = c!(ty_getsockopt(
            s,
            SOL_SOCKET,
            SO_PEERCRED,
            who.as_mut_ptr(),
            &mut n
        ));
        assert_eq!(r, if accepted { Ok(0) } else { Err(ENOPROTOOPT) });
        assert_eq!(who, if accepted { [77, 1000, 1001] } else { [0; 3] });

        for f in [ty_getsockname, ty_getpeername] {
            let (mut a, mut n) = ([7u8; 16], 16);
            assert_eq!(c!(f(s, a.as_mut_ptr(), &mut n)), Ok(0));
            assert_eq!((&a[..3], n), (&[1, 0, 7][..], 2));
            assert_eq!(c!(f(s, a.as_mut_ptr(), std::ptr::null_mut())), Err(EFAULT));
        }
        for how in 0..3 {
            assert_eq!(c!(ty_shutdown(s, how)), Err(EOPNOTSUPP));
        }
        assert_eq!(bind(s, HERE, 0), Err(EINVAL));
        assert_eq!(connect(s, HERE, 1), Err(EISCONN));
        assert_eq!(c!(ty_listen(s, 1)), Err(EINVAL));
        assert_eq!(accept(s), Err(EINVAL));

        // It has its peer: a name is refused, one of its own family and any other.
        let family = [1u8, 0, b'/', 0];
        let inet = addr(HERE, 9);
        for (a, n) in [(family.as_ptr(), 4), (inet.as_ptr(), 16)] {
            assert_eq!(c!(ty_sendto(s, b"abc".as_ptr(), 3, 0, a, n)), Err(EISCONN));
        }
        assert_eq!(send(s, b"abc", 0), Ok(3));
        assert_eq!(send(s, b"abc", 0x80 | NOSIGNAL), Ok(3)); // MSG_EOR
        assert_eq!(send(s, b"abc", 1), Err(EOPNOTSUPP)); // MSG_OOB
        let mut b = *b"onetwo";
        let (x, y) = b.split_at_mut(3);
        let mut v = [iov(x), iov(y)];
        let mut m = msg(&mut v);
        assert_eq!(c!(ty_sendmsg(s, &m, 0)), Ok(6));
        let mut room = [0u8; 32];
        (room[0], room[8], room[12]) = (20, 1, 1); // SCM_RIGHTS with one descriptor
        (m.control, m.controllen) = (room.as_mut_ptr(), 32);
        assert_eq!(c!(ty_sendmsg(s, &m, 0)), Err(EOPNOTSUPP));
        let big = pattern(40000);
        assert_eq!(
            send(s, &big, 0),
            if packets { Err(EMSGSIZE) } else { Ok(40000) }
        );
        let sent = p.end(s, |e| std::mem::take(&mut e.sent));
        assert_eq!(sent[..3], [&b"abc"[..], b"abc", b"onetwo"]);
        let sizes: Vec<usize> = sent[3..].iter().map(|m| m.len()).collect();
        assert_eq!(
            sizes,
            if packets {
                vec![]
            } else if accepted {
                vec![40000]
            } else {
                vec![16384, 16384, 7232]
            }
        );
        assert!(packets || sent[3..].concat() == big);

        let put = |b: &[u8]| p.end(s, |e| e.came.push_back(b.to_vec()));
        put(b"hello");
        assert_eq!(waiting(s), if accepted { Err(25) } else { Ok(5) });
        assert_eq!(recv(s, 9, 0), Ok(b"hello".to_vec()));
        put(b"hello");
        let (mut a, mut n, mut b) = ([7u8; 16], 16, [0u8; 9]);
        assert_eq!(
            c!(ty_recvfrom(s, b.as_mut_ptr(), 9, 0, a.as_mut_ptr(), &mut n)),
            Ok(5)
        );
        assert_eq!((n, a), (0, [7; 16]));
        put(b"hello");
        let (mut b, mut room) = ([0u8; 4], [0u8; 64]);
        let (x, y) = b.split_at_mut(1);
        let mut v = [iov(x), iov(y)];
        let mut m = msg(&mut v);
        (m.name, m.namelen, m.control, m.controllen) = (a.as_mut_ptr(), 16, room.as_mut_ptr(), 64);
        assert_eq!(c!(ty_recvmsg(s, &mut m, 0x40000000)), Ok(4)); // MSG_CMSG_CLOEXEC
        assert_eq!((m.namelen, m.controllen), (0, 0));
        assert_eq!(m.flags, if packets { TRUNC } else { 0 });
        assert_eq!(&b, b"hell");
        if !packets {
            assert_eq!(recv(s, 9, 0), Ok(b"o".to_vec()));
            put(b"he");
            put(b"llo");
            assert_eq!(recv(s, 5, WAITALL), Ok(b"hello".to_vec()));
        }
        put(b"one");
        put(b"three");
        let mut b2 = [[0u8; 9]; 2];
        let mut v = b2.each_mut().map(|m| iov(m));
        let mut many = v.each_mut().map(|i| Many {
            msg: msg(std::slice::from_mut(i)),
            len: 99,
        });
        let r = c!(ty_recvmmsg(
            s,
            many.as_mut_ptr(),
            2,
            0,
            std::ptr::null_mut()
        ));
        assert_eq!((r, many.map(|m| m.len)), (Ok(2), [3, 5]));
        assert_eq!((&b2[0][..3], &b2[1][..5]), (&b"one"[..], &b"three"[..]));
        assert_eq!(recv(s, 9, PEEK), Err(EOPNOTSUPP));
        let empty = recv(s, 9, DONTWAIT);
        assert_eq!(empty, Err(if accepted { EOPNOTSUPP } else { EAGAIN }));
        let mut on = 1;
        assert_eq!(c!(ty_ioctl(s, FIONBIO, &mut on as *mut i32)), Ok(0));
        assert_eq!(c!(ty_fcntl(s, F_GETFL)), Ok(0o4002));
        assert_eq!(recv(s, 9, 0), Err(EAGAIN));
        assert_eq!(recv(s, 9, DONTWAIT), Err(EAGAIN));
    }
    // Nor does a conversation become one of them.
    let s = socket(STREAM);
    let (mut who, mut n) = ([0i32; 3], 12);
    let r = c!(ty_getsockopt(
        s,
        SOL_SOCKET,
        SO_PEERCRED,
        who.as_mut_ptr(),
        &mut n
    ));
    assert_eq!(r, Err(ENOPROTOOPT));
    let u = socket(DGRAM);
    let family = [1u8, 0, b'/', 0];
    let r = c!(ty_sendto(u, b"abc".as_ptr(), 3, 0, family.as_ptr(), 4));
    assert_eq!(r, Err(EAFNOSUPPORT));
    assert_eq!(send(u, b"abc", 1), Err(EOPNOTSUPP));
    assert_eq!(recv(u, 9, 1), Err(EOPNOTSUPP));
    assert_eq!(p.lock().0.open_fds(), 5);
}

/// The address of x, asked for by the resolver.
const QUESTION: [u8; 19] = [
    0x12, 0x34, 1, 0, 0, 1, 0, 0, 0, 0, 0, 0, 1, b'x', 0, 0, 1, 0, 1,
];

fn ask(servers: &[[u8; 4]]) -> Result<Vec<u8>, i32> {
    let mut a = vec![0u8; 4800];
    let n = c!(ty_ask(
        servers.as_ptr(),
        servers.len() as i32,
        QUESTION.as_ptr(),
        QUESTION.len() as i32,
        a.as_mut_ptr(),
        4800,
    ))?;
    a.truncate(n);
    Ok(a)
}

/// One socket asks two servers, and what counts is who answers: the first is silent, and a
/// stranger who knows the question is not heard.
#[test]
fn two_servers_are_asked_by_one_socket() {
    let p = one();
    let ips = [[127, 0, 0, 2], [127, 0, 0, 3], [127, 0, 0, 4]];
    let [silent, second, stranger] = ips.map(|ip| {
        let s = socket(DGRAM);
        bind(s, ip, 53).unwrap();
        s
    });
    let (_, servers) = p.thread(move || {
        let (mut m, mut from, mut n) = ([0u8; 512], [0u8; 16], 16);
        let mut ports = Vec::new();
        for s in [silent, second] {
            let k = c!(ty_recvfrom(
                s,
                m.as_mut_ptr(),
                512,
                0,
                from.as_mut_ptr(),
                &mut n
            ));
            assert_eq!(m[..k.unwrap()], QUESTION);
            ports.push(name(&from));
        }
        assert_eq!(ports[0], ports[1]);
        let mut answer = QUESTION.to_vec();
        answer[2] |= 0x80;
        for (s, last) in [(stranger, b'?'), (second, b'!')] {
            let a = [&answer[..], &[last]].concat();
            let r = c!(ty_sendto(s, a.as_ptr(), a.len(), 0, from.as_ptr(), 16));
            assert_eq!(r, Ok(a.len()));
        }
    });
    let a = ask(&ips[..2]).unwrap();
    servers.join().unwrap();
    assert_eq!((a.len(), a[2], a[19]), (20, 0x81, b'!'));
    assert_eq!(p.lock().0.open_fds(), 3);
}

#[test]
fn a_long_answer_comes_over_a_connection() {
    let p = one();
    let (u, l) = (socket(DGRAM), socket(STREAM));
    bind(u, HERE, 53).unwrap();
    bind(l, HERE, 53).unwrap();
    c!(ty_listen(l, 5)).unwrap();
    let question = QUESTION.to_vec();
    let (_, server) = p.thread(move || {
        let (mut m, mut from, mut n) = ([0u8; 512], [0u8; 16], 16);
        let k = c!(ty_recvfrom(
            u,
            m.as_mut_ptr(),
            512,
            0,
            from.as_mut_ptr(),
            &mut n
        ))
        .unwrap();
        assert_eq!(m[..k], question);
        // Truncated: ask again over TCP.
        m[2] |= 0x82;
        c!(ty_sendto(u, m.as_ptr(), k, 0, from.as_ptr(), 16)).unwrap();
        let s = accept(l).unwrap();
        let ask = recv(s, k + 2, WAITALL).unwrap();
        assert_eq!((&ask[..2], &ask[2..]), (&[0, k as u8][..], &question[..]));
        let mut long = question.clone();
        long[2] |= 0x80;
        long.extend(pattern(3000));
        let mut frame = (long.len() as u16).to_be_bytes().to_vec();
        frame.extend(&long);
        send(s, &frame[..700], 0).unwrap();
        std::thread::sleep(Wait::from_millis(20));
        send(s, &frame[700..], 0).unwrap();
        close(s);
        long
    });
    let a = ask(&[HERE]).unwrap();
    let long = server.join().unwrap();
    assert!(a == long);
    assert_eq!(p.lock().0.open_fds(), 2);
}

#[test]
fn what_a_socket_says_of_itself() {
    let p = one();
    let (s, u) = (socket(STREAM), socket(DGRAM));
    let of = |what| option(u, SOL_SOCKET, what);
    assert_eq!((of(SO_TYPE), of(SO_PROTOCOL)), (Ok(DGRAM), Ok(UDP)));
    assert_eq!((of(SO_SNDBUF), of(SO_RCVBUF)), (Ok(212992), Ok(212992)));
    assert_eq!((of(SO_ACCEPTCONN), of(SO_ERROR)), (Ok(0), Ok(0)));
    assert_eq!(option(u, TCP, TCP_NODELAY), Err(ENOPROTOOPT));
    assert_eq!(set(u, TCP, TCP_NODELAY, 1), Err(ENOPROTOOPT));
    assert_eq!(set(u, SOL_SOCKET, SO_BROADCAST, 1), Ok(0));
    // What it can only be, it says that it is.
    for fd in [s, u] {
        for what in [SO_REUSEADDR, SO_REUSEPORT, SO_BROADCAST] {
            assert_eq!(option(fd, SOL_SOCKET, what), Ok(1));
        }
    }
    let ip = |fd| (option(fd, IP, IP_PKTINFO), option(fd, IP, IP_MTU_DISCOVER));
    assert_eq!(ip(u), (Ok(1), Ok(2)));
    assert_eq!(ip(s), (Err(ENOPROTOOPT), Err(ENOPROTOOPT)));
    assert_eq!(set(u, SOL_SOCKET, SO_RCVBUF, 1 << 20), Ok(0));
    assert_eq!(set(u, IP, IP_PKTINFO, 1), Ok(0));
    assert_eq!(set(s, IP, IP_PKTINFO, 1), Err(ENOPROTOOPT));
    // It never breaks a datagram up, and cannot be told to.
    let mtu = |v| set(u, IP, IP_MTU_DISCOVER, v);
    assert_eq!((mtu(2), mtu(3)), (Ok(0), Ok(0)));
    assert_eq!(mtu(0), Err(ENOPROTOOPT));

    let (mut n, mut v, one) = (1, -1, 1);
    let (null, none) = (std::ptr::null_mut(), std::ptr::null_mut());
    let reuse = |v, n| c!(ty_setsockopt(s, SOL_SOCKET, SO_REUSEADDR, v, n));
    assert_eq!(reuse(std::ptr::null(), 4), Err(EFAULT));
    assert_eq!(reuse(&one, 3), Err(EINVAL));
    let r = c!(ty_getsockopt(s, SOL_SOCKET, SO_TYPE, &mut v, &mut n));
    assert_eq!((r, n, v), (Ok(0), 1, !0xff | STREAM));
    let r = c!(ty_getsockopt(s, SOL_SOCKET, SO_TYPE, none, &mut n));
    assert_eq!(r, Err(EFAULT));
    let mut a = [0u8; 16];
    assert_eq!(c!(ty_getsockname(s, null, &mut n)), Err(EFAULT));
    assert_eq!(
        c!(ty_getpeername(s, a.as_mut_ptr(), null.cast())),
        Err(EFAULT)
    );
    c!(ty_listen(s, 5)).unwrap();
    assert_eq!(c!(ty_accept(s, a.as_mut_ptr(), null.cast())), Err(EFAULT));
    assert_eq!(c!(ty_bind(u, a.as_ptr(), 1)), Err(EINVAL));

    for want in [1, 0] {
        c!(ty_ioctl(u, FIONBIO, &mut { want } as *mut i32)).unwrap();
        assert_eq!(c!(ty_fcntl(u, F_GETFL)), Ok(2 | want as usize * 0o4000));
    }
    assert_eq!(c!(ty_ioctl(u, FIONBIO, null)), Err(EFAULT));
    assert_eq!(c!(ty_ioctl(u, FIONREAD, null)), Err(EFAULT));
    assert_eq!(waiting(u), Ok(0));

    // An echo request's conversation is a socket too, of a kind that is not made here.
    let clone = p.open_plain("/net/icmp/clone");
    let mut b = [0u8; 9];
    let k = c!(ty_read(clone, b.as_mut_ptr(), 9)).unwrap();
    let n = std::str::from_utf8(&b[..k]).unwrap().trim();
    let echo = p.open_plain(&format!("/net/icmp/{n}/data"));
    assert_eq!(me(echo), Err(EOPNOTSUPP));
    assert_eq!(option(echo, SOL_SOCKET, SO_TYPE), Err(EOPNOTSUPP));
    assert_eq!(recv(echo, 9, WAITALL | PEEK), Err(EOPNOTSUPP));
    assert_eq!(send(echo, &[0; 40000], 0), Err(EMSGSIZE));
    assert_eq!(c!(ty_sendmsg(echo, std::ptr::null(), 0)), Err(EFAULT));
    assert_eq!(p.lock().0.open_fds(), 4);
}

#[test]
fn a_look_at_a_stream_takes_nothing() {
    let _p = one();
    let (a, b) = connection();
    assert_eq!(send(a, b"abc", 0), Ok(3));
    assert_eq!(poll(b, POLLIN, 5000), POLLIN);
    // The bytes that are there are not seen twice, however many are asked for.
    assert_eq!(recv(b, 9, WAITALL | PEEK), Ok(b"abc".to_vec()));
    assert_eq!(recv(b, 9, WAITALL | DONTWAIT), Ok(b"abc".to_vec()));
    assert_eq!(recv(b, 9, WAITALL | DONTWAIT), Err(EAGAIN));
    close(a);
    assert_eq!(recv(b, 9, WAITALL), Ok(vec![]));
}

/// `from` and what came with it, by recvmsg into elements of `rooms` bytes.
fn take(fd: i32, rooms: &[usize]) -> Result<(Vec<u8>, i32, Name, Vec<u8>), i32> {
    let mut parts: Vec<Vec<u8>> = rooms.iter().map(|&n| vec![0; n]).collect();
    let mut v: Vec<Iov> = parts.iter_mut().map(|b| iov(b)).collect();
    let (mut from, mut control) = ([0u8; 16], [0u8; 32]);
    let mut m = msg(&mut v);
    (m.name, m.namelen) = (from.as_mut_ptr(), 16);
    (m.control, m.controllen) = (control.as_mut_ptr(), 32);
    let n = c!(ty_recvmsg(fd, &mut m, 0))?;
    assert_eq!((m.namelen, m.controllen), (16, 32));
    let mut all = parts.concat();
    assert!(all[n..].iter().all(|&b| b == 0));
    all.truncate(n);
    Ok((all, m.flags, name(&from), control[20..24].to_vec()))
}

#[test]
fn a_datagram_in_pieces() {
    let p = one();
    let (a, b) = (socket(DGRAM), socket(DGRAM));
    bind(a, [0; 4], 0).unwrap();
    let port = me(a).unwrap().1;
    let to = addr(HERE, port);
    let whole = pattern(9000);
    let say = |cuts: &[usize], control: &mut [u8]| {
        let mut src = whole.clone();
        let mut v = Vec::new();
        for w in cuts.windows(2) {
            v.push(iov(&mut src[w[0]..w[1]]));
        }
        let mut m = msg(&mut v);
        (m.name, m.namelen) = (to.as_ptr() as *mut u8, 16);
        if !control.is_empty() {
            (m.control, m.controllen) = (control.as_mut_ptr(), control.len() as u32);
        }
        c!(ty_sendmsg(b, &m, 0))
    };
    let here = HERE.to_vec();
    assert_eq!(say(&[0, 2, 2, 9], &mut []), Ok(9));
    let (m, flags, from, at) = take(a, &[4, 0, 4, 9]).unwrap();
    let mine = (HERE, me(b).unwrap().1);
    assert_eq!(
        (&m[..], flags, from, at),
        (&whole[..9], 0, mine, here.clone())
    );
    // It is cut only where it is longer than the room, on the stack and past it.
    for (long, room) in [(9, 9), (9, 8), (4097, 4097), (9000, 9000), (9000, 8999)] {
        assert_eq!(say(&[0, 5, long], &mut []), Ok(long));
        let (m, flags, from, _) = take(a, &[3, room - 3]).unwrap();
        assert_eq!(from, mine);
        assert!(m[..] == whole[..room]);
        assert_eq!(flags, if room < long { TRUNC } else { 0 }, "{long} {room}");
    }
    assert_eq!(say(&[0, 9000], &mut []), Ok(9000));
    let (mut m, mut from, mut n) = (vec![0u8; 33000], [0u8; 16], 16);
    let r = c!(ty_recvfrom(
        a,
        m.as_mut_ptr(),
        33000,
        0,
        from.as_mut_ptr(),
        &mut n
    ));
    assert_eq!((r, name(&from)), (Ok(9000), mine));
    assert!(m[..9000] == whole[..]);
    // Not a byte is written past a buffer that it just fits.
    assert_eq!(say(&[0, 9000], &mut []), Ok(9000));
    (m, n) = (vec![0xaa; 9100], 16);
    let r = c!(ty_recvfrom(
        a,
        m.as_mut_ptr(),
        9000,
        0,
        from.as_mut_ptr(),
        &mut n
    ));
    assert_eq!(r, Ok(9000));
    assert!(m[..9000] == whole[..] && m[9000..].iter().all(|&b| b == 0xaa));
    // Room for control data that is too short is left alone, and that is told. Its
    // padding is not asked for.
    for room in [0u32, 1, 27, 28, 31, 32, 64] {
        assert_eq!(say(&[0, 9], &mut []), Ok(9));
        let mut control = [0xaau8; 64];
        let mut h = msg(&mut []);
        (h.control, h.controllen) = (control.as_mut_ptr(), room);
        assert_eq!(c!(ty_recvmsg(a, &mut h, 0)), Ok(0));
        let fits = room >= 28;
        let cut = if room > 0 && !fits { CTRUNC } else { 0 };
        assert_eq!(h.flags, TRUNC | cut, "{room}");
        let used = if fits { room.min(32) } else { 0 };
        assert_eq!(h.controllen, used);
        assert_eq!(control[used as usize..], [0xaa; 64][used as usize..]);
        if fits {
            assert_eq!((control[0], &control[24..28]), (28, &HERE[..]));
        }
    }
    // Nor more pieces than there may be.
    for n in [1025, -1] {
        let mut h = msg(&mut []);
        h.iovlen = n;
        assert_eq!(c!(ty_recvmsg(a, &mut h, 0)), Err(EMSGSIZE));
        assert_eq!(c!(ty_sendmsg(a, &h, 0)), Err(EMSGSIZE));
    }
    // No room at all takes it too, and the answer may be its real length.
    assert_eq!(say(&[0, 9], &mut []), Ok(9));
    let r = take(a, &[]).unwrap();
    assert_eq!((r.0, r.1), (vec![], TRUNC));
    assert_eq!(say(&[0, 9], &mut []), Ok(9));
    let mut m = [0u8; 4];
    let mut cut = |f| c!(ty_recv(a, m.as_mut_ptr(), 4, f));
    assert_eq!(cut(1), Err(EOPNOTSUPP));
    assert_eq!(cut(TRUNC | PEEK), Ok(9));
    assert_eq!(cut(PEEK), Ok(4));
    assert_eq!(recv(a, 0, 0), Ok(vec![]));
    // So it is however much longer, and where the room is more than any datagram needs.
    assert_eq!(say(&[0, 9000], &mut []), Ok(9000));
    assert_eq!(cut(TRUNC | PEEK), Ok(9000));
    let mut m = vec![0xaau8; 40_000];
    let r = c!(ty_recv(a, m.as_mut_ptr(), 40_000, TRUNC));
    assert_eq!(r, Ok(9000));
    assert!(m[..9000] == whole[..] && m[9000..].iter().all(|&b| b == 0xaa));
    assert_eq!(recv(a, 9, DONTWAIT), Err(EAGAIN));

    // The address it leaves from can be chosen, and not the interface.
    let mut control = [0u8; 32];
    control[0] = 28;
    control[12] = 8;
    control[20..24].copy_from_slice(&[10, 0, 0, 1]);
    assert_eq!(say(&[0, 9], &mut control), Ok(9));
    assert_eq!(take(a, &[9]).unwrap().2 .0, [10, 0, 0, 1]);
    control[20..24].fill(0);
    assert_eq!(say(&[0, 9], &mut control), Ok(9));
    assert_eq!(take(a, &[9]).unwrap().2, mine);
    control[16] = 1;
    assert_eq!(say(&[0, 9], &mut control), Err(ENODEV));
    control[12] = 9;
    assert_eq!(say(&[0, 9], &mut control), Err(EINVAL));
    // Nobody's address is this machine's, as elsewhere.
    let nobody = addr([0; 4], port);
    let r = c!(ty_sendto(b, b"x".as_ptr(), 1, 0, nobody.as_ptr(), 16));
    assert_eq!((r, recv(a, 9, 0)), (Ok(1), Ok(b"x".to_vec())));
    assert_eq!(p.lock().0.mapped, 0);
}

/// A datagram socket's connect only names the peer: it waits for nothing, not even for room
/// to send, which this one has none of, since nobody answers for the address it sent to.
#[test]
fn a_datagram_socket_does_not_dial() {
    let _p = one();
    let s = socket(DGRAM | NONBLOCK);
    assert_eq!(connect(s, [10, 0, 0, 9], 5000), Ok(0));
    let sent = (0..99).take_while(|_| send(s, b"x", 0).is_ok()).count();
    assert!(sent > 0 && sent < 99);
    assert_eq!((send(s, b"x", 0), poll(s, POLLOUT, 0)), (Err(EAGAIN), 0));
    assert_eq!(connect(s, THERE, 5000), Ok(0));
    assert_eq!((peer(s), poll(s, POLLOUT, 0)), (Ok((THERE, 5000)), 0));
}

#[test]
fn a_connected_datagram_socket() {
    let p = one();
    let (a, b) = (socket(DGRAM), socket(DGRAM | NONBLOCK));
    bind(a, HERE, 0).unwrap();
    // It is connected at once, whether it waits or not.
    assert_eq!(connect(b, HERE, me(a).unwrap().1), Ok(0));
    assert_eq!(peer(b), me(a));
    assert_eq!(p.lock().0.open_fds(), 2);
    for m in [&b"x"[..], b"", b"yz"] {
        assert_eq!(send(b, m, 0), Ok(m.len()));
    }
    // An address to leave from is heeded without one to go to.
    let mut control = [0u8; 32];
    (control[0], control[12]) = (28, 8);
    let mut one = *b"1";
    let mut v = [iov(&mut one)];
    let mut m = msg(&mut v);
    (m.control, m.controllen) = (control.as_mut_ptr(), 32);
    control[20..24].copy_from_slice(&[10, 0, 0, 9]);
    assert_eq!(c!(ty_sendmsg(b, &m, 0)), Err(EADDRNOTAVAIL));
    // Many at once: the first is waited for, the rest taken as far as they came.
    let mut b3 = [[0u8; 4]; 4];
    let mut v = b3.each_mut().map(|m| iov(m));
    let mut many: Vec<Many> = v
        .iter_mut()
        .map(|i| Many {
            msg: msg(std::slice::from_mut(i)),
            len: 99,
        })
        .collect();
    let null = std::ptr::null_mut;
    let r = c!(ty_recvmmsg(
        a,
        many.as_mut_ptr(),
        4,
        WAITFORONE as u32,
        null()
    ));
    assert_eq!(r, Ok(3));
    let lens: Vec<u32> = many.iter().map(|m| m.len).collect();
    assert_eq!(lens, [1, 0, 2, 99]);
    let back = me(b).unwrap();
    assert_eq!(connect(a, back.0, back.1), Ok(0));
    for (m, n) in many.iter_mut().zip([1, 0, 2, 3]) {
        unsafe { (*m.msg.iov).len = n };
        m.msg.namelen = 0;
    }
    assert_eq!(c!(ty_sendmmsg(a, many.as_mut_ptr(), 4, 0)), Ok(4));
    let got: Vec<_> = (0..4).map(|_| recv(b, 9, 0).unwrap().len()).collect();
    assert_eq!(got, [1, 0, 2, 3]);
    // The time is looked at after a datagram, and what is left of it told.
    let mut within = |t: &mut [i64; 2]| {
        assert_eq!((send(b, b"p", 0), send(b, b"q", 0)), (Ok(1), Ok(1)));
        let r = c!(ty_recvmmsg(a, many.as_mut_ptr(), 2, 0, t));
        assert_eq!(recv(a, 9, DONTWAIT).is_ok(), r != Ok(2));
        r
    };
    let mut t = [0, 1];
    assert_eq!((within(&mut t), t), (Ok(1), [0, 0]));
    let mut t = [1000, 0];
    assert_eq!((within(&mut t), t[0]), (Ok(2), 999));
    let null = std::ptr::null_mut();
    for mut odd in [[0, 1_000_000_000], [-1, 0], [0, -1]] {
        assert_eq!(c!(ty_recvmmsg(a, null, 1, 0, &mut odd)), Err(EINVAL));
    }
    // An error that comes after the first is the next call's.
    let (x, y) = (socket(DGRAM), socket(DGRAM));
    bind(x, HERE, 0).unwrap();
    bind(y, HERE, 0).unwrap();
    connect(x, HERE, me(y).unwrap().1).unwrap();
    connect(y, HERE, me(x).unwrap().1).unwrap();
    assert_eq!(send(y, b"last", 0), Ok(4));
    close(y);
    let second: Box<dyn FnOnce(&Proc)> = Box::new(move |p| {
        assert_eq!(send(x, b"n", 0), Ok(1));
        p.turns(3);
    });
    let first = Box::new(|p: &Proc| p.lock().0.before = Some(("read", second)));
    p.lock().0.before = Some(("read", first));
    let forever = std::ptr::null_mut();
    let r = c!(ty_recvmmsg(x, many.as_mut_ptr(), 2, 0, forever));
    assert_eq!((r, recv(x, 9, DONTWAIT)), (Ok(1), Err(ECONNREFUSED)));
    assert_eq!(recv(b, 9, 0), Err(EAGAIN));
    // Shut, it has no peer and nothing comes any more.
    c!(ty_shutdown(b, 2)).unwrap();
    assert_eq!(peer(b), Err(ENOTCONN));
    let mut from = ([0xffu8; 16], 16);
    let mut m = [0u8; 9];
    let r = c!(ty_recvfrom(
        b,
        m.as_mut_ptr(),
        9,
        0,
        from.0.as_mut_ptr(),
        &mut from.1
    ));
    assert_eq!((r, from.1), (Ok(0), 0));
}

const EAI_NONAME: i32 = -2;
const EAI_AGAIN: i32 = -3;
const EAI_FAIL: i32 = -4;
const EAI_NODATA: i32 = -5;
const EAI_SYSTEM: i32 = -11;
const AI_CANONNAME: i32 = 2;

fn zero(s: &str) -> Vec<u8> {
    [s.as_bytes(), &[0]].concat()
}

unsafe fn chars(p: *const u8) -> String {
    let c = std::ffi::CStr::from_ptr(p.cast());
    c.to_str().unwrap().into()
}

/// What `host` leads to for a program that means to call port 443 there, and its name.
fn resolve(host: &str, family: i32) -> Result<(Vec<Name>, String), i32> {
    let hints = Info {
        flags: AI_CANONNAME,
        family,
        kind: STREAM,
        proto: 0,
        len: 0,
        addr: std::ptr::null(),
        canon: std::ptr::null(),
        next: std::ptr::null(),
    };
    let mut res = std::ptr::null();
    unsafe {
        let r = ty_getaddrinfo(zero(host).as_ptr(), zero("443").as_ptr(), &hints, &mut res);
        if r != 0 {
            return Err(r);
        }
        let canon = chars((*res).canon);
        let mut all = Vec::new();
        let mut i = res;
        while let Some(info) = i.as_ref() {
            assert_eq!((info.family, info.kind, info.len), (2, STREAM, 16));
            all.push(name(&*info.addr));
            i = info.next;
        }
        ty_freeaddrinfo(res);
        Ok((all, canon))
    }
}

/// A program, and the resolver at the other end of its machine's cable. The cable is only
/// touched under the program's lock.
fn asking() -> (Proc, crate::NicDevice) {
    let (m, far) = with_a_resolver();
    (Proc::new(m, None), far)
}

/// The next question that reaches the resolver.
fn next(p: &Proc, far: &crate::NicDevice) -> (u16, Vec<u8>) {
    let mut q = Vec::new();
    p.until("a question comes", |_| {
        q = questions(far);
        !q.is_empty()
    });
    assert_eq!(q.len(), 1);
    q.remove(0)
}

fn bring(p: &Proc, frame: Vec<u8>) {
    p.lock().0.us.nic.bring(frame);
}

#[test]
fn a_program_finds_a_host() {
    let (p, far) = asking();
    for (host, family) in [("a.test", 0), ("a.test.", 2)] {
        let (_, t) = p.thread(move || resolve(host, family));
        let q = next(&p, &far);
        assert_eq!(q.1[12..], [&labels("a.test")[..], &[0, 1, 0, 1]].concat());
        let two = [("a.test", Ok([1, 2, 3, 4])), ("a.test", Ok([5, 6, 7, 8]))];
        bring(&p, answer(&q, 0, &two));
        p.until("it is told", |_| t.is_finished());
        let (all, canon) = t.join().unwrap().unwrap();
        assert_eq!(all, [([1, 2, 3, 4], 443), ([5, 6, 7, 8], 443)]);
        assert_eq!(canon, "a.test");
        assert_eq!(p.lock().0.open_fds(), 0);
    }
    // As many as an answer can have.
    let (_, t) = p.thread(|| resolve("a.test", 0));
    let q = next(&p, &far);
    let many: Vec<_> = (100..116)
        .map(|n| ("a.test", Ok([222, 222, 222, n])))
        .collect();
    bring(&p, answer(&q, 0, &many));
    let (all, _) = t.join().unwrap().unwrap();
    assert_eq!(all.len(), 16);
    assert_eq!(all[15], ([222, 222, 222, 115], 443));
}

/// What a browser may remember and what it may not.
#[test]
fn a_program_learns_why_there_is_no_address() {
    let (p, far) = asking();
    for (flags, why) in [
        (3, EAI_NONAME),
        (0, EAI_NONAME),
        (2, EAI_AGAIN),
        (5, EAI_AGAIN),
    ] {
        let (_, t) = p.thread(|| resolve("a.test", 0));
        let q = next(&p, &far);
        bring(&p, answer(&q, flags, &[]));
        assert_eq!(t.join().unwrap(), Err(why), "{flags}");
    }
    let (_, t) = p.thread(|| resolve("a.test", 0));
    next(&p, &far);
    later(&mut p.lock().0.us, 11);
    p.until("nobody answers", |_| t.is_finished());
    assert_eq!(t.join().unwrap(), Err(EAI_AGAIN));
    questions(&far);

    // What needs no resolver: nobody is asked, and what can be answered is.
    assert_eq!(resolve("localhost", 0).unwrap().0, [(HERE, 443)]);
    assert_eq!(resolve("10.0.0.7", 2).unwrap().0, [([10, 0, 0, 7], 443)]);
    assert_eq!(resolve("a.test", 10), Err(EAI_NODATA));
    let long = "x".repeat(300);
    for no in [
        "a.test aaaa",
        "a.test\n",
        " a.test",
        "a.test..",
        ".",
        "",
        "a..test",
        &long,
    ] {
        assert_eq!(resolve(no, 0), Err(EAI_NONAME), "{no:?}");
    }
    p.turns(3);
    assert!(questions(&far).is_empty());

    p.lock().0.us.net.reseed_resolver(None);
    assert_eq!(resolve("a.test", 0), Err(EAI_AGAIN));
    // Its own shortage, and no network in its name space.
    p.lock().0.limit = 0;
    assert_eq!(resolve("a.test", 0), Err(EAI_SYSTEM));
    assert_eq!(unsafe { ty_errno() }, EMFILE);
    p.lock().0.limit = 9;
    p.lock().0.mount = None;
    assert_eq!(resolve("a.test", 0), Err(EAI_SYSTEM));
    assert_eq!(unsafe { ty_errno() }, 2);
    assert_eq!(p.lock().0.open_fds(), 0);
}

/// A signal's handler runs and the wait goes on, for the answer to the same question. Who is
/// cancelled leaves nothing open.
#[test]
fn a_program_that_waits_for_a_host_is_disturbed() {
    let (p, far) = asking();
    let (q, t) = p.thread(|| resolve("a.test", 0));
    let asked = next(&p, &far);
    for _ in 0..3 {
        std::thread::sleep(Wait::from_millis(5));
        q.note.store(true, Ordering::SeqCst);
        p.until("the note is taken", |_| !q.note.load(Ordering::SeqCst));
    }
    std::thread::sleep(Wait::from_millis(5));
    assert!(!t.is_finished() && questions(&far).is_empty());
    bring(&p, answer(&asked, 0, &[("a.test", Ok([1, 2, 3, 4]))]));
    assert_eq!(t.join().unwrap().unwrap().0, [([1, 2, 3, 4], 443)]);

    // Another server may do its work while the question is written, as Plan 9's does.
    p.lock().0.other = Some(b"5.6.7.8\n");
    p.lock().0.busy = true;
    let (q, t) = p.thread(|| resolve("b.test", 0));
    q.note.store(true, Ordering::SeqCst);
    p.until("the note is taken", |_| !q.note.load(Ordering::SeqCst));
    p.lock().0.busy = false;
    assert_eq!(t.join().unwrap().unwrap().0, [([5, 6, 7, 8], 443)]);
    p.lock().0.other = None;

    let ask = || {
        let (host, mut res) = (zero("a.test"), std::ptr::null::<Info>());
        let none = std::ptr::null::<u8>();
        ends!(ty_getaddrinfo(
            host.as_ptr(),
            none,
            none,
            &mut res as *mut _
        ))
    };
    let (q, t) = p.thread(ask);
    next(&p, &far);
    q.cancel();
    q.note.store(true, Ordering::SeqCst);
    assert_eq!(t.join().unwrap(), None);
    assert_eq!(p.lock().0.open_fds(), 0);
    // Nothing tells it before the answer is there, and that may be the end of its work.
    for code in [3, 2] {
        p.lock().0.calls.clear();
        let (q, t) = p.thread(ask);
        let asked = next(&p, &far);
        p.until("it reads", |k| k.calls.contains(&"read"));
        q.cancel();
        bring(&p, answer(&asked, code, &[]));
        let end = t.join().unwrap();
        assert!(
            end.is_some(),
            "it came out of the lookup, whose end is what is asked about"
        );
        assert_eq!(p.lock().0.open_fds(), 0);
    }
}

/// A name space may have another server's file there. It is read from its beginning, though
/// the question was written there, and an answer without one address in it is no "no".
#[test]
fn an_answer_that_is_none() {
    let (p, _far) = asking();
    let one = Ok([([1, 2, 3, 4], 443)].to_vec());
    for (text, want) in [
        (&b"who knows\n"[..], Err(EAI_FAIL)),
        (b"1.2.3.4", Err(EAI_FAIL)),
        (b"\n", Err(EAI_FAIL)),
        (b"1.2.3.4.5\n1.2.3.400\n::1\n", Err(EAI_FAIL)),
        (b"who knows\n1.2.3.4\n", one.clone()),
        (b"1.2.3.4\n1.2.3", one),
        (b"", Err(EAI_NONAME)),
    ] {
        p.lock().0.other = Some(text);
        let got = resolve("a.test", 0).map(|(at, _)| at);
        assert_eq!(got, want, "{:?}", text.escape_ascii().to_string());
    }
    assert_eq!(p.lock().0.open_fds(), 0);
}

/// There is no way from an address to its name. That is said at once.
#[test]
fn an_address_stays_a_number() {
    const NUMERICHOST: i32 = 1;
    const NAMEREQD: i32 = 8;
    let (p, far) = asking();
    let at = addr([1, 2, 3, 4], 443);
    let whose = |flags| {
        let (mut node, mut service) = ([0u8; 64], [0u8; 64]);
        let (n, s) = (node.as_mut_ptr(), service.as_mut_ptr());
        let r = unsafe { ty_getnameinfo(at.as_ptr(), 16, n, 64, s, 64, flags) };
        let text = |b: &[u8]| unsafe { chars(b.as_ptr()) };
        (r, text(&node), text(&service))
    };
    let number = (0, "1.2.3.4".into(), "443".into());
    assert_eq!(whose(0), number);
    assert_eq!(whose(NUMERICHOST), number);
    assert_eq!(whose(NAMEREQD).0, EAI_NONAME);
    p.turns(3);
    assert!(questions(&far).is_empty());
}
