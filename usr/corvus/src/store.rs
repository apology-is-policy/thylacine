//! What corvus may conclude from the open of a file it keeps, and how such a file gets a new
//! content.

use alloc::format;
use alloc::string::String;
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
    /// For a line on the console: the file, and the user whose it is.
    fn of(&self, user: &[u8]) -> String {
        match user {
            [] => format!("{}", self.real.escape_ascii()),
            _ => format!("{} of {}", self.real.escape_ascii(), user.escape_ascii()),
        }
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

/// Give the file `f` the content `new`. A crash leaves the one content or the other, whole. Ok
/// says whether the old content is gone for good: `clear`.
///
/// An error means that the change was not made. But a server keeps what it could not save, and
/// saves it with the next thing that it can save for anybody. So the old content is on the disk
/// under a name of its own before the change is made, and has only to be renamed back: that needs
/// no commit, and less room than to write it again. A server without that much refuses the rename
/// too, and has done nothing then.
pub fn replace(d: &mut impl Dir, f: Kept, new: &[u8], unread: Unread) -> Result<bool, Unsaved> {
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
        return Ok(clear(d, f));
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

/// Have nothing under `f.old`, on the disk too. An old wrap opens with an old passphrase, so this
/// does not wait for the next commit.
fn clear(d: &mut impl Dir, f: Kept) -> bool {
    d.unlink(f.old) && d.sync()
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
/// True: nothing of it is left.
pub fn forget(d: &mut impl Dir, f: Kept) -> bool {
    let mut there = false;
    let mut gone = true;
    for name in [f.tmp, f.old] {
        if !matches!(d.read(name), Read::Absent) {
            there = true;
            gone &= d.unlink(name);
        }
    }
    !there || d.sync() && gone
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

/// The most generations of files that are kept under one name.
const ASIDE_MAX: u32 = 99;

/// Free `names` for new files: what lies there gets a number behind its name, the first one that is
/// free for all of `names`, so that what belongs together has one number. 0: nothing was there. Err: it
/// was not done, and nothing may be made there. All have their own names then, on the disk too, or
/// one of them may still have the number that is given.
pub fn set_aside(d: &mut impl Dir, names: &[&[u8]]) -> Result<u32, u32> {
    let mut absent = |name: &[u8]| matches!(d.read(name), Read::Absent);
    let there: Vec<&[u8]> = names.iter().copied().filter(|n| !absent(n)).collect();
    if there.is_empty() {
        return Ok(0);
    }
    let free = |n: &u32| names.iter().all(|name| absent(&numbered(name, *n)));
    let Some(n) = (1..=ASIDE_MAX).find(free) else {
        return Err(0);
    };
    for (i, name) in there.iter().enumerate() {
        if d.rename(name, &numbered(name, n)) {
            continue;
        }
        // All or none, and the last one may have moved for all that it says.
        let mut back = true;
        for moved in &there[..=i] {
            let _ = d.rename(&numbered(moved, n), moved);
            back &= !matches!(d.read(moved), Read::Absent);
        }
        return Err(if d.sync() && back { 0 } else { n });
    }
    Ok(n)
}

fn numbered(name: &[u8], n: u32) -> Vec<u8> {
    [name, format!(".{n}").as_bytes()].concat()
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
/// starts with the one content or the other. `left` are the files whose old content could not be
/// removed, after a change that was saved or at a start: that is tried again too, and holds nothing up.
pub struct Owed {
    all: Vec<(Vec<u8>, Kept, Debt)>,
    left: Vec<(Vec<u8>, Kept)>,
    tried_ms: u64,
    wait_ms: u64,
}

impl Owed {
    pub const fn new() -> Owed {
        Owed {
            all: Vec::new(),
            left: Vec::new(),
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
        let got = h.within(user, |d| replace(d, f, new, unread));
        if !matches!(got, None | Some(Err(Unsaved::Untouched | Unsaved::Lost))) {
            // `f.old` is this change's now, and may be the one whole copy.
            self.left.retain(|l| (&l.0[..], l.1) != (user, f));
        }
        let then = match got {
            Some(Ok(gone)) => {
                if !gone {
                    self.stays(h, start, user, f);
                }
                return true;
            }
            None | Some(Err(Unsaved::Untouched)) => return false,
            Some(Err(Unsaved::Back)) => "the old one is back",
            Some(Err(Unsaved::Lost)) => "the old one could not be read",
            Some(Err(Unsaved::Owed(debt))) => {
                self.all.push((user.to_vec(), f, debt));
                self.tried(h, start);
                "the old one is not back yet"
            }
        };
        h.say(&format!("the disk did not save {}; {}", f.of(user), then));
        false
    }

    /// Remove what a power cut left beside a file of `user`, or of nobody, that was read (`forget`).
    /// What the disk does not let go of is tried again with the rest.
    pub fn leftover(&mut self, h: &mut impl Host, user: &[u8], f: Kept) {
        let start = h.now_ms();
        if h.within(user, |d| forget(d, f)) != Some(true) {
            self.stays(h, start, user, f);
        }
    }

    fn stays(&mut self, h: &mut impl Host, start: u64, user: &[u8], f: Kept) {
        // The clock is that of what is owed already: this does not put a debt off.
        if self.all.is_empty() && self.left.is_empty() {
            self.tried(h, start);
        }
        self.left.push((user.to_vec(), f));
        h.say(&format!(
            "the old {} is not gone from the disk yet",
            f.of(user)
        ));
    }

    /// How long the server loop may wait before the next try. None: nothing is owed.
    pub fn wait_ms(&self, now: u64) -> Option<u64> {
        let since = now.saturating_sub(self.tried_ms);
        let any = !(self.all.is_empty() && self.left.is_empty());
        any.then(|| self.wait_ms.saturating_sub(since))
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
                h.say(&format!("the old {} is back", f.of(user)));
            }
            !back
        });
        self.left.retain(|(user, f)| {
            // It may have gone from the server and not from the disk.
            let gone = h.within(user, |d| forget(d, *f) && d.sync()) == Some(true);
            if gone {
                h.say(&format!("the old {} is gone", f.of(user)));
            }
            !gone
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
    use std::string::ToString;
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
        let (mut seen, mut left) = ([0usize; 5], 0);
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
                    Ok(said) => {
                        seen[0] += 1;
                        assert_eq!(real(&s.disk), Some(&b"new"[..]), "{acts:?}");
                        assert_eq!(real(&s.live), real(&s.disk), "{acts:?}");
                        let gone = |m: &Files| ![F.tmp, F.old].iter().any(|n| m.contains_key(*n));
                        assert!(!said || gone(&s.live) && gone(&s.disk), "{acts:?}");
                        assert!(said || !acts.is_empty());
                        left += usize::from(!said);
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
            seen.iter().all(|&n| n > 100) && left > 100,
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
        assert_eq!(replace(&mut s, F, b"new", Unread::Goes), Ok(true));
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
        assert!(forget(&mut s, F));
        for files in [&s.live, &s.disk] {
            assert_eq!((files.len(), real(files)), (1, Some(&b"new"[..])));
        }
        // With nothing there it costs no commit.
        let n = s.n;
        assert!(forget(&mut s, F));
        assert_eq!(s.n, n);
        // It says whether all is gone, from the disk too.
        every_server(|acts| {
            let mut s = Server::new(Some(b"new"), acts);
            for name in [F.tmp, F.old] {
                s.live.insert(name.to_vec(), b"left".to_vec());
            }
            s.disk = s.live.clone();
            if forget(&mut s, F) {
                assert_eq!((s.live.len(), s.disk.len()), (1, 1), "{acts:?}");
            }
        });
    }

    #[test]
    fn nothing_that_was_there_is_lost_to_what_is_made_anew() {
        let (a, b) = (&b"keys"[..], &b"phrase"[..]);
        let has = |files: &Files, c: &[u8]| files.values().filter(|v| v[..] == *c).count();
        for there in [&[a][..], &[b], &[a, b]] {
            let mut whole = 0;
            every_server(|acts| {
                let mut s = Server::new(None, acts);
                for name in there {
                    s.live.insert(name.to_vec(), [b"old ", *name].concat());
                }
                s.disk = s.live.clone();
                let got = set_aside(&mut s, &[a, b]);
                let own = |files: &Files| there.iter().all(|name| files.contains_key(*name));
                if got.is_ok() {
                    whole += 1;
                    assert!(got == Ok(1) && !s.live.contains_key(a) && !s.live.contains_key(b));
                } else if got == Err(0) {
                    assert!(own(&s.live) && own(&s.disk), "{acts:?}");
                } else {
                    // It took two refusals.
                    assert!(
                        got == Err(1) && acts.iter().filter(|a| a.1 != DoneAndSaved).count() > 1
                    );
                }
                for (files, name) in [&s.live, &s.disk]
                    .iter()
                    .flat_map(|f| there.iter().map(move |n| (f, n)))
                {
                    assert_eq!(has(files, &[b"old ", *name].concat()), 1, "{acts:?}");
                }
            });
            assert!(whole > 100);
        }
        // What was set aside together has one number, and no number is given twice.
        let mut s = Server::new(None, &[]);
        assert_eq!((set_aside(&mut s, &[a, b]), s.n), (Ok(0), 0));
        for (round, names) in [&[a][..], &[a, b], &[b], &[a, b]].iter().enumerate() {
            for name in *names {
                s.live.insert(name.to_vec(), vec![round as u8]);
            }
            assert_eq!(set_aside(&mut s, &[a, b]), Ok(round as u32 + 1));
        }
        let of = |n: &str| s.live.get(n.as_bytes()).map(|c| c[0]);
        assert_eq!(
            ["keys.1", "keys.2", "keys.3", "keys.4"].map(of),
            [Some(0), Some(1), None, Some(3)]
        );
        assert_eq!(
            ["phrase.1", "phrase.2", "phrase.3", "phrase.4"].map(of),
            [None, Some(1), Some(2), Some(3)]
        );
        // One that cannot be read is there, and with every number taken nothing is moved.
        s.live.insert(a.to_vec(), b"?".to_vec());
        for n in 5..=ASIDE_MAX {
            s.live.insert(numbered(b, n), Vec::new());
        }
        let n = s.n;
        assert_eq!((set_aside(&mut s, &[a, b]), s.n), (Err(0), n));
        s.live.remove(&numbered(b, 7));
        assert_eq!(set_aside(&mut s, &[a, b]), Ok(7));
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
        let words = |file| format!("the disk did not save {file}; the old one is not back yet");
        assert_eq!(m.said, [words("f"), words("f of cora")]);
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
        assert_eq!(m.said[2..], ["the old f of cora is back"]);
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

    /// The sixth step takes the old content away, and the seventh has that on the disk.
    #[test]
    fn an_old_copy_that_stays_is_tried_again_and_holds_nothing_up() {
        for at in [6, 7] {
            let (mut m, mut owed) = (Machine::default(), Owed::new());
            let mut d = Pool::default();
            d.s = Server::new(Some(b"old"), &[(at, Fails)]);
            m.dirs.insert(b"cora".to_vec(), d);
            assert!(owed.replace(&mut m, b"cora", F, b"new", Unread::Stays));
            let disk = |m: &Machine| m.dirs[&b"cora"[..]].s.disk.clone();
            assert_eq!((real(&disk(&m)), disk(&m).len()), (Some(&b"new"[..]), 2));
            assert_eq!(m.said, ["the old f of cora is not gone from the disk yet"]);
            assert_eq!(owed.wait_ms(m.clock), Some(1_000));
            // The next change does not wait for it, and one that is owed keeps its only copy.
            assert!(owed.settled(&mut m, b"cora", F));
            let d = m.dirs.get_mut(&b"cora"[..]).unwrap();
            d.s.acts = vec![
                (d.s.n + 5, Fails),
                (d.s.n + 6, Fails),
                (d.s.n + 7, Fails),
                (d.s.n + 8, Fails),
                (d.s.n + 9, Fails),
            ];
            assert!(!owed.replace(&mut m, b"cora", F, b"newer", Unread::Stays));
            assert!(owed.left.is_empty() && owed.all.len() == 1);
            m.dirs.get_mut(&b"cora"[..]).unwrap().s.acts.clear();
            m.clock += 1_000;
            owed.retry(&mut m);
            assert_eq!(real(&disk(&m)), Some(&b"new"[..]));
            // One that stays goes at the next try.
            let d = m.dirs.get_mut(&b"cora"[..]).unwrap();
            d.s.acts = vec![(d.s.n + at, Fails)];
            assert!(owed.replace(&mut m, b"cora", F, b"last", Unread::Stays));
            m.clock += 999;
            owed.retry(&mut m);
            assert_eq!(disk(&m).len(), 2);
            m.clock += 1;
            owed.retry(&mut m);
            assert_eq!((real(&disk(&m)), disk(&m).len()), (Some(&b"last"[..]), 1));
            assert_eq!(
                m.said.last().map(|s| &s[..]),
                Some("the old f of cora is gone")
            );
            assert_eq!(owed.wait_ms(m.clock), None);
        }
    }

    #[test]
    fn what_a_start_cannot_remove_is_said_and_tried_again() {
        // The unlink is refused, or the sync behind it.
        let left = |at| {
            let mut d = Pool::default();
            d.s = Server::new(Some(b"new"), &[(at, Fails)]);
            d.s.live.insert(F.old.to_vec(), b"old".to_vec());
            d.s.disk = d.s.live.clone();
            d
        };
        for at in [0, 1] {
            let (mut m, mut owed) = (Machine::default(), Owed::new());
            m.dirs.insert(b"cora".to_vec(), left(at));
            owed.leftover(&mut m, b"cora", F);
            assert_eq!(m.said, ["the old f of cora is not gone from the disk yet"]);
            assert_eq!(owed.wait_ms(m.clock), Some(1_000));
            m.clock += 1_000;
            owed.retry(&mut m);
            assert_eq!(m.said[1..], ["the old f of cora is gone"]);
            let s = &m.dirs[&b"cora"[..]].s;
            for files in [&s.live, &s.disk] {
                assert_eq!((files.len(), real(files)), (1, Some(&b"new"[..])));
            }
            assert_eq!(owed.wait_ms(m.clock), None);
            // Where nothing is left nothing is said.
            owed.leftover(&mut m, b"cora", F);
            assert_eq!((m.said.len(), owed.wait_ms(m.clock)), (2, None));
        }
        // One that comes while something else is owed does not put that off.
        let (mut m, mut owed) = in_debt();
        m.dirs.insert(b"dora".to_vec(), left(0));
        m.clock += 999;
        owed.leftover(&mut m, b"dora", F);
        assert_eq!((m.said.len(), owed.wait_ms(m.clock)), (3, Some(1)));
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
