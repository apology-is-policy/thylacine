//! What /bin/founding asks and says (docs/FIRST-START.md section 4), and how login shows the phrase
//! that a recovery gives. The console and corvus are behind traits, so it all runs on a host too.
#![no_std]

extern crate alloc;

use corvus::founding::{user_name_ok, MAX_NEW_USER_LEN, STEP_BEGIN, STEP_COMMIT};
pub use corvus::recover;
pub use corvus::secret::Secret;
use corvus::MAX_PASS_LEN;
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

const PASSPHRASE: &str = "
  Now a passphrase, at least 8 characters long. It locks your files: without it,
  or the recovery phrase that comes next, nobody can read them, you included.

";

const ADMIN_KEY: &str = "
  A second key, if you want one. With it you can act on the whole system from a
  shell: change files that are not yours, end any program, switch the machine
  off. The command for that is `imperium`. It asks for this key after you press
  Ctrl-Alt-F10. Do not type the key without pressing those first: a program can
  draw the same question, and only the system answers those keys.

  Press Enter to go without one. This version of the system can neither add the
  key later nor change it.

";

const PHRASE: &str = "
  Your recovery phrase. If you forget the passphrase, these 24 words are the
  only way back to your files. Write them down on paper, with their numbers, and
  keep them safe. They are shown only now and are kept nowhere.

";

const NOT_SAVED: &str = "
  This system did not say that it was saved. If the questions come again, the
  phrase you wrote down is worth nothing.
";

pub enum Line {
    Whole,
    TooLong,
    /// Nothing more can be read.
    End,
}

pub trait Terminal {
    fn say(&mut self, text: &[u8]);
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
            m.say(b"\n  This system is yours, ");
            m.say(&name);
            m.say(b". Log in with your passphrase.\n");
            return true;
        }
        Err(stop) => stop,
    };
    m.say(WIPE);
    if let Stop::Failed(why) = stop {
        m.say(why.as_bytes());
        m.ask(
            b"\nPress Enter to go on. ",
            true,
            &mut Secret::with_room(MAX_PASS_LEN),
        );
    }
    false
}

fn converse(m: &mut impl Machine) -> Result<Secret, Stop> {
    m.say(WIPE);
    m.say(WELCOME.as_bytes());
    let mut name = Secret::with_room(MAX_PASS_LEN);
    until_right(m, b"name: ", true, &mut name, name_fault)?;

    m.say(PASSPHRASE.as_bytes());
    let mut pass = Secret::with_room(MAX_PASS_LEN);
    typed_twice(
        m,
        b"passphrase (not shown): ",
        &mut pass,
        passphrase_fault,
    )?;

    m.say(ADMIN_KEY.as_bytes());
    let mut key = Secret::with_room(MAX_PASS_LEN);
    typed_twice(
        m,
        b"second key (not shown), or Enter for none: ",
        &mut key,
        |k| admin_key_fault(k, &pass),
    )?;

    m.say(b"\nMaking your keys. This takes a few seconds.\n");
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
    written_down(m, "", &words)?;

    m.say(b"\nSaving.\n");
    let mut owner = Secret::with_room(8);
    match m.found(&[STEP_COMMIT], &mut owner) {
        Some(STATUS_OK) => Ok(name),
        _ => Err(Stop::Failed(NOT_SAVED)),
    }
}

/// Ask for something that is not shown until it comes twice in a row. An empty line, where `fault`
/// takes one, is asked for once.
fn typed_twice(
    m: &mut impl Machine,
    prompt: &[u8],
    into: &mut Secret,
    fault: impl Fn(&[u8]) -> Option<&'static str>,
) -> Result<(), Stop> {
    let mut again = Secret::with_room(MAX_PASS_LEN);
    loop {
        until_right(m, prompt, false, into, &fault)?;
        if into.is_empty() {
            return Ok(());
        }
        until_right(m, b"the same once more: ", false, &mut again, |_| None)?;
        if **into == *again {
            return Ok(());
        }
        m.say(b"The two are not the same.\n");
    }
}

fn until_right(
    m: &mut impl Machine,
    prompt: &[u8],
    shown: bool,
    into: &mut Secret,
    fault: impl Fn(&[u8]) -> Option<&'static str>,
) -> Result<(), Stop> {
    loop {
        let line = m.ask(prompt, shown, into);
        if !shown {
            m.say(b"\n");
        }
        let why = match line {
            Line::Whole => fault(into),
            Line::TooLong => Some("That is too long."),
            Line::End => return Err(Stop::End),
        };
        match why {
            None => return Ok(()),
            Some(why) => {
                m.say(why.as_bytes());
                m.say(b"\n");
            }
        }
    }
}

/// Show, after `before`, the phrase that a recovery is about to save, until two of its words come back
/// right, and wipe it. False: the input ended first, so nobody has it, and a `Terminal` must not say
/// so of a read that failed. None, with nothing shown: `reply` is not a length and 24 words.
pub fn confirmed(t: &mut impl Terminal, before: &str, reply: &[u8]) -> Option<bool> {
    let words = words(reply)?;
    let done = written_down(t, before, &words).is_ok();
    t.say(WIPE);
    Some(done)
}

/// Show the phrase until two of its words, drawn anew each time, come back right.
fn written_down(m: &mut impl Terminal, before: &str, words: &[&[u8]; WORDS]) -> Result<(), Stop> {
    let mut typed = Secret::with_room(MAX_PASS_LEN);
    let mut text = Secret::with_room(ROWS * (COLUMNS * (6 + BIP39_MAX_WORD_LEN) + 1));
    table(words, &mut text);
    m.say(WIPE);
    m.say(before.as_bytes());
    loop {
        m.say(PHRASE.as_bytes());
        m.say(&text);
        if let Line::End = m.ask(
            b"\nPress Enter when you have written them down. ",
            true,
            &mut typed,
        ) {
            return Err(Stop::End);
        }
        m.say(WIPE);
        m.say(b"\n  Two of the words, to see that they are written down.\n");
        m.say(b"  An empty line shows them all again.\n\n");
        let (a, b) = two_numbers(m);
        if word_known(m, a, words[a], &mut typed)? && word_known(m, b, words[b], &mut typed)? {
            return Ok(());
        }
        m.say(WIPE);
        if typed.is_empty() {
            m.say(b"\n  Here they are again.\n");
        } else {
            m.say(b"\n  That is another word than the one you were shown. Here they are again.\n");
        }
    }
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

fn word_known(
    m: &mut impl Terminal,
    i: usize,
    word: &[u8],
    typed: &mut Secret,
) -> Result<bool, Stop> {
    let n = i as u8 + 1;
    let mut prompt = *b"word   : ";
    if n >= 10 {
        prompt[5] = b'0' + n / 10;
    }
    prompt[6] = b'0' + n % 10;
    match m.ask(&prompt, true, typed) {
        Line::Whole => Ok(typed.trim_ascii().eq_ignore_ascii_case(word)),
        Line::TooLong => Ok(false),
        Line::End => Err(Stop::End),
    }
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
