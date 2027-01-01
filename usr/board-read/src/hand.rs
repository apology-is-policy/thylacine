// What both programs that write have with the Warden, and what the card's server says of its card. machine.rs has the rest.

use board_read::write::Leave;
use libthyla_rs::fs::File;
use libthyla_rs::io::Write as _;
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{pipe, Child, Command, Stdio};
use libthyla_rs::{t_read, T_CAP_HW_CREATE, T_CAP_POWER, T_CAP_TCB_DIAL, T_OREAD, T_SPAWN_PERM_MAY_POST_SERVICE};

use crate::machine::{shut, Machine};

pub fn warden() -> Option<(Child, Option<File>)> {
    let (hears, holds) = pipe().ok()?;
    let mut warden = Command::new("/bin/warden");
    warden.arg("card-notice=3,4").inherit_fd(hears.as_raw_fd()).inherit_fd(holds.as_raw_fd());
    warden.stdin(Stdio::Piped).stdout(Stdio::Piped).stderr(Stdio::Null);
    warden.caps(T_CAP_HW_CREATE | T_CAP_POWER | T_CAP_TCB_DIAL).perm(T_SPAWN_PERM_MAY_POST_SERVICE);
    // `holds` goes with this function: with one end of it here nobody would hear of the server's end.
    Some((warden.spawn().ok()?, Some(hears)))
}

impl Leave for Machine {
    fn ask(&mut self) -> bool {
        // The end stays open: the Warden takes one that closes before its answer for a client that has gone.
        self.warden.as_mut().and_then(|w| w.stdin.as_mut()).is_some_and(|to| to.write_all(b"?").is_ok())
    }
    fn quiet(&mut self) -> bool {
        let Some(notice) = self.notice.as_ref() else { return false };
        let mut set = PollSet::with_capacity(1);
        set.add(notice, PollEvents::READ);
        set.poll(PollTimeout::Zero).is_ok_and(|mut events| events.next().is_none())
    }
}

impl Machine {
    /// The card's `health`, opened anew and read to its end: how many bytes, and None if that is not all.
    pub fn card_says(&self, into: &mut [u8]) -> Option<usize> {
        let mut fd = self.open_name(b"health", T_OREAD);
        let mut len = 0;
        let whole = fd >= 0
            && loop {
                // SAFETY: the pointer and the length are those of what is left of the slice.
                match unsafe { t_read(fd, into[len..].as_mut_ptr(), into.len() - len) } {
                    0 => break len < into.len(),
                    n if n > 0 && n as usize <= into.len() - len => len += n as usize,
                    _ => break false,
                }
            };
        shut(&mut fd);
        whole.then_some(len)
    }
}
