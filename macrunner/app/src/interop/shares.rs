// The folders a person shares, as they are at this moment (docs/MAC-RUNNER.md 4.4). The app's menu
// changes the list while the guest's sessions are open. A folder that is stopped answers ESTALE from
// then on, open files of it too, and is not listed; one that is shared again is another folder to
// whoever had the first one open.
use std::collections::HashMap;
use std::os::fd::OwnedFd;
use std::path::Path;
use std::sync::{Arc, Mutex, MutexGuard, RwLock, RwLockReadGuard, RwLockWriteGuard, Weak};
use std::time::{SystemTime, UNIX_EPOCH};

use ninep::{E_NOENT, E_STALE};

use super::folder::{Own, Root};
use super::Share;

pub const MAX_SHARES: usize = 126;

pub type OpenRoot = Arc<Root>;

#[derive(Default)]
struct Held {
    /// The folder, from the first walk into the share that finds it.
    root: Option<OpenRoot>,
    /// What the sessions have open in it.
    files: HashMap<u64, Arc<OwnedFd>>,
    opened: u64,
    stopped: bool,
}

struct Entry {
    share: Share,
    barred: Option<Arc<Own>>,
    held: Mutex<Held>,
}

impl Entry {
    fn held(&self) -> MutexGuard<'_, Held> {
        self.held.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn stands(&self) -> bool {
        !self.held().stopped
    }

    fn root(&self) -> Result<OpenRoot, u32> {
        {
            let held = self.held();
            match &held.root {
                _ if held.stopped => return Err(E_STALE),
                Some(r) => return Ok(r.clone()),
                None => {}
            }
        }
        self.look()
    }

    /// What is at the share's path now, which is its root from here on: the folder may have been
    /// replaced, and its volume taken out and put back.
    fn look(&self) -> Result<OpenRoot, u32> {
        if !self.stands() {
            return Err(E_STALE);
        }
        // With no lock: the folder can be on a volume that does not answer, and neither the menu nor
        // another session waits for it.
        let found = self.open().map(Arc::new);
        let mut held = self.held();
        if held.stopped {
            return Err(E_STALE);
        }
        let before = std::mem::replace(&mut held.root, found.as_ref().ok().cloned());
        drop(held);
        drop(before);
        found
    }

    fn open(&self) -> Result<Root, u32> {
        let s = &self.share;
        let root = Root::open(&s.path, s.read_only, self.barred.clone())?;
        // Another volume of the same name is not what the person shared.
        if s.volume.is_some() && root.volume() != s.volume {
            return Err(E_NOENT);
        }
        Ok(root)
    }
}

/// A file or directory a session has open in a share. Once the share is stopped the descriptor is
/// closed, whether the guest gives its fid back or not.
pub struct Opened {
    entry: Arc<Entry>,
    key: u64,
    fd: Weak<OwnedFd>,
}

impl Opened {
    pub fn fd(&self) -> Result<Arc<OwnedFd>, u32> {
        self.fd.upgrade().ok_or(E_STALE)
    }
}

impl Drop for Opened {
    fn drop(&mut self) {
        let fd = self.entry.held().files.remove(&self.key);
        drop(fd);
    }
}

struct All {
    // In the order they were shared. A session knows a share by its place here, so one that is stopped
    // keeps it.
    entries: Vec<Arc<Entry>>,
    /// When the list last changed, as a file's time.
    changed: (u64, u64),
}

impl All {
    fn standing(&self, name: &str) -> Option<&Arc<Entry>> {
        let mut all = self.entries.iter();
        all.find(|e| e.stands() && e.share.name == name)
    }
}

pub struct Shares {
    all: RwLock<All>,
    /// The app's own directory, which no share reaches.
    barred: Option<Arc<Own>>,
}

fn now() -> (u64, u64) {
    let t = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    (t.as_secs(), t.subsec_nanos() as u64)
}

/// What a share that is stopped had open goes. A close can wait for a server that does not answer, so
/// neither the list nor the menu's thread waits for it.
fn stop(e: &Entry) {
    let mut held = e.held();
    let gone = std::mem::take(&mut *held);
    held.stopped = true;
    drop(held);
    let close = std::thread::Builder::new().name("a stopped share".into());
    // Without a thread to spare it is this one that waits.
    close.spawn(move || drop(gone)).ok();
}

impl Shares {
    /// `own` is the app's own directory, as the app was given it.
    pub fn new(shares: Vec<Share>, own: Option<&Path>) -> Result<Shares, String> {
        let barred = match own {
            Some(dir) => Some(Own::at(dir).map_err(|e| format!("{}: {e}", dir.display()))?),
            None => None,
        };
        let all = Shares {
            all: RwLock::new(All {
                entries: Vec::new(),
                changed: now(),
            }),
            barred: barred.map(Arc::new),
        };
        for s in shares {
            all.add(s)?;
        }
        Ok(all)
    }

    fn all(&self) -> RwLockReadGuard<'_, All> {
        self.all.read().unwrap_or_else(|e| e.into_inner())
    }

    fn all_mut(&self) -> RwLockWriteGuard<'_, All> {
        self.all.write().unwrap_or_else(|e| e.into_inner())
    }

    fn entry(&self, share: Share) -> Arc<Entry> {
        Arc::new(Entry {
            share,
            barred: self.barred.clone(),
            held: Mutex::default(),
        })
    }

    /// Is `path`, which has no link in it, the app's own directory or in it?
    pub fn bars(&self, path: &Path) -> bool {
        self.barred.as_ref().is_some_and(|own| own.holds(path))
    }

    pub fn add(&self, share: Share) -> Result<(), String> {
        let mut all = self.all_mut();
        if all.entries.iter().filter(|e| e.stands()).count() >= MAX_SHARES {
            return Err(format!("at most {MAX_SHARES} folders can be shared"));
        }
        if all.standing(&share.name).is_some() {
            return Err(format!("two shares are named '{}'", share.name));
        }
        all.entries.push(self.entry(share));
        all.changed = now();
        Ok(())
    }

    /// No request that comes after this reaches the folder. Whether there was one of that name.
    pub fn stop(&self, name: &str) -> bool {
        let mut all = self.all_mut();
        let Some(e) = all.standing(name) else {
            return false;
        };
        stop(e);
        all.changed = now();
        true
    }

    /// The same folder under the same name, and what the guest may do in it from now on.
    pub fn set_read_only(&self, name: &str, read_only: bool) -> bool {
        let mut all = self.all_mut();
        let Some(e) = all.standing(name) else {
            return false;
        };
        if e.share.read_only != read_only {
            let share = Share {
                read_only,
                ..e.share.clone()
            };
            stop(e);
            all.entries.push(self.entry(share));
            all.changed = now();
        }
        true
    }

    /// What is shared now, by name.
    pub fn list(&self) -> Vec<Share> {
        let of = |(_, share)| share;
        self.placed().into_iter().map(of).collect()
    }

    /// The same, each with its place.
    pub(super) fn placed(&self) -> Vec<(usize, Share)> {
        let all = self.all();
        let standing = all.entries.iter().enumerate().filter(|(_, e)| e.stands());
        let mut list: Vec<(usize, Share)> = standing.map(|(i, e)| (i, e.share.clone())).collect();
        list.sort_by(|a, b| a.1.name.cmp(&b.1.name));
        list
    }

    pub(super) fn find(&self, name: &[u8]) -> Option<usize> {
        let all = self.all();
        all.entries
            .iter()
            .position(|e| e.stands() && e.share.name.as_bytes() == name)
    }

    /// The name it has, or had.
    pub(super) fn name(&self, place: usize) -> String {
        self.all().entries[place].share.name.clone()
    }

    pub(super) fn stands(&self, place: usize) -> Result<(), u32> {
        match self.all().entries[place].stands() {
            true => Ok(()),
            false => Err(E_STALE),
        }
    }

    /// The share's root, opened now if it was not; the folder's errno if it cannot be.
    pub(super) fn root(&self, place: usize) -> Result<OpenRoot, u32> {
        let e = self.all().entries[place].clone();
        e.root()
    }

    /// The same for a walk that comes into the share: what is at its path now.
    pub(super) fn look(&self, place: usize) -> Result<OpenRoot, u32> {
        let e = self.all().entries[place].clone();
        e.look()
    }

    /// `fd`, open in the share for as long as the share stands and the session keeps what this gives.
    pub(super) fn opened(&self, place: usize, fd: OwnedFd) -> Result<Opened, u32> {
        let entry = self.all().entries[place].clone();
        let fd = Arc::new(fd);
        let mut held = entry.held();
        if held.stopped {
            return Err(E_STALE);
        }
        let key = held.opened;
        held.opened += 1;
        let weak = Arc::downgrade(&fd);
        held.files.insert(key, fd);
        drop(held);
        Ok(Opened {
            entry,
            key,
            fd: weak,
        })
    }

    pub(super) fn changed(&self) -> (u64, u64) {
        self.all().changed
    }
}
