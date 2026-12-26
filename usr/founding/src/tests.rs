extern crate std;

use super::*;
use corvus::founding::{step, Step};
use std::collections::VecDeque;
use std::string::{String, ToString};
use std::vec::Vec;
use std::{format, vec};

const PHRASE24: &str = "abandon ability able about above absent absorb abstract absurd abuse access accident \
                        account accuse achieve acid acoustic acquire across act action actor actress actual";

#[derive(Clone, Copy)]
enum Key {
    Text(&'static str),
    /// The word that is asked for; Enter alone where none is.
    Right,
    Long,
}
use Key::*;

struct Fake {
    keys: VecDeque<Key>,
    /// What stands on the screen: all that was said since it was last wiped.
    screen: String,
    said: String,
    hidden: Vec<String>,
    requests: Vec<Vec<u8>>,
    begin: Option<u8>,
    commit: Option<u8>,
    reply: Vec<u8>,
    dice: VecDeque<Vec<u8>>,
}

fn fake(keys: &[Key]) -> Fake {
    let mut reply = (PHRASE24.len() as u16).to_le_bytes().to_vec();
    reply.extend_from_slice(PHRASE24.as_bytes());
    Fake {
        keys: keys.iter().copied().collect(),
        screen: String::new(),
        said: String::new(),
        hidden: vec![],
        requests: vec![],
        begin: Some(STATUS_OK),
        commit: Some(STATUS_OK),
        reply,
        dice: (0..8).map(|i| vec![2 + i, 16]).collect(),
    }
}

impl Terminal for Fake {
    fn say(&mut self, text: &[u8]) {
        let text = std::str::from_utf8(text).unwrap();
        self.said.push_str(text);
        self.screen.push_str(text);
        let wipe = std::str::from_utf8(WIPE).unwrap();
        if let Some(at) = self.screen.rfind(wipe) {
            self.screen = self.screen[at + wipe.len()..].to_string();
        }
    }

    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line {
        self.say(prompt);
        let prompt = std::str::from_utf8(prompt).unwrap();
        if !shown {
            self.hidden.push(prompt.to_string());
        }
        into.clear();
        match self.keys.pop_front() {
            None => return Line::End,
            Some(Long) => {
                into.push(&[b'a'; MAX_PASS_LEN]);
                return Line::TooLong;
            }
            Some(Text(t)) => assert!(into.push(t.as_bytes())),
            Some(Right) => {
                if let Some(n) = prompt.strip_prefix("word") {
                    let n: usize = n.trim().trim_end_matches(':').parse().unwrap();
                    assert!(into.push(PHRASE24.split(' ').nth(n - 1).unwrap().as_bytes()));
                }
            }
        }
        if shown {
            self.said.push_str(std::str::from_utf8(into).unwrap());
        }
        Line::Whole
    }

    fn random(&mut self, into: &mut [u8]) -> bool {
        into.fill(0xff);
        match self.dice.pop_front() {
            Some(d) => into[..d.len()].copy_from_slice(&d),
            None => return false,
        }
        true
    }
}

impl Machine for Fake {
    fn found(&mut self, request: &[u8], reply: &mut Secret) -> Option<u8> {
        self.requests.push(request.to_vec());
        let begin = request[0] == STEP_BEGIN;
        let status = if begin { self.begin } else { self.commit };
        if status == Some(STATUS_OK) {
            let answer = if begin {
                &self.reply[..]
            } else {
                &[0xe8, 3, 0, 0, 0xe8, 3, 0, 0]
            };
            reply.zeros(answer.len()).unwrap().copy_from_slice(answer);
        }
        status
    }
}

const GOOD: [Key; 7] = [
    Text("ada"),
    Text("a pass phrase"),
    Text("a pass phrase"),
    Text(""),
    Text(""),
    Right,
    Right,
];
/// Where GOOD has no second key, and how many answers come before the first word.
const KEY: usize = 3;
const SHOWN: usize = 5;

fn with(at: usize, instead: &[Key]) -> Vec<Key> {
    let mut keys = GOOD.to_vec();
    keys.splice(at..at + 1, instead.iter().copied());
    keys
}

fn shows_the_phrase(text: &str) -> bool {
    PHRASE24
        .split(' ')
        .any(|w| text.contains(&format!(". {w}")))
}

#[test]
fn a_founding() {
    let mut m = fake(&GOOD);
    assert!(run(&mut m));
    assert_eq!(m.requests.len(), 2);
    assert_eq!(
        step(&m.requests[0]),
        Some(Step::Begin {
            user: b"ada",
            passphrase: b"a pass phrase",
            admin_key: None,
        })
    );
    assert_eq!(step(&m.requests[1]), Some(Step::Commit));
    assert_eq!(
        m.hidden,
        [
            "passphrase (not shown): ",
            "the same once more: ",
            "second key (not shown), or Enter for none: "
        ]
    );
    assert!(!m.said.contains("a pass phrase"));
    assert!(m.said.contains("word  3: ") && m.said.contains("word 17: "));
    assert_eq!(
        m.screen,
        "\n  This system is yours, ada. Log in with your passphrase.\n"
    );
}

#[test]
fn an_answer_that_will_not_do_is_asked_for_again() {
    for bad in [
        Text(""),
        Text("a b"),
        Text("system"),
        Text(".."),
        Long,
        Text("aaaaaaaaaabbbbbbbbbbccccccccccddd"),
    ] {
        let mut m = fake(&with(0, &[bad, Text("ada")]));
        assert!(run(&mut m), "{}", m.said);
        assert_eq!(m.said.matches("name: ").count(), 2);
    }
    for bad in [
        Text(""),
        Text("seven77"),
        Text("up\u{1b}[A is no key"),
        Long,
    ] {
        let mut m = fake(&with(1, &[bad, Text("a pass phrase")]));
        assert!(run(&mut m), "{}", m.said);
        assert_eq!(m.said.matches("passphrase (not shown): ").count(), 2);
    }
    let mut m = fake(&with(
        2,
        &[
            Text("another phrase"),
            Text("the third one"),
            Text("the third one"),
        ],
    ));
    assert!(run(&mut m));
    assert_eq!(
        step(&m.requests[0]),
        Some(Step::Begin {
            user: b"ada",
            passphrase: b"the third one",
            admin_key: None,
        })
    );
}

#[test]
fn a_second_key() {
    let twice = [Text("a key of its own"), Text("a key of its own")];
    let fault = "has to be another one";
    for (bad, said) in [
        (&[][..], ""),
        (&[Text("a pass phrase")], fault),
        (&[Text("seven77")], "at least 8 characters"),
        (&[Text("up\u{1b}[A is no key")], "such as an arrow"),
        (&[Long], "too long"),
        (&[Text("a key of its own"), Text("")], "not the same"),
        (&[Text("a key of its own"), Text("a pass phrase")], "not the same"),
    ] {
        let mut keys = bad.to_vec();
        keys.extend_from_slice(&twice);
        let mut m = fake(&with(KEY, &keys));
        assert!(run(&mut m), "{}", m.said);
        assert!(m.said.contains(said));
        assert_eq!(m.said.contains(fault), said == fault);
        assert_eq!(
            step(&m.requests[0]),
            Some(Step::Begin {
                user: b"ada",
                passphrase: b"a pass phrase",
                admin_key: Some(b"a key of its own"),
            })
        );
        assert!(!m.said.contains("a key of its own"));
        // Who thinks better of it goes without one.
        keys.truncate(bad.len());
        keys.push(Text(""));
        if !matches!(bad, [_, _]) {
            let mut m = fake(&with(KEY, &keys));
            assert!(run(&mut m), "{}", m.said);
            assert!(matches!(
                step(&m.requests[0]),
                Some(Step::Begin { admin_key: None, .. })
            ));
        }
    }
}

#[test]
fn nothing_is_saved_before_two_words_come_back() {
    for wrong in [
        &[Text("zoo")][..],
        &[Text("")],
        &[Long],
        &[Right, Text("abandon")],
    ] {
        let mut keys = GOOD[..SHOWN].to_vec();
        keys.extend_from_slice(wrong);
        let mut m = fake(&keys);
        assert!(!run(&mut m));
        assert_eq!(m.requests.len(), 1, "saved after a wrong word");
        // The phrase again, and other words of it.
        keys.extend_from_slice(&[Text(""), Right, Right]);
        let mut m = fake(&keys);
        assert!(run(&mut m));
        assert_eq!(m.said.matches("Your recovery phrase.").count(), 2);
        assert!(m.said.contains("word  3: ") && m.said.contains("word  4: "));
        assert_eq!(m.requests.len(), 2);
    }
}

#[test]
fn the_phrase_is_off_the_screen_when_it_is_asked_for() {
    let mut m = fake(&GOOD[..SHOWN]);
    assert!(!run(&mut m));
    let asked = m.said.find("word  3: ").unwrap();
    let shown = m.said.find(" 1. abandon").unwrap();
    assert!(m.said[shown..asked].contains(std::str::from_utf8(WIPE).unwrap()));
}

#[test]
fn the_end_of_the_input_ends_it_anywhere() {
    for n in 0..GOOD.len() {
        let mut m = fake(&GOOD[..n]);
        assert!(!run(&mut m), "founded after {n} answers");
        assert!(
            m.requests.iter().all(|r| r[0] == STEP_BEGIN),
            "saved after {n} answers"
        );
        assert_eq!(m.screen, "", "after {n} answers");
    }
}

#[test]
fn what_fails_is_said() {
    let failing = |change: fn(&mut Fake), requests: usize, word: &str| {
        let mut m = fake(&GOOD);
        change(&mut m);
        assert!(!run(&mut m), "{word}");
        assert_eq!(m.requests.len(), requests, "{word}");
        assert!(
            m.screen.contains(word) && m.screen.contains("Press Enter"),
            "{:?}",
            m.screen
        );
        assert!(!shows_the_phrase(&m.screen));
    };
    failing(|m| m.begin = Some(6), 1, "keys could not be made");
    failing(|m| m.begin = None, 1, "keys could not be made");
    failing(|m| m.reply.truncate(20), 1, "no recovery phrase");
    failing(|m| m.commit = Some(6), 2, "worth nothing");
    failing(|m| m.commit = None, 2, "worth nothing");
}

#[test]
fn without_random_numbers_the_first_and_the_last_word_are_asked_for() {
    let mut m = fake(&GOOD);
    m.dice.clear();
    assert!(run(&mut m), "{}", m.said);
    assert!(m.said.contains("word  1: ") && m.said.contains("word 24: "));
    // Eight draws without two places in them are none either.
    let mut m = fake(&GOOD);
    m.dice = (0..9).map(|_| vec![5, 5]).collect();
    assert!(run(&mut m), "{}", m.said);
    assert!(m.said.contains("word  1: ") && m.said.contains("word 24: "));
}

const BEFORE: &str = "The old one still works.";

#[test]
fn a_recovery_waits_until_two_words_come_back() {
    for (hasty, shown) in [
        (&[][..], 1),
        (&[Text(""), Text("")], 2),
        (&[Text(""), Long], 2),
        (&[Text(""), Text(""), Text(""), Right, Text("zoo")], 3),
    ] {
        let mut keys = hasty.to_vec();
        keys.extend_from_slice(&[Text(""), Right, Right, Text("the next reader's")]);
        // The input may end anywhere: then nobody has the phrase, and nothing stays on the screen.
        for n in 0..=keys.len() {
            let mut m = fake(&keys[..n]);
            let reply = m.reply.clone();
            let done = n >= keys.len() - 1;
            assert_eq!(
                confirmed(&mut m, BEFORE, &reply),
                Some(done),
                "{n} of {}",
                keys.len()
            );
            assert_eq!(m.keys.len(), n.saturating_sub(keys.len() - 1));
            assert_eq!((m.said.matches(BEFORE).count(), m.screen.as_str()), (1, ""));
            assert!(m.requests.is_empty() && m.hidden.is_empty());
            if n == keys.len() {
                assert_eq!(m.said.matches(" 1. abandon").count(), shown);
            }
        }
    }
}

#[test]
fn what_is_no_phrase_is_not_shown_as_one() {
    let mut m = fake(&GOOD);
    let mut reply = m.reply.clone();
    reply.pop();
    assert_eq!(confirmed(&mut m, BEFORE, &reply), None);
    assert_eq!((m.said.as_str(), m.keys.len()), ("", GOOD.len()));
}

#[test]
fn a_read_that_fails_is_no_end() {
    let mut answers = [-1, -11, 1, -1, 0].into_iter();
    let mut pauses = Vec::new();
    let mut byte = || {
        let read = |b: &mut [u8; 1]| {
            b[0] = b'x';
            answers.next().unwrap()
        };
        one_byte(read, |n| pauses.push(n))
    };
    assert_eq!((byte(), byte()), (Some(b'x'), None));
    assert_eq!(pauses, [1, 2, 1]);
}

#[test]
fn a_line() {
    let mut text = b"ab\ncde\r\nabcdef\nxy".iter().copied();
    let mut next = || text.next();
    let mut into = Secret::with_room(3);
    let mut read = || {
        let kind = match read_line(&mut next, &mut into) {
            Line::Whole => 'w',
            Line::TooLong => 'l',
            Line::End => 'e',
        };
        (kind, into.to_vec())
    };
    assert_eq!(read(), ('w', b"ab".to_vec()));
    assert_eq!(read(), ('w', b"cde".to_vec()));
    assert_eq!(read(), ('w', b"".to_vec()));
    assert_eq!(read(), ('l', b"abc".to_vec()));
    assert_eq!(read().0, 'e');
}

#[test]
fn the_table() {
    let mut reply = (PHRASE24.len() as u16).to_le_bytes().to_vec();
    reply.extend_from_slice(PHRASE24.as_bytes());
    let mut text = Secret::with_room(ROWS * (COLUMNS * (6 + BIP39_MAX_WORD_LEN) + 1));
    table(&words(&reply).unwrap(), &mut text);
    assert_eq!(
        std::str::from_utf8(&text).unwrap(),
        "   1. abandon    7. absorb    13. account   19. across\n\
         \x20  2. ability    8. abstract  14. accuse    20. act\n\
         \x20  3. able       9. absurd    15. achieve   21. action\n\
         \x20  4. about     10. abuse     16. acid      22. actor\n\
         \x20  5. above     11. access    17. acoustic  23. actress\n\
         \x20  6. absent    12. accident  18. acquire   24. actual\n"
    );
    // The widest words there are have room too.
    let wide = [&b"abstract"[..]; WORDS];
    table(&wide, {
        text.clear();
        &mut text
    });
    assert_eq!(
        text.split(|&b| b == b'\n')
            .filter(|l| l.ends_with(b"24. abstract"))
            .count(),
        1
    );
}

#[test]
fn what_is_no_phrase() {
    let reply = |s: &str, len: usize| {
        let mut v = (len as u16).to_le_bytes().to_vec();
        v.extend_from_slice(s.as_bytes());
        v
    };
    assert!(words(&reply(PHRASE24, PHRASE24.len())).is_some());
    let one_more = format!("{PHRASE24} zoo");
    let one_less = PHRASE24.rsplit_once(' ').unwrap().0;
    let gap = PHRASE24.replacen(' ', "  ", 1);
    let wide = PHRASE24.replacen("abandon", "abandoned", 1);
    for s in [&one_more[..], one_less, &gap, &wide, ""] {
        assert!(words(&reply(s, s.len())).is_none(), "{s}");
    }
    assert!(words(&reply(PHRASE24, PHRASE24.len() + 1)).is_none());
    assert!(words(&[]).is_none() && words(&[0]).is_none());
}

#[test]
fn two_places() {
    let mut seen = [[0u32; WORDS]; WORDS];
    for a in 0..=255u8 {
        for b in 0..=255u8 {
            if let Some((x, y)) = two_of(&[a, b]) {
                assert!(x < y);
                seen[x][y] += 1;
            }
        }
    }
    // Ten bytes for each place, either one first.
    for x in 0..WORDS {
        for y in x + 1..WORDS {
            assert_eq!(seen[x][y], 200, "{x} {y}");
        }
    }
    assert_eq!(two_of(&[250, 5, 255, 5, 29, 240, 0]), Some((0, 5)));
    assert_eq!(two_of(&[5; 32]), None);
}

#[test]
fn a_name_is_refused_when_corvus_would_refuse_it() {
    for a in 0..=255u8 {
        assert_eq!(name_fault(&[a]).is_none(), user_name_ok(&[a]));
        for b in 0..=255u8 {
            assert_eq!(name_fault(&[a, b]).is_none(), user_name_ok(&[a, b]));
        }
    }
    assert!(name_fault(&[b'a'; MAX_NEW_USER_LEN]).is_none());
    assert!(name_fault(&[b'a'; MAX_NEW_USER_LEN + 1])
        .unwrap()
        .contains("too long"));
    assert!(name_fault(b"system").unwrap().contains("system's own"));
}

#[test]
fn a_passphrase_is_counted_in_characters() {
    assert!(passphrase_fault("12345678".as_bytes()).is_none());
    assert!(passphrase_fault("\u{17e}lu\u{165}ou\u{10d}k\u{fd}".as_bytes()).is_none());
    assert!(passphrase_fault("\u{17e}lu\u{165}ou\u{10d}".as_bytes())
        .unwrap()
        .contains("too short"));
    assert!(passphrase_fault(b"1234567\x7f8").unwrap().contains("arrow"));
}

/// The Mac app takes a new version of the system for a good one when it reads one of them.
#[test]
fn the_app_knows_when_a_person_is_asked() {
    let app = include_str!("../../../macrunner/app/src/asks.rs");
    let app = app.split("#[cfg(test)]").next().unwrap();
    for line in [LOGIN_ASKS, FOUNDING_ASKS] {
        let words = line.strip_suffix('\n').expect("a line of its own");
        assert!(app.contains(&format!("\"{words}\"")), "{words}");
    }
}
