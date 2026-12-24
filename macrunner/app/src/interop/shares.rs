// The folders a person shares, as they are at this moment (docs/MAC-RUNNER.md 4.4). The app's menu
// changes the list while the guest's sessions are open. A folder that is stopped answers ESTALE from
// then on, open files of it too, and is not listed; one that is shared again is another folder to
// whoever had the first one open.
use std::sync::{Arc, Mutex, MutexGuard, RwLock, RwLockReadGuard, RwLockWriteGuard};
use std::time::{SystemTime, UNIX_EPOCH};

use ninep::E_STALE;

use super::folder::Root;
use super::Share;

pub const MAX_SHARES: usize = 126;

/// A share's folder, opened, and the device it is on.
pub type OpenRoot = Arc<(Root, u64)>;

enum Held {
    /// Not opened yet: the first walk into the share that finds the folder does it.
    No,
    Open(OpenRoot),
    /// Not shared any more.
    Stopped,
}

struct Entry {
    share: Share,
    held: Mutex<Held>,
}

impl Entry {
    fn new(share: Share) -> Arc<Entry> {
        Arc::new(Entry {
            share,
            held: Mutex::new(Held::No),
        })
    }

    fn held(&self) -> MutexGuard<'_, Held> {
        self.held.lock().unwrap_or_else(|e| e.into_inner())
    }

    fn stands(&self) -> bool {
        !matches!(*self.held(), Held::Stopped)
    }

    fn stop(&self) {
        *self.held() = Held::Stopped;
    }

    fn root(&self) -> Result<OpenRoot, u32> {
        match &*self.held() {
            Held::Open(r) => return Ok(r.clone()),
            Held::Stopped => return Err(E_STALE),
            Held::No => {}
        }
        // With no lock: the folder can be on a volume that does not answer, and neither the menu nor
        // another session waits for it.
        let root = Root::open(&self.share.path, self.share.read_only)?;
        let dev = root.lstat(&[])?.st_dev as u32 as u64;
        let mut held = self.held();
        match &*held {
            // Another session was first.
            Held::Open(r) => Ok(r.clone()),
            Held::Stopped => Err(E_STALE),
            Held::No => {
                let r = Arc::new((root, dev));
                *held = Held::Open(r.clone());
                Ok(r)
            }
        }
    }
}

struct All {
    // In the order they were shared. A session knows a share by its place here, so one that is stopped
    // keeps it.
    entries: Vec<Arc<Entry>>,
    /// When the list last changed, as a file's time.
    changed: (u64, u64),
}

pub struct Shares(RwLock<All>);

fn now() -> (u64, u64) {
    let t = SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .unwrap_or_default();
    (t.as_secs(), t.subsec_nanos() as u64)
}

impl Shares {
    pub fn new(shares: Vec<Share>) -> Result<Shares, String> {
        let all = Shares(RwLock::new(All {
            entries: Vec::new(),
            changed: now(),
        }));
        for s in shares {
            all.add(s)?;
        }
        Ok(all)
    }

    fn all(&self) -> RwLockReadGuard<'_, All> {
        self.0.read().unwrap_or_else(|e| e.into_inner())
    }

    fn all_mut(&self) -> RwLockWriteGuard<'_, All> {
        self.0.write().unwrap_or_else(|e| e.into_inner())
    }

    pub fn add(&self, share: Share) -> Result<(), String> {
        let mut all = self.all_mut();
        let standing = || all.entries.iter().filter(|e| e.stands());
        if standing().count() >= MAX_SHARES {
            return Err(format!("at most {MAX_SHARES} folders can be shared"));
        }
        if standing().any(|e| e.share.name == share.name) {
            return Err(format!("two shares are named '{}'", share.name));
        }
        all.entries.push(Entry::new(share));
        all.changed = now();
        Ok(())
    }

    /// No request that comes after this reaches the folder. Whether there was one of that name.
    pub fn stop(&self, name: &str) -> bool {
        let mut all = self.all_mut();
        let found = all
            .entries
            .iter()
            .find(|e| e.stands() && e.share.name == name);
        let Some(e) = found else { return false };
        e.stop();
        all.changed = now();
        true
    }

    /// The same folder under the same name, and what the guest may do in it from now on.
    pub fn set_read_only(&self, name: &str, read_only: bool) -> bool {
        let mut all = self.all_mut();
        let found = all
            .entries
            .iter()
            .find(|e| e.stands() && e.share.name == name);
        let Some(e) = found else { return false };
        if e.share.read_only != read_only {
            let share = Share {
                read_only,
                ..e.share.clone()
            };
            e.stop();
            all.entries.push(Entry::new(share));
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

    pub(super) fn changed(&self) -> (u64, u64) {
        self.all().changed
    }
}
