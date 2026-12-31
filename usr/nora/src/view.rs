// nora::view -- render the editor into a kaua Buffer (pure, host-testable).
//
// `render` lays the screen out as a text region above a one-row status/command
// line, paints the gutter (line numbers), the visible text (control chars
// shown as a single space -- tab-to-tabstop expansion is a seam), the visual
// selection, and the status bar, then returns the on-screen cursor `(x, y)`
// the binary hands to `Terminal::set_cursor`. It reads kaua's pure layers only
// (Buffer / Layout / widgets / style) -- no terminal, no I/O.

use alloc::format;
use alloc::string::String;

use kaua::buffer::{Buffer, Cell};
use kaua::layout::{Constraint, Layout};
use kaua::rect::Rect;
use kaua::style::{Color, Style};
use kaua::widget::{
    Block, List, Mark, Row, Scrollbar, Span, StatusLine, Table, Tabs, Tree, TreeRow,
    Widget,
};

use crate::cells;
use crate::debug::DebugView;
use crate::diag::Severity as DiagSeverity;
use crate::editor::{DashPane, Editor, Mode};
use crate::syntax::HlClass;
use crate::text::Pos;
use crate::theme;
use crate::wrap;

/// Floor sidebar width (NORA-IDE-UX section 2.3): the three debug tiles.
const SIDEBAR_W: u16 = 28;
/// Floor Console height (a Tabs strip + a few scrollback rows).
const CONSOLE_H: u16 = 7;
/// Below this the dashboard would crush the editor -- fall back to full-width
/// (the debug data still reaches the status line + `:bt`).
const DASH_MIN_W: u16 = 50;
const DASH_MIN_H: u16 = 14;

/// Most rows a hover popup may occupy. A gopls hover on a documented symbol
/// can run to a screenful; the box exists to answer "what is this", not to
/// replace the editor, and it is bounded so it can never bury the code the
/// question was about.
const HOVER_ROWS: usize = 8;
/// Most candidates the completion popup shows at once (it scrolls).
const COMPLETION_ROWS: usize = 10;

/// The text-region layout for `area`: `(gutter_w, text_width, text_height)`.
/// The single source of geometry shared by `render` and `Editor::scroll_to`
/// (they must agree on the text width or the wrapped cursor desyncs).
pub fn text_metrics(area: Rect, line_count: usize, tabs: bool) -> (u16, u16, usize) {
    let body = body_area(area, tabs);
    let parts = Layout::vertical(&[Constraint::Min(1), Constraint::Length(1)]).split(body);
    let text_area = parts[0];
    let gutter_w = digits(line_count).max(3) + 1;
    let tw = text_area.width.saturating_sub(gutter_w);
    let th = text_area.height as usize;
    (gutter_w, tw, th)
}

/// The region below the optional top buffer-tab strip (the whole area when no
/// tabs). Shared by `render` and `text_metrics` so they agree on the geometry.
fn body_area(area: Rect, tabs: bool) -> Rect {
    if tabs {
        Layout::vertical(&[Constraint::Length(1), Constraint::Min(1)]).split(area)[1]
    } else {
        area
    }
}

/// The editor + optional debugger dashboard. When a debug session is live and
/// the terminal is roomy enough, the screen splits into `[editor | sidebar]`
/// over a full-width Console (NORA-IDE-UX section 2); otherwise the editor is
/// full-width (the existing behavior, byte-for-byte). Returns the cursor, which
/// stays in the editor at 8f-2a (per-pane cursors are 8f-2b).
pub fn render(ed: &Editor, area: Rect, buf: &mut Buffer) -> (u16, u16) {
    // Zoom (`[Space]d z`): the focused pane fills the whole area, hiding the
    // split. Only meaningful with a live session + a pushed view.
    if ed.debugging() && ed.dash().zoom {
        if let Some(dv) = ed.debug_view() {
            return render_zoomed(ed, dv, area, buf);
        }
    }
    match dash_split(ed, area) {
        Some(d) => {
            if let (Some(dv), Some(sb)) = (ed.debug_view(), d.sidebar) {
                render_sidebar(ed, dv, sb, buf);
            }
            if let (Some(dv), Some(cs)) = (ed.debug_view(), d.console) {
                render_console(ed, dv, cs, buf);
            }
            render_editor(ed, d.editor, buf)
        }
        None => render_editor(ed, area, buf),
    }
}

/// Zoom (`[Space]d z`): draw only the focused pane, filling `area`. A non-editor
/// pane returns a throwaway cursor -- it never painted an editor block, and the
/// binary hides the real cursor in Normal mode (`block_cursor`), so no cursor
/// shows over a zoomed tile. The editor pane keeps its own cursor.
fn render_zoomed(ed: &Editor, dv: &DebugView, area: Rect, buf: &mut Buffer) -> (u16, u16) {
    let d = ed.dash();
    match d.focus {
        DashPane::Editor => render_editor(ed, area, buf),
        DashPane::Variables => {
            render_variables(dv, area, true, d.var_sel, d.locals_expanded, buf);
            (area.x, area.y)
        }
        DashPane::CallStack => {
            render_call_stack(dv, area, true, d.stack_sel, buf);
            (area.x, area.y)
        }
        DashPane::Goroutines => {
            render_goroutines(dv, area, true, d.gor_sel, buf);
            (area.x, area.y)
        }
        DashPane::Console => {
            render_console(ed, dv, area, buf);
            (area.x, area.y)
        }
    }
}

/// The non-overlapping tiles of the dashboard split.
struct DashRects {
    editor: Rect,
    sidebar: Option<Rect>,
    console: Option<Rect>,
}

/// The dashboard split for `area`, or `None` when not debugging or the terminal
/// is too small (both mean "render the editor full-width"). The single source
/// of the split geometry, shared by `render` and `editor_area` so they agree.
fn dash_split(ed: &Editor, area: Rect) -> Option<DashRects> {
    if !ed.debugging() || area.width < DASH_MIN_W || area.height < DASH_MIN_H {
        return None;
    }
    let d = ed.dash();
    // The Console spans the bottom band only when shown (`[Space]d c`); otherwise
    // the main band reclaims its rows.
    let (main, console) = if d.show_console {
        let rows =
            Layout::vertical(&[Constraint::Min(1), Constraint::Length(CONSOLE_H)]).split(area);
        (rows[0], rows.get(1).copied())
    } else {
        (area, None)
    };
    // The sidebar takes the right column only when shown (`[Space]d v`);
    // otherwise the editor reclaims its width.
    let (editor, sidebar) = if d.show_sidebar {
        let cols =
            Layout::horizontal(&[Constraint::Min(1), Constraint::Length(SIDEBAR_W)]).split(main);
        (cols[0], cols.get(1).copied())
    } else {
        (main, None)
    };
    Some(DashRects {
        editor,
        sidebar,
        console,
    })
}

/// The editor's sub-rect for the current layout (== `area` when full-width).
/// The binary calls this for `text_metrics`/`scroll_to`, so the viewport width
/// it scrolls to matches the width `render` draws into (else the wrapped cursor
/// desyncs).
pub fn editor_area(ed: &Editor, area: Rect) -> Rect {
    // When zoomed, the focused pane fills `area`; if that pane is the editor its
    // viewport is the whole area (else the editor is not drawn and this is moot,
    // but `area` keeps `scroll_to` in bounds for the frame after un-zooming).
    if ed.debugging() && ed.dash().zoom {
        return area;
    }
    dash_split(ed, area).map(|d| d.editor).unwrap_or(area)
}

/// A dashboard tile frame: fill the background, draw the border + title (ember
/// when focused), and return the inner content rect.
fn tile(area: Rect, title: &str, focused: bool, buf: &mut Buffer) -> Rect {
    fill(buf, area, theme::blank());
    let block = Block::new()
        .title(title)
        .borders(true)
        .border_style(theme::tile_border(focused))
        .title_style(theme::tile_title(focused));
    let inner = block.inner(area);
    block.render(area, buf);
    inner
}

/// The right sidebar: Variables / Call Stack / Goroutines, stacked in equal
/// thirds. Each tile highlights its selected row + shows a scrollbar when it
/// overflows, but only the FOCUSED tile draws the row cursor (§2.3).
fn render_sidebar(ed: &Editor, dv: &DebugView, area: Rect, buf: &mut Buffer) {
    let d = ed.dash();
    let focus = d.focus;
    let tiles =
        Layout::vertical(&[Constraint::Fill, Constraint::Fill, Constraint::Fill]).split(area);
    render_variables(
        dv,
        tiles[0],
        focus == DashPane::Variables,
        d.var_sel,
        d.locals_expanded,
        buf,
    );
    if let Some(&r) = tiles.get(1) {
        render_call_stack(dv, r, focus == DashPane::CallStack, d.stack_sel, buf);
    }
    if let Some(&r) = tiles.get(2) {
        render_goroutines(dv, r, focus == DashPane::Goroutines, d.gor_sel, buf);
    }
}

/// The selection to pass a tile widget: `Some(clamped)` on the focused tile with
/// rows, `None` otherwise (an unfocused / empty tile shows no cursor).
fn tile_sel(focused: bool, sel: usize, len: usize) -> Option<usize> {
    if focused && len > 0 {
        Some(sel.min(len - 1))
    } else {
        None
    }
}

/// Compute the scroll offset that keeps `sel` visible in a `rows`-tall list
/// within `inner`, and -- when the content overflows the tile -- draw a
/// right-edge Scrollbar, returning the content rect one column narrower to
/// clear the bar. When it fits (or there is no selection) the offset is 0, no
/// bar, and the full inner rect. Stateless: a scrolled selection bottom-anchors
/// (it sits on the window's last row), which needs no stored offset.
fn scrollable(inner: Rect, rows: usize, sel: Option<usize>, buf: &mut Buffer) -> (Rect, usize) {
    let h = inner.height as usize;
    if inner.is_empty() || h == 0 || rows <= h {
        return (inner, 0);
    }
    let off = match sel {
        Some(s) => s.min(rows - 1).saturating_sub(h - 1).min(rows - h),
        None => 0,
    };
    Scrollbar::new(rows, h, off)
        .style(theme::tile_scroll_track())
        .thumb_style(theme::tile_scroll_thumb())
        .render(inner, buf);
    let content = Rect::new(inner.x, inner.y, inner.width.saturating_sub(1), inner.height);
    (content, off)
}

/// Variables: a `locals` group node (row 0) with the current frame's variable
/// tree beneath it. The host flattens the visible tree into `dv.locals`
/// (`name = value` + depth + expand state), so this builds the Kaua `TreeRow`s
/// directly -- the group at depth 0, each variable one level deeper -- rather
/// than reconstructing a `TreeItem` forest. `l`/`h` collapse the group or an
/// expandable row; `sel` indexes the flattened rows (group, then the visible
/// variables), highlighted only when `focused`.
fn render_variables(
    dv: &DebugView,
    area: Rect,
    focused: bool,
    sel: usize,
    expanded: bool,
    buf: &mut Buffer,
) {
    let inner = tile(area, " Variables ", focused, buf);
    let labels: alloc::vec::Vec<String> = dv
        .locals
        .iter()
        .map(|v| format!("{} = {}", v.name, v.value))
        .collect();
    let mut rows: alloc::vec::Vec<TreeRow> = alloc::vec::Vec::with_capacity(1 + labels.len());
    rows.push(TreeRow {
        depth: 0,
        mark: if expanded { Mark::Expanded } else { Mark::Collapsed },
        label: "locals",
        style: theme::tile_dim(),
    });
    if expanded {
        for (v, label) in dv.locals.iter().zip(labels.iter()) {
            rows.push(TreeRow {
                // Nest the frame's variables one level under the group.
                depth: v.depth + 1,
                mark: if !v.expandable {
                    Mark::Leaf
                } else if v.expanded {
                    Mark::Expanded
                } else {
                    Mark::Collapsed
                },
                label,
                style: theme::tile_text(),
            });
        }
    }
    let sel = tile_sel(focused, sel, rows.len());
    let (content, off) = scrollable(inner, rows.len(), sel, buf);
    Tree::new(&rows)
        .select(sel)
        .selected_style(theme::tile_selected())
        .offset(off)
        .render(content, buf);
}

/// Call Stack: `#idx func` and its `file:line`, top frame first, with the
/// cross-boundary `── kernel ──` divider (section 5). The DAP host lists the Go
/// frames first, then the kernel frames, so the first kernel frame is where the
/// ember divider goes and the rows beneath it dim. The divider is a visual-only
/// row: the selection (`sel`) is a *frame* index (`Enter` -> `SelectFrame`), so
/// navigation never lands on it -- the renderer maps a frame index to its
/// visible row past the divider.
fn render_call_stack(dv: &DebugView, area: Rect, focused: bool, sel: usize, buf: &mut Buffer) {
    let inner = tile(area, " Call Stack ", focused, buf);
    let fsel = tile_sel(focused, sel, dv.frames.len());
    // The user->kernel boundary: the count of leading Go frames (== the divider
    // row, when a kernel half follows).
    let n_go = dv.frames.iter().take_while(|f| !f.kernel).count();
    let has_div = n_go < dv.frames.len();
    let total = dv.frames.len() + has_div as usize;
    // A frame index -> its visible row (a kernel frame sits one past the divider).
    let to_row = |i: usize| if i >= n_go { i + has_div as usize } else { i };
    let row_sel = fsel.map(&to_row);
    let (content, off) = scrollable(inner, total, row_sel, buf);
    // Two columns: "#0 func" (fills the tile less the location) and the location.
    let loc_w = 12u16.min(content.width / 2);
    let name_w = content.width.saturating_sub(loc_w).saturating_sub(1);
    let cols = [name_w, loc_w];
    let cells: alloc::vec::Vec<[String; 2]> = dv
        .frames
        .iter()
        .enumerate()
        .map(|(i, f)| [format!("#{} {}", i, f.func), f.location.clone()])
        .collect();
    let refs: alloc::vec::Vec<[&str; 2]> =
        cells.iter().map(|c| [c[0].as_str(), c[1].as_str()]).collect();
    let mut rows: alloc::vec::Vec<Row> = alloc::vec::Vec::with_capacity(total);
    for (i, c) in refs.iter().enumerate() {
        if has_div && i == n_go {
            rows.push(Row::divider("kernel"));
        }
        let row = Row::new(&c[..]);
        rows.push(if dv.frames[i].kernel {
            row.style(theme::stack_kernel_frame())
        } else {
            row
        });
    }
    Table::new(&cols, &rows)
        .style(theme::tile_text())
        .divider_style(theme::stack_kernel_divider())
        .select(row_sel)
        .selected_style(theme::tile_selected())
        .offset(off)
        .render(content, buf);
}

/// Goroutines: `g<id>` and the debugger's one-line state.
fn render_goroutines(dv: &DebugView, area: Rect, focused: bool, sel: usize, buf: &mut Buffer) {
    let inner = tile(area, " Goroutines ", focused, buf);
    let sel = tile_sel(focused, sel, dv.goroutines.len());
    let (content, off) = scrollable(inner, dv.goroutines.len(), sel, buf);
    let id_w = 5u16.min(content.width);
    let state_w = content.width.saturating_sub(id_w).saturating_sub(1);
    let cols = [id_w, state_w];
    let cells: alloc::vec::Vec<[String; 2]> = dv
        .goroutines
        .iter()
        .map(|g| [format!("g{}", g.id), g.state.clone()])
        .collect();
    let refs: alloc::vec::Vec<[&str; 2]> =
        cells.iter().map(|c| [c[0].as_str(), c[1].as_str()]).collect();
    let rows: alloc::vec::Vec<Row> = refs.iter().map(|c| Row::new(&c[..])).collect();
    Table::new(&cols, &rows)
        .style(theme::tile_text())
        .select(sel)
        .selected_style(theme::tile_selected())
        .offset(off)
        .render(content, buf);
}

/// The bottom Console: a `[Program] Debug` tab strip, the current status line,
/// then the tail of the scrollback. The Program/Debug stream split (the real
/// pts vs the REPL) is 8f-2b/3; at 8f-2a both tabs show the unified log.
fn render_console(ed: &Editor, dv: &DebugView, area: Rect, buf: &mut Buffer) {
    let focused = ed.dash().focus == DashPane::Console;
    let inner = tile(area, " Console ", focused, buf);
    if inner.is_empty() {
        return;
    }
    // Row 0: the tab strip.
    Tabs::new(&["Program", "Debug"])
        .active(ed.dash().console_tab)
        .style(theme::tile_dim())
        .active_style(theme::tile_title(true))
        .render(inner, buf);
    // Row 1: the persistent status line (ember).
    if inner.height > 1 {
        let y = inner.y + 1;
        draw_text(buf, inner.x, y, inner.right(), &dv.status, theme::status_msg());
    }
    // Rows 2..: the tail of the scrollback.
    let body_h = inner.height.saturating_sub(2) as usize;
    if body_h > 0 && !dv.console.is_empty() {
        let first = dv.console.len().saturating_sub(body_h);
        let refs: alloc::vec::Vec<&str> =
            dv.console[first..].iter().map(|s| s.as_str()).collect();
        let body = Rect::new(inner.x, inner.y + 2, inner.width, body_h as u16);
        List::new(&refs).style(theme::tile_text()).render(body, buf);
    }
}

/// Render just the editor (gutter + text + overlays + status) into `area`. This
/// is the whole pre-8f-2 `render`; the dashboard calls it for the editor tile.
fn render_editor(ed: &Editor, area: Rect, buf: &mut Buffer) -> (u16, u16) {
    let tabs = ed.show_tabs();
    let body = body_area(area, tabs);
    let parts = Layout::vertical(&[Constraint::Min(1), Constraint::Length(1)]).split(body);
    let text_area = parts[0];
    let status_area = parts.get(1).copied().unwrap_or(text_area);
    let (gutter_w, tw, th) = text_metrics(area, ed.text.line_count(), tabs);

    // The buffer-tab strip occupies the top row when more than one buffer is open.
    if tabs {
        let tab_area =
            Layout::vertical(&[Constraint::Length(1), Constraint::Min(1)]).split(area)[0];
        render_tabs(ed, tab_area, buf);
    }

    fill(buf, text_area, theme::blank());

    if ed.wrap {
        render_wrapped(ed, text_area, gutter_w, tw, th, buf);
    } else {
        render_plain(ed, text_area, gutter_w, tw, th, buf);
    }

    render_status(ed, status_area, buf);

    // A faint corner nudge toward the manual on the pristine initial buffer
    // (gated to Mode::Normal in `show_hint`, so no overlay is up to fight it).
    if ed.show_hint() {
        render_hint(text_area, buf);
    }

    // The completion popup overlays Insert and owns the cursor (it is a list
    // the user is steering), so it is checked with the other selectable
    // overlays rather than drawn as a passive box.
    if let Some((items, sel)) = ed.completion_state() {
        return render_completion(items, sel, text_area, buf);
    }

    // The menu + pickers overlay the text and own the cursor.
    if ed.menu_open() {
        return render_menu(ed, text_area, buf);
    }
    if let Some(sel) = ed.buffer_picker_sel() {
        return render_buffer_picker(ed, text_area, sel, buf);
    }
    if let Some((query, sel)) = ed.file_picker_state() {
        return render_file_picker(ed, text_area, query, sel, buf);
    }

    // The ':' command popup lists matching commands above the command line. It is
    // a non-cursor help overlay -- the cursor stays on the command line itself.
    if ed.command_buf().is_some() {
        render_command_popup(ed, text_area, buf);
    }

    // The `s` select prompt owns the cursor on the status row (no block cursor).
    if let Some(pat) = ed.split_buf() {
        let col = "select: ".len() + cells::count(pat);
        let x = status_area
            .x
            .saturating_add(col as u16)
            .min(status_area.right().saturating_sub(1));
        return (x, status_area.y);
    }
    let cur = if ed.wrap {
        cursor_wrapped(ed, text_area, gutter_w, tw, th)
    } else {
        cursor(ed, text_area, status_area, gutter_w)
    };
    // At the end of a full row it is over the last letter, which may be a wide one.
    let cur = match buf.get(cur.0, cur.1) {
        Some(c) if c.is_rest() => (cur.0 - 1, cur.1),
        _ => cur,
    };
    // The mode-coloured block cursor. The binary hides the real terminal cursor
    // in text modes (`block_cursor`), so this painted block IS the cursor; on the
    // command line the real cursor shows instead and no block is drawn.
    if ed.block_cursor() {
        let accent = mode_color(&ed.mode);
        restyle(buf, cur.0, cur.1, theme::cursor_block(accent));
        // Extra carets (multi-cursor): a block at each non-primary head (plain
        // mode; in wrap they show as highlighted ranges only at v1).
        if !ed.wrap {
            paint_carets(ed, text_area, gutter_w, theme::cursor_block(accent), buf);
        }
    }
    // Hover paints LAST, over the text and even over the block cursor -- it is
    // a transient answer to a question the user just asked, so it should be
    // the most visible thing on screen for the one keystroke it survives. It
    // deliberately does NOT take the cursor: hover is non-modal, and moving
    // the cursor into a popup the next key dismisses would be disorienting.
    if let Some(text) = ed.hover() {
        render_box(" hover ", text, HOVER_ROWS, text_area, buf);
    }
    // Words that the row has no room for: it shows their beginning, and this all of them.
    let row = status_area.width as usize;
    if let Some(words) = ed.status.as_ref().filter(|w| cells::count(w) > row) {
        // What a save says ends in the name of the file that has the text: all of it, if there is room.
        let most = text_area.height.saturating_sub(2) as usize;
        render_box(" message ", &cells::untabbed(words), most, text_area, buf);
    }
    cur
}

/// Draw the top buffer-tab strip (Helix-style) over the slate background: each
/// open buffer as a ` name ` segment, the active one an ember chip.
fn render_tabs(ed: &Editor, area: Rect, buf: &mut Buffer) {
    if area.is_empty() {
        return;
    }
    fill(buf, area, theme::tab_strip());
    let mut x = area.x;
    for (name, active) in ed.buffer_tabs() {
        let style = if active {
            theme::tab_active()
        } else {
            theme::tab_inactive()
        };
        x = draw_text(buf, x, area.y, area.right(), &format!(" {} ", name), style);
        // A one-cell slate gap separates adjacent tabs.
        if x < area.right() {
            buf.set_cell(x, area.y, Cell::new(' ', theme::tab_strip()));
            x = x.saturating_add(1);
        }
    }
}

/// One logical line per screen row, clipped at the right edge (no wrap).
/// The gutter style for logical row `row`: a diagnostic RECOLORS the line
/// number (error rust / warning gold), and it wins over the current-line tint
/// -- the cursor's own position is already obvious from the lifted row, so the
/// scarce signal is the error. `None` from the store leaves the base style.
fn gutter_style_for(ed: &Editor, row: usize, base: Style) -> Style {
    match ed.diags.severity_of_line(row) {
        Some(DiagSeverity::Error) => theme::gutter_error(),
        Some(_) => theme::gutter_warn(),
        None => base,
    }
}

fn render_plain(ed: &Editor, text_area: Rect, gutter_w: u16, tw: u16, th: usize, buf: &mut Buffer) {
    let total = ed.text.line_count();
    let num_w = gutter_w.saturating_sub(1);
    let tx = text_area.x + gutter_w;
    let ranges = ed.selection_ranges();
    let cur_row = ed.text.cursor().0;
    let dbg_row = ed.debug_line_row();
    let lang = ed.lang();
    for r in 0..th {
        let y = text_area.y + r as u16;
        let row = ed.top + r;
        if row >= total {
            buf.set_str(text_area.x, y, "~", theme::tilde());
            continue;
        }
        let on_dbg = Some(row) == dbg_row;
        let on_cur = row == cur_row;
        // The debugger's stopped line wins over the cursor line (it marks where
        // execution is, which the cursor may have moved away from).
        let (txt_style, gut_style, lift) = if on_dbg {
            (theme::debug_line(), theme::debug_gutter(), Some(theme::debug_line()))
        } else if on_cur {
            (theme::current_line(), theme::current_gutter(), Some(theme::current_line()))
        } else {
            (theme::text(), theme::gutter(), None)
        };
        if let Some(lift_style) = lift {
            // Lift the whole row so the highlight extends past the line's end.
            for x in text_area.x..text_area.right() {
                buf.set_cell(x, y, Cell::new(' ', lift_style));
            }
        }
        let num = format!("{:>w$} ", row + 1, w = num_w as usize);
        buf.set_str(text_area.x, y, &num, gutter_style_for(ed, row, gut_style));
        if on_dbg {
            // The ▸ execution marker replaces the gutter's trailing space.
            buf.set_cell(text_area.x + num_w, y, Cell::new('\u{25B8}', theme::debug_gutter()));
        }
        // Horizontal scroll: draw the cells [left, left+tw) of the line.
        let line = ed.text.line(row);
        let classes = lang.line_classes(line);
        let part = Part::behind(line, ed.left, tx, y, tx + tw);
        draw_part(buf, &part, txt_style, &classes);
        paint_selections(buf, &part, row, &ranges);
    }
}

/// Soft-wrap: each logical line occupies the visual rows of `cells::rows`. The gutter
/// number shows on a line's first visual row, blank on continuations.
fn render_wrapped(ed: &Editor, text_area: Rect, gutter_w: u16, tw: u16, th: usize, buf: &mut Buffer) {
    let total = ed.text.line_count();
    let num_w = gutter_w.saturating_sub(1);
    let tx = text_area.x + gutter_w;
    let ranges = ed.selection_ranges();
    let cur_row = ed.text.cursor().0;
    let dbg_row = ed.debug_line_row();
    let lang = ed.lang();
    // A line is cut and coloured once, however many of its rows are in view.
    let of = |row: usize| {
        let line = if row < total { ed.text.line(row) } else { "" };
        (cells::rows(line, tw as usize), lang.line_classes(line))
    };
    let (mut row, mut first) = (ed.top, ed.top_sub == 0);
    let (mut rows, mut classes) = of(row);
    let mut next = rows.nth(ed.top_sub);
    for r in 0..th {
        let y = text_area.y + r as u16;
        if next.is_none() {
            (row, first) = (row + 1, true);
            (rows, classes) = of(row);
            next = rows.next();
        }
        let Some(shown) = next.take().filter(|_| row < total) else {
            buf.set_str(text_area.x, y, "~", theme::tilde());
            continue;
        };
        let on_dbg = Some(row) == dbg_row;
        let on_cur = row == cur_row;
        let (txt_style, gut_style, lift) = if on_dbg {
            (theme::debug_line(), theme::debug_gutter(), Some(theme::debug_line()))
        } else if on_cur {
            (theme::current_line(), theme::current_gutter(), Some(theme::current_line()))
        } else {
            (theme::text(), theme::gutter(), None)
        };
        if let Some(lift_style) = lift {
            for x in text_area.x..text_area.right() {
                buf.set_cell(x, y, Cell::new(' ', lift_style));
            }
        }
        if first {
            let num = format!("{:>w$} ", row + 1, w = num_w as usize);
            buf.set_str(text_area.x, y, &num, gutter_style_for(ed, row, gut_style));
            if on_dbg {
                buf.set_cell(text_area.x + num_w, y, Cell::new('\u{25B8}', theme::debug_gutter()));
            }
        }
        let part = Part { text: shown.text, col: shown.col, cell: shown.cell, left: shown.cell, x: tx, y, max_x: tx + tw };
        draw_part(buf, &part, txt_style, &classes);
        paint_selections(buf, &part, row, &ranges);
        (next, first) = (rows.next(), false);
    }
}

/// Fill `area` with `style` blanks.
fn fill(buf: &mut Buffer, area: Rect, style: kaua::style::Style) {
    for y in area.y..area.bottom() {
        for x in area.x..area.right() {
            buf.set_cell(x, y, Cell::new(' ', style));
        }
    }
}

/// Write `s` from `(x, y)` up to `max_x`, each letter in its cells and a control
/// char as a blank (the buffer retains the real char, so it round-trips to disk).
/// Returns the x just past what was written.
fn draw_text(buf: &mut Buffer, x: u16, y: u16, max_x: u16, s: &str, style: Style) -> u16 {
    let mut cx = x;
    for l in cells::letters(s) {
        if cx >= max_x {
            break;
        }
        cx = buf.set_run(cx, y, max_x, l.text, style);
    }
    cx
}

/// What one screen row shows of a line: the letters of `text`, which begins at the line's
/// column `col` and cell `cell`, with the line's cell `left` at `x`, up to `max_x`.
struct Part<'a> {
    text: &'a str,
    col: usize,
    cell: usize,
    left: usize,
    x: u16,
    y: u16,
    max_x: u16,
}

impl<'a> Part<'a> {
    /// `line` from its cell `left` on.
    fn behind(line: &'a str, left: usize, x: u16, y: u16, max_x: u16) -> Part<'a> {
        let (byte, col, cell) = if line.is_ascii() {
            let at = left.min(line.len());
            (at, at, at)
        } else {
            cells::letters(line)
                .find(|l| l.cell + l.width > left)
                .map_or((line.len(), 0, 0), |l| (l.byte, l.col, l.cell))
        };
        Part { text: &line[byte..], col, cell, left, x, y, max_x }
    }

    /// Each letter in view and where it is drawn. Of a wide one that the left edge
    /// cuts only the second cell is, as a blank.
    fn letters(&self) -> impl Iterator<Item = (u16, cells::Letter<'a>)> + '_ {
        let room = self.max_x.saturating_sub(self.x) as usize;
        cells::letters(self.text)
            .map(|l| cells::Letter { col: l.col + self.col, end: l.end + self.col, cell: l.cell + self.cell, ..l })
            .take_while(move |l| l.cell < self.left + room)
            .map(|l| match l.cell.checked_sub(self.left) {
                Some(cell) => (self.x + cell as u16, l),
                None => (self.x, cells::Letter { text: " ", ..l }),
            })
    }
}

/// Draw `part`, colouring each letter by its syntax class (`classes`, indexed by
/// absolute char position) over the `base` style's background. `classes` shorter than
/// the line paints the gap as `Text`.
fn draw_part(buf: &mut Buffer, part: &Part, base: Style, classes: &[HlClass]) {
    for (x, l) in part.letters() {
        let class = classes.get(l.col).copied().unwrap_or(HlClass::Text);
        buf.set_run(x, part.y, part.max_x, l.text, base.fg(theme::syntax(class)));
    }
}

/// Re-paint what `part` shows of the selections `spans` (inclusive, in the text's order) on line
/// `row`, keeping each letter.
fn paint_selections(buf: &mut Buffer, part: &Part, row: usize, spans: &[(Pos, Pos)]) {
    let first = spans.partition_point(|s| s.1 < (row, part.col));
    let mut spans = spans[first..].iter().take_while(|s| s.0 .0 <= row).peekable();
    if spans.peek().is_none() {
        return;
    }
    for (x, l) in part.letters() {
        while spans.next_if(|s| s.1 < (row, l.col)).is_some() {}
        if spans.peek().is_some_and(|s| s.0 < (row, l.end)) {
            restyle(buf, x, part.y, theme::selection());
        }
    }
}

/// Give the letter at `(x, y)` another style.
fn restyle(buf: &mut Buffer, x: u16, y: u16, style: Style) {
    if let Some(symbol) = buf.get(x, y).map(|c| c.symbol) {
        buf.set_cell(x, y, Cell::new(symbol, style));
    }
}

/// The on-screen cursor in soft-wrap mode: as many visual rows below the scroll anchor
/// as there are to the cursor's visual position (bounded by the viewport height --
/// `scroll_to` guarantees the cursor is within it).
fn cursor_wrapped(ed: &Editor, text_area: Rect, gutter_w: u16, tw: u16, th: usize) -> (u16, u16) {
    let tx = text_area.x + gutter_w;
    let (row, col) = ed.text.cursor();
    let (sub, cell) = wrap::place(ed.text.line(row), col, tw);
    let sy = wrap::between(&ed.text, (ed.top, ed.top_sub), (row, sub), th, tw);
    let vcol = cell.min(u16::MAX as usize) as u16;
    let y = text_area
        .y
        .saturating_add(sy.min(th.saturating_sub(1)) as u16);
    let x = tx
        .saturating_add(vcol)
        .min(text_area.right().saturating_sub(1));
    (x, y)
}

/// A bordered popup at the text area's bottom-left, sized to `content_w` x
/// `content_h` (plus border + padding), returning its inner content rect. Shared
/// by the menu + both pickers.
fn popup(text_area: Rect, title: &str, content_w: u16, content_h: u16, buf: &mut Buffer) -> Rect {
    let box_w = (content_w + 4).min(text_area.width.max(1)); // 2 border + 2 pad
    let box_h = (content_h + 2).min(text_area.height.max(1)); // 2 border
    let by = text_area.bottom().saturating_sub(box_h);
    let box_area = Rect::new(text_area.x, by, box_w, box_h);
    fill(buf, box_area, theme::palette_surface());
    let block = Block::new()
        .title(title)
        .borders(true)
        .border_style(theme::palette_border())
        .title_style(theme::palette_title());
    let inner = block.inner(box_area);
    block.render(box_area, buf);
    inner
}

/// The cells of the widest of the given rows and the title (for sizing a popup).
fn widest(rows: &[&str], title: &str) -> u16 {
    rows.iter()
        .map(|s| cells::count(s))
        .max()
        .unwrap_or(0)
        .max(cells::count(title)) as u16
}

/// The `[Space]` which-key menu: one `key  description` row per entry, no
/// selection (it is keypress-driven). The cursor parks at the list's top-left.
fn render_menu(ed: &Editor, text_area: Rect, buf: &mut Buffer) -> (u16, u16) {
    let rows: alloc::vec::Vec<String> = ed
        .menu_entries()
        .iter()
        .map(|(k, l)| format!("{}  {}", k, l))
        .collect();
    let refs: alloc::vec::Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
    let title = ed.menu_title();
    let inner = popup(text_area, title, widest(&refs, title), rows.len() as u16, buf);
    List::new(&refs).style(theme::palette_surface()).render(inner, buf);
    (inner.x, inner.y)
}

/// The buffer picker (Space-b): an arrow-selectable list of open buffers.
fn render_buffer_picker(ed: &Editor, text_area: Rect, sel: usize, buf: &mut Buffer) -> (u16, u16) {
    let rows: alloc::vec::Vec<String> = ed.buffer_tabs().into_iter().map(|(n, _)| n).collect();
    let refs: alloc::vec::Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
    let title = " buffers ";
    let inner = popup(text_area, title, widest(&refs, title), rows.len() as u16, buf);
    List::new(&refs)
        .select(Some(sel))
        .style(theme::palette_surface())
        .selected_style(theme::palette_selected())
        .render(inner, buf);
    let cy = inner
        .y
        .saturating_add(sel as u16)
        .min(inner.bottom().saturating_sub(1));
    (inner.x, cy)
}

/// The fuzzy file picker (Space-f): a `> query` line above the filtered file
/// list. The cursor sits on the query line (you type to filter).
fn render_file_picker(
    ed: &Editor,
    text_area: Rect,
    query: &str,
    sel: usize,
    buf: &mut Buffer,
) -> (u16, u16) {
    let matches = ed.file_picker_filtered();
    let refs: alloc::vec::Vec<&str> = matches.iter().map(|s| s.as_str()).collect();
    let title = " open file ";
    let prompt = format!("> {}", query);
    let content_w = widest(&refs, title).max(cells::count(&prompt) as u16).max(20);
    let content_h = (refs.len() as u16).saturating_add(1); // query row + list
    let inner = popup(text_area, title, content_w, content_h, buf);
    buf.set_str(inner.x, inner.y, &prompt, theme::status_msg());
    let list_area = Rect::new(
        inner.x,
        inner.y.saturating_add(1),
        inner.width,
        inner.height.saturating_sub(1),
    );
    List::new(&refs)
        .select(Some(sel))
        .style(theme::palette_surface())
        .selected_style(theme::palette_selected())
        .render(list_area, buf);
    let cx = inner
        .x
        .saturating_add(cells::count(&prompt) as u16)
        .min(inner.right().saturating_sub(1));
    (cx, inner.y)
}

/// The `:` command popup (C2): the ex-commands matching what is typed, each with
/// its description, above the command line. A help overlay -- it does not own the
/// cursor (that stays on the command line where you keep typing).
fn render_command_popup(ed: &Editor, text_area: Rect, buf: &mut Buffer) {
    let comps = ed.command_completions();
    if comps.is_empty() {
        return;
    }
    let rows: alloc::vec::Vec<String> = comps
        .iter()
        .map(|(n, d)| format!(":{}  {}", n, d))
        .collect();
    let refs: alloc::vec::Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
    let title = " commands ";
    let inner = popup(text_area, title, widest(&refs, title), rows.len() as u16, buf);
    List::new(&refs).style(theme::palette_surface()).render(inner, buf);
}

/// The completion popup (Ctrl-N in Insert): the server's candidates, selectable.
/// Owns the cursor like the other pickers.
fn render_completion(
    items: &[crate::editor::Candidate],
    sel: usize,
    text_area: Rect,
    buf: &mut Buffer,
) -> (u16, u16) {
    // Window FIRST, then format: the visible slice is chosen before any row is
    // built, so only what is drawn costs a string -- and, more importantly, the
    // selection is always inside the rendered list. Formatting the leading N
    // and windowing afterwards silently drops the highlight off the end once
    // the selection passes row N.
    let first = sel.saturating_sub(COMPLETION_ROWS.saturating_sub(1));
    let rows: alloc::vec::Vec<String> = items
        .iter()
        .skip(first)
        .take(COMPLETION_ROWS)
        .map(|c| match &c.detail {
            Some(d) => format!("{}  {}", c.label, d),
            None => c.label.clone(),
        })
        .collect();
    let refs: alloc::vec::Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
    let title = " complete ";
    let inner = popup(text_area, title, widest(&refs, title), rows.len() as u16, buf);
    List::new(&refs)
        .select(Some(sel - first))
        .style(theme::palette_surface())
        .selected_style(theme::palette_selected())
        .render(inner, buf);
    let cy = inner
        .y
        .saturating_add((sel - first) as u16)
        .min(inner.bottom().saturating_sub(1));
    (inner.x, cy)
}

/// The hover popup: a language server's description of the symbol under the
/// cursor, wrapped to the text area. Also the box for words that are longer than
/// the status row. Of more rows than `most` the last one ends in "...".
fn render_box(title: &str, text: &str, most: usize, text_area: Rect, buf: &mut Buffer) {
    // gopls answers in markdown with fenced code blocks; the fences are noise
    // in a plain-text box, and a blank line between sections is worth keeping.
    let content_w = text_area.width.saturating_sub(4).max(1) as usize;
    let most = most.max(1);
    let mut rows: alloc::vec::Vec<String> = alloc::vec::Vec::new();
    for line in text.lines() {
        if line.trim_start().starts_with("```") {
            continue;
        }
        // Hard-wrap rather than truncate: a signature is the most useful part
        // of a hover and it is exactly what overflows one line.
        let room = (most + 1).saturating_sub(rows.len());
        rows.extend(cells::rows(line, content_w).take(room).map(|r| String::from(r.text)));
    }
    if rows.len() > most {
        rows.truncate(most);
        let last = &mut rows[most - 1];
        let keep = content_w.saturating_sub(3);
        if cells::count(last) > keep {
            let cut = cells::rows(last, keep.max(1)).next().map_or(0, |r| r.text.len());
            last.truncate(if keep == 0 { 0 } else { cut });
        }
        last.push_str("...");
    }
    if rows.is_empty() {
        return;
    }
    let refs: alloc::vec::Vec<&str> = rows.iter().map(|s| s.as_str()).collect();
    let inner = popup(text_area, title, widest(&refs, title), rows.len() as u16, buf);
    List::new(&refs).style(theme::palette_surface()).render(inner, buf);
}

/// A faint right-aligned `hint: type :help` on the text area's last row, drawn
/// only for the pristine initial buffer (`Editor::show_hint`) to point new users
/// at the manual. Skipped if the area is too small to hold it clear of the
/// top-left cursor.
fn render_hint(text_area: Rect, buf: &mut Buffer) {
    let hint = "hint: type :help";
    let w = hint.chars().count() as u16;
    if text_area.height < 2 || text_area.width < w {
        return;
    }
    let y = text_area.bottom().saturating_sub(1);
    let x = text_area.right().saturating_sub(w);
    buf.set_str(x, y, hint, theme::hint());
}

/// Draw the status row: the command/search line in command mode, else the
/// mode chip + filename + position bar.
fn render_status(ed: &Editor, area: Rect, buf: &mut Buffer) {
    if area.is_empty() {
        return;
    }
    if let Some(pat) = ed.split_buf() {
        fill(buf, area, theme::cmdline());
        let line = format!("select: {}", pat);
        draw_text(buf, area.x, area.y, area.right(), &line, theme::cmdline());
        return;
    }
    if let Some(cmd) = ed.command_buf() {
        fill(buf, area, theme::cmdline());
        draw_text(buf, area.x, area.y, area.right(), cmd, theme::cmdline());
        return;
    }

    let mode = format!(" {} ", ed.mode_str());
    let name = ed.filename.as_deref().unwrap_or("[No Name]");
    let (r, c) = ed.text.cursor();

    // The center slot, in priority order:
    //   1. an explicit status message -- the reply to something the user just
    //      did, so it must not be buried by an ambient diagnostic;
    //   2. the diagnostic on the CURSOR's line -- this is the whole "inline"
    //      surface: put the cursor on a marked line and read the message;
    //   3. the file name.
    let cur_diag = ed.diags.for_line(r);
    let (center, center_style) = match (&ed.status, cur_diag) {
        (Some(m), _) => (cells::one_line(m), theme::status_msg()),
        (None, Some(d)) => {
            let style = match d.severity {
                DiagSeverity::Error => theme::status_error(),
                _ => theme::status_warn(),
            };
            (cells::one_line(&d.message), style)
        }
        (None, None) => {
            let mut s = String::from(name);
            if ed.modified {
                s.push_str(" [+]");
            }
            (s, theme::status_msg())
        }
    };

    // The right slot gains an error/warning tally when the buffer has any --
    // so a diagnostic off-screen is still visible as a count.
    let (errs, warns) = ed.diags.counts();
    let mut right = String::new();
    if errs > 0 || warns > 0 {
        right.push_str(&format!("{}E {}W  ", errs, warns));
    }
    match ed.buffer_indicator() {
        Some(b) => right.push_str(&format!("{} {}:{} ", b, r + 1, c + 1)),
        None => right.push_str(&format!("{}:{} ", r + 1, c + 1)),
    }

    StatusLine::new()
        .fill(theme::statusbar())
        .left(Span::styled(&mode, theme::mode_chip(mode_color(&ed.mode))))
        .center(Span::styled(&center, center_style))
        .right(Span::styled(&right, theme::statusbar()))
        .render(area, buf);
}

/// The on-screen cursor: on the command line in command mode, else over the
/// text cell, clamped to the visible region.
fn cursor(ed: &Editor, text_area: Rect, status_area: Rect, gutter_w: u16) -> (u16, u16) {
    if let Some(cmd) = ed.command_buf() {
        let x = status_area
            .x
            .saturating_add(cells::count(cmd) as u16)
            .min(status_area.right().saturating_sub(1));
        return (x, status_area.y);
    }
    let (row, col) = ed.text.cursor();
    let cell = cells::before(ed.text.line(row), col);
    let y = text_area
        .y
        .saturating_add((row.saturating_sub(ed.top)) as u16)
        .min(text_area.bottom().saturating_sub(1));
    let x = text_area
        .x
        .saturating_add(gutter_w)
        .saturating_add(cell.saturating_sub(ed.left) as u16)
        .min(text_area.right().saturating_sub(1));
    (x, y)
}

/// Draw the carets behind the first one in plain (non-wrap) mode. They are in the text's order, and
/// a line in view is walked once for all that stand on it.
fn paint_carets(ed: &Editor, text_area: Rect, gutter_w: u16, style: Style, buf: &mut Buffer) {
    let carets = ed.carets().get(1..).unwrap_or(&[]);
    let (tx, max_x) = (text_area.x + gutter_w, text_area.right());
    for (y, row) in (text_area.y..text_area.bottom()).zip(ed.top..ed.text.line_count()) {
        let to = |row| carets.partition_point(|s| s.head < (row, 0));
        let here = &carets[to(row)..to(row + 1)];
        if here.is_empty() {
            continue;
        }
        let line = ed.text.line(row);
        let mut cols = here.iter().map(|s| s.head.1).peekable();
        let part = Part::behind(line, ed.left, tx, y, max_x);
        for (x, l) in part.letters() {
            while cols.next_if(|c| *c < l.col).is_some() {}
            if l.cell >= ed.left && cols.peek().is_some_and(|c| *c < l.end) {
                restyle(buf, x, y, style);
            }
        }
        // One may stand behind the line's last letter.
        if here[here.len() - 1].head.1 >= ed.text.char_len(row) {
            if let Some(cell) = cells::count(line).checked_sub(ed.left).filter(|c| *c < max_x.saturating_sub(tx) as usize) {
                restyle(buf, tx + cell as u16, y, style);
            }
        }
    }
}

fn mode_color(mode: &Mode) -> Color {
    match mode {
        Mode::Normal
        | Mode::Menu
        | Mode::DebugMenu
        | Mode::BufferPicker { .. }
        | Mode::FilePicker { .. } => theme::active().ember,
        Mode::VisualMenu => mode_color(&Mode::Visual),
        // Completion overlays Insert; keeping the accent means the cursor does
        // not change colour under the user just because a popup opened.
        Mode::Insert | Mode::Completion { .. } => theme::active().green,
        Mode::Visual => theme::active().violet,
        Mode::Command(_) => theme::active().gold,
    }
}

/// Decimal digit count of `n` (>= 1).
fn digits(n: usize) -> u16 {
    let mut n = n;
    let mut d = 1u16;
    while n >= 10 {
        n /= 10;
        d += 1;
    }
    d
}

#[cfg(test)]
mod tests {
    use super::*;
    use kaua::event::{KeyCode, KeyEvent};

    fn sym(b: &Buffer, x: u16, y: u16) -> char {
        b.get(x, y).unwrap().symbol
    }

    fn area() -> Rect {
        Rect::new(0, 0, 20, 5)
    }

    #[test]
    fn renders_gutter_text_and_cursor() {
        let ed = Editor::new(Some("f".into()), "hello\nworld", false);
        let mut b = Buffer::empty(area());
        let cur = render(&ed, area(), &mut b);
        // gutter "  1 " then "hello": num_w == 3, gutter_w == 4.
        assert_eq!(sym(&b, 2, 0), '1');
        assert_eq!(sym(&b, 4, 0), 'h');
        assert_eq!(sym(&b, 2, 1), '2');
        assert_eq!(sym(&b, 4, 1), 'w');
        // cursor at (0,0) -> text col 0 -> x = gutter_w (4), y = 0.
        assert_eq!(cur, (4, 0));
    }

    fn diag(line: usize, sev: DiagSeverity, msg: &str) -> crate::diag::LineDiag {
        crate::diag::LineDiag {
            line,
            col: 0,
            end_col: 1,
            severity: sev,
            message: alloc::string::ToString::to_string(msg),
        }
    }

    /// The row text of `y`, trimmed -- for asserting on the status line.
    fn row_text(b: &Buffer, y: u16, w: u16) -> String {
        let mut s = String::new();
        for x in 0..w {
            s.push(b.get(x, y).map(|c| c.symbol).unwrap_or(' '));
        }
        s
    }

    #[test]
    fn a_diagnostic_recolors_its_gutter_number_only() {
        let mut ed = Editor::new(Some("f.go".into()), "aaa
bbb
ccc", false);
        ed.diags.set(alloc::vec![diag(1, DiagSeverity::Error, "undefined: zzz")]);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // Row 1 (line 2) is the marked one; its number is rust + bold.
        let marked = b.get(2, 1).unwrap();
        assert_eq!(marked.symbol, '2');
        assert_eq!(marked.style.fg, theme::active().rust);
        // Its NEIGHBOURS keep the ordinary gutter colour -- the tint must not
        // bleed to the whole buffer.
        assert_ne!(b.get(2, 2).unwrap().style.fg, theme::active().rust);
        // And the line's TEXT is untouched (we recolor the gutter, not the code).
        assert_eq!(sym(&b, 4, 1), 'b');
        assert_ne!(b.get(4, 1).unwrap().style.fg, theme::active().rust);
    }

    #[test]
    fn a_warning_uses_the_warn_colour_not_the_error_colour() {
        let mut ed = Editor::new(Some("f.go".into()), "aaa
bbb", false);
        ed.diags.set(alloc::vec![diag(0, DiagSeverity::Warning, "unused")]);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(b.get(2, 0).unwrap().style.fg, theme::active().gold);
    }

    #[test]
    fn the_cursor_lines_diagnostic_shows_on_the_status_line() {
        let mut ed = Editor::new(Some("f.go".into()), "aaa
bbb
ccc", false);
        ed.diags.set(alloc::vec![diag(0, DiagSeverity::Error, "undefined: zzz")]);
        let a = Rect::new(0, 0, 40, 5);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        // Cursor starts on line 0 -> its message occupies the status centre.
        let status = row_text(&b, a.height - 1, a.width);
        assert!(status.contains("undefined: zzz"), "status was {:?}", status);
        // ...and the tally rides the right slot.
        assert!(status.contains("1E 0W"), "status was {:?}", status);
    }

    #[test]
    fn an_explicit_status_message_outranks_the_diagnostic() {
        let mut ed = Editor::new(Some("f.go".into()), "aaa", false);
        ed.diags.set(alloc::vec![diag(0, DiagSeverity::Error, "undefined: zzz")]);
        ed.set_status(alloc::string::ToString::to_string("saved 3 bytes"));
        let a = Rect::new(0, 0, 40, 5);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let status = row_text(&b, a.height - 1, a.width);
        // The reply to what the user just did must not be buried.
        assert!(status.contains("saved 3 bytes"), "status was {:?}", status);
        assert!(!status.contains("undefined"), "status was {:?}", status);
    }

    #[test]
    fn no_diagnostics_leaves_the_status_line_as_before() {
        let ed = Editor::new(Some("f.go".into()), "aaa", false);
        let a = Rect::new(0, 0, 40, 5);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let status = row_text(&b, a.height - 1, a.width);
        assert!(status.contains("f.go"), "status was {:?}", status);
        // No tally when the buffer is clean.
        assert!(!status.contains("0E"), "status was {:?}", status);
    }

    #[test]
    fn tilde_past_end_of_buffer() {
        let ed = Editor::new(None, "one", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // line 0 has "1 one"; rows 1.. (text rows) are '~'.
        assert_eq!(sym(&b, 0, 1), '~');
    }

    /// What the terminal is sent to go from `last` to `frame`.
    fn painted(frame: &Buffer, last: &Buffer) -> alloc::vec::Vec<u8> {
        let mut bytes = alloc::vec::Vec::new();
        kaua::encode::render_cells(&mut bytes, frame.diff(last), &mut None, &mut None);
        bytes
    }

    // A cell the last frame already had is not sent again, so the bytes of a status
    // word can have a cursor move inside them. stopped_nora in usr/kaua-term-probe reads
    // the status row of a vt::Vt for this reason.
    #[test]
    fn a_status_word_is_on_the_screen_where_its_bytes_are_torn() {
        for (file, status, word) in [
            (
                "/home/michael/stopped-nora-control.txt",
                "copied to the clipboard",
                "copied",
            ),
            (
                "/home/michael/stopped-nora.txt",
                "clipboard: copy failed: no answer in time",
                "answer",
            ),
        ] {
            let area = Rect::new(0, 0, 80, 24);
            let mut ed = Editor::new(Some(file.into()), "", false);
            let mut vt = vt::Vt::new(80, 24);
            let mut before = Buffer::empty(area);
            render(&ed, area, &mut before);
            vt.feed(&painted(&before, &Buffer::empty(area)));
            assert!(vt.row_holds(23, "NOR"), "the chip is on the row read");

            ed.set_status(status.into());
            let mut after = Buffer::empty(area);
            render(&ed, area, &mut after);
            let bytes = painted(&after, &before);
            vt.feed(&bytes);
            assert!(
                !bytes.windows(word.len()).any(|w| w == word.as_bytes()),
                "the word reached the wire whole, so this frame shows nothing"
            );
            assert!(vt.row_holds(23, word), "{} is not on the screen", word);
        }
    }

    /// `line` as a terminal draws it on rows of `tw` cells, and the row, cell and width of
    /// the letter at `col`. A control character is a blank, as in the editor.
    fn on_a_terminal(line: &str, col: usize, tw: usize) -> (alloc::vec::Vec<char>, Option<(usize, usize, usize)>) {
        let blank = |(i, c): (usize, char)| if c.is_control() || (i == 0 && c == '\u{301}') { ' ' } else { c };
        let chars: alloc::vec::Vec<char> = line.chars().enumerate().map(blank).collect();
        let mut from = col.min(chars.len());
        while from > 0 && chars.get(from) == Some(&'\u{301}') {
            from -= 1;
        }
        let mut v = vt::Vt::new(tw, 40);
        for (i, c) in chars.iter().enumerate() {
            if *c != '\u{301}' {
                v.feed(if i == from { b"\x1b[7m" } else { b"\x1b[27m" });
            }
            v.feed(alloc::format!("{c}").as_bytes());
        }
        let marked = |c: &&vt::Cell| c.attrs & vt::ATTR_REVERSE != 0;
        let at = v.cells.iter().position(|c| marked(&c));
        let place = at.map(|i| (i / tw, i % tw, v.cells.iter().filter(marked).count()));
        let rows = if chars.is_empty() { 1 } else { v.cy + 1 };
        (v.cells[..rows * tw].iter().map(|c| c.ch).collect(), place)
    }

    #[test]
    fn a_long_wrapped_line_is_walked_a_few_times_for_a_frame() {
        for (unit, times) in [("a", 2), ("\u{e9}", 16), ("\u{65e5}", 16), ("e\u{301}", 16)] {
            let line = unit.repeat(40_000);
            let long = line.chars().count();
            let mut ed = Editor::new(None, &line, false);
            ed.toggle_wrap();
            for end in [false, true] {
                if end {
                    ed.text.move_end();
                }
                let before = cells::WALKED.get();
                ed.scroll_to(76, 38);
                render(&ed, Rect::new(0, 0, 80, 40), &mut Buffer::empty(Rect::new(0, 0, 80, 40)));
                ed.move_up(20);
                ed.move_down(20);
                let walked = cells::WALKED.get() - before;
                assert!(walked < times * long, "{unit:?}: {walked} characters for a line of {long}, at its end: {end}");
            }
        }
    }

    #[test]
    fn the_cursor_stays_on_its_letter_when_the_rows_above_it_go() {
        // The top of the screen is the last row of a long line, and then the line has fewer rows:
        // the window is wider, or the line was cut from elsewhere.
        for wider in [false, true] {
            let mut ed = Editor::new(None, &alloc::format!("{}\nXY", "a".repeat(100)), false);
            ed.toggle_wrap();
            ed.text.set_cursor(1, 1);
            let small = Rect::new(0, 0, 14, 3);
            let frame = |ed: &mut Editor, a: Rect| {
                let (_, tw, th) = text_metrics(a, ed.text.line_count(), false);
                ed.scroll_to(tw, th);
                let mut b = Buffer::empty(a);
                let (x, y) = render(ed, a, &mut b);
                sym(&b, x, y)
            };
            assert_eq!(frame(&mut ed, small), 'Y');
            assert!(ed.top_sub > 0, "the screen does not begin inside the long line");
            if wider {
                assert_eq!(frame(&mut ed, Rect::new(0, 0, 40, 3)), 'Y');
            } else {
                ed.text.set_cursor(0, 0);
                ed.text.delete_range((0, 0), (0, 90));
                ed.text.set_cursor(1, 1);
                assert_eq!(frame(&mut ed, small), 'Y');
            }
        }
    }

    #[test]
    fn no_screen_is_too_small() {
        for (w, h) in (0..9).flat_map(|w| (0..4).map(move |h| (w, h))) {
            for wrap in [false, true] {
                let mut ed = Editor::new(None, "\u{65e5}e\u{301}\tb\u{65e5}\n\u{301}x", false);
                if wrap {
                    ed.toggle_wrap();
                }
                for _ in 0..8 {
                    let a = Rect::new(0, 0, w, h);
                    let mut b = Buffer::empty(a);
                    let (tw, th) = (w.saturating_sub(4).max(1), h.saturating_sub(1) as usize);
                    ed.scroll_to(tw, th);
                    render(&ed, a, &mut b);
                    ed.text.move_right();
                }
            }
        }
    }

    // The terminal's own parser says what a line looks like and where its rows end.
    #[test]
    fn a_line_and_its_cursor_are_where_a_terminal_puts_them() {
        const PARTS: [&str; 9] = ["a", "b", " ", "\u{e9}", "e\u{301}", "\u{65e5}", "\u{ac00}", "\t", "\u{301}"];
        let mut seed = 11u64;
        let mut next = |n: usize| {
            seed = seed.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
            (seed >> 33) as usize % n
        };
        let wide = |c: char| matches!(c, '\u{65e5}' | '\u{ac00}');
        for round in 0..3000 {
            let lines: alloc::vec::Vec<String> = (0..3).map(|_| (0..next(12)).map(|_| PARTS[next(9)]).collect()).collect();
            let mut ed = Editor::new(Some("f".into()), &lines.join("\n"), false);
            if round % 2 == 0 {
                ed.toggle_wrap();
            }
            for _ in 0..3 {
                // Another window for each frame: what the last one left has to fit it.
                let (tw, th) = (2 + next(9), 1 + next(4));
                let a = Rect::new(0, 0, 4 + tw as u16, 1 + th as u16);
                ed.text.set_cursor(next(3), next(20));
                ed.scroll_to(tw as u16, th);
                let mut b = Buffer::empty(a);
                let (x, y) = render(&ed, a, &mut b);
                let (row, col) = ed.text.cursor();
                // All the rows of the text, and the cursor's place among them.
                let (mut rows, mut place, mut top) = (alloc::vec::Vec::new(), None, 0);
                for (i, line) in lines.iter().enumerate() {
                    let here = if i == row { col } else { usize::MAX };
                    let (cells, at) = on_a_terminal(line, here, if ed.wrap { tw } else { 200 });
                    // Behind the last letter: the cell after it, or it where the row is full.
                    let end = line.chars().count();
                    let at = at.or_else(|| {
                        let last = on_a_terminal(line, end.checked_sub(1)?, if ed.wrap { tw } else { 200 }).1?;
                        Some((last.0, if last.1 + last.2 < tw || !ed.wrap { last.1 + last.2 } else { last.1 }, 1))
                    });
                    if i == row {
                        place = Some(at.map_or((rows.len(), 0, 1), |(r, c, w)| (rows.len() + r, c, w)));
                    }
                    if i == ed.top {
                        top = rows.len() + ed.top_sub;
                    }
                    rows.extend(cells.chunks(if ed.wrap { tw } else { 200 }).map(|c| c.to_vec()));
                }
                let (r, c, w) = place.unwrap();
                let what = alloc::format!("{lines:?} {tw}x{th} wrap {} cursor {row}:{col} left {}", ed.wrap, ed.left);
                assert_eq!((x as usize, y as usize), (4 + c - ed.left, r - top), "{what}");
                assert!(c + w <= ed.left + tw, "{what}: the letter is not all in view");
                for line in 0..th {
                    let Some(want) = rows.get(top + line) else { break };
                    let mut want = want[ed.left..ed.left + tw].to_vec();
                    if wide(want[tw - 1]) {
                        want[tw - 1] = ' ';
                    }
                    let got: alloc::vec::Vec<char> = (0..tw as u16).map(|x| b.get(4 + x, line as u16).unwrap()).map(|c| if c.is_rest() { ' ' } else { c.symbol }).collect();
                    assert_eq!(got, want, "{what}: row {line}");
                }
            }
        }
    }

    #[test]
    fn a_selection_covers_its_letters_whole() {
        for wrap in [false, true] {
            let mut ed = Editor::new(Some("f".into()), "a\u{65e5}e\u{301}bc", false);
            if wrap {
                ed.toggle_wrap();
            }
            for k in ['l', 'v', 'l', 'l'] {
                ed.handle_key(KeyEvent::char(k));
            }
            let mut b = Buffer::empty(area());
            let cur = render(&ed, area(), &mut b);
            let lit: alloc::vec::Vec<bool> = (4..10).map(|x| b.get(x, 0).unwrap().style == theme::selection()).collect();
            // Both cells of the wide letter, the letter with its accent, and b under the cursor.
            assert_eq!((cur, lit), ((8, 0), alloc::vec![false, true, true, true, true, false]), "wrap {wrap}");
        }
    }

    #[test]
    fn a_match_of_one_character_covers_its_letter() {
        // A pattern can match the letter alone, or its mark.
        let part = Part::behind("\u{65e5}e\u{301}b", 0, 0, 0, 9);
        for (col, want) in [(0, [true, true, false, false]), (1, [false, false, true, false]), (2, [false, false, true, false]), (3, [false, false, false, true])] {
            let mut b = Buffer::empty(Rect::new(0, 0, 9, 1));
            draw_part(&mut b, &part, Style::new(), &[]);
            paint_selections(&mut b, &part, 4, &[((3, 0), (3, 9)), ((4, col), (4, col)), ((4, 7), (5, 1))]);
            let lit: alloc::vec::Vec<bool> = (0..4).map(|x| b.get(x, 0).unwrap().style == theme::selection()).collect();
            assert_eq!(lit, want, "column {col}");
        }
    }

    #[test]
    fn another_caret_is_on_its_letter() {
        let mut ed = Editor::new(Some("f".into()), "a\u{65e5}\u{65e5}bcdef\ne\u{301}x\n", false);
        let lit = |ed: &mut Editor, heads: &[(usize, usize)]| {
            ed.set_carets(heads);
            let mut b = Buffer::empty(Rect::new(0, 0, 12, 4));
            paint_carets(ed, Rect::new(0, 0, 12, 4), 4, theme::cursor_block(Color::Reset), &mut b);
            let at = |x, y| b.get(x, y).unwrap().style == theme::cursor_block(Color::Reset);
            (0..4).flat_map(|y| (0..12).map(move |x| (x, y))).filter(|p| at(p.0, p.1)).collect::<alloc::vec::Vec<_>>()
        };
        // The first is the cursor, and is drawn as that. One stands behind the last letter, one on an empty line.
        assert_eq!(lit(&mut ed, &[(0, 0), (0, 1), (0, 3), (1, 2), (1, 3), (2, 0)]), [(5, 0), (9, 0), (5, 1), (6, 1), (4, 2)]);
        ed.left = 3;
        assert_eq!(lit(&mut ed, &[(0, 0), (0, 1), (0, 2), (0, 3)]), [(4, 0), (6, 0)]);
        ed.left = 2;
        assert_eq!(lit(&mut ed, &[(0, 0), (0, 1), (0, 2)]), [(5, 0)], "half a letter holds no caret");
        ed.top = 1;
        assert_eq!(lit(&mut ed, &[(0, 0), (0, 2), (1, 2)]), [], "behind the end of what is in view");
    }

    #[test]
    fn a_frame_with_many_carets_walks_the_line_a_few_times() {
        for (unit, wrap) in [("a", false), ("a", true), ("\u{e9}", false), ("\u{e9}", true)] {
            let line = unit.repeat(20_000);
            let mut ed = Editor::new(None, &line, false);
            if wrap {
                ed.toggle_wrap();
            }
            ed.set_carets(&(0..20_000).map(|col| (0, col)).collect::<alloc::vec::Vec<_>>());
            let mut b = Buffer::empty(Rect::new(0, 0, 80, 40));
            let before = cells::WALKED.get();
            ed.scroll_to(76, 38);
            render(&ed, Rect::new(0, 0, 80, 40), &mut b);
            let walked = cells::WALKED.get() - before;
            assert!(walked < 12 * 20_000, "{unit:?}, wrap {wrap}: {walked} characters");
            assert!((10..60).all(|x| b.get(x, 0).unwrap().style != theme::text()), "{unit:?}, wrap {wrap}: nothing is lit");
        }
    }

    #[test]
    fn a_message_of_several_lines_is_one_row_and_a_box_of_lines() {
        let words = "missing method Foo\n\t\thave Foo()\r\n\t\twant Foo(int)";
        let mut ed = Editor::new(Some("f".into()), "x", false);
        ed.set_status(String::from(words));
        let row = |b: &Buffer, y: u16, w: u16| (0..w).map(|x| b.get(x, y).unwrap().symbol).collect::<String>();
        let a = Rect::new(0, 0, 90, 8);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(row(&b, 7, 90).contains("missing method Foo have Foo() want Foo(int)"), "{:?}", row(&b, 7, 90));
        // A diagnostic of the cursor's line, in the same words.
        ed.status = None;
        ed.diags.set(alloc::vec![crate::diag::LineDiag { line: 0, col: 0, end_col: 1, severity: DiagSeverity::Error, message: String::from(words) }]);
        render(&ed, a, &mut b);
        assert!(row(&b, 7, 90).contains("missing method Foo have Foo() want Foo(int)"), "{:?}", row(&b, 7, 90));
        // Where the row is too short for it the box has its lines.
        ed.set_status(String::from(words));
        let a = Rect::new(0, 0, 30, 10);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let all: alloc::vec::Vec<String> = (0..9).map(|y| row(&b, y, 30)).collect();
        for want in ["  missing method Foo ", "          have Foo() ", "          want Foo(int) "] {
            assert!(all.iter().any(|r| r.contains(want.trim_start()) && !r.contains('\t')), "{want:?} in {all:?}");
        }
    }

    #[test]
    fn a_box_is_straight_and_holds_every_letter() {
        let a = Rect::new(0, 0, 14, 9);
        let mut b = Buffer::empty(a);
        render_box(" t ", "\u{65e5}\u{672c}\u{8a9e}abcde\u{301}f\u{65e5}g\nx", 6, a, &mut b);
        let rows: alloc::vec::Vec<String> = (0..9).map(|y| (0..14).map(|x| b.get(x, y).unwrap()).filter(|c| !c.is_rest()).map(|c| c.symbol).collect::<String>()).collect();
        assert!(rows[5].contains("\u{65e5}\u{672c}\u{8a9e}abcd"), "{rows:?}");
        assert!(rows[6].contains("\u{e9}f\u{65e5}g"), "{rows:?}");
        assert!((5..8).all(|y| sym(&b, 13, y) == '\u{2502}'), "{rows:?}");
        // Cut to one row, it ends in the dots, inside the box.
        let mut b = Buffer::empty(a);
        render_box(" t ", "\u{65e5}\u{672c}\u{8a9e}\u{65e5}\u{672c}\u{8a9e}", 1, a, &mut b);
        let row: String = (0..14).map(|x| b.get(x, 7).unwrap()).filter(|c| !c.is_rest()).map(|c| c.symbol).collect();
        assert!(row.contains("\u{65e5}\u{672c}\u{8a9e}..."), "{row:?}");
    }

    // Every cell of the command row differs from every status, so the scenarios wait for that row
    // before they send a command whose answer they want to read.
    #[test]
    fn an_answer_arrives_whole_behind_the_command_row() {
        let area = Rect::new(0, 0, 80, 24);
        for words in [
            "changed on the disk (:w! replaces)",
            "a b c",
            "work is open",
        ] {
            let mut ed = Editor::new(Some("work".into()), "work", false);
            ed.handle_key(KeyEvent::char(':'));
            let mut row = Buffer::empty(area);
            render(&ed, area, &mut row);
            ed.handle_key(KeyEvent::new(KeyCode::Esc));
            ed.set_status(words.into());
            let mut after = Buffer::empty(area);
            render(&ed, area, &mut after);
            let bytes = painted(&after, &row);
            let whole = bytes.windows(words.len()).any(|w| w == words.as_bytes());
            assert!(whole, "{words}");
        }
    }

    #[test]
    fn status_bar_shows_mode_chip() {
        let ed = Editor::new(Some("f".into()), "x", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // status row is the last row (y == 4): " NOR ...".
        assert_eq!(sym(&b, 1, 4), 'N');
        assert_eq!(sym(&b, 2, 4), 'O');
        assert_eq!(sym(&b, 3, 4), 'R');
        // chip bg is the ember accent.
        assert_eq!(b.get(1, 4).unwrap().style.bg, theme::active().ember);
    }

    #[test]
    fn command_line_drawn_on_status_row() {
        let mut ed = Editor::new(None, "x", false);
        ed.handle_key(KeyEvent::char(':'));
        ed.handle_key(KeyEvent::char('w'));
        let mut b = Buffer::empty(area());
        let cur = render(&ed, area(), &mut b);
        assert_eq!(sym(&b, 0, 4), ':');
        assert_eq!(sym(&b, 1, 4), 'w');
        // cursor sits just past ":w" on the command row.
        assert_eq!(cur, (2, 4));
        // Behind a wide letter and a joined accent it is as many cells on.
        " \u{65e5}\u{65e5}e\u{301}".chars().for_each(|c| ed.handle_key(KeyEvent::char(c)));
        assert_eq!(render(&ed, area(), &mut b), (8, 4));
    }

    #[test]
    fn control_chars_render_as_space() {
        let ed = Editor::new(None, "a\tb", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // "a", tab->space, "b" after the 4-wide gutter.
        assert_eq!(sym(&b, 4, 0), 'a');
        assert_eq!(sym(&b, 5, 0), ' ');
        assert_eq!(sym(&b, 6, 0), 'b');
    }

    #[test]
    fn selection_paints_violet() {
        let mut ed = Editor::new(None, "abcd", false);
        ed.handle_key(KeyEvent::char('v'));
        ed.handle_key(KeyEvent::new(KeyCode::Char('l'))); // select (0,0)..(0,1)
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // text starts at x=4; selected cols 0,1 -> x 4,5 carry the selection bg.
        assert_eq!(b.get(4, 0).unwrap().style.bg, theme::active().violet);
        assert_eq!(b.get(5, 0).unwrap().style.bg, theme::active().violet);
    }

    #[test]
    fn digit_widths() {
        assert_eq!(digits(1), 1);
        assert_eq!(digits(9), 1);
        assert_eq!(digits(10), 2);
        assert_eq!(digits(999), 3);
        assert_eq!(digits(1000), 4);
    }

    #[test]
    fn wrap_render_splits_a_long_line() {
        // area 20x5 -> text width 16 (gutter_w 4). A 20-char line wraps: chars
        // 0..16 on visual row 0, 16..20 on row 1 (a blank gutter).
        let mut ed = Editor::new(None, "abcdefghijklmnopqrst", false);
        ed.toggle_wrap();
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(sym(&b, 2, 0), '1'); // gutter "  1 " on the first visual row
        assert_eq!(sym(&b, 4, 0), 'a'); // text after the 4-wide gutter
        assert_eq!(sym(&b, 19, 0), 'p'); // char 15 at the right edge (tw=16)
        assert_eq!(sym(&b, 2, 1), ' '); // continuation row: blank gutter
        assert_eq!(sym(&b, 4, 1), 'q'); // char 16 wrapped onto row 1
        assert_eq!(sym(&b, 7, 1), 't'); // char 19
    }

    #[test]
    fn space_menu_renders_which_key_rows() {
        // C1: Space opens a which-key popup of "key  description" rows, no
        // selection bar (it is keypress-driven, not arrow-navigated).
        let big = Rect::new(0, 0, 40, 14);
        let mut ed = Editor::new(None, "x", false);
        ed.handle_key(KeyEvent::char(' ')); // open the menu
        let mut b = Buffer::empty(big);
        render(&ed, big, &mut b);
        // 9 entries -> box height 11, bottom-aligned, inner.y=3; row 0 is
        // "f  open file picker" (the 'd' debug-submenu entry added one row).
        assert_eq!(sym(&b, 1, 3), 'f'); // the key
        assert_eq!(sym(&b, 4, 3), 'o'); // "open file picker" after "f  "
        assert_ne!(b.get(1, 3).unwrap().style.bg, theme::active().ember); // no selection bar
    }

    #[test]
    fn file_picker_renders_query_and_filtered_list() {
        // C3: Space-f shows a `> query` line above the fuzzy-filtered files.
        let big = Rect::new(0, 0, 40, 14);
        let mut ed = Editor::new(None, "x", false);
        ed.open_file_picker(alloc::vec![
            String::from("main.rs"),
            String::from("lib.rs"),
        ]);
        ed.handle_key(KeyEvent::char('l')); // filter -> "lib.rs" only
        let mut b = Buffer::empty(big);
        let cur = render(&ed, big, &mut b);
        // content_h = 1 (filtered) + 1 (query) = 2 -> box_h 4; by = 13-4 = 9;
        // inner.y = 10; the query row "> l" then the list row "lib.rs".
        assert_eq!(sym(&b, 1, 10), '>'); // prompt
        assert_eq!(sym(&b, 3, 10), 'l'); // the typed query char
        assert_eq!(sym(&b, 1, 11), 'l'); // "lib.rs" on the list row
        assert_eq!(cur, (4, 10)); // cursor after "> l" on the query line
    }

    #[test]
    fn horizontal_scroll_renders_window_and_shifts_cursor() {
        // A1: area 20x5 -> tw 16 (gutter 4). A 30-char line; cursor at col 20 ->
        // left = 20+1-16 = 5, so the first drawn char is index 5 and the cursor
        // sits at the right edge.
        let mut ed = Editor::new(None, "0123456789ABCDEFGHIJKLMNOPQRST", false);
        for _ in 0..20 {
            ed.text.move_right();
        }
        let a = Rect::new(0, 0, 20, 5);
        ed.scroll_to(16, 4);
        let mut b = Buffer::empty(a);
        let cur = render(&ed, a, &mut b);
        assert_eq!(ed.left, 5);
        assert_eq!(sym(&b, 4, 0), '5'); // line index 5 drawn first, after the gutter
        assert_eq!(cur.0, 19); // col 20 -> x = 4 + (20-5), clamped to the edge
    }

    #[test]
    fn current_line_is_highlighted() {
        // B1: the cursor's row carries the lifted surface background; other rows
        // keep the plain editor background.
        let ed = Editor::new(Some("f".into()), "hello\nworld", false); // cursor (0,0)
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(b.get(5, 0).unwrap().style.bg, theme::active().bar); // 'e', current line
        assert_eq!(b.get(4, 1).unwrap().style.bg, theme::active().bg); // 'w', other line
    }

    #[test]
    fn cursor_block_takes_the_mode_colour() {
        // B2: the cursor cell is a block in the active mode's accent (the glyph
        // is preserved); Normal = ember, Insert = moss.
        let mut ed = Editor::new(Some("f".into()), "hi", false);
        let mut b = Buffer::empty(area());
        let cur = render(&ed, area(), &mut b);
        assert_eq!(cur, (4, 0));
        assert_eq!(b.get(4, 0).unwrap().style.bg, theme::active().ember);
        assert_eq!(b.get(4, 0).unwrap().symbol, 'h');
        ed.handle_key(KeyEvent::char('i')); // -> Insert
        let mut b2 = Buffer::empty(area());
        render(&ed, area(), &mut b2);
        assert_eq!(b2.get(4, 0).unwrap().style.bg, theme::active().green);
    }

    #[test]
    fn buffer_tabs_strip_renders_on_two_buffers() {
        // B3: a slate top strip with one segment per buffer; the active one is an
        // ember chip; the text region shifts down by the strip row.
        let big = Rect::new(0, 0, 40, 10);
        let mut ed = Editor::new(Some("alpha".into()), "x", false);
        ed.open_buffer(Some("beta".into()), "y"); // 2 buffers, active = beta (1)
        let mut b = Buffer::empty(big);
        render(&ed, big, &mut b);
        assert_eq!(b.get(0, 0).unwrap().style.bg, theme::active().slate); // strip / inactive tab
        assert_eq!(sym(&b, 1, 0), 'a'); // " alpha "
        assert_eq!(sym(&b, 9, 0), 'b'); // " beta " after the 7-cell tab + 1 gap
        assert_eq!(b.get(9, 0).unwrap().style.bg, theme::active().ember); // active = ember
        assert_eq!(sym(&b, 2, 1), '1'); // text region starts on row 1 now
    }

    #[test]
    fn command_popup_lists_matching_commands() {
        // C2: typing ":b" pops up the b-prefixed ex-commands above the command
        // line; the cursor stays on the command line itself.
        let big = Rect::new(0, 0, 50, 14);
        let mut ed = Editor::new(None, "x", false);
        ed.handle_key(KeyEvent::char(':'));
        ed.handle_key(KeyEvent::char('b')); // ":b" -> bn bp bd bd! break bt
        let mut b = Buffer::empty(big);
        let cur = render(&ed, big, &mut b);
        // 6 matches (the debugger `break` + `bt` join the buffer verbs) ->
        // box_h 8; by = 13-8 = 5; inner.y = 6; row 0 = ":bn  ..." (COMMANDS order).
        assert_eq!(sym(&b, 1, 6), ':');
        assert_eq!(sym(&b, 2, 6), 'b');
        assert_eq!(sym(&b, 3, 6), 'n');
        // the command line still shows ":b" on the status row and owns the cursor.
        assert_eq!(sym(&b, 0, 13), ':');
        assert_eq!(sym(&b, 1, 13), 'b');
        assert_eq!(cur, (2, 13)); // cursor after ":b" on the command line
    }

    #[test]
    fn ut_keyword_gets_syntax_colour() {
        // A `.ut` buffer highlights `if` as a keyword (Bonfire slate). The 'f'
        // (col 1) is not under the cursor (col 0), so it shows the syntax fg.
        let ed = Editor::new(Some("x.ut".into()), "if x", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(sym(&b, 5, 0), 'f');
        assert_eq!(b.get(5, 0).unwrap().style.fg, theme::active().slate);
    }

    #[test]
    fn non_ut_buffer_is_not_highlighted() {
        // The same text in a non-`.ut` buffer keeps the body fg (no language).
        let ed = Editor::new(Some("plain".into()), "if x", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(sym(&b, 5, 0), 'f');
        assert_eq!(b.get(5, 0).unwrap().style.fg, theme::active().fg);
    }

    #[test]
    fn multi_select_paints_all_matches() {
        // %, s, "b", Enter -> every 'b' (not the gap) carries the selection bg.
        let mut ed = Editor::new(None, "b b", false);
        ed.handle_key(KeyEvent::char('%'));
        ed.handle_key(KeyEvent::char('s'));
        ed.handle_key(KeyEvent::char('b'));
        ed.handle_key(KeyEvent::new(KeyCode::Enter));
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // gutter 4: 'b'@4, ' '@5, 'b'@6.
        assert_eq!(b.get(6, 0).unwrap().style.bg, theme::active().violet); // the 2nd match is selected
        assert_ne!(b.get(5, 0).unwrap().style.bg, theme::active().violet); // the gap is not
    }

    #[test]
    fn hint_renders_on_a_pristine_buffer() {
        // The faint `hint: type :help` (16 chars) is right-aligned on the text
        // area's last row (y=3 in a 20x5 area): x = 20 - 16 = 4.
        let ed = Editor::new(None, "", false);
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_eq!(sym(&b, 4, 3), 'h');
        assert_eq!(sym(&b, 5, 3), 'i');
        assert_eq!(b.get(4, 3).unwrap().style.fg, theme::active().dim);
    }

    #[test]
    fn hint_hidden_once_modified() {
        let mut ed = Editor::new(None, "", false);
        ed.handle_key(KeyEvent::char('i'));
        ed.handle_key(KeyEvent::char('z'));
        ed.handle_key(KeyEvent::new(KeyCode::Esc)); // modified -> no hint
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        assert_ne!(sym(&b, 4, 3), 'h');
    }

    #[test]
    fn multi_carets_paint_blocks_during_insert() {
        // %, s "a", Enter, c, "X" -> "X X" with a caret block at each head.
        let mut ed = Editor::new(None, "a a", false);
        ed.handle_key(KeyEvent::char('%'));
        ed.handle_key(KeyEvent::char('s'));
        ed.handle_key(KeyEvent::char('a'));
        ed.handle_key(KeyEvent::new(KeyCode::Enter));
        ed.handle_key(KeyEvent::char('c'));
        ed.handle_key(KeyEvent::char('X'));
        let mut b = Buffer::empty(area());
        render(&ed, area(), &mut b);
        // "X X": carets at (0,1) and (0,3). The non-primary caret paints a moss
        // (Insert accent) block at col 3 -> x = gutter(4) + 3 = 7.
        assert_eq!(b.get(7, 0).unwrap().style.bg, theme::active().green);
    }

    // -- the language-server overlays (8e-2c) ------------------------------

    /// Does any row of the rendered frame contain `needle`?
    fn frame_has(b: &Buffer, a: Rect, needle: &str) -> bool {
        (0..a.height).any(|y| row_text(b, y, a.width).contains(needle))
    }

    #[test]
    fn words_that_the_row_has_no_room_for_are_shown_whole() {
        let a = Rect::new(0, 0, 40, 10);
        let words =
            "not saved; the text is in work.nora-save; work may be incomplete: no space left";
        let mut ed = Editor::new(Some("work".into()), "text", false);
        ed.set_status(words.into());
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "message"));
        let lines = (0..a.height - 1).map(|y| row_text(&b, y, a.width));
        let inner = |l: String| l.chars().filter(|c| c.is_ascii()).collect::<String>();
        let shown: String = lines.map(inner).collect();
        let bare = |s: &str| s.replace(' ', "");
        assert!(bare(&shown).contains(&bare(words)), "{shown}");
        assert!(row_text(&b, a.height - 1, a.width).contains("not saved; the text is in work"));
        ed.set_status("short".into());
        render(&ed, a, &mut b);
        assert!(!frame_has(&b, a, "message"));
    }

    #[test]
    fn words_stand_there_to_the_last_one_or_say_that_they_are_cut() {
        let words = format!("not saved; the text is in {}.nora-save", "long".repeat(60));
        for (height, whole) in [(24, true), (7, false)] {
            let a = Rect::new(0, 0, 30, height);
            let mut ed = Editor::new(Some("f".into()), "x", false);
            let mut b = Buffer::empty(a);
            ed.set_status(words.clone());
            render(&ed, a, &mut b);
            let rows = (0..height - 1).map(|y| row_text(&b, y, a.width));
            let inner = |l: String| l.chars().filter(|c| c.is_ascii()).collect::<String>();
            let shown = rows.map(inner).collect::<String>().replace(' ', "");
            assert_eq!(shown.contains(&words.replace(' ', "")), whole, "{shown}");
            assert_eq!(shown.contains("..."), !whole, "{shown}");
        }
    }

    #[test]
    fn hover_draws_a_popup_over_the_text() {
        let a = Rect::new(0, 0, 30, 8);
        let mut ed = Editor::new(Some("f.go".into()), "package main", false);
        let mut b = Buffer::empty(a);
        ed.show_hover("func F(x int) error".to_string());
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "hover"));
        assert!(frame_has(&b, a, "func F(x int) error"));
    }

    #[test]
    fn hover_strips_markdown_fences_and_is_row_bounded() {
        let a = Rect::new(0, 0, 30, 24);
        let mut ed = Editor::new(Some("f.go".into()), "x", false);
        let mut b = Buffer::empty(a);
        // gopls wraps signatures in fenced code blocks; a bare ``` row would
        // just be noise in a plain-text box.
        let mut long = String::from("```go\nfunc F()\n```\n");
        for i in 0..40 {
            long.push_str(&format!("line {}\n", i));
        }
        ed.show_hover(long);
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "func F()"));
        assert!(!frame_has(&b, a, "```"));
        // Bounded: a documented symbol must not bury the code it describes.
        // HOVER_ROWS content + 2 border rows is the ceiling.
        assert!(!frame_has(&b, a, &format!("line {}", HOVER_ROWS + 2)));
    }

    #[test]
    fn a_long_hover_line_wraps_instead_of_truncating() {
        let a = Rect::new(0, 0, 20, 10);
        let mut ed = Editor::new(Some("f.go".into()), "x", false);
        let mut b = Buffer::empty(a);
        // A signature is the most useful part of a hover and exactly the part
        // that overflows one line.
        ed.show_hover("func Fetch(ctx context.Context) error".to_string());
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "func Fetch"));
        assert!(frame_has(&b, a, "error")); // the tail survived the wrap
    }

    #[test]
    fn the_completion_popup_lists_candidates_and_marks_the_selection() {
        let a = Rect::new(0, 0, 30, 10);
        let mut ed = Editor::new(Some("f.go".into()), "", false);
        let mut b = Buffer::empty(a);
        ed.handle_key(KeyEvent::char('i'));
        ed.handle_key(KeyEvent::char('P'));
        ed.show_completion(alloc::vec![
            crate::editor::Candidate {
                label: "Print".into(),
                detail: Some("func(...any)".into()),
                insert: "Print".into(),
            },
            crate::editor::Candidate {
                label: "Println".into(),
                detail: None,
                insert: "Println".into(),
            },
        ]);
        let cur = render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "complete"));
        assert!(frame_has(&b, a, "Print"));
        assert!(frame_has(&b, a, "func(...any)")); // detail shown after label
        assert!(frame_has(&b, a, "Println"));
        // The popup owns the cursor, parked on the selected row.
        assert_eq!(b.get(cur.0, cur.1).is_some(), true);
    }

    #[test]
    fn the_completion_popup_scrolls_the_selection_into_view() {
        let a = Rect::new(0, 0, 30, 20);
        let mut ed = Editor::new(Some("f.go".into()), "", false);
        let mut b = Buffer::empty(a);
        ed.handle_key(KeyEvent::char('i'));
        // More candidates than the popup can show at once -- a server can
        // easily offer hundreds.
        let items: alloc::vec::Vec<crate::editor::Candidate> = (0..COMPLETION_ROWS + 5)
            .map(|i| crate::editor::Candidate {
                label: format!("cand{}", i),
                detail: None,
                insert: format!("cand{}", i),
            })
            .collect();
        let last = items.len() - 1;
        ed.show_completion(items);
        // Walk to the last candidate.
        for _ in 0..last {
            ed.handle_key(KeyEvent::with(KeyCode::Char('n'), kaua::event::Mods::CTRL));
        }
        render(&ed, a, &mut b);
        // A popup that cannot show the highlighted candidate is useless.
        assert!(frame_has(&b, a, &format!("cand{}", last)));
        assert!(!frame_has(&b, a, "cand0 "));
    }

    // -- the debugger dashboard (8f-2) -------------------------------------

    fn dbg_ed() -> Editor {
        let mut ed = Editor::new(Some("m.go".into()), "hello\nworld", false);
        ed.set_debug_view(Some(crate::debug::DebugView {
            status: "stopped: breakpoint at main.parkLoop".into(),
            frames: alloc::vec![crate::debug::StackRow::go(
                "main.parkLoop".into(),
                "child.go:23".into(),
            )],
            locals: alloc::vec![crate::debug::VarRow {
                name: "i".into(),
                value: "3".into(),
                depth: 0,
                expandable: false,
                expanded: false,
            }],
            goroutines: alloc::vec![crate::debug::GoroutineRow {
                id: 1,
                state: "running".into(),
            }],
            console: alloc::vec!["stopped".into()],
        }));
        ed
    }

    #[test]
    fn the_dashboard_tiles_and_editor_coexist_when_roomy() {
        let a = Rect::new(0, 0, 60, 20);
        let ed = dbg_ed();
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        // The three sidebar tiles + the bottom Console are all titled.
        assert!(frame_has(&b, a, "Variables"));
        assert!(frame_has(&b, a, "Call Stack"));
        assert!(frame_has(&b, a, "Goroutines"));
        assert!(frame_has(&b, a, "Console"));
        // The tiles carry live DAP data (the Call Stack shows the frame).
        assert!(frame_has(&b, a, "parkLoop"));
        // The editor still renders in its sub-rect (gutter "1" at col 2).
        assert_eq!(sym(&b, 2, 0), '1');
        // The scroll width is the narrowed sub-rect, not the full area, so the
        // binary scrolls to the same width render draws into.
        assert_eq!(editor_area(&ed, a).width, 60 - SIDEBAR_W);
    }

    #[test]
    fn the_dashboard_collapses_on_a_small_terminal() {
        // Below the floor the editor stays full-width -- the debug data still
        // reaches the status line + `:bt`.
        let a = Rect::new(0, 0, 40, 20); // width < DASH_MIN_W
        let ed = dbg_ed();
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(!frame_has(&b, a, "Variables"));
        assert_eq!(editor_area(&ed, a).width, 40);
    }

    #[test]
    fn no_dashboard_without_a_session() {
        // A normal editor (no pushed view) is full-width -- the pre-8f render,
        // byte-for-byte (this is why the 30+ tests above never changed).
        let a = Rect::new(0, 0, 60, 20);
        let ed = Editor::new(Some("m.go".into()), "hello", false);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(!frame_has(&b, a, "Variables"));
        assert_eq!(editor_area(&ed, a).width, 60);
    }

    #[test]
    fn the_focused_tile_takes_an_ember_border() {
        let a = Rect::new(0, 0, 60, 20);
        let mut ed = dbg_ed();
        // Default focus is the editor -> the Variables tile border is dim. Its
        // top-left corner sits at the sidebar origin (60 - 28, 0).
        let corner_x = 60 - SIDEBAR_W;
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert_eq!(b.get(corner_x, 0).unwrap().style.fg, theme::active().border);
        // Tab focuses Variables -> its border goes ember.
        ed.handle_key(KeyEvent::new(KeyCode::Tab));
        let mut b2 = Buffer::empty(a);
        render(&ed, a, &mut b2);
        assert_eq!(b2.get(corner_x, 0).unwrap().style.fg, theme::active().ember);
    }

    // -- the navigable dashboard (8f-2b-1) ---------------------------------

    fn dbg_ed_n(frames: usize, locals: usize, gors: usize) -> Editor {
        let mut ed = Editor::new(Some("m.go".into()), "hello\nworld", false);
        ed.set_debug_view(Some(crate::debug::DebugView {
            status: "stopped".into(),
            frames: (0..frames)
                .map(|i| crate::debug::StackRow::go(format!("f{}", i), format!("m.go:{}", i)))
                .collect(),
            locals: (0..locals)
                .map(|i| crate::debug::VarRow {
                    name: format!("v{}", i),
                    value: i.to_string(),
                    depth: 0,
                    expandable: false,
                    expanded: false,
                })
                .collect(),
            goroutines: (0..gors)
                .map(|i| crate::debug::GoroutineRow {
                    id: i as i64,
                    state: "running".into(),
                })
                .collect(),
            console: alloc::vec!["boot".into()],
        }));
        ed
    }

    /// The first buffer row whose text contains `needle`.
    fn find_row(b: &Buffer, a: Rect, needle: &str) -> Option<u16> {
        (0..a.height).find(|&y| row_text(b, y, a.width).contains(needle))
    }

    /// Does any cell on row `y` carry background `bg`? (A selected tile row is a
    /// full-width highlight; the ember tile border/title use ember *fg* over the
    /// slate bg, so only a selection paints an ember *bg*.)
    fn row_has_bg(b: &Buffer, a: Rect, y: u16, bg: kaua::style::Color) -> bool {
        (0..a.width).any(|x| b.get(x, y).map(|c| c.style.bg == bg).unwrap_or(false))
    }

    #[test]
    fn the_focused_tiles_selected_row_is_highlighted() {
        let a = Rect::new(0, 0, 60, 24);
        let mut ed = dbg_ed_n(3, 0, 0);
        // Focus the Call Stack (Tab x2) and select frame #1 (j).
        ed.handle_key(KeyEvent::new(KeyCode::Tab));
        ed.handle_key(KeyEvent::new(KeyCode::Tab));
        ed.handle_key(KeyEvent::char('j'));
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let y = find_row(&b, a, "f1").expect("frame #1 shown");
        assert!(row_has_bg(&b, a, y, theme::active().ember), "selected row is ember");
        // The other frames are not highlighted.
        let y0 = find_row(&b, a, "f0").expect("frame #0 shown");
        assert!(!row_has_bg(&b, a, y0, theme::active().ember));
    }

    #[test]
    fn an_unfocused_tile_shows_no_row_cursor() {
        // Focus stays on the editor -> the tiles render their data but no tile
        // row carries a selection highlight (§2.3: the cursor is on the focused
        // tile only).
        let a = Rect::new(0, 0, 60, 24);
        let ed = dbg_ed_n(3, 0, 0);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let y = find_row(&b, a, "f0").expect("a frame is shown");
        assert!(!row_has_bg(&b, a, y, theme::active().ember));
    }

    #[test]
    fn a_long_tile_scrolls_to_the_selection_and_shows_a_scrollbar() {
        // More frames than the Call Stack tile is tall: selecting the last one
        // scrolls it into view and a scrollbar thumb (█) appears.
        let a = Rect::new(0, 0, 60, 30);
        let mut ed = dbg_ed_n(12, 0, 0);
        ed.handle_key(KeyEvent::new(KeyCode::Tab));
        ed.handle_key(KeyEvent::new(KeyCode::Tab)); // focus Call Stack
        ed.handle_key(KeyEvent::char('G')); // select the last frame
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(find_row(&b, a, "f11").is_some(), "the selected frame is visible");
        assert!(find_row(&b, a, "f0").is_none(), "the top frames scrolled off");
        // A scrollbar thumb glyph is drawn nowhere else in the frame.
        let has_thumb = (0..a.width)
            .any(|x| (0..a.height).any(|y| b.get(x, y).map(|c| c.symbol) == Some('\u{2588}')));
        assert!(has_thumb, "an overflowing tile shows a scrollbar");
    }

    #[test]
    fn collapsing_the_locals_group_hides_the_leaves() {
        let a = Rect::new(0, 0, 60, 24);
        let mut ed = dbg_ed_n(0, 2, 0);
        ed.handle_key(KeyEvent::new(KeyCode::Tab)); // focus Variables
        let mut open = Buffer::empty(a);
        render(&ed, a, &mut open);
        assert!(frame_has(&open, a, "v0"), "leaves show while expanded");
        ed.handle_key(KeyEvent::char('h')); // collapse the group
        let mut shut = Buffer::empty(a);
        render(&ed, a, &mut shut);
        assert!(frame_has(&shut, a, "locals"), "the group node stays");
        assert!(!frame_has(&shut, a, "v0"), "the leaves are hidden");
    }

    #[test]
    fn the_variables_tile_renders_an_expanded_struct_with_a_nested_child() {
        // A local `p` that is expandable + open, with a fetched child `a` one
        // level deeper. The tile shows the ▾ open marker and the nested child.
        let a = Rect::new(0, 0, 60, 24);
        let mut ed = dbg_ed_n(1, 0, 0);
        let mut dv = ed.debug_view().cloned().expect("a live view");
        dv.locals = alloc::vec![
            crate::debug::VarRow {
                name: "p".into(),
                value: "*main.T".into(),
                depth: 0,
                expandable: true,
                expanded: true,
            },
            crate::debug::VarRow {
                name: "a".into(),
                value: "1".into(),
                depth: 1,
                expandable: false,
                expanded: false,
            },
        ];
        ed.set_debug_view(Some(dv));
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "p = *main.T"), "the open struct row");
        assert!(frame_has(&b, a, "a = 1"), "its nested child");
        assert!(frame_has(&b, a, "\u{25BE}"), "a ▾ open marker"); // group + struct
    }

    // -- the [Space]d panel toggles (8f-2c-2) ------------------------------

    /// Drive `[Space]d <key>` on a debugging editor.
    fn space_d(ed: &mut Editor, key: char) {
        ed.handle_key(KeyEvent::char(' '));
        ed.handle_key(KeyEvent::char('d'));
        ed.handle_key(KeyEvent::char(key));
    }

    #[test]
    fn hiding_the_sidebar_gives_the_editor_the_full_width() {
        let a = Rect::new(0, 0, 60, 20);
        let mut ed = dbg_ed();
        space_d(&mut ed, 'v'); // hide the sidebar
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(!frame_has(&b, a, "Variables")); // the sidebar is gone
        assert!(frame_has(&b, a, "Console")); // the console remains
        assert_eq!(editor_area(&ed, a).width, 60); // editor reclaimed the width
    }

    #[test]
    fn hiding_the_console_removes_the_bottom_band() {
        let a = Rect::new(0, 0, 60, 20);
        let mut ed = dbg_ed();
        space_d(&mut ed, 'c'); // hide the console
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(!frame_has(&b, a, "Console")); // the console band is gone
        assert!(frame_has(&b, a, "Variables")); // the sidebar remains
        assert_eq!(editor_area(&ed, a).height, 20); // editor took the console rows
    }

    #[test]
    fn zoom_fills_the_focused_pane() {
        let a = Rect::new(0, 0, 60, 20);
        let mut ed = dbg_ed();
        // Focus the Console, then zoom it.
        for _ in 0..5 {
            if ed.dash().focus == DashPane::Console {
                break;
            }
            ed.handle_key(KeyEvent::new(KeyCode::Tab));
        }
        space_d(&mut ed, 'z');
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        // Only the Console is drawn -- the editor + the sidebar tiles are hidden.
        assert!(frame_has(&b, a, "Console"));
        assert!(!frame_has(&b, a, "Variables"));
        assert_ne!(sym(&b, 2, 0), '1'); // the editor gutter "1" is not drawn
    }

    // -- the cross-boundary stack divider (8f-3a) --------------------------

    /// A view with `n_go` Go frames then `n_kernel` kernel frames -- the order
    /// the DAP host lists them (Go, then the kernel half; section 5).
    fn dbg_ed_mixed(n_go: usize, n_kernel: usize) -> Editor {
        let mut frames: alloc::vec::Vec<crate::debug::StackRow> = (0..n_go)
            .map(|i| crate::debug::StackRow::go(format!("gofn{}", i), format!("m.go:{}", i)))
            .collect();
        frames.extend(
            (0..n_kernel)
                .map(|i| crate::debug::StackRow::kernel(format!("ksym{}", i), String::new())),
        );
        let mut ed = Editor::new(Some("m.go".into()), "hello\nworld", false);
        ed.set_debug_view(Some(crate::debug::DebugView {
            status: "stopped".into(),
            frames,
            locals: alloc::vec::Vec::new(),
            goroutines: alloc::vec::Vec::new(),
            console: alloc::vec::Vec::new(),
        }));
        ed
    }

    /// The fg colour of the `#` frame-marker cell on row `y` (every data row
    /// starts `#N ...`); `None` if the row has no marker.
    fn hash_fg(b: &Buffer, a: Rect, y: u16) -> Option<kaua::style::Color> {
        (0..a.width).find_map(|x| {
            let c = b.get(x, y)?;
            if c.symbol == '#' {
                Some(c.style.fg)
            } else {
                None
            }
        })
    }

    /// Is there an ember `─` cell anywhere in the frame? (An unfocused tile's
    /// border is dim, so the only ember box-drawing is the kernel divider.)
    fn has_ember_divider(b: &Buffer, a: Rect) -> bool {
        (0..a.width).any(|x| {
            (0..a.height).any(|y| {
                b.get(x, y)
                    .map(|c| c.symbol == '\u{2500}' && c.style.fg == theme::active().ember)
                    .unwrap_or(false)
            })
        })
    }

    #[test]
    fn the_call_stack_draws_an_ember_kernel_divider() {
        let a = Rect::new(0, 0, 60, 24);
        let ed = dbg_ed_mixed(2, 2);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "gofn0"), "a Go frame renders");
        assert!(frame_has(&b, a, "ksym0"), "a kernel frame renders");
        assert!(find_row(&b, a, "kernel").is_some(), "the divider is labelled");
        assert!(has_ember_divider(&b, a), "the divider is ember box-drawing");
    }

    #[test]
    fn kernel_frames_dim_and_sit_below_the_divider() {
        let a = Rect::new(0, 0, 60, 24);
        let ed = dbg_ed_mixed(2, 2); // editor-focused -> no row selection
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let y_go = find_row(&b, a, "gofn1").expect("last Go frame");
        let y_div = find_row(&b, a, "kernel").expect("the divider");
        let y_k = find_row(&b, a, "ksym0").expect("first kernel frame");
        // Order: Go frames, then the divider, then the kernel frames.
        assert!(y_go < y_div && y_div < y_k, "the divider sits at the boundary");
        // The Go frame is body-text; the kernel frame is dim.
        assert_eq!(hash_fg(&b, a, y_go), Some(theme::active().fg));
        assert_eq!(hash_fg(&b, a, y_k), Some(theme::active().dim));
    }

    #[test]
    fn an_all_go_stack_has_no_divider() {
        let a = Rect::new(0, 0, 60, 24);
        let ed = dbg_ed_mixed(3, 0);
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        assert!(frame_has(&b, a, "gofn2"), "the frames render");
        assert!(!has_ember_divider(&b, a), "no divider without a kernel half");
    }

    #[test]
    fn selecting_a_kernel_frame_highlights_it_not_the_divider() {
        // The selection is a frame index -- j past the Go frames lands on the
        // kernel frame, never on the visual-only divider.
        let a = Rect::new(0, 0, 60, 24);
        let mut ed = dbg_ed_mixed(2, 2);
        ed.handle_key(KeyEvent::new(KeyCode::Tab));
        ed.handle_key(KeyEvent::new(KeyCode::Tab)); // focus Call Stack
        ed.handle_key(KeyEvent::char('j'));
        ed.handle_key(KeyEvent::char('j')); // frame index 2 = first kernel frame
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let y_k = find_row(&b, a, "ksym0").expect("first kernel frame");
        assert!(row_has_bg(&b, a, y_k, theme::active().ember), "the kernel frame is selected");
        let y_div = find_row(&b, a, "kernel").expect("the divider");
        assert!(!row_has_bg(&b, a, y_div, theme::active().ember), "the divider is not selectable");
    }

    // -- the stopped-line marker (debugger follow + highlight) -------------

    #[test]
    fn the_stopped_line_shows_the_debug_marker() {
        // follow_debug marks a line; the editor render draws a ▸ in its gutter
        // (no dashboard needed -- the plain render honors the debug line).
        let a = Rect::new(0, 0, 40, 10);
        let mut ed = Editor::new(Some("m.go".into()), "one\ntwo\nthree\nfour", false);
        ed.follow_debug("m.go", 2); // stop at line 3 ("three")
        let mut b = Buffer::empty(a);
        render(&ed, a, &mut b);
        let y = find_row(&b, a, "three").expect("the stopped line renders");
        let marked =
            (0..a.width).any(|x| b.get(x, y).map(|c| c.symbol == '\u{25B8}').unwrap_or(false));
        assert!(marked, "the stopped line carries a ▸ execution marker");
        // Only the stopped line is marked.
        let y0 = find_row(&b, a, "one").expect("line 1 renders");
        let unmarked =
            (0..a.width).all(|x| b.get(x, y0).map(|c| c.symbol != '\u{25B8}').unwrap_or(true));
        assert!(unmarked, "a non-stopped line has no marker");
    }
}
