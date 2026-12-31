//! BOARD-CARD-LOSS.md. PID 1 supplies this pair. No allocations or
//! namespace lookups can manufacture it. Check before driver discovery,
//! then keep the read end through every permitted Lictor restart.
use super::{libthyla_rs, Command};
use core::mem::MaybeUninit;
use libthyla_rs::{fs::Metadata, TPollFd, T_POLLIN, T_POLLOUT, T_S_IFMT};

const FIFO: u32 = 0o010000; // T_S_IFIFO, kernel/include/thylacine/syscall.h

pub(super) enum Profile {
    NoCard,
    Installed,
    Emulator,
    Comparison,
    WriteComparison,
}

// Warden owns both inherited slots until publication or rollback.
// Only the reader survives into supervision. A restart can reuse fd 4,
// so even Drop must forget the withdrawn writer. No Clone or spare dup.
pub(super) struct Notice {
    writing: bool,
}

fn pipe_id(fd: i64) -> Option<u64> {
    let mut stat = MaybeUninit::<Metadata>::uninit();
    // SAFETY: the same repr(C) object as fs::metadata::fstat_fd. Read
    // only after the kernel has filled it successfully.
    if unsafe { libthyla_rs::t_fstat(fd, stat.as_mut_ptr().cast()) } < 0 {
        return None;
    }
    let stat = unsafe { stat.assume_init() };
    (stat.mode() & T_S_IFMT == FIFO && stat.qid_path() != 0).then_some(stat.qid_path())
}

fn paired() -> bool {
    let Some(id) = pipe_id(3) else { return false };
    if pipe_id(4) != Some(id) {
        return false;
    }
    // Both ends have mode 0600. On this fresh empty pipe the writer
    // alone must be writable. A swapped pair, data, EOF or error fails.
    empty_pipes(3, 4)
}

// In the write comparison neither request nor reply can be an alias
// of the notice pipe or of one another. Only PID 1 holds the other ends.
fn protocol_pipes() -> bool {
    let (Some(a), Some(b), Some(n)) = (pipe_id(0), pipe_id(1), pipe_id(3)) else {
        return false;
    };
    a != b && a != n && b != n && empty_pipes(0, 1)
}

fn empty_pipes(reader: i32, writer: i32) -> bool {
    let mut ends = [reader, writer].map(|fd| TPollFd { fd, events: T_POLLIN | T_POLLOUT, revents: 0 });
    // SAFETY: both entries remain live and writable through the call.
    let n = unsafe { libthyla_rs::t_poll(ends.as_mut_ptr(), ends.len(), 0) };
    n == 1 && ends[0].revents == 0 && ends[1].revents == T_POLLOUT
}

pub(super) fn admit(profile: Profile) -> Result<Option<Notice>, &'static str> {
    let mut word = None;
    for arg in libthyla_rs::env::args().skip(1) {
        if arg == b"--with-fixtures" && !matches!(profile, Profile::WriteComparison) {
            continue;
        }
        if word.replace(arg).is_some() {
            return Err("duplicate or unexpected Warden argument");
        }
    }
    match (profile, word) {
        (Profile::NoCard, None)
        | (Profile::Comparison | Profile::Emulator, Some(b"card-notice=none")) => Ok(None),
        (Profile::WriteComparison, Some(b"card-notice=3,4")) if paired() && protocol_pipes() => {
            Ok(Some(Notice { writing: true }))
        }
        (Profile::Installed | Profile::Emulator, Some(b"card-notice=3,4")) if paired() => {
            Ok(Some(Notice { writing: true }))
        }
        _ => Err("wrong card notice profile or pipe"),
    }
}

impl Notice {
    pub(super) fn attach(&self, name: &str, cmd: &mut Command) -> bool {
        // After the ordinary grant words and the optional restart marker.
        // This is the only extra fd on either of these two commands.
        match name {
            "cardfs" if !self.writing => return false,
            "cardfs" => { cmd.arg("notice=3").inherit_fd(4); }
            "lictor" => { cmd.arg("notice=3").inherit_fd(3); }
            _ => {}
        }
        true
    }

    pub(super) fn withdraw(&mut self) {
        if core::mem::take(&mut self.writing) {
            // SAFETY: paired() checked the dedicated inherited writer.
            let _ = unsafe { libthyla_rs::t_close(4) };
        }
    }
}

impl Drop for Notice {
    fn drop(&mut self) {
        self.withdraw();
        // SAFETY: last use of the sole inherited reader in this process.
        let _ = unsafe { libthyla_rs::t_close(3) };
    }
}
