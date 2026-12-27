// What a file holds, on the medium itself. macOS's fsync(2) stops at the drive, whose cache can still
// lose it; F_FULLFSYNC has the drive write its cache out. A file system that has no such request (a
// server's, an exFAT stick) gets fsync(2), as from Go's File.Sync and from our QEMU's own flush.
use std::fs::{self, File};
use std::io;
use std::os::fd::{AsRawFd, RawFd};
use std::path::Path;
use std::sync::Once;

static WEAKER: Once = Once::new();

pub fn file(f: &File) -> io::Result<()> {
    descriptor(f.as_raw_fd())
}

pub fn descriptor(fd: RawFd) -> io::Result<()> {
    durable(
        // SAFETY: F_FULLFSYNC takes no argument, and a number that is no descriptor is EBADF.
        || unsafe { libc::fcntl(fd, libc::F_FULLFSYNC) },
        // SAFETY: as above.
        || unsafe { libc::fsync(fd) },
    )?;
    #[cfg(test)]
    tests::is_written(fd);
    Ok(())
}

/// `from` is called `to` when this returns, after a power cut too. What is in it may be on the disk or not.
pub fn moved(from: &Path, to: &Path) -> io::Result<()> {
    step();
    fs::rename(from, to)?;
    step();
    file(&File::open(to.parent().unwrap_or(Path::new("/")))?)
}

/// The same for something new, a file or a directory with all that is in it: that is on the disk already, so
/// whoever finds the name finds the whole.
pub fn named(from: &Path, to: &Path) -> io::Result<()> {
    #[cfg(test)]
    tests::must_be_written(from);
    moved(from, to)
}

/// Here the app may be killed, or the disk refuse what it is asked: the tests look at what is there then.
#[cfg(not(test))]
pub fn step() {}
#[cfg(test)]
pub use tests::step;

fn durable(full: impl Fn() -> libc::c_int, plain: impl Fn() -> libc::c_int) -> io::Result<()> {
    let Err(e) = retried(full) else {
        return Ok(());
    };
    match e.raw_os_error() {
        Some(libc::ENOTSUP | libc::EOPNOTSUPP | libc::ENOTTY | libc::EINVAL) => {
            WEAKER.call_once(|| {
                eprintln!("thylacine-mac: a file system here cannot have its drive flushed: what is written there waits in the drive's own cache")
            });
            retried(plain)
        }
        _ => Err(e),
    }
}

fn retried(call: impl Fn() -> libc::c_int) -> io::Result<()> {
    loop {
        if call() >= 0 {
            return Ok(());
        }
        let e = io::Error::last_os_error();
        if e.kind() != io::ErrorKind::Interrupted {
            return Err(e);
        }
    }
}

#[cfg(test)]
pub mod tests {
    use super::*;
    use std::cell::{Cell, RefCell};
    use std::collections::HashMap;
    use std::mem::ManuallyDrop;
    use std::os::fd::FromRawFd;
    use std::os::unix::fs::{MetadataExt, PermissionsExt};
    use std::panic::{catch_unwind, resume_unwind, AssertUnwindSafe};

    type Written = HashMap<u64, (i64, i64, u64)>;
    thread_local! {
        // How many steps this thread may still take. None: as many as there are.
        static LEFT: RefCell<Option<u32>> = const { RefCell::new(None) };
        // What happens then, if the app is not killed.
        static THEN: RefCell<Option<Box<dyn FnOnce()>>> = const { RefCell::new(None) };
        // What this thread has had written out, as it was then.
        static WRITTEN: RefCell<Written> = RefCell::new(HashMap::new());
    }
    struct Killed;
    pub fn step() {
        let over = LEFT.with_borrow_mut(|left| match left {
            Some(0) => true,
            Some(n) => {
                *n -= 1;
                false
            }
            None => false,
        });
        if over {
            match THEN.take() {
                None => resume_unwind(Box::new(Killed)),
                Some(then) => {
                    LEFT.set(None);
                    then()
                }
            }
        }
    }
    /// Does that, and from step `n` on the directory has another mode: 0o500 takes no names, 0o300 cannot be
    /// written out, and nothing in 0o000 can be reached. Whether it came to that step.
    pub fn refused_from<T>(n: u32, dir: &Path, with: u32, does: impl FnOnce() -> T) -> (T, bool) {
        let mode = |dir: &Path, mode| {
            fs::set_permissions(dir, fs::Permissions::from_mode(mode)).unwrap();
        };
        let at = dir.to_path_buf();
        THEN.set(Some(Box::new(move || mode(&at, with))));
        LEFT.set(Some(n));
        let done = does();
        LEFT.set(None);
        mode(dir, 0o700);
        (done, THEN.take().is_none())
    }
    /// Does that, and is killed before step `n`. Whether it came to its end before.
    pub fn killed_at(n: u32, does: impl FnOnce()) -> bool {
        LEFT.set(Some(n));
        let done = catch_unwind(AssertUnwindSafe(does));
        LEFT.set(None);
        match done {
            Ok(()) => true,
            Err(why) if why.is::<Killed>() => false,
            Err(why) => resume_unwind(why),
        }
    }

    fn state(m: &fs::Metadata) -> (i64, i64, u64) {
        (m.mtime(), m.mtime_nsec(), m.len())
    }
    pub fn is_written(fd: RawFd) {
        // SAFETY: the caller's descriptor, which stays the caller's.
        let file = ManuallyDrop::new(unsafe { File::from_raw_fd(fd) });
        let m = file.metadata().unwrap();
        WRITTEN.with_borrow_mut(|all| all.insert(m.ino(), state(&m)));
    }
    /// That it has not changed since it was written out, nor has anything in it.
    pub fn must_be_written(path: &Path) {
        let m = fs::symlink_metadata(path).unwrap();
        let was = WRITTEN.with_borrow(|all| all.get(&m.ino()).copied());
        assert_eq!(was, Some(state(&m)), "not on the disk: {}", path.display());
        if m.is_dir() {
            for entry in fs::read_dir(path).unwrap() {
                must_be_written(&entry.unwrap().path());
            }
        }
    }

    #[test]
    fn a_name_is_on_the_disk_and_what_has_it_was_before() {
        let d = crate::install::tests::Dir::new("flush-name");
        let (part, to) = (d.0.join("part"), d.0.join("whole"));
        let text = part.join("text");
        fs::create_dir(&part).unwrap();
        fs::write(&text, "one").unwrap();
        let refused = || {
            let done = catch_unwind(AssertUnwindSafe(|| named(&part, &to)));
            assert!(done.is_err() && part.exists(), "it has the name already");
        };
        let out = |path: &Path| file(&File::open(path).unwrap()).unwrap();
        refused();
        out(&part);
        refused();
        out(&text);
        named(&part, &to).unwrap();
        assert!(to.join("text").exists());
        must_be_written(&d.0);
        // Written to since.
        fs::rename(&to, &part).unwrap();
        fs::write(&text, "two").unwrap();
        refused();
        moved(&part, &to).unwrap();
        out(&to.join("text"));
        must_be_written(&d.0);
    }

    /// A stand-in for a libc call: answers each of `rcs` in turn, and sets errno.
    fn scripted(rcs: &[(libc::c_int, i32)], calls: &Cell<usize>) -> libc::c_int {
        let (rc, err) = rcs[calls.get().min(rcs.len() - 1)];
        calls.set(calls.get() + 1);
        // SAFETY: the calling thread's errno slot.
        unsafe { *libc::__error() = err };
        rc
    }

    #[test]
    fn a_flush_asks_the_drive_and_falls_back_only_where_it_cannot() {
        let (full, plain) = (Cell::new(0), Cell::new(0));
        let run = |f: &[(libc::c_int, i32)], p: &[(libc::c_int, i32)]| {
            full.set(0);
            plain.set(0);
            durable(|| scripted(f, &full), || scripted(p, &plain))
                .map_err(|e| e.raw_os_error().unwrap())
        };
        assert_eq!(run(&[(0, 0)], &[(0, 0)]), Ok(()));
        assert_eq!((full.get(), plain.get()), (1, 0), "a full one is enough");
        for no in [
            libc::ENOTSUP,
            libc::EOPNOTSUPP,
            libc::ENOTTY,
            libc::EINVAL,
        ] {
            assert_eq!(run(&[(-1, no)], &[(0, 0)]), Ok(()));
            assert_eq!((full.get(), plain.get()), (1, 1), "errno {no} falls back");
        }
        let both = run(&[(-1, libc::ENOTSUP)], &[(-1, libc::EIO)]);
        assert_eq!(both, Err(libc::EIO), "whose error counts");
        assert_eq!(run(&[(-1, libc::EIO)], &[(0, 0)]), Err(libc::EIO));
        assert_eq!(plain.get(), 0, "any other error is the answer");
        assert_eq!(run(&[(-1, libc::EINTR), (0, 0)], &[(0, 0)]), Ok(()));
        assert_eq!((full.get(), plain.get()), (2, 0), "EINTR asks again");
    }
}
