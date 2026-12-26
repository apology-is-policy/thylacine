//! A 9P client for one [`Conn`], as the kernel's: every request a frame, any number of
//! them outstanding, the answers taken by tag.
use super::*;
use crate::{cable, NicDevice};
use std::collections::HashMap;
use std::io::{Read, Write};
use std::os::fd::{AsRawFd, IntoRawFd};
use std::os::unix::net::UnixStream;

pub type R<T> = Result<T, u32>;

/// Milliseconds of the test's own time.
const PATIENCE: usize = 20_000;

/// One machine: its netd, its network card, and a program that uses /net.
pub struct Box9 {
    pub net: Net,
    pub nic: NicDevice,
    pub clients: Clients,
    /// netd's end of this program's connection.
    own: i64,
    end: UnixStream,
    input: Vec<u8>,
    answers: HashMap<u16, Vec<u8>>,
    fid: u32,
    tag: u16,
}

pub fn machine(ip: [u8; 4], nic: NicDevice, base: Instant) -> Box9 {
    let mut m = begun(ip[3], nic, base, false);
    m.net.enable_loopback();
    m.net.ifc_set_static(ip, 24, None);
    m
}

/// As main.rs begins: without an address, with a DHCP client or with none. main.rs asks for
/// its first lease then, and makes the loopback after it.
pub fn begun(k: u8, mut nic: NicDevice, base: Instant, leases: bool) -> Box9 {
    let mut config = Config::new(HardwareAddress::Ethernet(EthernetAddress([
        0x02, 0, 0, 0, 0, k,
    ])));
    config.random_seed = [k; 32];
    let ts = SmolInstant::from_millis(base.elapsed().as_millis() as i64);
    let iface = Interface::new(config, &mut nic, ts);
    let ifc = IfConfig {
        mtu: 1500,
        ..IfConfig::empty()
    };
    let mut sockets = SocketSet::new(Vec::new());
    let client = leases.then(|| sockets.add(dhcpv4::Socket::new()));
    let net = Net::new(iface, sockets, base, ifc, client);
    let mut clients = Clients::new(-1);
    let (own, end) = connect(&mut clients);
    let mut m = Box9 {
        net,
        nic,
        clients,
        own,
        end,
        input: Vec::new(),
        answers: HashMap::new(),
        fid: 100,
        tag: 0,
    };
    let mut v = 32768u32.to_le_bytes().to_vec();
    text(&mut v, b"9P2000.L");
    let t = m.start(p9::P9_TVERSION, &v);
    m.wait(t).unwrap();
    let mut a = 1u32.to_le_bytes().to_vec();
    a.extend(p9::P9_NOFID.to_le_bytes());
    text(&mut a, b"");
    text(&mut a, b"");
    a.extend(0u32.to_le_bytes());
    let t = m.start(p9::P9_TATTACH, &a);
    m.wait(t).unwrap();
    m
}

/// A connection to netd: its end's handle and the program's end.
pub fn connect(clients: &mut Clients) -> (i64, UnixStream) {
    let (theirs, ours) = UnixStream::pair().unwrap();
    ours.set_nonblocking(true).unwrap();
    as_the_kernels(theirs.as_raw_fd());
    as_the_kernels(ours.as_raw_fd());
    let handle = theirs.into_raw_fd() as i64;
    clients.take(handle);
    (handle, ours)
}

/// The room of a connection of the kernel's, each way.
fn as_the_kernels(fd: i32) {
    extern "C" {
        fn setsockopt(fd: i32, level: i32, name: i32, val: *const i32, len: u32) -> i32;
    }
    let (level, names) = if cfg!(target_os = "macos") {
        (0xffff, [0x1001, 0x1002])
    } else {
        (1, [7, 8])
    };
    for name in names {
        let r = unsafe { setsockopt(fd, level, name, &(64 * 1024), 4) };
        assert_eq!(r, 0);
    }
}

/// From here on the time of this thread is the test's own, and what netd takes for chance:
/// how much a test sees is not for the machine it runs on to say.
pub fn on_our_own() {
    libthyla_rs::time::pass(0);
    libthyla_rs::random_from(1);
}

/// Its card, for one that a test puts around it. The machine has another, on no cable.
pub fn card_of(m: &mut Box9) -> NicDevice {
    std::mem::replace(&mut m.nic, cable().0)
}

/// A machine whose cable ends nowhere.
pub fn alone() -> Box9 {
    on_our_own();
    machine([10, 0, 0, 1], cable().0, Instant::now())
}

/// Two on one cable: 10.0.0.1 and 10.0.0.2.
pub fn two() -> (Box9, Box9) {
    on_our_own();
    let (a, b) = cable();
    let base = Instant::now();
    (
        machine([10, 0, 0, 1], a, base),
        machine([10, 0, 0, 2], b, base),
    )
}

/// The request bytes netd has not read yet from its end of a connection.
pub fn unread(end: i64) -> usize {
    extern "C" {
        fn ioctl(fd: i32, req: u64, ...) -> i32;
    }
    #[cfg(target_os = "macos")]
    const FIONREAD: u64 = 0x4004_667f;
    #[cfg(not(target_os = "macos"))]
    const FIONREAD: u64 = 0x541b;
    let mut n = 0i32;
    let r = unsafe { ioctl(end as i32, FIONREAD, &mut n) };
    assert_eq!(r, 0);
    n as usize
}

pub fn text(b: &mut Vec<u8>, s: &[u8]) {
    b.extend((s.len() as u16).to_le_bytes());
    b.extend(s);
}

/// Pass the time on every machine once.
pub fn turn(all: &mut [&mut Box9]) {
    for m in all.iter_mut() {
        m.turn();
    }
}

impl Drop for Box9 {
    fn drop(&mut self) {
        for c in &self.clients.conns {
            unsafe { libthyla_rs::t_close(c.handle()) };
        }
    }
}

impl Box9 {
    /// The loop in usr/netd/src/main.rs, once.
    pub fn round(&mut self) {
        self.net.poll(&mut self.nic);
        self.net.poll_dhcp();
        self.clients.answer(&mut self.net);
        if self.clients.wait(&mut self.net) {
            self.net.poll(&mut self.nic);
        }
    }

    /// A round, and what it made leaves whether or not somebody asked.
    pub fn turn(&mut self) {
        self.round();
        self.net.poll(&mut self.nic);
        self.collect();
    }

    /// One of netd's connections, if it still has it.
    pub fn conn(&self, handle: i64) -> Option<&Conn> {
        self.clients.conns.iter().find(|c| c.handle() == handle)
    }

    /// Whether netd can do more for that program without the network.
    pub fn busy(&self, handle: i64) -> bool {
        let Some(c) = self.conn(handle) else {
            return false;
        };
        unread(handle) > 0 || c.has_request() || c.held_up()
    }

    fn collect(&mut self) {
        let mut b = [0u8; 65536];
        while let Ok(n) = self.end.read(&mut b) {
            assert!(n > 0, "netd hung up");
            self.input.extend(&b[..n]);
        }
        while self.input.len() >= 7 {
            let len = u32::from_le_bytes(self.input[..4].try_into().unwrap()) as usize;
            if self.input.len() < len {
                break;
            }
            let f: Vec<u8> = self.input.drain(..len).collect();
            let tag = u16::from_le_bytes([f[5], f[6]]);
            assert!(
                self.answers.insert(tag, f).is_none(),
                "a tag answered twice"
            );
        }
    }

    /// Send a request and let netd see it; its tag.
    pub fn start(&mut self, kind: u8, body: &[u8]) -> u16 {
        self.tag = if self.tag == 60000 { 1 } else { self.tag + 1 };
        let mut f = (7 + body.len() as u32).to_le_bytes().to_vec();
        f.push(kind);
        f.extend(self.tag.to_le_bytes());
        f.extend(body);
        let mut sent = 0;
        while sent < f.len() {
            match self.end.write(&f[sent..]) {
                Ok(n) => sent += n,
                Err(_) => {
                    self.clients.wait(&mut self.net);
                    self.collect();
                }
            }
        }
        while self.busy(self.own) {
            self.clients.wait(&mut self.net);
            self.collect();
        }
        assert!(self.conn(self.own).is_some(), "netd hung up");
        self.tag
    }

    /// The answer, if it is there: its body, or the server's errno.
    pub fn answer(&mut self, tag: u16) -> Option<R<Vec<u8>>> {
        self.collect();
        let f = self.answers.remove(&tag)?;
        Some(if f[4] == p9::P9_RLERROR {
            Err(u32::from_le_bytes(f[7..11].try_into().unwrap()))
        } else {
            Ok(f[7..].to_vec())
        })
    }

    pub fn wait(&mut self, tag: u16) -> R<Vec<u8>> {
        wait_with(self, tag, &mut [])
    }

    pub fn flush(&mut self, old: u16) {
        let t = self.start(p9::P9_TFLUSH, &old.to_le_bytes());
        self.wait(t).unwrap();
    }

    pub fn walk(&mut self, path: &str) -> R<u32> {
        self.fid += 1;
        let names: Vec<&str> = path.split('/').filter(|s| !s.is_empty()).collect();
        let mut b = 1u32.to_le_bytes().to_vec();
        b.extend(self.fid.to_le_bytes());
        b.extend((names.len() as u16).to_le_bytes());
        for n in &names {
            text(&mut b, n.as_bytes());
        }
        let t = self.start(p9::P9_TWALK, &b);
        let r = self.wait(t)?;
        let got = u16::from_le_bytes([r[0], r[1]]) as usize;
        if got < names.len() {
            Err(2)
        } else {
            Ok(self.fid)
        }
    }

    pub fn start_open(&mut self, path: &str, flags: u32) -> R<(u32, u16)> {
        let fid = self.walk(path)?;
        let mut b = fid.to_le_bytes().to_vec();
        b.extend(flags.to_le_bytes());
        Ok((fid, self.start(p9::P9_TLOPEN, &b)))
    }

    pub fn open(&mut self, path: &str) -> R<u32> {
        let (fid, t) = self.start_open(path, 2)?;
        match self.wait(t) {
            Ok(r) => {
                assert_eq!(r[..13], self.qid(fid), "an open and a stat of {path}");
                Ok(fid)
            }
            Err(e) => {
                self.close(fid);
                Err(e)
            }
        }
    }

    /// valid[8] qid[13] mode uid gid nlink[8] rdev[8] size[8]
    pub fn stat(&mut self, fid: u32) -> Vec<u8> {
        let mut ask = fid.to_le_bytes().to_vec();
        ask.extend(u64::MAX.to_le_bytes());
        let t = self.start(p9::P9_TGETATTR, &ask);
        self.wait(t).unwrap()
    }

    /// What an open file is.
    pub fn qid(&mut self, fid: u32) -> [u8; 13] {
        self.stat(fid)[8..21].try_into().unwrap()
    }

    pub fn mode(&mut self, fid: u32) -> u32 {
        u32::from_le_bytes(self.stat(fid)[21..25].try_into().unwrap())
    }

    pub fn close(&mut self, fid: u32) {
        let t = self.start(p9::P9_TCLUNK, &fid.to_le_bytes());
        self.wait(t).unwrap();
    }

    pub fn start_read(&mut self, fid: u32, off: u64, n: u32) -> u16 {
        let mut b = fid.to_le_bytes().to_vec();
        b.extend(off.to_le_bytes());
        b.extend(n.to_le_bytes());
        self.start(p9::P9_TREAD, &b)
    }

    pub fn read(&mut self, fid: u32, off: u64, n: u32) -> R<Vec<u8>> {
        let t = self.start_read(fid, off, n);
        self.wait(t).map(|b| b[4..].to_vec())
    }

    pub fn start_write(&mut self, fid: u32, off: u64, data: &[u8]) -> u16 {
        let mut b = fid.to_le_bytes().to_vec();
        b.extend(off.to_le_bytes());
        b.extend((data.len() as u32).to_le_bytes());
        b.extend(data);
        self.start(p9::P9_TWRITE, &b)
    }

    pub fn write(&mut self, fid: u32, off: u64, data: &[u8]) -> R<usize> {
        let t = self.start_write(fid, off, data);
        self.wait(t).map(|b| count(&b))
    }

    /// socket(2) as the C library does it: the conversation's number and its `data`.
    pub fn socket(&mut self, proto: &str) -> R<(u32, u32)> {
        let ctl = self.open(&format!("{proto}/clone"))?;
        let n = std::str::from_utf8(&self.read(ctl, 0, 16)?)
            .unwrap()
            .trim()
            .parse()
            .unwrap();
        let data = self.open(&format!("{proto}/{n}/data"))?;
        self.close(ctl);
        Ok((n, data))
    }

    /// The slot of conversation `n`.
    pub fn slot(&self, n: u32) -> u32 {
        let at = self.net.slots.iter().position(|s| s.number == n);
        at.expect("no such conversation") as u32
    }

    /// One verb to the conversation's `ctl`, opened for it by name.
    pub fn verb(&mut self, proto: &str, n: u32, cmd: &str) -> R<()> {
        let ctl = self.open(&format!("{proto}/{n}/ctl"))?;
        let r = self.write(ctl, 0, cmd.as_bytes());
        self.close(ctl);
        r.map(|k| assert_eq!(k, cmd.len()))
    }

    /// A whole small file.
    pub fn cat(&mut self, path: &str) -> String {
        let fid = self.open(path).unwrap();
        let r = self.read(fid, 0, 4096).unwrap();
        self.close(fid);
        String::from_utf8(r).unwrap()
    }

    pub fn end(&mut self, proto: &str, n: u32, which: &str) -> String {
        self.cat(&format!("{proto}/{n}/{which}")).trim().to_string()
    }

    /// The mode and the owner stat(2) gives, of a file nobody opens.
    pub fn mode_and_owner(&mut self, path: &str) -> (u32, u32) {
        let fid = self.walk(path).unwrap();
        let mut ask = fid.to_le_bytes().to_vec();
        ask.extend(u64::MAX.to_le_bytes());
        let t = self.start(p9::P9_TGETATTR, &ask);
        let r = self.wait(t).unwrap();
        self.close(fid);
        let word = |at: usize| u32::from_le_bytes(r[at..at + 4].try_into().unwrap());
        (word(21), word(25))
    }

    /// The length stat(2) gives.
    pub fn size(&mut self, fid: u32) -> u64 {
        u64::from_le_bytes(self.stat(fid)[49..57].try_into().unwrap())
    }

    /// The events that stand, by a snapshot of `data`.
    pub fn ready(&mut self, fid: u32) -> u16 {
        let off = p9::P9_DATA_READY | p9::P9_POLL_SNAPSHOT | (POLLIN | POLLOUT) as u64;
        let r = self.read(fid, off, 4).unwrap();
        u16::from_le_bytes([r[0], r[1]])
    }
}

pub fn count(body: &[u8]) -> usize {
    u32::from_le_bytes(body[..4].try_into().unwrap()) as usize
}

/// Wait for an answer while others' time passes too.
pub fn wait_with(m: &mut Box9, tag: u16, others: &mut [&mut Box9]) -> R<Vec<u8>> {
    for _ in 0..PATIENCE {
        if let Some(r) = m.answer(tag) {
            return r;
        }
        m.turn();
        turn(others);
        libthyla_rs::time::pass(1);
    }
    panic!("no answer");
}

/// Pass the time until `f` holds.
pub fn until(all: &mut [&mut Box9], mut f: impl FnMut(&mut [&mut Box9]) -> bool) {
    for _ in 0..PATIENCE {
        if f(all) {
            return;
        }
        turn(all);
        libthyla_rs::time::pass(1);
    }
    panic!("it never came true");
}
