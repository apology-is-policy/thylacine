// Helix-modal selection, v0 (HALCYON.md section 4: Esc -> normal mode,
// navigate/select/yank anywhere in read-only scrollback, `i` back to the
// writable prompt). LINE-WISE in v0: the flat address space is every
// visible text row -- each Line item, and each TABLE ROW as one row (its
// yank text is the cells joined by two spaces -- the plain realization
// re-derived). Cell/glyph-granular selection over mixed metrics is the
// recorded refinement; the model here already addresses (block, item,
// row), so narrowing to columns later extends rather than replaces.

use alloc::string::String;
use alloc::vec::Vec;

use crate::transcript::{Item, ScrolledRow, Transcript};

/// One selectable row: `block` indexes the frozen deque (usize::MAX = the
/// open block), `item` the block's items, `row` the table row (usize::MAX
/// for a plain line).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct FlatRow {
    pub block: usize,
    pub item: usize,
    pub row: usize,
}

/// H-4d: the `FlatRow.block` of a LIVE GRID row -- the virtual trailing
/// block (HALCYON 14.11.5); `item` is the row of the screen, which begins behind
/// the grid's rows that have arrived (`Transcript::rows_here`), `row` is `usize::MAX`.
/// Its runs come from the tile's cell spans (`Tile::grid_runs`), not the
/// transcript.
pub const GRID_BLOCK: usize = usize::MAX - 1;

/// The rows a Normal-mode cursor walks, oldest first: the transcript's text
/// rows, then `grid` rows of the screen (the virtual trailing block) in a tile.
/// A count for each block and no entry for a row, so a long history needs no
/// memory here that its budget does not see. A row is named by its place, and
/// found in the transcript the counts were taken of; of one that has moved
/// since, a stale list finds another row or none (`refresh`).
#[derive(Default)]
pub struct Rows {
    /// The rows up to the end of each frozen block.
    ends: Vec<usize>,
    /// The transcript's rows: those and the open block's.
    hist: usize,
    grid: usize,
}

impl Rows {
    pub fn of(t: &Transcript, grid: usize) -> Rows {
        let mut rows = Rows::default();
        rows.count(t, grid);
        rows
    }

    fn count(&mut self, t: &Transcript, grid: usize) {
        self.ends.clear();
        let mut n = 0;
        self.ends.extend(t.frozen_blocks().iter().map(|b| {
            n += b.flat_rows();
            n
        }));
        self.hist = n + t.open_block().flat_rows();
        self.grid = grid;
    }

    pub fn len(&self) -> usize {
        self.hist + self.grid
    }

    pub fn is_empty(&self) -> bool {
        self.len() == 0
    }

    /// How many of the rows are the transcript's.
    pub fn hist(&self) -> usize {
        self.hist
    }

    /// The row at `i`.
    pub fn get(&self, t: &Transcript, i: usize) -> Option<FlatRow> {
        if let Some(g) = i.checked_sub(self.hist) {
            return (g < self.grid).then(|| grid_row(g));
        }
        let bi = self.ends.partition_point(|&end| end <= i);
        let before = bi.checked_sub(1).map_or(0, |b| self.ends[b]);
        let block = if bi < self.ends.len() { bi } else { usize::MAX };
        let mut left = i - before;
        for (item, it) in items_of(t, block)?.iter().enumerate() {
            let n = it.flat_rows();
            if left < n {
                return Some(FlatRow { block, item, row: row_of(it, left) });
            }
            left -= n;
        }
        None
    }

    /// The rows from `lo` to `hi`, both among them.
    pub fn within<'a>(&'a self, t: &'a Transcript, lo: usize, hi: usize) -> impl Iterator<Item = FlatRow> + 'a {
        core::iter::successors(self.get(t, lo), move |&fr| self.next_to(t, fr, true)).take(hi.saturating_sub(lo) + 1)
    }

    /// The row after (`forward`) or before `fr`.
    pub fn next_to(&self, t: &Transcript, fr: FlatRow, forward: bool) -> Option<FlatRow> {
        let frozen = t.frozen_blocks().len();
        let mut block = fr.block;
        // From where in the block's items the search goes on: past the end, or none left before.
        let mut from = fr.item;
        if fr.block == GRID_BLOCK {
            if forward {
                return (fr.item + 1 < self.grid).then(|| grid_row(fr.item + 1));
            }
            if let Some(g) = fr.item.checked_sub(1) {
                return Some(grid_row(g));
            }
            block = usize::MAX;
            from = items_of(t, block)?.len();
        } else {
            let it = items_of(t, block)?.get(fr.item)?;
            if fr.row != usize::MAX {
                let row = if forward { Some(fr.row + 1).filter(|&r| r < it.flat_rows()) } else { fr.row.checked_sub(1) };
                if let Some(row) = row {
                    return Some(FlatRow { row, ..fr });
                }
            }
            from += usize::from(forward);
        }
        loop {
            let items = items_of(t, block)?;
            let found = if forward {
                items.iter().enumerate().skip(from).find(|(_, it)| it.flat_rows() > 0)
            } else {
                items.iter().enumerate().take(from).rev().find(|(_, it)| it.flat_rows() > 0)
            };
            if let Some((item, it)) = found {
                let k = if forward { 0 } else { it.flat_rows() - 1 };
                return Some(FlatRow { block, item, row: row_of(it, k) });
            }
            block = match (forward, block) {
                (true, usize::MAX) => return (self.grid > 0).then(|| grid_row(0)),
                (true, b) if b + 1 < frozen => b + 1,
                (true, _) => usize::MAX,
                (false, usize::MAX) => frozen.checked_sub(1)?,
                (false, b) => b.checked_sub(1)?,
            };
            from = if forward { 0 } else { usize::MAX };
        }
    }
}

fn grid_row(item: usize) -> FlatRow {
    FlatRow { block: GRID_BLOCK, item, row: usize::MAX }
}

fn items_of(t: &Transcript, block: usize) -> Option<&[Item]> {
    if block == usize::MAX {
        Some(&t.open_block().items)
    } else {
        t.frozen_blocks().get(block).map(|b| &b.items[..])
    }
}

/// The `FlatRow.row` of an item's row `k`. As many rows per item as
/// `Item::flat_rows` says -- the rule the transcript counts its dropped rows
/// by, so a rebase and the counts agree. A table addresses its rows; a line, a
/// `pre` (PL-1b: one unit, though its laid lines each name their own) and an
/// inline image (I-47: addressable for the obj-verb menu) are one row each; a
/// rule has none.
fn row_of(item: &Item, k: usize) -> usize {
    if matches!(item, Item::Table(_)) {
        k
    } else {
        usize::MAX
    }
}

/// Bring a Normal-mode row list and its selection current with the
/// transcript: when it moved since `seq`, or the grid is another height,
/// count again (with those of `grid_rows` live-grid rows trailing that are not in
/// the transcript already, and at least the one that the next to come will be: a
/// tile's shape) and
/// rebase the selection. Both hosts call it before a key acts AND before a
/// frame paints -- a stale list indexes the wrong blocks. Returns the ends
/// the rebase could not follow on the grid (`Sel::rebase`).
pub fn refresh(
    t: &Transcript,
    grid_rows: Option<usize>,
    rows: &mut Rows,
    seq: &mut u64,
    sel: Option<&mut Sel>,
) -> (bool, bool) {
    let grid = grid_rows.map_or(0, |n| n.saturating_sub(t.rows_here()).max(1));
    if *seq == t.seq && rows.grid == grid {
        return (false, false);
    }
    *seq = t.seq;
    rows.count(t, grid);
    match sel {
        Some(s) => s.rebase(t, Stamp::of(t, rows), rows.len()),
        None => (false, false),
    }
}

/// The row's text (yank currency). A table row re-derives its plain
/// realization: cells joined by two spaces.
pub fn row_text(t: &Transcript, fr: FlatRow) -> String {
    let Some(items) = items_of(t, fr.block) else { return String::new() };
    match items.get(fr.item) {
        Some(Item::Line(l)) => l.cells.iter().map(|c| c.ch).collect(),
        Some(Item::Table(tb)) => match tb.rows.get(fr.row) {
            Some(row) => {
                let mut s = String::new();
                for (ci, cell) in row.iter().enumerate() {
                    if ci > 0 {
                        s.push_str("  ");
                    }
                    for c in cell.iter() {
                        s.push(c.ch);
                    }
                }
                s
            }
            None => String::new(),
        },
        // PL-1b: a pre yanks its literal content (lines joined by newlines --
        // the plain realization, verbatim).
        Some(Item::Pre(lines)) => {
            let mut s = String::new();
            for (i, l) in lines.iter().enumerate() {
                if i > 0 {
                    s.push('\n');
                }
                for c in l.cells.iter() {
                    s.push(c.ch);
                }
            }
            s
        }
        _ => String::new(),
    }
}

/// Where a flat list stood when a selection last looked: the transcript's
/// front-drop, grid-leaving, re-cut and repaint counters, and how many
/// leading rows were the transcript's (a tile's live-grid rows follow them).
#[derive(Clone, Copy, Default, PartialEq, Eq, Debug)]
pub struct Stamp {
    pub dropped: u64,
    pub scrolled: u64,
    pub rewraps: u64,
    pub repaints: u64,
    pub hist: usize,
}

impl Stamp {
    pub fn of(t: &Transcript, rows: &Rows) -> Stamp {
        Stamp {
            dropped: t.rows_dropped(),
            scrolled: t.first_row(),
            rewraps: t.rewraps(),
            repaints: t.repaints(),
            hist: rows.hist,
        }
    }
}

/// The selection state over a flat row list. The cursor is a flat index;
/// `anchor` is Some while extending (`v`).
///
/// A host moves it by `go`, `mv` and `pick` alone, so no run stays behind on a
/// row that is not its own.
pub struct Sel {
    pub(crate) cursor: usize,
    pub(crate) anchor: Option<usize>,
    /// H-3c: the selected obj run on the cursor row (its obj index), or
    /// none. Cleared by every row motion; set by `w`/`b` (menu::step_run).
    pub(crate) obj: Option<u16>,
    /// The list took the selected run away, and nothing has been chosen since:
    /// what the last frame marked is not what the cursor's row begins with.
    lost: bool,
    /// The flat list the indices were last current against.
    at: Stamp,
}

impl Sel {
    /// A cursor at flat row `cursor` of the list `at` describes.
    pub fn at(cursor: usize, at: Stamp) -> Sel {
        Sel {
            cursor,
            anchor: None,
            obj: None,
            lost: false,
            at,
        }
    }

    pub fn cursor(&self) -> usize {
        self.cursor
    }

    /// The selected run.
    pub fn run(&self) -> Option<u16> {
        self.obj
    }

    pub fn lost_its_run(&self) -> bool {
        self.lost
    }

    /// Whether the selection is being extended.
    pub fn extends(&self) -> bool {
        self.anchor.is_some()
    }

    /// The cursor's row alone again.
    pub fn collapse(&mut self) {
        self.anchor = None;
    }

    /// A fresh cursor at the newest row.
    pub fn at_end(flat_len: usize, at: Stamp) -> Sel {
        Sel::at(flat_len.saturating_sub(1), at)
    }

    /// Follow the transcript to a fresh flatten. The indices are positions.
    /// A transcript row moves only when rows go from the FRONT (the budget,
    /// a forget), up by what went. A live-grid row that stays on the screen
    /// moves up one per row that has left it -- as the row arrives here, for
    /// the screen's rows are counted behind it from then on, and not again at
    /// the repaint that shows it gone -- (down one per
    /// row a resize's repaint brought back); one that left the grid is found
    /// where its text went -- the history row its line joined (a wrapped
    /// line's halves join one row; a clear moves the screen into history), or
    /// the grid's first row, where its line goes on, while the line is held
    /// (a program that rewrites that row first leaves the half a row of its
    /// own, and the selection on the first row, as on any row rewritten in
    /// place). A selection whose row went moves to the oldest row that
    /// remains; one whose grid row left the grid drops its run (a grid run's
    /// key is no obj index). While a re-cut is unsettled, grid rows keep
    /// their places: the rows arriving were cut at other widths, so their
    /// count is no distance, and a run goes at the first repaint. Returns the
    /// ends -- the cursor, the anchor -- on a grid row this cannot follow:
    /// across a re-cut or the repaint that settles it, pushed past the grid's
    /// last row by a repaint (the producer cut that row off), or counted as
    /// gone before its row arrived; the caller starts them again at the
    /// prompt.
    pub fn rebase(&mut self, t: &Transcript, now: Stamp, flat_len: usize) -> (bool, bool) {
        let was = core::mem::replace(&mut self.at, now);
        let recut = was.rewraps != now.rewraps;
        let held = !recut && now.rewraps % 2 == 1;
        let dropped =
            usize::try_from(now.dropped.saturating_sub(was.dropped)).unwrap_or(usize::MAX);
        let scrolled =
            usize::try_from(now.scrolled.saturating_sub(was.scrolled)).unwrap_or(usize::MAX);
        // Rows counted as gone can come back: a resize's repaint settled the
        // rows the producer kept, and every grid row sits that much lower.
        let back =
            usize::try_from(was.scrolled.saturating_sub(now.scrolled)).unwrap_or(usize::MAX);
        // Where row p's text is now (None: its row went), whether its run
        // goes (its row left the grid, or the grid moved under a held row),
        // and whether it is a grid row this cannot follow.
        let follow = |p: usize| -> (Option<usize>, bool, bool) {
            if p < was.hist {
                return (p.checked_sub(dropped), false, false);
            }
            let g = p - was.hist;
            if recut || held {
                let repainted = now.repaints != was.repaints;
                return (Some(now.hist.saturating_add(g)), held && repainted, recut);
            }
            if back > 0 {
                let r = now.hist.saturating_add(g).saturating_add(back);
                return (Some(r), false, r >= flat_len);
            }
            if g >= scrolled {
                return (Some(now.hist + (g - scrolled)), false, false);
            }
            let row = match t.scrolled_row(was.scrolled + g as u64, now.hist) {
                ScrolledRow::History(r) => Some(r),
                ScrolledRow::Held => Some(now.hist),
                // Counted as gone before it arrived: no count says where its
                // text is.
                ScrolledRow::Ahead => return (Some(now.hist), true, true),
                ScrolledRow::Gone => None,
                // Older than the transcript remembers: as if each row it
                // scrolled became one history row.
                ScrolledRow::Unknown => p
                    .saturating_add(now.hist)
                    .checked_sub(was.hist.saturating_add(scrolled)),
            };
            (row, true, false)
        };
        let (c, drop_run, lost_c) = follow(self.cursor);
        match c {
            Some(c) => {
                if drop_run {
                    self.lose_run();
                }
                self.cursor = c;
            }
            None => {
                self.cursor = 0;
                self.lose_run();
            }
        }
        let mut lost_a = false;
        self.anchor = self.anchor.map(|a| {
            let (r, _, lost) = follow(a);
            lost_a = lost;
            r.unwrap_or(0)
        });
        self.clamp(flat_len);
        (lost_c, lost_a)
    }

    /// The live-grid row each end -- the cursor, the anchor -- is on, in the
    /// list the selection was last current against (None: a history row, or
    /// no anchor).
    pub fn grid_rows(&self) -> (Option<usize>, Option<usize>) {
        let on = |p: usize| p.checked_sub(self.at.hist);
        (on(self.cursor), self.anchor.and_then(on))
    }

    /// Put each end `rows` names on that grid row of the list the selection
    /// is current against: a reflow slid the window under the text it is on.
    pub fn slide(&mut self, rows: (Option<usize>, Option<usize>), flat_len: usize) {
        if let Some(g) = rows.0 {
            self.cursor = self.at.hist.saturating_add(g);
        }
        if let (Some(g), Some(a)) = (rows.1, self.anchor.as_mut()) {
            *a = self.at.hist.saturating_add(g);
        }
        self.clamp(flat_len);
    }

    /// Start each end `ends` names again on grid row `crow` of the list the
    /// selection is current against: a reflow took the text such an end was
    /// on off its row.
    pub fn regrid(&mut self, ends: (bool, bool), crow: usize, flat_len: usize) {
        let row = self.at.hist.saturating_add(crow);
        if ends.0 {
            self.cursor = row;
            self.lose_run();
        }
        if ends.1 {
            if let Some(a) = self.anchor.as_mut() {
                *a = row;
            }
        }
        self.clamp(flat_len);
    }

    /// Rows inserted at flat index `at` (the console's placed image, which
    /// freezes in front of the open block's rows): every selected row at or
    /// past it moves down with its content, and the transcript's share of
    /// the list grows by what came.
    pub fn shift_from(&mut self, at: usize, n: usize) {
        if at <= self.at.hist {
            self.at.hist = self.at.hist.saturating_add(n);
        }
        if self.cursor >= at {
            self.cursor = self.cursor.saturating_add(n);
        }
        if let Some(a) = self.anchor.as_mut() {
            if *a >= at {
                *a = a.saturating_add(n);
            }
        }
    }

    /// Clamp into a (possibly shorter) flat list -- a bound, not an
    /// identity: after a front drop only `rebase` keeps the SAME row.
    pub fn clamp(&mut self, flat_len: usize) {
        if self.cursor >= flat_len {
            self.cursor = flat_len.saturating_sub(1);
            self.lose_run();
        }
        if flat_len == 0 {
            self.anchor = None;
            return;
        }
        if let Some(a) = self.anchor {
            if a >= flat_len {
                self.anchor = Some(flat_len - 1);
            }
        }
    }

    /// Put the cursor on flat row `row`. The selected run was the old row's.
    pub fn go(&mut self, row: usize) {
        (self.cursor, self.obj, self.lost) = (row, None, false);
    }

    /// Select the run `obj` of flat row `row`.
    pub fn pick(&mut self, row: usize, obj: u16) {
        (self.cursor, self.obj, self.lost) = (row, Some(obj), false);
    }

    /// The row that had the selected run is gone, or is part of another.
    fn lose_run(&mut self) {
        self.lost |= self.obj.take().is_some();
    }

    pub fn mv(&mut self, delta: i32, flat_len: usize) {
        let c = self.cursor as i64 + delta as i64;
        self.go(c.clamp(0, (flat_len as i64 - 1).max(0)) as usize);
    }

    pub fn toggle_anchor(&mut self) {
        self.anchor = match self.anchor {
            Some(_) => None,
            None => Some(self.cursor),
        };
    }

    /// The selected inclusive range (cursor alone when no anchor).
    pub fn range(&self) -> (usize, usize) {
        match self.anchor {
            Some(a) if a <= self.cursor => (a, self.cursor),
            Some(a) => (self.cursor, a),
            None => (self.cursor, self.cursor),
        }
    }

    /// Yank the selected rows' text, newline-joined (+ trailing newline --
    /// line-wise yank pastes as whole lines, the vim/helix convention).
    pub fn yank(&self, t: &Transcript, rows: &Rows) -> String {
        let (lo, hi) = self.range();
        let mut s = String::new();
        for fr in rows.within(t, lo, hi) {
            s.push_str(&row_text(t, fr));
            s.push('\n');
        }
        s
    }
}

/// Every row, spelled out: what the counts stand for.
#[cfg(test)]
pub(crate) fn flatten(t: &Transcript, grid_rows: usize) -> Vec<FlatRow> {
    let mut out = Vec::new();
    let frozen = t.frozen_blocks().iter().enumerate();
    for (block, b) in frozen.chain([(usize::MAX, t.open_block())]) {
        for (item, it) in b.items.iter().enumerate() {
            let table = matches!(it, Item::Table(_));
            out.extend((0..it.flat_rows()).map(|r| FlatRow { block, item, row: if table { r } else { usize::MAX } }));
        }
    }
    out.extend((0..grid_rows).map(grid_row));
    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::transcript::Transcript;
    use beacon::wire::{self, Op};

    fn corpus() -> Transcript {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        let mut buf = alloc::vec::Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "prompt")]);
        buf.extend_from_slice(b"$ ls\n");
        wire::close(&mut buf, Op::Zone);
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        wire::open(&mut buf, Op::Table, &[("cols", "lr"), ("hdr", "1")]);
        for (a, b2) in [("NAME", "SIZE"), ("version", "42")] {
            wire::open(&mut buf, Op::Row, &[]);
            wire::open(&mut buf, Op::Cell, &[]);
            buf.extend_from_slice(a.as_bytes());
            wire::close(&mut buf, Op::Cell);
            wire::open(&mut buf, Op::Cell, &[]);
            buf.extend_from_slice(b2.as_bytes());
            wire::close(&mut buf, Op::Cell);
            wire::close(&mut buf, Op::Row);
            buf.extend_from_slice(b"\n");
        }
        wire::close(&mut buf, Op::Table);
        buf.extend_from_slice(b"done\n");
        wire::close(&mut buf, Op::Zone);
        t.feed(&buf);
        t
    }

    /// The counts against the list they stand for: each row by its place, each
    /// step from one to the next and back, and none past either end.
    #[test]
    fn a_count_for_each_block_finds_every_row() {
        let empty = Transcript::new(vt::BONFIRE);
        for t in [&empty, &corpus(), &crate::layout::tests::rich_transcript()] {
            for grid in [0, 1, 5] {
                let (all, rows) = (flatten(t, grid), Rows::of(t, grid));
                assert_eq!((rows.len(), rows.hist()), (all.len(), all.len() - grid));
                assert_eq!(rows.is_empty(), all.is_empty());
                for (i, &fr) in all.iter().enumerate() {
                    assert_eq!(rows.get(t, i), Some(fr), "row {i}");
                    assert_eq!(rows.next_to(t, fr, true), all.get(i + 1).copied(), "after row {i}");
                    assert_eq!(rows.next_to(t, fr, false), i.checked_sub(1).map(|i| all[i]), "before row {i}");
                }
                assert_eq!(rows.get(t, all.len()), None);
                for (lo, hi) in [(0, 0), (1, 3), (2, usize::MAX - 1), (3, 1)] {
                    let want: Vec<FlatRow> = all.iter().copied().skip(lo).take(hi.saturating_sub(lo).max(0) + 1).collect();
                    assert_eq!(rows.within(t, lo, hi).collect::<Vec<_>>(), want);
                }
            }
        }
    }

    #[test]
    fn flatten_counts_lines_and_table_rows() {
        let t = corpus();
        let flat = Rows::of(&t, 0);
        // prompt "$ ls" + 2 table rows + "done" = 4 rows.
        assert_eq!(flat.len(), 4);
        assert_eq!(flat.get(&t, 1).unwrap().row, 0, "table rows address by row");
        assert_eq!(flat.get(&t, 2).unwrap().row, 1);
    }

    #[test]
    fn yank_spans_blocks_and_rederives_table_rows() {
        let t = corpus();
        let flat = Rows::of(&t, 0);
        let mut sel = Sel::at_end(flat.len(), Stamp::of(&t, &flat));
        assert_eq!(sel.cursor, 3);
        sel.mv(-3, flat.len());
        sel.toggle_anchor();
        sel.mv(3, flat.len());
        let y = sel.yank(&t, &flat);
        assert_eq!(y, "$ ls\nNAME  SIZE\nversion  42\ndone\n");
    }

    #[test]
    fn clamp_survives_growth_and_eviction() {
        let flat_len = 4usize;
        let mut sel = Sel::at_end(flat_len, Stamp::default());
        sel.toggle_anchor();
        sel.clamp(2);
        assert_eq!(sel.cursor, 1);
        assert_eq!(sel.anchor, Some(1));
        (sel.cursor, sel.obj) = (0, Some(5));
        sel.clamp(1);
        assert_eq!(sel.obj, Some(5), "its row is still there");
        sel.clamp(0);
        assert_eq!((sel.cursor, sel.obj, sel.lost), (0, None, true), "no row, and no run of one");
        assert_eq!(sel.anchor, None);
        sel.mv(-1, 0);
        assert_eq!(sel.cursor, 0, "empty list is inert");
    }

    #[test]
    fn a_run_does_not_go_along_with_the_cursor() {
        let mut s = Sel::at(4, Stamp::default());
        for (motion, to) in [(0, 0), (1, 9), (2, 3), (3, 5)] {
            (s.cursor, s.obj) = (4, Some(3));
            match motion {
                0 => s.go(0),
                1 => s.go(9),
                2 => s.mv(-1, 10),
                _ => s.mv(1, 10),
            }
            assert_eq!((s.cursor, s.obj), (to, None));
        }
        s.pick(4, 3);
        s.lose_run();
        assert_eq!((s.obj, s.lost), (None, true));
        s.lose_run();
        assert!(s.lost, "until something is chosen");
        s.go(4);
        assert!(!s.lost, "the row is");
        s.lose_run();
        assert!(!s.lost, "there was none to lose");
        s.mv(1, 0);
        assert_eq!(s.cursor, 0, "an empty list has its first place");
    }

    #[test]
    fn range_normalizes_direction() {
        let mut sel = Sel {
            cursor: 5,
            anchor: Some(2),
            obj: None,
            lost: false,
            at: Stamp::default(),
        };
        assert_eq!(sel.range(), (2, 5));
        sel.cursor = 1;
        assert_eq!(sel.range(), (1, 2));
        sel.anchor = None;
        assert_eq!(sel.range(), (1, 1));
    }

    // --- TC-1b: a selection survives rows dropped in front of it -----------

    /// `n` output zones from `from` on, each a two-row table and a line --
    /// three flat rows per zone.
    fn zones(t: &mut Transcript, from: usize, n: usize) {
        for z in from..from + n {
            let mut buf = alloc::vec::Vec::new();
            wire::open(&mut buf, Op::Zone, &[("k", "output")]);
            wire::open(&mut buf, Op::Table, &[("cols", "l")]);
            for r in 0..2 {
                wire::open(&mut buf, Op::Row, &[]);
                wire::open(&mut buf, Op::Cell, &[]);
                buf.extend_from_slice(alloc::format!("z{} r{}", z, r).as_bytes());
                wire::close(&mut buf, Op::Cell);
                wire::close(&mut buf, Op::Row);
                buf.extend_from_slice(b"\n");
            }
            wire::close(&mut buf, Op::Table);
            buf.extend_from_slice(alloc::format!("z{} end\n", z).as_bytes());
            wire::close(&mut buf, Op::Zone);
            t.feed(&buf);
        }
    }

    fn capped(blocks: usize) -> Transcript {
        Transcript::with_caps(
            libhalcyon::theme::daylight_palette(),
            blocks,
            1 << 20,
            10_000,
        )
    }

    #[test]
    fn the_transcript_counts_dropped_rows_as_flatten_counts_them() {
        let mut t = capped(3);
        zones(&mut t, 0, 3);
        let before = Rows::of(&t, 0).len();
        assert_eq!(before, 9, "three zones of a two-row table and a line");
        zones(&mut t, 3, 2);
        assert_eq!(t.rows_dropped(), 6, "the budget dropped two zones");
        assert_eq!(
            Rows::of(&t, 0).len(),
            before + 6 - 6,
            "and the flat list lost exactly its front"
        );
        let per_block: usize = t
            .frozen_blocks()
            .iter()
            .map(|b| b.flat_rows())
            .sum::<usize>()
            + t.open_block().flat_rows();
        assert_eq!(per_block, Rows::of(&t, 0).len(), "one row rule");
    }

    #[test]
    fn a_selection_keeps_its_rows_when_the_budget_evicts_in_front_of_them() {
        let mut t = capped(3);
        zones(&mut t, 0, 3);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, None, &mut flat, &mut seq, None);
        let mut sel = Sel::at_end(flat.len(), Stamp::of(&t, &flat));
        sel.mv(-2, flat.len());
        sel.toggle_anchor();
        sel.mv(1, flat.len());
        sel.obj = Some(1);
        let yank = sel.yank(&t, &flat);
        assert_eq!(yank, "z2 r0\nz2 r1\n");
        zones(&mut t, 3, 1);
        refresh(&t, None, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(
            sel.yank(&t, &flat),
            yank,
            "the same rows, not the ones three below"
        );
        assert_eq!(sel.obj, Some(1), "a row that stayed keeps its selected run");
    }

    #[test]
    fn a_selection_whose_row_was_dropped_moves_to_the_oldest_row_left() {
        let mut t = capped(3);
        zones(&mut t, 0, 3);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, None, &mut flat, &mut seq, None);
        let mut sel = Sel::at(1, Stamp::of(&t, &flat));
        sel.obj = Some(1);
        zones(&mut t, 3, 1);
        refresh(&t, None, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(sel.cursor, 0);
        assert_eq!(
            row_text(&t, flat.get(&t, 0).unwrap()),
            "z1 r0",
            "the oldest row that remains"
        );
        assert_eq!((sel.obj, sel.lost), (None, true), "a run on a row that went is not a run here");
    }

    #[test]
    fn a_forget_keeps_a_selected_grid_row_and_moves_a_history_one_to_the_top() {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        zones(&mut t, 0, 2);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, Some(4), &mut flat, &mut seq, None);
        assert_eq!(flat.len(), 6 + 4, "four live-grid rows trail six");
        let mut on_grid = Sel::at(flat.len() - 2, Stamp::of(&t, &flat));
        let mut in_history = Sel::at(2, Stamp::of(&t, &flat));
        t.forget(&alloc::collections::BTreeSet::new());
        refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut on_grid));
        in_history.rebase(&t, Stamp::of(&t, &flat), flat.len());
        assert_eq!(flat.len(), 4, "only the live grid remains");
        assert_eq!(
            flat.get(&t, on_grid.cursor).unwrap(),
            FlatRow {
                block: GRID_BLOCK,
                item: 2,
                row: usize::MAX
            },
            "the same grid row"
        );
        assert_eq!(
            in_history.cursor, 0,
            "a row the forget took: the first row left"
        );
    }

    #[test]
    fn a_placed_image_lands_in_front_of_the_open_rows_and_the_selection_follows() {
        // The console's one mid-list insert: `inject_image` freezes in front
        // of the open block's rows, and the renderer shifts the selection.
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        zones(&mut t, 0, 1);
        let mut buf = alloc::vec::Vec::new();
        wire::open(&mut buf, Op::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"live 1\nlive 2\n");
        t.feed(&buf);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, None, &mut flat, &mut seq, None);
        let mut sel = Sel::at(4, Stamp::of(&t, &flat));
        assert_eq!(row_text(&t, flat.get(&t, sel.cursor).unwrap()), "live 2");
        let at = t
            .frozen_blocks()
            .iter()
            .map(|b| b.flat_rows())
            .sum::<usize>();
        assert!(t.inject_image(1, 1, alloc::vec![0]));
        sel.shift_from(at, 1);
        // More output before the next paint: the newest row is no longer the
        // selected one, so no clamp can land it by luck.
        t.feed(b"live 3\n");
        refresh(&t, None, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(
            row_text(&t, flat.get(&t, sel.cursor).unwrap()),
            "live 2",
            "the selection moved with its row"
        );
    }

    #[test]
    fn shift_from_moves_only_the_rows_at_or_past_the_insert() {
        let mut sel = Sel::at(5, Stamp::default());
        sel.toggle_anchor();
        sel.mv(-3, 10);
        sel.shift_from(4, 1);
        assert_eq!((sel.cursor, sel.anchor), (2, Some(6)));
    }

    fn cells_transcript() -> (Transcript, crate::transcript::SpanMap) {
        let mut t = Transcript::new(libhalcyon::theme::daylight_palette());
        t.set_cells_mode(true);
        (t, crate::transcript::SpanMap::new())
    }

    fn grid_row(text: &str) -> Vec<vt::Cell> {
        text.chars()
            .map(|ch| vt::Cell {
                ch,
                fg: 0,
                bg: 0,
                attrs: 0,
                span: 0,
            })
            .collect()
    }

    const G0: FlatRow = FlatRow {
        block: GRID_BLOCK,
        item: 0,
        row: usize::MAX,
    };

    #[test]
    fn a_grid_row_selection_follows_its_content_through_a_wrapped_scroll() {
        // A history row, then three rows leave a four-row grid: the two halves
        // of a soft-wrapped line, which join as ONE history row, and a plain
        // line.
        let (mut t, spans) = cells_transcript();
        t.push_scrolled_rows(&[grid_row("before")], &[false], &spans);
        t.note_grid_moved();
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, Some(4), &mut flat, &mut seq, None);
        assert_eq!(flat.len(), 1 + 4);
        let at = Stamp::of(&t, &flat);
        let mut head = Sel::at(1, at);
        head.obj = Some(1);
        let mut tail = Sel::at(2, at);
        let mut stays = Sel::at(4, at);
        stays.obj = Some(1);
        t.push_scrolled_rows(
            &[
                grid_row("long line "),
                grid_row("continued"),
                grid_row("plain"),
            ],
            &[true, false, false],
            &spans,
        );
        // The screen begins behind the rows that arrived, and an end is on its
        // text at once; the repaint that shows them gone moves nothing.
        refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut head));
        assert_eq!(flat.len(), 3 + 1, "one row of four is left on the screen until the repaint");
        tail.rebase(&t, Stamp::of(&t, &flat), flat.len());
        stays.rebase(&t, Stamp::of(&t, &flat), flat.len());
        let ends = [head.cursor, tail.cursor, stays.cursor];
        t.note_grid_moved();
        refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut head));
        tail.rebase(&t, Stamp::of(&t, &flat), flat.len());
        stays.rebase(&t, Stamp::of(&t, &flat), flat.len());
        assert_eq!([head.cursor, tail.cursor, stays.cursor], ends, "the repaint moves none");
        assert_eq!(
            flat.len(),
            3 + 4,
            "before, the joined line, plain; then the grid"
        );
        assert_eq!(
            row_text(&t, flat.get(&t, head.cursor).unwrap()),
            "long line continued",
            "the first half's line, not the one before it"
        );
        assert_eq!((head.obj, head.lost), (None, true), "a grid run's key names nothing in history");
        assert!(!tail.lost, "none was selected there");
        assert_eq!(row_text(&t, flat.get(&t, tail.cursor).unwrap()), "long line continued");
        assert_eq!(
            flat.get(&t, stays.cursor).unwrap(), G0,
            "the same content, now on grid row 0"
        );
        assert_eq!(stays.obj, Some(1), "a grid row that stayed keeps its run");
    }

    #[test]
    fn a_held_half_rides_the_grids_first_row_until_its_line_is_done() {
        let (mut t, spans) = cells_transcript();
        t.push_scrolled_rows(&[grid_row("before")], &[false], &spans);
        t.note_grid_moved();
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(1, Stamp::of(&t, &flat));
        // Grid row 0 leaves as half a line: its line goes on at the new row 0.
        t.push_scrolled_rows(&[grid_row("head ")], &[true], &spans);
        t.note_grid_moved();
        refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 1 + 4, "a held half is no row yet");
        assert_eq!(flat.get(&t, sel.cursor).unwrap(), G0, "on the row its line goes on in");
        // Row 0 restarts: the half is a line of its own. No grid row moved,
        // but the list grew, and it must be re-read.
        t.flush_scroll_pending(&spans);
        refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 2 + 4, "the flushed half is a history row");
        assert_eq!(row_text(&t, flat.get(&t, 1).unwrap()).trim_end(), "head");
        assert_eq!(flat.get(&t, sel.cursor).unwrap(), G0, "still on the grid's first row");
    }

    #[test]
    fn a_grid_row_counted_gone_before_it_arrived_is_reported() {
        // A reflow drops two rows no ScrollOff has brought: a count that
        // moved past a row not here yet places no end on it.
        let (mut t, spans) = cells_transcript();
        t.push_scrolled_rows(&[grid_row("before")], &[false], &spans);
        t.note_grid_moved();
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, Some(4), &mut flat, &mut seq, None);
        let mut sel = Sel::at(2, Stamp::of(&t, &flat));
        let g1 = FlatRow {
            block: GRID_BLOCK,
            item: 1,
            row: usize::MAX,
        };
        assert_eq!(flat.get(&t, sel.cursor).unwrap(), g1, "premise: the cursor is on grid row 1");
        t.note_grid_shed(2);
        let lost = refresh(&t, Some(4), &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(lost, (true, false), "reported, not placed on the grid's first row");
    }

    #[test]
    fn a_budget_reshare_refreshes_the_list() {
        // A new tile shrinks this one's share: every block but the newest goes
        // at once, with no output to announce it.
        let mut t = capped(10);
        zones(&mut t, 0, 3);
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, None, &mut flat, &mut seq, None);
        let mut sel = Sel::at(6, Stamp::of(&t, &flat));
        assert_eq!(row_text(&t, flat.get(&t, sel.cursor).unwrap()), "z2 r0");
        t.set_max_cost(1);
        refresh(&t, None, &mut flat, &mut seq, Some(&mut sel));
        assert_eq!(flat.len(), 3, "the newest zone alone");
        assert_eq!(row_text(&t, flat.get(&t, sel.cursor).unwrap()), "z2 r0");
    }

    #[test]
    fn refresh_rereads_the_list_when_the_grid_changes_height() {
        let t = Transcript::new(libhalcyon::theme::daylight_palette());
        let (mut flat, mut seq) = (Rows::default(), u64::MAX);
        refresh(&t, Some(4), &mut flat, &mut seq, None);
        assert_eq!(flat.len(), 4);
        refresh(&t, Some(6), &mut flat, &mut seq, None);
        assert_eq!(flat.len(), 6, "no transcript change, but a taller grid");
    }
}
