use crate::{seen, watch, Seen, World, LINE, WORDS};
use std::string::{String, ToString};
use std::vec::Vec;

const HUP: i16 = 0x10;

#[derive(Default)]
struct Made {
    comes: Vec<Seen>,
    waits: usize,
    deaf: bool,
    told: Vec<String>,
    logged: Vec<String>,
}

impl World for Made {
    fn wait(&mut self) -> Seen {
        self.waits += 1;
        assert!(self.told.is_empty() && self.logged.is_empty(), "it goes on after its word");
        *self.comes.get(self.waits - 1).expect("it waits on, and nothing comes any more")
    }
    fn tell(&mut self, line: &str) -> bool {
        self.told.push(line.to_string());
        !self.deaf
    }
    fn log(&mut self, why: &str) {
        self.logged.push(why.to_string());
    }
}

fn run(comes: &[Seen], deaf: bool) -> (i64, Made) {
    let mut w = Made { comes: comes.to_vec(), deaf, ..Made::default() };
    let rc = watch(&mut w);
    (rc, w)
}

#[test]
fn the_words_are_those_that_were_voted() {
    assert_eq!(WORDS, "Both disks are unavailable until restart. Unsaved changes may be lost.");
    assert_eq!(LINE.strip_prefix("\r\n").and_then(|l| l.strip_suffix("\r\n")), Some(WORDS));
}

#[test]
fn the_end_is_told_once_and_nothing_goes_to_the_log() {
    let (rc, w) = run(&[Seen::Over], false);
    assert_eq!((rc, w.waits, w.told.as_slice(), w.logged.len()), (0, 1, [LINE.to_string()].as_slice(), 0));
}

#[test]
fn it_waits_as_long_as_nothing_comes() {
    let mut comes = std::vec![Seen::Nothing; 1000];
    comes.push(Seen::Over);
    let (rc, w) = run(&comes, false);
    assert_eq!((rc, w.waits, w.told.len()), (0, 1001, 1));
}

#[test]
fn a_broken_pipe_is_no_loss() {
    for comes in [&[Seen::Wrong][..], &[Seen::Nothing, Seen::Wrong]] {
        let (rc, w) = run(comes, false);
        assert_eq!((rc, w.told.len(), w.logged.len()), (1, 0, 1));
    }
}

#[test]
fn a_console_that_takes_nothing_is_told_of_in_the_log() {
    let (rc, w) = run(&[Seen::Over], true);
    assert_eq!((rc, w.told.len(), w.logged.len()), (1, 1, 1));
}

#[test]
fn only_the_end_of_the_writers_is_the_end() {
    assert_eq!(seen(1, HUP, HUP), Seen::Over);
    assert_eq!(seen(0, 0, HUP), Seen::Nothing);
    // Something to read, with and without an end behind it; an error; no such descriptor; a poll that fails or counts wrong.
    for (ready, bits) in [(1, 0x1), (1, 0x1 | HUP), (1, 0x8), (1, 0x8 | HUP), (1, 0x20), (1, 0), (-1, 0), (-1, HUP), (2, HUP)] {
        assert_eq!(seen(ready, bits, HUP), Seen::Wrong, "{ready} {bits:#x}");
    }
}
