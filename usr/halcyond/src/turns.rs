//! In Normal mode a key moves the cursor, and the frame draws the view to it; the wheel moves the
//! view, and takes the cursor along; Enter asks for the place of what is shown. Each goes by what the
//! frame shows of the one before, so they take turns: what comes behind another waits for the frame.
//! A key that is held while the wheel turns brings more turns than there are frames. So only a few
//! wait in a row, and then all that has come is taken at once: what the hands do last is seen soon,
//! and the queue of events, which ends the surface when it is full, does not fill.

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

/// How many frames in a row are waited for.
const IN_A_ROW: u8 = 3;

/// What the next frame is the first to show, and the event that waits for that.
pub struct Turns<E> {
    owed: Option<Turn>,
    kept: Option<E>,
    waited: u8,
}

impl<E> Turns<E> {
    pub const fn new() -> Turns<E> {
        Turns { owed: None, kept: None, waited: 0 }
    }

    /// Whether an event that asks for `turn` waits for the next frame. Keys that move the cursor go
    /// together, and so do steps of the wheel.
    pub fn waits(&self, turn: Turn) -> bool {
        self.waited < IN_A_ROW && self.owed.is_some_and(|owed| owed != turn)
    }

    /// `event` waits. Nothing behind it is to be read before it.
    pub fn keep(&mut self, event: E) {
        self.kept = Some(event);
    }

    /// The event that waited: it comes before any other.
    pub fn next(&mut self) -> Option<E> {
        self.kept.take()
    }

    /// Whether an event waits.
    pub fn keeps(&self) -> bool {
        self.kept.is_some()
    }

    /// Nothing more has come.
    pub fn all_read(&mut self) {
        self.waited = 0;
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
    use Turn::*;

    /// The frames that `events` take, read as the session reads them: all there is, then a frame.
    fn frames(events: &[(Turn, bool)]) -> Vec<Vec<Turn>> {
        let mut turns = Turns::new();
        let mut rest = events.iter().copied();
        let mut frames = Vec::new();
        for _ in 0..=events.len() {
            let mut one = Vec::new();
            loop {
                let Some((turn, shows)) = turns.next().or_else(|| rest.next()) else {
                    turns.all_read();
                    break;
                };
                if turns.waits(turn) {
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
        assert!(turns.next().is_none() && rest.next().is_none(), "one was never read");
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
                    assert!(turns.waits(Place));
                    turns.keep(());
                    assert!(turns.next().is_some());
                }
                turns.keep(());
                turns.painted();
                assert!(turns.next().is_some());
            }
            turns.owes(Key);
            assert!(!turns.waits(Place));
            turns.all_read();
        }
    }

    #[test]
    fn what_shows_nothing_new_holds_nothing_up() {
        // A step of the wheel at the end of the text, a key with nowhere to go.
        assert_eq!(frames(&[(Wheel, false), (Key, false), (Wheel, true)]), [[Wheel, Key, Wheel]]);
    }
}
