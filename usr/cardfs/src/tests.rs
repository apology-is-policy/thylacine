use crate::card::{NoDisks, OnCard};
use crate::*;
use sdhci::model::{Fault, Model, HOST};
use sdhci::{Card, Error, Input, Pace, Slot, TableError};
use std::vec::Vec;
use std::{format, vec};

const SECTORS: u64 = 64 * 1024;
const SYSTEM_AT: (u64, u64) = (4096, 1000);
const POOL_AT: (u64, u64) = (5096, 2000);

fn table() -> [u8; 512] {
    let mut s = [0; 512];
    for (i, (kind, first, count)) in [(0x0c, 2048, 2048), (0x39, SYSTEM_AT.0, SYSTEM_AT.1), (0x39, POOL_AT.0, POOL_AT.1)].into_iter().enumerate() {
        let e = &mut s[446 + i * 16..462 + i * 16];
        e[4] = kind;
        e[8..12].copy_from_slice(&(first as u32).to_le_bytes());
        e[12..16].copy_from_slice(&(count as u32).to_le_bytes());
    }
    (s[510], s[511]) = (0x55, 0xaa);
    s
}

fn sector(at: u64) -> [u8; 512] {
    core::array::from_fn(|i| (at as usize * 31 + i * 7 + i / 256) as u8)
}

fn model() -> Model {
    let mut m = Model::new(SECTORS);
    m.data.insert(0, table());
    for at in SYSTEM_AT.0 - 1..POOL_AT.0 + POOL_AT.1 + 1 {
        m.data.insert(at, sector(at));
    }
    m
}

/// A client: it makes messages and reads answers.
struct Client<'a> {
    server: Server<OnCard<&'a mut Model>>,
    tag: u16,
    out: Vec<u8>,
}

type Answer = Result<Vec<u8>, u32>;

fn message(kind: u8, tag: u16, body: &[&[u8]]) -> Vec<u8> {
    let body = body.concat();
    let mut m = ((7 + body.len()) as u32).to_le_bytes().to_vec();
    m.push(kind);
    m.extend(tag.to_le_bytes());
    m.extend(body);
    m
}

fn text(s: &str) -> Vec<u8> {
    [&(s.len() as u16).to_le_bytes()[..], s.as_bytes()].concat()
}

impl<'a> Client<'a> {
    fn new(m: &'a mut Model) -> Client<'a> {
        let card = Card::start(m, HOST, Slot::Mute, Pace::Best).unwrap();
        let mut disks = OnCard::new(card).unwrap();
        disks.card().regs().seen.clear();
        Client { server: Server::new(disks), tag: 7, out: vec![0xee; MOST] }
    }

    /// With the version and the root as fid 0.
    fn ready(m: &'a mut Model) -> Client<'a> {
        Client::over(Client::new(m).server)
    }

    fn over(server: Server<OnCard<&'a mut Model>>) -> Client<'a> {
        let mut c = Client { server, tag: 7, out: vec![0xee; MOST] };
        assert_eq!(c.version(u32::MAX, "9P2000.L"), (MOST as u32, "9P2000.L".into()));
        c.attach(0).unwrap();
        c
    }

    /// With both files open: the system's is fid 2 and the pool's fid 3.
    fn open(m: &'a mut Model) -> Client<'a> {
        let mut c = Client::ready(m);
        for (fid, name, how) in [(2, "2", 0), (3, "3", 2)] {
            c.walk(0, fid, &[name]).unwrap();
            c.lopen(fid, how).unwrap();
        }
        c
    }

    fn raw(&mut self, msg: &[u8]) -> Result<Vec<u8>, Hangup> {
        assert_eq!(self.server.frame(msg), Ok(Some(msg.len())));
        let n = self.server.answer(msg, &mut self.out)?;
        Ok(self.out[..n].to_vec())
    }

    fn ask(&mut self, kind: u8, body: &[&[u8]]) -> Answer {
        self.tag = self.tag.wrapping_add(1) & 0x7fff;
        let a = self.raw(&message(kind, self.tag, body)).unwrap();
        assert_eq!(u32::from_le_bytes(a[..4].try_into().unwrap()) as usize, a.len());
        assert_eq!(a[5..7], self.tag.to_le_bytes(), "the tag");
        if a[4] == P9_RLERROR {
            assert_eq!(a.len(), 11);
            return Err(u32::from_le_bytes(a[7..11].try_into().unwrap()));
        }
        assert_eq!(a[4], kind + 1);
        Ok(a[7..].to_vec())
    }

    fn version(&mut self, msize: u32, name: &str) -> (u32, std::string::String) {
        let a = self.ask(P9_TVERSION, &[&msize.to_le_bytes(), &text(name)]).unwrap();
        (u32::from_le_bytes(a[..4].try_into().unwrap()), std::string::String::from_utf8(a[6..].to_vec()).unwrap())
    }

    fn attach(&mut self, fid: u32) -> Answer {
        self.ask(P9_TATTACH, &[&fid.to_le_bytes(), &P9_NOFID.to_le_bytes(), &text("system"), &text(""), &0u32.to_le_bytes()])
    }

    /// The answer's qids, 13 bytes each.
    fn walk(&mut self, fid: u32, newfid: u32, names: &[&str]) -> Answer {
        let names_len = (names.len() as u16).to_le_bytes();
        let all: Vec<u8> = names.iter().flat_map(|n| text(n)).collect();
        self.ask(P9_TWALK, &[&fid.to_le_bytes(), &newfid.to_le_bytes(), &names_len, &all])
    }

    fn lopen(&mut self, fid: u32, flags: u32) -> Answer {
        self.ask(P9_TLOPEN, &[&fid.to_le_bytes(), &flags.to_le_bytes()])
    }

    fn read(&mut self, fid: u32, off: u64, count: u32) -> Answer {
        self.ask(P9_TREAD, &[&fid.to_le_bytes(), &off.to_le_bytes(), &count.to_le_bytes()]).map(|a| {
            assert_eq!(u32::from_le_bytes(a[..4].try_into().unwrap()) as usize, a.len() - 4);
            a[4..].to_vec()
        })
    }

    fn write(&mut self, fid: u32, off: u64, data: &[u8]) -> Result<u32, u32> {
        self.ask(P9_TWRITE, &[&fid.to_le_bytes(), &off.to_le_bytes(), &(data.len() as u32).to_le_bytes(), data])
            .map(|a| u32::from_le_bytes(a[..].try_into().unwrap()))
    }

    fn fsync(&mut self, fid: u32) -> Answer {
        self.ask(P9_TFSYNC, &[&fid.to_le_bytes(), &0u32.to_le_bytes()])
    }

    fn clunk(&mut self, fid: u32) -> Answer {
        self.ask(P9_TCLUNK, &[&fid.to_le_bytes()])
    }

    /// Mode, uid, gid and size.
    fn attr(&mut self, fid: u32) -> Result<(u32, u32, u32, u64), u32> {
        let a = self.ask(P9_TGETATTR, &[&fid.to_le_bytes(), &0x7ffu64.to_le_bytes()])?;
        let n = |at: usize| u32::from_le_bytes(a[at..at + 4].try_into().unwrap());
        assert_eq!(a[..8], 0x7ffu64.to_le_bytes());
        let long = |at: usize| u64::from_le_bytes(a[at..at + 8].try_into().unwrap());
        assert_eq!((long(57), long(65)), (4096, long(49) / 512), "the size of a block, and how many of 512 bytes");
        Ok((n(21), n(25), n(29), long(49)))
    }

    fn card(&mut self) -> &mut Model {
        self.server.disks().card().regs()
    }
}

#[test]
fn both_agree_on_whole_sectors() {
    let mut m = model();
    let mut c = Client::new(&mut m);
    for (asked, want) in [
        (u32::MAX, 23 + 31 * 4096),
        (131_072, 23 + 31 * 4096),
        (32_768, 23 + 7 * 4096),
        (8192, 23 + 4096),
        (4096 + 23, 23 + 4096),
        (4096 + 22, 23 + 7 * 512),
        (23 + 512, 23 + 512),
    ] {
        assert_eq!(c.version(asked, "9P2000.L"), (want, "9P2000.L".into()), "{asked}");
        c.attach(0).unwrap();
        c.walk(0, 3, &["3"]).unwrap();
        let iounit = c.lopen(3, 2).unwrap()[13..].to_vec();
        assert_eq!(iounit, (want - 23).to_le_bytes());
    }
    for (asked, name) in [(23 + 511, "9P2000.L"), (0, "9P2000.L"), (8192, "9P2000"), (8192, "9P2000.L "), (8192, "")] {
        assert_eq!(c.version(asked, name).1, "unknown");
        assert_eq!(c.raw(&message(P9_TCLUNK, 1, &[&[0; 4]])), Err(Hangup("a request before the version")));
    }
    // It begins anew: nobody has a file open any more.
    c.version(8192, "9P2000.L");
    assert_eq!(c.attr(0), Err(E_BADF));
}

#[test]
fn a_message_has_a_length() {
    let mut m = model();
    let mut c = Client::new(&mut m);
    let hang = Err(Hangup("a message of a length that there is not"));
    assert_eq!(c.server.frame(&[]), Ok(None));
    assert_eq!(c.server.frame(&[7, 0, 0]), Ok(None));
    assert_eq!(c.server.frame(&7u32.to_le_bytes()), Ok(Some(7)));
    assert_eq!(c.server.frame(&6u32.to_le_bytes()), hang);
    assert_eq!(c.server.frame(&4096u32.to_le_bytes()), Ok(Some(4096)));
    assert_eq!(c.server.frame(&4097u32.to_le_bytes()), hang);
    c.version(u32::MAX, "9P2000.L");
    assert_eq!(c.server.frame(&(MOST as u32).to_le_bytes()), Ok(Some(MOST)));
    assert_eq!(c.server.frame(&(MOST as u32 + 1).to_le_bytes()), hang);
    assert_eq!(c.server.frame(&u32::MAX.to_le_bytes()), hang);
}

#[test]
fn there_are_three_files_and_nothing_else() {
    let mut m = model();
    let mut c = Client::ready(&mut m);
    let qid = |kind: u8, path: u64| [&[kind, 0, 0, 0, 0][..], &path.to_le_bytes()].concat();
    let walked = |qids: &[Vec<u8>]| Ok([&(qids.len() as u16).to_le_bytes()[..], &qids.concat()].concat());
    assert_eq!(c.walk(0, 1, &[]), walked(&[]));
    assert_eq!(c.walk(0, 2, &["2"]), walked(&[qid(0, 2)]));
    assert_eq!(c.walk(0, 3, &["3"]), walked(&[qid(0, 3)]));
    assert_eq!(c.walk(0, 4, &["2", "..", "3"]), walked(&[qid(0, 2), qid(0x80, 0), qid(0, 3)]));
    assert_eq!(c.walk(2, 5, &["..", "..", "3"]), walked(&[qid(0x80, 0), qid(0x80, 0), qid(0, 3)]));
    assert_eq!(c.walk(0, 6, &["health"]), walked(&[qid(0, 0x100)]), "no partition's number");
    assert_eq!(c.walk(6, 7, &["..", "2"]), walked(&[qid(0x80, 0), qid(0, 2)]));
    assert_eq!(c.walk(6, 9, &["2"]), Err(E_NOTDIR));
    assert_eq!(c.attr(6), Ok((0o100400, 0xffff_fffe, 0xffff_fffe, 0)));
    for name in ["1", "4", "0", "", "02", "2/", "23", ".", "system", "Health", "healt", "health2", "256"] {
        assert_eq!(c.walk(0, 9, &[name]), Err(E_NOENT), "{name}");
    }
    assert_eq!(c.walk(2, 9, &["2"]), Err(E_NOTDIR));
    assert_eq!(c.walk(0, 9, &["2", "2"]), walked(&[qid(0, 2)]), "as far as it comes");
    assert_eq!(c.attr(9), Err(E_BADF), "and the new fid is nobody");
    assert_eq!(c.walk(0, 1, &[]), Err(E_BUSY), "a fid in use");
    assert_eq!(c.walk(9, 10, &[]), Err(E_BADF));
    assert_eq!(c.walk(1, 1, &["2"]), walked(&[qid(0, 2)]), "in place");
    assert_eq!(c.attr(0), Ok((0o040500, 0xffff_fffe, 0xffff_fffe, 0)));
    assert_eq!(c.attr(1), Ok((0o100600, 0xffff_fffe, 0xffff_fffe, SYSTEM_AT.1 * 512)), "who may open it, not whether it takes a write");
    assert_eq!(c.attr(3), Ok((0o100600, 0xffff_fffe, 0xffff_fffe, POOL_AT.1 * 512)));
    c.lopen(2, 0).unwrap();
    assert_eq!(c.walk(2, 9, &[]), Err(E_INVAL), "an open one is not walked from");
    assert_eq!(c.attach(P9_NOFID), Err(E_BADF));
    assert_eq!(c.attach(0), Err(E_BADF));
    assert_eq!(c.ask(P9_TATTACH, &[&[8, 0, 0, 0], &[1, 0, 0, 0], &text(""), &text(""), &[0; 4]]), Err(E_OPNOTSUPP));
    // Sixteen fids and no more, and one that is clunked is free again.
    for n in 0..8 {
        assert!(c.walk(0, 100 + n, &[]).is_ok(), "{n}");
    }
    assert_eq!(c.walk(0, 200, &[]), Err(E_NFILE));
    c.clunk(105).unwrap();
    assert_eq!(c.clunk(105), Err(E_BADF));
    c.walk(0, 200, &[]).unwrap();
}

#[test]
fn each_file_has_one_who_uses_it() {
    let mut m = model();
    let mut c = Client::ready(&mut m);
    c.walk(0, 2, &["2"]).unwrap();
    c.walk(0, 3, &["3"]).unwrap();
    for (fid, flags, why) in [
        (2, 1, E_ROFS),
        (2, 2, E_ROFS),
        (2, 3, E_INVAL),
        (3, 3, E_INVAL),
        (0, 1, E_ISDIR),
        (0, 2, E_ISDIR),
        (9, 0, E_BADF),
        (3, 2 | 0o1000, E_PERM),
        (3, 2 | 0o2000, E_PERM),
        (3, 2 | 0o100, E_PERM),
        (3, 0o200, E_PERM),
        (2, 0o1000, E_PERM),
    ] {
        assert_eq!(c.lopen(fid, flags), Err(why), "{fid} {flags:o}");
    }
    for fid in [2, 3] {
        assert_eq!(c.read(fid, 0, 1), Err(E_BADF), "it is not open");
        assert_eq!(c.write(fid, 0, &[1]), Err(E_BADF));
        assert_eq!(c.fsync(fid), Err(E_BADF));
    }
    assert_eq!(c.read(0, 0, 100), Err(E_ISDIR));
    assert_eq!(c.fsync(0), Err(E_BADF));
    c.walk(0, 8, &[]).unwrap();
    c.lopen(8, 0).unwrap();
    c.lopen(2, 0).unwrap();
    c.lopen(3, 0o100000).unwrap();
    assert_eq!(c.lopen(3, 2), Err(E_INVAL), "it is open");
    assert_eq!(c.write(3, 0, &[1]), Err(E_BADF), "for reading alone");
    assert_eq!(c.write(2, 0, &[1]), Err(E_BADF));
    c.walk(0, 4, &["3"]).unwrap();
    assert_eq!(c.lopen(4, 0), Err(E_BUSY));
    c.clunk(3).unwrap();
    c.lopen(4, 1).unwrap();
    assert_eq!(c.read(4, 0, 1), Err(E_BADF), "for writing alone");
    assert_eq!(c.write(4, 0, &[1]), Ok(1));
}

/// A program that is about to write reads here whether the card needed help so far (docs/BOARD-STORAGE-DESIGN.md section 13).
#[test]
fn how_the_card_has_done_is_a_file() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let good = b"repeated=0 failed=0 held-back=0 khz=50000 lines=4\n";
    c.walk(0, 5, &["health"]).unwrap();
    for (flags, why) in [(1, E_ROFS), (2, E_ROFS), (3, E_INVAL), (0o1000, E_PERM), (0o100, E_PERM), (2 | 0o2000, E_PERM)] {
        assert_eq!(c.lopen(5, flags), Err(why), "{flags:o}");
    }
    assert_eq!(c.read(5, 0, 100), Err(E_BADF), "it is not open");
    let asked = c.card().commands;
    c.lopen(5, 0).unwrap();
    assert_eq!(c.read(5, 0, 100).unwrap(), good);
    assert_eq!(c.read(5, 0, 1 << 20).unwrap(), good, "however much is asked for");
    let mut whole = Vec::new();
    while let Some(&b) = c.read(5, whole.len() as u64, 1).unwrap().first() {
        whole.push(b);
    }
    assert_eq!(whole, good, "in any pieces");
    assert_eq!(c.read(5, 9, 3).unwrap(), b"0 f");
    for past in [good.len() as u64, 95, 96, 97, 1 << 32, u64::MAX] {
        assert_eq!(c.read(5, past, 10).unwrap(), b"", "{past}");
    }
    assert_eq!(c.write(5, 0, b"repeated=1"), Err(E_BADF));
    assert_eq!(c.fsync(5), Err(E_BADF));
    c.walk(0, 6, &["health"]).unwrap();
    assert_eq!(c.lopen(6, 0), Err(E_BUSY), "one at a time, for there is one text");
    assert_eq!(c.card().commands, asked, "and the card heard nothing of all this");

    // It is what it was at the open, and the next open makes it anew.
    let at = c.card().commands + 1;
    c.card().plan = vec![(at, Fault::NoAnswer)];
    assert_eq!(c.read(3, 0, 512).unwrap(), sector(POOL_AT.0));
    assert_eq!(c.read(5, 0, 100).unwrap(), good);
    c.clunk(5).unwrap();
    let now = |c: &mut Client| {
        c.lopen(6, 0).unwrap();
        let said = std::string::String::from_utf8(c.read(6, 0, 100).unwrap()).unwrap();
        c.clunk(6).unwrap();
        c.walk(0, 6, &["health"]).unwrap();
        said
    };
    assert_eq!(now(&mut c), "repeated=1 failed=0 held-back=0 khz=50000 lines=4\n");
    assert_eq!(now(&mut c), "repeated=1 failed=0 held-back=0 khz=50000 lines=4\n", "to ask sets nothing back");
    let at = c.card().commands;
    c.card().plan = vec![(at + 1, Fault::NoAnswer), (at + 3, Fault::NoAnswer), (at + 5, Fault::NoAnswer)];
    assert_eq!(c.read(3, 0, 512), Err(E_IO));
    assert_eq!(now(&mut c), "repeated=1 failed=1 held-back=0 khz=50000 lines=4\n");
    let mut said = std::string::String::new();
    c.server.disks().at_the_end(|what| said = format!("{what}"));
    assert!(said.starts_with("NOT CLEAN, at 50000 kHz at most over 4 line(s); 1 request(s) failed for good, ") && said.contains("; 1 request(s) had to be repeated "), "{said}");

    let mut m = model();
    m.broken_line = true;
    let mut c = Client::open(&mut m);
    c.walk(0, 6, &["health"]).unwrap();
    assert_eq!(now(&mut c), "repeated=0 failed=0 held-back=1 khz=25000 lines=1\n");
}

/// The longest that it can get.
#[test]
fn how_the_card_has_done_fits() {
    let most = crate::Health { repeated: u32::MAX, failed: u32::MAX, held_back: true, khz: u32::MAX, lines: u32::MAX };
    let text = "repeated=4294967295 failed=4294967295 held-back=1 khz=4294967295 lines=4294967295\n";
    assert_eq!(crate::Numbers::of(most).from(0), text.as_bytes());
}

#[test]
fn what_is_on_the_card_is_in_the_files() {
    let mut m = model();
    let before = m.data.clone();
    let mut want: [Vec<u8>; 2] = [SYSTEM_AT, POOL_AT].map(|(first, count)| (first..first + count).flat_map(sector).collect());
    let mut c = Client::open(&mut m);
    let mut x = 1u64;
    for i in 0..700 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let (d, r) = ((x >> 60) as usize & 1, (x >> 20) as usize);
        let size = want[d].len();
        let off = (x >> 33) as usize % (size + 3000);
        let len = [0, 1, 32, 511, 512, 513, 4096, 4128, 40_000, 131_072][r % 10];
        if i % 3 == 0 {
            let data: Vec<u8> = (0..len.min(MOST - 23)).map(|k| (k * 13 + i) as u8).collect();
            let r = c.write(d as u32 + 2, off as u64, &data);
            if d == 0 {
                assert_eq!(r, Err(E_BADF));
            } else if off + data.len() > size {
                assert_eq!(r, Err(E_NOSPC), "{off}+{}", data.len());
            } else {
                assert_eq!(r, Ok(data.len() as u32));
                want[1][off..off + data.len()].copy_from_slice(&data);
            }
        } else {
            let got = c.read(d as u32 + 2, off as u64, len as u32).unwrap();
            let there = size.saturating_sub(off).min(len);
            assert!(got.len() == there || (len > MOST - 11 && got.len() < there && (off + got.len()) % 512 == 0 && got.len() > MOST - 600), "{off}+{len}: {}", got.len());
            assert!(got == want[d][off.min(size)..][..got.len()], "{off}+{len}");
        }
    }
    for (off, len) in [(u64::MAX, 1usize), (u64::MAX - 3, 9), (1 << 63, 512), (POOL_AT.1 * 512, 1), (POOL_AT.1 * 512 - 1, 2)] {
        assert_eq!(c.write(3, off, &vec![1; len]), Err(E_NOSPC), "{off}");
    }
    assert_eq!(c.write(3, POOL_AT.1 * 512, &[]), Ok(0));
    assert_eq!(c.read(3, u64::MAX, 100), Ok(vec![]));
    c.fsync(3).unwrap();
    c.fsync(2).unwrap();
    drop(c);
    for (at, was) in &before {
        if !(POOL_AT.0..POOL_AT.0 + POOL_AT.1).contains(at) {
            assert!(m.data[at] == *was, "sector {at} is not the pool's");
        }
    }
    assert_eq!(m.data.len(), before.len());
}

#[test]
fn a_read_of_a_whole_message_ends_with_a_sector() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let most = MOST - 11;
    for (off, count, want) in [
        (0, most, 31 * 4096),
        (0, most + 1, 31 * 4096),
        (0, usize::MAX, 31 * 4096),
        (0, most - 1, most - 1),
        (100, most, 31 * 4096 - 100),
        (511, most, 31 * 4096 - 511 + 512 * (most >= 31 * 4096 + 1) as usize),
    ] {
        let got = c.read(3, off, count.min(u32::MAX as usize) as u32).unwrap().len();
        assert_eq!(got, want, "{off}+{count}");
    }
}

#[test]
fn a_long_transfer_goes_by_whole_sectors() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let data: Vec<u8> = (0..500_000u32).map(|i| (i / 3) as u8).collect();
    for (write, commands) in [(true, 25), (false, 18)] {
        c.card().seen.clear();
        let (mut at, mut requests) = (0, 0);
        while at < 499_712 {
            let n = if write {
                // As the kernel cuts it: as much as one message takes.
                let end = (at + MOST - 23).min(499_712);
                c.write(3, at as u64, &data[at..end]).unwrap() as usize
            } else {
                let got = c.read(3, at as u64, (499_712 - at) as u32).unwrap();
                assert!(got == data[at..at + got.len()]);
                got.len()
            };
            (at, requests) = (at + n, requests + 1);
        }
        assert_eq!(requests, 4);
        let seen: Vec<u8> = c.card().seen.iter().copied().filter(|c| !matches!(c, 12 | 13)).collect();
        assert!(seen.iter().all(|c| *c == commands) && seen.len() <= 8, "{seen:?}");
    }
}

/// Everything that would change something else than bytes of the pool, and what is not here at all.
#[test]
fn nothing_else_can_be_changed() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let mut kinds: Vec<u8> = vec![];
    for kind in 0..=255u8 {
        let known = [P9_TVERSION, P9_TATTACH, P9_TWALK, P9_TGETATTR, P9_TLOPEN, P9_TREAD, P9_TWRITE, P9_TFSYNC, P9_TCLUNK, P9_TFLUSH, TREMOVE];
        if known.contains(&kind) {
            continue;
        }
        let e = c.ask(kind, &[&3u32.to_le_bytes(), &[0; 80]]).unwrap_err();
        assert!(matches!(e, E_PERM | E_OPNOTSUPP | E_NOSYS), "{kind}: {e}");
        if e == E_PERM {
            kinds.push(kind);
        }
        assert_eq!(e == E_NOSYS, kind == 140, "the kernel must not cache these files");
    }
    assert_eq!(kinds, [14, 16, 18, 20, 26, 70, 72, 74, 76]);
    c.ask(P9_TFLUSH, &[&[1, 0]]).unwrap();
    assert_eq!(c.ask(TREMOVE, &[&3u32.to_le_bytes()]), Err(E_PERM));
    assert_eq!(c.attr(3), Err(E_BADF), "the fid is gone and the file is not");
    c.walk(0, 3, &["3"]).unwrap();
    assert_eq!(c.attr(3).unwrap().3, POOL_AT.1 * 512);
    drop(c);
    assert!(!m.seen.iter().any(|c| matches!(c, 24 | 25)));
}

/// A message that is cut off, or has something behind it, and any bytes at all.
#[test]
fn what_cannot_be_read_does_nothing() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let whole: [(u8, Vec<u8>); 9] = [
        (P9_TVERSION, [&8192u32.to_le_bytes()[..], &text("9P2000.L")].concat()),
        (P9_TATTACH, [&[9, 0, 0, 0, 255, 255, 255, 255][..], &text("a"), &text("b"), &[0; 4]].concat()),
        (P9_TWALK, [&[0, 0, 0, 0, 9, 0, 0, 0, 2, 0][..], &text("2"), &text("..")].concat()),
        (P9_TGETATTR, vec![3, 0, 0, 0]),
        (P9_TLOPEN, vec![0, 0, 0, 0, 0, 0, 0, 0]),
        (P9_TREAD, [&[3, 0, 0, 0][..], &[0; 8], &[9, 0, 0, 0]].concat()),
        (P9_TWRITE, [&[3, 0, 0, 0][..], &[0; 8], &[9, 0, 0, 0], &[5; 9]].concat()),
        (P9_TFSYNC, vec![3, 0, 0, 0, 0, 0, 0, 0]),
        (P9_TCLUNK, vec![3, 0, 0, 0]),
    ];
    for (kind, body) in &whole {
        for n in 0..body.len() {
            assert_eq!(c.ask(*kind, &[&body[..n]]), Err(E_PROTO), "{kind} with {n} of {} bytes", body.len());
        }
    }
    let (_, w) = &whole[6];
    assert_eq!(c.ask(P9_TWRITE, &[w, &[1]]), Err(E_PROTO), "more data than it says");
    let mut long = message(P9_TCLUNK, 1, &[&[3, 0, 0, 0]]);
    long[0] += 1;
    assert_eq!(c.server.answer(&long, &mut vec![0; MOST]), Err(Hangup("a message that cannot be read")));
    assert!(!c.card().seen.iter().any(|c| matches!(c, 24 | 25)));

    // Longer than what both agreed on, though all of it is there.
    let mut c = Client::new(&mut m);
    assert_eq!(c.version(535, "9P2000.L").0, 535);
    c.attach(0).unwrap();
    c.walk(0, 3, &["3"]).unwrap();
    c.lopen(3, 2).unwrap();
    let before = c.card().commands;
    let long = message(P9_TWRITE, 1, &[&3u32.to_le_bytes(), &0u64.to_le_bytes(), &513u32.to_le_bytes(), &[5; 513]]);
    assert_eq!(c.server.answer(&long, &mut c.out), Err(Hangup("a message of a length that there is not")));
    assert_eq!(c.card().commands, before);
    let mut c = Client::open(&mut m);

    let mut x = 88172645463325252u64;
    let mut hangups = 0;
    for _ in 0..20_000 {
        let mut next = || {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            x
        };
        let mut body: Vec<u8> = (0..next() % 60).map(|_| if next() % 3 == 0 { next() as u8 } else { (next() % 4) as u8 }).collect();
        let kinds = [P9_TATTACH, P9_TWALK, P9_TGETATTR, P9_TLOPEN, P9_TREAD, P9_TWRITE, P9_TFSYNC, P9_TCLUNK, TREMOVE, P9_TFLUSH, P9_TVERSION];
        let kind = if next() % 9 == 0 { next() as u8 } else { kinds[next() as usize % kinds.len()] };
        if kind == P9_TREAD && body.len() > 14 {
            body[14] = 0; // no longer than a buffer
        }
        match c.server.answer(&message(kind, 1, &[&body]), &mut c.out) {
            Ok(n) => assert!(n >= 7 && n <= MOST && c.out[..4] == (n as u32).to_le_bytes()),
            Err(_) => {
                hangups += 1;
                c.version(u32::MAX, "9P2000.L");
            }
        }
    }
    assert!(hangups < 20_000);
    drop(c);
    for at in (SYSTEM_AT.0 - 1..POOL_AT.0).chain([POOL_AT.0 + POOL_AT.1]) {
        assert!(m.data[&at] == sector(at), "sector {at}");
    }
    assert!(m.data[&0] == table());
}

fn told(disks: &mut OnCard<&mut Model>) -> Vec<std::string::String> {
    let mut all = vec![];
    disks.tell(|what| all.push(format!("{what}")));
    all
}

#[test]
fn a_card_that_takes_no_writes_has_no_pool() {
    for how in [0, 1, 2, 3] {
        let mut m = model();
        m.protected = how;
        let mut c = Client::ready(&mut m);
        let mut all = vec![];
        c.server.disks().found(|what| all.push(format!("{what}")));
        assert_eq!(all[0], "a card of 32 MiB at 50000 kHz at most over 4 line(s)");
        assert_eq!(all[1], "the card names no bus mode of 1.8 V (8003)");
        assert_eq!(all[2..].len(), (how != 0) as usize);
        assert!(all[2..].iter().all(|s| s.starts_with("nothing is written to the card")));
        c.walk(0, 3, &["3"]).unwrap();
        // With another mode the kernel would refuse the open itself, with EACCES, and nobody would hear why.
        assert_eq!(c.attr(3).unwrap().0, 0o100600);
        for access in [1, 2] {
            assert_eq!(c.lopen(3, access).map(|_| ()), if how == 0 { Ok(()) } else { Err(E_ROFS) });
            c.clunk(3).unwrap();
            c.walk(0, 3, &["3"]).unwrap();
        }
        c.lopen(3, 0).unwrap();
        assert_eq!(c.read(3, 0, 512).unwrap(), sector(POOL_AT.0));
    }
    // The same for a card that would take them, when the server is told to read alone.
    for read_only in [false, true] {
        let mut m = model();
        let mut c = Client::over(Server::new(OnCard::start(&mut m, HOST, read_only).unwrap()));
        c.walk(0, 3, &["3"]).unwrap();
        assert_eq!(c.attr(3).unwrap().0, 0o100600);
        assert_eq!(c.lopen(3, 2).map(|_| ()), if read_only { Err(E_ROFS) } else { Ok(()) });
    }
    // The clock is said as what it is at the most, in whole kHz.
    let (mut m, mut all) = (model(), vec![]);
    OnCard::start(&mut m, Input::between(99_997_560, 100_000_003), false).unwrap().found(|what| all.push(format!("{what}")));
    assert_eq!(all, ["a card of 32 MiB at 25001 kHz at most over 4 line(s)", "the card names no bus mode of 1.8 V (8003)"]);
    // And what it says when it is held back.
    let mut m = model();
    m.broken_line = true;
    let mut all = vec![];
    OnCard::new(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap().found(|what| all.push(format!("{what}")));
    assert_eq!(all, ["a card of 32 MiB at 25000 kHz at most over 1 line(s)", "the card names no bus mode of 1.8 V (8003)", "it is held back for what went wrong with it at its best: CMD17 failed, the controller's status is 0x00208000"]);
}

/// A card that is slow is told of, and not at each request.
#[test]
fn a_slow_card_is_told_of() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let none = [""; 0];
    let mut read = |ms: u64, blocks: u32| {
        c.card().block_ns = ms * 1_000_000;
        c.read(3, 0, blocks * 512).unwrap();
        told(c.server.disks())
    };
    assert_eq!(read(0, 200), none);
    assert_eq!(read(480, 4), none);
    assert_eq!(read(510, 4), ["a request took 2 s: to read 2048 bytes at 0 of the pool"]);
    assert_eq!(read(510, 4), none);
    assert_eq!(read(500, 7), none);
    assert_eq!(read(500, 9), ["a request took 4 s: to read 4608 bytes at 0 of the pool"]);
    assert_eq!(read(800, 30), ["a request took 24 s: to read 15360 bytes at 0 of the pool"]);
    assert_eq!(read(900, 30), none);
}

/// And the line says which it was: a machine that is slow at one place shows there.
#[test]
fn a_slow_request_is_named() {
    for (at, want) in ["to read 2048 bytes at 4096 of the system's disk", "to write 2048 bytes at 1024 of the pool", "to finish what was written"].iter().enumerate() {
        let mut m = model();
        let mut c = Client::open(&mut m);
        match at {
            0 => {
                c.card().block_ns = 510_000_000;
                c.read(2, 4096, 2048).unwrap();
            }
            1 => {
                c.card().block_ns = 510_000_000;
                c.write(3, 1024, &[7; 2048]).unwrap();
            }
            _ => {
                c.card().tidies(2_500_000_000);
                c.fsync(3).unwrap();
            }
        }
        assert_eq!(told(c.server.disks()), [format!("a request took 2 s: {want}")]);
    }
}

/// The client gets good bytes and no word of what it took, so the console gets it: at the first, and then when they are twice as many.
#[test]
fn what_had_to_be_repeated_is_told() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    let end = |c: &mut Client| {
        let mut said = std::string::String::new();
        c.server.disks().at_the_end(|what| said = format!("{what}"));
        said
    };
    assert_eq!(end(&mut c), "no request had to be repeated, at 50000 kHz at most over 4 line(s)");
    let line = |n: u32| format!("{n} request(s) had to be repeated or ended from here and were good then, the last one after this: CMD17 failed, the controller's status is 0x00018000");
    for (n, told_now) in [(1, true), (2, true), (3, false), (4, true), (5, false), (6, false), (7, false), (8, true)] {
        let at = c.card().commands + 1;
        c.card().plan = vec![(at, Fault::NoAnswer)];
        assert_eq!(c.read(3, 0, 512).unwrap(), sector(POOL_AT.0));
        assert_eq!(told(c.server.disks()), if told_now { vec![line(n)] } else { vec![] });
        c.read(3, 0, 512).unwrap();
        assert_eq!(told(c.server.disks()), [""; 0], "a good one after it");
        assert_eq!(end(&mut c), format!("NOT CLEAN, at 50000 kHz at most over 4 line(s); {}", line(n)));
    }
}

/// Whoever looks for one line looks for the last one. A card that runs on one line because the others are broken brings the
/// right bytes too, and without one repeated request.
#[test]
fn a_card_that_is_held_back_is_not_clean() {
    let mut m = model();
    m.broken_line = true;
    let mut c = Client::open(&mut m);
    let held = "NOT CLEAN, at 25000 kHz at most over 1 line(s); held back for this: CMD17 failed, the controller's status is 0x00208000";
    let end = |c: &mut Client| {
        let mut said = std::string::String::new();
        c.server.disks().at_the_end(|what| said = format!("{what}"));
        said
    };
    assert_eq!(c.read(3, 0, 512).unwrap(), sector(POOL_AT.0));
    assert_eq!(end(&mut c), held);
    let at = c.card().commands + 1;
    c.card().plan = vec![(at, Fault::NoAnswer)];
    c.read(3, 0, 512).unwrap();
    let both = end(&mut c);
    assert_eq!(both, format!("{held}; 1 request(s) had to be repeated or ended from here and were good then, the last one after this: CMD17 failed, the controller's status is 0x00018000"));
    assert!(!both.contains("no request had to be repeated"));
    let line = crate::boot::Text::line(format_args!("{both}"));
    assert!(line.as_str().ends_with("0x00018000\n"), "it fits");
}

/// A client that hears of an error and goes in order gets the last line too, and a card that failed is no clean one, though
/// nothing was good only with help.
#[test]
fn a_card_that_failed_is_not_clean() {
    use crate::boot::{last, End, Said};
    let end = |c: &mut Client| {
        let mut said = Said::new();
        let (pen, reader) = said.split();
        assert!(last(Ok(End::Closed), c.server.disks(), pen));
        std::string::String::from(reader.get(0).unwrap())
    };
    let mut m = model();
    let mut c = Client::open(&mut m);
    let at = c.card().commands;
    c.card().plan = vec![(at + 1, Fault::NoAnswer), (at + 3, Fault::NoAnswer), (at + 5, Fault::NoAnswer)];
    assert_eq!(c.read(3, 0, 512), Err(E_IO));
    let failed = "cardfs: NOT CLEAN, at 50000 kHz at most over 4 line(s); 1 request(s) failed for good, the last one with this: CMD17 failed, the controller's status is 0x00018000";
    assert_eq!(end(&mut c), format!("{failed}\n"));
    // One that was good at the second try, behind it: both are said.
    let at = c.card().commands + 1;
    c.card().plan = vec![(at, Fault::NoAnswer)];
    c.read(3, 0, 512).unwrap();
    assert_eq!(end(&mut c), format!("{failed}; 1 request(s) had to be repeated or ended from here and were good then, the last one after this: CMD17 failed, the controller's status is 0x00018000\n"));
    let at = c.card().commands + 1;
    c.card().plan = vec![(at, Fault::Deselected)];
    assert_eq!(c.read(3, 0, 512), Err(E_IO));
    assert!(end(&mut c).contains("; 2 request(s) failed for good, the last one with this: the card is gone; 1 request(s)"));
}

/// The longest that it can get: each number at its end, and the longest sentence of the driver in each place.
#[test]
fn the_last_line_has_room_for_all_of_it() {
    use crate::{boot::Text, card::Whole};
    let long = sdhci::Error::Controller("the controller's CMD12 did not get to the card, which went on sending");
    let all = Whole { pace: (u32::MAX, 4), held_back: Some(long), failed: Some((u32::MAX, long)), repeated: Some((u32::MAX, long)) };
    let line = Text::line(format_args!("the pool's file is closed: {all}"));
    assert_eq!(line.as_str(), format!("cardfs: the pool's file is closed: {all}\n"));
}

/// The end of the program, by why there is nobody any more.
#[test]
fn the_last_line_is_there_whatever_ended_it() {
    use crate::boot::{behind, last, End, Said, SENTENCES};
    const CARD: &str = "cardfs: no request had to be repeated, at 50000 kHz at most over 4 line(s)\n";
    for full in [false, true] {
        for (served, good, fault, want) in [
            (Ok(End::Closed), true, None, CARD),
            (Ok(End::Gone), false, None, CARD),
            (Ok(End::Broken("a reason")), false, Some("cardfs: a reason; both disks are gone until the machine starts again\n"), CARD),
            (Err(-4), false, None, "cardfs: nobody can be waited for: -4\n"),
        ] {
            let mut m = model();
            let mut c = Client::open(&mut m);
            let mut said = Said::new();
            let (mut pen, reader) = said.split();
            let mut told = 0;
            if full {
                // Every place is used: the sentences, and the one for the pool's end.
                while pen.leave(format_args!("one more")) {}
                c.server.disks().let_go();
                assert!(behind(c.server.disks(), &mut pen));
                told = SENTENCES + 1;
            }
            assert_eq!(last(served, c.server.disks(), pen), good);
            let lines: Vec<_> = (told..).map_while(|i| reader.get(i)).collect();
            assert_eq!(lines, fault.into_iter().chain([want]).collect::<Vec<_>>(), "{full}");
        }
    }
}

/// A machine that runs from the card never lets the system's disk go. What the card took is told when the pool is let go, behind the
/// last write, by whoever could write it, once, and however much was told before.
#[test]
fn the_pools_end_is_told() {
    use crate::boot::{behind, Said, SENTENCES};
    const CLEAN: &str = "cardfs: the pool's file is closed: no request had to be repeated, at 50000 kHz at most over 4 line(s)\n";
    for full in [false, true] {
        let mut m = model();
        let mut c = Client::open(&mut m);
        let mut said = Said::new();
        let (mut pen, reader) = said.split();
        for i in 0..if full { SENTENCES } else { 0 } {
            assert!(pen.leave(format_args!("number {i}")));
        }
        let at = if full { SENTENCES } else { 0 };
        c.write(3, 0, &[1; 1024]).unwrap();
        c.fsync(3).unwrap();
        c.walk(0, 9, &["3"]).unwrap();
        c.clunk(9).unwrap();
        c.clunk(2).unwrap();
        assert!(!behind(c.server.disks(), &mut pen), "a walk to it, and the system's own file");
        c.clunk(3).unwrap();
        assert!(behind(c.server.disks(), &mut pen));
        assert_eq!((reader.get(at), reader.get(at + 1)), (Some(CLEAN), None));
        for access in [0, 2] {
            c.walk(0, 3, &["3"]).unwrap();
            c.lopen(3, access).unwrap();
            c.clunk(3).unwrap();
            assert!(!behind(c.server.disks(), &mut pen), "it is told once");
        }
        pen.end(format_args!("the end"));
        assert_eq!((reader.get(at + 1), reader.get(at + 2)), (Some("cardfs: the end\n"), None));
    }
    // Whoever only reads it says nothing of it, a removal lets go as well, and what went wrong on the way is in the one line.
    let mut m = model();
    let mut c = Client::ready(&mut m);
    let mut said = Said::new();
    let (mut pen, reader) = said.split();
    c.walk(0, 3, &["3"]).unwrap();
    c.lopen(3, 0).unwrap();
    c.clunk(3).unwrap();
    assert!(!behind(c.server.disks(), &mut pen));
    c.walk(0, 3, &["3"]).unwrap();
    c.lopen(3, 1).unwrap();
    let at = c.card().commands + 1;
    c.card().plan = vec![(at, Fault::Says(1 << 19))];
    assert_eq!(c.write(3, 4096, &[1; 1024]), Err(E_IO));
    assert!(behind(c.server.disks(), &mut pen));
    assert!(matches!(c.ask(TREMOVE, &[&3u32.to_le_bytes()]), Err(E_PERM)));
    assert!(behind(c.server.disks(), &mut pen));
    let why = "the card answers CMD25 with an error, 0x00080900";
    assert_eq!(reader.get(0), Some(&format!("cardfs: {why}\n")[..]));
    assert_eq!(reader.get(1), Some(&format!("cardfs: the pool's file is closed: NOT CLEAN, at 50000 kHz at most over 4 line(s); 1 request(s) failed for good, the last one with this: {why}\n")[..]));
    // A new session lets go of all that the old one had.
    let mut m = model();
    let mut c = Client::ready(&mut m);
    let mut said = Said::new();
    let (mut pen, reader) = said.split();
    c.walk(0, 2, &["2"]).unwrap();
    c.lopen(2, 0).unwrap();
    c.version(8192, "9P2000.L");
    assert!(!behind(c.server.disks(), &mut pen), "it had the system's file alone");
    c.attach(0).unwrap();
    c.walk(0, 3, &["3"]).unwrap();
    c.lopen(3, 2).unwrap();
    assert!(!behind(c.server.disks(), &mut pen));
    c.version(8192, "9P2000.L");
    assert!(behind(c.server.disks(), &mut pen));
    assert_eq!((reader.get(0), reader.get(1)), (Some(CLEAN), None));
}

#[test]
fn a_write_that_is_lost_is_told_for_good() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    c.write(3, 0, &[1; 1024]).unwrap();
    c.fsync(3).unwrap();
    let n = c.card().commands;
    c.card().plan = vec![(n + 1, Fault::Says(1 << 19))];
    assert_eq!(c.write(3, 4096, &[1; 1024]), Err(E_IO));
    assert_eq!(told(c.server.disks()), ["the card answers CMD25 with an error, 0x00080900"]);
    assert_eq!(told(c.server.disks()), [""; 0], "it is said once");
    c.write(3, 4096, &[1; 1024]).unwrap();
    for _ in 0..3 {
        assert_eq!(c.fsync(3), Err(E_IO));
    }
    assert_eq!(c.read(3, 4096, 1024), Ok(vec![1; 1024]));
}

#[test]
fn a_card_that_is_gone_is_an_error_for_good() {
    let mut m = model();
    let mut c = Client::open(&mut m);
    c.write(3, 0, &[1; 1024]).unwrap();
    c.card().present = false;
    for _ in 0..3 {
        assert_eq!(c.read(2, 0, 512), Err(E_IO));
        assert_eq!(c.write(3, 0, &[2; 512]), Err(E_IO));
        assert_eq!(c.fsync(3), Err(E_IO));
        c.card().present = true;
    }
    assert_eq!(c.attr(3).unwrap().3, POOL_AT.1 * 512);
}

#[test]
fn a_card_without_our_table_has_no_disks() {
    let mut m = model();
    m.data.insert(0, [0; 512]);
    let card = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap();
    assert_eq!(OnCard::new(card).err(), Some(NoDisks::Table(TableError::NoTable)));
}

#[test]
fn the_pool_clock_is_one_whole_word_and_needs_the_notice() {
    use crate::boot::{told, Told};
    let clock = "emmc2-pool-hz=71000000-140000000-800000000";
    let args = [Some(clock), Some("emmc2-io-mv=3300"), Some("notice=3")];
    let input = Input { least: 71_000_000, most: 140_000_000, never_above: 800_000_000 };
    assert_eq!(told(&args), Ok(Told { input, read_only: false, notice: true }));
    assert!(told(&args[..2]).is_err());
    assert!(told(&[args[0], args[1], Some("read-only")]).is_err());
    assert!(told(&[args[0], Some("emmc2-io-mv=1800"), args[2]]).is_err());
    assert!(told(&[args[1], args[0], args[2]]).is_err());
    assert!(told(&[args[0], args[1], args[2], args[2]]).is_err());
    for i in 0..clock.len() {
        assert!(told(&[Some(&clock[..i]), args[1], args[2]]).is_err());
        let mut bad = clock.as_bytes().to_vec();
        bad[i] ^= 1;
        assert!(told(&[core::str::from_utf8(&bad).ok(), args[1], args[2]]).is_err());
    }
}

#[test]
fn it_is_told_the_rate_and_the_voltage() {
    use crate::boot::Told;
    let told = |words: &[&str]| crate::boot::told(&words.iter().map(|w| Some(*w)).collect::<Vec<_>>());
    let volts = "emmc2-io-mv=3300";
    for (rate, least, most) in [("emmc2-hz=200000-200000", 200_000, 200_000), ("emmc2-hz=71000000-140000000", 71_000_000, 140_000_000), ("emmc2-hz=100000000-100000001", 100_000_000, 100_000_001),
        ("emmc2-hz=1-4294967295", 1, u32::MAX)]
    {
        let input = Input::between(least, most);
        assert_eq!(told(&[rate, volts, "read-only"]), Ok(Told { input, read_only: true, notice: false }));
        // Who writes has a clock that is one rate, or the word with the ceiling: the pool's arguments of before that word are none any more (round 67, F3).
        let writes = |notice| if least == most { Ok(Told { input, read_only: false, notice }) } else { Err("a clock that is only known to lie between two rates is for reading alone: who writes needs the word with its ceiling") };
        assert_eq!(told(&[rate, volts]), writes(false));
        assert_eq!(told(&[rate, volts, "notice=3"]), writes(true));
    }
    for rate in ["", "emmc2-hz=", "emmc2-hz=-", "emmc2-hz=200000", "emmc2-hz=200000-", "emmc2-hz=-200000", "emmc2-hz=0-200000", "emmc2-hz=0200000-300000", "emmc2-hz=200000-0300000", "emmc2-hz=+200000-300000",
        "emmc2-hz=200000-+300000", "emmc2-hz= 200000-300000", "emmc2-hz=200000-300000 ", "emmc2-hz=200000--300000", "emmc2-hz=200000-300000-", "emmc2-hz=200000-300000-400000", "emmc2-hz=200_000-300_000",
        "emmc2-hz=200000-4294967296", "emmc2-hz=4295167296-4295167297", "emmc2-hz=200000-18446744073709751616", "emmc2-hz=0x30d400-0x30d401", "emmc2-hz=emmc2-hz=200000-300000", "EMMC2-HZ=200000-300000", "200000-300000", volts]
    {
        // As one that only reads: two different rates are refused to a writer, whatever else is wrong with them.
        assert_eq!(told(&[rate, volts, "read-only"]), Err("the rate of the controller's clock is not one"), "{rate}");
        assert!(told(&[rate, volts]).is_err() && told(&[rate, volts, "notice=3"]).is_err(), "{rate}");
    }
    let rate = "emmc2-hz=100000000-100000000";
    for word in ["", "read-write", "read-only ", "Read-only", "notice", "notice=", "notice=4", "notice=3 ", "notice=03", "notice=3,4", volts, rate] {
        assert!(told(&[rate, volts, word]).is_err(), "{word}");
    }
    for v in ["", "emmc2-io-mv=1800", "emmc2-io-mv=3300 ", "emmc2-io-mv=03300", "emmc2-io-mv=", "3300", rate] {
        assert!(told(&[rate, v]).is_err(), "{v}");
    }
    assert!(told(&[]).is_err() && told(&[rate]).is_err() && told(&[volts]).is_err() && told(&[volts, rate]).is_err() && told(&[rate, volts, "read-only", "read-only"]).is_err());
    // Nobody is told of a comparison, so the two do not go together.
    assert!(told(&[rate, volts, "read-only", "notice=3"]).is_err() && told(&[rate, volts, "notice=3", "read-only"]).is_err());
    // A word that is no text.
    assert!([[Some(rate), None], [None, Some(volts)]].iter().all(|w| crate::boot::told(w).is_err()) && crate::boot::told(&[Some(rate), Some(volts), None]).is_err());
}

/// A line that brings the client's bytes, and takes the answers, a few at a time.
struct Pieces<'a> {
    brings: &'a [u8],
    piece: usize,
    takes: usize,
    got: Vec<u8>,
    /// Reading fails once everything is read.
    breaks: bool,
}

impl crate::boot::Line for Pieces<'_> {
    fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
        assert!(!buf.is_empty());
        if self.brings.is_empty() && self.breaks {
            return Err(());
        }
        let n = self.piece.min(buf.len()).min(self.brings.len());
        buf[..n].copy_from_slice(&self.brings[..n]);
        self.brings = &self.brings[n..];
        Ok(n)
    }
    fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
        let n = self.takes.min(buf.len());
        self.got.extend(&buf[..n]);
        Ok(n)
    }
    fn says(&mut self) -> i16 {
        0
    }
}

fn run(m: &mut Model, line: &mut Pieces) -> (crate::boot::End, usize) {
    let mut server = Server::new(OnCard::new(Card::start(m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap());
    let (mut asked, mut answer) = (vec![0; MOST].into_boxed_slice(), vec![0; MOST].into_boxed_slice());
    let mut told = 0;
    let end = crate::boot::talk(&mut server, line, (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |d| d.tell(|_| told += 1));
    (end, told)
}

/// However the bytes come and go, the answers are the same, in the order of the questions.
#[test]
fn the_bytes_come_in_any_pieces() {
    use crate::boot::End;
    let fid = |n: u32| n.to_le_bytes();
    let long = vec![0x5a; 31 * 4096];
    let talk = [
        message(P9_TVERSION, 0xffff, &[&u32::MAX.to_le_bytes(), &text("9P2000.L")]),
        message(P9_TATTACH, 1, &[&fid(0), &P9_NOFID.to_le_bytes(), &text("system"), &text(""), &fid(0)]),
        message(P9_TWALK, 2, &[&fid(0), &fid(3), &1u16.to_le_bytes(), &text("3")]),
        message(P9_TLOPEN, 3, &[&fid(3), &fid(2)]),
        message(P9_TWRITE, 4, &[&fid(3), &512u64.to_le_bytes(), &(long.len() as u32).to_le_bytes(), &long]),
        message(P9_TREAD, 5, &[&fid(3), &0u64.to_le_bytes(), &1024u32.to_le_bytes()]),
        message(P9_TWALK, 6, &[&fid(0), &fid(9), &1u16.to_le_bytes(), &text("1")]),
        message(P9_TFSYNC, 7, &[&fid(3), &fid(0)]),
        message(P9_TCLUNK, 8, &[&fid(3)]),
    ];
    let all = talk.concat();
    assert_eq!(talk[4].len(), MOST);
    let mut whole: Option<Vec<u8>> = None;
    for (piece, takes) in [(usize::MAX, usize::MAX), (1, usize::MAX), (3, 1), (7, 5), (4096, 100), (MOST - 1, 7), (MOST, MOST - 1), (65_537, 3)] {
        let mut m = model();
        let mut line = Pieces { brings: &all, piece, takes, got: vec![], breaks: false };
        assert_eq!(run(&mut m, &mut line), (End::Closed, 0), "{piece} {takes}");
        let (mut at, mut tags) = (0, vec![]);
        while at < line.got.len() {
            tags.push((line.got[at + 4], u16::from_le_bytes([line.got[at + 5], line.got[at + 6]])));
            at += u32::from_le_bytes(line.got[at..at + 4].try_into().unwrap()) as usize;
        }
        assert_eq!(tags, [(P9_TVERSION + 1, 0xffff), (P9_TATTACH + 1, 1), (P9_TWALK + 1, 2), (P9_TLOPEN + 1, 3), (P9_TWRITE + 1, 4), (P9_TREAD + 1, 5), (P9_RLERROR, 6), (P9_TFSYNC + 1, 7), (P9_TCLUNK + 1, 8)]);
        assert_eq!(*whole.get_or_insert_with(|| line.got.clone()), line.got, "{piece} {takes}");
        assert!(m.data[&POOL_AT.0] == sector(POOL_AT.0) && m.data[&(POOL_AT.0 + 1)] == [0x5a; 512]);
    }
    let end = |bytes: &[u8], takes: usize, breaks: bool| run(&mut model(), &mut Pieces { brings: bytes, piece: 100, takes, got: vec![], breaks }).0;
    assert_eq!(end(&[], 9, false), End::Closed);
    assert_eq!(end(&all[..all.len() - 1], 9, false), End::Broken("the client went in the middle of a message"));
    assert_eq!(end(&all, 9, true), End::Broken("the client cannot be read"));
    assert_eq!(end(&all, 0, false), End::Broken("the client does not take its answer"));
    assert_eq!(end(&[&talk[0][..], &[0; 9]].concat(), 9, false), End::Broken("a message of a length that there is not"));
    assert_eq!(end(&talk[1], 9, false), End::Broken("a request before the version"));
}

/// The first start on the real board that read its card ended here: the kernel closes the files and the line and waits for no Rclunk.
#[test]
fn a_line_that_closes_behind_the_clunks_is_an_orderly_end() {
    use crate::boot::{End, Line, DOWN, UNREAD};
    /// Takes so many whole answers, and then none. What was sent before still comes, `piece` bytes at a time. The last is what a poll says from then on.
    struct Closes<'a>(Pieces<'a>, usize, bool, i16);
    impl Line for Closes<'_> {
        fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
            self.0.read(buf)
        }
        fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
            match self.1 {
                0 if self.2 => Err(()),
                0 => Ok(0),
                _ => {
                    self.1 -= 1;
                    self.0.write(buf)
                }
            }
        }
        fn says(&mut self) -> i16 {
            if self.1 == 0 { self.3 } else { 0 }
        }
    }
    let fid = |n: u32| n.to_le_bytes();
    let clunk = |tag: u16, n: u32| message(P9_TCLUNK, tag, &[&fid(n)]);
    let write = message(P9_TWRITE, 9, &[&fid(3), &0u64.to_le_bytes(), &512u32.to_le_bytes(), &[0x5a; 512]]);
    let begun = [
        message(P9_TVERSION, 0xffff, &[&8192u32.to_le_bytes(), &text("9P2000.L")]),
        message(P9_TATTACH, 1, &[&fid(0), &P9_NOFID.to_le_bytes(), &text("system"), &text(""), &fid(0)]),
        message(P9_TWALK, 2, &[&fid(0), &fid(3), &1u16.to_le_bytes(), &text("3")]),
        message(P9_TLOPEN, 3, &[&fid(3), &fid(2)]),
        message(P9_TREAD, 4, &[&fid(3), &0u64.to_le_bytes(), &512u32.to_le_bytes()]),
    ];
    let unheard = || End::Broken("the client does not take its answer");
    let left = || End::Broken("the client went and left a file open");
    // What follows the read, how many answers are taken in all, how it ends, and whether the write was done.
    let cases = [
        (vec![clunk(5, 3), clunk(6, 0)], 7, End::Closed, false),
        (vec![clunk(5, 3), clunk(6, 0)], 6, End::Closed, false),
        (vec![clunk(5, 3), clunk(6, 0)], 5, End::Closed, false),
        (vec![clunk(5, 3), clunk(6, 0)], 4, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 0)], 3, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 0)], 2, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 0)], 1, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 0)], 0, unheard(), false),
        (vec![], 4, unheard(), false),
        // Whoever goes in order lets go of its files first, heard or not.
        (vec![], 5, left(), false),
        (vec![clunk(5, 0)], 6, left(), false),
        (vec![clunk(5, 0)], 5, left(), false),
        // A clunk that was refused is an answer that has to go out. Whether somebody hears what went out, nobody knows.
        (vec![clunk(5, 7)], 5, unheard(), false),
        (vec![clunk(5, 0), clunk(6, 7)], 5, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 7)], 6, unheard(), false),
        (vec![clunk(5, 3), clunk(6, 7)], 7, End::Closed, false),
        // So is one with a byte more than the kernel's.
        (vec![message(P9_TCLUNK, 5, &[&fid(3), &[0]])], 5, unheard(), false),
        (vec![clunk(5, 0), message(P9_TCLUNK, 6, &[&fid(3), &[0]])], 5, unheard(), false),
        // Whoever has closed its line has nothing more to ask for.
        (vec![clunk(5, 0), write.clone()], 5, unheard(), false),
        (vec![write.clone(), clunk(6, 3)], 5, unheard(), true),
        (vec![clunk(5, 0), write[..write.len() - 1].to_vec()], 5, End::Broken("the client went in the middle of a message"), false),
    ];
    for (n, (behind, takes, wanted, written)) in cases.iter().enumerate() {
        let all = [begun.concat(), behind.concat()].concat();
        for (piece, says) in [(usize::MAX, true), (usize::MAX, false), (5, true), (11, false)] {
            let mut m = model();
            let before = m.data.get(&POOL_AT.0).copied();
            let end = {
                let mut server = Server::new(OnCard::new(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap());
                let (mut asked, mut answer) = (vec![0; MOST].into_boxed_slice(), vec![0; MOST].into_boxed_slice());
                let mut line = Closes(Pieces { brings: &all, piece, takes: usize::MAX, got: vec![], breaks: false }, *takes, says, DOWN);
                crate::boot::talk(&mut server, &mut line, (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |_| ())
            };
            assert_eq!(end, *wanted, "case {n}, {piece}");
            assert_eq!(m.data.get(&POOL_AT.0).copied() != before, *written, "case {n}, {piece}");
        }
    }
    // A line that takes nothing and is not known to be down. A poll has a bit each for something to read, room, an error, a hang-up and no line at all.
    let all = [begun.concat(), clunk(5, 3)].concat();
    for says in 0..0x40 {
        let mut m = model();
        let mut server = Server::new(OnCard::new(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap());
        let (mut asked, mut answer) = (vec![0; MOST].into_boxed_slice(), vec![0; MOST].into_boxed_slice());
        let mut line = Closes(Pieces { brings: &all, piece: 100, takes: usize::MAX, got: vec![], breaks: false }, 5, true, says);
        let end = crate::boot::talk(&mut server, &mut line, (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |_| ());
        assert_eq!(end, if says == DOWN || says == DOWN | UNREAD { End::Closed } else { unheard() }, "{says:#x}");
    }
}

/// Both files are open, their two Tclunks come in any two pieces, and the line closes behind any number of bytes of the
/// two answers. Nothing is sent behind that, and that the pool was let go is seen all the same.
#[test]
fn the_two_clunks_at_each_byte_of_the_close() {
    use crate::boot::{talk, End, Line, DOWN};
    struct Cut<'a> {
        input: &'a [u8],
        first: usize,
        left: usize,
        output: Vec<u8>,
        failed: bool,
        polls: u32,
    }
    impl Line for Cut<'_> {
        fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
            let n = self.input.len().min(buf.len()).min(self.first);
            self.first = usize::MAX;
            buf[..n].copy_from_slice(&self.input[..n]);
            self.input = &self.input[n..];
            Ok(n)
        }
        fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
            assert!(!self.failed, "a second send after hangup");
            if self.left == 0 {
                self.failed = true;
                return Err(());
            }
            let n = self.left.min(buf.len());
            self.left -= n;
            self.output.extend_from_slice(&buf[..n]);
            Ok(n)
        }
        fn says(&mut self) -> i16 {
            self.polls += 1;
            if self.failed { DOWN } else { 0 }
        }
    }
    let input = [message(P9_TCLUNK, 71, &[&2u32.to_le_bytes()]), message(P9_TCLUNK, 72, &[&3u32.to_le_bytes()])].concat();
    let reply = [message(P9_RCLUNK, 71, &[]), message(P9_RCLUNK, 72, &[])].concat();
    let (mut asked, mut answer) = (vec![0; MOST], vec![0; MOST]);
    for split in 1..=input.len() {
        for keep in 0..=reply.len() {
            let mut m = Model::new(SECTORS);
            m.data.insert(0, table());
            let mut c = Client::open(&mut m);
            let mut wire = Cut { input: &input, first: split, left: keep, output: vec![], failed: false, polls: 0 };
            let mut observed = vec![];
            let end = talk(&mut c.server, &mut wire, (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |d| {
                let mut released = false;
                d.without_the_pool(|_| released = true);
                observed.push(released);
            });
            assert_eq!(end, End::Closed, "split {split} keep {keep}");
            assert!(wire.input.is_empty());
            assert_eq!(wire.output.as_slice(), &reply[..keep]);
            assert_eq!(wire.polls, u32::from(keep < reply.len()));
            assert_eq!(observed, [false, true], "split {split} keep {keep}");
            assert!(c.server.fid(2).is_err() && c.server.fid(3).is_err());
        }
    }
}

/// Neither disk comes back after that, so it does not go on as if they could: the answer, why, the last line, and the end.
#[test]
fn a_card_that_is_gone_ends_the_server() {
    use crate::boot::{behind, last, talk, Said};
    let fid = |n: u32| n.to_le_bytes();
    let read = message(P9_TREAD, 4, &[&fid(2), &0u64.to_le_bytes(), &512u32.to_le_bytes()]);
    let start = [
        message(P9_TVERSION, 0xffff, &[&8192u32.to_le_bytes(), &text("9P2000.L")]),
        message(P9_TATTACH, 1, &[&fid(0), &P9_NOFID.to_le_bytes(), &text("system"), &text(""), &fid(0)]),
        message(P9_TWALK, 2, &[&fid(0), &fid(2), &1u16.to_le_bytes(), &text("2")]),
        message(P9_TLOPEN, 3, &[&fid(2), &fid(0)]),
    ]
    .concat();
    let clunk = message(P9_TCLUNK, 5, &[&fid(2)]);
    let run = |gone: bool, last_of_all: &[u8], piece: usize| {
        let mut m = model();
        let all = [&start[..], &read, &read, &read, last_of_all].concat();
        let mut line = Pieces { brings: &all, piece, takes: usize::MAX, got: vec![], breaks: false };
        let mut disks = OnCard::new(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap();
        disks.card().regs().present = !gone;
        let mut server = Server::new(disks);
        let (mut asked, mut answer) = (vec![0; MOST].into_boxed_slice(), vec![0; MOST].into_boxed_slice());
        let mut said = Said::new();
        let (mut pen, reader) = said.split();
        let end = talk(&mut server, &mut line, (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |d| {
            behind(d, &mut pen);
        });
        let good = last(Ok(end), server.disks(), pen);
        let lines: Vec<_> = (0..).map_while(|i| reader.get(i)).map(std::string::String::from).collect();
        let mut kinds = vec![];
        let mut at = 0;
        while at < line.got.len() {
            kinds.push(line.got[at + 4]);
            at += u32::from_le_bytes(line.got[at..at + 4].try_into().unwrap()) as usize;
        }
        (good, lines, kinds)
    };
    let begun = [P9_TVERSION + 1, P9_TATTACH + 1, P9_TWALK + 1, P9_TLOPEN + 1];
    for piece in [usize::MAX, 9] {
        let (good, lines, kinds) = run(true, &clunk, piece);
        assert!(!good, "the Warden and whoever asks hear of it");
        assert_eq!(lines, ["cardfs: the card is gone\n", "cardfs: NOT CLEAN, at 50000 kHz at most over 4 line(s); 1 request(s) failed for good, the last one with this: the card is gone\n"]);
        assert_eq!(kinds, [&begun[..], &[P9_RLERROR]].concat(), "the one who asked has an answer, and nobody else gets one");
        let (good, lines, kinds) = run(false, &clunk, piece);
        assert_eq!((good, lines.len()), (true, 1));
        assert_eq!(kinds, [&begun[..], &[P9_TREAD + 1; 3], &[P9_TCLUNK + 1]].concat());
        // One that goes with its file open, also one that only reads, has not ended in order.
        let (good, lines, _) = run(false, &[], piece);
        assert!(!good);
        assert_eq!(lines, ["cardfs: the client went and left a file open; both disks are gone until the machine starts again\n", "cardfs: no request had to be repeated, at 50000 kHz at most over 4 line(s)\n"]);
    }
    // It says so of itself, whoever serves it: a card that fails one request is still there.
    let mut m = model();
    let mut c = Client::open(&mut m);
    let at = c.card().commands;
    c.card().plan = vec![(at + 1, Fault::NoAnswer), (at + 3, Fault::NoAnswer), (at + 5, Fault::NoAnswer)];
    assert_eq!(c.read(3, 0, 512), Err(E_IO));
    assert!(!c.server.disks().gone());
    c.card().present = false;
    assert_eq!(c.read(3, 0, 512), Err(E_IO));
    assert!(c.server.disks().gone());
}

/// What goes wrong on the card is told once for each request that it spoils.
#[test]
fn what_went_wrong_is_told() {
    let fid = |n: u32| n.to_le_bytes();
    let all = [
        message(P9_TVERSION, 0xffff, &[&8192u32.to_le_bytes(), &text("9P2000.L")]),
        message(P9_TATTACH, 1, &[&fid(0), &P9_NOFID.to_le_bytes(), &text("system"), &text(""), &fid(0)]),
        message(P9_TWALK, 2, &[&fid(0), &fid(2), &1u16.to_le_bytes(), &text("2")]),
        message(P9_TLOPEN, 3, &[&fid(2), &fid(0)]),
        message(P9_TREAD, 4, &[&fid(2), &0u64.to_le_bytes(), &512u32.to_le_bytes()]),
        message(P9_TREAD, 5, &[&fid(2), &0u64.to_le_bytes(), &512u32.to_le_bytes()]),
    ];
    let mut told = |messages: &[Vec<u8>], plan: Vec<(usize, Fault)>| {
        let (mut m, all) = (model(), [messages.concat(), message(P9_TCLUNK, 6, &[&fid(2)])].concat());
        m.plan = plan;
        let mut line = Pieces { brings: &all, piece: usize::MAX, takes: usize::MAX, got: vec![], breaks: false };
        let (end, told) = run(&mut m, &mut line);
        assert_eq!(end, crate::boot::End::Closed);
        (told, m.commands)
    };
    let (none, before) = told(&all[..4], vec![]);
    assert_eq!((none, told(&all, vec![]).0), (0, 0));
    // Three tries for each of the two, and the card is there behind each of them.
    assert_eq!(told(&all, (0..6).map(|i| (before + 1 + 2 * i, Fault::NoAnswer)).collect()).0, 2);
    let sentences = [
        (NoDisks::Card(Error::NoCard), "no card answers"),
        (NoDisks::Card(Error::ReadOnly), "a write to what can only be read"),
        (NoDisks::Card(Error::Command { index: 25, status: 1 }), "CMD25 did not end in time"),
        (NoDisks::Card(Error::Command { index: 17, status: 0x20_8000 }), "CMD17 failed, the controller's status is 0x00208000"),
        (NoDisks::Card(Error::Card { index: 25, answer: 1 << 19 }), "the card answers CMD25 with an error, 0x00080000"),
        (NoDisks::Table(TableError::Type { entry: 2, found: 0x83 }), "partition 2 has the type 0x83, which is not the one for its place"),
    ];
    for (e, s) in sentences {
        assert_eq!(format!("{e}"), s);
    }
}

/// Whoever waits for an answer does not wait for the console too.
#[test]
fn an_answer_is_out_before_a_word_about_it() {
    use std::cell::RefCell;
    struct Order<'a>(&'a [u8], &'a RefCell<Vec<&'static str>>);
    impl crate::boot::Line for Order<'_> {
        fn read(&mut self, buf: &mut [u8]) -> Result<usize, ()> {
            let n = buf.len().min(self.0.len());
            buf[..n].copy_from_slice(&self.0[..n]);
            self.0 = &self.0[n..];
            Ok(n)
        }
        fn write(&mut self, buf: &[u8]) -> Result<usize, ()> {
            self.1.borrow_mut().push("some of it");
            Ok(buf.len().min(16))
        }
        fn says(&mut self) -> i16 {
            0
        }
    }
    let all = [message(P9_TVERSION, 0xffff, &[&u32::MAX.to_le_bytes(), &text("9P2000.L")]), message(P9_TCLUNK, 8, &[&9u32.to_le_bytes()])].concat();
    let (mut m, order) = (model(), RefCell::new(vec![]));
    let mut server = Server::new(OnCard::new(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).unwrap()).unwrap());
    let (mut asked, mut answer) = (vec![0; MOST].into_boxed_slice(), vec![0; MOST].into_boxed_slice());
    let _ = crate::boot::talk(&mut server, &mut Order(&all, &order), (&mut asked[..]).try_into().unwrap(), (&mut answer[..]).try_into().unwrap(), |_| order.borrow_mut().push("a word"));
    // An Rversion of 21 bytes and an Rlerror of 11.
    assert_eq!(*order.borrow(), ["some of it", "some of it", "a word", "some of it", "a word"]);
}

#[test]
fn every_sentence_has_its_place() {
    use crate::boot::{Said, Text, SENTENCES};
    let mut said = Said::new();
    let (mut pen, reader) = said.split();
    assert_eq!(reader.get(0), None);
    for i in 0..SENTENCES {
        assert!(pen.leave(format_args!("number {i}")));
        let more = if i == SENTENCES - 1 { " (no more of these are told)" } else { "" };
        assert_eq!(reader.get(i), Some(&format!("cardfs: number {i}{more}\n")[..]));
        assert_eq!(reader.get(i + 1), None);
    }
    assert!(!pen.leave(format_args!("one too many")));
    assert_eq!(reader.get(SENTENCES), None);
    pen.end(format_args!("the end"));
    assert_eq!((reader.get(0), reader.get(SENTENCES), reader.get(SENTENCES + 1)), (Some("cardfs: number 0\n"), Some("cardfs: the end\n"), None));
    // The end alone, and a line that is too long: it is cut, and is still a line.
    let mut said = Said::new();
    let (pen, reader) = said.split();
    pen.end(format_args!("{}\u{e4}", "x".repeat(600)));
    let line = reader.get(0).unwrap();
    assert!(line.len() == 512 && line.starts_with("cardfs: xxx") && line.ends_with("x\n"));
    assert_eq!(Text::line(format_args!("gr\u{fc}n")).as_str(), "cardfs: grn\n");
}

/// The other thread sees each sentence whole or not at all.
#[test]
fn a_sentence_is_counted_when_it_is_written() {
    use crate::boot::{Said, SENTENCES};
    for round in 0..2000 {
        let mut said = Said::new();
        let (mut pen, reader) = said.split();
        std::thread::scope(|s| {
            s.spawn(move || {
                for i in 0..SENTENCES - 1 {
                    pen.leave(format_args!("{round} {i} {}", "x".repeat(200)));
                }
            });
            for i in 0..SENTENCES - 1 {
                let line = loop {
                    match reader.get(i) {
                        Some(line) => break line,
                        None => std::hint::spin_loop(),
                    }
                };
                assert_eq!(line, format!("cardfs: {round} {i} {}\n", "x".repeat(200)));
            }
        });
    }
}
