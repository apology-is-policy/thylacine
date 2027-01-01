// Layout: the pure function from a frozen Block + a width + the stylesheet
// to positioned line boxes (HALCYON.md section 13.3 -- store semantics,
// derive pixels; reflow-on-resize is re-running this function, so it must
// be deterministic and width-total). Rendering is then a trivial
// translation of laid lines into cartoon ops.
//
// The composition is HALCYON-COMPOSITION.md made computable: the type scale
// (section 2), the vertical rhythm with CSS-collapsing margins (section 3 --
// the mockup was rendered by a browser, so adjacent margins collapse to the
// larger), and the baseline rule for monospace islands (section 4: the
// proportional face alone sets the line box; a Cornucopia run is aligned
// onto its baseline and may not stretch the box).
//
// The class rule, per line (HALCYON.md 14.13 + HALCYON-VISUAL 7/9, the
// operator's sc3 ruling; `transcript::LineClass`): a PROMPT line is the
// shell's own, proportional at the prompt size; a DOC line is Beacon-
// structured content -- proportional prose (IBM Plex Sans) with mono
// islands for `em class=code` and the `pre` block; a RAW line is a program's
// un-annotated terminal bytes -- "preformatted output, terminal content" --
// set in the mono island with the `.hal-out` chrome. Alt-screen is a
// separate raw-grid path. Weight/slant per section 8: em strong (and foreign
// SGR bold on an annotated run) is the one bold; a heading is Regular-weight
// (400) italic, ranked by SIZE never weight; em emph is Text italic;
// everything else is the Text-weight (450) body.

use libhalcyon::instrument::Profile;
use alloc::collections::BTreeMap;
use alloc::rc::Rc;
use alloc::vec::Vec;
use core::ops::Range;

use cartoon::{Blob, Canvas, GlyphRef, Op};
#[cfg(test)]
use cartoon::Cartoon;
use vt::{ATTR_BOLD, ATTR_ITALIC};

use crate::raster::{
    is_cell_face, is_mono_face, mono_advances, GlyphSource, FACE_BODY, FACE_BODY_BOLD, FACE_BODY_ITALIC, FACE_HEADING_ITALIC,
    FACE_MONO, FACE_MONO_ITALIC, FACE_MONO_TEXT, FACE_SANS, FACE_SANS_MEDIUM, FACE_SANS_SEMIBOLD,
};
use crate::transcript::{
    hdr_is_title, hdr_level, Block, BlockKind, Item, LineClass, Style, TCell, EM_CODE, EM_DIM,
    EM_EMPH, EM_STRONG,
};
use libhalcyon::theme::Metrics;

/// How the document's vertical flow accumulates (HALCYON-INSTRUMENT 7.5 as
/// built at I-5b). The legacy composition rounds EACH line box to whole
/// pixels (17 for 11.5 x 1.5) and stacks the integers; the Instrument
/// document is the browser's flow: fractional line boxes (24.3 for 15 x
/// 1.62) accumulated in 1/64 px -- Blink's LayoutUnit, truncated where it
/// truncates -- each line's top rounded to a row at paint, the glyphs at
/// the line top plus an INTEGER half-leading (the floor). Keyed on the
/// profile because the two are not one rule at different numbers: the
/// legacy gates are byte-pinned on the per-line rounding.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum Flow {
    PerLine,
    Fractional,
}

/// The document's vertical rhythm, LOGICAL px (HALCYON-INSTRUMENT 7.5 under
/// Instrument; HALCYON-COMPOSITION 3 under legacy): the margins each role
/// opens, collapsed pairwise to the larger (`Role::margins`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Rhythm {
    /// A prose line's margins: the legacy 2 on every side; the paragraph
    /// margin under Instrument, where consecutive prose lines are ONE
    /// paragraph (the flow opens nothing between them -- `layout_block`)
    /// and the EMPTY line is the break.
    pub prose: i32,
    /// An empty document line's margins: 0 under legacy (a full line box);
    /// the paragraph margin under Instrument, where the line is a
    /// zero-height break that collapses THROUGH (two empties open one gap).
    pub empty: i32,
    pub hdr_top: [i32; 3],
    pub hdr_bottom: [i32; 3],
    pub pre: i32,
    pub raw: i32,
    pub table_top: i32,
    pub table_bottom: i32,
    pub rule: i32,
    pub prompt_bottom: i32,
    pub deck_top: i32,
    pub deck_bottom: i32,
}

/// The stylesheet: the paper-light theme's numbers (section 3 -- dark ink
/// in full daylight) AT A DISPLAY SCALE (HALCYON-SCALE 6): every size below
/// is PHYSICAL px, derived once from its logical value by `daylight_sheet`,
/// and every logical constant in this module reaches a pixel only through
/// `px` / `ipx` -- the ONE place halcyond scales. Colors are ARGB like
/// everything in the weave.
#[derive(Clone, Copy)]
pub struct Sheet {
    /// The RESOLVED theme this sheet was built from (HALCYON-THEME 3.2).
    /// Every painter already takes a `&Sheet`, so carrying the theme here is
    /// what lets the chrome helpers reach a token without naming a constant.
    /// The fields below stay as they are: they are the sheet's own
    /// vocabulary, derived once, and a painter that wants `ground` should not
    /// have to know it is the theme's `surface`.
    pub theme: libhalcyon::theme::Theme,
    pub ground: u32, // the theme's surface
    pub ink: u32,    // Daylight fg
    pub dim: u32,    // Daylight fg_dim (em--dim, raw output ink, the Normal-mode caret)
    pub accent: u32, // Daylight ember (the Insert caret / turnstile / running mark)
    pub obj: u32,    // Daylight syntax.slate (presentation refs -- section 1.5)
    pub err: u32,    // Daylight cinnabar (exit failure)
    pub ok: u32,     // Daylight fen (exit success; reserved -- H-2 is failure-only)
    pub rule: u32,   // Daylight border (rules, the obj pill stroke)
    pub sel_bg: u32,
    /// The island ground: the code span, the `pre` block and raw output all
    /// sit on the Daylight header tone (`.hal-em--code` / `.hal-out`).
    pub island_ground: u32,
    /// The island's leading gutter rule (`.hal-out` border-left).
    pub island_rule: u32,
    /// The display scale in percent (`libhalcyon::scale`): the compositor's
    /// value, read off its ctl; 100 is the identity on every size here.
    pub scale: u16,
    /// The profile the sheet was built for (HALCYON-INSTRUMENT 4): what
    /// `metrics` below is the table of, and what a rescale rebuilds under.
    pub profile: Profile,
    /// The resolved bundle's Instrument palette (HALCYON-INSTRUMENT 4.4):
    /// the authored 35 under an Instrument theme, the projection under a
    /// legacy one. The Instrument painters (the header, the placard, the
    /// tile states, the menu) read their tokens here; the legacy painters
    /// keep reading `theme`.
    pub inst: libhalcyon::instrument::InstrumentTheme,
    /// The derived opaques (7.3), resolved once with the bundle.
    pub derived: libhalcyon::instrument::Derived,
    /// The chrome metrics at `scale` (`Metrics::at`): the tag-bar padding,
    /// the hairline, the bar heights -- the SAME table the compositor
    /// carves with, so the two painters agree by construction.
    pub metrics: Metrics,
    /// The structural hairline at `scale` (`metrics.hairline`): rules, the
    /// obj pill's stroke, the island gutter's unit, the menu's border.
    pub hairline: i32,
    /// The 2-px structural marks at `scale` (`ipx(2)`): the caret and the
    /// selected run's underline.
    pub mark_w: i32,
    pub body_px: f32,
    /// The prompt zone's size (path / turnstile / command, section 2).
    pub prompt_px: f32,
    /// The heading sizes by level (HALCYON-VISUAL 8.1: 17.5 / 14.5 / 12.5
    /// logical under legacy; HALCYON-INSTRUMENT 7.2: clamp(23, 2.4 vw, 34)
    /// / 17 / 15 under Instrument), at `scale`.
    pub hdr_px: [f32; 3],
    /// The two mono ems at `scale`: twice the selected bakes' advances
    /// (`raster::mono_advances`; the bake's 0.5-em rule) -- what a mono
    /// span asks the glyph source for, so it lands on the island or the
    /// grid atlas the source selected for the same scale.
    pub mono_island_px: f32,
    pub mono_grid_px: f32,
    /// The document's text inset (7.5 under Instrument: clamp(20, 3 vw, 48)
    /// of the LOGICAL display width; the legacy 12).
    pub pad_x: i32,
    /// The document's top and bottom paddings (7.5: clamp(18, 2.2 vw, 34)
    /// and 50 under Instrument; the legacy block gap and 0).
    pub pad_top: i32,
    pub pad_bottom: i32,
    pub block_gap: i32,
    pub table_col_gap: i32,
    /// The two-column list's gap between its (name, value) groups.
    pub kv_col_gap: i32,
    /// The smoothing stroke on every proportional glyph, thousandths of an
    /// em (`Theme.smooth_mem`, HALCYON-TYPE 4.2): the glyph source is set
    /// to this wherever the sheet is built, so the rasters follow the
    /// theme the sheet was built from.
    pub smooth_mem: u16,
    /// The faces by ROLE for this sheet's profile (HALCYON-INSTRUMENT 7.1
    /// / 7.2 under Instrument; HALCYON-VISUAL 7 under legacy), so a
    /// painter names the role and the profile picks the cut:
    ///
    /// | role         | legacy                 | Instrument            |
    /// |--------------|------------------------|-----------------------|
    /// | `face_body`  | Text 450               | Regular 400           |
    /// | `face_strong`| Bold 700               | Bold 700              |
    /// | `face_emph`  | Text Italic 450        | Regular Italic 400    |
    /// | `face_hdr`   | Regular Italic 400     | Medium 500, roman     |
    /// | `face_medium`| Text 450               | Medium 500            |
    /// | `face_brand` | Text 450               | SemiBold 600          |
    /// | `face_mono_text`   | the island CELL  | Cornucopia free-running|
    /// | `face_mono_italic` | the island CELL (roman) | the Italic CELL |
    /// | `face_code`  | the island CELL        | Cornucopia free-running at 0.86 x body |
    ///
    /// The legacy column is exactly the faces the legacy painters named
    /// as constants before I-5 (byte-identical by construction); the
    /// Instrument column is the type map's.
    pub face_body: u8,
    pub face_strong: u8,
    pub face_emph: u8,
    pub face_hdr: u8,
    pub face_medium: u8,
    pub face_brand: u8,
    pub face_mono_text: u8,
    pub face_mono_italic: u8,
    pub face_code: u8,
    /// The inline code span's size at `scale`: the island em under legacy
    /// (the cell), 0.86 x the body under Instrument (7.2; it inherits the
    /// body's line box and never grows it).
    pub code_px: f32,
    /// The chrome's mono sizes at `scale` (7.2): the header's index and
    /// metadata, the footer and a menu hint at 10; the clock at 11 --
    /// through `face_mono_text`. Under legacy both are the island em (the
    /// legacy chrome has no such roles; the values keep a painter on the
    /// cell).
    pub chrome_mono_px: f32,
    pub clock_px: f32,
    /// The document's composition (7.5 as built at I-5b): how the flow
    /// accumulates, the line-height FACTORS by role (the body, the three
    /// heading ranks, the `pre` row, the terminal row), and the rhythm.
    pub flow: Flow,
    pub lh_body: f32,
    pub lh_hdr: [f32; 3],
    pub lh_pre: f32,
    pub lh_raw: f32,
    /// I-5d: whether the glyph source kerns proportional runs (GPOS pair
    /// adjustments) -- the Instrument profile; legacy stays at 0, byte for
    /// byte. The owner hands it to `GlyphSource::set_kerning` beside the
    /// smoothing.
    pub kerning: bool,
    /// The heading ranks' letter-spacing in em (7.2: the H1's -0.025 em,
    /// the H2 and H3 none), added to every glyph's advance of a heading
    /// run, the last included (the CSS rule). Zero under legacy.
    pub hdr_track: [f32; 3],
    /// 7.5: a space at a line's end HANGS past the measure the way CSS
    /// collapses it (the browser never wraps a word because the space after
    /// it would not fit); legacy keeps wrapping the word before it, byte
    /// for byte.
    pub hang_spaces: bool,
    pub rhythm: Rhythm,
    /// The measure a block wraps at, px (7.5: H1, prose and `pre` cap at
    /// 720 under Instrument -- each block, not a centred column; H2 and a
    /// table are uncapped); `NO_CAP` under legacy.
    pub measure_cap: i32,
    /// The two islands' geometry at `scale` (7.3 / 7.5 / 7.6 under
    /// Instrument: the code block pads 15 / 17 inside a 2 px leading rule,
    /// the terminal view pads 14 / 16 with no rule; the one `.hal-out`
    /// island under legacy: 2 / 8 inside a 2 px rule, no right padding).
    pub pre_pad_y: i32,
    pub pre_pad_x: i32,
    pub pre_pad_r: i32,
    pub pre_rule_w: i32,
    pub raw_pad_y: i32,
    pub raw_pad_x: i32,
    pub raw_pad_r: i32,
    pub raw_rule_w: i32,
    /// The inline code span's horizontal padding (`.hal-em--code`'s 3
    /// under legacy; 0 under Instrument, where the span carries no ground).
    pub code_pad: i32,
    /// The islands' grounds and rules (7.3): `code_bg` + `amber_muted` for
    /// a `pre`, `terminal_bg` for raw output under Instrument; the legacy
    /// `header` + `island_rule` for both. The inline code span's ground is
    /// `header` under legacy and none under Instrument.
    pub ground_pre: u32,
    pub rule_pre: u32,
    pub ground_raw: u32,
    pub rule_raw: u32,
    pub ground_code: Option<u32>,
    /// The DEFAULT inks by role (7.3): what a cell that chose no colour
    /// paints in. Under legacy each is the pen's default (`[terminal] fg`,
    /// which is what the cell already carries, so substituting it is the
    /// identity) except the two dim steps (`fg_dim`); under Instrument
    /// prose is `body_text`, headings and strong and the prompt's input
    /// `text`, inline code `code_text`, a `pre` `code_body`, raw output
    /// `terminal_text`, commentary `dim`.
    pub ink_prose: u32,
    pub ink_prompt: u32,
    pub ink_hdr: u32,
    pub ink_strong: u32,
    pub ink_code: u32,
    pub ink_pre: u32,
    pub ink_raw: u32,
    pub ink_dim: u32,
    /// The PHYSICAL display width the `vw`-clamped values were derived
    /// from, so a rebuild at another scale (`sheet_for(&s.bundle(), pct,
    /// s.display_w)`) keeps them.
    pub display_w: u32,
    /// The position indicator (7.7) is painted on overflow: Instrument
    /// only.
    pub indicator: bool,
    /// Bumps on any sheet change; part of the layout-cache key.
    pub gen: u32,
}

impl Sheet {
    /// A logical size in physical px at this sheet's scale (fractional:
    /// glyph sizes stay sub-pixel, COMPOSITION 1).
    #[inline]
    pub fn px(&self, logical: f32) -> f32 {
        libhalcyon::scale::px(logical, self.scale)
    }

    /// A logical integer size in physical px, round half up (paddings,
    /// gaps, pills, rules).
    #[inline]
    pub fn ipx(&self, logical: i32) -> i32 {
        libhalcyon::scale::ipx(logical, self.scale)
    }
}

/// The transcript sheet for a RESOLVED theme at a display scale (percent).
///
/// The transcript matches the chrome that the compositor bevels + tag bar
/// draw around it because both derive from the same `Theme` -- which is now
/// a parameter rather than a constant this function reaches for
/// (HALCYON-THEME 3.2). At 100 every size is the logical value (nothing at
/// 1.0 moves; pinned by test).
/// The built-in theme's sheet. TEST-ONLY: production resolves a theme once at
/// startup and calls `sheet_for` with it, so a paint path cannot reach a
/// Daylight-specific constructor (HALCYON-THEME 3.2).
#[cfg(test)]
pub fn daylight_sheet(scale: u16) -> Sheet {
    sheet_for(
        &libhalcyon::instrument::Bundle::from_legacy(Profile::Legacy, libhalcyon::theme::builtin()),
        scale,
        TEST_DISPLAY_W,
    )
}

/// The display width the host tests build their sheets at (the reference
/// 1280 x 800 display; the legacy sheet reads no width at all).
#[cfg(test)]
pub const TEST_DISPLAY_W: u32 = 1280;

impl Sheet {
    /// The bundle this sheet was built from, for a rebuild at another
    /// scale (`sheet_for(&sheet.bundle(), pct, sheet.display_w)`): the
    /// profile, the legacy theme and the Instrument palette travel
    /// together, so a rescale can never drop the authored side of the pair.
    pub fn bundle(&self) -> libhalcyon::instrument::Bundle {
        libhalcyon::instrument::Bundle {
            profile: self.profile,
            theme: self.theme,
            inst: self.inst,
        }
    }
}

/// The sheet for a resolved theme under `profile` at `scale`, on a display
/// `display_w` PHYSICAL px wide. The metrics come through
/// `instrument::metrics_base` -- the PROFILE picks the table
/// (HALCYON-INSTRUMENT 4.4 / 5.7: the theme's own `[geometry]` under
/// legacy, the compiled Instrument table under instrument), scaled by the
/// one `Metrics::at` the compositor's carve also reads, so the two painters
/// cannot drift. The display width feeds only the Instrument document's
/// `vw` clamps (7.5: the paddings and H1 follow the DISPLAY, never the
/// pane); the legacy sheet reads nothing off it.
pub fn sheet_for(b: &libhalcyon::instrument::Bundle, scale: u16, display_w: u32) -> Sheet {
    let v = b.at(scale);
    let d = &b.theme;
    let i = &v.inst;
    let profile = b.profile;
    let metrics = v.metrics;
    let (island, grid) = mono_advances(scale);
    let px = |v: f32| libhalcyon::scale::px(v, scale);
    let ipx = |v: i32| libhalcyon::scale::ipx(v, scale);
    let inst = profile == Profile::Instrument;
    let mono_island_px = 2.0 * island as f32;
    // 7.5: the `vw` values are of the LOGICAL display width, clamped in
    // logical px, then scaled like every other size (a fractional logical
    // value rounds once, after scaling: 31.68 -> 32 at 100, 63 at 200).
    let disp_logical = display_w as f32 * 100.0 / scale.max(1) as f32;
    let vw = |pct: f32, lo: f32, hi: f32| (disp_logical * pct / 100.0).clamp(lo, hi);
    let block_gap = if inst { ipx(PARA_MARGIN) } else { ipx(6) };
    let term = d.terminal;
    Sheet {
        theme: *d,
        inst: v.inst,
        derived: v.derived,
        ground: d.surface,
        smooth_mem: d.smooth_mem,
        ink: d.fg,
        dim: d.fg_dim,
        accent: d.ember,
        obj: d.syntax.slate,
        err: d.cinnabar.key,
        ok: d.syntax.fen,
        rule: d.border,
        // 7.3: the precomputed derived selection under Instrument; the legacy
        // token stands under legacy (r2 B-F2's sibling).
        sel_bg: if profile == Profile::Instrument { v.derived.selection } else { d.selection },
        island_ground: d.header,
        island_rule: d.island_rule,
        scale,
        profile,
        metrics,
        hairline: metrics.hairline,
        mark_w: ipx(2),
        // The body/prose size the Daylight mockup runs at (halcyon-daylight.css
        // .hal-prose 11.5px; HALCYON-VISUAL 7-8 type scale); the Instrument
        // body 15 (7.2).
        body_px: if inst { px(BODY_PX_INST) } else { px(11.5) },
        // The prompt runs at the BASE size (the operator, 2026-09-08, on the
        // first live look: "rather small and not prominent"; it was 10 --
        // smaller than the prose it introduces). One value, never below the
        // body's. Under Instrument the prompt's three glyphs carry their
        // roles at the body size (7.4).
        prompt_px: if inst { px(BODY_PX_INST) } else { px(11.5) },
        hdr_px: if inst {
            [px(vw(2.4, 23.0, 34.0)), px(H2_PX_INST), px(H3_PX_INST)]
        } else {
            [px(17.5), px(14.5), px(12.5)]
        },
        mono_island_px,
        mono_grid_px: 2.0 * grid as f32,
        // The text inset, MEASURED off the operator's mockup render
        // (halcyon_text_composition_mockup.png at 2x: the prose starts 22
        // image px inside the pane's parchment edge -- 11 logical; the
        // stylesheet's 10 + 2 + 8 would put it 9 px further in). Under
        // Instrument the kit's `.editor` padding (7.5).
        pad_x: if inst { round_px(px(vw(3.0, 20.0, 48.0))) } else { ipx(12) },
        pad_top: if inst { round_px(px(vw(2.2, 18.0, 34.0))) } else { block_gap },
        pad_bottom: if inst { ipx(DOC_PAD_BOTTOM) } else { 0 },
        block_gap,
        table_col_gap: ipx(16),
        kv_col_gap: ipx(28),
        face_body: if inst { FACE_SANS } else { FACE_BODY },
        face_strong: FACE_BODY_BOLD,
        face_emph: if inst { FACE_HEADING_ITALIC } else { FACE_BODY_ITALIC },
        face_hdr: if inst { FACE_SANS_MEDIUM } else { FACE_HEADING_ITALIC },
        face_medium: if inst { FACE_SANS_MEDIUM } else { FACE_BODY },
        face_brand: if inst { FACE_SANS_SEMIBOLD } else { FACE_BODY },
        face_mono_text: if inst { FACE_MONO_TEXT } else { FACE_MONO },
        face_mono_italic: if inst { FACE_MONO_ITALIC } else { FACE_MONO },
        face_code: if inst { FACE_MONO_TEXT } else { FACE_MONO },
        code_px: if inst { px(BODY_PX_INST * CODE_EM) } else { mono_island_px },
        chrome_mono_px: if inst { px(CHROME_MONO_PX) } else { mono_island_px },
        clock_px: if inst { px(CLOCK_PX) } else { mono_island_px },
        flow: if inst { Flow::Fractional } else { Flow::PerLine },
        lh_body: if inst { LH_BODY_INST } else { LH_BODY },
        lh_hdr: if inst { LH_HDR_INST } else { [LH_HDR; 3] },
        lh_pre: LH_PRE_INST,
        lh_raw: LH_RAW_INST,
        kerning: inst,
        hdr_track: if inst { HDR_TRACK_INST } else { [0.0; 3] },
        hang_spaces: inst,
        rhythm: if inst { INSTRUMENT_RHYTHM } else { LEGACY_RHYTHM },
        measure_cap: if inst { ipx(MEASURE_CAP) } else { NO_CAP },
        pre_pad_y: ipx(if inst { PRE_PAD_Y_INST } else { ISLAND_PAD_Y }),
        pre_pad_x: ipx(if inst { PRE_PAD_X_INST } else { ISLAND_PAD_X }),
        pre_pad_r: if inst { ipx(PRE_PAD_X_INST) } else { 0 },
        pre_rule_w: ipx(if inst { PRE_RULE_W_INST } else { ISLAND_RULE_W }),
        raw_pad_y: ipx(if inst { RAW_PAD_Y_INST } else { ISLAND_PAD_Y }),
        raw_pad_x: ipx(if inst { RAW_PAD_X_INST } else { ISLAND_PAD_X }),
        raw_pad_r: if inst { ipx(RAW_PAD_X_INST) } else { 0 },
        raw_rule_w: if inst { 0 } else { ipx(ISLAND_RULE_W) },
        code_pad: if inst { 0 } else { ipx(CODE_PAD) },
        ground_pre: if inst { i.code_bg } else { d.header },
        // The code block's 2 px rule is the Instrument side's `amber_muted`
        // (7.3) -- never the legacy palette's `island_rule`, which a legacy-
        // schema theme under the Instrument profile keeps as its own (r2 B-F2).
        rule_pre: if inst { i.amber_muted } else { d.island_rule },
        ground_raw: if inst { i.terminal_bg } else { d.header },
        rule_raw: d.island_rule,
        ground_code: if inst { None } else { Some(d.header) },
        ink_prose: if inst { i.body_text } else { term.fg },
        ink_prompt: if inst { i.text } else { term.fg },
        ink_hdr: if inst { i.text } else { term.fg },
        ink_strong: if inst { i.text } else { term.fg },
        ink_code: if inst { i.code_text } else { term.fg },
        ink_pre: if inst { i.code_body } else { term.fg },
        ink_raw: if inst { i.terminal_text } else { d.fg_dim },
        ink_dim: if inst { i.dim } else { d.fg_dim },
        display_w,
        indicator: inst,
        gen: 0,
    }
}

/// The Instrument chrome's mono sizes, LOGICAL (HALCYON-INSTRUMENT 7.2):
/// the index, the metadata, the footer, a menu hint; and the clock.
pub const CHROME_MONO_PX: f32 = 10.0;
pub const CLOCK_PX: f32 = 11.0;

/// The Instrument document (HALCYON-INSTRUMENT 7.2 / 7.5), LOGICAL: the
/// body 15 / 1.62, H2 17 / 1.3, H3 15 / 1.3 (the kit defines no H3; a step
/// under H2 in its ratios, recorded in 7.2), the `pre` row 12 x 1.65, the
/// terminal row 12 x 1.6, inline code 0.86 x the body. H1 clamp(23, 2.4
/// vw, 34) / 1.12 is computed in `sheet_for`.
const BODY_PX_INST: f32 = 15.0;
const H2_PX_INST: f32 = 17.0;
const H3_PX_INST: f32 = 15.0;
const CODE_EM: f32 = 0.86;
const LH_BODY_INST: f32 = 1.62;
const LH_HDR_INST: [f32; 3] = [1.12, 1.3, 1.3];
const LH_PRE_INST: f32 = 1.65;
const LH_RAW_INST: f32 = 1.6;
/// 7.2: the heading ranks' letter-spacing in em -- the H1's -0.025 em; the
/// H2 and H3 none. The golden's H1 is 34.85 px narrower than its glyphs'
/// advances over 41 characters, exactly this.
const HDR_TRACK_INST: [f32; 3] = [-0.025, 0.0, 0.0];
/// The UA's 1 em block margin at the body size: paragraphs, lists, tables
/// and the block gap (7.5, collapsed).
const PARA_MARGIN: i32 = 15;
const DOC_PAD_BOTTOM: i32 = 50;
const MEASURE_CAP: i32 = 720;
/// "No cap": wide enough that no width reaches it, small enough that the
/// arithmetic around a table's unbounded lay (`i32::MAX / 2`) cannot
/// overflow.
const NO_CAP: i32 = i32::MAX / 4;
const PRE_PAD_Y_INST: i32 = 15;
const PRE_PAD_X_INST: i32 = 17;
const PRE_RULE_W_INST: i32 = 2;
const PRE_MARGIN_INST: i32 = 18;
const RAW_PAD_Y_INST: i32 = 14;
const RAW_PAD_X_INST: i32 = 16;
/// The flow's fixed point: 1/64 px (Blink's LayoutUnit), so the line pitch
/// truncates where the browser's did (24.3 -> 24.296875) and the golden's
/// rows reproduce to the pixel.
const FLOW_SCALE: i32 = 64;

/// A flow position rounded to its row (round half up; `LayoutUnit::Round`).
#[inline]
fn ypx(q: i32) -> i32 {
    // Saturating like the accumulator it reads (r2 B-F5): a saturated flow
    // must not wrap on the half-row it adds for the rounding.
    q.saturating_add(FLOW_SCALE / 2).div_euclid(FLOW_SCALE)
}

// The vertical rhythm (HALCYON-COMPOSITION 2-3), LOGICAL px: every use
// below goes through `Sheet::ipx` (the factors are unitless and unchanged).
const LH_BODY: f32 = 1.5; // prose line-height
const LH_HDR: f32 = 1.25; // heading line-height
/// The mono row pitch of an island / raw output: round(10 x 1.55), the
/// `.hal-out` line box; the cell sits centred in it.
const PRE_LINE_H: i32 = 16;
const HDR_TOP: [i32; 3] = [10, 8, 6];
const HDR_BOTTOM: i32 = 2;
const PROSE_MARGIN: i32 = 2;
const RULE_MARGIN: i32 = 8;
const TABLE_TOP: i32 = 4;
const TABLE_BOTTOM: i32 = 6;
const TABLE_ROW_GAP: i32 = 3;
/// The gap under a headed table's header rule.
const TABLE_HDR_GAP: i32 = 3;
const ISLAND_MARGIN: i32 = 2;
const ISLAND_PAD_Y: i32 = 2;
const ISLAND_PAD_X: i32 = 8;
const ISLAND_RULE_W: i32 = 2;
const DECK_TOP: i32 = 4;
const DECK_BOTTOM: i32 = 8;
const PROMPT_BOTTOM: i32 = 2;
/// The inline chrome's horizontal padding: the obj pill (`.hal-obj`) and the
/// code span's ground (`.hal-em--code`).
const OBJ_PAD: i32 = 4;
const CODE_PAD: i32 = 3;
/// The narrowest width a block lays at: the two insets plus this.
const MIN_CONTENT_W: i32 = 8;
/// The line box a caret falls back to when nothing laid out.
const FALLBACK_LINE_H: i32 = 16;
/// The legacy rhythm: exactly the constants above (byte-pinned).
const LEGACY_RHYTHM: Rhythm = Rhythm {
    prose: PROSE_MARGIN,
    empty: 0,
    hdr_top: HDR_TOP,
    hdr_bottom: [HDR_BOTTOM; 3],
    pre: ISLAND_MARGIN,
    raw: ISLAND_MARGIN,
    table_top: TABLE_TOP,
    table_bottom: TABLE_BOTTOM,
    rule: RULE_MARGIN,
    prompt_bottom: PROMPT_BOTTOM,
    deck_top: DECK_TOP,
    deck_bottom: DECK_BOTTOM,
};
/// The Instrument rhythm (7.5): H1 0 / 14, H2 28 / 10, H3 22 / 8 (the
/// kit's step, recorded), a paragraph and the empty line 15 (collapsed;
/// nothing between the lines OF a paragraph), a `pre` 18, raw output 0
/// (the terminal view follows its prompt at the pitch), a table 15, the
/// rule the UA's 8, the prompt straight into its output; the herald's deck
/// keeps its own two values.
const INSTRUMENT_RHYTHM: Rhythm = Rhythm {
    prose: PARA_MARGIN,
    empty: PARA_MARGIN,
    hdr_top: [0, 28, 22],
    hdr_bottom: [14, 10, 8],
    pre: PRE_MARGIN_INST,
    raw: 0,
    table_top: PARA_MARGIN,
    table_bottom: PARA_MARGIN,
    rule: RULE_MARGIN,
    prompt_bottom: 0,
    deck_top: DECK_TOP,
    deck_bottom: DECK_BOTTOM,
};

/// Inline chrome a seg asks for (painted under it at line close).
pub const CHROME_NONE: u8 = 0;
pub const CHROME_CODE: u8 = 1;
pub const CHROME_OBJ: u8 = 2;

/// One laid glyph: the codepoint and the advance it was laid with (kerning
/// folded in). NOT an atlas id: a laid block never references the atlas,
/// so an atlas eviction invalidates no layout and laying a block out packs
/// nothing -- `paint_block` resolves the id for what it paints, and only
/// then (the atlas working set is the painted set, never the transcript).
/// The whole-pixel width the sub-pixel pen lays a run of chars at: the
/// SAME accumulation the lay loop performs (1/256 px, one whole division
/// at the end), never a sum of rounded per-glyph advances. Measuring one
/// way and laying the other is how a right-aligned run drifts off its
/// edge and a table column comes up a pixel short -- the two must share
/// an accumulator, not merely agree in spirit.
///
/// That includes the KERN `lay_span` folds into each step (I-5d: the GPOS
/// pair adjustment in the pen's unit, 0 under legacy) and a heading's
/// letter-spacing -- a measure that omits a term the lay adds is the drift
/// above.
pub(crate) fn run_width(gs: &mut GlyphSource, face: u8, px: f32, chars: impl Iterator<Item = char>) -> i32 {
    run_width_fx(gs, face, px, 0.0, chars).div_euclid(GlyphSource::PEN_SCALE)
}

/// `run_width` before its one division: the run's width in 1/256 px, with
/// `track_em` of letter-spacing added to every glyph's advance (the last
/// included, the CSS rule) -- what the lay loop's pen travels.
fn run_width_fx(gs: &mut GlyphSource, face: u8, px: f32, track_em: f32, chars: impl Iterator<Item = char>) -> i32 {
    let track_q = track_fx(px, track_em);
    let mut q = 0i32;
    let mut prev: Option<char> = None;
    for ch in chars {
        if let Some(p) = prev {
            if !is_mono_face(face) {
                q += gs.kern(face, px, p, ch);
            }
        }
        if let Some(a) = gs.advance_fx(face, px, ch) {
            q += a + if a > 0 { track_q } else { 0 };
            prev = Some(ch);
        }
    }
    q
}

/// Letter-spacing of `em` at `px` in 1/256 px, rounded once (0 for none).
fn track_fx(px: f32, em: f32) -> i32 {
    if em == 0.0 {
        0
    } else {
        crate::raster::round_half_away(px * em * GlyphSource::PEN_SCALE as f32)
    }
}

/// A heading rank's letter-spacing in em: `hdr` is the Beacon rank (0 = not
/// a heading), the em from the sheet's table (7.2).
fn hdr_track_em(sheet: &Sheet, hdr: u8) -> f32 {
    if hdr == 0 {
        return 0.0;
    }
    sheet.hdr_track[usize::from(hdr.min(3) - 1)]
}

/// `hdr_track_em` in 1/256 px at `px`.
#[cfg(test)]
fn hdr_track_fx(sheet: &Sheet, hdr: u8, px: f32) -> i32 {
    track_fx(px, hdr_track_em(sheet, hdr))
}

#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct LaidGlyph {
    pub ch: char,
    /// The WHOLE-pixel step from this glyph's pen to the next one's. Not
    /// the font advance: with a sub-pixel pen the font advance is
    /// fractional, and what the executor (which accumulates integers) must
    /// be handed is the difference between consecutive WHOLE pen
    /// positions. Summing these over a run gives the run's whole width by
    /// construction, so measuring and painting cannot disagree.
    pub advance: i32,
    /// This glyph's horizontal phase, quarter-pixels 0..=3 -- the fraction
    /// of the true pen that the whole position dropped, which the atlas
    /// serves as a distinct raster (HALCYON-TYPE 4.3).
    pub phase: u8,
    /// How many source columns after its own it stands for: slivers, which are in its advance
    /// and of which nothing shows.
    pub after: u8,
}

/// One positioned run: glyphs sharing a face/color/background, `len` of its
/// line's from `at` on. The first one's pen is `x`, each next one's an
/// `advance` further, and the run ends at `x_end`. A screen can hold a run for
/// every cell, so a run is these few words and no block of its own.
#[derive(Clone, Copy)]
pub struct Seg {
    pub x: i32,
    pub x_end: i32,
    pub color: u32,
    pub bg: Option<u32>,
    pub face: u8,
    pub px: f32,
    pub at: u32,
    pub len: u32,
    /// Source addressing for selection: the starting cell column this seg
    /// covers in its line's source row (`LaidLine::cols_of`).
    pub src_col: u32,
    /// The obj-table index+1 covering this seg (0 = none) -- the
    /// presentation hit target.
    pub obj: u16,
    /// CHROME_*: the inline ground/pill painted under this seg.
    pub chrome: u8,
}

impl Seg {
    pub fn is_empty(&self) -> bool {
        self.len == 0
    }
}

/// The source columns of a line of which nothing is kept, `from` to before `to`, none when they are equal:
/// what is right of the tile, and in a table's row that has as many runs or letters as one may have, all
/// that follows. `x` is where the first of them would begin, at most the tile's edge.
#[derive(Clone, Copy, Default)]
pub struct Cut {
    pub from: u32,
    pub to: u32,
    pub x: i32,
}

pub struct LaidLine {
    pub y: i32,
    pub h: i32,
    pub baseline: i32,
    /// How far the letters' box goes above and below the baseline.
    ink: (i32, i32),
    pub segs: Vec<Seg>,
    /// Its runs' glyphs, one run after another.
    pub glyphs: Vec<LaidGlyph>,
    pub cut: Cut,
    /// Source addressing for selection: the block item this visual line
    /// came from (usize::MAX = layout furniture), and its row in a table or a
    /// `pre` (usize::MAX for a plain line). Wrapped lines share the address.
    pub src_item: usize,
    pub src_row: usize,
    /// Where a position stands on a line that laid no glyph: the text inset.
    pub x0: i32,
    /// Its source row does not go on below it.
    pub last: bool,
}

impl LaidLine {
    pub fn glyphs_of(&self, s: &Seg) -> &[LaidGlyph] {
        &self.glyphs[s.at as usize..][..s.len as usize]
    }

    /// The columns of its source row that its run `s` stands for.
    pub fn cols_of(&self, s: &Seg) -> Range<usize> {
        let from = s.src_col as usize;
        from..from + self.glyphs_of(s).iter().map(|g| 1 + g.after as usize).sum::<usize>()
    }

    /// Where column `col` of its source row begins; for one that is not kept, where those begin (`Cut`).
    /// None for one that this line does not have.
    pub fn x_of(&self, col: usize) -> Option<i32> {
        if let Some(s) = self.segs.iter().find(|s| self.cols_of(s).contains(&col)) {
            let (mut x, mut at) = (s.x, s.src_col as usize);
            for g in self.glyphs_of(s) {
                if col <= at {
                    break;
                }
                x += g.advance;
                at += 1 + g.after as usize;
            }
            return Some(x);
        }
        let Cut { from, to, x } = self.cut;
        (from < to && (from as usize..=to as usize).contains(&col)).then_some(x)
    }

    /// The columns of its source row that it has, from the first to the last, whether they show or are
    /// right of the tile.
    pub fn cols(&self) -> Range<usize> {
        let (from, to) = (self.cut.from as usize, self.cut.to as usize);
        match (self.segs.first(), self.segs.last()) {
            (Some(a), Some(b)) => {
                let shown = a.src_col as usize..self.cols_of(b).end;
                if from < to { shown.start.min(from)..shown.end.max(to) } else { shown }
            }
            _ => from..to,
        }
    }
}

/// A rectangle the block wants painted UNDER its text (a table's rules, an
/// island's ground, a chip): `paint_ground` and `paint_over`.
#[derive(Clone, Copy)]
pub struct RectSpec {
    /// A hairline of running text, which goes over the chips: hanging spaces
    /// take a chip past the edge that an aside's frame is on.
    pub hairline: bool,
    pub x: i32,
    pub y: i32,
    pub w: u32,
    pub h: u32,
    pub color: u32,
}

/// What a run wears, by its `chrome`: the ground under inline code (the island's cell; none under
/// Instrument), the pill around an object (the letters' box and a hairline). It is the run's to say,
/// not a rect of the block: a screen can hold an object for every cell.
#[derive(Clone, Copy, Default)]
struct Chrome {
    code: Option<u32>,
    code_pad: i32,
    /// The island cell's baseline and height.
    cell: (i32, i32),
    pill: u32,
    stroke: u32,
    obj_pad: i32,
    hair: i32,
}

impl Chrome {
    fn new(sheet: &Sheet, gs: &GlyphSource) -> Chrome {
        let (_, h, base) = gs.island_cell();
        Chrome {
            code: sheet.ground_code,
            code_pad: sheet.code_pad,
            cell: (base, h),
            pill: sheet.island_ground,
            stroke: sheet.rule,
            obj_pad: sheet.ipx(OBJ_PAD),
            hair: sheet.hairline,
        }
    }

    fn under(&self, l: &LaidLine, s: &Seg) -> impl Iterator<Item = RectSpec> {
        let mut rects = [None; 5];
        let around = |pad: i32, up: i32, h: i32, color: u32| RectSpec {
            hairline: false,
            x: s.x - pad,
            y: l.baseline - up,
            w: (s.x_end - s.x + 2 * pad).max(0) as u32,
            h: h as u32,
            color,
        };
        match s.chrome {
            CHROME_CODE => rects[0] = self.code.map(|ground| around(self.code_pad, self.cell.0, self.cell.1, ground)),
            CHROME_OBJ => {
                let r = around(self.obj_pad, l.ink.0, l.ink.0 + l.ink.1, self.pill);
                let (edge, hair) = (RectSpec { color: self.stroke, ..r }, self.hair as u32);
                rects = [
                    Some(r),
                    Some(RectSpec { h: hair, ..edge }),
                    Some(RectSpec { y: r.y + r.h as i32 - self.hair, h: hair, ..edge }),
                    Some(RectSpec { w: hair, ..edge }),
                    Some(RectSpec { x: r.x + r.w as i32 - self.hair, w: hair, ..edge }),
                ];
            }
            _ => {}
        }
        rects.into_iter().flatten()
    }
}

/// A laid inline image (I-47 inline media): one placement of a raster in
/// `LaidBlock::blobs` at its block-relative top-left, shown at that raster's
/// size. Built in `layout_block` (letterbox + resample), blitted in
/// `paint_block` via `cartoon::Op::Image`.
pub struct LaidImage {
    pub blob: usize,
    pub x: i32,
    pub y: i32,
}

/// Where one laid line of a source row lies, or the picture that the row is
/// shown as: from the row's column `col` on.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct Piece {
    pub item: usize,
    pub row: usize,
    pub col: usize,
    pub y: i32,
    pub h: i32,
    /// Of a picture, its left edge and its width.
    pub picture: Option<(i32, i32)>,
}

/// Which of a block's rows a layout keeps, in pixels from the block's top. Every row is laid and counts
/// for the height; one that is not kept is let go as soon as it has been. So a frame needs memory for the
/// rows it shows, however long the block is.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum View {
    /// What shows from the first to before the second.
    Rows(i32, i32),
    /// Every line, and no picture, which can be taller than any view: a block
    /// that shows one vouches for none of its rows (`LaidBlock::keeps`).
    Text,
}

impl View {
    pub const ALL: View = View::Rows(i32::MIN, i32::MAX);
    /// For the height alone.
    pub const NONE: View = View::Rows(i32::MIN, i32::MIN);

    /// Whether what paints from `y` to before `end` shows in the rows kept.
    fn shows(self, y: i32, end: i32) -> bool {
        match self {
            View::Rows(top, bottom) => y < bottom && end > top,
            View::Text => true,
        }
    }

    fn ends_below_its_top(self, end: i32) -> bool {
        match self {
            View::Rows(top, _) => end > top,
            View::Text => true,
        }
    }
}

#[derive(Default)]
pub struct LaidBlock {
    /// The whole block's, whatever was kept of it.
    pub height: i32,
    /// The rows of which everything that shows was kept.
    pub kept: (i32, i32),
    /// Where the source row asked for lies, kept or not: y and height (`laid_line_for`).
    pub row: Option<(i32, i32)>,
    /// The first line or picture that ends below the view's top, kept or not. An exit badge is neither.
    pub first: Option<Piece>,
    /// The pictures that show, and the one that the row asked for is shown as.
    pub pictures: Vec<Piece>,
    pub lines: Vec<LaidLine>,
    /// All but what its runs wear, which is theirs to say (`worn`).
    pub rects: Vec<RectSpec>,
    chrome: Chrome,
    /// The block's resampled rasters. A cached image that many rows name is
    /// resampled once per size and shared by their placements, so what a
    /// block lays is bounded by the tile's raster cache, not by its rows. Only
    /// the rows of an image that are kept are resampled.
    pub blobs: Vec<Blob>,
    pub images: Vec<LaidImage>,
}

impl LaidBlock {
    /// The size a placement shows at: its raster's, resampled to it once.
    pub fn image_size(&self, img: &LaidImage) -> (u32, u32) {
        let b = &self.blobs[img.blob];
        (b.w, b.h)
    }

    /// The grounds of its islands.
    fn grounds(&self) -> impl Iterator<Item = RectSpec> + '_ {
        self.rects.iter().filter(|r| !r.hairline).copied()
    }

    /// What is painted over the grounds and under the text: the runs' chips, the
    /// hairlines, the runs' SGR grounds.
    fn worn(&self) -> impl Iterator<Item = RectSpec> + '_ {
        let grounds = self.lines.iter().flat_map(|l| {
            l.segs.iter().filter_map(|s| {
                Some(RectSpec { hairline: false, x: s.x, y: l.y, w: (s.x_end - s.x).max(0) as u32, h: l.h as u32, color: s.bg? })
            })
        });
        let chips = self.lines.iter().flat_map(move |l| l.segs.iter().flat_map(move |s| self.chrome.under(l, s)));
        chips.chain(self.rects.iter().filter(|r| r.hairline).copied()).chain(grounds)
    }

    /// All that is painted under the text, in the order it is painted.
    #[cfg(test)]
    pub fn under(&self) -> impl Iterator<Item = RectSpec> + '_ {
        self.grounds().chain(self.worn())
    }

    /// Whether all that shows from `top` to before `end` was kept.
    pub fn keeps(&self, top: i32, end: i32) -> bool {
        let (top, end) = (top.max(0), end.min(self.height));
        top >= end || (self.kept.0 <= top && end <= self.kept.1)
    }
}

fn face_for(st: &Style, in_table: bool, sheet: &Sheet) -> u8 {
    // An inline `em class=code` literal is the only mono case reaching here
    // (8.2): the island cell under legacy, Cornucopia free-running at 0.86 x
    // the body under Instrument (7.2); a `pre` block / a raw line is forced
    // mono at the lay_span call, and alt-screen is a separate raw-grid path.
    // Everything else is proportional (14.13), through the sheet's roles.
    if st.em == EM_CODE {
        return sheet.face_code;
    }
    // `annotated` gates only whether a foreign SGR bold promotes to the
    // reserved bold: strong/emph/hdr are themselves annotations, so a plain
    // run is the proportional body regardless of SGR bold -- foreign bold is
    // NOT the one em-strong bold (8.2).
    let annotated = st.annotated() || in_table;
    if !annotated {
        return sheet.face_body;
    }
    // Genera type discipline (HALCYON.md section 3 + HALCYON-VISUAL 8): bold is
    // RESERVED for extreme emphasis -- em class=strong and foreign SGR bold on
    // an annotated run, nothing else; emphasis and headings go ITALIC, heading
    // RANK carried by size (px_for), never weight -- bold headings are retired.
    if st.em == EM_STRONG || st.attrs & ATTR_BOLD != 0 {
        sheet.face_strong
    } else if st.hdr != 0 {
        // Headings are the Regular-weight (400) italic, a DISTINCT weight from
        // the body italic (operator's baseline=Text / bigger=Regular rule);
        // rank stays size-carried (px_for), never weight. Under Instrument
        // the roman Medium (7.2).
        sheet.face_hdr
    } else if st.em == EM_EMPH {
        sheet.face_emph
    } else if sheet.profile == Profile::Instrument && st.attrs & ATTR_ITALIC != 0 {
        // A foreign SGR italic on an annotated run takes the italic under
        // Instrument (7.2: "where it asks an italic"); legacy never read
        // the attribute and is byte-pinned on that.
        sheet.face_emph
    } else {
        // An obj / table-cell presentation with no weight or slant is the Text
        // body: an object is a colour + hit overlay (the pill), not a font
        // change, so it matches surrounding proportional text; inside a `pre`
        // block the pre flag forces it mono instead, keeping the grid's cell
        // metrics.
        sheet.face_body
    }
}

/// The size a span of `face` lays at: a cell face at the island em, the
/// free-running code face at the sheet's code size, a proportional face at
/// its rank (`px_for`) over `base`.
fn span_px(face: u8, st: &Style, base: f32, sheet: &Sheet) -> f32 {
    if is_cell_face(face) {
        sheet.mono_island_px
    } else if face == FACE_MONO_TEXT {
        sheet.code_px
    } else {
        px_for(st, base, sheet)
    }
}

/// Did this cell CHOOSE no foreground? -- i.e. is it still carrying the vt
/// pen's default, which is `[terminal] fg`?
///
/// The TERMINAL tier, not `sheet.ink` (`[palette] fg`). They are separate
/// settable keys, and a theme may legitimately set them apart -- the bg half
/// of this same test says so in its own comment and gets it right. Comparing
/// against `sheet.ink` is correct only by AUTHORSHIP convention (both shipped
/// themes happen to set them equal), and when an author breaks that
/// convention every hook below silently stops firing: em-dim, object
/// colouring and the raw dim step all go dead, which is TH-6 F1's symptom
/// class reachable through a supported input instead of through a constant.
fn is_default_ink(st: &Style, sheet: &Sheet) -> bool {
    st.fg == sheet.theme.terminal.fg
}

fn color_for(st: &Style, sheet: &Sheet) -> u32 {
    if st.em == EM_DIM && is_default_ink(st, sheet) {
        return sheet.dim;
    }
    if st.obj != 0 && is_default_ink(st, sheet) {
        // Presentation refs take the object-reference colour (Daylight slate,
        // section 1.5), NOT the ember accent -- the accent is the caret/turnstile.
        return sheet.obj;
    }
    st.fg
}

/// The proportional size of a run: a heading's rank is the ABSOLUTE size
/// HALCYON-VISUAL 8.1 pins (17.5 / 14.5 / 12.5 logical, the sheet's
/// `hdr_px` at its scale), all above the body (11.5); the weight is fixed
/// Regular (face_for -> FACE_HEADING_ITALIC). `base` is the class's own
/// size (body, or the prompt's).
fn px_for(st: &Style, base: f32, sheet: &Sheet) -> f32 {
    match hdr_level(st.hdr) {
        1 => sheet.hdr_px[0],
        2 => sheet.hdr_px[1],
        3 => sheet.hdr_px[2],
        _ => base,
    }
}

/// Round half up to whole pixels (HALCYON-COMPOSITION 1).
#[inline]
fn round_px(v: f32) -> i32 {
    (v + 0.5) as i32
}

/// A cell row's style-run spans (adjacent same-style cells), in order.
fn runs_of(cells: &[TCell]) -> impl Iterator<Item = (usize, usize, u16)> + '_ {
    let mut i = 0;
    core::iter::from_fn(move || {
        let start = i;
        let s = cells.get(start)?.style;
        i += cells[start..].iter().take_while(|c| c.style == s).count();
        Some((start, i, s))
    })
}

/// How a span is set: the class's face/size rule and its wrap discipline.
#[derive(Clone, Copy, PartialEq, Eq)]
enum SpanMode {
    /// Beacon-structured content: the face rule, the body size, word-wrap.
    Doc,
    /// The shell's prompt: the face rule at the prompt size, word-wrap.
    Prompt,
    /// A `pre` block's line: mono, verbatim (no wrap).
    Pre,
    /// Raw terminal output: mono, wrapped at the character like a terminal.
    Raw,
}

struct LineBuilder<'a> {
    sheet: &'a Sheet,
    width: i32,
    lines: Vec<LaidLine>,
    rects: Vec<RectSpec>,
    /// The flow's y in 1/64 px (`FLOW_SCALE`). Whole under the per-line
    /// flow, where every box is an integer; fractional under the
    /// Instrument flow, rounded to a row (`ypx`) wherever a pixel is read.
    y_q: i32,
    // The line under construction. A line that stays takes a copy of its own
    // size, so one that does not costs nothing.
    segs: Vec<Seg>,
    glyphs: Vec<LaidGlyph>,
    pen_x: i32,
    /// The pen's sub-pixel remainder in 1/256 px, 0..=255 (HALCYON-TYPE
    /// 4.3). `pen_x` stays the WHOLE pixel so every width comparison in
    /// this builder keeps its meaning; this carries what the whole part
    /// dropped. A glyph's PHASE is read off it by rounding to the nearest
    /// quarter -- a per-glyph decision that is never fed back, so the
    /// coarse four-phase grid costs no accumulated drift. Reset to 0
    /// wherever `pen_x` is ASSIGNED (a line or block start is a whole
    /// pixel); untouched by `+= pad`, since a whole-pixel pad cannot
    /// change a fraction.
    pen_q: i32,
    /// The left inset of the current line (the text inset, or the island's).
    x0: i32,
    /// The current item's right inset inside its island (the code block's
    /// / the terminal view's right padding under Instrument; 0 elsewhere).
    right_inset: i32,
    /// The current item's measure cap, px (`Sheet::measure_cap` for the
    /// capped roles, `NO_CAP` for the rest).
    cap: i32,
    any_body: bool,
    line_px: f32,
    /// The heading rank of the line under construction (0 = none).
    line_hdr: u8,
    /// The class of the line under construction (an empty line's box).
    line_class: LineClass,
    /// The line belongs to a `pre` block (the code row's pitch, not the
    /// terminal row's).
    line_pre: bool,
    /// Centre the line's content in the available width (the herald).
    center: bool,
    /// The inline images laid (I-47); resampled at the end, when it is known
    /// what is kept.
    images: Vec<Placed<'a>>,
    /// The source row being laid (`LaidLine::src_item`, `src_row`).
    src: (usize, usize),
    view: View,
    /// The source row asked for, and where it lies so far: top and end.
    row: Option<(usize, usize)>,
    row_at: Option<(i32, i32)>,
    first: Option<Piece>,
    pictures: Vec<Piece>,
    /// How far a line's ink can lie outside its box, px.
    reach: i32,
    /// The tile's right edge. A line that does not wrap may go on past it, and of what begins there
    /// nothing is kept.
    edge: i32,
    /// The line under construction has had a glyph, kept or not.
    filled: bool,
    /// The marks on it so far (`MARK_PX`).
    marks: i32,
    /// What of it is right of the tile.
    cut: Cut,
    /// The source column after its last run.
    col_end: usize,
}

/// A line has at most one run for so many pixels of the tile's width: past that, what comes wears what the
/// last run does, without pads or a chip, and belongs to an object only if that one does, to the same. Two
/// colours closer than that are one to the eye, and what a frame holds has a bound.
const RUN_PX: i32 = 3;
/// And at most one mark over a letter for so many.
const MARK_PX: i32 = 4;

/// An inline image where the flow placed it: the cached image it shows, the
/// raster, and its size there.
struct Placed<'a> {
    cached: Option<u128>,
    argb: &'a [u32],
    from: (u32, u32),
    to: (u32, u32),
    x: i32,
    y: i32,
}

impl<'a> LineBuilder<'a> {
    fn new(sheet: &'a Sheet, width: i32, view: View, row: Option<(usize, usize)>) -> LineBuilder<'a> {
        LineBuilder {
            sheet,
            width,
            lines: Vec::new(),
            rects: Vec::new(),
            y_q: 0,
            segs: Vec::new(),
            glyphs: Vec::new(),
            pen_x: sheet.pad_x,
            pen_q: 0,
            x0: sheet.pad_x,
            right_inset: 0,
            cap: NO_CAP,
            any_body: false,
            line_px: 0.0,
            line_hdr: 0,
            line_class: LineClass::Doc,
            line_pre: false,
            center: false,
            images: Vec::new(),
            src: (usize::MAX, usize::MAX),
            view,
            row,
            row_at: None,
            first: None,
            pictures: Vec::new(),
            // A heading's content box is under twice its size, the others' too.
            reach: 2 * sheet
                .hdr_px
                .iter()
                .chain([&sheet.body_px, &sheet.prompt_px, &sheet.code_px, &sheet.mono_island_px])
                .fold(0, |most, px| round_px(*px).max(most)),
            edge: width,
            filled: false,
            marks: 0,
            cut: Cut::default(),
            col_end: 0,
        }
    }

    fn shows(&self, y: i32, end: i32) -> bool {
        self.view.shows(y, end)
    }

    fn line_shows(&self, y: i32, h: i32) -> bool {
        self.shows(y.saturating_sub(self.reach), (y + h).saturating_add(self.reach))
    }

    fn rect(&mut self, r: RectSpec) {
        if r.x < self.edge && self.shows(r.y, r.y.saturating_add(r.h as i32)) {
            self.rects.push(r);
        }
    }

    /// A line or a picture of the row being laid has its place.
    fn place(&mut self, y: i32, h: i32, picture: Option<(i32, i32)>) {
        let ((item, row), end) = (self.src, y.saturating_add(h));
        let asked = self.row.is_some_and(|(i, r)| i == item && (r == usize::MAX || r == row));
        if asked {
            let top = self.row_at.map_or(y, |at| at.0);
            self.row_at = Some((top, end));
        }
        let col = self.segs.first().map_or(0, |s| s.src_col as usize);
        let at = Piece { item, row, col, y, h, picture };
        if item != usize::MAX && self.first.is_none() && self.view.ends_below_its_top(end) {
            self.first = Some(at);
        }
        if picture.is_some() && (asked || self.shows(y, end)) {
            self.pictures.push(at);
        }
    }

    /// Keep the line under construction, or let it go.
    fn line(&mut self, y: i32, h: i32, baseline: i32, ink: (i32, i32)) {
        self.place(y, h, None);
        let (item, row) = self.src;
        if let Some(l) = self.lines.last_mut().filter(|l| (l.src_item, l.src_row) == self.src) {
            l.last = false;
        }
        if self.row == Some(self.src) || self.line_shows(y, h) {
            let (segs, glyphs) = (self.segs.to_vec(), self.glyphs.to_vec());
            self.lines.push(LaidLine {
                y,
                h,
                baseline,
                ink,
                segs,
                glyphs,
                cut: self.cut,
                src_item: item,
                src_row: row,
                x0: self.x0,
                last: true,
            });
        }
        self.segs.clear();
        self.glyphs.clear();
        self.cut = Cut::default();
    }

    /// The flow's current row.
    #[inline]
    fn y(&self) -> i32 {
        ypx(self.y_q)
    }

    /// Advance the flow by whole pixels (a margin, a padding, a rule).
    /// Saturating, like the pitch below: a block is bounded by its line
    /// and cost caps, far under the i32 in 1/64 px, but a wrap would put a
    /// later line ABOVE an earlier one, and a saturated flow merely stops.
    #[inline]
    fn advance(&mut self, px: i32) {
        self.y_q = self.y_q.saturating_add(px.saturating_mul(FLOW_SCALE));
    }

    /// The right edge of the content area under a measure cap: the inset
    /// plus the lesser of the available width and the cap (7.5's 720).
    #[inline]
    fn right_with(&self, cap: i32) -> i32 {
        let avail = (self.width - 2 * self.sheet.pad_x).min(cap);
        self.sheet.pad_x + avail
    }

    /// The right edge of the current item's content area.
    #[inline]
    fn content_right(&self) -> i32 {
        self.right_with(self.cap)
    }

    /// Reset the builder for a new item at the text inset.
    fn start_item(&mut self, cap: i32) {
        self.x0 = self.sheet.pad_x;
        self.pen_x = self.sheet.pad_x;
        self.pen_q = 0;
        self.center = false;
        self.line_class = LineClass::Doc;
        self.line_pre = false;
        self.right_inset = 0;
        self.cap = cap;
    }

    fn note_metrics(&mut self, face: u8, px: f32, hdr: u8) {
        // A mono run never grows the box, in either kind (COMPOSITION 4).
        if !is_mono_face(face) {
            self.any_body = true;
            if px > self.line_px {
                self.line_px = px;
            }
            if hdr > self.line_hdr {
                self.line_hdr = hdr;
            }
        }
    }

    /// The proportional line box at `px`: exactly the line-height's pixels
    /// (section 2's 1.5 / 1.25 -- CSS semantics: the box is the line-height,
    /// the face's own ascent/descent [the content box] centred in it, the
    /// leading split above and below; Plex's 1.3-em content overflows a
    /// 1.25 heading box by a pixel, as it does in the browser). Returns
    /// (ascent, descent) of the box and (ascent, descent) of the content.
    fn body_box(gs: &GlyphSource, px: f32, factor: f32) -> ((i32, i32), (i32, i32)) {
        let (asc, desc) = match gs.line_metrics(FACE_BODY, px) {
            Some(m) => (m.ascent, m.descent),
            None => (round_px(px), round_px(px * 0.3)),
        };
        let lead = round_px(px * factor).max(1) - (asc + desc);
        let top = lead / 2;
        ((asc + top, desc + lead - top), (asc, desc))
    }

    /// The mono row box: the island cell centred in the `.hal-out` pitch.
    fn mono_box(gs: &GlyphSource, sheet: &Sheet) -> ((i32, i32), (i32, i32)) {
        let (_, chh, base) = gs.island_cell();
        let lead = (sheet.ipx(PRE_LINE_H) - chh).max(0);
        let top = lead / 2;
        ((base + top, chh - base + lead - top), (base, chh - base))
    }

    /// The legacy line box (the per-line flow): (pitch in 1/64 px, the
    /// baseline's offset from the line top, the content's ascent and
    /// descent) -- `body_box` / `mono_box` by the line's kind.
    fn per_line_box(&self, gs: &GlyphSource) -> (i32, i32, i32, i32) {
        let sheet = self.sheet;
        let ((asc, desc), (asc_c, desc_c)) = if !self.filled {
            // An empty line still occupies its class's line box.
            match self.line_class {
                LineClass::Raw => Self::mono_box(gs, sheet),
                LineClass::Prompt => Self::body_box(gs, sheet.prompt_px, LH_BODY),
                _ => Self::body_box(gs, sheet.body_px, LH_BODY),
            }
        } else if self.any_body {
            let factor = if self.line_hdr > 0 { LH_HDR } else { LH_BODY };
            Self::body_box(gs, self.line_px, factor)
        } else {
            Self::mono_box(gs, sheet)
        };
        ((asc + desc) * FLOW_SCALE, asc, asc_c, desc_c)
    }

    /// The Instrument line box (the fractional flow; 7.2 / 7.5 as built):
    /// the pitch is the size times the role's factor, truncated to 1/64 px
    /// as the browser truncates it; the content box is the face's rounded
    /// ascent + descent (a cell's, for a mono row); the glyphs sit at the
    /// line top plus the FLOORED half-leading (Blink's `AddLeading`),
    /// which goes negative where the content overflows the box (the H1's
    /// 44 in 38.08: the golden's fragment tops sit 3 above its line). A
    /// mono row is the island cell in the `pre` (12 x 1.65) or the
    /// terminal (12 x 1.6) pitch; a document line with no proportional run
    /// (inline code alone) keeps the body box, which the code inherits and
    /// never grows; the EMPTY document line is the paragraph break: no box.
    fn flow_box(&self, gs: &GlyphSource) -> (i32, i32, i32, i32) {
        let sheet = self.sheet;
        let leading = |lh_q: i32, content: i32| -> i32 {
            ((lh_q - content * FLOW_SCALE) / 2).div_euclid(FLOW_SCALE)
        };
        let mono_pitch = |factor: f32| -> (i32, i32, i32, i32) {
            // The row places its baseline by the face's CONTENT box (the
            // hhea pair: 11 + 2 at 12 px -- the golden's 13 px fragment),
            // not by the cell, which is one row taller (the OS/2 Windows
            // descent the cell is cut to); the cell paints where the
            // baseline puts it, its extra row of descent under the box.
            let (asc, desc) = match gs.line_metrics(FACE_MONO_TEXT, sheet.mono_island_px) {
                Some(m) => (m.ascent, m.descent),
                None => {
                    let (_, chh, base) = gs.island_cell();
                    (base, chh - base)
                }
            };
            let lh_q = (sheet.mono_island_px * factor * FLOW_SCALE as f32) as i32;
            (lh_q, leading(lh_q, asc + desc) + asc, asc, desc)
        };
        if self.line_pre {
            return mono_pitch(sheet.lh_pre);
        }
        if self.line_class == LineClass::Raw {
            return mono_pitch(sheet.lh_raw);
        }
        if !self.filled && self.line_class != LineClass::Prompt {
            return (0, 0, 0, 0);
        }
        let (px, factor) = if self.any_body {
            let f = if self.line_hdr > 0 {
                sheet.lh_hdr[(self.line_hdr.min(3) - 1) as usize]
            } else {
                sheet.lh_body
            };
            (self.line_px, f)
        } else {
            let base = if self.line_class == LineClass::Prompt {
                sheet.prompt_px
            } else {
                sheet.body_px
            };
            (base, sheet.lh_body)
        };
        let (asc, desc) = match gs.line_metrics(sheet.face_body, px) {
            Some(m) => (m.ascent, m.descent),
            None => (round_px(px), round_px(px * 0.3)),
        };
        let lh_q = (px * factor * FLOW_SCALE as f32) as i32;
        (lh_q, leading(lh_q, asc + desc) + asc, asc, desc)
    }

    /// Close the current visual line (13.5 + COMPOSITION 4: the body
    /// metrics OWN a mixed line -- mono islands sit on the body baseline and
    /// may not stretch the box; an all-mono line keeps the mono row box).
    fn break_line(&mut self, gs: &GlyphSource) {
        let (pitch_q, asc, asc_c, desc_c) = match self.sheet.flow {
            Flow::PerLine => self.per_line_box(gs),
            Flow::Fractional => self.flow_box(gs),
        };
        let y = self.y();
        let h = ypx(self.y_q.saturating_add(pitch_q)) - y;
        let baseline = y + asc;
        // The herald: centre the content between the insets.
        if let (true, Some(first), Some(last)) = (self.center, self.segs.first(), self.segs.last()) {
            let avail = self.content_right() - self.x0;
            let shift = (avail - (last.x_end - first.x)) / 2;
            if shift > 0 {
                for s in self.segs.iter_mut() {
                    s.x += shift;
                    s.x_end += shift;
                }
            }
        }
        self.y_q = self.y_q.saturating_add(pitch_q);
        self.line(y, h, baseline, (asc_c, desc_c));
        self.filled = false;
        self.marks = 0;
        self.pen_x = self.x0;
        self.pen_q = 0;
        self.any_body = false;
        self.line_px = 0.0;
        self.line_hdr = 0;
    }

    fn push_seg(&mut self, seg: Seg) {
        self.filled = true;
        self.segs.push(seg);
    }

    /// Of the line under construction the columns `from` to before `to` are not kept.
    fn cut(&mut self, from: usize, to: usize) {
        let was = self.cut;
        let x = self.pen_x.min(self.edge);
        self.cut = if was.from == was.to {
            Cut { from: from as u32, to: to as u32, x }
        } else {
            Cut { from: was.from.min(from as u32), to: was.to.max(to as u32), x: was.x.min(x) }
        };
    }

    /// Lay one styled span, wrapping at the right edge (word-wrap breaks at
    /// the last space on the line when one exists, else hard-breaks; a raw
    /// line breaks at the character; a pre line never breaks -- and under
    /// Instrument is cut at its box, since the cartoon cannot clip and the
    /// kit's horizontal scroll is not built). One that never breaks, a table's
    /// too, ends where nothing of it shows any more.
    #[allow(clippy::too_many_arguments)]
    fn lay_span(
        &mut self,
        gs: &mut GlyphSource,
        cells: &[TCell],
        st: &Style,
        in_table: bool,
        src_col: usize,
        bg: Option<u32>,
        mode: SpanMode,
    ) {
        let sheet = self.sheet;
        let mono = matches!(mode, SpanMode::Pre | SpanMode::Raw);
        let mut face = if mono {
            // 7.2: an SGR italic in a mono run is the true Italic cell (the
            // role resolves to the Regular's cell under legacy, so the
            // legacy bytes stand).
            if st.attrs & ATTR_ITALIC != 0 {
                sheet.face_mono_italic
            } else {
                FACE_MONO
            }
        } else {
            face_for(st, in_table, sheet)
        };
        let base_px = if mode == SpanMode::Prompt {
            sheet.prompt_px
        } else {
            sheet.body_px
        };
        let mut px = span_px(face, st, base_px, sheet);
        // 7.2: a heading run is tracked (the H1's -0.025 em); the term rides
        // every advance below -- the fit, the wrap, the spill, the pen.
        let track_em = if mono { 0.0 } else { hdr_track_em(sheet, st.hdr) };
        let track_q = track_fx(px, track_em);
        // The ink: an explicit SGR colour stands; a cell that chose none
        // takes the two legacy hooks (em-dim, the object colour) and then
        // its ROLE's default (7.3) -- raw output's overrides both (`.hal-out`:
        // the dim step under legacy, `terminal_text` under Instrument).
        let dflt = is_default_ink(st, sheet);
        let mut color = color_for(st, sheet);
        if dflt {
            if mode == SpanMode::Raw {
                color = sheet.ink_raw;
            } else if st.em == EM_DIM {
                color = sheet.ink_dim;
            } else if st.obj == 0 {
                color = match mode {
                    SpanMode::Pre => sheet.ink_pre,
                    SpanMode::Prompt => sheet.ink_prompt,
                    _ => {
                        if st.em == EM_CODE {
                            sheet.ink_code
                        } else if st.hdr != 0 {
                            sheet.ink_hdr
                        } else if face == sheet.face_strong {
                            sheet.ink_strong
                        } else {
                            sheet.ink_prose
                        }
                    }
                };
            }
        }
        let chrome = if mode == SpanMode::Doc && st.obj != 0 {
            CHROME_OBJ
        } else if mode == SpanMode::Doc && face == sheet.face_code {
            CHROME_CODE
        } else {
            CHROME_NONE
        };
        let own_pad = match chrome {
            CHROME_OBJ => sheet.ipx(OBJ_PAD),
            CHROME_CODE => sheet.code_pad,
            _ => 0,
        };
        let word_wrap = matches!(mode, SpanMode::Doc | SpanMode::Prompt);
        let no_wrap = mode == SpanMode::Pre;
        let cut_at_box = no_wrap && sheet.flow == Flow::Fractional;
        // A line that wraps ends inside the tile.
        let end = if no_wrap || self.width > self.edge { self.edge.saturating_add(self.reach) } else { i32::MAX };
        // A line-end space hangs (7.5): it never decides a wrap; the next
        // glyph does, and cuts after it. Proportional runs only -- a mono
        // grid has no collapsing space.
        let hang = sheet.hang_spaces && !mono;
        let right_edge = self.content_right() - self.right_inset;
        // A space-less span (a code island, a pill, one long word) that will
        // not fit the rest of the line moves WHOLE to the next line when the
        // line already holds content -- the break opportunity is the space
        // that ended the previous span, which this span cannot see. Measured
        // with the tracking the lay applies (r2 A-F5: an H1's second span
        // measured 9-17 px wide of its own lay and wrapped a word early).
        // Under Instrument it moves whether or not it fits a fresh line, as
        // CSS `overflow-wrap: break-word` takes the soft break first and
        // breaks the word only on its own line; the legacy gate ("only when
        // it fits a line") stands for the legacy bytes. That gate made a
        // block SHORTER at a narrower measure, which is what spun the
        // indicator lane's two-pass forever (r2 B-F1); without it the break
        // rule is monotone in the width again.
        if word_wrap && self.pen_x > self.x0 && !cells.iter().any(|c| c.ch == ' ') {
            let w = 2 * own_pad
                + run_width_fx(gs, face, px, track_em, cells.iter().map(|c| c.ch))
                    .div_euclid(GlyphSource::PEN_SCALE);
            let fits_a_line = w <= right_edge - self.x0;
            if self.pen_x + w > right_edge && (fits_a_line || sheet.flow == Flow::Fractional) {
                self.break_line(gs);
            }
        }
        let hdr = hdr_level(st.hdr);
        self.note_metrics(face, px, hdr);
        let full = self.segs.len() as i32 >= self.edge / RUN_PX;
        if full && in_table && self.col_end != src_col {
            // The row has no run left for another cell.
            self.filled = true;
            self.cut(src_col, src_col + cells.len());
            return;
        }
        let mut pad = if full { 0 } else { own_pad };
        self.pen_x += pad;
        // What the span wears on the next line, where nothing is before it.
        let own = Seg {
            x: self.pen_x,
            x_end: self.pen_x,
            color,
            bg,
            face,
            px,
            at: self.glyphs.len() as u32,
            len: 0,
            src_col: src_col as u32,
            obj: st.obj,
            chrome,
        };
        let mut seg = own;
        if full {
            let goes_on = self.col_end == src_col;
            let joins =
                |last: &mut Seg| goes_on && last.x_end == self.pen_x && (last.obj == 0 || last.obj == own.obj);
            match self.segs.pop_if(joins) {
                Some(last) => (seg, face, px) = (last, last.face, last.px),
                // The next ones join this one, whatever they belong to.
                None => (seg.obj, seg.chrome) = (0, CHROME_NONE),
            }
        }
        // The run's glyphs up to and with its last space, and the cell after it.
        let mut last_space: Option<(u32, usize)> = None;
        let mut i = 0;
        let mut right = right_edge - pad;
        while i < cells.len() {
            // The cells of a table may lie over one another, each as long as the tile is wide; a line of
            // letters side by side has fewer than pixels.
            if self.pen_x >= end || in_table && self.glyphs.len() as i32 >= self.edge {
                self.filled = true;
                break;
            }
            let ch = cells[i].ch;
            let Some(adv_q) = gs.advance_fx(face, px, ch) else {
                i += 1;
                continue;
            };
            // A space that hangs past the tile, where nobody sees how wide it is.
            let hung = word_wrap && !in_table && ch == ' ' && self.pen_x >= self.edge;
            // A sliver: a soft hyphen or a joiner has no width, a hair space not a pixel. Nothing of it
            // shows, and a line can have any number of them. A mark has no width either, but it shows, over
            // the letter before it: a line has as many as `MARK_PX` lets it. (A terminal takes none.)
            let mark = adv_q <= 0 && vt::is_combining(ch) && self.marks < self.edge / MARK_PX;
            let sliver = hung || !mark && (adv_q <= 0 || adv_q < GlyphSource::PEN_SCALE && ch.is_whitespace());
            let adv_q = if hung || adv_q <= 0 { 0 } else { adv_q + track_q };
            // The pen advances in 1/256 px and so does the kern this glyph's
            // step carries toward the next (I-5d; 0 under legacy). The
            // glyph's own phase and whole step are resolved AFTER the wrap
            // decision, because a wrap moves the pen to a line start
            // and re-zeroes the fraction. The wrap is judged on the glyph's
            // OWN advance: the kern toward the next glyph belongs to a pair
            // that may not share the line (r2 A-F9 -- a space-less run
            // otherwise broke a glyph late by up to the widest pair).
            let provisional = (self.pen_q + adv_q).div_euclid(GlyphSource::PEN_SCALE);
            let over = adv_q > 0 && self.pen_x + provisional > right;
            if cut_at_box && over && self.pen_x > self.x0 {
                // The code block's overflow is cut at its box (the rest of
                // the line is unaddressable, as clipped text is).
                break;
            }
            // The first glyph of a run wraps too, when the line has something before it; a space that opens a
            // run of prose there hangs.
            let opens = self.pen_x == self.x0 + pad || seg.is_empty() && word_wrap && ch == ' ';
            if !no_wrap && over && !opens && !(hang && ch == ' ') {
                match last_space.filter(|&(len, _)| word_wrap && len < seg.len) {
                    // At the last space of this run: what came after it is laid again from the new line's
                    // start, for a phase and a kern belong to the pen they were laid at.
                    Some((len, after)) => {
                        self.glyphs.truncate((seg.at + len) as usize);
                        seg.len = len;
                        seg.x_end = seg.x + self.glyphs[seg.at as usize..].iter().map(|g| g.advance).sum::<i32>();
                        i = after;
                    }
                    // Before this glyph.
                    None => seg.x_end = self.pen_x,
                }
                if !seg.is_empty() {
                    self.push_seg(seg);
                }
                self.break_line(gs);
                (face, px) = (own.face, own.px);
                self.note_metrics(face, px, hdr);
                pad = own_pad;
                right = right_edge - pad;
                self.pen_x += pad;
                seg = Seg { x: self.pen_x, x_end: self.pen_x, at: 0, src_col: (src_col + i) as u32, ..own };
                last_space = None;
                continue;
            }
            // The glyph before a sliver stands for it, and at a run's start one that is empty.
            if sliver {
                let total = self.pen_q + adv_q;
                let step = total.div_euclid(GlyphSource::PEN_SCALE);
                self.pen_q = total.rem_euclid(GlyphSource::PEN_SCALE);
                self.pen_x += step;
                i += 1;
                match self.glyphs.last_mut().filter(|g| !seg.is_empty() && g.after < u8::MAX) {
                    Some(g) => {
                        g.after += 1;
                        g.advance += step;
                        if let Some((_, after)) = last_space.as_mut().filter(|(len, _)| *len == seg.len) {
                            *after = i;
                        }
                    }
                    None => {
                        self.glyphs.push(LaidGlyph { ch: ' ', advance: step, phase: 0, after: 0 });
                        seg.len += 1;
                    }
                }
                if hung {
                    last_space = Some((seg.len, i));
                }
                continue;
            }
            let step_q = adv_q
                + if !is_mono_face(face) && i + 1 < cells.len() {
                    gs.kern(face, px, ch, cells[i + 1].ch)
                } else {
                    0
                };
            let total = self.pen_q + step_q;
            let gr = LaidGlyph {
                ch,
                advance: total.div_euclid(GlyphSource::PEN_SCALE),
                phase: crate::raster::phase_of(self.pen_q),
                after: 0,
            };
            self.pen_x += gr.advance;
            self.pen_q = total.rem_euclid(GlyphSource::PEN_SCALE);
            self.glyphs.push(gr);
            self.marks += i32::from(mark);
            seg.len += 1;
            i += 1;
            if ch == ' ' {
                last_space = Some((seg.len, i));
            }
        }
        if i < cells.len() {
            self.cut(src_col + i, src_col + cells.len());
        }
        seg.x_end = self.pen_x;
        self.pen_x += pad;
        self.col_end = src_col + i;
        if !seg.is_empty() {
            self.push_seg(seg);
        }
    }
}

/// What a block item IS for the vertical rhythm (COMPOSITION 3), decided in
/// a pre-pass so a line knows its neighbours (the herald's deck, an island's
/// extent).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Role {
    Empty,
    Prose,
    /// A heading: (level, title-page?).
    Hdr(u8, bool),
    /// A herald's deck line (the dim pair under a title): (first, last).
    Deck(bool, bool),
    Prompt,
    Raw,
    Table,
    Rule,
    Pre,
    /// An inline image item (I-47): block-level, prose-like margins.
    Image,
}

impl Role {
    /// (top, bottom) margins at the sheet's scale (COMPOSITION 3 under
    /// legacy, HALCYON-INSTRUMENT 7.5 under Instrument -- the sheet's
    /// `rhythm`; collapsed pairwise -- scaling then taking the larger is
    /// taking the larger then scaling, `ipx` being monotone).
    fn margins(self, sheet: &Sheet) -> (i32, i32) {
        let r = &sheet.rhythm;
        let (t, b) = match self {
            Role::Empty => (r.empty, r.empty),
            Role::Prose => (r.prose, r.prose),
            Role::Hdr(level, _) => {
                let i = (level.clamp(1, 3) - 1) as usize;
                (r.hdr_top[i], r.hdr_bottom[i])
            }
            Role::Deck(first, last) => (
                if first { r.deck_top } else { 0 },
                if last { r.deck_bottom } else { 0 },
            ),
            Role::Prompt => (0, r.prompt_bottom),
            Role::Raw => (r.raw, r.raw),
            Role::Pre => (r.pre, r.pre),
            Role::Table => (r.table_top, r.table_bottom),
            Role::Rule => (r.rule, r.rule),
            Role::Image => (r.prose, r.prose),
        };
        (sheet.ipx(t), sheet.ipx(b))
    }

    /// The measure this role wraps at (7.5: H1, prose, the prompt, a `pre`
    /// and the deck cap at the sheet's measure; H2 / H3, a table, a rule
    /// and raw output run the width). `NO_CAP` under legacy either way.
    fn cap(self, sheet: &Sheet) -> i32 {
        match self {
            Role::Hdr(level, _) if level >= 2 => NO_CAP,
            Role::Table | Role::Rule | Role::Raw => NO_CAP,
            _ => sheet.measure_cap,
        }
    }
}

/// The frame an item is laid in: a `pre` block's island or an `aside`'s
/// frame (HALCYON-VISUAL 8.4), named by the episode its lines carry. A blank
/// grid row carries no tag, so it splits a tile's rebuilt block; the empty
/// lines between two parts of one episode are laid inside it as well.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
enum Framed {
    Pre(u32),
    Aside(u32),
}

/// A flow is laid block by block. What one block leaves to the next: the
/// margin that waits, what the last item was, the box that goes on, and how far
/// below its pixel row the flow stands. The default is the top of a flow.
#[derive(Clone, PartialEq, Debug, Default)]
pub struct Edge {
    frac: i32,
    bottom: Option<i32>,
    role: Option<Role>,
    raw: bool,
    /// The herald's deck may go on: whether its first line is still to come.
    deck: Option<bool>,
    open: Option<Open>,
    table: Option<Rc<Columns>>,
}

/// A box that lies across an edge.
#[derive(Clone, Copy, PartialEq, Debug)]
enum Open {
    Island,
    Pre(u32),
    Aside(u32),
}

/// What a block has to know of the rows behind it, to close its boxes or to
/// leave them open. The default: nothing goes on.
#[derive(Clone, PartialEq, Debug, Default)]
pub struct Lead {
    raw: bool,
    frame: Option<Framed>,
    deck: bool,
    table: Option<Rc<Columns>>,
}

/// The columns of a table, all of whose parts share them: what the widest cell
/// of each takes, and whether the table has a header row.
#[derive(Clone, PartialEq, Debug)]
struct Columns {
    src: u32,
    headed: bool,
    widths: Vec<i32>,
}

impl Columns {
    /// Those of the rows of `t`.
    fn of(t: &crate::transcript::TableModel, b: &Block, sheet: &Sheet, gs: &mut GlyphSource) -> Columns {
        let ncols = t.rows.iter().map(|r| r.len()).max().unwrap_or(0).max(t.cols.len());
        let mut widths = alloc::vec![0i32; ncols];
        for row in t.rows.iter() {
            for (w, cell) in widths.iter_mut().zip(row.iter()) {
                *w = (*w).max(cell_width(cell, b, sheet, gs));
            }
        }
        Columns { src: t.src, headed: t.hdr, widths }
    }

    /// With those of another part of the same table.
    fn join(&mut self, part: Option<&Columns>) {
        let Some(part) = part.filter(|p| p.src == self.src) else {
            return;
        };
        self.headed |= part.headed;
        if self.widths.len() < part.widths.len() {
            self.widths.resize(part.widths.len(), 0);
        }
        for (w, &p) in self.widths.iter_mut().zip(&part.widths) {
            *w = p.max(*w);
        }
    }

    /// A headerless table whose spec is (l, r) pairs is the two-column LIST of
    /// COMPOSITION 3 (the loaded-systems list): each pair is a name/value group;
    /// the groups share the width equally with `kv_col_gap` between them, the
    /// name at a group's left edge and the value right-aligned at its right. A
    /// row longer than the `cols` spec has cells no group owns; such a table
    /// lays as a plain one, every column at or right of the inset (r2 B-F8:
    /// the extra cells laid at x = 0).
    fn kv_list(&self, cols: &[u8]) -> bool {
        !self.headed
            && self.widths.len() == cols.len()
            && cols.len() >= 2
            && cols.len().is_multiple_of(2)
            && cols.iter().enumerate().all(|(i, &c)| c == if i % 2 == 0 { b'l' } else { b'r' })
    }
}

/// What a table's cell takes at its style.
fn cell_width(cell: &[TCell], b: &Block, sheet: &Sheet, gs: &mut GlyphSource) -> i32 {
    runs_of(cell)
        .map(|(s, e, sid)| {
            let st = b.styles[sid as usize];
            let face = face_for(&st, true, sheet);
            let px = span_px(face, &st, sheet.body_px, sheet);
            run_width_fx(gs, face, px, hdr_track_em(sheet, st.hdr), cell[s..e].iter().map(|c| c.ch))
                .div_euclid(GlyphSource::PEN_SCALE)
        })
        .sum()
}

impl Lead {
    /// For `b`: of the rows that come next, each with its block, up to the
    /// first badge. Of several empty ones the first is enough.
    pub fn of<'b>(b: &Block, next: impl IntoIterator<Item = (&'b Block, &'b Item)>, sheet: &Sheet, gs: &mut GlyphSource,
        media: Option<&crate::inlinecache::InlineCache>) -> Lead {
        let last = b.items.last();
        let mut first: Option<(&Block, &Item)> = None;
        // The rows between two parts of a `pre` or an `aside` are of it.
        let mut frame = None;
        for (b, item) in next {
            first.get_or_insert((b, item));
            if !blank_line(item) {
                frame = frame_of(item);
                break;
            }
        }
        let Some((b, item)) = first else {
            return Lead::default();
        };
        let plain = frame_of(item).is_none() && media.and_then(|m| m.resolve(b, item)).is_none();
        let class = |l: &crate::transcript::Line| if l.class == LineClass::Inherit { b.class() } else { l.class };
        match item {
            Item::Line(l) if plain => Lead {
                raw: class(l) == LineClass::Raw,
                frame,
                deck: class(l) == LineClass::Doc && deck_line(b, l),
                table: None,
            },
            // The rows on the live screen count for the columns above it. Where
            // a block's caps have cut a table, the columns are handed on only
            // downwards: a row never lays more than the last block again.
            Item::Table(t) if matches!(last, Some(Item::Table(l)) if l.src == t.src) => {
                let live = b.id == u64::MAX;
                let columns = if live { Columns::of(t, b, sheet, gs) } else { Columns { src: t.src, headed: false, widths: Vec::new() } };
                Lead { table: Some(Rc::new(columns)), ..Lead::default() }
            }
            _ => Lead { frame, ..Lead::default() },
        }
    }

    /// The rows of `b` before its first badge.
    pub fn rows(b: &Block) -> impl Iterator<Item = (&Block, &Item)> {
        let n = b.badges.first().map_or(b.items.len(), |&(at, _)| at);
        b.items[..n].iter().map(move |it| (b, it))
    }

    /// The box at the end of the block goes on behind it.
    #[cfg(test)]
    pub(crate) fn in_a_box(&self) -> bool {
        self.frame.is_some()
    }

    /// The rows of all of `next`, each with the badge that stands under it.
    #[cfg(test)]
    pub(crate) fn rows_behind<'b>(next: impl IntoIterator<Item = (&'b Block, Option<i64>)>) -> Vec<(&'b Block, &'b Item)> {
        let mut rows = Vec::new();
        for (b, badge) in next {
            rows.extend(Lead::rows(b));
            if badge.is_some() || !b.badges.is_empty() {
                break;
            }
        }
        rows
    }
}

pub fn blank_line(item: &Item) -> bool {
    matches!(item, Item::Line(l) if l.episode == 0 && l.cells.is_empty())
}

fn frame_of(item: &Item) -> Option<Framed> {
    match item {
        Item::Pre(lines) => lines.first().map(|l| l.episode).filter(|&e| e != 0).map(Framed::Pre),
        Item::Line(l) if l.episode != 0 => Some(Framed::Aside(l.episode)),
        _ => None,
    }
}

/// A dim line: under a title it is the herald's deck.
fn deck_line(b: &Block, line: &crate::transcript::Line) -> bool {
    !line.cells.is_empty()
        && line.cells.iter().all(|c| {
            b.styles
                .get(c.style as usize)
                .map(|s| s.em == EM_DIM && s.hdr == 0)
                .unwrap_or(false)
        })
}

/// Each item's frame and role, in order. A deck line does not know here
/// whether it is the last of its run: that is the next item's to say.
struct Shapes<'a> {
    b: &'a Block,
    media: Option<&'a crate::inlinecache::InlineCache>,
    lead: &'a Lead,
    class: LineClass,
    fractional: bool,
    at: usize,
    /// The frame that the empty lines up to this item are in: its parts lie
    /// on both sides of them.
    gap: Option<(usize, Framed)>,
    /// The herald's deck: the dim, non-empty lines directly under a title.
    deck_open: bool,
    deck_first: bool,
    /// Whether the previous item was a raw line (an island is open).
    raw_open: bool,
}

impl<'a> Shapes<'a> {
    fn of(b: &'a Block, fractional: bool, from: &Edge, lead: &'a Lead,
        media: Option<&'a crate::inlinecache::InlineCache>) -> Shapes<'a> {
        let mut shapes = Shapes {
            b,
            media,
            lead,
            class: b.class(),
            fractional,
            at: 0,
            gap: None,
            deck_open: from.deck.is_some(),
            deck_first: from.deck.unwrap_or(true),
            raw_open: from.raw,
        };
        shapes.gap = match from.open {
            Some(Open::Pre(e)) => shapes.gap(0, Framed::Pre(e)),
            Some(Open::Aside(e)) => shapes.gap(0, Framed::Aside(e)),
            _ => None,
        };
        shapes
    }

    /// The empty lines from item `from` on, when a part of `f` follows them,
    /// here or in the next block.
    fn gap(&self, from: usize, f: Framed) -> Option<(usize, Framed)> {
        let rest = &self.b.items[from..];
        let empty = rest.iter().take_while(|it| blank_line(it)).count();
        let behind = rest.get(empty).map_or(self.lead.frame, frame_of);
        (empty > 0 && behind == Some(f)).then_some((from + empty, f))
    }

    fn frame(&mut self, i: usize, item: &Item) -> Option<Framed> {
        let Some(f) = frame_of(item) else {
            return self.gap.filter(|g| i < g.0).map(|g| g.1);
        };
        self.gap = self.gap(i + 1, f).or(self.gap);
        Some(f)
    }

    fn role(&self, item: &Item, framed: Option<Framed>) -> Role {
        let line = match item {
            Item::Table(_) => return Role::Table,
            Item::Rule => return Role::Rule,
            Item::Pre(_) => return Role::Pre,
            Item::Image { .. } => return Role::Image,
            // A picture stands for its caption: no deck and no island goes on
            // through it, whatever the caption is.
            Item::Line(_) if self.media.and_then(|m| m.resolve(self.b, item)).is_some() => return Role::Image,
            Item::Line(line) => line,
        };
        match framed {
            // A row of a `pre` island between two parts of its block.
            Some(Framed::Pre(_)) => return Role::Pre,
            // An aside's line is prose, and its empty line the paragraph break.
            Some(Framed::Aside(_)) if line.cells.is_empty() => return Role::Empty,
            Some(Framed::Aside(_)) => return Role::Prose,
            None => {}
        }
        let class = if line.class == LineClass::Inherit {
            self.class
        } else {
            line.class
        };
        match class {
            LineClass::Prompt => Role::Prompt,
            // 7.5 / 7.6 (r2 B-F3): a blank un-annotated line INSIDE
            // a terminal-view island stays a row of it (byte
            // conservation with the terminal), but one that would
            // open an island of its own is the paragraph break --
            // zero height, not 47 px of `terminal_bg` around nothing.
            // Instrument only: the legacy island keeps its bytes.
            LineClass::Raw if self.fractional && line.cells.is_empty() && !self.raw_open => Role::Empty,
            LineClass::Raw => Role::Raw,
            _ if line.cells.is_empty() => Role::Empty,
            _ => {
                let first = self.b.styles.get(line.cells[0].style as usize);
                let hdr = first.map(|s| s.hdr).unwrap_or(0);
                if hdr != 0 {
                    Role::Hdr(hdr_level(hdr), hdr_is_title(hdr))
                } else if self.deck_open && deck_line(self.b, line) {
                    Role::Deck(self.deck_first, false)
                } else {
                    Role::Prose
                }
            }
        }
    }
}

impl Iterator for Shapes<'_> {
    type Item = (Option<Framed>, Role);

    fn next(&mut self) -> Option<Self::Item> {
        let i = self.at;
        let item = self.b.items.get(i)?;
        self.at += 1;
        // Behind a badge the flow begins anew.
        if self.b.badges.iter().any(|&(at, _)| at == i) {
            self.deck_open = false;
            self.raw_open = false;
        }
        let framed = self.frame(i, item);
        let role = self.role(item, framed);
        match role {
            Role::Hdr(_, true) => {
                self.deck_open = true;
                self.deck_first = true;
            }
            Role::Deck(..) => self.deck_first = false,
            _ => self.deck_open = false,
        }
        self.raw_open = role == Role::Raw;
        Some((framed, role))
    }
}

/// Contain-fit `(nw, nh)` into `(aw, ah)` preserving aspect, never upscaling
/// past native (I-47 inline media). Returns the letterboxed `(w, h)`; a
/// narrower result is centred by the caller (the side bars are the letterbox).
/// The inline path passes `ah = i32::MAX` for WIDTH-FIT (no height cap -- the
/// transcript scrolls); a bounded `ah` (the future gallery/fullscreen path)
/// caps both dimensions.
fn letterbox(nw: i32, nh: i32, aw: i32, ah: i32) -> (i32, i32) {
    if nw <= 0 || nh <= 0 || aw <= 0 || ah <= 0 {
        return (0, 0);
    }
    let mut dw = nw.min(aw);
    let mut dh = (nh as i64 * dw as i64 / nw as i64) as i32;
    if dh > ah {
        dh = ah;
        dw = (nw as i64 * dh as i64 / nh as i64) as i32;
    }
    (dw.max(1), dh.max(1))
}

/// An image letterboxed into the columns [left, right) and centred there.
/// `cached` names the tile's cached image it shows.
fn lay_inline_image<'a>(lb: &mut LineBuilder<'a>, left: i32, right: i32, cached: Option<u128>,
    from: (u32, u32), argb: &'a [u32]) {
    let avail = (right - left).max(1);
    let (dw, dh) = letterbox(from.0 as i32, from.1 as i32, avail, i32::MAX);
    if dw > 0 && dh > 0 && !argb.is_empty() {
        let (x, y) = (left + (avail - dw) / 2, lb.y());
        if lb.shows(y, y.saturating_add(dh)) {
            let to = (dw as u32, dh as u32);
            lb.images.push(Placed { cached, argb, from, to, x, y });
        }
        lb.place(y, dh, Some((x, dw)));
        lb.advance(dh);
    }
}

/// The images placed, resampled: of each the rows that are kept. A later
/// placement of a cached image at the same size, the same rows of it, shares
/// the first one's raster. One that there is no memory for leaves its place
/// empty.
fn resample(lb: &mut LineBuilder<'_>, (top, end): (i32, i32)) -> (Vec<Blob>, Vec<LaidImage>) {
    let (mut blobs, mut images) = (Vec::new(), Vec::new());
    let mut keys = Vec::new();
    for p in core::mem::take(&mut lb.images) {
        let (w, h) = (p.to.0, p.to.1 as i32);
        let (from, till) = (top.saturating_sub(p.y).clamp(0, h), end.saturating_sub(p.y).clamp(0, h));
        if from >= till {
            continue;
        }
        let key = p.cached.map(|id| (id, p.to, from));
        let blob = match keys.iter().position(|k| key.is_some() && *k == (key, till)) {
            Some(i) => i,
            None => match Blob::resampled(p.argb, p.from, p.to, from as u32..till as u32, crate::spare::vec) {
                Some(b) => {
                    blobs.push(b);
                    keys.push((key, till));
                    blobs.len() - 1
                }
                None => {
                    let color = lb.sheet.island_ground;
                    lb.rects.push(RectSpec { hairline: false, x: p.x, y: p.y + from, w, h: (till - from) as u32, color });
                    continue;
                }
            },
        };
        images.push(LaidImage { blob, x: p.x, y: p.y + from });
    }
    (blobs, images)
}

pub fn layout_block(b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource) -> LaidBlock {
    layout_block_media(b, width, sheet, gs, None)
}

/// Lay a frozen (or the open) block at `width`, all of it and by itself, `media`
/// the images it may show. Pure in its inputs modulo
/// the glyph cache (rasterize-on-miss mutates `gs`; the RESULT is width-
/// and content-deterministic either way -- the property the reflow E2E
/// pins).
pub fn layout_block_media(b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource,
    media: Option<&crate::inlinecache::InlineCache>) -> LaidBlock {
    lay(b, width, sheet, gs, media, &Edge::default(), &Lead::default(), b.failed(), View::ALL, None).0
}

/// The same of what `view` and `row` say (`lay`).
#[cfg(test)]
pub(crate) fn layout_view<'a>(b: &'a Block, width: i32, sheet: &'a Sheet, gs: &mut GlyphSource,
    media: Option<&'a crate::inlinecache::InlineCache>, view: View, row: Option<(usize, usize)>) -> LaidBlock {
    lay(b, width, sheet, gs, media, &Edge::default(), &Lead::default(), b.failed(), view, row).0
}

/// The height of a block, and what it leaves, when it begins at `from`: it was laid from `was`,
/// `height` high, and left `to`. A line, a picture and a margin take as much of the flow wherever
/// they begin, so a block that begins a part of a pixel further on ends as much further on. None
/// when more than that part is another: then it has to be laid.
pub fn moved(from: &Edge, was: &Edge, height: i32, to: &Edge) -> Option<(i32, Edge)> {
    let Edge { frac, bottom, role, raw, deck, open, table } = from;
    if (bottom, role, raw, deck, open, table) != (&was.bottom, &was.role, &was.raw, &was.deck, &was.open, &was.table) {
        return None;
    }
    let end = height.checked_mul(FLOW_SCALE)?.checked_add(to.frac - was.frac + frac)?;
    let height = ypx(end);
    Some((height, Edge { frac: end - height * FLOW_SCALE, ..to.clone() }))
}

/// Lay blocks that follow each other as ONE flow (`lay`), the last to its end.
#[cfg(test)]
pub(crate) fn layout_flow(blocks: &[&Block], width: i32, sheet: &Sheet, gs: &mut GlyphSource,
    media: Option<&crate::inlinecache::InlineCache>) -> Vec<LaidBlock> {
    let mut edge = Edge::default();
    let mut parts = Vec::with_capacity(blocks.len());
    for (i, b) in blocks.iter().enumerate() {
        let next = blocks[i + 1..].iter().filter(|_| b.failed().is_none());
        let lead = Lead::of(b, Lead::rows_behind(next.map(|n| (*n, n.failed()))), sheet, gs, media);
        let (laid, to) = lay(b, width, sheet, gs, media, &edge, &lead, b.failed(), View::ALL, None);
        parts.push(laid);
        edge = to;
    }
    parts
}

/// Lay one block of a flow: `from` is what the block before it left, `lead`
/// what comes behind it, `badge` the exit that stands under its last row.
/// Between the last item of one block and the first of the next stands what
/// would stand there inside a block (a margin, a paragraph's nothing), and an
/// island, a frame or a table goes on across the edge, without its padding
/// there. So a row that leaves the live screen for the history keeps its place.
/// The block is laid in its own coordinates; the next begins where it ends.
///
/// `view` says which rows of it stay; the height and what it leaves to the next
/// block are the same for each. `row` is a source row (`LaidLine`'s item and
/// row) whose place is wanted, and which stays whole wherever it is; of a whole
/// `pre` (row MAX) the place alone.
#[allow(clippy::too_many_arguments)]
pub fn lay<'a>(b: &'a Block, width: i32, sheet: &'a Sheet, gs: &mut GlyphSource,
    media: Option<&'a crate::inlinecache::InlineCache>, from: &Edge, lead: &'a Lead, badge: Option<i64>,
    view: View, row: Option<(usize, usize)>) -> (LaidBlock, Edge) {
    lay_again(b, width, sheet, gs, media, from, lead, badge, None, view, row)
}

/// `lay`, for a block that has been laid: `was` says how many items it had, and
/// what it left behind it. A table that was its last item keeps the columns it
/// had then, though a wider row has landed in it since.
#[allow(clippy::too_many_arguments)]
pub fn lay_again<'a>(b: &'a Block, width: i32, sheet: &'a Sheet, gs: &mut GlyphSource,
    media: Option<&'a crate::inlinecache::InlineCache>, from: &Edge, lead: &'a Lead, badge: Option<i64>,
    was: Option<(usize, &Edge)>, view: View, row: Option<(usize, usize)>) -> (LaidBlock, Edge) {
    if b.items.is_empty() && b.badges.is_empty() && badge.is_none() && (from.open.is_none() || *lead != Lead::default()) {
        return (LaidBlock::default(), from.clone());
    }
    // The glyph source follows the sheet in force here, at the entry the
    // owners and every test share (r2 A-F2: forty Instrument painter tests
    // ran unkerned against a sheet that said `kerning`); the memo is
    // size-free, so the switch costs a compare.
    gs.set_kerning(sheet.kerning);
    let mut lb = LineBuilder::new(sheet, width.max(2 * sheet.pad_x + sheet.ipx(MIN_CONTENT_W)), view, row);
    lb.y_q = from.frac;
    let fractional = sheet.flow == Flow::Fractional;
    let mut shapes = Shapes::of(b, fractional, from, lead, media).peekable();
    let raw_margin = sheet.ipx(sheet.rhythm.raw);
    // CSS margin collapsing: the gap before an element is the larger of the
    // previous element's bottom margin and its own top; the first element's
    // top margin is dropped (the first-child reset) unless it is the herald,
    // whose own top margin is the sanctioned override (COMPOSITION 3).
    let mut prev_bottom: Option<i32> = from.bottom;
    // The previous item's role: under Instrument two consecutive prose
    // lines are one paragraph (no gap between them), and a prompt line runs
    // straight into what follows it.
    let mut prev_role: Option<Role> = from.role;
    // A run of raw lines is ONE island: its chrome rects span the run. The
    // island's top, in the flow's 1/64 px.
    let mut island_top: Option<i32> = (from.open == Some(Open::Island)).then_some(from.frac);
    // An island's box: its ground and, when it has one, its leading rule --
    // the terminal view for raw output, the code block for a `pre` (7.3 /
    // 7.6 under Instrument; the one `.hal-out` island under legacy). The
    // code block keeps the measure cap; the terminal view runs the width.
    // At a block's edge (`ends` false) it gets its ground so far and no padding.
    let close_island = |lb: &mut LineBuilder<'_>, top_q: i32, pre: bool, ends: bool| {
        if ends {
            lb.advance(if pre { sheet.pre_pad_y } else { sheet.raw_pad_y });
        }
        let top = ypx(top_q);
        let h = (lb.y() - top).max(0) as u32;
        if h > 0 {
            let (ground, rule, rule_w, cap) = if pre {
                (sheet.ground_pre, sheet.rule_pre, sheet.pre_rule_w, sheet.measure_cap)
            } else {
                (sheet.ground_raw, sheet.rule_raw, sheet.raw_rule_w, NO_CAP)
            };
            lb.rect(RectSpec {
                hairline: false,
                x: sheet.pad_x,
                y: top,
                w: (lb.right_with(cap) - sheet.pad_x).max(0) as u32,
                h,
                color: ground,
            });
            if rule_w > 0 {
                lb.rect(RectSpec {
                    hairline: false,
                    x: sheet.pad_x,
                    y: top,
                    w: rule_w as u32,
                    h,
                    color: rule,
                });
            }
        }
    };
    // An aside's frame (HALCYON-VISUAL 8.4): its bottom padding, then a
    // hairline on each of its four sides in the `rule` ink, and no ground. It
    // caps at the measure, as a `pre` does. A side that lies at a block's edge
    // (`begins`, `ends`) is not drawn: the frame goes on in the next block.
    let close_aside = |lb: &mut LineBuilder<'_>, top_q: i32, begins: bool, ends: bool| {
        if ends {
            lb.advance(sheet.pre_pad_y + sheet.hairline);
        }
        let top = ypx(top_q);
        let h = (lb.y() - top).max(0);
        let w = (lb.right_with(sheet.measure_cap) - sheet.pad_x).max(0);
        let t = sheet.hairline.min(h).min(w);
        for (x, y, rw, rh) in [
            (sheet.pad_x, top, w, if begins { t } else { 0 }),
            (sheet.pad_x, top + h - t, w, if ends { t } else { 0 }),
            (sheet.pad_x, top, t, h),
            (sheet.pad_x + w - t, top, t, h),
        ] {
            if rh == 0 {
                continue;
            }
            lb.rect(RectSpec {
                hairline: true,
                x,
                y,
                w: rw as u32,
                h: rh as u32,
                color: sheet.rule,
            });
        }
    };
    let (pre_top_margin, pre_bottom_margin) = Role::Pre.margins(sheet);
    // The open aside frame, and a `pre` island kept open for the next part of
    // its block: the episode, and the top in the flow's 1/64 px (of an aside
    // also whether it begins there).
    let mut aside_open: Option<(u32, i32, bool)> = match from.open {
        Some(Open::Aside(e)) => Some((e, from.frac, false)),
        _ => None,
    };
    let mut pre_open: Option<(u32, i32)> = match from.open {
        Some(Open::Pre(e)) => Some((e, from.frac)),
        _ => None,
    };
    let mut badges = b.badges.iter().peekable();
    // The columns of the last table laid, and what the last item was.
    let mut table: Option<Rc<Columns>> = None;
    let mut last: Option<Role> = None;
    // What is open ends here, or goes on in the next block (`$on`): the lower
    // margin and the role that then stand behind the block's last item.
    macro_rules! close {
        ($on:expr) => {{
            let on: &Lead = $on;
            let mut behind = (prev_bottom, prev_role);
            if let Some((e, t, begins)) = aside_open.take() {
                let goes_on = on.frame == Some(Framed::Aside(e));
                close_aside(&mut lb, t, begins, !goes_on);
                if goes_on {
                    aside_open = Some((e, lb.y_q, false));
                } else {
                    behind = (Some(pre_bottom_margin), Some(Role::Pre));
                }
            }
            if let Some((e, t)) = pre_open.take() {
                let goes_on = on.frame == Some(Framed::Pre(e));
                close_island(&mut lb, t, true, !goes_on);
                if goes_on {
                    pre_open = Some((e, lb.y_q));
                }
            }
            if let Some(t) = island_top.take() {
                close_island(&mut lb, t, false, !on.raw);
                if on.raw {
                    island_top = Some(lb.y_q);
                } else {
                    behind.0 = Some(raw_margin);
                }
            }
            behind
        }};
    }
    // The exit badge: only a FAILED command earns ink (section 4's exit badge;
    // success is silence). It ends what was open, and the next command stands
    // apart from it.
    macro_rules! exit_badge {
        ($code:expr) => {
            let _ = close!(&Lead::default());
            lb.src = (usize::MAX, usize::MAX);
            lb.start_item(NO_CAP);
            lay_exit_badge(&mut lb, $code, sheet, gs);
            prev_bottom = Some(sheet.block_gap);
            prev_role = None;
        };
    }
    for (item_idx, item) in b.items.iter().enumerate() {
        while let Some(&(_, code)) = badges.next_if(|&&(at, _)| at == item_idx) {
            exit_badge!(code);
        }
        let Some((framed, role)) = shapes.next() else { break };
        let after = shapes.peek().copied();
        last = Some(role);
        lb.src = (item_idx, usize::MAX);
        if let Some((e, t, begins)) = aside_open {
            if framed != Some(Framed::Aside(e)) {
                aside_open = None;
                close_aside(&mut lb, t, begins, true);
                prev_bottom = Some(pre_bottom_margin);
                prev_role = Some(Role::Pre);
            }
        }
        if let Some((e, t)) = pre_open {
            if framed != Some(Framed::Pre(e)) {
                pre_open = None;
                close_island(&mut lb, t, true, true);
            }
        }
        // An empty line between two parts of a `pre`: an empty row of it.
        if let (Some(Framed::Pre(_)), Item::Line(_), Some(_)) = (framed, item, pre_open) {
            lb.start_item(sheet.measure_cap);
            lb.line_class = LineClass::Raw;
            lb.line_pre = true;
            lb.x0 = sheet.pad_x + sheet.pre_rule_w + sheet.pre_pad_x;
            lb.pen_x = lb.x0;
            lb.pen_q = 0;
            lb.break_line(gs);
            lb.line_pre = false;
            continue;
        }
        let raster = media.filter(|_| role == Role::Image).and_then(|m| m.resolve(b, item));
        let role = match role {
            Role::Deck(first, _) => Role::Deck(first, !after.map_or(lead.deck, |(_, r)| matches!(r, Role::Deck(..)))),
            role => role,
        };
        let (top, bottom) = role.margins(sheet);
        // Consecutive raw lines share one island: no margin between them; nor
        // is there one before the next part of a `pre` its island waits for.
        let joins_island = (role == Role::Raw && island_top.is_some())
            || matches!((framed, pre_open), (Some(Framed::Pre(e)), Some((o, _))) if e == o);
        if !joins_island {
            if let Some(t) = island_top.take() {
                close_island(&mut lb, t, false, true);
                prev_bottom = Some(raw_margin);
            }
            // Entering an aside opens its frame: the margins of a `pre`, then
            // the hairline and the padding; its first line starts fresh.
            if let (Some(Framed::Aside(e)), None) = (framed, aside_open) {
                let gap = match prev_bottom {
                    None => 0,
                    Some(_) if fractional && prev_role == Some(Role::Prompt) => {
                        sheet.ipx(sheet.rhythm.prompt_bottom)
                    }
                    Some(pb) => pb.max(pre_top_margin),
                };
                lb.advance(gap);
                aside_open = Some((e, lb.y_q, true));
                lb.advance(sheet.hairline + sheet.pre_pad_y);
                prev_bottom = None;
                prev_role = None;
            }
            if fractional && role == Role::Empty {
                // 7.5: the empty document line is a zero-height paragraph
                // break whose margins collapse THROUGH -- it advances
                // nothing and folds its margins into the pending bottom, so
                // two blank lines open one paragraph gap, never two. It
                // still lays a (zero-height) line, so the item keeps its
                // source address for selection.
                prev_bottom = Some(match prev_bottom {
                    None => bottom,
                    Some(pb) => pb.max(top).max(bottom),
                });
                lb.start_item(role.cap(sheet));
                if aside_open.is_some() {
                    lb.x0 = sheet.pad_x + sheet.hairline + sheet.pre_pad_x;
                    lb.pen_x = lb.x0;
                }
                lb.break_line(gs);
                prev_role = Some(role);
                continue;
            }
            let gap = match prev_bottom {
                None => match role {
                    Role::Hdr(_, true) => top,
                    _ => 0,
                },
                Some(pb) => {
                    if fractional && role == Role::Prose && prev_role == Some(Role::Prose) {
                        0
                    } else if fractional && prev_role == Some(Role::Prompt) {
                        sheet.ipx(sheet.rhythm.prompt_bottom)
                    } else {
                        pb.max(top)
                    }
                }
            };
            lb.advance(gap);
        }
        lb.start_item(role.cap(sheet));
        match item {
            Item::Line(_) if raster.is_some() => {
                let (id, r) = raster.unwrap();
                // Inside an aside, inside its frame: the hairline and the
                // padding on each side of the measure it caps at.
                let (left, right) = if aside_open.is_some() {
                    let inset = sheet.hairline + sheet.pre_pad_x;
                    (sheet.pad_x + inset, lb.right_with(sheet.measure_cap) - inset)
                } else {
                    (sheet.pad_x, lb.width - sheet.pad_x)
                };
                lay_inline_image(&mut lb, left, right, Some(id), (r.w, r.h), &r.argb);
            }
            Item::Line(line) => {
                let (mode, class) = match role {
                    Role::Prompt => (SpanMode::Prompt, LineClass::Prompt),
                    Role::Raw => (SpanMode::Raw, LineClass::Raw),
                    _ => (SpanMode::Doc, LineClass::Doc),
                };
                lb.line_class = class;
                if role == Role::Raw {
                    if island_top.is_none() {
                        island_top = Some(lb.y_q);
                        lb.advance(sheet.raw_pad_y);
                    }
                    lb.x0 = sheet.pad_x + sheet.raw_rule_w + sheet.raw_pad_x;
                    lb.pen_x = lb.x0;
                    lb.pen_q = 0;
                    lb.right_inset = sheet.raw_pad_r;
                }
                if aside_open.is_some() {
                    lb.x0 = sheet.pad_x + sheet.hairline + sheet.pre_pad_x;
                    lb.pen_x = lb.x0;
                    lb.pen_q = 0;
                    lb.right_inset = sheet.hairline + sheet.pre_pad_x;
                }
                lb.center = matches!(role, Role::Hdr(_, true) | Role::Deck(..));
                for (s, e, sid) in runs_of(&line.cells) {
                    let st = b.styles[sid as usize];
                    let bg = if st.bg != sheet.ground && st.bg != sheet.theme.terminal.bg {
                        Some(st.bg)
                    } else {
                        None
                    };
                    lb.lay_span(gs, &line.cells[s..e], &st, false, s, bg, mode);
                }
                lb.break_line(gs);
            }
            Item::Table(t) => {
                let had = was.filter(|w| w.0 == item_idx + 1).and_then(|w| w.1.table.clone());
                let columns = had.filter(|c| c.src == t.src).unwrap_or_else(|| {
                    let mut columns = Columns::of(t, b, sheet, gs);
                    if item_idx == 0 && b.badges.first().is_none_or(|&(at, _)| at > 0) {
                        columns.join(from.table.as_deref());
                    }
                    if item_idx + 1 == b.items.len() {
                        columns.join(lead.table.as_deref());
                    }
                    Rc::new(columns)
                });
                lay_table(&mut lb, t, b, &columns, sheet, gs);
                table = Some(columns);
            }
            Item::Rule => {
                lb.rect(RectSpec {
                    hairline: true,
                    x: sheet.pad_x,
                    y: lb.y(),
                    w: (lb.content_right() - sheet.pad_x).max(0) as u32,
                    h: sheet.hairline as u32,
                    color: sheet.rule,
                });
                lb.advance(sheet.hairline);
            }
            Item::Pre(lines) => {
                // PL-1b: the preformatted code-fence island (HALCYON.md
                // 110-113): each line is laid MONO + verbatim (no wrap), inset
                // past the leading gutter; the own ground + the gutter rule
                // are added AFTER the lines (their y-extent is then known);
                // a block's grounds are painted before all else of it, so they
                // sit BEHIND the mono text. Under Instrument it is the code block (7.3:
                // `code_bg`, the 2 px `amber_muted` rule, 15 / 17 inside,
                // the 12 x 1.65 row, capped at the measure).
                let top_q = match pre_open.take() {
                    Some((_, t)) => t,
                    None => {
                        let t = lb.y_q;
                        lb.advance(sheet.pre_pad_y);
                        t
                    }
                };
                lb.line_class = LineClass::Raw;
                lb.line_pre = true;
                lb.right_inset = sheet.pre_pad_r;
                for (li, line) in lines.iter().enumerate() {
                    lb.x0 = sheet.pad_x + sheet.pre_rule_w + sheet.pre_pad_x;
                    lb.pen_x = lb.x0;
                    lb.pen_q = 0;
                    // Each pre line is its own source row: the lines share
                    // the item, and a hit on the pre must name the line.
                    lb.src.1 = li;
                    for (s, e, sid) in runs_of(&line.cells) {
                        let st = b.styles[sid as usize];
                        // A run's own SGR background still shows through; the
                        // block ground is the default carrier otherwise. The
                        // second arm is the TERMINAL default, not a constant:
                        // a cell that never set a background carries the vt
                        // palette's bg, which a theme may set apart from the
                        // sheet's ground (HALCYON-THEME 3.1's `[terminal]`).
                        let bg = if st.bg != sheet.ground && st.bg != sheet.theme.terminal.bg {
                            Some(st.bg)
                        } else {
                            None
                        };
                        lb.lay_span(gs, &line.cells[s..e], &st, false, s, bg, SpanMode::Pre);
                    }
                    lb.break_line(gs);
                }
                lb.line_pre = false;
                lb.right_inset = 0;
                // The next part of this block, past the blank rows a tile
                // split it at, lays in the same island.
                match framed {
                    Some(Framed::Pre(e)) if after.map_or(lead.frame, |a| a.0) == framed => {
                        pre_open = Some((e, top_q));
                    }
                    _ => close_island(&mut lb, top_q, true, true),
                }
            }
            Item::Image { w, h, argb } => {
                let right = lb.width - sheet.pad_x;
                lay_inline_image(&mut lb, sheet.pad_x, right, None, (*w, *h), argb);
            }
        }
        if role != Role::Raw {
            prev_bottom = Some(bottom);
        }
        prev_role = Some(role);
    }
    // The block ends here. What goes on in the next one stays open across the
    // edge; a failed command's badge comes under everything.
    let ended = badge.is_some() || badges.peek().is_some();
    for code in badges.map(|&(_, code)| code).chain(badge) {
        exit_badge!(code);
    }
    (prev_bottom, prev_role) = close!(lead);
    // A table that the edge cuts is one table.
    if let (Some(Item::Table(t)), Some(columns), false) = (b.items.last(), &table, ended) {
        if lead.table.as_ref().is_some_and(|l| l.src == t.src) {
            prev_bottom = None;
            if columns.kv_list(&t.cols) {
                lb.advance(sheet.ipx(TABLE_ROW_GAP));
            }
        }
    }
    if ended {
        last = None;
    }
    let nothing = b.items.is_empty() && !ended;
    let to = Edge {
        frac: lb.y_q - lb.y().saturating_mul(FLOW_SCALE),
        bottom: prev_bottom,
        role: prev_role,
        raw: last == Some(Role::Raw) || (nothing && from.raw),
        deck: match last {
            Some(Role::Hdr(_, true)) => Some(true),
            Some(Role::Deck(..)) => Some(false),
            _ => from.deck.filter(|_| nothing),
        },
        open: match (aside_open, pre_open, island_top) {
            (Some((e, _, _)), _, _) => Some(Open::Aside(e)),
            (_, Some((e, _)), _) => Some(Open::Pre(e)),
            (_, _, Some(_)) => Some(Open::Island),
            _ => None,
        },
        table: match last {
            Some(Role::Table) => table,
            _ => from.table.clone().filter(|_| nothing),
        },
    };
    let (blobs, images, kept) = match view {
        View::Rows(top, end) => {
            let (blobs, images) = resample(&mut lb, (top, end));
            (blobs, images, (top, end))
        }
        View::Text if lb.images.is_empty() => (Vec::new(), Vec::new(), (i32::MIN, i32::MAX)),
        View::Text => (Vec::new(), Vec::new(), (0, 0)),
    };
    let laid = LaidBlock {
        height: lb.y(),
        kept,
        row: lb.row_at.map(|(top, end)| (top, end - top)),
        first: lb.first,
        pictures: lb.pictures,
        lines: lb.lines,
        rects: lb.rects,
        chrome: Chrome::new(sheet, gs),
        blobs,
        images,
    };
    (laid, to)
}

/// The vertical gap between two consecutive blocks of a transcript: a prompt
/// runs straight into its command's output -- one entry, `.hal-prompt`'s own
/// 2px under the prompt line (0 under Instrument: the output follows the
/// prompt at the pitch, 7.5) -- every other boundary is the block gap
/// (`.hal-block` margin-bottom 6; the paragraph margin under Instrument).
pub fn block_gap_between(prev: BlockKind, next: BlockKind, sheet: &Sheet) -> i32 {
    if prev == BlockKind::Prompt && next == BlockKind::Output {
        sheet.ipx(sheet.rhythm.prompt_bottom)
    } else {
        sheet.block_gap
    }
}

#[allow(clippy::too_many_arguments)]
fn lay_table(
    lb: &mut LineBuilder,
    t: &crate::transcript::TableModel,
    b: &Block,
    columns: &Columns,
    sheet: &Sheet,
    gs: &mut GlyphSource,
) {
    let mut col_w = columns.widths.clone();
    let ncols = col_w.len();
    if ncols == 0 {
        return;
    }
    let kv = columns.kv_list(&t.cols);
    // Column x origins (a kv-list spreads its groups over the width).
    let mut col_x = alloc::vec![0i32; ncols];
    let mut x = sheet.pad_x;
    if kv {
        let groups = (ncols / 2) as i32;
        let inner = (lb.width - 2 * sheet.pad_x - (groups - 1) * sheet.kv_col_gap).max(0);
        let group_w = inner / groups;
        for g in 0..groups as usize {
            let gx = sheet.pad_x + g as i32 * (group_w + sheet.kv_col_gap);
            col_x[2 * g] = gx;
            col_w[2 * g] = group_w; // the pair shares the group; the value right-aligns in it
            col_x[2 * g + 1] = gx;
            col_w[2 * g + 1] = group_w;
        }
        x = lb.width - sheet.pad_x + sheet.table_col_gap;
    } else {
        for c in 0..ncols {
            col_x[c] = x;
            x = x.saturating_add(col_w[c].saturating_add(sheet.table_col_gap));
        }
    }
    // Lay rows: one visual line each (table cells are single-line by
    // construction -- the transcript capture maps controls to spaces).
    let nrows = t.rows.len();
    for (ri, row) in t.rows.iter().enumerate() {
        for (ci, cell) in row.iter().enumerate() {
            if ci >= ncols || cell.is_empty() {
                continue;
            }
            let align = t.cols.get(ci).copied().unwrap_or(b'l');
            // A cell wider than its column (a kv-list value past its group)
            // starts at the column, never left of it.
            let x0 = match align {
                b'r' => (col_x[ci] + col_w[ci] - cell_width(cell, b, sheet, gs)).max(col_x[ci]),
                b'c' => (col_x[ci] + (col_w[ci] - cell_width(cell, b, sheet, gs)) / 2).max(col_x[ci]),
                _ => col_x[ci],
            };
            lb.pen_x = x0;
            lb.pen_q = 0;
            // The cell's runs carry their SOURCE columns (the cell's start
            // in the row + the run's offset in the cell), so a laid glyph
            // inverts to the grid cell it came from.
            let cell_start = t.starts.get(ri).and_then(|r| r.get(ci)).copied().unwrap_or(0);
            for (s, e, sid) in runs_of(cell) {
                let mut st = b.styles[sid as usize];
                if t.hdr && ri == 0 {
                    st.attrs |= ATTR_BOLD;
                }
                // NOTE: table spans never wrap (the cell was measured);
                // width is temporarily unbounded for the span.
                let saved_w = lb.width;
                lb.width = i32::MAX / 2;
                lb.lay_span(gs, &cell[s..e], &st, true, cell_start + s, None, SpanMode::Doc);
                lb.width = saved_w;
            }
        }
        lb.src.1 = ri;
        lb.break_line(gs);
        if t.hdr && ri == 0 {
            // The header rule.
            let y = lb.y();
            lb.rect(RectSpec {
                hairline: true,
                x: sheet.pad_x,
                y,
                w: (x - sheet.table_col_gap - sheet.pad_x).max(0) as u32,
                h: sheet.hairline as u32,
                color: sheet.rule,
            });
            lb.advance(sheet.ipx(TABLE_HDR_GAP));
        } else if kv && ri + 1 < nrows {
            lb.advance(sheet.ipx(TABLE_ROW_GAP));
        }
    }
}

fn lay_exit_badge(lb: &mut LineBuilder, code: i64, sheet: &Sheet, gs: &mut GlyphSource) {
    let mut text = alloc::string::String::new();
    text.push_str("exit ");
    // Tiny itoa (i64, no_std).
    let mut buf = [0u8; 20];
    // The magnitude is taken UNSIGNED: `-code` panics on i64::MIN (no
    // positive i64), and `code` is an untrusted `mark k=exit` frame value.
    let neg = code < 0;
    let mut n = code.unsigned_abs();
    let mut i = buf.len();
    loop {
        i -= 1;
        buf[i] = b'0' + (n % 10) as u8;
        n /= 10;
        if n == 0 {
            break;
        }
    }
    if neg {
        i -= 1;
        buf[i] = b'-';
    }
    for &b in &buf[i..] {
        text.push(b as char);
    }
    let px = sheet.body_px * 0.9;
    let w = run_width(gs, sheet.face_body, px, text.chars());
    lb.pen_x = (lb.content_right() - w).max(sheet.pad_x);
    lb.pen_q = 0;
    let st = Style {
        fg: sheet.err,
        bg: sheet.ground,
        attrs: 0,
        em: 0,
        obj: 0,
        hdr: 0,
    };
    let cells: Vec<TCell> = text.chars().map(|ch| TCell { ch, style: 0, rest: false }).collect();
    // A synthetic span: bypass the block style table (the badge is layout
    // furniture, not content -- selection never addresses it).
    let saved = lb.width;
    lb.width = i32::MAX / 2;
    let mut seg_start_x = lb.pen_x;
    let mut seg = Seg {
        x: seg_start_x,
        x_end: seg_start_x,
        color: st.fg,
        bg: None,
        face: sheet.face_body,
        px,
        at: lb.glyphs.len() as u32,
        len: 0,
        src_col: 0,
        obj: 0,
        chrome: CHROME_NONE,
    };
    lb.note_metrics(sheet.face_body, px, 0);
    // The badge runs its own pen (it bypasses the block builder), so it
    // carries its own quarter-pixel remainder too -- and the kern of each
    // pair folded into the preceding step, exactly as `run_width` measured
    // the width it was right-aligned on (r2 A-F4: a kerned measure and an
    // unkerned lay put the badge a pixel past `content_right`).
    let mut q = 0i32;
    let mut prev: Option<char> = None;
    for c in cells.iter() {
        if let Some(aq) = gs.advance_fx(sheet.face_body, px, c.ch) {
            if let Some(p) = prev {
                let k = gs.kern(sheet.face_body, px, p, c.ch);
                if k != 0 {
                    let carried = q + k;
                    let whole = carried.div_euclid(GlyphSource::PEN_SCALE);
                    if let Some(last) = lb.glyphs.last_mut() {
                        last.advance += whole;
                    }
                    seg_start_x += whole;
                    q = carried.rem_euclid(GlyphSource::PEN_SCALE);
                }
            }
            prev = Some(c.ch);
            let total = q + aq;
            let whole = total.div_euclid(GlyphSource::PEN_SCALE);
            lb.glyphs.push(LaidGlyph { ch: c.ch, advance: whole, phase: crate::raster::phase_of(q), after: 0 });
            seg.len += 1;
            seg_start_x += whole;
            q = total.rem_euclid(GlyphSource::PEN_SCALE);
        }
    }
    seg.x_end = seg_start_x;
    lb.push_seg(seg);
    lb.width = saved;
    lb.break_line(gs);
}

/// The OPEN block's un-frozen tail line (the prompt under the cursor) as a
/// block of its own. Cells reference the open block's style table, so both
/// come in. It is the prompt under the cursor (the console flow), so it takes
/// the prompt class -- never the raw mono of an un-annotated foreign block.
pub fn pending_block(cells: &[TCell], styles: &[Style]) -> Block {
    Block::passing(
        BlockKind::Prompt,
        alloc::vec![Item::Line(crate::transcript::Line::plain(cells.to_vec()))],
        styles.to_vec(),
        Vec::new(),
        styles.iter().any(|s| s.annotated()),
    )
}

/// The cursor's pixel position on a laid single-item block: the x of
/// column `col` (or the end of the content when col is past it) plus the
/// line's y/h. The block's one item is its only source of columns.
pub fn cursor_pos(laid: &LaidBlock, col: usize, sheet: &Sheet) -> (i32, i32, i32) {
    for line in laid.lines.iter() {
        if let Some(x) = line.x_of(col) {
            return (x, line.y, line.h);
        }
    }
    if let Some(last) = laid.lines.last() {
        let x = last.segs.last().map(|s| s.x_end).unwrap_or(sheet.pad_x);
        return (x, last.y, last.h);
    }
    (sheet.pad_x, 0, sheet.ipx(FALLBACK_LINE_H))
}

/// PL-4: the pixel position of column `col` within ONE logical line of a
/// multi-line laid block. `cursor_pos` counts a GLOBAL column across the whole
/// block, which is wrong for the live grid, whose block holds many logical
/// lines; this scopes to the LaidLines of source (`item`, `row`) (a logical
/// line's wrapped pieces share both; `row` is `usize::MAX` for a plain line
/// and matches any row then, a table row's / pre line's index otherwise).
/// `col` is the column within that logical line. One right of the tile is at its edge, and one past the
/// item's content at the end of its last laid line. Returns (x, line.y, line.h); a line box of the sheet's
/// fallback height when the item laid nothing.
pub fn caret_in_block(
    laid: &LaidBlock,
    item: usize,
    row: usize,
    col: usize,
    sheet: &Sheet,
) -> (i32, i32, i32) {
    // A zero-height line (the Instrument paragraph break, 7.5) still
    // carries a caret of the body's pitch: the cursor resting on a blank
    // row IS a line, as a caret in an empty block is in the browser.
    let box_h = |h: i32| {
        if h > 0 {
            h
        } else {
            round_px(sheet.body_px * sheet.lh_body)
        }
    };
    let mut end: Option<(i32, i32, i32)> = None;
    for line in laid.lines.iter() {
        if line.src_item != item || (row != usize::MAX && line.src_row != row) {
            continue;
        }
        if let Some(x) = line.x_of(col) {
            return (x, line.y, box_h(line.h));
        }
        // A blank line's caret sits at the text inset, as `cursor_pos`'s
        // does (r2 B-F6: it sat at the tile's left edge).
        let x = line.segs.last().map(|s| s.x_end).unwrap_or(sheet.pad_x);
        end = Some((x, line.y, box_h(line.h)));
    }
    end.unwrap_or((0, 0, sheet.ipx(FALLBACK_LINE_H)))
}

/// The visual span (block-relative y, height) of one source row -- a Line
/// item, one row of a table, one line of a pre -- across its (possibly
/// wrapped) laid lines, or of the picture it is shown as. `row == usize::MAX` names the whole item (a Line's
/// only row, every line of a pre). None when the row laid nothing.
#[cfg(test)]
pub(crate) fn laid_line_for(laid: &LaidBlock, item: usize, row: usize) -> Option<(i32, i32)> {
    let lines = laid.lines.iter().map(|l| (l.src_item, l.src_row, l.y, l.h));
    let pictures = laid.pictures.iter().map(|p| (p.item, p.row, p.y, p.h));
    let mut y0: Option<i32> = None;
    let mut y1 = 0;
    for (i, r, y, h) in lines.chain(pictures) {
        if i == item && (row == usize::MAX || r == row) {
            y0 = y0.or(Some(y));
            y1 = y + h;
        }
    }
    y0.map(|y| (y, y1 - y))
}

/// Paint a laid block at (0, y0): background rects first,
/// then glyph runs (paint order is the op order). The glyph ids are
/// resolved HERE, for the glyphs this call paints (rasterized + packed on
/// first use): the laid block carries codepoints and advances only, so the
/// atlas working set is the painted set and an eviction between frames
/// invalidates nothing laid. A glyph the atlas refuses (the page cap) or
/// cannot serve paints blank with its laid advance kept -- the line's
/// geometry never moves with the atlas.
pub fn paint_block(to: &mut Canvas<'_>, laid: &LaidBlock, y0: i32, gs: &mut GlyphSource) {
    paint_ground(to, laid, y0, gs);
    paint_over(to, laid, y0, gs);
}

/// The same, into a display list.
#[cfg(test)]
pub(crate) fn render_block(cart: &mut Cartoon, laid: &LaidBlock, y0: i32, gs: &mut GlyphSource) {
    paint_block(&mut Canvas::list(cart), laid, y0, gs)
}

fn paint_rects(to: &mut Canvas<'_>, rects: impl Iterator<Item = RectSpec>, y0: i32, gs: &GlyphSource) {
    for r in rects {
        to.flow(&gs.packer.store);
        to.cart.ops.push(Op::Rect { x: r.x, y: y0 + r.y, w: r.w, h: r.h, color: r.color });
    }
}

/// The grounds of a laid block's islands, with their gutter rules.
fn paint_ground(to: &mut Canvas<'_>, laid: &LaidBlock, y0: i32, gs: &GlyphSource) {
    paint_rects(to, laid.grounds(), y0, gs);
}

/// The rest of a laid block: what its runs wear, its hairlines, its text and its
/// images, which leave the canvas with it.
fn paint_over(to: &mut Canvas<'_>, laid: &LaidBlock, y0: i32, gs: &mut GlyphSource) {
    paint_rects(to, laid.worn(), y0, gs);
    let mut refs: Vec<GlyphRef> = Vec::new();
    for line in laid.lines.iter() {
        for seg in line.segs.iter() {
            if seg.is_empty() {
                continue;
            }
            to.flow(&gs.packer.store);
            // `baseline` is block-absolute (line.y + ascent).
            let pen = (seg.x, y0 + line.baseline);
            paint_glyphs(to, gs, (seg.face, seg.px), line.glyphs_of(seg), pen, seg.color, &mut refs);
        }
    }
    if laid.images.is_empty() {
        return;
    }
    // I-47 inline media: each of the block's rasters enters the cartoon's
    // per-frame blob table once (execute reads cart.blobs), and every
    // placement of it is an Op::Image naming it.
    let ids: Vec<u32> = laid
        .blobs
        .iter()
        .map(|b| to.cart.add_blob(b.clone()))
        .collect();
    for img in laid.images.iter() {
        let (w, h) = laid.image_size(img);
        to.cart.ops.push(Op::Image {
            blob_id: ids[img.blob],
            x: img.x,
            y: y0 + img.y,
            w,
            h,
        });
    }
    to.paint(&gs.packer.store);
}

/// A run of glyphs with the first one's pen at `pen`; `refs` is room to work in. When the glyph store is
/// full, the frame as far as it has come is painted and the store begun anew: a frame can show more glyphs
/// than there is memory for at once.
pub(crate) fn paint_glyphs(
    to: &mut Canvas<'_>,
    gs: &mut GlyphSource,
    (face, px): (u8, f32),
    glyphs: &[LaidGlyph],
    (mut x, baseline): (i32, i32),
    color: u32,
    refs: &mut Vec<GlyphRef>,
) {
    refs.clear();
    for g in glyphs {
        let mut got = gs.glyph_at(face, px, g.ch, g.phase);
        if got.is_none() && gs.crowded() && to.paints() {
            if !refs.is_empty() {
                to.cart.push_glyphs(gs.gen(), x, baseline, color, refs);
                x += refs.iter().map(|r| r.advance).sum::<i32>();
                refs.clear();
            }
            to.paint(&gs.packer.store);
            gs.regen();
            got = gs.glyph_at(face, px, g.ch, g.phase);
        }
        refs.push(GlyphRef { glyph: got.map_or(u32::MAX, |r| r.glyph), advance: g.advance });
    }
    to.cart.push_glyphs(gs.gen(), x, baseline, color, refs);
}

/// Frozen-block layout, cached by block id (stable identity; the open block
/// + pending line never cache -- they change every feed). Keyed on the
/// width and the sheet generation ONLY: a laid block holds no atlas id, so
/// an atlas eviction keeps every entry (the paint re-resolves what it
/// draws) -- a whole-history re-lay after an eviction, the shape that once
/// packed every distinct glyph of the transcript in ONE frame, cannot
/// happen. The bound is the LIVE set: the owner evicts the ids the budget
/// dropped (`evict_missing`) every frame, so the map never exceeds the
/// transcript's block cap. It is NOT a size-triggered reset: the console
/// walks every frozen block per frame, so a reset above some count re-laid
/// the whole history on every keystroke once the transcript outgrew it --
/// the atlas F1 shape on the layout axis.
pub struct LayoutCache {
    /// By block: the width, the sheet's generation and `Block::rev` it was laid for.
    map: BTreeMap<u64, ((i32, u32, u32), LaidBlock)>,
    misses: u64,
}

impl LayoutCache {
    pub fn new() -> LayoutCache {
        LayoutCache {
            map: BTreeMap::new(),
            misses: 0,
        }
    }

    pub fn get(&mut self, b: &Block, width: i32, sheet: &Sheet, gs: &mut GlyphSource) -> &LaidBlock {
        let key = (width, sheet.gen, b.rev);
        if self.map.get(&b.id).is_none_or(|e| e.0 != key) {
            self.misses += 1;
            let laid = layout_block(b, width, sheet, gs);
            self.map.insert(b.id, (key, laid));
        }
        &self.map.get(&b.id).unwrap().1
    }

    /// Layouts computed so far (every miss). A repeat walk over a warm
    /// cache at one width + generation adds none.
    pub fn misses(&self) -> u64 {
        self.misses
    }

    pub fn evict_missing(&mut self, live: &dyn Fn(u64) -> bool) {
        self.map.retain(|id, _| live(*id));
    }

    /// Drop everything (a width change: every entry is stale by key).
    pub fn clear(&mut self) {
        self.map.clear();
    }

    pub fn len(&self) -> usize {
        self.map.len()
    }

    pub fn is_empty(&self) -> bool {
        self.map.is_empty()
    }
}

impl Default for LayoutCache {
    fn default() -> Self {
        Self::new()
    }
}

#[cfg(test)]
pub(crate) mod tests {
    use super::*;

    // THE OPERATOR'S QUESTION, made mechanical: "if a theme is made and all
    // colours are changed, some hardcoded Daylight colour won't kick in
    // somewhere". Retint every token the sheet reads and assert NO sheet
    // colour still holds a Daylight value. This is what caught the two
    // literals `daylight_sheet` carried before TH-2 (`sel_bg` and
    // `island_rule`, neither of which was a theme token at all), and it
    // fails again the day a new literal is written into `sheet_for`.
    #[test]
    fn a_fully_retinted_theme_leaves_no_daylight_colour_in_the_sheet() {
        // A bijection on the colour space: distinct inputs stay distinct, and
        // no colour maps to itself (c == !c is impossible in 24 bits).
        let flip = |c: u32| 0xFF00_0000 | (!c & 0x00FF_FFFF);
        let base = libhalcyon::theme::builtin();
        let mut t = base;
        t.floor = flip(t.floor);
        t.surface = flip(t.surface);
        t.header = flip(t.header);
        t.raised = flip(t.raised);
        t.border = flip(t.border);
        t.blank = flip(t.blank);
        t.selection = flip(t.selection);
        t.island_rule = flip(t.island_rule);
        t.fg = flip(t.fg);
        t.fg_dim = flip(t.fg_dim);
        t.fg_muted = flip(t.fg_muted);
        t.fg_subtle = flip(t.fg_subtle);
        t.ember = flip(t.ember);
        t.syntax.slate = flip(t.syntax.slate);
        t.syntax.fen = flip(t.syntax.fen);
        t.cinnabar.key = flip(t.cinnabar.key);

        let daylight: &[u32] = &[
            base.floor,
            base.surface,
            base.header,
            base.raised,
            base.border,
            base.blank,
            base.selection,
            base.island_rule,
            base.fg,
            base.fg_dim,
            base.fg_muted,
            base.fg_subtle,
            base.ember,
            base.syntax.slate,
            base.syntax.fen,
            base.cinnabar.key,
        ];
        // The retint must not accidentally land on ANOTHER Daylight colour,
        // or a survivor could pass by coincidence. Checked, not assumed.
        for c in [
            t.surface,
            t.fg,
            t.fg_dim,
            t.ember,
            t.syntax.slate,
            t.cinnabar.key,
            t.syntax.fen,
            t.border,
            t.selection,
            t.header,
            t.island_rule,
        ] {
            assert!(!daylight.contains(&c), "the retint collided with Daylight");
        }

        let s = sheet_for(&libhalcyon::instrument::Bundle::from_legacy(Profile::Legacy, t), 100, TEST_DISPLAY_W);
        for (name, c) in [
            ("ground", s.ground),
            ("ink", s.ink),
            ("dim", s.dim),
            ("accent", s.accent),
            ("obj", s.obj),
            ("err", s.err),
            ("ok", s.ok),
            ("rule", s.rule),
            ("sel_bg", s.sel_bg),
            ("island_ground", s.island_ground),
            ("island_rule", s.island_rule),
        ] {
            assert!(
                !daylight.contains(&c),
                "sheet.{name} is still a Daylight colour ({c:#010x}) -- it did \
                 not come from the theme"
            );
        }
        // And the sheet followed the theme, rather than merely differing from
        // Daylight: the positive control.
        assert_eq!(s.ground, t.surface);
        assert_eq!(s.sel_bg, t.selection);
        assert_eq!(s.island_rule, t.island_rule);
        assert_eq!(s.theme.surface, t.surface, "the sheet carries the theme");
    }

    /// What two blocks that follow each other are made of: `Pre` and `Row` are
    /// one line of a fence and one row of a list, which their neighbours join.
    #[derive(Clone, Copy, PartialEq, Debug)]
    enum Atom {
        Raw(&'static str),
        Doc(&'static str),
        Hdr(&'static str),
        Title(&'static str),
        Deck(&'static str),
        Prompt,
        Aside(&'static str),
        Pre(&'static str),
        Row(&'static str, &'static str),
        Rule,
        Picture,
        /// The caption of a picture that is kept, dim as a deck.
        Shown,
    }

    fn block_of(atoms: &[Atom]) -> Block {
        use crate::transcript::{Line, TableModel};
        let cells = |s: &str, style: u16| s.chars().map(|ch| TCell { ch, style, rest: false }).collect::<Vec<_>>();
        let plain = Style { fg: 0x111111, bg: daylight_sheet(100).ground, attrs: 0, em: 0, obj: 0, hdr: 0 };
        let line = |s: &str, style: u16, class: LineClass| Item::Line(Line { cells: cells(s, style), class, episode: 0 });
        let mut items: Vec<Item> = Vec::new();
        for a in atoms {
            match (*a, items.last_mut()) {
                (Atom::Pre(s), Some(Item::Pre(lines))) => lines.push(Line::framed(cells(s, 0), 7)),
                (Atom::Pre(s), _) => items.push(Item::Pre(alloc::vec![Line::framed(cells(s, 0), 7)])),
                (Atom::Row(k, v), Some(Item::Table(t))) => {
                    t.rows.push(alloc::vec![cells(k, 0), cells(v, 0)]);
                    t.starts.push(alloc::vec![0, 9]);
                }
                (Atom::Row(k, v), _) => items.push(Item::Table(TableModel {
                    cols: b"lr".to_vec(),
                    hdr: false,
                    rows: alloc::vec![alloc::vec![cells(k, 0), cells(v, 0)]],
                    starts: alloc::vec![alloc::vec![0, 9]],
                    src: 5,
                })),
                (Atom::Raw(s), _) => items.push(line(s, 0, LineClass::Raw)),
                (Atom::Doc(s), _) => items.push(line(s, 0, LineClass::Doc)),
                (Atom::Hdr(s), _) => items.push(line(s, 1, LineClass::Doc)),
                (Atom::Title(s), _) => items.push(line(s, 2, LineClass::Doc)),
                (Atom::Deck(s), _) => items.push(line(s, 3, LineClass::Doc)),
                (Atom::Prompt, _) => items.push(line("$ ls", 0, LineClass::Prompt)),
                (Atom::Aside(s), _) => items.push(Item::Line(Line::framed(cells(s, 0), 8))),
                (Atom::Rule, _) => items.push(Item::Rule),
                (Atom::Shown, _) => items.push(line("a caption", 4, LineClass::Inherit)),
                (Atom::Picture, _) => items.push(Item::Image { w: 2, h: 9, argb: alloc::vec![0xFF00FF00; 18] }),
            }
        }
        let title = crate::transcript::HDR_TITLE | 1;
        let styles = alloc::vec![plain, Style { hdr: 2, ..plain }, Style { hdr: title, ..plain }, Style { em: EM_DIM, ..plain }, Style { em: EM_DIM, obj: 1, ..plain }];
        let shown = crate::transcript::Obj { ty: "inline-image".into(), refv: alloc::format!("{:032x}", 1).into() };
        Block::passing(BlockKind::Output, items, styles, alloc::vec![shown], false)
    }

    fn both_profiles(scales: &[u16]) -> Vec<Sheet> {
        let inst = libhalcyon::instrument::Bundle::builtin(Profile::Instrument);
        scales.iter().flat_map(|&pct| [daylight_sheet(pct), sheet_for(&inst, pct, TEST_DISPLAY_W)]).collect()
    }

    /// The colours that the rectangles put on each row of pixels.
    fn grounds(parts: &[LaidBlock]) -> Vec<Vec<(i32, u32, u32)>> {
        let mut out = Vec::new();
        for p in parts {
            for y in 0..p.height {
                let mut row: Vec<_> =
                    p.rects.iter().filter(|r| y >= r.y && y < r.y + r.h as i32).map(|r| (r.x, r.w, r.color)).collect();
                row.sort_unstable();
                out.push(row);
            }
        }
        out
    }

    /// Where the lines and the pictures of a flow's blocks stand, and how tall
    /// the flow is.
    fn places(parts: &[LaidBlock]) -> (Vec<(i32, i32, i32)>, i32) {
        let mut at = 0;
        let mut out = Vec::new();
        for p in parts {
            out.extend(p.lines.iter().map(|l| (at + l.y, l.h, at + l.baseline)));
            out.extend(p.images.iter().map(|i| (at + i.y, p.image_size(i).1 as i32, -1)));
            at += p.height;
        }
        out.sort_unstable();
        (out, at)
    }

    /// Flows with every kind of item, its boxes and its breaks; in the last one
    /// rows of more than one line where it is narrow.
    fn flows() -> [&'static [Atom]; 10] {
        use Atom::*;
        const LONG: &str = "a row that takes more lines than one";
        [
            &[Raw("a"), Raw(""), Raw("b"), Prompt, Raw("c"), Raw("d"), Prompt],
            &[Hdr("head"), Doc("one"), Doc("two"), Doc(""), Doc("three"), Raw("raw"), Raw("raw"), Doc("four")],
            &[Doc("x"), Pre("p1"), Pre("p2"), Raw(""), Pre("p3"), Doc("y"), Pre("p4")],
            &[Raw("r"), Aside("a1"), Aside("a2"), Raw(""), Aside("a3"), Prompt],
            &[Doc("x"), Row("name", "value"), Row("other", "7"), Row("third", "8"), Doc("y"), Rule, Doc("z")],
            &[Raw("r"), Picture, Raw("s"), Raw("t"), Picture, Doc("u")],
            &[Title("book"), Deck("a deck"), Deck("and more"), Doc("one"), Deck("no deck"), Title("next"), Raw("r")],
            &[Title("book"), Deck("a deck"), Shown, Deck("no deck"), Title("next"), Shown, Doc("one")],
            &[Raw("r"), Shown, Raw(""), Raw("s"), Shown, Prompt, Shown, Aside("a1"), Shown, Aside("a2")],
            &[Raw(LONG), Doc(LONG), Pre(LONG), Row(LONG, "1"), Row("b", LONG), Aside(LONG)],
        ]
    }

    #[test]
    fn the_blocks_of_a_flow_are_laid_as_one_would_be() {
        use Atom::*;
        let flows = flows();
        let mut gs = GlyphSource::new_vendored(512);
        let mut media = crate::inlinecache::InlineCache::new(1 << 16);
        assert!(media.insert(1, 30, 20, alloc::vec![0xFF33_6699; 600]).is_some());
        for sheet in both_profiles(&[100, 150, 175]) {
            for (n, atoms) in flows.iter().enumerate() {
                let whole = [layout_block_media(&block_of(atoms), 640, &sheet, &mut gs, Some(&media))];
                let want = (places(&whole), grounds(&whole));
                let pictures = atoms.iter().filter(|a| matches!(a, Picture | Shown)).count();
                assert_eq!(whole[0].images.len(), pictures, "premise: they are shown");
                // Three blocks, any of which may be empty.
                for (i, j) in (0..=atoms.len()).flat_map(|j| (0..=j).map(move |i| (i, j))) {
                    let blocks = [block_of(&atoms[..i]), block_of(&atoms[i..j]), block_of(&atoms[j..])];
                    let parts = layout_flow(&[&blocks[0], &blocks[1], &blocks[2]], 640, &sheet, &mut gs, Some(&media));
                    assert_eq!(places(&parts), want.0, "flow {n} cut at {i} and {j}: the lines");
                    assert_eq!(grounds(&parts), want.1, "flow {n} cut at {i} and {j}: the grounds");
                    for (p, b) in parts.iter().zip(&blocks) {
                        assert!(p.lines.iter().all(|l| l.src_item < b.items.len()), "each block's own addresses");
                    }
                }
            }
        }
    }

    /// The heights of a tile's history are laid with nothing kept and its frame
    /// with what shows. A part of a flow is as high in any view, and leaves the
    /// same to the next, and of its lines the view has those of the whole part.
    #[test]
    fn a_view_of_a_part_is_the_whole_part_cut_to_it() {
        let mut gs = GlyphSource::new_vendored(512);
        let mut media = crate::inlinecache::InlineCache::new(1 << 16);
        assert!(media.insert(1, 30, 20, alloc::vec![0xFF33_6699; 600]).is_some());
        let (mut some, mut edges, mut tall, mut boxes) = (0, 0, 0, 0);
        for sheet in both_profiles(&[100, 175]) {
            for (n, atoms) in flows().iter().enumerate() {
                for (i, j) in (0..=atoms.len()).flat_map(|j| (0..=j).map(move |i| (i, j))) {
                    let mut blocks = [block_of(&atoms[..i]), block_of(&atoms[i..j]), block_of(&atoms[j..])];
                    blocks[1].exit = (i % 2 == 1).then_some(7);
                    let mut from = Edge::default();
                    for (k, b) in blocks.iter().enumerate() {
                        let next = blocks[k + 1..].iter().filter(|_| b.failed().is_none());
                        let lead = Lead::of(b, Lead::rows_behind(next.map(|n| (n, n.failed()))), &sheet, &mut gs, Some(&media));
                        let mut part = |view, row| lay(b, 200, &sheet, &mut gs, Some(&media), &from, &lead, b.failed(), view, row);
                        let (full, to) = part(View::ALL, None);
                        let at = alloc::format!("flow {n} cut at {i} and {j}, part {k}");
                        let h = full.height;
                        let views = (-20..h + 20).step_by(33).flat_map(|y| [View::Rows(y, y + 1), View::Rows(y, y + 60)]);
                        for view in views.chain([View::NONE, View::Text]) {
                            let (v, left) = part(view, None);
                            assert_eq!((v.height, &left), (h, &to), "{at}, {view:?}");
                            let (top, end) = match view {
                                View::Rows(top, end) => (top, end),
                                View::Text => (0, h),
                            };
                            let (got, want) = (seen(&v, top, end, 0), seen(&full, top, end, 0));
                            assert_eq!(got.0, want.0, "{at}, {view:?}");
                            assert!(view == View::Text || got.1 == want.1, "{at}, {view:?}");
                            some += usize::from(v.lines.len() < full.lines.len() && !v.lines.is_empty());
                        }
                        for item in 0..b.items.len() {
                            for row in 0..=b.items[item].flat_rows() {
                                let v = part(View::NONE, Some((item, row))).0;
                                assert_eq!(v.row, laid_line_for(&full, item, row), "{at}, item {item}, row {row}: its place");
                            }
                            tall += usize::from(full.lines.iter().filter(|l| (l.src_item, l.src_row) == (item, usize::MAX)).count() > 1);
                            let (v, left) = part(View::NONE, Some((item, usize::MAX)));
                            assert_eq!(v.row, laid_line_for(&full, item, usize::MAX), "{at}, item {item}: its place");
                            assert_eq!((v.height, &left), (h, &to), "{at}, item {item}");
                            assert_eq!(v.row.is_none(), b.items[item].flat_rows() == 0, "{at}, item {item}: a row has its place");
                        }
                        // The same part where it begins at another part of a pixel.
                        for frac in [-32, -1, 17, 31] {
                            let there = Edge { frac, ..from.clone() };
                            let (v, left) = lay(b, 200, &sheet, &mut gs, Some(&media), &there, &lead, b.failed(), View::NONE, None);
                            assert_eq!(moved(&there, &from, h, &to), Some((v.height, left)), "{at}, from {frac}");
                        }
                        boxes += usize::from(from.open.is_some() && to.open.is_some());
                        edges += usize::from(k > 0 && from != Edge::default());
                        from = to;
                    }
                }
            }
        }
        assert!(some > 1000 && edges > 1000 && tall > 100, "premise: {some} views were cut, {edges} parts go on, {tall} rows of many lines");
        assert!(boxes > 20, "premise: a box goes through {boxes} parts");
    }

    /// The caps of a block may cut a table. What comes behind the cut keeps to
    /// the columns above it, a header's rows to a headed table's.
    #[test]
    fn a_table_that_is_cut_hands_its_columns_down() {
        use Atom::*;
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in both_profiles(&[100]) {
            for headed in [false, true] {
                let part = |rows: &[Atom], id: u64, headed: bool| {
                    let mut b = Block { id, ..block_of(rows) };
                    if let Some(Item::Table(t)) = Rc::make_mut(&mut b.items).last_mut() {
                        t.cols = Vec::from(if headed { &b"lr"[..] } else { &b"ll"[..] });
                        t.hdr = headed;
                    }
                    b
                };
                let a = part(&[Row("a wide name", "1"), Row("b", "wide too")], 1, headed);
                let mut b = part(&[Row("c", "2"), Row("d", "3")], 2, false);
                if let Some(Item::Table(t)) = Rc::make_mut(&mut b.items).last_mut() {
                    t.cols = Vec::from(if headed { &b"lr"[..] } else { &b"ll"[..] });
                }
                let whole = part(&[Row("a wide name", "1"), Row("b", "wide too"), Row("c", "2"), Row("d", "3")], 3, headed);
                let ends = |parts: &[LaidBlock]| -> Vec<Vec<(i32, i32)>> {
                    parts.iter().flat_map(|p| &p.lines).map(|l| l.segs.iter().map(|s| (s.x, s.x_end)).collect()).collect()
                };
                let parts = layout_flow(&[&a, &b], 640, &sheet, &mut gs, None);
                assert_eq!(ends(&parts), ends(&[layout_block(&whole, 640, &sheet, &mut gs)]), "headed {headed}");
            }
        }
    }

    /// A failed command's badge stands behind its last row on the live screen
    /// (`badges`) as it does in the history (`exit`), whatever was open there.
    #[test]
    fn a_badge_on_the_screen_stands_as_one_in_the_history() {
        use Atom::*;
        let flows: [&[Atom]; 4] = [
            &[Raw("a"), Raw("b"), Prompt, Raw("c")],
            &[Doc("x"), Pre("p1"), Prompt, Aside("a1"), Doc("y")],
            &[Hdr("head"), Doc("one"), Doc(""), Doc("two"), Raw("r"), Raw("")],
            &[Row("name", "value"), Prompt, Raw(""), Rule],
        ];
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in both_profiles(&[100, 175]) {
            for (n, atoms) in flows.iter().enumerate() {
                for (i, j) in (0..=atoms.len()).flat_map(|j| (0..=j).map(move |i| (i, j))) {
                    let mut blocks = [block_of(&atoms[..i]), block_of(&atoms[i..j]), block_of(&atoms[j..])];
                    blocks[0].exit = Some(7);
                    blocks[1].exit = Some(130);
                    let parts = layout_flow(&[&blocks[0], &blocks[1], &blocks[2]], 640, &sheet, &mut gs, None);
                    let one = Block { badges: alloc::vec![(i, 7), (j, 130)], ..block_of(atoms) };
                    let one = [layout_block(&one, 640, &sheet, &mut gs)];
                    assert_eq!(places(&parts), places(&one), "flow {n}, badges at {i} and {j}: the lines");
                    assert_eq!(grounds(&parts), grounds(&one), "flow {n}, badges at {i} and {j}: the grounds");
                    assert_eq!(one[0].lines.iter().filter(|l| l.src_item == usize::MAX).count(), 2);
                }
            }
        }
    }

    #[test]
    fn a_failed_commands_badge_ends_the_flow() {
        // The badge is the first block's last line: what was open ends above
        // it, and the next command stands apart from it.
        let mut gs = GlyphSource::new_vendored(512);
        for sheet in both_profiles(&[100]) {
            let (mut a, b) = (block_of(&[Atom::Raw("a")]), block_of(&[Atom::Raw("b")]));
            a.exit = Some(3);
            let parts = layout_flow(&[&a, &b], 640, &sheet, &mut gs, None);
            let alone = |b: &Block, gs: &mut GlyphSource| layout_block(b, 640, &sheet, gs).height;
            assert_eq!(parts[0].height, alone(&a, &mut gs));
            let apart = sheet.block_gap.max(sheet.ipx(sheet.rhythm.raw));
            assert_eq!(parts[1].height, apart + alone(&b, &mut gs));
        }
    }

    // The built-in is the scripture's Daylight -- the loader's floor, so a
    // change here re-themes every installation with no theme file.
    #[test]
    fn the_builtin_is_daylight() {
        let b = libhalcyon::theme::builtin();
        assert_eq!(b.surface, 0xFFF2EBE0);
        assert_eq!(b.fg, 0xFF1A120A);
        assert_eq!(b.ember, 0xFFE07840);
    }
    use crate::transcript::{
        Transcript, DEFAULT_MAX_BLOCKS, DEFAULT_MAX_COST, DEFAULT_MAX_LINES_PER_BLOCK, HDR_TITLE,
    };
    use alloc::string::String;
    use alloc::vec::Vec;
    use beacon::wire::{self, Op as BOp};

    fn daylight() -> vt::Palette {
        libhalcyon::theme::daylight_palette()
    }

    fn gs() -> GlyphSource {
        GlyphSource::new_vendored(512)
    }

    // I-47 inline media (slice 1, the render path): an Item::Image lays out
    // (contain-fit + resample), render_block emits Op::Image into the
    // cartoon's blob table, and execute blits it. Reflow: a narrower width
    // rescales the source. A baked raster proves pixels-in-the-transcript
    // deterministically -- no channel/decoder yet.
    #[test]
    fn inline_image_lays_renders_and_reflows() {
        let (nw, nh) = (100u32, 50u32);
        let mut argb: Vec<u32> =
            (0..nw * nh).map(|i| 0xFF00_0000 | (i & 0x00FF_FFFF)).collect();
        argb[0] = 0xFF11_2233;
        let mk = || {
            let image = Item::Image { w: nw, h: nh, argb: argb.clone() };
            Block::passing(BlockKind::Output, alloc::vec![image], Vec::new(), Vec::new(), true)
        };
        let sheet = daylight_sheet(100);
        let mut g = gs();

        // Wide: avail >> native, so contain-fit keeps native size (no upscale).
        let wide = mk();
        let laid = layout_block(&wide, 600, &sheet, &mut g);
        assert_eq!(laid.images.len(), 1, "the image laid as one item");
        assert_eq!(
            laid.image_size(&laid.images[0]),
            (nw, nh),
            "wide enough: native size, no upscale"
        );
        assert!(laid.height >= nh as i32, "the block reserved the image height");

        // render_block emits an Op::Image into the cartoon's blob table.
        let mut cart = Cartoon::new();
        render_block(&mut cart, &laid, 0, &mut g);
        assert_eq!(cart.blobs.blobs.len(), 1, "one blob in cart.blobs");
        let (bid, ix, iy, iw, ih) = cart
            .ops
            .iter()
            .find_map(|op| match op {
                Op::Image { blob_id, x, y, w, h } => Some((*blob_id, *x, *y, *w, *h)),
                _ => None,
            })
            .expect("an Op::Image was emitted");
        assert_eq!((iw, ih), (nw, nh));
        assert_eq!(bid as usize, 0);
        assert_eq!((ix, iy), (laid.images[0].x, laid.images[0].y));

        // execute blits it: the image's top-left pixel is the source color.
        let pw = 600usize;
        let ph = (laid.height + 4) as usize;
        let mut px = alloc::vec![0xDEAD_BEEFu32; pw * ph];
        cartoon::execute(&cart, &g.packer.store, &cart.blobs, &mut px, pw, None);
        let idx = (iy as usize) * pw + ix as usize;
        assert_eq!(px[idx], 0xFF11_2233, "the image's top-left pixel painted");

        // Reflow: a narrow width rescales the source (contain-fit to width).
        let narrow = mk();
        let laid_n = layout_block(&narrow, 80, &sheet, &mut g);
        assert_eq!(laid_n.images.len(), 1);
        assert!(
            (1..nw).contains(&laid_n.image_size(&laid_n.images[0]).0),
            "a narrower pane scaled the image down (reflow)"
        );

        // Width-fit, no height cap (the operator's ruling 2026-09-09): a TALL
        // image that fits the content width keeps its native height -- the
        // transcript scrolls. Under the old IMAGE_MAX_H=320 this was capped.
        let tall_argb: Vec<u32> = alloc::vec![0xFF44_5566u32; 100 * 500];
        let tall = Item::Image { w: 100, h: 500, argb: tall_argb };
        let tall = Block::passing(BlockKind::Output, alloc::vec![tall], Vec::new(), Vec::new(), true);
        let laid_t = layout_block(&tall, 600, &sheet, &mut g);
        assert_eq!(
            laid_t.image_size(&laid_t.images[0]),
            (100, 500),
            "a tall image that fits the width keeps native height (no height cap)"
        );
    }

    fn body_h(_g: &GlyphSource, sheet: &Sheet) -> i32 {
        round_px(sheet.body_px * LH_BODY)
    }

    // HALCYON-TYPE 4.3, the two things the sub-pixel pen must be: LIVE
    // (a pen that lands on whole pixels every time is an inert feature
    // that every test would still pass), and HONEST -- what layout
    // measured is what the executor paints. The second is the one that
    // matters: the executor accumulates the laid whole steps from the
    // segment's x, so if those steps did not reproduce the laid `xs`,
    // every hit-test and every right edge would drift from the ink.
    #[test]
    fn the_sub_pixel_pen_is_live_and_measures_what_it_paints() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        // An ANNOTATED zone: that is what makes the lines Doc rather than
        // Raw, and Doc is what lays in the proportional faces. A raw
        // output zone is mono, whose cells are whole by construction and
        // would have made this witness vacuously green -- which is exactly
        // what it did on the first run.
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"A Lisp Machine's presentations on a ");
        wire::open(&mut buf, BOp::Em, &[("class", "strong")]);
        buf.extend_from_slice(b"Plan 9");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b" shell -- a thing thought gone, brought back.\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let b = t.frozen_blocks().front().expect("the frozen output block");
        let laid = layout_block(b, 600, &sheet, &mut g);

        let mut phases = [0usize; 4];
        let mut laid_total = 0i32;
        let mut n = 0usize;
        for line in laid.lines.iter() {
            for seg in line.segs.iter() {
                // The executor's arithmetic, replayed exactly.
                let mut pen = seg.x;
                for (col, gl) in line.cols_of(seg).zip(line.glyphs_of(seg)) {
                    assert_eq!(Some(pen), line.x_of(col), "column {col}: executor pen != laid x");
                    assert!(gl.phase < 4, "phase {} out of range", gl.phase);
                    phases[gl.phase as usize] += 1;
                    pen += gl.advance;
                    laid_total += gl.advance;
                    n += 1;
                }
                assert_eq!(pen, seg.x_end, "the run ends where the segment says");
            }
        }
        assert!(n > 40, "laid {n} glyphs");
        assert!(
            phases[0] < n,
            "every glyph landed on phase 0 -- the sub-pixel pen is inert"
        );
        assert!(
            phases.iter().filter(|&&c| c > 0).count() >= 3,
            "only {:?} of the four phases used",
            phases
        );

        // Honest about width: the sub-pixel pen tracks the font's exact
        // total at least as closely as the old whole-pixel pen, which
        // re-rounded at EVERY glyph and drifted by up to half a pixel each
        // time. Same text, three measures.
        let mut exact = 0.0f32;
        let mut integer_pen = 0i32;
        for line in laid.lines.iter() {
            for seg in line.segs.iter() {
                for gl in line.glyphs_of(seg) {
                    exact += g.advance_f(seg.face, seg.px, gl.ch).unwrap_or(0.0);
                    integer_pen += g.advance(seg.face, seg.px, gl.ch).unwrap_or(0);
                }
            }
        }
        let new_err = (laid_total as f32 - exact).abs();
        let old_err = (integer_pen as f32 - exact).abs();
        assert!(
            new_err <= old_err,
            "sub-pixel err {new_err} should not exceed whole-pixel err {old_err} (exact {exact})"
        );
        assert!(new_err <= 1.0, "sub-pixel width within a pixel of exact: {new_err}");
    }

    #[test]
    fn laying_out_packs_nothing_and_painting_packs_only_what_it_paints() {
        // The atlas working set is the PAINTED set: laying a block of 3000
        // distinct codepoints (each a .notdef under its own key -- the shape
        // that grew the store a page per few hundred glyphs) opens no page;
        // painting it does; painting it again inserts nothing new; and an
        // eviction between the two invalidates nothing laid -- the same
        // laid block paints again against the fresh generation.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        let mut s = String::new();
        for cp in 0x4E00u32..0x4E00 + 3000 {
            s.push(char::from_u32(cp).unwrap());
        }
        buf.extend_from_slice(s.as_bytes());
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let b = t.frozen_blocks().front().expect("the frozen output block");
        let laid = layout_block(b, 600, &sheet, &mut g);
        let n: usize = laid.lines.iter().flat_map(|l| l.segs.iter()).map(|s| s.len as usize).sum();
        assert_eq!(n, 3000, "every codepoint laid");
        assert_eq!(g.packer.store.pages.len(), 0, "layout packed nothing");
        assert!(g.packer.store.glyphs.is_empty());
        let mut cart = Cartoon::new();
        render_block(&mut cart, &laid, 0, &mut g);
        let painted = g.packer.store.glyphs.len();
        assert_eq!(painted, 3000, "painting packed every laid glyph once");
        assert!(g.packer.store.pages.len() > 0);
        assert_eq!(cart.runs.len(), 3000, "every laid glyph is a run entry");
        cart.reset();
        render_block(&mut cart, &laid, 0, &mut g);
        assert_eq!(g.packer.store.glyphs.len(), painted, "a second paint inserted nothing");
        // Evict between frames: the laid block is untouched and paints
        // against the new generation (no stale id: every run resolves).
        g.regen();
        assert_eq!((g.packer.store.pages.len(), g.packer.store.glyphs.len()), (1, 0), "but for the first page's memory");
        cart.reset();
        render_block(&mut cart, &laid, 0, &mut g);
        assert_eq!(g.packer.store.glyphs.len(), painted, "re-resolved the visible set only");
        assert!(
            cart.runs.iter().all(|r| (r.glyph as usize) < g.packer.store.glyphs.len()),
            "every run names a glyph of the CURRENT generation"
        );
        assert!(cart.ops.iter().all(|op| !matches!(op, Op::Glyphs { atlas_gen, .. } if *atlas_gen != g.gen())));
        // The in-frame cap on the real paint path: tiny pages (64 px) hold
        // a few dozen .notdef boxes each, so the cap (24 pages) bites inside
        // ONE paint of this block -- the store stops exactly at the cap, the
        // refused glyphs paint blank (an id no table has) with their laid
        // advance kept, and the line's geometry is the one laid above.
        let mut small = GlyphSource::new_vendored(64);
        let cap = crate::raster::MAX_ATLAS_PAGES + crate::raster::ATLAS_PAGE_SLACK;
        let mut cart2 = Cartoon::new();
        render_block(&mut cart2, &laid, 0, &mut small);
        assert_eq!(small.packer.store.pages.len(), cap, "the frame stopped at the cap");
        let served = small.packer.store.glyphs.len();
        assert!(served > 0 && served < 3000, "some served ({served}), the rest refused");
        assert_eq!(cart2.runs.len(), 3000, "every laid glyph still advances the pen");
        let blank = cart2.runs.iter().filter(|r| r.glyph == u32::MAX).count();
        assert_eq!(blank, 3000 - served, "a refused glyph is a blank run entry, nothing else");
        let laid_again = layout_block(b, 600, &sheet, &mut small);
        assert_eq!(laid_again.height, laid.height, "the geometry never moved with the atlas");
    }

    #[test]
    fn the_laid_cache_survives_an_atlas_eviction_and_follows_width_and_sheet() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"a line of text\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let mut sheet = daylight_sheet(100);
        let mut g = gs();
        let mut cache = LayoutCache::new();
        let b = t.frozen_blocks().front().expect("frozen");
        let h1 = cache.get(b, 300, &sheet, &mut g).height;
        assert_eq!(cache.len(), 1);
        assert_eq!(g.packer.store.pages.len(), 0, "a cached layout packed nothing");
        g.regen();
        let p = cache.get(b, 300, &sheet, &mut g) as *const LaidBlock;
        assert_eq!(cache.len(), 1, "an eviction is not a miss");
        let p2 = cache.get(b, 300, &sheet, &mut g) as *const LaidBlock;
        assert_eq!(p, p2, "the same entry served");
        assert_eq!(cache.get(b, 300, &sheet, &mut g).height, h1);
        // A width change is a miss (a re-lay), a sheet change too.
        let _ = cache.get(b, 120, &sheet, &mut g);
        assert_eq!(cache.len(), 1, "replaced, not accumulated");
        sheet.gen += 1;
        let _ = cache.get(b, 120, &sheet, &mut g);
        cache.evict_missing(&|_| false);
        assert!(cache.is_empty());
    }

    /// The exit of a command can come behind the output it closes, which has
    /// been painted by then.
    #[test]
    fn a_block_that_changed_since_it_was_laid_is_laid_anew() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"no such file\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let (sheet, mut g, mut cache) = (daylight_sheet(100), gs(), LayoutCache::new());
        let h = cache.get(&t.frozen_blocks()[0], 300, &sheet, &mut g).height;
        let still = t.still();
        let mut buf = Vec::new();
        wire::point(&mut buf, BOp::Mark, &[("k", "exit"), ("code", "1")]);
        t.feed(&buf);
        assert_eq!(t.frozen_blocks()[0].failed(), Some(1), "premise: it lands on the ended block");
        assert!(cache.get(&t.frozen_blocks()[0], 300, &sheet, &mut g).height > h, "its badge shows");
        assert_eq!(cache.get(&still.frozen_blocks()[0], 300, &sheet, &mut g).height, h, "not for who read before");
        assert_eq!(cache.len(), 1);
    }

    #[test]
    fn face_rule_plain_and_obj_are_both_body() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"plain ");
        wire::open(&mut buf, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
        buf.extend_from_slice(b"linked");
        wire::close(&mut buf, BOp::Obj);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let b = &t.frozen_blocks()[0];
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let laid = layout_block(b, 600, &sheet, &mut g);
        let line = &laid.lines[0];
        assert!(line.segs.len() >= 2);
        assert_eq!(
            line.segs[0].face, FACE_BODY,
            "plain output in a Beacon-structured block is proportional body (14.13)"
        );
        assert_eq!(
            line.segs[1].face, FACE_BODY,
            "the obj span is body too -- an object is colour + hit, not a face change"
        );
        assert_eq!(
            line.segs[1].color, sheet.obj,
            "obj at default ink takes the slate object colour"
        );
        assert!(line.segs[1].obj > 0, "the obj hit target rides the seg");
        assert_eq!(line.segs[1].chrome, CHROME_OBJ, "the obj wears the pill");
        // The pill: a ground rect + a hairline stroke around the obj seg.
        let pill = laid
            .under()
            .filter(|r| r.color == sheet.island_ground && r.x == line.segs[1].x - OBJ_PAD)
            .count();
        assert_eq!(pill, 1, "one pill ground under the obj");
        assert!(
            laid.under().filter(|r| r.color == sheet.rule).count() >= 4,
            "the pill's four hairline strokes"
        );
        assert_eq!(line.h, body_h(&g, &sheet), "the prose line box is the 1.5 line-height");
    }

    // HALCYON-INSTRUMENT 7.1 / 7.2 (I-5): the sheet names the faces by
    // ROLE and the profile picks the cut -- the legacy column is exactly
    // the constants the legacy painters used before (byte-identical by
    // construction), the Instrument column the type map's; the chrome's
    // mono sizes are 10 / 11 under Instrument and the island em under
    // legacy, scaled with the sheet.
    #[test]
    fn the_sheet_picks_faces_and_chrome_sizes_by_profile() {
        use libhalcyon::instrument::{Bundle, Profile};
        let l = daylight_sheet(100);
        assert_eq!(
            (l.face_body, l.face_strong, l.face_emph, l.face_hdr),
            (FACE_BODY, FACE_BODY_BOLD, FACE_BODY_ITALIC, FACE_HEADING_ITALIC),
            "legacy: the pre-I-5 constants"
        );
        assert_eq!(
            (l.face_medium, l.face_brand, l.face_mono_text, l.face_mono_italic),
            (FACE_BODY, FACE_BODY, FACE_MONO, FACE_MONO)
        );
        assert_eq!((l.chrome_mono_px, l.clock_px), (l.mono_island_px, l.mono_island_px));
        let i = sheet_for(&Bundle::builtin(Profile::Instrument), 100, TEST_DISPLAY_W);
        assert_eq!(
            (i.face_body, i.face_strong, i.face_emph, i.face_hdr),
            (FACE_SANS, FACE_BODY_BOLD, FACE_HEADING_ITALIC, FACE_SANS_MEDIUM)
        );
        assert_eq!(
            (i.face_medium, i.face_brand, i.face_mono_text, i.face_mono_italic),
            (FACE_SANS_MEDIUM, FACE_SANS_SEMIBOLD, FACE_MONO_TEXT, FACE_MONO_ITALIC)
        );
        assert_eq!((i.chrome_mono_px, i.clock_px), (10.0, 11.0));
        let i2 = sheet_for(&Bundle::builtin(Profile::Instrument), 200, TEST_DISPLAY_W);
        assert_eq!((i2.chrome_mono_px, i2.clock_px), (20.0, 22.0), "scaled with the sheet");
        // The rebuild round-trips the profile (a rescale never drops it).
        let i3 = sheet_for(&i.bundle(), 150, TEST_DISPLAY_W);
        assert_eq!((i3.face_body, i3.chrome_mono_px), (FACE_SANS, 15.0));
    }

    #[test]
    fn genera_headings_and_emph_are_italic_strong_is_bold() {
        // The Genera type discipline (HALCYON.md section 3 + HALCYON-VISUAL 8):
        // headings and emphasis go ITALIC, never bold; bold is reserved for
        // strong (extreme emphasis) + foreign SGR bold on an annotated run.
        // Headings take the DISTINCT Regular-weight italic (FACE_HEADING_ITALIC,
        // operator's baseline=Text / bigger=Regular rule); RANK is size (px_for),
        // not weight. Plain output is the proportional body (14.13).
        let base = Style { fg: 0, bg: 0, attrs: 0, em: 0, obj: 0, hdr: 0 };
        let with = |em: u8, hdr: u8, attrs: u8| Style { em, hdr, attrs, ..base };
        let sheet = daylight_sheet(100);

        assert_eq!(face_for(&with(0, 1, 0), false, &sheet), FACE_HEADING_ITALIC, "hdr 1 is the regular-weight italic, never bold");
        assert_eq!(face_for(&with(0, 3, 0), false, &sheet), FACE_HEADING_ITALIC, "hdr 3 is the regular-weight italic too");
        assert_eq!(face_for(&with(EM_EMPH, 0, 0), false, &sheet), FACE_BODY_ITALIC, "emph is the Text-weight italic");
        assert_eq!(face_for(&with(EM_STRONG, 0, 0), false, &sheet), FACE_BODY_BOLD, "strong is the reserved bold");
        // A plain (un-annotated) cell is the proportional body (14.13's
        // proportional-live model). A foreign SGR bold on it does NOT promote
        // to the reserved bold -- that is em-strong's alone (8.2); the SGR-bold
        // path fires only on an ANNOTATED run (a table cell below).
        assert_eq!(face_for(&with(0, 0, ATTR_BOLD), false, &sheet), FACE_BODY, "plain SGR bold stays body -- foreign bold is not the em-strong bold");
        assert_eq!(face_for(&with(0, 0, ATTR_BOLD), true, &sheet), FACE_BODY_BOLD, "annotated + foreign SGR bold -> the reserved bold");
        assert_eq!(face_for(&with(EM_CODE, 0, 0), false, &sheet), FACE_MONO, "inline code is the only mono case here");
        assert_eq!(face_for(&base, false, &sheet), FACE_BODY, "plain ordinary output is proportional body (14.13)");
        assert_eq!(face_for(&Style { obj: 1, ..base }, false, &sheet), FACE_BODY, "an obj presentation is regular body");
        // px_for still carries heading rank by SIZE (unchanged), so italic
        // headings are not flattened to one size; a title heading keeps its
        // level's size (the flag rides the high bits).
        let sheet = daylight_sheet(100);
        assert!(px_for(&with(0, 1, 0), sheet.body_px, &sheet) > px_for(&with(0, 3, 0), sheet.body_px, &sheet), "hdr 1 > hdr 3 by size");
        assert!(px_for(&with(0, 3, 0), sheet.body_px, &sheet) > px_for(&base, sheet.body_px, &sheet), "any heading > body by size");
        assert_eq!(px_for(&with(0, 1 | HDR_TITLE, 0), sheet.body_px, &sheet), px_for(&with(0, 1, 0), sheet.body_px, &sheet));
    }

    #[test]
    fn mixed_line_uses_body_box_pre_line_uses_mono_box() {
        // A `pre` block's lines are all-mono (the pre flag forces FACE_MONO), so
        // they keep the mono row pitch (the island cell centred in the
        // `.hal-out` line box); a mixed proportional line takes the body box
        // (13.5 + COMPOSITION 4: the island never stretches it).
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Pre, &[]);
        buf.extend_from_slice(b"pure mono line\n");
        wire::close(&mut buf, BOp::Pre);
        wire::open(&mut buf, BOp::Em, &[("class", "strong")]);
        buf.extend_from_slice(b"mixed");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b" line with ");
        wire::open(&mut buf, BOp::Em, &[("class", "code")]);
        buf.extend_from_slice(b"code");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let b = &t.frozen_blocks()[0];
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let (_, cell_h, _) = g.island_cell();
        let laid = layout_block(b, 600, &sheet, &mut g);
        assert_eq!(laid.lines[0].h, PRE_LINE_H.max(cell_h), "the pre line keeps the mono row pitch");
        assert!(laid.lines[0].segs.iter().all(|s| s.face == FACE_MONO));
        assert_eq!(
            laid.lines[0].glyphs[0].advance,
            g.island_cell().0,
            "the pre's mono is the ISLAND cell (advance 6), not the grid"
        );
        assert_eq!(laid.lines[1].h, body_h(&g, &sheet), "the mixed proportional line takes the body box");
        let code = laid.lines[1].segs.iter().find(|s| s.face == FACE_MONO).expect("the code island");
        assert_eq!(code.chrome, CHROME_CODE, "the inline code wears its ground");
        assert_eq!(laid.lines[1].glyphs_of(code)[0].advance, g.island_cell().0);
    }

    #[test]
    fn raw_output_is_a_mono_island_prompt_and_doc_are_proportional() {
        // The sc3 ruling: a program's un-annotated output is terminal content
        // -- the mono island with the `.hal-out` chrome; the shell's prompt
        // zone and any Beacon-structured block stay proportional.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "prompt")]);
        buf.extend_from_slice(b"~ > cat notes\n");
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"col1   col2\nabc    def\n");
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"prose with an ");
        wire::open(&mut buf, BOp::Em, &[("class", "emph")]);
        buf.extend_from_slice(b"emphasis");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let blocks = t.frozen_blocks();
        let prompt = layout_block(&blocks[0], 600, &sheet, &mut g);
        assert_eq!(blocks[0].class(), LineClass::Prompt);
        assert!(prompt.lines[0].segs.iter().all(|s| s.face == FACE_BODY && s.px == sheet.prompt_px), "the prompt is proportional at the prompt size");
        let raw = layout_block(&blocks[1], 600, &sheet, &mut g);
        assert_eq!(blocks[1].class(), LineClass::Raw);
        assert_eq!(raw.lines.len(), 2);
        assert!(raw.lines.iter().all(|l| l.segs.iter().all(|s| s.face == FACE_MONO)), "raw output is mono");
        assert_eq!(raw.lines[0].segs[0].color, sheet.dim, "raw ink is the dim step");
        let (iw, _, _) = g.island_cell();
        assert_eq!(raw.lines[0].glyphs[0].advance, iw, "the island cell, not the grid");
        assert_eq!(raw.lines[0].segs[0].x, sheet.pad_x + ISLAND_RULE_W + ISLAND_PAD_X, "inset past the gutter");
        // ONE island: a ground rect + a gutter spanning both lines.
        let ground: Vec<&RectSpec> = raw.rects.iter().filter(|r| r.color == sheet.island_ground).collect();
        assert_eq!(ground.len(), 1, "one ground for the run of raw lines");
        assert_eq!(ground[0].h as i32, raw.lines[1].y + raw.lines[1].h + ISLAND_PAD_Y - ground[0].y);
        assert!(raw.rects.iter().any(|r| r.color == sheet.island_rule && r.w == ISLAND_RULE_W as u32), "the gutter rule");
        let doc = layout_block(&blocks[2], 600, &sheet, &mut g);
        assert_eq!(blocks[2].class(), LineClass::Doc);
        assert!(doc.lines[0].segs.iter().all(|s| s.face != FACE_MONO), "a block with any annotation is a document: proportional");
        assert_eq!(doc.lines[0].segs[0].px, sheet.body_px);
    }

    #[test]
    fn raw_lines_wrap_at_the_character_like_a_terminal() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"abcdefghijklmnopqrstuvwxyz0123456789abcdefghijklmnopqrstuvwxyz\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let (iw, _, _) = g.island_cell();
        // 62 cells at advance 6 = 372 px of text; a 240-px tile must wrap it.
        let laid = layout_block(&t.frozen_blocks()[0], 240, &sheet, &mut g);
        assert!(laid.lines.len() >= 2, "wrapped: {} lines", laid.lines.len());
        let total: usize = laid.lines.iter().flat_map(|l| l.segs.iter()).map(|s| s.len as usize).sum();
        assert_eq!(total, 62, "no character lost");
        for l in laid.lines.iter() {
            for s in l.segs.iter() {
                assert!(s.x_end <= 240 - sheet.pad_x, "stays inside the width");
                assert_eq!(l.glyphs_of(s)[0].advance, iw);
            }
        }
    }

    #[test]
    fn vertical_rhythm_collapses_margins() {
        // COMPOSITION 3 under CSS collapsing: hdr2 (top 8) after prose (bottom
        // 2) opens 8; prose after a heading opens 2 (the heading's bottom);
        // prose after prose opens 2 (2 and 2 collapse); the first element
        // opens 0; a rule opens 8 either side.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Hdr, &[("level", "2")]);
        buf.extend_from_slice(b"Section");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\nfirst para\nsecond para\n");
        wire::point(&mut buf, BOp::Rule, &[]);
        buf.extend_from_slice(b"after the rule\n");
        wire::open(&mut buf, BOp::Hdr, &[("level", "3")]);
        buf.extend_from_slice(b"Sub");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 600, &sheet, &mut g);
        let ls = &laid.lines;
        assert_eq!(ls[0].y, 0, "the first element opens with no top margin");
        let hdr2_h = round_px(14.5 * LH_HDR);
        assert_eq!(ls[0].h, hdr2_h, "hdr 2 line box is 14.5 x 1.25");
        assert_eq!(ls[1].y, ls[0].y + ls[0].h + HDR_BOTTOM, "prose sits 2 under its heading");
        assert_eq!(ls[2].y, ls[1].y + ls[1].h + PROSE_MARGIN, "prose after prose: 2 (collapsed)");
        // The rule: 8 after the para, the 1px line, 8 before the next para.
        let rule = laid.rects.iter().find(|r| r.color == sheet.rule && r.h == 1 && r.x == sheet.pad_x).expect("the rule");
        assert_eq!(rule.y, ls[2].y + ls[2].h + RULE_MARGIN);
        assert_eq!(ls[3].y, rule.y + 1 + RULE_MARGIN);
        assert_eq!(ls[4].y, ls[3].y + ls[3].h + HDR_TOP[2], "hdr 3 opens 6 (> the para's 2)");
        assert_eq!(laid.height, ls[4].y + ls[4].h, "the last bottom margin is dropped");
    }

    #[test]
    fn herald_title_and_deck_are_centred_and_tightened() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Hdr, &[("level", "1"), ("class", "title")]);
        buf.extend_from_slice(b"Halcyon Terminal");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Em, &[("class", "dim")]);
        buf.extend_from_slice(b"Booted on aarch64");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Em, &[("class", "dim")]);
        buf.extend_from_slice(b"4 cpus");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\nGetting started\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let w = 600;
        let laid = layout_block(&t.frozen_blocks()[0], w, &sheet, &mut g);
        let ls = &laid.lines;
        // The title overrides the first-child reset with its own top margin.
        assert_eq!(ls[0].y, HDR_TOP[0], "the herald keeps its 10px top");
        // Centred: symmetric slack around the content.
        let centred = |l: &LaidLine| {
            let x0 = l.segs.first().unwrap().x;
            let x1 = l.segs.last().unwrap().x_end;
            let slack_l = x0 - sheet.pad_x;
            let slack_r = (w - sheet.pad_x) - x1;
            (slack_l - slack_r).abs() <= 1 && slack_l > 20
        };
        assert!(centred(&ls[0]), "the title is centred");
        assert!(centred(&ls[1]) && centred(&ls[2]), "the deck lines are centred");
        assert!(!centred(&ls[3]), "the prose after the deck is left-aligned");
        assert_eq!(ls[3].segs[0].x, sheet.pad_x);
        // Tightened: 4 under the title (collapsed with its 2), 0 between the
        // pair, 8 after it.
        assert_eq!(ls[1].y, ls[0].y + ls[0].h + DECK_TOP);
        assert_eq!(ls[2].y, ls[1].y + ls[1].h);
        assert_eq!(ls[3].y, ls[2].y + ls[2].h + DECK_BOTTOM);
        assert_eq!(ls[1].segs[0].color, sheet.dim, "the deck is dim");
        // The hit map moved with the glyphs.
        assert_eq!(ls[0].x_of(ls[0].segs[0].src_col as usize), Some(ls[0].segs[0].x));
    }

    #[test]
    fn kv_list_spreads_its_groups_over_the_width() {
        // `table cols=lrlr` without a header is the two-column list: two
        // name/value groups sharing the width, values right-aligned at each
        // group's right edge, 3px between rows, 4/6 around.
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"intro\n");
        wire::open(&mut buf, BOp::Table, &[("cols", "lrlr"), ("hdr", "0")]);
        for (a, bb, c, d) in [("kernel", "1", "utopia", "22"), ("loom", "333", "halcyon", "4")] {
            wire::open(&mut buf, BOp::Row, &[]);
            for cell in [a, bb, c, d] {
                wire::open(&mut buf, BOp::Cell, &[]);
                buf.extend_from_slice(cell.as_bytes());
                wire::close(&mut buf, BOp::Cell);
            }
            wire::close(&mut buf, BOp::Row);
            buf.extend_from_slice(b"\n");
        }
        wire::close(&mut buf, BOp::Table);
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let w = 640;
        let laid = layout_block(&t.frozen_blocks()[0], w, &sheet, &mut g);
        let ls = &laid.lines;
        assert_eq!(ls.len(), 3);
        let groups = 2;
        let group_w = (w - 2 * sheet.pad_x - (groups - 1) * sheet.kv_col_gap) / groups;
        for row in [&ls[1], &ls[2]] {
            assert_eq!(row.segs.len(), 4);
            assert_eq!(row.segs[0].x, sheet.pad_x, "name at the group's left");
            assert_eq!(row.segs[1].x_end, sheet.pad_x + group_w, "value right-aligned at the group's right");
            assert_eq!(row.segs[2].x, sheet.pad_x + group_w + sheet.kv_col_gap, "second group past the gap");
            assert_eq!(row.segs[3].x_end, w - sheet.pad_x, "last value at the right inset");
        }
        assert_eq!(ls[1].y, ls[0].y + ls[0].h + TABLE_TOP, "4 above the list (> prose's 2)");
        assert_eq!(ls[2].y, ls[1].y + ls[1].h + TABLE_ROW_GAP, "3 between rows");
        assert_eq!(laid.height, ls[2].y + ls[2].h, "no trailing margin");
    }

    #[test]
    fn wrap_reflows_deterministically() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Em, &[("class", "emph")]);
        buf.extend_from_slice(
            b"the quick brown fox jumps over the lazy dog and keeps going yet further\n",
        );
        wire::close(&mut buf, BOp::Em);
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let b = &t.frozen_blocks()[0];
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let wide = layout_block(b, 600, &sheet, &mut g);
        let narrow = layout_block(b, 220, &sheet, &mut g);
        let narrow2 = layout_block(b, 220, &sheet, &mut g);
        assert!(narrow.lines.len() > wide.lines.len(), "narrow wraps more");
        assert_eq!(
            narrow.lines.len(),
            narrow2.lines.len(),
            "same width, same shape"
        );
        assert_eq!(narrow.height, narrow2.height);
        // Every glyph stays inside the width.
        for l in narrow.lines.iter() {
            for s in l.segs.iter() {
                assert!(s.x_end <= 220, "seg spills: {}", s.x_end);
            }
        }
        // No content lost: total glyph count matches.
        let count = |lb: &LaidBlock| {
            lb.lines
                .iter()
                .flat_map(|l| l.segs.iter())
                .map(|s| s.len as usize)
                .sum::<usize>()
        };
        assert_eq!(count(&wide), count(&narrow), "reflow loses nothing");
    }

    #[test]
    fn table_aligns_and_rules() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Table, &[("cols", "lr"), ("hdr", "1")]);
        for (a, bb) in [("NAME", "SIZE"), ("x", "12345"), ("longer", "7")] {
            wire::open(&mut buf, BOp::Row, &[]);
            wire::open(&mut buf, BOp::Cell, &[]);
            buf.extend_from_slice(a.as_bytes());
            wire::close(&mut buf, BOp::Cell);
            wire::open(&mut buf, BOp::Cell, &[]);
            buf.extend_from_slice(bb.as_bytes());
            wire::close(&mut buf, BOp::Cell);
            wire::close(&mut buf, BOp::Row);
            buf.extend_from_slice(b"\n");
        }
        wire::close(&mut buf, BOp::Table);
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let b = &t.frozen_blocks()[0];
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let laid = layout_block(b, 600, &sheet, &mut g);
        assert_eq!(laid.lines.len(), 3, "three table rows lay as three lines");
        // The right-aligned column: row ends align.
        let end = |l: &LaidLine| l.segs.last().map(|s| s.x_end).unwrap_or(0);
        let e1 = end(&laid.lines[1]);
        let e2 = end(&laid.lines[2]);
        assert_eq!(e1, e2, "r-aligned column shares the right edge");
        assert!(!laid.rects.is_empty(), "the header rule painted");
        // A headed table is the compact table, never the spread list.
        assert!(e1 < 600 - sheet.pad_x, "compact: the value column hugs its content");
    }

    #[test]
    fn exit_badge_only_on_failure() {
        let sheet = daylight_sheet(100);
        let mut g = gs();
        for (code, expect_badge) in [(0i64, false), (7, true)] {
            let mut t = Transcript::new(daylight());
            let mut buf = Vec::new();
            wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
            buf.extend_from_slice(b"did things\n");
            let code_s = if code == 0 { "0" } else { "7" };
            wire::point(&mut buf, BOp::Mark, &[("k", "exit"), ("code", code_s)]);
            wire::close(&mut buf, BOp::Zone);
            t.feed(&buf);
            let laid = layout_block(&t.frozen_blocks()[0], 400, &sheet, &mut g);
            let has_err_seg = laid
                .lines
                .iter()
                .flat_map(|l| l.segs.iter())
                .any(|s| s.color == sheet.err);
            assert_eq!(has_err_seg, expect_badge, "exit {}", code);
        }
    }

    #[test]
    fn exit_badge_i64_min_does_not_panic() {
        // `mark k=exit code=<i64::MIN>` is an untrusted frame; the badge's
        // magnitude must come from unsigned_abs, not `-code` (which panics on
        // i64::MIN under overflow-checks -> the console dies) (F2).
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"did things\n");
        wire::point(
            &mut buf,
            BOp::Mark,
            &[("k", "exit"), ("code", "-9223372036854775808")],
        );
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        // Must not panic; the failure badge renders (nonzero exit).
        let laid = layout_block(&t.frozen_blocks()[0], 400, &sheet, &mut g);
        let has_err_seg = laid
            .lines
            .iter()
            .flat_map(|l| l.segs.iter())
            .any(|s| s.color == sheet.err);
        assert!(
            has_err_seg,
            "the i64::MIN exit still renders a failure badge"
        );
    }

    #[test]
    fn end_to_end_pixels_and_reflow() {
        let mut t = Transcript::with_caps(
            daylight(),
            DEFAULT_MAX_BLOCKS,
            DEFAULT_MAX_COST,
            DEFAULT_MAX_LINES_PER_BLOCK,
        );
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "prompt")]);
        buf.extend_from_slice(b"$ ls\n");
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Obj, &[("type", "path"), ("ref", "/version")]);
        buf.extend_from_slice(b"version");
        wire::close(&mut buf, BOp::Obj);
        buf.extend_from_slice(b"\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let sheet = daylight_sheet(100);
        let mut g = gs();
        let mut cart = Cartoon::new();
        cart.ops.push(Op::Clear {
            color: sheet.ground,
        });
        let mut y = 4;
        for b in t.frozen_blocks().iter() {
            let laid = layout_block(b, 300, &sheet, &mut g);
            render_block(&mut cart, &laid, y, &mut g);
            y += laid.height + sheet.block_gap;
        }
        let w = 300usize;
        let h = (y + 4) as usize;
        let mut px = alloc::vec![0u32; w * h];
        cartoon::execute(
            &cart,
            &g.packer.store,
            &cartoon::BlobStore::new(),
            &mut px,
            w,
            None,
        );
        let ink = px.iter().filter(|&&p| p != sheet.ground).count();
        assert!(ink > 100, "the session inked {} px", ink);
    }

    // HALCYON-SCALE 6/7: the sheet at 100 is the logical table exactly
    // (nothing at 1.0 moves), and at 200 it is the operator's worked table
    // (COMPOSITION 6) -- every size through the one round-half-up.
    #[test]
    fn the_sheet_at_100_is_the_logical_table_and_at_200_the_operators() {
        let s = daylight_sheet(100);
        assert_eq!(s.scale, 100);
        assert!(s.metrics == libhalcyon::theme::METRICS);
        assert_eq!((s.hairline, s.mark_w), (1, 2));
        assert_eq!((s.body_px, s.prompt_px), (11.5, 11.5), "the prompt at the base size (the operator, 2026-09-08)");
        assert_eq!(s.hdr_px, [17.5, 14.5, 12.5]);
        assert_eq!((s.mono_island_px, s.mono_grid_px), (crate::raster::MONO_ISLAND_PX, crate::raster::MONO_GRID_PX));
        assert_eq!((s.pad_x, s.block_gap, s.table_col_gap, s.kv_col_gap), (12, 6, 16, 28));
        assert_eq!((s.ipx(16), s.ipx(3), s.px(10.5)), (16, 3, 10.5), "the identity");
        let d = daylight_sheet(200);
        assert_eq!(d.scale, 200);
        assert_eq!((d.metrics.header_h, d.metrics.status_h, d.metrics.tag_pad_x), (40, 40, 12));
        assert_eq!((d.hairline, d.mark_w), (2, 4));
        assert_eq!((d.body_px, d.prompt_px), (23.0, 23.0), "prose 23 at 2.0 (COMPOSITION 6); the prompt with it");
        assert_eq!(d.hdr_px, [35.0, 29.0, 25.0], "35 / 29 / 25 at 2.0");
        assert_eq!((d.mono_island_px, d.mono_grid_px), (24.0, 24.0), "twice the 12 advance: one mono size, the grid at the island's");
        assert_eq!((d.pad_x, d.block_gap, d.table_col_gap, d.kv_col_gap), (24, 12, 32, 56));
        let m = daylight_sheet(150);
        assert_eq!((m.body_px, m.hdr_px[0], m.hairline, m.metrics.header_h), (17.25, 26.25, 2, 30));
        assert_eq!((m.mono_island_px, m.mono_grid_px), (18.0, 18.0), "advance 9, both");
        assert_eq!(m.ipx(5), 8, "7.5 rounds up");
        assert_eq!(m.ipx(3), 5, "4.5 rounds up");
        let q = daylight_sheet(125);
        assert_eq!(q.ipx(1), 1, "1.25 rounds down; the hairline floor holds");
        assert_eq!(q.hairline, 1);
        assert_eq!(q.mark_w, 3, "2.5 rounds up");
    }

    // A block laid at 200% is the 100% block scaled: the line boxes are the
    // scaled sizes' line-heights, the margins double, the island's inset
    // and cell are the 200% bake's, the rules are 2 px hairlines -- and the
    // same source lays to the same glyph count either way.
    #[test]
    fn a_warm_layout_cache_lays_nothing_on_a_repeat_walk() {
        // The scale round's F1: a size-triggered reset (`> 512` entries)
        // re-laid the WHOLE transcript every frame once it held more blocks
        // than the threshold -- the console walks every frozen block per
        // frame, so a long session paid O(history) per keystroke (measured
        // by the prosecutor: 600 blocks, misses per pass [600, 600, 600]).
        // The bound is the live set, never a reset.
        let mut t = Transcript::with_caps(daylight(), 1000, usize::MAX, 8);
        let mut buf = Vec::new();
        for i in 0..600 {
            wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
            buf.extend_from_slice(alloc::format!("line {}\n", i).as_bytes());
            wire::close(&mut buf, BOp::Zone);
        }
        t.feed(&buf);
        let blocks = t.frozen_blocks();
        assert_eq!(blocks.len(), 600);
        let mut g = gs();
        let s = daylight_sheet(100);
        let mut cache = LayoutCache::new();
        let mut misses = Vec::new();
        for _ in 0..3 {
            let before = cache.misses();
            for b in blocks.iter() {
                let _ = cache.get(b, 600, &s, &mut g);
            }
            misses.push(cache.misses() - before);
        }
        assert_eq!(misses, alloc::vec![600, 0, 0], "a warm cache lays nothing on a repeat walk");
        assert_eq!(cache.len(), 600, "one entry per live block, none reset away");
    }

    #[test]
    fn a_block_laid_at_200_is_the_operators_table_in_pixels() {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Hdr, &[("level", "1")]);
        buf.extend_from_slice(b"Title");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\nprose line\n");
        wire::point(&mut buf, BOp::Rule, &[]);
        buf.extend_from_slice(b"after\n");
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"raw terminal bytes\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        let blocks = t.frozen_blocks();
        let mut g1 = gs();
        let s1 = daylight_sheet(100);
        let a = layout_block(&blocks[0], 600, &s1, &mut g1);
        let mut g2 = gs();
        g2.set_scale(200);
        let s2 = daylight_sheet(200);
        let b = layout_block(&blocks[0], 1200, &s2, &mut g2);
        assert_eq!(a.lines.len(), b.lines.len(), "the same lines either way");
        assert_eq!(a.lines[0].h, round_px(17.5 * LH_HDR), "hdr 1 at 1.0: 22");
        assert_eq!(b.lines[0].h, round_px(35.0 * LH_HDR), "hdr 1 at 2.0: 44");
        assert_eq!(b.lines[1].h, round_px(23.0 * LH_BODY), "prose at 2.0: 35");
        assert_eq!(b.lines[1].y, b.lines[0].y + b.lines[0].h + 2 * HDR_BOTTOM, "the heading's bottom margin doubled");
        let rule = b.rects.iter().find(|r| r.color == s2.rule).expect("the rule");
        assert_eq!(rule.h, 2, "a 2 px hairline at 2.0");
        assert_eq!(rule.x, 24, "at the doubled inset");
        assert_eq!(rule.y, b.lines[1].y + b.lines[1].h + 2 * RULE_MARGIN);
        assert_eq!(b.lines[2].y, rule.y + 2 + 2 * RULE_MARGIN, "the rule's height and margin both scaled");
        assert!(b.lines[0].segs[0].px == 35.0 && b.lines[1].segs[0].px == 23.0);
        let count = |lb: &LaidBlock| lb.lines.iter().flat_map(|l| l.segs.iter()).map(|s| s.len as usize).sum::<usize>();
        assert_eq!(count(&a), count(&b));
        // The raw island: the 200% island bake (12x27) inset past the
        // doubled gutter (2) and pad (8) from the doubled text inset (12).
        let raw = layout_block(&blocks[1], 1200, &s2, &mut g2);
        assert_eq!(raw.lines[0].glyphs[0].advance, 12, "the advance-12 bake");
        assert_eq!(raw.lines[0].segs[0].x, 24 + 4 + 16);
        assert_eq!(raw.lines[0].h, 32.max(g2.island_cell().1), "the mono pitch doubled (32) holds the 27-px cell");
        let gutter = raw.rects.iter().find(|r| r.color == s2.island_rule).expect("the gutter");
        assert_eq!(gutter.w, 4, "the 2 px gutter rule doubled");
        assert_eq!(g2.island_cell(), (12, 27, g2.island_cell().2));
        // Nothing at 1.0 moved: the 100% raw island is the advance-6 bake
        // at the 1.0 inset.
        let raw1 = layout_block(&blocks[1], 600, &s1, &mut g1);
        assert_eq!(raw1.lines[0].glyphs[0].advance, 6);
        assert_eq!(raw1.lines[0].segs[0].x, 12 + 2 + 8);
    }

    // TH-6 ROUND 2, R2-F1: `[palette] fg` and `[terminal] fg` are SEPARATE
    // settable keys, and the hooks that decide "this cell chose no colour"
    // must test the pen's default -- the TERMINAL tier -- not the sheet's ink.
    //
    // Nothing constructed a sheet and a pen from DIFFERENT tiers of one theme
    // before this, which is exactly why comparing against `sheet.ink` looked
    // right: both shipped themes happen to set the two equal, so every test
    // that existed agreed with the wrong comparison. This builds the theme an
    // author is free to write and checks the hooks still fire.
    #[test]
    fn the_ink_hooks_follow_the_terminal_tier_not_the_palette_tier() {
        let mut d = libhalcyon::theme::DAYLIGHT;
        // The freedom the format documents: a theme whose terminal ink differs
        // from its chrome ink.
        d.terminal.fg = 0xFFFF_FFFF;
        assert_ne!(d.terminal.fg, d.fg, "the fixture must actually split them");
        let sheet = sheet_for(&libhalcyon::instrument::Bundle::from_legacy(Profile::Legacy, d), 100, TEST_DISPLAY_W);
        assert_eq!(sheet.ink, d.fg, "the sheet's ink is the PALETTE tier");

        // A cell that set no colour carries the PEN's default.
        let base = Style { fg: d.terminal.fg, bg: d.terminal.bg, attrs: 0, em: 0, obj: 0, hdr: 0 };
        assert_eq!(
            color_for(&Style { em: EM_DIM, ..base }, &sheet),
            sheet.dim,
            "em-dim must still take the dim step when the tiers differ"
        );
        assert_eq!(
            color_for(&Style { obj: 1, ..base }, &sheet),
            sheet.obj,
            "an object reference must still take the object colour"
        );
        // ...and a cell that DID choose a colour is still left alone.
        let chosen = Style { fg: 0xFF00_FF00, ..base };
        assert_eq!(
            color_for(&Style { em: EM_DIM, ..chosen }, &sheet),
            0xFF00_FF00,
            "an explicit SGR foreground is never overridden"
        );
        // The control, one variable away: with the tiers equal -- every theme
        // shipped today -- the same hooks fire, so this is not a behaviour
        // change for Daylight or Nightjar.
        let agreed = sheet_for(&libhalcyon::instrument::Bundle::from_legacy(Profile::Legacy, libhalcyon::theme::DAYLIGHT), 100, TEST_DISPLAY_W);
        let ab = Style { fg: agreed.theme.terminal.fg, bg: 0, attrs: 0, em: 0, obj: 0, hdr: 0 };
        assert_eq!(color_for(&Style { em: EM_DIM, ..ab }, &agreed), agreed.dim);
        assert_eq!(color_for(&Style { obj: 1, ..ab }, &agreed), agreed.obj);
    }
    /// The pre-I-5b legacy layout, PINNED as a fingerprint (FNV-1a over every
    /// laid number of a rich transcript at two widths and two scales). The
    /// Instrument document table (I-5b) added a second column to the sheet;
    /// this is the proof that the legacy column is still the bytes the
    /// legacy gates were green on -- measured on the tree BEFORE the change,
    /// not asserted after it.
    pub(crate) fn fnv(h: &mut u64, bytes: &[u8]) {
        for &b in bytes {
            *h ^= b as u64;
            *h = h.wrapping_mul(0x100000001b3);
        }
    }

    /// A run's own ground is painted over its chip, and both after the block's own rects.
    #[test]
    fn a_run_wears_its_ground_over_its_chip() {
        let mut t = Transcript::new(daylight());
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
        b.extend_from_slice(b"\x1b[41mred\x1b[0m");
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b"\n");
        wire::open(&mut b, BOp::Pre, &[]);
        b.extend_from_slice(b"code\n");
        wire::close(&mut b, BOp::Pre);
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let laid = layout_block(&t.frozen_blocks()[0], 600, &daylight_sheet(100), &mut gs());
        let run = laid.lines.iter().flat_map(|l| l.segs.iter()).find(|s| s.chrome == CHROME_OBJ).expect("premise: a chip");
        let ground = run.bg.expect("premise: a ground of its own");
        assert!(!laid.rects.is_empty(), "premise: the island has a ground");
        let place = |r: RectSpec| (r.x, r.y, r.w, r.h, r.color);
        let (under, own): (Vec<_>, Vec<_>) = (laid.under().map(place).collect(), laid.rects.iter().copied().map(place).collect());
        assert!(under.starts_with(&own), "the block's own first");
        let sheet = daylight_sheet(100);
        let (fill, edge) = (sheet.island_ground, sheet.rule);
        let worn: Vec<u32> = under[own.len()..].iter().map(|r| r.4).collect();
        assert_eq!(worn, [fill, edge, edge, edge, edge, ground], "the chip, its four sides over it, the run's ground last");
        assert_eq!(under.last().unwrap().0, run.x);
    }

    /// The hanging spaces of an object take its chip past the right side of the aside it is in.
    /// The side is whole all the same.
    #[test]
    fn a_frame_is_whole_beside_a_chip() {
        let s = inst_sheet(1440);
        assert!(s.hang_spaces, "premise: spaces hang");
        let mut t = Transcript::new(s.theme.terminal);
        let mut b = Vec::new();
        wire::open(&mut b, BOp::Zone, &[("k", "output")]);
        wire::open(&mut b, BOp::Aside, &[]);
        wire::open(&mut b, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
        for _ in 0..12 {
            b.extend_from_slice(b"word            ");
        }
        wire::close(&mut b, BOp::Obj);
        b.extend_from_slice(b"\n");
        wire::close(&mut b, BOp::Aside);
        wire::close(&mut b, BOp::Zone);
        t.feed(&b);
        let mut g = gs();
        let hits = |width: i32, g: &mut GlyphSource| {
            let laid = layout_block(&t.frozen_blocks()[0], width, &s, g);
            let side = *laid.rects.iter().filter(|r| r.hairline && r.w < r.h).max_by_key(|r| r.x).expect("premise: a right side");
            let mut cart = Cartoon::new();
            render_block(&mut cart, &laid, 0, g);
            let (w, h) = (width as usize, laid.height as usize);
            let mut px = alloc::vec![0u32; w * h];
            cartoon::execute(&cart, &g.packer.store, &cart.blobs, &mut px, w, None);
            for y in side.y..side.y + side.h as i32 {
                assert_eq!(px[y as usize * w + side.x as usize], side.color, "row {y} at width {width}");
            }
            let past = |r: &RectSpec| !r.hairline && r.x < side.x && r.x + r.w as i32 > side.x + side.w as i32;
            laid.worn().filter(past).count()
        };
        let met: usize = (200..260).map(|width| hits(width, &mut g)).sum();
        assert!(met > 0, "premise: a chip goes past the side at some width");
    }

    pub(crate) fn fp_i32(h: &mut u64, v: i32) {
        fnv(h, &v.to_le_bytes());
    }

    pub(crate) fn fp_u32(h: &mut u64, v: u32) {
        fnv(h, &v.to_le_bytes());
    }

    pub(crate) fn fp_laid(h: &mut u64, laid: &LaidBlock) {
        fp_i32(h, laid.height);
        fp_u32(h, laid.lines.len() as u32);
        for l in laid.lines.iter() {
            fp_i32(h, l.y);
            fp_i32(h, l.h);
            fp_i32(h, l.baseline);
            fp_u32(h, l.src_item as u32);
            fp_u32(h, l.src_row as u32);
            fp_u32(h, l.segs.len() as u32);
            for s in l.segs.iter() {
                fp_i32(h, s.x);
                fp_i32(h, s.x_end);
                fp_u32(h, s.color);
                fp_u32(h, s.bg.unwrap_or(1));
                fnv(h, &[s.face, s.chrome]);
                fp_u32(h, s.px.to_bits());
                fp_u32(h, l.src_item as u32);
                fp_u32(h, s.src_col);
                fp_u32(h, s.obj as u32);
                let mut pen = s.x;
                for g in l.glyphs_of(s) {
                    fp_u32(h, g.ch as u32);
                    fp_i32(h, g.advance);
                    fnv(h, &[g.phase]);
                    fp_i32(h, pen);
                    pen += g.advance;
                }
            }
        }
        // By their places: their order is `a_run_wears_its_ground_over_its_chip`'s
        // and `a_frame_is_whole_beside_a_chip`'s.
        let mut under: Vec<_> = laid.under().collect();
        under.sort_by_key(|r| (r.y, r.x, r.w, r.h, r.color));
        fp_u32(h, under.len() as u32);
        for r in under {
            fp_i32(h, r.x);
            fp_i32(h, r.y);
            fp_u32(h, r.w);
            fp_u32(h, r.h);
            fp_u32(h, r.color);
        }
    }

    /// A transcript touching every layout arm: a prompt with the turnstile
    /// (the cell fallback), a title herald and its deck, three heading
    /// ranks, wrapping prose, an empty line, every em class, an obj, SGR
    /// italic / bold / colour on annotated and raw runs, a rule, a headed
    /// table, a pre block with a blank line, a failed exit, a foreign raw
    /// block with a blank row.
    pub(crate) fn rich_transcript() -> Transcript {
        let mut t = Transcript::new(daylight());
        let mut buf = Vec::new();
        wire::open(&mut buf, BOp::Zone, &[("k", "prompt")]);
        buf.extend_from_slice("~/src \u{22a2} ls -l\n".as_bytes());
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        wire::open(&mut buf, BOp::Hdr, &[("level", "1"), ("class", "title")]);
        buf.extend_from_slice(b"Halcyon Terminal");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Em, &[("class", "dim")]);
        buf.extend_from_slice(b"Booted on aarch64");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Em, &[("class", "dim")]);
        buf.extend_from_slice(b"4 cpus");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Hdr, &[("level", "2")]);
        buf.extend_from_slice(b"Section one");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\nThe quick brown fox jumps over the lazy dog and keeps running well past the edge of a narrow line so that it wraps\n\nMixed ");
        wire::open(&mut buf, BOp::Em, &[("class", "strong")]);
        buf.extend_from_slice(b"bold");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b" and ");
        wire::open(&mut buf, BOp::Em, &[("class", "emph")]);
        buf.extend_from_slice(b"italic");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b" and ");
        wire::open(&mut buf, BOp::Em, &[("class", "code")]);
        buf.extend_from_slice(b"mono_code");
        wire::close(&mut buf, BOp::Em);
        buf.extend_from_slice(b" and ");
        wire::open(&mut buf, BOp::Obj, &[("type", "path"), ("ref", "/etc/hosts")]);
        buf.extend_from_slice(b"hosts");
        wire::close(&mut buf, BOp::Obj);
        buf.extend_from_slice(b" and \x1b[3mSGR italic\x1b[0m \x1b[1mSGR bold\x1b[0m \x1b[31mred\x1b[0m\n");
        wire::point(&mut buf, BOp::Rule, &[]);
        wire::open(&mut buf, BOp::Hdr, &[("level", "3")]);
        buf.extend_from_slice(b"Sub");
        wire::close(&mut buf, BOp::Hdr);
        buf.extend_from_slice(b"\n");
        wire::open(&mut buf, BOp::Table, &[("cols", "lr"), ("hdr", "1")]);
        for (a, bb) in [("NAME", "SIZE"), ("x", "12345"), ("longer", "7")] {
            wire::open(&mut buf, BOp::Row, &[]);
            wire::open(&mut buf, BOp::Cell, &[]);
            buf.extend_from_slice(a.as_bytes());
            wire::close(&mut buf, BOp::Cell);
            wire::open(&mut buf, BOp::Cell, &[]);
            buf.extend_from_slice(bb.as_bytes());
            wire::close(&mut buf, BOp::Cell);
            wire::close(&mut buf, BOp::Row);
            buf.extend_from_slice(b"\n");
        }
        wire::close(&mut buf, BOp::Table);
        wire::open(&mut buf, BOp::Pre, &[]);
        buf.extend_from_slice(b"fn main() {\n    \x1b[3m// comment\x1b[0m \x1b[1mbold\x1b[0m\n    let x = \x1b[32m1\x1b[0m;\n\n}\n");
        wire::close(&mut buf, BOp::Pre);
        wire::point(&mut buf, BOp::Mark, &[("k", "exit"), ("code", "7")]);
        wire::close(&mut buf, BOp::Zone);
        wire::open(&mut buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"col1   col2\nabc    def\n\x1b[3mital\x1b[0m \x1b[1mbold\x1b[0m\n\nlast raw line that is long enough to wrap at the character when the width is narrow\n");
        wire::close(&mut buf, BOp::Zone);
        t.feed(&buf);
        t
    }

    pub(crate) fn layout_fingerprint(sheet: &Sheet, widths: &[i32]) -> u64 {
        let t = rich_transcript();
        let mut g = gs();
        let mut h: u64 = 0xcbf29ce484222325;
        for &w in widths {
            let blocks = t.frozen_blocks();
            for (i, b) in blocks.iter().enumerate() {
                let laid = layout_block(b, w, sheet, &mut g);
                fp_laid(&mut h, &laid);
                if let Some(next) = blocks.get(i + 1) {
                    fp_i32(&mut h, block_gap_between(b.kind, next.kind, sheet));
                }
            }
            let open = layout_block(t.open_block(), w, sheet, &mut g);
            fp_laid(&mut h, &open);
        }
        h
    }

    #[test]
    fn legacy_layout_is_byte_identical_to_the_pre_i5b_tree() {
        // Both were read off the last tree that still gave the fingerprints of
        // the I-5a close (69f71541), when this began to take the rects by
        // their places.
        let fp100 = layout_fingerprint(&daylight_sheet(100), &[600, 300]);
        let fp200 = layout_fingerprint(&daylight_sheet(200), &[1200, 600]);
        assert_eq!((fp100, fp200), (LEGACY_FP_100, LEGACY_FP_200), "legacy layout drifted: got {fp100:#018x} {fp200:#018x}");
    }

    /// Everything of `full` that shows from `top` to before `end`, as one that
    /// paints it sees it: by itself for the lines, cut to those rows for the
    /// rects and the images.
    fn seen(laid: &LaidBlock, top: i32, end: i32, reach: i32) -> (Vec<alloc::string::String>, Vec<alloc::string::String>) {
        let lines = laid
            .lines
            .iter()
            .filter(|l| l.y - reach < end && l.y + l.h + reach > top)
            .map(|l| {
                let segs: Vec<_> = l
                    .segs
                    .iter()
                    .map(|s| (s.x, s.x_end, s.color, s.bg, s.face, s.px.to_bits(), l.glyphs_of(s), (s.src_col, s.obj, s.chrome)))
                    .collect();
                alloc::format!("{:?}", (l.y, l.h, l.baseline, l.src_item, l.src_row, segs))
            })
            .collect();
        let mut under = Vec::new();
        for r in laid.under() {
            let (a, b) = (r.y.max(top), (r.y + r.h as i32).min(end));
            if a < b {
                under.push(alloc::format!("{:?}", (r.x, a, r.w, b, r.color)));
            }
        }
        for i in &laid.images {
            let b = &laid.blobs[i.blob];
            for row in 0..b.h as i32 {
                if (top..end).contains(&(i.y + row)) {
                    let px = &b.argb[row as usize * b.w as usize..][..b.w as usize];
                    under.push(alloc::format!("{:?}", (i.x, i.y + row, px)));
                }
            }
        }
        (lines, under)
    }

    /// Two transcripts with every kind of item: the rich one under the legacy
    /// sheet, and an Instrument document with two images, one of them twice.
    fn documents() -> Vec<(Sheet, Transcript, crate::inlinecache::InlineCache)> {
        let s = inst_sheet(1000);
        let mut media = crate::inlinecache::InlineCache::new(1 << 20);
        let ids = [0x11u128, 0x22];
        assert!(media.insert(ids[0], 40, 70, (0..2800).collect()).is_some());
        assert!(media.insert(ids[1], 900, 30, (0..27000).collect()).is_some());
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            for k in 0..6 {
                hdr(b, "1", "A heading whose box is lower than its letters");
                b.extend_from_slice(b"\nProse that is long enough to be wrapped at a narrow measure, and then once more.\n\n\n");
                let id = alloc::format!("{:032x}", ids[k % 2]);
                wire::open(b, BOp::Obj, &[("type", "inline-image"), ("ref", &id)]);
                b.extend_from_slice(b"a picture");
                wire::close(b, BOp::Obj);
                b.extend_from_slice(b"\n");
                wire::open(b, BOp::Pre, &[]);
                b.extend_from_slice(b"let a = \x1b[42m1\x1b[0m;\n\nlet b = 2;\n");
                wire::close(b, BOp::Pre);
                wire::open(b, BOp::Obj, &[("type", "path"), ("ref", "/etc/hosts")]);
                b.extend_from_slice(b"hosts and a name that goes on for longer than a narrow line is");
                wire::close(b, BOp::Obj);
                b.extend_from_slice(b"\n");
            }
            wire::point(b, BOp::Mark, &[("k", "exit"), ("code", "3")]);
            wire::close(b, BOp::Zone);
        });
        alloc::vec![(daylight_sheet(100), rich_transcript(), crate::inlinecache::InlineCache::new(1 << 20)), (s, t, media)]
    }

    /// `moved` says without laying it where a block ends that begins at another part of a pixel,
    /// for every such part, and nothing for one that begins differently in another way.
    #[test]
    fn a_block_moved_by_a_part_of_a_pixel_ends_as_if_laid_there() {
        let (mut higher, mut open) = (0, 0);
        for (sheet, t, media) in documents() {
            let mut g = gs();
            for w in [600, 240] {
                let mut from = Edge::default();
                for b in t.frozen_blocks().iter().chain([t.open_block()]) {
                    let mut laid_at = |from: &Edge| {
                        let (laid, to) = lay(b, w, &sheet, &mut g, Some(&media), from, &Lead::default(), b.failed(), View::NONE, None);
                        (laid.height, to)
                    };
                    let (height, to) = laid_at(&from);
                    for frac in -FLOW_SCALE / 2..FLOW_SCALE / 2 {
                        let there = Edge { frac, ..from.clone() };
                        let laid = laid_at(&there);
                        higher += usize::from(laid.0 != height);
                        assert_eq!(moved(&there, &from, height, &to), Some(laid), "{frac}, {w} wide");
                    }
                    for other in [
                        Edge { bottom: Some(from.bottom.map_or(0, |b| b + 1)), ..from.clone() },
                        Edge { role: if from.role == Some(Role::Image) { None } else { Some(Role::Image) }, ..from.clone() },
                        Edge { raw: !from.raw, ..from.clone() },
                        Edge { deck: if from.deck.is_some() { None } else { Some(true) }, ..from.clone() },
                        Edge { open: if from.open.is_some() { None } else { Some(Open::Island) }, ..from.clone() },
                        Edge { table: if from.table.is_some() { None } else { Some(Rc::new(Columns { src: 0, headed: false, widths: Vec::new() })) }, ..from.clone() },
                    ] {
                        assert_eq!(moved(&other, &from, height, &to), None, "{other:?}");
                    }
                    open += usize::from(from.role.is_some());
                    from = to;
                }
            }
        }
        assert!(higher > 0 && open > 0, "premise: {higher} heights go with it, {open} blocks behind another");
    }

    #[test]
    fn a_view_is_the_whole_block_cut_to_it() {
        let (mut cut, mut pictures, mut part_and_whole) = (0, 0, 0);
        for (sheet, t, media) in documents() {
            let mut g = gs();
            for w in [600, 240] {
                for b in t.frozen_blocks().iter().chain([t.open_block()]) {
                    let full = layout_block_media(b, w, &sheet, &mut g, Some(&media));
                    let reach = 40; // more than any line's ink leaves its box here
                    let h = full.height;
                    for (top, end) in (-60..h + 60).step_by(37).flat_map(|top| [(top, top + 1), (top, top + 90), (top, top + 1200)]) {
                        let v = layout_view(b, w, &sheet, &mut g, Some(&media), View::Rows(top, end), None);
                        assert_eq!(v.height, h, "{top}..{end}");
                        assert!(v.keeps(top, end));
                        assert!(!v.keeps(top - 1, end) || top <= 0 || top >= h.min(end), "no more than {top}..{end}");
                        let ((want, under), (got, under_got)) = (seen(&full, top, end, 0), seen(&v, top, end, 0));
                        assert_eq!(got, want, "lines of {top}..{end}");
                        assert_eq!(under_got, under, "under the lines of {top}..{end}");
                        assert!(v.lines.iter().all(|l| l.y < end + 2 * reach && l.y + l.h > top - 2 * reach));
                        cut += usize::from(v.lines.len() < full.lines.len());
                        pictures += usize::from(!v.images.is_empty());
                        let sizes: Vec<_> = v.images.iter().map(|i| v.image_size(i)).collect();
                        part_and_whole += usize::from(sizes.contains(&(40, 70)) && sizes.iter().any(|s| s.0 == 40 && s.1 < 70));
                    }
                    let v = layout_view(b, w, &sheet, &mut g, Some(&media), View::Text, None);
                    assert_eq!((v.height, v.images.len(), v.blobs.len()), (h, 0, 0), "the text alone");
                    assert_eq!(v.keeps(0, h), h == 0 || full.images.is_empty(), "it does not vouch for a picture");
                    assert_eq!(seen(&v, 0, h, 0).0, seen(&full, 0, h, 0).0);
                }
            }
        }
        assert!(cut > 100 && pictures > 10, "premise: {cut} views were cut and {pictures} showed a picture");
        assert!(part_and_whole > 2, "premise: {part_and_whole} views showed part of a picture and the whole of it below");
    }

    /// A line whose colour changes with every letter wraps where one of a single colour does.
    #[test]
    fn a_colour_for_each_letter_does_not_keep_a_line_from_wrapping() {
        let mut g = gs();
        for sheet in [inst_sheet(1440), daylight_sheet(100)] {
            let mut lines = |coloured: bool, prose: bool| {
                let t = inst_transcript(sheet.theme.terminal, |b| {
                    wire::open(b, BOp::Zone, &[("k", "output")]);
                    if prose {
                        em(b, "strong", "p");
                    }
                    for c in 0..300u32 {
                        if coloured {
                            b.extend_from_slice(alloc::format!("\x1b[3{}m", 1 + c % 2).as_bytes());
                        }
                        b.push(b'a' + (c % 26) as u8);
                    }
                    b.push(b'\n');
                    wire::close(b, BOp::Zone);
                });
                let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the line");
                let laid = layout_block(block, 400, &sheet, &mut g);
                let ends = laid.lines.iter().filter_map(|l| l.segs.last()).map(|s| s.x_end).max().unwrap();
                (laid.lines.iter().map(|l| l.cols()).collect::<Vec<_>>(), ends)
            };
            let plain = lines(false, false);
            assert!(plain.0.len() > 3 && plain.0.last().unwrap().end == 300, "premise: {plain:?}");
            assert_eq!(lines(true, false), plain);
            let (cols, end) = lines(true, true);
            assert!(end <= 400 - sheet.pad_x, "prose ends inside: {end}");
            assert!(cols.windows(2).all(|w| w[0].end == w[1].start) && cols.last().unwrap().end == 301, "{cols:?}");
        }
    }

    /// Of a row whose cells all begin right of the tile nothing is kept but its height.
    #[test]
    fn a_row_of_which_nothing_shows_is_as_high_as_one_that_shows() {
        let mut g = gs();
        for sheet in [inst_sheet(1440), daylight_sheet(100)] {
            let t = inst_transcript(sheet.theme.terminal, |buf| {
                wire::open(buf, BOp::Table, &[("cols", "ll")]);
                for first in ["i".repeat(400), String::new(), String::new()] {
                    wire::open(buf, BOp::Row, &[]);
                    for text in [first.as_str(), "right"] {
                        wire::open(buf, BOp::Cell, &[]);
                        buf.extend_from_slice(text.as_bytes());
                        wire::close(buf, BOp::Cell);
                    }
                    wire::close(buf, BOp::Row);
                    buf.extend_from_slice(b"\n");
                }
                wire::close(buf, BOp::Table);
            });
            let block = t.frozen_blocks().iter().chain([t.open_block()]).find(|b| !b.items.is_empty()).expect("the table");
            let whole = layout_block(block, i32::MAX / 4, &sheet, &mut g);
            let laid = layout_block(block, 300, &sheet, &mut g);
            let of = |l: &LaidBlock| l.lines.iter().map(|l| (l.y, l.h, l.baseline)).collect::<Vec<_>>();
            assert_eq!((laid.height, of(&laid)), (whole.height, of(&whole)));
            assert!(whole.lines.len() == 3 && whole.lines[1].segs.len() == 1, "premise: the second row has one run");
            assert!(laid.lines[1].segs.is_empty() && laid.lines[1].h > 0, "and it does not show");
        }
    }

    #[test]
    fn a_picture_that_there_is_no_memory_for_leaves_its_place() {
        let (sheet, t, media) = documents().pop().unwrap();
        let mut g = gs();
        let block = t.frozen_blocks().iter().find(|b| b.items.len() > 20).expect("the document");
        let full = layout_block_media(block, 600, &sheet, &mut g, Some(&media));
        let without = crate::short::without_spare(|| layout_block_media(block, 600, &sheet, &mut g, Some(&media)));
        assert!(!full.images.is_empty() && without.images.is_empty() && without.blobs.is_empty());
        assert_eq!((without.height, without.rects.len()), (full.height, full.rects.len() + full.images.len()));
        for i in &full.images {
            let (w, h) = full.image_size(i);
            let there = |r: &RectSpec| (r.x, r.y, r.w, r.h, r.color) == (i.x, i.y, w, h, sheet.island_ground);
            assert!(without.rects.iter().any(there), "the ground of the one at {}", i.y);
        }
    }

    #[test]
    fn a_row_asked_for_is_placed_and_stays_whole() {
        for (sheet, t, media) in documents() {
            let mut g = gs();
            for b in t.frozen_blocks() {
                let full = layout_block_media(b, 240, &sheet, &mut g, Some(&media));
                let pictures = full.pictures.iter().map(|p| (p.item, p.row));
                assert_eq!(pictures.len(), full.images.len());
                for (item, row) in full.lines.iter().flat_map(|l| [(l.src_item, l.src_row), (l.src_item, usize::MAX)]).chain(pictures) {
                    if item == usize::MAX {
                        continue;
                    }
                    let v = layout_view(b, 240, &sheet, &mut g, Some(&media), View::NONE, Some((item, row)));
                    assert_eq!((v.row, v.height), (laid_line_for(&full, item, row), full.height));
                    let whole = |l: &&LaidLine| (l.src_item, l.src_row) == (item, row);
                    assert_eq!(v.lines.len(), full.lines.iter().filter(whole).count(), "that row and nothing else");
                }
            }
        }
    }

    #[test]
    fn a_long_block_is_held_a_view_at_a_time() {
        let s = inst_sheet(1000);
        let t = inst_transcript(s.theme.terminal, |b| {
            for i in 0..4000 {
                b.extend_from_slice(alloc::format!("\x1b[4{}mline {i}\x1b[0m\n", i % 8).as_bytes());
            }
        });
        let b = t.open_block();
        let n = b.items.len() as i32;
        assert!(n > 1000, "premise: {n} lines are open");
        let mut g = gs();
        let full = layout_block(b, 600, &s, &mut g);
        let pitch = full.height / n;
        for view in [View::Rows(9000, 9700), View::Rows(full.height - 700, i32::MAX)] {
            let v = layout_view(b, 600, &s, &mut g, None, view, None);
            assert_eq!(v.height, full.height);
            let most = (700 / pitch + 8) as usize;
            assert!((700 / pitch) as usize <= v.lines.len() && v.lines.len() <= most, "{} lines", v.lines.len());
            assert!(v.lines.capacity() <= 4 * most, "room for {} lines", v.lines.capacity());
        }
        let v = layout_view(b, 600, &s, &mut g, None, View::NONE, None);
        assert_eq!((v.lines.capacity(), v.rects.capacity(), v.height), (0, 0, full.height), "the height alone");
    }

    const LEGACY_FP_100: u64 = 0x1e803784507bf303;
    const LEGACY_FP_200: u64 = 0xcd57de59ab56ec62;
    // ---- I-5b: the Instrument document (HALCYON-INSTRUMENT 7.2 / 7.3 / 7.5) ----

    fn inst_sheet(display_w: u32) -> Sheet {
        use libhalcyon::instrument::{Bundle, Profile};
        sheet_for(&Bundle::builtin(Profile::Instrument), 100, display_w)
    }

    /// A transcript whose cells carry `pal` as their default pen -- the
    /// palette the sheet's theme declares to the tile in production, so a
    /// cell that chose no colour reads as DEFAULT ink under that sheet.
    fn inst_transcript(pal: vt::Palette, build: impl Fn(&mut Vec<u8>)) -> Transcript {
        let mut t = Transcript::new(pal);
        let mut buf = Vec::new();
        build(&mut buf);
        t.feed(&buf);
        t
    }

    fn hdr(buf: &mut Vec<u8>, level: &str, text: &str) {
        wire::open(buf, BOp::Hdr, &[("level", level)]);
        buf.extend_from_slice(text.as_bytes());
        wire::close(buf, BOp::Hdr);
        buf.extend_from_slice(b"\n");
    }

    fn em(buf: &mut Vec<u8>, class: &str, text: &str) {
        wire::open(buf, BOp::Em, &[("class", class)]);
        buf.extend_from_slice(text.as_bytes());
        wire::close(buf, BOp::Em);
    }

    /// The type map and the composition table at the golden's display
    /// (1440 x 900 at 100), at the reference display, at 200, and the
    /// legacy column's identity.
    #[test]
    fn the_instrument_sheet_is_the_type_map_and_the_composition_table() {
        let s = inst_sheet(1440);
        let i = s.inst;
        assert_eq!(s.flow, Flow::Fractional);
        assert_eq!((s.body_px, s.prompt_px), (15.0, 15.0));
        assert_eq!(s.hdr_px, [34.0, 17.0, 15.0], "H1 clamp(23, 2.4 vw, 34) = 34 at 1440");
        assert!((s.code_px - 12.9).abs() < 1e-4, "0.86 x 15");
        assert_eq!((s.lh_body, s.lh_hdr, s.lh_pre, s.lh_raw), (1.62, [1.12, 1.3, 1.3], 1.65, 1.6));
        assert_eq!((s.pad_top, s.pad_x, s.pad_bottom), (32, 43, 50), "31.68 / 43.2 / 50 at 1440");
        assert_eq!((s.block_gap, s.measure_cap), (15, 720));
        assert_eq!((s.pre_pad_y, s.pre_pad_x, s.pre_pad_r, s.pre_rule_w), (15, 17, 17, 2));
        assert_eq!((s.raw_pad_y, s.raw_pad_x, s.raw_pad_r, s.raw_rule_w), (14, 16, 16, 0));
        assert_eq!(s.code_pad, 0);
        assert_eq!((s.face_code, s.face_mono_italic), (FACE_MONO_TEXT, FACE_MONO_ITALIC));
        assert_eq!((s.ground_pre, s.rule_pre), (i.code_bg, i.amber_muted));
        // One variable away from the projection that satisfied the line
        // above by coincidence (r2 B-F2): a LEGACY-schema theme under the
        // Instrument profile keeps its own `island_rule` and `selection`,
        // and the sheet must still read the Instrument side's tokens.
        let dlb = libhalcyon::instrument::Bundle::from_legacy(
            libhalcyon::instrument::Profile::Instrument,
            libhalcyon::theme::DAYLIGHT,
        );
        let dl = sheet_for(&dlb, 100, 1440);
        assert_ne!(dlb.theme.island_rule, dlb.inst.amber_muted, "the control: the two tokens differ here");
        assert_eq!(dl.rule_pre, dlb.inst.amber_muted);
        assert_ne!(dlb.theme.selection, dl.derived.selection, "the control: the two selections differ here");
        assert_eq!(dl.sel_bg, dl.derived.selection);
        assert_eq!((s.ground_raw, s.ground_code), (i.terminal_bg, None));
        assert_eq!(
            (s.ink_prose, s.ink_prompt, s.ink_hdr, s.ink_strong),
            (i.body_text, i.text, i.text, i.text)
        );
        assert_eq!((s.ink_code, s.ink_pre, s.ink_raw, s.ink_dim), (i.code_text, i.code_body, i.terminal_text, i.dim));
        assert_eq!(s.rhythm, INSTRUMENT_RHYTHM);
        assert!(s.indicator);
        assert_eq!(s.display_w, 1440);
        // The reference display: the clamps move with the width.
        let r = inst_sheet(1280);
        assert_eq!((r.pad_top, r.pad_x), (28, 38), "28.16 / 38.4 at 1280");
        assert!((r.hdr_px[0] - 30.72).abs() < 1e-4, "2.4 vw of 1280 = 30.72");
        // A narrow display floors; a wide one ceils.
        let n = inst_sheet(600);
        assert_eq!((n.pad_top, n.pad_x, n.hdr_px[0]), (18, 20, 23.0));
        let w = inst_sheet(2000);
        assert_eq!((w.pad_top, w.pad_x, w.hdr_px[0]), (34, 48, 34.0));
        // 200% on a display of the same LOGICAL width as the golden's.
        let d = sheet_for(&s.bundle(), 200, 2880);
        assert_eq!((d.pad_top, d.pad_x, d.pad_bottom), (63, 86, 100), "63.36 / 86.4 / 100");
        assert_eq!(d.hdr_px, [68.0, 34.0, 30.0]);
        assert_eq!((d.block_gap, d.measure_cap, d.pre_pad_x), (30, 1440, 34));
        assert!((d.code_px - 25.8).abs() < 1e-4);
        // The legacy column is the pre-I-5b table (the fingerprint test pins
        // the bytes; this pins the fields it pins them through).
        let l = daylight_sheet(100);
        assert_eq!(l.flow, Flow::PerLine);
        assert_eq!((l.pad_top, l.pad_x, l.pad_bottom, l.block_gap), (6, 12, 0, 6));
        assert!(l.measure_cap > 1 << 28, "no cap");
        assert_eq!((l.face_code, l.face_mono_italic), (FACE_MONO, FACE_MONO));
        assert_eq!(l.code_px, l.mono_island_px);
        assert_eq!((l.ground_pre, l.ground_raw, l.ground_code), (l.theme.header, l.theme.header, Some(l.theme.header)));
        assert_eq!((l.ink_prose, l.ink_prompt, l.ink_hdr, l.ink_code, l.ink_pre), (l.theme.terminal.fg, l.theme.terminal.fg, l.theme.terminal.fg, l.theme.terminal.fg, l.theme.terminal.fg));
        assert_eq!((l.ink_raw, l.ink_dim), (l.theme.fg_dim, l.theme.fg_dim));
        assert_eq!(l.rhythm, LEGACY_RHYTHM);
        assert!(!l.indicator);
    }

    /// The fractional flow against the golden's DOM boxes
    /// (`matrix-carbon-1440x900-s100-baseDpr1/geometry-styles.json`): an H1
    /// of 34 / 38.08 whose 44 px content overflows its box by 3 above (the
    /// fragment top 168.672 under a box top of 171.672), a paragraph of 15
    /// / 24.3 with its glyphs 2 under the line top (264.828 under 262.828),
    /// the H2 of 17 / 22.1 flush (339.422), the margins collapsed to the
    /// larger (15 after the H1, 28 before the H2, 15 after it, 18 before
    /// the `pre`), the `pre` padded 15 with its 13 px cell 3 under each
    /// 19.8 row (495.406 = 477.406 + 15 + 3) -- every row where the
    /// browser's 1/64 px accumulation puts it.
    #[test]
    fn the_fractional_flow_reproduces_the_goldens_document_rows() {
        let s = inst_sheet(1440);
        let build = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            hdr(buf, "1", "Compositor geometry");
            buf.extend_from_slice(b"The layout is a recursive tree.\n");
            hdr(buf, "2", "Resize constraints");
            buf.extend_from_slice(b"Reserve the header budget.\n");
            wire::open(buf, BOp::Pre, &[]);
            buf.extend_from_slice(b"const A;\n\n}\n");
            wire::close(buf, BOp::Pre);
            buf.extend_from_slice(b"after\n");
            wire::close(buf, BOp::Zone);
        };
        let t = inst_transcript(s.theme.terminal, build);
        let mut g = gs();
        // Cornucopia's 12 px CELL is 14 rows (cut to the OS/2 Windows
        // descent, baseline 11); the browser's content box is the hhea
        // pair, 11 + 2 = 13 -- the golden's fragment height. The row is
        // placed by the content box; the cell paints under the baseline.
        assert_eq!(g.island_cell(), (6, 14, 11));
        let m = g.line_metrics(FACE_MONO_TEXT, 12.0).unwrap();
        assert_eq!((m.ascent, m.descent), (11, 2));
        let laid = layout_block(&t.frozen_blocks()[0], 733, &s, &mut g);
        let ls = &laid.lines;
        let row = |l: &LaidLine| (l.y, l.h, l.baseline);
        // H1: pitch 2437/64 = 38.078; content 35 + 9 = 44; half-leading
        // floor(-2.96) = -3; baseline 0 - 3 + 35.
        assert_eq!(row(&ls[0]), (0, 38, 32));
        assert!(ls[0].segs.iter().all(|sg| sg.face == FACE_SANS_MEDIUM && sg.px == 34.0 && sg.color == s.inst.text));
        // + max(14, 15) = 15: 53.08 -> 53; pitch 1555/64 = 24.297; 2 + 15.
        assert_eq!(row(&ls[1]), (53, 24, 70));
        assert!(ls[1].segs.iter().all(|sg| sg.face == FACE_SANS && sg.px == 15.0 && sg.color == s.inst.body_text));
        // + max(15, 28) = 28: 105.375 -> 105; pitch 1414/64 = 22.094; the
        // 22 px content fits its box: half-leading 0.
        assert_eq!(row(&ls[2]), (105, 22, 122));
        assert!(ls[2].segs.iter().all(|sg| sg.face == FACE_SANS_MEDIUM && sg.px == 17.0));
        // + max(10, 15) = 15: 142.47 -> 142; the row rounds to 25 here --
        // the accumulation, not a per-line 24.
        assert_eq!(row(&ls[3]), (142, 25, 159));
        // + max(15, 18) = 18: the box at 184.77 -> 185; 15 in: 199.77 ->
        // 200; each row 1267/64 = 19.797 with the cell 3 under its top.
        assert_eq!(row(&ls[4]), (200, 20, 214));
        assert_eq!(row(&ls[5]), (220, 19, 234), "the blank pre row keeps its pitch");
        assert_eq!(row(&ls[6]), (239, 20, 253));
        let boxes: Vec<&RectSpec> = laid.rects.iter().filter(|r| r.color == s.inst.code_bg).collect();
        assert_eq!(boxes.len(), 1, "one code block ground");
        assert_eq!((boxes[0].x, boxes[0].y, boxes[0].w, boxes[0].h), (43, 185, 647, 89), "the box: pad_x in, min(647, 720) wide, 3 x 19.797 + 30 tall");
        let rule = laid.rects.iter().find(|r| r.color == s.inst.amber_muted).expect("the 2 px rule");
        assert_eq!((rule.x, rule.y, rule.w, rule.h), (43, 185, 2, 89));
        assert_eq!(ls[4].segs[0].x, 43 + 2 + 17, "the code starts 19 in: the rule and the padding");
        assert!(ls[4].segs.iter().all(|sg| sg.face == FACE_MONO && sg.px == s.mono_island_px && sg.color == s.inst.code_body));
        // + max(18, 15) = 18 after the box (274.16 -> 274): 292.16 -> 292.
        assert_eq!(row(&ls[7]), (292, 24, 309));
        assert_eq!(laid.height, 316, "316.45 -> 316: the flow's end, rounded once");
        // The same block under legacy is the per-line flow: whole pitches.
        let l = daylight_sheet(100);
        let t = inst_transcript(daylight(), build);
        let legacy = layout_block(&t.frozen_blocks()[0], 733, &l, &mut g);
        assert_eq!(legacy.lines[1].h, 17);
        assert_eq!(legacy.lines[0].h, round_px(17.5 * LH_HDR));
    }

    /// 7.5: the empty document line is the paragraph break -- zero height,
    /// margins that collapse THROUGH -- so two blank lines open one gap; it
    /// still lays a (zero-height) line for its source address. Legacy keeps
    /// its full line box.
    #[test]
    fn an_empty_document_line_is_a_paragraph_break_that_collapses_through() {
        let s = inst_sheet(1280);
        let one_b = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            em(buf, "strong", "A");
            buf.extend_from_slice(b" line\n\nsecond\n");
            wire::close(buf, BOp::Zone);
        };
        let one = inst_transcript(s.theme.terminal, one_b);
        let two = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            em(buf, "strong", "A");
            buf.extend_from_slice(b" line\n\n\nsecond\n");
            wire::close(buf, BOp::Zone);
        });
        let mut g = gs();
        let a = layout_block(&one.frozen_blocks()[0], 600, &s, &mut g);
        let b = layout_block(&two.frozen_blocks()[0], 600, &s, &mut g);
        assert_eq!(a.lines.len(), 3);
        assert_eq!((a.lines[1].h, a.lines[1].src_item), (0, 1), "the break: no box, still addressed");
        // 24.297 + 15 = 39.3 -> 39, not 24 + 24.
        assert_eq!(a.lines[2].y, 39);
        assert_eq!(b.lines.len(), 4);
        assert_eq!(b.lines[3].y, 39, "two breaks collapse to one paragraph gap");
        // Consecutive prose lines are one paragraph: at the pitch, no margin.
        let para = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            em(buf, "strong", "A");
            buf.extend_from_slice(b" line\nsecond\nthird\n");
            wire::close(buf, BOp::Zone);
        });
        let p = layout_block(&para.frozen_blocks()[0], 600, &s, &mut g);
        assert_eq!((p.lines[1].y, p.lines[2].y), (24, 49), "0, 24.297, 48.59");
        // Legacy: a full line box (17) and its own rhythm.
        let l = daylight_sheet(100);
        let one = inst_transcript(daylight(), one_b);
        let la = layout_block(&one.frozen_blocks()[0], 600, &l, &mut g);
        assert_eq!(la.lines[1].h, 17);
    }

    /// 7.2: inline code is Cornucopia free-running at 0.86 x the body, on
    /// the body baseline, inheriting the body's box and never growing it;
    /// 7.3: no ground, `code_text` ink. A line of code alone keeps the body
    /// box. Legacy: the island cell on its own ground.
    #[test]
    fn inline_code_runs_free_at_point_86_of_the_body_and_never_grows_the_box() {
        let s = inst_sheet(1440);
        let build = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            buf.extend_from_slice(b"Mixed ");
            em(buf, "code", "expandedTile");
            buf.extend_from_slice(b" end\n");
            em(buf, "code", "alone");
            buf.extend_from_slice(b"\n");
            wire::close(buf, BOp::Zone);
        };
        let t = inst_transcript(s.theme.terminal, build);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 733, &s, &mut g);
        let code = laid.lines[0].segs.iter().find(|sg| sg.face == FACE_MONO_TEXT).expect("the code span");
        assert!((code.px - 12.9).abs() < 1e-4);
        assert_eq!(code.color, s.inst.code_text);
        assert_eq!(code.chrome, CHROME_CODE);
        assert_eq!(laid.under().count(), 0, "no ground under the span");
        assert_eq!((laid.lines[0].h, laid.lines[0].baseline), (24, 17), "the body box, unchanged by the span");
        assert_eq!((laid.lines[1].y, laid.lines[1].h, laid.lines[1].baseline - laid.lines[1].y), (24, 25, 17), "code alone: still the body box (24.297 .. 48.59: the accumulation's 25)");
        assert_eq!(laid.lines[0].segs[0].color, s.inst.body_text);
        // The golden's `expandedTile` fragment: 77.578 wide at 12.9 px --
        // 12 glyphs at 6.45 -- reproduced by the free-running advance.
        let w = code.x_end - code.x;
        assert!((w - 77).abs() <= 1, "the span is {} wide (golden 77.578)", w);
        let l = daylight_sheet(100);
        let t = inst_transcript(daylight(), build);
        let legacy = layout_block(&t.frozen_blocks()[0], 733, &l, &mut g);
        let code = legacy.lines[0].segs.iter().find(|sg| sg.face == FACE_MONO).expect("the cell span");
        assert_eq!(code.px, l.mono_island_px);
        assert!(legacy.under().any(|r| r.color == l.island_ground), "the legacy ground");
    }

    /// 7.3 / 7.6: raw output is the terminal view (`terminal_bg`, no rule,
    /// 14 / 16 in, the 12 x 1.6 row, `terminal_text`, the width uncapped);
    /// a `pre` is the code block (capped at the measure, cut at its box).
    #[test]
    fn raw_output_is_the_terminal_view_and_a_pre_the_code_block() {
        let s = inst_sheet(1440);
        let build = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            buf.extend_from_slice(b"col1   col2\nabc    def\n");
            wire::close(buf, BOp::Zone);
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            wire::open(buf, BOp::Pre, &[]);
            buf.extend_from_slice(b"short\n");
            for _ in 0..200 {
                buf.extend_from_slice(b"x");
            }
            buf.extend_from_slice(b"\n");
            wire::close(buf, BOp::Pre);
            wire::close(buf, BOp::Zone);
        };
        let t = inst_transcript(s.theme.terminal, build);
        let mut g = gs();
        let blocks = t.frozen_blocks();
        let raw = layout_block(&blocks[0], 1000, &s, &mut g);
        assert_eq!(raw.rects.len(), 1, "the ground only: no rule");
        let ground = &raw.rects[0];
        assert_eq!((ground.x, ground.w, ground.color), (43, 1000 - 86, s.inst.terminal_bg), "the terminal view runs the width, uncapped");
        assert_eq!((ground.y, ground.h), (0, 14 + 38 + 14), "14 in, two 19.19 rows (38.375 -> 38), 14 out");
        assert_eq!(raw.lines[0].segs[0].x, 43 + 16);
        assert!(raw.lines[0].segs.iter().all(|sg| sg.color == s.inst.terminal_text && sg.face == FACE_MONO));
        assert_eq!((raw.lines[0].y, raw.lines[0].h, raw.lines[0].baseline), (14, 19, 14 + 3 + 11));
        let pre = layout_block(&blocks[1], 1000, &s, &mut g);
        let ground = pre.rects.iter().find(|r| r.color == s.inst.code_bg).expect("the code block");
        assert_eq!((ground.x, ground.w), (43, 720), "capped at the measure");
        assert!(pre.rects.iter().any(|r| r.color == s.inst.amber_muted && r.w == 2));
        let long = &pre.lines[1];
        let end = long.segs.last().map(|sg| sg.x_end).unwrap();
        assert!(end <= 43 + 720 - 17, "the overflow is cut at the box's inner edge ({end})");
        assert!((101..200).contains(&long.segs[0].len));
        assert!(pre.lines[0].segs.iter().all(|sg| sg.color == s.inst.code_body));
        // Legacy: the one island with its rule, uncut.
        let l = daylight_sheet(100);
        let t = inst_transcript(daylight(), build);
        let legacy = layout_block(&t.frozen_blocks()[1], 1000, &l, &mut g);
        let long = legacy.lines[1].segs[0];
        assert!(long.x_end >= 1000 && long.len < 200, "past the tile's edge nothing shows: {} glyphs", long.len);
        let legacy = layout_block(&t.frozen_blocks()[1], 1300, &l, &mut g);
        assert_eq!(legacy.lines[1].segs[0].len, 200);
    }

    /// A paragraph, an aside of a short paragraph and one word too long for
    /// a line, and a paragraph after it. The word breaks at the glyph that
    /// would cross the wrap edge, so each of its lines ends within one narrow
    /// glyph of that edge.
    fn aside_between_paragraphs(buf: &mut Vec<u8>) {
        wire::open(buf, BOp::Zone, &[("k", "output")]);
        buf.extend_from_slice(b"before\n");
        wire::open(buf, BOp::Aside, &[]);
        buf.extend_from_slice(b"one\n\n");
        for _ in 0..2000 {
            buf.extend_from_slice(b"i");
        }
        buf.extend_from_slice(b"\n");
        wire::close(buf, BOp::Aside);
        buf.extend_from_slice(b"after\n");
        wire::close(buf, BOp::Zone);
    }

    /// A line of the long word ends at `edge` exactly: at or before it, and
    /// less than one glyph (the widest step on the line, plus the pen's
    /// rounding) short of it.
    fn broken_at(line: &LaidLine, edge: i32) -> bool {
        let sg = line.segs.last().expect("a seg");
        let but_last = &line.glyphs_of(sg)[..sg.len as usize - 1];
        let step = but_last.iter().map(|g| g.advance).max().unwrap_or(0);
        sg.x_end <= edge && sg.x_end + step + 1 > edge
    }

    /// 8.4 / 7.5: an aside under Instrument is four 1 px `border` hairlines
    /// at a `pre`'s margin (18) and padding (15 / 17, the 17 on both sides),
    /// capped at the measure (720), with no ground. Its lines are prose at
    /// the body face, wrapped at the frame's inner width, and its empty line
    /// is the paragraph break (15).
    #[test]
    fn an_aside_is_a_hairline_frame_at_a_pre_s_margin_and_padding() {
        let s = inst_sheet(1440);
        let t = inst_transcript(s.theme.terminal, aside_between_paragraphs);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 1000, &s, &mut g);
        assert_eq!(laid.rects.len(), 4, "the four hairlines and nothing else: no ground");
        assert!(laid.rects.iter().all(|r| r.color == s.rule), "in the `border` ink");
        let (top, bottom, left, right) = (&laid.rects[0], &laid.rects[1], &laid.rects[2], &laid.rects[3]);
        let x0 = 43;
        assert_eq!((top.x, top.w, top.h), (x0, 720, 1), "capped at the measure");
        assert_eq!((bottom.x, bottom.w, bottom.h), (x0, 720, 1));
        assert_eq!((left.x, left.y, left.w), (x0, top.y, 1));
        assert_eq!((right.x, right.y, right.w), (x0 + 720 - 1, top.y, 1));
        assert_eq!(left.h as i32, bottom.y + 1 - top.y, "the sides close the frame");
        assert_eq!(right.h, left.h);
        let first = |item: usize| laid.lines.iter().find(|l| l.src_item == item).expect("the item lays");
        let before = first(0);
        assert_eq!(top.y, before.y + before.h + 18, "a pre's margin above (18, over the paragraph's 15)");
        let one = first(1);
        assert_eq!(one.y, top.y + 1 + 15, "the hairline, then 15 in");
        assert_eq!(one.segs[0].x, x0 + 1 + 17, "the hairline, then 17 in");
        assert!(one.segs.iter().all(|sg| sg.face == s.face_body), "prose at the body face");
        let long: Vec<_> = laid.lines.iter().filter(|l| l.src_item == 3).collect();
        assert!(long.len() > 2, "the long word breaks");
        assert_eq!(long[0].y, one.y + one.h + 15, "the empty line is the paragraph break");
        // It breaks 17 in from the right hairline, and not before.
        let inner_right = x0 + 720 - 1 - 17;
        for l in &long[..long.len() - 1] {
            assert_eq!(l.segs[0].x, x0 + 1 + 17);
            assert!(broken_at(l, inner_right), "broken at the inner edge: {}", l.segs.last().unwrap().x_end);
        }
        let last = long.last().unwrap();
        assert_eq!(bottom.y, last.y + last.h + 15, "15 in, then the hairline");
        assert_eq!(first(4).y, bottom.y + 1 + 18, "a pre's margin below");
    }

    /// 8.4 under the legacy sheet: the same frame at COMPOSITION's island
    /// margin (2) and padding (2 / 8, the 8 on both sides), the width
    /// uncapped; the empty line lays as the legacy empty line, a line box.
    #[test]
    fn an_aside_under_the_legacy_sheet_takes_the_island_margin_and_padding() {
        let l = daylight_sheet(100);
        let t = inst_transcript(daylight(), aside_between_paragraphs);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 1000, &l, &mut g);
        assert_eq!(laid.rects.len(), 4, "no ground");
        assert!(laid.rects.iter().all(|r| r.color == l.rule));
        let (top, bottom, right) = (&laid.rects[0], &laid.rects[1], &laid.rects[3]);
        let (x0, w) = (12, 1000 - 24);
        assert_eq!((top.x, top.w, top.h), (x0, w as u32, 1), "the width uncapped");
        assert_eq!((right.x, right.w), (x0 + w - 1, 1));
        let first = |item: usize| laid.lines.iter().find(|ln| ln.src_item == item).expect("the item lays");
        let before = first(0);
        assert_eq!(top.y, before.y + before.h + 2);
        let one = first(1);
        assert_eq!(one.y, top.y + 1 + 2);
        assert_eq!(one.segs[0].x, x0 + 1 + 8);
        let empty = first(2);
        assert!(empty.h > 0, "the legacy empty line is a line box");
        assert_eq!(empty.y, one.y + one.h + 2);
        let long: Vec<_> = laid.lines.iter().filter(|ln| ln.src_item == 3).collect();
        assert_eq!(long[0].y, empty.y + empty.h + 2);
        let inner_right = x0 + w - 1 - 8;
        assert!(long.len() > 2, "the long word breaks");
        for ln in &long[..long.len() - 1] {
            assert_eq!(ln.segs[0].x, x0 + 1 + 8);
            assert!(broken_at(ln, inner_right), "broken at the inner edge: {}", ln.segs.last().unwrap().x_end);
        }
        let last = long.last().unwrap();
        assert_eq!(bottom.y, last.y + last.h + 2);
        assert_eq!(first(4).y, bottom.y + 1 + 2);
    }

    /// Two asides back to back are two frames, a `pre`'s margin apart; an
    /// aside's empty line never bridges into the next one.
    #[test]
    fn two_asides_back_to_back_are_two_frames() {
        let s = inst_sheet(1440);
        let build = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            wire::open(buf, BOp::Aside, &[]);
            buf.extend_from_slice(b"one\n");
            wire::close(buf, BOp::Aside);
            buf.extend_from_slice(b"\n");
            wire::open(buf, BOp::Aside, &[]);
            buf.extend_from_slice(b"two\n");
            wire::close(buf, BOp::Aside);
            wire::close(buf, BOp::Zone);
        };
        let t = inst_transcript(s.theme.terminal, build);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 1000, &s, &mut g);
        assert_eq!(laid.rects.len(), 8, "two frames");
        let (first_bottom, second_top) = (&laid.rects[1], &laid.rects[4]);
        assert_eq!(laid.rects[0].y, 0, "the first child's margin is dropped");
        assert_eq!(second_top.y, first_bottom.y + 1 + 18, "a pre's margin between the frames");
        let empty = laid.lines.iter().find(|l| l.src_item == 1).expect("the empty line lays");
        assert!(empty.y > first_bottom.y && empty.y <= second_top.y, "the empty line is in neither frame");
    }

    fn inline_image_in(buf: &mut Vec<u8>, aside: bool) {
        wire::open(buf, BOp::Zone, &[("k", "output")]);
        if aside {
            wire::open(buf, BOp::Aside, &[]);
        }
        buf.extend_from_slice(b"one\n");
        let refv = "0000000000000000000000000000000e";
        wire::open(buf, BOp::Obj, &[("type", "inline-image"), ("ref", refv)]);
        buf.extend_from_slice(b"picture");
        wire::close(buf, BOp::Obj);
        buf.extend_from_slice(b"\n");
        if aside {
            wire::close(buf, BOp::Aside);
        }
        wire::close(buf, BOp::Zone);
    }

    /// An inline image in an aside is letterboxed into the frame's inner
    /// width and centred there, never laid across its hairlines. The control,
    /// one variable away: the same image outside an aside spans the page
    /// between its pads.
    #[test]
    fn an_inline_image_in_an_aside_stays_inside_its_frame() {
        let s = inst_sheet(1440);
        let mut media = crate::inlinecache::InlineCache::new(1 << 26);
        // Wider than any frame, so it takes the whole width it is given.
        assert!(media.insert(0xe, 4000, 100, alloc::vec![0xFF00_00FF; 4000 * 100]).is_some());
        let mut g = gs();
        let t = inst_transcript(s.theme.terminal, |b| inline_image_in(b, true));
        let laid = layout_block_media(&t.frozen_blocks()[0], 1000, &s, &mut g, Some(&media));
        assert_eq!(laid.images.len(), 1, "the picture resolves");
        assert_eq!(laid.rects.len(), 4, "one frame");
        let (bottom, left, right) = (&laid.rects[1], &laid.rects[2], &laid.rects[3]);
        let img = &laid.images[0];
        let (iw, ih) = laid.image_size(img);
        assert_eq!(img.x, left.x + 1 + 17, "the hairline, then 17 in");
        assert_eq!(img.x + iw as i32, right.x - 17, "17 in from the right hairline");
        assert!(bottom.y >= img.y + ih as i32 + 15, "the frame closes below it");

        let t = inst_transcript(s.theme.terminal, |b| inline_image_in(b, false));
        let laid = layout_block_media(&t.frozen_blocks()[0], 1000, &s, &mut g, Some(&media));
        assert!(laid.rects.is_empty(), "no frame");
        let img = &laid.images[0];
        assert_eq!((img.x, laid.image_size(img).0 as i32), (43, 1000 - 2 * 43), "the page between its pads");
    }

    /// A cached picture is resampled once however many rows name it: one obj
    /// held open over 2,000 lines shows the picture on every line, lays one
    /// raster, and puts one copy in the frame's blob table. A copy per row let
    /// one pane's output multiply the compositor's memory by its row count.
    #[test]
    fn a_picture_named_by_many_rows_is_laid_once() {
        let s = inst_sheet(1440);
        let mut media = crate::inlinecache::InlineCache::new(1 << 26);
        assert!(media.insert(0xe, 64, 64, alloc::vec![0xFF00_00FF; 64 * 64]).is_some());
        let mut g = gs();
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            let refv = "0000000000000000000000000000000e";
            wire::open(b, BOp::Obj, &[("type", "inline-image"), ("ref", refv)]);
            for _ in 0..2000 {
                b.extend_from_slice(b"x\n");
            }
            wire::close(b, BOp::Obj);
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block_media(&t.frozen_blocks()[0], 1000, &s, &mut g, Some(&media));
        assert_eq!(laid.images.len(), 2000, "every row shows the picture");
        assert_eq!(laid.blobs.len(), 1, "one raster laid");
        assert_eq!(laid.blobs[0].argb.len(), 64 * 64, "at its native size");
        assert!(laid.images.iter().all(|i| i.blob == 0));
        assert_eq!(laid.image_size(&laid.images[0]), (64, 64));
        let mut cart = Cartoon::new();
        render_block(&mut cart, &laid, 0, &mut g);
        assert_eq!(cart.blobs.blobs.len(), 1, "one copy in the frame");
        let placed = cart.ops.iter().filter(|op| matches!(op, Op::Image { blob_id: 0, .. })).count();
        assert_eq!(placed, 2000, "and one placement per row");
    }

    /// One picture named on the page and again inside an aside, in one block,
    /// lays at the two widths it is given, and a second picture at the page's
    /// width lays its own: three rasters, each placement naming its own. A key
    /// without the size would show the page's raster inside the frame; one
    /// without the id, the first picture in the second's place.
    #[test]
    fn a_block_lays_one_raster_per_picture_and_width() {
        let s = inst_sheet(1440);
        let mut media = crate::inlinecache::InlineCache::new(1 << 26);
        assert!(media.insert(0xe, 4000, 100, alloc::vec![0xFF00_00FF; 4000 * 100]).is_some());
        assert!(media.insert(0xf, 4000, 100, alloc::vec![0xFFFF_0000; 4000 * 100]).is_some());
        let mut g = gs();
        let pic = |b: &mut Vec<u8>, refv: &str| {
            wire::open(b, BOp::Obj, &[("type", "inline-image"), ("ref", refv)]);
            b.extend_from_slice(b"picture");
            wire::close(b, BOp::Obj);
            b.extend_from_slice(b"\n");
        };
        let (e, f) = ("0000000000000000000000000000000e", "0000000000000000000000000000000f");
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            pic(b, e);
            wire::open(b, BOp::Aside, &[]);
            pic(b, e);
            wire::close(b, BOp::Aside);
            pic(b, f);
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block_media(&t.frozen_blocks()[0], 1000, &s, &mut g, Some(&media));
        assert_eq!(laid.images.len(), 3, "every placement resolves");
        assert_eq!(laid.blobs.len(), 3, "one raster per picture and width");
        let [page, framed, other] = [0, 1, 2].map(|i| &laid.images[i]);
        assert_eq!(laid.image_size(page).0, 1000 - 2 * 43, "the page between its pads");
        assert!(laid.image_size(framed).0 < laid.image_size(page).0, "the frame's is narrower");
        assert_eq!(laid.image_size(other), laid.image_size(page), "the second picture, at the page's width");
        assert_eq!(laid.blobs[page.blob].argb[0], 0xFF00_00FF);
        assert_eq!(laid.blobs[other.blob].argb[0], 0xFFFF_0000, "shows its own pixels");
    }

    /// 7.3's default inks by role under Instrument; an explicit SGR colour
    /// and the object colour stand in both profiles.
    #[test]
    fn the_default_inks_follow_the_role_under_instrument() {
        let s = inst_sheet(1280);
        let t = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "prompt")]);
            buf.extend_from_slice(b"~ > ls\n");
            wire::close(buf, BOp::Zone);
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            hdr(buf, "2", "Head");
            em(buf, "strong", "strong");
            em(buf, "dim", "dim");
            em(buf, "emph", "emph");
            wire::open(buf, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
            buf.extend_from_slice(b"obj");
            wire::close(buf, BOp::Obj);
            buf.extend_from_slice(b" plain \x1b[31mred\x1b[0m\n");
            wire::close(buf, BOp::Zone);
        });
        let mut g = gs();
        let blocks = t.frozen_blocks();
        let prompt = layout_block(&blocks[0], 600, &s, &mut g);
        assert!(prompt.lines[0].segs.iter().all(|sg| sg.color == s.inst.text && sg.face == FACE_SANS && sg.px == 15.0), "the prompt's input is `text` at the body size");
        let doc = layout_block(&blocks[1], 600, &s, &mut g);
        assert_eq!(doc.lines[0].segs[0].color, s.inst.text, "a heading");
        let segs = &doc.lines[1].segs;
        let by = |i: usize| (segs[i].color, segs[i].face);
        assert_eq!(by(0), (s.inst.text, FACE_BODY_BOLD), "strong");
        assert_eq!(by(1), (s.inst.dim, FACE_SANS), "dim");
        assert_eq!(by(2), (s.inst.body_text, FACE_HEADING_ITALIC), "emph: the Regular Italic in body ink");
        assert_eq!(by(3), (s.obj, FACE_SANS), "an object keeps the object colour");
        assert_eq!(by(4), (s.inst.body_text, FACE_SANS), "plain prose");
        let red = segs.last().unwrap();
        assert_eq!(red.color, s.theme.terminal.ansi[1], "an explicit SGR colour (ANSI red) stands");
    }

    /// The golden's text lines (matrix-carbon-1440x900-s100-baseDpr1,
    /// geometry-styles.json textLines): the SPAN of each visual line -- the
    /// last fragment's right minus the first's left -- NOT the sum of the
    /// fragment widths, which Blink floors and ceils to 1/64 px per
    /// character (+1.44 px over the 94-character paragraph line). Regular
    /// 15 for prose and list items, Medium 17 for the H2, Medium 34 at
    /// -0.025 em for the H1: (face, px, tracking em, text, span px).
    const GOLDEN_SPANS: &[(u8, f32, f32, &str, f32)] = &[
        (FACE_SANS_MEDIUM, 34.0, -0.025, "Compositor geometry should remain legible", 644.750),
        (FACE_SANS_MEDIUM, 34.0, -0.025, "under motion.", 207.719),
        (FACE_SANS, 15.0, 0.0, "The layout is a recursive tree of splits. Leaves own ordered tile stacks; every leaf maintains", 606.359),
        (FACE_SANS_MEDIUM, 17.0, 0.0, "Resize constraints", 141.969),
        (FACE_SANS, 15.0, 0.0, "Reserve the header budget before allocating body height.", 384.438),
        (FACE_SANS, 15.0, 0.0, "Clamp each pane to its minimum usable dimension.", 346.719),
        (FACE_SANS, 15.0, 0.0, "Keep divider movement continuous and reversible.", 340.297),
        (FACE_SANS_MEDIUM, 34.0, -0.025, "Hard geometry, quiet surfaces.", 453.500),
        (FACE_SANS, 15.0, 0.0, "The divider network is the workspace chassis. Its intersections are small joints; its lines", 586.062),
        (FACE_SANS, 15.0, 0.0, "remain visible without demanding attention.", 296.219),
        (FACE_SANS_MEDIUM, 17.0, 0.0, "Visual hierarchy", 124.719),
        (FACE_SANS, 15.0, 0.0, "Pane focus is a structural state, not decoration.", 315.625),
        (FACE_SANS, 15.0, 0.0, "Expanded content becomes fractionally brighter.", 325.859),
        (FACE_SANS, 15.0, 0.0, "Amber means action, focus, or attention\u{2014}nothing else.", 366.875),
    ];

    /// I-5d: the sheet switches kerning and tracks the H1 by profile --
    /// both off under legacy (the fingerprints stand), both on under
    /// Instrument (7.2, 7.5).
    #[test]
    fn the_sheet_kerns_and_tracks_the_h1_under_instrument_only() {
        let d = daylight_sheet(100);
        assert!(!d.kerning);
        assert_eq!(d.hdr_track, [0.0; 3]);
        let s = inst_sheet(1440);
        assert!(s.kerning);
        assert_eq!(s.hdr_track, [-0.025, 0.0, 0.0]);
        assert!(s.hang_spaces);
        assert!(!d.hang_spaces);
        assert_eq!(hdr_track_fx(&s, 1, 34.0), -218, "34 x -0.025 x 256 = -217.6");
        assert_eq!(hdr_track_fx(&s, 2, 17.0), 0);
        assert_eq!(hdr_track_fx(&s, 0, 15.0), 0);
        assert_eq!(hdr_track_fx(&d, 1, 17.5), 0);
    }

    /// 7.5 (I-5d): with kerning on, the sub-pixel pen measures every golden
    /// line to the browser's span within a quarter pixel (the per-glyph
    /// 1/256 rounding over up to 94 glyphs) -- HarfBuzz's `kern` through
    /// read-fonts, the H1 tracked. The control, one variable away: unkerned,
    /// the widest miss is over a pixel; untracked, the H1 misses by 35.
    #[test]
    fn the_goldens_lines_measure_the_browsers_spans_with_kerning_on() {
        let mut g = gs();
        assert!(g.set_kerning(true));
        let mut unkerned_gap = 0.0f32;
        // The control is PER LINE (r2 A-F10): a line whose unkerned width
        // also lands inside the tolerance proves nothing about kerning.
        // Ten of the fourteen discriminate (misses 0.35 .. 1.95 px); the
        // four that do not (0.24, 0.13, 0.07, 0.03 px -- the H1's own line
        // among them) witness the faces and the tracking only.
        let mut discriminating = 0usize;
        for &(face, px, track, text, span) in GOLDEN_SPANS {
            let w = run_width_fx(&mut g, face, px, track, text.chars()) as f32 / 256.0;
            assert!((w - span).abs() < 0.25, "{text:?}: {w} vs the browser's {span}");
            g.set_kerning(false);
            let u = run_width_fx(&mut g, face, px, track, text.chars()) as f32 / 256.0;
            g.set_kerning(true);
            let miss = (u - span).abs();
            if miss >= 0.25 {
                discriminating += 1;
            }
            unkerned_gap = unkerned_gap.max(miss);
        }
        assert_eq!(discriminating, 10, "ten lines must miss the tolerance unkerned (max unkerned miss {unkerned_gap})");
        assert!(unkerned_gap > 1.0, "kerning must matter to at least one line or this proves nothing (max unkerned miss {unkerned_gap})");
        let w0 = run_width_fx(&mut g, FACE_SANS_MEDIUM, 34.0, 0.0, "Compositor geometry should remain legible".chars()) as f32 / 256.0;
        assert!((w0 - 644.750).abs() > 30.0, "untracked H1 {w0}");
    }

    /// The golden's H1 wraps after "legible" at the pane's 647 px measure
    /// (733 wide, 43 of padding a side): 644.75 fits and "under" does not.
    /// Untracked and unkerned the same words are 679.8 wide and wrap a
    /// word earlier -- the browser's wrap point needs both, AND the space
    /// after "legible" left to hang (644.75 + a space is 652: a rule that
    /// fits the space wraps the word, which this test found). The
    /// paragraph wraps after "maintains" as the golden does.
    #[test]
    fn the_goldens_h1_and_paragraph_wrap_where_the_browser_wraps() {
        let s = inst_sheet(1440);
        let t = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            hdr(buf, "1", "Compositor geometry should remain legible under motion.");
            buf.extend_from_slice(b"The layout is a recursive tree of splits. Leaves own ordered tile stacks; every leaf maintains exactly one expanded tile.\n");
            wire::close(buf, BOp::Zone);
        });
        let line_text = |l: &LaidLine| -> String { l.glyphs.iter().map(|r| r.ch).collect() };
        let mut g = gs();
        g.set_kerning(true);
        let laid = layout_block(&t.frozen_blocks()[0], 733, &s, &mut g);
        let texts: Vec<String> = laid.lines.iter().map(line_text).collect();
        assert_eq!(texts[0].trim_end(), "Compositor geometry should remain legible", "{texts:?}");
        assert_eq!(texts[1].trim_end(), "under motion.");
        assert_eq!(texts[2].trim_end(), "The layout is a recursive tree of splits. Leaves own ordered tile stacks; every leaf maintains");
        assert!(texts[3].starts_with("exactly one"), "{texts:?}");
        // The H1's laid width is the run measure's to the pixel (the lay
        // and the measure share one accumulator), and the browser's span
        // plus the hanging space (7.65 px at Medium 34 with the tracking).
        let h1 = &laid.lines[0].segs;
        let w = h1.last().unwrap().x_end - h1[0].x;
        let measured = run_width_fx(&mut g, FACE_SANS_MEDIUM, 34.0, -0.025, "Compositor geometry should remain legible ".chars())
            .div_euclid(GlyphSource::PEN_SCALE);
        assert_eq!(w, measured, "the lay disagrees with the measure");
        assert!((6..=9).contains(&(w - 645)), "H1 laid {w} px wide: 644.75 plus the hanging space");
        // The control: untracked and unkerned, the H1 wraps a word earlier.
        let mut plain = inst_sheet(1440);
        plain.hdr_track = [0.0; 3];
        let mut g0 = gs();
        let laid0 = layout_block(&t.frozen_blocks()[0], 733, &plain, &mut g0);
        assert_eq!(line_text(&laid0.lines[0]).trim_end(), "Compositor geometry should remain");
    }

    /// 7.4 (I-5c): the producer's prompt inks stand under the Instrument
    /// table -- an explicit SGR colour on a prompt run is never re-inked by
    /// the role default, so the session's `λ` (amber), the cwd
    /// (terminal_path) and the `⊢` (secondary) reach the pixels as the
    /// export named them, the input after the delimiter in the role's `text`,
    /// all at the body size on the Sans.
    #[test]
    fn the_producers_prompt_inks_pass_through_the_instrument_table() {
        let s = inst_sheet(1280);
        let (a, p, d) = (s.inst.amber, s.inst.terminal_path, s.inst.secondary);
        let sgr = |c: u32| alloc::format!("\x1b[38;2;{};{};{}m", (c >> 16) & 0xFF, (c >> 8) & 0xFF, c & 0xFF);
        let line = alloc::format!(
            "{}\u{3bb} \x1b[0m{}~/src\x1b[0m{} \u{22a2} \x1b[0mls -l\n",
            sgr(a),
            sgr(p),
            sgr(d)
        );
        let t = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "prompt")]);
            buf.extend_from_slice(line.as_bytes());
            wire::close(buf, BOp::Zone);
        });
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 600, &s, &mut g);
        let segs = &laid.lines[0].segs;
        let inks: Vec<u32> = segs.iter().map(|sg| sg.color).collect();
        assert_eq!(inks, alloc::vec![a, p, d, s.inst.text], "lambda, path, delimiter, input");
        assert!(segs.iter().all(|sg| sg.face == FACE_SANS && sg.px == 15.0), "the body size on the Sans");
        assert!(segs[0].x_end <= segs[1].x && segs[1].x_end <= segs[2].x, "left to right");
        assert_ne!(a, s.ink_prompt, "the amber is not the prompt role's default (else this proves nothing)");
    }

    /// A line has a bound on its runs (`RUN_PX`) whatever they are: inline code beside plain text, an
    /// object of a prompt beside plain text, two objects in turn, one with pads in two colours; it has no more
    /// letters than pixels, however many of its spaces hang, and so many marks beside all of that; and what it
    /// takes fits the ballast.
    #[test]
    fn a_line_has_a_bound_on_its_runs_whatever_they_are() {
        let (w, h) = (1272i32, 240i32);
        let may = (w * h / 2 * 3) as isize;
        let obj = |b: &mut Vec<u8>, at: &str, ch: char| {
            wire::open(b, BOp::Obj, &[("type", "path"), ("ref", at)]);
            b.extend_from_slice(alloc::format!("{ch}").as_bytes());
            wire::close(b, BOp::Obj);
        };
        let (mut full, mut marked) = (0, Vec::new());
        for sheet in [inst_sheet(1280), daylight_sheet(100)] {
            for ch in ['\u{200b}', '\u{200a}', 'i', ' '] {
                for kind in ["code", "object", "objects", "padded", "blanks", "marks"] {
                    let output = matches!(kind, "code" | "padded" | "blanks" | "marks");
                    let t = inst_transcript(sheet.theme.terminal, |b| {
                        wire::open(b, BOp::Zone, &[("k", if output { "output" } else { "prompt" })]);
                        for _ in 0..if output { 12 } else { 1 } {
                            if output {
                                em(b, "strong", "p");
                            }
                            if kind == "padded" {
                                wire::open(b, BOp::Obj, &[("type", "path"), ("ref", "/a")]);
                            }
                            if kind == "marks" {
                                // As many runs as a line may have, of no width; marks; and words to its end, for
                                // one without a space would leave the line.
                                for c in 0..w / RUN_PX {
                                    b.extend_from_slice(alloc::format!("\x1b[3{}m\u{200b}", c % 2 + 1).as_bytes());
                                }
                                b.extend_from_slice(alloc::format!("{ch}{}", "\u{301}".repeat(1500)).as_bytes());
                                b.extend_from_slice("iiiiiiiii ".repeat(70).as_bytes());
                                b.extend_from_slice(b"\x1b[0m");
                            }
                            for c in 0..if kind == "marks" { 0 } else { 4000 } {
                                match (kind, c % 2) {
                                    ("padded", _) => b.extend_from_slice(
                                        alloc::format!("\x1b[3{}m{ch}", c % 2 + 1).as_bytes(),
                                    ),
                                    ("blanks", _) => b.push(b' '),
                                    ("code", 0) => em(b, "code", &alloc::format!("{ch}")),
                                    ("object", 0) | ("objects", 0) => obj(b, "/a", ch),
                                    ("objects", _) => obj(b, "/b", ch),
                                    _ => b.extend_from_slice(alloc::format!("{ch}").as_bytes()),
                                }
                            }
                            if kind == "padded" {
                                b.extend_from_slice(b"\x1b[0m");
                                wire::close(b, BOp::Obj);
                            }
                            b.extend_from_slice(b"\n");
                        }
                        wire::close(b, BOp::Zone);
                    });
                    let mut g = gs();
                    let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the lines");
                    let end = layout_view(block, w, &sheet, &mut g, None, View::NONE, None).height;
                    let view = View::Rows(end - h, end);
                    let (laid, took, _) =
                        crate::short::peak(|| layout_view(block, w, &sheet, &mut g, None, view, None));
                    let most = laid.lines.iter().map(|l| l.segs.len()).max().unwrap_or(0);
                    assert!(most as i32 <= w / RUN_PX + 2, "{kind} of {ch:?}: {most} runs on a line");
                    let letters = laid.lines.iter().map(|l| l.glyphs.len()).max().unwrap_or(0);
                    assert!(letters as i32 <= w, "{kind} of {ch:?}: {letters} letters on a line");
                    assert!(took <= may, "{kind} of {ch:?}: {took} bytes, not {may}");
                    full += usize::from(most as i32 >= w / RUN_PX);
                    let marks = |l: &LaidLine| l.glyphs.iter().filter(|g| g.ch == '\u{301}').count();
                    if kind == "marks" {
                        let of = |l: &LaidLine| (l.segs.len(), marks(l), l.glyphs.len());
                        marked.push((ch, laid.lines.iter().map(of).max().unwrap_or_default(), took));
                    }
                }
            }
        }
        let both = marked.iter().filter(|(_, (runs, marks, _), _)| *runs as i32 >= w / RUN_PX && *marks > 300).count();
        assert_eq!(both, 8, "premise: {both} have a full line with marks: {marked:?}");
        assert!(full >= 12, "premise: {full} have a line with as many runs as one may have");
    }

    /// So has a table's row: cells whose pads are in no column's width, and the cells of a pair list that are
    /// longer than their group, which lie over one another.
    #[test]
    fn a_tables_row_has_the_same_bound() {
        const ROWS: usize = 16;         // more than the view shows
        let (w, h) = (1272i32, 240i32);
        let may = (w * h / 2 * 3) as isize;
        let pairs = "lr".repeat(8);
        let (mut full, mut many, mut seen) = (0, 0, Vec::new());
        for sheet in [inst_sheet(1280), daylight_sheet(100)] {
            for (cols, cells, ch, n, looks) in
                [("l", 200, '\u{200b}', 80, 2), (&pairs[..], 16, 'i', 340, 2), (&pairs[..], 16, 'i', 340, 1)]
            {
                let t = inst_transcript(sheet.theme.terminal, |b| {
                    wire::open(b, BOp::Zone, &[("k", "output")]);
                    wire::open(b, BOp::Table, &[("cols", cols)]);
                    for _ in 0..ROWS {
                        wire::open(b, BOp::Row, &[]);
                        for _ in 0..cells {
                            wire::open(b, BOp::Cell, &[]);
                            wire::open(b, BOp::Obj, &[("type", "path"), ("ref", "/a")]);
                            for c in 0..n {
                                b.extend_from_slice(alloc::format!("\x1b[3{}m{ch}", c % looks + 1).as_bytes());
                            }
                            b.extend_from_slice(b"\x1b[0m");
                            wire::close(b, BOp::Obj);
                            wire::close(b, BOp::Cell);
                        }
                        wire::close(b, BOp::Row);
                        b.extend_from_slice(b"\n");
                    }
                    wire::close(b, BOp::Table);
                    wire::close(b, BOp::Zone);
                });
                let mut g = gs();
                let block = t.frozen_blocks().iter().find(|b| !b.items.is_empty()).expect("the table");
                assert!(block.items.iter().any(|i| matches!(i, Item::Table(t) if t.rows.len() == ROWS)), "premise: a table");
                let end = layout_view(block, w, &sheet, &mut g, None, View::NONE, None).height;
                let view = View::Rows(end - h, end);
                let (laid, took, _) =
                    crate::short::peak(|| layout_view(block, w, &sheet, &mut g, None, view, None));
                let runs = laid.lines.iter().map(|l| l.segs.len()).max().unwrap_or(0) as i32;
                let letters = laid.lines.iter().map(|l| l.glyphs.len()).max().unwrap_or(0) as i32;
                assert!(runs <= w / RUN_PX + 2, "{runs} runs in a row of {ch:?}");
                assert!(letters <= w, "{letters} letters in a row of {ch:?}");
                assert!(took <= may, "{took} bytes for rows of {ch:?}, not {may}");
                full += usize::from(runs >= w / RUN_PX);
                many += usize::from(letters == w);
                seen.push((runs, letters));
            }
        }
        assert!(full >= 2 && many >= 2, "premise: {full} have a row with as many runs, {many} with as many letters: {seen:?}");
    }

    /// A mark has no width and is drawn over the letter before it; only so many are.
    #[test]
    fn a_mark_shows_over_its_letter() {
        let s = inst_sheet(1280);
        let mut g = gs();
        assert_eq!(g.advance_fx(s.face_body, s.body_px, '\u{301}'), Some(0), "premise: no width");
        let mut lay = |text: &str| {
            let t = inst_transcript(s.theme.terminal, |b| {
                wire::open(b, BOp::Zone, &[("k", "output")]);
                em(b, "strong", "p");
                b.extend_from_slice(text.as_bytes());
                b.extend_from_slice(b"\n");
                wire::close(b, BOp::Zone);
            });
            layout_block(&t.frozen_blocks()[0], 600, &s, &mut g)
        };
        let (bare, marked) = (lay("cafe x"), lay("cafe\u{301} x"));
        let letters = |l: &LaidBlock| l.lines[0].glyphs.iter().map(|g| g.ch).collect::<String>();
        assert_eq!(letters(&bare), "pcafe x");
        assert_eq!(letters(&marked), "pcafe\u{301} x");
        let end = |l: &LaidBlock| l.lines[0].segs.last().map(|r| r.x_end);
        assert_eq!(end(&bare), end(&marked), "and it moves nothing");
        let many = lay(&alloc::format!("e{}", "\u{301}".repeat(3000)));
        let shown = many.lines[0].glyphs.iter().filter(|g| g.ch == '\u{301}').count();
        assert_eq!(shown, 600 / MARK_PX as usize, "the marks that show");
        let two = lay(&alloc::format!("e{}\ncafe\u{301}", "\u{301}".repeat(3000)));
        assert_eq!(two.lines[1].glyphs.iter().map(|g| g.ch).collect::<String>(), "cafe\u{301}", "each line has its own");
    }

    /// Spaces that hang past the tile are the line's, each with its column, and the word after them begins
    /// the next line.
    #[test]
    fn spaces_that_hang_past_the_tile_keep_their_columns() {
        let s = inst_sheet(1280);
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            em(b, "strong", "p");
            b.extend_from_slice(alloc::format!("one{}two\n", " ".repeat(900)).as_bytes());
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block(&t.frozen_blocks()[0], 300, &s, &mut gs());
        assert_eq!(laid.lines.len(), 2, "two lines");
        assert_eq!(laid.lines[0].cols(), 0..904, "the spaces are the first one's");
        assert!(laid.lines[0].glyphs.len() < 150, "{} letters", laid.lines[0].glyphs.len());
        assert!(laid.lines[0].x_of(903).is_some_and(|x| x >= 300), "past the tile");
        assert_eq!(laid.lines[1].glyphs.iter().map(|g| g.ch).collect::<String>(), "two");
        assert_eq!(laid.lines[1].cols(), 904..907);
    }

    /// Past that bound a run wears what the one before it does to the end of the line and no further, and
    /// what follows belongs to nobody else's object.
    #[test]
    fn a_borrowed_look_ends_with_the_line() {
        let s = inst_sheet(1280);
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            em(b, "strong", "p");
            for c in 0..200 {
                b.extend_from_slice(["\x1b[31m\u{200b}", "\x1b[32m\u{200b}"][c % 2].as_bytes());
            }
            b.extend_from_slice(b"\x1b[0m");
            b.extend_from_slice("word ".repeat(40).as_bytes());
            b.extend_from_slice(b"\n");
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block(&t.frozen_blocks()[0], 300, &s, &mut gs());
        let looks = |l: &LaidLine| l.segs.last().map(|r| (r.color, r.face, r.px)).expect("a run");
        let (first, second) = (looks(&laid.lines[0]), looks(&laid.lines[1]));
        assert!(laid.lines[0].segs.len() >= 100, "premise: a full line");
        assert_ne!(first.0, s.ink_prose, "premise: the words there wear the last colour");
        assert_eq!(second, (s.ink_prose, s.face_body, s.body_px), "and their own on the next line");

        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "prompt")]);
            for c in 0..200 {
                wire::open(b, BOp::Obj, &[("type", "path"), ("ref", ["/a", "/b"][c % 2])]);
                b.extend_from_slice("\u{200b}".as_bytes());
                wire::close(b, BOp::Obj);
            }
            b.extend_from_slice(b"plain\n");
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block(&t.frozen_blocks()[0], 300, &s, &mut gs());
        let segs = &laid.lines[0].segs;
        assert!(segs.len() >= 100 && segs[0].obj != 0 && segs[0].obj != segs[1].obj, "premise: objects in turn");
        let word = segs.last().expect("the word");
        assert!(word.x_end - word.x > 10 && word.obj == 0, "the word is no object's");

        // An object with a chip has neither it nor its pads past the bound, and both again on the next line.
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            wire::open(b, BOp::Obj, &[("type", "path"), ("ref", "/a")]);
            for c in 0..200 {
                b.extend_from_slice(["\x1b[31m ", "\x1b[32m "][c % 2].as_bytes());
            }
            b.extend_from_slice("word ".repeat(200).as_bytes());
            wire::close(b, BOp::Obj);
            b.extend_from_slice(b"\x1b[0m\n");
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block(&t.frozen_blocks()[0], 1200, &s, &mut gs());
        let runs = |l: usize| &laid.lines[l].segs;
        assert!(runs(0).len() >= 200 && runs(0).iter().all(|r| r.chrome == CHROME_OBJ), "premise: chips");
        let next = &runs(1)[0];
        assert_eq!((next.chrome, next.obj != 0), (CHROME_OBJ, true), "its own look on the next line");
        assert_eq!(next.x, runs(0)[0].x, "and its pad");
        let laid = layout_block(&t.frozen_blocks()[0], 300, &s, &mut gs());
        let full = laid.lines.iter().position(|l| l.segs.len() as i32 >= 300 / RUN_PX).expect("premise: a full line");
        let (last, next) = (laid.lines[full].segs.last().expect("a run"), &laid.lines[full + 1].segs[0]);
        assert_eq!((last.chrome, last.obj), (CHROME_NONE, 0), "nothing of it past the bound");
        assert_eq!((next.chrome, next.obj != 0), (CHROME_OBJ, true), "its own look after the full line");
        assert_eq!(next.x, laid.lines[0].segs[0].x, "and its pad");
    }

    /// Hair spaces have a width, if not a pixel, and a line of them ends where any other does; what has
    /// none adds nothing to a measured width, tracked or not.
    #[test]
    fn slivers_are_measured_as_they_are_laid() {
        let s = inst_sheet(1280);
        let t = inst_transcript(s.theme.terminal, |b| {
            wire::open(b, BOp::Zone, &[("k", "output")]);
            em(b, "strong", "p");
            b.extend_from_slice("\u{200a}".repeat(3000).as_bytes());
            b.extend_from_slice(b"end\n");
            wire::close(b, BOp::Zone);
        });
        let laid = layout_block(&t.frozen_blocks()[0], 300, &s, &mut gs());
        assert!(laid.lines.len() > 3, "{} lines", laid.lines.len());
        for l in &laid.lines {
            for r in &l.segs {
                assert!(r.x_end <= 300, "a run ends at {}", r.x_end);
            }
        }
        let mut g = gs();
        let mut width = |t: &str| run_width_fx(&mut g, s.face_body, 32.0, -0.025, t.chars());
        assert_eq!(width("n\u{ad}n\u{200b}n"), width("nnn"));
        assert!(width("nnn") < 3 * width("n") + 1, "premise: a width");
    }

    /// 7.2: an SGR italic takes the true Italic cell in a mono run and the
    /// italic face on an annotated proportional run -- under Instrument;
    /// legacy never read the attribute (byte-pinned).
    #[test]
    fn sgr_italic_takes_the_italic_faces_under_instrument_only() {
        let s = inst_sheet(1280);
        let build = |buf: &mut Vec<u8>| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            wire::open(buf, BOp::Pre, &[]);
            buf.extend_from_slice(b"\x1b[3mcomment\x1b[0m code\n");
            wire::close(buf, BOp::Pre);
            wire::open(buf, BOp::Obj, &[("type", "path"), ("ref", "/x")]);
            buf.extend_from_slice(b"\x1b[3mslanted\x1b[0m");
            wire::close(buf, BOp::Obj);
            buf.extend_from_slice(b"\n");
            wire::close(buf, BOp::Zone);
        };
        let t = inst_transcript(s.theme.terminal, build);
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 600, &s, &mut g);
        assert_eq!(laid.lines[0].segs[0].face, FACE_MONO_ITALIC, "the Italic cell");
        assert_eq!(laid.lines[0].segs[1].face, FACE_MONO, "the Regular cell beside it");
        assert_eq!(laid.lines[0].segs[0].px, laid.lines[0].segs[1].px, "one cell, two faces");
        assert_eq!(laid.lines[1].segs[0].face, FACE_HEADING_ITALIC, "the annotated run's italic");
        let l = daylight_sheet(100);
        let t = inst_transcript(daylight(), build);
        let legacy = layout_block(&t.frozen_blocks()[0], 600, &l, &mut g);
        assert_eq!(legacy.lines[0].segs[0].face, FACE_MONO);
        assert_eq!(legacy.lines[1].segs[0].face, FACE_BODY);
    }

    /// A caret resting on the paragraph break (a blank row of the live
    /// grid in a document zone) keeps the body's pitch under Instrument;
    /// the line itself stays zero-height.
    #[test]
    fn a_caret_on_the_paragraph_break_keeps_the_bodys_pitch() {
        let s = inst_sheet(1280);
        let t = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            em(buf, "strong", "A");
            buf.extend_from_slice(b" line\n\n");
            wire::close(buf, BOp::Zone);
        });
        let mut g = gs();
        let laid = layout_block(&t.frozen_blocks()[0], 600, &s, &mut g);
        assert_eq!(laid.lines[1].h, 0);
        let (_, y, h) = caret_in_block(&laid, 1, usize::MAX, 0, &s);
        assert_eq!((y, h), (laid.lines[1].y, 24), "the caret box is the body pitch on a zero-height line");
        let (_, _, h0) = caret_in_block(&laid, 0, usize::MAX, 0, &s);
        assert_eq!(h0, laid.lines[0].h, "a laid line keeps its own box");
    }

    /// 7.5: H1, prose and the prompt wrap at the 720 measure; H2 and raw
    /// output run the width; the block gap is the paragraph margin, and a
    /// prompt runs straight into its output.
    #[test]
    fn h1_and_prose_cap_at_the_measure_while_h2_runs_the_width() {
        let long = "word ".repeat(80);
        let s = inst_sheet(1440);
        let t = inst_transcript(s.theme.terminal, |buf| {
            wire::open(buf, BOp::Zone, &[("k", "prompt")]);
            buf.extend_from_slice(b"~ > cat\n");
            wire::close(buf, BOp::Zone);
            wire::open(buf, BOp::Zone, &[("k", "output")]);
            hdr(buf, "1", &long);
            hdr(buf, "2", &long);
            buf.extend_from_slice(long.as_bytes());
            buf.extend_from_slice(b"\n");
            wire::close(buf, BOp::Zone);
        });
        let mut g = gs();
        let blocks = t.frozen_blocks();
        let laid = layout_block(&blocks[1], 1400, &s, &mut g);
        let cap_right = 43 + 720;
        let h1: Vec<&LaidLine> = laid.lines.iter().filter(|l| l.src_item == 0).collect();
        assert!(h1.len() > 1 && h1.iter().all(|l| l.segs.last().unwrap().x_end <= cap_right), "H1 wraps at the measure");
        let h2: Vec<&LaidLine> = laid.lines.iter().filter(|l| l.src_item == 1).collect();
        assert!(h2.iter().any(|l| l.segs.last().unwrap().x_end > cap_right), "H2 runs past it");
        assert!(h2.iter().all(|l| l.segs.last().unwrap().x_end <= 1400 - 43));
        let p: Vec<&LaidLine> = laid.lines.iter().filter(|l| l.src_item == 2).collect();
        assert!(p.len() > 1 && p.iter().all(|l| l.segs.last().unwrap().x_end <= cap_right), "prose wraps at the measure");
        assert_eq!(block_gap_between(BlockKind::Prompt, BlockKind::Output, &s), 0);
        assert_eq!(block_gap_between(BlockKind::Output, BlockKind::Output, &s), 15);
        assert_eq!(block_gap_between(BlockKind::Output, BlockKind::Prompt, &s), 15);
    }
}
