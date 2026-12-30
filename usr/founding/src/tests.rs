extern crate std;

use super::*;
use corvus::founding::{step, Step};
use std::collections::VecDeque;
use std::string::{String, ToString};
use std::vec::Vec;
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

#[test]
fn the_login_leaves_what_was_said_before_it() {
    for size in SIZES {
        let mut m = on(size, &GOOD);
        assert!(run(&mut m));
        let vt = m.glass.as_mut().unwrap();
        assert!(rows(vt).iter().all(|l| l.is_empty() || l.contains("This system is yours, ada. Log in with your passphrase.")));
        // Where the page before was, an older text stands: it goes.
        vt.feed(b"\x1b[1;1Hold\x1b[2;70Hold");
        let page = page::login(size);
        vt.feed(page.text());
        vt.feed(&page.prompt(0, Ink::Bright, "Thylacine login: "));
        vt.feed(b"ada\r\n");
        vt.feed(&page.prompt(1, Ink::Plain, "password: "));
        let left = (size.0 - page::WIDTH) / 2;
        assert_eq!((vt.cx, rows(vt)[vt.cy].trim_start()), (left + 10, "password:"));
        assert_eq!(
            picture(&rows(vt)),
            "█████▊███▊███▊███▋███▋██▋██▋██▋██▌██▌█▌█▌█▌█▌█▌█▌█▌█▍█▍█▍▌▌▌▍▍▍▎\n\
             \n\
             Thylacine login: ada\n\
             \n\
             password:\n\
             \n\
             This system is yours, ada. Log in with your passphrase.\n",
            "{size:?}"
        );
        assert!(!rows(vt).join("").contains("old"));
        // The next one finds the reason, and nothing of the one before.
        vt.feed(page::under_the_login(size, Ink::Wrong, "login incorrect\n\nlogin: an arrow key, a function key or Alt was pressed in what you typed").text());
        vt.feed(page::login(size).text());
        let now = rows(vt).join("\n");
        assert!(now.contains("login incorrect") && now.contains("login: an arrow key, a function key or Alt was pressed in what"));
        assert!(!now.contains("This system") && !now.contains("password") && band(&rows(vt)).is_some());
        vt.feed(page::under_the_login(size, Ink::Plain, "").text());
        assert!(!rows(vt).join("").contains("login") && band(&rows(vt)).is_some());
        // Whoever reads the serial line keeps the lines of the start; only a page with a secret takes them.
        let forgets = |text: &[u8]| text.windows(4).any(|w| w == b"\x1b[3J");
        assert!(!forgets(page::login(size).text()) && !forgets(page::AWAY));
        assert!(!forgets(page::under_the_login(size, Ink::Wrong, "login incorrect").text()));
        assert!(forgets(page::CLEAR) && forgets(page::recovery(size, "The words", "", 1, "").text()));
    }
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
    let ask = |answers: &[(&str, &str)]| {
        let (mut n, mut pauses) = (0, 0);
        let size = page::screen(
            |path, into| {
                let (winsize, beacon) = answers[(n / 2).min(answers.len() - 1)];
                n += 1;
                let text = if path == "/dev/winsize" { winsize } else { beacon };
                into[..text.len()].copy_from_slice(text.as_bytes());
                text.len()
            },
            |_| pauses += 1,
        );
        (size, pauses)
    };
    assert_eq!(ask(&[("winsize 128 36\n", "beacon cells\n")]), (Some((128, 36)), 0));
    for least in ["winsize 80 24\n", "winsize 79 24\n", "winsize 80 23\n", "winsize 65535 24\n"] {
        let wanted = match least { "winsize 80 24\n" => Some((80, 24)), "winsize 65535 24\n" => Some((65535, 24)), _ => None };
        assert_eq!(ask(&[(least, "beacon cells\n")]), (wanted, 0), "{least}");
    }
    // The renderer is there, its picture comes later, or never.
    let late = [("winsize 0 0\n", "beacon cells\n"), ("winsize 0 0\n", "beacon rich\n"), ("winsize 90 30\n", "beacon cells\n")];
    assert_eq!(ask(&late), (Some((90, 30)), 2));
    assert_eq!(ask(&late[..1]), (None, 250));
    for line in ["beacon none\n", "", "beac"] {
        assert_eq!(ask(&[("winsize 0 0\n", line)]), (None, 0), "{line:?}");
    }
    for no in ["", "winsize 80\n", "winsize x 24\n", "80 128 36\n", "winsize 80 70000\n"] {
        assert_eq!(ask(&[(no, "beacon none\n")]), (None, 0), "{no:?}");
    }
}

/// The recovery's pages at the login, and the word that another program has the keyboard.
#[test]
fn a_page_of_the_recovery() {
    for size in SIZES {
        let mut vt = Vt::new(size.0, size.1);
        let page = page::recovery(size, "A text.", "A hint.", 2, "The two are not the same.");
        vt.feed(page.text());
        vt.feed(&page.prompt(0, Ink::Plain, "new passphrase: "));
        let last = page.prompt(1, Ink::Plain, "the same once more: ");
        // What was typed in a place before goes with the next prompt there.
        vt.feed(&page.prompt(1, Ink::Plain, "word 13 and on: "));
        vt.feed(b"these words were typed before");
        vt.feed(&last);
        let (stood, at) = (rows(&vt), (vt.cx, vt.cy));
        vt.feed(&page::over(&last, Ink::Wrong, "Another program is reading the keyboard. Nothing is changed yet."));
        assert_eq!((vt.cx, vt.cy), at, "the answer still follows its prompt");
        let now = rows(&vt);
        let other: Vec<_> = (0..size.1).filter(|&r| now[r] != stood[r]).collect();
        assert_eq!(other, [at.1 - 1], "{size:?}");
        assert_eq!(
            picture(&now).split_once("\n\n").unwrap().1,
            "A new passphrase, by your recovery phrase\n\nA text.\nA hint.\n\nnew passphrase:\n\
             Another program is reading the keyboard. Nothing is changed yet.\nthe same once more:\n\n\
             The two are not the same.\n"
        );
    }
}
