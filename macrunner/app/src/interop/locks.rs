// POSIX record locks on the shared folders' files, arbitrated among the guest's lock owners. The
// kernel names each owner in its Tlock (client_id and proc_id) and leaves the arbitration to the
// server; every guest owner is this one Mac process, so the host's own fcntl locks could not tell
// two guest owners apart. One table serves every channel, since two sessions may lock one file.
use std::collections::HashMap;
use std::sync::Mutex;

use ninep::{
    P9_LOCK_BLOCKED, P9_LOCK_SUCCESS, P9_LOCK_TYPE_RDLCK, P9_LOCK_TYPE_UNLCK, P9_LOCK_TYPE_WRLCK,
};

use super::folder::FileId;

/// Who holds a lock: the session, and the owner the kernel named in it. Two sessions never share
/// an owner.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Owner {
    pub session: u64,
    pub client: Vec<u8>,
    pub proc_id: u32,
}

#[derive(Clone, Debug)]
struct Lock {
    owner: Owner,
    write: bool,
    start: u64,
    /// Exclusive; u64::MAX reaches past any offset (a length of 0 is "to the end, and beyond").
    end: u64,
    /// The fid the lock came through: its clunk lets the lock go, as closing a descriptor does.
    fid: u32,
    /// The share it came through. With the share stopped the owner reaches the file no more, to unlock
    /// it either, and the lock is nobody's.
    share: Option<usize>,
}

/// What a Tlock or a Tgetlock asks for: a lock's type, and its range (a length of 0 is "to the end, and
/// beyond").
#[derive(Clone, Copy)]
pub struct Ask {
    pub kind: u8,
    pub start: u64,
    pub length: u64,
}

impl Ask {
    fn range(&self) -> (u64, u64) {
        let end = if self.length == 0 {
            u64::MAX
        } else {
            self.start.saturating_add(self.length)
        };
        (self.start, end)
    }
}

/// What a lock is asked through: the fid, and the share its file is in.
#[derive(Clone, Copy)]
pub struct Through {
    pub fid: u32,
    pub share: Option<usize>,
}

/// A conflicting lock, as Rgetlock reports it.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Holder {
    pub write: bool,
    pub start: u64,
    pub length: u64,
    pub proc_id: u32,
    pub client: Vec<u8>,
}

/// The locks there are at most, a session's among them: half of that.
const LOCKS_MAX: usize = 8192;

#[derive(Default)]
pub struct Locks {
    files: Mutex<HashMap<FileId, Vec<Lock>>>,
}

fn overlaps(a: (u64, u64), b: (u64, u64)) -> bool {
    a.0 < b.1 && b.0 < a.1
}

// Take `owner`'s locks out of [start, end), keeping the parts outside it.
fn carve(locks: &mut Vec<Lock>, owner: &Owner, start: u64, end: u64) {
    let mut kept = Vec::with_capacity(locks.len() + 1);
    for l in locks.drain(..) {
        if l.owner != *owner || !overlaps((l.start, l.end), (start, end)) {
            kept.push(l);
            continue;
        }
        if l.start < start {
            kept.push(Lock {
                end: start,
                ..l.clone()
            });
        }
        if l.end > end {
            kept.push(Lock { start: end, ..l });
        }
    }
    *locks = kept;
}

fn release(files: &mut HashMap<FileId, Vec<Lock>>, gone: impl Fn(&Lock) -> bool) {
    files.retain(|_, locks| {
        locks.retain(|l| !gone(l));
        !locks.is_empty()
    });
}

// Whether so many more are too many, for all or for one session.
fn full(files: &HashMap<FileId, Vec<Lock>>, session: u64, more: usize) -> bool {
    let all = files.values().flatten();
    let own = all.clone().filter(|l| l.owner.session == session);
    all.count() + more > LOCKS_MAX || own.count() + more > LOCKS_MAX / 2
}

impl Locks {
    fn conflict<'a>(
        locks: &'a [Lock],
        owner: &Owner,
        write: bool,
        r: (u64, u64),
    ) -> Option<&'a Lock> {
        locks
            .iter()
            .find(|l| l.owner != *owner && (write || l.write) && overlaps((l.start, l.end), r))
    }

    /// A Tlock: P9_LOCK_SUCCESS, or P9_LOCK_BLOCKED when another owner's lock is in the way (the
    /// kernel tries again for a waiting lock); None when there is no room for what it leaves. An
    /// unknown type is refused by the caller.
    pub fn lock(
        &self,
        file: FileId,
        owner: &Owner,
        ask: Ask,
        by: Through,
        stands: impl Fn(usize) -> bool,
    ) -> Option<u8> {
        let (kind, r) = (ask.kind, ask.range());
        let mut files = self.files.lock().unwrap_or_else(|e| e.into_inner());
        let nobodys = |l: &Lock| !l.share.is_none_or(&stands);
        let locks = files.entry(file).or_default();
        locks.retain(|l| !nobodys(l));
        // One that has parts on both sides of the range becomes two, for an unlock as well.
        let splits = |l: &&Lock| l.owner == *owner && l.start < r.0 && r.1 < l.end;
        let more = locks.iter().filter(splits).count() + usize::from(kind != P9_LOCK_TYPE_UNLCK);
        if more > 0 && full(&files, owner.session, more) {
            // Those of a stopped share may be on files that nobody asks about.
            release(&mut files, nobodys);
            if full(&files, owner.session, more) {
                return None;
            }
        }
        let locks = files.entry(file).or_default();
        match kind {
            P9_LOCK_TYPE_UNLCK => carve(locks, owner, r.0, r.1),
            P9_LOCK_TYPE_RDLCK | P9_LOCK_TYPE_WRLCK => {
                let write = kind == P9_LOCK_TYPE_WRLCK;
                if Self::conflict(locks, owner, write, r).is_some() {
                    return Some(P9_LOCK_BLOCKED);
                }
                carve(locks, owner, r.0, r.1);
                locks.push(Lock {
                    owner: owner.clone(),
                    write,
                    start: r.0,
                    end: r.1,
                    fid: by.fid,
                    share: by.share,
                });
            }
            _ => {}
        }
        if locks.is_empty() {
            files.remove(&file);
        }
        Some(P9_LOCK_SUCCESS)
    }

    /// A Tgetlock: the first other owner's lock that the lock asked for would meet, or none.
    pub fn test(
        &self,
        file: FileId,
        owner: &Owner,
        ask: Ask,
        stands: impl Fn(usize) -> bool,
    ) -> Option<Holder> {
        if ask.kind == P9_LOCK_TYPE_UNLCK {
            return None;
        }
        let mut files = self.files.lock().unwrap_or_else(|e| e.into_inner());
        let locks = files.get_mut(&file)?;
        locks.retain(|l| l.share.is_none_or(&stands));
        let l = Self::conflict(locks, owner, ask.kind == P9_LOCK_TYPE_WRLCK, ask.range())?;
        Some(Holder {
            write: l.write,
            start: l.start,
            length: if l.end == u64::MAX {
                0
            } else {
                l.end - l.start
            },
            proc_id: l.owner.proc_id,
            client: l.owner.client.clone(),
        })
    }

    /// Every lock a session took through `fid` goes (the fid's clunk).
    pub fn release_fid(&self, session: u64, fid: u32) {
        self.release(|l| l.owner.session == session && l.fid == fid);
    }

    /// Every lock of a session goes (its channel closed, or its Tversion began it again).
    pub fn release_session(&self, session: u64) {
        self.release(|l| l.owner.session == session);
    }

    fn release(&self, gone: impl Fn(&Lock) -> bool) {
        release(
            &mut self.files.lock().unwrap_or_else(|e| e.into_inner()),
            gone,
        );
    }

    #[cfg(test)]
    fn held(&self, file: FileId) -> Vec<(u64, u64, bool, u32)> {
        let files = self.files.lock().unwrap();
        let mut v: Vec<_> = files
            .get(&file)
            .map(|ls| {
                ls.iter()
                    .map(|l| (l.start, l.end, l.write, l.owner.proc_id))
                    .collect()
            })
            .unwrap_or_default();
        v.sort();
        v
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const F: FileId = (1, 2);

    fn owner(session: u64, proc_id: u32) -> Owner {
        Owner {
            session,
            client: b"thylacine".to_vec(),
            proc_id,
        }
    }

    fn of(kind: u8, (start, length): (u64, u64)) -> Ask {
        Ask {
            kind,
            start,
            length,
        }
    }

    fn lock(t: &Locks, o: &Owner, kind: u8, r: (u64, u64), fid: u32) -> u8 {
        let by = Through { fid, share: None };
        t.lock(F, o, of(kind, r), by, |_| true).unwrap()
    }

    #[test]
    fn a_lock_goes_with_its_share() {
        let t = Locks::default();
        let (a, b) = (owner(1, 10), owner(1, 11));
        let at = |fid, share| Through { fid, share: Some(share) };
        let w = of(P9_LOCK_TYPE_WRLCK, (0, 0));
        assert_eq!(t.lock(F, &a, w, at(1, 0), |_| true), Some(P9_LOCK_SUCCESS));
        assert_eq!(t.lock(F, &b, w, at(2, 1), |_| true), Some(P9_LOCK_BLOCKED));
        assert!(t.test(F, &b, w, |_| true).is_some());
        assert_eq!(t.test(F, &b, w, |s| s != 0), None);
        assert_eq!(
            t.lock(F, &b, w, at(2, 1), |s| s != 0),
            Some(P9_LOCK_SUCCESS)
        );
        assert_eq!(t.held(F), vec![(0, u64::MAX, true, 11)]);
    }

    #[test]
    fn a_session_has_so_many_locks_and_no_more() {
        let t = Locks::default();
        let (a, b, other) = (owner(1, 10), owner(1, 11), owner(2, 10));
        let ask = |o: &Owner, file: u64, kind: u8, r: (u64, u64)| {
            let by = Through {
                fid: 1,
                share: None,
            };
            t.lock((1, file), o, of(kind, r), by, |_| true)
        };
        let (w, un) = (P9_LOCK_TYPE_WRLCK, P9_LOCK_TYPE_UNLCK);
        // One lock, and every other byte of it unlocked: each unlock leaves one more.
        assert_eq!(ask(&a, 0, w, (0, 0)), Some(P9_LOCK_SUCCESS));
        let split = |i: u64| ask(&a, 0, un, (2 * i + 1, 1));
        let done = (0..LOCKS_MAX as u64)
            .take_while(|&i| split(i).is_some())
            .count();
        assert_eq!(done, LOCKS_MAX / 2 - 1);
        // Nothing of the session's gets through, in another file or for another owner; what frees does.
        assert_eq!((ask(&b, 1, w, (0, 1)), ask(&a, 0, w, (3, 1))), (None, None));
        assert_eq!(
            ask(&other, 1, w, (0, 1)),
            Some(P9_LOCK_SUCCESS),
            "another session's"
        );
        assert_eq!(ask(&a, 0, un, (0, 1)), Some(P9_LOCK_SUCCESS));
        assert_eq!(ask(&b, 2, w, (0, 1)), Some(P9_LOCK_SUCCESS));
        assert_eq!(ask(&a, 0, un, (0, 0)), Some(P9_LOCK_SUCCESS));
        assert!(t.held((1, 0)).is_empty());
        assert_eq!(ask(&a, 0, w, (0, 0)), Some(P9_LOCK_SUCCESS));
    }

    #[test]
    fn a_stopped_shares_locks_take_no_room() {
        let t = Locks::default();
        let o = owner(1, 10);
        let ask = |file: u64, share: usize, stopped: Option<usize>| {
            let by = Through {
                fid: 1,
                share: Some(share),
            };
            let what = of(P9_LOCK_TYPE_WRLCK, (0, 1));
            t.lock((1, file), &o, what, by, |s| Some(s) != stopped)
        };
        let half = LOCKS_MAX as u64 / 2;
        assert!((0..half).all(|i| ask(i, 0, None) == Some(P9_LOCK_SUCCESS)));
        assert_eq!(ask(half, 1, None), None);
        assert_eq!(ask(half, 1, Some(0)), Some(P9_LOCK_SUCCESS));
        assert_eq!(t.files.lock().unwrap().len(), 1);
    }

    #[test]
    fn all_the_sessions_have_so_many_locks_between_them() {
        let t = Locks::default();
        let ask = |session: u64, i: u64| {
            let by = Through {
                fid: 1,
                share: None,
            };
            let o = owner(session, 10);
            let what = of(P9_LOCK_TYPE_RDLCK, (i, 1));
            t.lock((1, i % 64), &o, what, by, |_| true)
        };
        let half = LOCKS_MAX as u64 / 2;
        for session in [1, 2] {
            assert!((0..half).all(|i| ask(session, i) == Some(P9_LOCK_SUCCESS)));
        }
        assert_eq!(ask(3, 0), None);
        t.release_session(1);
        assert_eq!(ask(3, 0), Some(P9_LOCK_SUCCESS));
    }

    #[test]
    fn readers_share_and_a_writer_waits_for_them() {
        let t = Locks::default();
        let (a, b, c) = (owner(1, 10), owner(1, 11), owner(1, 12));
        assert_eq!(
            lock(&t, &a, P9_LOCK_TYPE_RDLCK, (0, 100), 1),
            P9_LOCK_SUCCESS
        );
        assert_eq!(
            lock(&t, &b, P9_LOCK_TYPE_RDLCK, (50, 100), 2),
            P9_LOCK_SUCCESS
        );
        assert_eq!(lock(&t, &c, P9_LOCK_TYPE_WRLCK, (99, 1), 3), P9_LOCK_BLOCKED);
        // Past both readers the writer has its range.
        assert_eq!(
            lock(&t, &c, P9_LOCK_TYPE_WRLCK, (150, 0), 3),
            P9_LOCK_SUCCESS
        );
        assert_eq!(
            lock(&t, &a, P9_LOCK_TYPE_RDLCK, (1000, 1), 1),
            P9_LOCK_BLOCKED,
            "to the end means beyond"
        );
    }

    #[test]
    fn an_owner_never_conflicts_with_itself_and_its_new_lock_replaces_the_old() {
        let t = Locks::default();
        let a = owner(1, 10);
        assert_eq!(
            lock(&t, &a, P9_LOCK_TYPE_RDLCK, (0, 100), 1),
            P9_LOCK_SUCCESS
        );
        assert_eq!(
            lock(&t, &a, P9_LOCK_TYPE_WRLCK, (20, 10), 1),
            P9_LOCK_SUCCESS
        );
        assert_eq!(
            t.held(F),
            vec![(0, 20, false, 10), (20, 30, true, 10), (30, 100, false, 10)]
        );
    }

    #[test]
    fn an_unlock_takes_out_a_middle_and_keeps_the_ends() {
        let t = Locks::default();
        let (a, b) = (owner(1, 10), owner(1, 11));
        lock(&t, &a, P9_LOCK_TYPE_WRLCK, (0, 100), 1);
        assert_eq!(
            lock(&t, &a, P9_LOCK_TYPE_UNLCK, (40, 20), 1),
            P9_LOCK_SUCCESS
        );
        assert_eq!(t.held(F), vec![(0, 40, true, 10), (60, 100, true, 10)]);
        assert_eq!(
            lock(&t, &b, P9_LOCK_TYPE_WRLCK, (40, 20), 2),
            P9_LOCK_SUCCESS
        );
        assert_eq!(lock(&t, &b, P9_LOCK_TYPE_WRLCK, (39, 1), 2), P9_LOCK_BLOCKED);
        // Another owner's unlock touches nothing of a's.
        lock(&t, &b, P9_LOCK_TYPE_UNLCK, (0, 0), 2);
        assert_eq!(t.held(F), vec![(0, 40, true, 10), (60, 100, true, 10)]);
    }

    #[test]
    fn the_same_owner_in_two_sessions_is_two_owners() {
        let t = Locks::default();
        assert_eq!(
            lock(&t, &owner(1, 10), P9_LOCK_TYPE_WRLCK, (0, 0), 1),
            P9_LOCK_SUCCESS
        );
        assert_eq!(
            lock(&t, &owner(2, 10), P9_LOCK_TYPE_RDLCK, (0, 1), 1),
            P9_LOCK_BLOCKED
        );
    }

    #[test]
    fn test_names_the_lock_in_the_way_and_none_when_the_way_is_clear() {
        let t = Locks::default();
        let (a, b) = (owner(1, 10), owner(1, 11));
        lock(&t, &a, P9_LOCK_TYPE_WRLCK, (10, 0), 1);
        assert_eq!(
            t.test(F, &b, of(P9_LOCK_TYPE_RDLCK, (0, 20)), |_| true),
            Some(Holder {
                write: true,
                start: 10,
                length: 0,
                proc_id: 10,
                client: b"thylacine".to_vec()
            })
        );
        assert_eq!(
            t.test(F, &b, of(P9_LOCK_TYPE_RDLCK, (0, 10)), |_| true),
            None
        );
        assert_eq!(
            t.test(F, &a, of(P9_LOCK_TYPE_WRLCK, (0, 0)), |_| true),
            None,
            "its own lock is never in its way"
        );
        assert_eq!(
            t.test((9, 9), &b, of(P9_LOCK_TYPE_WRLCK, (0, 0)), |_| true),
            None
        );
    }

    #[test]
    fn a_clunk_lets_its_fids_locks_go_and_a_session_end_lets_all_go() {
        let t = Locks::default();
        let (a, b) = (owner(1, 10), owner(2, 20));
        lock(&t, &a, P9_LOCK_TYPE_WRLCK, (0, 10), 1);
        lock(&t, &a, P9_LOCK_TYPE_WRLCK, (20, 10), 2);
        lock(&t, &b, P9_LOCK_TYPE_RDLCK, (40, 10), 1);
        t.release_fid(1, 1);
        assert_eq!(t.held(F), vec![(20, 30, true, 10), (40, 50, false, 20)]);
        t.release_session(1);
        assert_eq!(t.held(F), vec![(40, 50, false, 20)]);
        t.release_session(2);
        assert!(
            t.files.lock().unwrap().is_empty(),
            "a file with no lock keeps no entry"
        );
    }
}
