//! What corvus may conclude from the open of a file it keeps, and how such a file gets a new
//! content.

use alloc::format;
use alloc::vec::Vec;

/// The kernel's answer for a name that is not there.
const NO_SUCH_NAME: i64 = -2;

#[derive(Debug, PartialEq, Eq)]
pub enum Opened {
    File(i64),
    Absent,
    /// It may well be there: damaged, forbidden, or out of reach for a moment.
    Unknown,
}

/// What an open that answered `rc` says. An empty table is loaded only for a file that is
/// absent: on one without users the first caller makes the first user, and the next save writes
/// over what was not read.
pub fn opened(rc: i64) -> Opened {
    match rc {
        0.. => Opened::File(rc),
        NO_SUCH_NAME => Opened::Absent,
        _ => Opened::Unknown,
    }
}

/// A file that is only ever replaced whole, the name its next content is written under, and the
/// one that the old content has until the next is saved.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Kept {
    pub real: &'static [u8],
    pub tmp: &'static [u8],
    pub old: &'static [u8],
}

impl Kept {
    fn name(&self) -> &'static str {
        core::str::from_utf8(self.real).unwrap_or("?")
    }
}

/// What was read of a file.
pub enum Read {
    Content(Vec<u8>),
    Absent,
    Unreadable,
}

/// The directory of a kept file. Every call but `read` says whether it was done.
pub trait Dir {
    fn read(&mut self, name: &[u8]) -> Read;
    /// Make `name` anew, with this content, and have the content on the disk.
    fn write(&mut self, name: &[u8], content: &[u8]) -> bool;
    fn rename(&mut self, from: &[u8], to: &[u8]) -> bool;
    /// True also for a name that is not there.
    fn unlink(&mut self, name: &[u8]) -> bool;
    /// Have the names on the disk.
    fn sync(&mut self) -> bool;
}

/// What becomes of a file that is there and cannot be read.
#[derive(Clone, Copy)]
pub enum Unread<'a> {
    /// It is left alone, and so is the change.
    Stays,
    /// It is replaced, and nothing can be put back.
    Goes,
    /// Its content is known all the same.
    Is(&'a [u8]),
}

/// What a file has to hold again: the caller was told that a new content was not saved.
#[derive(Debug, PartialEq, Eq)]
pub struct Debt {
    old: Option<Vec<u8>>,
    /// The old content has the name again at the server, so whoever saves next saves it.
    back: bool,
}

/// Why a new content is not in its place.
#[derive(Debug, PartialEq, Eq)]
pub enum Unsaved {
    /// The file was not touched.
    Untouched,
    /// It had the new content for a moment, and the old one is back on the disk.
    Back,
    /// Nobody knows what the disk holds: `settle`.
    Owed(Debt),
    /// The same for a file whose old content could not be read: there is nothing to put back.
    Lost,
}

/// Give the file `f` the content `new`. A crash leaves the one content or the other, whole.
///
/// An error means that the change was not made. But a server keeps what it could not save, and
/// saves it with the next thing that it can save for anybody. So the old content is on the disk
/// under a name of its own before the change is made, and has only to be renamed back: that needs
/// no commit, and less room than to write it again. A server without that much refuses the rename
/// too, and has done nothing then.
pub fn replace(d: &mut impl Dir, f: Kept, new: &[u8], unread: Unread) -> Result<(), Unsaved> {
    let old = match (d.read(f.real), unread) {
        (Read::Content(old), _) => Some(Some(old)),
        (Read::Absent, _) => Some(None),
        (Read::Unreadable, Unread::Is(old)) => Some(Some(old.to_vec())),
        (Read::Unreadable, Unread::Goes) => None,
        (Read::Unreadable, Unread::Stays) => return Err(Unsaved::Untouched),
    };
    let ready = d.write(f.tmp, new)
        && match &old {
            Some(Some(old)) => d.write(f.old, old),
            _ => true,
        };
    if !ready || !d.rename(f.tmp, f.real) {
        let _ = d.unlink(f.tmp);
        let _ = d.unlink(f.old);
        return Err(Unsaved::Untouched);
    }
    if d.sync() {
        if d.unlink(f.old) {
            // An old wrap opens with an old passphrase: it does not wait for the next commit.
            let _ = d.sync();
        }
        return Ok(());
    }
    let Some(old) = old else {
        return Err(Unsaved::Lost);
    };
    let back = match &old {
        Some(_) => d.rename(f.old, f.real),
        None => d.unlink(f.real),
    };
    let mut debt = Debt { old, back };
    Err(if back && settle(d, f, &mut debt) {
        Unsaved::Back
    } else {
        Unsaved::Owed(debt)
    })
}

/// Put the old content of `f` back. True: it is on the disk, and nothing is owed any more.
pub fn settle(d: &mut impl Dir, f: Kept, debt: &mut Debt) -> bool {
    if !debt.back {
        debt.back = match &debt.old {
            // Not under `f.old`: that is the one whole copy, until the name is back.
            Some(old) => d.rename(f.old, f.real) || d.write(f.tmp, old) && d.rename(f.tmp, f.real),
            None => d.unlink(f.real),
        };
    }
    debt.back && d.sync()
}

/// Remove what a power cut can leave beside `f`, once that file is read: a content that never was
/// the file's, or the one before. An old wrap would open with an old passphrase, so this too does
/// not wait for the next commit.
pub fn forget(d: &mut impl Dir, f: Kept) {
    let mut gone = false;
    for name in [f.tmp, f.old] {
        if !matches!(d.read(name), Read::Absent) {
            gone |= d.unlink(name);
        }
    }
    if gone {
        let _ = d.sync();
    }
}

/// Give the mark `from` the name `to` for good. False: it has its own name, whoever saves next. A
/// change that the disk refused is still the server's, so the mark gets its name back then; an
/// empty one will do, for a file that says all by being there.
pub fn turn(d: &mut impl Dir, from: &[u8], to: &[u8]) -> bool {
    if d.rename(from, to) && d.sync() {
        return true;
    }
    let there = d.rename(to, from) || !matches!(d.read(from), Read::Absent);
    let _ = there || d.write(from, b"");
    let _ = d.sync();
    false
}

/// What the list of debts needs of the program.
pub trait Host {
    type Dir: Dir;
    /// Run `f` on the directory of `user`'s files, or on corvus's own for nobody. None: it cannot
    /// be reached.
    fn within<R>(&mut self, user: &[u8], f: impl FnOnce(&mut Self::Dir) -> R) -> Option<R>;
    fn now_ms(&mut self) -> u64;
    /// A line for the console.
    fn say(&mut self, line: &str);
}

/// The least and the most time between two tries to settle. A try is a commit of the whole pool,
/// in the loop that serves everybody, and a server in trouble can take long to refuse one: so the
/// next one waits ten times as long as the last one took.
const WAIT_MS: (u64, u64) = (1_000, 60_000);

/// The files that the disk refused to take back so far. Each is tried again after a while, and
/// until then `replace` does nothing else with it. A machine that loses its power before that
/// starts with the one content or the other.
pub struct Owed {
    all: Vec<(Vec<u8>, Kept, Debt)>,
    tried_ms: u64,
    wait_ms: u64,
}

impl Owed {
    pub const fn new() -> Owed {
        Owed {
            all: Vec::new(),
            tried_ms: 0,
            wait_ms: WAIT_MS.0,
        }
    }

    /// Forget all of it: the files that it is about are void.
    pub fn void(&mut self) {
        *self = Owed::new();
    }

    /// Whether nothing is owed for a file. It is not tried out of turn for that: whoever asks may
    /// be nobody that corvus knows, and ask again at once.
    pub fn settled(&mut self, h: &mut impl Host, user: &[u8], f: Kept) -> bool {
        self.retry(h);
        self.all.iter().all(|o| (&o.0[..], o.1) != (user, f))
    }

    /// A try has ended that began at `start`.
    fn tried(&mut self, h: &mut impl Host, start: u64) {
        self.tried_ms = h.now_ms();
        let took = self.tried_ms.saturating_sub(start);
        self.wait_ms = took.saturating_mul(10).clamp(WAIT_MS.0, WAIT_MS.1);
    }

    /// Give a file of `user`, or of nobody, a new content. True: it is saved. False: the change is
    /// not made, and the caller takes its own part of it back.
    pub fn replace(
        &mut self,
        h: &mut impl Host,
        user: &[u8],
        f: Kept,
        new: &[u8],
        unread: Unread,
    ) -> bool {
        if !self.settled(h, user, f) {
            return false;
        }
        let start = h.now_ms();
        let then = match h.within(user, |d| replace(d, f, new, unread)) {
            Some(Ok(())) => return true,
            None | Some(Err(Unsaved::Untouched)) => return false,
            Some(Err(Unsaved::Back)) => "the old one is back",
            Some(Err(Unsaved::Lost)) => "the old one could not be read",
            Some(Err(Unsaved::Owed(debt))) => {
                self.all.push((user.to_vec(), f, debt));
                self.tried(h, start);
                "the old one is not back yet"
            }
        };
        h.say(&format!("the disk did not save {}; {}", f.name(), then));
        false
    }

    /// How long the server loop may wait before the next try. None: nothing is owed.
    pub fn wait_ms(&self, now: u64) -> Option<u64> {
        let since = now.saturating_sub(self.tried_ms);
        (!self.all.is_empty()).then(|| self.wait_ms.saturating_sub(since))
    }

    /// Try all of them, if it is time.
    pub fn retry(&mut self, h: &mut impl Host) {
        let start = h.now_ms();
        if self.wait_ms(start) != Some(0) {
            return;
        }
        self.all.retain_mut(|(user, f, debt)| {
            let back = h.within(user, |d| settle(d, *f, debt)) == Some(true);
            if back {
                h.say(&format!("the old {} is back", f.name()));
            }
            !back
        });
        self.tried(h, start);
    }
}

impl Default for Owed {
    fn default() -> Owed {
        Owed::new()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;
    use std::string::{String, ToString};
    use std::vec;

    /// What becomes of one step at the server.
    #[derive(Clone, Copy, PartialEq, Debug)]
    enum Act {
        Done,
        /// Not done, or done in part, and an error.
        Fails,
        /// Done, and an error all the same.
        DoneButFails,
        /// Done, and then somebody else has everything saved.
        DoneAndSaved,
    }
    use Act::*;

    /// A file server: what it would answer, and what the disk has. The step `n` goes as `acts`
    /// says for it, every other one well.
    #[derive(Default)]
    struct Server {
        live: Files,
        disk: Files,
        acts: Vec<(usize, Act)>,
        n: usize,
        /// A rename was done and answered an error. No client can know that, and none is asked to.
        lied: bool,
        /// The new content has the name, or had it.
        changed: bool,
        /// Something was written after that, which asks a full disk for room.
        late: bool,
        /// A rename or an unlink after that was not done.
        hindered: bool,
    }
    impl Server {
        fn step(&mut self, mut does: impl FnMut(&mut Self, bool)) -> bool {
            let act = self
                .acts
                .iter()
                .find(|a| a.0 == self.n)
                .map_or(Done, |a| a.1);
            self.n += 1;
            does(self, act != Fails);
            if act == DoneAndSaved {
                self.disk = self.live.clone();
            }
            matches!(act, Done | DoneAndSaved)
        }
    }
    impl Dir for Server {
        fn read(&mut self, name: &[u8]) -> Read {
            match self.live.get(name) {
                Some(c) if c == b"?" => Read::Unreadable,
                Some(c) => Read::Content(c.clone()),
                None => Read::Absent,
            }
        }
        fn write(&mut self, name: &[u8], content: &[u8]) -> bool {
            self.late |= self.changed;
            let wrote = self.step(|s, whole| {
                let part = if whole {
                    content
                } else {
                    &content[..content.len() / 2]
                };
                s.live.insert(name.to_vec(), part.to_vec());
            });
            wrote && self.sync()
        }
        fn rename(&mut self, from: &[u8], to: &[u8]) -> bool {
            let mut moved = false;
            let said = self.step(|s, done| {
                if done {
                    if let Some(c) = s.live.remove(from) {
                        s.live.insert(to.to_vec(), c);
                        moved = true;
                    }
                }
            });
            self.lied |= moved && !said;
            self.hindered |= self.changed && !said;
            self.changed |= moved && from == F.tmp;
            said && moved
        }
        fn unlink(&mut self, name: &[u8]) -> bool {
            let said = self.step(|s, done| {
                if done {
                    s.live.remove(name);
                }
            });
            self.hindered |= self.changed && !said;
            said
        }
        fn sync(&mut self) -> bool {
            self.step(|s, done| {
                if done {
                    s.disk = s.live.clone();
                }
            })
        }
    }

    const F: Kept = Kept {
        real: b"f",
        tmp: b"f.tmp",
        old: b"f.old",
    };

    /// Every way in which up to three of the first `STEPS` steps can go wrong, and a server that
    /// refuses everything for a while.
    fn every_server(mut check: impl FnMut(&[(usize, Act)])) {
        const STEPS: usize = 14;
        for from in 0..STEPS {
            for to in from..2 * STEPS {
                check(&(from..=to).map(|n| (n, Fails)).collect::<Vec<_>>());
            }
        }
        let one: Vec<(usize, Act)> = (0..STEPS)
            .flat_map(|n| [Fails, DoneButFails, DoneAndSaved].map(|a| (n, a)))
            .collect();
        check(&[]);
        for (i, a) in one.iter().enumerate() {
            check(&[*a]);
            for (j, b) in one
                .iter()
                .enumerate()
                .skip(i + 1)
                .filter(|(_, b)| b.0 != a.0)
            {
                check(&[*a, *b]);
                for c in one.iter().skip(j + 1).filter(|c| c.0 != b.0) {
                    check(&[*a, *b, *c]);
                }
            }
        }
    }

    type Files = BTreeMap<Vec<u8>, Vec<u8>>;

    fn real(m: &Files) -> Option<&[u8]> {
        m.get(F.real).map(|c| &c[..])
    }

    impl Server {
        fn new(old: Option<&[u8]>, acts: &[(usize, Act)]) -> Server {
            let live: Files = old.iter().map(|c| (F.real.to_vec(), c.to_vec())).collect();
            Server {
                disk: live.clone(),
                live,
                acts: acts.to_vec(),
                ..Default::default()
            }
        }
    }

    #[test]
    fn a_change_is_saved_or_taken_back() {
        let mut seen = [0usize; 5];
        for old in [None, Some(&b"the old content"[..])] {
            every_server(|acts| {
                let mut s = Server::new(old, acts);
                let got = replace(&mut s, F, b"new", Unread::Stays);
                for state in [real(&s.live), real(&s.disk)] {
                    assert!(state == old || state == Some(b"new"), "torn: {acts:?}");
                }
                if s.lied {
                    return;
                }
                assert!(!s.late, "a way back that needs room: {acts:?}");
                match got {
                    Ok(()) => {
                        seen[0] += 1;
                        assert_eq!(real(&s.disk), Some(&b"new"[..]), "{acts:?}");
                        assert_eq!(real(&s.live), real(&s.disk), "{acts:?}");
                        let gone = [F.tmp, F.old].iter().all(|n| !s.live.contains_key(*n));
                        assert!(gone || !acts.is_empty());
                    }
                    Err(Unsaved::Owed(mut debt)) => {
                        if debt.back {
                            seen[1] += 1;
                            assert_eq!(real(&s.live), old, "{acts:?}");
                        } else {
                            seen[2] += 1;
                            assert!(s.hindered, "not put back at once: {acts:?}");
                        }
                        // Before the next tries somebody else gets everything saved.
                        for _ in 0..3 {
                            s.disk = s.live.clone();
                            if settle(&mut s, F, &mut debt) {
                                break;
                            }
                            for state in [real(&s.live), real(&s.disk)] {
                                assert!(state == old || state == Some(b"new"), "torn: {acts:?}");
                            }
                            let copy = s.live.get(F.old).map(|c| &c[..]);
                            assert!(debt.back || s.lied || copy == old, "no copy: {acts:?}");
                        }
                        s.acts.clear();
                        assert!(settle(&mut s, F, &mut debt));
                        assert_eq!((real(&s.live), real(&s.disk)), (old, old), "{acts:?}");
                    }
                    Err(e) => {
                        seen[if e == Unsaved::Back { 3 } else { 4 }] += 1;
                        assert_ne!(e, Unsaved::Lost);
                        assert_eq!((real(&s.live), real(&s.disk)), (old, old), "{acts:?}");
                    }
                }
            });
        }
        assert!(
            seen.iter().all(|&n| n > 100),
            "a way out that no server led to: {seen:?}"
        );
    }

    #[test]
    fn a_file_that_cannot_be_read_is_replaced_only_if_the_caller_says_so() {
        let mut s = Server::new(Some(b"?"), &[]);
        assert_eq!(
            replace(&mut s, F, b"new", Unread::Stays),
            Err(Unsaved::Untouched)
        );
        assert_eq!((s.n, real(&s.live)), (0, Some(&b"?"[..])));
        assert_eq!(replace(&mut s, F, b"new", Unread::Goes), Ok(()));
        assert_eq!(real(&s.disk), Some(&b"new"[..]));
        let mut s = Server::new(Some(b"?"), &[(3, Fails)]);
        assert_eq!(replace(&mut s, F, b"new", Unread::Goes), Err(Unsaved::Lost));
        // Of one whose content is known there is something to put back.
        let mut s = Server::new(Some(b"?"), &[(5, Fails)]);
        assert_eq!(
            replace(&mut s, F, b"new", Unread::Is(b"known")),
            Err(Unsaved::Back)
        );
        assert_eq!(real(&s.disk), Some(&b"known"[..]));
    }

    #[test]
    fn a_start_forgets_what_a_power_cut_left() {
        let mut s = Server::new(Some(b"new"), &[]);
        for (name, left) in [(F.tmp, &b"never saved"[..]), (F.old, b"old")] {
            s.live.insert(name.to_vec(), left.to_vec());
        }
        s.disk = s.live.clone();
        forget(&mut s, F);
        for files in [&s.live, &s.disk] {
            assert_eq!((files.len(), real(files)), (1, Some(&b"new"[..])));
        }
        // With nothing there it costs no commit.
        let n = s.n;
        forget(&mut s, F);
        assert_eq!(s.n, n);
    }

    #[test]
    fn a_mark_has_one_name_or_the_other_for_whoever_saves_next() {
        let at = |files: &BTreeMap<Vec<u8>, Vec<u8>>, name: &[u8]| files.contains_key(name);
        every_server(|acts| {
            let mut s = Server::new(Some(b"mark"), acts);
            if turn(&mut s, F.real, b"founded") {
                for files in [&s.live, &s.disk] {
                    assert!(!at(files, F.real) && at(files, b"founded"), "{acts:?}");
                }
            } else if acts.iter().filter(|a| a.1 != DoneAndSaved).count() < 3 {
                // The change, and both ways back.
                assert!(at(&s.live, F.real), "{acts:?}");
            }
        });
        // With nothing to turn it does not say that it is done.
        let mut s = Server::new(None, &[]);
        assert!(!turn(&mut s, F.real, b"founded"));
        assert!(!at(&s.disk, b"founded"));
    }

    /// Two directories on one server that refuses every commit while it is `shut`.
    #[derive(Default)]
    struct Machine {
        dirs: BTreeMap<Vec<u8>, Pool>,
        clock: u64,
        said: Vec<String>,
    }
    #[derive(Default)]
    struct Pool {
        s: Server,
        shut: bool,
        /// How long a commit takes.
        takes: u64,
        spent: u64,
    }
    impl Dir for Pool {
        fn read(&mut self, name: &[u8]) -> Read {
            self.s.read(name)
        }
        fn write(&mut self, name: &[u8], content: &[u8]) -> bool {
            self.spent += self.takes;
            !self.shut && self.s.write(name, content)
        }
        fn rename(&mut self, from: &[u8], to: &[u8]) -> bool {
            self.s.rename(from, to)
        }
        fn unlink(&mut self, name: &[u8]) -> bool {
            self.s.unlink(name)
        }
        fn sync(&mut self) -> bool {
            self.spent += self.takes;
            !self.shut && self.s.sync()
        }
    }
    impl Host for Machine {
        type Dir = Pool;
        fn within<R>(&mut self, user: &[u8], f: impl FnOnce(&mut Pool) -> R) -> Option<R> {
            let d = self.dirs.get_mut(user)?;
            let r = f(d);
            self.clock += core::mem::take(&mut d.spent);
            Some(r)
        }
        fn now_ms(&mut self) -> u64 {
            self.clock
        }
        fn say(&mut self, line: &str) {
            self.said.push(line.to_string());
        }
    }

    /// The fifth step is the last sync of a change: it fails, and the pool takes nothing more.
    fn in_debt() -> (Machine, Owed) {
        let (mut m, mut owed) = (Machine::default(), Owed::new());
        for user in [&b""[..], b"cora"] {
            let mut d = Pool::default();
            d.s = Server::new(Some(b"old"), &[(5, Fails), (7, Fails)]);
            m.dirs.insert(user.to_vec(), d);
            assert!(!owed.replace(&mut m, user, F, b"new", Unread::Stays));
            m.dirs.get_mut(user).unwrap().shut = true;
        }
        let words = "the disk did not save f; the old one is not back yet";
        assert_eq!(m.said, [words, words]);
        (m, owed)
    }

    #[test]
    fn what_is_owed_comes_before_the_next_change() {
        let (mut m, mut owed) = in_debt();
        for d in m.dirs.values() {
            assert_eq!(real(&d.s.live), Some(&b"old"[..]));
        }
        // The one commit that the old content needs is refused once more, and the next ones are not.
        let d = m.dirs.get_mut(&b"cora"[..]).unwrap();
        (d.shut, d.s.acts) = (false, vec![(d.s.n, Fails)]);
        let before = d.s.n;
        // Nobody gets a try out of turn, however often they ask.
        assert!(!owed.settled(&mut m, b"cora", F));
        assert!(!owed.replace(&mut m, b"cora", F, b"newer", Unread::Stays));
        assert_eq!(m.dirs[&b"cora"[..]].s.n, before);
        m.clock += 1_000;
        assert!(!owed.replace(&mut m, b"cora", F, b"newer", Unread::Stays));
        assert_eq!(m.dirs[&b"cora"[..]].s.n, before + 1);
        assert_eq!(real(&m.dirs[&b"cora"[..]].s.live), Some(&b"old"[..]));
        m.clock += 1_000;
        assert!(owed.replace(&mut m, b"cora", F, b"newer", Unread::Stays));
        assert_eq!(real(&m.dirs[&b"cora"[..]].s.disk), Some(&b"newer"[..]));
        assert_eq!(m.said[2..], ["the old f is back"]);
        // The other one is owed as before, and a directory out of reach settles nothing.
        m.clock += 1_000;
        assert!(!owed.settled(&mut m, b"", F) && owed.settled(&mut m, b"cora", F));
        let own = m.dirs.remove(&b""[..]).unwrap();
        m.clock += 1_000;
        assert!(!owed.settled(&mut m, b"", F));
        m.dirs.insert(Vec::new(), Pool { shut: false, ..own });
        m.clock += 1_000;
        assert!(owed.settled(&mut m, b"", F));
        assert_eq!(real(&m.dirs[&b""[..]].s.disk), Some(&b"old"[..]));
        assert_eq!(owed.wait_ms(m.clock), None);
    }

    #[test]
    fn what_is_void_is_not_owed() {
        let (mut m, mut owed) = in_debt();
        m.dirs.values_mut().for_each(|d| d.shut = false);
        assert!(!owed.replace(&mut m, b"", F, b"newer", Unread::Stays));
        owed.void();
        assert_eq!(owed.wait_ms(m.clock), None);
        assert!(owed.replace(&mut m, b"", F, b"newer", Unread::Stays));
        assert_eq!(real(&m.dirs[&b""[..]].s.disk), Some(&b"newer"[..]));
    }

    #[test]
    fn a_debt_is_tried_again_and_costs_the_loop_a_tenth_of_its_time() {
        for (takes, wait) in [(0, 1_000), (70, 1_400), (900, 18_000), (20_000, 60_000)] {
            let (mut m, mut owed) = in_debt();
            assert_eq!(owed.wait_ms(m.clock), Some(1_000));
            m.dirs.values_mut().for_each(|d| d.takes = takes);
            m.clock += 999;
            owed.retry(&mut m);
            assert_eq!((owed.wait_ms(m.clock), owed.all.len()), (Some(1), 2));
            m.clock += 1;
            owed.retry(&mut m);
            assert_eq!(owed.wait_ms(m.clock), Some(wait), "{takes}");
            assert_eq!(owed.wait_ms(m.clock + wait + 5), Some(0));
            m.dirs.values_mut().for_each(|d| d.shut = false);
            m.clock += wait;
            owed.retry(&mut m);
            assert_eq!((owed.wait_ms(m.clock), owed.all.len()), (None, 0));
            let disks = m.dirs.values().map(|d| real(&d.s.disk));
            assert!(disks.eq([Some(&b"old"[..]); 2]));
        }
        // The change that broke off was the first try: four commits, all of them slow.
        let (mut m, mut owed) = (Machine::default(), Owed::new());
        let mut d = Pool::default();
        (d.s, d.takes) = (Server::new(Some(b"old"), &[(5, Fails), (7, Fails)]), 50);
        m.dirs.insert(Vec::new(), d);
        assert!(!owed.replace(&mut m, b"", F, b"new", Unread::Stays));
        assert_eq!(owed.wait_ms(m.clock), Some(2_000));
    }

    #[test]
    fn only_a_missing_name_is_absence() {
        assert_eq!(opened(0), Opened::File(0));
        assert_eq!(opened(7), Opened::File(7));
        assert_eq!(opened(-2), Opened::Absent);
        for errno in (1..200).filter(|&n| n != 2) {
            assert_eq!(opened(-errno), Opened::Unknown, "errno {errno}");
        }
        assert_eq!(opened(i64::MIN), Opened::Unknown);
    }
}
