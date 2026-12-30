//! In Normal mode a key moves the cursor, and the frame draws the view to it; the wheel moves the
//! view, and takes the cursor along; Enter asks for the place of what is shown. Each goes by what the
//! frame shows of the one before, so they take turns: what comes behind another waits for the frame.
//! A key that is held while the wheel turns brings more turns than there are frames. So only a few
//! wait in a row, and then all that has come is taken at once: what the hands do last is seen soon,
//! and the queue of events, which ends the surface when it is full, does not fill.
//!
//! A tile that was given a new size has new pixels, and shows the person nothing of its own until its
//! next picture. What is typed until then is not lost: it is kept, and read behind that picture, while
//! everything else that comes is read at once. A tile that has no pixels, for it is hidden or got none,
//! is typed at blindly: those keys are dropped (TAPESTRY-STORAGE.md).

use alloc::collections::VecDeque;

/// What an event asks of the view.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Turn {
    /// A key that may move the cursor.
    Key,
    /// A step of the wheel.
    Wheel,
    /// A key that asks where something is.
    Place,
}

/// What a tile shows to who types at it.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Sight {
    /// A picture of its own.
    Shown,
    /// Nothing yet: it has pixels, and the next frame is the first in them.
    Due,
    /// Nothing, and no picture is on its way: it has no pixels.
    Nothing,
}

/// How many frames in a row are waited for.
const IN_A_ROW: u8 = 3;
/// How many keys are kept for a picture that is due: as many events as the compositor keeps for a
/// surface that nobody reads.
const EARLY: usize = 128;

/// What the next frame is the first to show, and the event that waits for that.
pub struct Turns<E> {
    owed: Option<Turn>,
    kept: Option<E>,
    waited: u8,
    early: VecDeque<E>,
    stale: bool,
}

impl<E> Turns<E> {
    pub const fn new() -> Turns<E> {
        Turns { owed: None, kept: None, waited: 0, early: VecDeque::new(), stale: false }
    }

    /// Whether an event that asks for `turn` waits for the next frame. Keys that move the cursor go
    /// together, and so do steps of the wheel. Where no picture is shown nothing waits here: it would
    /// be read before the keys that came early, and those were there first.
    pub fn waits(&self, turn: Turn, sight: Sight) -> bool {
        sight == Sight::Shown && self.waited < IN_A_ROW && self.owed.is_some_and(|owed| owed != turn)
    }

    /// `event` waits. Nothing behind it is to be read before it.
    pub fn keep(&mut self, event: E) {
        self.kept = Some(event);
    }

    /// The event that waited: it comes before any other, and what came early behind it, once the
    /// tile shows a picture. Without pixels none is on its way, and both are forgotten.
    pub fn next(&mut self, sight: Sight) -> Option<E> {
        match sight {
            Sight::Shown => self.kept.take().or_else(|| self.early.pop_front()),
            Sight::Due => {
                if let Some(event) = self.kept.take() {
                    self.early.push_front(event);
                }
                None
            }
            Sight::Nothing => {
                self.kept = None;
                self.early.clear();
                None
            }
        }
    }

    /// `event`, a key, came while the picture is due. Whether there was room for it.
    pub fn early(&mut self, event: E) -> bool {
        let room = self.early.len() < EARLY;
        if room {
            self.early.push_back(event);
        }
        room
    }

    /// Whether an event waits.
    pub fn keeps(&self) -> bool {
        self.kept.is_some()
    }

    /// Nothing more has come.
    pub fn all_read(&mut self) {
        self.waited = 0;
        self.stale = false;
    }

    /// The event that waits is forgotten if it is one that `aims`: the picture it was aimed at is gone.
    pub fn forget(&mut self, aims: impl Fn(&E) -> bool) {
        if self.kept.as_ref().is_some_and(aims) {
            self.kept = None;
        }
    }

    /// Who has read here reads no more, by a key of its own: what comes now is for somebody else, and
    /// waits for a frame of theirs, however many were waited for before.
    pub fn handed_on(&mut self) {
        self.waited = 0;
    }

    /// Who has read here is gone, and not by a key. What waits was meant for them, and so are the keys
    /// that were not read because of it, or because the reading stood still (`stood`).
    pub fn gone(&mut self, stood: bool) {
        self.stale |= stood || self.kept.is_some();
        self.kept = None;
        self.early.clear();
        self.waited = 0;
    }

    /// Whether a key that is read now was meant for somebody who is gone. That ends when all is read.
    pub fn stale(&self) -> bool {
        self.stale
    }

    /// There is something for the next frame to show.
    pub fn owes(&mut self, turn: Turn) {
        self.owed = Some(turn);
    }

    /// The frame is painted.
    pub fn painted(&mut self) {
        self.owed = None;
        if self.kept.is_some() {
            self.waited += 1;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;
    use Sight::*;
    use Turn::*;

    /// The frames that `events` take, read as the session reads them: all there is, then a frame.
    fn frames(events: &[(Turn, bool)]) -> Vec<Vec<Turn>> {
        let mut turns = Turns::new();
        let mut rest = events.iter().copied();
        let mut frames = Vec::new();
        for _ in 0..=events.len() {
            let mut one = Vec::new();
            loop {
                let Some((turn, shows)) = turns.next(Shown).or_else(|| rest.next()) else {
                    turns.all_read();
                    break;
                };
                if turns.waits(turn, Shown) {
                    turns.keep((turn, shows));
                    break;
                }
                one.push(turn);
                if shows {
                    turns.owes(turn);
                }
            }
            turns.painted();
            if !one.is_empty() {
                frames.push(one);
            }
        }
        assert!(turns.next(Shown).is_none() && rest.next().is_none(), "one was never read");
        frames
    }

    #[test]
    fn a_key_and_the_wheel_have_a_frame_each() {
        assert_eq!(frames(&[(Key, true), (Wheel, true)]), [[Key], [Wheel]]);
        assert_eq!(frames(&[(Wheel, true), (Key, true)]), [[Wheel], [Key]]);
        let all = [(Key, true), (Key, true), (Wheel, true), (Wheel, true), (Key, true)];
        assert_eq!(frames(&all), [&[Key, Key][..], &[Wheel, Wheel], &[Key]]);
    }

    #[test]
    fn a_place_is_asked_of_a_frame_that_shows_all_before() {
        assert_eq!(frames(&[(Wheel, true), (Place, false)]), [[Wheel], [Place]]);
        assert_eq!(frames(&[(Key, true), (Place, false)]), [[Key], [Place]]);
        // With nothing to show first there is nothing to wait for.
        assert_eq!(frames(&[(Place, false), (Place, false), (Wheel, true)]), [[Place, Place, Wheel]]);
    }

    #[test]
    fn a_few_wait_in_a_row_and_then_all_is_taken() {
        let held: Vec<(Turn, bool)> = [(Key, true), (Wheel, true)].repeat(20);
        let all = frames(&held);
        assert_eq!(all[..3], [&[Key][..], &[Wheel], &[Key]]);
        assert_eq!((all.len(), all[3].len()), (4, 37));
        // Once all was read they take turns again.
        let mut turns = Turns::<()>::new();
        for _ in 0..2 {
            // Frames that nobody waited for do not count.
            for _ in 0..9 {
                turns.owes(Key);
                turns.painted();
            }
            for _ in 0..IN_A_ROW {
                turns.owes(Key);
                // It is asked again each time the session wakes, however often, until the frame.
                for _ in 0..9 {
                    assert!(turns.waits(Place, Shown));
                    turns.keep(());
                    assert!(turns.next(Shown).is_some());
                }
                turns.keep(());
                turns.painted();
                assert!(turns.next(Shown).is_some());
            }
            turns.owes(Key);
            assert!(!turns.waits(Place, Shown));
            turns.all_read();
        }
    }

    #[test]
    fn what_shows_nothing_new_holds_nothing_up() {
        // A step of the wheel at the end of the text, a key with nowhere to go.
        assert_eq!(frames(&[(Wheel, false), (Key, false), (Wheel, true)]), [[Wheel, Key, Wheel]]);
    }

    /// What the session reads of a tile, of what the compositor sends it.
    #[derive(Clone, Copy, PartialEq, Debug)]
    enum Sent {
        Key(u32),
        /// A step of the wheel.
        Step(u32),
        /// New pixels, by a new size or because the tile is shown again.
        Pixels,
        /// Hidden, or the new pixels could not be had.
        NoPixels,
        /// Anything else: read when it comes, whatever is kept.
        Other(u32),
    }

    /// `sent` read as the session reads it in Normal mode, a frame before each pass: `frame(n)` says
    /// whether the n-th comes out. The keys and steps and the others that the tile took, in order, and
    /// the most that were kept.
    fn read(sent: &[&[Sent]], frame: impl Fn(usize) -> bool) -> (Vec<u32>, Vec<u32>, usize) {
        let (mut turns, mut sight, mut most) = (Turns::new(), Nothing, 0);
        let (mut keys, mut others) = (Vec::new(), Vec::new());
        let mut rest = VecDeque::new();
        for (n, pass) in sent.iter().enumerate() {
            if sight == Due && frame(n) || sight == Shown {
                turns.painted();
                sight = Shown;
            }
            rest.extend(pass.iter().copied());
            let mut reads = 0;
            while let Some(e) = turns.next(sight).or_else(|| rest.pop_front()) {
                reads += 1;
                assert!(reads < 50, "the pass has no end");
                let turn = if matches!(e, Sent::Step(_)) { Wheel } else { Key };
                match e {
                    Sent::Key(_) if sight == Due => assert!(turns.early(e)),
                    Sent::Key(_) | Sent::Step(_) if turns.waits(turn, sight) => {
                        turns.keep(e);
                        break;
                    }
                    Sent::Key(k) | Sent::Step(k) if sight == Shown => {
                        keys.push(k);
                        turns.owes(turn);
                    }
                    Sent::Key(_) | Sent::Step(_) => {}
                    Sent::Pixels => sight = Due,
                    Sent::NoPixels => sight = Nothing,
                    Sent::Other(o) => others.push(o),
                }
                most = most.max(turns.early.len());
            }
            if turns.kept.is_none() {
                turns.all_read();
            }
        }
        (keys, others, most)
    }

    #[test]
    fn what_is_typed_before_the_picture_is_read_behind_it() {
        use Sent::*;
        let always = |_| true;
        // Before the first picture of all, and behind each new size.
        assert_eq!(read(&[&[Pixels, Key(1)], &[Key(2)]], always), ([1, 2].to_vec(), [].to_vec(), 1));
        let many: &[&[Sent]] = &[&[Pixels], &[Key(1), Pixels, Key(2), Key(3)], &[Pixels, Key(4)], &[Key(5)]];
        assert_eq!(read(many, always).0, [1, 2, 3, 4, 5]);
        // The picture takes a while: the size that stands behind the keys is read all the same.
        let late: &[&[Sent]] = &[&[Pixels, Key(1), Other(8)], &[Key(2), Pixels, Other(9)], &[Key(3)], &[Key(4)]];
        assert_eq!(read(late, |n| n == 3), ([1, 2, 3, 4].to_vec(), [8, 9].to_vec(), 3));
        assert_eq!(read(late, |_| false), ([].to_vec(), [8, 9].to_vec(), 4), "never before the picture");
    }

    #[test]
    fn what_is_typed_at_a_tile_without_pixels_is_dropped() {
        use Sent::*;
        let hidden: &[&[Sent]] = &[&[Key(1), Pixels, Key(2), NoPixels, Key(3)], &[Key(4), Pixels], &[Key(5)]];
        assert_eq!(read(hidden, |_| true).0, [5], "neither what waited when it was hidden nor what came then");
    }

    #[test]
    fn a_step_of_the_wheel_does_not_overtake_what_was_typed_before_it() {
        use Sent::*;
        // A key owes a frame, a new size comes, another key, and a step that is aimed at no picture.
        let sent: &[&[Sent]] = &[&[Pixels], &[Key(1), Pixels, Key(2), Step(3)], &[Key(4)], &[], &[]];
        assert_eq!(read(sent, |_| true).0, [1, 2, 4]);
        assert_eq!(read(sent, |n| n != 2).0, [1, 2, 4], "nor when the picture takes a while");
        // At a picture the two take turns, in the order in which they came.
        let shown: &[&[Sent]] = &[&[Pixels], &[Key(1), Step(2), Key(3)], &[], &[], &[]];
        assert_eq!(read(shown, |_| true).0, [1, 2, 3]);
    }

    #[test]
    fn an_event_that_waited_for_a_frame_stays_before_what_came_early() {
        let mut turns = Turns::new();
        turns.keep(1);
        assert_eq!(turns.next(Due), None);
        assert!(turns.early(2));
        assert_eq!(turns.next(Due), None);
        assert_eq!(turns.next(Shown), Some(1));
        turns.keep(1); // for a frame once more, with the other behind it
        assert_eq!(turns.next(Shown), Some(1));
        turns.keep(1);
        assert_eq!(turns.next(Due), None);
        assert_eq!([turns.next(Shown), turns.next(Shown), turns.next(Shown)], [Some(1), Some(2), None]);
        turns.keep(3);
        assert_eq!(turns.next(Nothing), None);
        assert_eq!(turns.next(Shown), None);
    }

    #[test]
    fn keys_for_a_reader_that_is_gone_go_to_nobody() {
        // One waits for a frame and the rest was not read: the rest was meant for the reader too.
        let mut turns = Turns::new();
        turns.owes(Wheel);
        turns.keep(1);
        turns.gone(false);
        assert_eq!((turns.next(Shown), turns.stale()), (None, true));
        turns.all_read();
        assert!(!turns.stale(), "what comes behind is for the program");
        // The reading stood still for a search, and nothing waits here.
        turns.gone(true);
        turns.gone(false);
        assert!(turns.stale(), "until all is read, whoever goes meanwhile");
        // All had been read: what comes next is not the reader's. What came early was.
        let mut turns = Turns::new();
        assert!(turns.early(2));
        turns.gone(false);
        assert_eq!((turns.next(Shown), turns.stale()), (None, false));
    }

    #[test]
    fn who_reads_next_has_frames_of_their_own_to_wait_for() {
        let mut turns = Turns::<()>::new();
        let both: [fn(&mut Turns<()>); 2] = [|t| t.handed_on(), |t| t.gone(false)];
        for ends in both {
            for _ in 0..IN_A_ROW {
                turns.owes(Wheel);
                turns.keep(());
                turns.painted();
                assert!(turns.next(Shown).is_some());
            }
            turns.owes(Key);
            assert!(!turns.waits(Place, Shown), "premise: enough was waited for");
            ends(&mut turns);
            assert!(turns.waits(Place, Shown));
        }
        // And the keys behind the one that ended it are the next one's.
        let mut turns = Turns::new();
        assert!(turns.early(7));
        turns.handed_on();
        assert_eq!((turns.next(Shown), turns.stale()), (Some(7), false));
    }

    #[test]
    fn a_new_size_takes_the_press_that_waits_and_no_key() {
        for (kept, stays) in [(1, None), (2, Some(2))] {
            let mut turns = Turns::new();
            turns.keep(kept);
            assert!(turns.early(1));
            turns.forget(|&e| e == 1);
            assert_eq!(turns.next(Due), None);
            let mut all = Vec::new();
            while let Some(e) = turns.next(Shown) {
                all.push(e);
            }
            assert_eq!(all, stays.into_iter().chain([1]).collect::<Vec<_>>());
        }
    }

    #[test]
    fn a_picture_that_never_comes_keeps_no_more_than_a_queue_of_keys() {
        let mut turns = Turns::new();
        for n in 0..EARLY {
            assert!(turns.early(n));
        }
        assert!(!turns.early(EARLY));
        for n in 0..EARLY {
            assert_eq!(turns.next(Shown), Some(n));
        }
        assert_eq!(turns.next(Shown), None);
        assert!(turns.early(0), "there is room again");
    }
}
