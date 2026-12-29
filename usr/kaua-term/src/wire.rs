//! The seam wire codec (KT-1.4): the ordered record stream serialized for the
//! halcyond-owned per-tile Loom ring. Transport-agnostic byte framing so it
//! rides any byte channel (the Loom ring's registered buffer, a pipe, a 9P
//! read); the frame is `[tag:u8][len:u32 LE][payload:len]`.
//!
//! The DECODE side is a trust boundary: halcyond ingests this stream from the
//! kaua-term, which is the crash-isolated HOSTILE-INPUT parser process, so the
//! decoder must be bounds-safe on any byte sequence (the "bounds-check like the
//! 9P wire" the seam requires). Every read is checked against the buffer; a
//! frame longer than MAX_FRAME, or a payload that under-runs its declared
//! counts, is a hard error -- the caller tears the tile down (a misbehaving
//! kaua-term loses its own tile, nothing else). No decode path panics or
//! pre-allocates on an untrusted count.

use alloc::string::String;
use alloc::vec::Vec;
use kaua::{KeyCode, KeyEvent, Mods};
use vt::{Cell, Palette};

use crate::{Control, Record, ScreenMode};

/// The largest single frame payload the decoder will assemble. A frame beyond
/// this is unrecoverable desync -> tear down the tile. Sized to hold a
/// full-screen CellDiff for a generous tile (a 17-byte entry per cell); the
/// ring transport (KT-1.4b) may pin it to the registered buffer size.
pub const MAX_FRAME: usize = 4 * 1024 * 1024;

/// The longest title a record may carry (matches the vt's OSC 0/2 cap).
pub const MAX_TITLE: usize = 256;

/// The tag and the payload's length.
const FRAME_HEADER: usize = 1 + 4;
// One serialized CellDiff entry is this many bytes (row u16 + col u16 + one Cell). It
// caps a decode pre-allocation, so a hostile count cannot force a huge Vec before the byte
// under-run is caught, and says how long a screen's frame can be.
const MIN_CELL_ENTRY: usize = 2 + 2 + CELL_BYTES;
const CELL_BYTES: usize = 4 + 4 + 4 + 1 + 4; // ch:u32 fg:u32 bg:u32 attrs:u8 span:u32

// Up-record tags.
const T_CELLDIFF: u8 = 0;
const T_SCROLLOFF: u8 = 1;
const T_CONTROL: u8 = 2;
const T_MODE: u8 = 3;
// Down-input tags.
const T_KEY: u8 = 0;
const T_RESIZE: u8 = 1;
const T_TEXT: u8 = 2;
const T_PALETTE: u8 = 3;
const T_REBIND: u8 = 4;
// Control subtags.
const C_OSC1936: u8 = 0;
const C_BELL: u8 = 1;
const C_TITLE: u8 = 2;
const C_EXIT: u8 = 3;
const C_WINSIZE_ACK: u8 = 4;
const C_OSC7: u8 = 5;
const C_SCREEN_ERASED: u8 = 6;
const C_SYNC_BEGIN: u8 = 7;
const C_SYNC_END: u8 = 8;
const C_TERMINAL_BINDING: u8 = 9;

/// A down-channel input record (halcyond -> kaua-term).
#[derive(Clone, Debug, PartialEq)]
pub enum Input {
    Key(KeyEvent),
    Resize {
        cols: u16,
        rows: u16,
    },
    /// H-4d: bytes typed as one record -- a chosen verb's command line (the
    /// compositor's `^E ^U <cmd>\n`), written to the pts master verbatim.
    /// One record, so a bounded down-queue drops it whole, never half a
    /// command.
    Text(Vec<u8>),
    /// HALCYON-INSTRUMENT 9.4 (I-7): a live theme change -- the resolved
    /// palette the tile's cells are now to be born in. The host re-themes
    /// its vt in place and re-emits (`Vt::set_palette`), so the seam's next
    /// diff agrees with the compositor's chrome. 18 colours: bg, fg, the
    /// ANSI sixteen -- the same order `palette_to_spec` uses.
    Palette(Palette),
    /// COMPOSITOR-SUPERVISION 10 (vote M101): the compositor restarted and
    /// its death retired the host's interaction binding; bind the pts afresh
    /// against the new one and announce it as at spawn.
    Rebind,
}

/// A wire decode failure.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum WireError {
    /// A frame's payload under-ran its declared structure, or an unknown tag.
    Malformed,
    /// A frame length exceeded MAX_FRAME -- unrecoverable stream desync.
    TooLarge,
}

// ---- encode ----

fn put_u16(o: &mut Vec<u8>, v: u16) {
    o.extend_from_slice(&v.to_le_bytes());
}
fn put_u32(o: &mut Vec<u8>, v: u32) {
    o.extend_from_slice(&v.to_le_bytes());
}
fn put_cell(o: &mut Vec<u8>, c: &Cell) {
    let mut b = [0u8; CELL_BYTES];
    b[..4].copy_from_slice(&(c.ch as u32).to_le_bytes());
    b[4..8].copy_from_slice(&c.fg.to_le_bytes());
    b[8..12].copy_from_slice(&c.bg.to_le_bytes());
    b[12] = c.attrs;
    b[13..].copy_from_slice(&c.span.to_le_bytes());
    o.extend_from_slice(&b);
}
/// A frame begins at the end of `out`: where that is. Its payload follows, onto `out` itself, so that a
/// large record is not held twice.
fn begin(out: &mut Vec<u8>) -> usize {
    out.extend_from_slice(&[0; FRAME_HEADER]);
    out.len() - FRAME_HEADER
}
/// The frame that began at `at` ends here: its tag, and the length of what was written since.
fn end(out: &mut [u8], at: usize, tag: u8) {
    let len = (out.len() - at - FRAME_HEADER) as u32;
    out[at] = tag;
    out[at + 1..at + FRAME_HEADER].copy_from_slice(&len.to_le_bytes());
}

/// The longest frame of a screen of so many cells in so many rows.
pub fn longest_screen(cells: usize, rows: usize) -> usize {
    FRAME_HEADER + 5 + 4 + cells * MIN_CELL_ENTRY + 4 + rows + 1
}

/// A CellDiff begins at the end of `out`. Its cells follow with `put_change`, then `end_cells`.
pub(crate) fn begin_cells(out: &mut Vec<u8>, cursor: (u16, u16, bool)) -> usize {
    let at = begin(out);
    put_u16(out, cursor.0);
    put_u16(out, cursor.1);
    out.push(cursor.2 as u8);
    put_u32(out, 0);
    at
}
pub(crate) fn put_change(out: &mut Vec<u8>, row: u16, col: u16, cell: &Cell) {
    put_u16(out, row);
    put_u16(out, col);
    put_cell(out, cell);
}
/// It has `n` cells.
pub(crate) fn end_cells(out: &mut Vec<u8>, at: usize, n: u32, wrapped: &[bool], top_continues: bool) {
    let count = at + FRAME_HEADER + 5;
    out[count..count + 4].copy_from_slice(&n.to_le_bytes());
    // PL-4: the grid's per-row soft-wrap snapshot -- length-prefixed, one
    // byte per row -- after the sparse cell changes.
    put_u32(out, wrapped.len() as u32);
    out.extend(wrapped.iter().map(|&w| w as u8));
    // The flag for the row above row 0, after the per-row snapshot;
    // optional on decode (a frame that stops here reads false).
    out.push(top_continues as u8);
    end(out, at, T_CELLDIFF);
}

/// A ScrollOff begins at the end of `out`. Its rows follow with `put_row`, then `end_rows`.
pub(crate) fn begin_rows(out: &mut Vec<u8>) -> usize {
    let at = begin(out);
    put_u32(out, 0);
    at
}
pub(crate) fn put_row(out: &mut Vec<u8>, row: &[Cell], wrapped: bool) {
    put_u32(out, row.len() as u32);
    for c in row {
        put_cell(out, c);
    }
    // PL-3b: the row's soft-wrap flag rides right after its cells, so
    // decode reconstructs `wrapped` aligned to `rows` from the frame
    // alone -- a desynced length can never mis-shift the flags.
    out.push(wrapped as u8);
}
/// It has `n` rows.
pub(crate) fn end_rows(out: &mut [u8], at: usize, n: u32) {
    out[at + FRAME_HEADER..at + FRAME_HEADER + 4].copy_from_slice(&n.to_le_bytes());
    end(out, at, T_SCROLLOFF);
}

/// Serialize one up-record onto `out` (framed).
pub fn encode_record(rec: &Record, out: &mut Vec<u8>) {
    if let Record::CellDiff { changed, cursor, wrapped, top_continues } = rec {
        let at = begin_cells(out, *cursor);
        for (r, c, cell) in changed {
            put_change(out, *r, *c, cell);
        }
        return end_cells(out, at, changed.len() as u32, wrapped, *top_continues);
    }
    if let Record::ScrollOff { rows, wrapped } = rec {
        let at = begin_rows(out);
        for (i, row) in rows.iter().enumerate() {
            put_row(out, row, *wrapped.get(i).unwrap_or(&false));
        }
        return end_rows(out, at, rows.len() as u32);
    }
    let at = begin(out);
    let tag = match rec {
        Record::CellDiff { .. } | Record::ScrollOff { .. } => return,
        Record::Control(c) => {
            match c {
                Control::Osc1936Raw { serial, frame } => {
                    out.push(C_OSC1936);
                    put_u32(out, *serial);
                    put_u32(out, frame.len() as u32);
                    out.extend_from_slice(frame);
                }
                Control::Bell => out.push(C_BELL),
                Control::Title(s) => {
                    out.push(C_TITLE);
                    put_u32(out, s.len() as u32);
                    out.extend_from_slice(s.as_bytes());
                }
                Control::Exit(code) => {
                    out.push(C_EXIT);
                    put_u32(out, *code as u32);
                }
                Control::WinsizeAck => out.push(C_WINSIZE_ACK),
                Control::Osc7Raw(body) => {
                    out.push(C_OSC7);
                    put_u32(out, body.len() as u32);
                    out.extend_from_slice(body);
                }
                Control::ScreenErased => out.push(C_SCREEN_ERASED),
                Control::SyncBegin => out.push(C_SYNC_BEGIN),
                Control::SyncEnd => out.push(C_SYNC_END),
                Control::TerminalBinding(id) => {
                    out.push(C_TERMINAL_BINDING);
                    put_u32(out, 1);
                    put_u32(out, 0);
                    out.extend_from_slice(&id.to_le_bytes());
                }
            }
            T_CONTROL
        }
        Record::Mode(m) => {
            out.push(match m {
                ScreenMode::Normal => 0,
                ScreenMode::AltScreen => 1,
            });
            T_MODE
        }
    };
    end(out, at, tag);
}

/// Serialize one down-record onto `out` (framed).
pub fn encode_input(inp: &Input, out: &mut Vec<u8>) {
    let at = begin(out);
    let tag = match inp {
        Input::Key(ev) => {
            match ev.code {
                KeyCode::Char(c) => {
                    out.push(0);
                    put_u32(out, c as u32);
                }
                KeyCode::Enter => out.push(1),
                KeyCode::Esc => out.push(2),
                KeyCode::Backspace => out.push(3),
                KeyCode::Tab => out.push(4),
                KeyCode::BackTab => out.push(5),
                KeyCode::Left => out.push(6),
                KeyCode::Right => out.push(7),
                KeyCode::Up => out.push(8),
                KeyCode::Down => out.push(9),
                KeyCode::Home => out.push(10),
                KeyCode::End => out.push(11),
                KeyCode::PageUp => out.push(12),
                KeyCode::PageDown => out.push(13),
                KeyCode::Delete => out.push(14),
                KeyCode::Insert => out.push(15),
                KeyCode::F(n) => {
                    out.push(16);
                    out.push(n);
                }
            }
            out.push(ev.mods.bits());
            T_KEY
        }
        Input::Text(b) => {
            out.extend_from_slice(b);
            T_TEXT
        }
        Input::Palette(pal) => {
            put_u32(out, pal.bg);
            put_u32(out, pal.fg);
            for c in pal.ansi {
                put_u32(out, c);
            }
            T_PALETTE
        }
        Input::Resize { cols, rows } => {
            put_u16(out, *cols);
            put_u16(out, *rows);
            T_RESIZE
        }
        Input::Rebind => T_REBIND,
    };
    end(out, at, tag);
}

// ---- decode ----

// A bounds-checked cursor over one frame payload. Every accessor returns
// Malformed rather than panicking on an under-run.
struct Reader<'a> {
    b: &'a [u8],
    pos: usize,
}

impl<'a> Reader<'a> {
    fn new(b: &'a [u8]) -> Reader<'a> {
        Reader { b, pos: 0 }
    }
    fn take(&mut self, n: usize) -> Result<&'a [u8], WireError> {
        let end = self.pos.checked_add(n).ok_or(WireError::Malformed)?;
        if end > self.b.len() {
            return Err(WireError::Malformed);
        }
        let s = &self.b[self.pos..end];
        self.pos = end;
        Ok(s)
    }
    fn u8(&mut self) -> Result<u8, WireError> {
        Ok(self.take(1)?[0])
    }
    fn u16(&mut self) -> Result<u16, WireError> {
        let s = self.take(2)?;
        Ok(u16::from_le_bytes([s[0], s[1]]))
    }
    fn u32(&mut self) -> Result<u32, WireError> {
        let s = self.take(4)?;
        Ok(u32::from_le_bytes([s[0], s[1], s[2], s[3]]))
    }
    fn cell(&mut self) -> Result<Cell, WireError> {
        let ch = char::from_u32(self.u32()?).unwrap_or('\u{FFFD}');
        let fg = self.u32()?;
        let bg = self.u32()?;
        let attrs = self.u8()?;
        let span = self.u32()?;
        Ok(Cell {
            ch,
            fg,
            bg,
            attrs,
            span,
        })
    }
    // A count capped for pre-allocation: never trust it beyond what the
    // remaining bytes could hold (min `unit` bytes each).
    fn capped(&self, n: u32, unit: usize) -> usize {
        let remaining = self.b.len().saturating_sub(self.pos);
        (n as usize).min(remaining / unit.max(1) + 1)
    }
    fn done(&self) -> bool {
        self.pos == self.b.len()
    }
}

/// Parse one up-record from a complete frame `(tag, payload)`.
pub fn parse_record(tag: u8, payload: &[u8]) -> Result<Record, WireError> {
    let mut r = Reader::new(payload);
    let rec = match tag {
        T_CELLDIFF => {
            let cr = r.u16()?;
            let cc = r.u16()?;
            let cv = r.u8()? != 0;
            let n = r.u32()?;
            let mut changed = Vec::with_capacity(r.capped(n, MIN_CELL_ENTRY));
            for _ in 0..n {
                let rr = r.u16()?;
                let cx = r.u16()?;
                changed.push((rr, cx, r.cell()?));
            }
            let nw = r.u32()?;
            let mut wrapped = Vec::with_capacity(r.capped(nw, 1));
            for _ in 0..nw {
                wrapped.push(r.u8()? != 0);
            }
            let top_continues = if r.done() { false } else { r.u8()? != 0 };
            Record::CellDiff {
                changed,
                cursor: (cr, cc, cv),
                wrapped,
                top_continues,
            }
        }
        T_SCROLLOFF => {
            let nrows = r.u32()?;
            let mut rows = Vec::with_capacity(r.capped(nrows, 4));
            let mut wrapped = Vec::with_capacity(r.capped(nrows, 4));
            for _ in 0..nrows {
                let ncells = r.u32()?;
                let mut row = Vec::with_capacity(r.capped(ncells, CELL_BYTES));
                for _ in 0..ncells {
                    row.push(r.cell()?);
                }
                rows.push(row);
                wrapped.push(r.u8()? != 0);
            }
            Record::ScrollOff { rows, wrapped }
        }
        T_CONTROL => {
            let sub = r.u8()?;
            let c = match sub {
                C_OSC1936 => {
                    let serial = r.u32()?;
                    let n = r.u32()? as usize;
                    Control::Osc1936Raw {
                        serial,
                        frame: r.take(n)?.to_vec(),
                    }
                }
                C_BELL => Control::Bell,
                C_TITLE => {
                    // The vt caps a title at 256 bytes on the untrusted side;
                    // the consumer retains it for the tile's life, so the cap
                    // is enforced HERE too.
                    let n = r.u32()? as usize;
                    if n > MAX_TITLE {
                        return Err(WireError::Malformed);
                    }
                    let s = core::str::from_utf8(r.take(n)?).map_err(|_| WireError::Malformed)?;
                    Control::Title(String::from(s))
                }
                C_EXIT => Control::Exit(r.u32()? as i32),
                C_WINSIZE_ACK => Control::WinsizeAck,
                C_OSC7 => {
                    // The vt caps an OSC body at 256 bytes on the untrusted
                    // side; the consumer decodes it into a retained path, so
                    // the same cap is enforced HERE too (the Title's rule).
                    let n = r.u32()? as usize;
                    if n > MAX_TITLE {
                        return Err(WireError::Malformed);
                    }
                    Control::Osc7Raw(r.take(n)?.to_vec())
                }
                C_SCREEN_ERASED => Control::ScreenErased,
                C_SYNC_BEGIN => Control::SyncBegin,
                C_SYNC_END => Control::SyncEnd,
                C_TERMINAL_BINDING => {
                    if r.u32()? != 1 || r.u32()? != 0 { return Err(WireError::Malformed); }
                    let id = u64::from_le_bytes(r.take(8)?.try_into().unwrap());
                    if id == 0 || id > i64::MAX as u64 { return Err(WireError::Malformed); }
                    Control::TerminalBinding(id)
                }
                _ => return Err(WireError::Malformed),
            };
            Record::Control(c)
        }
        T_MODE => {
            let m = match r.u8()? {
                0 => ScreenMode::Normal,
                1 => ScreenMode::AltScreen,
                _ => return Err(WireError::Malformed),
            };
            Record::Mode(m)
        }
        _ => return Err(WireError::Malformed),
    };
    if !r.done() {
        return Err(WireError::Malformed); // trailing bytes -> reject (no silent slack)
    }
    Ok(rec)
}

/// Parse one down-record from a complete frame `(tag, payload)`.
pub fn parse_input(tag: u8, payload: &[u8]) -> Result<Input, WireError> {
    let mut r = Reader::new(payload);
    let inp = match tag {
        T_KEY => {
            let disc = r.u8()?;
            let code = match disc {
                0 => KeyCode::Char(char::from_u32(r.u32()?).unwrap_or('\u{FFFD}')),
                1 => KeyCode::Enter,
                2 => KeyCode::Esc,
                3 => KeyCode::Backspace,
                4 => KeyCode::Tab,
                5 => KeyCode::BackTab,
                6 => KeyCode::Left,
                7 => KeyCode::Right,
                8 => KeyCode::Up,
                9 => KeyCode::Down,
                10 => KeyCode::Home,
                11 => KeyCode::End,
                12 => KeyCode::PageUp,
                13 => KeyCode::PageDown,
                14 => KeyCode::Delete,
                15 => KeyCode::Insert,
                16 => KeyCode::F(r.u8()?),
                _ => return Err(WireError::Malformed),
            };
            let mods = decode_mods(r.u8()?);
            Input::Key(KeyEvent::with(code, mods))
        }
        T_RESIZE => Input::Resize {
            cols: r.u16()?,
            rows: r.u16()?,
        },
        T_TEXT => Input::Text(r.take(payload.len())?.to_vec()),
        T_PALETTE => {
            let bg = r.u32()?;
            let fg = r.u32()?;
            let mut ansi = [0u32; 16];
            for a in ansi.iter_mut() {
                *a = r.u32()?;
            }
            Input::Palette(Palette { bg, fg, ansi })
        }
        T_REBIND => Input::Rebind,
        _ => return Err(WireError::Malformed),
    };
    if !r.done() {
        return Err(WireError::Malformed);
    }
    Ok(inp)
}

fn decode_mods(bits: u8) -> Mods {
    let mut m = Mods::NONE;
    if bits & Mods::SHIFT.bits() != 0 {
        m |= Mods::SHIFT;
    }
    if bits & Mods::ALT.bits() != 0 {
        m |= Mods::ALT;
    }
    if bits & Mods::CTRL.bits() != 0 {
        m |= Mods::CTRL;
    }
    m
}

/// Reassembles frames from a byte stream that may deliver partial frames. Feed
/// bytes with `push`, then drain complete frames with `next_frame`. A frame whose
/// declared length exceeds MAX_FRAME yields `Err(TooLarge)` (the stream is then
/// unrecoverable). The internal buffer is compacted lazily so draining N frames
/// stays linear, not quadratic.
#[derive(Default)]
pub struct FrameDecoder {
    buf: Vec<u8>,
    pos: usize,
}

impl FrameDecoder {
    pub fn new() -> FrameDecoder {
        FrameDecoder {
            buf: Vec::new(),
            pos: 0,
        }
    }

    pub fn push(&mut self, bytes: &[u8]) {
        self.buf.extend_from_slice(bytes);
    }

    /// The next complete frame as `(tag, payload)`, `Err` on an oversize frame,
    /// or `None` when more bytes are needed.
    pub fn next_frame(&mut self) -> Option<Result<(u8, Vec<u8>), WireError>> {
        let avail = self.buf.len() - self.pos;
        if avail < 5 {
            self.compact();
            return None;
        }
        let h = &self.buf[self.pos..self.pos + 5];
        let len = u32::from_le_bytes([h[1], h[2], h[3], h[4]]) as usize;
        if len > MAX_FRAME {
            return Some(Err(WireError::TooLarge));
        }
        if avail < 5 + len {
            self.compact();
            return None;
        }
        let tag = self.buf[self.pos];
        let start = self.pos + 5;
        let payload = self.buf[start..start + len].to_vec();
        self.pos = start + len;
        Some(Ok((tag, payload)))
    }

    // Drop the consumed prefix once it dominates the buffer (amortized O(1)).
    fn compact(&mut self) {
        if self.pos > 0 && self.pos * 2 >= self.buf.len() {
            self.buf.drain(0..self.pos);
            self.pos = 0;
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    fn rt_record(rec: Record) {
        let mut buf = Vec::new();
        encode_record(&rec, &mut buf);
        let mut d = FrameDecoder::new();
        d.push(&buf);
        let (tag, payload) = d.next_frame().unwrap().unwrap();
        assert_eq!(parse_record(tag, &payload).unwrap(), rec);
        assert!(d.next_frame().is_none()); // exactly one frame consumed
    }

    fn cell(ch: char) -> Cell {
        Cell {
            ch,
            fg: 0x11,
            bg: 0x22,
            attrs: vt::ATTR_BOLD,
            span: 7,
        }
    }

    #[test]
    fn record_round_trips() {
        rt_record(Record::CellDiff {
            changed: vec![(0, 0, cell('a')), (3, 7, cell('Z'))],
            cursor: (2, 5, true),
            wrapped: vec![true, false, true, false],
            top_continues: true,
        });
        rt_record(Record::CellDiff {
            changed: vec![],
            cursor: (0, 0, false),
            wrapped: vec![],
            top_continues: false,
        });
        rt_record(Record::ScrollOff {
            rows: vec![vec![cell('x'), cell('y')], vec![cell('z')]],
            wrapped: vec![true, false],
        });
        rt_record(Record::Control(Control::Osc1936Raw {
            serial: 3,
            frame: b"\x1b]1936;v1;zone\x1b\\".to_vec(),
        }));
        rt_record(Record::Control(Control::Bell));
        rt_record(Record::Control(Control::Title(String::from("hi there"))));
        rt_record(Record::Control(Control::Exit(-7)));
        rt_record(Record::Control(Control::WinsizeAck));
        rt_record(Record::Control(Control::Osc7Raw(
            b"file://localhost/lib/aurora".to_vec(),
        )));
        rt_record(Record::Control(Control::Osc7Raw(Vec::new())));
        rt_record(Record::Control(Control::ScreenErased));
        rt_record(Record::Control(Control::SyncBegin));
        rt_record(Record::Control(Control::SyncEnd));
        rt_record(Record::Mode(ScreenMode::AltScreen));
        rt_record(Record::Mode(ScreenMode::Normal));
    }

    #[test]
    fn the_screen_erase_is_control_subtag_6_with_no_payload() {
        // Pinned to the LITERAL: KAUA-TERM 1b allocates 6, so a renumbering
        // on both sides at once must still fail.
        let mut buf = Vec::new();
        encode_record(&Record::Control(Control::ScreenErased), &mut buf);
        assert_eq!(buf, [2, 1, 0, 0, 0, 6], "T_CONTROL, len 1, subtag 6");
        assert_eq!(
            parse_record(T_CONTROL, &[6]),
            Ok(Record::Control(Control::ScreenErased))
        );
        // It carries nothing: a byte after the subtag is a desync, and an
        // unallocated subtag stays an error (the tile is torn down).
        assert_eq!(parse_record(T_CONTROL, &[6, 0]), Err(WireError::Malformed));
        assert_eq!(parse_record(T_CONTROL, &[0xFF]), Err(WireError::Malformed));
    }

    #[test]
    fn a_synchronized_frame_is_control_subtags_7_and_8_with_no_payload() {
        // Pinned to the LITERALS, as the erase is (KAUA-TERM 1b).
        let mut buf = Vec::new();
        encode_record(&Record::Control(Control::SyncBegin), &mut buf);
        encode_record(&Record::Control(Control::SyncEnd), &mut buf);
        assert_eq!(buf, [2, 1, 0, 0, 0, 7, 2, 1, 0, 0, 0, 8]);
        assert_eq!(
            parse_record(T_CONTROL, &[7]),
            Ok(Record::Control(Control::SyncBegin))
        );
        assert_eq!(
            parse_record(T_CONTROL, &[8]),
            Ok(Record::Control(Control::SyncEnd))
        );
        assert_eq!(parse_record(T_CONTROL, &[7, 0]), Err(WireError::Malformed));
        assert_eq!(parse_record(T_CONTROL, &[8, 0]), Err(WireError::Malformed));
        assert_eq!(parse_record(T_CONTROL, &[9]), Err(WireError::Malformed));
    }

    #[test]
    fn oversize_cwd_report_is_malformed_not_retained() {
        // The vt caps an OSC body at 256; a frame claiming more is rejected
        // before any allocation of its length (the Title's rule).
        let mut p = vec![C_OSC7];
        put_u32(&mut p, (MAX_TITLE + 1) as u32);
        p.extend(core::iter::repeat(b'x').take(MAX_TITLE + 1));
        assert_eq!(parse_record(T_CONTROL, &p), Err(WireError::Malformed));
        let mut ok = vec![C_OSC7];
        put_u32(&mut ok, MAX_TITLE as u32);
        ok.extend(core::iter::repeat(b'x').take(MAX_TITLE));
        assert!(parse_record(T_CONTROL, &ok).is_ok(), "exactly the cap is accepted");
        // Truncated: the length outruns the payload.
        let mut short = vec![C_OSC7];
        put_u32(&mut short, 8);
        short.extend_from_slice(b"abc");
        assert_eq!(parse_record(T_CONTROL, &short), Err(WireError::Malformed));
    }

    fn rt_input(inp: Input) {
        let mut buf = Vec::new();
        encode_input(&inp, &mut buf);
        let mut d = FrameDecoder::new();
        d.push(&buf);
        let (tag, payload) = d.next_frame().unwrap().unwrap();
        assert_eq!(parse_input(tag, &payload).unwrap(), inp);
    }

    #[test]
    fn input_round_trips() {
        rt_input(Input::Key(KeyEvent::char('q')));
        rt_input(Input::Key(KeyEvent::with(
            KeyCode::Up,
            Mods::CTRL | Mods::SHIFT,
        )));
        rt_input(Input::Key(KeyEvent::new(KeyCode::F(9))));
        rt_input(Input::Key(KeyEvent::with(KeyCode::Char('c'), Mods::ALT)));
        rt_input(Input::Resize {
            cols: 132,
            rows: 43,
        });
        rt_input(Input::Text(b"\x05\x15ls -l -- '/bin'\n".to_vec()));
        rt_input(Input::Text(Vec::new()));
        rt_input(Input::Palette(vt::BONFIRE));
        rt_input(Input::Palette(Palette { bg: 0xFF010203, fg: 0xFF040506, ansi: [
            0xFF101112, 0xFF131415, 0xFF161718, 0xFF191A1B, 0xFF1C1D1E, 0xFF1F2021,
            0xFF222324, 0xFF252627, 0xFF28292A, 0xFF2B2C2D, 0xFF2E2F30, 0xFF313233,
            0xFF343536, 0xFF373839, 0xFF3A3B3C, 0xFF3D3E3F,
        ] }));
        rt_input(Input::Rebind);
    }

    #[test]
    fn the_rebind_is_down_tag_4_with_no_payload() {
        // Pinned to the LITERAL, as the control subtags are: halcyond and
        // the host ship together, and a renumbering on both sides must fail.
        let mut buf = Vec::new();
        encode_input(&Input::Rebind, &mut buf);
        assert_eq!(buf, [4, 0, 0, 0, 0], "tag 4, len 0");
        assert_eq!(parse_input(4, &[]), Ok(Input::Rebind));
        // A byte after it is a desync, and the next tag is unallocated.
        assert_eq!(parse_input(4, &[0]), Err(WireError::Malformed));
        assert_eq!(parse_input(5, &[]), Err(WireError::Malformed));
    }

    #[test]
    fn frame_decoder_reassembles_partial_and_multiple() {
        let mut buf = Vec::new();
        encode_record(&Record::Control(Control::Bell), &mut buf);
        encode_record(&Record::Mode(ScreenMode::AltScreen), &mut buf);
        let mut d = FrameDecoder::new();
        // Feed one byte at a time: frames surface only when complete.
        let mut got = Vec::new();
        for &b in &buf {
            d.push(&[b]);
            while let Some(res) = d.next_frame() {
                let (tag, payload) = res.unwrap();
                got.push(parse_record(tag, &payload).unwrap());
            }
        }
        assert_eq!(
            got,
            vec![
                Record::Control(Control::Bell),
                Record::Mode(ScreenMode::AltScreen)
            ]
        );
    }

    #[test]
    fn oversize_frame_is_rejected() {
        // A header claiming a huge length must error, not allocate.
        let mut d = FrameDecoder::new();
        let mut hdr = vec![T_CELLDIFF];
        hdr.extend_from_slice(&((MAX_FRAME as u32) + 1).to_le_bytes());
        d.push(&hdr);
        assert_eq!(d.next_frame(), Some(Err(WireError::TooLarge)));
    }

    #[test]
    fn truncated_payload_is_malformed_not_a_panic() {
        // CellDiff claiming 100 cells but no cell bytes -> Malformed, no OOB.
        let mut p = Vec::new();
        put_u16(&mut p, 0);
        put_u16(&mut p, 0);
        p.push(1);
        put_u32(&mut p, 100); // 100 changed cells...
                              // ...but nothing follows.
        assert_eq!(parse_record(T_CELLDIFF, &p), Err(WireError::Malformed));
    }

    #[test]
    fn unknown_tag_and_trailing_bytes_rejected() {
        assert_eq!(parse_record(99, &[]), Err(WireError::Malformed));
        // A valid Bell control frame with an extra trailing byte -> reject.
        let mut p = vec![C_BELL, 0xAB];
        assert_eq!(parse_record(T_CONTROL, &p), Err(WireError::Malformed));
        p.clear();
    }

    #[test]
    fn non_utf8_title_is_malformed() {
        let mut p = vec![C_TITLE];
        put_u32(&mut p, 2);
        p.extend_from_slice(&[0xff, 0xfe]); // invalid UTF-8
        assert_eq!(parse_record(T_CONTROL, &p), Err(WireError::Malformed));
    }
}

#[cfg(test)]
mod binding_tests {
    use super::*;
    #[test]
    fn binding_locator_has_distinct_exact_wire_shape() {
        let mut bytes = Vec::new();
        encode_record(&Record::Control(Control::TerminalBinding(0x0102030405060708)), &mut bytes);
        assert_eq!(bytes, [2,17,0,0,0,9,1,0,0,0,0,0,0,0,8,7,6,5,4,3,2,1]);
        assert_eq!(parse_record(2,&bytes[5..]), Ok(Record::Control(Control::TerminalBinding(0x0102030405060708))));
        assert_eq!(parse_record(2,&[7]),Ok(Record::Control(Control::SyncBegin)));
        assert_eq!(parse_record(2,&[8]),Ok(Record::Control(Control::SyncEnd)));
        for len in 0..17 { assert!(parse_record(2,&bytes[5..5+len]).is_err()); }
        for at in [6,10,21] {
            let mut bad=bytes.clone(); bad[at]=0xff;
            assert!(parse_record(2,&bad[5..]).is_err());
        }
        let mut bad=bytes.clone();bad[14..22].fill(0);assert!(parse_record(2,&bad[5..]).is_err());
        bytes.push(0);assert!(parse_record(2,&bytes[5..]).is_err());
    }
}
