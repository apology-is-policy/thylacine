//! What /bin/founding asks and says (docs/FIRST-START.md section 4), and how login shows the phrase
//! that a recovery gives. The console and corvus are behind traits, so it all runs on a host too.
//! A screen with room for it has a page for each question (page.rs); on a line they run down.
#![no_std]

extern crate alloc;

use alloc::format;

use corvus::founding::{user_name_ok, MAX_NEW_USER_LEN, STEP_BEGIN, STEP_COMMIT};
pub use corvus::recover;
pub use corvus::secret::Secret;
use corvus::MAX_PASS_LEN;
use page::{Ink, Page, Size, QUESTION, STEPS};

pub mod page;

use corvus_crypto::{wipe, BIP39_MAX_WORD_LEN, RECOVERY_PHRASE_MAX, RECOVERY_WORD_COUNT as WORDS};

/// What login and /bin/founding write to the log when the person can answer them: the system has started. The
/// Mac app reads it there (macrunner/app/src/record.rs), and takes a new version of the system for a good one.
pub const LOGIN_ASKS: &str = "login: asks for a name\n";
pub const FOUNDING_ASKS: &str = "founding: asks for an owner\n";

pub const STATUS_OK: u8 = 0;
const PASS_MIN: usize = 8;
const COLUMNS: usize = 4;
const ROWS: usize = WORDS / COLUMNS;

const WIPE: &[u8] = b"\x1b[H\x1b[2J\x1b[3J";

const WELCOME: &str = "
  Welcome to Thylacine.

  This system has no owner yet. Answer a few questions and it is yours. Nothing
  you type here leaves this machine.

  If you were asked before and wrote down a recovery phrase, throw it away: you
  get a new one now.

  First a name to log in with: letters, digits and . _ -

";

const WELCOME_PAGE: &[Said] = &[
    (
        Ink::Plain,
        "This system has no owner yet. Answer four questions and it is yours. \
         Nothing you type here leaves this machine.\n\n",
    ),
    (
        Ink::Quiet,
        "If you were asked before and wrote down a recovery phrase, throw it away: \
         you get a new one now.\n\n",
    ),
    (Ink::Plain, "What name do you want to log in with?\n"),
    (Ink::Quiet, "Letters, digits and . _ -\n\n"),
];

const PASSPHRASE: &str = "
  Now a passphrase, at least 8 characters long. It locks your files: without it,
  or the recovery phrase that comes next, nobody can read them, you included.

";

const PASSPHRASE_PAGE: &[Said] = &[
    (
        Ink::Plain,
        "It locks your files: without it, or the recovery phrase that comes later, \
         nobody can read them, you included.\n\nAt least 8 characters.",
    ),
    (Ink::Quiet, UNSEEN),
];

const ADMIN_KEY: &str = "
  A second key, if you want one. With it you can act on the whole system from a
  shell: change files that are not yours, end any program, switch the machine
  off. The command for that is `imperium`. It asks for this key after you press
  Ctrl-Alt-F10. Do not type the key without pressing those first: a program can
  draw the same question, and only the system answers those keys.

  Press Enter to go without one. This version of the system can neither add the
  key later nor change it.

";

const ADMIN_KEY_PAGE: &[Said] = &[
    (
        Ink::Plain,
        "With it you can act on the whole system from a shell: change files that are \
         not yours, end any program, switch the machine off. The command for that is \
         `imperium`. It asks for this key after you press Ctrl-Alt-F10. Do not type \
         the key without pressing those first: a program can draw the same question, \
         and only the system answers those keys.\n\n",
    ),
    (
        Ink::Quiet,
        "This version of the system can neither add the key later nor change it.\n\n",
    ),
    (Ink::Plain, "Press Enter to go without one."),
    (Ink::Quiet, UNSEEN),
];

const AGAIN_PAGE: &[Said] = &[
    (Ink::Plain, "The same once more, to see that it is what you meant.\n"),
    (Ink::Quiet, UNSEEN),
];

const UNSEEN: &str = "What you type is not shown.\n\n";

const PHRASE: &str = "
  Your recovery phrase. If you forget the passphrase, these 24 words are the
  only way back to your files. Write them down on paper, with their numbers, and
  keep them safe. They are shown only now and are kept nowhere.

";

const PHRASE_PAGE: &str = "If you forget the passphrase, these 24 words are the only way back to \
    your files. Write them down on paper, with their numbers, and keep them safe. They are shown \
    only now and are kept nowhere.\n\n";

const THE_PHRASE: &str = "Your recovery phrase";
const WRITTEN: &str = "Press Enter when you have written them down. ";
const TWO_WORDS: &str = "Two of the words, to see that they are written down.";
const ALL_AGAIN: &str = "An empty line shows them all again.";
const HERE_AGAIN: &str = "Here they are again.";
const ANOTHER_WORD: &str =
    "That is another word than the one you were shown. Here they are again.";

const NOT_SAVED: &str = "
  This system did not say that it was saved. If the questions come again, the
  phrase you wrote down is worth nothing.
";

/// A piece of a page's text and how it is written.
type Said = (Ink, &'static str);

/// Something that is asked for: what a line says of it, once, and what stands before each answer
/// there; and its page. Neither the prompt nor the page of one that is not `shown` shows the answer.
struct Question {
    line: &'static str,
    prompt: &'static str,
    step: usize,
    title: &'static str,
    page: &'static [Said],
    shown: bool,
}

const NAME: Question = Question {
    line: WELCOME,
    prompt: "name: ",
    step: 1,
    title: "Welcome to Thylacine",
    page: WELCOME_PAGE,
    shown: true,
};
const PASS: Question = Question {
    line: PASSPHRASE,
    prompt: "passphrase (not shown): ",
    step: 2,
    title: "Your passphrase",
    page: PASSPHRASE_PAGE,
    shown: false,
};
const KEY: Question = Question {
    line: ADMIN_KEY,
    prompt: "second key (not shown), or Enter for none: ",
    step: 3,
    title: "A second key, if you want one",
    page: ADMIN_KEY_PAGE,
    shown: false,
};
/// Before an answer on a page.
const MARK: &str = "> ";

pub enum Line {
    Whole,
    TooLong,
    /// Nothing more can be read.
    End,
}

pub trait Terminal {
    fn say(&mut self, text: &[u8]);
    /// How large the screen is on which a page is shown. None: the text runs down a line.
    fn screen(&mut self) -> Option<Size>;
    /// Say `prompt` and read one line in place of what is in `into`. When it is not to be
    /// `shown`, that holds from before the prompt.
    fn ask(&mut self, prompt: &[u8], shown: bool, into: &mut Secret) -> Line;
    /// False: there is nothing random to be had.
    fn random(&mut self, into: &mut [u8]) -> bool;
}

pub trait Machine: Terminal {
    /// One request of FOUND: the status and, in `reply`, what came with it. None: no answer.
    fn found(&mut self, request: &[u8], reply: &mut Secret) -> Option<u8>;
}

/// One line in place of what is in `into`, a byte at a time: what follows it is the next reader's.
pub fn read_line(mut next: impl FnMut() -> Option<u8>, into: &mut Secret) -> Line {
    into.clear();
    let mut whole = true;
    loop {
        match next() {
            None => return Line::End,
            Some(b'\n' | b'\r') => return if whole { Line::Whole } else { Line::TooLong },
            Some(byte) => whole &= into.push(&[byte]),
        }
    }
}

/// One byte from a `read` that says how many it gave. None of them is the end of the input. Fewer is
/// no end: on the console it says that another program is reading, so there is a `pause` and another
/// try. The pause is told how many there have been in a row.
pub fn one_byte(
    mut read: impl FnMut(&mut [u8; 1]) -> i64,
    mut pause: impl FnMut(u32),
) -> Option<u8> {
    let mut byte = [0];
    let mut refused = 0u32;
    loop {
        match read(&mut byte) {
            0 => return None,
            1.. => return Some(byte[0]),
            _ => {
                refused = refused.saturating_add(1);
                pause(refused);
            }
        }
    }
}

enum Stop {
    End,
    Failed(&'static str),
}

/// Ask for an owner and make the system theirs. False: it has none yet, as far as is known.
pub fn run(m: &mut impl Machine) -> bool {
    let stop = match converse(m) {
        Ok(name) => {
            m.say(WIPE);
            let name = core::str::from_utf8(&name).unwrap_or("");
            if let Some(size) = m.screen() {
                // The login's page leaves it there.
                let text = format!("This system is yours, {name}. Log in with your passphrase.");
                m.say(page::under_the_login(size, Ink::Plain, &[&text]).text());
            } else {
                m.say(b"\n  This system is yours, ");
                m.say(name.as_bytes());
                m.say(b". Log in with your passphrase.\n");
            }
            return true;
        }
        Err(stop) => stop,
    };
    m.say(WIPE);
    if let Stop::Failed(why) = stop {
        let mut enter = Secret::with_room(MAX_PASS_LEN);
        if let Some(size) = m.screen() {
            let page = Page::new(size, QUESTION, |page| {
                page.band(0);
                page.retell(Ink::Wrong, why);
                page.gap();
                page.place();
            });
            m.say(page.text());
            m.ask(&page.prompt(0, Ink::Plain, "Press Enter to go on. "), true, &mut enter);
        } else {
            m.say(why.as_bytes());
            m.ask(b"\nPress Enter to go on. ", true, &mut enter);
        }
    }
    false
}

/// What is done while the person waits.
fn meanwhile(m: &mut impl Machine, step: usize, title: &str, more: &str, line: &str) {
    match m.screen() {
        Some(size) => {
            let page = Page::new(size, QUESTION, |page| {
                page.head(title, Some(step));
                page.say(Ink::Plain, more);
            });
            m.say(page.text());
        }
        None => m.say(line.as_bytes()),
    }
}

fn converse(m: &mut impl Machine) -> Result<Secret, Stop> {
    m.say(WIPE);
    let mut name = Secret::with_room(MAX_PASS_LEN);
    begin(m, &NAME);
    until_right(m, &NAME, &mut name, name_fault)?;

    let mut pass = Secret::with_room(MAX_PASS_LEN);
    begin(m, &PASS);
    typed_twice(m, &PASS, &mut pass, passphrase_fault)?;

    let mut key = Secret::with_room(MAX_PASS_LEN);
    begin(m, &KEY);
    typed_twice(m, &KEY, &mut key, |k| admin_key_fault(k, &pass))?;

    meanwhile(
        m,
        KEY.step,
        "Making your keys",
        "This takes a few seconds.",
        "\nMaking your keys. This takes a few seconds.\n",
    );
    let mut request = Secret::with_room(2 + MAX_NEW_USER_LEN + 2 * (2 + MAX_PASS_LEN));
    let whole = request.push(&[STEP_BEGIN, name.len() as u8])
        && request.push(&name)
        && [&pass, &key]
            .iter()
            .all(|s| request.push(&(s.len() as u16).to_le_bytes()) && request.push(s));
    drop((pass, key));
    let mut reply = Secret::with_room(2 + RECOVERY_PHRASE_MAX);
    if !whole || m.found(&request, &mut reply) != Some(STATUS_OK) {
        return Err(Stop::Failed(
            "\n  Your keys could not be made. Nothing was saved.\n",
        ));
    }
    drop(request);
    let words = words(&reply).ok_or(Stop::Failed(
        "\n  There is no recovery phrase. Nothing was saved.\n",
    ))?;
    written_down(m, "", &words, Some(STEPS))?;

    meanwhile(m, STEPS, "Saving", "", "\nSaving.\n");
    let mut owner = Secret::with_room(8);
    match m.found(&[STEP_COMMIT], &mut owner) {
        Some(STATUS_OK) => Ok(name),
        _ => Err(Stop::Failed(NOT_SAVED)),
    }
}

/// What a line says of a question before it is asked; a page says it with each try.
fn begin(m: &mut impl Machine, q: &Question) {
    if m.screen().is_none() {
        m.say(q.line.as_bytes());
    }
}

/// Ask for something that is not shown until it comes twice in a row. An empty line, where `fault`
/// takes one, is asked for once.
fn typed_twice(
    m: &mut impl Machine,
    q: &Question,
    into: &mut Secret,
    fault: impl Fn(&[u8]) -> Option<&'static str>,
) -> Result<(), Stop> {
    let mut again = Secret::with_room(MAX_PASS_LEN);
    let once_more = Question {
        prompt: "the same once more: ",
        page: AGAIN_PAGE,
        ..*q
    };
    let mut wrong = "";
    loop {
        asked(m, q, wrong, into, &fault)?;
        if into.is_empty() {
            return Ok(());
        }
        until_right(m, &once_more, &mut again, |_| None)?;
        if **into == *again {
            return Ok(());
        }
        wrong = "The two are not the same.";
    }
}

fn until_right(
    m: &mut impl Machine,
    q: &Question,
    into: &mut Secret,
    fault: impl Fn(&[u8]) -> Option<&'static str>,
) -> Result<(), Stop> {
    asked(m, q, "", into, fault)
}

/// Ask, with what was `wrong` before, until there is no fault in the answer.
fn asked(
    m: &mut impl Machine,
    q: &Question,
    mut wrong: &'static str,
    into: &mut Secret,
    fault: impl Fn(&[u8]) -> Option<&'static str>,
) -> Result<(), Stop> {
    loop {
        let line = if let Some(size) = m.screen() {
            let page = Page::new(size, QUESTION, |page| {
                page.head(q.title, Some(q.step));
                for (ink, text) in q.page {
                    page.say(*ink, text);
                }
                page.place();
                page.wrong(wrong);
            });
            m.say(page.text());
            m.ask(&page.prompt(0, Ink::Stripe, MARK), q.shown, into)
        } else {
            if !wrong.is_empty() {
                m.say(wrong.as_bytes());
                m.say(b"\n");
            }
            let line = m.ask(q.prompt.as_bytes(), q.shown, into);
            if !q.shown {
                m.say(b"\n");
            }
            line
        };
        wrong = match line {
            Line::Whole => match fault(into) {
                None => return Ok(()),
                Some(why) => why,
            },
            Line::TooLong => "That is too long.",
            Line::End => return Err(Stop::End),
        };
    }
}

/// Show, after `before`, the phrase that a recovery is about to save, until two of its words come back
/// right, and wipe it. False: the input ended first, so nobody has it, and a `Terminal` must not say
/// so of a read that failed. None, with nothing shown: `reply` is not a length and 24 words.
pub fn confirmed(t: &mut impl Terminal, before: &str, reply: &[u8]) -> Option<bool> {
    let words = words(reply)?;
    let done = written_down(t, before, &words, None).is_ok();
    t.say(WIPE);
    Some(done)
}

/// Show the phrase until two of its words, drawn anew each time, come back right.
fn written_down(
    m: &mut impl Terminal,
    before: &str,
    words: &[&[u8]; WORDS],
    step: Option<usize>,
) -> Result<(), Stop> {
    let mut typed = Secret::with_room(MAX_PASS_LEN);
    let mut text = Secret::with_room(ROWS * (COLUMNS * (6 + BIP39_MAX_WORD_LEN) + 1));
    table(words, &mut text);
    m.say(WIPE);
    let mut before = before;
    loop {
        let line = if let Some(size) = m.screen() {
            let page = Page::new(size, QUESTION, |page| {
                page.head(THE_PHRASE, step);
                if !before.is_empty() {
                    let wrong = before == ANOTHER_WORD;
                    page.retell(if wrong { Ink::Wrong } else { Ink::Bright }, before);
                    page.gap();
                }
                page.say(Ink::Plain, PHRASE_PAGE);
                page.words(words);
                page.gap();
                page.place();
            });
            m.say(page.text());
            m.ask(&page.prompt(0, Ink::Plain, WRITTEN), true, &mut typed)
        } else {
            m.say(before.as_bytes());
            m.say(PHRASE.as_bytes());
            m.say(&text);
            m.say(b"\n");
            m.ask(WRITTEN.as_bytes(), true, &mut typed)
        };
        if let Line::End = line {
            return Err(Stop::End);
        }
        m.say(WIPE);
        let two = two_numbers(m);
        if both_known(m, two, words, step, &mut typed)? {
            return Ok(());
        }
        m.say(WIPE);
        before = match (m.screen(), typed.is_empty()) {
            (Some(_), true) => HERE_AGAIN,
            (Some(_), false) => ANOTHER_WORD,
            (None, true) => "\n  Here they are again.\n",
            (None, false) => "\n  That is another word than the one you were shown. Here they are again.\n",
        };
    }
}

fn both_known(
    m: &mut impl Terminal,
    (a, b): (usize, usize),
    words: &[&[u8]; WORDS],
    step: Option<usize>,
    typed: &mut Secret,
) -> Result<bool, Stop> {
    let page = m.screen().map(|size| {
        Page::new(size, QUESTION, |page| {
            page.head(THE_PHRASE, step);
            page.retell(Ink::Plain, TWO_WORDS);
            page.retell(Ink::Quiet, ALL_AGAIN);
            page.gap();
            page.place();
            page.gap();
            page.place();
        })
    });
    match &page {
        Some(page) => m.say(page.text()),
        None => {
            for line in ["\n  ", TWO_WORDS, "\n  ", ALL_AGAIN, "\n\n"] {
                m.say(line.as_bytes());
            }
        }
    }
    for (place, i) in [a, b].into_iter().enumerate() {
        let asked = format!("word {:>2}: ", i + 1);
        let line = match &page {
            Some(page) => m.ask(&page.prompt(place, Ink::Plain, &asked), true, typed),
            None => m.ask(asked.as_bytes(), true, typed),
        };
        let known = match line {
            Line::Whole => typed.trim_ascii().eq_ignore_ascii_case(words[i]),
            Line::TooLong => false,
            Line::End => return Err(Stop::End),
        };
        if !known {
            return Ok(false);
        }
    }
    Ok(true)
}

fn two_numbers(m: &mut impl Terminal) -> (usize, usize) {
    let mut drawn = [0u8; 32];
    for _ in 0..8 {
        if !m.random(&mut drawn) {
            break;
        }
        if let Some(two) = two_of(&drawn) {
            return two;
        }
    }
    // Which words are asked for is no secret.
    (0, WORDS - 1)
}

/// Why a name will not do. It agrees with corvus's own rule.
fn name_fault(name: &[u8]) -> Option<&'static str> {
    if user_name_ok(name) {
        None
    } else if name.is_empty() {
        Some("A name is needed.")
    } else if name.len() > MAX_NEW_USER_LEN {
        Some("That is too long: a name has at most 24 characters.")
    } else if name
        .iter()
        .all(|b| b.is_ascii_alphanumeric() || b"._-".contains(b))
    {
        Some("That name is the system's own. Take another.")
    } else {
        Some("A name holds letters, digits and . _ - only, no blanks and no accents.")
    }
}

/// Why a passphrase will not do.
fn passphrase_fault(pass: &[u8]) -> Option<&'static str> {
    if pass.iter().any(|b| b.is_ascii_control()) {
        Some("A key that types no character was among them, such as an arrow. Once more.")
    } else if pass.iter().filter(|&&b| b & 0xc0 != 0x80).count() < PASS_MIN {
        Some("That is too short: it needs at least 8 characters.")
    } else {
        None
    }
}

/// Why a key for `imperium` will not do. None at all will. The passphrase will not: whoever has seen
/// it typed at a login would have both.
fn admin_key_fault(key: &[u8], pass: &[u8]) -> Option<&'static str> {
    if key.is_empty() {
        None
    } else if key == pass {
        Some("That is your passphrase. The second key has to be another one.")
    } else {
        passphrase_fault(key)
    }
}

/// The words of an answer that is a phrase with its length; None unless it is whole.
fn words(reply: &[u8]) -> Option<[&[u8]; WORDS]> {
    let (len, phrase) = reply.split_first_chunk::<2>()?;
    if u16::from_le_bytes(*len) as usize != phrase.len() {
        return None;
    }
    let mut out = [&phrase[..0]; WORDS];
    let mut n = 0;
    for word in phrase.split(|&b| b == b' ') {
        if word.is_empty() || word.len() > BIP39_MAX_WORD_LEN {
            return None;
        }
        *out.get_mut(n)? = word;
        n += 1;
    }
    (n == WORDS).then_some(out)
}

/// The words with their numbers, which run down the columns.
fn table(words: &[&[u8]; WORDS], out: &mut Secret) {
    for row in 0..ROWS {
        for column in 0..COLUMNS {
            let i = column * ROWS + row;
            let n = i as u8 + 1;
            let tens = if n >= 10 { b'0' + n / 10 } else { b' ' };
            let mut cell = [b' '; 6 + BIP39_MAX_WORD_LEN];
            cell[2..5].copy_from_slice(&[tens, b'0' + n % 10, b'.']);
            let end = 6 + words[i].len();
            cell[6..end].copy_from_slice(words[i]);
            out.push(if column + 1 < COLUMNS {
                &cell
            } else {
                &cell[..end]
            });
            wipe(&mut cell);
        }
        out.push(b"\n");
    }
}

/// Two different places in the phrase, the lower first, each pair as likely as any other. None
/// when the bytes do not hold two.
fn two_of(random: &[u8]) -> Option<(usize, usize)> {
    // 240 is the largest multiple of 24 that a byte holds.
    let mut places = random
        .iter()
        .filter(|&&b| b < 240)
        .map(|&b| b as usize % WORDS);
    let a = places.next()?;
    let b = places.find(|&b| b != a)?;
    Some((a.min(b), a.max(b)))
}

#[cfg(test)]
mod tests;
