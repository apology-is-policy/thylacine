// The archive that a person's system starts with. All people get the same one, and it has nobody's key in it:
// here the key of a person's own disk comes in, behind everything else (docs/SYSTEM-DISK-DESIGN.md 7.2). The
// archive is a cpio of the "newc" kind; tools/mkcpio.py --add does the same to the byte, for the build's own.
use std::fs::{self, File, OpenOptions};
use std::io::{self, ErrorKind, Seek, SeekFrom, Write};
use std::os::unix::fs::{FileExt, OpenOptionsExt, PermissionsExt};
use std::path::Path;

use crate::clone;
use crate::flush;

/// What joey opens the person's disk with.
const NAME: &str = "bin/system.key";
const LAST: &str = "TRAILER!!!";
const MAGIC: &[u8] = b"070701";
/// The magic and thirteen numbers of eight digits.
const HEADER: usize = 110;
const FILE: u32 = 0o100000;
/// No name in it is longer than a path may be.
const LONGEST: u64 = 1024;

fn odd(what: &str) -> io::Error {
    io::Error::new(ErrorKind::InvalidData, format!("the archive {what}"))
}

fn aligned(at: u64) -> u64 {
    at.next_multiple_of(4)
}

// One member as it stands in the archive.
fn member(name: &str, data: &[u8], mode: u32) -> Vec<u8> {
    let mut m = MAGIC.to_vec();
    let numbers = [
        0,
        u64::from(mode),
        0,
        0,
        1, // links
        0,
        data.len() as u64,
        0,
        0,
        0,
        0,
        name.len() as u64 + 1,
        0,
    ];
    let numbers = numbers.map(|n: u64| format!("{n:08x}"));
    m.extend(numbers.concat().bytes());
    m.extend(name.bytes());
    m.push(0);
    m.resize(aligned(m.len() as u64) as usize, 0);
    m.extend(data);
    m.resize(aligned(m.len() as u64) as usize, 0);
    m
}

// Where the member begins that says that nothing more comes.
fn end(archive: &File) -> io::Result<u64> {
    let mut at = 0;
    loop {
        let mut header = [0u8; HEADER];
        archive.read_exact_at(&mut header, at)?;
        if !header.starts_with(MAGIC) {
            return Err(odd("is not one"));
        }
        let number = |n: usize| {
            let digits = &header[MAGIC.len() + 8 * n..][..8];
            let digits = std::str::from_utf8(digits).ok();
            digits
                .and_then(|d| u64::from_str_radix(d, 16).ok())
                .ok_or_else(|| odd("has a number that is none"))
        };
        let (size, name) = (number(6)?, number(11)?);
        if !(1..=LONGEST).contains(&name) {
            return Err(odd("has a name without an end"));
        }
        let mut said = vec![0u8; name as usize];
        archive.read_exact_at(&mut said, at + HEADER as u64)?;
        said.pop();
        if said == LAST.as_bytes() {
            return Ok(at);
        }
        if said == NAME.as_bytes() {
            return Err(odd("has a key already"));
        }
        at = aligned(aligned(at + HEADER as u64 + name) + size);
    }
}

/// Makes `to` of `archive` and `key`. It is there whole or not at all.
pub fn with_key(archive: &Path, key: &[u8], to: &Path) -> io::Result<()> {
    let part = to.with_extension("new");
    match fs::remove_file(&part) {
        Err(e) if e.kind() != ErrorKind::NotFound => return Err(e),
        _ => {}
    }
    let made = add(archive, key, &part).and_then(|()| {
        fs::rename(&part, to)?;
        flush::file(&File::open(to.parent().unwrap_or(Path::new("/")))?)
    });
    made.inspect_err(|_| {
        fs::remove_file(&part).ok();
    })
}

fn add(archive: &Path, key: &[u8], part: &Path) -> io::Result<()> {
    // A clone takes no room. Where there are none, a copy takes what it has.
    match clone::file(archive, part) {
        Err(e) if clone::never(&e) => fs::copy(archive, part).map(drop)?,
        done => done?,
    }
    fs::set_permissions(part, fs::Permissions::from_mode(0o600))?;
    let mut file = OpenOptions::new()
        .read(true)
        .write(true)
        .custom_flags(libc::O_NOFOLLOW)
        .open(part)?;
    let end = end(&file)?;
    file.set_len(end)?;
    file.seek(SeekFrom::Start(end))?;
    file.write_all(&member(NAME, key, FILE | 0o400))?;
    file.write_all(&member(LAST, b"", 0))?;
    flush::file(&file)
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use std::os::unix::fs::MetadataExt;
    use std::path::PathBuf;
    use std::process::Command;

    struct Dir(PathBuf);
    impl Dir {
        fn new(name: &str) -> Dir {
            let id = std::process::id();
            let d = std::env::temp_dir().join(format!("thylacine-archive-{name}-{id}"));
            fs::create_dir(&d).unwrap();
            Dir(d)
        }
    }
    impl Drop for Dir {
        fn drop(&mut self) {
            fs::remove_dir_all(&self.0).ok();
        }
    }

    // Lengths of data and of names on each side of a multiple of four.
    pub fn members() -> Vec<u8> {
        let mut all = member("bin", b"", 0o040755);
        for (name, data) in [
            ("bin/a", &b""[..]),
            ("bin/ab", b"1"),
            ("bin/abc", b"12"),
            ("bin/abcd", b"123"),
            ("bin/system-disk.key", b"1234"),
            ("bin/abcde", b"TRAILER!!!\0"),
        ] {
            all.extend(member(name, data, FILE | 0o755));
        }
        all
    }

    pub fn last() -> Vec<u8> {
        member(LAST, b"", 0)
    }

    #[test]
    fn it_is_what_the_builds_own_tool_makes() {
        let d = Dir::new("same");
        let tool = Path::new(env!("CARGO_MANIFEST_DIR")).join("../../tools/mkcpio.py");
        let (from, to, theirs) = (d.0.join("a.cpio"), d.0.join("b.cpio"), d.0.join("c.cpio"));
        let whole = [members(), member(LAST, b"", 0)].concat();
        fs::write(&from, &whole).unwrap();
        for length in [0usize, 1, 2, 3, 4, 3656] {
            let key: Vec<u8> = (0..length).map(|n| (n * 7 % 251) as u8).collect();
            fs::write(d.0.join("key"), &key).unwrap();
            with_key(&from, &key, &to).unwrap();
            let made = Command::new("python3")
                .args(["-B".as_ref(), tool.as_os_str(), "--add".as_ref()])
                .args([&from, &theirs, Path::new(NAME), &d.0.join("key")])
                .output()
                .unwrap();
            assert!(made.status.success(), "{made:?}");
            let ours = fs::read(&to).unwrap();
            assert_eq!(ours, fs::read(&theirs).unwrap(), "a key of {length}");
            assert!(ours.starts_with(&members()) && ours.len() % 4 == 0);
        }
        // One that is there is replaced, its owner alone reads it, and the one for everybody is as it was.
        assert_eq!(fs::metadata(&to).unwrap().mode() & 0o777, 0o600);
        assert_eq!(fs::read(&from).unwrap(), whole);
        assert!(!d.0.join("b.new").exists());
    }

    #[test]
    fn what_is_no_archive_or_has_a_key_makes_none() {
        let d = Dir::new("odd");
        let (from, to) = (d.0.join("a.cpio"), d.0.join("b.cpio"));
        let last = member(LAST, b"", 0);
        let keyed = [members(), member(NAME, b"somebody's", FILE | 0o400), last].concat();
        let mut nameless = member("bin", b"", 0o040755);
        nameless[HEADER - 16..HEADER - 8].copy_from_slice(b"00000000");
        let mut signed = member("bin", b"", 0o040755);
        signed[HEADER - 16..HEADER - 8].copy_from_slice(b"+0000004");
        for (what, why) in [
            (keyed, "a key already"),
            (members(), "failed to fill"),
            (b"not one at all".repeat(20), "is not one"),
            (nameless, "without an end"),
            (Vec::new(), "failed to fill"),
        ] {
            fs::write(&from, what).unwrap();
            let said = with_key(&from, b"key", &to).unwrap_err().to_string();
            assert!(said.contains(why), "{said}, and not {why}");
            assert_eq!(fs::read_dir(&d.0).unwrap().count(), 1, "{why}");
        }
        fs::write(&from, signed).unwrap();
        with_key(&from, b"key", &to).unwrap_err();
    }
}
