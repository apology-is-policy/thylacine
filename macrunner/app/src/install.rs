// The systems a person has (docs/MAC-RUNNER.md 4.7). The first is made at the first run from the guest in
// the app's bundle, which macrunner/pack-guest.py packed, and it is theirs from then on. Its files are of
// one bake, because the ramfs has the pool's key in it: an app that carries a newer guest goes on with
// the system that is here, and makes one of the newer guest beside it when the person asks for that.
use std::ffi::CString;
use std::fs::{self, DirBuilder, File, OpenOptions, TryLockError};
use std::io::{self, ErrorKind, Read, Seek, SeekFrom, Write};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::SystemTime;

use crate::flush;
use crate::vm::Guest;

const FORMAT: &str = "thylacine guest 1";

// Their names are a build directory's (vm::Guest::of_build).
const FILES: [&str; 5] = [
    "kernel/thylacine.bin",
    "ramfs.cpio",
    "disk.img",
    "fixtures/system.img",
    "fixtures/pool.img",
];

#[derive(Debug, PartialEq)]
struct Packed {
    name: &'static str,
    size: u64,
    /// Where its bytes belong, as (offset, length). All else in it is zero.
    runs: Vec<(u64, u64)>,
}

/// The Contents of this app's bundle.
pub fn contents() -> Result<PathBuf, String> {
    let program = std::env::current_exe()
        .and_then(|p| p.canonicalize())
        .map_err(|e| format!("where this app is: {e}"))?;
    // Contents/MacOS/Thylacine
    Ok(program.ancestors().nth(2).unwrap_or(Path::new("/")).into())
}

/// A guest as the bundle carries it.
#[derive(Debug)]
pub struct Template {
    data: PathBuf,
    files: Vec<Packed>,
    /// How many bytes it has, and their SHA-256.
    pub total: u64,
    pub sum: String,
}

impl Template {
    pub fn in_bundle() -> Result<Template, String> {
        Template::read(&contents()?.join("Resources/guest"))
            .map_err(|e| format!("There is no system in this copy of the app. {e}"))
    }

    fn no_room(&self) -> String {
        let need = self.total.div_ceil(1_000_000);
        format!("There is not enough room on this Mac's disk: it takes {need} MB.")
    }

    fn read(dir: &Path) -> Result<Template, String> {
        let (manifest, data) = (dir.join("manifest"), dir.join("data"));
        let text = fs::read_to_string(&manifest).map_err(|e| at(&manifest, e))?;
        let (files, total, sum) =
            parse(&text).ok_or_else(|| at(&manifest, "not one this app can read"))?;
        let has = fs::metadata(&data).map_err(|e| at(&data, e))?.len();
        if has != total {
            return Err(at(&data, format!("{has} bytes, and not {total}")));
        }
        Ok(Template {
            data,
            files,
            total,
            sum,
        })
    }
}

fn at(path: &Path, what: impl std::fmt::Display) -> String {
    format!("{}: {what}", path.display())
}

// The files, each of the five once, and the length and the sum of their bytes together.
fn parse(text: &str) -> Option<(Vec<Packed>, u64, String)> {
    let mut lines = text.lines();
    if lines.next()? != FORMAT {
        return None;
    }
    let mut files: Vec<Packed> = Vec::new();
    let mut total = 0u64;
    let mut due = 0u64; // runs of the last file that are still to come
    loop {
        let words: Vec<&str> = lines.next()?.split(' ').collect();
        match words[..] {
            ["file", name, size, runs] if due == 0 => {
                let name = FILES.into_iter().find(|f| *f == name)?;
                if files.iter().any(|f| f.name == name) {
                    return None;
                }
                due = runs.parse().ok()?;
                files.push(Packed {
                    name,
                    size: size.parse().ok()?,
                    runs: Vec::new(),
                });
            }
            ["run", offset, length] if due > 0 => {
                let (offset, length): (u64, u64) = (offset.parse().ok()?, length.parse().ok()?);
                let file = files.last_mut()?;
                let from = file.runs.last().map_or(0, |(o, l)| o + l);
                if offset < from || offset.checked_add(length)? > file.size {
                    return None;
                }
                file.runs.push((offset, length));
                total = total.checked_add(length)?;
                due -= 1;
            }
            ["end", length, sum] if due == 0 => {
                let whole = files.len() == FILES.len() && lines.next().is_none();
                let length: u64 = length.parse().ok()?;
                let is_sum =
                    sum.len() == 64 && sum.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'));
                return (whole && length == total && is_sum)
                    .then(|| (files, total, sum.to_string()));
            }
            _ => return None,
        }
    }
}

/// What a system says of the guest it was made from. One that does not say it is a system all the same.
#[derive(Clone, Debug, PartialEq)]
pub struct Origin {
    /// The version of the app that made it.
    pub app: String,
    pub sum: String,
    /// When it was made.
    pub made: SystemTime,
}

impl Origin {
    fn of(system: &Path) -> Origin {
        let path = system.join("made-from");
        let text = fs::read_to_string(&path).unwrap_or_default();
        let word = |key: &str| {
            let line = text.lines().find_map(|l| l.strip_prefix(key));
            line.unwrap_or_default().to_string()
        };
        let when = |path: &Path| fs::metadata(path).and_then(|m| m.modified());
        Origin {
            app: word("app "),
            sum: word("sha256 "),
            made: when(&path)
                .or_else(|_| when(system))
                .unwrap_or(SystemTime::UNIX_EPOCH),
        }
    }
}

/// The directory a person's systems are in. One app at a time has it.
#[derive(Debug)]
pub struct Home {
    dir: PathBuf,
    /// The same as it was given, links and all.
    given: PathBuf,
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

    /// Where the system that the machine starts from is, or will be.
    pub fn system(&self) -> PathBuf {
        self.dir.join("system")
    }

    // Where another one is kept.
    fn kept(&self, n: u32) -> PathBuf {
        self.dir.join(format!("system.{n}"))
    }

    fn part(&self) -> PathBuf {
        self.dir.join("system.new")
    }

    // What a run that was cut short while it made a system has left. Nobody has used it.
    fn clear(&self) -> Result<(), String> {
        match fs::remove_dir_all(self.part()) {
            Err(e) if e.kind() != ErrorKind::NotFound => Err(at(&self.part(), e)),
            _ => Ok(()),
        }
    }

    pub fn origin(&self) -> Origin {
        Origin::of(&self.system())
    }

    /// The systems beside the one that the machine starts from, the newest first.
    pub fn beside(&self) -> Vec<(u32, Origin)> {
        let mut all: Vec<(u32, Origin)> = fs::read_dir(&self.dir)
            .into_iter()
            .flatten()
            .flatten()
            .filter_map(|entry| {
                let n: u32 = entry
                    .file_name()
                    .to_str()?
                    .strip_prefix("system.")?
                    .parse()
                    .ok()?;
                // Its name as this app writes it, and not another that reads as the same number.
                let dir = self.kept(n);
                (entry.path() == dir && dir.is_dir()).then(|| (n, Origin::of(&dir)))
            })
            .collect();
        all.sort_by(|a, b| (b.1.made, b.0).cmp(&(a.1.made, a.0)));
        all
    }

    /// Make the system from what the bundle carries. `told` hears how much of it is written, out of
    /// how much.
    pub fn install(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        self.make(from, &self.system(), told)
    }

    /// The same beside the one that is there, which is not touched. Returns its number, for `take`.
    pub fn add(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<u32, String> {
        let free = |n: &u32| fs::symlink_metadata(self.kept(*n)).is_err();
        let n = (1..).find(free).ok_or("there are too many systems")?;
        self.make(from, &self.kept(n), told).map(|()| n)
    }

    /// Whether system `n`, which is kept, has what a machine starts from.
    pub fn whole(&self, n: u32) -> Result<(), String> {
        Guest::of_build(&self.kept(n)).map(drop)
    }

    /// Whether this Mac's disk has the room for one more. Where the disk does not say, the making finds out.
    pub fn room(&self, from: &Template) -> Result<(), String> {
        match room_on(&self.dir) {
            Ok(room) if room < from.total => Err(from.no_room()),
            _ => Ok(()),
        }
    }

    /// Have the machine start from system `n`, and keep the other one in its place. The two change names in
    /// one step, so that there is a system at any moment and none is lost. An error means that nothing has
    /// changed. No machine may be running.
    pub fn take(&self, n: u32) -> Result<(), String> {
        let (system, other) = (self.system(), self.kept(n));
        self.whole(n)?;
        swap(&system, &other).map_err(|e| at(&other, e))?;
        sync(&self.dir).map_err(|e| {
            // Perhaps not on the disk, so the next start could find either: back to the one it was.
            swap(&system, &other).ok();
            at(&self.dir, e)
        })
    }

    // The system is there whole or not at all: it is made under another name, and takes its own when the
    // disk has it.
    fn make(&self, from: &Template, to: &Path, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        self.clear()?;
        let made = unpack(from, &self.part(), told).and_then(|()| {
            fs::rename(self.part(), to)?;
            sync(&self.dir)
        });
        made.map_err(|e| {
            self.clear().ok();
            if e.kind() == ErrorKind::StorageFull {
                return from.no_room();
            }
            at(&self.dir, e)
        })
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
    // One that does not go takes room, and keeps nobody from the system that they have.
    if let Err(e) = home.clear() {
        eprintln!("thylacine-mac: {e}");
    }
    // Another app may have made it in the meantime.
    let template = template.filter(|_| !there(&home.dir));
    Ok((home, template))
}

// CommonCrypto's SHA-256, which is in every macOS program's libSystem.
pub struct Sum([u32; 26]);

extern "C" {
    fn CC_SHA256_Init(c: *mut [u32; 26]) -> libc::c_int;
    fn CC_SHA256_Update(c: *mut [u32; 26], data: *const u8, len: u32) -> libc::c_int;
    fn CC_SHA256_Final(sum: *mut u8, c: *mut [u32; 26]) -> libc::c_int;
}

impl Sum {
    fn new() -> Sum {
        let mut c = [0; 26];
        // SAFETY: a CC_SHA256_CTX is these 26 words.
        unsafe { CC_SHA256_Init(&mut c) };
        Sum(c)
    }

    fn add(&mut self, data: &[u8]) {
        for part in data.chunks(1 << 30) {
            // SAFETY: a context that was begun, and part.len() bytes.
            unsafe { CC_SHA256_Update(&mut self.0, part.as_ptr(), part.len() as u32) };
        }
    }

    fn end(mut self) -> String {
        let mut sum = [0u8; 32];
        // SAFETY: a context that was begun, and the 32 bytes a sum has.
        unsafe { CC_SHA256_Final(sum.as_mut_ptr(), &mut self.0) };
        sum.iter().map(|b| format!("{b:02x}")).collect()
    }

    pub fn of(data: &[u8]) -> String {
        let mut sum = Sum::new();
        sum.add(data);
        sum.end()
    }

    pub fn of_file(path: &Path) -> io::Result<String> {
        let (mut file, mut sum) = (File::open(path)?, Sum::new());
        let mut buf = vec![0u8; 1 << 20];
        loop {
            match file.read(&mut buf)? {
                0 => return Ok(sum.end()),
                n => sum.add(&buf[..n]),
            }
        }
    }
}

fn sync(dir: &Path) -> io::Result<()> {
    flush::file(&File::open(dir)?)
}

// How many bytes a person can still write on the disk that `dir` is on.
pub fn room_on(dir: &Path) -> io::Result<u64> {
    let dir = CString::new(dir.as_os_str().as_bytes())?;
    // SAFETY: a struct of numbers, for which zero is one.
    let mut disk: libc::statfs = unsafe { std::mem::zeroed() };
    // SAFETY: a string that ends in a zero and a place for the answer, for as long as the call takes.
    match unsafe { libc::statfs(dir.as_ptr(), &mut disk) } {
        // Not statvfs, whose count of blocks has 32 bits here: 16 TB.
        0 => Ok(disk.f_bavail.saturating_mul(u64::from(disk.f_bsize))),
        _ => Err(io::Error::last_os_error()),
    }
}

fn swap(a: &Path, b: &Path) -> io::Result<()> {
    let name = |p: &Path| CString::new(p.as_os_str().as_bytes()).map_err(io::Error::from);
    let (a, b) = (name(a)?, name(b)?);
    // SAFETY: two strings that end in a zero, for as long as the call takes.
    match unsafe { libc::renamex_np(a.as_ptr(), b.as_ptr(), libc::RENAME_SWAP) } {
        0 => Ok(()),
        _ => Err(io::Error::last_os_error()),
    }
}

fn unpack(from: &Template, part: &Path, told: &dyn Fn(u64, u64)) -> io::Result<()> {
    let mut dirs = DirBuilder::new();
    dirs.recursive(true).mode(0o700);
    dirs.create(part)?;
    let mut data = File::open(&from.data)?;
    let mut buf = vec![0u8; 1 << 20];
    let mut done = 0;
    let mut sum = Sum::new();
    for packed in &from.files {
        let path = part.join(packed.name);
        let dir = path.parent().unwrap_or(part);
        dirs.create(dir)?;
        let mut file = OpenOptions::new()
            .write(true)
            .create_new(true)
            .mode(0o600)
            .open(&path)?;
        file.set_len(packed.size)?;
        for &(offset, length) in &packed.runs {
            file.seek(SeekFrom::Start(offset))?;
            let mut left = length;
            while left > 0 {
                let n = left.min(buf.len() as u64);
                let piece = &mut buf[..n as usize];
                data.read_exact(piece)?;
                sum.add(piece);
                file.write_all(piece)?;
                left -= n;
                done += n;
                told(done, from.total);
            }
        }
        flush::file(&file)?;
        sync(dir)?;
    }
    let sum = sum.end();
    if sum != from.sum {
        let what = "what this copy of the app carries is not what was packed";
        return Err(io::Error::new(ErrorKind::InvalidData, what));
    }
    // Which guest this is, for an app of a later version that has a newer one: nothing else in the
    // system says it.
    let mut from = File::create(part.join("made-from"))?;
    let app = env!("CARGO_PKG_VERSION");
    write!(from, "{FORMAT}\napp {app}\nsha256 {sum}\n")?;
    flush::file(&from)?;
    sync(part)
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::os::unix::fs::{MetadataExt, PermissionsExt};

    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let d = std::env::temp_dir()
                .join(format!("thylacine-install-{name}-{}", std::process::id()));
            fs::create_dir(&d).unwrap();
            Dir(d.canonicalize().unwrap())
        }
        // A guest whose pool has two runs in a hundred MiB, and whose other files have one or none.
        fn template(&self) -> Template {
            let dir = self.0.join("guest");
            fs::create_dir(&dir).unwrap();
            fs::write(dir.join("manifest"), MANIFEST).unwrap();
            fs::write(dir.join("data"), DATA).unwrap();
            Template::read(&dir).unwrap()
        }
        fn home(&self) -> PathBuf {
            self.0.join("a person's/Thylacine")
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    const POOL: u64 = 100 << 20;
    const MANIFEST: &str = "thylacine guest 1\nfile kernel/thylacine.bin 6 1\nrun 0 6\n\
        file ramfs.cpio 5 1\nrun 0 5\nfile disk.img 65536 0\n\
        file fixtures/system.img 131072 0\nfile fixtures/pool.img 104857600 2\nrun 0 5\nrun 104857596 4\n\
        end 20 d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d\n";
    const DATA: &[u8] = b"kernelramfsfirstlast";
    const SUM: &str = "d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d"; // shasum -a 256

    #[test]
    fn a_system_is_made_as_it_was_packed() {
        let d = Dir::new("made");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        let said = RefCell::new(Vec::new());
        home.install(&template, &|done, of| said.borrow_mut().push((done, of)))
            .unwrap();
        let system = home.system();
        let read = |name: &str| fs::read(system.join(name)).unwrap();
        assert_eq!(read("kernel/thylacine.bin"), b"kernel");
        assert_eq!(read("ramfs.cpio"), b"ramfs");
        assert_eq!(read("disk.img"), vec![0; 65536]);
        assert_eq!(read("fixtures/system.img"), vec![0; 131072]);
        let pool = read("fixtures/pool.img");
        assert_eq!(pool.len() as u64, POOL);
        assert_eq!(&pool[..6], b"first\0");
        assert_eq!(&pool[pool.len() - 5..], b"\0last");
        assert!(pool[5..pool.len() - 4].iter().all(|b| *b == 0));
        // What is empty in it takes no room, and what is in it is its owner's.
        let of = |name: &str| fs::metadata(system.join(name)).unwrap();
        assert!(of("fixtures/pool.img").blocks() * 512 < 1 << 20);
        assert_eq!(of("fixtures/pool.img").permissions().mode() & 0o777, 0o600);
        assert_eq!(of("").permissions().mode() & 0o777, 0o700);
        assert_eq!(said.into_inner(), [(6, 20), (11, 20), (16, 20), (20, 20)]);
        assert!(!d.home().join("system.new").exists());
        // What it was made from is written down, by the sum of its bytes.
        let from = String::from_utf8(read("made-from")).unwrap();
        let said: Vec<&str> = from.lines().collect();
        assert_eq!((said[0], said.len()), ("thylacine guest 1", 3));
        assert!(said[1].starts_with("app "));
        assert_eq!(said[2], format!("sha256 {SUM}"));
        // It is what the machine starts from.
        Guest::of_build(&system).unwrap();
        let origin = home.origin();
        assert_eq!(origin.sum, SUM);
        assert_eq!(origin.app, env!("CARGO_PKG_VERSION"));
        assert!(origin.made.elapsed().unwrap().as_secs() < 60);
        assert_eq!(home.beside(), []);
    }

    fn pool_of(system: &Path) -> Vec<u8> {
        fs::read(system.join("ramfs.cpio")).unwrap()
    }

    #[test]
    fn a_new_system_is_made_beside_the_old_and_each_can_be_gone_back_to() {
        let d = Dir::new("beside");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        home.install(&template, &|_, _| ()).unwrap();
        // What its owner did with it, and what tells an app that it is of another version.
        fs::write(home.system().join("ramfs.cpio"), b"theirs").unwrap();
        let old = "thylacine guest 1\napp 0.0.0\nsha256 0123\n";
        fs::write(home.system().join("made-from"), old).unwrap();
        fs::write(home.folders(), "- kept=/a/folder\n").unwrap();
        // Names that are not this app's are nobody's system, and nor is a file.
        for name in ["system.01", "system.x", "system.", "system.-1", "system.+4"] {
            fs::create_dir(d.home().join(name)).unwrap();
        }
        fs::write(d.home().join("system.7"), "").unwrap();

        let n = home.add(&template, &|_, _| ()).unwrap();
        assert_eq!(n, 1);
        assert_eq!(pool_of(&home.system()), b"theirs");
        assert_eq!(home.origin().app, "0.0.0");
        let beside = home.beside();
        assert_eq!(beside.len(), 1);
        assert_eq!((beside[0].0, beside[0].1.sum.as_str()), (1, SUM));

        home.take(1).unwrap();
        assert_eq!(pool_of(&home.system()), b"ramfs");
        assert_eq!(home.origin().sum, SUM);
        let beside = home.beside();
        assert_eq!(beside.len(), 1);
        assert_eq!((beside[0].0, beside[0].1.app.as_str()), (1, "0.0.0"));
        assert_eq!(beside[0].1.sum, "0123");
        assert_eq!(pool_of(&home.kept(1)), b"theirs");
        assert!(home.folders().exists());

        home.take(1).unwrap();
        assert_eq!(pool_of(&home.system()), b"theirs");
        assert_eq!(pool_of(&home.kept(1)), b"ramfs");

        // Another one takes the next number that nothing has, a file neither.
        for n in 2..=6 {
            fs::create_dir(d.home().join(format!("system.{n}"))).unwrap();
        }
        assert_eq!(home.add(&template, &|_, _| ()).unwrap(), 8);
        assert!(!d.home().join("system.new").exists());
    }

    #[test]
    fn a_new_system_that_fails_leaves_the_old_one_and_nothing_beside_it() {
        let d = Dir::new("beside-fails");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        home.install(&template, &|_, _| ()).unwrap();
        fs::write(home.system().join("ramfs.cpio"), b"theirs").unwrap();
        fs::write(&template.data, &DATA[..18]).unwrap();
        home.add(&template, &|_, _| ()).unwrap_err();
        assert_eq!(home.beside(), []);
        assert!(!d.home().join("system.new").exists());
        // One that is not there, and one with a file missing, are not taken.
        home.take(1).unwrap_err();
        fs::write(&template.data, DATA).unwrap();
        assert_eq!(home.add(&template, &|_, _| ()).unwrap(), 1);
        home.whole(1).unwrap();
        fs::remove_file(home.kept(1).join("disk.img")).unwrap();
        home.whole(1).unwrap_err();
        let why = home.take(1).unwrap_err();
        assert!(why.contains("disk.img"), "{why}");
        assert_eq!(pool_of(&home.system()), b"theirs");
        assert!(home.kept(1).exists());
    }

    #[test]
    fn a_disk_without_the_room_is_known_before_anything_is_made() {
        let d = Dir::new("beside-room");
        let mut template = d.template();
        let home = Home::open(&d.home()).unwrap();
        home.room(&template).unwrap();
        template.total = u64::MAX;
        let why = home.room(&template).unwrap_err();
        assert!(why.contains("not enough room"), "{why}");
    }

    #[test]
    fn a_change_that_the_disk_does_not_confirm_is_taken_back() {
        let d = Dir::new("beside-unsure");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        home.install(&template, &|_, _| ()).unwrap();
        fs::write(home.system().join("ramfs.cpio"), b"theirs").unwrap();
        assert_eq!(home.add(&template, &|_, _| ()).unwrap(), 1);
        // Names can be changed in it, and it cannot be opened to be written out.
        let mode = |m| fs::set_permissions(d.home(), fs::Permissions::from_mode(m)).unwrap();
        mode(0o300);
        let done = home.take(1);
        mode(0o700);
        done.unwrap_err();
        assert_eq!(pool_of(&home.system()), b"theirs");
        assert_eq!(pool_of(&home.kept(1)), b"ramfs");
        home.take(1).unwrap();
        assert_eq!(pool_of(&home.system()), b"ramfs");
    }

    #[test]
    fn the_systems_are_told_the_newest_first() {
        let d = Dir::new("order");
        let home = Home::open(&d.home()).unwrap();
        let at = |s| SystemTime::UNIX_EPOCH + std::time::Duration::from_secs(s);
        for (n, made) in [(1, 2000), (2, 3000), (3, 1000), (4, 3000)] {
            fs::create_dir(home.kept(n)).unwrap();
            let file = File::create(home.kept(n).join("made-from")).unwrap();
            file.set_modified(at(made)).unwrap();
        }
        // One that does not say when it was made has the time of its directory.
        fs::create_dir(home.kept(5)).unwrap();
        File::open(home.kept(5))
            .unwrap()
            .set_modified(at(2500))
            .unwrap();
        let order: Vec<u32> = home.beside().iter().map(|(n, _)| *n).collect();
        assert_eq!(order, [4, 2, 5, 1, 3]);
    }

    #[test]
    fn what_was_not_packed_so_is_no_system() {
        let d = Dir::new("sum");
        let template = d.template();
        fs::write(&template.data, b"kernelramfsfirstlasT").unwrap();
        let home = Home::open(&d.home()).unwrap();
        let why = home.install(&template, &|_, _| ()).unwrap_err();
        assert!(why.contains("not what was packed"), "{why}");
        assert!(!home.system().exists());
        assert!(!d.home().join("system.new").exists());
    }

    #[test]
    fn what_a_run_that_was_cut_short_left_goes_at_the_next_start() {
        let d = Dir::new("left");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        home.install(&template, &|_, _| ()).unwrap();
        drop(home);
        let left = d.home().join("system.new/fixtures");
        fs::create_dir_all(&left).unwrap();
        fs::write(left.join("pool.img"), b"half of it").unwrap();
        fs::create_dir(d.home().join("system.1")).unwrap();
        let (home, template) = own(Some(d.home())).unwrap();
        assert!(template.is_none());
        assert!(!d.home().join("system.new").exists());
        assert!(home.system().exists() && home.kept(1).exists());
    }

    #[test]
    fn what_was_left_and_does_not_go_keeps_nobody_from_their_system() {
        let d = Dir::new("left-stays");
        let home = Home::open(&d.home()).unwrap();
        home.install(&d.template(), &|_, _| ()).unwrap();
        drop(home);
        let left = d.home().join("system.new");
        fs::create_dir(&left).unwrap();
        fs::write(left.join("disk.img"), b"half of it").unwrap();
        let mode = |m| fs::set_permissions(&left, fs::Permissions::from_mode(m)).unwrap();
        mode(0o500);
        let given = own(Some(d.home()));
        mode(0o700);
        assert!(left.join("disk.img").exists());
        let (home, template) = given.unwrap();
        assert!(template.is_none() && home.system().exists());
    }

    #[test]
    fn a_first_run_that_was_cut_short_is_made_again() {
        let d = Dir::new("cut");
        let template = d.template();
        let home = Home::open(&d.home()).unwrap();
        let left = d.home().join("system.new/fixtures");
        fs::create_dir_all(&left).unwrap();
        fs::write(left.join("pool.img"), b"half of it").unwrap();
        assert!(!home.system().exists());
        home.install(&template, &|_, _| ()).unwrap();
        let pool = fs::metadata(home.system().join("fixtures/pool.img")).unwrap();
        assert_eq!(pool.len(), POOL);
    }

    #[test]
    fn one_that_fails_leaves_nothing_and_no_system() {
        let d = Dir::new("fails");
        let template = d.template();
        // Its bytes end before the pool's last run, as when the bundle goes away under the app.
        fs::write(&template.data, &DATA[..18]).unwrap();
        let home = Home::open(&d.home()).unwrap();
        home.install(&template, &|_, _| ()).unwrap_err();
        assert!(!home.system().exists());
        assert!(!d.home().join("system.new").exists());
        // Another try is not stopped by the one that failed.
        fs::write(&template.data, DATA).unwrap();
        home.install(&template, &|_, _| ()).unwrap();
        // A system that is there is not written over.
        fs::write(home.system().join("ramfs.cpio"), b"theirs").unwrap();
        home.install(&template, &|_, _| ()).unwrap_err();
        assert_eq!(
            fs::read(home.system().join("ramfs.cpio")).unwrap(),
            b"theirs"
        );
    }

    #[test]
    fn one_app_has_it_at_a_time() {
        let d = Dir::new("lock");
        let first = Home::open(&d.home()).unwrap();
        let refused = Home::open(&d.home()).unwrap_err();
        assert!(refused.contains("running already"), "{refused}");
        drop(first);
        Home::open(&d.home()).unwrap();
    }

    #[test]
    fn a_manifest_is_read_whole_or_not_at_all() {
        const END: &str =
            "end 20 d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d\n";
        let (_, length, sum) = parse(MANIFEST).unwrap();
        assert_eq!((length, sum.as_str()), (DATA.len() as u64, SUM));
        let without = |line: &str| {
            assert_eq!(MANIFEST.matches(line).count(), 1, "{line}");
            MANIFEST.replace(line, "")
        };
        let with = |old: &str, new: &str| {
            assert_eq!(MANIFEST.matches(old).count(), 1, "{old}");
            MANIFEST.replace(old, new)
        };
        for (what, text) in [
            ("nothing", String::new()),
            ("another version", with("guest 1", "guest 2")),
            ("cut before its end", without(END)),
            ("more after its end", format!("{MANIFEST}{END}")),
            ("another length", with("end 20", "end 21")),
            ("a file short", without("file disk.img 65536 0\n")),
            (
                "no disk for the system",
                without("file fixtures/system.img 131072 0\n"),
            ),
            (
                "a file twice",
                with("file disk.img 65536", "file ramfs.cpio 65536"),
            ),
            ("a file it has no name for", with("disk.img", "../disk.img")),
            ("a run short", without("run 104857596 4\n")),
            (
                "a run too many",
                with("pool.img 104857600 2", "pool.img 104857600 1"),
            ),
            ("a run past the end", with("run 104857596", "run 104857597")),
            ("a run into the one before", with("run 104857596", "run 4")),
            (
                "a run whose end has no number",
                with("104857596 4", "18446744073709551615 4"),
            ),
            ("a word more", with("end 20", "end 20 20")),
            ("no sum", MANIFEST.replace(&format!(" {SUM}"), "")),
            ("a sum too short", with(SUM, &SUM[1..])),
            ("a sum in capitals", with(SUM, &SUM.to_uppercase())),
        ] {
            assert!(parse(&text).is_none(), "{what}");
        }
    }
}
