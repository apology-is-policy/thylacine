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

/// Only compiled for the graphical guest fixture. A complete boot word,
/// no real card reader and one bounded decimal delay are all required.
#[cfg(feature = "test-mode")]
pub fn test_delay(line: &[u8], armed: bool) -> Option<u64> {
    if armed { return None; }
    let mut found = None;
    for word in line.split(|b| b.is_ascii_whitespace() || *b == 0) {
        let Some(digits) = word.strip_prefix(b"thylacine.test-card-loss-after=") else { continue };
        if found.is_some() || digits.is_empty() || digits.len() > 3 || digits[0] == b'0'
            || !digits.iter().all(u8::is_ascii_digit) { return None; }
        let seconds = digits.iter().fold(0u64, |n, &b| n * 10 + u64::from(b - b'0'));
        if seconds > 300 { return None; }
        found = Some(seconds * 1000);
    }
    found
}

/// Preserve a shorter wait (including zero). A parked loop must still
/// come round at the deadline to close the test pipe's sole writer.
#[cfg(feature = "test-mode")]
pub fn test_wait(sleep: i32, now: u64, deadline: u64) -> i32 {
    let left = deadline.saturating_sub(now).min(i32::MAX as u64) as i32;
    if sleep < 0 { left } else { left.min(sleep) }
}

#[cfg(test)]
mod tests {
    use super::*;
    #[cfg(feature = "test-mode")]
    #[test]
    fn only_a_single_bounded_boot_word_on_a_cardless_guest() {
        let valid = b"quiet thylacine.test-card-loss-after=15\0";
        assert_eq!(test_delay(valid, false), Some(15_000));
        assert_eq!(test_delay(valid, true), None);
        assert_eq!(test_delay(b"thylacine.test-card-loss-after=300", false), Some(300_000));
        for line in [&b""[..], b"xthylacine.test-card-loss-after=1", b"thylacine.test-card-loss-after=",
                     b"thylacine.test-card-loss-after=0", b"thylacine.test-card-loss-after=01",
                     b"thylacine.test-card-loss-after=301", b"thylacine.test-card-loss-after=10s",
                     b"thylacine.test-card-loss-after=5 thylacine.test-card-loss-after=6"] {
            assert_eq!(test_delay(line, false), None);
        }
        assert_eq!(test_wait(-1, 200, 300), 100);
        assert_eq!(test_wait(0, 200, 300), 0);
        assert_eq!(test_wait(15, 200, 300), 15);
        assert_eq!(test_wait(150, 200, 300), 100);
        assert_eq!(test_wait(-1, 301, 300), 0);
    }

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
