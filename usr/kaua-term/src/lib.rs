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
//! delimits Beacon zones -- so the producer emits in VT-stream order, flushing a
//! pending CellDiff before every ScrollOff/Control/Mode and at end-of-chunk.

#![no_std]

extern crate alloc;
#[cfg(test)]
extern crate std;

/// The guest's heap for one thread of a host test, with a count of what it asks the system for.
#[cfg(test)]
mod heap {
    use core::cell::Cell;
    use core::sync::atomic::{AtomicUsize, Ordering::SeqCst};
    use std::alloc::{GlobalAlloc, Layout, System};
    use std::sync::Mutex;
    use thyla_heap::{Backend, Heap, PAGE};

    static ASKED: AtomicUsize = AtomicUsize::new(0);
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
        fn commit(&self, _va: usize, _len: usize) -> bool {
            ASKED.fetch_add(1, SeqCst);
            true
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
            if MINE.with(Cell::get) { unsafe { GUEST.alloc(l) } } else { unsafe { System.alloc(l) } }
        }
        unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
            if range(p as usize).is_some() { unsafe { GUEST.dealloc(p, l) } } else { unsafe { System.dealloc(p, l) } }
        }
    }

    #[global_allocator]
    static HEAP: Both = Both;

    /// `f` with its thread's blocks from the guest's heap; it may ask how often the system was asked for
    /// memory, and for how many bytes the heap holds.
    pub fn counted<R>(f: impl FnOnce(&dyn Fn() -> (usize, usize)) -> R) -> R {
        static ONE: Mutex<()> = Mutex::new(());
        let _one = ONE.lock().unwrap_or_else(|e| e.into_inner());
        GUEST.trim();
        MINE.with(|m| m.set(true));
        let r = f(&|| (ASKED.load(SeqCst), GUEST.footprint()));
        MINE.with(|m| m.set(false));
        r
    }
}

pub mod cmdline;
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
        /// is the grid's row count. NOT diffed: a wrap flag only ever changes
        /// together with a cell write in the same row, so the snapshot rides
        /// the very diff it is coherent with. On the alt screen it is the alt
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

/// Turns a vt byte stream into the ordered seam record stream. Holds a shadow of
/// the last-emitted screen so each CellDiff carries only genuine changes, and a
/// scroll accumulator so consecutive Scroll boundaries coalesce into one
/// ScrollOff. Drive it with a `Vt` whose `set_capture_events(true)` is set.
/// One coalesced ScrollOff holds at most this many cell bytes before it is
/// flushed (see `scroll_cap`).
const SCROLL_ACC_BYTES: usize = 256 * 1024;
/// What is read from the program at once.
pub const READ_BYTES: usize = 4096;

/// The records held are also shipped at this many, for a bell is one byte and a record of its own.
const RECORDS_MAX: usize = 256;
/// What `ship` writes at once: whole frames, until there are so many bytes.
const SHIP_BYTES: usize = 64 * 1024;

/// The cells of a `CellDiff`.
type Changes = Vec<(u16, u16, Cell)>;
/// A block of this size the heap gives back to the system when it is freed, and asks the system for
/// again (thyla-heap's DIRECT_MIN). A screen's change list that long is kept for the next one.
const KEPT_BYTES: usize = 256 * 1024;
/// So many lists at most are held at once: one below the shipping bound, and the two of an alt screen
/// that is entered.
const KEPT_LISTS: usize = 3;

pub struct Producer {
    shadow: Vec<Cell>,
    cols: usize,
    last_cursor: (u16, u16, bool),
    // The top flag as last emitted (a flip with no cell change -- a bare LF
    // scrolling a wrapped row off -- still earns a CellDiff).
    last_top: bool,
    scroll_acc: Vec<Vec<Cell>>,
    // Parallel to `scroll_acc` (pushed together, taken together): the per-row
    // soft-wrap flag the vt emits on each Scroll boundary (PL-3b).
    scroll_wrapped: Vec<bool>,
    // Long change lists that have been shipped, empty.
    kept: Vec<Changes>,
}

impl Producer {
    /// Seed the shadow from the vt's current (blank) screen, so the first
    /// CellDiff diffs the first paint against blank.
    pub fn new(vt: &Vt) -> Producer {
        Producer {
            shadow: vt.cells.clone(),
            cols: vt.cols,
            last_cursor: (vt.cy as u16, vt.cx as u16, vt.cursor_visible),
            last_top: vt.top_continues(),
            scroll_acc: Vec::new(),
            scroll_wrapped: Vec::new(),
            kept: Vec::new(),
        }
    }

    /// The records in `recs` have been shipped: none is left, and what they held is there for the next.
    pub fn take_back(&mut self, recs: &mut Vec<Record>) {
        for r in recs.drain(..) {
            if let Record::CellDiff { mut changed, .. } = r {
                if changed.capacity() * core::mem::size_of::<(u16, u16, Cell)>() >= KEPT_BYTES && self.kept.len() < KEPT_LISTS {
                    changed.clear();
                    self.kept.push(changed);
                }
            }
        }
    }

    /// An empty list with room for `n` cells and no regrowth.
    fn list(&mut self, n: usize) -> Changes {
        if n * core::mem::size_of::<(u16, u16, Cell)>() >= KEPT_BYTES {
            if let Some(i) = self.kept.iter().position(|l| l.capacity() >= n) {
                return self.kept.swap_remove(i);
            }
            // Too short since the terminal grew.
            self.kept.pop();
        }
        Vec::with_capacity(n)
    }

    /// Process one feed chunk (the caller must have set `vt.set_capture_events(true)`)
    /// and append records to `out` in VT-stream order. Every record the chunk
    /// yields accumulates in `out` -- fine for a test, and for the bin ONLY
    /// through `feed_into`, whose sink bounds the accumulation.
    pub fn feed(&mut self, vt: &mut Vt, bytes: &[u8], out: &mut Vec<Record>) {
        self.feed_core(vt, bytes, out, None);
        self.flush(vt, out);
    }

    /// `feed`, with `sink` called whenever the cells held in `out` reach
    /// `SCROLL_ACC_BYTES`, or the records `RECORDS_MAX`, to ship (serialize +
    /// write) what has accumulated so far; after it `out` is empty.
    /// The per-RECORD cap (`scroll_cap`) bounds one ScrollOff; this bounds how much one chunk can pile up before
    /// anything is written, for EVERY record class that scales with the
    /// screen: the rows per chunk are the VT's to decide, not the chunk
    /// size's -- `ESC [ 36 S` is five bytes and thirty-six rows, so a 4 KiB
    /// read can yield ~30K rows -- and an alt-screen toggle is eight bytes
    /// and a full screen each way, so a 4 KiB read of toggles is 512 full
    /// diffs. The records of the chunk's end stay in `out` for the caller to
    /// ship and to give to `take_back`.
    pub fn feed_into(
        &mut self,
        vt: &mut Vt,
        bytes: &[u8],
        out: &mut Vec<Record>,
        sink: &mut dyn FnMut(&[Record]),
    ) {
        self.feed_core(vt, bytes, out, Some(sink));
        self.flush(vt, out);
    }

    /// The vt's PENDING boundaries (a shrink's scrolled-off rows) as records,
    /// with NO screen diff: for the resize path, where the shadow still has
    /// the old geometry and a diff against it would address the new cells at
    /// the old pitch (the full diff `resized` emits next is the screen).
    pub fn drain_pending(&mut self, vt: &mut Vt, out: &mut Vec<Record>) {
        self.feed_core(vt, &[], out, None);
        self.flush_scroll(out);
    }

    fn feed_core(
        &mut self,
        vt: &mut Vt,
        bytes: &[u8],
        out: &mut Vec<Record>,
        mut sink: Option<&mut dyn FnMut(&[Record])>,
    ) {
        let mut pos = 0;
        while let Some(b) = vt.feed_until(bytes, &mut pos) {
            match b {
                // Coalesce consecutive scrolls into one ScrollOff, but bound its
                // size: a bulk scroll (seq 100000, yes '') would otherwise pile
                // thousands of rows into one record whose serialized frame
                // exceeds wire::MAX_FRAME, and halcyond's decoder would reject it
                // and kill the tile. Flush at the cap; order is preserved (the
                // rows split across several ScrollOff records, in sequence).
                Boundary::Scroll(row, wrapped) => {
                    // PL-3b: carry the vt's per-row soft-wrap flag alongside the
                    // row -- parallel vecs pushed together so they stay aligned,
                    // and a cap-flush takes both -- so the transcript can rejoin
                    // a logical line the grid broke mid-word at `cols`.
                    self.scroll_acc.push(row);
                    self.scroll_wrapped.push(wrapped);
                    if self.scroll_acc.len() >= self.scroll_cap() {
                        self.flush_scroll(out);
                    }
                }
                Boundary::Bell => {
                    self.flush(vt, out);
                    out.push(Record::Control(Control::Bell));
                }
                // The flush ships the erased rows (ScrollOff) and the blank
                // (CellDiff) BEFORE the record, so no ScrollOff can land
                // after it and release the pin it sets.
                Boundary::ScreenErased => {
                    self.flush(vt, out);
                    out.push(Record::Control(Control::ScreenErased));
                }
                // After the pending cells, like every control: the cells
                // before a frame are never inside it, and its last cells
                // reach halcyond before its close.
                Boundary::Sync(on) => {
                    self.flush(vt, out);
                    out.push(Record::Control(if on {
                        Control::SyncBegin
                    } else {
                        Control::SyncEnd
                    }));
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
                    self.flush(vt, out);
                }
                Boundary::Osc {
                    serial,
                    body: payload,
                } => {
                    self.flush(vt, out);
                    if let Some(c) = classify_osc(serial, &payload) {
                        out.push(Record::Control(c));
                    }
                }
                Boundary::AltEnter(outgoing, (mcx, mcy)) => {
                    // Flush the pre-swap main against the outgoing buffer with the
                    // MAIN's cursor (cells is already the blank alt, cursor homed),
                    // announce the mode, then reset the shadow to the blank alt
                    // AND send it whole: the consumer keeps one grid, so the
                    // alt screen's blank rows must overwrite the main's text.
                    self.flush_scroll(out);
                    // The outgoing MAIN's wrap is in the swapped-away buffer
                    // (vt.wrapped() is the blanked alt's). The consumer paints
                    // this frame until the blank alt below lands, which can be
                    // reads later, so its soft-wrapped rows must stay joined.
                    self.emit_celldiff(
                        &outgoing,
                        mcx,
                        mcy,
                        vt.cursor_visible,
                        vt.main_wrapped(),
                        vt.main_top_continues(),
                        out,
                    );
                    out.push(Record::Mode(ScreenMode::AltScreen));
                    vt.give_back(outgoing);
                    self.reset_shadow(&vt.cells, vt.cx, vt.cy, vt.cursor_visible);
                    out.push(self.full_diff(vt.wrapped(), false));
                }
                Boundary::AltLeave {
                    cells,
                    wrapped,
                    cursor: (cx, cy),
                    top_continues,
                } => {
                    // The alt live grid is discarded; announce the mode, reset
                    // the shadow to the restored main and send it whole -- the
                    // consumer's grid still shows the alt screen's last frame.
                    // The flags and cursor are the leave's own: the byte that
                    // left can go on to change the vt's (a reset erases), and
                    // a top flag read after that would end a fragment the
                    // restored row 0 still continues.
                    self.flush_scroll(out);
                    out.push(Record::Mode(ScreenMode::Normal));
                    self.reset_shadow(&cells, cx, cy, vt.cursor_visible);
                    vt.give_back(cells);
                    out.push(self.full_diff(&wrapped, top_continues));
                }
            }
            // Ship whenever the held cells reach the accumulator bound,
            // whichever record class put them there.
            if let Some(ship) = sink.as_mut() {
                if out.len() >= RECORDS_MAX || cells_in(out) >= SCROLL_ACC_BYTES / core::mem::size_of::<Cell>() {
                    ship(out);
                    self.take_back(out);
                }
            }
        }
    }

    /// After the caller resizes the vt (a down-channel Resize; the compositor is
    /// the geometry authority), resync the shadow to the new geometry and emit
    /// the winsize ack, then a FULL CellDiff of the resized screen: halcyond
    /// already knows the new dims, and the ack tells it this repaint is the
    /// resize's (its own reflow of the grid was a guess until then).
    pub fn resized(&mut self, vt: &Vt, out: &mut Vec<Record>) {
        self.flush_scroll(out);
        self.cols = vt.cols;
        let cursor = (vt.cy as u16, vt.cx as u16, vt.cursor_visible);
        self.shadow = vt.cells.clone();
        self.last_cursor = cursor;
        out.push(Record::Control(Control::WinsizeAck));
        out.push(self.full_diff(vt.wrapped(), vt.top_continues()));
    }

    /// Every shadow cell as one CellDiff (the consumer redraws the whole
    /// screen): the resize and the alt-screen boundaries, where the consumer's
    /// single grid must be overwritten wholesale.
    fn full_diff(&mut self, wrapped: &[bool], top_continues: bool) -> Record {
        // Recorded like the cursor: the next incremental diff compares
        // against what was last EMITTED, and this is an emission.
        self.last_top = top_continues;
        let cols = self.cols.max(1);
        let mut changed = self.list(self.shadow.len());
        changed.extend(self.shadow.iter().enumerate().map(|(i, c)| ((i / cols) as u16, (i % cols) as u16, *c)));
        Record::CellDiff {
            changed,
            cursor: self.last_cursor,
            wrapped: wrapped.to_vec(),
            top_continues,
        }
    }

    /// Re-emit the diff against the shadow without feeding bytes (I-7): a
    /// live palette change (`Vt::set_palette`) rewrote the cell colours in
    /// place, so the shadow still holds the old and this ships exactly the
    /// cells whose colour moved -- no full redraw, no geometry change.
    pub fn reemit(&mut self, vt: &Vt, out: &mut Vec<Record>) {
        self.flush(vt, out);
    }

    fn flush(&mut self, vt: &Vt, out: &mut Vec<Record>) {
        self.flush_scroll(out);
        self.emit_celldiff(
            &vt.cells,
            vt.cx,
            vt.cy,
            vt.cursor_visible,
            vt.wrapped(),
            vt.top_continues(),
            out,
        );
    }

    fn flush_scroll(&mut self, out: &mut Vec<Record>) {
        if !self.scroll_acc.is_empty() {
            let rows = core::mem::take(&mut self.scroll_acc);
            let wrapped = core::mem::take(&mut self.scroll_wrapped);
            out.push(Record::ScrollOff { rows, wrapped });
        }
    }

    // The row cap that keeps one coalesced ScrollOff's serialized frame under
    // wire::MAX_FRAME. Each scrolled row is `cols` cells -- 17 B each on the
    // wire (`wire::CELL_BYTES`), `size_of::<Cell>()` = 20 B in memory since
    // the span field (H-4d) -- plus a small header; half MAX_FRAME leaves
    // ample headroom for the frame envelope. At least 1 so a pathologically
    // wide tile still makes progress.
    fn scroll_cap(&self) -> usize {
        // The frame bound (the consumer's decoder) AND a heap bound (this
        // producer's own): one ScrollOff is held as cells, then serialized,
        // then framed -- three copies -- so its cell bytes stay well under
        // the heap even at the widest tile. Sized by the in-memory cell,
        // the larger of the two, so one estimate bounds both (the H-arc
        // round-1 audit, B-F1: a literal 16 predated the span field).
        let per_row = self.cols.max(1) * core::mem::size_of::<Cell>() + 8;
        (crate::wire::MAX_FRAME / 2 / per_row)
            .min(SCROLL_ACC_BYTES / per_row)
            .max(1)
    }

    // Diff `current` against the shadow; emit a CellDiff iff a cell changed,
    // the cursor moved, or the top flag flipped, then update the shadow + last
    // cursor + last top flag. A geometry mismatch (should only happen via
    // resize, which routes through resized()) is resynced without emitting
    // garbage.
    #[allow(clippy::too_many_arguments)]
    fn emit_celldiff(
        &mut self,
        current: &[Cell],
        cx: usize,
        cy: usize,
        vis: bool,
        wrapped: &[bool],
        top_continues: bool,
        out: &mut Vec<Record>,
    ) {
        let cursor = (cy as u16, cx as u16, vis);
        if current.len() != self.shadow.len() {
            self.reset_shadow(current, cx, cy, vis);
            return;
        }
        // Counted first, for a list that grows holds the old one beside the new.
        let n = current.iter().zip(self.shadow.iter()).filter(|(cur, sh)| cur != sh).count();
        let mut changed = self.list(n);
        for (i, (cur, sh)) in current.iter().zip(self.shadow.iter()).enumerate() {
            if cur != sh {
                changed.push(((i / self.cols) as u16, (i % self.cols) as u16, *cur));
            }
        }
        if changed.is_empty() && cursor == self.last_cursor && top_continues == self.last_top {
            return;
        }
        if !changed.is_empty() {
            self.shadow.copy_from_slice(current);
        }
        self.last_cursor = cursor;
        self.last_top = top_continues;
        out.push(Record::CellDiff {
            changed,
            cursor,
            wrapped: wrapped.to_vec(),
            top_continues,
        });
    }

    fn reset_shadow(&mut self, to: &[Cell], cx: usize, cy: usize, vis: bool) {
        self.shadow.clear();
        self.shadow.extend_from_slice(to);
        self.last_cursor = (cy as u16, cx as u16, vis);
    }
}

/// Encode `recs` onto `out`, which is empty before and after, and hand it to `write` in whole frames.
pub fn ship(recs: &[Record], out: &mut Vec<u8>, write: &mut dyn FnMut(&[u8])) {
    for r in recs {
        wire::encode_record(r, out);
        if out.len() >= SHIP_BYTES {
            write(out);
            out.clear();
        }
    }
    if !out.is_empty() {
        write(out);
        out.clear();
    }
}

/// Room beside the rehearsal's own, for the thread that listens and for small blocks that lie
/// otherwise when they are asked for again.
const SLACK: usize = 64 * 1024;

/// The most that `rehearsed` takes for a terminal of this size.
pub fn rehearsal_bytes(cols: usize, rows: usize) -> usize {
    let cells = cols.max(1) * rows.max(1);
    let lists = if cells * core::mem::size_of::<(u16, u16, Cell)>() >= KEPT_BYTES { KEPT_LISTS } else { 1 };
    // Two screens, the shadow and a copy of one, a screen's rows on their way out, the lists, and a frame
    // of one that grows.
    1536 * 1024 + cells * (5 * core::mem::size_of::<Cell>() + (lists + 2) * core::mem::size_of::<(u16, u16, Cell)>())
}

/// A terminal of `cols` x `rows` and its producer, after a rehearsal: another one like it has shipped, to
/// nobody, the output that takes the most memory. The heap keeps what that took, and the long lists and
/// `out` stay as they are, so what programs print from now on needs no page that the system could
/// refuse (SHARED-MEMORY-ACCOUNTING 21). A terminal made larger later needs more.
pub fn rehearsed(cols: usize, rows: usize, pal: Palette, recs: &mut Vec<Record>, out: &mut Vec<u8>) -> (Vt, Producer) {
    let slack = core::hint::black_box(Vec::<u8>::with_capacity(SLACK));
    let mut vt = Vt::with_palette(cols, rows, pal);
    vt.set_capture_events(true);
    let mut prod = Producer::new(&vt);
    // A frame goes out behind less than `SHIP_BYTES` of others.
    out.reserve_exact(SHIP_BYTES + wire::longest_frame(vt.cols, vt.rows, prod.scroll_cap()));
    let batch = prod.scroll_cap().min(READ_BYTES / 2);
    // The kinds of record that are held at once: screens in another colour, as many as are not shipped yet;
    // rows, one batch that is not and one less a row; bells. On top of the first the alt screen, entered from
    // one where every cell has changed, brings two lists and a copy; on top of the second a whole screen
    // scrolls, whose rows come all together.
    let screens = (SCROLL_ACC_BYTES / core::mem::size_of::<Cell>() - 1) / vt.cells.len().max(1);
    let mut chunk = Vec::with_capacity(READ_BYTES);
    for (screens, lines, bells, scroll) in
        [(screens, batch - 1, 0, &b""[..]), (0, 2 * batch - 1, 0, b"\x1b[999S"), (1, 0, RECORDS_MAX, b"")]
    {
        chunk.clear();
        for i in 0..screens.min(READ_BYTES / 32) {
            chunk.extend_from_slice(if i % 2 == 0 { b"\x1b[41m\x1b[2J" } else { b"\x1b[42m\x1b[2J" });
        }
        // The first lines only take the cursor down.
        chunk.extend_from_slice(b"\x1b[43m\x1b[999;1H");
        chunk.resize(chunk.len() + lines.min(READ_BYTES - 48 - chunk.len()), b'\n');
        (0..bells).for_each(|_| chunk.extend_from_slice(b"x\x07"));
        chunk.extend_from_slice(scroll);
        chunk.extend_from_slice(b"\x1b[?1049h\x1b[?1049l");
        prod.feed_into(&mut vt, &chunk, recs, &mut |r| ship(r, out, &mut |_| {}));
        ship(recs, out, &mut |_| {});
        prod.take_back(recs);
    }
    let (mut kept, copy) = (prod.kept, vt.take_spare());
    while vt.cells.len() * core::mem::size_of::<(u16, u16, Cell)>() >= KEPT_BYTES && kept.len() < KEPT_LISTS {
        kept.push(Vec::with_capacity(vt.cells.len()));
    }
    drop((vt, chunk, slack));
    let mut vt = Vt::with_palette(cols, rows, pal);
    vt.set_capture_events(true);
    vt.give_back(copy);
    let mut prod = Producer::new(&vt);
    prod.kept = kept;
    (vt, prod)
}

/// The cells held by the records in `out` (the accumulation the shipping
/// bound measures): every ScrollOff row and every CellDiff entry.
fn cells_in(out: &[Record]) -> usize {
    out.iter()
        .map(|r| match r {
            Record::ScrollOff { rows, .. } => rows.iter().map(|row| row.len()).sum(),
            Record::CellDiff { changed, .. } => changed.len(),
            _ => 0,
        })
        .sum()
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
            match next(12) {
                0..=3 => (0..n).for_each(|_| chunk.push(b'a' + next(26) as u8)),
                4 | 5 => (0..n).for_each(|_| chunk.push(b'\n')),
                6 => chunk.extend_from_slice(b"x\x07\x1b[7mz\x07"),
                7 => chunk.extend_from_slice(format!("\x1b[4{}m\x1b[2J", next(8)).as_bytes()),
                8 => chunk.extend_from_slice(format!("\x1b[{}S", next(200)).as_bytes()),
                9 => chunk.extend_from_slice(b"\x1b[?1049h\x1b[3;3Hedit\x1b[?1049l"),
                10 => chunk.extend_from_slice(format!("\x1b]2;{n}\x07\x1b[{n};{n}H").as_bytes()),
                _ => chunk.extend_from_slice(b"\x1b[?2026h\x1b[31mred\x1b[0m\x1b[?2026l\r\n"),
            }
        }
    }

    // What the process does with a read, `chunks` times over.
    fn prints(vt: &mut Vt, prod: &mut Producer, recs: &mut Vec<Record>, out: &mut Vec<u8>, chunks: usize) -> usize {
        let (mut seed, mut chunk, mut bytes) = (chunks as u64, Vec::with_capacity(READ_BYTES), 0);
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
                chunk = b"x\x07".repeat(READ_BYTES / 2);
            } else {
                anything(&mut seed, &mut chunk);
            }
            prod.feed_into(vt, &chunk, recs, &mut |r| ship(r, out, &mut |b| bytes += b.len()));
            ship(recs, out, &mut |b| bytes += b.len());
            prod.take_back(recs);
        }
        bytes
    }

    #[test]
    fn a_rehearsed_terminal_asks_the_system_for_nothing_more() {
        for (cols, rows) in [(20, 5), (80, 24), (120, 36), (132, 80), (240, 70)] {
            let chunks = (60_000 / (cols * rows)).clamp(8, 24);
            let (asked, took) = heap::counted(|asks| {
                let (mut recs, mut out) = (Vec::new(), Vec::new());
                let (mut vt, mut prod) = rehearsed(cols, rows, vt::BONFIRE, &mut recs, &mut out);
                let (before, took) = asks();
                // What the thread that listens may hold meanwhile: the frame it reads, and what the program has
                // not taken.
                let listens = Vec::<u8>::with_capacity(60 << 10);
                assert!(prints(&mut vt, &mut prod, &mut recs, &mut out, chunks) > 1 << 20);
                drop(core::hint::black_box(listens));
                (asks().0 - before, took)
            });
            assert_eq!(asked, 0, "{cols}x{rows} after a rehearsal of {} KiB", took >> 10);
            assert!(took <= rehearsal_bytes(cols, rows), "{cols}x{rows}: {took} of {}", rehearsal_bytes(cols, rows));
            // The same output without one, or the test shows nothing.
            let cold = heap::counted(|asks| {
                let mut vt = Vt::with_palette(cols, rows, vt::BONFIRE);
                vt.set_capture_events(true);
                let mut prod = Producer::new(&vt);
                let before = asks().0;
                prints(&mut vt, &mut prod, &mut Vec::new(), &mut Vec::new(), 8);
                asks().0 - before
            });
            assert!(cold > 0, "{cols}x{rows}");
        }
    }

    #[test]
    fn a_rehearsal_leaves_no_trace() {
        let (mut recs, mut out) = (Vec::new(), Vec::new());
        let (mut vt, mut prod) = rehearsed(80, 24, vt::BONFIRE, &mut recs, &mut out);
        assert!(recs.is_empty() && out.is_empty());
        let mut fresh = Vt::with_palette(80, 24, vt::BONFIRE);
        fresh.set_capture_events(true);
        let mut plain = Producer::new(&fresh);
        let (mut a, mut b) = (Vec::new(), Vec::new());
        for text in [&b"one\r\ntwo\x07"[..], b"\x1b[?1049hthree", b"\x1b[?1049l\x1b[2Jfour"] {
            prod.feed(&mut vt, text, &mut a);
            plain.feed(&mut fresh, text, &mut b);
        }
        assert_eq!(a, b);
    }

    #[test]
    fn records_are_shipped_in_whole_frames() {
        let recs = produce(120, 36, &[b'\n'; 4000]);
        let (mut out, mut wrote) = (Vec::new(), Vec::new());
        ship(&recs, &mut out, &mut |b| wrote.push(b.to_vec()));
        assert!(wrote.len() > 1 && out.is_empty());
        let mut again = Vec::new();
        for b in &wrote {
            let mut dec = wire::FrameDecoder::new();
            dec.push(b);
            while let Some(f) = dec.next_frame() {
                let (tag, payload) = f.unwrap();
                again.push(wire::parse_record(tag, &payload).unwrap());
            }
        }
        assert_eq!(again, recs, "each write ends with a frame");
    }

    #[test]
    fn feed_into_ships_each_capped_scrolloff_so_a_chunk_never_piles_them_up() {
        // B2-F4: `ESC [ 36 S` x N in ONE chunk. With a shipping sink, `out`
        // never holds more than one capped ScrollOff (plus the small records
        // between); with the plain `feed` everything accumulates.
        let mut vt = Vt::new(8, 36);
        vt.set_capture_events(true);
        let mut prod = Producer::new(&vt);
        let cap = prod.scroll_cap();
        let mut chunk = Vec::new();
        for _ in 0..400 {
            chunk.extend_from_slice(b"\x1b[36S");
        }
        let mut out = Vec::new();
        let mut shipped_rows = 0usize;
        let mut peak_rows_in_out = 0usize;
        prod.feed_into(&mut vt, &chunk, &mut out, &mut |o: &[Record]| {
            let held: usize = o
                .iter()
                .map(|r| match r {
                    Record::ScrollOff { rows, .. } => rows.len(),
                    _ => 0,
                })
                .sum();
            peak_rows_in_out = peak_rows_in_out.max(held);
            shipped_rows += held;
        });
        let tail: usize = out
            .iter()
            .map(|r| match r {
                Record::ScrollOff { rows, .. } => rows.len(),
                _ => 0,
            })
            .sum();
        assert_eq!(
            shipped_rows + tail,
            400 * 36,
            "every scrolled row is delivered once"
        );
        // The shipping contract: the sink fires once the held cells reach the
        // accumulator bound, so it sees at most the bound plus the record
        // that crossed it (one capped ScrollOff).
        let bound_rows = SCROLL_ACC_BYTES / core::mem::size_of::<Cell>() / 8;
        assert!(
            peak_rows_in_out <= bound_rows + cap,
            "the sink saw {} rows at once; the bound is {} rows plus one capped record ({})",
            peak_rows_in_out,
            bound_rows,
            cap
        );
        assert!(shipped_rows > 0, "the sink ran (the chunk exceeds one cap)");

        // Control: plain `feed` accumulates the whole chunk in `out`.
        let mut vt2 = Vt::new(8, 36);
        vt2.set_capture_events(true);
        let mut prod2 = Producer::new(&vt2);
        let mut all = Vec::new();
        prod2.feed(&mut vt2, &chunk, &mut all);
        let held: usize = all
            .iter()
            .map(|r| match r {
                Record::ScrollOff { rows, .. } => rows.len(),
                _ => 0,
            })
            .sum();
        assert_eq!(held, 400 * 36);
    }

    #[test]
    fn feed_into_ships_alt_screen_full_diffs_too() {
        // Round-3 F1: the shipping bound is per HELD CELLS, not per record
        // class -- 256 alt-screen toggle pairs in ONE chunk are 512 full
        // diffs, and each must leave the heap as it forms.
        let mut vt = Vt::new(128, 36);
        vt.set_capture_events(true);
        let mut prod = Producer::new(&vt);
        let screen = 128 * 36;
        let bound = SCROLL_ACC_BYTES / core::mem::size_of::<Cell>();
        let mut chunk = Vec::new();
        for _ in 0..256 {
            chunk.extend_from_slice(b"\x1b[?1049h\x1b[?1049l");
        }
        let mut out = Vec::new();
        let mut peak = 0usize;
        let mut shipped = 0usize;
        prod.feed_into(&mut vt, &chunk, &mut out, &mut |o: &[Record]| {
            let held = cells_in(o);
            peak = peak.max(held);
            shipped += held;
        });
        let tail = cells_in(&out);
        assert_eq!(
            shipped + tail,
            512 * screen,
            "every full diff is delivered once"
        );
        assert!(
            peak <= bound + screen,
            "the sink saw {} cells at once; the bound is {} plus one screen ({})",
            peak,
            bound,
            screen
        );
        // Control: plain `feed` accumulates all 512 screens.
        let mut vt2 = Vt::new(128, 36);
        vt2.set_capture_events(true);
        let mut prod2 = Producer::new(&vt2);
        let mut all = Vec::new();
        prod2.feed(&mut vt2, &chunk, &mut all);
        assert_eq!(cells_in(&all), 512 * screen);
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
        vt.resize(96, 20);
        prod.drain_pending(&mut vt, &mut out);
        prod.resized(&vt, &mut out);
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
        vt.resize(8, 2);
        prod.drain_pending(&mut vt, &mut out);
        prod.resized(&vt, &mut out);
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
        vt.resize(4, 3); // the compositor grew the tile
        p.resized(&vt, &mut out);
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
