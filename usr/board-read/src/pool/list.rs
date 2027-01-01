//! docs/BOARD-POOL-LIST.md, sections 1 to 6: the bytes, the steps, their calls, and the pool behind each of them. Written from that text,
//! which is frozen. The Mac's judge and Astra's comparison have the same from code of their own.

use alloc::collections::BTreeMap;
use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec::Vec;

use crate::mix;

/// The most that one call writes.
pub const CHUNK: u64 = 65536;
/// The user and the group of everything.
pub const WHO: u32 = 4_294_967_294;
/// So many steps at the end of each start have no sync.
const UNSYNCED: usize = 3;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Step {
    Dir(&'static str),
    File(&'static str, u64),
    More(&'static str, u64),
    Over(&'static str, u64, u64),
    Size(&'static str, u64),
    Move(&'static str, &'static str),
    Drop(&'static str),
    Rmdir(&'static str),
    Many(&'static str, u64, u64),
}
use Step::{Dir, Drop, File, Many, More, Move, Over, Rmdir, Size};

macro_rules! letters {
    () => {
        "abcdefghijklmnopqrstuvwxyz"
    };
}
/// Nine times all letters and sixteen more.
const LONG: &str = concat!("/one/long-", letters!(), letters!(), letters!(), letters!(), letters!(), letters!(), letters!(), letters!(), letters!(), "abcdefghijklmnop");

const ONE: [Step; 56] = [
    Dir("/one"),
    File("/one/len-0", 0),
    File("/one/len-1", 1),
    File("/one/len-511", 511),
    File("/one/len-512", 512),
    File("/one/len-513", 513),
    File("/one/len-4095", 4095),
    File("/one/len-4096", 4096),
    File("/one/len-4097", 4097),
    File("/one/len-65535", 65535),
    File("/one/len-65536", 65536),
    File("/one/len-65537", 65537),
    File("/one/len-131071", 131_071),
    File("/one/len-131072", 131_072),
    File("/one/len-131073", 131_073),
    File("/one/len-1048575", 1_048_575),
    File("/one/len-1048576", 1_048_576),
    File("/one/len-1048577", 1_048_577),
    File("/one/big", 8_388_608),
    Dir("/one/a"),
    Dir("/one/a/b"),
    Dir("/one/a/b/c"),
    Dir("/one/a/b/c/d"),
    File("/one/a/b/c/d/deep", 10_000),
    File(LONG, 3000),
    Dir("/one/many"),
    Many("/one/many", 0, 49),
    Many("/one/many", 50, 99),
    Many("/one/many", 100, 149),
    Many("/one/many", 150, 199),
    Dir("/one/change"),
    File("/one/change/append", 70_000),
    More("/one/change/append", 200_001),
    File("/one/change/middle", 300_000),
    Over("/one/change/middle", 100_001, 66_000),
    File("/one/change/size", 150_000),
    Size("/one/change/size", 5000),
    Size("/one/change/size", 140_001),
    File("/one/change/old-name", 7000),
    Move("/one/change/old-name", "/one/change/new-name"),
    File("/one/change/from", 20_000),
    File("/one/change/over", 90_000),
    Move("/one/change/from", "/one/change/over"),
    File("/one/change/mover", 12_000),
    Move("/one/change/mover", "/one/a/b/mover"),
    File("/one/change/gone", 500_000),
    Drop("/one/change/gone"),
    Dir("/one/change/empty"),
    Rmdir("/one/change/empty"),
    Drop("/one/many/f010"),
    Drop("/one/many/f060"),
    Drop("/one/many/f110"),
    Drop("/one/many/f199"),
    File("/one/last-1", 100),
    File("/one/last-2", 70_000),
    File("/one/last-3", 600_000),
];

const TWO: [Step; 23] = [
    Dir("/two"),
    File("/two/big", 4_194_304),
    Drop("/one/big"),
    File("/two/after", 3_000_000),
    More("/one/len-0", 4097),
    Over("/one/len-1048576", 524_287, 131_074),
    Size("/one/len-131073", 0),
    More("/one/len-131073", 66_000),
    Size("/one/change/over", 1),
    Move("/one/change/new-name", "/two/from-one"),
    Move("/two/after", "/one/len-4096"),
    Drop("/one/a/b/c/d/deep"),
    Rmdir("/one/a/b/c/d"),
    Rmdir("/one/a/b/c"),
    Drop("/one/many/f000"),
    Drop("/one/many/f100"),
    Dir("/two/many"),
    Many("/two/many", 0, 49),
    Over("/one/last-3", 0, 65_536),
    More(LONG, 5000),
    File("/two/last-1", 200),
    More("/one/last-1", 4096),
    File("/two/last-3", 300_000),
];

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Start {
    First,
    Second,
}

impl Start {
    pub fn steps(self) -> &'static [Step] {
        match self {
            Start::First => &ONE,
            Start::Second => &TWO,
        }
    }

    fn stream(self, k: usize, i: u64) -> u64 {
        let s = match self {
            Start::First => 1,
            Start::Second => 2,
        };
        (s << 32) + ((k as u64) << 16) + i
    }
}

/// One request to the pool. What is opened stays open until `Close`, and nothing else is open beside it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Call {
    Create { path: String, dir: bool, mode: u32 },
    Open(String),
    Write { at: u64, len: u64, stream: u64 },
    Length(u64),
    Sync,
    Close,
    SyncDir(String),
    Rename(String, String),
    Remove { path: String, dir: bool },
}

impl Call {
    /// Whether it has a number (section 3).
    pub fn counts(&self) -> bool {
        !matches!(self, Call::Open(_) | Call::Close)
    }

    pub fn syncs(&self) -> bool {
        matches!(self, Call::Sync | Call::SyncDir(_))
    }
}

pub fn parent(path: &str) -> &str {
    match path.rfind('/') {
        Some(0) | None => "/",
        Some(i) => &path[..i],
    }
}

/// What a name is created with.
fn mode(path: &str, dir: bool) -> u32 {
    match (path, dir) {
        ("/one/len-1", _) => 0o600,
        ("/one/len-513", _) => 0o755,
        ("/one/a/b", _) => 0o700,
        (_, true) => 0o755,
        (_, false) => 0o644,
    }
}

/// The calls of step `k`, counted from 1, over the pool as the steps before it leave it.
pub fn calls(start: Start, k: usize, pool: &Tree) -> Vec<Call> {
    let steps = start.steps();
    let mut out = Vec::new();
    let write = |out: &mut Vec<Call>, from: u64, to: u64, stream: u64| {
        let mut at = from;
        while at < to {
            let len = (to - at).min(CHUNK);
            out.push(Call::Write { at, len, stream });
            at += len;
        }
    };
    let create = |out: &mut Vec<Call>, path: &str, dir| out.push(Call::Create { path: path.to_string(), dir, mode: mode(path, dir) });
    let of = |path: &str| Call::SyncDir(parent(path).to_string());
    let stream = start.stream(k, 0);
    match steps[k - 1] {
        Dir(p) => {
            create(&mut out, p, true);
            out.extend([Call::Close, of(p)]);
        }
        File(p, n) => {
            create(&mut out, p, false);
            write(&mut out, 0, n, stream);
            out.extend([Call::Sync, Call::Close, of(p)]);
        }
        More(p, n) => {
            out.push(Call::Open(p.to_string()));
            write(&mut out, pool.length(p), n, stream);
            out.extend([Call::Sync, Call::Close]);
        }
        Over(p, a, n) => {
            out.push(Call::Open(p.to_string()));
            write(&mut out, a, a + n, stream);
            out.extend([Call::Sync, Call::Close]);
        }
        Size(p, n) => out.extend([Call::Open(p.to_string()), Call::Length(n), Call::Sync, Call::Close]),
        Move(p, q) => {
            out.extend([Call::Rename(p.to_string(), q.to_string()), of(p)]);
            if parent(p) != parent(q) {
                out.push(of(q));
            }
        }
        Drop(p) => out.extend([Call::Remove { path: p.to_string(), dir: false }, of(p)]),
        Rmdir(p) => out.extend([Call::Remove { path: p.to_string(), dir: true }, of(p)]),
        Many(p, a, b) => {
            for i in a..=b {
                create(&mut out, &format!("{p}/f{i:03}"), false);
                write(&mut out, 0, 37 * i % 1500, start.stream(k, i));
                out.extend([Call::Sync, Call::Close]);
            }
            out.push(Call::SyncDir(p.to_string()));
        }
    }
    if k > steps.len() - UNSYNCED {
        out.retain(|c| !c.syncs());
    }
    out
}

/// Where a run of bytes comes from.
#[derive(Clone, Debug, PartialEq, Eq)]
enum From {
    Stream(u64),
    Zeros,
    Text(Vec<u8>),
}

/// Word w of stream t is the number `mix(key + w)`.
fn key(salt: u64, t: u64) -> u64 {
    mix(salt ^ mix(t))
}

/// Bytes of a stream from byte `at` on.
pub fn bytes(salt: u64, t: u64, at: u64, into: &mut [u8]) {
    let key = key(salt, t);
    let word = |w: u64| mix(key.wrapping_add(w)).to_le_bytes();
    let from = (at % 8) as usize;
    let head = into.len().min((8 - from) % 8);
    let (head, rest) = into.split_at_mut(head);
    head.copy_from_slice(&word(at / 8)[from..][..head.len()]);
    let (first, mut whole) = (at.div_ceil(8), rest.chunks_exact_mut(8));
    let n = whole.len() as u64;
    for (w, eight) in (first..).zip(&mut whole) {
        eight.copy_from_slice(&word(w));
    }
    let tail = whole.into_remainder();
    tail.copy_from_slice(&word(first + n)[..tail.len()]);
}

/// A file's bytes: runs without a gap between them, from 0 to its length.
#[derive(Clone, Debug, PartialEq, Eq, Default)]
pub struct Body(Vec<(u64, u64, From)>);

impl Body {
    pub fn length(&self) -> u64 {
        self.0.last().map_or(0, |r| r.1)
    }

    fn cut(&mut self, n: u64) {
        self.0.retain(|r| r.0 < n);
        if let Some(r) = self.0.last_mut() {
            r.1 = r.1.min(n);
        }
    }

    fn set_length(&mut self, n: u64) {
        let old = self.length();
        self.cut(n);
        if n > old {
            self.0.push((old, n, From::Zeros));
        }
    }

    fn write(&mut self, at: u64, len: u64, stream: u64) {
        let (end, old) = (at + len, self.length());
        if at > old {
            self.set_length(at);
        }
        let mut behind = self.clone();
        behind.0.retain(|r| r.1 > end);
        if let Some(r) = behind.0.first_mut() {
            r.0 = r.0.max(end);
        }
        self.cut(at);
        self.0.push((at, end, From::Stream(stream)));
        self.0.append(&mut behind.0);
    }

    /// The bytes from `at` on, all of them before its end.
    pub fn fill(&self, salt: u64, at: u64, into: &mut [u8]) {
        let end = at + into.len() as u64;
        for (a, b, from) in &self.0 {
            let (a, b) = ((*a).max(at), (*b).min(end));
            if a < b {
                let part = &mut into[(a - at) as usize..(b - at) as usize];
                match from {
                    From::Stream(t) => bytes(salt, *t, a, part),
                    From::Zeros => part.fill(0),
                    From::Text(text) => part.copy_from_slice(&text[a as usize..b as usize]),
                }
            }
        }
    }
}

#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Node {
    pub mode: u32,
    /// None of a folder.
    pub body: Option<Body>,
}

/// A pool: every name with what it is, the root among them.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Tree {
    pub names: BTreeMap<String, Node>,
    open: Option<String>,
}

impl Tree {
    /// The pool as the Mac has made it.
    pub fn made(salt: u64) -> Tree {
        let text = format!("pool-plan 1 {salt:016x}\n").into_bytes();
        let body = Body(Vec::from([(0, text.len() as u64, From::Text(text))]));
        let names = [("/", Node { mode: 0o755, body: None }), ("/this-pool", Node { mode: 0o644, body: Some(body) })];
        Tree { names: names.into_iter().map(|(p, n)| (p.to_string(), n)).collect(), open: None }
    }

    /// As it is before the first step of `start`, and as it is behind the last one.
    pub fn around(salt: u64, start: Start) -> (Tree, Tree) {
        let before = match start {
            Start::First => Tree::made(salt),
            Start::Second => Tree::around(salt, Start::First).1,
        };
        let mut after = before.clone();
        for k in 1..=start.steps().len() {
            for call in calls(start, k, &after) {
                after.play(&call);
            }
        }
        (before, after)
    }

    fn length(&self, path: &str) -> u64 {
        self.names.get(path).and_then(|n| n.body.as_ref()).map_or(0, Body::length)
    }

    /// What one call does.
    pub fn play(&mut self, call: &Call) {
        match call {
            Call::Create { path, dir, mode } => {
                // A new name gets no right that its folder has not (kernel/perm.c, perm_create_mode).
                let (of, bound) = (self.names[parent(path)].mode, if *dir { 0o777 } else { 0o666 });
                let node = Node { mode: mode & (!bound | of & bound), body: (!dir).then(Body::default) };
                self.names.insert(path.clone(), node);
                self.open = Some(path.clone());
            }
            Call::Open(path) => self.open = Some(path.clone()),
            Call::Write { at, len, stream } => self.opened().write(*at, *len, *stream),
            Call::Length(n) => self.opened().set_length(*n),
            Call::Close => self.open = None,
            Call::Sync | Call::SyncDir(_) => {}
            Call::Rename(p, q) => {
                let node = self.names.remove(p).expect("the list names it");
                self.names.insert(q.clone(), node);
            }
            Call::Remove { path, .. } => {
                self.names.remove(path);
            }
        }
    }

    fn opened(&mut self) -> &mut Body {
        let path = self.open.as_ref().expect("the list has opened it");
        self.names.get_mut(path).and_then(|n| n.body.as_mut()).expect("the list names a file")
    }

    /// The names in a folder.
    pub fn within<'a>(&'a self, folder: &'a str) -> impl Iterator<Item = &'a str> {
        self.names.keys().filter(move |p| p.len() > 1 && parent(p) == folder).map(|p| &p[p.rfind('/').map_or(0, |i| i + 1)..])
    }

    /// Files, folders beside the root, and the files' bytes.
    pub fn sums(&self) -> (usize, usize, u64) {
        let files = self.names.values().filter_map(|n| n.body.as_ref());
        (files.clone().count(), self.names.len() - files.clone().count() - 1, files.map(Body::length).sum())
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::vec;

    const SALT: u64 = 0x0123_4567_89ab_cdef;

    fn hex(t: u64, at: u64, n: usize) -> String {
        let mut b = vec![0; n];
        bytes(SALT, t, at, &mut b);
        b.iter().map(|b| format!("{b:02x}")).collect()
    }

    #[test]
    fn the_bytes_are_those_of_the_text() {
        assert_eq!(hex(4_295_163_904, 0, 16), "01e358972282fcf35712a5c88200dcca");
        assert_eq!(hex(4_295_163_904, 13, 8), "00dcca71cede0e5c");
        assert_eq!(hex(8_591_114_289, 0, 16), "168ebc7591a8ae3b83cc20910404405d");
        assert_eq!(hex(8_590_327_808, 524_287, 16), "ec98d1496df2332a4c221a0cce2c0e9c");
        assert_eq!((Start::First.stream(3, 0), Start::Second.stream(18, 49), Start::Second.stream(6, 0)), (4_295_163_904, 8_591_114_289, 8_590_327_808));
    }

    #[test]
    fn the_numbers_are_those_of_the_text() {
        // Steps, calls, writes, syncs of a file and of a folder, the last sync, bytes written; files, folders and bytes behind them.
        for (start, wanted, sums) in [
            (Start::First, (56, 968, 436, 232, 50, 952, 14_314_386), (226, 7, 13_644_893)),
            (Start::Second, (23, 314, 174, 59, 15, 305, 7_799_032), (275, 7, 12_692_839)),
        ] {
            let (mut pool, after) = Tree::around(SALT, start);
            let mut all = Vec::new();
            for k in 1..=start.steps().len() {
                for call in calls(start, k, &pool) {
                    pool.play(&call);
                    all.extend(call.counts().then_some(call));
                }
            }
            let count = |f: &dyn Fn(&Call) -> bool| all.iter().filter(|c| f(c)).count();
            let wrote: u64 = all.iter().map(|c| if let Call::Write { len, .. } = c { *len } else { 0 }).sum();
            let last = 1 + all.iter().rposition(Call::syncs).unwrap();
            let syncs = (count(&|c| *c == Call::Sync), count(&|c| matches!(c, Call::SyncDir(_))));
            assert_eq!((start.steps().len(), all.len(), count(&|c| matches!(c, Call::Write { .. })), syncs.0, syncs.1, last, wrote), wanted);
            assert_eq!((pool.sums(), &pool), (sums, &after));
            assert!(all.iter().all(|c| !matches!(c, Call::Write { len, .. } if *len == 0 || *len > CHUNK)));
        }
    }

    #[test]
    fn the_rights_are_those_of_the_text() {
        let (made, one) = Tree::around(SALT, Start::First);
        let odd = |t: &Tree| t.names.iter().filter(|(_, n)| n.mode != if n.body.is_none() { 0o755 } else { 0o644 }).map(|(p, n)| (p.clone(), n.mode)).collect::<Vec<_>>();
        assert_eq!(odd(&made), []);
        let wanted = [("/one/a/b", 0o700), ("/one/a/b/c", 0o700), ("/one/a/b/c/d", 0o700), ("/one/a/b/c/d/deep", 0o600), ("/one/len-1", 0o600), ("/one/len-513", 0o755)];
        assert_eq!(odd(&one), wanted.map(|(p, m)| (p.to_string(), m)));
        assert_eq!(one.names["/one/a/b/mover"].mode, 0o644);
    }

    /// A file's bytes are kept as runs. Here they are kept as bytes too.
    #[test]
    fn a_file_has_the_bytes_that_were_written_last() {
        for start in [Start::First, Start::Second] {
            let (mut pool, _) = Tree::around(SALT, start);
            let plain = |pool: &Tree, p: &str| {
                let body = pool.names[p].body.as_ref().unwrap();
                let mut b = vec![0xaa; body.length() as usize];
                body.fill(SALT, 0, &mut b);
                b
            };
            for k in 1..=start.steps().len() {
                let mut open: Option<(String, Vec<u8>)> = None;
                for call in calls(start, k, &pool) {
                    match &call {
                        Call::Create { path, dir: false, .. } => open = Some((path.clone(), vec![])),
                        Call::Open(path) => open = Some((path.clone(), plain(&pool, path))),
                        Call::Write { at, len, stream } => {
                            let b = &mut open.as_mut().unwrap().1;
                            b.resize(b.len().max((at + len) as usize), 0);
                            bytes(SALT, *stream, *at, &mut b[*at as usize..(at + len) as usize]);
                        }
                        Call::Length(n) => open.as_mut().unwrap().1.resize(*n as usize, 0),
                        _ => {}
                    }
                    pool.play(&call);
                    if let (Call::Close, Some((path, b))) = (&call, &open) {
                        assert!(plain(&pool, path) == *b, "step {k}, {path}");
                    }
                }
            }
        }
    }

    #[test]
    fn the_names_are_those_of_the_text() {
        assert_eq!((LONG.len() - "/one/".len(), LONG.ends_with("xyzabcdefghijklmnop")), (255, true));
        let (_, one) = Tree::around(SALT, Start::First);
        let within = |f| one.within(f).collect::<Vec<_>>();
        assert_eq!(within("/"), ["one", "this-pool"]);
        assert_eq!(within("/one/change"), ["append", "middle", "new-name", "over", "size"]);
        assert_eq!(within("/one/a/b"), ["c", "mover"]);
        assert_eq!((within("/one/many").len(), within("/one/many").contains(&"f010")), (196, false));
    }
}
