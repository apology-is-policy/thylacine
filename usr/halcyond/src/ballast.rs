//! When the session's ballast has been used (SHARED-MEMORY-ACCOUNTING 21). The heap lives on it
//! by itself, from the middle of whatever was refused; here, once in each turn of the loop, the
//! session finds out, gives up what it can, and asks for what it lacks until it is whole.

use libhalcyon::fund;

/// The least it is.
pub const LEAST: usize = fund::OWN as usize;

/// The ballast for a display: what a frame of all its tiles takes at most, whatever the letters and
/// their colours. A line has a run of 40 bytes for every three pixels at most (`layout::RUN_PX`) and 12
/// bytes for each letter that has a width, or is a mark over one (`MARK_PX`), and no line is lower than 15 pixels. Beside it a frame needs one
/// page of glyphs, which the session keeps.
pub fn bytes_for(w: u32, h: u32) -> usize {
    fund::frame_bytes(w, h) as usize
}

/// All that is laid: a frame's part, and as much again for one reader of a history
/// (`aside::for_reader`). A display of text, or of what `ls` colours, asks for up to three quarters of
/// that; one with a colour for each letter for more than there is, and is refused.
pub fn whole_for(w: u32, h: u32) -> usize {
    2 * bytes_for(w, h)
}

/// The pause between the first two looks; each after it is twice as long as the last, up to
/// `SLOW_PAUSE_NS`.
pub const FIRST_PAUSE_NS: u64 = 10_000_000;
pub const SLOW_PAUSE_NS: u64 = 2_000_000_000;
/// The user is told again only of a ballast that had been there for so long.
pub const AGAIN_NS: u64 = 10_000_000_000;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Turn {
    /// Nothing has changed.
    Same,
    /// It has been used since the last turn: the caches go and the histories stop growing.
    Used { tell: bool },
    /// There is one again.
    Back,
}

#[derive(Debug)]
pub struct Ballast {
    /// What is laid, the next time too.
    pub bytes: usize,
    /// Some while there is none: the next look, and the pause after it.
    look: Option<(u64, u64)>,
    /// When the last one was laid.
    since: Option<u64>,
}

impl Ballast {
    /// `laid`: whether there was room for the first, of `bytes`.
    pub fn new(bytes: usize, laid: bool, now: u64) -> Self {
        Ballast { bytes, look: None, since: laid.then_some(now) }
    }

    /// It is whole again when the account has room for it and a frame's part more, what is there of
    /// it included. With less, the caches that fill again would have it used at once.
    pub fn room(&self) -> u64 {
        self.bytes as u64 / 2 * 3
    }

    /// `there`: whether it is whole, which it can be again by itself, from what the heap gives up.
    /// `lay` asks for what it lacks of so many bytes, as soon as `room`, the bytes the account has left and
    /// what is there of it, is enough: another program may have them next. The shortage is over only with
    /// `Ballast::room`.
    pub fn turn(&mut self, there: bool, now: u64, room: impl FnOnce() -> u64, lay: impl FnOnce(usize) -> bool) -> Turn {
        let Some((at, pause)) = self.look else {
            if there {
                return Turn::Same;
            }
            // From the next turn on, when what is given up now has come back.
            self.look = Some((now, FIRST_PAUSE_NS));
            let tell = self.since.is_none_or(|t| now.saturating_sub(t) >= AGAIN_NS);
            return Turn::Used { tell };
        };
        if now < at {
            return Turn::Same;
        }
        let room = room();
        if room >= self.bytes as u64 && lay(self.bytes) && room >= self.room() {
            self.look = None;
            self.since = Some(now);
            return Turn::Back;
        }
        self.look = Some((now.saturating_add(pause), (2 * pause).min(SLOW_PAUSE_NS)));
        Turn::Same
    }

    /// Memory runs less short than it did.
    pub fn eased(&mut self, now: u64) {
        if self.look.is_some() {
            self.look = Some((now, FIRST_PAUSE_NS));
        }
    }

    /// When the next turn is due, for the caller's wait: at once when the heap has used the ballast
    /// since the last one; `there` as for `turn`.
    pub fn deadline(&self, there: bool, now: u64) -> Option<u64> {
        match self.look {
            Some((at, _)) => Some(at),
            None => (!there).then_some(now),
        }
    }

    /// Whether the histories are to stand still.
    pub fn used(&self) -> bool {
        self.look.is_some()
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    const S: u64 = 1_000_000_000;
    const ROOM: u64 = 3 * LEAST as u64 / 2;

    fn never() -> u64 {
        panic!("the account was asked")
    }

    #[test]
    fn it_is_asked_for_again_with_longer_pauses_until_there_is_one() {
        let mut b = Ballast::new(LEAST, true, 0);
        assert_eq!(b.turn(true, 60 * S, never, |_| panic!("laid")), Turn::Same);
        assert!(!b.used() && b.deadline(true, 60 * S).is_none());
        assert_eq!(b.deadline(false, 60 * S), Some(60 * S), "nobody sleeps over it");
        assert_eq!(b.turn(false, 60 * S, never, |_| panic!("laid")), Turn::Used { tell: true });
        assert!(b.used());
        // At once, and then at 10, 30, 70, .. ms and every two seconds.
        let mut now = 60 * S;
        let mut pauses = alloc::vec::Vec::new();
        for _ in 0..11 {
            assert_eq!(b.deadline(false, now), Some(now));
            assert_eq!(b.turn(false, now, || LEAST as u64 - 1, |_| panic!("laid without room")), Turn::Same);
            let next = b.deadline(false, now).unwrap();
            assert_eq!(b.turn(false, next - 1, never, |_| panic!("laid")), Turn::Same, "before its time");
            pauses.push((next - now) / 1_000_000);
            now = next;
        }
        assert_eq!(pauses, [10, 20, 40, 80, 160, 320, 640, 1280, 2000, 2000, 2000]);
        // With room for it and no more it is laid, and the histories stand still.
        let mut laid = 0;
        assert_eq!(b.turn(false, now, || ROOM - 1, |n| { laid = n; true }), Turn::Same);
        assert!(laid == LEAST && b.used());
        now += SLOW_PAUSE_NS;
        // A refusal of the ballast itself is one more pause.
        assert_eq!(b.turn(false, now, || ROOM, |_| false), Turn::Same);
        assert!(b.used());
        b.eased(now + 1);
        assert_eq!(b.deadline(false, now), Some(now + 1), "news is looked at at once");
        assert_eq!(b.turn(false, now + 1, || ROOM, |_| true), Turn::Back);
        assert!(!b.used() && b.deadline(true, now + 1).is_none());
        assert_eq!(b.turn(true, now + 2, never, |_| panic!("laid")), Turn::Same);
    }

    #[test]
    fn the_user_is_told_once_of_a_shortage_that_comes_and_goes() {
        let mut b = Ballast::new(LEAST, true, 0);
        assert_eq!(b.turn(false, AGAIN_NS - 1, never, |_| true), Turn::Used { tell: false }, "right after the start");
        let mut now = 100 * S;
        assert_eq!(b.turn(false, now, || ROOM, |_| true), Turn::Back);
        for _ in 0..5 {
            now += S;
            assert_eq!(b.turn(false, now, never, |_| true), Turn::Used { tell: false });
            assert_eq!(b.turn(false, now, || ROOM, |_| true), Turn::Back);
        }
        now += AGAIN_NS;
        assert_eq!(b.turn(false, now, never, |_| true), Turn::Used { tell: true });
    }

    #[test]
    fn a_session_that_begins_without_one_says_so() {
        let mut b = Ballast::new(LEAST, false, 0);
        assert_eq!(b.turn(false, 1, never, |_| true), Turn::Used { tell: true });
        assert_eq!(b.turn(false, 2, || ROOM, |_| true), Turn::Back);
    }

    #[test]
    fn one_that_is_whole_again_by_itself_is_back_only_with_room() {
        let mut b = Ballast::new(LEAST, true, 0);
        assert_eq!(b.turn(false, 60 * S, never, |_| panic!("laid")), Turn::Used { tell: true });
        assert_eq!(b.turn(true, 60 * S, || ROOM - 1, |_| true), Turn::Same, "the histories stand still");
        assert_eq!(b.deadline(true, 60 * S), Some(60 * S + FIRST_PAUSE_NS), "and the loop does not spin over it");
        let next = b.deadline(true, 60 * S).unwrap();
        assert_eq!(b.turn(true, next, || ROOM, |_| true), Turn::Back);
        assert!(!b.used() && b.deadline(true, next).is_none());
    }

    #[test]
    fn a_large_display_has_a_larger_one() {
        assert_eq!([bytes_for(1280, 800), bytes_for(1920, 1080), bytes_for(3840, 2160)], [LEAST, 3_110_400, 12_441_600]);
        assert_eq!(whole_for(3840, 2160), 24_883_200);
        let mut b = Ballast::new(whole_for(3840, 2160), true, 0);
        assert_eq!(b.turn(false, 60 * S, never, |_| panic!("laid")), Turn::Used { tell: true });
        assert_eq!(b.turn(false, 60 * S, || 24_883_199, |_| panic!("laid without room")), Turn::Same);
        let next = b.deadline(false, 60 * S).unwrap();
        assert_eq!(b.turn(false, next, || 37_324_800, |n| n == 24_883_200), Turn::Back);
    }

    /// Whatever window was granted, a ballast that is used after that is whole again from what the window
    /// left, on every display: with less a shortage would last until something closes.
    #[test]
    fn a_window_leaves_room_for_the_ballast_to_come_back() {
        for (w, h) in [(1280, 800), (1920, 1080), (2560, 1440), (3840, 2160), (7680, 4320)] {
            let keep = fund::Keep::on(w, h, 100);
            let left = fund::Leaves::Most.of(keep, w, h) - fund::table_bytes(w, h);
            let mut b = Ballast::new(whole_for(w, h), true, 0);
            let room = left + b.bytes as u64;
            assert_eq!(b.turn(false, 60 * S, never, |_| panic!("laid")), Turn::Used { tell: true });
            assert_eq!(b.turn(false, 60 * S, || room, |_| true), Turn::Back, "{w}x{h}");
        }
    }

    #[test]
    fn news_changes_nothing_while_there_is_one() {
        let mut b = Ballast::new(LEAST, true, 0);
        b.eased(5);
        assert!(!b.used() && b.deadline(true, 5).is_none());
    }
}
