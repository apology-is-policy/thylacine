// Copies of files that take no room of their own: clonefile(2). Both have the same blocks of the Mac's disk until one is
// written to, holes and all. A copy that reads and writes would give a file of 64 GB with little in it 64 GB on
// some disks, so there is none in here.
use std::ffi::CString;
use std::io;
use std::os::unix::ffi::OsStrExt;
use std::path::Path;

pub fn name(path: &Path) -> io::Result<CString> {
    CString::new(path.as_os_str().as_bytes()).map_err(io::Error::from)
}

/// `to` is new, on the same disk.
pub fn file(from: &Path, to: &Path) -> io::Result<()> {
    const NOFOLLOW: u32 = 0x1; // CLONE_NOFOLLOW
    let (from, to) = (name(from)?, name(to)?);
    // SAFETY: two strings that end in a zero, for as long as the call takes.
    match unsafe { libc::clonefile(from.as_ptr(), to.as_ptr(), NOFOLLOW) } {
        0 => Ok(()),
        _ => Err(io::Error::last_os_error()),
    }
}

/// Whether that says that this disk has no clones, whatever file it is.
pub fn never(e: &io::Error) -> bool {
    matches!(
        e.raw_os_error(),
        Some(libc::ENOTSUP | libc::EOPNOTSUPP | libc::EXDEV)
    )
}

/// The bytes of a file that no clone of it shares: what its removal gives back.
pub fn alone(path: &Path) -> io::Result<u64> {
    const PRIVATE: u32 = 0x8; // ATTR_CMNEXT_PRIVATESIZE, in the group that FSOPT_ATTR_CMN_EXTENDED turns on
    const EXTENDED: u32 = 0x20;
    #[repr(C, packed(4))]
    #[derive(Default)]
    struct Said {
        length: u32,
        bytes: i64,
    }
    let path = name(path)?;
    // SAFETY: a struct of numbers, for which zero is one.
    let mut asked: libc::attrlist = unsafe { std::mem::zeroed() };
    asked.bitmapcount = libc::ATTR_BIT_MAP_COUNT;
    asked.forkattr = PRIVATE;
    let mut said = Said::default();
    // SAFETY: a string that ends in a zero, what is asked, and as much room for the answer as is said.
    let r = unsafe {
        libc::getattrlist(
            path.as_ptr(),
            (&raw mut asked).cast(),
            (&raw mut said).cast(),
            size_of::<Said>(),
            EXTENDED | libc::FSOPT_NOFOLLOW,
        )
    };
    let (length, bytes) = (said.length, said.bytes);
    match r {
        0 if length as usize == size_of::<Said>() => Ok(bytes.max(0) as u64),
        0 => Err(io::Error::from(io::ErrorKind::Unsupported)),
        _ => Err(io::Error::last_os_error()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::fs::{self, File, OpenOptions};
    use std::io::{Seek, SeekFrom, Write};
    use std::os::unix::fs::MetadataExt;

    #[test]
    fn a_clone_takes_no_room_until_it_is_written_to() {
        let dir = std::env::temp_dir().join(format!("thylacine-clone-{}", std::process::id()));
        fs::create_dir(&dir).unwrap();
        let (one, two) = (dir.join("one"), dir.join("two"));
        let mib = |n: usize| vec![7u8; n << 20];
        let mut file = File::create(&one).unwrap();
        file.write_all(&mib(8)).unwrap();
        file.set_len(64 << 30).unwrap();
        file.sync_all().unwrap();
        let before = alone(&one).unwrap();
        super::file(&one, &two).unwrap();
        let shared = (alone(&one).unwrap(), alone(&two).unwrap());
        let length = fs::metadata(&two).unwrap().len();
        let times = [&one, &two].map(|f| {
            let m = fs::metadata(f).unwrap();
            (m.mtime(), m.mtime_nsec())
        });
        let mut file = OpenOptions::new().write(true).open(&two).unwrap();
        file.seek(SeekFrom::Start(1 << 20)).unwrap();
        file.write_all(&vec![8u8; 2 << 20]).unwrap();
        file.sync_all().unwrap();
        let after = (alone(&one).unwrap(), alone(&two).unwrap());
        // A second one of that name is not made, and nothing is written over.
        let again = super::file(&one, &two).unwrap_err();
        fs::remove_dir_all(&dir).unwrap();
        assert!((8 << 20..9 << 20).contains(&before), "{before}");
        assert_eq!(shared, (0, 0));
        assert_eq!(length, 64 << 30);
        assert_eq!(times[0], times[1]);
        assert_eq!(after, (2 << 20, 2 << 20));
        assert_eq!(again.kind(), io::ErrorKind::AlreadyExists);
        assert!(!never(&again) && never(&io::Error::from_raw_os_error(libc::EXDEV)));
    }
}
