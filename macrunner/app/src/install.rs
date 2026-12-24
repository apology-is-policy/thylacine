// The system a person has (docs/MAC-RUNNER.md 4.7). It is made at the first run from the guest in the
// app's bundle, which macrunner/pack-guest.py packed, and it is theirs from then on. Its files are of
// one bake, because the ramfs has the pool's key in it: an app that carries a newer guest goes on with
// the system that is here.
use std::fs::{self, DirBuilder, File, OpenOptions, TryLockError};
use std::io::{self, ErrorKind, Read, Seek, SeekFrom, Write};
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

use crate::flush;

const FORMAT: &str = "thylacine guest 1";

// Their names are a build directory's (vm::Guest::of_build).
const FILES: [&str; 4] = [
    "kernel/thylacine.bin",
    "ramfs.cpio",
    "disk.img",
    "fixtures/pool.img",
];

#[derive(Debug, PartialEq)]
struct Packed {
    name: &'static str,
    size: u64,
    /// Where its bytes belong, as (offset, length). All else in it is zero.
    runs: Vec<(u64, u64)>,
}

/// A guest as the bundle carries it.
#[derive(Debug)]
pub struct Template {
    data: PathBuf,
    files: Vec<Packed>,
    total: u64,
}

impl Template {
    fn in_bundle() -> Result<Template, String> {
        let program = std::env::current_exe()
            .and_then(|p| p.canonicalize())
            .map_err(|e| format!("where this app is: {e}"))?;
        // Contents/MacOS/Thylacine
        let contents = program.ancestors().nth(2).unwrap_or(Path::new("/"));
        Template::read(&contents.join("Resources/guest"))
            .map_err(|e| format!("There is no system in this copy of the app. {e}"))
    }

    fn read(dir: &Path) -> Result<Template, String> {
        let (manifest, data) = (dir.join("manifest"), dir.join("data"));
        let text = fs::read_to_string(&manifest).map_err(|e| at(&manifest, e))?;
        let (files, total) =
            parse(&text).ok_or_else(|| at(&manifest, "not one this app can read"))?;
        let has = fs::metadata(&data).map_err(|e| at(&data, e))?.len();
        if has != total {
            return Err(at(&data, format!("{has} bytes, and not {total}")));
        }
        Ok(Template { data, files, total })
    }
}

fn at(path: &Path, what: impl std::fmt::Display) -> String {
    format!("{}: {what}", path.display())
}

// The files, each of the four once, and the length of their bytes together.
fn parse(text: &str) -> Option<(Vec<Packed>, u64)> {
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
            ["end", sum] if due == 0 => {
                let whole = files.len() == FILES.len() && lines.next().is_none();
                let sum: u64 = sum.parse().ok()?;
                return (whole && sum == total).then_some((files, total));
            }
            _ => return None,
        }
    }
}

/// The directory a person's system is in. One app at a time has it.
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

    /// Where the system is, or will be.
    pub fn system(&self) -> PathBuf {
        self.dir.join("system")
    }

    /// Make the system from what the bundle carries. `told` hears how much of it is written, out of
    /// how much. The system is there whole or not at all: it is made under another name, and takes its
    /// own when the disk has it.
    pub fn install(&self, from: &Template, told: &dyn Fn(u64, u64)) -> Result<(), String> {
        let part = self.dir.join("system.new");
        // What a first run that was cut short has left.
        let clear = || match fs::remove_dir_all(&part) {
            Err(e) if e.kind() != ErrorKind::NotFound => Err(at(&part, e)),
            _ => Ok(()),
        };
        clear()?;
        let made = unpack(from, &part, told).and_then(|()| {
            fs::rename(&part, self.system())?;
            sync(&self.dir)
        });
        made.map_err(|e| {
            clear().ok();
            if e.kind() == ErrorKind::StorageFull {
                let need = from.total.div_ceil(1_000_000);
                return format!("There is not enough room on this Mac's disk: it takes {need} MB.");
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
    // Another app may have made it in the meantime.
    let template = template.filter(|_| !there(&home.dir));
    Ok((home, template))
}

// CommonCrypto's SHA-256, which is in every macOS program's libSystem.
struct Sum([u32; 26]);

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
}

fn sync(dir: &Path) -> io::Result<()> {
    flush::file(&File::open(dir)?)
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
    // Which guest this is, for an app of a later version that has a newer one: nothing else in the
    // system says it.
    let mut from = File::create(part.join("made-from"))?;
    let app = env!("CARGO_PKG_VERSION");
    write!(from, "{FORMAT}\napp {app}\nsha256 {}\n", sum.end())?;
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
        file fixtures/pool.img 104857600 2\nrun 0 5\nrun 104857596 4\nend 20\n";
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
        crate::vm::Guest::of_build(&system).unwrap();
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
        assert_eq!(parse(MANIFEST).unwrap().1, DATA.len() as u64);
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
            ("cut before its end", without("end 20\n")),
            ("more after its end", format!("{MANIFEST}end 20\n")),
            ("another sum", with("end 20", "end 21")),
            ("a file short", without("file disk.img 65536 0\n")),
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
        ] {
            assert!(parse(&text).is_none(), "{what}");
        }
    }
}
