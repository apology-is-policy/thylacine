//! A storm: programs that ask anything and a network that answers anything, one pass of
//! netd's serve loop after another. Whatever they do netd goes on (a sum that overflows and
//! an assumption that does not hold are panics, and a panic is the end of /net), and when
//! they are gone nothing of theirs is left.
use super::*;
use std::collections::{HashMap, HashSet, VecDeque};
use std::hash::Hasher;
use std::io::{Read, Write};
use std::os::fd::AsRawFd;
use std::os::unix::net::UnixStream;

struct Dice(u64);

impl Dice {
    /// A number below `n`.
    fn n(&mut self, n: u32) -> u32 {
        self.0 ^= self.0 << 13;
        self.0 ^= self.0 >> 7;
        self.0 ^= self.0 << 17;
        (self.0 >> 32) as u32 % n
    }

    fn one_in(&mut self, n: u32) -> bool {
        self.n(n) == 0
    }

    fn of<T: Copy>(&mut self, all: &[T]) -> T {
        all[self.n(all.len() as u32) as usize]
    }

    fn bytes(&mut self, n: usize) -> Vec<u8> {
        (0..n).map(|_| self.n(256) as u8).collect()
    }

    /// Numbers at which a sum goes wrong, or that are only odd.
    fn edge(&mut self) -> u32 {
        let near = [0, 1 << 16, 1 << 31, 1 << 15][self.n(4) as usize];
        match self.n(3) {
            0 => u32::wrapping_add(near, self.n(3)).wrapping_sub(1),
            1 => self.n(70_000),
            _ => self.n(u32::MAX),
        }
    }

    /// Mostly `x`, else a number near it, else any.
    fn about(&mut self, x: u32) -> u32 {
        match self.n(40) {
            0 => self.edge(),
            1 => x.wrapping_sub(self.n(3000)),
            2 => x.wrapping_add(self.n(70_000)),
            3 => x.wrapping_add(1),
            4 => x.wrapping_sub(1),
            _ => x,
        }
    }

    fn port(&mut self) -> u32 {
        match self.n(12) {
            0 => self.of(&[0, 7, 53, 67, 68, 65535, 65536]),
            1 => self.n(65536),
            _ => 80 + self.n(4),
        }
    }

    fn host(&mut self) -> [u8; 4] {
        match self.n(16) {
            0 => self.of(&[
                [0; 4],
                [255; 4],
                [10, 0, 0, 255],
                [224, 0, 0, 1],
                [240, 0, 0, 1],
                [0, 0, 0, 9],
            ]),
            1 => [8, 8, 8, 8],
            2..4 => [127, 0, 0, self.of(&[1, 1, 2])],
            4..7 => [10, 0, 0, self.of(&[1, 1, 7])],
            _ => [10, 0, 0, 2 + self.n(4) as u8],
        }
    }
}

fn dotted(ip: [u8; 4]) -> String {
    format!("{}.{}.{}.{}", ip[0], ip[1], ip[2], ip[3])
}

struct Asked {
    /// How many bytes it may be answered with.
    most: u32,
    fid: u32,
    /// The how manieth request it was.
    nth: u64,
}

/// A program that uses /net, over a 9P connection of its own. It asks and goes on: netd
/// serves it in its rounds.
struct Program {
    /// netd's end.
    conn: i64,
    ours: UnixStream,
    /// What its connection has had no room for.
    unsent: Vec<u8>,
    input: Vec<u8>,
    tag: u16,
    /// The requests nobody has answered, by tag.
    open: HashMap<u16, Asked>,
    asked: u64,
    /// The answers in the order they came: the tag and how the body begins.
    heard: Vec<(u16, Vec<u8>)>,
    /// What each Tflush let go of.
    flushed: HashMap<u16, u16>,
    /// It takes no answers.
    deaf: bool,
    /// It has sent what is no request.
    broken: bool,
}

impl Program {
    fn new(m: &mut Box9) -> Program {
        let (conn, ours) = connect(&mut m.clients);
        let mut p = Program {
            conn,
            ours,
            unsent: Vec::new(),
            input: Vec::new(),
            tag: 0,
            open: HashMap::new(),
            asked: 0,
            heard: Vec::new(),
            flushed: HashMap::new(),
            deaf: false,
            broken: false,
        };
        let mut v = SRV_MSIZE.to_le_bytes().to_vec();
        text(&mut v, b"9P2000.L");
        p.ask(p9::P9_TVERSION, &v, SRV_MSIZE);
        let mut a = 1u32.to_le_bytes().to_vec();
        a.extend(p9::P9_NOFID.to_le_bytes());
        a.extend([0; 8]);
        p.ask(p9::P9_TATTACH, &a, 99);
        p.settle(m);
        assert!(p.open.is_empty());
        p
    }

    fn send(&mut self, bytes: &[u8]) {
        self.unsent.extend(bytes);
        while !self.unsent.is_empty() {
            match self.ours.write(&self.unsent) {
                Ok(n) => drop(self.unsent.drain(..n)),
                Err(e) if e.kind() == std::io::ErrorKind::WouldBlock => break,
                // netd let go of it.
                Err(_) => self.unsent.clear(),
            }
        }
    }

    fn ask(&mut self, kind: u8, body: &[u8], most: u32) -> u16 {
        let f = self.request(kind, body, most);
        self.send(&f);
        self.tag
    }

    /// Its part of a round: it takes the answers and sends on. Whether netd still has it.
    fn go_on(&mut self, m: &Box9) -> bool {
        self.hear();
        self.send(&[]);
        m.conn(self.conn).is_some()
    }

    /// Rounds until two of them have found nothing more to do for it. Whether netd still
    /// has it.
    fn settle(&mut self, m: &mut Box9) -> bool {
        let mut quiet = 0;
        for _ in 0..10_000 {
            m.round();
            if !self.go_on(m) {
                return false;
            }
            let busy = !self.unsent.is_empty() || m.busy(self.conn);
            quiet = if busy { 0 } else { quiet + 1 };
            if quiet == 2 {
                return true;
            }
        }
        panic!("netd never comes to an end with it");
    }

    /// Every request has its answer but those that wait in netd for theirs.
    fn none_forgotten(&mut self, m: &mut Box9) {
        assert!(!self.deaf);
        if !self.settle(m) {
            return;
        }
        let c = m.conn(self.conn).unwrap();
        let mut held: Vec<u16> = Vec::new();
        held.extend(c.pending_reads.iter().map(|p| p.tag));
        held.extend(c.pending_writes.iter().map(|p| p.tag));
        held.extend(c.pending_ready.iter().map(|p| p.tag));
        held.extend(c.pending_connects.iter().map(|p| p.tag));
        held.extend(c.queries.iter().filter_map(|q| Some(q.deferred?.0)));
        let calls = m.net.pending.iter().filter(|p| p.conn_id == self.conn);
        held.extend(calls.map(|p| p.tag));
        held.sort();
        let mut open: Vec<u16> = self.open.keys().copied().collect();
        open.sort();
        assert_eq!(held, open, "held and unanswered");
    }

    fn request(&mut self, kind: u8, body: &[u8], most: u32) -> Vec<u8> {
        self.tag = if self.tag == 60000 { 1 } else { self.tag + 1 };
        while self.open.contains_key(&self.tag) {
            self.tag += 1;
        }
        self.asked += 1;
        let fid = body.first_chunk().map_or(0, |b| u32::from_le_bytes(*b));
        let nth = self.asked;
        self.open.insert(self.tag, Asked { most, fid, nth });
        let mut f = (7 + body.len() as u32).to_le_bytes().to_vec();
        f.push(kind);
        f.extend(self.tag.to_le_bytes());
        f.extend(body);
        f
    }

    /// Every answer is to a request that has none yet, and no longer than was asked for.
    fn hear(&mut self) {
        if self.deaf {
            return;
        }
        let mut b = [0u8; 65536];
        while let Ok(n @ 1..) = self.ours.read(&mut b) {
            self.input.extend(&b[..n]);
        }
        while self.input.len() >= 7 {
            let len = u32::from_le_bytes(self.input[..4].try_into().unwrap()) as usize;
            assert!((7..=SRV_MSIZE_USIZE).contains(&len));
            if self.input.len() < len {
                break;
            }
            let f: Vec<u8> = self.input.drain(..len).collect();
            let tag = u16::from_le_bytes([f[5], f[6]]);
            self.heard.push((tag, f[7..len.min(23)].to_vec()));
            let most = self.open.remove(&tag);
            assert!(
                most.is_some(),
                "an answer nobody waits for: {:?}",
                &f[..11.min(len)]
            );
            if [p9::P9_TREAD + 1, p9::P9_TREADDIR + 1].contains(&f[4]) {
                let n = u32::from_le_bytes(f[7..11].try_into().unwrap());
                assert!(n <= most.unwrap().most && n as usize == len - 11);
            } else if f[4] == p9::P9_TCLUNK + 1 {
                // What waited on the fid is dropped with it: the kernel has nothing under
                // way on a file it lets go of.
                let c = most.unwrap();
                self.open.retain(|_, a| a.fid != c.fid || a.nth > c.nth);
            }
            if let Some(old) = self.flushed.remove(&tag) {
                self.open.remove(&old);
            }
        }
    }

    /// One of the files it has, as netd knows them.
    fn file(&self, m: &Box9, d: &mut Dice) -> (u32, u64) {
        let fids = m.conn(self.conn).map(|c| c.fids.iter());
        let fids = fids.into_iter().flatten();
        let mut all: Vec<_> = fids.map(|(k, f)| (*k, f.path)).collect();
        all.sort();
        match all.len() {
            0 => (0, 0),
            n => all[d.n(n as u32) as usize],
        }
    }

    /// One request, mostly one that makes sense.
    fn act(&mut self, m: &Box9, d: &mut Dice) {
        let net = &m.net;
        let (fid, path) = self.file(m, d);
        let kind = if is_conn(path) {
            conn_filekind(path)
        } else {
            99
        };
        let mut b = fid.to_le_bytes().to_vec();
        match d.n(100) {
            0..30 => {
                let new = 1 + d.n(60);
                let names = a_path(net, d);
                let mut w = if d.one_in(20) { fid } else { 1 }.to_le_bytes().to_vec();
                w.extend(new.to_le_bytes());
                w.extend((names.len() as u16).to_le_bytes());
                names.iter().for_each(|n| text(&mut w, n));
                self.ask(p9::P9_TWALK, &w, 999);
                let mut o = new.to_le_bytes().to_vec();
                o.extend(d.of(&[0u32, 1, 2, 2, 2, 0o4002, 0x8000_0000]).to_le_bytes());
                self.ask(p9::P9_TLOPEN, &o, 99);
            }
            30..62 => {
                let data = what_to_write(net, d, path);
                let at = if kind == FK_DATA { an_offset(d) } else { 0 };
                b.extend(at.to_le_bytes());
                b.extend((data.len() as u32).to_le_bytes());
                b.extend(data);
                self.ask(p9::P9_TWRITE, &b, 99);
            }
            62..80 => {
                let n = d.of(&[0, 1, 4, 51, 52, 1452, 8192, 32757, 32768, u32::MAX]);
                b.extend(an_offset(d).to_le_bytes());
                b.extend(n.to_le_bytes());
                self.ask(p9::P9_TREAD, &b, n);
            }
            80..83 => {
                b.extend(u64::MAX.to_le_bytes());
                self.ask(p9::P9_TGETATTR, &b, 999);
            }
            83..85 => {
                let n = d.of(&[0, 1, 30, 300, 32757, u32::MAX]);
                b.extend((d.edge() as u64 % 400).to_le_bytes());
                b.extend(n.to_le_bytes());
                self.ask(p9::P9_TREADDIR, &b, n);
            }
            85..89 if fid == 1 => {}
            85..89 => {
                self.ask(p9::P9_TCLUNK, &b, 9);
            }
            89..92 => {
                let mut old: Vec<u16> = self.open.keys().copied().collect();
                old.sort();
                let Some(&old) = old.get(d.n(9) as usize) else {
                    return;
                };
                self.tag = if self.tag == 60000 { 1 } else { self.tag };
                self.flushed.insert(self.next_tag(), old);
                self.ask(p9::P9_TFLUSH, &old.to_le_bytes(), 9);
            }
            92..94 => {
                let n = path_conn_n(path).map(|n| &net.slots[n as usize].weft);
                if let Some(Some(w)) = n {
                    // The bytes that add up to the most.
                    let ring = (w.ring_va as usize + 4096) as *mut u8;
                    unsafe { ring.write_bytes(0xff, w.ring_size as usize - 4096) };
                }
                self.ask(p9::P9_TWEFT, &b, 99);
            }
            94..97 => {
                let (at, n) = (d.edge() >> d.n(24), d.edge() >> d.n(24));
                b.extend(
                    [at, n, d.of(&[0u32, 1, 1, 2, 9])]
                        .map(u32::to_le_bytes)
                        .concat(),
                );
                self.ask(p9::P9_TWEFTIO, &b, 99);
            }
            97 => {
                let (kind, n) = (d.n(256) as u8, d.n(60) as usize);
                let mut junk = d.bytes(n);
                junk[..n.min(4)].copy_from_slice(&fid.to_le_bytes()[..n.min(4)]);
                // A new version lets go of everything.
                if kind == p9::P9_TVERSION {
                    return;
                }
                self.ask(kind, &junk, u32::MAX);
            }
            98 if d.one_in(20) => {
                // No frame at all.
                let n = 7 + d.n(40) as usize;
                let mut f = d.bytes(n);
                f[..4].copy_from_slice(&d.of(&[0, 6, 32769, u32::MAX]).to_le_bytes());
                self.send(&f);
                self.broken = true;
            }
            _ => {}
        }
    }

    /// Open `path` as `fid`.
    fn open_as(&mut self, m: &mut Box9, fid: u32, path: &str) {
        let names: Vec<&str> = path.split('/').collect();
        let mut w = 1u32.to_le_bytes().to_vec();
        w.extend(fid.to_le_bytes());
        w.extend((names.len() as u16).to_le_bytes());
        names.iter().for_each(|n| text(&mut w, n.as_bytes()));
        self.ask(p9::P9_TWALK, &w, 999);
        let mut o = fid.to_le_bytes().to_vec();
        o.extend(2u32.to_le_bytes());
        let t = self.ask(p9::P9_TLOPEN, &o, 99);
        self.settle(m);
        assert!(!self.open.contains_key(&t), "{path}");
    }

    fn read(&mut self, fid: u32, at: u64, n: u32) -> u16 {
        let mut b = fid.to_le_bytes().to_vec();
        b.extend(at.to_le_bytes());
        b.extend(n.to_le_bytes());
        self.ask(p9::P9_TREAD, &b, n)
    }

    fn write(&mut self, fid: u32, at: u64, data: &[u8]) -> u16 {
        let mut b = fid.to_le_bytes().to_vec();
        b.extend(at.to_le_bytes());
        b.extend((data.len() as u32).to_le_bytes());
        b.extend(data);
        self.ask(p9::P9_TWRITE, &b, 99)
    }

    /// A datagram conversation of its own on 127.0.0.1!`port`: its number, `fid` its `data`
    /// and `fid` + 1 its `ctl`.
    fn datagrams(&mut self, m: &mut Box9, fid: u32, port: u16) {
        self.open_as(m, fid, "udp/socket");
        let path = m.conn(self.conn).unwrap().fids[&fid].path;
        let n = m.net.slots[conn_n(path) as usize].number;
        self.open_as(m, fid + 1, &format!("udp/{n}/ctl"));
        self.write(fid + 1, 0, format!("announce 127.0.0.1!{port}").as_bytes());
        self.settle(m);
        assert!(self.open.is_empty());
    }

    /// Send `n` bytes to 127.0.0.1!`port`.
    fn throw(&mut self, fid: u32, port: u16, n: usize) -> u16 {
        let mut b = header([127, 0, 0, 1], port);
        b.resize(b.len() + n, 7);
        self.write(fid, ADDR, &b)
    }

    /// Which answer the one to `tag` was, counted from the first.
    fn place(&self, tag: u16) -> Option<usize> {
        self.heard.iter().position(|h| h.0 == tag)
    }

    fn next_tag(&self) -> u16 {
        let mut t = if self.tag == 60000 { 1 } else { self.tag + 1 };
        while self.open.contains_key(&t) {
            t += 1;
        }
        t
    }
}

/// A file of /net: mostly one that is there.
fn a_path(net: &Net, d: &mut Dice) -> Vec<Vec<u8>> {
    let s = |all: &[&str]| {
        all.iter()
            .map(|n| n.as_bytes().to_vec())
            .collect::<Vec<_>>()
    };
    let proto = d.of(&["tcp", "tcp", "tcp", "udp", "udp", "icmp"]);
    match d.n(16) {
        0..4 => s(&[proto, d.of(&["clone", "socket", "stats"])]),
        4 => s(&[d.of(&["cs", "dns", "ndb", "summary", "tcp", "nothing", ".."])]),
        5 => s(&["ipifc", "0", d.of(&["ctl", "status", "local"])]),
        6 if d.one_in(8) => {
            let n = d.of(&[1, 3, 300]);
            vec![d.bytes(n); d.n(18) as usize]
        }
        _ => {
            let live: Vec<_> = net.slots.iter().filter(|s| s.used).collect();
            if live.is_empty() {
                return s(&[proto, "clone"]);
            }
            let one = live[d.n(live.len() as u32) as usize];
            let proto = std::str::from_utf8(proto_name(one.proto)).unwrap();
            let file = d.of(&[
                "ctl", "ctl", "ctl", "data", "data", "data", "data", "listen", "accept", "accept",
                "ready", "status", "local", "remote", "err",
            ]);
            s(&[proto, &one.number.to_string(), file])
        }
    }
}

fn an_offset(d: &mut Dice) -> u64 {
    let marks = [
        ASK,
        NOWAIT,
        PEEK,
        ADDR,
        REST,
        ENDS,
        p9::P9_DATA_READY,
        p9::P9_POLL_SNAPSHOT,
    ];
    match d.n(8) {
        0 => d.edge() as u64,
        1 => u64::MAX - d.n(3) as u64,
        2 => p9::P9_DATA_READY | (d.n(2) as u64 * p9::P9_POLL_SNAPSHOT) | d.n(64) as u64,
        3 => ASK | marks.iter().filter(|_| d.one_in(3)).sum::<u64>() & !ASK,
        _ => ASK | d.of(&[0, NOWAIT, ADDR, PEEK, REST, NOWAIT | ADDR]),
    }
}

/// What a program writes to the file `path`.
fn what_to_write(net: &Net, d: &mut Dice, path: u64) -> Vec<u8> {
    let (host, port) = (dotted(d.host()), d.port());
    let text = match path {
        P_CS => match d.n(4) {
            0 => format!("tcp!{host}!{port}"),
            1 => "tcp!localhost!http".into(),
            _ => format!(
                "net!{}.example.org!80",
                ["a", "bb"][d.n(2) as usize].repeat(d.n(40) as usize)
            ),
        },
        P_DNS => {
            ["example.org", "a.b", "", ".", "x.local", "example.org ip"][d.n(6) as usize].into()
        }
        P_IPIFC_0_CTL if !d.one_in(8) => return Vec::new(),
        P_IPIFC_0_CTL => match d.n(4) {
            0 => format!("add {host} {} {}", d.n(34), dotted(d.host())),
            1 => "remove".into(),
            2 => "add 10.0.0.1 24 10.0.0.2".into(),
            _ => "renew".into(),
        },
        _ if is_conn(path) && conn_filekind(path) == FK_CTL => match d.n(24) {
            0..7 => format!("connect {host}!{port}"),
            7 | 8 => format!(
                "connect {host}!{port} {}!{}",
                ["*", &host][d.n(2) as usize],
                d.port()
            ),
            9..13 => format!("announce *!{port}"),
            13 => format!("announce {host}!{port}"),
            14 => format!("bind {}!{port}", ["*", &host][d.n(2) as usize]),
            15 => "hangup".into(),
            16..19 => format!(
                "shutdown {}",
                ["read", "write", "write", "both", "x"][d.n(5) as usize]
            ),
            19 => format!("nonblock {}", d.n(2)),
            20 => ["headers", "disconnect", "announce", "connect", "ttl 5"][d.n(5) as usize].into(),
            _ => return Vec::new(),
        },
        _ => {
            let mut b = Vec::new();
            if d.one_in(3) || (is_conn(path) && conn_proto(path) == PROTO_UDP) {
                b = header(d.host(), d.port() as u16);
                if d.one_in(4) {
                    let at = d.n(52) as usize;
                    b[at] = d.n(256) as u8;
                }
            }
            let n = d.of(&[0, 1, 5, 500, 1452, 1473, 9000, 32700]);
            b.resize((b.len() + n).min(SRV_MSIZE_USIZE - 23), 7);
            if d.one_in(30) {
                b.truncate(d.n(60) as usize);
            }
            return b;
        }
    };
    let _ = net;
    text.into_bytes()
}

fn half(b: &[u8], at: usize) -> u16 {
    u16::from_be_bytes([b[at], b[at + 1]])
}

fn word(b: &[u8], at: usize) -> u32 {
    u32::from_be_bytes(b[at..at + 4].try_into().unwrap())
}

/// Make the sums of a damaged frame hold.
fn mend(f: &mut [u8]) {
    if f.len() < 34 || f[12..14] != [8, 0] {
        return;
    }
    let head = (f[14] & 15) as usize * 4;
    let end = (14 + half(f, 16) as usize).min(f.len());
    if head < 20 || 14 + head > end {
        return;
    }
    f[24..26].fill(0);
    let s = sum(&f[14..14 + head]);
    f[24..26].copy_from_slice(&s);
    let (kind, ends) = (f[23], f[26..34].to_vec());
    let body = &mut f[14 + head..end];
    let at = match kind {
        1 => 2,
        6 => 16,
        17 => 6,
        _ => return,
    };
    if body.len() < at + 2 {
        return;
    }
    body[at..at + 2].fill(0);
    let mut all = Vec::new();
    if kind != 1 {
        all.extend(ends);
        all.extend([0, kind]);
        all.extend((body.len() as u16).to_be_bytes());
    }
    all.extend(&*body);
    let s = sum(&all);
    body[at..at + 2].copy_from_slice(&s);
}

struct Network {
    /// What it sent last: it sends some of that again.
    last: Vec<Vec<u8>>,
    /// The window each end of a connection told, and by how much it is scaled.
    windows: HashMap<Vec<u8>, u32>,
}

impl Network {
    fn answer(&mut self, d: &mut Dice, f: &[u8], out: &mut Vec<Vec<u8>>) {
        if f[12..14] == [8, 6] {
            // Somebody has every address but one.
            if f[21] == 1 && f[41] != 5 {
                let who: [u8; 4] = f[38..42].try_into().unwrap();
                let mut b = vec![0, 1, 8, 0, 6, 4, 0, 2, 2, 0, 1, who[1], who[2], who[3]];
                b.extend(who);
                b.extend(&f[22..32]);
                out.push(frame(who, [8, 6], &b));
            }
            return;
        }
        let (from, to): ([u8; 4], [u8; 4]) =
            (f[26..30].try_into().unwrap(), f[30..34].try_into().unwrap());
        // Whoever cannot be reached, or on the way there.
        if d.one_in(60) {
            let mut b = vec![d.of(&[3, 11, 12, 5]), d.n(16) as u8, 0, 0, 0, 0, 5, 0];
            let n = d.of(&[28, 28, 20, 60, 8]);
            b.extend(f[14..].iter().take(n));
            let who = d.of(&[to, [10, 0, 0, 2]]);
            out.push(packet(who, from, 1, b, 2));
            if d.one_in(2) {
                return;
            }
        }
        match f[23] {
            1 if f[34] == 8 => {
                let mut b = f[34..14 + half(f, 16) as usize].to_vec();
                b[0] = 0;
                b[2..4].fill(0);
                out.push(packet(to, from, 1, b, 2));
            }
            6 => self.segment(d, f, from, to, out),
            17 => {
                let (sp, dp) = (half(f, 34), half(f, 36));
                let asked = &f[42..34 + half(f, 38) as usize];
                let said = match dp {
                    67 => lease(d, asked),
                    53 => names(d, asked),
                    _ => Some(asked.to_vec()),
                };
                let Some(said) = said else { return };
                let mut u = [dp, sp, 8 + said.len() as u16, 0]
                    .map(u16::to_be_bytes)
                    .concat();
                u.extend(said);
                let (who, whom) = if dp == 67 {
                    (
                        [10, 0, 0, 2],
                        d.of(&[[255; 4], [10, 0, 0, 1], [10, 0, 0, 7]]),
                    )
                } else {
                    (to, from)
                };
                out.push(packet(who, whom, 17, u, 6));
            }
            _ => {}
        }
    }

    /// The other end of a TCP connection, which has no memory but for windows: what it says
    /// next is in what it is told.
    fn segment(
        &mut self,
        d: &mut Dice,
        f: &[u8],
        from: [u8; 4],
        to: [u8; 4],
        out: &mut Vec<Vec<u8>>,
    ) {
        let (sp, dp, seq, ack, flags) = (half(f, 34), half(f, 36), word(f, 38), word(f, 42), f[47]);
        let head = (f[46] >> 4) as usize * 4;
        let len = half(f, 16) as usize - 20 - head;
        let (syn, fin, rst) = (flags & SYN != 0, flags & FIN != 0, flags & RST != 0);
        let key = [&from[..], &to[..], &f[34..38]].concat();
        let window = half(f, 48) as u32 * if syn { 1 } else { 2 };
        self.windows.insert(key, window);
        if rst || (len == 0 && !syn && !fin && d.one_in(3)) {
            return;
        }
        let mut next = if flags & ACK != 0 { ack } else { d.edge() };
        let theirs = seq.wrapping_add(len as u32 + syn as u32 + fin as u32);
        let mut say = |d: &mut Dice, next: &mut u32, flags: u8, options: Vec<u8>, data: Vec<u8>| {
            let mut b = [dp, sp].map(u16::to_be_bytes).concat();
            b.extend(d.about(*next).to_be_bytes());
            b.extend(d.about(theirs).to_be_bytes());
            b.extend([(5 + options.len() as u8 / 4) << 4, flags]);
            let w = if d.one_in(8) { d.edge() as u16 } else { 60000 };
            b.extend(w.to_be_bytes());
            b.extend([0; 4]);
            b.extend(&options);
            b.extend(&data);
            *next = next.wrapping_add(data.len() as u32 + (flags & 3).count_ones());
            out.push(packet(to, from, 6, b, 16));
        };
        if syn {
            let options = options(d);
            match (flags & ACK != 0, d.n(12)) {
                (false, 0) => say(d, &mut next, SYN, options, vec![]),
                (false, 1) => say(d, &mut next, RST | ACK, vec![], vec![]),
                (false, 2) => {}
                (false, _) => say(d, &mut next, SYN | ACK, options, vec![]),
                (true, _) => say(d, &mut next, ACK, vec![], vec![]),
            }
            return;
        }
        // Up to the window that was told, or a little past it.
        let many = match d.n(24) {
            0 => window + d.n(3),
            1..8 => d.n(1460),
            _ => 0,
        };
        let mut left = many;
        while left > 0 {
            let n = left.min(1460);
            say(d, &mut next, ACK, vec![], vec![b'y'; n as usize]);
            left -= n;
        }
        match d.n(60) {
            0..3 => {
                let data = vec![b'z'; d.n(3) as usize];
                say(d, &mut next, FIN | ACK, vec![], data)
            }
            3 => say(d, &mut next, RST, vec![], vec![]),
            4 => {
                let (flags, options) = (d.n(64) as u8, options(d));
                say(d, &mut next, flags, options, vec![])
            }
            _ if many == 0 => say(d, &mut next, ACK, vec![], vec![]),
            _ => {}
        }
    }

    /// A stranger's call.
    fn call(&mut self, d: &mut Dice, out: &mut Vec<Vec<u8>>) {
        let who = [10, 0, 0, 2 + d.n(4) as u8];
        let mut b = [1024 + d.n(4000) as u16, 80 + d.n(4) as u16]
            .map(u16::to_be_bytes)
            .concat();
        b.extend(d.edge().to_be_bytes());
        b.extend([0; 4]);
        let options = options(d);
        b.extend([(5 + options.len() as u8 / 4) << 4, SYN]);
        b.extend((d.edge() as u16).to_be_bytes());
        b.extend([0; 4]);
        b.extend(&options);
        out.push(packet(who, [10, 0, 0, d.of(&[1, 1, 1, 7])], 6, b, 16));
    }
}

/// The options of a SYN, in whole words.
fn options(d: &mut Dice) -> Vec<u8> {
    let mut o = Vec::new();
    if !d.one_in(4) {
        let size = if d.one_in(3) { d.edge() as u16 } else { 1460 };
        o.extend([2, 4]);
        o.extend(size.to_be_bytes());
    }
    if !d.one_in(4) {
        o.extend([4, 2, 1, 1]);
    }
    if !d.one_in(4) {
        let by = if d.one_in(4) {
            d.n(256) as u8
        } else {
            d.n(15) as u8
        };
        o.extend([1, 3, 3, by]);
    }
    if d.one_in(4) {
        o.extend([1, 1, 8, 10]);
        o.extend(d.edge().to_be_bytes());
        o.extend(d.edge().to_be_bytes());
    }
    if d.one_in(10) {
        let n = d.n(3) as usize * 4;
        o.extend(d.bytes(n));
    }
    o
}

/// A DHCP server's answer.
fn lease(d: &mut Dice, asked: &[u8]) -> Option<Vec<u8>> {
    if asked.len() < 240 || d.one_in(6) {
        return None;
    }
    let mut q = asked[..236].to_vec();
    let mut o = &asked[240..];
    let mut kind = 1;
    while o.len() > 2 && o[0] != 255 {
        if o[0] == 53 {
            kind = o[2];
        }
        // A program may send anything to this port.
        o = o.get(2 + o[1] as usize..)?;
    }
    let mine = if d.one_in(12) {
        d.host()
    } else {
        [10, 0, 0, d.of(&[1, 1, 7])]
    };
    q[0] = 2;
    q[16..20].copy_from_slice(&mine);
    q.extend([99, 130, 83, 99, 53, 1]);
    q.push(match kind {
        _ if d.one_in(20) => d.n(10) as u8,
        1 => 2,
        _ => 5,
    });
    q.extend([54, 4, 10, 0, 0, 2, 1, 4]);
    q.extend(if d.one_in(12) {
        d.edge().to_be_bytes()
    } else {
        [255, 255, 255, 0]
    });
    for code in [51, 58, 59] {
        if code == 51 || d.one_in(2) {
            let secs = if d.one_in(6) {
                d.edge()
            } else {
                d.of(&[60, 100, 600, 1000])
            };
            q.extend([code, 4]);
            q.extend(secs.to_be_bytes());
        }
    }
    for code in [3u8, 6] {
        if !d.one_in(4) {
            let n = 1 + d.n(3) as usize;
            q.extend([code, 4 * n as u8]);
            for _ in 0..n {
                q.extend(if d.one_in(8) { d.host() } else { [10, 0, 0, 2] });
            }
        }
    }
    if d.one_in(8) {
        let n = d.n(12) as usize;
        q.extend(d.bytes(n));
    }
    if !d.one_in(12) {
        q.push(255);
    }
    Some(q)
}

/// A name server's answer.
fn names(d: &mut Dice, asked: &[u8]) -> Option<Vec<u8>> {
    if asked.len() < 12 || d.one_in(4) {
        return None;
    }
    let mut q = asked.to_vec();
    let many = d.n(5) as u8;
    q[2..4].copy_from_slice(&[0x81, if d.one_in(8) { d.n(256) as u8 } else { 0x80 }]);
    q[6..8].copy_from_slice(&[0, many]);
    for _ in 0..many {
        // A name: the question's, or one that points elsewhere.
        match d.n(6) {
            0 => q.extend([0xc0 | d.n(4) as u8 / 3, d.n(256) as u8]),
            1 => q.extend([1, b'a', 0xc0, 12]),
            2 => q.extend([63, b'a', 0]),
            _ => q.extend([0xc0, 12]),
        }
        let (kind, data) = match d.n(6) {
            0 => (5, vec![0xc0, d.n(80) as u8]),
            1 => (5, vec![3, b'w', b'w', b'w', 0xc0, 12]),
            2 => (28, vec![7; 16]),
            3 => {
                let (kind, n) = (d.n(40) as u16, d.n(20) as usize);
                (kind, d.bytes(n))
            }
            _ => (1, d.host().to_vec()),
        };
        q.extend([kind, 1].map(u16::to_be_bytes).concat());
        q.extend(d.edge().to_be_bytes());
        let len = if d.one_in(12) {
            d.edge() as u16
        } else {
            data.len() as u16
        };
        q.extend(len.to_be_bytes());
        q.extend(data);
    }
    Some(q)
}

/// One end of a connection, and the program that has it.
struct End {
    n: u32,
    d: u32,
    salt: u8,
    /// How much it sends, and has sent; and has read.
    all: usize,
    sent: usize,
    read: usize,
    /// It has nothing more to say, it has read the end, it is closed.
    shut: bool,
    ended: bool,
    closed: bool,
}

fn byte(salt: u8, at: usize) -> u8 {
    (at ^ at >> 8 ^ at >> 16) as u8 ^ salt
}

impl End {
    fn new(d: &mut Dice, (n, data): (u32, u32)) -> End {
        let all = if d.one_in(3) { d.n(3) } else { d.n(100_000) } as usize;
        End {
            n,
            d: data,
            salt: d.n(256) as u8,
            all,
            sent: 0,
            read: 0,
            shut: false,
            ended: false,
            closed: false,
        }
    }

    /// What its program does next; `other` is the end it hears.
    fn act(&mut self, m: &mut Box9, d: &mut Dice, other: (u8, usize)) {
        if self.closed {
            return;
        }
        if self.sent < self.all && !d.one_in(3) {
            let n = (1 + d.n(20_000) as usize).min(self.all - self.sent);
            let data: Vec<u8> = (0..n).map(|k| byte(self.salt, self.sent + k)).collect();
            match m.write(self.d, ASK | NOWAIT, &data) {
                Ok(k) => self.sent += k,
                Err(e) => assert_eq!(e, p9::E_AGAIN),
            }
        }
        if !self.ended && !d.one_in(3) {
            match m.read(self.d, ASK | NOWAIT, 1 + d.n(20_000)) {
                Ok(b) => {
                    let good = |(k, b): (usize, &u8)| *b == byte(other.0, self.read + k);
                    assert!(
                        b.iter().enumerate().all(good),
                        "other bytes at {}",
                        self.read
                    );
                    self.read += b.len();
                    self.ended = b.is_empty();
                }
                Err(e) => assert_eq!(e, p9::E_AGAIN),
            }
            assert!(self.read <= other.1 && (!self.ended || self.read == other.1));
        }
        if self.sent == self.all && !self.shut {
            self.shut = true;
            self.closed = self.ended && d.one_in(2);
            if !self.closed {
                m.verb("tcp", self.n, "shutdown write").unwrap();
            }
        } else {
            self.closed = self.shut && self.ended;
        }
        if self.closed {
            m.close(self.d);
        }
    }
}

/// What one end says the other hears, every byte of it and the end, over a cable that loses
/// frames, brings them twice and out of their order.
#[test]
fn a_bad_cable_changes_nothing() {
    let rounds: u32 = std::env::var("NETD_ROUNDS").map_or(12, |v| v.parse().unwrap());
    let seed: u64 = std::env::var("NETD_SEED").map_or(1, |v| v.parse().unwrap());
    let (mut a, mut b) = two();
    let d = &mut dice(seed);
    let (ln, _) = listen(&mut b, "*!80");
    for round in 0..rounds {
        let near = End::new(d, dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap());
        let far = End::new(d, accept(&mut b, ln, &mut [&mut a]).unwrap());
        let mut ends = [near, far];
        let bad = d.of(&[0, 5, 20, 60]);
        let mut passes = 0;
        while !ends.iter().all(|e| e.closed) {
            passes += 1;
            assert!(passes < 20_000, "round {round} never ends");
            libthyla_rs::time::pass(d.n(4) as u64);
            let of = [0, 1].map(|i: usize| (ends[i].salt, ends[i].all));
            ends[0].act(&mut a, d, of[1]);
            ends[1].act(&mut b, d, of[0]);
            turn(&mut [&mut a, &mut b]);
            let mut quiet = true;
            for nic in [&a.nic, &b.nic] {
                let mut rx = nic.rx.borrow_mut();
                quiet &= rx.is_empty();
                for mut f in std::mem::take(&mut *rx) {
                    match d.n(1000) {
                        x if x < bad => continue,
                        x if x < 2 * bad => rx.push_back(f.clone()),
                        x if x < 3 * bad && !rx.is_empty() => {
                            std::mem::swap(&mut f, rx.back_mut().unwrap())
                        }
                        _ => {}
                    }
                    rx.push_back(f);
                }
            }
            if quiet && d.one_in(3) {
                later(&mut a, 1);
                later(&mut b, 1);
            }
        }
        // What is left of it is over before the next.
        for _ in 0..8 {
            turn(&mut [&mut a, &mut b]);
            later(&mut a, 6);
            later(&mut b, 6);
        }
    }
}

/// A look at a datagram that stays: as many answers of the largest size as one asks for.
const LOOK: u64 = ASK | PEEK;

#[test]
fn who_takes_no_answers_holds_up_nobody() {
    let m = &mut alone();
    let (mut p, mut other) = (Program::new(m), Program::new(m));
    p.datagrams(m, 2, 5000);
    p.throw(2, 5000, 32000);
    p.settle(m);
    assert!(p.open.is_empty());
    // It looks at its datagram a hundred times and takes no answer.
    p.deaf = true;
    (0..100).for_each(|_| drop(p.read(2, LOOK, 32000)));
    (0..20).for_each(|_| m.round());
    let c = m.conn(p.conn).unwrap();
    assert!(c.held_up() && c.unsent.len() <= SRV_MSIZE_USIZE);
    let mut b = 1u32.to_le_bytes().to_vec();
    b.extend([0; 8]);
    other.ask(p9::P9_TGETATTR, &b, 999);
    other.settle(m);
    assert!(other.open.is_empty());
    // It gets every one of them once it takes them.
    p.deaf = false;
    p.settle(m);
    assert!(p.open.is_empty());
    // One that goes is gone, whatever it left.
    p.deaf = true;
    (0..100).for_each(|_| drop(p.read(2, LOOK, 32000)));
    (0..20).for_each(|_| m.round());
    assert!(m.conn(p.conn).unwrap().held_up());
    let conn = p.conn;
    drop(p);
    (0..20).for_each(|_| m.round());
    assert!(m.conn(conn).is_none());
    assert!(m.net.slots.iter().all(|s| !s.used));
}

/// The whole machine is one connection to netd. A program that asks and asks, and has every
/// answer at once, does not keep another's request from its answer.
#[test]
fn who_asks_without_end_holds_up_nobody() {
    let m = &mut alone();
    let (mut p, mut other) = (Program::new(m), Program::new(m));
    p.datagrams(m, 2, 5000);
    p.datagrams(m, 4, 5001);
    p.throw(2, 5000, 32000);
    p.settle(m);
    let waits = p.read(4, ASK, 99);
    p.settle(m);
    assert_eq!(p.open.len(), 1);
    other.open_as(m, 2, "udp/socket");
    let mut came = None;
    for round in 0..60 {
        while p.open.len() < 60 {
            p.read(2, LOOK, 32000);
        }
        if round == 20 {
            assert!(m.conn(p.conn).unwrap().has_request() || m.conn(p.conn).unwrap().held_up());
            other.throw(2, 5001, 3);
        }
        m.round();
        other.hear();
        p.go_on(m);
        came = came.or(p.place(waits).map(|_| round));
    }
    assert!(came.is_some_and(|r| r < 30), "{came:?}");
}

/// Nor do many held requests of one kind that come true together keep one of another kind.
#[test]
fn every_kind_of_request_has_its_turn() {
    let m = &mut alone();
    let (mut p, mut other) = (Program::new(m), Program::new(m));
    p.datagrams(m, 2, 5000);
    (0..12).for_each(|_| drop(p.read(2, LOOK, 32000)));
    let arm = p.read(2, p9::P9_DATA_READY | POLLIN as u64, 4);
    p.settle(m);
    assert_eq!(p.open.len(), 13);
    p.heard.clear();
    other.open_as(m, 2, "udp/socket");
    other.throw(2, 5000, 32000);
    other.settle(m);
    p.settle(m);
    assert_eq!(p.heard.len(), 13);
    assert!(p.place(arm).unwrap() < 6, "{:?}", p.place(arm));
}

/// What netd had no room for the answers of is answered once there is, with no word more from
/// the program: also when another answer, a call that came, has left in between.
#[test]
fn a_request_that_is_here_is_not_forgotten() {
    let m = &mut alone();
    let (mut p, mut other) = (Program::new(m), Program::new(m));
    p.datagrams(m, 2, 5000);
    p.throw(2, 5000, 32000);
    p.open_as(m, 4, "tcp/clone");
    p.write(4, 0, b"announce 127.0.0.1!80");
    p.settle(m);
    assert!(p.open.is_empty());
    let path = m.conn(p.conn).unwrap().fids[&4].path;
    let n = m.net.slots[conn_n(path) as usize].number.to_string();
    let mut w = 1u32.to_le_bytes().to_vec();
    w.extend(5u32.to_le_bytes());
    w.extend(3u16.to_le_bytes());
    ["tcp", &n, "listen"].map(|s| text(&mut w, s.as_bytes()));
    p.ask(p9::P9_TWALK, &w, 999);
    let mut o = 5u32.to_le_bytes().to_vec();
    o.extend(2u32.to_le_bytes());
    let call = p.ask(p9::P9_TLOPEN, &o, 99);
    p.settle(m);
    assert_eq!(p.open.len(), 1);
    other.open_as(m, 2, "tcp/clone");
    p.deaf = true;
    p.heard.clear();
    (0..20).for_each(|_| drop(p.read(2, LOOK, 32000)));
    (0..20).for_each(|_| m.round());
    assert!(m.conn(p.conn).unwrap().held_up());
    // It takes what is there at the moment the call comes.
    other.write(2, 0, b"connect 127.0.0.1!80");
    m.clients.wait(&mut m.net);
    p.deaf = false;
    p.hear();
    p.deaf = true;
    m.net.poll(&mut m.nic);
    m.net.poll(&mut m.nic);
    m.clients.answer(&mut m.net);
    assert!(!m.conn(p.conn).unwrap().held_up(), "the call came before");
    m.clients.wait(&mut m.net);
    assert_eq!(libthyla_rs::slept(), 0);
    p.deaf = false;
    for _ in 0..40 {
        m.round();
        p.hear();
    }
    assert!(p.place(call).is_some());
    assert!(p.open.is_empty(), "{} have no answer", p.open.len());
}

/// Two reads of one conversation in flight get what comes in their order, whatever comes
/// between them in one breath, and wherever the bytes go.
#[test]
fn reads_in_flight_keep_their_order() {
    let m = &mut alone();
    let mut p = Program::new(m);
    p.datagrams(m, 2, 5000);
    p.ask(p9::P9_TWEFT, &2u32.to_le_bytes(), 99);
    p.settle(m);
    let ring = |p: &mut Program| {
        let b = [2, 0, 64, p9::WEFT_DIR_READ].map(u32::to_le_bytes).concat();
        p.ask(p9::P9_TWEFTIO, &b, 99)
    };
    let plain = |p: &mut Program| p.read(2, ASK, 99);
    let kinds: [&dyn Fn(&mut Program) -> u16; 2] = [&plain, &ring];
    for (first, second) in [(0, 0), (0, 1), (1, 0), (1, 1)] {
        let one = kinds[first](&mut p);
        p.settle(m);
        assert_eq!(p.open.len(), 1);
        p.throw(2, 5000, 1);
        let two = kinds[second](&mut p);
        let none = p.read(2, ASK | NOWAIT, 99);
        p.throw(2, 5000, 2);
        p.settle(m);
        assert!(p.open.is_empty());
        let got = |t| u32::from_le_bytes(p.heard[p.place(t).unwrap()].1[..4].try_into().unwrap());
        assert_eq!((got(one), got(two), got(none)), (1, 2, p9::E_AGAIN));
        p.heard.clear();
    }
}

/// How long netd sleeps, and that it takes no more connections than it has room for.
#[test]
fn it_sleeps_while_nobody_wants_anything() {
    let dir = std::env::temp_dir().join(format!("netd-{}", std::process::id()));
    let _ = std::fs::remove_file(&dir);
    let listener = std::os::unix::net::UnixListener::bind(&dir).unwrap();
    let m = &mut alone();
    let own = std::mem::replace(&mut m.clients, Clients::new(listener.as_raw_fd() as i64));
    m.round();
    assert!(libthyla_rs::slept() >= 50);
    let mut callers: Vec<_> = (0..MAX_CONNS + 2)
        .map(|_| UnixStream::connect(&dir).unwrap())
        .collect();
    std::fs::remove_file(&dir).unwrap();
    for _ in 0..30 {
        m.round();
    }
    assert_eq!(m.clients.conns.len(), MAX_CONNS);
    assert!(!m.clients.wait(&mut m.net), "somebody was served");
    assert!(libthyla_rs::slept() >= 50);
    callers.drain(..3);
    for _ in 0..30 {
        m.round();
    }
    assert_eq!(m.clients.conns.len(), MAX_CONNS - 1);
    drop(std::mem::replace(&mut m.clients, own).conns);
    // A held request keeps it on its toes.
    let mut p = Program::new(m);
    p.datagrams(m, 2, 5000);
    p.read(2, ASK, 9);
    p.settle(m);
    m.round();
    assert!((1..=2).contains(&libthyla_rs::slept()));
    p.throw(2, 5000, 1);
    p.settle(m);
    m.round();
    assert!(p.open.is_empty() && libthyla_rs::slept() >= 50);
}

/// Programs may have every connection but one. That is the system's, whose mount at /net is
/// opened again when netd is a new one: it gets in behind any number of theirs.
#[test]
fn the_systems_place_is_not_a_programs() {
    let dir = std::env::temp_dir().join(format!("netd-place-{}", std::process::id()));
    let _ = std::fs::remove_file(&dir);
    let listener = std::os::unix::net::UnixListener::bind(&dir).unwrap();
    let m = &mut alone();
    let own = std::mem::replace(&mut m.clients, Clients::new(listener.as_raw_fd() as i64));
    let program = Some((1, 4242));
    // One whom the kernel does not name, or who is gone, is a program too.
    libthyla_rs::peers(&[None, Some((0, libthyla_rs::T_PRINCIPAL_SYSTEM))]);
    libthyla_rs::peers(&[program; MAX_CONNS + 2]);
    let mut callers: Vec<_> = (0..MAX_CONNS + 5)
        .map(|_| UnixStream::connect(&dir).unwrap())
        .collect();
    std::fs::remove_file(&dir).unwrap();
    for _ in 0..40 {
        m.round();
    }
    let systems = |c: &Clients| c.conns.iter().filter(|c| c.the_systems).count();
    assert_eq!((m.clients.conns.len(), systems(&m.clients)), (MAX_CONNS, 1));
    // The programs that found no room are told so, and do not wait.
    let told: Vec<_> = callers.iter_mut().map(hung_up).collect();
    let late = MAX_CONNS - 1..MAX_CONNS + 4;
    assert!(
        told.iter()
            .enumerate()
            .all(|(i, &gone)| gone == late.contains(&i)),
        "{told:?}"
    );
    // One of them ends, and its place is a program's again; the system's end leaves its own.
    drop(callers.remove(0));
    let last = callers.len() - 1;
    drop(callers.remove(last));
    for _ in 0..10 {
        m.round();
    }
    assert_eq!(
        (m.clients.conns.len(), systems(&m.clients)),
        (MAX_CONNS - 2, 0)
    );
    // The system's connection is not one of the programs', whichever comes first.
    let _one = connect(&mut m.clients);
    libthyla_rs::peers(&[program]);
    let _other = connect(&mut m.clients);
    assert_eq!((m.clients.conns.len(), systems(&m.clients)), (MAX_CONNS, 1));
    drop(std::mem::replace(&mut m.clients, own).conns);
}

/// Whether netd has closed this connection.
fn hung_up(c: &mut UnixStream) -> bool {
    c.set_nonblocking(true).unwrap();
    matches!(std::io::Read::read(c, &mut [0]), Ok(0))
}

/// Send `all` bytes from one machine to another `ms` milliseconds away. The bytes of data that
/// left, and the milliseconds it took. The card takes `room` frames at a time and the line
/// `rate` a millisecond; it loses those that `loses` says, by their number. `half` for a
/// receiver that has shut down its own half before.
fn send_far(
    all: usize,
    room: usize,
    (ms, rate): (u64, u64),
    half: bool,
    loses: impl Fn(usize) -> bool,
) -> (usize, u64) {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, from) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (bn, to) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    a.nic.room = room;
    if half {
        b.verb("tcp", bn, "shutdown write").unwrap();
        turn(&mut [&mut b, &mut a]);
        assert_eq!(a.read(from, ASK, 9).unwrap(), []);
    }
    // What is on its way to each of them, and when it is there.
    let (mut to_a, mut to_b) = (VecDeque::new(), VecDeque::new());
    let (mut now, mut put, mut got, mut sent, mut frames) = (0, 0, 0, 0, 0);
    // When the line has sent the last of them, in parts of a frame's time.
    let mut line = 0;
    let due = |line: &mut VecDeque<(u64, Vec<u8>)>, m: &Box9, now| {
        while line.front().is_some_and(|(t, _)| *t <= now) {
            m.nic.bring(line.pop_front().unwrap().1);
        }
    };
    while got < all {
        assert!(now < 10_000, "{got} of {all} came");
        now += 1;
        libthyla_rs::time::pass(1);
        due(&mut to_a, &a, now);
        while put < all {
            let n = (all - put).min(32000);
            match a.write(from, ASK | NOWAIT, &vec![7; n]) {
                Ok(k) => put += k,
                Err(e) => {
                    assert_eq!(e, p9::E_AGAIN);
                    break;
                }
            }
        }
        a.turn();
        for f in b.nic.rx.take() {
            // What a segment carries, if it is one.
            let head = 34 + 4 * (f[46..].first().map_or(0, |b| b >> 4) as usize);
            if f[12..14] == [8, 0] && f.len() > head {
                frames += 1;
                sent += f.len() - head;
                if loses(frames) {
                    continue;
                }
            }
            line = line.max(now * rate) + 1;
            to_b.push_back((line / rate + ms, f));
        }
        due(&mut to_b, &b, now);
        b.turn();
        while let Ok(v) = b.read(to, ASK | NOWAIT, 32000) {
            got += v.len();
        }
        b.turn();
        to_a.extend(a.nic.rx.take().into_iter().map(|f| (now + ms, f)));
    }
    (sent, now)
}

/// Nothing is sent twice that came, over any distance, and a lost segment costs little more
/// than itself; also to a peer that has shut down its own half, as one does that has asked for
/// something and reads until the end.
#[test]
fn a_long_answer_is_sent_once() {
    let all = 256 << 10;
    for (half, room) in [(false, 1000), (true, 1000), (false, 3)] {
        assert_eq!(send_far(all, room, (50, 8), half, |_| false).0, all);
        let clean = send_far(all, room, (5, 8), half, |_| false);
        assert_eq!(clean.0, all);
        for lost in [60, 101] {
            let lossy = send_far(all, room, (5, 8), half, |n| n == lost);
            assert!(lossy.0 <= all + 4 * 1460, "{} for {all}", lossy.0);
            assert!(lossy.1 <= clean.1 + 50, "{clean:?} {lossy:?}");
        }
    }
    // It goes on for longer than the timer of its first byte would run.
    let long = send_far(4 * all, 1000, (50, 8), false, |_| false);
    assert!(long.0 == 4 * all && long.1 > 1500, "{long:?}");
}

#[test]
fn a_storm_leaves_nothing_behind() {
    let passes: u32 = std::env::var("NETD_PASSES").map_or(1_000, |v| v.parse().unwrap());
    let seed: u64 = std::env::var("NETD_SEED").map_or(1, |v| v.parse().unwrap());
    storm(seed, passes);
}

/// A storm that found something finds it again. (These two notice a clock that is not theirs.)
#[test]
fn a_seed_is_one_storm() {
    let all = [16, 16, 20, 20].map(|seed| storm(seed, 300));
    assert_eq!((all[0], all[2]), (all[1], all[3]));
    assert_ne!(all[0], all[2]);
}

/// The dice of `seed`, which netd's random bytes come from too.
fn dice(seed: u64) -> Dice {
    let d = Dice(seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1);
    libthyla_rs::random_from(d.0);
    d
}

/// Where the dice stand in the end, and the sum of all that netd said to the card.
fn storm(seed: u64, passes: u32) -> (u64, u64) {
    let (mut m, far) = lease::asks();
    let d = &mut dice(seed);
    let mut said = std::hash::DefaultHasher::new();
    let mut world = Network {
        last: Vec::new(),
        windows: HashMap::new(),
    };
    let mut programs: Vec<Program> = (0..3).map(|_| Program::new(&mut m)).collect();
    let mut seen = HashSet::new();
    for _ in 0..passes {
        // What the network says to what it heard, and unasked.
        let heard: Vec<_> = far.rx.borrow_mut().drain(..).collect();
        libthyla_rs::time::pass(d.n(8) as u64);
        let mut out = Vec::new();
        for f in &heard {
            said.write(f);
            world.answer(d, f, &mut out);
        }
        if d.one_in(4) {
            world.call(d, &mut out);
        }
        if !world.last.is_empty() && d.one_in(6) {
            let i = d.n(world.last.len() as u32) as usize;
            out.push(world.last[i].clone());
        }
        if d.one_in(8) && out.len() > 1 {
            let (a, b) = (
                d.n(out.len() as u32) as usize,
                d.n(out.len() as u32) as usize,
            );
            out.swap(a, b);
        }
        for mut f in out {
            if d.one_in(30) {
                continue;
            }
            if d.one_in(20) && f.len() > 14 {
                for _ in 0..1 + d.n(3) {
                    let at = 12 + d.n(f.len().min(110) as u32 - 12) as usize;
                    f[at] = if d.one_in(2) {
                        d.n(256) as u8
                    } else {
                        f[at] ^ 1 << d.n(8)
                    };
                }
                if d.one_in(6) {
                    f.truncate(d.n(f.len() as u32) as usize);
                }
                if !d.one_in(8) {
                    mend(&mut f);
                }
            }
            if world.last.len() == 40 {
                let i = d.n(40) as usize;
                world.last.swap_remove(i);
            }
            world.last.push(f.clone());
            m.nic.bring(f);
        }
        match d.n(3000) {
            0..200 => later(&mut m, 1 + d.n(3) as u64),
            200..206 => later(&mut m, d.n(3000) as u64),
            206 => later(&mut m, d.n(5_000_000) as u64),
            _ => {}
        }
        let i = d.n(3) as usize;
        programs[i].deaf = if programs[i].deaf {
            !d.one_in(100)
        } else {
            d.one_in(1000)
        };
        for p in &mut programs {
            let kept = p.go_on(&m);
            assert!(kept || p.broken);
            if !kept || d.one_in(400) {
                // It goes, whatever it left.
                *p = Program::new(&mut m);
            }
            for _ in 0..d.n(4) {
                if p.unsent.is_empty() && !p.broken {
                    p.act(&m, d);
                }
            }
        }
        m.round();
        if !programs[i].deaf && !programs[i].broken && d.one_in(20) {
            programs[i].none_forgotten(&mut m);
        }
        let net = &m.net;
        for s in net.slots.iter().filter(|s| s.used) {
            let sock = s.socket.map(|h| match (s.proto, s.lo, &net.lo) {
                (PROTO_TCP, false, _) => net.sockets.get::<tcp::Socket>(h).state() as u8,
                (PROTO_TCP, true, Some(lo)) => 20 + lo.sockets.get::<tcp::Socket>(h).state() as u8,
                _ => 99,
            });
            seen.insert((s.proto, sock));
        }
    }
    // They all go, and the time an end may take passes.
    drop(programs);
    for _ in 0..200 {
        later(&mut m, 5);
        m.round();
        far.lose();
    }
    assert_eq!(m.clients.conns.len(), 1);
    let net = &m.net;
    println!("{} kinds of socket seen: {seen:?}", seen.len());
    assert!(net
        .slots
        .iter()
        .all(|s| !s.used && s.refs == 0 && s.socket.is_none()));
    assert_eq!((net.tcp_active, net.udp_active, net.icmp_active), (0, 0, 0));
    assert_eq!(
        (net.listeners.len(), net.pending.len(), net.retired.len()),
        (0, 0, 0)
    );
    assert_eq!(net.udp_leaving.len(), 0);
    assert_eq!(net.lo.as_ref().unwrap().sockets.iter().count(), 0);
    // An address set by hand ends the DHCP client.
    let own = [net.dhcp, net.dns].iter().flatten().count();
    assert_eq!(net.sockets.iter().count(), own);
    (d.0, said.finish())
}
