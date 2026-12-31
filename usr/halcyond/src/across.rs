//! The session's clipboard and the Mac's, at one text (docs/MAC-RUNNER.md 4.4).
//!
//! The Mac's is a file. Its version counts the copies on the Mac, and a set through the file is one of them, so
//! whether there is another text is known without reading it, which macOS may ask the person about. `Across` keeps
//! the count at which nothing was new, and how many sets of its own may have been added to it since: the reply to
//! a set is not waited for, so a count told right after one may be from before it. A count in that range means that
//! the last copy was made here.
//!
//! A read stands for as long as a person or a program on the Mac likes. All of this runs on a worker, never in the
//! service's loop.
use alloc::vec::Vec;
use libhalcyon::interaction_wire::{clipboard_text, MAX_TEXT};

/// `/mnt/mac/snarf`.
pub trait Mac {
    /// 0 says nothing, and is equal to no other.
    fn version(&mut self) -> u32;
    /// One text from offset 0 to its end, which 0 bytes say.
    fn read(&mut self, at: usize, to: &mut [u8]) -> Result<usize, Why>;
    fn write(&mut self, text: &[u8]) -> Result<(), Why>;
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Why {
    /// macOS asks the person, or the person has said no.
    Denied,
    /// More than a clipboard holds here.
    TooLong,
    /// Signs that are no text.
    NotText,
    NoMemory,
    Failed,
}

#[derive(PartialEq, Eq, Debug)]
pub enum Theirs {
    /// Nothing newer than what the session has.
    Same,
    New(Vec<u8>),
    /// There is another text, and this is why it does not come.
    Not(Why),
}

const CHUNK: usize = 16 * 1024;

#[derive(Default)]
pub struct Across {
    /// 0: not known.
    base: u32,
    sets: u32,
    /// The Mac did not take the session's last text, and its count was not known then: what it has is older.
    older: bool,
    /// Its text at `base`, which came when nobody waited for it any longer.
    late: Option<Vec<u8>>,
}

impl Across {
    fn within(&self, version: u32) -> bool {
        self.base != 0 && version != 0 && version.wrapping_sub(self.base) <= self.sets
    }

    /// The session has a new text: the Mac gets it too. None: there was no memory to bring it here.
    pub fn give(&mut self, mac: &mut impl Mac, text: Option<&[u8]>) -> Result<(), Why> {
        self.late = None;
        let version = mac.version();
        if !self.within(version) {
            (self.base, self.sets) = (version, 0);
        }
        let done = text.map_or(Err(Why::NoMemory), |text| mac.write(text));
        self.older = done.is_err() && self.base == 0;
        if done.is_ok() {
            self.sets = self.sets.saturating_add(1);
        }
        done
    }

    /// What `take` brought was not taken over: it is kept for the next paste, so that the Mac need not ask
    /// the person again. None: it is gone, and is to be read again.
    pub fn back(&mut self, text: Option<Vec<u8>>) {
        if text.is_none() {
            (self.base, self.sets) = (0, 0);
        }
        self.late = text;
    }

    /// A paste.
    pub fn take(&mut self, mac: &mut impl Mac) -> Theirs {
        // Before the text: a text is never older than the count that was told before it.
        let version = mac.version();
        let late = self.late.take();
        if self.older {
            self.older = version == 0;
            (self.base, self.sets) = (version, 0);
            return Theirs::Same;
        }
        if self.within(version) {
            if let Some(text) = late {
                return Theirs::New(text);
            }
            if version == self.base.wrapping_add(self.sets) {
                (self.base, self.sets) = (version, 0);
            }
            return Theirs::Same;
        }
        match text_of(mac) {
            Err(why) => Theirs::Not(why),
            // A copy is counted before its text is there: this count is not kept with none.
            Ok(text) if text.is_empty() => Theirs::Same,
            Ok(text) => {
                (self.base, self.sets) = (version, 0);
                Theirs::New(text)
            }
        }
    }
}

/// The Mac's text as a clipboard here holds one: each end of a line is one LF.
fn text_of(mac: &mut impl Mac) -> Result<Vec<u8>, Why> {
    let mut part = Vec::new();
    part.try_reserve_exact(CHUNK).map_err(|_| Why::NoMemory)?;
    part.resize(CHUNK, 0);
    let (mut text, mut at, mut after_cr) = (Vec::new(), 0, false);
    loop {
        let n = mac.read(at, &mut part)?.min(CHUNK);
        if n == 0 {
            break;
        }
        at += n;
        // Never more than a clipboard may hold: it refuses a buffer that has room for more.
        let room = (text.len() + n).min(MAX_TEXT);
        if room > text.capacity() {
            let more = room.max(2 * text.capacity()).min(MAX_TEXT) - text.len();
            text.try_reserve_exact(more).map_err(|_| Why::NoMemory)?;
        }
        for &b in &part[..n] {
            let second = b == b'\n' && after_cr;
            after_cr = b == b'\r';
            if second {
                continue;
            }
            if text.len() == MAX_TEXT {
                return Err(Why::TooLong);
            }
            text.push(if after_cr { b'\n' } else { b });
        }
    }
    clipboard_text(&text).map_err(|_| Why::NotText)?;
    Ok(text)
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::{collections::VecDeque, vec};

    /// A Mac whose sets arrive when `arrive` says so.
    #[derive(Default)]
    struct Pasteboard {
        count: u32,
        text: Vec<u8>,
        coming: VecDeque<Vec<u8>>,
        unknown: bool,
        refuses: Option<Why>,
        takes_none: bool,
        part: usize,
        reads: usize,
        /// Copied there as soon as the text has been read to its end.
        next: Option<Vec<u8>>,
    }
    impl Pasteboard {
        fn new(count: u32, text: &[u8]) -> Self {
            Self { count, text: text.to_vec(), part: CHUNK, ..Self::default() }
        }
        fn copy(&mut self, text: &[u8]) {
            self.count = self.count.wrapping_add(1);
            self.text = text.to_vec();
        }
        fn arrive(&mut self) {
            if let Some(text) = self.coming.pop_front() {
                self.copy(&text);
            }
        }
        fn settle(&mut self) {
            while !self.coming.is_empty() {
                self.arrive();
            }
        }
    }
    impl Mac for Pasteboard {
        fn version(&mut self) -> u32 {
            if self.unknown { 0 } else { self.count }
        }
        fn read(&mut self, at: usize, to: &mut [u8]) -> Result<usize, Why> {
            self.reads += usize::from(at == 0);
            if let Some(why) = self.refuses {
                return Err(why);
            }
            // The app sets what was written before it answers a read that came later.
            self.settle();
            let n = (self.text.len() - at).min(to.len()).min(self.part);
            to[..n].copy_from_slice(&self.text[at..at + n]);
            if n == 0 {
                if let Some(text) = self.next.take() {
                    self.copy(&text);
                }
            }
            Ok(n)
        }
        fn write(&mut self, text: &[u8]) -> Result<(), Why> {
            if self.takes_none {
                return Err(Why::Failed);
            }
            self.coming.push_back(text.to_vec());
            Ok(())
        }
    }
    fn give(across: &mut Across, mac: &mut Pasteboard, text: &[u8]) -> Result<(), Why> {
        across.give(mac, Some(text))
    }
    fn new(text: &[u8]) -> Theirs {
        Theirs::New(text.to_vec())
    }

    #[test]
    fn a_copy_here_is_there_and_no_paste_asks_the_mac_for_it() {
        let (mut mac, mut across) = (Pasteboard::new(5, b"old"), Across::default());
        give(&mut across, &mut mac, b"ours").unwrap();
        assert_eq!(across.take(&mut mac), Theirs::Same, "before the set is there");
        mac.settle();
        assert_eq!(mac.text, b"ours");
        for _ in 0..3 {
            assert_eq!(across.take(&mut mac), Theirs::Same);
        }
        assert_eq!(mac.reads, 0);
    }

    #[test]
    fn a_copy_there_comes_with_the_next_paste_and_is_read_once() {
        let (mut mac, mut across) = (Pasteboard::new(5, b"first"), Across::default());
        assert_eq!(across.take(&mut mac), new(b"first"), "what was there before the session");
        assert_eq!(across.take(&mut mac), Theirs::Same);
        assert_eq!(mac.reads, 1);
        give(&mut across, &mut mac, b"ours").unwrap();
        mac.settle();
        mac.copy(b"second");
        assert_eq!(across.take(&mut mac), new(b"second"));
        assert_eq!(across.take(&mut mac), Theirs::Same);
        assert_eq!(mac.reads, 2);
        // The same text once more is another count: who takes it over sees that it is no other text.
        mac.copy(b"second");
        assert_eq!(across.take(&mut mac), new(b"second"));
        assert_eq!(across.take(&mut mac), Theirs::Same);
        assert_eq!(mac.reads, 3);
    }

    #[test]
    fn copies_here_in_a_row_ask_for_nothing_however_late_they_arrive() {
        for arrived in 0..=3 {
            let (mut mac, mut across) = (Pasteboard::new(5, b"old"), Across::default());
            for text in [b"one", b"two", b"six"] {
                give(&mut across, &mut mac, text).unwrap();
            }
            (0..arrived).for_each(|_| mac.arrive());
            assert_eq!(across.take(&mut mac), Theirs::Same);
            mac.settle();
            assert_eq!(across.take(&mut mac), Theirs::Same);
            assert_eq!((mac.reads, across.base, across.sets), (0, 8, 0), "{arrived} arrived");
            mac.copy(b"theirs");
            assert_eq!(across.take(&mut mac), new(b"theirs"));
        }
    }

    #[test]
    fn the_one_that_the_mac_had_last_is_pasted() {
        // Theirs, and then ours, which was on its way.
        let (mut mac, mut across) = (Pasteboard::new(5, b"old"), Across::default());
        give(&mut across, &mut mac, b"ours").unwrap();
        mac.copy(b"theirs");
        assert_eq!(across.take(&mut mac), Theirs::Same);
        mac.settle();
        assert_eq!(across.take(&mut mac), new(b"ours"), "two copies, and one of them was not made here");
        assert_eq!(across.take(&mut mac), Theirs::Same);
        assert_eq!(mac.reads, 1);
        // Theirs, never pasted, and then ours.
        mac.copy(b"theirs");
        give(&mut across, &mut mac, b"ours again").unwrap();
        mac.settle();
        assert_eq!(across.take(&mut mac), Theirs::Same);
        assert_eq!(mac.reads, 1);
    }

    #[test]
    fn a_count_that_says_nothing_is_read_at_each_paste() {
        let (mut mac, mut across) = (Pasteboard::new(5, b"theirs"), Across::default());
        mac.unknown = true;
        assert_eq!(across.take(&mut mac), new(b"theirs"));
        assert_eq!(across.take(&mut mac), new(b"theirs"));
        give(&mut across, &mut mac, b"ours").unwrap();
        assert_eq!(across.take(&mut mac), new(b"ours"));
        mac.copy(b"another");
        assert_eq!(across.take(&mut mac), new(b"another"));
        assert_eq!(mac.reads, 4);
    }

    #[test]
    fn no_text_there_leaves_what_the_session_has_and_is_not_kept() {
        let (mut mac, mut across) = (Pasteboard::new(5, b""), Across::default());
        assert_eq!(across.take(&mut mac), Theirs::Same);
        // By the same count: a copy clears the pasteboard, which is counted, and brings its text after that.
        mac.text = b"late".to_vec();
        assert_eq!(across.take(&mut mac), new(b"late"));
    }

    #[test]
    fn a_text_that_is_refused_is_said_and_asked_for_again() {
        for why in [Why::Denied, Why::NoMemory, Why::Failed] {
            let (mut mac, mut across) = (Pasteboard::new(5, b"theirs"), Across::default());
            mac.refuses = Some(why);
            assert_eq!(across.take(&mut mac), Theirs::Not(why));
            assert_eq!(across.take(&mut mac), Theirs::Not(why));
            mac.refuses = None;
            assert_eq!(across.take(&mut mac), new(b"theirs"));
        }
    }

    #[test]
    fn a_mac_that_takes_no_text_does_not_bring_back_an_older_one() {
        for unknown in [false, true] {
            let (mut mac, mut across) = (Pasteboard::new(5, b"older"), Across::default());
            (mac.takes_none, mac.unknown) = (true, unknown);
            assert_eq!(give(&mut across, &mut mac, b"ours"), Err(Why::Failed));
            assert_eq!(across.take(&mut mac), Theirs::Same);
            assert_eq!(across.take(&mut mac), Theirs::Same);
            mac.unknown = false;
            for _ in 0..2 {
                assert_eq!(across.take(&mut mac), Theirs::Same);
            }
            assert_eq!(mac.reads, 0);
            mac.copy(b"newer");
            assert_eq!(across.take(&mut mac), new(b"newer"));
        }
    }

    #[test]
    fn a_copy_there_behind_a_refused_one_of_ours_comes() {
        let (mut mac, mut across) = (Pasteboard::new(5, b"older"), Across::default());
        mac.takes_none = true;
        assert_eq!(give(&mut across, &mut mac, b"ours"), Err(Why::Failed));
        mac.copy(b"newer");
        assert_eq!(across.take(&mut mac), new(b"newer"));
    }

    #[test]
    fn a_copy_there_behind_the_text_that_was_read_comes_with_the_next_paste() {
        let (mut mac, mut across) = (Pasteboard::new(5, b"first"), Across::default());
        mac.next = Some(b"second".to_vec());
        assert_eq!(across.take(&mut mac), new(b"first"));
        assert_eq!(across.take(&mut mac), new(b"second"));
    }

    #[test]
    fn a_text_that_nobody_waited_for_comes_with_the_next_paste_and_asks_nobody() {
        let late = |next: &dyn Fn(&mut Pasteboard, &mut Across)| {
            let (mut mac, mut across) = (Pasteboard::new(5, b"theirs"), Across::default());
            let Theirs::New(text) = across.take(&mut mac) else { panic!("no text") };
            across.back(Some(text));
            next(&mut mac, &mut across);
            mac.settle();
            (across.take(&mut mac), across.take(&mut mac), mac.reads)
        };
        assert_eq!(late(&|_, _| ()), (new(b"theirs"), Theirs::Same, 1));
        assert_eq!(late(&|mac, _| mac.copy(b"newer")), (new(b"newer"), Theirs::Same, 2), "not the older one");
        assert_eq!(late(&|mac, across| give(across, mac, b"ours").unwrap()), (Theirs::Same, Theirs::Same, 1));
        assert_eq!(late(&|_, across| across.back(None)), (new(b"theirs"), Theirs::Same, 2), "it is gone: read again");
        // Its count is not told any more: it could be any.
        assert_eq!(late(&|mac, _| mac.unknown = true), (new(b"theirs"), new(b"theirs"), 3));
    }

    #[test]
    fn a_text_that_could_not_be_brought_leaves_the_older_one_there() {
        for unknown in [false, true] {
            let (mut mac, mut across) = (Pasteboard::new(5, b"older"), Across::default());
            mac.unknown = unknown;
            assert_eq!(across.give(&mut mac, None), Err(Why::NoMemory));
            mac.unknown = false;
            assert_eq!(across.take(&mut mac), Theirs::Same);
            assert_eq!((across.take(&mut mac), mac.reads, mac.coming.len()), (Theirs::Same, 0, 0));
        }
    }

    #[test]
    fn the_count_goes_past_its_end() {
        // Two of ours lead over the 0.
        let (mut mac, mut across) = (Pasteboard::new(u32::MAX, b"old"), Across::default());
        give(&mut across, &mut mac, b"one").unwrap();
        give(&mut across, &mut mac, b"two").unwrap();
        mac.settle();
        assert_eq!((across.take(&mut mac), mac.count, mac.reads), (Theirs::Same, 1, 0));
        // A count that is not told is not the one behind the last.
        let (mut mac, mut across) = (Pasteboard::new(u32::MAX, b"old"), Across::default());
        give(&mut across, &mut mac, b"ours").unwrap();
        mac.settle();
        mac.copy(b"theirs");
        mac.unknown = true;
        assert_eq!(across.take(&mut mac), new(b"theirs"));
        // And the first one is not next to one that was not told.
        let (mut mac, mut across) = (Pasteboard::new(u32::MAX - 1, b"old"), Across::default());
        mac.unknown = true;
        give(&mut across, &mut mac, b"ours").unwrap();
        mac.settle();
        mac.copy(b"theirs");
        mac.copy(b"theirs, later");
        mac.unknown = false;
        assert_eq!((mac.count, across.take(&mut mac)), (1, new(b"theirs, later")));
    }

    #[test]
    fn the_ends_of_lines_are_ours_wherever_a_part_ends() {
        let there = b"a\r\nb\rc\nd\r\r\n\n\r";
        for part in 1..=there.len() {
            let (mut mac, mut across) = (Pasteboard::new(5, there), Across::default());
            mac.part = part;
            assert_eq!(across.take(&mut mac), new(b"a\nb\nc\nd\n\n\n\n"), "parts of {part}");
        }
    }

    #[test]
    fn only_what_a_clipboard_may_hold_comes() {
        let take = |there: &[u8]| Across::default().take(&mut Pasteboard::new(5, there));
        let full = vec![b'x'; MAX_TEXT];
        assert_eq!(take(&full), new(&full));
        assert_eq!(take(&vec![b'x'; MAX_TEXT + 1]), Theirs::Not(Why::TooLong));
        // Twice as long over there, and just what fits here.
        match take(&b"\r\n".repeat(MAX_TEXT)) {
            Theirs::New(text) => assert!(text.len() == MAX_TEXT && text.capacity() <= MAX_TEXT && text.iter().all(|&b| b == b'\n')),
            _ => panic!("the text does not come"),
        }
        for bad in [&b"a\0b"[..], b"\x1b[31m", b"\x7f", b"\xc2\x85", b"\xff"] {
            assert_eq!(take(bad), Theirs::Not(Why::NotText), "{bad:?}");
        }
        assert_eq!(take("tab\t\u{10d}\u{1f43e}".as_bytes()), new("tab\t\u{10d}\u{1f43e}".as_bytes()));
    }

    /// Whatever comes in whatever order, a paste gives what the Mac has once every set has arrived, and the Mac is
    /// asked for a text only after a copy that was not made here.
    #[test]
    fn a_paste_gives_the_last_copy_of_both() {
        for seed in 1..=4000u64 {
            let mut state = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15);
            let mut draw = |n: u64| {
                state ^= state << 13;
                state ^= state >> 7;
                state ^= state << 17;
                state % n
            };
            // Beside the count's end too, where a count of 0 says nothing.
            let start = if seed % 4 == 0 { u32::MAX - draw(12) as u32 } else { 1 + draw(1000) as u32 };
            let (mut mac, mut across) = (Pasteboard::new(start, b"start"), Across::default());
            let (mut ours, mut foreign, mut zero, mut names) = (Vec::new(), 1, 0, 0u32);
            for _ in 0..40 {
                names += 1;
                match draw(8) {
                    0 | 1 => {
                        ours = alloc::format!("ours {names}").into_bytes();
                        give(&mut across, &mut mac, &ours).unwrap();
                    }
                    2 => {
                        mac.copy(alloc::format!("theirs {names}").as_bytes());
                        foreign += 1;
                    }
                    3 | 4 => mac.arrive(),
                    _ => {
                        let want = mac.coming.back().unwrap_or(&mac.text).clone();
                        if let Theirs::New(text) = across.take(&mut mac) {
                            ours = text;
                        }
                        assert_eq!(ours, want, "seed {seed}");
                    }
                }
                zero += usize::from(mac.count == 0);
            }
            assert!(mac.reads <= foreign + 2 * zero, "seed {seed}: {} reads, {foreign} copies there", mac.reads);
        }
    }
}
