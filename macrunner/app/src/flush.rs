// What a file holds, on the medium itself. macOS's fsync(2) stops at the drive, whose cache can still
// lose it; F_FULLFSYNC has the drive write its cache out. A file system that has no such request (a
// server's, an exFAT stick) gets fsync(2), as from Go's File.Sync and from our QEMU's own flush.
use std::fs::File;
use std::io;
use std::os::fd::{AsRawFd, RawFd};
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
    )
}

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
mod tests {
    use super::*;
    use std::cell::Cell;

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
