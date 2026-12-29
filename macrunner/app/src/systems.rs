// The systems a person has, and what an update does to one (docs/SYSTEM-DISK-DESIGN.md 7). Each is a directory
// with a disk of the person's own, the key that opens it, and a page that says which version it starts with. A
// version is what everybody has: its kernel, its archive and the disk with the system's files. It is unpacked
// once from the app's bundle (install), nobody writes to it after that, and it is there for as long as one of the
// systems names it.
//
// What an app that was killed leaves is a system as it was before or one as it is after: the step that decides is
// always the change of one name. Nothing that a person can have worked in is removed unless they ask for that,
// but for the copy from before an update when the next update has made another.
use std::fs::{self, DirBuilder, File, OpenOptions, TryLockError};
use std::io::{self, ErrorKind, Write};
use std::os::unix::fs::{DirBuilderExt, MetadataExt, OpenOptionsExt, PermissionsExt};
use std::path::{Path, PathBuf};
use std::process::{Command, Stdio};
use std::time::SystemTime;

use crate::flush::step;
use crate::install::{self, at, is_sum, sync, unpack, Template};
use crate::vm::Guest;
use crate::{archive, clone, flush};

const FORMAT: &str = "thylacine system 1";
const PAGE: &str = "version";
const POOL: &str = "pool.img";
const KEY: &str = "pool.key";
/// How many digits of its sum a version's directory is called by.
const DIGITS: usize = 16;

/// How far a system has come with the version that it starts with.
#[derive(Clone, Copy, Debug, PartialEq)]
pub enum Offered {
    /// No machine has started with it.
    New,
    /// One has, and none has asked a person for anything.
    No,
    /// A person was asked for their name.
    Yes,
}

/// A copy from before an update: the number that it is kept under, and the word that it has in its page. The
/// numbers are used again and the words are not, so that nothing else is taken for it.
#[derive(Clone, Debug, PartialEq)]
struct Named {
    n: u32,
    word: String,
}

/// What a system says of itself.
#[derive(Clone, Debug, PartialEq)]
pub struct About {
    /// The version it starts with, by its sum, the number of its build and the app that brought it.
    pub sum: String,
    pub build: u64,
    pub app: String,
    pub offered: Offered,
    /// When its disk was made, and when that version took the place of another, in seconds since 1970.
    pub made: u64,
    pub updated: Option<u64>,
    /// The copy from before that.
    before: Option<Named>,
    /// A copy that goes, if it is still there: the one that an update begins with, until that has come to its end, and
    /// then the one from before the last.
    over: Option<Named>,
    /// This one is such a copy, by this word: no machine has started with it since.
    copy: Option<String>,
    /// The versions that the person went back from. None of them is put in again before they ask for it.
    declined: Vec<String>,
    /// What another version of the app wrote, for it to find again.
    rest: Vec<String>,
}

impl About {
    fn new(from: &Template) -> About {
        About {
            sum: from.sum.clone(),
            build: from.build,
            app: env!("CARGO_PKG_VERSION").into(),
            offered: Offered::New,
            made: now(),
            updated: None,
            before: None,
            over: None,
            copy: None,
            declined: Vec::new(),
            rest: Vec::new(),
        }
    }

    fn parse(text: &str) -> Option<About> {
        let mut lines = text.lines();
        if lines.next()? != FORMAT {
            return None;
        }
        let (mut sum, mut build, mut made) = (None, None, None);
        let (mut app, mut offered, mut updated) = (String::new(), Offered::No, None);
        let (mut before, mut over, mut copy) = (None, None, None);
        let (mut declined, mut rest) = (Vec::new(), Vec::new());
        for line in lines {
            let named = |n: &str, word: &str| {
                let n = n.parse().ok()?;
                Some(Named {
                    n,
                    word: word.into(),
                })
            };
            match line.split(' ').collect::<Vec<_>>()[..] {
                ["version", s] if is_sum(s) => sum = Some(s.to_string()),
                ["build", n] => build = Some(n.parse().ok()?),
                ["made", n] => made = Some(n.parse().ok()?),
                ["updated", n] => updated = Some(n.parse().ok()?),
                ["app", name] => app = name.into(),
                ["offered", "new"] => offered = Offered::New,
                ["offered", "no"] => offered = Offered::No,
                ["offered", "yes"] => offered = Offered::Yes,
                ["before", n, word] => before = Some(named(n, word)?),
                ["over", n, word] => over = Some(named(n, word)?),
                ["copy", word] => copy = Some(word.into()),
                ["declined", s] if is_sum(s) => declined.push(s.into()),
                _ => rest.push(line.into()),
            }
        }
        Some(About {
            sum: sum?,
            build: build?,
            app,
            offered,
            made: made?,
            updated,
            before,
            over,
            copy,
            declined,
            rest,
        })
    }

    fn page(&self) -> String {
        let offered = match self.offered {
            Offered::New => "new",
            Offered::No => "no",
            Offered::Yes => "yes",
        };
        let mut lines = vec![
            FORMAT.to_string(),
            format!("version {}", self.sum),
            format!("build {}", self.build),
            format!("app {}", self.app),
            format!("offered {offered}"),
            format!("made {}", self.made),
        ];
        lines.extend(self.updated.map(|t| format!("updated {t}")));
        for (what, copy) in [("before", &self.before), ("over", &self.over)] {
            lines.extend(copy.iter().map(|c| format!("{what} {} {}", c.n, c.word)));
        }
        lines.extend(self.copy.iter().map(|word| format!("copy {word}")));
        lines.extend(self.declined.iter().map(|sum| format!("declined {sum}")));
        lines.extend(self.rest.iter().cloned());
        lines.join("\n") + "\n"
    }

    fn read(system: &Path) -> Result<About, String> {
        let path = system.join(PAGE);
        let text = fs::read_to_string(&path).map_err(|e| at(&path, e))?;
        About::parse(&text).ok_or_else(|| at(&path, "not one this app can read"))
    }

    // The one that was there is there until this one is, and then it is on the disk.
    fn write(&self, system: &Path) -> io::Result<()> {
        let part = system.join("version.new");
        let mut file = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(true)
            .mode(0o600)
            .open(&part)?;
        file.write_all(self.page().as_bytes())?;
        flush::file(&file)?;
        flush::named(&part, &system.join(PAGE))
    }
}

fn now() -> u64 {
    let since = SystemTime::now().duration_since(SystemTime::UNIX_EPOCH);
    since.unwrap_or_default().as_secs()
}

fn a_word() -> io::Result<String> {
    let mut bytes = [0u8; 8];
    // SAFETY: eight bytes of this function's own.
    match unsafe { libc::getentropy(bytes.as_mut_ptr().cast(), bytes.len()) } {
        0 => Ok(format!("{:016x}", u64::from_ne_bytes(bytes))),
        _ => Err(io::Error::last_os_error()),
    }
}

/// Makes a disk with nothing on it, and the key that opens it.
type MakeDisk = fn(pool: &Path, key: &Path) -> io::Result<()>;
/// Makes a copy of a file that takes no room, or says that there are none here.
type CopyFile = fn(from: &Path, to: &Path) -> io::Result<()>;

// Stratum's own program, in the app's bundle. The disk seems to have 64 GB, and has what is written to it. Who
// owns its top directory is `system` of the guest (tools/build.sh gives the same number). Its cipher is the one
// that stands a copy: after a way back two copies of a disk go on under one key, each counting its writes from
// the same place, and AEGIS-256 gives away what is in them when a count comes twice.
fn stratum_mkfs(pool: &Path, key: &Path) -> io::Result<()> {
    let contents = install::contents().map_err(io::Error::other)?;
    made_by(&contents.join("Helpers/stratum-mkfs"), pool, key)
}

fn made_by(program: &Path, pool: &Path, key: &Path) -> io::Result<()> {
    const SYSTEM: &str = "4294967294";
    let made = Command::new(program)
        .arg(pool)
        .args(["--size", "64G", "--cipher", "xchacha20-siv"])
        .args(["--root-uid", SYSTEM, "--root-gid", SYSTEM, "--keyfile"])
        .arg(key)
        .stdin(Stdio::null())
        .output()
        .map_err(|e| io::Error::new(e.kind(), at(program, e)))?;
    if made.status.success() {
        return Ok(());
    }
    let said = String::from_utf8_lossy(&made.stderr);
    let last = said.lines().rfind(|l| !l.trim().is_empty());
    let why = last.map_or(made.status.to_string(), String::from);
    Err(io::Error::other(format!(
        "a disk for the new system could not be made: {why}"
    )))
}

/// The directory a person's systems are in. One app at a time has it.
#[derive(Debug)]
pub struct Home {
    dir: PathBuf,
    /// The same as it was given, links and all.
    given: PathBuf,
    make_disk: MakeDisk,
    copy_file: CopyFile,
    _lock: File,
}

impl Home {
    fn default_dir() -> Result<PathBuf, String> {
        let home = std::env::var_os("HOME").ok_or("there is no HOME to keep a system in")?;
        Ok(Path::new(&home).join("Library/Application Support/Thylacine"))
    }

    fn open(dir: &Path) -> Result<Home, String> {
        DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(dir)
            .map_err(|e| at(dir, e))?;
        let given = dir.to_path_buf();
        // QEMU is another process with another working directory.
        let dir = dir.canonicalize().map_err(|e| at(dir, e))?;
        if dir.to_str().is_none() {
            return Err(at(&dir, "its path is not UTF-8"));
        }
        let path = dir.join("lock");
        let lock = OpenOptions::new()
            .write(true)
            .create(true)
            .truncate(false)
            .mode(0o600)
            .open(&path)
            .map_err(|e| at(&path, e))?;
        match lock.try_lock() {
            Ok(()) => Ok(Home {
                dir,
                given,
                make_disk: stratum_mkfs,
                copy_file: clone::file,
                _lock: lock,
            }),
            Err(TryLockError::WouldBlock) => {
                Err("Thylacine is running already, with the same system.".into())
            }
            Err(TryLockError::Error(e)) => Err(at(&path, e)),
        }
    }

    /// The directory as it was given: what that path goes through leads to this system.
    pub fn given(&self) -> &Path {
        &self.given
    }

    /// Where the folders the person shares are kept (folders).
    pub fn folders(&self) -> PathBuf {
        self.dir.join("folders")
    }

    /// There while the person wants the Mac's own shortcuts sent to the guest (shortcuts).
    pub fn shortcuts(&self) -> PathBuf {
        self.dir.join("shortcuts")
    }

    /// Where the system that the machine starts from is, or will be.
    pub fn system(&self) -> PathBuf {
        self.dir.join("system")
    }

    // Where another one is kept.
    fn kept(&self, n: u32) -> PathBuf {
        self.dir.join(format!("system.{n}"))
    }

    // One that is being made, and one that is being removed. Nobody has started the first, and somebody has asked
    // for the end of the second.
    fn part(&self) -> PathBuf {
        self.dir.join("system.new")
    }
    fn gone(&self) -> PathBuf {
        self.dir.join("system.gone")
    }

    fn versions(&self) -> PathBuf {
        self.dir.join("versions")
    }
    fn version(&self, sum: &str) -> PathBuf {
        self.versions().join(&sum[..DIGITS])
    }

    // What a run that was cut short left.
    fn clear(&self) -> io::Result<()> {
        let versions = self.versions();
        for left in [
            self.part(),
            self.gone(),
            versions.join("new"),
            versions.join("gone"),
        ] {
            remove(&left)?;
        }
        Ok(())
    }

    // The copy that has to go: of an update that was cut short, or from before the last one.
    fn settle(&self) -> Result<(), String> {
        match self.about().ok().and_then(|about| about.over) {
            Some(left) if self.is_copy(&left) => self.remove(left.n),
            _ => Ok(()),
        }
    }

    // What nobody needs goes: before a run of the app does anything else, and after an update, whatever became of it.
    // What does not go takes room, and keeps nobody from the system that they have.
    fn tidy(&self) {
        let cleared = self.clear().map_err(|e| at(&self.dir, e));
        for left in [cleared, self.settle()] {
            left.unwrap_or_else(|why| eprintln!("thylacine-mac: {why}"));
        }
        // A first run that was cut short goes on with the version that it has unpacked.
        if self.system().exists() {
            self.prune();
        }
    }

    /// What the system that the machine starts from says of itself.
    pub fn about(&self) -> Result<About, String> {
        About::read(&self.system())
    }

    // The systems beside it, by their numbers.
    fn numbers(&self) -> io::Result<Vec<u32>> {
        let mut all = Vec::new();
        for entry in fs::read_dir(&self.dir)? {
            let entry = entry?;
            let name = entry.file_name();
            let n = name.to_str().and_then(|name| name.strip_prefix("system."));
            let Some(n) = n.and_then(|n| n.parse().ok()) else {
                continue;
            };
            // Its name as this app writes it, and not another that reads as the same number.
            if entry.path() == self.kept(n) && entry.path().is_dir() {
                all.push(n);
            }
        }
        Ok(all)
    }

    /// The systems beside the one that the machine starts from, the newest first. One that does not say what it is
    /// is not among them, and stays where it is.
    pub fn beside(&self) -> Vec<(u32, About)> {
        let mut all: Vec<(u32, About)> = self
            .numbers()
            .unwrap_or_default()
            .into_iter()
            .filter_map(|n| Some((n, About::read(&self.kept(n)).ok()?)))
            .collect();
        all.sort_by_key(|(n, about)| std::cmp::Reverse((about.since(), *n)));
        all
    }

    fn free_number(&self) -> Result<u32, String> {
        let free = |n: &u32| fs::symlink_metadata(self.kept(*n)).is_err();
        Ok((1..).find(free).ok_or("there are too many systems")?)
    }

    /// What a machine starts from with a system of that version, whether it is there yet or not.
    fn guest_with(&self, sum: &str) -> Guest {
        let (system, version) = (self.system(), self.version(sum));
        Guest {
            kernel: version.join("kernel/thylacine.bin"),
            ramfs: system.join(archive_of(sum)),
            system: Some(version.join("fixtures/system.img")),
            pool: system.join(POOL),
            disk: None,
        }
    }

    /// What the machine starts from now, or once the system is made from `new`.
    pub fn guest(&self, new: Option<&Template>) -> Result<Guest, String> {
        match new {
            Some(new) => Ok(self.guest_with(&new.sum)),
            None => Ok(self.guest_with(&self.about()?.sum)),
        }
    }

    /// Whether all is there that a machine starts from, one that goes on too.
    pub fn is_there(&self) -> Result<(), String> {
        self.is_whole(&self.system(), &self.about()?)
    }

    /// Before a machine starts: what it starts from is there, and the page says that one has. Somebody works in it
    /// from here on, so it is nobody's copy any more.
    pub fn starts(&self) -> Result<(), String> {
        let system = self.system();
        let mut about = self.about()?;
        self.is_whole(&system, &about)?;
        let archive = archive_of(&about.sum);
        let path = system.join(&archive);
        if fs::symlink_metadata(&path).is_err() {
            let from = self.version(&about.sum).join("ramfs.cpio");
            let made =
                fs::read(system.join(KEY)).and_then(|key| archive::with_key(&from, &key, &path));
            made.map_err(|e| at(&path, e))?;
        }
        // Those of versions that it started with before have the same key in them.
        for entry in fs::read_dir(&system).into_iter().flatten().flatten() {
            let name = entry.file_name();
            let name = name.to_string_lossy();
            if name.starts_with("ramfs-") && *name != *archive {
                fs::remove_file(entry.path()).ok();
            }
        }
        let was = about.clone();
        about.copy = None;
        if about.offered == Offered::New {
            about.offered = Offered::No;
        }
        if about != was {
            about.write(&system).map_err(|e| at(&system, e))?;
        }
        Ok(())
    }

    /// The guest asks a person for something: the version that it started with is a good one.
    pub fn has_offered(&self) -> Result<(), String> {
        let mut about = self.about()?;
        if about.offered == Offered::Yes {
            return Ok(());
        }
        about.offered = Offered::Yes;
        about
            .write(&self.system())
            .map_err(|e| at(&self.system(), e))
    }

    // Whether the system in `dir`, which says that of itself, has what a machine starts from.
    fn is_whole(&self, dir: &Path, about: &About) -> Result<(), String> {
        for name in [POOL, KEY] {
            let path = dir.join(name);
            fs::metadata(&path).map_err(|e| at(&path, e))?;
        }
        Template::is_whole(&self.version(&about.sum))
    }

    /// The same of system `n`, which is kept.
    pub fn whole(&self, n: u32) -> Result<(), String> {
        let dir = self.kept(n);
        self.is_whole(&dir, &About::read(&dir)?)
    }

    /// Make the system from what the bundle carries. `told` hears how much of it is written, out of how much.
    pub fn install(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        self.make(from, &self.system(), told)
    }

    /// The same beside the one that is there, which is not touched. Returns its number, for `take`.
    pub fn add(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<u32, String> {
        let n = self.free_number()?;
        self.make(from, &self.kept(n), told).map(|()| n)
    }

    // The system is there whole or not at all: it is made under another name, and takes its own when the
    // disk has it.
    fn make(&self, from: &Template, to: &Path, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        self.room(from)?;
        let make = || {
            self.clear()?;
            self.put_version(from, told)?;
            let part = self.part();
            DirBuilder::new().mode(0o700).create(&part)?;
            let (pool, key) = (part.join(POOL), part.join(KEY));
            step();
            (self.make_disk)(&pool, &key)?;
            for file in [&pool, &key] {
                fs::set_permissions(file, fs::Permissions::from_mode(0o600))?;
                flush::file(&File::open(file)?)?;
            }
            About::new(from).write(&part)?;
            self.named(to)
        };
        make().map_err(|e| self.not_made(from, e))
    }

    // What was made under another name gets its own.
    fn named(&self, to: &Path) -> io::Result<()> {
        if fs::symlink_metadata(to).is_ok() {
            return Err(io::Error::new(ErrorKind::AlreadyExists, at(to, "is there")));
        }
        flush::named(&self.part(), to)
    }

    fn not_made(&self, from: &Template, e: io::Error) -> String {
        self.clear().ok();
        match e.kind() {
            ErrorKind::StorageFull => from.no_room(),
            _ => at(&self.dir, e),
        }
    }

    // The version of that guest, which is there whole or not at all too.
    fn put_version(&self, from: &Template, told: &dyn Fn(u64, u64)) -> io::Result<()> {
        let (versions, to) = (self.versions(), self.version(&from.sum));
        if Template::is_whole(&to).is_ok() {
            return Ok(());
        }
        // Somebody took some of it away: what is left is not taken for the whole.
        if to.exists() {
            set_aside(&to, &versions.join("gone"))?;
        }
        DirBuilder::new()
            .recursive(true)
            .mode(0o700)
            .create(&versions)?;
        sync(&self.dir)?;
        let part = versions.join("new");
        remove(&part)?;
        step();
        unpack(from, &part, told)?;
        flush::named(&part, &to)
    }

    fn has(&self, version: &Template) -> bool {
        Template::is_whole(&self.version(&version.sum)).is_ok()
    }

    // The versions that no system names go. Where one does not say which it names, all stay.
    fn prune(&self) {
        let prune = || -> Result<(), String> {
            let versions = self.versions();
            let mut named = vec![self.version(&self.about()?.sum)];
            for n in self.numbers().map_err(|e| at(&self.dir, e))? {
                named.push(self.version(&About::read(&self.kept(n))?.sum));
            }
            for entry in fs::read_dir(&versions).into_iter().flatten().flatten() {
                let path = entry.path();
                let name = entry.file_name();
                let is_one = name.len() == DIGITS
                    && name.as_encoded_bytes().iter().all(u8::is_ascii_hexdigit);
                if is_one && !named.contains(&path) {
                    set_aside(&path, &versions.join("gone")).map_err(|e| at(&path, e))?;
                }
            }
            Ok(())
        };
        if let Err(why) = prune() {
            eprintln!("thylacine-mac: a version that no system may need stays: {why}");
        }
    }

    /// Whether the machine is to start with another version than the system has now, before the person is asked for
    /// anything: this app's is newer, and nobody went back from it; or it is the same, and is not there any more.
    pub fn is_due(&self, from: &Template) -> bool {
        self.about().is_ok_and(|about| match about.sum == from.sum {
            true => !self.has(from),
            false => from.build >= about.build && !about.declined.contains(&from.sum),
        })
    }

    /// Whether all that the system lacks to start is files of its version, and this app brings one.
    pub fn mends(&self, from: &Template) -> bool {
        let there = |name| fs::metadata(self.system().join(name)).is_ok();
        let lacks = |about: About| Template::is_whole(&self.version(&about.sum)).is_err();
        self.is_due(from) && there(POOL) && there(KEY) && self.about().is_ok_and(lacks)
    }

    /// Whether this app has a newer version than the system starts with, also one that the person went back from.
    pub fn is_older_than(&self, from: &Template) -> bool {
        self.about()
            .is_ok_and(|about| about.sum != from.sum && from.build >= about.build)
    }

    /// The person wants it after all: the update is due.
    pub fn accept(&self, from: &Template) -> Result<(), String> {
        let mut about = self.about()?;
        about.declined.retain(|sum| *sum != from.sum);
        about
            .write(&self.system())
            .map_err(|e| at(&self.system(), e))
    }

    /// This app's version in the place of the one that the system starts with, and beside it a copy of the system
    /// as it was. An error means that the system starts as before. No machine may be running or be put away.
    pub fn update(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        // What an update that was cut short left goes first: with a system go the versions that no other names, and
        // nobody names the new one yet.
        self.settle()?;
        let done = self.bring(from, told);
        // The copy from before the last update, or what this one made before it failed.
        self.tidy();
        done
    }

    fn bring(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        let system = self.system();
        let mut about = self.about()?;
        let last = about.before.clone().filter(|c| self.is_copy(c));
        // A version that never asked for a name is nothing to go back to: the copy from before it stays the one.
        let stays = about.offered != Offered::Yes && last.is_some();
        let copies = about.sum != from.sum && !stays;
        self.room(from)?;
        self.clear().map_err(|e| at(&self.dir, e))?;
        if copies {
            self.can_copy()?;
        }
        let put = self.put_version(from, told);
        put.map_err(|e| self.not_made(from, e))?;
        if about.sum == from.sum {
            return Ok(());
        }
        if copies {
            let copy = Named {
                n: self.free_number()?,
                word: a_word().map_err(|e| at(&system, e))?,
            };
            about.over = Some(copy.clone());
            about.write(&system).map_err(|e| at(&system, e))?;
            self.copy(&about, &copy)?;
            about.before = Some(copy);
        }
        about.sum = from.sum.clone();
        about.build = from.build;
        about.app = env!("CARGO_PKG_VERSION").into();
        about.updated = Some(now());
        about.offered = Offered::New;
        about.copy = None;
        about.over = last.filter(|_| copies);
        // The step. Whichever of the two pages is there if it fails, that one names the copy.
        if let Err(e) = about.write(&system) {
            let why = at(&system, e);
            if self.about().map_or(true, |now| now.sum != from.sum) {
                return Err(why);
            }
            // The page has its name, and a power cut now could take that back: then the update comes again.
            eprintln!("thylacine-mac: the update may not be on the disk yet: {why}");
        }
        Ok(())
    }

    // Whether this disk has copies that take no room, asked of the key: a version is not unpacked at each start for
    // an update that cannot be.
    fn can_copy(&self) -> Result<(), String> {
        let (from, part) = (self.system().join(KEY), self.part());
        let made = DirBuilder::new().mode(0o700).create(&part);
        let made = made.and_then(|()| (self.copy_file)(&from, &part.join(KEY)));
        made.and_then(|()| remove(&part))
            .map_err(|e| self.not_copied(e))
    }

    fn not_copied(&self, e: io::Error) -> String {
        self.clear().ok();
        match clone::never(&e) {
            true => at(
                &self.dir,
                "this disk cannot hold a copy of the system that takes no room of its own, as an APFS disk can",
            ),
            false => at(&self.dir, e),
        }
    }

    // The system as it is now, once more, under that number. The two share what neither has written since.
    fn copy(&self, about: &About, to: &Named) -> Result<(), String> {
        let mut copied = about.clone();
        (copied.before, copied.over) = (None, None);
        copied.copy = Some(to.word.clone());
        let copy = || {
            let part = self.part();
            DirBuilder::new().mode(0o700).create(&part)?;
            for name in [POOL, KEY] {
                step();
                (self.copy_file)(&self.system().join(name), &part.join(name))?;
                flush::file(&File::open(part.join(name))?)?;
            }
            copied.write(&part)?;
            self.named(&self.kept(to.n))
        };
        copy().map_err(|e| self.not_copied(e))
    }

    fn is_copy(&self, copy: &Named) -> bool {
        About::read(&self.kept(copy.n)).is_ok_and(|a| a.copy.as_ref() == Some(&copy.word))
    }

    /// The copy from before the last update, if there is one to go back to.
    pub fn before(&self) -> Option<(u32, About)> {
        let copy = self.about().ok()?.before?;
        let about = About::read(&self.kept(copy.n)).ok()?;
        (about.copy.as_ref() == Some(&copy.word)).then_some((copy.n, about))
    }

    /// Have the machine start from that one. What has been written since the update stays with the system that was
    /// updated, which is kept as any other. Nor does what this app brings go into it by itself, if that is another
    /// version again: it would be the one that starts, and not the one that was asked for.
    pub fn go_back(&self, app: Option<&Template>) -> Result<(), String> {
        let from = self.about()?.sum;
        let (n, copy) = self
            .before()
            .ok_or("The copy from before the update is not there any more.")?;
        let brings = app.map(|app| app.sum.clone());
        self.exchange(n, |about| {
            for sum in [Some(from), brings].into_iter().flatten() {
                if sum != copy.sum && !about.declined.contains(&sum) {
                    about.declined.push(sum);
                }
            }
        })
    }

    /// Have the machine start from system `n`, and keep the other one in its place. The two change names in
    /// one step, so that there is a system at any moment and none is lost. An error means that the machine starts
    /// from the one that it did. No machine may be running.
    pub fn take(&self, n: u32) -> Result<(), String> {
        self.exchange(n, |_| ())
    }

    fn exchange(&self, n: u32, change: impl FnOnce(&mut About)) -> Result<(), String> {
        let (system, other) = (self.system(), self.kept(n));
        self.whole(n)?;
        let was = About::read(&other)?;
        let mut about = was.clone();
        change(&mut about);
        if about != was {
            about.write(&other).map_err(|e| at(&other, e))?;
        }
        step();
        swap(&system, &other).map_err(|e| at(&other, e))?;
        step();
        let Err(e) = sync(&self.dir) else {
            return Ok(());
        };
        // Perhaps not on the disk, so the next start could find either: back to the one it was.
        let why = at(&self.dir, e);
        if swap(&system, &other).is_ok() {
            return Err(why);
        }
        eprintln!("thylacine-mac: the change may not be on the disk yet: {why}");
        Ok(())
    }

    /// System `n` goes, and with it a version that no other names.
    pub fn remove(&self, n: u32) -> Result<(), String> {
        let there = self.kept(n);
        set_aside(&there, &self.gone()).map_err(|e| at(&there, e))?;
        self.prune();
        Ok(())
    }

    /// The bytes that this gives back to the Mac's disk.
    pub fn frees(&self, n: u32) -> u64 {
        let there = self.kept(n);
        let mut all = alone_in(&there);
        let of = |dir: &Path| About::read(dir).ok().map(|a| self.version(&a.sum));
        if let Some(version) = of(&there) {
            let mut others = self.numbers().unwrap_or_default();
            others.retain(|o| *o != n);
            let mut others = others.iter().map(|o| of(&self.kept(*o)));
            if of(&self.system()) != Some(version.clone())
                && others.all(|v| v.is_some_and(|v| v != version))
            {
                for sub in ["", "kernel", "fixtures"] {
                    all += alone_in(&version.join(sub));
                }
            }
        }
        all
    }

    /// The bytes that it takes to have that version here.
    pub fn takes(&self, from: &Template) -> u64 {
        match self.has(from) {
            true => 0,
            false => from.total,
        }
    }

    /// Whether this Mac's disk has the room for that version, if it is not there yet. Where the disk does not say,
    /// the making finds out.
    pub fn room(&self, from: &Template) -> Result<(), String> {
        match install::room_on(&self.dir) {
            Ok(room) if room < from.total && !self.has(from) => Err(from.no_room()),
            _ => Ok(()),
        }
    }
}

impl About {
    /// When it became what it is.
    pub fn since(&self) -> u64 {
        self.updated.unwrap_or(self.made)
    }
}

fn archive_of(sum: &str) -> String {
    format!("ramfs-{}.cpio", &sum[..DIGITS])
}

// A directory of this app's, with all that is in it.
fn remove(dir: &Path) -> io::Result<()> {
    match fs::remove_dir_all(dir) {
        Err(e) if e.kind() != ErrorKind::NotFound => Err(e),
        _ => Ok(()),
    }
}

// It is not there any more in one step, and then its room is given back. What is left of that is cleared later.
fn set_aside(dir: &Path, gone: &Path) -> io::Result<()> {
    step();
    remove(gone)?;
    flush::moved(dir, gone)?;
    step();
    if let Err(e) = remove(gone) {
        eprintln!("thylacine-mac: some of it is left: {}", at(gone, e));
    }
    Ok(())
}

// Of the files in it, what no other file shares.
fn alone_in(dir: &Path) -> u64 {
    let files = fs::read_dir(dir).into_iter().flatten().flatten();
    let alone = files.filter_map(|entry| {
        let m = entry.metadata().ok().filter(|m| m.is_file())?;
        Some(clone::alone(&entry.path()).unwrap_or(m.blocks() * 512))
    });
    alone.sum()
}

fn swap(a: &Path, b: &Path) -> io::Result<()> {
    let (a, b) = (clone::name(a)?, clone::name(b)?);
    // SAFETY: two strings that end in a zero, for as long as the call takes.
    match unsafe { libc::renamex_np(a.as_ptr(), b.as_ptr(), libc::RENAME_SWAP) } {
        0 => Ok(()),
        _ => Err(io::Error::last_os_error()),
    }
}

/// A person's own system in `dir`, or where macOS has an app keep such things; and what to make it from,
/// if it is not there yet.
pub fn own(dir: Option<PathBuf>) -> Result<(Home, Option<Template>), String> {
    let dir = match dir {
        Some(dir) => dir,
        None => Home::default_dir()?,
    };
    let there = |dir: &Path| dir.join("system").exists();
    // Read first: an app that has no guest in it leaves nothing behind.
    let template = match there(&dir) {
        true => None,
        false => Some(Template::in_bundle()?),
    };
    let home = Home::open(&dir)?;
    home.tidy();
    // Another app may have made it in the meantime.
    let template = template.filter(|_| !there(&home.dir));
    Ok((home, template))
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::flush::tests::{killed_at, refused_from};
    use crate::install::tests::Dir;
    use std::cell::RefCell;

    // An empty one, and a key that no other has.
    fn a_disk(pool: &Path, key: &Path) -> io::Result<()> {
        fs::write(pool, "empty")?;
        fs::write(key, a_word()?)
    }

    fn home_in(d: &Dir) -> Home {
        let dir = d.0.join("a person's/Thylacine");
        // A program that another test starts has this one's descriptors until it is that program, and the lock of a
        // home that was let go of with them.
        let until = std::time::Instant::now() + std::time::Duration::from_secs(10);
        let mut home = loop {
            match Home::open(&dir) {
                Err(e) if e.contains("running already") && until.elapsed().is_zero() => {
                    std::thread::yield_now()
                }
                home => break home.unwrap(),
            }
        };
        home.tidy();
        home.make_disk = a_disk;
        home
    }

    // The guest of a version: its number, and bytes of its own.
    fn version(d: &Dir, build: u64) -> Template {
        baked(d, build, "disk")
    }
    fn baked(d: &Dir, build: u64, disk: &str) -> Template {
        let name = format!("version-{build}-{disk}");
        if let Ok(there) = Template::read(&d.0.join(&name)) {
            return there;
        }
        let kernel = format!("kernel-{build:03}");
        let ramfs = [&archive::tests::members()[..], &archive::tests::last()].concat();
        let data = [kernel.as_bytes(), &ramfs, disk.as_bytes()].concat();
        let sum = install::Sum::of(&data);
        let (k, r) = (kernel.len(), ramfs.len());
        let manifest = format!(
            "thylacine guest 2\nbuild {build}\nfile kernel/thylacine.bin {k} 1\nrun 0 {k}\nfile ramfs.cpio {r} 1\nrun 0 {r}\n\
             file fixtures/system.img 65536 1\nrun 0 4\nend {} {sum}\n",
            data.len()
        );
        d.guest(&name, &manifest, &data)
    }

    // A machine has run, and somebody has worked in it.
    fn works(home: &Home, what: &str) {
        home.starts().unwrap();
        home.has_offered().unwrap();
        fs::write(home.system().join(POOL), what).unwrap();
    }
    fn pool(system: &Path) -> String {
        fs::read_to_string(system.join(POOL)).unwrap()
    }
    // What a machine would start with now: the number of the version, and what is on the person's disk.
    fn starts(home: &Home) -> (u64, String) {
        home.starts().unwrap();
        let guest = home.guest(None).unwrap();
        let kernel = fs::read_to_string(&guest.kernel).unwrap();
        // The archive has the key of that disk in it, and is the only one there.
        let key = fs::read(home.system().join(KEY)).unwrap();
        let archive = fs::read(&guest.ramfs).unwrap();
        assert!(archive.windows(key.len()).any(|w| w == key));
        assert_eq!(names(&home.system(), "ramfs-").len(), 1);
        assert!(guest.system.unwrap().exists() && guest.disk.is_none());
        let build = kernel.strip_prefix("kernel-").unwrap().parse().unwrap();
        assert_eq!(home.about().unwrap().build, build);
        (build, fs::read_to_string(&guest.pool).unwrap())
    }
    fn names(dir: &Path, first: &str) -> Vec<String> {
        let all = fs::read_dir(dir).unwrap().map(|e| e.unwrap().file_name());
        let all = all.map(|n| n.into_string().unwrap());
        let mut all: Vec<String> = all.filter(|n| n.starts_with(first)).collect();
        all.sort();
        all
    }
    fn is(build: u64, what: &str) -> (u64, String) {
        (build, what.to_string())
    }
    const NOBODY: &dyn Fn(u64, u64) = &|_, _| ();

    #[test]
    fn a_first_system_has_a_disk_and_a_key_of_its_own() {
        let d = Dir::new("sys-first");
        let (home, one) = (home_in(&d), version(&d, 1));
        let will_be = home.guest(Some(&one)).unwrap();
        home.guest(None).unwrap_err();
        home.install(&one, NOBODY).unwrap();
        assert_eq!(home.guest(None).unwrap(), will_be);
        let about = home.about().unwrap();
        assert_eq!((about.offered, about.build), (Offered::New, 1));
        assert!(now() - about.made < 60 && about.updated.is_none());
        let mode = |p: PathBuf| fs::metadata(p).unwrap().permissions().mode() & 0o777;
        let system = home.system();
        assert_eq!(mode(system.clone()), 0o700);
        for name in [POOL, KEY, PAGE] {
            assert_eq!(mode(system.join(name)), 0o600, "{name}");
        }
        assert_eq!(starts(&home), is(1, "empty"));
        assert_eq!(mode(will_be.ramfs), 0o600);
        assert_eq!(home.about().unwrap().offered, Offered::No);
        home.has_offered().unwrap();
        assert_eq!(home.about().unwrap().offered, Offered::Yes);
        assert_eq!(starts(&home), is(1, "empty"));
        assert_eq!(home.about().unwrap().offered, Offered::Yes);
        assert_eq!(names(&home.dir, ""), ["lock", "system", "versions"]);
        assert!(!home.is_due(&one) && home.before().is_none() && home.beside().is_empty());
        // One that is there is not written over, and another one has another key.
        home.install(&one, NOBODY).unwrap_err();
        assert_eq!(home.add(&one, NOBODY).unwrap(), 1);
        let key = |system: PathBuf| fs::read(system.join(KEY)).unwrap();
        assert_ne!(key(system), key(home.kept(1)));
        assert_eq!(names(&home.versions(), "").len(), 1);
    }

    #[test]
    fn a_disk_gets_the_cipher_that_stands_a_copy() {
        let d = Dir::new("sys-cipher");
        let (program, said) = (d.0.join("mkfs"), d.0.join("said"));
        fs::write(&program, format!("#!/bin/sh\nprintf '%s\\n' \"$@\" > '{}'\n", said.display())).unwrap();
        fs::set_permissions(&program, fs::Permissions::from_mode(0o755)).unwrap();
        made_by(&program, &d.0.join("pool"), &d.0.join("key")).unwrap();
        let said = fs::read_to_string(said).unwrap();
        assert!(said.contains("\n--cipher\nxchacha20-siv\n"), "{said}");
    }

    // With the program that macrunner/disk-maker.sh built, named by THYLACINE_DISK_MAKER.
    #[test]
    #[ignore]
    fn the_program_in_the_bundle_makes_a_disk_and_its_key() {
        let program = PathBuf::from(std::env::var_os("THYLACINE_DISK_MAKER").unwrap());
        let d = Dir::new("sys-maker");
        let made = |name: &str| {
            let (pool, key) = (d.0.join(name), d.0.join(format!("{name}.key")));
            made_by(&program, &pool, &key).unwrap();
            let m = fs::metadata(&pool).unwrap();
            assert!(m.len() == 64 << 30 && m.blocks() * 512 < 16 << 20, "{m:?}");
            fs::read(key).unwrap()
        };
        let (one, other) = (made("one"), made("other"));
        assert!(one.len() > 32 && one != other);
        // What it says of a disk that it cannot make reaches the person.
        let nowhere = d.0.join("nowhere/pool");
        let why = made_by(&program, &nowhere, &d.0.join("key")).unwrap_err();
        let said = why.to_string();
        assert!(said.starts_with("a disk for the new system could not be made: "));
        assert!(said.len() > 50, "{said}");
    }

    #[test]
    fn a_system_lacks_its_versions_files_and_this_app_has_them() {
        let d = Dir::new("sys-mends");
        let (home, one) = (home_in(&d), version(&d, 1));
        home.install(&one, NOBODY).unwrap();
        works(&home, "one");
        assert!(!home.mends(&one) && home.takes(&one) == 0);
        assert_eq!(home.takes(&version(&d, 2)), version(&d, 2).total);
        let kernel = home.guest(None).unwrap().kernel;
        fs::remove_file(&kernel).unwrap();
        home.starts().unwrap_err();
        assert!(home.mends(&one) && home.mends(&version(&d, 2)));
        assert_eq!(home.takes(&one), one.total);
        // Not without the disk or its key: a version does not bring those.
        for name in [POOL, KEY] {
            let (there, away) = (home.system().join(name), home.system().join("away"));
            fs::rename(&there, &away).unwrap();
            assert!(home.is_due(&one) && !home.mends(&one), "{name}");
            fs::rename(&away, &there).unwrap();
        }
        home.update(&one, NOBODY).unwrap();
        assert!(!home.mends(&one));
        assert_eq!(starts(&home), is(1, "one"));
        assert!(home.beside().is_empty(), "that is no update");
    }

    #[test]
    fn an_update_keeps_a_copy_and_the_next_one_another() {
        let d = Dir::new("sys-update");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        let two = version(&d, 2);
        assert!(home.is_due(&two) && home.is_older_than(&two));
        let said = RefCell::new(Vec::new());
        let told = |done, of| said.borrow_mut().push((done, of));
        home.update(&two, &told).unwrap();
        assert_eq!(said.borrow().last(), Some(&(two.total, two.total)));
        assert!(!home.is_due(&two) && !home.is_older_than(&two));
        assert_eq!(home.about().unwrap().offered, Offered::New);
        assert!(home.about().unwrap().updated.is_some());
        assert_eq!(starts(&home), is(2, "one"));
        // The copy says when its disk was made and what it starts with, and does not take part in anything.
        let (n, before) = home.before().unwrap();
        assert_eq!((n, before.build, before.offered), (1, 1, Offered::Yes));
        assert_eq!(names(&home.versions(), "").len(), 2);
        works(&home, "two");
        assert_eq!(pool(&home.kept(1)), "one");

        home.update(&version(&d, 3), NOBODY).unwrap();
        assert_eq!(starts(&home), is(3, "two"));
        let (n, before) = home.before().unwrap();
        assert_eq!((n, before.build, pool(&home.kept(n))), (2, 2, "two".into()));
        assert_eq!(names(&home.dir, "system"), ["system", "system.2"]);
        assert_eq!(names(&home.versions(), "").len(), 2);
        // An older app starts it as it is.
        assert!(!home.is_due(&version(&d, 2)) && !home.is_older_than(&version(&d, 2)));
    }

    #[test]
    fn there_is_a_way_back_and_one_forward_again() {
        let d = Dir::new("sys-back");
        let (home, two) = (home_in(&d), version(&d, 2));
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        home.go_back(None).unwrap_err();
        home.update(&two, NOBODY).unwrap();
        works(&home, "two");
        home.go_back(None).unwrap();
        // Until a machine starts with it, it is the copy: with the other one in front again there is the way back.
        home.take(1).unwrap();
        assert_eq!((starts(&home), home.before().unwrap().0), (is(2, "two"), 1));
        home.go_back(None).unwrap();
        assert_eq!(starts(&home), is(1, "one"));
        // It is a system like any other now, and so is the one that it came from, with all that was written there.
        assert!(home.before().is_none() && home.about().unwrap().copy.is_none());
        let beside = home.beside();
        assert_eq!((beside.len(), beside[0].0, beside[0].1.build), (1, 1, 2));
        assert_eq!(pool(&home.kept(1)), "two");
        // The version that was gone back from does not come again by itself, and the next one does.
        assert!(!home.is_due(&two) && home.is_older_than(&two));
        assert!(home.is_due(&version(&d, 3)));
        // With the other system it is the version that is there already.
        home.take(1).unwrap();
        assert_eq!(starts(&home), is(2, "two"));
        assert!(!home.is_due(&two) && home.before().is_none());
        home.take(1).unwrap();
        // The person asks for it.
        home.accept(&two).unwrap();
        assert!(home.is_due(&two));
        works(&home, "one more");
        home.update(&two, NOBODY).unwrap();
        assert_eq!(starts(&home), is(2, "one more"));
        let (n, _) = home.before().unwrap();
        assert_eq!((n, pool(&home.kept(n))), (2, "one more".into()));
        // The one that is nobody's copy is there after another update.
        works(&home, "two more");
        home.update(&version(&d, 3), NOBODY).unwrap();
        assert_eq!(pool(&home.kept(1)), "two");
        assert_eq!(
            names(&home.dir, "system"),
            ["system", "system.1", "system.3"]
        );
    }

    // Whoever goes back means the system that they ask for, whichever app they do it with, now or later.
    #[test]
    fn no_version_that_was_gone_back_from_comes_by_itself() {
        let d = Dir::new("sys-declined");
        let home = home_in(&d);
        let [one, two, three, four] = [1, 2, 3, 4].map(|n| version(&d, n));
        home.install(&one, NOBODY).unwrap();
        works(&home, "one");
        for new in [&two, &three] {
            assert!(home.is_due(new));
            home.update(new, NOBODY).unwrap();
            works(&home, "new");
            home.go_back(Some(new)).unwrap();
            assert_eq!(starts(&home), is(1, "one"));
        }
        assert!(!home.is_due(&two) && !home.is_due(&three) && home.is_due(&four));
        // One is asked for, and the other is not.
        home.accept(&two).unwrap();
        assert!(home.is_due(&two) && !home.is_due(&three));
        // The system has the version before the app's: nothing was put in while its machine waited.
        home.update(&two, NOBODY).unwrap();
        works(&home, "two");
        home.go_back(Some(&four)).unwrap();
        assert_eq!(starts(&home), is(1, "one"));
        assert!(!home.is_due(&two) && !home.is_due(&three) && !home.is_due(&four));
        assert!(home.is_older_than(&four) && home.is_due(&version(&d, 5)));
        // An app that brings the very version that is gone back to has nothing to say against it.
        home.update(&four, NOBODY).unwrap();
        works(&home, "four");
        home.go_back(Some(&one)).unwrap();
        assert!(!home.about().unwrap().declined.contains(&one.sum));
    }

    #[test]
    fn two_versions_of_one_number_are_two() {
        let d = Dir::new("sys-number");
        let home = home_in(&d);
        let (this, that) = (version(&d, 1), baked(&d, 1, "disc"));
        assert_ne!(this.sum, that.sum);
        home.install(&this, NOBODY).unwrap();
        works(&home, "one");
        assert!(!home.is_due(&this) && home.is_due(&that) && home.is_older_than(&that));
        home.update(&that, NOBODY).unwrap();
        assert!(home.is_due(&this) && !home.is_due(&that));
        assert_eq!(home.before().unwrap().1.sum, this.sum);
    }

    // A server's disk, or a stick: there is no update, and nothing is unpacked for one at every start.
    #[test]
    fn a_disk_without_copies_that_take_no_room() {
        let d = Dir::new("sys-no-clones");
        let mut home = home_in(&d);
        home.copy_file = |_, _| Err(io::Error::from_raw_os_error(libc::ENOTSUP));
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        let page = fs::read(home.system().join(PAGE)).unwrap();
        let told = |_, _| panic!("a version is unpacked");
        let why = home.update(&version(&d, 2), &told).unwrap_err();
        assert!(why.contains("cannot hold a copy"), "{why}");
        assert_eq!(names(&home.dir, ""), ["lock", "system", "versions"]);
        assert_eq!(fs::read(home.system().join(PAGE)).unwrap(), page);
        assert_eq!(starts(&home), is(1, "one"));
        // What needs no copy works there too.
        let kernel = home.guest(None).unwrap().kernel;
        fs::remove_file(kernel).unwrap();
        home.is_there().unwrap_err();
        home.update(&version(&d, 1), NOBODY).unwrap();
        home.is_there().unwrap();
        assert_eq!(starts(&home), is(1, "one"));
    }

    #[test]
    fn a_start_that_is_killed_before_any_of_its_steps() {
        for n in 0.. {
            let d = Dir::new(&format!("sys-start-cut-{n}"));
            let home = home_in(&d);
            home.install(&version(&d, 1), NOBODY).unwrap();
            works(&home, "one");
            home.update(&version(&d, 2), NOBODY).unwrap();
            let whole = killed_at(n, || home.starts().unwrap());
            drop(home);
            let home = home_in(&d);
            // The archive that is there has the key in it, and the one of the version before is gone.
            assert_eq!(starts(&home), is(2, "one"), "{n}");
            assert_eq!(names(&home.system(), "ramfs-").len(), 1, "{n}");
            assert_eq!(home.about().unwrap().offered, Offered::No, "{n}");
            if whole {
                assert!(n >= 5, "{n} steps");
                break;
            }
        }
    }

    #[test]
    fn a_version_that_never_asked_for_a_name_is_nothing_to_go_back_to() {
        let d = Dir::new("sys-never");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        home.update(&version(&d, 2), NOBODY).unwrap();
        assert_eq!(starts(&home), is(2, "one"));
        assert_eq!(home.about().unwrap().offered, Offered::No);
        home.update(&version(&d, 3), NOBODY).unwrap();
        assert_eq!(starts(&home), is(3, "one"));
        let (n, before) = home.before().unwrap();
        assert_eq!((n, before.build), (1, 1));
        assert_eq!(names(&home.dir, "system"), ["system", "system.1"]);
        assert_eq!(names(&home.versions(), "").len(), 2);
        home.go_back(None).unwrap();
        assert_eq!(starts(&home), is(1, "one"));
        // Without a copy to go back to, one is made of whatever is there.
        let d = Dir::new("sys-never-2");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        home.update(&version(&d, 2), NOBODY).unwrap();
        assert_eq!(home.before().unwrap().1.offered, Offered::New);
    }

    // The number of a copy says nothing: another system may have it by now.
    #[test]
    fn only_the_copy_itself_is_taken_for_it() {
        let d = Dir::new("sys-word");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        home.update(&version(&d, 2), NOBODY).unwrap();
        works(&home, "two");
        home.remove(1).unwrap();
        assert!(home.before().is_none());
        assert_eq!(names(&home.versions(), "").len(), 1);
        assert_eq!(home.add(&version(&d, 2), NOBODY).unwrap(), 1);
        assert!(home.before().is_none());
        home.go_back(None).unwrap_err();
        home.update(&version(&d, 3), NOBODY).unwrap();
        assert_eq!(
            names(&home.dir, "system"),
            ["system", "system.1", "system.2"]
        );
        assert_eq!(pool(&home.kept(1)), "empty");
        // And the copy itself is not, once a machine started from it, whichever way it was taken.
        works(&home, "three");
        home.take(2).unwrap();
        works(&home, "two again");
        home.take(2).unwrap();
        assert!(home.before().is_none());
        home.update(&version(&d, 4), NOBODY).unwrap();
        assert_eq!(pool(&home.kept(2)), "two again");
        assert_eq!(home.before().unwrap().0, 3);
        // The page names the copy that has gone for as long as it is not written anew.
        works(&home, "four");
        home.update(&version(&d, 5), NOBODY).unwrap();
        assert_eq!(home.about().unwrap().over.unwrap().n, 3);
        assert_eq!(home.add(&version(&d, 5), NOBODY).unwrap(), 3);
        home.tidy();
        assert_eq!(pool(&home.kept(3)), "empty");
    }

    // Whatever the app was at when it was killed, there is a system, with all that the person wrote, and the next
    // run of the app brings it to where this one would have.
    #[test]
    fn an_update_that_is_killed_before_any_of_its_steps() {
        let (mut n, mut before, mut after, mut seen_left) = (0, 0, 0, [false; 2]);
        loop {
            let d = Dir::new(&format!("sys-cut-{n}"));
            let (two, three) = (version(&d, 2), version(&d, 3));
            let home = home_in(&d);
            home.install(&version(&d, 1), NOBODY).unwrap();
            works(&home, "one");
            home.update(&two, NOBODY).unwrap();
            works(&home, "two");
            assert_eq!(home.add(&two, NOBODY).unwrap(), 2);
            let whole = killed_at(n, || home.update(&three, NOBODY).unwrap());
            let left = home.beside().len() - 2;
            drop(home);
            let home = home_in(&d);
            let due = home.is_due(&three);
            // A copy that has to go, a new one or the older one, is not there any more once the app has started.
            seen_left[due as usize] |= left == 1;
            assert!(left <= 1 && home.beside().len() == 2, "{n}: {left}");
            assert_eq!(names(&home.versions(), "").len(), 2, "{n}");
            match due {
                true => before += 1,
                false => after += 1,
            }
            // Without the update it goes on as it was, also with an app that has no newer version.
            assert_eq!(starts(&home), is(if due { 2 } else { 3 }, "two"), "{n}");
            let (at, copy) = home.before().unwrap();
            let is_copy = if due { "one" } else { "two" };
            assert_eq!(
                (copy.build, pool(&home.kept(at)).as_str()),
                (if due { 1 } else { 2 }, is_copy),
                "{n}"
            );
            if due {
                home.update(&three, NOBODY).unwrap();
            }
            assert_eq!(starts(&home), is(3, "two"), "{n}");
            let (at, copy) = home.before().unwrap();
            assert_eq!(
                (copy.build, pool(&home.kept(at)).as_str()),
                (2, "two"),
                "{n}"
            );
            assert_eq!(pool(&home.kept(2)), "empty", "{n}");
            assert_eq!(home.beside().len(), 2, "{n}");
            works(&home, "three");
            home.update(&version(&d, 4), NOBODY).unwrap();
            assert_eq!(home.beside().len(), 2, "{n}");
            assert_eq!(names(&home.versions(), "").len(), 3, "{n}");
            for name in ["system.new", "versions/new"] {
                assert!(!home.dir.join(name).exists(), "{n}: {name}");
            }
            if whole {
                break;
            }
            n += 1;
        }
        assert!(
            before >= 10 && after >= 4 && seen_left == [true; 2],
            "{n} steps: {before} before the one that decides, {after} after it, {seen_left:?}"
        );
    }

    // The same where the app lives, and the disk does not do what it is asked from there on. An error says that the
    // system is as it was, and it is.
    fn an_update_is_refused(name: &str, dir: &str, with: u32) {
        let (mut errors, mut done) = (0, 0);
        for n in 0.. {
            let d = Dir::new(&format!("sys-refused-{name}-{n}"));
            let (two, three) = (version(&d, 2), version(&d, 3));
            let home = home_in(&d);
            home.install(&version(&d, 1), NOBODY).unwrap();
            works(&home, "one");
            home.update(&two, NOBODY).unwrap();
            works(&home, "two");
            let dir = home.dir.join(dir);
            let (said, came) = refused_from(n, &dir, with, || home.update(&three, NOBODY));
            let (build, copy) = match said {
                Err(_) => (2, "one"),
                Ok(()) => (3, "two"),
            };
            *(if said.is_err() {
                &mut errors
            } else {
                &mut done
            }) += 1;
            for again in [false, true] {
                assert_eq!(home.is_due(&three), build == 2, "{n}: {said:?}");
                assert_eq!(starts(&home), is(build, "two"), "{n}: {said:?}");
                let (at, _) = home.before().unwrap();
                assert_eq!(pool(&home.kept(at)), copy, "{n}: {said:?}");
                if !again {
                    home.tidy();
                    assert_eq!(home.beside().len(), 1, "{n}: {said:?}");
                    assert_eq!(names(&home.versions(), "").len(), 2, "{n}: {said:?}");
                }
            }
            if build == 2 {
                home.update(&three, NOBODY).unwrap();
            }
            assert_eq!(starts(&home), is(3, "two"), "{n}");
            let (at, _) = home.before().unwrap();
            assert_eq!(pool(&home.kept(at)), "two", "{n}");
            assert_eq!(home.beside().len(), 1, "{n}");
            if !came {
                break;
            }
        }
        assert!(errors >= 1 && done >= 2, "{errors} errors, {done} done");
    }
    #[test]
    fn an_update_where_no_system_can_get_a_name() {
        an_update_is_refused("names", "", 0o500);
    }
    #[test]
    fn an_update_where_the_names_of_the_systems_are_not_written_out() {
        an_update_is_refused("dir", "", 0o300);
    }
    #[test]
    fn an_update_where_the_page_cannot_get_its_name() {
        an_update_is_refused("page", "system", 0o500);
    }
    #[test]
    fn an_update_where_the_page_is_not_written_out() {
        an_update_is_refused("sync", "system", 0o300);
    }
    #[test]
    fn an_update_where_no_version_can_get_a_name() {
        an_update_is_refused("versions", "versions", 0o500);
    }

    #[test]
    fn a_way_back_where_the_disk_refuses_from_any_step_on() {
        for with in [0o500, 0o300, 0o000] {
            let (mut errors, mut done) = (0, 0);
            for n in 0.. {
                let d = Dir::new(&format!("sys-back-refused-{with:o}-{n}"));
                let home = home_in(&d);
                home.install(&version(&d, 1), NOBODY).unwrap();
                works(&home, "one");
                home.update(&version(&d, 2), NOBODY).unwrap();
                works(&home, "two");
                let (said, came) = refused_from(n, &home.dir, with, || home.go_back(None));
                let now = match said {
                    Err(_) => is(2, "two"),
                    Ok(()) => is(1, "one"),
                };
                *(if said.is_err() {
                    &mut errors
                } else {
                    &mut done
                }) += 1;
                // Which is a copy that an update may take away, and which is not.
                assert_eq!(home.before().is_some(), said.is_err(), "{n}: {said:?}");
                assert!(home.about().unwrap().copy.is_none() || said.is_ok(), "{n}");
                assert_eq!(starts(&home), now, "{n}: {said:?}");
                home.update(&version(&d, 3), NOBODY).unwrap();
                assert_eq!(starts(&home), is(3, &now.1), "{n}");
                let kept: Vec<String> = home
                    .beside()
                    .iter()
                    .map(|(k, _)| pool(&home.kept(*k)))
                    .collect();
                assert!(kept.contains(&"two".into()), "{n}: {said:?} {kept:?}");
                if !came {
                    break;
                }
            }
            assert!(
                errors >= 1 && done >= 1,
                "{with:o}: {errors} errors, {done} done"
            );
        }
    }

    #[test]
    fn a_first_run_that_is_killed_before_any_of_its_steps() {
        for n in 0.. {
            let d = Dir::new(&format!("sys-first-cut-{n}"));
            let (home, one) = (home_in(&d), version(&d, 1));
            let whole = killed_at(n, || home.install(&one, NOBODY).unwrap());
            drop(home);
            let home = home_in(&d);
            if !home.system().exists() {
                assert!(!whole);
                home.install(&one, NOBODY).unwrap();
            }
            assert_eq!(starts(&home), is(1, "empty"), "{n}");
            assert_eq!(names(&home.dir, ""), ["lock", "system", "versions"], "{n}");
            if whole {
                assert!(n >= 7, "{n} steps");
                break;
            }
        }
    }

    #[test]
    fn a_way_back_that_is_killed_before_any_of_its_steps() {
        for n in 0.. {
            let d = Dir::new(&format!("sys-back-cut-{n}"));
            let home = home_in(&d);
            home.install(&version(&d, 1), NOBODY).unwrap();
            works(&home, "one");
            home.update(&version(&d, 2), NOBODY).unwrap();
            works(&home, "two");
            let whole = killed_at(n, || home.go_back(None).unwrap());
            drop(home);
            let home = home_in(&d);
            // It is as before, the way back too, or done, and the version does not come again by itself.
            assert!(!home.is_due(&version(&d, 2)), "{n}");
            let (now, other) = (starts(&home), pool(&home.kept(1)));
            match now.0 {
                2 => assert_eq!((now, other.as_str()), (is(2, "two"), "one"), "{n}"),
                _ => assert_eq!((now, other.as_str()), (is(1, "one"), "two"), "{n}"),
            }
            assert_eq!(home.before().is_some(), other == "one", "{n}");
            assert_eq!(home.beside().len(), 1);
            home.take(1).unwrap();
            starts(&home);
            if whole {
                assert!(n >= 3, "{n} steps");
                break;
            }
        }
    }

    #[test]
    fn a_removal_that_is_killed_leaves_no_half_of_a_system() {
        for n in 0.. {
            let d = Dir::new(&format!("sys-remove-cut-{n}"));
            let home = home_in(&d);
            home.install(&version(&d, 2), NOBODY).unwrap();
            assert_eq!(home.add(&version(&d, 1), NOBODY).unwrap(), 1);
            let whole = killed_at(n, || home.remove(1).unwrap());
            drop(home);
            let home = home_in(&d);
            match home.beside()[..] {
                [] => (),
                [(1, _)] => home.whole(1).unwrap(),
                _ => panic!("{:?}", home.beside()),
            }
            assert!(!home.gone().exists());
            assert_eq!(starts(&home), is(2, "empty"), "{n}");
            let systems = 1 + home.beside().len();
            assert_eq!(names(&home.versions(), "").len(), systems, "{n}");
            if whole {
                assert_eq!(systems, 1);
                assert!(n >= 3, "{n} steps");
                break;
            }
        }
    }

    #[test]
    fn an_update_that_cannot_be_made_leaves_the_system_as_it_was() {
        let d = Dir::new("sys-fails");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        let page = fs::read(home.system().join(PAGE)).unwrap();
        let as_before = |home: &Home| {
            assert_eq!(starts(home), is(1, "one"));
            assert_eq!(names(&home.dir, ""), ["lock", "system", "versions"]);
            assert_eq!(names(&home.versions(), "").len(), 1);
        };
        // The bundle goes away under the app.
        let two = d.template();
        two.cut();
        home.update(&two, NOBODY).unwrap_err();
        as_before(&home);
        assert_eq!(fs::read(home.system().join(PAGE)).unwrap(), page);
        // A disk without the room is known before anything is made.
        let mut large = version(&d, 2);
        large.total = u64::MAX;
        let why = home.update(&large, NOBODY).unwrap_err();
        assert!(why.contains("not enough room"), "{why}");
        home.room(&large).unwrap_err();
        as_before(&home);
        // The copy cannot be made: there is none, and no word of one that counts.
        let key = home.system().join(KEY);
        let kept = fs::read(&key).unwrap();
        fs::remove_file(&key).unwrap();
        home.update(&version(&d, 2), NOBODY).unwrap_err();
        fs::write(&key, kept).unwrap();
        as_before(&home);
        assert!(home.before().is_none());
        home.update(&version(&d, 2), NOBODY).unwrap();
        assert_eq!(starts(&home), is(2, "one"));
    }

    #[test]
    fn a_change_that_the_disk_does_not_confirm_is_taken_back() {
        let d = Dir::new("sys-unsure");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, "one");
        home.update(&version(&d, 2), NOBODY).unwrap();
        works(&home, "two");
        // Names can be changed in it, and it cannot be opened to be written out.
        let mode = |m| fs::set_permissions(&home.dir, fs::Permissions::from_mode(m)).unwrap();
        mode(0o300);
        let done = home.go_back(None);
        mode(0o700);
        done.unwrap_err();
        assert_eq!(starts(&home), is(2, "two"));
        // The copy is the copy still.
        assert_eq!(home.before().unwrap().0, 1);
        home.go_back(None).unwrap();
        assert_eq!(starts(&home), is(1, "one"));
    }

    #[test]
    fn one_that_is_not_whole_is_not_taken() {
        let d = Dir::new("sys-whole");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        home.take(1).unwrap_err();
        for name in [POOL, KEY, PAGE] {
            let n = home.add(&version(&d, 2), NOBODY).unwrap();
            fs::remove_file(home.kept(n).join(name)).unwrap();
            home.whole(n).unwrap_err();
            let why = home.take(n).unwrap_err();
            assert!(why.contains(name), "{why}");
        }
        // Without its page nobody knows what it is: it is not offered, and stays.
        assert_eq!(home.beside().len(), 2);
        assert!(home.kept(3).exists());
        assert_eq!(starts(&home), is(1, "empty"));
    }

    #[test]
    fn a_version_that_somebody_took_away_is_put_there_again() {
        let d = Dir::new("sys-gone");
        let (home, one) = (home_in(&d), version(&d, 1));
        home.install(&one, NOBODY).unwrap();
        works(&home, "one");
        for what in ["", "kernel/thylacine.bin", "fixtures"] {
            let path = home.version(&one.sum).join(what);
            match path.is_dir() {
                true => fs::remove_dir_all(&path).unwrap(),
                false => fs::remove_file(&path).unwrap(),
            }
            home.starts().unwrap_err();
            assert!(home.is_due(&one) && !home.is_older_than(&one), "{what}");
            home.update(&one, NOBODY).unwrap();
            assert_eq!(starts(&home), is(1, "one"), "{what}");
            assert!(home.before().is_none() && home.about().unwrap().offered == Offered::Yes);
        }
    }

    #[test]
    fn nothing_that_may_be_needed_goes() {
        let d = Dir::new("sys-prune");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        assert_eq!(home.add(&version(&d, 2), NOBODY).unwrap(), 1);
        assert_eq!(home.add(&version(&d, 3), NOBODY).unwrap(), 2);
        // Names that are not this app's.
        for name in ["system.01", "system.x", "system.", "system.-1", "system.+4"] {
            fs::create_dir(home.dir.join(name)).unwrap();
        }
        fs::write(home.dir.join("system.7"), "").unwrap();
        fs::create_dir(home.versions().join("a person's")).unwrap();
        assert_eq!(home.beside().len(), 2);
        // One says nothing of its version.
        let page = home.kept(2).join(PAGE);
        let said = fs::read(&page).unwrap();
        fs::write(&page, "thylacine system 2\n").unwrap();
        home.remove(1).unwrap();
        assert_eq!(names(&home.versions(), "").len(), 4);
        fs::write(&page, said).unwrap();
        home.prune();
        assert_eq!(names(&home.versions(), "").len(), 3);
        home.whole(2).unwrap();
        assert_eq!(starts(&home), is(1, "empty"));
        // The next number is one that nothing has, a file neither.
        for n in [1, 3, 4, 5, 6] {
            fs::create_dir(home.kept(n)).unwrap();
        }
        assert_eq!(home.add(&version(&d, 3), NOBODY).unwrap(), 8);
    }

    #[test]
    fn what_a_removal_gives_back_is_what_nothing_else_has() {
        const MIB: u64 = 1 << 20;
        let d = Dir::new("sys-frees");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        works(&home, &"1".repeat(8 * MIB as usize));
        home.update(&version(&d, 2), NOBODY).unwrap();
        // All of the disk is in both. The version is the copy's alone.
        let little = home.frees(1);
        assert!((1..MIB).contains(&little), "{little}");
        home.starts().unwrap();
        fs::write(home.system().join(POOL), "2".repeat(8 * MIB as usize)).unwrap();
        File::open(home.system().join(POOL))
            .unwrap()
            .sync_all()
            .unwrap();
        let much = home.frees(1);
        assert!((8 * MIB..9 * MIB).contains(&much), "{much}");
        // A version that another one starts with stays.
        assert_eq!(home.add(&version(&d, 1), NOBODY).unwrap(), 2);
        assert!(home.frees(1) < much);
    }

    #[test]
    fn the_systems_are_told_the_newest_first() {
        let d = Dir::new("sys-order");
        let home = home_in(&d);
        let one = version(&d, 1);
        for (n, made, updated) in [
            (1, 2000, None),
            (2, 500, Some(3000)),
            (3, 1000, None),
            (4, 3000, None),
        ] {
            fs::create_dir(home.kept(n)).unwrap();
            let about = About {
                made,
                updated,
                ..About::new(&one)
            };
            about.write(&home.kept(n)).unwrap();
        }
        let order: Vec<u32> = home.beside().iter().map(|(n, _)| *n).collect();
        assert_eq!(order, [4, 2, 1, 3]);
    }

    #[test]
    fn a_page_is_read_as_it_was_written() {
        let d = Dir::new("sys-page");
        let named = |n, word: &str| {
            Some(Named {
                n,
                word: word.into(),
            })
        };
        let mut about = About::new(&version(&d, 1));
        let bare = about.clone();
        about.updated = Some(9);
        about.offered = Offered::Yes;
        (about.before, about.over) = (named(3, "aa"), named(4, "bb"));
        about.copy = Some("cc".into());
        about.declined = vec!["0".repeat(64), "a".repeat(64)];
        about.rest = vec!["a line of a later app".into(), "".into()];
        for about in [&about, &bare] {
            assert_eq!(About::parse(&about.page()).as_ref(), Some(about));
        }
        let page = about.page();
        let without = |line: &str| {
            assert_eq!(page.matches(line).count(), 1, "{line}");
            page.replace(line, "")
        };
        for (what, text) in [
            ("nothing", String::new()),
            ("another kind", without("thylacine system 1\n")),
            ("no version", without(&format!("version {}\n", about.sum))),
            ("half a version", page.replace(&about.sum, &about.sum[1..])),
            ("no build", without("build 1\n")),
            (
                "a build that is no number",
                page.replace("build 1", "build one"),
            ),
            ("no time", without(&format!("made {}\n", about.made))),
            (
                "a copy with no number",
                page.replace("before 3", "before x"),
            ),
        ] {
            assert_eq!(About::parse(&text), None, "{what}");
        }
    }

    #[test]
    fn what_a_run_that_was_cut_short_left_keeps_nobody_from_their_system() {
        let d = Dir::new("sys-left");
        let home = home_in(&d);
        home.install(&version(&d, 1), NOBODY).unwrap();
        let (dir, left) = (home.dir.clone(), home.part());
        fs::create_dir(home.kept(1)).unwrap();
        drop(home);
        fs::create_dir(&left).unwrap();
        fs::write(left.join(POOL), b"half of it").unwrap();
        let mode = |m| fs::set_permissions(&left, fs::Permissions::from_mode(m)).unwrap();
        mode(0o500);
        let given = own(Some(dir.clone()));
        mode(0o700);
        assert!(left.join(POOL).exists());
        let (home, template) = given.unwrap();
        assert!(template.is_none() && home.about().is_ok());
        drop(home);
        let (home, _) = own(Some(dir)).unwrap();
        assert!(!left.exists() && home.kept(1).exists());
    }

    #[test]
    fn one_app_has_it_at_a_time() {
        let d = Dir::new("sys-lock");
        let first = home_in(&d);
        let refused = Home::open(&first.dir).unwrap_err();
        assert!(refused.contains("running already"), "{refused}");
        drop(first);
        home_in(&d);
    }
}
