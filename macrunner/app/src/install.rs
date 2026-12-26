// The guest that the app's bundle carries, as macrunner/pack-guest.py packed it: what everybody's system starts
// with (docs/SYSTEM-DISK-DESIGN.md 7). It is unpacked into the versions that a person's systems name (systems).
use std::ffi::CString;
use std::fs::{self, DirBuilder, File, OpenOptions};
use std::io::{self, ErrorKind, Read, Seek, SeekFrom, Write};
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{DirBuilderExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

use crate::flush;

const FORMAT: &str = "thylacine guest 2";

// Their names are a build directory's (vm::Guest::of_build).
const FILES: [&str; 3] = ["kernel/thylacine.bin", "ramfs.cpio", "fixtures/system.img"];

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
    /// The number of the app's build that it was packed for: of two, the newer one's is not the smaller.
    pub build: u64,
    /// How many bytes it has, and their SHA-256.
    pub total: u64,
    pub sum: String,
}

impl Template {
    pub fn in_bundle() -> Result<Template, String> {
        Template::read(&contents()?.join("Resources/guest"))
            .map_err(|e| format!("There is no system in this copy of the app. {e}"))
    }

    pub fn no_room(&self) -> String {
        let need = self.total.div_ceil(1_000_000);
        format!("There is not enough room on this Mac's disk: it takes {need} MB.")
    }

    pub fn read(dir: &Path) -> Result<Template, String> {
        let (manifest, data) = (dir.join("manifest"), dir.join("data"));
        let text = fs::read_to_string(&manifest).map_err(|e| at(&manifest, e))?;
        let (build, files, total, sum) =
            parse(&text).ok_or_else(|| at(&manifest, "not one this app can read"))?;
        let has = fs::metadata(&data).map_err(|e| at(&data, e))?.len();
        if has != total {
            return Err(at(&data, format!("{has} bytes, and not {total}")));
        }
        Ok(Template {
            data,
            files,
            build,
            total,
            sum,
        })
    }

    /// What is there of it once it is unpacked: the files, and the page with which guest it is.
    pub fn is_whole(dir: &Path) -> Result<(), String> {
        for name in FILES.into_iter().chain(["made-from"]) {
            let path = dir.join(name);
            fs::metadata(&path).map_err(|e| at(&path, e))?;
        }
        Ok(())
    }
}

pub fn at(path: &Path, what: impl std::fmt::Display) -> String {
    format!("{}: {what}", path.display())
}

/// The SHA-256 of something, as this app writes it.
pub fn is_sum(text: &str) -> bool {
    text.len() == 64 && text.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

// The number of its build; the files, each of the three once; and the length and the sum of their bytes together.
fn parse(text: &str) -> Option<(u64, Vec<Packed>, u64, String)> {
    let mut lines = text.lines();
    if lines.next()? != FORMAT {
        return None;
    }
    let build = lines.next()?.strip_prefix("build ")?.parse().ok()?;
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
                return (whole && length == total && is_sum(sum))
                    .then(|| (build, files, total, sum.to_string()));
            }
            _ => return None,
        }
    }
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

pub fn sync(dir: &Path) -> io::Result<()> {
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

/// Into a directory that is not there yet. `told` hears how much of it is written, out of how much.
pub fn unpack(from: &Template, part: &Path, told: &dyn Fn(u64, u64)) -> io::Result<()> {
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
    let mut page = File::create(part.join("made-from"))?;
    let (app, build) = (env!("CARGO_PKG_VERSION"), from.build);
    write!(page, "{FORMAT}\napp {app}\nbuild {build}\nsha256 {sum}\n")?;
    flush::file(&page)?;
    sync(part)
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::os::unix::fs::{MetadataExt, PermissionsExt};

    pub struct Dir(pub PathBuf);
    impl Dir {
        pub fn new(name: &str) -> Dir {
            let d = std::env::temp_dir()
                .join(format!("thylacine-install-{name}-{}", std::process::id()));
            fs::create_dir(&d).unwrap();
            Dir(d.canonicalize().unwrap())
        }
        // A guest whose system disk has two runs in a hundred MiB, and whose other files have one.
        pub fn template(&self) -> Template {
            self.guest("guest", MANIFEST, DATA)
        }
        pub fn guest(&self, name: &str, manifest: &str, data: &[u8]) -> Template {
            let dir = self.0.join(name);
            fs::create_dir(&dir).unwrap();
            fs::write(dir.join("manifest"), manifest).unwrap();
            fs::write(dir.join("data"), data).unwrap();
            Template::read(&dir).unwrap()
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }
    impl Template {
        // Its bytes end before the last run, as when the bundle goes away under the app.
        pub fn cut(&self) {
            fs::write(&self.data, &DATA[..18]).unwrap();
        }
        pub fn mend(&self) {
            fs::write(&self.data, DATA).unwrap();
        }
    }

    const DISK: u64 = 100 << 20;
    const MANIFEST: &str = "thylacine guest 2\nbuild 7\nfile kernel/thylacine.bin 6 1\nrun 0 6\n\
        file ramfs.cpio 5 1\nrun 0 5\nfile fixtures/system.img 104857600 2\nrun 0 5\nrun 104857596 4\n\
        end 20 d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d\n";
    const DATA: &[u8] = b"kernelramfsfirstlast";
    const SUM: &str = "d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d"; // shasum -a 256

    #[test]
    fn a_guest_is_laid_out_as_it_was_packed() {
        let d = Dir::new("made");
        let (template, to) = (d.template(), d.0.join("version"));
        let said = RefCell::new(Vec::new());
        unpack(&template, &to, &|done, of| {
            said.borrow_mut().push((done, of))
        })
        .unwrap();
        let read = |name: &str| fs::read(to.join(name)).unwrap();
        assert_eq!(read("kernel/thylacine.bin"), b"kernel");
        assert_eq!(read("ramfs.cpio"), b"ramfs");
        let disk = read("fixtures/system.img");
        assert_eq!(disk.len() as u64, DISK);
        assert_eq!(&disk[..6], b"first\0");
        assert_eq!(&disk[disk.len() - 5..], b"\0last");
        assert!(disk[5..disk.len() - 4].iter().all(|b| *b == 0));
        // What is empty in it takes no room, and what is in it is its owner's.
        let of = |name: &str| fs::metadata(to.join(name)).unwrap();
        assert!(of("fixtures/system.img").blocks() * 512 < 1 << 20);
        assert_eq!(of("ramfs.cpio").permissions().mode() & 0o777, 0o600);
        assert_eq!(of("").permissions().mode() & 0o777, 0o700);
        assert_eq!(said.into_inner(), [(6, 20), (11, 20), (16, 20), (20, 20)]);
        // Which one it is is written down, by the sum of its bytes.
        let app = env!("CARGO_PKG_VERSION");
        let page = format!("thylacine guest 2\napp {app}\nbuild 7\nsha256 {SUM}\n");
        assert_eq!(read("made-from"), page.as_bytes());
        Template::is_whole(&to).unwrap();
        fs::remove_file(to.join("fixtures/system.img")).unwrap();
        let why = Template::is_whole(&to).unwrap_err();
        assert!(why.contains("system.img"), "{why}");
    }

    #[test]
    fn what_was_not_packed_so_is_no_guest() {
        let d = Dir::new("sum");
        let template = d.template();
        fs::write(&template.data, b"kernelramfsfirstlasT").unwrap();
        let why = unpack(&template, &d.0.join("version"), &|_, _| ()).unwrap_err();
        assert!(why.to_string().contains("not what was packed"), "{why}");
        // The length is seen before anything is made.
        fs::write(&template.data, b"kernelramfsfirstlas").unwrap();
        let why = Template::read(&d.0.join("guest")).unwrap_err();
        assert!(why.contains("19 bytes, and not 20"), "{why}");
    }

    #[test]
    fn a_manifest_is_read_whole_or_not_at_all() {
        const END: &str =
            "end 20 d064d74b176dd74d6abb4b10b12c396e88130e4ca383a95e7a2c0e0c61657b6d\n";
        let (build, _, length, sum) = parse(MANIFEST).unwrap();
        assert_eq!((build, length, sum.as_str()), (7, DATA.len() as u64, SUM));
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
            ("another version", with("guest 2", "guest 1")),
            ("no number of a build", without("build 7\n")),
            ("a build that is no number", with("build 7", "build seven")),
            ("cut before its end", without(END)),
            ("more after its end", format!("{MANIFEST}{END}")),
            ("another length", with("end 20", "end 21")),
            ("a file short", without("file ramfs.cpio 5 1\nrun 0 5\n")),
            (
                "a file twice",
                with("file ramfs.cpio", "file kernel/thylacine.bin"),
            ),
            (
                "a file it has no name for",
                with("ramfs.cpio", "../ramfs.cpio"),
            ),
            ("a person's own disk", with("system.img", "pool.img")),
            ("a run short", without("run 104857596 4\n")),
            ("a run too many", with("104857600 2", "104857600 1")),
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
