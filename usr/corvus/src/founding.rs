//! FOUND's wire format and the rule for a user's name (docs/FIRST-START.md section 3).

use crate::MAX_PASS_LEN;
use corvus_crypto::SYSTEM_WRAP_SUBJECT;

pub const VERB_FOUND: u8 = 21;
pub const STEP_BEGIN: u8 = 1;
pub const STEP_COMMIT: u8 = 2;

/// The most bytes in the name of a service (the kernel's SRV_NAME_MAX).
const SERVICE_NAME_MAX: usize = 32;
/// The longest name for a new user. A user's services have the name in theirs, `home-<name>` and
/// `halcyon-<name>`; without the first nobody of that name can log in.
pub const MAX_NEW_USER_LEN: usize = SERVICE_NAME_MAX - b"halcyon-".len();

#[derive(Debug, PartialEq, Eq)]
pub enum Step<'a> {
    Begin {
        user: &'a [u8],
        passphrase: &'a [u8],
        /// The user's key for `imperium`, if there is to be one.
        admin_key: Option<&'a [u8]>,
    },
    Commit,
}

/// One request, whole; None for anything else.
pub fn step(payload: &[u8]) -> Option<Step<'_>> {
    let (&kind, rest) = payload.split_first()?;
    match kind {
        STEP_COMMIT if rest.is_empty() => Some(Step::Commit),
        STEP_BEGIN => {
            let (&n, rest) = rest.split_first()?;
            let (user, rest) = rest.split_at_checked(n as usize)?;
            let (passphrase, rest) = secret(rest)?;
            let (admin_key, rest) = secret(rest)?;
            if !rest.is_empty() || passphrase.is_empty() || !user_name_ok(user) {
                return None;
            }
            Some(Step::Begin {
                user,
                passphrase,
                admin_key: (!admin_key.is_empty()).then_some(admin_key),
            })
        }
        _ => None,
    }
}

/// A secret with its length before it (2 bytes, LE), and what follows it.
fn secret(from: &[u8]) -> Option<(&[u8], &[u8])> {
    let (len, rest) = from.split_first_chunk::<2>()?;
    let len = u16::from_le_bytes(*len) as usize;
    if len > MAX_PASS_LEN {
        return None;
    }
    rest.split_at_checked(len)
}

/// Whether this caller may found this system: nobody a second time, and only the system itself with
/// the right to be any user. None: the caller is gone.
pub fn may(unfounded: bool, caller: Option<Caller>) -> bool {
    unfounded && caller.is_some_and(|c| c.is_system && c.may_be_anybody)
}

pub struct Caller {
    pub is_system: bool,
    pub may_be_anybody: bool,
}

/// Whether a new user may be called this. The name becomes the name of the user's dataset and the
/// pattern that the server of the home is held to, the one gate before it, so it holds nothing
/// that means more than itself there: no `*`, no `/`, and it is not a directory's `.` or `..`.
/// `system` is the subject that the wraps of the system identity are bound to; a user of that
/// name would have wraps bound to the same.
pub fn user_name_ok(name: &[u8]) -> bool {
    !name.is_empty()
        && name.len() <= MAX_NEW_USER_LEN
        && name
            .iter()
            .all(|&b| b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b'-'))
        && !matches!(name, b"." | b"..")
        && name != SYSTEM_WRAP_SUBJECT
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use std::vec::Vec;

    fn begin(user: &[u8], pass: &[u8], key: &[u8]) -> Vec<u8> {
        let mut v = std::vec![STEP_BEGIN, user.len() as u8];
        v.extend_from_slice(user);
        for secret in [pass, key] {
            v.extend_from_slice(&(secret.len() as u16).to_le_bytes());
            v.extend_from_slice(secret);
        }
        v
    }

    #[test]
    fn the_two_steps() {
        for (key, admin_key) in [
            (&b""[..], None),
            (b"k", Some(&b"k"[..])),
            (&[0xff; 256], Some(&[0xff; 256])),
        ] {
            assert_eq!(
                step(&begin(b"ada", b"a pass phrase", key)),
                Some(Step::Begin {
                    user: b"ada",
                    passphrase: b"a pass phrase",
                    admin_key,
                })
            );
        }
        assert!(step(&begin(&[b'a'; 24], &[0xff; 256], &[0xff; 256])).is_some());
        assert_eq!(step(&[STEP_COMMIT]), Some(Step::Commit));
    }

    #[test]
    fn what_is_no_step() {
        for ok in [
            begin(b"ada", b"a pass phrase", b""),
            begin(b"ada", b"a pass phrase", b"a second key"),
        ] {
            assert!(step(&ok).is_some());
            for cut in 0..ok.len() {
                assert_eq!(step(&ok[..cut]), None, "cut at {cut}");
            }
            let mut more = ok.clone();
            more.push(0);
            assert_eq!(step(&more), None, "a byte too many");
        }
        assert_eq!(step(&[STEP_COMMIT, 0]), None);
        assert_eq!(step(&[0]), None);
        assert_eq!(step(&[3]), None);
        assert_eq!(step(&begin(b"ada", b"", b"")), None, "no passphrase");
        assert_eq!(step(&begin(b"ada", b"", b"key")), None, "nor with a key");
        assert_eq!(step(&begin(b"ada", &[b'x'; 257], b"")), None, "too long");
        assert_eq!(step(&begin(b"ada", b"pass", &[b'x'; 257])), None, "too long");
        assert_eq!(step(&begin(b"a/b", b"pass", b"")), None, "a name that is none");
        assert_eq!(step(&begin(&[b'a'; 25], b"pass", b"")), None);
    }

    #[test]
    fn the_longest_name_fits_into_every_service_of_its_user() {
        let kernel = concat!(
            env!("CARGO_MANIFEST_DIR"),
            "/../../kernel/include/thylacine/devsrv.h"
        );
        let header = std::fs::read_to_string(kernel).unwrap();
        let mut words = header.lines().map(|l| l.split_whitespace());
        let max = words.find_map(|mut l| {
            let said = l.next() == Some("#define") && l.next() == Some("SRV_NAME_MAX");
            said.then(|| l.next().unwrap().trim_end_matches('u').parse::<usize>())
        });
        assert_eq!(max, Some(Ok(SERVICE_NAME_MAX)));
        for of in ["home-", "halcyon-"] {
            assert!(of.len() + MAX_NEW_USER_LEN <= SERVICE_NAME_MAX, "{of}");
        }
    }

    #[test]
    fn who_may_found() {
        for bits in 0..8 {
            let [unfounded, is_system, may_be_anybody] =
                [bits & 1 != 0, bits & 2 != 0, bits & 4 != 0];
            let caller = Caller {
                is_system,
                may_be_anybody,
            };
            assert_eq!(may(unfounded, Some(caller)), bits == 7, "{bits:03b}");
            assert!(!may(unfounded, None));
        }
    }

    #[test]
    fn names() {
        for ok in [
            &b"ada"[..],
            b"A.d-a_9",
            b"7",
            b"-",
            b"...",
            b".a",
            b"System",
            b"system1",
            &[b'z'; 24],
        ] {
            assert!(user_name_ok(ok), "{ok:?}");
        }
        for bad in [
            &b""[..],
            b".",
            b"..",
            b"system",
            b"a b",
            b"a/b",
            b"*",
            b"a*",
            b"ada\n",
            b"\xc3\xa1",
            b"a\0",
            &[b'z'; 25],
        ] {
            assert!(!user_name_ok(bad), "{bad:?}");
        }
    }
}
