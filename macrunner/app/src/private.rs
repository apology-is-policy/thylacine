// The directory with the socket of the line to the Mac: this app's own, in the user's temporary one. No
// other user can open it. The app holds a lock on it for as long as it is there, so one that nobody
// holds is left of an app that was killed.
use std::ffi::{CString, OsStr};
use std::fs::File;
use std::os::unix::ffi::OsStrExt;
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};
use std::time::Duration;

/// The socket's name in it.
pub const LINE: &str = "line";
const NAME: &str = "thylacine.";
const RANDOM: usize = 8; // characters mkdtemp puts after it
/// One that is younger may be another app's that has yet to lock it.
const SETTLED: Duration = Duration::from_secs(60);

pub struct Private {
    path: PathBuf,
    _lock: File,
}

impl Private {
    pub fn new() -> std::io::Result<Private> {
        let parent = std::env::temp_dir();
        sweep(&parent, SETTLED);
        Private::in_dir(&parent)
    }

    fn in_dir(parent: &Path) -> std::io::Result<Private> {
        let template = parent.join(format!("{NAME}{}", "X".repeat(RANDOM)));
        let mut path = CString::new(template.as_os_str().as_bytes())?.into_bytes_with_nul();
        // SAFETY: a NUL-terminated template in a buffer of this function's, written in place.
        if unsafe { libc::mkdtemp(path.as_mut_ptr().cast()) }.is_null() {
            return Err(std::io::Error::last_os_error());
        }
        path.pop();
        let path = PathBuf::from(OsStr::from_bytes(&path));
        let lock = open(&path)?;
        lock.lock()?;
        Ok(Private { path, _lock: lock })
    }

    pub fn line(&self) -> PathBuf {
        self.path.join(LINE)
    }

    /// Take it away, with the socket if QEMU has not.
    pub fn remove(&self) {
        remove(&self.path);
    }
}

// The directory itself, and nothing a link of its name leads to.
fn open(path: &Path) -> std::io::Result<File> {
    std::fs::OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_DIRECTORY | libc::O_NOFOLLOW)
        .open(path)
}

// What was put in it, by name, and then it, if that was all: nothing else is deleted.
fn remove(path: &Path) {
    std::fs::remove_file(path.join(LINE)).ok();
    std::fs::remove_dir(path).ok();
}

// Remove what killed apps have left in `parent`. What cannot be looked at stays.
fn sweep(parent: &Path, settled: Duration) {
    let Ok(all) = std::fs::read_dir(parent) else {
        return;
    };
    for entry in all.flatten() {
        let name = entry.file_name();
        let random = name.as_bytes().strip_prefix(NAME.as_bytes());
        if random.is_none_or(|r| r.len() != RANDOM) {
            continue;
        }
        let path = entry.path();
        let Ok(dir) = open(&path) else { continue };
        let Ok(there) = dir.metadata() else { continue };
        // SAFETY: it has no conditions.
        let ours = there.uid() == unsafe { libc::getuid() };
        let old = there
            .modified()
            .is_ok_and(|t| t.elapsed().is_ok_and(|age| age >= settled));
        if ours && old && dir.try_lock().is_ok() {
            remove(&path);
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn what_a_killed_app_left_is_removed_and_nothing_else() {
        let parent = std::env::temp_dir().join(format!("thylacine-sweep-{}", std::process::id()));
        std::fs::create_dir(&parent).unwrap();
        let running = Private::in_dir(&parent).unwrap();
        // Two of apps that are gone, and one of them holds a file that is not the app's.
        let left = Private::in_dir(&parent).unwrap().path;
        std::fs::write(left.join(LINE), "").unwrap();
        let other = Private::in_dir(&parent).unwrap().path;
        std::fs::write(other.join("mine"), "").unwrap();
        // Names that are not the app's, and a link that has one.
        let near = [
            parent.join("thylacine.short"),
            parent.join("thylacine.of-a-test"),
            parent.join("other.XXXXXXXX"),
        ];
        for d in &near {
            std::fs::create_dir(d).unwrap();
        }
        let link = parent.join("thylacine.isalink0");
        std::os::unix::fs::symlink(&near[2], &link).unwrap();

        sweep(&parent, SETTLED);
        assert!(left.exists(), "it may be an app's that starts just now");
        sweep(&parent, Duration::ZERO);
        assert!(!left.exists());
        assert!(running.path.exists());
        assert!(other.join("mine").exists());
        assert!(near.iter().all(|d| d.exists()));
        assert!(std::fs::symlink_metadata(&link).is_ok());

        running.remove();
        std::fs::remove_file(other.join("mine")).unwrap();
        std::fs::remove_file(&link).unwrap();
        for d in near.iter().chain([&other]) {
            std::fs::remove_dir(d).unwrap();
        }
        // This also says that the running one is gone.
        std::fs::remove_dir(&parent).unwrap();
    }
}
