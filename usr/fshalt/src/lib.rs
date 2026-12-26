//! A shutdown: what fshalt was asked, and what the two files say that a shutdown works with. `carry`
//! does the work, in the power button's driver, and `device` is the machine it does it to.
#![cfg_attr(not(test), no_std)]

pub mod carry;
#[cfg(feature = "device")]
pub mod device;

/// How the machine ends.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum End {
    Off,
    Reboot,
}

impl End {
    /// The word that does it, at once.
    pub fn word(self) -> &'static [u8] {
        match self {
            End::Off => b"off",
            End::Reboot => b"reboot",
        }
    }

    /// The word that ends the sessions first.
    pub fn hangup(self) -> &'static [u8] {
        match self {
            End::Off => b"hangup off",
            End::Reboot => b"hangup reboot",
        }
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Job {
    /// Begin a shutdown that the power button's driver carries through.
    Ask(End),
    Help,
}

/// The arguments after the program's name; None for any other.
pub fn job<'a>(mut args: impl Iterator<Item = &'a [u8]>) -> Option<Job> {
    let job = match args.next() {
        None => return Some(Job::Ask(End::Off)),
        Some(b"-r") => Job::Ask(End::Reboot),
        Some(b"-h" | b"--help") => Job::Help,
        Some(_) => return None,
    };
    match args.next() {
        None => Some(job),
        Some(_) => None,
    }
}

/// What /ctl/power says.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum State {
    Starting,
    Open,
    /// How it ends, and how many sessions are not taken down yet.
    Closing(End, u32),
}

/// One whole line of /ctl/power; None for a text it does not write.
pub fn state(text: &[u8]) -> Option<State> {
    let line = text.strip_suffix(b"\n")?;
    let closing = |end, left: &[u8]| Some(State::Closing(end, number(left)?));
    match line {
        b"starting" => Some(State::Starting),
        b"open" => Some(State::Open),
        _ => {
            if let Some(left) = line.strip_prefix(b"closing off ") {
                closing(End::Off, left)
            } else {
                closing(End::Reboot, line.strip_prefix(b"closing reboot ")?)
            }
        }
    }
}

/// A decimal number and nothing else.
fn number(digits: &[u8]) -> Option<u32> {
    if digits.is_empty() {
        return None;
    }
    digits.iter().try_fold(0u32, |n, &d| {
        if !d.is_ascii_digit() {
            return None;
        }
        n.checked_mul(10)?.checked_add(u32::from(d - b'0'))
    })
}

/// The file server's pid, as its `halt` file gives it: one line.
pub fn pid(text: &[u8]) -> Option<u32> {
    number(text.strip_suffix(b"\n")?).filter(|&pid| pid != 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    fn asked(args: &[&str]) -> Option<Job> {
        job(args.iter().map(|a| a.as_bytes()))
    }

    #[test]
    fn arguments() {
        assert_eq!(asked(&[]), Some(Job::Ask(End::Off)));
        assert_eq!(asked(&["-r"]), Some(Job::Ask(End::Reboot)));
        assert_eq!(asked(&["--help"]), Some(Job::Help));
        assert_eq!(asked(&["-h"]), Some(Job::Help));
        for bad in [
            &["-x"][..],
            &[""],
            &["-k"],
            &["-r", "-r"],
            &["-r", "-h"],
            &["now"],
            &["-R"],
        ] {
            assert_eq!(asked(bad), None, "{bad:?}");
        }
    }

    #[test]
    fn the_power_file() {
        assert_eq!(state(b"starting\n"), Some(State::Starting));
        assert_eq!(state(b"open\n"), Some(State::Open));
        assert_eq!(state(b"closing off 0\n"), Some(State::Closing(End::Off, 0)));
        assert_eq!(
            state(b"closing off 12\n"),
            Some(State::Closing(End::Off, 12))
        );
        assert_eq!(
            state(b"closing reboot 4294967295\n"),
            Some(State::Closing(End::Reboot, u32::MAX))
        );
        for bad in [
            &b""[..],
            b"\n",
            b"open",
            b"open\n\n",
            b"Open\n",
            b"closing\n",
            b"closing off\n",
            b"closing off \n",
            b"closing off 1",
            b"closing off -1\n",
            b"closing off 1 \n",
            b"closing reboot 4294967296\n",
            b"closing halt 1\n",
        ] {
            assert_eq!(state(bad), None, "{:?}", core::str::from_utf8(bad));
        }
    }

    #[test]
    fn the_file_servers_pid() {
        assert_eq!(pid(b"17\n"), Some(17));
        for bad in [
            &b""[..],
            b"\n",
            b"17",
            b"0\n",
            b"-1\n",
            b"17 \n",
            b"17\n18\n",
            b"99999999999\n",
        ] {
            assert_eq!(pid(bad), None, "{bad:?}");
        }
    }

    #[test]
    fn words() {
        assert_eq!(End::Off.word(), b"off");
        assert_eq!(End::Reboot.word(), b"reboot");
        assert_eq!(End::Off.hangup(), b"hangup off");
        assert_eq!(End::Reboot.hangup(), b"hangup reboot");
    }
}
