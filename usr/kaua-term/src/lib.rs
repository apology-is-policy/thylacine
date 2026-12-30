//! kaua-term -- the Halcyon per-tile terminal (KT-1).
//!
//! Each Halcyon tile hosts one app (native `ut` or a Linux binary) on a pts and
//! runs a kaua-term PROCESS holding the master. The kaua-term is a headless
//! PARSER+producer: it feeds the master bytes through the shared VT parser
//! (`usr/lib/vt`) and turns the parser's state transitions into ONE ordered
//! record stream up to halcyond (HALCYON 14.3, the ratified feed-cells seam).
//! halcyond rasterizes + owns the transcript; the kaua-term never rasterizes,
//! so the hostile-input parser is crash-isolated in this process and halcyond's
//! renderer sees only trusted cells (KAUA-TERM.md 1b).
//!
//! This crate carries the host-testable PRODUCER core (the layer proven like the
//! vt parser -- pure logic, no I/O). The process (mint via `ptyhold`, spawn the
//! app, and the halcyond-owned Loom ring for both channels) lands with the ring
//! seam (KT-1.4), where the bidirectional transport gives it a purpose; the
//! producer here is what it drives.
//!
//! The seam contract (HALCYON 14.3): the record ORDER is load-bearing -- it
//! delimits Beacon zones -- so the producer emits in VT-stream order: before every
//! Control/Mode and at end-of-chunk the rows that left, and one CellDiff behind them. Only
//! the frames of a table's rows and cells, of an object and of an emphasis go out behind
//! the rows alone, and the CellDiff follows with the next record that waits for it.

#![no_std]

extern crate alloc;
#[cfg(test)]
extern crate std;

/// The guest's heap for one thread of a host test, over a system that counts what it is asked for and can refuse.
#[cfg(test)]
mod heap {
    use core::cell::Cell;
    use core::sync::atomic::{AtomicUsize, Ordering::SeqCst};
    use std::alloc::{GlobalAlloc, Layout, System};
    use std::sync::Mutex;
    use thyla_heap::{Backend, Heap, PAGE};

    static ASKED: AtomicUsize = AtomicUsize::new(0);
    // Bytes that the system still gives.
    static LEFT: AtomicUsize = AtomicUsize::new(usize::MAX);
    // Of the blocks that the thread holds, and the most there were.
    static LIVE: AtomicUsize = AtomicUsize::new(0);
    static MOST: AtomicUsize = AtomicUsize::new(0);
    static GUEST: Heap<Mapped> = Heap::with_reservation_len(Mapped, 64 << 20);
    // The ranges the guest's heap holds, first byte and length; 0 for none. Only the thread that has `ONE` changes them.
    static RANGES: [(AtomicUsize, AtomicUsize); 256] = [const { (AtomicUsize::new(0), AtomicUsize::new(0)) }; 256];
    std::thread_local! {
        static MINE: Cell<bool> = const { Cell::new(false) };
    }

    fn range(at: usize) -> Option<&'static (AtomicUsize, AtomicUsize)> {
        RANGES.iter().find(|(b, l)| at != 0 && at.wrapping_sub(b.load(SeqCst)) < l.load(SeqCst))
    }

    #[derive(Clone, Copy)]
    struct Mapped;
    impl Backend for Mapped {
        fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
            assert!(align_log2 <= PAGE.ilog2());
            let free = RANGES.iter().find(|(_, l)| l.load(SeqCst) == 0)?;
            // SAFETY: a layout of some length.
            let p = unsafe { System.alloc_zeroed(Layout::from_size_align(len, PAGE).ok()?) } as usize;
            assert_ne!(p, 0);
            free.0.store(p, SeqCst);
            free.1.store(len, SeqCst);
            Some(p)
        }
        fn commit(&self, _va: usize, len: usize) -> bool {
            ASKED.fetch_add(1, SeqCst);
            LEFT.fetch_update(SeqCst, SeqCst, |l| if l == usize::MAX { Some(l) } else { l.checked_sub(len) }).is_ok()
        }
        fn decommit(&self, va: usize, len: usize) -> bool {
            // SAFETY: the heap's own range, which it has given up.
            unsafe { core::ptr::write_bytes(va as *mut u8, 0, len) };
            true
        }
        // Whole ranges only; a refusal changes nothing.
        fn detach(&self, va: usize, len: usize) -> bool {
            let Some(r) = range(va).filter(|(b, l)| (b.load(SeqCst), l.load(SeqCst)) == (va, len)) else { return false };
            r.1.store(0, SeqCst);
            // SAFETY: `reserve` had it with this layout.
            unsafe { System.dealloc(va as *mut u8, Layout::from_size_align_unchecked(len, PAGE)) };
            true
        }
    }

    struct Both;
    // SAFETY: each block goes back to the heap it came from, which its address tells.
    unsafe impl GlobalAlloc for Both {
        unsafe fn alloc(&self, l: Layout) -> *mut u8 {
            if !MINE.with(Cell::get) {
                return unsafe { System.alloc(l) };
            }
            let p = unsafe { GUEST.alloc(l) };
            if !p.is_null() {
                MOST.fetch_max(LIVE.fetch_add(l.size(), SeqCst) + l.size(), SeqCst);
            }
            p
        }
        unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
            if range(p as usize).is_none() {
                return unsafe { System.dealloc(p, l) };
            }
            LIVE.fetch_sub(l.size(), SeqCst);
            unsafe { GUEST.dealloc(p, l) }
        }
        // In place where the heap can, as in the guest.
        unsafe fn realloc(&self, p: *mut u8, l: Layout, n: usize) -> *mut u8 {
            if range(p as usize).is_none() {
                assert!(!MINE.with(Cell::get), "a block from before the count");
                return unsafe { System.realloc(p, l, n) };
            }
            let q = unsafe { GUEST.realloc(p, l, n) };
            if !q.is_null() {
                MOST.fetch_max(LIVE.fetch_add(n, SeqCst) + n - l.size(), SeqCst);
                LIVE.fetch_sub(l.size(), SeqCst);
            }
            q
        }
    }

    #[global_allocator]
    static HEAP: Both = Both;

    /// What the heap has asked for and holds.
    #[derive(Clone, Copy, Debug)]
    pub struct Count {
        /// How often the system was asked for memory.
        pub asked: usize,
        /// Bytes that the heap has from it.
        pub held: usize,
        /// Bytes of live blocks.
        pub live: usize,
    }
    pub fn count() -> Count {
        Count { asked: ASKED.load(SeqCst), held: GUEST.footprint(), live: LIVE.load(SeqCst) }
    }
    /// The most bytes of live blocks since the last call.
    pub fn most() -> usize {
        MOST.swap(LIVE.load(SeqCst), SeqCst)
    }
    /// What is free goes back to the system.
    pub fn trim() {
        GUEST.trim();
    }
    /// The system gives so many bytes more, and then none; `usize::MAX`: as many as are wanted.
    pub fn leave(bytes: usize) {
        LEFT.store(bytes, SeqCst);
    }

    /// `f` with its thread's blocks from the guest's heap.
    pub fn counted<R>(f: impl FnOnce() -> R) -> R {
        static ONE: Mutex<()> = Mutex::new(());
        let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
        GUEST.trim();
        MINE.with(|m| m.set(true));
        let r = f();
        MINE.with(|m| m.set(false));
        r
    }
}

pub mod cmdline;
pub mod key;
pub mod wire;

use alloc::string::String;
use alloc::vec::Vec;
use kaua::{KeyCode, KeyEvent, Mods};
use vt::{Boundary, Cell, Palette, Vt};

/// The screen mode a tile is in: normal (ScrollOff feeds the transcript) or the
/// alt screen (a full live grid, no ScrollOff) -- the ?1049/47/1047 flip.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum ScreenMode {
    Normal,
    AltScreen,
}

/// An out-of-band control record (HALCYON 14.3): the events that are not cell
/// content but must arrive in stream order relative to it.
#[derive(Clone, Debug, PartialEq)]
pub enum Control {
    /// A Beacon frame (OSC 1936), re-synthesized as the complete `ESC ] ... ST`
    /// frame that `beacon::wire` parses -- forwarded RAW, uninterpreted, because
    /// halcyond keeps the Beacon parser (and its format-fuzz surface), R5.
    /// `serial` is the span serial the vt advanced to at this frame: the
    /// cells written after it carry it (`vt::Cell.span`, H-4d), so the
    /// consumer maps a cell to the span state after feeding this frame.
    /// Explicit on the wire (not counted at both ends) so a dropped or
    /// oversize frame can never shift every later cell onto the wrong span.
    Osc1936Raw { serial: u32, frame: Vec<u8> },
    /// BEL.
    Bell,
    /// OSC 0 / OSC 2 window title.
    Title(String),
    /// OSC 7, the working-directory report (BEACON.md 12.11): the body after
    /// `7;` -- forwarded RAW and uninterpreted, like the Beacon frames, because
    /// halcyond keeps the one decoder (the host check, the percent-decoding,
    /// the control-byte and oversize rejections) and its format surface.
    Osc7Raw(Vec<u8>),
    /// The hosted child exited with this code.
    Exit(i32),
    /// A down-channel Resize was applied (winsize set on the pts).
    WinsizeAck,
    /// The whole NORMAL screen was erased (`vt::Boundary::ScreenErased`).
    /// The erased rows went first as ScrollOff and the blank as a CellDiff;
    /// halcyond pins its view on this (HALCYON 14.13).
    ScreenErased,
    /// The program opened a synchronized frame (DEC mode 2026): halcyond
    /// holds the tile's paint until `SyncEnd`, bounded (HALCYON 14.3).
    SyncBegin,
    /// The program closed its synchronized frame.
    SyncEnd,
    /// Kernel binding locator from the sealed host; never emitted by VT parsing.
    TerminalBinding(u64),
}

/// One ordered seam record, kaua-term -> halcyond (HALCYON 14.3). Cells are the
/// shared `vt::Cell` (self-contained glyph + inline style); halcyond interns to
/// its own TCell on ingest.
#[derive(Clone, Debug, PartialEq)]
pub enum Record {
    /// The live screen: position-keyed `(row, col, cell)` changes since the last
    /// CellDiff, plus the cursor `(row, col, visible)`. Intra-batch order is
    /// irrelevant (position-keyed); only the boundary order between records is.
    CellDiff {
        changed: Vec<(u16, u16, Cell)>,
        cursor: (u16, u16, bool),
        /// The live screen's per-row soft-wrap flags (the vt's active-buffer
        /// `wrapped`) -- a full-grid snapshot carried on every CellDiff like
        /// `cursor`, so halcyond can rejoin soft-wrapped grid rows into logical
        /// lines and paint the normal-mode live view proportional (PL-4), the
        /// same rejoin ScrollOff enables for scrollback (PL-3). `wrapped.len()`
        /// is the grid's row count. Compared like the cursor: a screen
        /// erased from the start of a row ends the join of the row above it,
        /// and the cells of both may be what they were. On the alt screen it is the alt
        /// buffer's flags (unused there -- the alt screen renders the raw mono
        /// grid, not the proportional join).
        wrapped: Vec<bool>,
        /// The vt's flag for the row ABOVE row 0 (`Vt::top_continues`): true
        /// iff the row that last scrolled off ended by autowrap and row 0
        /// still holds its continuation -- `wrapped[-1]`, which the per-row
        /// vector cannot carry. halcyond joins the scrolled-off fragment it
        /// holds to live row 0 only while this is set, and finalizes the
        /// fragment as a line of its own the moment a CellDiff clears it
        /// (row 0 restarted; the continuation is gone). Always false on the
        /// alt screen. On the wire it is an OPTIONAL trailing byte: a frame
        /// without one decodes as false.
        top_continues: bool,
    },
    /// Normal-mode lines that scrolled off the top -> the transcript. Coalesced:
    /// a bulk scroll is one record carrying every row that left, in order.
    /// `wrapped[i]` is true iff row `i` ended by AUTOWRAP (the grid broke a
    /// logical line at `cols`, often mid-word) and so continues into row `i+1`
    /// -- the consumer rejoins the fragments and re-wraps at word boundaries
    /// (PL-3, fixing the mid-word wrap on the proportional scrollback). One flag
    /// per row: `wrapped.len() == rows.len()`.
    ScrollOff {
        rows: Vec<Vec<Cell>>,
        wrapped: Vec<bool>,
    },
    /// An out-of-band control event.
    Control(Control),
    /// The screen-mode flip (alt-screen enter/leave).
    Mode(ScreenMode),
}

/// One ScrollOff holds at most this many cell bytes, and no more rows (see `scroll_cap`).
const SCROLL_ACC_BYTES: usize = 256 * 1024;
/// What is read from the program at once.
pub const READ_BYTES: usize = 4096;
/// The frames that wait go out before a long one begins behind so many bytes.
const SHIP_BYTES: usize = 64 * 1024;
/// More than the control records of one boundary take behind a long frame.
const CONTROL_BYTES: usize = 2 * vt::OSC_BEACON_MAX;
/// What small blocks are made of: the terminal's replies, a frame of Beacon, what is typed and not yet
/// taken, the frame that the listening thread reads.
const SMALL_BYTES: usize = 128 * 1024;

/// The memory of a terminal, all that its size decides, had before there is a program: what a program
/// prints then needs no page that the system could refuse, nor does a smaller size (SHARED-MEMORY-ACCOUNTING 21).
pub struct Room {
    vt: vt::Room,
    shadow: Vec<Cell>,
    wrapped: Vec<bool>,
    out: Vec<u8>,
}

impl Room {
    /// For every size of at most `cells` cells in at most `rows` rows. None, and nothing is held, when the
    /// system refuses a part.
    pub fn take(cells: usize, rows: usize) -> Option<Room> {
        // Held until the rest is there and then the heap's, for the blocks that come and go.
        let mut small = Vec::<u8>::new();
        small.try_reserve_exact(SMALL_BYTES).ok()?;
        core::hint::black_box(&small);
        let (mut shadow, mut wrapped, mut out) = (Vec::new(), Vec::new(), Vec::new());
        shadow.try_reserve_exact(cells).ok()?;
        wrapped.try_reserve_exact(rows).ok()?;
        out.try_reserve_exact(out_bytes(cells, rows)).ok()?;
        Some(Room { vt: vt::Room::take(cells, rows)?, shadow, wrapped, out })
    }
}

/// The most that waits to be written: a long frame behind what is not yet worth a write, and controls.
fn out_bytes(cells: usize, rows: usize) -> usize {
    // A row that is longer than the bound is a screen's as well.
    SHIP_BYTES + wire::longest_screen(cells, rows).max(SCROLL_ACC_BYTES) + CONTROL_BYTES
}

/// A terminal of `cols` x `rows` that captures, and its producer, in `room` if there is one.
pub fn terminal(cols: usize, rows: usize, pal: Palette, room: Option<Room>) -> (Vt, Producer) {
    let (room, shadow, wrapped, out) = room.map_or_else(Default::default, |r| (r.vt, r.shadow, r.wrapped, r.out));
    let mut vt = Vt::in_room(cols, rows, pal, room);
    vt.set_capture_events(true);
    let prod = Producer::in_room(&vt, shadow, wrapped, out);
    (vt, prod)
}

/// Turns a vt byte stream into the ordered seam record stream, as frames. Holds a shadow of
/// the last-emitted screen so each CellDiff carries only genuine changes, and puts
/// consecutive Scroll boundaries into one ScrollOff. Drive it with a `Vt` whose
/// `set_capture_events(true)` is set.
///
/// A record is encoded where it waits to be written, straight from the vt's cells: beside the
/// shadow nothing here is as large as a screen but `out`.
pub struct Producer {
    shadow: Vec<Cell>,
    cols: usize,
    last_cursor: (u16, u16, bool),
    // The top flag as last emitted (a flip with no cell change -- a bare LF
    // scrolling a wrapped row off -- still earns a CellDiff).
    last_top: bool,
    // The wrap flags as last emitted, for the same reason.
    last_wrapped: Vec<bool>,
    // Rows have left since the last CellDiff. The next one goes out though the
    // screen look as it did (`yes`): until it comes the consumer takes the rows
    // that left for the first ones of its grid.
    scrolled: bool,
    // Whole frames, and at the end the ScrollOff that is not: where it begins, and its rows so far.
    out: Vec<u8>,
    rows: Option<(usize, u32)>,
}

/// Takes whole frames, in order.
type Write<'a> = &'a mut dyn FnMut(&[u8]);

impl Producer {
    /// Seed the shadow from the vt's current (blank) screen, so the first
    /// CellDiff diffs the first paint against blank.
    pub fn new(vt: &Vt) -> Producer {
        Producer::in_room(vt, Vec::new(), Vec::new(), Vec::new())
    }

    fn in_room(vt: &Vt, mut shadow: Vec<Cell>, mut last_wrapped: Vec<bool>, out: Vec<u8>) -> Producer {
        shadow.extend_from_slice(&vt.cells);
        last_wrapped.extend_from_slice(vt.wrapped());
        Producer {
            shadow,
            cols: vt.cols,
            last_cursor: (vt.cy as u16, vt.cx as u16, vt.cursor_visible),
            last_top: vt.top_continues(),
            last_wrapped,
            scrolled: false,
            out,
            rows: None,
        }
    }

    /// Move `vt` and this into `room`, which is at least as large as what they have.
    pub fn move_to(&mut self, vt: &mut Vt, room: Room) {
        vt.move_to(room.vt);
        let (old, out) = (core::mem::replace(&mut self.shadow, room.shadow), core::mem::replace(&mut self.out, room.out));
        self.shadow.extend_from_slice(&old);
        self.out.extend_from_slice(&out);
        let old = core::mem::replace(&mut self.last_wrapped, room.wrapped);
        self.last_wrapped.extend_from_slice(&old);
    }

    /// Process one chunk of what the program printed (the caller must have set
    /// `vt.set_capture_events(true)`): its records go to `write` as whole frames, in VT-stream
    /// order, all of them before this returns. How much waits meanwhile is bounded whatever the chunk
    /// is: `ESC [ 36 S` is five bytes and thirty-six rows, an alt-screen toggle eight bytes
    /// and a full screen each way.
    pub fn feed_into(&mut self, vt: &mut Vt, bytes: &[u8], write: Write) {
        let mut pos = 0;
        while let Some(b) = vt.feed_until(bytes, &mut pos) {
            match b {
                // Consecutive scrolls are one ScrollOff of a bounded size: a bulk
                // scroll (seq 100000, yes '') would otherwise exceed wire::MAX_FRAME, and
                // halcyond's decoder would reject it and kill the tile. Order is preserved
                // (the rows split across several ScrollOff records, in sequence).
                Boundary::Scroll(row, wrapped) => {
                    // PL-3b: the vt's per-row soft-wrap flag rides with the row, so
                    // the transcript can rejoin a logical line the grid broke
                    // mid-word at `cols`.
                    self.row(&row, wrapped, write);
                    vt.give_back(row);
                }
                Boundary::Bell => {
                    self.flush(vt, write);
                    self.control(Control::Bell);
                }
                // The flush ships the erased rows (ScrollOff) and the blank
                // (CellDiff) BEFORE the record, so no ScrollOff can land
                // after it and release the pin it sets.
                Boundary::ScreenErased => {
                    self.flush(vt, write);
                    self.control(Control::ScreenErased);
                }
                // After the pending cells, like every control: the cells
                // before a frame are never inside it, and its last cells
                // reach halcyond before its close.
                Boundary::Sync(on) => {
                    self.flush(vt, write);
                    self.control(if on { Control::SyncBegin } else { Control::SyncEnd });
                }
                // Row 0 restarted: ship the held rows and the top flag now,
                // or the next row to leave joins the same ScrollOff and the
                // consumer glues it to a fragment it no longer continues.
                // The consumer has held that fragment since its row left (to
                // it, a held fragment is top=true) whatever flag last went
                // out -- the true never does when the row left and row 0
                // restarted in one chunk -- so the CellDiff that ends it goes
                // out even when no cell or cursor changed.
                Boundary::TopRestart => {
                    self.last_top = true;
                    self.flush(vt, write);
                }
                Boundary::Osc { serial, body } => {
                    if says_what_follows(&body) {
                        self.end_rows();
                        self.ship(SHIP_BYTES, write);
                    } else {
                        self.flush(vt, write);
                    }
                    if let Some(c) = classify_osc(serial, &body) {
                        self.control(c);
                    }
                }
                Boundary::AltEnter(outgoing, (mcx, mcy)) => {
                    // Flush the pre-swap main against the outgoing buffer with the
                    // MAIN's cursor (cells is already the blank alt, cursor homed),
                    // announce the mode, then reset the shadow to the blank alt
                    // AND send it whole: the consumer keeps one grid, so the
                    // alt screen's blank rows must overwrite the main's text.
                    self.end_rows();
                    // The outgoing MAIN's wrap is in the swapped-away buffer
                    // (vt.wrapped() is the blanked alt's). The consumer paints
                    // this frame until the blank alt below lands, which can be
                    // reads later, so its soft-wrapped rows must stay joined.
                    let cursor = (mcy as u16, mcx as u16, vt.cursor_visible);
                    self.changes(&outgoing, cursor, vt.main_wrapped(), vt.main_top_continues(), write);
                    vt.give_back(outgoing);
                    self.record(&Record::Mode(ScreenMode::AltScreen));
                    self.screen(&vt.cells, (vt.cy as u16, vt.cx as u16, vt.cursor_visible), vt.wrapped(), false, write);
                }
                Boundary::AltLeave { cells, wrapped, cursor: (cx, cy), top_continues } => {
                    // The alt live grid is discarded; announce the mode, reset
                    // the shadow to the restored main and send it whole -- the
                    // consumer's grid still shows the alt screen's last frame.
                    // The flags and cursor are the leave's own: the byte that
                    // left can go on to change the vt's (a reset erases), and
                    // a top flag read after that would end a fragment the
                    // restored row 0 still continues.
                    self.end_rows();
                    self.record(&Record::Mode(ScreenMode::Normal));
                    self.screen(&cells, (cy as u16, cx as u16, vt.cursor_visible), &wrapped, top_continues, write);
                    vt.give_back(cells);
                }
            }
        }
        self.flush(vt, write);
        self.ship(1, write);
    }

    /// The compositor gave the terminal another size (it is the geometry authority): resize `vt`, and
    /// emit the rows that left it, the winsize ack, then a FULL CellDiff of the resized screen.
    /// halcyond already knows the new dims, and the ack tells it this repaint is the resize's
    /// (its own reflow of the grid was a guess until then). The rows come first, so the history
    /// precedes the screen it left.
    pub fn resize(&mut self, vt: &mut Vt, cols: usize, rows: usize, write: Write) {
        self.end_rows();
        if cols > 0 && rows > 0 {
            self.cols = cols;
        }
        vt.resize_into(cols, rows, &mut |row, wrapped| self.row(row, wrapped, write));
        self.end_rows();
        self.control(Control::WinsizeAck);
        self.screen(&vt.cells, (vt.cy as u16, vt.cx as u16, vt.cursor_visible), vt.wrapped(), vt.top_continues(), write);
        self.ship(1, write);
    }

    /// Emit the diff against the shadow without feeding bytes (I-7): a
    /// live palette change (`Vt::set_palette`) rewrote the cell colours in
    /// place, so the shadow still holds the old and this ships exactly the
    /// cells whose colour moved -- no full redraw, no geometry change.
    pub fn reemit(&mut self, vt: &Vt, write: Write) {
        self.flush(vt, write);
        self.ship(1, write);
    }

    /// `feed_into`, for a test: the records as the other side reads them.
    pub fn feed(&mut self, vt: &mut Vt, bytes: &[u8], out: &mut Vec<Record>) {
        self.feed_into(vt, bytes, &mut |frames| out.extend(records(frames)));
    }

    /// Write what waits if it is `least` bytes, and nothing of it is still being put together.
    fn ship(&mut self, least: usize, write: Write) {
        if self.rows.is_none() && self.out.len() >= least {
            write(&self.out);
            self.out.clear();
        }
    }

    fn record(&mut self, r: &Record) {
        wire::encode_record(r, &mut self.out);
    }

    fn control(&mut self, c: Control) {
        self.record(&Record::Control(c));
    }

    fn flush(&mut self, vt: &Vt, write: Write) {
        self.end_rows();
        self.changes(&vt.cells, (vt.cy as u16, vt.cx as u16, vt.cursor_visible), vt.wrapped(), vt.top_continues(), write);
    }

    /// One more row for the ScrollOff that waits, or for a new one.
    fn row(&mut self, row: &[Cell], wrapped: bool, write: Write) {
        self.ship(SHIP_BYTES, write);
        let (at, n) = self.rows.unwrap_or_else(|| (wire::begin_rows(&mut self.out), 0));
        wire::put_row(&mut self.out, row, wrapped);
        self.scrolled = true;
        self.rows = Some((at, n + 1));
        if n as usize + 1 >= self.scroll_cap() {
            self.end_rows();
        }
    }

    fn end_rows(&mut self) {
        if let Some((at, n)) = self.rows.take() {
            wire::end_rows(&mut self.out, at, n);
        }
    }

    // The row cap that keeps one ScrollOff's frame under `SCROLL_ACC_BYTES` and well under
    // wire::MAX_FRAME. Each scrolled row is `cols` cells -- 17 B each on the wire
    // (`wire::CELL_BYTES`), `size_of::<Cell>()` = 20 B in memory -- plus a small header; sized by
    // the larger of the two. At least 1 so a pathologically wide tile still makes progress.
    fn scroll_cap(&self) -> usize {
        (SCROLL_ACC_BYTES / (self.cols.max(1) * core::mem::size_of::<Cell>() + 8)).max(1)
    }

    // Diff `current` against the shadow; emit a CellDiff iff a cell changed,
    // the cursor moved, a wrap flag or the top flag flipped, or rows left, then update the
    // shadow and what was last emitted of the others. A geometry mismatch (should only happen via
    // resize, which sends the screen whole) is resynced without emitting
    // garbage.
    fn changes(&mut self, current: &[Cell], cursor: (u16, u16, bool), wrapped: &[bool], top_continues: bool, write: Write) {
        if current.len() != self.shadow.len() {
            self.reset_shadow(current, cursor);
            return;
        }
        self.ship(SHIP_BYTES, write);
        let at = wire::begin_cells(&mut self.out, cursor);
        let mut n = 0;
        for (i, (cur, sh)) in current.iter().zip(self.shadow.iter_mut()).enumerate() {
            if cur != sh {
                wire::put_change(&mut self.out, (i / self.cols) as u16, (i % self.cols) as u16, cur);
                *sh = *cur;
                n += 1;
            }
        }
        let same = n == 0 && cursor == self.last_cursor && top_continues == self.last_top && wrapped == self.last_wrapped;
        if same && !self.scrolled {
            self.out.truncate(at);
            return;
        }
        wire::end_cells(&mut self.out, at, n, wrapped, top_continues);
        (self.last_cursor, self.last_top, self.scrolled) = (cursor, top_continues, false);
        self.set_wrapped(wrapped);
    }

    /// Every cell of `current` as one CellDiff (the consumer redraws the whole
    /// screen): the resize and the alt-screen boundaries, where the consumer's
    /// single grid must be overwritten wholesale.
    fn screen(&mut self, current: &[Cell], cursor: (u16, u16, bool), wrapped: &[bool], top_continues: bool, write: Write) {
        self.reset_shadow(current, cursor);
        // Recorded like the cursor: the next incremental diff compares
        // against what was last EMITTED, and this is an emission.
        (self.last_top, self.scrolled) = (top_continues, false);
        self.set_wrapped(wrapped);
        self.ship(SHIP_BYTES, write);
        let at = wire::begin_cells(&mut self.out, cursor);
        for (i, c) in current.iter().enumerate() {
            wire::put_change(&mut self.out, (i / self.cols) as u16, (i % self.cols) as u16, c);
        }
        wire::end_cells(&mut self.out, at, current.len() as u32, wrapped, top_continues);
    }

    // In the memory it has: no screen has more rows than its room.
    fn set_wrapped(&mut self, to: &[bool]) {
        self.last_wrapped.clear();
        self.last_wrapped.extend_from_slice(to);
    }

    fn reset_shadow(&mut self, to: &[Cell], cursor: (u16, u16, bool)) {
        self.shadow.clear();
        self.shadow.extend_from_slice(to);
        self.last_cursor = cursor;
    }
}

/// The records of whole frames, which a producer wrote.
pub fn records(frames: &[u8]) -> Vec<Record> {
    let mut dec = wire::FrameDecoder::new();
    dec.push(frames);
    let read = |f: Result<(u8, Vec<u8>), wire::WireError>| f.and_then(|(tag, payload)| wire::parse_record(tag, &payload));
    core::iter::from_fn(|| dec.next_frame()).map(|f| read(f).expect("a producer's own frame")).collect()
}

/// Whether a Beacon frame only says what the cells behind it are: a cell or a row of a table, an object, an
/// emphasis. Each cell names the frame that it was written behind (`Cell::span`), so the cells before such
/// a frame may go out after it; the rows that left the screen go before it, as they do before every record.
/// The frames that begin or end a block, and the points, stand between the cells on their two sides.
fn says_what_follows(payload: &[u8]) -> bool {
    let Some(frame) = payload.strip_prefix(b"1936;v1;") else { return false };
    let op = frame.split(|&b| b == b';').next().unwrap_or(frame);
    matches!(op.strip_prefix(b"/").unwrap_or(op), b"row" | b"cell" | b"obj" | b"em")
}

/// Route a raw OSC payload (the bytes between the introducer and the terminator)
/// to a Control. Titles (OSC 0/2) become Title; the cwd report (OSC 7) is
/// forwarded raw; Beacon frames (OSC 1936) are re-synthesized as the full
/// `ESC ] <payload> ST` frame for `beacon::wire`; every other OSC is dropped.
/// The vt parser already consumes the 7770 aurora-config channel, so it never
/// reaches here.
fn classify_osc(serial: u32, payload: &[u8]) -> Option<Control> {
    let semi = payload.iter().position(|&b| b == b';')?;
    let (code, rest) = (&payload[..semi], &payload[semi + 1..]);
    match code {
        b"0" | b"2" => core::str::from_utf8(rest)
            .ok()
            .map(|s| Control::Title(String::from(s))),
        b"7" => Some(Control::Osc7Raw(rest.to_vec())),
        b"1936" => {
            let mut f = Vec::with_capacity(payload.len() + 3);
            f.extend_from_slice(b"\x1b]");
            f.extend_from_slice(payload);
            f.extend_from_slice(b"\x1b\\");
            Some(Control::Osc1936Raw { serial, frame: f })
        }
        _ => None,
    }
}

// ---- The down channel: KeyEvent -> xterm bytes (KT-1.3) ----

/// Encode one halcyond-routed KeyEvent as the xterm byte sequence to write to
/// the pts master. `app_cursor` is the vt's DECCKM state: when set (and the key
/// is unmodified) arrows/Home/End use SS3 (`ESC O A`) instead of CSI (`ESC [ A`),
/// which is what full-screen apps expect. Modified special keys always use the
/// CSI form with the xterm modifier parameter (1 + shift + alt*2 + ctrl*4).
pub fn encode_key(ev: &KeyEvent, app_cursor: bool, out: &mut Vec<u8>) {
    let m = ev.mods;
    let has_mod = !m.is_empty();
    let modparam = 1
        + if m.contains(Mods::SHIFT) { 1 } else { 0 }
        + if m.contains(Mods::ALT) { 2 } else { 0 }
        + if m.contains(Mods::CTRL) { 4 } else { 0 };
    match ev.code {
        KeyCode::Char(c) => encode_char(c, m, out),
        KeyCode::Enter => out.push(b'\r'),
        KeyCode::Esc => out.push(0x1b),
        KeyCode::Backspace => out.push(0x7f), // DEL, the xterm default
        KeyCode::Tab => out.push(b'\t'),
        KeyCode::BackTab => out.extend_from_slice(b"\x1b[Z"),
        KeyCode::Up
        | KeyCode::Down
        | KeyCode::Right
        | KeyCode::Left
        | KeyCode::Home
        | KeyCode::End => {
            let f = match ev.code {
                KeyCode::Up => b'A',
                KeyCode::Down => b'B',
                KeyCode::Right => b'C',
                KeyCode::Left => b'D',
                KeyCode::Home => b'H',
                KeyCode::End => b'F',
                _ => unreachable!(),
            };
            if has_mod {
                out.extend_from_slice(b"\x1b[1;");
                push_num(out, modparam);
                out.push(f);
            } else if app_cursor {
                out.extend_from_slice(b"\x1bO");
                out.push(f);
            } else {
                out.extend_from_slice(b"\x1b[");
                out.push(f);
            }
        }
        KeyCode::Insert => tilde(out, 2, has_mod, modparam),
        KeyCode::Delete => tilde(out, 3, has_mod, modparam),
        KeyCode::PageUp => tilde(out, 5, has_mod, modparam),
        KeyCode::PageDown => tilde(out, 6, has_mod, modparam),
        KeyCode::F(n) => encode_fkey(n, has_mod, modparam, out),
    }
}

// A printable/control key. Alt prefixes ESC; Ctrl folds to a control byte; Shift
// is already baked into the char's case (the KeyEvent contract), so a bare Shift
// is a no-op here.
fn encode_char(c: char, m: Mods, out: &mut Vec<u8>) {
    if m.contains(Mods::ALT) {
        out.push(0x1b);
    }
    if m.contains(Mods::CTRL) {
        if let Some(ctl) = ctrl_byte(c) {
            out.push(ctl);
            return;
        }
    }
    let mut buf = [0u8; 4];
    out.extend_from_slice(c.encode_utf8(&mut buf).as_bytes());
}

// The C0 control byte for Ctrl+<c>, or None if there is no mapping (then the
// literal char is emitted).
fn ctrl_byte(c: char) -> Option<u8> {
    match c {
        'a'..='z' => Some(c as u8 - b'a' + 1),
        'A'..='Z' => Some(c as u8 - b'A' + 1),
        ' ' | '@' => Some(0),
        '[' => Some(0x1b),
        '\\' => Some(0x1c),
        ']' => Some(0x1d),
        '^' => Some(0x1e),
        '_' => Some(0x1f),
        '?' => Some(0x7f),
        _ => None,
    }
}

// A CSI "~"-terminated special key (Insert/Delete/PageUp/PageDown): ESC [ n ~,
// or ESC [ n ; mod ~ when modified.
fn tilde(out: &mut Vec<u8>, n: u32, has_mod: bool, modparam: u32) {
    out.extend_from_slice(b"\x1b[");
    push_num(out, n);
    if has_mod {
        out.push(b';');
        push_num(out, modparam);
    }
    out.push(b'~');
}

fn encode_fkey(n: u8, has_mod: bool, modparam: u32, out: &mut Vec<u8>) {
    // F1-F4 are SS3 (ESC O P..S) unmodified, CSI with a mod param otherwise.
    if (1..=4).contains(&n) {
        let f = b'P' + (n - 1);
        if has_mod {
            out.extend_from_slice(b"\x1b[1;");
            push_num(out, modparam);
            out.push(f);
        } else {
            out.extend_from_slice(b"\x1bO");
            out.push(f);
        }
        return;
    }
    // F5-F12 are CSI "~" keys with their xterm codes.
    let code = match n {
        5 => 15,
        6 => 17,
        7 => 18,
        8 => 19,
        9 => 20,
        10 => 21,
        11 => 23,
        12 => 24,
        _ => return, // out of range: emit nothing
    };
    tilde(out, code, has_mod, modparam);
}

fn push_num(out: &mut Vec<u8>, n: u32) {
    if n >= 10 {
        push_num(out, n / 10);
    }
    out.push(b'0' + (n % 10) as u8);
}

#[cfg(test)]
mod tests {
    use super::*;

    // One chunk of what programs print, of every kind that makes a record, in any order.
    fn anything(seed: &mut u64, chunk: &mut Vec<u8>) {
        chunk.clear();
        let mut next = |n: u64| {
            *seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (*seed >> 33) % n
        };
        while chunk.len() < READ_BYTES - 120 {
            let n = 1 + next(40) as usize;
            match next(14) {
                0..=3 => (0..n).for_each(|_| chunk.push(b'a' + next(26) as u8)),
                4 | 5 => (0..n).for_each(|_| chunk.push(b'\n')),
                6 => chunk.extend_from_slice(b"x\x07\x1b[7mz\x07\x1b[6n\x1b]1936;v1;/obj\x1b\\"),
                7 => chunk.extend_from_slice(format!("\x1b[4{}m\x1b[2J", next(8)).as_bytes()),
                8 => chunk.extend_from_slice(format!("\x1b[{}S", next(200)).as_bytes()),
                9 => chunk.extend_from_slice(b"\x1b[?1049h\x1b[3;3Hedit\x1b[?1049l"),
                10 => chunk.extend_from_slice(format!("\x1b]2;{n}\x07\x1b[{n};{n}H").as_bytes()),
                11 => chunk.extend_from_slice(format!("\x1b[4{}m\x1b[{};999H\x1b[1J\x07", next(8), n).as_bytes()),
                12 => chunk.extend_from_slice(format!("\x1b[{};1H\x1b[J\x1bc", n).as_bytes()),
                _ => chunk.extend_from_slice(b"\x1b[?2026h\x1b[31mred\x1b[0m\x1b[?2026l\r\n"),
            }
        }
    }

    // Screens of one colour, as many as wait at once and then part of one, on top of that rows, and the alt screen.
    fn stacked(cols: usize, rows: usize, part: usize, cap: usize) -> Vec<u8> {
        let mut c = b"\x1b[41m\x1b[2J".to_vec();
        for i in 0..(SHIP_BYTES / wire::longest_screen(cols * rows, rows)).min(200) {
            c.extend_from_slice(if i % 2 == 0 { b"\x1b[42m\x1b[2J" } else { b"\x1b[41m\x1b[2J" });
        }
        c.extend_from_slice(format!("\x1b[45m\x1b[{part};999H\x1b[1J\x07\x1b[46m\x1b[999;999H\x1b[1J").as_bytes());
        c.resize(c.len() + (cap - 1).min(READ_BYTES - 32 - c.len()), b'\n');
        c.extend_from_slice(b"\x1b[?1049h\x1b[?1049l\x1b[999S");
        c
    }

    // What the process does with a read, `chunks` times over: how many bytes it writes, and the longest write.
    fn prints(vt: &mut Vt, prod: &mut Producer, chunks: usize) -> (usize, usize) {
        let (mut seed, mut chunk, mut bytes, mut most) = (chunks as u64, Vec::with_capacity(READ_BYTES), 0, 0);
        // On a large screen fewer of what costs a screen each, and still more than wait at once.
        let cells = vt.cells.len();
        let some = |n: usize| (400_000 / cells + 4).min(n);
        for i in 0..chunks {
            if i % 8 < 2 {
                // A program that prints as fast as it can, and one that only scrolls.
                chunk.clear();
                while chunk.len() < READ_BYTES - 80 {
                    let line = chunk.len() + if i % 8 == 0 { 60 } else { 0 };
                    chunk.resize(line, b'l');
                    chunk.push(b'\n');
                }
            } else if i % 8 == 2 {
                chunk = b"x\x07".repeat(some(READ_BYTES / 2));
            } else if i % 8 == 3 {
                chunk = b"\x1b[999S".repeat(some(READ_BYTES / 6));
            } else if i % 8 == 4 {
                chunk = stacked(vt.cols, vt.rows, 1 + (vt.rows * (i % 7)) / 7, prod.scroll_cap());
            } else {
                anything(&mut seed, &mut chunk);
                chunk.truncate(some(READ_BYTES));
            }
            prod.feed_into(vt, &chunk, &mut |b| (bytes, most) = (bytes + b.len(), most.max(b.len())));
            vt.reply.clear();
        }
        (bytes, most)
    }

    const SIZES: [(usize, usize); 15] = [
        (1, 12_000), (1, 1), (2, 60), (4, 200), (1000, 4), (20, 5), (80, 24), (100, 40), (120, 36), (160, 50), (132, 80), (240, 67),
        (240, 70), (480, 135), (548, 154),
    ];

    #[test]
    fn a_terminal_in_its_room_asks_the_system_for_nothing_more() {
        heap::counted(|| {
            for (cols, rows) in SIZES {
                let room = Room::take(cols * rows, rows).unwrap();
                let (mut vt, mut prod) = terminal(cols, rows, vt::BONFIRE, Some(room));
                let had = heap::count();
                // What the thread that listens may hold meanwhile: the frame it reads, and what the program has
                // not taken.
                let listens = Vec::<u8>::with_capacity(60 << 10);
                heap::most();
                let most = prints(&mut vt, &mut prod, 16).1;
                assert!(most > wire::longest_screen(cols * rows, rows) && most <= out_bytes(cols * rows, rows), "{most}");
                // Every size within it, a row more or less at a time, and other colours.
                for (c, r) in [(cols, rows.div_ceil(2)), (cols.div_ceil(2), rows), ((cols * rows) / rows.div_ceil(3), rows.div_ceil(3)), (1, rows), (cols, rows)] {
                    prod.resize(&mut vt, c, r, &mut |_| {});
                    assert_eq!((vt.cols, vt.rows), (c, r));
                    prints(&mut vt, &mut prod, 8);
                    vt.set_palette(if r == rows { vt::BONFIRE } else { vt::PARCHMENT });
                    prod.reemit(&vt, &mut |_| {});
                }
                let small = heap::most() - had.live;
                assert!(small < SMALL_BYTES * 3 / 4, "{cols}x{rows}: {small} bytes of small blocks");
                assert_eq!(heap::count().asked, had.asked, "{cols}x{rows}, {} KiB held", had.held >> 10);
                drop(core::hint::black_box(listens));
                // The same output without one, or the test shows nothing.
                let (mut vt, mut prod) = terminal(cols, rows, vt::BONFIRE, None);
                let had = heap::count();
                prints(&mut vt, &mut prod, 8);
                assert!(heap::count().asked > had.asked, "{cols}x{rows}");
            }
        });
    }

    #[test]
    fn a_larger_size_is_had_first_and_then_moved_to() {
        heap::counted(|| {
            let step = |t: &mut (Vt, Producer), text: &[u8], (c, r): (usize, usize)| {
                // A sum of what is shipped, for a copy would be the heap's too.
                let mut sum = 0u64;
                let mut add = |b: &[u8]| b.iter().for_each(|&x| sum = (sum ^ u64::from(x)).wrapping_mul(0x100_0000_01b3));
                t.1.resize(&mut t.0, c, r, &mut add);
                t.1.feed_into(&mut t.0, text, &mut add);
                sum
            };
            let mut a = terminal(20, 5, vt::BONFIRE, Room::take(100, 5));
            let mut b = terminal(20, 5, vt::BONFIRE, None);
            let mut size = (100, 5);
            for (i, (c, r)) in [(20, 5), (80, 24), (30, 60), (240, 70), (100, 20), (240, 70), (10, 100), (300, 56)].into_iter().enumerate() {
                if c * r > size.0 || r > size.1 {
                    size = (size.0.max(c * r), size.1.max(r));
                    a.1.move_to(&mut a.0, Room::take(size.0, size.1).unwrap());
                }
                let had = heap::count().asked;
                let mut text = Vec::new();
                anything(&mut (i as u64), &mut text);
                let got = step(&mut a, &text, (c, r));
                prints(&mut a.0, &mut a.1, 8);
                assert_eq!(heap::count().asked, had, "at {c}x{r}");
                assert_eq!(got, step(&mut b, &text, (c, r)), "at {c}x{r} both ship the same");
                prints(&mut b.0, &mut b.1, 8);
            }
        });
    }

    #[test]
    fn a_room_that_is_refused_in_part_is_not_held() {
        heap::counted(|| {
            for (cols, rows) in [(80, 24), (240, 70)] {
                let had = heap::count();
                drop(Room::take(cols * rows, rows).unwrap());
                heap::trim();
                let mut refused = 0;
                for left in (0..).step_by(64 << 10) {
                    heap::leave(left);
                    let room = Room::take(cols * rows, rows);
                    heap::leave(usize::MAX);
                    if room.is_some() {
                        // The first that is given has every part.
                        let (mut vt, mut prod) = terminal(cols, rows, vt::BONFIRE, room);
                        let asked = heap::count().asked;
                        prints(&mut vt, &mut prod, 8);
                        assert_eq!(heap::count().asked, asked, "with {left} bytes left");
                        break;
                    }
                    refused += 1;
                    assert_eq!(heap::count().live, had.live, "with {left} bytes left");
                    heap::trim();
                }
                assert!(refused > 4, "{refused}");
            }
        });
    }

    #[test]
    fn records_are_shipped_in_whole_frames() {
        let (mut vt, mut prod) = terminal(120, 36, vt::BONFIRE, None);
        let mut wrote = Vec::new();
        prod.feed_into(&mut vt, &[b'\n'; 4000], &mut |b| wrote.push(records(b)));
        assert!(wrote.len() > 1);
        assert_eq!(wrote.concat(), produce(120, 36, &[b'\n'; 4000]), "each write ends with a frame");
    }

    fn cells_in(recs: &[Record]) -> usize {
        recs.iter()
            .map(|r| match r {
                Record::ScrollOff { rows, .. } => rows.iter().map(|row| row.len()).sum(),
                Record::CellDiff { changed, .. } => changed.len(),
                _ => 0,
            })
            .sum()
    }

    #[test]
    fn what_a_chunk_yields_is_written_as_it_forms() {
        // B2-F4, round-3 F1: `ESC [ 36 S` x N and an alt screen's toggles x N, each in ONE chunk. However many
        // rows and screens those are, no write is longer than the bound, and each is delivered once.
        for (cols, rows, text, times, cells) in
            [(8, 36, &b"\x1b[36S"[..], 400, 400 * 36 * 8), (128, 36, b"\x1b[?1049h\x1b[?1049l", 256, 512 * 128 * 36)]
        {
            let (mut vt, mut prod) = terminal(cols, rows, vt::BONFIRE, None);
            let (mut got, mut writes, mut all) = (0, 0, 0);
            prod.feed_into(&mut vt, &text.repeat(times), &mut |b| {
                assert!(b.len() <= out_bytes(cols * rows, rows), "{} bytes at once", b.len());
                (got, writes, all) = (got + cells_in(&records(b)), writes + 1, all + b.len());
            });
            assert_eq!(got, cells);
            assert!(writes > 1 && all > out_bytes(cols * rows, rows), "or the bound is not reached");
        }
    }

    #[test]
    fn an_equal_count_resize_ships_no_stale_geometry_diff() {
        // Round-3 F3: 80x24 -> 96x20 keeps the cell count, so a diff of the
        // resized screen against the OLD shadow would pass the length guard
        // and address the new cells at the old pitch. The drain must emit
        // the scrolled rows and NOTHING else before the full diff.
        let mut vt = Vt::new(80, 24);
        vt.set_capture_events(true);
        let mut prod = Producer::new(&vt);
        let mut out = Vec::new();
        let mut text = Vec::new();
        for i in 0..24 {
            text.extend_from_slice(alloc::format!("line {i}\r\n").as_bytes());
        }
        prod.feed(&mut vt, &text, &mut out);
        out.clear();
        prod.resize(&mut vt, 96, 20, &mut |b| out.extend(records(b)));
        assert!(
            matches!(out.first(), Some(Record::ScrollOff { .. })),
            "the shrink's rows come first"
        );
        assert_eq!(
            out.len(),
            3,
            "exactly [ScrollOff, WinsizeAck, CellDiff(full)], got {}",
            out.len()
        );
        assert!(
            matches!(out[1], Record::Control(Control::WinsizeAck)),
            "the ack comes between the rows and the repaint"
        );
        assert!(
            matches!(out.last(), Some(Record::CellDiff { changed, .. }) if changed.len() == 96 * 20),
            "the last record is the full 96x20 diff"
        );
    }

    #[test]
    fn a_shrink_ships_its_scrolled_off_rows_before_the_full_celldiff() {
        // B2-F7: the rows a shrink pushes off the top are history that must
        // precede the resized screen on the wire, in the SAME emit -- not at
        // the next feed (never, for a quiet app).
        let mut vt = Vt::new(8, 4);
        vt.set_capture_events(true);
        let mut prod = Producer::new(&vt);
        let mut out = Vec::new();
        prod.feed(&mut vt, b"one\r\ntwo\r\nthree\r\nfour", &mut out);
        out.clear();
        // The bin's `apply_resize` order: resize, drain the vt's pending
        // boundaries through the producer (no diff), then the full diff.
        prod.resize(&mut vt, 8, 2, &mut |b| out.extend(records(b)));
        assert!(
            matches!(out.first(), Some(Record::ScrollOff { rows, .. }) if rows.len() == 2),
            "first record is the two scrolled-off rows, got {:?}",
            out.first().map(|r| core::mem::discriminant(r))
        );
        assert!(
            matches!(out.last(), Some(Record::CellDiff { changed, .. }) if changed.len() == 8 * 2),
            "last record is the full diff of the 8x2 screen"
        );
        assert_eq!(out.len(), 3, "exactly [ScrollOff, WinsizeAck, CellDiff]: {}", out.len());
        assert!(
            matches!(out[1], Record::Control(Control::WinsizeAck)),
            "the ack comes right before the repaint it announces"
        );
    }

    use alloc::{format, vec}; // the macros (no_std crate; host tests only)

    // Convenience: drive one chunk through a fresh capture-on vt + producer.
    fn produce(cols: usize, rows: usize, chunk: &[u8]) -> Vec<Record> {
        let mut vt = Vt::new(cols, rows);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, chunk, &mut out);
        out
    }

    fn cell_chars(rec: &Record) -> Vec<(u16, u16, char)> {
        match rec {
            Record::CellDiff { changed, .. } => changed
                .iter()
                .map(|(r, c, cell)| (*r, *c, cell.ch))
                .collect(),
            other => panic!("expected CellDiff, got {other:?}"),
        }
    }

    #[test]
    fn first_paint_is_one_celldiff() {
        let recs = produce(6, 1, b"hi");
        assert_eq!(recs.len(), 1);
        assert_eq!(cell_chars(&recs[0]), vec![(0, 0, 'h'), (0, 1, 'i')]);
        match &recs[0] {
            Record::CellDiff { cursor, .. } => assert_eq!(*cursor, (0, 2, true)),
            _ => unreachable!(),
        }
    }

    #[test]
    fn no_change_emits_nothing() {
        let mut vt = Vt::new(6, 1);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"hi", &mut out);
        out.clear();
        // A no-op feed (unknown-but-parsed escape, no cell/cursor change).
        p.feed(&mut vt, b"\x1b[0m", &mut out); // SGR reset, cursor unmoved
        assert!(out.is_empty(), "{out:?}");
    }

    #[test]
    fn a_wrap_flag_that_ends_alone_is_shipped() {
        // Four cells and a blank that went round the edge; the erase of that
        // blank changes no cell and does not move the cursor.
        let mut vt = Vt::new(4, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"abcd \r", &mut out);
        let flags = |out: &[Record]| -> Vec<Vec<bool>> {
            out.iter()
                .filter_map(|r| match r {
                    Record::CellDiff { wrapped, .. } => Some(wrapped.clone()),
                    _ => None,
                })
                .collect()
        };
        assert_eq!(flags(&out).last().unwrap()[..2], [true, false], "premise");
        out.clear();
        p.feed(&mut vt, b"\x1b[J", &mut out);
        assert_eq!(flags(&out), [[false, false, false]]);
        assert!(matches!(&out[..], [Record::CellDiff { changed, .. }] if changed.is_empty()));
        out.clear();
        p.feed(&mut vt, b"\x1b[J", &mut out);
        assert!(out.is_empty(), "said once");
        // The repaint after a resize says them too: narrower, the row runs on.
        p.resize(&mut vt, 2, 3, &mut |frames| out.extend(records(frames)));
        assert_eq!(flags(&out).last(), Some(&vt.wrapped().to_vec()));
        assert_ne!(vt.wrapped(), [false, false, false], "premise: the resize set one");
        out.clear();
        p.feed(&mut vt, b"\x1b[m", &mut out);
        assert!(out.is_empty(), "{out:?}");
    }

    #[test]
    fn bell_flushes_celldiff_and_orders() {
        // "A\x07B" -> CellDiff{A}, Control(Bell), CellDiff{B} -- B after the bell.
        let recs = produce(6, 1, b"A\x07B");
        assert_eq!(recs.len(), 3);
        assert_eq!(cell_chars(&recs[0]), vec![(0, 0, 'A')]);
        assert_eq!(recs[1], Record::Control(Control::Bell));
        assert_eq!(cell_chars(&recs[2]), vec![(0, 1, 'B')]);
    }

    #[test]
    fn a_restarted_top_row_ends_the_scroll_before_the_next_row_leaves() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        // "abcd" scrolls off continued by row 0; "XY" at home restarts row 0;
        // the clear then moves the screen out.
        p.feed(&mut vt, b"abcdefghij\x1b[HXY\x1b[2J", &mut out);
        let kinds: Vec<&str> = out
            .iter()
            .map(|r| match r {
                Record::ScrollOff { .. } => "scroll",
                Record::CellDiff { .. } => "cells",
                Record::Control(Control::ScreenErased) => "erased",
                _ => "other",
            })
            .collect();
        assert_eq!(kinds, ["scroll", "cells", "scroll", "cells", "erased"]);
        match (&out[0], &out[1]) {
            (Record::ScrollOff { rows, wrapped }, Record::CellDiff { top_continues, .. }) => {
                assert_eq!((rows.len(), wrapped[0]), (1, true), "the fragment alone");
                assert!(!top_continues, "then the flag that ends it");
            }
            other => panic!("expected ScrollOff then CellDiff, got {other:?}"),
        }
    }

    /// A restart that leaves the screen, the cursor and the last flag sent
    /// exactly as they were still ends the fragment the consumer holds.
    #[test]
    fn a_restart_that_changes_nothing_else_still_ends_the_fragment() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        // "abcd" leaves wrapped; ED 1 at home erases "e" and restarts row 0,
        // back to the blank screen and home cursor the producer started with.
        p.feed(&mut vt, b"abcde\r\n\x1b[H\x1b[1J", &mut out);
        match (&out[0], out.get(1)) {
            (Record::ScrollOff { rows, wrapped }, Some(Record::CellDiff { top_continues, .. })) => {
                assert_eq!((rows.len(), wrapped[0]), (1, true), "the fragment");
                assert!(!top_continues, "then the flag that ends it");
            }
            other => panic!("expected ScrollOff then CellDiff, got {other:?}"),
        }
    }

    /// A reset on the alt screen sends the restored main with the top flag it
    /// had at the leave, not the one the reset left behind.
    #[test]
    fn a_reset_on_the_alt_screen_sends_the_main_screen_with_its_own_top_flag() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"abcdef\r\n\x1b[?1049h", &mut out);
        out.clear();
        p.feed(&mut vt, b"\x1bc", &mut out);
        let at = out
            .iter()
            .position(|r| matches!(r, Record::Mode(ScreenMode::Normal)))
            .expect("the reset leaves the alt screen");
        match &out[at + 1] {
            Record::CellDiff { top_continues, .. } => {
                assert!(top_continues, "row 0 continued a fragment at the leave")
            }
            other => panic!("expected the restored main's CellDiff, got {other:?}"),
        }
    }

    #[test]
    fn a_screen_erase_ships_the_erased_rows_then_the_blank_then_the_record() {
        // The shell's output is on the tile; then lantern clears and draws a
        // slide. The erased screen leaves as ONE ScrollOff, the blank lands
        // as a CellDiff, the record follows both and the slide follows it --
        // so no ScrollOff can arrive after the pin and release it.
        let mut vt = Vt::new(6, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"ab\r\ncd", &mut out);
        out.clear();
        p.feed(&mut vt, b"\x1b[0m\x1b[H\x1b[2Jslide", &mut out);
        assert_eq!(out.len(), 4, "{out:?}");
        match &out[0] {
            Record::ScrollOff { rows, wrapped } => {
                let txt: Vec<String> = rows
                    .iter()
                    .map(|r| r.iter().map(|c| c.ch).collect::<String>().trim_end().into())
                    .collect();
                assert_eq!(txt, ["ab", "cd"]);
                assert_eq!(wrapped, &[false, false]);
            }
            other => panic!("expected the erased rows first, got {other:?}"),
        }
        assert_eq!(
            cell_chars(&out[1]),
            vec![(0, 0, ' '), (0, 1, ' '), (1, 0, ' '), (1, 1, ' ')],
            "the blank"
        );
        assert_eq!(out[2], Record::Control(Control::ScreenErased));
        assert_eq!(
            cell_chars(&out[3]),
            vec![
                (0, 0, 's'),
                (0, 1, 'l'),
                (0, 2, 'i'),
                (0, 3, 'd'),
                (0, 4, 'e')
            ]
        );
    }

    fn kinds(out: &[Record]) -> Vec<&'static str> {
        out.iter()
            .map(|r| match r {
                Record::ScrollOff { .. } => "scroll",
                Record::CellDiff { .. } => "cells",
                Record::Control(Control::ScreenErased) => "erased",
                Record::Control(Control::SyncBegin) => "begin",
                Record::Control(Control::SyncEnd) => "end",
                Record::Mode(_) => "mode",
                _ => "other",
            })
            .collect()
    }

    #[test]
    fn a_synchronized_frame_brackets_exactly_the_cells_written_inside_it() {
        let recs = produce(6, 1, b"a\x1b[?2026hbc\x1b[?2026ld");
        assert_eq!(kinds(&recs), ["cells", "begin", "cells", "end", "cells"]);
        assert_eq!(cell_chars(&recs[0]), vec![(0, 0, 'a')]);
        assert_eq!(cell_chars(&recs[2]), vec![(0, 1, 'b'), (0, 2, 'c')]);
        assert_eq!(cell_chars(&recs[4]), vec![(0, 3, 'd')]);
    }

    #[test]
    fn a_cleared_slide_is_one_frame() {
        // Lantern's slide change: every record the clear makes is inside.
        let mut vt = Vt::new(6, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"ab\r\ncd", &mut out);
        out.clear();
        p.feed(
            &mut vt,
            b"\x1b[?2026h\x1b[0m\x1b[H\x1b[2Jslide\x1b[?2026l",
            &mut out,
        );
        assert_eq!(
            kinds(&out),
            ["begin", "scroll", "cells", "erased", "cells", "end"]
        );
    }

    #[test]
    fn a_reset_inside_a_frame_closes_it_after_its_erase() {
        let mut vt = Vt::new(4, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"hi", &mut out);
        out.clear();
        p.feed(&mut vt, b"\x1b[?2026h\x1bc", &mut out);
        assert_eq!(kinds(&out), ["begin", "scroll", "cells", "erased", "end"]);
    }

    #[test]
    fn only_a_change_of_the_mode_is_a_record_on_either_screen() {
        let recs = produce(4, 1, b"\x1b[?2026h\x1b[?2026hx\x1b[?2026l\x1b[?2026l");
        assert_eq!(kinds(&recs), ["begin", "cells", "end"]);
        let recs = produce(4, 2, b"\x1b[?1049h\x1b[?2026hx\x1b[?2026l");
        let at = recs
            .iter()
            .position(|r| *r == Record::Control(Control::SyncBegin))
            .expect("a frame opens on the alt screen too");
        assert_eq!(kinds(&recs[at..]), ["begin", "cells", "end"]);
    }

    #[test]
    fn title_becomes_a_control() {
        let recs = produce(6, 1, b"\x1b]0;win\x07");
        assert_eq!(
            recs,
            vec![Record::Control(Control::Title(String::from("win")))]
        );
    }

    #[test]
    fn cwd_report_is_forwarded_raw() {
        // OSC 7 (BEACON.md 12.11) crosses the wire as its body, uninterpreted:
        // halcyond's transcript is the one decoder. ST- and BEL-terminated.
        let recs = produce(6, 1, b"\x1b]7;file://localhost/lib/aurora\x1b\\");
        assert_eq!(
            recs,
            vec![Record::Control(Control::Osc7Raw(
                b"file://localhost/lib/aurora".to_vec()
            ))]
        );
        let recs = produce(6, 1, b"\x1b]7;file:///a%20b\x07");
        assert_eq!(
            recs,
            vec![Record::Control(Control::Osc7Raw(b"file:///a%20b".to_vec()))]
        );
        // Another foreign OSC is still dropped, cells untouched.
        assert_eq!(produce(6, 1, b"\x1b]9;whatever\x07"), vec![]);
    }

    #[test]
    fn a_beacon_frame_past_the_title_cap_crosses_the_wire_whole() {
        // The vt's OSC cap is per selector (BEACON.md 12): a Beacon frame
        // may run to the frame maximum, a title stays at 256. Before this a
        // `mark k=cmd` of a long command line was discarded at the
        // terminator and a session tile's status bar kept showing the
        // PREVIOUS command; the console path's own scanner took it.
        let mut frame: Vec<u8> = Vec::from(&b"\x1b]1936;v1;mark;k=cmd;text="[..]);
        frame.extend(core::iter::repeat(b'x').take(1000));
        frame.extend_from_slice(b"\x1b\\");
        assert!(frame.len() > 256 && frame.len() < vt::OSC_BEACON_MAX);
        let recs = produce(6, 1, &frame);
        assert_eq!(recs.len(), 1, "one record for the 1 KiB frame");
        match &recs[0] {
            Record::Control(Control::Osc1936Raw { frame: f, .. }) => {
                assert_eq!(f, &frame, "the frame crossed whole")
            }
            other => panic!("not a Beacon record: {other:?}"),
        }
        // Past Beacon's own maximum the frame is still dropped whole.
        let mut huge: Vec<u8> = Vec::from(&b"\x1b]1936;v1;mark;k=cmd;text="[..]);
        huge.extend(core::iter::repeat(b'x').take(vt::OSC_BEACON_MAX + 10));
        huge.extend_from_slice(b"\x1b\\");
        assert_eq!(produce(6, 1, &huge), vec![], "over the frame maximum: dropped whole");
        // A title keeps the short cap.
        let mut title: Vec<u8> = Vec::from(&b"\x1b]2;"[..]);
        title.extend(core::iter::repeat(b't').take(300));
        title.extend_from_slice(b"\x07");
        assert_eq!(produce(6, 1, &title), vec![], "a 300-byte title: dropped at the terminator");
        let mut short: Vec<u8> = Vec::from(&b"\x1b]2;"[..]);
        short.extend(core::iter::repeat(b't').take(vt::OSC_MAX - 2));
        short.extend_from_slice(b"\x07");
        assert_eq!(produce(6, 1, &short).len(), 1, "a title inside the cap is a record");
    }

    #[test]
    fn osc1936_reframed_for_beacon() {
        let recs = produce(6, 1, b"\x1b]1936;v1;zone;k=prompt\x1b\\");
        // The full ESC ] ... ST frame, exactly what beacon::wire::parse consumes.
        assert_eq!(
            recs,
            vec![Record::Control(Control::Osc1936Raw {
                serial: 1,
                frame: b"\x1b]1936;v1;zone;k=prompt\x1b\\".to_vec()
            })]
        );
    }

    /// The frames of a line do not send the screen, those between two blocks and the points do; the rows that
    /// left the screen are always before the frame that they were written before.
    #[test]
    fn only_a_frame_that_stands_between_cells_sends_the_screen_before_it() {
        let z = |b: &str| alloc::format!("\x1b]1936;v1;{b}\x1b\\");
        for op in ["row", "/row", "cell", "/cell", "obj;type=path;ref=/a", "/obj", "em;class=dim", "/em"] {
            let out = produce(4, 2, (String::from("a") + &z(op) + "b\r\nc\r\nd" + &z(op) + "e").as_bytes());
            assert_eq!(kinds(&out), ["other", "scroll", "other", "cells"], "{op}");
        }
        for op in ["zone;k=output", "/zone", "table;cols=l", "/table", "hdr;level=1", "/hdr", "pre", "/pre", "aside", "/aside", "rule",
            "mark;k=exit;code=0", "rows", "objects;x=1", ""] {
            let out = produce(4, 2, (String::from("a") + &z(op) + "b").as_bytes());
            assert_eq!(kinds(&out), ["cells", "other", "cells"], "{op}");
        }
        assert_eq!(kinds(&produce(4, 2, b"a\x1b]1936;v2;em\x1b\\b")), ["cells", "other", "cells"]);
    }

    #[test]
    fn scrolloff_carries_the_leaving_line_then_celldiff() {
        // 4x2: fill both rows, park at the bottom, one LF scrolls "top!" off.
        let recs = produce(4, 2, b"\x1b[1;1Htop!\x1b[2;1Hbot!\x1b[2;1H\n");
        // Order: the changes up to the scroll are flushed as CellDiff first (the
        // contract's flush-before-boundary), then ScrollOff, then the final
        // post-scroll CellDiff. Assert a ScrollOff carrying exactly "top!".
        let so = recs
            .iter()
            .find_map(|r| match r {
                Record::ScrollOff { rows, .. } => Some(rows),
                _ => None,
            })
            .expect("a ScrollOff");
        assert_eq!(so.len(), 1);
        let s: String = so[0].iter().map(|c| c.ch).collect();
        assert_eq!(s, "top!");
    }

    /// Without it the consumer takes the rows that left for the first ones of the
    /// screen for good.
    #[test]
    fn a_repaint_follows_rows_that_leave_a_screen_of_equal_lines() {
        let mut vt = Vt::new(8, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"y\r\ny\r\n", &mut out);
        for n in [1usize, 1, 5, 400, 5000] {
            out.clear();
            p.feed(&mut vt, "y\r\n".repeat(n).as_bytes(), &mut out);
            let left: usize = out.iter().map(|r| if let Record::ScrollOff { rows, .. } = r { rows.len() } else { 0 }).sum();
            assert_eq!(left, n);
            assert!(matches!(out.last(), Some(Record::CellDiff { changed, .. }) if changed.is_empty()), "{n}: {:?}", out.last());
            let repaints = out.iter().filter(|r| matches!(r, Record::CellDiff { .. })).count();
            assert_eq!(repaints, 1, "one for all of them");
        }
        out.clear();
        p.feed(&mut vt, b"\x1b[m", &mut out);
        assert!(out.is_empty(), "and none without cause: {out:?}");
    }

    #[test]
    fn scrolloff_carries_the_per_row_soft_wrap_flags() {
        // PL-3b: a 4x2 tile; "abcdefghij" fills row0 (abcd, autowrap), row1
        // (efgh, autowrap), then 'i' scrolls "abcd" off -- a row that ended by
        // AUTOWRAP, so its ScrollOff flag is true (the consumer rejoins it).
        let recs = produce(4, 2, b"abcdefghij");
        let (rows, wrapped) = recs
            .iter()
            .find_map(|r| match r {
                Record::ScrollOff { rows, wrapped } => Some((rows, wrapped)),
                _ => None,
            })
            .expect("a ScrollOff");
        assert_eq!(rows.len(), wrapped.len(), "one flag per row");
        assert_eq!(rows.len(), 1);
        let s: String = rows[0].iter().map(|c| c.ch).collect();
        assert_eq!(s, "abcd");
        assert!(wrapped[0], "the scrolled row ended by autowrap");
    }

    #[test]
    fn scrolloff_flag_is_false_on_a_hard_newline() {
        // A row terminated by an explicit LF (not autowrap) must carry false, so
        // the consumer finalizes the logical line there. 4x2: "ab\ncd\nef"
        // scrolls "ab" off, which ended on a newline.
        let recs = produce(4, 2, b"ab\r\ncd\r\nef");
        let (rows, wrapped) = recs
            .iter()
            .find_map(|r| match r {
                Record::ScrollOff { rows, wrapped } => Some((rows, wrapped)),
                _ => None,
            })
            .expect("a ScrollOff");
        let s: String = rows[0].iter().map(|c| c.ch).collect();
        assert!(s.starts_with("ab"), "row content, got {s:?}"); // tail is blank padding
        assert!(!wrapped[0], "a newline-terminated row is not soft-wrapped");
    }

    #[test]
    fn bulk_scroll_coalesces_into_one_scrolloff() {
        let mut vt = Vt::new(2, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"\x1b[1;1H0\x1b[2;1H1\x1b[3;1H2", &mut out); // rows 0,1,2
        out.clear();
        p.feed(&mut vt, b"\x1b[9S", &mut out); // SU 9, bounded to the 3-row band
        let so = out
            .iter()
            .find_map(|r| match r {
                Record::ScrollOff { rows, .. } => Some(rows),
                _ => None,
            })
            .expect("a ScrollOff");
        let chars: Vec<char> = so.iter().map(|r| r[0].ch).collect();
        assert_eq!(chars, vec!['0', '1', '2']); // one record, all three rows, in order
    }

    #[test]
    fn alt_content_flushes_at_chunk_boundary() {
        // Interactive reality: each render is its own chunk. A chunk that paints
        // the main then enters+paints the alt must emit CellDiff{main},
        // Mode(Alt), CellDiff{alt}; a following chunk that leaves emits
        // Mode(Normal). (The main CellDiff carries the main's real cursor so a
        // later restore is correct -- see alt_enter_preserves_main_cursor.)
        let mut vt = Vt::new(6, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"main\x1b[?1049hX", &mut out); // ends on the alt screen
        let alt_idx = out
            .iter()
            .position(|r| *r == Record::Mode(ScreenMode::AltScreen))
            .unwrap();
        // 'main' precedes the mode switch; 'X' (alt content) follows it.
        assert!(out[..alt_idx]
            .iter()
            .any(|r| matches!(r, Record::CellDiff { changed, .. } if changed.iter().any(|(_, _, c)| c.ch == 'm'))));
        assert!(out[alt_idx + 1..]
            .iter()
            .any(|r| matches!(r, Record::CellDiff { changed, .. } if changed.iter().any(|(_, _, c)| c.ch == 'X'))));
        out.clear();
        p.feed(&mut vt, b"\x1b[?1049l", &mut out);
        assert!(out.contains(&Record::Mode(ScreenMode::Normal)));
    }

    #[test]
    fn same_chunk_alt_enter_and_leave_discards_transient_content() {
        // enter+paint+leave in ONE chunk: the alt content is transient (a real
        // terminal shows nothing), so the only records are the two mode flips.
        let recs = produce(6, 2, b"main\x1b[?1049hX\x1b[?1049l");
        let modes: Vec<&Record> = recs
            .iter()
            .filter(|r| matches!(r, Record::Mode(_)))
            .collect();
        assert_eq!(
            modes,
            vec![
                &Record::Mode(ScreenMode::AltScreen),
                &Record::Mode(ScreenMode::Normal)
            ]
        );
        // No CellDiff carries the transient 'X'.
        assert!(!recs
            .iter()
            .any(|r| matches!(r, Record::CellDiff { changed, .. } if changed.iter().any(|(_, _, c)| c.ch == 'X'))));
    }

    #[test]
    fn alt_enter_preserves_main_cursor() {
        // The main CellDiff flushed at alt-enter must carry the MAIN cursor
        // (col 4 after "main"), not the homed alt cursor (0,0), so halcyond can
        // restore it on alt-leave. Regression for the post-home-cursor bug.
        let mut vt = Vt::new(6, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"main\x1b[?1049h", &mut out);
        let alt_idx = out
            .iter()
            .position(|r| *r == Record::Mode(ScreenMode::AltScreen))
            .unwrap();
        // The last CellDiff before the mode switch is the outgoing main.
        let main_cd = out[..alt_idx]
            .iter()
            .rev()
            .find(|r| matches!(r, Record::CellDiff { .. }))
            .expect("a main CellDiff before the alt switch");
        match main_cd {
            Record::CellDiff { cursor, .. } => assert_eq!(*cursor, (0, 4, true)), // (row 0, col 4)
            _ => unreachable!(),
        }
    }

    #[test]
    fn alt_enter_carries_the_main_wrap() {
        // The main CellDiff flushed at alt-enter carries the MAIN's wrap flags,
        // not the blanked alt's: halcyond paints that frame, its soft-wrapped
        // rows joined, until the app's first paint lands.
        let mut vt = Vt::new(4, 3);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"abcdef\x1b[?1049h", &mut out);
        let alt_idx = out
            .iter()
            .position(|r| *r == Record::Mode(ScreenMode::AltScreen))
            .unwrap();
        let main_cd = out[..alt_idx]
            .iter()
            .rev()
            .find(|r| matches!(r, Record::CellDiff { .. }))
            .expect("a main CellDiff before the alt switch");
        match main_cd {
            Record::CellDiff { wrapped, .. } => {
                assert_eq!(wrapped.first(), Some(&true), "row 0 wraps into row 1")
            }
            _ => unreachable!(),
        }
    }

    #[test]
    fn bulk_scroll_splits_into_bounded_scrolloffs() {
        // A large scroll run (seq 100000, yes '') must NOT pile every row into
        // one ScrollOff whose frame exceeds wire::MAX_FRAME (halcyond would
        // reject it and kill the tile). It splits at the cap; no row is lost.
        let mut vt = Vt::new(200, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let cap = p.scroll_cap();
        let mut out = Vec::new();
        // On a 2-row screen the first LF moves cy 0 -> 1 (no scroll); every LF
        // after that scrolls once. So `scrolls` scrolls need scrolls + 1 LFs.
        let scrolls = cap + 50;
        let feed = alloc::vec![b'\n'; scrolls + 1];
        p.feed(&mut vt, &feed, &mut out);
        let sos: Vec<&Vec<Vec<Cell>>> = out
            .iter()
            .filter_map(|r| match r {
                Record::ScrollOff { rows, .. } => Some(rows),
                _ => None,
            })
            .collect();
        assert!(
            sos.len() >= 2,
            "expected the cap to split the run: {} records",
            sos.len()
        );
        assert!(
            sos.iter().all(|rows| rows.len() <= cap),
            "a ScrollOff exceeded the cap"
        );
        let total: usize = sos.iter().map(|rows| rows.len()).sum();
        assert_eq!(total, scrolls, "no scrolled row may be lost");
    }

    #[test]
    fn alt_screen_does_not_emit_scrolloff() {
        // On the alt screen a full scroll must NOT feed the transcript.
        let mut vt = Vt::new(2, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"\x1b[?1049h", &mut out); // enter alt
        out.clear();
        p.feed(&mut vt, b"\x1b[2;1Ha\nb\nc", &mut out); // scroll on the alt screen
        assert!(
            out.iter().all(|r| !matches!(r, Record::ScrollOff { .. })),
            "alt screen must not ScrollOff: {out:?}"
        );
    }

    #[test]
    fn resized_emits_full_redraw() {
        let mut vt = Vt::new(3, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"ab", &mut out);
        out.clear();
        p.resize(&mut vt, 4, 3, &mut |b| out.extend(records(b))); // the compositor grew the tile
        assert_eq!(out.len(), 2);
        assert!(
            matches!(out[0], Record::Control(Control::WinsizeAck)),
            "the ack announces the repaint, got {:?}",
            out[0]
        );
        match &out[1] {
            Record::CellDiff { changed, .. } => assert_eq!(changed.len(), 12), // full 4x3 grid
            other => panic!("expected a full CellDiff, got {other:?}"),
        }
    }

    #[test]
    fn cursor_only_move_still_emits() {
        let mut vt = Vt::new(6, 2);
        vt.set_capture_events(true);
        let mut p = Producer::new(&vt);
        let mut out = Vec::new();
        p.feed(&mut vt, b"hi", &mut out);
        out.clear();
        p.feed(&mut vt, b"\x1b[2;3H", &mut out); // move cursor, no cell change
        assert_eq!(out.len(), 1);
        match &out[0] {
            Record::CellDiff { changed, cursor, .. } => {
                assert!(changed.is_empty());
                assert_eq!(*cursor, (1, 2, true));
            }
            other => panic!("expected a cursor-only CellDiff, got {other:?}"),
        }
    }

    #[test]
    fn celldiff_carries_the_live_grid_soft_wrap() {
        // PL-4a: "abcde" on a 4x2 grid fills row 0 (abcd) and autowraps 'e' onto
        // row 1 WITHOUT scrolling -- so the live-screen CellDiff (not a ScrollOff)
        // must carry the grid's per-row wrap, letting halcyond rejoin the
        // soft-wrapped live row into a logical line (PL-4).
        let recs = produce(4, 2, b"abcde");
        let wrapped = recs
            .iter()
            .rev()
            .find_map(|r| match r {
                Record::CellDiff { wrapped, .. } => Some(wrapped.clone()),
                _ => None,
            })
            .expect("a CellDiff");
        assert_eq!(wrapped.len(), 2, "one flag per grid row");
        assert!(wrapped[0], "row 0 ended by autowrap");
        assert!(!wrapped[1], "row 1 did not");
    }

    // ---- the down channel: encode_key ----

    fn enc(ev: KeyEvent, app_cursor: bool) -> Vec<u8> {
        let mut out = Vec::new();
        encode_key(&ev, app_cursor, &mut out);
        out
    }

    #[test]
    fn encode_plain_and_control_chars() {
        assert_eq!(enc(KeyEvent::char('a'), false), b"a");
        assert_eq!(enc(KeyEvent::char('A'), false), b"A"); // Shift baked in
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Char('c'), Mods::CTRL), false),
            b"\x03"
        ); // Ctrl-C
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Char('x'), Mods::ALT), false),
            b"\x1bx"
        ); // Alt-x
           // Alt+Ctrl-c -> ESC then the control byte.
        assert_eq!(
            enc(
                KeyEvent::with(KeyCode::Char('c'), Mods::ALT | Mods::CTRL),
                false
            ),
            b"\x1b\x03"
        );
    }

    #[test]
    fn encode_named_keys() {
        assert_eq!(enc(KeyEvent::new(KeyCode::Enter), false), b"\r");
        assert_eq!(enc(KeyEvent::new(KeyCode::Esc), false), b"\x1b");
        assert_eq!(enc(KeyEvent::new(KeyCode::Backspace), false), b"\x7f");
        assert_eq!(enc(KeyEvent::new(KeyCode::Tab), false), b"\t");
        assert_eq!(enc(KeyEvent::new(KeyCode::BackTab), false), b"\x1b[Z");
    }

    #[test]
    fn encode_cursor_keys_honor_decckm() {
        // Normal (DECCKM reset): CSI. Application (DECCKM set): SS3.
        assert_eq!(enc(KeyEvent::new(KeyCode::Up), false), b"\x1b[A");
        assert_eq!(enc(KeyEvent::new(KeyCode::Up), true), b"\x1bOA");
        assert_eq!(enc(KeyEvent::new(KeyCode::Home), false), b"\x1b[H");
        assert_eq!(enc(KeyEvent::new(KeyCode::Home), true), b"\x1bOH");
        assert_eq!(enc(KeyEvent::new(KeyCode::End), true), b"\x1bOF");
    }

    #[test]
    fn encode_modified_cursor_keys_are_csi_even_in_app_mode() {
        // A modifier forces the CSI form with the xterm modifier param, whatever
        // DECCKM says (1 + shift + alt*2 + ctrl*4).
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Up, Mods::SHIFT), true),
            b"\x1b[1;2A"
        );
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Up, Mods::CTRL), true),
            b"\x1b[1;5A"
        );
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Left, Mods::CTRL | Mods::ALT), false),
            b"\x1b[1;7D"
        );
    }

    #[test]
    fn encode_function_and_tilde_keys() {
        assert_eq!(enc(KeyEvent::new(KeyCode::F(1)), false), b"\x1bOP");
        assert_eq!(enc(KeyEvent::new(KeyCode::F(4)), false), b"\x1bOS");
        assert_eq!(enc(KeyEvent::new(KeyCode::F(5)), false), b"\x1b[15~");
        assert_eq!(enc(KeyEvent::new(KeyCode::F(12)), false), b"\x1b[24~");
        assert_eq!(
            enc(KeyEvent::with(KeyCode::F(1), Mods::CTRL), false),
            b"\x1b[1;5P"
        );
        assert_eq!(enc(KeyEvent::new(KeyCode::Insert), false), b"\x1b[2~");
        assert_eq!(enc(KeyEvent::new(KeyCode::Delete), false), b"\x1b[3~");
        assert_eq!(enc(KeyEvent::new(KeyCode::PageUp), false), b"\x1b[5~");
        assert_eq!(enc(KeyEvent::new(KeyCode::PageDown), false), b"\x1b[6~");
        assert_eq!(
            enc(KeyEvent::with(KeyCode::Delete, Mods::SHIFT), false),
            b"\x1b[3;2~"
        );
    }
}
