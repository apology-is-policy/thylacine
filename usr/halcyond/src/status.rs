// status -- the status bar's rules (HALCYON.md 13.6 H-3d; HALCYON-VISUAL
// section 6; the operator's Daylight mockups for the content): the pure
// half. One bar at the bottom of the screen, 20px, dark against the light
// theme -- the one piece of chrome that belongs to the system rather than
// to any pane. Five slots, left to right: workspaces (ONE filled indicator
// until a workspace list exists -- the 2026-09-02 vote), the focused
// context (the focused tile's program, its working directory, its
// running-or-last command -- centred in what the other slots leave), the
// mode, condition (the turnstile and `ok` / `exit N` in the key's ink, from the
// focused pane's recorded status -- the SAME record the live tile keys; the
// bar is the redundant channel), and the clock. Every slot is the
// proportional face (section 7: a path or a command in chrome is
// proportional; a mono island means a program's verbatim output, which no
// chrome is). The bin (`statusset`) owns the surface and the sources; every
// pixel decision is here, under host tests.

use alloc::string::String;
use alloc::vec::Vec;

use cartoon::{Cartoon, GlyphRef, Op};
use libhalcyon::theme::{Argb, Theme};

use crate::layout::Sheet;
use crate::raster::{GlyphSource, FACE_BODY};

/// The bar's typeface size (the mockups' `.hal-status`: 10px), LOGICAL --
/// the sheet scales it (HALCYON-SCALE 6).
pub const STATUS_PX: f32 = 10.0;

/// The condition slot's state -- the focused pane's `status` file, section
/// 1.4's two states (sage / cinnabar) plus idle.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Condition {
    Idle,
    Ok,
    Err,
}

/// The pane's recorded status text (`resting|ok|err`) as a condition. Only
/// `err` is the failure state; `ok` AND `resting` are the good one --
/// section 4.2's "exit 0 (or nothing has run yet)" is one state, and the
/// mockup shows `⊢ ok` on a tile nothing has run in. Anything else
/// (unreadable, unknown) is idle: the slot claims nothing.
pub fn condition_for(status: &str) -> Condition {
    match status.trim() {
        "ok" | "resting" => Condition::Ok,
        "err" => Condition::Err,
        _ => Condition::Idle,
    }
}

/// What the bar shows. `workspaces` is the ascending list of live workspace
/// NUMBERS and `active` is a POSITION into it (the painter compares
/// `i == active` over the chips it lays out), both fed from the `layout`
/// header's `workspaces <list> active <number>` since S4, with the
/// number-to-position resolution happening once, in `statusset::model_from`.
///
/// The split is deliberate: a position is the right thing for PAINTING, and
/// the number is the right thing for the LABEL. Before S4 they were the same
/// value plus one, which is exactly why a sparse set broke the labels.
#[derive(Clone, PartialEq, Eq, Debug)]
pub struct StatusModel {
    pub workspaces: Vec<u8>,
    pub active: u8,
    pub mode: crate::modeview::DisplayMode,
    /// Said beside the mode, which stays the mode it is (HALCYON-INTERACTION 4).
    pub readonly: bool,
    /// The focused tile's program (its strip's name); empty when nothing is
    /// focused.
    pub name: String,
    /// The focused tile's working directory (OSC 7); empty otherwise.
    pub cwd: String,
    /// The focused tile's running-or-last command; empty otherwise.
    pub cmd: String,
    pub condition: Condition,
    /// The focused tile's last exit code (the `exit N` label); None when
    /// unknown -- the label then says `err`.
    pub exit_code: Option<i64>,
    /// Hours and minutes (the wall clock's UTC; the RTC's own zone).
    pub hour: u8,
    pub minute: u8,
    /// HALCYON-INSTRUMENT 8.2 / 14.3: a transient status message (text,
    /// is-a-refusal) that REPLACES the condition slot while it lives --
    /// `amber` for an action, `error` for a refusal such as `FINAL TILE IS
    /// PROTECTED`; the live model returns when it expires (the bin's
    /// timer, `StatusBar::notify`).
    pub notice: Option<(String, bool)>,
    /// The text a search is being asked for: it takes the footer's label
    /// slot, the legacy bar's context slot, a bar after its end. Any notice
    /// is shown beside it.
    pub query: Option<String>,
    /// HALCYON-INSTRUMENT 8.2: a command is running in the focused tile
    /// now (the transcript's open block has a cmd mark and no exit) -- the
    /// footer's RUNNING state; the legacy bar ignores it.
    pub running: bool,
    /// 8.2: the workspace's panes (`rail::pane_count`), the footer's right
    /// group.
    pub pane_count: u32,
    /// 8.2: the session's host name when one exists; `LOCAL` otherwise.
    pub host: Option<String>,
    /// 8.2: the chord hints (`rail::hints_from_chords`), the footer's
    /// centre.
    pub hints: Vec<(String, String)>,
}

impl StatusModel {
    pub fn empty() -> StatusModel {
        StatusModel {
            workspaces: alloc::vec![1],
            active: 0,
            mode: crate::modeview::DisplayMode::Application,
            readonly: false,
            name: String::new(),
            cwd: String::new(),
            cmd: String::new(),
            condition: Condition::Idle,
            exit_code: None,
            hour: 0,
            minute: 0,
            notice: None,
            query: None,
            running: false,
            pane_count: 1,
            host: None,
            hints: Vec::new(),
        }
    }

    /// The mode of the focused tile's inspection, if it has one, or else what
    /// the program there reports; and the search text it takes. What there is to
    /// say of that stays while it holds, over a passing notice.
    pub fn set_inspection(
        &mut self,
        i: Option<&crate::inspect::Inspection>,
        reported: Option<(libhalcyon::interaction_wire::Mode, bool)>,
    ) {
        (self.mode, self.readonly) = crate::modeview::DisplayMode::terminal(i.map(|i| i.mode()), reported);
        self.query = None;
        if let Some((text, note)) = i.and_then(|i| i.asking()) {
            self.query = Some(text.into());
            if let Some((words, refusal)) = note.map(|n| n.words()) {
                self.notice = Some((words.into(), refusal));
            }
        }
    }
}

/// The most of a query's end a bar tries to show, in characters.
const QUERY_SHOWN: usize = 256;

/// `text` cut from its start to what `fits`, with an ellipsis: whoever types
/// it reads its end.
pub(crate) fn tail_that_fits(text: &str, mut fits: impl FnMut(&str) -> bool) -> String {
    if text.chars().nth(QUERY_SHOWN).is_none() && fits(text) {
        return String::from(text);
    }
    let from = |i: usize| alloc::format!("\u{2026}{}", &text[i..]);
    let mut cuts: Vec<usize> = text.char_indices().rev().take(QUERY_SHOWN).map(|c| c.0).collect();
    cuts.reverse();
    let n = cuts.partition_point(|&i| !fits(&from(i)));
    cuts.get(n).map_or(String::new(), |&i| from(i))
}

/// The context slot's text: the parts joined by the middle dot, empties
/// dropped -- "transcript · /lib/aurora · make check".
pub fn context_text(name: &str, cwd: &str, cmd: &str) -> String {
    let mut out = String::new();
    for part in [name, cwd, cmd] {
        let p = part.trim();
        if p.is_empty() {
            continue;
        }
        if !out.is_empty() {
            out.push_str(" \u{b7} ");
        }
        out.push_str(p);
    }
    out
}

/// The condition's label: `ok`; `exit N` (or `err` with no code known);
/// nothing while idle. The STATE is the pane's recorded status -- the one
/// record the live tile keys -- and the code is the transcript's own peek;
/// the two diverge only when a status write was refused, and then the
/// label follows the state word (`err`, never `exit 0` in cinnabar): a
/// label must never contradict its ink.
pub fn condition_label(c: Condition, exit_code: Option<i64>) -> String {
    match c {
        Condition::Idle => String::new(),
        Condition::Ok => String::from("ok"),
        Condition::Err => match exit_code {
            Some(n) if n != 0 => {
                let mut s = String::new();
                let _ = core::fmt::write(&mut s, format_args!("exit {}", n));
                s
            }
            _ => String::from("err"),
        },
    }
}

/// The condition's ink (the mockups' `.hal-status-ok` / `-err`): ember for
/// the good state -- sage does not read on the dark bar, and the ember is
/// the theme's own accent, the same "fine, carry on" the turnstile means at
/// the prompt -- and the cinnabar key for a failure.
pub fn condition_ink(d: &Theme, c: Condition) -> Argb {
    match c {
        Condition::Idle => d.status_idle,
        Condition::Ok => d.ember,
        Condition::Err => d.cinnabar.key,
    }
}

/// Where each slot landed, in bar pixels (x, w) -- the witness reads these
/// off the bin's say line to know where to look. `ctx` is the span the
/// context may use; `ctx_ink` is where its text actually landed (centred
/// when it fits, from the span's left when it had to truncate).
#[derive(Clone, Copy, PartialEq, Eq, Debug, Default)]
pub struct Slots {
    pub ws: (i32, i32),
    pub ctx: (i32, i32),
    pub ctx_ink: (i32, i32),
    pub cond: (i32, i32),
    pub clock: (i32, i32),
    pub mode: (i32, i32),
}

impl Slots {
    /// The slots that do not move with the content: the workspaces and
    /// the clock (tabular digits: every `HH:MM` is one width); the context
    /// span, where its text landed, and the condition slot are zeroed. The
    /// say line is keyed on this plus the condition STATE, never on a
    /// width the content decides -- the centred text's landing moves with
    /// every context text, and the condition slot's width with every
    /// distinct exit code (`exit 1` / `exit 12` / `exit 127`), and a say
    /// per paint writes itself into the console transcript it witnesses
    /// (the drain mirrors every daemon line), which is one extra row after
    /// a command for the row-relative legs. A witness reads the slot rects
    /// off the say of the paint that CHANGED the state.
    pub fn stable(&self) -> Slots {
        Slots {
            ctx: (0, 0),
            ctx_ink: (0, 0),
            cond: (0, 0),
            // Its width is fixed, but its position follows the condition.
            mode: (0, 0),
            ..*self
        }
    }
}

/// The horizontal padding at the bar's ends and around the context (logical).
const PAD: i32 = 8;
/// The gap inside the right group (condition, clock).
const GAP: i32 = 8;
/// A workspace indicator's horizontal padding; the box is the bar's height.
const WS_PAD: i32 = 7;
/// The turnstile, the prompt's own glyph, leading the condition label.
const TURNSTILE: char = '\u{22A2}';

struct Run {
    refs: Vec<GlyphRef>,
    width: i32,
}

fn shape(gs: &mut GlyphSource, px: f32, text: &str) -> Run {
    // The sub-pixel pen, via the shared shaper (HALCYON-TYPE 4.3).
    let (refs, width) = gs.shape_run(FACE_BODY, px, text.chars());
    Run { refs, width }
}

/// The bar's display list for a `w` x `h` surface at the sheet's scale,
/// and where the slots landed. Right to left: the clock, the condition;
/// then the workspaces at the left; the context takes what is left between
/// them -- centred there when it fits, else from the left, truncated with
/// an ellipsis (the slot that yields). A zero-sized bar yields an empty
/// list.
pub fn status_list(
    m: &StatusModel,
    w: u32,
    h: u32,
    sheet: &Sheet,
    gs: &mut GlyphSource,
) -> (Cartoon, Slots) {
    // The source follows the sheet in force at every painter entry (r2 A-F2).
    gs.set_kerning(sheet.kerning);
    // HALCYON-INSTRUMENT 8.2: under the Instrument profile the bar is the
    // bottom rail (`rail::footer_list`); the legacy list below is
    // retains its own typography and slot arrangement.
    if sheet.profile == libhalcyon::instrument::Profile::Instrument {
        return crate::rail::footer_list(m, w, h, sheet, gs);
    }
    let mut cart = Cartoon::new();
    let mut slots = Slots::default();
    if w == 0 || h == 0 {
        return (cart, slots);
    }
    let d = &sheet.theme;
    let (wi, hi) = (w as i32, h as i32);
    let px = sheet.px(STATUS_PX);
    let (pad, gap, ws_pad) = (sheet.ipx(PAD), sheet.ipx(GAP), sheet.ipx(WS_PAD));
    cart.ops.push(Op::Clear { color: d.status_bg });
    let (asc, desc) = gs
        .line_metrics(FACE_BODY, px)
        .map(|mm| (mm.ascent, mm.descent))
        .unwrap_or((8, 2));
    let baseline = (hi - (asc + desc)) / 2 + asc;
    let gen = gs.gen();

    // The clock, right-aligned, in the bar's muted ink.
    let mut clock = String::new();
    let _ = core::fmt::write(&mut clock, format_args!("{:02}:{:02}", m.hour, m.minute));
    let crun = shape(gs, px, &clock);
    let clock_x = wi - pad - crun.width;
    if !crun.refs.is_empty() && clock_x > 0 {
        cart.push_glyphs(gen, clock_x, baseline, d.status_muted, &crun.refs);
    }
    slots.clock = (clock_x, crun.width);

    // The condition: the turnstile + its label in the key's ink, left of
    // the clock; nothing (and no width) while idle. A transient notice
    // (8.2) takes the slot instead, uppercase, in the refusal or the action
    // ink -- the same two keys the condition uses -- until it expires.
    let (label, ink) = match &m.notice {
        Some((text, refusal)) => (
            text.to_uppercase(),
            if *refusal { d.cinnabar.key } else { d.ember },
        ),
        None => (
            condition_label(m.condition, m.exit_code),
            condition_ink(d, m.condition),
        ),
    };
    let (cond_x, cond_w) = if label.is_empty() {
        (clock_x - gap, 0)
    } else {
        let mut text = String::new();
        if m.notice.is_none() {
            text.push(TURNSTILE);
            text.push(' ');
        }
        text.push_str(&label);
        // A long notice yields room to the mode chip and the clock.
        let mut run = shape(gs, px, &text);
        let limit = (wi / 2).max(0);
        if run.width > limit {
            let ell = shape(gs, px, "\u{2026}");
            while run.width + ell.width > limit {
                match run.refs.pop() {
                    Some(g) => run.width -= g.advance,
                    None => break,
                }
            }
            if ell.width <= limit {
                run.refs.extend_from_slice(&ell.refs);
                run.width += ell.width;
            }
        }
        let x = clock_x - gap - run.width;
        if !run.refs.is_empty() && x > 0 {
            cart.push_glyphs(gen, x, baseline, ink, &run.refs);
        }
        (x, run.width)
    };
    slots.cond = (cond_x, cond_w);
    let mode_run = shape(gs, px, m.mode.label());
    let mode_pad = sheet.ipx(5).max(1);
    let mode_text_w = crate::modeview::DisplayMode::ALL.iter()
        .map(|mode| shape(gs, px, mode.label()).width).max().unwrap_or(0);
    let mode_w = mode_text_w + 2 * mode_pad;
    let mode_x = cond_x - gap - mode_w;
    slots.mode = (mode_x, mode_w);


    // The workspaces: one indicator per workspace, the bar's full height;
    // the active one an ember box with the number in the bar's own dark,
    // the rest the number in `status_idle` on the bar.
    let mut x = pad;
    // S4: one indicator per LIVE NUMBER. The bound is the list's length and
    // the label is the number itself -- `i + 1` was the number only while the
    // set was dense. `m.active` stays a POSITION, so the active test is
    // unchanged. (The rail carries the other painter of this pair; a fix to
    // one of them is not a property of the system.)
    // r2 F5: the floor goes on the u8 side, as the rail's painter already
    // does it. The two painters were each safe by a DIFFERENT accident; the
    // parser's bound now covers both, and matching them removes the asymmetry
    // that made that worth arguing about.
    let ws_count = (m.workspaces.len() as u8).max(1);
    for i in 0..ws_count {
        let label_num = m.workspaces.get(i as usize).copied().unwrap_or(i + 1);
        let mut num = String::new();
        let _ = core::fmt::write(&mut num, format_args!("{}", label_num));
        let nrun = shape(gs, px, &num);
        let box_w = nrun.width + 2 * ws_pad;
        if i == m.active {
            cart.ops.push(Op::Rect {
                x,
                y: 0,
                w: box_w as u32,
                h: h,
                color: d.ember,
            });
            if !nrun.refs.is_empty() {
                cart.push_glyphs(gen, x + ws_pad, baseline, d.status_bg, &nrun.refs);
            }
        } else if !nrun.refs.is_empty() {
            cart.push_glyphs(gen, x + ws_pad, baseline, d.status_idle, &nrun.refs);
        }
        x += box_w;
    }
    slots.ws = (pad, x - pad);

    // The context, in what is left between the workspaces and the right
    // group: centred when it fits, else from the left with an ellipsis.
    let span_x = x + pad;
    let mut right = mode_x;
    if m.readonly {
        let words = shape(gs, px, "read only");
        let at = mode_x - gap - words.width;
        if at > span_x {
            cart.push_glyphs(gen, at, baseline, d.status_muted, &words.refs);
            right = at;
        }
    }
    let avail = right - pad - span_x;
    slots.ctx = (span_x, avail.max(0));
    if let Some(q) = m.query.as_ref().filter(|_| avail > sheet.mark_w) {
        let text = tail_that_fits(&alloc::format!("/{q}"), |s| shape(gs, px, s).width <= avail - sheet.mark_w);
        let run = shape(gs, px, &text);
        cart.push_glyphs(gen, span_x, baseline, d.status_fg, &run.refs);
        cart.ops.push(Op::Rect {
            x: span_x + run.width,
            y: baseline - asc,
            w: sheet.mark_w as u32,
            h: (asc + desc) as u32,
            color: d.status_fg,
        });
        slots.ctx_ink = (span_x, run.width + sheet.mark_w);
    } else if avail > 0 {
        let text = context_text(&m.name, &m.cwd, &m.cmd);
        let mut run = shape(gs, px, &text);
        if run.width <= avail {
            let tx = span_x + (avail - run.width) / 2;
            if !run.refs.is_empty() {
                cart.push_glyphs(gen, tx, baseline, d.status_fg, &run.refs);
            }
            slots.ctx_ink = (tx, run.width);
        } else {
            let ell = shape(gs, px, "\u{2026}");
            while run.width + ell.width > avail {
                match run.refs.pop() {
                    Some(g) => run.width -= g.advance,
                    None => break,
                }
            }
            run.refs.extend_from_slice(&ell.refs);
            run.width += ell.width;
            if !run.refs.is_empty() {
                cart.push_glyphs(gen, span_x, baseline, d.status_fg, &run.refs);
            }
            slots.ctx_ink = (span_x, run.width);
        }
    }
    let mode_inset = sheet.ipx(1).max(1);
    if mode_x >= 0 && hi > 2 * mode_inset {
        let (fill, ink) = m.mode.colors(d);
        cart.ops.push(Op::Rect { x: mode_x, y: mode_inset, w: mode_w as u32,
            h: (hi - 2 * mode_inset) as u32, color: fill });
        cart.push_glyphs(gen, mode_x + (mode_w - mode_run.width) / 2, baseline, ink, &mode_run.refs);
    }

    (cart, slots)
}

/// The bar's height: the one vertical unit (Daylight 8) at the sheet's
/// scale -- the compositor carves the same `Metrics::at` value.
pub fn bar_height(sheet: &Sheet) -> u32 {
    sheet.metrics.status_h as u32
}

#[cfg(test)]
mod tests {
    use super::*;
    use libhalcyon::theme::DAYLIGHT;

    fn sheet() -> Sheet {
        crate::layout::daylight_sheet(100)
    }

    fn model() -> StatusModel {
        StatusModel {
            workspaces: alloc::vec![1],
            active: 0,
            mode: crate::modeview::DisplayMode::Application,
            readonly: false,
            name: String::from("transcript"),
            cwd: String::from("/lib/aurora"),
            cmd: String::from("make check"),
            condition: Condition::Ok,
            exit_code: Some(0),
            hour: 14,
            minute: 22,
            notice: None,
            query: None,
            running: false,
            pane_count: 1,
            host: None,
            hints: Vec::new(),
        }
    }

    /// The glyph runs of a list: (x, ink, glyph count, width), in order.
    fn runs(c: &Cartoon) -> Vec<(i32, Argb, usize, i32)> {
        c.ops
            .iter()
            .filter_map(|op| match *op {
                Op::Glyphs {
                    baseline_x,
                    color,
                    start,
                    count,
                    ..
                } => {
                    let g = &c.runs[start as usize..(start + count) as usize];
                    Some((baseline_x, color, g.len(), g.iter().map(|r| r.advance).sum()))
                }
                _ => None,
            })
            .collect()
    }

    #[test]
    fn condition_is_the_panes_two_states_plus_idle() {
        assert_eq!(condition_for("ok\n"), Condition::Ok);
        assert_eq!(condition_for("err"), Condition::Err);
        assert_eq!(
            condition_for("resting\n"),
            Condition::Ok,
            "nothing run yet is the good state (section 4.2)"
        );
        assert_eq!(condition_for(""), Condition::Idle, "unreadable claims nothing");
        assert_eq!(
            condition_for("warning"),
            Condition::Idle,
            "warnings do not promote"
        );
    }

    #[test]
    fn the_label_is_ok_or_the_exit_code() {
        assert_eq!(condition_label(Condition::Ok, Some(0)), "ok");
        assert_eq!(condition_label(Condition::Ok, None), "ok");
        assert_eq!(condition_label(Condition::Err, Some(1)), "exit 1");
        assert_eq!(condition_label(Condition::Err, Some(-1)), "exit -1");
        assert_eq!(condition_label(Condition::Err, None), "err");
        assert_eq!(condition_label(Condition::Idle, Some(3)), "");
        assert_eq!(
            condition_label(Condition::Err, Some(i64::MIN)),
            "exit -9223372036854775808"
        );
    }

    #[test]
    fn a_label_never_contradicts_its_state() {
        // The state is the pane's record, the code the transcript's peek;
        // after a refused status write they diverge (a refused `ok` after
        // an `err`, or the reverse). The label then follows the STATE word
        // -- never `exit 0` in cinnabar, never `exit 3` in ember.
        assert_eq!(condition_label(Condition::Err, Some(0)), "err");
        assert_eq!(condition_label(Condition::Ok, Some(3)), "ok");
    }

    #[test]
    fn the_condition_inks_are_the_mockups() {
        assert_eq!(condition_ink(&DAYLIGHT, Condition::Ok), DAYLIGHT.ember);
        assert_eq!(
            condition_ink(&DAYLIGHT, Condition::Err),
            DAYLIGHT.cinnabar.key
        );
        assert_eq!(
            condition_ink(&DAYLIGHT, Condition::Idle),
            DAYLIGHT.status_idle
        );
    }

    #[test]
    fn context_joins_the_present_parts_with_the_middle_dot() {
        assert_eq!(
            context_text("transcript", "/lib/aurora", "make check"),
            "transcript \u{b7} /lib/aurora \u{b7} make check"
        );
        assert_eq!(context_text("hx", "", ""), "hx");
        assert_eq!(context_text("", "/x", ""), "/x");
        assert_eq!(context_text("", "", ""), "");
    }

    #[test]
    fn the_list_is_dark_ground_then_the_four_slots_right_to_left_of_each_other() {
        let mut gs = GlyphSource::new_vendored(64);
        let (c, s) = status_list(&model(), 1280, 20, &sheet(), &mut gs);
        assert!(matches!(c.ops[0], Op::Clear { color: 0xFF1A120A }));
        assert!(
            s.ws.0 == PAD && s.ws.1 >= 2 * WS_PAD,
            "the workspace indicator at the left: {:?}",
            s.ws
        );
        assert!(s.ctx.0 > s.ws.0 + s.ws.1, "the context after the workspaces");
        assert!(s.cond.0 > s.ctx.0, "the condition after the context");
        assert!(
            s.clock.0 > s.cond.0 + s.cond.1,
            "the clock after the condition"
        );
        assert!(
            s.clock.0 + s.clock.1 <= 1280 - PAD,
            "the clock ends inside the right pad"
        );
        // The active indicator is an ember box the bar's full height.
        assert!(
            c.ops.iter().any(|o| matches!(
                o,
                Op::Rect {
                    x: PAD,
                    y: 0,
                    h: 20,
                    color: 0xFFE07840,
                    ..
                }
            )),
            "the ember box, full height"
        );
        let r = runs(&c);
        // The condition run: the turnstile + " ok" in ember; the clock in
        // the muted ink; the context centred in its span in the bar's ink.
        let cond = r
            .iter()
            .find(|x| x.0 == s.cond.0)
            .expect("the condition run at its slot");
        assert_eq!(cond.1, DAYLIGHT.ember);
        assert_eq!(cond.2, "\u{22A2} ok".chars().count());
        assert_eq!(cond.3, s.cond.1);
        let clock = r.iter().find(|x| x.0 == s.clock.0).expect("the clock run");
        assert_eq!(clock.1, DAYLIGHT.status_muted);
        let ctx = r
            .iter()
            .find(|x| x.0 == s.ctx_ink.0 && x.1 == DAYLIGHT.status_fg)
            .expect("the context run");
        assert_eq!(ctx.3, s.ctx_ink.1);
        let left = s.ctx_ink.0 - s.ctx.0;
        let right = (s.ctx.0 + s.ctx.1) - (s.ctx_ink.0 + s.ctx_ink.1);
        assert!(
            (left - right).abs() <= 1,
            "centred in the span: left margin {} vs right {}",
            left,
            right
        );
        // A failure: the same slot in cinnabar, labelled with the code; the
        // clock does not move with the condition's width.
        let (e, es) = status_list(
            &StatusModel {
                condition: Condition::Err,
                exit_code: Some(1),
                ..model()
            },
            1280,
            20,
            &sheet(),
            &mut gs,
        );
        assert_eq!(es.clock, s.clock, "the clock does not move with the condition");
        let er = runs(&e);
        let econd = er
            .iter()
            .find(|x| x.0 == es.cond.0)
            .expect("the failure's condition run");
        assert_eq!(econd.1, DAYLIGHT.cinnabar.key);
        assert_eq!(econd.2, "\u{22A2} exit 1".chars().count());
        assert!(es.cond.1 > s.cond.1, "`exit 1` is wider than `ok`");
        // Idle: no condition drawn, no width; the context span reaches the
        // clock's gap.
        let (ci, is) = status_list(
            &StatusModel {
                condition: Condition::Idle,
                ..model()
            },
            1280,
            20,
            &sheet(),
            &mut gs,
        );
        assert_eq!(is.cond.1, 0);
        assert!(
            !runs(&ci).iter().any(|x| x.1 == DAYLIGHT.ember && x.0 > PAD + 2 * WS_PAD),
            "no ember run beyond the workspace box while idle"
        );
        assert!(is.ctx.1 > s.ctx.1, "the context span grew into the idle slot");
    }

    // The say line's key: two paints whose only difference is where the
    // centred context landed share one geometry (no say between them); a
    // condition change moves the slots and does not.
    #[test]
    fn the_say_key_ignores_every_width_the_content_decides() {
        let mut gs = GlyphSource::new_vendored(64);
        let (_, a) = status_list(&model(), 1280, 20, &sheet(), &mut gs);
        let (_, b) = status_list(
            &StatusModel {
                cmd: String::from("a much longer command line than before"),
                ..model()
            },
            1280,
            20,
            &sheet(),
            &mut gs,
        );
        assert_ne!(a.ctx_ink, b.ctx_ink, "the centred text moved");
        assert_eq!(a.stable(), b.stable(), "the key did not");
        let err = |code: i64, gs: &mut GlyphSource| {
            status_list(
                &StatusModel {
                    condition: Condition::Err,
                    exit_code: Some(code),
                    ..model()
                },
                1280,
                20,
                &sheet(),
                gs,
            )
            .1
        };
        let (e1, e12, e127) = (err(1, &mut gs), err(12, &mut gs), err(127, &mut gs));
        assert!(e1.cond.1 < e12.cond.1 && e12.cond.1 < e127.cond.1, "the label widens with the code");
        assert_ne!(e1.ctx.1, e127.ctx.1, "and the context span shrinks with it");
        assert_eq!(e1.stable(), e12.stable(), "a wider code is not a new say");
        assert_eq!(e1.stable(), e127.stable());
        assert_eq!(a.stable(), e1.stable(), "ok vs err: the STATE rides beside the key, not inside it");
        assert_eq!(a.stable().ws, a.ws, "the workspaces stay in the key");
        assert_eq!(a.stable().clock, a.clock, "and so does the clock");
    }

    #[test]
    fn a_narrow_bar_truncates_the_context_from_the_left_and_keeps_the_rest() {
        let mut gs = GlyphSource::new_vendored(64);
        let wide = status_list(&model(), 1280, 20, &sheet(), &mut gs);
        let narrow = status_list(&model(), 200, 20, &sheet(), &mut gs);
        assert!(narrow.1.ctx.1 < wide.1.ctx.1);
        assert!(
            narrow.1.clock.0 + narrow.1.clock.1 <= 200 - PAD,
            "the clock still fits"
        );
        assert!(
            narrow.0.runs.len() < wide.0.runs.len(),
            "fewer context glyphs on the narrow bar"
        );
        assert_eq!(
            narrow.1.ctx_ink.0, narrow.1.ctx.0,
            "a truncated context starts at the span's left"
        );
        assert!(
            narrow.1.ctx_ink.1 <= narrow.1.ctx.1,
            "and ends inside it (the ellipsis counted)"
        );
        let (c, s) = status_list(&model(), 1, 20, &sheet(), &mut gs);
        assert_eq!(s.ctx.1, 0);
        assert!(matches!(c.ops[0], Op::Clear { .. }));
        assert!(status_list(&model(), 0, 20, &sheet(), &mut gs).0.ops.is_empty());
    }

    // HALCYON-SCALE 6: the bar at 200% is 40 px (the compositor's carve),
    // its pads double, the workspace box is the bar's full height, and the
    // clock ends inside the doubled right pad.
    #[test]
    fn the_bar_at_200_doubles_its_pads_and_keeps_its_slots() {
        let mut gs = GlyphSource::new_vendored(64);
        gs.set_scale(200);
        let s2 = crate::layout::daylight_sheet(200);
        assert_eq!(bar_height(&s2), 40);
        assert_eq!(bar_height(&sheet()), 20);
        let (c, s) = status_list(&model(), 1280, 40, &s2, &mut gs);
        assert_eq!(s.ws.0, 2 * PAD, "the doubled left pad");
        assert!(s.ws.1 >= 2 * 2 * WS_PAD, "the doubled indicator pads: {:?}", s.ws);
        assert!(c.ops.iter().any(|o| matches!(o, Op::Rect { x: 16, y: 0, h: 40, color: 0xFFE07840, .. })), "the ember box, 40 px tall at x 16");
        assert_eq!(s.clock.0 + s.clock.1, 1280 - 2 * PAD, "the clock ends at the doubled right pad");
        let (_, s1) = status_list(&model(), 1280, 20, &sheet(), &mut gs);
        assert!(s.clock.1 > s1.clock.1 * 3 / 2, "the clock is wider at 2.0 ({} vs {})", s.clock.1, s1.clock.1);
        assert_eq!(s.cond.0 + s.cond.1 + 2 * GAP, s.clock.0, "the condition sits a doubled gap left of the clock");
    }
    /// HALCYON-INSTRUMENT 8.2: a transient notice takes the condition slot
    /// -- uppercase, no turnstile, the refusal in the failure key and an
    /// action in the accent -- and the label returns without it.
    #[test]
    fn a_notice_replaces_the_condition_label_in_its_ink() {
        let mut gs = GlyphSource::new_vendored(64);
        let inks = |c: &Cartoon| -> Vec<(u32, u32)> {
            c.ops
                .iter()
                .filter_map(|op| match *op {
                    Op::Glyphs { color, count, .. } => Some((color, count)),
                    _ => None,
                })
                .collect()
        };
        let mut m = model();
        m.notice = Some((String::from("Final tile is protected"), true));
        let (c, slots) = status_list(&m, 800, 20, &sheet(), &mut gs);
        let runs = inks(&c);
        let refusal = runs.iter().find(|r| r.0 == DAYLIGHT.cinnabar.key).expect("the refusal ink");
        assert_eq!(refusal.1, "FINAL TILE IS PROTECTED".chars().count() as u32, "uppercase, no turnstile");
        assert!(!runs.iter().any(|r| r.0 == DAYLIGHT.ember), "the ok label is replaced");
        assert!(slots.cond.1 > 0);
        m.notice = Some((String::from("Restarted"), false));
        let (c, _) = status_list(&m, 800, 20, &sheet(), &mut gs);
        assert!(inks(&c).iter().any(|r| r.0 == DAYLIGHT.ember && r.1 == 9), "an action in the accent");
        m.notice = None;
        let (c, _) = status_list(&m, 800, 20, &sheet(), &mut gs);
        assert!(inks(&c).iter().any(|r| r.0 == DAYLIGHT.ember && r.1 == 4), "the `\u{22a2} ok` label is back");
    }

    #[test]
    fn an_inspection_sets_the_mode_and_a_search_text_covers_a_passing_notice() {
        use crate::modeview::DisplayMode::*;
        let mut t = crate::tile::Tile::new(20, 4, libhalcyon::theme::daylight_palette());
        let s = sheet();
        let mut gs = GlyphSource::new_vendored(64);
        let passing = Some((String::from("LAYOUT RESET"), false));
        let mut told = |keys: &str| {
            for c in keys.chars() {
                t.inspect_key((0, c as u32, 0, 1), 5, &s, &mut gs);
                t.search();
            }
            let mut m = model();
            m.query = Some(String::from("another tile's"));
            m.notice = passing.clone();
            m.set_inspection(t.insp(), None);
            if keys.is_empty() {
                t.inspect();
            }
            (m.mode, m.query, m.notice)
        };
        assert_eq!(told(""), (Application, None, passing.clone()), "nobody guesses an application's");
        assert_eq!(told("h"), (Normal, None, passing.clone()));
        assert_eq!(told("v"), (Visual, None, passing.clone()));
        assert_eq!(told("/"), (Command, Some(String::new()), passing.clone()));
        assert_eq!(told("q"), (Command, Some(String::from("q")), Some((String::from("NO MATCH"), true))));
        assert_eq!(told("\x1b"), (Visual, None, passing.clone()));
    }

    #[test]
    fn a_long_query_is_shown_by_its_end() {
        for n in [0, 1, 5, 9, 10, 11, 255, 256, 257, 4096] {
            let text: String = (0..n).map(|i| char::from(b'a' + (i % 26) as u8)).chain(['\u{e9}']).collect();
            let n = n + 1;
            for room in [0, 1, 2, 10, 300] {
                let got = tail_that_fits(&text, |s| s.chars().count() <= room);
                if n <= room.min(QUERY_SHOWN) {
                    assert_eq!(got, text);
                } else if room < 2 {
                    assert_eq!(got, "", "{n} in {room}");
                } else {
                    let tail = got.strip_prefix('\u{2026}').expect("cut");
                    assert!(text.ends_with(tail));
                    assert_eq!(tail.chars().count(), (room - 1).min(QUERY_SHOWN), "{n} in {room}");
                }
            }
        }
    }

    #[test]
    fn a_query_takes_the_context_slot_and_leaves_the_notice_its_own() {
        let mut gs = GlyphSource::new_vendored(64);
        let s = sheet();
        let mut m = model();
        let (_, was) = status_list(&m, 800, 20, &s, &mut gs);
        m.query = Some(String::from("make"));
        m.notice = Some((String::from("No match"), true));
        let (c, slots) = status_list(&m, 800, 20, &s, &mut gs);
        let q = *runs(&c).iter().find(|r| r.0 == was.ctx.0).expect("at the slot's start");
        assert_eq!((q.1, q.2), (DAYLIGHT.status_fg, 5), "the sign and the text");
        assert!(c.ops.iter().any(|o| matches!(*o, Op::Rect { x, w, color, .. }
            if x == q.0 + q.3 && w == s.mark_w as u32 && color == DAYLIGHT.status_fg)), "a bar after it");
        assert_eq!(slots.ctx_ink, (q.0, q.3 + s.mark_w));
        assert!(runs(&c).iter().any(|r| r.1 == DAYLIGHT.cinnabar.key && r.2 == 8), "and what it says of it");
        m.query = Some("make ".repeat(200));
        let (c, slots) = status_list(&m, 800, 20, &s, &mut gs);
        let q = *runs(&c).iter().find(|r| r.0 == was.ctx.0).expect("still there");
        assert!(q.2 > 20 && q.3 + s.mark_w <= slots.ctx.1, "{q:?} of {:?}", slots.ctx);
        // No room at all.
        for w in 0..200 {
            status_list(&m, w, 20, &s, &mut gs);
        }
    }
}
