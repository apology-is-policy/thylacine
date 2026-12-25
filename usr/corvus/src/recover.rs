//! RECOVER's wire format (docs/CORVUS-DESIGN.md section 5.6): two steps on one connection, so that the
//! phrase that opened the account stays the one that does until the next is written down.

use crate::{MAX_PASS_LEN, MAX_USER_LEN};
use corvus_crypto::RECOVERY_PHRASE_MAX;

pub const VERB_RECOVER: u8 = 8;
pub const STEP_BEGIN: u8 = 1;
pub const STEP_COMMIT: u8 = 2;
pub const OF_THE_SYSTEM: u8 = 0;
pub const OF_A_USER: u8 = 1;

#[derive(Debug, PartialEq, Eq)]
pub enum Step<'a> {
    Begin {
        /// None: the system identity.
        user: Option<&'a [u8]>,
        phrase: &'a [u8],
        passphrase: &'a [u8],
    },
    Commit,
}

/// One request, whole; None for anything else.
pub fn step(payload: &[u8]) -> Option<Step<'_>> {
    let (&kind, rest) = payload.split_first()?;
    match kind {
        STEP_COMMIT if rest.is_empty() => Some(Step::Commit),
        STEP_BEGIN => {
            let (&of, rest) = rest.split_first()?;
            let (user, rest) = match of {
                OF_THE_SYSTEM => (None, rest),
                OF_A_USER => {
                    let (&n, rest) = rest.split_first()?;
                    let (user, rest) = part(rest, n as usize, MAX_USER_LEN)?;
                    (Some(user), rest)
                }
                _ => return None,
            };
            let (phrase, rest) = long_part(rest, RECOVERY_PHRASE_MAX)?;
            let (passphrase, rest) = long_part(rest, MAX_PASS_LEN)?;
            rest.is_empty().then_some(Step::Begin {
                user,
                phrase,
                passphrase,
            })
        }
        _ => None,
    }
}

fn part(bytes: &[u8], n: usize, max: usize) -> Option<(&[u8], &[u8])> {
    if n == 0 || n > max {
        return None;
    }
    bytes.split_at_checked(n)
}

fn long_part(bytes: &[u8], max: usize) -> Option<(&[u8], &[u8])> {
    let (n, rest) = bytes.split_first_chunk::<2>()?;
    part(rest, u16::from_le_bytes(*n) as usize, max)
}

#[cfg(test)]
mod tests {
    extern crate std;
    use super::*;
    use std::vec::Vec;

    fn begin(user: Option<&[u8]>, phrase: &[u8], pass: &[u8]) -> Vec<u8> {
        let mut v = std::vec![STEP_BEGIN];
        match user {
            None => v.push(OF_THE_SYSTEM),
            Some(user) => {
                v.extend_from_slice(&[OF_A_USER, user.len() as u8]);
                v.extend_from_slice(user);
            }
        }
        for part in [phrase, pass] {
            v.extend_from_slice(&(part.len() as u16).to_le_bytes());
            v.extend_from_slice(part);
        }
        v
    }

    #[test]
    fn the_two_steps() {
        let (phrase, passphrase) = (&b"abandon ability"[..], &b"a pass phrase"[..]);
        for user in [None, Some(&b"ada"[..])] {
            assert_eq!(
                step(&begin(user, phrase, passphrase)),
                Some(Step::Begin {
                    user,
                    phrase,
                    passphrase
                })
            );
        }
        let longest = begin(
            Some(&[b'a'; MAX_USER_LEN]),
            &[b'b'; RECOVERY_PHRASE_MAX],
            &[0xff; MAX_PASS_LEN],
        );
        assert!(step(&longest).is_some());
        assert_eq!(step(&[STEP_COMMIT]), Some(Step::Commit));
    }

    // Written out, for the other end of the wire is not made from these constants.
    #[test]
    fn the_bytes_on_the_wire() {
        let of_ada = b"\x01\x01\x03ada\x04\x00word\x05\x00a key";
        let (phrase, passphrase) = (&b"word"[..], &b"a key"[..]);
        assert_eq!(
            step(of_ada),
            Some(Step::Begin {
                user: Some(b"ada"),
                phrase,
                passphrase
            })
        );
        let of_the_system = b"\x01\x00\x04\x00word\x05\x00a key";
        assert_eq!(
            step(of_the_system),
            Some(Step::Begin {
                user: None,
                phrase,
                passphrase
            })
        );
        assert_eq!(step(b"\x02"), Some(Step::Commit));
        assert_eq!(VERB_RECOVER, 8);
    }

    #[test]
    fn what_is_no_step() {
        for user in [None, Some(&b"ada"[..])] {
            let ok = begin(user, b"abandon", b"a pass phrase");
            for cut in 0..ok.len() {
                assert_eq!(step(&ok[..cut]), None, "cut at {cut}");
            }
            let mut more = ok.clone();
            more.push(0);
            assert_eq!(step(&more), None, "a byte too many");
            assert_eq!(step(&begin(user, b"", b"pass")), None, "no phrase");
            assert_eq!(step(&begin(user, b"abandon", b"")), None, "no passphrase");
            assert_eq!(
                step(&begin(user, &[b'x'; RECOVERY_PHRASE_MAX + 1], b"pass")),
                None
            );
            assert_eq!(
                step(&begin(user, b"abandon", &[b'x'; MAX_PASS_LEN + 1])),
                None
            );
        }
        assert_eq!(
            step(&begin(Some(b""), b"abandon", b"pass")),
            None,
            "no name"
        );
        assert_eq!(
            step(&begin(Some(&[b'a'; MAX_USER_LEN + 1]), b"abandon", b"pass")),
            None
        );
        let mut other = begin(None, b"abandon", b"pass");
        other[1] = 2;
        assert_eq!(step(&other), None, "of neither");
        for no in [&[STEP_COMMIT, 0][..], &[0], &[3]] {
            assert_eq!(step(no), None);
        }
    }

    #[test]
    fn a_request_in_one_step_is_none() {
        for user in [None, Some(&b"a"[..]), Some(b"ada")] {
            assert_eq!(step(&begin(user, b"abandon", b"a pass phrase")[1..]), None);
        }
    }
}
