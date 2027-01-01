use super::course::Job;
use super::work::{Control, Kernel, Worker};
use crate::SHUT;
use std::{cell::RefCell, collections::BTreeSet, format, rc::Rc, string::String, string::ToString, vec, vec::Vec};

/// A kernel that writes down what it is asked for. Its first descriptor is 10.
struct Fake {
    said: Rc<RefCell<Vec<String>>>,
    open: BTreeSet<i64>,
    next: i64,
    card: [i64; 4],
    /// The call of this number, among those that were written down, has this answer and does nothing. A close closes all the same.
    fails: (usize, i64),
    /// A partition is open, and nobody says how long it is.
    mute: bool,
    pid: Result<Option<u32>, i64>,
    halt: Result<(), i64>,
}

impl Fake {
    fn call(&mut self, what: String, good: i64) -> i64 {
        let n = self.said.borrow().len();
        self.said.borrow_mut().push(what);
        if n == self.fails.0 { self.fails.1 } else { good }
    }
    fn opens(&mut self, what: String) -> i64 {
        let n = self.call(what, self.next);
        if n == self.next {
            self.open.insert(n);
            self.next += 1;
        }
        n
    }
}

struct Asked(Rc<RefCell<Vec<String>>>, Result<Option<u32>, i64>, Result<(), i64>);

impl Control for Asked {
    fn pid(&self) -> Result<Option<u32>, i64> {
        self.0.borrow_mut().push("pid".into());
        self.1
    }
    fn halt(&self) -> Result<(), i64> {
        self.0.borrow_mut().push("halt".into());
        self.2
    }
}

impl Drop for Asked {
    fn drop(&mut self) {
        self.0.borrow_mut().push("gone".into());
    }
}

impl Kernel for Fake {
    type Control = Asked;
    fn card(&mut self) -> [&mut i64; 4] {
        self.card.each_mut()
    }
    fn attach_card(&mut self) -> bool {
        let connection = self.opens("card".into());
        if connection >= 0 {
            (self.card[3], self.card[2]) = (connection, self.opens("its root".into()));
        }
        self.card[2] >= 0
    }
    fn take(&mut self, which: usize, how: u32) -> Option<u64> {
        self.card[which] = self.opens(format!("take {which} {how:x}"));
        (self.card[which] >= 0 && !self.mute).then_some(4096)
    }
    fn card_says(&mut self, room: &mut [u8]) -> Option<usize> {
        usize::try_from(self.call("health".into(), room.len() as i64)).ok()
    }
    fn attach(&mut self, connection: i64, how: u64) -> i64 {
        assert!(self.open.contains(&connection));
        self.opens(format!("attach {connection} {how:x}"))
    }
    fn open(&mut self, at: i64, path: &str, how: u32) -> i64 {
        self.opens(format!("open {at} {path} {how:x}"))
    }
    fn create(&mut self, at: i64, path: &str, how: u32, mode: u32) -> i64 {
        self.opens(format!("create {at} {path} {how:x} {mode:x}"))
    }
    fn close(&mut self, fd: i64) -> i64 {
        assert!(self.open.remove(&fd), "{fd} is closed, and was not open");
        self.call(format!("close {fd}"), 0)
    }
    fn write(&mut self, fd: i64, from: &[u8], at: u64) -> i64 {
        self.call(format!("write {fd} {from:?} {at}"), from.len() as i64)
    }
    fn read(&mut self, fd: i64, into: &mut [u8], at: u64) -> i64 {
        into.fill(7);
        self.call(format!("read {fd} {at}"), into.len() as i64)
    }
    fn length(&mut self, fd: i64, size: u64) -> i64 {
        self.call(format!("length {fd} {size}"), 0)
    }
    fn sync(&mut self, fd: i64) -> i64 {
        self.call(format!("sync {fd}"), 0)
    }
    fn stat(&mut self, fd: i64, record: &mut [u64; 11]) -> i64 {
        (1..).zip(record).for_each(|(n, r)| *r = n << 8);
        self.call(format!("stat {fd}"), 0)
    }
    fn list(&mut self, fd: i64, into: &mut [u8]) -> i64 {
        into.fill(8);
        self.call(format!("list {fd}"), into.len() as i64)
    }
    fn rename(&mut self, (here, old): (i64, &str), (there, new): (i64, &str)) -> i64 {
        self.call(format!("rename {here} {old} {there} {new}"), 0)
    }
    fn remove(&mut self, at: i64, name: &str, how: u32) -> i64 {
        self.call(format!("remove {at} {name} {how:x}"), 0)
    }
    fn control(&mut self) -> Result<Asked, i64> {
        match self.call("control".into(), 0) {
            0 => Ok(Asked(self.said.clone(), self.pid, self.halt)),
            n => Err(n),
        }
    }
}

const FILE: fn() -> Job = || Job::Open { path: "/a/file".into(), write: true };

/// The sessions with both servers, and what `before` opens. The root of the pool is 13, what comes next is 14.
fn worker(before: &[Job]) -> Worker<Fake> {
    let mut w = Worker::new(Fake { said: Rc::default(), open: BTreeSet::new(), next: 10, card: [SHUT; 4], fails: (usize::MAX, 0), mute: false, pid: Ok(Some(41)), halt: Ok(()) });
    for job in [Job::Card, Job::Pool].iter().chain(before) {
        assert!(w.does(job, &mut []) >= 0, "{job:?}");
    }
    w.kernel.said.borrow_mut().clear();
    w
}

/// What is open before, what is asked for, the calls, and the answer. The room has three bytes.
fn all() -> Vec<(Vec<Job>, Job, Vec<&'static str>, i64)> {
    let (part, other) = (|which, write| Job::Part { which, write }, |p: &str| p.to_string());
    vec![
        (vec![], part(0, true), vec!["take 0 2"], 4096),
        (vec![], part(0, false), vec!["take 0 0"], 4096),
        (vec![], part(1, true), vec!["take 1 2"], 4096),
        (vec![], part(1, false), vec!["take 1 0"], 4096),
        (vec![part(1, false)], Job::PartClose, vec!["close 14"], 0),
        (vec![], Job::PartClose, vec![], 0),
        (vec![], Job::Health, vec!["health"], 3),
        (vec![part(1, true)], Job::CardClose, vec!["close 14", "close 11", "close 10"], 0),
        (vec![Job::PoolClose], Job::Pool, vec!["open -1 /srv/stratum-fs 2", "attach 14 1", "close 14"], 0),
        (vec![], Job::Create { path: other("/one/a"), dir: false, mode: 0o644 }, vec!["create 13 one/a 1001 1a4"], 0),
        (vec![], Job::Create { path: other("/one"), dir: true, mode: 0o755 }, vec!["create 13 one 0 800001ed"], 0),
        (vec![], Job::Open { path: other("/"), write: false }, vec!["open 13 . 0"], 0),
        (vec![], Job::Open { path: other("/this-pool"), write: true }, vec!["open 13 this-pool 1"], 0),
        (vec![FILE()], Job::Write(65536), vec!["write 14 [0, 0, 0] 65536"], 3),
        (vec![FILE()], Job::Read(65537), vec!["read 14 65537"], 3),
        (vec![FILE()], Job::Length(5000), vec!["length 14 5000"], 0),
        (vec![FILE()], Job::Sync, vec!["sync 14"], 0),
        (vec![FILE()], Job::Stat, vec!["stat 14"], 0),
        (vec![FILE()], Job::List, vec!["list 14"], 3),
        (vec![FILE()], Job::Close, vec!["close 14"], 0),
        (vec![], Job::Close, vec![], 0),
        (vec![], Job::Rename(other("/a/b/c"), other("/a/d")), vec!["open 13 a/b 80", "open 13 a 80", "rename 14 c 15 d", "close 14", "close 15"], 0),
        (vec![], Job::Remove { path: other("/e"), dir: false }, vec!["open 13 . 80", "remove 14 e 0", "close 14"], 0),
        (vec![], Job::Remove { path: other("/a/e"), dir: true }, vec!["open 13 a 80", "remove 14 e 200", "close 14"], 0),
        (vec![FILE()], Job::PoolClose, vec!["close 14", "close 13"], 0),
        (vec![], Job::Halt(41), vec!["control", "pid", "halt", "gone"], 0),
    ]
}

#[test]
fn each_thing_is_these_calls() {
    for (before, job, calls, answer) in all() {
        let mut w = worker(&before);
        let n = w.does(&job, &mut [0; 3]);
        assert_eq!((w.kernel.said.borrow().iter().map(String::as_str).collect::<Vec<_>>(), n), (calls, answer), "{job:?}");
    }
    let mut w = Worker::new(Fake { said: Rc::default(), open: BTreeSet::new(), next: 10, card: [SHUT; 4], fails: (1, -7), mute: false, pid: Ok(None), halt: Ok(()) });
    assert_eq!(w.does(&Job::Card, &mut []), -5);
    // Everything that comes is in the room, and the kernel's record with the lowest byte of each word first.
    let (mut w, mut room) = (worker(&[FILE()]), [0; 88]);
    w.does(&Job::Stat, &mut room);
    assert!((0..11).all(|i| room[8 * i..8 * i + 8] == ((i as u64 + 1) << 8).to_le_bytes()));
    for (job, with) in [(Job::Read(0), 7), (Job::List, 8)] {
        w.does(&job, &mut room);
        assert_eq!(room, [with; 88]);
    }
}

/// Each call fails once. That is the answer, and nothing stays open that could not be closed any more.
#[test]
fn what_fails_is_the_answer() {
    for (before, job, calls, _) in all() {
        for i in (0..calls.len()).filter(|i| !["pid", "halt", "gone"].contains(&calls[*i])) {
            let mut w = worker(&before);
            w.kernel.fails = (i, -7);
            let n = w.does(&job, &mut [0; 3]);
            assert_eq!(n, if job == Job::Health { -5 } else { -7 }, "{job:?}, call {i}");
            w.kernel.fails.0 = usize::MAX;
            for end in [Job::PoolClose, Job::PartClose, Job::CardClose] {
                assert_eq!(w.does(&end, &mut []), 0);
            }
            assert!(w.kernel.open.is_empty(), "{job:?}, call {i}: {:?}", w.kernel.open);
            assert_eq!(w.kernel.card, [SHUT; 4]);
        }
    }
    // An errno is no folder: -1 would be this one's own files.
    let mut w = worker(&[Job::PoolClose]);
    w.kernel.fails = (1, -1);
    assert_eq!(w.does(&Job::Pool, &mut []), -1);
    w.kernel.fails.0 = usize::MAX;
    w.kernel.said.borrow_mut().clear();
    w.does(&Job::Open { path: "/a".into(), write: false }, &mut []);
    assert_eq!(*w.kernel.said.borrow(), ["open -9 a 0"]);
}

/// The one that gets the partition as its disk is told its descriptor here.
#[test]
fn the_partition_that_is_open() {
    let mut w = worker(&[]);
    assert_eq!(w.part(), SHUT);
    for which in [0, 1] {
        w.does(&Job::Part { which, write: false }, &mut []);
        assert_eq!(w.part(), w.kernel.next - 1);
        w.does(&Job::PartClose, &mut []);
        assert_eq!(w.part(), SHUT);
    }
    for errno in [-30, -16, -2, -1] {
        w.kernel.fails = (w.kernel.said.borrow().len(), errno);
        assert_eq!(w.does(&Job::Part { which: 0, write: true }, &mut []), errno.min(-5));
        assert_eq!(w.part(), SHUT);
    }
    w.kernel.mute = true;
    assert_eq!(w.does(&Job::Part { which: 1, write: false }, &mut []), -5);
    assert_eq!(w.does(&Job::PartClose, &mut []), 0);
    assert_eq!(w.kernel.open.iter().copied().collect::<Vec<_>>(), [10, 11, 13]);
}

/// Another server than the one that was started here is not asked to stop, and no errno is a good answer.
#[test]
fn who_is_asked_to_stop() {
    for pid in [Ok(None), Ok(Some(40)), Ok(Some(0)), Err(-13), Err(0)] {
        let mut w = worker(&[]);
        w.kernel.pid = pid;
        assert!(w.does(&Job::Halt(41), &mut []) <= -5, "{pid:?}");
        assert_eq!(*w.kernel.said.borrow(), ["control", "pid", "gone"]);
    }
    for (errno, answer) in [(-30, -30), (-5, -5), (-3, -5), (0, -5)] {
        let mut w = worker(&[]);
        w.kernel.halt = Err(errno);
        assert_eq!(w.does(&Job::Halt(41), &mut []), answer);
        assert_eq!(*w.kernel.said.borrow(), ["control", "pid", "halt", "gone"]);
    }
}
