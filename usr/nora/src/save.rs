//! Saving a text, and keeping one whose editor has to end without its user.
//!
//! A file is written over in place. A rename would be whole or nothing, but a name need not stand
//! for the file of its own directory: it may be bound to another, or lie in a union, and a new file
//! under it would take the place of one that nobody has read. In place the old text goes before the
//! new one is on the disk, so the new one is put there first, in a file of its own beside it. That
//! one goes when the save is done, and stays, and is named, when it broke off: at once, or by the
//! next editor that opens the file, by whichever name. In a session that has other files bound, or
//! where only the working directory took the copy, it is found from there alone.
//!
//! So a save is three commits of the file's server: the copy, the file, and that the copy is gone.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;

/// Which file it is, and which content of it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Stamp {
    pub dev: u64,
    pub path: u64,
    /// 0 with a server that counts none: then the length and the time have to tell.
    pub vers: u32,
    pub len: u64,
    pub mtime: u64,
}

impl Stamp {
    pub fn same_file(&self, other: &Stamp) -> bool {
        (self.dev, self.path) == (other.dev, other.path)
    }
}

/// Stands for a content where two are compared. It guards against accidents: whoever could make a
/// file with the digest of another can write that file anyway.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Digest {
    len: u64,
    hash: u64,
}

impl Digest {
    pub fn of(data: &[u8]) -> Digest {
        // FNV-1a.
        let step = |h: u64, b: &u8| (h ^ u64::from(*b)).wrapping_mul(0x100_0000_01b3);
        Digest {
            len: data.len() as u64,
            hash: data.iter().fold(0xcbf2_9ce4_8422_2325, step),
        }
    }
}

/// The name of a file from the root, with no link left in it.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct Real {
    pub name: String,
    /// The name that was asked for is that of a link, which has this name itself.
    pub link: Option<String>,
}

/// What the names lead to now.
pub trait Sight {
    /// Where `path` leads. If nothing is there, a link to nothing included, it is the name that a
    /// file made there would have. None: nobody can say.
    fn real(&self, path: &str) -> Option<Real>;
    /// None: nothing is there, or its server does not say what.
    fn at(&self, path: &str) -> Option<Stamp>;
    /// None: it is no file, or cannot be read.
    fn text(&self, path: &str) -> Option<Digest>;
    /// What is at a name that a copy of this user would have.
    fn copy(&self, path: &str) -> Found;
}

/// Where others can make files too, not all of such a name are copies.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Found {
    Nothing,
    /// No file, or not this user's.
    Foreign,
    Own {
        text: Digest,
        mtime: u64,
    },
}

/// A file as it was when a text came from it, or went into it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Known {
    /// None: its server does not say.
    pub stamp: Option<Stamp>,
    /// None: a save broke off, and nobody knows what is there.
    pub text: Option<Digest>,
}

impl Known {
    pub fn of(text: &str, stamp: Option<Stamp>) -> Known {
        Known {
            stamp,
            text: Some(Digest::of(text.as_bytes())),
        }
    }

    /// Whether the file at `path`, which is `there` now, has the same content still. A stamp moves
    /// with a chmod and with a new link too, so another one is only a reason to look. So is one
    /// without a version, which a second change in the same second need not move.
    pub fn still(&self, path: &str, there: Option<Stamp>, sight: &dyn Sight) -> bool {
        let same = self.stamp.is_some() && self.stamp == there;
        if same && there.is_some_and(|s| s.vers != 0) {
            return true;
        }
        match self.text.zip(sight.text(path)) {
            Some((had, has)) => had == has,
            None => same,
        }
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Kind {
    Absent,
    Exists,
    /// The server does not know the call.
    Unknown,
    Full,
    /// Said before anything was done to the file.
    Refused,
    Other,
}

pub struct Error {
    pub kind: Kind,
    pub text: String,
}

/// A file that is there. No `stamp`: its server does not say.
pub struct There {
    pub stamp: Option<Stamp>,
    /// It holds what was written to it, as a device or a pipe does not.
    pub plain: bool,
}

/// The calls that a save is made of.
pub trait Files {
    type File;
    /// What is at `path`, if it may be written. Changes nothing.
    fn look(&mut self, path: &str) -> Result<There, Error>;
    /// Make a file that is not there; a private one is its owner's alone.
    fn make(&mut self, path: &str, private: bool) -> Result<Self::File, Error>;
    /// Open a file without its content.
    fn empty(&mut self, path: &str) -> Result<Self::File, Error>;
    fn write(&mut self, f: &mut Self::File, data: &[u8]) -> Result<(), Error>;
    fn sync(&mut self, f: &mut Self::File) -> Result<(), Error>;
    fn stamp(&mut self, f: &Self::File) -> Option<Stamp>;
    fn remove(&mut self, path: &str) -> Result<(), Error>;
    /// Have on the disk what the directory of `path` holds, whichever server has it.
    fn settle(&mut self, path: &str) -> Result<(), Error>;
}

/// Where the editor runs.
#[derive(Default)]
pub struct Here {
    pub home: Option<String>,
    pub cwd: Option<String>,
}

impl Here {
    /// The name of `path` from the root, as it is spelled: a link in it stays one.
    fn whole(&self, path: &str) -> String {
        let dir = match &self.cwd {
            _ if path.starts_with('/') => "",
            Some(cwd) => cwd,
            None => return path.to_string(),
        };
        let mut whole: Vec<&str> = Vec::new();
        for part in dir.split('/').chain(path.split('/')) {
            match part {
                "" | "." => {}
                ".." => drop(whole.pop()),
                _ => whole.push(part),
            }
        }
        whole.iter().flat_map(|p| ["/", *p]).collect()
    }
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Saved {
    OnDisk,
    /// The server has the bytes and knows no fsync: a variable in /env, a control file.
    Taken,
}

/// A copy of a text that no other file had for sure.
#[derive(Clone, Debug, PartialEq, Eq)]
pub struct Spare {
    pub name: String,
    pub text: Digest,
    /// The file that it is a copy for.
    pub of: String,
}

/// With the words for the user, whole.
#[derive(Debug, PartialEq, Eq)]
pub enum Failed {
    /// The file has the text that it had.
    Untouched(String),
    /// No file of this name has the text, or it may have a part.
    Unsaved {
        why: String,
        /// What it is now, or was when it was last seen.
        now: Option<Stamp>,
        spare: Option<Spare>,
    },
}

/// The words for a save that did not begin.
pub fn not_saved(path: &str, why: &str) -> String {
    format!("not saved: {path}: {why}")
}

/// The words for one that broke off. The row shows their beginning, and that is what to do.
fn broke_off(path: &str, spare: Option<&Spare>, why: &str) -> String {
    let first = match spare {
        Some(spare) => format!("not saved; the text is in {}; ", spare.name),
        None => String::from("not saved: "),
    };
    format!("{first}{path} may be incomplete: {why}")
}

/// The words for a copy that an earlier editor left, the newest of `more` and itself. Whether its
/// text was saved since, nobody knows.
pub fn found(path: &str, name: &str, more: usize) -> String {
    match more {
        0 => format!("another text of {path} is in {name}"),
        _ => format!("{} other texts of {path}, the newest in {name}", more + 1),
    }
}

fn fill<F: Files>(files: &mut F, f: &mut F::File, data: &[u8]) -> Result<Saved, Error> {
    files.write(f, data)?;
    match files.sync(f) {
        Ok(()) => Ok(Saved::OnDisk),
        Err(e) if e.kind == Kind::Unknown => Ok(Saved::Taken),
        Err(e) => Err(e),
    }
}

const MIXED: &str = "somebody else wrote it too";

/// Whether the file has this text and no other. Two editors that empty one file and write it at
/// once leave a mixture, and no call fails. A file that cannot be read back has its length.
fn arrived<F: Sight>(files: &F, path: &str, now: Option<Stamp>, data: &[u8]) -> bool {
    match files.text(path) {
        Some(text) => text == Digest::of(data),
        None => !now.is_some_and(|s| s.len != data.len() as u64),
    }
}

/// The directory of `path`, with its `/`.
fn dir_of(path: &str) -> &str {
    &path[..path.rfind('/').map_or(0, |i| i + 1)]
}

/// Remove copies that nobody needs, and have that on the disk: a power cut brings a copy back whose
/// removal nobody has saved, and one day later its text is another one than the file's. A copy can
/// lie with another server than its file.
fn discard<F: Files>(files: &mut F, copies: impl IntoIterator<Item = String>) {
    let mut left: Vec<String> = Vec::new();
    for copy in copies {
        let gone = files.remove(&copy).is_ok();
        if gone && !left.iter().any(|c| dir_of(c) == dir_of(&copy)) {
            left.push(copy);
        }
    }
    for copy in left {
        let _ = files.settle(&copy);
    }
}

/// The copies that a good save of `path` has made needless go.
fn tidy<F: Files + Sight>(files: &mut F, path: &str, own: Option<Spare>, spares: &[Spare]) {
    let mut gone: Vec<String> = own.into_iter().map(|s| s.name).collect();
    for spare in spares.iter().filter(|s| s.of == path) {
        // One with another content by now is somebody else's.
        if files.text(&spare.name) == Some(spare.text) {
            gone.push(spare.name.clone());
        }
    }
    discard(files, gone);
}

/// Put `data` into the file `path`. Of a file that is there `may` says whether it may go, and if
/// not, why. Of `spares`, the copies known so far, those of this file go when it is saved.
pub fn save<F: Files + Sight>(
    files: &mut F,
    path: &str,
    here: &Here,
    data: &[u8],
    spares: &[Spare],
    may: impl Fn(Option<Stamp>) -> Result<(), String>,
) -> Result<(Saved, Option<Stamp>), Failed> {
    let untouched = |why: String| Failed::Untouched(not_saved(path, &why));
    let there = match files.look(path) {
        Ok(there) => there,
        Err(e) if e.kind == Kind::Absent => match files.make(path, false) {
            Ok(f) => return first_text(files, path, f, data, spares),
            // A link to nothing, or somebody was faster.
            Err(e) if e.kind == Kind::Exists => There {
                stamp: None,
                plain: true,
            },
            Err(e) => return Err(nowhere(path, &e.text)),
        },
        Err(e) => return Err(untouched(e.text)),
    };
    may(there.stamp).map_err(untouched)?;
    let mut spare = None;
    if there.plain {
        for base in places(path, files.real(path).as_ref(), here) {
            match aside(files, &base.name, "save", data) {
                Aside::At(name, Saved::OnDisk) => {
                    let (text, of) = (Digest::of(data), path.to_string());
                    spare = Some(Spare { name, text, of });
                }
                // Where nothing is ever on a disk there is nothing to save it from.
                Aside::At(name, Saved::Taken) => drop(files.remove(&name)),
                Aside::NoPlace => continue,
                Aside::Failed(why) => return Err(untouched(why)),
            }
            break;
        }
    }
    if let Some(copy) = &spare {
        // To make it was a commit of the whole pool, and somebody may have written the file since.
        let now = match files.look(path) {
            Ok(now) => Ok(now.stamp),
            Err(e) if e.kind == Kind::Absent => Ok(None),
            Err(e) => Err(e.text),
        };
        if let Err(why) = now.and_then(&may) {
            discard(files, Some(copy.name.clone()));
            return Err(untouched(why));
        }
    }
    let (why, now) = match files.empty(path) {
        Ok(mut f) => {
            let how = fill(files, &mut f, data);
            let now = files.stamp(&f);
            match how {
                Ok(Saved::Taken) => {
                    tidy(files, path, spare, &[]);
                    return Ok((Saved::Taken, now));
                }
                Ok(how) if !there.plain || arrived(files, path, now, data) => {
                    tidy(files, path, spare, spares);
                    return Ok((how, now));
                }
                Ok(_) => (MIXED.to_string(), now),
                Err(e) => (e.text, now),
            }
        }
        Err(e) if matches!(e.kind, Kind::Refused | Kind::Absent) => {
            discard(files, spare.map(|s| s.name));
            return Err(untouched(e.text));
        }
        // The content may be gone all the same.
        Err(e) => (e.text, files.look(path).ok().and_then(|there| there.stamp)),
    };
    Err(Failed::Unsaved {
        why: broke_off(path, spare.as_ref(), &why),
        now: now.or(there.stamp),
        spare,
    })
}

/// No file has the text, and none is in its place.
fn nowhere(path: &str, why: &str) -> Failed {
    Failed::Unsaved {
        why: not_saved(path, why),
        now: None,
        spare: None,
    }
}

fn first_text<F: Files + Sight>(
    files: &mut F,
    path: &str,
    mut f: F::File,
    data: &[u8],
    spares: &[Spare],
) -> Result<(Saved, Option<Stamp>), Failed> {
    let why = match fill(files, &mut f, data) {
        Ok(how) => {
            let now = files.stamp(&f);
            if how == Saved::Taken {
                return Ok((how, now));
            }
            if arrived(files, path, now, data) {
                tidy(files, path, None, spares);
                return Ok((how, now));
            }
            MIXED.to_string()
        }
        Err(e) if files.remove(path).is_ok() => return Err(nowhere(path, &e.text)),
        Err(e) => e.text,
    };
    Err(Failed::Unsaved {
        why: broke_off(path, None, &why),
        now: files.stamp(&f),
        spare: None,
    })
}

/// The most bytes that a file server takes in one name.
const NAME_MAX: usize = 255;
/// The most that `aside` puts behind a name.
const LONGEST_END: &str = ".nora-save-99";

/// A name from which a copy gets its own.
#[derive(Debug, PartialEq, Eq)]
struct Base {
    name: String,
    /// The copies of no other file have it.
    alone: bool,
}

/// `leaf` in the directory `dir`. Of one that is too long the end stays, behind a number that is
/// made of all of it: two that differ at the beginning alone do not get one name.
fn base(dir: &str, leaf: &str) -> Base {
    const MOST: usize = NAME_MAX - LONGEST_END.len();
    let mut name = format!("{dir}{leaf}");
    if leaf.len() > MOST {
        let mark = format!("{:016x}=", Digest::of(leaf.as_bytes()).hash);
        let mut start = leaf.len() - (MOST - mark.len());
        while !leaf.is_char_boundary(start) {
            start += 1;
        }
        name = format!("{dir}{mark}{}", &leaf[start..]);
    }
    Base { name, alone: true }
}

/// The whole name of a file as one name in a directory: `%` for every `/`, and a `=` before each
/// `%` and `=` that it has itself, so that no other file gets the same.
fn flat(whole: &str) -> String {
    let mut flat = String::with_capacity(whole.len());
    for c in whole.chars() {
        if matches!(c, '%' | '=') {
            flat.push('=');
        }
        flat.push(if c == '/' { '%' } else { c });
    }
    flat
}

/// Where the copies of a file go, the best place first: beside it, at home, in the working
/// directory. In a directory that is not its own a copy has the whole name of its file, so that the
/// next editor knows whose it is. Those of a link lie beside the file that it leads to, where who
/// opens that one finds them, and beside the link itself where nothing else takes a file.
fn places(path: &str, real: Option<&Real>, here: &Here) -> Vec<Base> {
    let link = real.and_then(|r| r.link.as_deref());
    let path = real.filter(|_| link.is_some()).map_or(path, |r| &r.name);
    let leaf = path.rsplit('/').next().unwrap_or("");
    let dir = &path[..path.len() - leaf.len()];
    let leaf = if leaf.is_empty() { "unnamed" } else { leaf };
    let whole = match real {
        Some(real) => real.name.clone(),
        None => here.whole(&format!("{}{}", dir, leaf)),
    };
    let flat = flat(&whole);
    let mut all = vec![base(dir, leaf)];
    let mut also = |dir: &str| {
        let mut to = base(&format!("{}/", dir.trim_end_matches('/')), &flat);
        to.alone = whole.starts_with('/');
        if !all.contains(&to) {
            all.push(to);
        }
    };
    if let Some(home) = &here.home {
        also(home);
    }
    if let (Some(cwd), false) = (&here.cwd, dir.is_empty()) {
        also(cwd);
    }
    if let Some(link) = link {
        let (dir, leaf) = link.split_at(link.rfind('/').map_or(0, |i| i + 1));
        let to = base(dir, leaf);
        if !all.contains(&to) {
            all.push(to);
        }
    }
    all
}

/// The names of the copies of one kind, in the order in which they are taken.
fn names<'a>(base: &'a str, word: &'a str) -> impl Iterator<Item = String> + 'a {
    (1..100).map(move |n| match n {
        1 => format!("{}.nora-{}", base, word),
        _ => format!("{}.nora-{}-{}", base, word, n),
    })
}

enum Aside {
    At(String, Saved),
    /// No new file can be made here.
    NoPlace,
    /// One could be, and it did not take the text; or there is no room for one.
    Failed(String),
}

/// Put `data` into a new file, `base` with a word of ours behind it. One that is there already
/// stays: it may be the only whole text of an earlier day.
fn aside<F: Files>(files: &mut F, base: &str, word: &str, data: &[u8]) -> Aside {
    for to in names(base, word) {
        let failed = |e: Error| Aside::Failed(format!("{}: {}", to, e.text));
        let mut f = match files.make(&to, true) {
            Ok(f) => f,
            Err(e) if e.kind == Kind::Exists => continue,
            Err(e) if e.kind == Kind::Full => return failed(e),
            Err(_) => return Aside::NoPlace,
        };
        return match fill(files, &mut f, data) {
            Ok(how) => Aside::At(to, how),
            Err(e) => {
                let _ = files.remove(&to);
                failed(e)
            }
        };
    }
    Aside::NoPlace
}

/// What an earlier editor left of the text of a file.
#[derive(Debug, Default, PartialEq, Eq)]
pub struct Left {
    /// Copies for a save that was done all the same, or that did not begin.
    pub spares: Vec<Spare>,
    /// The newest copy with a text that the file does not have.
    pub other: Option<String>,
    /// How many such texts there are besides that one.
    pub more: usize,
}

/// So many names in a row without a copy, and there is none behind them: the number of a copy that
/// went is free while a later one is still there.
const GAP: usize = 3;

/// Look for copies of the text of `path`, whose content is `data`. Changes nothing.
pub fn left_over(sight: &dyn Sight, path: &str, here: &Here, data: Option<&[u8]>) -> Left {
    let own = data.map(Digest::of);
    let mut left = Left::default();
    let mut newest = 0;
    let mut others: Vec<Digest> = Vec::new();
    let real = sight.real(path);
    let mut bases = places(path, real.as_ref(), here);
    // A link that led to nothing had its copies under its own name, and a save can have made its
    // file.
    if let Some(link) = real.and_then(|r| r.link) {
        for base in places(&link, None, here) {
            if !bases.contains(&base) {
                bases.push(base);
            }
        }
    }
    for base in bases.iter().filter(|b| b.alone) {
        for word in ["save", "kept"] {
            let mut gone = 0;
            for name in names(&base.name, word) {
                let found = sight.copy(&name);
                gone = if found == Found::Nothing { gone + 1 } else { 0 };
                if gone == GAP {
                    break;
                }
                let Found::Own { text, mtime } = found else {
                    continue;
                };
                if Some(text) == own || text.len == 0 {
                    // A text that was kept was named to its user, who may want it.
                    if word == "save" {
                        let of = path.to_string();
                        left.spares.push(Spare { name, text, of });
                    }
                    continue;
                }
                if !others.contains(&text) {
                    others.push(text);
                }
                if left.other.is_none() || mtime >= newest {
                    newest = mtime;
                    left.other = Some(name);
                }
            }
        }
    }
    left.more = others.len().saturating_sub(1);
    left
}

#[derive(Debug, PartialEq, Eq)]
pub enum Kept {
    OnDisk(String),
    Taken(String),
    Lost,
}

/// Keep a text whose editor ends without its user in a new file, on a disk if one takes it. It is
/// named from the root: who reads that may be somewhere else.
pub fn keep<F: Files + Sight>(files: &mut F, path: Option<&str>, here: &Here, data: &[u8]) -> Kept {
    let path = path.filter(|p| !p.is_empty());
    let real = path.and_then(|p| files.real(p));
    let path = match &real {
        Some(real) => real.name.clone(),
        None => here.whole(path.unwrap_or("unnamed")),
    };
    let mut taken = None;
    for base in places(&path, real.as_ref(), here) {
        match aside(files, &base.name, "kept", data) {
            Aside::At(to, Saved::OnDisk) => {
                discard(files, taken);
                return Kept::OnDisk(to);
            }
            Aside::At(to, Saved::Taken) if taken.is_none() => taken = Some(to),
            Aside::At(to, Saved::Taken) => discard(files, Some(to)),
            Aside::NoPlace | Aside::Failed(_) => {}
        }
    }
    taken.map_or(Kept::Lost, Kept::Taken)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::collections::BTreeMap;

    /// What becomes of one call at the server.
    #[derive(Clone, Copy, PartialEq, Debug)]
    enum Act {
        Done,
        /// Not done.
        Refused,
        /// Not done, or done in part.
        Fails,
        NoRoom,
        /// Done, and an error all the same.
        DoneButFails,
        /// Done, and then somebody else has everything saved.
        DoneAndSaved,
    }
    use Act::*;

    type Dir = BTreeMap<String, Vec<u8>>;

    /// A file server: what it would answer, and what the disk has. The call `n` goes as `acts`
    /// says for it, every other one well.
    #[derive(Default)]
    struct Server {
        live: Dir,
        disk: Dir,
        /// The disk after every call: what a power cut would leave.
        past: Vec<Dir>,
        vers: BTreeMap<String, u32>,
        acts: Vec<(usize, Act)>,
        n: usize,
        /// Where nothing can be made, and where no fsync is known.
        closed: &'static [&'static str],
        syncless: &'static [&'static str],
        /// The call that emptied the file, and whether a disk had the new text by then.
        emptied: Option<(usize, bool)>,
        no_place: usize,
        /// What takes a text and keeps none.
        devices: &'static [&'static str],
        /// What somebody else who saves the same file in the same moment makes of the text.
        both: Option<fn(&mut Vec<u8>)>,
        /// Whoever looks a second time finds that somebody else has written the file.
        meanwhile: bool,
        looks: usize,
        /// Not this user's.
        foreign: &'static [&'static str],
        /// The file did not say what it is after it was emptied.
        unseen: bool,
        /// A file was made, or was not removed, and the answer was an error.
        litter: bool,
        /// What lies here is another server's, which saves for itself.
        apart: &'static [&'static str],
        /// The links: of files, and with a `/` at the end of directories.
        links: &'static [(&'static str, &'static str)],
    }

    impl Server {
        fn new(files: &[(&str, &[u8])], acts: &[(usize, Act)]) -> Server {
            let live: Dir = files
                .iter()
                .map(|f| (f.0.to_string(), f.1.to_vec()))
                .collect();
            Server {
                disk: live.clone(),
                live,
                acts: acts.to_vec(),
                ..Default::default()
            }
        }

        fn call(&mut self, does: impl FnOnce(&mut Self, Act)) -> Result<(), Error> {
            let act = self.acts.iter().find(|a| a.0 == self.n);
            let act = act.map_or(Done, |a| a.1);
            self.n += 1;
            does(self, act);
            if act == DoneAndSaved {
                self.disk = self.live.clone();
            }
            self.past.push(self.disk.clone());
            let kind = match act {
                Done | DoneAndSaved => return Ok(()),
                Refused => Kind::Refused,
                NoRoom => Kind::Full,
                Fails | DoneButFails => Kind::Other,
            };
            Err(error(kind))
        }

        /// The server of `path` saves all that it has.
        fn commit(&mut self, path: &str) {
            let apart = |n: &str| self.apart.iter().any(|a| n.starts_with(a));
            let here = apart(path);
            self.disk.retain(|n, _| apart(n) != here);
            let has = self.live.iter().filter(|f| apart(f.0) == here);
            self.disk.extend(has.map(|(n, t)| (n.clone(), t.clone())));
        }

        fn put(&mut self, name: &str, data: &[u8]) {
            self.live.insert(name.to_string(), data.to_vec());
            *self.vers.entry(name.to_string()).or_default() += 1;
        }

        fn stamp_of(&self, name: &str) -> Option<Stamp> {
            let vers = self.vers.get(name).copied().unwrap_or(0);
            Some(Stamp {
                dev: 1,
                path: Digest::of(name.as_bytes()).hash,
                vers,
                len: self.live.get(name)?.len() as u64,
                mtime: vers.into(),
            })
        }

        /// The name behind a link.
        fn to(&self, path: &str) -> String {
            for (from, to) in self.links {
                match path.strip_prefix(from) {
                    Some(leaf) if leaf.is_empty() || from.ends_with('/') => {
                        return format!("{to}{leaf}");
                    }
                    _ => {}
                }
            }
            path.to_string()
        }

        fn asides(&self) -> Vec<&str> {
            let names = self.live.keys().map(|n| n.as_str());
            names.filter(|n| n.contains(".nora-")).collect()
        }
    }

    fn error(kind: Kind) -> Error {
        Error {
            kind,
            text: "why".to_string(),
        }
    }

    fn done(act: Act) -> bool {
        matches!(act, Done | DoneButFails | DoneAndSaved)
    }

    impl Files for Server {
        type File = String;
        fn look(&mut self, path: &str) -> Result<There, Error> {
            let path = &*self.to(path);
            self.looks += 1;
            if self.meanwhile && self.looks == 2 {
                self.put(path, b"of somebody else");
            }
            let r = self.call(|_, _| {});
            self.unseen = r.is_err() && self.emptied.is_some();
            r?;
            match self.stamp_of(path) {
                None => Err(error(Kind::Absent)),
                stamp => Ok(There {
                    stamp,
                    plain: !self.devices.iter().any(|d| *d == path),
                }),
            }
        }
        fn make(&mut self, path: &str, private: bool) -> Result<String, Error> {
            assert_eq!(private, path.contains(".nora-"));
            let link = self.links.iter().any(|l| l.0 == path);
            let path = &*self.to(path);
            let closed = self.closed.iter().any(|c| path.starts_with(c));
            let there = link || self.live.contains_key(path);
            let r = self.call(|s, act| {
                if done(act) && !there && !closed {
                    s.put(path, b"");
                    s.litter |= act == DoneButFails;
                }
            });
            let r = match r {
                Ok(()) if there => return Err(error(Kind::Exists)),
                Ok(()) if closed => Err(error(Kind::Refused)),
                r => r,
            };
            self.no_place += usize::from(r.is_err());
            r.map(|()| path.to_string())
        }
        fn empty(&mut self, path: &str) -> Result<String, Error> {
            let path = &*self.to(path);
            let kept = |d: &Dir| d.iter().any(|f| f.0.contains(".nora-") && f.1 == NEW);
            self.emptied = Some((self.n, kept(&self.disk)));
            self.call(|s, act| {
                if done(act) {
                    s.put(path, b"");
                }
            })?;
            Ok(path.to_string())
        }
        fn write(&mut self, f: &mut String, data: &[u8]) -> Result<(), Error> {
            self.call(|s, act| {
                if act != Refused {
                    let part = if done(act) {
                        data.len()
                    } else {
                        data.len() / 2
                    };
                    s.put(f, &data[..part]);
                }
            })
        }
        fn sync(&mut self, f: &mut String) -> Result<(), Error> {
            if self.syncless.iter().any(|c| f.starts_with(c)) {
                return Err(error(Kind::Unknown));
            }
            if let Some(mix) = self.both.filter(|_| !f.contains(".nora-")) {
                mix(self.live.get_mut(f).unwrap());
            }
            self.call(|s, act| {
                if done(act) {
                    s.commit(f);
                }
            })
        }
        fn settle(&mut self, path: &str) -> Result<(), Error> {
            self.call(|s, act| {
                if done(act) {
                    s.commit(path);
                }
            })
        }
        fn stamp(&mut self, f: &String) -> Option<Stamp> {
            self.stamp_of(f)
        }
        fn remove(&mut self, path: &str) -> Result<(), Error> {
            let path = &*self.to(path);
            self.call(|s, act| {
                if done(act) {
                    s.live.remove(path);
                } else {
                    s.litter = true;
                }
            })
        }
    }

    impl Sight for Server {
        /// Of a name that does not begin at the root this one does not know where it leads.
        fn real(&self, path: &str) -> Option<Real> {
            let to = self.to(path);
            let (dir, leaf) = path.split_at(path.rfind('/')? + 1);
            let own = format!("{}{leaf}", self.to(dir));
            let real = match (to == own, self.live.contains_key(&to)) {
                (false, true) => Real {
                    name: to,
                    link: Some(own),
                },
                _ => Real {
                    name: own,
                    link: None,
                },
            };
            path.starts_with('/').then_some(real)
        }
        fn at(&self, path: &str) -> Option<Stamp> {
            self.stamp_of(&self.to(path))
        }
        fn text(&self, path: &str) -> Option<Digest> {
            self.live.get(&self.to(path)).map(|t| Digest::of(t))
        }
        fn copy(&self, path: &str) -> Found {
            match (self.at(path), self.text(path)) {
                _ if self.foreign.contains(&path) => Found::Foreign,
                (Some(Stamp { mtime, .. }), Some(text)) => Found::Own { text, mtime },
                _ => Found::Nothing,
            }
        }
    }

    const OLD: &[u8] = b"the text of yesterday";
    const NEW: &[u8] = b"what is typed today";

    fn here() -> Here {
        Here {
            home: Some("/home/m".to_string()),
            cwd: Some("/w".to_string()),
        }
    }

    fn untouched(why: &str) -> Failed {
        Failed::Untouched(why.to_string())
    }

    /// Every way in which up to three of the first `STEPS` calls can go wrong.
    fn every_server(mut check: impl FnMut(&[(usize, Act)])) {
        const STEPS: usize = 13;
        let acts = [Refused, Fails, NoRoom, DoneButFails, DoneAndSaved];
        let one: Vec<(usize, Act)> = (0..STEPS).flat_map(|n| acts.map(|a| (n, a))).collect();
        check(&[]);
        for (i, a) in one.iter().enumerate() {
            check(&[*a]);
            for (j, b) in one.iter().enumerate().skip(i + 1) {
                if a.0 == b.0 {
                    continue;
                }
                check(&[*a, *b]);
                for c in one.iter().skip(j + 1).filter(|c| c.0 != b.0) {
                    check(&[*a, *b, *c]);
                }
            }
        }
    }

    #[test]
    fn a_text_is_whole_somewhere_at_every_moment() {
        let mut seen = [0usize; 6];
        let here = here();
        let mut check = |closed: &'static [&'static str], acts: &[(usize, Act)]| {
            let mut s = Server::new(&[("d/f", OLD), ("d/f.nora-save", b"older")], acts);
            s.closed = closed;
            let before = s.stamp_of("d/f");
            let got = save(&mut s, "d/f", &here, NEW, &[], |there| {
                assert_eq!(there.unwrap().len, OLD.len() as u64);
                Ok(())
            });
            assert_eq!(s.live["d/f.nora-save"], b"older", "{acts:?}");
            let (emptied, kept) = s.emptied.unwrap_or((usize::MAX, true));
            assert!(
                kept || s.no_place == 3,
                "no copy, and one could be: {acts:?}"
            );
            for (n, disk) in s.past.iter().enumerate() {
                let copy = disk.iter().any(|f| f.0.contains(".nora-") && f.1 == NEW);
                let whole = disk["d/f"] == OLD || disk["d/f"] == NEW || copy;
                assert!(whole || !kept && n >= emptied, "torn at {n}: {acts:?}");
                if copy && disk["d/f"] != OLD && disk["d/f"] != NEW {
                    // The next editor finds this disk.
                    seen[5] += 1;
                    let next = Server {
                        live: disk.clone(),
                        vers: s.vers.clone(),
                        ..Default::default()
                    };
                    let left = left_over(&next, "d/f", &here, Some(&disk["d/f"]));
                    let other = left.other.expect("the copy is not named");
                    assert_eq!(disk[&other], NEW, "at {n}: {acts:?}");
                }
            }
            let left = s.asides().len() - 1;
            match got {
                Ok((how, now)) => {
                    seen[0] += 1;
                    assert_eq!((how, now), (Saved::OnDisk, s.stamp_of("d/f")));
                    assert_eq!((&s.live["d/f"][..], &s.disk["d/f"][..]), (NEW, NEW));
                    assert!(left == 0 || s.litter, "{acts:?}");
                    // Nor does a power cut bring the copy back.
                    let copies = s.disk.keys().filter(|n| n.contains(".nora-"));
                    assert!(copies.count() == 1 || !acts.is_empty());
                }
                Err(Failed::Untouched(why)) => {
                    seen[1] += 1;
                    let why = why.strip_prefix("not saved: d/f: ").unwrap();
                    let of_a_copy = why.contains(".nora-save") && why.ends_with(": why");
                    assert!(why == "why" || of_a_copy, "{why}");
                    assert_eq!((&s.live["d/f"][..], &s.disk["d/f"][..]), (OLD, OLD));
                    assert!(left == 0 || s.litter, "{acts:?}");
                }
                Err(Failed::Unsaved { why, now, spare }) => {
                    let own = "d/f may be incomplete: why";
                    match spare {
                        Some(Spare { name, text, of }) => {
                            seen[2] += 1;
                            assert_eq!(of, "d/f");
                            assert_eq!(why, format!("not saved; the text is in {name}; {own}"));
                            assert_eq!((&s.disk[&name][..], text), (NEW, Digest::of(NEW)));
                        }
                        None => {
                            seen[3] += 1;
                            assert_eq!((why, kept), (format!("not saved: {own}"), false));
                        }
                    }
                    let known = if s.unseen { before } else { s.stamp_of("d/f") };
                    assert_eq!(now, known, "{acts:?}");
                    seen[4] += usize::from(s.unseen);
                }
            }
        };
        every_server(|acts| check(&[], acts));
        // Nowhere a place for a copy.
        every_server(|acts| check(&["d/", "/home", "/w"], acts));
        assert!(
            seen.iter().all(|&n| n > 50),
            "a way out that no server led to: {seen:?}"
        );
    }

    #[test]
    fn a_first_text_is_saved_or_said_not_to_be() {
        let mut seen = [0usize; 3];
        every_server(|acts| {
            let mut s = Server::new(&[], acts);
            let got = save(&mut s, "f", &here(), NEW, &[], |_| unreachable!());
            assert!(s.asides().is_empty());
            match got {
                Ok((how, now)) => {
                    seen[0] += 1;
                    assert_eq!((how, now), (Saved::OnDisk, s.stamp_of("f")));
                    assert_eq!(s.disk["f"], NEW, "{acts:?}");
                }
                // Nothing was there to be left untouched, but for a server that cannot say so.
                Err(Failed::Untouched(_)) => assert!(acts[0].0 == 0 && s.live.is_empty()),
                Err(Failed::Unsaved { why, now, .. }) if why.contains("incomplete") => {
                    seen[1] += 1;
                    assert_eq!(now, s.stamp_of("f"), "{acts:?}");
                }
                Err(Failed::Unsaved { now, .. }) => {
                    seen[2] += 1;
                    assert!(now.is_none() && (s.live.is_empty() || s.litter), "{acts:?}");
                }
            }
        });
        assert!(seen.iter().all(|&n| n > 50), "{seen:?}");
    }

    #[test]
    fn a_save_that_may_not_be_does_nothing() {
        let mut s = Server::new(&[("f", OLD)], &[]);
        let got = save(&mut s, "f", &here(), NEW, &[], |_| Err("no".to_string()));
        assert_eq!(got, Err(untouched("not saved: f: no")));
        assert_eq!((s.n, &s.live["f"][..]), (1, OLD));
    }

    #[test]
    fn a_full_disk_leaves_the_file() {
        for step in 1..=3 {
            let mut s = Server::new(&[("f", OLD)], &[(step, NoRoom)]);
            let got = save(&mut s, "f", &here(), NEW, &[], |_| Ok(()));
            assert_eq!(got, Err(untouched("not saved: f: f.nora-save: why")));
            assert_eq!((s.emptied, s.live.len(), &s.live["f"][..]), (None, 1, OLD));
        }
    }

    #[test]
    fn a_copy_with_another_server_is_gone_for_good_too() {
        for meanwhile in [false, true] {
            let mut s = Server::new(&[("d/f", OLD)], &[]);
            (s.closed, s.apart, s.meanwhile) = (&["d/"], &["/home/"], meanwhile);
            let here = Here {
                home: Some("/home".to_string()),
                cwd: Some("/w".to_string()),
            };
            let first = s.stamp_of("d/f");
            let same = |now: Option<Stamp>| match now == first {
                true => Ok(()),
                false => Err("why".to_string()),
            };
            assert_eq!(
                save(&mut s, "d/f", &here, NEW, &[], same).is_ok(),
                !meanwhile
            );
            let kept = |d: &Dir| d.keys().any(|n| n.starts_with("/home/"));
            assert!(s.past.iter().any(kept), "the copy was on that disk");
            assert!(!kept(&s.live) && !kept(&s.disk), "{:?}", s.disk.keys());
        }
    }

    #[test]
    fn copies_with_two_servers_are_gone_from_both() {
        let mut s = Server::new(&[("d/f", OLD), ("w/a", OLD), ("w/b", OLD)], &[]);
        (s.closed, s.apart) = (&["d/"], &["/home/"]);
        let here = Here {
            home: Some("/home".to_string()),
            cwd: Some("/w".to_string()),
        };
        let spares = ["w/a", "w/b"].map(|name| Spare {
            name: name.to_string(),
            text: Digest::of(OLD),
            of: "d/f".to_string(),
        });
        assert!(save(&mut s, "d/f", &here, NEW, &spares, |_| Ok(())).is_ok());
        assert_eq!(s.live.keys().collect::<Vec<_>>(), ["d/f"]);
        assert_eq!(s.disk, s.live);
    }

    #[test]
    fn a_link_to_nothing_is_a_file_that_is_there() {
        struct Dangling(Server);
        impl Files for Dangling {
            type File = String;
            fn look(&mut self, path: &str) -> Result<There, Error> {
                self.0.look(path)
            }
            fn make(&mut self, path: &str, private: bool) -> Result<String, Error> {
                match path {
                    "f" => Err(error(Kind::Exists)),
                    _ => self.0.make(path, private),
                }
            }
            fn empty(&mut self, path: &str) -> Result<String, Error> {
                self.0.empty(path)
            }
            fn write(&mut self, f: &mut String, data: &[u8]) -> Result<(), Error> {
                self.0.write(f, data)
            }
            fn sync(&mut self, f: &mut String) -> Result<(), Error> {
                self.0.sync(f)
            }
            fn stamp(&mut self, f: &String) -> Option<Stamp> {
                self.0.stamp(f)
            }
            fn remove(&mut self, path: &str) -> Result<(), Error> {
                self.0.remove(path)
            }
            fn settle(&mut self, path: &str) -> Result<(), Error> {
                self.0.settle(path)
            }
        }
        impl Sight for Dangling {
            fn real(&self, path: &str) -> Option<Real> {
                self.0.real(path)
            }
            fn at(&self, path: &str) -> Option<Stamp> {
                self.0.at(path)
            }
            fn text(&self, path: &str) -> Option<Digest> {
                self.0.text(path)
            }
            fn copy(&self, path: &str) -> Found {
                self.0.copy(path)
            }
        }
        for over in [false, true] {
            let mut s = Dangling(Server::new(&[], &[]));
            let may = |there: Option<Stamp>| {
                assert!(there.is_none());
                if over {
                    Ok(())
                } else {
                    Err("it is there".to_string())
                }
            };
            assert_eq!(save(&mut s, "f", &here(), NEW, &[], may).is_ok(), over);
            assert_eq!(s.0.live.contains_key("f"), over);
            assert!(s.0.asides().is_empty());
        }
        // Somebody may have been faster, so it is written like any file that was there.
        let mut s = Dangling(Server::new(&[], &[(6, Fails)]));
        let got = save(&mut s, "f", &here(), NEW, &[], |_| Ok(()));
        let want = "not saved; the text is in f.nora-save; f may be incomplete: why";
        assert!(matches!(got, Err(Failed::Unsaved { why, .. }) if why == want));
        assert_eq!(s.0.disk["f.nora-save"], NEW);
    }

    #[test]
    fn a_copy_goes_where_a_file_can_be_made() {
        for (closed, copy) in [
            (&["/etc/"][..], Some("/home/m/%etc%f.nora-save")),
            (&["/etc/", "/home"], Some("/w/%etc%f.nora-save")),
            (&["/etc/", "/home", "/w"], None),
        ] {
            let mut s = Server::new(&[("/etc/f", OLD)], &[]);
            s.closed = closed;
            assert!(save(&mut s, "/etc/f", &here(), NEW, &[], |_| Ok(())).is_ok());
            assert_eq!(s.disk["/etc/f"], NEW);
            assert!(s.asides().is_empty());
            let had = |d: &Dir| d.keys().find(|n| n.contains(".nora-")).cloned();
            assert_eq!(s.past.iter().find_map(had).as_deref(), copy);
        }
    }

    #[test]
    fn a_server_without_fsync_has_the_text_and_no_copy() {
        let mut s = Server::new(&[("/env/X", OLD)], &[]);
        s.syncless = &["/env/"];
        let got = save(&mut s, "/env/X", &here(), NEW, &[], |_| Ok(()));
        assert_eq!(got, Ok((Saved::Taken, s.stamp_of("/env/X"))));
        assert_eq!((&s.live["/env/X"][..], s.live.len()), (NEW, 1));
    }

    #[test]
    fn a_device_gets_the_text_and_leaves_no_copy() {
        // Its length says nothing about what was written to it.
        let mut s = Server::new(&[("/dev/x", b"")], &[]);
        s.devices = &["/dev/x"];
        s.both = Some(|t| t.extend(b" and more"));
        assert!(save(&mut s, "/dev/x", &here(), NEW, &[], |_| Ok(())).is_ok());
        let made = |d: &Dir| d.keys().any(|n| n.contains(".nora-"));
        assert!(!s.past.iter().any(made) && s.live["/dev/x"].starts_with(NEW));
    }

    #[test]
    fn two_who_save_at_once_do_not_both_hear_that_it_went_well() {
        let longer: fn(&mut Vec<u8>) = |t| t.extend(b" and more");
        // The other text is shorter, and lies over the beginning: the length is right.
        let shorter: fn(&mut Vec<u8>) = |t| t[..4].copy_from_slice(b"mine");
        for mix in [longer, shorter] {
            for (old, spares) in [(&[("f", OLD)][..], 1), (&[], 0)] {
                let mut s = Server::new(old, &[]);
                s.both = Some(mix);
                let got = save(&mut s, "f", &here(), NEW, &[], |_| Ok(()));
                let Err(Failed::Unsaved { why, now, spare }) = got else {
                    panic!("{got:?}");
                };
                assert!(why.ends_with("f may be incomplete: somebody else wrote it too"));
                assert_eq!((now, s.asides().len()), (s.stamp_of("f"), spares));
                assert_eq!(spare.is_some(), spares == 1);
                assert!(spare.iter().all(|c| s.disk[&c.name] == NEW));
            }
        }
    }

    #[test]
    fn what_somebody_writes_while_the_copy_is_made_is_asked_about() {
        let mut s = Server::new(&[("f", OLD)], &[]);
        (s.meanwhile, s.acts) = (true, Vec::new());
        let was = s.stamp_of("f");
        let may = |there| (there == was).then_some(()).ok_or("changed".to_string());
        let got = save(&mut s, "f", &here(), NEW, &[], may);
        assert_eq!(got, Err(untouched("not saved: f: changed")));
        assert_eq!(
            (&s.live["f"][..], s.live.len()),
            (&b"of somebody else"[..], 1)
        );
    }

    #[test]
    fn what_an_earlier_editor_left_is_found() {
        let copies = [
            ("/d/f.nora-save", OLD),
            ("/d/f.nora-save-2", b"older"),
            ("/d/f.nora-kept", OLD),
            ("/home/m/%d%f.nora-kept", b"newest"),
            ("/home/m/%d%f.nora-save", b""),
            ("/home/m/f.nora-kept", b"of another f"),
            ("/w/%d%f.nora-save", b"old"),
            ("/d/h.nora-save-3", b"behind two that went"),
            ("/d/i.nora-save-4", b"behind three"),
        ];
        let mut s = Server::new(&copies, &[]);
        s.vers.insert("/home/m/%d%f.nora-kept".to_string(), 9);
        s.vers.insert("/w/%d%f.nora-save".to_string(), 3);
        let spare = |name: &str, text| Spare {
            name: name.to_string(),
            text: Digest::of(text),
            of: "/d/f".to_string(),
        };
        let left = left_over(&s, "/d/f", &here(), Some(OLD));
        assert_eq!(left.other.as_deref(), Some("/home/m/%d%f.nora-kept"));
        assert_eq!(left.more, 2);
        let of_home = spare("/home/m/%d%f.nora-save", b"");
        assert_eq!(left.spares, [spare("/d/f.nora-save", OLD), of_home.clone()]);
        // A file that is not there has none of these texts.
        let left = left_over(&s, "/d/f", &here(), None);
        assert_eq!((left.spares, left.other.is_some()), (vec![of_home], true));
        // Two of the four copies have one text.
        assert_eq!(left.more, 3);
        // By the name that the person typed, in that directory.
        let mut at_d = here();
        at_d.cwd = Some("/d".to_string());
        s.put("./f.nora-save", OLD);
        let left = left_over(&s, "./f", &at_d, Some(OLD));
        assert_eq!(
            (&*left.spares[0].name, &*left.spares[0].of),
            ("./f.nora-save", "./f")
        );
        assert_eq!(left.other.as_deref(), Some("/home/m/%d%f.nora-kept"));
        assert_eq!(left_over(&s, "/d/g", &here(), Some(OLD)), Left::default());
        let left = left_over(&s, "/d/h", &here(), None);
        assert_eq!(left.other.as_deref(), Some("/d/h.nora-save-3"));
        assert_eq!(left.more, 0);
        assert_eq!(left_over(&s, "/d/i", &here(), None), Left::default());
        // What somebody else put there is not named, and hides none that is.
        s.foreign = &["/d/i.nora-save", "/d/i.nora-save-2", "/d/i.nora-save-3"];
        let left = left_over(&s, "/d/i", &here(), None);
        assert_eq!(left.other.as_deref(), Some("/d/i.nora-save-4"));
        s.put("/d/i.nora-save-3", OLD);
        s.foreign = &["/d/i.nora-save-3", "/d/i.nora-save-4"];
        assert_eq!(left_over(&s, "/d/i", &here(), None), Left::default());
        // This one's copies have another name than those of /d/f.
        assert_eq!(left_over(&s, "/d%f", &here(), Some(OLD)), Left::default());
        s.put("/home/m/%d=%f.nora-save", NEW);
        let left = left_over(&s, "/d%f", &here(), Some(OLD));
        assert_eq!(left.other.as_deref(), Some("/home/m/%d=%f.nora-save"));
        // Without the working directory nobody knows whose the one at home is.
        let mut nowhere = here();
        nowhere.cwd = None;
        assert_eq!(left_over(&s, "f", &nowhere, None), Left::default());
        assert_eq!(s.n, 0);
    }

    #[test]
    fn a_link_and_its_file_have_the_same_copies() {
        let at_home = "/home/m/%r%f.nora-save";
        for (closed, copy) in [(&[][..], "/r/f.nora-save"), (&["/r/"], at_home)] {
            let named = |s: &Server, path: &str| {
                let left = left_over(s, path, &here(), None);
                left.other.map(|name| s.to(&name))
            };
            for path in ["/w/l", "/w/ld/f", "/r/f"] {
                // The call that writes the file breaks off.
                let write = if closed.is_empty() { 6 } else { 7 };
                let mut s = Server::new(&[("/r/f", OLD)], &[(write, Fails)]);
                s.links = &[("/w/l", "/r/f"), ("/w/ld/", "/r/")];
                s.closed = closed;
                let got = save(&mut s, path, &here(), NEW, &[], |_| Ok(()));
                let Err(Failed::Unsaved {
                    spare: Some(spare), ..
                }) = got
                else {
                    panic!("{path}: {got:?}");
                };
                assert_eq!((s.to(&spare.name).as_str(), &*spare.of), (copy, path));
                assert_eq!(s.disk[copy], NEW);
                for by in ["/w/l", "/w/ld/f", "/r/f"] {
                    assert_eq!(named(&s, by).as_deref(), Some(copy), "{path}, {by}");
                }
                // One who has to end keeps it there too, and says so with a name from the root.
                let kept = copy.replace("save", "kept");
                let got = keep(&mut s, Some(path), &here(), OLD);
                assert_eq!(got, Kept::OnDisk(kept), "{path}");
            }
        }
    }

    #[test]
    fn a_copy_beside_a_link_to_nothing_is_found_when_the_file_is_there() {
        // The link by its own name, and by one that leads to its directory.
        for (path, closed, copy) in [
            ("/w/l", &[][..], "/w/l.nora-save"),
            ("/w/l", &["/w/"], "/home/m/%w%l.nora-save"),
            ("/w/ld/l", &[], "/q/l.nora-save"),
            ("/w/ld/l", &["/q/"], "/home/m/%q%l.nora-save"),
        ] {
            let write = if closed.is_empty() { 7 } else { 8 };
            let mut s = Server::new(&[], &[(write, Fails)]);
            s.links = &[("/w/l", "/r/f"), ("/w/ld/l", "/r/f"), ("/w/ld/", "/q/")];
            s.closed = closed;
            let got = save(&mut s, path, &here(), NEW, &[], |_| Ok(()));
            let half = &NEW[..NEW.len() / 2];
            assert!(got.is_err() && s.live["/r/f"] == half, "{got:?}");
            let left = left_over(&s, path, &here(), Some(half));
            assert_eq!(left.other.map(|name| s.to(&name)).as_deref(), Some(copy));
        }
    }

    #[test]
    fn beside_a_link_is_a_place_when_there_is_no_other() {
        let server = |acts: &[(usize, Act)]| {
            let mut s = Server::new(&[("/r/f", OLD)], acts);
            s.links = &[("/w/l", "/r/f")];
            s.closed = &["/r/", "/home/", "/w/%"];
            s
        };
        let mut s = server(&[]);
        let got = keep(&mut s, Some("/w/l"), &here(), NEW);
        assert_eq!(got, Kept::OnDisk("/w/l.nora-kept".to_string()));
        let left = left_over(&s, "/w/l", &here(), Some(OLD));
        assert_eq!(left.other.as_deref(), Some("/w/l.nora-kept"));
        // The file by its own name has no such place.
        assert_eq!(
            keep(&mut server(&[]), Some("/r/f"), &here(), NEW),
            Kept::Lost
        );

        // In a save, whichever call breaks off, the text of before or the new one is somewhere.
        let mut copies = 0;
        for n in 1..20 {
            let mut s = server(&[(n, Fails)]);
            let got = save(&mut s, "/w/l", &here(), NEW, &[], |_| Ok(()));
            let copy = s.live.get("/w/l.nora-save").is_some_and(|t| t == NEW);
            assert!(
                copy || s.live["/r/f"] == OLD || s.live["/r/f"] == NEW,
                "{n}: {got:?}"
            );
            copies += usize::from(copy && s.live["/r/f"] != NEW);
        }
        assert!(copies > 0);
    }

    #[test]
    fn a_good_save_removes_the_copies_of_its_file() {
        let spare = |name: &str, of: &str| Spare {
            name: name.to_string(),
            text: Digest::of(OLD),
            of: of.to_string(),
        };
        let spares = [
            spare("a", "f"),
            spare("changed", "f"),
            spare("gone", "f"),
            spare("other", "g"),
        ];
        let files = [("a", OLD), ("changed", NEW), ("other", OLD)];
        for file in [&[][..], &[("f", OLD)]] {
            let mut s = Server::new(&[&files[..], file].concat(), &[]);
            assert!(save(&mut s, "f", &here(), NEW, &spares, |_| Ok(())).is_ok());
            assert_eq!(s.live.keys().collect::<Vec<_>>(), ["changed", "f", "other"]);
            assert_eq!(s.disk, s.live);
        }
        // A server that has no disk is no reason to remove a copy from one.
        let mut s = Server::new(&[("a", OLD), ("/env/X", OLD)], &[]);
        s.syncless = &["/env/"];
        let of_x = [spare("a", "/env/X")];
        assert!(save(&mut s, "/env/X", &here(), NEW, &of_x, |_| Ok(())).is_ok());
        assert!(s.live.contains_key("a"));
    }

    #[test]
    fn a_kept_text_is_where_it_is_said_to_be() {
        let mut seen = [0usize; 3];
        let here = here();
        let disk = |to: &str| Kept::OnDisk(to.to_string());
        let taken = |to: &str| Kept::Taken(to.to_string());
        for (closed, syncless, want) in [
            (&[][..], &[][..], disk("/w/d/f.nora-kept-2")),
            (&["/w/d/"], &[], disk("/home/m/%w%d%f.nora-kept")),
            (&[], &["/w/d/"], disk("/home/m/%w%d%f.nora-kept")),
            (&[], &["/w/", "/home"], taken("/w/d/f.nora-kept-2")),
            (
                &["/w/d/", "/home"],
                &["/w/"],
                taken("/w/%w%d%f.nora-kept-2"),
            ),
        ] {
            every_server(|acts| {
                let old = [
                    ("/w/d/f.nora-kept", &b"older"[..]),
                    ("/w/%w%d%f.nora-kept", b"older"),
                ];
                let mut s = Server::new(&old, acts);
                (s.closed, s.syncless) = (closed, syncless);
                let got = keep(&mut s, Some("d/f"), &here, NEW);
                assert!(old.iter().all(|f| s.live[f.0] == f.1));
                let mut left = s.asides().len() - 2;
                assert!(!acts.is_empty() || got == want, "{got:?}");
                match got {
                    Kept::OnDisk(to) => {
                        seen[0] += 1;
                        assert_eq!(s.disk[&to], NEW, "{acts:?}");
                        left -= 1;
                    }
                    Kept::Taken(to) => {
                        seen[1] += 1;
                        assert_eq!(s.live[&to], NEW, "{acts:?}");
                        assert!(syncless.iter().any(|c| to.starts_with(c)));
                        left -= 1;
                    }
                    Kept::Lost => {
                        seen[2] += 1;
                        assert!(acts.len() + closed.len() >= 3, "gave up early: {acts:?}");
                    }
                }
                assert!(left == 0 || s.litter, "{acts:?}");
            });
        }
        assert!(seen.iter().all(|&n| n > 50), "{seen:?}");
    }

    #[test]
    fn a_name_is_cut_to_what_a_server_takes() {
        let end = "e\u{301}".repeat(84);
        let all = |long: &str| places(&format!("d/{long}"), None, &here());
        let (one, other) = (all(&format!("abc{end}")), all(&format!("abd{end}")));
        assert_eq!((one.len(), other.len()), (3, 3));
        for base in &one {
            let leaf = base.name.rsplit('/').next().unwrap();
            let (mark, rest) = leaf.split_once('=').unwrap();
            assert!(end.ends_with(rest) && rest.len() > 200 && mark.len() == 16);
            assert!(leaf.len() + LONGEST_END.len() <= NAME_MAX);
            assert!(!other.contains(base));
            // It is found, and only for the file that it is of.
            let mut s = Server::new(&[], &[]);
            let copy = format!("{}.nora-save", base.name);
            s.put(&copy, NEW);
            let left = left_over(&s, &format!("d/abc{end}"), &here(), None);
            assert_eq!(left.other, Some(copy));
            let left = left_over(&s, &format!("d/abd{end}"), &here(), None);
            assert_eq!(left, Left::default());
        }
        // The longest that a copy can have as it is.
        let most = "x".repeat(NAME_MAX - LONGEST_END.len());
        assert_eq!(all(&most)[0].name, format!("d/{most}"));
        assert_ne!(all(&format!("x{most}"))[0].name, format!("d/x{most}"));
    }

    #[test]
    fn no_two_files_have_one_name_for_their_copies() {
        // Every name from the root of up to six characters, of those that mean something here.
        let mut whole = vec![String::from("/")];
        let mut seen = BTreeMap::new();
        while let Some(name) = whole.pop() {
            for c in ['a', '%', '=', '/'] {
                if !(c == '/' && name.ends_with('/')) && name.len() < 7 {
                    whole.push(format!("{name}{c}"));
                }
            }
            let of = flat(&name);
            assert!(!of.contains('/'));
            assert_eq!(seen.insert(of, name.clone()), None, "{name}");
        }
        assert!(seen.len() > 2000, "{}", seen.len());
    }

    #[test]
    fn a_copy_away_from_its_file_has_the_whole_name() {
        let of = |path: &str, home: Option<&str>, cwd: Option<&str>| {
            let here = Here {
                home: home.map(|h| h.to_string()),
                cwd: cwd.map(|c| c.to_string()),
            };
            let all = places(path, None, &here).into_iter().map(|b| b.name);
            all.collect::<Vec<_>>()
        };
        let home = Some("/home/m/");
        assert_eq!(of("f", None, None), ["f"]);
        assert_eq!(of("f", home, None), ["f", "/home/m/f"]);
        assert_eq!(of("f", home, Some("/")), ["f", "/home/m/%f"]);
        assert_eq!(of("", home, Some("/w")), ["unnamed", "/home/m/%w%unnamed"]);
        assert_eq!(of("/f", home, Some("/home/m")), ["/f", "/home/m/%f"]);
        let want = ["./d//f", "/home/m/%w%d%f", "/w/%w%d%f"];
        assert_eq!(of("./d//f", home, Some("/w")), want);
        assert_eq!(of("../f", home, Some("/w/a"))[1], "/home/m/%w%f");
        assert_eq!(of("/../a/../f", home, None)[1], "/home/m/%f");
        assert_eq!(of("/f", Some("/"), None), ["/f", "/%f"]);
    }
}
