extern crate std;

use super::*;
use corvus::founding::{step, Step};
use std::collections::VecDeque;
use std::string::{String, ToString};
use std::vec::Vec;
use page::Glass;
use std::{format, vec};
use vt::Vt;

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
    /// The screen that has pages, and how each stood when an answer was asked for.
    glass: Option<Vt>,
    pages: Vec<Vec<String>>,
    /// How it stood while corvus was asked for something.
    waits: Vec<Vec<String>>,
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
        glass: None,
        pages: vec![],
        waits: vec![],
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
        if let Some(vt) = &mut self.glass {
            // The console's line discipline ends a line at the left edge.
            vt.feed(text.replace('\n', "\r\n").as_bytes());
        }
    }

    fn screen(&mut self) -> Option<Size> {
        self.glass.as_ref().map(|vt| (vt.cols, vt.rows))
    }

    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line {
        self.say(prompt);
        let prompt = std::str::from_utf8(prompt).unwrap();
        if !shown {
            self.hidden.push(prompt.to_string());
        }
        if let Some(vt) = &self.glass {
            self.pages.push(rows(vt));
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
                if let Some((_, n)) = prompt.split_once("word ") {
                    let n: usize = n.split_once(':').unwrap().0.trim().parse().unwrap();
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
        self.waits.extend(self.glass.as_ref().map(rows));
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

fn rows(vt: &Vt) -> Vec<String> {
    vt.cells.chunks(vt.cols).map(|row| row.iter().map(|c| c.ch).collect::<String>().trim_end().to_string()).collect()
}

fn on(size: Size, keys: &[Key]) -> Fake {
    let mut m = fake(keys);
    m.glass = Some(Vt::new(size.0, size.1));
    m
}

const SIZES: [Size; 6] = [(80, 24), (81, 25), (100, 24), (128, 36), (256, 72), (80, 200)];

/// Every way through the questions that shows another page.
fn ways() -> Vec<Vec<Key>> {
    let mut ways = vec![GOOD.to_vec()];
    for bad in [Text(""), Text("a b"), Text("system"), Long, Text("aaaaaaaaaabbbbbbbbbbccccccccccddd")] {
        ways.push(with(0, &[bad, Text("ada")]));
    }
    for bad in [Text("seven77"), Text("up\u{1b}[A is no key"), Long] {
        ways.push(with(1, &[bad, Text("a pass phrase")]));
        ways.push(with(KEY, &[bad, Text("")]));
    }
    ways.push(with(KEY, &[Text("a pass phrase"), Text("")]));
    ways.push(with(KEY, &[Text("a key of its own"), Text("another"), Text("")]));
    ways.push(with(2, &[Text("another"), Text("a pass phrase"), Text("a pass phrase")]));
    ways.push(with(SHOWN, &[Text("zoo"), Text(""), Right]));
    ways.push(with(SHOWN, &[Text(""), Text(""), Right]));
    ways
}

/// The first row that has the band, and the column it begins in.
fn band(page: &[String]) -> Option<(usize, usize)> {
    page.iter().enumerate().find_map(|(row, line)| Some((row, line.chars().position(|c| c == '█' || c == '▌')?)))
}

#[test]
fn a_page_for_each_question() {
    for size in SIZES {
        for keys in ways() {
            let mut m = on(size, &keys);
            assert!(run(&mut m), "{size:?} {}", m.said);
            assert_eq!(m.requests.len(), 2);
            assert_eq!(m.pages.len(), keys.len(), "a page for each answer");
            let left = (size.0 - page::WIDTH) / 2;
            let mut first = None;
            for page in &m.pages {
                let (row, col) = band(page).expect("no band: what was over it has scrolled away");
                assert_eq!(col, left);
                for line in page.iter().filter(|l| !l.is_empty()) {
                    let begins = line.chars().take_while(|c| *c == ' ').count();
                    assert!(begins >= left && line.chars().count() <= left + page::WIDTH, "{size:?} {line:?}");
                }
                // It stands still, but over the words, whose page is the longest.
                let words = page.iter().any(|l| l.contains('╭'));
                assert!(words || *first.get_or_insert(row) == row, "{size:?} the band jumps:\n{}", page.join("\n"));
                let asks = |l: &&String| l.trim_start() == ">" || l.contains("word ") || l.contains("Press Enter when");
                assert!(page.iter().any(|l| asks(&l)), "nothing is asked for");
            }
            assert!(!m.said.contains("a pass phrase"), "what was typed unseen is shown");
            assert!([WELCOME, PASSPHRASE, ADMIN_KEY, PHRASE].iter().all(|l| !m.said.contains(l)), "a page has a line's words too");
            // Both words that are asked for stand there, each with its answer beside it.
            let two = m.pages.last().unwrap().iter().filter(|l| l.contains("word ")).count();
            assert_eq!(two, 2);
        }
    }
}

#[test]
fn the_least_screen_has_room_for_the_words_and_what_is_said_before() {
    let mut keys = vec![Text(""), Text("zoo")];
    keys.extend([Text(""), Right, Right]);
    let mut m = on((80, 24), &keys);
    let reply = m.reply.clone();
    let before = "\n  The phrase is right. The one below takes its place once you have written it\n  down. Until then nothing is changed.\n";
    assert_eq!(confirmed(&mut m, before, &reply), Some(true));
    let (first, again) = (&m.pages[0], &m.pages[2]);
    for page in [first, again] {
        assert_eq!(band(page), Some((0, 8)));
        assert!(page[23].trim_start().starts_with("Press Enter when you have written them down."));
        for (i, w) in PHRASE24.split(' ').enumerate() {
            assert!(page.iter().any(|l| l.contains(&format!("{:>2}  {w} ", i + 1))), "{w}");
        }
    }
    assert!(first[4].trim_start().starts_with("The phrase is right.") && !again.join("\n").contains("The phrase is right."));
    assert!(again[4].trim_start().starts_with("That is another word than the one you were shown."));
    // Nothing of it stays, on the screen or over it, once words are asked for.
    for page in [&m.pages[1], &m.pages[3]] {
        assert!(!page.iter().any(|l| l.contains("abandon")) && page.join("").contains("word "));
    }
    let shown = m.said.rfind("abandon").unwrap();
    assert!(m.said[shown..].contains("\x1b[3J"));
}

/// What stands on the screen, without the empty rows around it and the room on its left.
fn picture(page: &[String]) -> String {
    let (top, left) = band(page).unwrap();
    let last = page.iter().rposition(|l| !l.is_empty()).unwrap();
    page[top..=last].iter().map(|l| l.chars().skip(left).collect::<String>() + "\n").collect()
}

#[test]
fn how_the_pages_look() {
    let m = {
        let mut m = on((80, 24), &with(1, &[Text("seven77"), Text("a pass phrase")]));
        assert!(run(&mut m));
        m
    };
    assert_eq!(
        picture(&m.pages[0]),
        "█████▊███▊███▊███▋███▋██▋██▋██▋██▌██▌█▌█▌█▌█▌█▌█▌█▌█▍█▍█▍▌▌▌▍▍▍▎\n\
         \n\
         Welcome to Thylacine                                      1 of 4\n\
         \n\
         This system has no owner yet. Answer four questions and it is\n\
         yours. Nothing you type here leaves this machine.\n\
         \n\
         If you were asked before and wrote down a recovery phrase, throw\n\
         it away: you get a new one now.\n\
         \n\
         What name do you want to log in with?\n\
         Letters, digits and . _ -\n\
         \n\
         >\n"
    );
    let second = picture(&m.pages[2]);
    let (_, second) = second.split_once("Your passphrase                                           2 of 4\n").unwrap();
    assert_eq!(
        second,
        "\n\
         It locks your files: without it, or the recovery phrase that\n\
         comes later, nobody can read them, you included.\n\
         \n\
         At least 8 characters. What you type is not shown.\n\
         \n\
         >\n\
         \n\
         That is too short: it needs at least 8 characters.\n"
    );
}

/// Which stripes are lit says how far it is.
#[test]
fn the_band_fills_with_the_steps() {
    let mut m = on((128, 36), &GOOD);
    let lit = |vt: &Vt| {
        let row = vt.cells.chunks(vt.cols).find(|row| row[32].ch == '█').unwrap();
        let tan = row[32].fg;
        row[32..96].iter().filter(|c| c.fg == tan).count()
    };
    for (n, want) in [(1, 16), (2, 32), (3, 32), (4, 48), (5, 64), (6, 64), (7, 64)] {
        let mut short = on((128, 36), &GOOD[..n - 1]);
        short.keys.clear();
        short.keys.extend(&GOOD[..n - 1]);
        let mut seen = 0;
        // The page that waits for the answer n: the input ends there, and with it the page goes.
        let mut stop = Stopped { m: &mut short, at: n, seen: &mut seen, lit: &lit };
        assert!(!run(&mut stop));
        assert_eq!(seen, want, "at answer {n}");
    }
    assert!(run(&mut m));
}
struct Stopped<'a> {
    m: &'a mut Fake,
    at: usize,
    seen: &'a mut usize,
    lit: &'a dyn Fn(&Vt) -> usize,
}
impl Terminal for Stopped<'_> {
    fn say(&mut self, text: &[u8]) {
        self.m.say(text);
    }
    fn screen(&mut self) -> Option<Size> {
        self.m.screen()
    }
    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line {
        let line = self.m.ask(prompt, shown, into);
        if self.m.pages.len() == self.at {
            *self.seen = (self.lit)(self.m.glass.as_ref().unwrap());
        }
        line
    }
    fn random(&mut self, into: &mut [u8]) -> bool {
        self.m.random(into)
    }
}
impl Machine for Stopped<'_> {
    fn found(&mut self, request: &[u8], reply: &mut Secret) -> Option<u8> {
        self.m.found(request, reply)
    }
}

/// Login up to its second prompt, as `name` logs in.
fn logs_in(m: &mut Fake, glass: &Glass, name: &str) -> page::Page {
    let page = glass.login(m).expect("there is a screen");
    m.say(&page.prompt(0, Ink::Bright, "Thylacine login: "));
    m.say(name.as_bytes());
    m.say(b"\n");
    m.say(&page.prompt(1, Ink::Plain, "password: "));
    page
}
fn stands(m: &Fake) -> Vec<String> {
    rows(m.glass.as_ref().unwrap())
}
const EMPTY_LOGIN: &str = "█████▊███▊███▊███▋███▋██▋██▋██▋██▌██▌█▌█▌█▌█▌█▌█▌█▌█▍█▍█▍▌▌▌▍▍▍▎\n\nThylacine login: ada\n\npassword:\n";
const INCORRECT: &str = "login incorrect";
const BOTH: &str = "Keep both recovery phrases, the old one and the new one: one of them opens\nthe account.";
const ARROW: &str = "login: an arrow key, a function key or Alt was pressed in what you typed";

#[test]
fn the_login_leaves_what_was_said_before_it() {
    for size in SIZES {
        let mut m = on(size, &GOOD);
        assert!(run(&mut m));
        assert!(stands(&m).iter().all(|l| l.is_empty() || l.contains("This system is yours, ada. Log in with your passphrase.")));
        // Where the page before was, an older text stands: it goes.
        m.say(b"\x1b[1;1Hold\x1b[2;70Hold");
        let glass = Glass::new();
        logs_in(&mut m, &glass, "ada");
        let left = (size.0 - page::WIDTH) / 2;
        let vt = m.glass.as_ref().unwrap();
        assert_eq!((vt.cx, stands(&m)[vt.cy].trim_start()), (left + 10, "password:"));
        assert_eq!(picture(&stands(&m)), format!("{EMPTY_LOGIN}\nThis system is yours, ada. Log in with your passphrase.\n"), "{size:?}");
        assert!(!stands(&m).join("").contains("old"));
        // The next one finds the reason, and nothing of the one before.
        glass.tell(&mut m, Ink::Wrong, &[INCORRECT, ARROW]);
        logs_in(&mut m, &Glass::new(), "ada");
        let why = "\nlogin incorrect\nlogin: an arrow key, a function key or Alt was pressed in what\nyou typed\n";
        assert_eq!(picture(&stands(&m)), format!("{EMPTY_LOGIN}{why}"));
        glass.tell(&mut m, Ink::Plain, &[]);
        assert_eq!(picture(&stands(&m)), EMPTY_LOGIN);
    }
}

/// A prompt has its ink; what is typed behind it has none.
#[test]
fn an_answer_is_not_in_the_prompts_ink() {
    for (ink, of) in [(Ink::Bright, 15), (Ink::Wrong, 9)] {
        let mut m = on((80, 24), &[]);
        let page = Glass::new().login(&mut m).unwrap();
        m.say(&page.prompt(0, ink, "Thylacine login: "));
        m.say(b"ada");
        let vt = m.glass.as_ref().unwrap();
        let end = vt.cy * vt.cols + vt.cx;
        assert_eq!((vt.cells[end - 5].ch, vt.cells[end - 5].fg), (':', vt.pal.ansi[of]));
        assert_eq!((vt.cells[end - 1].ch, vt.cells[end - 1].fg), ('a', vt.pal.fg));
    }
}

/// A window that is made larger or smaller while login waits takes nothing of what login says next.
#[test]
fn what_login_says_stands_on_the_next_page_in_any_window() {
    let screens = [None, Some((80, 24)), Some((128, 36)), Some((128, 39)), Some((256, 72)), Some((80, 200))];
    for old in screens {
        for new in screens {
            let mut m = fake(&[]);
            m.glass = old.map(|(c, r)| Vt::new(c, r));
            let glass = Glass::new();
            assert_eq!(glass.login(&mut m).is_some(), old.is_some());
            m.glass = match (m.glass.take(), new) {
                (Some(mut vt), Some((c, r))) => {
                    vt.resize(c, r);
                    Some(vt)
                }
                (None, Some((c, r))) => Some(Vt::new(c, r)),
                (_, None) => None,
            };
            let before = m.said.len();
            glass.tell(&mut m, Ink::Wrong, &["recovery not finished: the new keys could not be saved."]);
            glass.keep(&mut m, Ink::Wrong, BOTH);
            if new.is_none() {
                let said = &m.said[before..];
                assert!(said.ends_with(&format!("recovery not finished: the new keys could not be saved.\n{BOTH}\n")), "{said:?}");
                // On a line nothing but the words, unless a page has to go first.
                assert_eq!(said.starts_with("recovery"), old.is_none(), "{old:?} {said:?}");
                // The page has gone: what is said next takes nothing away.
                let before = m.said.len();
                glass.tell(&mut m, Ink::Wrong, &[INCORRECT]);
                assert_eq!(m.said[before..], format!("{INCORRECT}\n"));
                continue;
            }
            logs_in(&mut m, &Glass::new(), "ada");
            assert_eq!(
                picture(&stands(&m)),
                format!("{EMPTY_LOGIN}\nrecovery not finished: the new keys could not be saved.\n\n\n\n\
                         Keep both recovery phrases, the old one and the new one: one of\nthem opens the account.\n"),
                "{old:?} -> {new:?}"
            );
            let vt = m.glass.as_ref().unwrap();
            let red = vt.cells.iter().filter(|c| c.ch != ' ' && c.fg == vt.pal.ansi[9]).count();
            let words = "recovery not finished: the new keys could not be saved.".to_string() + BOTH;
            assert_eq!(red, words.chars().filter(|c| !c.is_whitespace()).count(), "why it came to nothing is not in its colour");
        }
    }
}

/// The sentence tells the person to try two passphrases: the first refusal leaves it, and the second.
/// Each refusal takes the place of the one before, and a session takes all of it.
#[test]
fn what_is_to_be_kept_outlives_the_refusals() {
    for size in SIZES {
        let mut m = on(size, &[]);
        let glass = Glass::new();
        glass.wipe(&mut m);
        glass.tell(&mut m, Ink::Wrong, &["recovery not finished: the new keys could not be saved."]);
        glass.keep(&mut m, Ink::Wrong, BOTH);
        let kept = "Keep both recovery phrases, the old one and the new one: one of\nthem opens the account.\n";
        for (lines, why) in [
            (&[INCORRECT, ARROW][..], "login incorrect\nlogin: an arrow key, a function key or Alt was pressed in what\nyou typed\n\n"),
            (&[INCORRECT], "login incorrect\n\n\n\n"),
            (&["login: your session could not be started; the system's log says why"],
             "login: your session could not be started; the system's log says\nwhy\n\n\n"),
        ] {
            let glass = Glass::new();
            logs_in(&mut m, &glass, "ada");
            glass.answered(&mut m, b"ada");
            assert_eq!(picture(&stands(&m)), format!("{EMPTY_LOGIN}\n\n\n\n\n{kept}"), "{size:?}");
            glass.tell(&mut m, Ink::Wrong, lines);
            assert_eq!(picture(&stands(&m)), format!("{EMPTY_LOGIN}\n{why}{kept}"), "{size:?}");
        }
        // The next of its kind leaves nothing of it, and stands where it stood.
        glass.keep(&mut m, Ink::Plain, "Log in.");
        assert!(picture(&stands(&m)).ends_with("why\n\n\nLog in.\n"), "{size:?}");
        glass.clear(&mut m);
        assert!(stands(&m).iter().all(|l| l.is_empty()));
    }
}

/// A name may be as long as a line: what it wrote over the rows below does not stay under the next page.
#[test]
fn a_long_name_leaves_nothing() {
    for size in SIZES {
        for long in [page::WIDTH, page::WIDTH + 1, 300, 1000] {
            let mut m = on(size, &[]);
            let (glass, name) = (Glass::new(), "x".repeat(long));
            glass.tell(&mut m, Ink::Wrong, &[INCORRECT]);
            logs_in(&mut m, &glass, &name);
            glass.answered(&mut m, name.as_bytes());
            glass.tell(&mut m, Ink::Wrong, &[INCORRECT]);
            logs_in(&mut m, &Glass::new(), "ada");
            assert_eq!(picture(&stands(&m)), format!("{EMPTY_LOGIN}\n{INCORRECT}\n"), "{size:?} {long}");
        }
    }
}

/// An Enter alone: the name is asked for in its place again, and what stands on the page stays.
#[test]
fn the_page_stands_while_its_places_do() {
    for (now, wanted) in [(Some((128, 36)), true), (Some((128, 37)), true), (Some((200, 50)), true),
                          (Some((127, 36)), false), (Some((128, 35)), false), (None, false)] {
        let mut m = on((128, 36), &[]);
        let glass = Glass::new();
        assert!(!glass.stands(&mut m), "login has no page yet");
        logs_in(&mut m, &glass, "");
        m.glass = now.map(|(c, r)| Vt::new(c, r));
        assert_eq!(glass.stands(&mut m), wanted, "{now:?}");
    }
    let mut m = on((128, 36), &[]);
    let glass = Glass::new();
    glass.tell(&mut m, Ink::Wrong, &[INCORRECT]);
    let page = logs_in(&mut m, &glass, "");
    for _ in 0..3 {
        m.say(b"\n");
        m.say(&page.prompt(0, Ink::Bright, "Thylacine login: "));
    }
    assert!(stands(&m).join("\n").contains(INCORRECT));
}

/// Whoever reads the serial line keeps the lines of the start; what follows a phrase takes them.
#[test]
fn what_a_terminal_keeps_goes_with_a_phrase_only() {
    let forgets = |m: &Fake| m.said.contains("\x1b[3J");
    let mut m = on((128, 36), &[]);
    let glass = Glass::new();
    logs_in(&mut m, &glass, "ada");
    m.say(b"a session's words");
    glass.clear(&mut m);
    assert!(stands(&m).iter().all(|l| l.is_empty()));
    glass.tell(&mut m, Ink::Wrong, &[INCORRECT]);
    assert!(!forgets(&m));
    m.say(b"abandon");
    glass.wipe(&mut m);
    assert!(forgets(&m) && stands(&m).iter().all(|l| l.is_empty()));
    m.said.clear();
    m.say(page::recovery((128, 36), "The words", "", 1, "").text());
    assert!(forgets(&m));
    // Without a page there is nothing to take away.
    let mut m = fake(&[]);
    let glass = Glass::new();
    glass.clear(&mut m);
    glass.wipe(&mut m);
    assert_eq!(m.said, "");
}

/// A program that was ended leaves the terminal in any mode: a page looks as on a fresh one.
#[test]
fn a_page_needs_no_mode_that_a_program_left() {
    type Draws = fn(&mut Fake);
    let pages: [(&str, Draws); 4] = [
        ("the login", |m| drop(logs_in(m, &Glass::new(), "ada"))),
        ("after a session", |m| {
            let glass = Glass::new();
            glass.tell(m, Ink::Plain, &[]);
            glass.clear(m);
            m.say(b"$ ");
        }),
        ("after a phrase", |m| {
            let glass = Glass::new();
            glass.wipe(m);
            glass.tell(m, Ink::Plain, &[INCORRECT]);
        }),
        ("the phrase", |m| {
            let reply = m.reply.clone();
            assert_eq!(confirmed(m, "", &reply), Some(false));
        }),
    ];
    for (what, draw) in pages {
        let look = |modes: &str| {
            let mut m = on((80, 24), &[]);
            m.say(modes.as_bytes());
            draw(&mut m);
            let page = m.pages.first().cloned().unwrap_or_else(|| stands(&m));
            // Two rows down from the sixth: a region that ends there would scroll instead.
            m.say(b"\x1b[6;1H\n\nend");
            m.say(b"\x1b[?1$p\x1b[?6$p\x1b[?7$p\x1b[?25$p\x1b[?2026$p");
            let vt = m.glass.as_mut().unwrap();
            let cells: Vec<_> = vt.cells.iter().map(|c| (c.ch, c.fg, c.bg, c.attrs)).collect();
            (page, vt.on_alt, vt.cursor_visible, cells, String::from_utf8(core::mem::take(&mut vt.reply)).unwrap())
        };
        let fresh = look("");
        assert!(!fresh.1 && fresh.2);
        for modes in ["\x1b[5;6r", "\x1b[5;6r\x1b[?6h", "\x1b[?7l", "\x1b[?25l", "\x1b[?2026h", "\x1b[?1h", "\x1b[?1049h", "\x1b[31;7m"] {
            assert_eq!(look(modes), fresh, "{what} after {modes:?}");
        }
    }
}

/// What is typed in the last place of a page may be longer than its row: it goes with the next prompt
/// there. What stands under a place stays.
#[test]
fn a_long_answer_goes_with_the_next_prompt() {
    let long = "absurd ".repeat(18);
    for size in SIZES {
        let mut m = on(size, &[]);
        let page = page::recovery(size, "Type the words.", "Six words fit in a line.", 1, "");
        m.say(page.text());
        m.say(&page.prompt(0, Ink::Plain, "word 1 and on: "));
        let asked = stands(&m);
        m.say(long.as_bytes());
        assert!(size.0 > 200 || stands(&m).iter().filter(|l| l.contains("absurd")).count() > 1, "{size:?}: it is no long one");
        m.say(b"\n");
        m.say(&page.prompt(0, Ink::Plain, "word 1 and on: "));
        assert_eq!(stands(&m), asked, "{size:?}");
    }
    // Six of the longest words have room behind the longest prompt.
    assert!(8 + "word 24 and on: ".len() + 6 * (BIP39_MAX_WORD_LEN + 1) <= 80);
}

fn contrast(a: u32, b: u32) -> f64 {
    let light = |c: u32| {
        let part = |shift: u32| {
            let v = f64::from(c >> shift & 255) / 255.0;
            if v <= 0.03928 { v / 12.92 } else { ((v + 0.055) / 1.055).powf(2.4) }
        };
        0.2126 * part(16) + 0.7152 * part(8) + 0.0722 * part(0) + 0.05
    };
    (light(a) / light(b)).max(light(b) / light(a))
}

/// What fills the band is what stands out, on a light ground too, and the rest of it can be seen.
#[test]
fn the_band_can_be_read_on_every_theme() {
    for (i, (name, theme)) in vt::THEMES.iter().enumerate() {
        let mut m = on((80, 24), &[Text("ada")]);
        m.glass.as_mut().unwrap().set_theme(i);
        let mut seen = 0;
        let colours = |vt: &Vt| {
            let row = vt.cells.chunks(vt.cols).find(|row| row[8].ch == '█').unwrap();
            let (lit, unlit) = (contrast(row[8].fg, theme.bg), contrast(row[71].fg, theme.bg));
            assert!(lit > 1.5 * unlit && unlit > 2.0, "{name}: lit {lit:.1}, unlit {unlit:.1}");
            1
        };
        assert!(!run(&mut Stopped { m: &mut m, at: 1, seen: &mut seen, lit: &colours }));
        assert_eq!(seen, 1);
    }
}

#[test]
fn what_is_done_while_the_person_waits_has_a_page() {
    let mut m = on((80, 24), &GOOD);
    assert!(run(&mut m));
    let [making, saving] = &m.waits[..] else { panic!("{}", m.waits.len()) };
    let said = |page: &[String]| picture(page).split_once("\n\n").unwrap().1.to_string();
    assert_eq!(said(making), "Making your keys                                          3 of 4\n\nThis takes a few seconds.\n");
    assert_eq!(said(saving), "Saving                                                    4 of 4\n");
    // The two words are asked for under the title of the page that had them all.
    let two = m.pages.last().unwrap();
    assert!(said(two).starts_with("Your recovery phrase                                      4 of 4\n"), "{}", said(two));
}

/// Each piece of a page is in the colour that is meant for it.
#[test]
fn the_inks() {
    let mut m = on((80, 24), &with(1, &[Text("seven77")])[..2]);
    let mut seen = 0;
    let of = |vt: &Vt| {
        let ink = |words: &str| {
            let all: String = vt.cells.iter().map(|c| c.ch).collect();
            let at = all.find(words).map(|b| all[..b].chars().count()).unwrap_or_else(|| panic!("no {words:?}"));
            let ink = vt.cells[at].fg;
            assert!(vt.cells[at..at + words.chars().count()].iter().all(|c| c.fg == ink || c.ch == ' '), "{words}");
            ink
        };
        let p = vt.pal;
        assert_eq!(ink("Your passphrase"), p.ansi[15]);
        assert_eq!(ink("2 of 4"), p.ansi[7]);
        assert_eq!(ink("At least 8 characters."), p.fg);
        assert_eq!(ink("What you type is not shown."), p.ansi[7]);
        assert_eq!(ink("That is too short"), p.ansi[9]);
        assert_eq!(ink("> "), p.ansi[3]);
        1
    };
    // The page after the short one: the input ends at its answer.
    assert!(!run(&mut Stopped { m: &mut m, at: 3, seen: &mut seen, lit: &of }));
    assert_eq!(seen, 1);
}

#[test]
fn the_words_run_down_the_columns() {
    let mut m = on((80, 24), &GOOD);
    assert!(run(&mut m));
    let page = m.pages.iter().find(|p| p.iter().any(|l| l.contains('╭'))).unwrap();
    let row = |n: &str| page.iter().find(|l| l.contains(n)).unwrap().split_whitespace().collect::<Vec<_>>().join(" ");
    assert_eq!(row(" abandon "), "│ 1 abandon 7 absorb 13 account 19 across │");
    assert_eq!(row(" absent "), "│ 6 absent 12 accident 18 acquire 24 actual │");
}

#[test]
fn what_fails_has_a_page() {
    for (change, why) in [
        ((|m| m.begin = Some(6)) as fn(&mut Fake), "Your keys could not be made. Nothing was saved."),
        (|m| m.commit = None, "This system did not say that it was saved."),
    ] {
        let mut m = on((80, 24), &GOOD);
        change(&mut m);
        assert!(!run(&mut m));
        let page = m.pages.last().unwrap().join("\n");
        assert!(page.contains(why) && page.contains("Press Enter to go on.") && !page.contains("abandon"), "{page}");
    }
}

#[test]
fn a_page_wants_a_screen_with_room() {
    let waited = core::cell::RefCell::new(false);
    let ask = |answers: &[(&str, &str)]| {
        let pauses = core::cell::Cell::new(0);
        let size = page::screen(
            &mut waited.borrow_mut(),
            |path, into| {
                let (winsize, beacon) = answers[pauses.get().min(answers.len() - 1)];
                let text = if path == "/dev/winsize" { winsize } else { beacon };
                into[..text.len()].copy_from_slice(text.as_bytes());
                text.len()
            },
            |_| pauses.set(pauses.get() + 1),
        );
        (size, pauses.get())
    };
    assert_eq!(ask(&[("winsize 128 36\n", "beacon cells\n")]), (Some((128, 36)), 0));
    for least in ["winsize 80 24\n", "winsize 79 24\n", "winsize 80 23\n", "winsize 65535 24\n"] {
        let wanted = match least { "winsize 80 24\n" => Some((80, 24)), "winsize 65535 24\n" => Some((65535, 24)), _ => None };
        assert_eq!(ask(&[(least, "beacon cells\n")]), (wanted, 0), "{least}");
    }
    // The renderer is there, its picture comes later, or never.
    let late = [("winsize 0 0\n", "beacon cells\n"), ("winsize 0 0\n", "beacon rich\n"), ("winsize 90 30\n", "beacon cells\n")];
    assert_eq!(ask(&late), (Some((90, 30)), 2));
    // The renderer has gone, and its size is still there.
    assert_eq!(ask(&[("winsize 213 90\n", "beacon none\n")]), (None, 0));
    assert!(!*waited.borrow());
    assert_eq!(ask(&late[..1]), (None, 250));
    // One wait for nothing is enough: the next look is a look, and finds the size once it is there.
    assert!(*waited.borrow());
    assert_eq!(ask(&late[..1]), (None, 0));
    assert_eq!(ask(&late[2..]), (Some((90, 30)), 0));
    for line in ["beacon none\n", "", "beac"] {
        assert_eq!(ask(&[("winsize 0 0\n", line)]), (None, 0), "{line:?}");
    }
    for no in ["", "winsize 80\n", "winsize x 24\n", "80 128 36\n", "winsize 80 70000\n"] {
        assert_eq!(ask(&[(no, "beacon cells\n")]), (None, 0), "{no:?}");
    }
}

/// The recovery's pages at the login, and what is said while another program has the keyboard.
#[test]
fn a_page_of_the_recovery() {
    const TAKEN: &str = "\n  Another program is reading the keyboard. Nothing is changed yet: you can\n  \
                         switch the machine off, and the recovery phrase that you had still works.\n";
    const ROW: &str = "Another program has the keyboard. Switching off changes nothing.";
    let taken = "Another program is reading the keyboard. Nothing is changed yet:\nyou can switch the machine off, and \
                 the recovery phrase that you\nhad still works.\n";
    for size in SIZES {
        let mut vt = Vt::new(size.0, size.1);
        let page = page::recovery(size, "A text.", "A hint.", 2, "The two are not the same.");
        vt.feed(page.text());
        vt.feed(&page.prompt(0, Ink::Plain, "new passphrase: "));
        // What was typed in a place before goes with the next prompt there.
        vt.feed(&page.prompt(1, Ink::Plain, "word 13 and on: "));
        vt.feed(b"these words were typed before");
        let last = page.prompt(1, Ink::Plain, "the same once more: ");
        vt.feed(&last);
        vt.feed(b"abc");
        let at = (vt.cx, vt.cy);
        vt.feed(&page::meanwhile(&last, size, Ink::Wrong, TAKEN, ROW));
        assert_eq!((vt.cx, vt.cy), at, "the answer goes on where it was");
        let text = picture(&rows(&vt));
        let (page, under) = text.split_once("The two are not the same.\n").unwrap();
        assert_eq!(
            page.split_once("\n\n").unwrap().1,
            "A new passphrase, by your recovery phrase\n\nA text.\nA hint.\n\nnew passphrase:\n\nthe same once more: abc\n\n"
        );
        assert_eq!(under.trim_start_matches('\n'), taken, "{size:?}");
        // The first place of the two: the second one is free.
        let first = page::recovery(size, "A text.", "", 2, "");
        vt.feed(first.text());
        vt.feed(&page::meanwhile(&first.prompt(0, Ink::Plain, "word  3: "), size, Ink::Wrong, TAKEN, ROW));
        let place = first.prompt(1, Ink::Plain, "");
        vt.feed(place.split_inclusive(|&b| b == b'H').next().unwrap());
        assert!(rows(&vt)[vt.cy].is_empty(), "it stands in the second place:\n{}", picture(&rows(&vt)));
        vt.feed(&first.prompt(1, Ink::Plain, "word  9: "));
        assert!(picture(&rows(&vt)).ends_with("word  9:\n"), "{}", picture(&rows(&vt)));
    }
    // With the words on the least screen there is no room under them: one row over the prompt.
    let mut m = on((80, 24), &[]);
    let reply = m.reply.clone();
    let mut seen = 0;
    let of = |vt: &Vt| {
        let cells = vt.cells.clone();
        let mut vt = Vt::new(80, 24);
        vt.cells = cells;
        vt.feed(&page::meanwhile(b"\x1b[24;9H\x1b[Jx", (80, 24), Ink::Wrong, TAKEN, ROW));
        let now = rows(&vt);
        assert!(now[22].trim_start() == ROW && now[23].contains("Press Enter when you have written them down."));
        assert!(now[21].contains('╰'), "{}", now.join("\n"));
        1
    };
    let before = "The phrase is right. The one below takes its place once you have written it down. Until then nothing is changed.";
    let mut stop = Stopped { m: &mut m, at: 1, seen: &mut seen, lit: &of };
    assert_eq!(confirmed(&mut stop, before, &reply), Some(false));
    assert_eq!(seen, 1);
}
