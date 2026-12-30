//! A field of one line in a window of its own, as a browser's address field is one: the
//! stand-in that HALCYON-INTERACTION section 11 asks for until there is a browser. Its text
//! goes to and from the session's clipboard by `own/interaction`, over the adapter a
//! program uses, and the window never waits for an answer.
//!
//! A paste is taken whole or not at all, the field says why it refused one, and no paste
//! counts as Enter. Driven by tools/interactive/ls-halcyon-field.exp. What the field holds
//! is never printed, as no program prints what came from the clipboard: the scenario
//! copies it out again.
use crate::{
    admission::{focus, leaf},
    own_tile::middle,
};
use ::alloc::{format, string::String, vec::Vec};
use core::ops::Range;
use cornucopia::Atlas;
use interaction_native::{one_line, parse_locator, Host, NotOneLine};
use libhalcyon::{interaction_client::Event as Answer, interaction_wire::Mode};
use libthyla_rs::{
    env, loom::ThylaKernel, t_close, t_open, t_poll, t_putstr, TPollFd, T_OPATH, T_POLLIN,
    T_WALK_OPEN_FROM_ROOT,
};
use tapestry::{EventRing, Surface, TapError, TEV_CLOSE, TEV_CONFIGURE, TEV_KEY};

type Result<T> = core::result::Result<T, &'static str>;

/// What the field takes, so that its text is never wider than it is.
const LIMIT: usize = 36;
const W: u32 = 420;
const H: u32 = 120;
const EOPNOTSUPP: i32 = -95;
const MS: u64 = 1_000_000;

const GROUND: u32 = 0xff20_2428;
const PAPER: u32 = 0xff30_363c;
const INK: u32 = 0xffe8_e6e0;
const ALERT: u32 = 0xffff_b454;
const NORMAL: u32 = 0xff7a_a2f7;
const VISUAL: u32 = 0xffbb_9af7;
const INSERT: u32 = 0xff9e_ce6a;

enum Ask {
    Nothing,
    Copy(String),
    Paste,
    Quit,
}

struct Field {
    text: Vec<char>,
    /// The character the caret is on; the text's length is the place behind the last one.
    at: usize,
    /// Where the selection began, in VIS.
    from: usize,
    mode: Mode,
    /// A Space that waits for the key after it.
    space: bool,
    /// The line under the field.
    note: &'static str,
    /// How often Enter was pressed on it: how often a browser would have gone somewhere.
    went: u32,
}

impl Field {
    fn selected(&self) -> Range<usize> {
        if self.mode != Mode::Visual {
            return self.at..self.at;
        }
        let (a, b) = (self.from.min(self.at), self.from.max(self.at));
        a..(b + 1).min(self.text.len())
    }

    /// Puts `text` in place of what is selected, or at the caret: all of it, or nothing
    /// and why.
    fn put(&mut self, text: &str) -> Result<()> {
        one_line(text).map_err(|why| match why {
            NotOneLine::Break => "MORE THAN ONE LINE",
            NotOneLine::Control => "A CONTROL CHARACTER",
        })?;
        let (place, n) = (self.selected(), text.chars().count());
        if self.text.len() - place.len() + n > LIMIT {
            return Err("TOO LONG FOR THIS FIELD");
        }
        self.at = place.start + n;
        self.text.splice(place, text.chars());
        if self.mode == Mode::Visual {
            self.mode = Mode::Normal;
        }
        Ok(())
    }

    /// What is selected, and without a selection the whole line.
    fn copy(&mut self) -> Ask {
        let place = match self.mode {
            Mode::Visual => self.selected(),
            _ => 0..self.text.len(),
        };
        self.mode = Mode::Normal;
        Ask::Copy(self.text[place].iter().collect())
    }

    fn key(&mut self, c: char) -> Ask {
        self.note = "";
        if core::mem::take(&mut self.space) {
            return match c {
                'y' => self.copy(),
                'p' => Ask::Paste,
                _ => Ask::Nothing,
            };
        }
        match (self.mode, c) {
            (Mode::Insert | Mode::Visual, '\x1b') => self.mode = Mode::Normal,
            (Mode::Insert, '\r' | '\n') => self.went += 1,
            (Mode::Insert, '\x08' | '\x7f') if self.at > 0 => {
                self.at -= 1;
                self.text.remove(self.at);
            }
            (Mode::Insert, '\x08' | '\x7f') => {}
            (Mode::Insert, c) => {
                self.note = self.put(c.encode_utf8(&mut [0; 4])).err().unwrap_or("")
            }
            (_, ' ') => self.space = true,
            (_, 'h') => self.at = self.at.saturating_sub(1),
            (_, 'l') => self.at = (self.at + 1).min(self.text.len()),
            (_, '0') => self.at = 0,
            (_, '$') => self.at = self.text.len().saturating_sub(1),
            (Mode::Normal, 'i') => self.mode = Mode::Insert,
            (Mode::Normal, 'v') => {
                self.from = self.at;
                self.mode = Mode::Visual;
            }
            (Mode::Normal, 'q') => return Ask::Quit,
            _ => {}
        }
        Ask::Nothing
    }

    /// What the session said to a copy or a paste, for the line under the field.
    fn answered(&mut self, answer: Answer) {
        self.note = match answer {
            Answer::Pasted { text, .. } => match core::str::from_utf8(&text) {
                Ok(text) => self.put(text).err().unwrap_or("PASTED"),
                Err(_) => "NOT TEXT",
            },
            Answer::Copied { .. } => "COPIED",
            Answer::CopyUnknown => "COPIED OR NOT",
            Answer::CopyFailed(_) => "NOT COPIED",
            Answer::PasteFailed(_) => "NOT PASTED",
            // A mode grants nothing, and the user is not owed a word about it.
            Answer::ModeRefused(_) => return,
        };
    }
}

/// One character in its cell at `(x, y)`, or as much of it as there is room for: none.
fn cell(
    to: &mut [u32],
    w: usize,
    (x, y): (usize, usize),
    font: &Atlas,
    c: char,
    (ink, ground): (u32, u32),
) {
    let (cw, ch) = (font.cell_w(), font.cell_h());
    if x + cw > w || (y + ch) * w > to.len() {
        return;
    }
    let shape = font.glyph(c).or_else(|| font.glyph('?'));
    for (i, row) in to.chunks_exact_mut(w).skip(y).take(ch).enumerate() {
        for (j, at) in row[x..x + cw].iter_mut().enumerate() {
            let a = shape.map_or(0, |s| u32::from(s[i * cw + j]));
            let mix = |by: u32| {
                let (i, g) = (ink >> by & 0xff, ground >> by & 0xff);
                (i * a + g * (255 - a)) / 255 << by
            };
            *at = 0xff00_0000 | mix(16) | mix(8) | mix(0);
        }
    }
}

/// Draws the field, and says so once it is on the screen.
fn show(f: &Field, on: &mut Surface) -> Result<()> {
    let (w, font) = (on.w as usize, Atlas::for_advance(10));
    let (cw, ch) = (font.cell_w(), font.cell_h());
    let (left, top) = (cw, ch);
    let to = on.pixels();
    to.fill(GROUND);
    let selected = f.selected();
    for i in 0..=LIMIT {
        let ground = match f.mode {
            Mode::Visual if selected.contains(&i) => VISUAL,
            Mode::Normal if i == f.at => NORMAL,
            _ => PAPER,
        };
        let ink = if ground == PAPER { INK } else { GROUND };
        let c = f.text.get(i).copied().unwrap_or(' ');
        cell(to, w, (left + i * cw, top), &font, c, (ink, ground));
    }
    if f.mode == Mode::Insert && left + f.at * cw + 2 <= w {
        for row in to.chunks_exact_mut(w).skip(top).take(ch) {
            row[left + f.at * cw..][..2].fill(INSERT);
        }
    }
    for (i, c) in f.note.chars().enumerate() {
        cell(
            to,
            w,
            (left + i * cw, top + 2 * ch),
            &font,
            c,
            (ALERT, GROUND),
        );
    }
    on.present(None).map_err(|_| "a frame")?;
    let mode = match f.mode {
        Mode::Insert => "INS",
        Mode::Visual => "VIS",
        _ => "NOR",
    };
    t_putstr(&format!(
        "field-probe: {mode} caret {} of {} went {} note \"{}\"\n",
        f.at,
        f.text.len(),
        f.went,
        f.note
    ));
    Ok(())
}

/// The session's clipboard, asked for by a program with a window of its own.
fn session() -> Result<Host<ThylaKernel>> {
    let value = env::var("HALCYON_INTERACTION").ok_or("no session")?;
    let locator = parse_locator(value.as_bytes()).ok_or("the locator's shape")?;
    // SAFETY: a path of this frame's own.
    let srv = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH) };
    if srv < 0 {
        return Err("no /srv");
    }
    let host = Host::new(ThylaKernel, srv as i32, locator.own());
    // SAFETY: the descriptor opened above; the host has read it.
    unsafe { t_close(srv) };
    host.map_err(|e| {
        if e == EOPNOTSUPP {
            "UNAVAILABLE"
        } else {
            "the private ring"
        }
    })
}

/// Sleeps until the window or the session has something, or the session is owed a call.
fn rest(ring: &EventRing, host: &Host<ThylaKernel>) -> Result<()> {
    let of = |fd| TPollFd {
        fd,
        events: T_POLLIN,
        revents: 0,
    };
    let mut fds = [of(ring.poll_fd()), of(host.poll_fd().unwrap_or(-1))];
    let n = if host.poll_fd().is_some() { 2 } else { 1 };
    let ms = match host.next_deadline() {
        Some(at) => (at.saturating_sub(host.now()).div_ceil(MS)).min(60_000) as i32,
        None => -1,
    };
    // SAFETY: `n` records of this frame's own.
    match unsafe { t_poll(fds.as_mut_ptr(), n, ms) } {
        r if r < 0 => Err("wait for something"),
        _ => Ok(()),
    }
}

fn edit() -> Result<()> {
    // Its events have to come while this program sleeps in a poll of its own.
    let ring = EventRing::connect_sqpoll().map_err(|_| "no compositor")?;
    let mut window = Surface::open_on(&ring, W, H).map_err(|_| "a window")?;
    let mut field = Field {
        text: Vec::new(),
        at: 0,
        from: 0,
        mode: Mode::Insert,
        space: false,
        note: "",
        went: 0,
    };
    show(&field, &mut window)?;
    let id = leaf(&ring, &window)?;
    focus(&ring, id)?;
    let mut host = session()?;
    let (mut reported, mut ready) = (None, false);
    loop {
        let mut stale = false;
        loop {
            let e = match window.poll_event() {
                Ok(Some(e)) => e,
                Ok(None) => break,
                Err(TapError::Closed) => return Ok(()),
                Err(_) => return Err("its events"),
            };
            match e.kind {
                TEV_CLOSE => return Ok(()),
                TEV_CONFIGURE => match window.handle_configure(&e) {
                    Ok(_) | Err(TapError::NoRoom) => stale = true,
                    Err(TapError::Busy) => {}
                    Err(_) => return Err("its size"),
                },
                TEV_KEY if e.value != 0 && e.rune != 0 => {
                    let Some(c) = char::from_u32(e.rune) else {
                        continue;
                    };
                    stale = true;
                    let now = host.now();
                    let asked = match field.key(c) {
                        Ask::Nothing => Ok(()),
                        Ask::Copy(text) => host.copy(text.into_bytes(), now),
                        Ask::Paste => host.paste(now),
                        Ask::Quit => return Ok(()),
                    };
                    if asked.is_err() {
                        field.note = "NOT NOW";
                    }
                }
                _ => {}
            }
        }
        // On the screen first, so that what the bar shows of a mode comes after it.
        if stale {
            show(&field, &mut window)?;
        }
        let (now, mut told) = (host.now(), false);
        if reported != Some(field.mode) {
            reported = Some(field.mode);
            // A label of plain text is never turned down.
            let _ = host.report_mode(field.mode, false, "Field", now);
        }
        host.pump(now);
        while let Some(answer) = host.take_event() {
            field.answered(answer);
            told = true;
        }
        if !ready && host.is_bound() {
            ready = true;
            let (x, y) = middle(&ring, id)?;
            t_putstr(&format!("field-probe: READY {x} {y}\n"));
        }
        if told {
            show(&field, &mut window)?;
        }
        // What came during a frame is in this window's own queue, and wakes no poll.
        if !stale && !told {
            rest(&ring, &host)?;
        }
    }
}

pub fn run() -> i64 {
    match edit() {
        Ok(()) => {
            t_putstr("field-probe: DONE\n");
            0
        }
        Err(why) => {
            t_putstr(&format!("field-probe: FAIL {why}\n"));
            1
        }
    }
}
