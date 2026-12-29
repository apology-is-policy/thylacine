//! The Warden alone supplies this extra reader (BOARD-CARD-LOSS).
//! Do not infer it from fd 3 being open. The next open in a cardless
//! process might itself take slot 3.
use card_notice::{seen, Seen};

/// Arguments after the hardware descriptor. Restart always comes first.
pub fn launch<'a>(mut tail: impl Iterator<Item = &'a [u8]>) -> Option<(bool, bool)> {
    let first = tail.next();
    let again = first == Some(libdriver::supervise::RESTARTED_ARG.as_bytes());
    let last = if again { tail.next() } else { first };
    let armed = match last {
        None => false,
        Some(b"notice=3") => true,
        _ => return None,
    };
    tail.next().is_none().then_some((again, armed))
}

/// Classify just this poll slot. A hang-up plus data is a fault. Never
/// drain it, since another reader could mistake the result for clean EOF.
pub fn sample(bits: i16, hup: i16, confirm: impl FnOnce() -> i64) -> Seen {
    match seen(i64::from(bits != 0), bits, hup) {
        Seen::Over if confirm() != 0 => Seen::Wrong,
        other => other,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[test]
    fn only_a_positional_reader_after_the_optional_restart() {
        let start = |args: &[&[u8]]| launch(args.iter().copied());
        let again = libdriver::supervise::RESTARTED_ARG.as_bytes();
        let word = &b"notice=3"[..];
        assert_eq!(start(&[]), Some((false, false)));
        assert_eq!(start(&[again]), Some((true, false)));
        assert_eq!(start(&[word]), Some((false, true)));
        assert_eq!(start(&[again, word]), Some((true, true)));
        for bad in [&[word, again][..], &[word, word], &[again, again], &[b"notice=4"], &[again, word, word]] {
            assert_eq!(start(bad), None);
        }
    }

    #[test]
    fn only_empty_hangup_confirms_and_no_other_event_consumes() {
        assert_eq!(sample(0, 16, || panic!()), Seen::Nothing);
        for bits in [1, 4, 8, 17, 24, 32] {
            assert_eq!(sample(bits, 16, || panic!()), Seen::Wrong);
        }
        assert_eq!(sample(16, 16, || 0), Seen::Over);
        for n in [-1, 1] { assert_eq!(sample(16, 16, || n), Seen::Wrong); }
    }
}
