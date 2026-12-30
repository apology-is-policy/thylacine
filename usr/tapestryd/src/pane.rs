// The pane tree (Tapestry G-6; TAPESTRY.md sections 13-15 + 18.5) -- the
// i3 container model: ONE structural primitive (a container whose layout
// mode is split-h | split-v | tabbed | stacked), nestable, with leaves
// hosting surfaces. The screen is the root container; "tabs" and "splits"
// are modes of the same primitive, not levels.
//
// This module is the PURE tree: slots, structure, geometry, focus, and the
// text rendering. It knows surface INDICES but never touches the surface
// table, the GPU, or the 9P layer -- Comp (server.rs) orchestrates both
// sides and keeps them coherent (host/unhost return the affected surface
// so the caller can fix its side).
//
// Placement policy encoded here:
//   - split FLATTENS into a same-mode parent (sibling insert) and NESTS
//     under a different-mode one -- the tiling-standard shallow tree.
//   - a split focuses the NEW empty leaf: that is the auto-host targeting
//     mechanism (Comp hosts the next created surface into the focused
//     empty leaf).
//   - closing a leaf collapses single-child containers; the root pane is
//     never removed (an empty root leaf is the blank screen).
//   - pane PUBLIC ids are monotonic and never reused (the net-3d
//     discipline for free: a stale pane fid resolves to nothing).
//   - geometry, under the LEGACY profile: equal division (remainder to the
//     last child); the Daylight chrome ring per pane iff more than one pane
//     is visible (the single-fullscreen root leaf keeps the stage-0
//     borderless look). Under the INSTRUMENT profile (HALCYON-INSTRUMENT 5;
//     I-2): a weighted N-ary division with 7 px tracks between siblings,
//     every leaf a stack of one inside a 1 px frame with a 32 px header, a
//     stack's collapsed tiles given their header rects, the workspace
//     padded 3 inside the two rails the compositor carves off the display.
//     The two carves share nothing but the tree: the legacy one is
//     byte-identical to what it was before the profile existed.

use alloc::string::String;
use alloc::vec::Vec;

use libhalcyon::carve::{self, DEFAULT_WEIGHT};
use libhalcyon::instrument::Profile;
use libhalcyon::theme;

pub use libhalcyon::layout::MAX_PANES;

/// HALCYON-WORKSPACES 4 (the ratified bound; I-32): nine workspaces, because
/// Super+1..9 is the whole keyboard's worth and a client verb must not be
/// able to mint more. Workspaces PARTITION the `MAX_PANES` pool -- they never
/// enlarge it, so the resource floor is unchanged by this feature.
// r3 F4: the ONE definition lives in libhalcyon (which this crate and
// halcyond both link); re-exported so `pane::MAX_WORKSPACES` still names it.
pub use libhalcyon::layout::MAX_WORKSPACES;

// The blank/empty-pane fill moved to `Theme.blank` at HALCYON-THEME TH-2: it
// was the last chrome colour outside the token source, and a near-black hole
// is exactly what a light theme must be able to retint. Every chrome colour
// now reaches a painter through `Comp.theme`.

// The tab/stack indicator strip height (G-6c; glyph-free per D7 -- the
// compositor paints colored segments, never titles) is carved from the TOP
// of a tabbed/stacked container's rect: tabbed = ONE row divided into
// per-child segments; stacked = one full-width row PER child. The value is
// `Layout.metrics.tab_strip_h` -- `Metrics::at(scale)`, the single
// chrome-token source at the display's scale (HALCYON-SCALE 5).

#[derive(Clone, Copy, PartialEq)]
pub enum Dir {
    Left,
    Right,
    Up,
    Down,
}

impl Dir {
    pub fn parse(s: &str) -> Option<Dir> {
        match s {
            "left" => Some(Dir::Left),
            "right" => Some(Dir::Right),
            "up" => Some(Dir::Up),
            "down" => Some(Dir::Down),
            _ => None,
        }
    }
    fn horizontal(self) -> bool {
        matches!(self, Dir::Left | Dir::Right)
    }
    fn before(self) -> bool {
        matches!(self, Dir::Left | Dir::Up)
    }
}

#[derive(Clone, Copy, PartialEq)]
pub enum Mode {
    SplitH,
    SplitV,
    Tabbed,
    Stacked,
}

impl Mode {
    pub fn name(self) -> &'static str {
        match self {
            Mode::SplitH => "splith",
            Mode::SplitV => "splitv",
            Mode::Tabbed => "tabbed",
            Mode::Stacked => "stacked",
        }
    }
    /// The argument of the pane verb `split <h|v|stacked|tabbed>`.
    pub fn of_split_arg(s: &str) -> Option<Mode> {
        match s {
            "h" => Some(Mode::SplitH),
            "v" => Some(Mode::SplitV),
            "stacked" => Some(Mode::Stacked),
            "tabbed" => Some(Mode::Tabbed),
            _ => None,
        }
    }
    pub fn parse(s: &str) -> Option<Mode> {
        match s {
            "splith" => Some(Mode::SplitH),
            "splitv" => Some(Mode::SplitV),
            "tabbed" => Some(Mode::Tabbed),
            "stacked" => Some(Mode::Stacked),
            _ => None,
        }
    }
}

#[derive(Clone, Copy, PartialEq)]
pub enum Role {
    Content,
    Chrome,
    PinTarget,
    /// H-3c: the ephemeral verb menu (a SURFACE role only; never a pane's).
    Menu,
    /// H-3d: the screen-bottom status bar (a SURFACE role only): the one
    /// piece of chrome bound to the DISPLAY, not to a pane.
    Status,
    /// HALCYON-INSTRUMENT 8: the display-top rail (a SURFACE role only),
    /// the second piece of display-bound chrome; exists only under the
    /// Instrument profile, whose carve always reserves it.
    Rail,
}

impl Role {
    pub fn name(self) -> &'static str {
        match self {
            Role::Content => "content",
            Role::Chrome => "chrome",
            Role::PinTarget => "pin-target",
            Role::Menu => "menu",
            Role::Status => "status",
            Role::Rail => "rail",
        }
    }
    pub fn parse(s: &str) -> Option<Role> {
        match s {
            "content" => Some(Role::Content),
            "chrome" => Some(Role::Chrome),
            "pin-target" => Some(Role::PinTarget),
            "menu" => Some(Role::Menu),
            "status" => Some(Role::Status),
            "rail" => Some(Role::Rail),
            _ => None,
        }
    }
}

/// H-3d: what a `role=status` registration asks for. A struct rather than a
/// positional argument list because the two `bool`s and the four `u32`s are
/// mutually transposable and the compiler would not catch a swap: at the call
/// site each field is named, so `disp_w`/`disp_h` and the two principal bools
/// cannot be silently exchanged.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct StatusReq {
    /// A bar is already registered on this display.
    pub bar_registered: bool,
    pub w: u32,
    pub h: u32,
    pub disp_w: u32,
    pub disp_h: u32,
    /// The one vertical unit the strip occupies (`Metrics::status_h`).
    pub status_h: u32,
    /// At least one session connection is declared on this display.
    pub session_declared: bool,
    /// The requesting surface's owner is a session principal (i.e. not
    /// SYSTEM / NONE / INVALID).
    pub requester_is_session: bool,
}

/// The verdict on a status-bar registration.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum StatusAdmit {
    Admit,
    /// A bar already exists, or the geometry is not exactly the strip.
    Malformed,
    /// The display belongs to a declared session; a SYSTEM renderer may not
    /// take the slot.
    NotYours,
}

/// H-3d: whether a `role=status` surface may become THE display's status bar.
///
/// The second arm is the one worth having as a seam. Retiring the console's
/// bar when a session declares is necessary and NOT sufficient on its own:
/// the console observes the CLOSE, re-arms on the very relayout the retire
/// causes, and races the session for the slot it was just relieved of.
/// Whoever wins owns it, which makes "does the user have a status bar" a coin
/// toss. Refused here, the console stays bar-less while it is invisible and
/// re-mints from the relayout that foregrounds it at logout.
///
/// Pure over scalars, so the rule is testable without a compositor -- which
/// is the point: the fix this encodes landed at `9d5f38ee` with no witness of
/// any kind, host or guest.
pub fn admit_status_bar(r: &StatusReq) -> StatusAdmit {
    if r.bar_registered || r.w != r.disp_w || r.h != r.status_h || r.disp_h <= r.status_h {
        return StatusAdmit::Malformed;
    }
    if r.session_declared && !r.requester_is_session {
        return StatusAdmit::NotYours;
    }
    StatusAdmit::Admit
}

/// HALCYON-INSTRUMENT 8: what a `role=rail` registration asks for -- the
/// status bar's request with the profile beside it, since the top rail
/// exists only under Instrument (the legacy carve has no such strip and
/// `rail_h` is 0 there).
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct RailReq {
    /// A rail is already registered on this display.
    pub rail_registered: bool,
    pub w: u32,
    pub h: u32,
    pub disp_w: u32,
    pub disp_h: u32,
    /// The strip the carve reserves at the top (`Metrics::rail_h`; 0 under
    /// legacy, where no rail exists).
    pub rail_h: u32,
    /// The Instrument profile is in force.
    pub instrument: bool,
    pub session_declared: bool,
    pub requester_is_session: bool,
}

/// HALCYON-INSTRUMENT 8: whether a `role=rail` surface may become THE
/// display's top rail. The status bar's rule (`admit_status_bar`) with one
/// more malformed case: no rail under legacy -- refused as malformed (there
/// is no strip to be exactly), never as an authority question. The order
/// is the status bar's: geometry before ownership.
/// HALCYON-INSTRUMENT 10: the divider drag glow's geometry and values.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct TrackGlow {
    pub x: i32,
    pub y: i32,
    pub w: u32,
    pub h: u32,
    /// Section 10's LITERAL, never the `amber` token -- Carbon's amber is
    /// `#C7B98B` and this is `#D59A42`.
    pub color: u32,
    pub alpha: u8,
    /// Scaled by the same `ipx` the metrics take, so the glow agrees with
    /// the rule it sits on. NOT clamped here: the executor clamps on the
    /// read side (`cartoon::GLOW_RADIUS_MAX`), and a second copy of that
    /// bound is a second thing to keep in step.
    pub radius: u32,
}

/// Whether the divider rule at `rule` glows, and how.
///
/// `None` unless the Instrument profile is in force AND this is the track
/// under the DRAG. 9.2 gives the dragged rule `amber` and the merely
/// hovered one `amber_muted`, but only the drag carries the effect, so the
/// caller must pass the drag state EXPLICITLY -- inferring it from the ink
/// would key an effect on a colour, and a token is not a state.
///
/// Pure over scalars, so the rule is testable without a compositor. That is
/// the point: `server.rs` is not in this crate's lib, so a decision made
/// there has no host witness at all (the same trap that left `chords.rs`'s
/// tests dormant). `paint_track` executes this; it does not decide it.
pub fn track_glow(rule: Rect, dragged: bool, instrument: bool, pct: u16) -> Option<TrackGlow> {
    if !instrument || !dragged || rule.w == 0 || rule.h == 0 {
        return None;
    }
    let blur = libhalcyon::instrument::effects::DIVIDER_DRAG_BLUR;
    Some(TrackGlow {
        x: rule.x as i32,
        y: rule.y as i32,
        w: rule.w,
        h: rule.h,
        color: libhalcyon::instrument::effects::DIVIDER_DRAG,
        alpha: libhalcyon::instrument::effects::DIVIDER_DRAG_ALPHA,
        radius: libhalcyon::scale::ipx(blur, pct).max(0) as u32,
    })
}

/// HALCYON-INSTRUMENT 10 (revised 2026-09-16): the class a placed card
/// takes, named by the owner's `menu place` word. The compositor interprets
/// the CLASS; no presentation value travels on the wire.
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum MenuClass {
    /// The tile verb menu, the theme picker, the workspace list: a drop
    /// shadow and nothing else (the kit's `.theme-menu`).
    Menu,
    /// The 14.5 confirmations and the keyboard reference: the backdrop over
    /// the whole display and the help card's shadow (the kit's
    /// `dialog::backdrop` + `.help-card`).
    Dialog,
}

impl MenuClass {
    pub fn name(self) -> &'static str {
        match self {
            MenuClass::Menu => "menu",
            MenuClass::Dialog => "dialog",
        }
    }
}

/// The `menu place` arguments after the verb word: `<id> <x> <y>`, then an
/// optional `dialog`. A bare placement is a menu -- so an owner that
/// predates the class keeps its grammar -- and any other fourth word, or a
/// fifth, is malformed.
pub fn menu_place_args<'a, I: Iterator<Item = &'a str>>(mut it: I) -> Option<(usize, u32, u32, MenuClass)> {
    let id: usize = it.next()?.parse().ok()?;
    let x: u32 = it.next()?.parse().ok()?;
    let y: u32 = it.next()?.parse().ok()?;
    let class = match it.next() {
        None => MenuClass::Menu,
        Some("dialog") => MenuClass::Dialog,
        Some(_) => return None,
    };
    if it.next().is_some() {
        return None;
    }
    Some((id, x, y, class))
}

/// The smallest rect holding both (an empty one contributes nothing).
///
/// Lived in `server.rs`, where it had no host witness; moved here, not
/// copied, when the menu's overlay came to need it too -- the same reason
/// `bars_around` moved.
pub fn rect_union(a: Rect, b: Rect) -> Rect {
    if a.is_empty() {
        return b;
    }
    if b.is_empty() {
        return a;
    }
    let x1 = a.x.min(b.x);
    let y1 = a.y.min(b.y);
    let x2 = (a.x + a.w).max(b.x + b.w);
    let y2 = (a.y + a.h).max(b.y + b.h);
    Rect {
        x: x1,
        y: y1,
        w: x2 - x1,
        h: y2 - y1,
    }
}

/// Where the pane tree is carved on a `dw` x `dh` display, and the strip over
/// it that says that both disks are gone (docs/BOARD-CARD-LOSS.md), which is
/// `notice_h` high and has no row while they are there.
///
/// Under legacy the tree has the rows down to `layout_h`, the display less a
/// registered status bar; under Instrument (HALCYON-INSTRUMENT 5.1) those
/// between the two rails, which are always carved, even with nothing
/// registered on them. A display too short for them has no area, and of the
/// strip what still fits.
pub fn workspace(profile: Profile, dw: u32, dh: u32, layout_h: u32, rail_h: u32, status_h: u32, notice_h: u32) -> (Rect, Rect) {
    let (top, room) = match profile {
        Profile::Legacy => (0, layout_h),
        Profile::Instrument => (rail_h.min(dh), dh.saturating_sub(rail_h).saturating_sub(status_h)),
    };
    let strip = notice_h.min(room);
    (Rect { x: 0, y: top + strip, w: dw, h: room - strip }, Rect { x: 0, y: top, w: dw, h: strip })
}

/// What a display shows of ours.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Show {
    Nothing,
    /// The one surface there is, scanned out itself.
    Alone,
    /// Whatever there is, composed into the screen.
    Composed,
}

/// `shown` surfaces are visible in `leaves` leaves, those of the background
/// not counted. `over`: a menu, a status bar or a rail is there, which is
/// something to show with nothing under it too, and which a surface alone
/// would hide. `strip`: the display says that both disks are gone, and is
/// composed for that alone. `fills`: the first of the surfaces covers the
/// display from its origin; under the strip none does (`workspace`).
pub fn show(shown: usize, leaves: usize, over: bool, strip: bool, fills: bool) -> Show {
    match shown {
        0 if leaves <= 1 && !over && !strip => Show::Nothing,
        1 if leaves == 1 && !over && fills => Show::Alone,
        _ => Show::Composed,
    }
}

/// `r` grown by `by` on every side, clipped to a `disp_w` x `disp_h`
/// display; `Rect::ZERO` when nothing of it lies on the display.
pub fn grow_clamped(r: Rect, by: u32, disp_w: u32, disp_h: u32) -> Rect {
    if r.is_empty() {
        return Rect::ZERO;
    }
    let x0 = r.x.saturating_sub(by);
    let y0 = r.y.saturating_sub(by);
    let x1 = r.x.saturating_add(r.w).saturating_add(by).min(disp_w);
    let y1 = r.y.saturating_add(r.h).saturating_add(by).min(disp_h);
    if x1 <= x0 || y1 <= y0 {
        return Rect::ZERO;
    }
    Rect {
        x: x0,
        y: y0,
        w: x1 - x0,
        h: y1 - y0,
    }
}

/// The four bands of `outer` around `inner` (top, bottom, left, right;
/// empty ones included) -- `outer` MINUS `inner`, expressed as rects.
///
/// Lived in `server.rs` as an associated fn for its whole life, which meant
/// it had no host witness: tapestryd's lib is `chords`/`keymap`/`pane`,
/// and the bin is not in it. It moved here rather than being
/// copied, because a second implementation of a geometric primitive is the
/// shape that produced three HALCYON-WORKSPACES defects. Its callers --
/// the floor under a cropped client, and `subtract_rects`, which carves a
/// GL blit's placement out of an upload -- share the witnesses.
///
/// An empty `inner` yields `[outer, ZERO, ZERO, ZERO]`: nothing is
/// subtracted, so the whole of `outer` survives.
pub fn bars_around(outer: Rect, inner: Rect) -> [Rect; 4] {
    if inner.is_empty() {
        return [outer, Rect::ZERO, Rect::ZERO, Rect::ZERO];
    }
    let ox1 = outer.x + outer.w;
    let oy1 = outer.y + outer.h;
    let ix1 = inner.x + inner.w;
    let iy1 = inner.y + inner.h;
    [
        Rect { x: outer.x, y: outer.y, w: outer.w, h: inner.y.saturating_sub(outer.y) },
        Rect { x: outer.x, y: iy1.min(oy1), w: outer.w, h: oy1.saturating_sub(iy1) },
        Rect { x: outer.x, y: inner.y, w: inner.x.saturating_sub(outer.x), h: inner.h },
        Rect { x: ix1.min(ox1), y: inner.y, w: ox1.saturating_sub(ix1), h: inner.h },
    ]
}

/// `r` minus every hole, as disjoint rects (empties dropped). Order and
/// shape are unspecified; what is pinned is the coverage.
pub fn subtract_rects(r: Rect, holes: &[Rect]) -> Vec<Rect> {
    let mut out: Vec<Rect> = Vec::new();
    if !r.is_empty() {
        out.push(r);
    }
    for &h in holes {
        let mut next: Vec<Rect> = Vec::new();
        for p in out {
            let i = p.intersect(h);
            if i.is_empty() {
                next.push(p);
                continue;
            }
            for b in bars_around(p, i) {
                if !b.is_empty() {
                    next.push(b);
                }
            }
        }
        out = next;
    }
    out
}

/// A card's drop shadow: `color` at `alpha` under the box-blurred coverage
/// of `rect` -- the card displaced by the scaled offset -- spread by
/// `radius`. The radius is the REQUESTED one; the executor clamps it to
/// `cartoon::GLOW_RADIUS_MAX`, and `MenuEffects.region` is sized from the
/// clamped value, because that is how far paint actually reaches.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct CardShadow {
    pub rect: Rect,
    pub color: u32,
    pub alpha: u8,
    pub radius: u32,
}

/// A dialog's backdrop: a box blur of `radius` over the scene, then `color`
/// at `alpha` over the blurred result.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct Backdrop {
    pub color: u32,
    pub alpha: u8,
    pub radius: u32,
}

/// HALCYON-INSTRUMENT 10 (revised 2026-09-16): what a placed card's class
/// lays over the scene. A menu carries the kit's `.theme-menu` shadow and
/// nothing else; a dialog carries the backdrop across the whole display and
/// the help card's shadow.
///
/// Every value is section 10's LITERAL, not a theme token: the effects
/// "stay amber / green literals on every theme", and painting one with a
/// token is the defect corrected at `a4c9a461`. Lengths scale through the
/// same `ipx` the metrics take.
// No `Eq`: the struct carries `Rect`s, and `Rect` is `PartialEq` only.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct MenuEffects {
    /// Every pixel an effect can change: the shadow's reach for a menu --
    /// the displaced card grown by the CLAMPED radius, on the display --
    /// and the whole display for a dialog.
    pub region: Rect,
    pub backdrop: Option<Backdrop>,
    pub shadow: CardShadow,
}

/// `None` under the legacy profile (section 10 is the Instrument visual),
/// for a degenerate card or display, and for a menu whose shadow reaches no
/// pixel of the display.
pub fn menu_effects(
    card: Rect,
    class: MenuClass,
    instrument: bool,
    pct: u16,
    disp_w: u32,
    disp_h: u32,
) -> Option<MenuEffects> {
    use libhalcyon::instrument::effects as fx;
    if !instrument || card.is_empty() || disp_w == 0 || disp_h == 0 {
        return None;
    }
    let ipx = |v: i32| libhalcyon::scale::ipx(v, pct).max(0) as u32;
    let (color, alpha, dy, blur) = match class {
        MenuClass::Menu => (fx::MENU_SHADOW, fx::MENU_SHADOW_ALPHA, fx::MENU_SHADOW_DY, fx::MENU_SHADOW_BLUR),
        MenuClass::Dialog => (fx::DIALOG_SHADOW, fx::DIALOG_SHADOW_ALPHA, fx::DIALOG_SHADOW_DY, fx::DIALOG_SHADOW_BLUR),
    };
    let shadow = CardShadow {
        rect: Rect {
            x: card.x,
            y: card.y.saturating_add(ipx(dy)),
            w: card.w,
            h: card.h,
        },
        color,
        alpha,
        radius: ipx(blur),
    };
    let (region, backdrop) = match class {
        MenuClass::Menu => (
            grow_clamped(shadow.rect, shadow.radius.min(cartoon::GLOW_RADIUS_MAX), disp_w, disp_h),
            None,
        ),
        MenuClass::Dialog => (
            Rect { x: 0, y: 0, w: disp_w, h: disp_h },
            Some(Backdrop {
                color: fx::BACKDROP,
                alpha: fx::BACKDROP_ALPHA,
                radius: ipx(fx::BACKDROP_BLUR),
            }),
        ),
    };
    if region.is_empty() {
        return None;
    }
    Some(MenuEffects { region, backdrop, shadow })
}

/// The display lists that lay `e` over the scene, in paint order: the
/// backdrop's BLUR alone, then everything that blends -- the backdrop's
/// tint, then the shadow.
///
/// Two lists because they take two clips (`overlay_plan`): a blur READS a
/// radius-wide margin around what it writes, and a blend reads nothing but
/// its own pixel. Built here, not in the bin, so the host witness exercises
/// the very ops the compositor runs.
pub fn effect_cartoons(e: &MenuEffects) -> (cartoon::Cartoon, cartoon::Cartoon) {
    let mut blur = cartoon::Cartoon::new();
    let mut blend = cartoon::Cartoon::new();
    let rg = e.region;
    if let Some(b) = e.backdrop {
        blur.ops.push(cartoon::Op::Blur {
            x: rg.x as i32,
            y: rg.y as i32,
            w: rg.w,
            h: rg.h,
            radius: b.radius,
        });
        blend.ops.push(cartoon::Op::RectAlpha {
            x: rg.x as i32,
            y: rg.y as i32,
            w: rg.w,
            h: rg.h,
            color: b.color,
            alpha: b.alpha,
        });
    }
    let s = e.shadow;
    blend.ops.push(cartoon::Op::Glow {
        x: s.rect.x as i32,
        y: s.rect.y as i32,
        w: s.rect.w,
        h: s.rect.h,
        color: s.color,
        alpha: s.alpha,
        radius: s.radius,
    });
    (blur, blend)
}

/// HALCYON-INSTRUMENT 10 (revised 2026-09-16): what ONE upload of screen
/// rect `r` owes a standing card. Nothing in the screen buffer is ever
/// effected or carded -- the buffer stays the clean scene -- so a card and
/// its effects are laid over the pixels an upload carries, AS it carries
/// them, and taken off again after.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct OverlayPlan {
    /// The part of `r` the card or an effect can change. The blends and the
    /// card are clipped here.
    pub touch: Rect,
    /// Every buffer pixel the application writes: `touch` grown by the
    /// backdrop blur's CLAMPED radius, on the display. Saved before the
    /// application and restored after the transfer. It is also the blur's
    /// clip, and that is what makes the blur exact inside `touch`: a pixel's
    /// window reaches at most the radius, so every tap it takes is a pixel
    /// of the clean scene the whole-display blur would have taken.
    pub save: Rect,
}

/// `None` when `r` meets neither the card nor the effects -- a plain upload.
/// `card` is `Rect::ZERO` while the card has no frame to show, so the
/// effects are laid under where it will stand.
pub fn overlay_plan(r: Rect, fx: Option<&MenuEffects>, card: Rect, disp_w: u32, disp_h: u32) -> Option<OverlayPlan> {
    let display = Rect { x: 0, y: 0, w: disp_w, h: disp_h };
    let reach = rect_union(fx.map_or(Rect::ZERO, |e| e.region), card);
    let touch = r.intersect(reach).intersect(display);
    if touch.is_empty() {
        return None;
    }
    let blur = fx
        .and_then(|e| e.backdrop)
        .map_or(0, |b| b.radius.min(cartoon::GLOW_RADIUS_MAX));
    Some(OverlayPlan {
        touch,
        save: grow_clamped(touch, blur, disp_w, disp_h),
    })
}

/// The widest margin a blur reads above and below a band, both together.
const SAVE_MARGIN: u32 = 2 * cartoon::GLOW_RADIUS_MAX;
/// The save scratch is one run of memory, and the kernel's own largest block is
/// this: a larger one may not be had while much is free.
const SAVE_RUN: u64 = 2 << 20;

/// The most rows a card or an effect may change in one band of an upload on a
/// display `disp_w` wide: 128, or as many as a save fits one block with.
pub fn save_rows(disp_w: u32) -> u32 {
    let rows = SAVE_RUN / (disp_w.max(1) as u64 * 4);
    rows.saturating_sub(SAVE_MARGIN as u64).clamp(8, 128) as u32
}

/// What one band's save needs at most on a display `disp_w` wide, in bytes.
pub fn save_scratch_bytes(disp_w: u32) -> u64 {
    disp_w as u64 * 4 * (save_rows(disp_w) + SAVE_MARGIN) as u64
}

/// `r` in bands from the top down, with at most `rows` rows of `touch` in
/// each. `touch` is the `OverlayPlan`'s for `r`; each band has a plan of its
/// own, and laid on one after the other they show what `r` would as a whole.
pub fn overlay_bands(r: Rect, touch: Rect, rows: u32) -> impl Iterator<Item = Rect> {
    let end = r.y + r.h;
    let last = touch.y + touch.h;
    let mut y = r.y;
    core::iter::from_fn(move || {
        if y >= end {
            return None;
        }
        let cut = y.max(touch.y) + rows;
        let next = if cut < last { cut } else { end };
        let band = Rect { x: r.x, y, w: r.w, h: next - y };
        y = next;
        Some(band)
    })
}

pub fn admit_rail(r: &RailReq) -> StatusAdmit {
    if !r.instrument
        || r.rail_h == 0
        || r.rail_registered
        || r.w != r.disp_w
        || r.h != r.rail_h
        || r.disp_h <= r.rail_h
    {
        return StatusAdmit::Malformed;
    }
    if r.session_declared && !r.requester_is_session {
        return StatusAdmit::NotYours;
    }
    StatusAdmit::Admit
}

/// A tile's recorded status (HALCYON.md 13.6; HALCYON-VISUAL 1.4): the exit
/// of the last command completed in it. `Resting` = none recorded (a fresh
/// tile; "nothing has run yet"). The DISPLAY key is derived, never stored:
/// the LIVE (focused) tile shows sage unless `Err` (cinnabar); a tile that
/// is not live shows no key at all -- so a stale status can never mark a
/// tile that does not hold input. Set only through the renderer-gated
/// `tag <id> status` global verb; reset here whenever the tile's program
/// changes (alloc / host / the root collapse).
#[derive(Clone, Copy, PartialEq)]
pub enum Status {
    Resting,
    Ok,
    Err,
}

impl Status {
    pub fn name(self) -> &'static str {
        match self {
            Status::Resting => "resting",
            Status::Ok => "ok",
            Status::Err => "err",
        }
    }
    pub fn parse(s: &str) -> Option<Status> {
        match s {
            "resting" => Some(Status::Resting),
            "ok" => Some(Status::Ok),
            "err" => Some(Status::Err),
            _ => None,
        }
    }
}

#[derive(Clone, Copy, PartialEq, Debug)]
pub struct Rect {
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
}

impl Rect {
    pub const ZERO: Rect = Rect {
        x: 0,
        y: 0,
        w: 0,
        h: 0,
    };

    /// Intersection (empty rects collapse to ZERO).
    pub fn intersect(self, o: Rect) -> Rect {
        let x1 = self.x.max(o.x);
        let y1 = self.y.max(o.y);
        let x2 = (self.x + self.w).min(o.x + o.w);
        let y2 = (self.y + self.h).min(o.y + o.h);
        if x2 <= x1 || y2 <= y1 {
            return Rect::ZERO;
        }
        Rect {
            x: x1,
            y: y1,
            w: x2 - x1,
            h: y2 - y1,
        }
    }
    pub fn is_empty(self) -> bool {
        self.w == 0 || self.h == 0
    }
    /// Does the half-open rect contain display point (x, y)?
    pub fn contains(self, x: u32, y: u32) -> bool {
        x >= self.x
            && x < self.x.saturating_add(self.w)
            && y >= self.y
            && y < self.y.saturating_add(self.h)
    }
}

/// HALCYON.md 13.6 / HALCYON-INSTRUMENT 9.1: may a SESSION principal
/// `chrome_owner` bind chrome to a pane whose hosted surface belongs to
/// `occupant` (None: the leaf is empty), the leaf's recorded owner being
/// `pane_owner`? An occupied leaf's owner is its surface's; an empty leaf's
/// the recorded one (H-4b-2). Judged at the mint AND at every reconcile (r1
/// A-F6), with one function so the two can never disagree -- the
/// renderer's unconditional admission is the caller's, not this.
pub fn chrome_bind_admitted(chrome_owner: u32, occupant: Option<u32>, pane_owner: u32) -> bool {
    match occupant {
        Some(o) => o == chrome_owner,
        None => pane_owner == chrome_owner,
    }
}

/// The outcome of a divider drag or double-click (9.2; `Layout::drag_track`,
/// `Layout::equalise_track`).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub enum DragVerdict {
    /// The weights moved; a reconcile is owed.
    Changed,
    /// The clamps hold the boundary where it is.
    Unchanged,
    /// The pair is in the carve's overflow: nothing to drag.
    Refused,
}

/// `r` shrunk by `by` on every side; ZERO when it cannot hold that (the
/// Instrument carve's frame and pad insets, 5.1).
fn inset(r: Rect, by: u32) -> Rect {
    if r.w > 2 * by && r.h > 2 * by {
        Rect {
            x: r.x + by,
            y: r.y + by,
            w: r.w - 2 * by,
            h: r.h - 2 * by,
        }
    } else {
        Rect::ZERO
    }
}

#[derive(Clone)]
pub enum Kind {
    Leaf {
        surface: Option<usize>,
    },
    Container {
        mode: Mode,
        children: Vec<usize>,
        active: usize,
    },
}

#[derive(Clone)]
pub struct Pane {
    pub id: u32,
    pub parent: Option<usize>,
    pub kind: Kind,
    pub role: Role,
    pub focusable: bool,
    pub tag: String,
    /// The pane's outer rect (computed; ZERO when hidden).
    pub rect: Rect,
    /// The content rect (outer minus the border inset AND the tag bar; ZERO
    /// when hidden). This is the client's usable area.
    pub content: Rect,
    /// The Daylight tag bar (HALCYON-VISUAL 3.2/4): the `header_h` strip at
    /// the TOP of the leaf's inner rect, inside the ring, above `content`.
    /// ZERO when none -- a single fullscreen leaf, a container, or a leaf too
    /// small to carve. A Role::Chrome surface binds here (H-3b); the
    /// compositor paints it `header`-bg as the resting fallback.
    /// Under Instrument (HALCYON-INSTRUMENT 5.4 / 6.3) it is the tile's
    /// HEADER rect -- set for a collapsed tile too, whose `content` is ZERO
    /// and which is not `visible`.
    pub tagbar: Rect,
    /// The pane's weight in its parent's division (HALCYON-INSTRUMENT 5.2:
    /// `u16`, sum-normalised, `DEFAULT_WEIGHT` when equal). Carried by the
    /// pane, so a swap moves it with the pane; a newcomer to a container
    /// takes the mean of its siblings (an equal share, the siblings' ratios
    /// untouched); a dissolved container's survivor takes the container's.
    /// Read only by the Instrument carve; the legacy division ignores it.
    pub weight: u16,
    /// A split container's divider tracks after the last recompute, in
    /// child order (the per-container `dividers` file, 5.5). Empty for a
    /// leaf, a stack, and under the legacy profile.
    pub dividers: Vec<Rect>,
    /// HALCYON-INSTRUMENT 6.4 (as measured on the golden, I-3): the 1 px
    /// `separator` row after an OPEN body when a header follows it -- the
    /// row `carve::stack_alloc` reserves between the body and the next
    /// header. Set on the open tile (a leaf, or a container tile carved
    /// into the body), ZERO when the open tile is the stack's last, for a
    /// collapsed tile, and under legacy. The compositor paints it; the
    /// separator INSIDE a collapsed header (its last row, unless last in
    /// the stack) is halcyond's, painted with the header.
    pub separator: Rect,
    /// The tile's recorded last-command status (see `Status`).
    pub status: Status,
    /// Visible under the current layout (tab-inactive subtrees are not).
    pub visible: bool,
    /// H-4b: a one-shot placement claim (`pane/<id>/claim` mints it, a
    /// `create ... claim=<tok>` consumes it). Set only on an EMPTY leaf and
    /// cleared the instant the leaf is hosted or freed -- so a claim can
    /// never steer a surface into a leaf that already holds one.
    pub claim_token: Option<u128>,
    /// H-4b-2: the principal that owns this pane when it is an EMPTY leaf --
    /// recorded at SPLIT from the splitting actor (0 = the renderer's / the
    /// environment; a user session stamps its own principal). Load-bearing
    /// on EXACTLY two paths: the claim mint (a session mints a placement
    /// token only on an empty leaf it owns) and the session reap (an empty
    /// leaf is closed when its owning principal's last conn goes). It is
    /// NOT consulted for structural authority (`actor_owns_subtree` keys on
    /// the hosted SURFACES, and an all-empty subtree is vacuously anyone's
    /// -- HALCYON.md 13.6); an occupied leaf's ownership is its surface's,
    /// so this field is meaningful only while the leaf is empty.
    pub owner_principal: u32,
    /// H-4d: the CONN that created this leaf by a ctl `split` (0 = none: a
    /// chord split, the environment, or a creator that has since gone).
    /// While the creator conn lives, an EMPTY leaf it split is RESERVED to
    /// it: the claim mint refuses every other same-principal conn (E_AGAIN),
    /// so a restore tool building a skeleton is never raced by its own
    /// session compositor filling the leaves before they are tagged (rio: a
    /// window a program creates is that program's, not the menu's). Cleared
    /// for every pane of a conn at its retire (`release_creator`), which is
    /// the moment the leaves become the principal's to host. Meaningful only
    /// while the leaf is empty (a hosted leaf's owner is its surface's).
    pub creator_conn: u64,
    /// The creator conn's PROCESS (its kernel stripes): a claim-less create
    /// from another conn of the SAME process (a driver's control conn
    /// splits, its surface conn hosts -- the battery's idiom) is not held
    /// off by the reservation; another process's is.
    pub creator_peer: u64,
    /// F2 (d-1b tiling completion): this leaf hosts a BACKGROUNDED surface (a
    /// non-session renderer while a session holds the display). Set by
    /// reconcile BEFORE recompute from the tree (owner-based, visibility-
    /// independent). Consulted ONLY by `layout_pane`'s Split arm, which
    /// excludes a backgrounded leaf from its parent's division (zero rect) so
    /// the foreground siblings fill the space. Orthogonal to
    /// `Surface.backgrounded` (visibility-based, post-recompute, drives
    /// compose/scanout): a Tab/Stack ACTIVE child is shown via the One path
    /// regardless of this flag, so a backgrounded-but-active leaf is never
    /// blanked.
    pub backgrounded: bool,
    /// An EMPTY leaf the compositor made so that a workspace has a pane --
    /// a new workspace's root, the pane a move leaves in its tile's place,
    /// the last usable pane a close keeps (`keep_as_fresh`). Nobody asked
    /// for a tile there, so a session compositor fills it only when asked
    /// (the placard's Open shell; Super+N on it, `ask_fresh`) and the i3
    /// vanish rule still takes the workspace when it is left. Cleared when
    /// the leaf is hosted or asked for; a split leaves it as it was, since
    /// the new half is the tile the split asked for. Dumped as ` fresh`.
    pub fresh: bool,
}

/// One workspace (HALCYON-WORKSPACES 4, mechanism (A)): its LIVE root and
/// the leaf to restore focus to on return -- focus is per workspace and
/// remembered across a switch (the i3 rule).
///
/// `focused` is a pane ID, never a slot. Slots are REUSED -- `alloc` takes
/// the first free one -- so a remembered slot can be resurrected by an
/// unrelated pane allocated in ANOTHER workspace while this one was away,
/// and an `is_leaf` restore guard cannot tell the difference, because the
/// reused slot genuinely is a live leaf. Ids are monotonic and never reused
/// (the file header's rule), so a dead id resolves to nothing -- which is
/// exactly the fallback the restore wants.
///
/// `number` is the workspace's IDENTITY (S4, operator-ratified 2026-09-15),
/// not its position: the set is SPARSE and kept sorted ascending, so 1, 3, 4
/// is an ordinary state. Identity used to be the vector index, and a vanish
/// therefore renumbered every higher workspace -- the user's tiles stayed
/// alive but Super+3 stopped reaching them. i3 treats numbers as names and
/// tmux keeps stable numbers with gaps; both refuse the renumbering.
#[derive(Clone, Copy)]
struct Workspace {
    root: usize,
    focused: u32,
    number: u8,
}

#[derive(Clone)]
pub struct Layout {
    panes: Vec<Option<Pane>>,
    /// One live root per workspace, in order. There is deliberately NO
    /// second copy of the active root: `root()` reads it through this Vec,
    /// so a switch cannot leave a stale mirror behind.
    workspaces: Vec<Workspace>,
    /// Index into `workspaces`. Invariant: `active < workspaces.len()` and
    /// `workspaces` is never empty (`new` seeds one, the vanish rule never
    /// drops the active one).
    active: usize,
    /// The focused LEAF slot -- the ACTIVE workspace's. An inactive
    /// workspace's focus lives in its `Workspace` entry until it returns.
    pub focused: usize,
    id_seq: u32,
    /// Bumped on every structural / geometry / focus mutation; Comp
    /// reconciles scanout + chrome when it observes a change.
    pub epoch: u64,
    /// The zoomed pane's PUBLIC id (tmux-`zoom`: the leaf temporarily
    /// fills the display; the tree is untouched). Held by id, not slot --
    /// slots are reused, ids never are (a freed target self-clears at the
    /// next recompute).
    zoomed_id: Option<u32>,
    /// The chrome metrics the last recompute carved with (HALCYON-SCALE 5:
    /// `Metrics::at(scale)`, handed in by Comp -- the one table both the
    /// carve and the paint read).
    pub metrics: theme::Metrics,
    /// The profile the last recompute carved for (HALCYON-INSTRUMENT 4):
    /// which of the two carves ran, and which minima a split is held to.
    pub profile: Profile,
    /// The workspace the last recompute carved (the display under legacy,
    /// less a registered status bar; the space between the rails under
    /// Instrument). The minima are judged against it.
    pub area: Rect,
}

impl Layout {
    pub fn new() -> Layout {
        let mut l = Layout {
            panes: Vec::new(),
            workspaces: Vec::new(),
            active: 0,
            focused: 0,
            id_seq: 0,
            epoch: 1,
            zoomed_id: None,
            metrics: theme::builtin().metrics,
            profile: Profile::Legacy,
            area: Rect::ZERO,
        };
        let root = l
            .alloc(None, Kind::Leaf { surface: None })
            .expect("root pane");
        let root_id = l.id_of(root).expect("root id");
        l.workspaces.push(Workspace {
            root,
            focused: root_id,
            number: 1,
        });
        l.focused = root;
        l
    }

    /// The ACTIVE workspace's root (HALCYON-WORKSPACES 4). Deliberately an
    /// accessor rather than a stored field: the one thing a workspace switch
    /// must not be able to do is leave a stale root behind, and a value that
    /// is never copied cannot go stale.
    pub fn root(&self) -> usize {
        self.workspaces[self.active].root
    }

    /// Re-seat the root of the workspace that OWNS `old` -- a dissolve, a
    /// split of a root, or a collapse moved it.
    ///
    /// NEVER the active workspace by assumption. This read `self.active`
    /// until 2026-09-15, so dissolving an INACTIVE workspace's root re-seated
    /// the ACTIVE workspace onto a pane in another tree and then freed the
    /// slot the inactive workspace still named -- both corrupted, from one
    /// `close` in a workspace nobody was looking at. `slot_of_id` is global,
    /// so that close is reachable from any conn that owns the pane.
    fn reseat_root(&mut self, old: usize, new: usize) {
        if let Some(i) = self.workspace_of_root(old) {
            self.workspaces[i].root = new;
        }
    }

    /// Which workspace has `slot` as its root, if any.
    ///
    /// `self.root()` answers only for the ACTIVE one, and every caller that
    /// used it as "is this a root" was silently asking a narrower question.
    /// That confusion is what left `close_inner` unable to see an inactive
    /// workspace's root (round 1 F1, a P0: the close became a no-op that
    /// still reported the surface unhosted) and `reap_session_empties`
    /// unable to hand one back (F7).
    fn workspace_of_root(&self, slot: usize) -> Option<usize> {
        self.workspaces.iter().position(|w| w.root == slot)
    }

    /// Is `slot` the root of SOME workspace (not merely the active one)?
    pub fn is_workspace_root(&self, slot: usize) -> bool {
        self.workspace_of_root(slot).is_some()
    }

    /// Does any pane in this subtree carry a live PLACEMENT RESERVATION -- a
    /// one-shot claim token, or a creator conn that has not gone? An empty
    /// leaf under reservation is spoken for even though it hosts nothing.
    fn subtree_reserved(&self, slot: usize) -> bool {
        let p = match self.get(slot) {
            Some(p) => p,
            None => return false,
        };
        if p.claim_token.is_some() || p.creator_conn != 0 {
            return true;
        }
        let kids: Vec<usize> = match &p.kind {
            Kind::Container { children, .. } => children.clone(),
            _ => Vec::new(),
        };
        kids.iter().any(|&c| self.subtree_reserved(c))
    }

    /// How many workspaces exist, and which is active (the `layout` header's
    /// two numbers, HALCYON-WORKSPACES 4).
    pub fn workspace_count(&self) -> usize {
        self.workspaces.len()
    }

    pub fn active_workspace(&self) -> usize {
        self.active
    }

    /// The ACTIVE workspace's number -- its identity, and what the `layout`
    /// header's `active` token carries (S4). Distinct from
    /// `active_workspace`, which is the internal index into a sparse set.
    pub fn active_number(&self) -> u8 {
        self.workspaces[self.active].number
    }

    /// The live workspace numbers, ascending -- the `layout` header's list.
    /// A COUNT cannot stand in for this once the set is sparse: a bar told
    /// "3" cannot know whether that means 1,2,3 or 1,3,4.
    pub fn workspace_numbers(&self) -> Vec<u8> {
        self.workspaces.iter().map(|w| w.number).collect()
    }

    /// Find workspace `n`, CREATING it if absent; returns its index, or None
    /// when the number is out of range or the pane table is full.
    ///
    /// One place, because the create is where this gets subtle. The set is
    /// sorted by number, so a create INSERTS rather than pushes -- and an
    /// insert at or below `active` shifts the active index, which must move
    /// with it or the seat silently changes workspace under the user.
    ///
    /// Super+N creates N DIRECTLY: the old "only the next free number" rule
    /// existed to keep a dense vector hole-free (a property of the
    /// representation) and mis-attributed i3, which creates workspace 5 on
    /// Super+5 whether or not 2, 3 and 4 exist.
    ///
    /// The root it mints records `owner` (H-4b-2's stamp; 0 = the
    /// environment's): under a session the workspaces are the SESSION's
    /// (HALCYON-WORKSPACES), and an environment-owned empty root is one the
    /// session can neither bind its placard to nor claim for a shell.
    fn ensure_workspace(&mut self, n: u8, owner: u32) -> Option<usize> {
        if n == 0 || n as usize > MAX_WORKSPACES {
            return None;
        }
        if let Some(i) = self.workspaces.iter().position(|w| w.number == n) {
            return Some(i);
        }
        // I-32: the count is bounded and creation fails CLEAN. Unique numbers
        // in 1..=MAX_WORKSPACES bound the length on their own; the explicit
        // check keeps that a stated invariant rather than an inference.
        if self.workspaces.len() >= MAX_WORKSPACES {
            return None;
        }
        let root = self.alloc(None, Kind::Leaf { surface: None })?;
        let root_id = match self.id_of(root) {
            Some(i) => i,
            None => {
                self.panes[root] = None; // roll back: no half-made workspace
                return None;
            }
        };
        self.set_owner_principal(root, owner);
        if let Some(p) = self.get_mut(root) {
            p.fresh = true;
        }
        let at = self
            .workspaces
            .iter()
            .position(|w| w.number > n)
            .unwrap_or(self.workspaces.len());
        self.workspaces.insert(
            at,
            Workspace {
                root,
                focused: root_id,
                number: n,
            },
        );
        if at <= self.active {
            self.active += 1;
        }
        Some(at)
    }

    /// Every root EXCEPT the active one -- the subtrees `recompute` leaves
    /// dark and `apply_backgrounded` stamps dormant.
    fn inactive_roots(&self) -> Vec<usize> {
        self.workspaces
            .iter()
            .enumerate()
            .filter(|(i, _)| *i != self.active)
            .map(|(_, w)| w.root)
            .collect()
    }

    /// The parentless ancestor of `slot`: the root of whatever workspace it
    /// lives in, active or not. `self.root()` answers only for the ACTIVE
    /// one, and every caller that used it to mean "this pane's root" was
    /// silently asking a narrower question -- which is F8, and was `reseat_root`
    /// and `close_inner` before it.
    fn top_of(&self, slot: usize) -> usize {
        let mut cur = slot;
        while let Some(p) = self.get(cur).and_then(|p| p.parent) {
            cur = p;
        }
        cur
    }

    /// Is `slot` inside the ACTIVE workspace's tree? Walks to its top, so it
    /// answers for a container as well as a leaf. Used where a global,
    /// id-addressed lookup (`slot_of_id`) could otherwise reach across
    /// workspaces -- the zoom target being the case that bites.
    pub fn in_active_root(&self, slot: usize) -> bool {
        let mut cur = slot;
        loop {
            if cur == self.root() {
                return true;
            }
            match self.get(cur).and_then(|p| p.parent) {
                Some(p) => cur = p,
                None => return false,
            }
        }
    }

    /// Switch to workspace NUMBER `n` (1..=`MAX_WORKSPACES`), creating it if
    /// it does not exist -- the actual i3 rule (S4).
    ///
    /// Focus is per workspace: the outgoing one's is saved and the incoming
    /// one's restored. A remembered leaf that died while the workspace was
    /// away falls back to the arriving root's first leaf, so a switch can
    /// never land focus on a freed slot.
    ///
    /// A workspace this creates records `owner` on its root (`ensure_workspace`).
    pub fn switch_workspace(&mut self, n: u8, owner: u32) -> bool {
        if self.workspaces.get(self.active).map(|w| w.number) == Some(n) {
            return false; // already there
        }
        // `ensure_workspace` may INSERT below `active` and bump it, so the
        // outgoing index is read AFTER the call, never before.
        let k = match self.ensure_workspace(n, owner) {
            Some(k) => k,
            None => return false,
        };
        let a = self.active;
        self.workspaces[a].focused = self.id_of(self.focused).unwrap_or(0);
        self.active = k;
        // Round 1 F3: resolve the remembered ID, and accept it only if it is
        // a live leaf INSIDE the workspace just entered. Storing a SLOT let a
        // reused slot resurrect a stale focus -- `alloc` hands out the first
        // free one, so a pane created in another workspace could land on the
        // remembered slot and pass an `is_leaf` guard as a genuinely live
        // leaf. A dead id resolves to nothing, which is the fallback we want.
        let want = self.workspaces[k].focused;
        let r = self.root();
        let to = match self.slot_of_id(want) {
            Some(s) if self.is_leaf(s) && self.in_active_root(s) => s,
            _ => self.first_leaf(r).unwrap_or(r),
        };
        self.set_focus(to);
        // A zoom belongs to the tree it was made in, and `zoomed_id` is one
        // global field: carrying it across would put an id in the `layout`
        // header that the carve (guarded by `in_active_root`) refuses to
        // honour -- a file saying something the screen does not.
        self.zoomed_id = None;
        self.epoch = self.epoch.saturating_add(1);
        true
    }

    /// The i3 vanish rule (HALCYON-WORKSPACES 4): an INACTIVE workspace with
    /// no hosted leaf is dropped; the active one never is, however empty.
    /// Returns how many went. Walks backwards so a removal cannot shift an
    /// index still to be visited.
    pub fn reap_empty_workspaces(&mut self) -> usize {
        let mut dropped = 0usize;
        let mut i = self.workspaces.len();
        while i > 0 {
            i -= 1;
            if i == self.active {
                continue;
            }
            let r = self.workspaces[i].root;
            // A workspace holding a RESERVED empty leaf is not empty. H-4d
            // stamps `creator_conn` (and the claim mint a one-shot token) on
            // the skeleton a restore tool builds, precisely so its own session
            // compositor cannot fill it mid-build -- so testing only for
            // HOSTED surfaces let the vanish rule destroy exactly what that
            // reservation exists to protect.
            if self.subtree_hosted(r).is_empty() && !self.subtree_reserved(r) {
                self.free_subtree(r);
                self.workspaces.remove(i);
                if self.active > i {
                    self.active -= 1;
                }
                dropped += 1;
            }
        }
        if dropped > 0 {
            self.epoch = self.epoch.saturating_add(1);
        }
        dropped
    }

    /// Move the FOCUSED leaf to workspace NUMBER `n` -- i3's Super+Shift+N.
    /// OWNERSHIP-PRESERVING: the leaf keeps its id, its surface and its
    /// status, and nothing is saved, restored or respawned
    /// (HALCYON-WORKSPACES 4). The target is CREATED if absent (S4).
    ///
    /// The subtle case is a focused leaf that IS this workspace's root:
    /// `detach_leaf` no-ops on a parentless pane, so moving it without
    /// re-seating would leave the SAME SLOT rooted in two workspaces at
    /// once. That branch mints a fresh empty root to leave behind.
    ///
    /// Every root this mints -- the target's, the one left behind -- records
    /// `owner` (`ensure_workspace`).
    ///
    /// `keep_place`: the caller has judged the leaf the last usable pane of
    /// its workspace (every other leaf there hosts a backgrounded system
    /// surface), so a FRESH empty leaf takes its index, weight and parent and
    /// the workspace keeps a pane its session can use (HALCYON-WORKSPACES,
    /// "Under a session"). Only the caller can judge it: usable is a question
    /// about surface principals, which the tree does not hold.
    pub fn move_focused_to_workspace(&mut self, n: u8, owner: u32, keep_place: bool) -> bool {
        if self.workspaces.get(self.active).map(|w| w.number) == Some(n) {
            return false; // already here
        }
        let leaf = self.focused;
        // An empty tile is not worth moving: it would trade one placeholder
        // for another and could strand the workspace it left. Nor is a
        // BACKGROUNDED one: the console renderer's leaf is transparent to a
        // session's structure (KT-1.5d-3 F2), and moving it would carry the
        // login prompt off to a workspace the logout never shows.
        //
        // Judged BEFORE the target is ensured, or a refused move would leave
        // a freshly-minted empty workspace behind it.
        if !self.is_leaf(leaf) || self.leaf_surface(leaf).is_none() || self.is_bg_leaf(leaf) {
            return false;
        }
        // r3 F5: judge the NUMBER before allocating for it. `ensure_workspace`
        // range-checks as its first act, so an out-of-range `n` would otherwise
        // allocate a pane, roll it back and burn a monotonic id for a move that
        // was never legal -- contradicting this function's own "pane table
        // full: untouched" contract.
        if n == 0 || n as usize > MAX_WORKSPACES {
            return false;
        }
        // r2 F4: allocate the replacement root BEFORE ensuring the target.
        // `ensure_workspace` mints a workspace whose root is an empty
        // placeholder, so `pre_container` below is only ever needed for a
        // workspace that ALREADY existed -- making "ensure created it, then a
        // later alloc failed" the one way a refused move could strand a
        // freshly-minted empty workspace. Allocating first closes that window
        // by construction instead of unwinding it, and whether the leaf needs
        // replacing is knowable here: it does iff it is its workspace's root,
        // or the caller asked for its place to be kept.
        let parent = self.get(leaf).and_then(|p| p.parent);
        let pre_fresh = if parent.is_some() && !keep_place {
            None
        } else {
            match self.alloc(None, Kind::Leaf { surface: None }) {
                Some(f) => {
                    self.set_owner_principal(f, owner);
                    if let Some(p) = self.get_mut(f) {
                        p.fresh = true;
                    }
                    Some(f)
                }
                None => return false, // pane table full: untouched
            }
        };
        // May INSERT below `active` and bump it, so every index used below is
        // read AFTER this point.
        let k = match self.ensure_workspace(n, owner) {
            Some(k) => k,
            None => {
                if let Some(f) = pre_fresh {
                    self.panes[f] = None; // nothing was made: leave nothing behind
                }
                return false;
            }
        };
        // Round 1 F4: allocate EVERY pane this move needs BEFORE detaching
        // the leaf. `detach_leaf`'s contract is that a leaf is never exposed
        // un-reinserted, and the old order broke it -- on an exhausted pool
        // the container alloc failed AFTER the detach and returned false with
        // the leaf parentless, in no tree, still hosting its surface:
        // invisible, un-reapable, and addressable by id through the global
        // `pane/` readdir. `move_dir` already had this ordering right
        // ("pane table full: untouched"); this path had inverted it.
        let tr_now = self.workspaces[k].root;
        // r2 F3: `reap_empty_workspaces` was taught to respect a placement
        // reservation (S5); this path judged "placeholder" on EMPTINESS alone
        // and freed a restore tool's reserved skeleton root out from under it.
        let target_is_placeholder = self.is_leaf(tr_now)
            && self.leaf_surface(tr_now).is_none()
            && !self.subtree_reserved(tr_now);
        let pre_container = if target_is_placeholder {
            None
        } else {
            match self.alloc(
                None,
                Kind::Container {
                    mode: Mode::SplitH,
                    children: Vec::new(),
                    active: 0,
                },
            ) {
                Some(c) => Some(c),
                None => {
                    if let Some(f) = pre_fresh {
                        self.panes[f] = None; // roll back the hoisted leaf
                    }
                    return false; // pane table full: untouched
                }
            }
        };
        // Past this line nothing can fail, so the tree is mutated only once
        // every pane the move needs is in hand.
        match (pre_fresh, parent) {
            (None, _) => self.detach_leaf(leaf), // may dissolve, and may re-seat the root
            (Some(fresh), None) => {
                let a = self.active;
                self.workspaces[a].root = fresh;
            }
            // In place: the fresh leaf takes the leaf's index, so nothing
            // dissolves and no sibling moves.
            (Some(fresh), Some(pi)) => {
                let w = self.get(leaf).map_or(DEFAULT_WEIGHT, |p| p.weight);
                if let Some(Kind::Container { children, .. }) =
                    self.get_mut(pi).map(|p| &mut p.kind)
                {
                    if let Some(at) = children.iter().position(|&c| c == leaf) {
                        children[at] = fresh;
                    }
                }
                if let Some(p) = self.get_mut(fresh) {
                    p.parent = Some(pi);
                    p.weight = w;
                }
                if let Some(p) = self.get_mut(leaf) {
                    p.parent = None;
                }
            }
        }
        let tr = self.workspaces[k].root;
        match pre_container {
            // The target is a bare placeholder: the arriving leaf becomes
            // its root outright rather than nesting under an empty tile.
            None => {
                self.workspaces[k].root = leaf;
                self.get_mut(leaf).unwrap().parent = None;
                self.free_subtree(tr);
            }
            Some(c) => {
                if let Some(Kind::Container { children, .. }) = self.get_mut(c).map(|p| &mut p.kind)
                {
                    children.push(tr);
                    children.push(leaf);
                }
                for s in [tr, leaf] {
                    let p = self.get_mut(s).unwrap();
                    p.parent = Some(c);
                    p.weight = DEFAULT_WEIGHT;
                }
                self.workspaces[k].root = c;
            }
        }
        self.workspaces[k].focused = self.id_of(leaf).unwrap_or(0);
        // Focus stays HERE, on what is left behind -- the tile went away,
        // the eye did not follow it (i3's move, not its move-and-follow):
        // on the fresh pane that took its place, else on the tile its
        // container opens next, as after a close -- never the backgrounded
        // console leaf.
        let r = self.root();
        let to = match pre_fresh {
            Some(f) => f,
            None => self
                .first_unbackgrounded_leaf(r)
                .or_else(|| self.first_leaf(r))
                .unwrap_or(r),
        };
        self.set_focus(to);
        self.zoomed_id = None;
        self.epoch = self.epoch.saturating_add(1);
        true
    }

    /// Empty the pane at `slot` IN PLACE as a FRESH leaf -- under a session
    /// the last usable pane of a workspace stays when its tile goes
    /// (HALCYON-WORKSPACES, "Under a session"). The slot keeps its parent,
    /// index and weight and takes a NEW id: nobody has asked for a tile in
    /// this pane yet, and a session compositor holds the old id in its
    /// respawn guard, which would refuse the ask too. Its surfaces are
    /// unhosted and returned (the caller retires or asks them), a container's
    /// descendants are freed, and the pane records `owner`. None, with
    /// nothing changed, only when the id space is spent: the caller closes.
    pub fn keep_as_fresh(&mut self, slot: usize, owner: u32) -> Option<Vec<usize>> {
        let old = self.id_of(slot)?;
        let id = self.id_seq.checked_add(1)?;
        self.id_seq = id;
        let mut unhosted = Vec::new();
        self.collect_surfaces(slot, &mut unhosted);
        let kids: Vec<usize> = match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.clone(),
            _ => Vec::new(),
        };
        if let Some(p) = self.get_mut(slot) {
            p.id = id;
            p.kind = Kind::Leaf { surface: None };
            // What a hosting program set on its own pane (the `role` file)
            // goes with it: the kept pane is the one `alloc` would make.
            p.role = Role::Content;
            p.focusable = true;
            p.backgrounded = false;
            p.tag.clear();
            p.status = Status::Resting;
            p.claim_token = None;
            p.owner_principal = owner;
            p.creator_conn = 0;
            p.creator_peer = 0;
            p.fresh = true;
            p.dividers.clear();
            p.separator = Rect::ZERO;
        }
        for c in kids {
            self.free_subtree(c);
        }
        if self.zoomed_id == Some(old) {
            self.zoomed_id = None;
        }
        let top = self.top_of(slot);
        if let Some(wi) = self.workspace_of_root(top) {
            if wi == self.active {
                self.set_focus(slot);
            } else {
                self.workspaces[wi].focused = id;
            }
        }
        self.epoch = self.epoch.saturating_add(1);
        Some(unhosted)
    }

    /// Ask for a tile in the FRESH empty leaf `slot` (Super+N on it under a
    /// session): the flag clears, so the session compositor fills the pane
    /// as it fills any other. False, with nothing changed, for anything but
    /// a fresh empty leaf.
    pub fn ask_fresh(&mut self, slot: usize) -> bool {
        match self.get_mut(slot) {
            Some(p) if p.fresh && matches!(p.kind, Kind::Leaf { surface: None }) => {
                p.fresh = false;
                self.epoch = self.epoch.saturating_add(1);
                true
            }
            _ => false,
        }
    }

    /// The ids of every fresh leaf, in every workspace (a departing session's
    /// panes that nobody filled).
    pub fn fresh_ids(&self) -> Vec<u32> {
        self.panes
            .iter()
            .flatten()
            .filter(|p| p.fresh)
            .map(|p| p.id)
            .collect()
    }

    /// The first leaf under `slot`, each container's open child first, that is
    /// not backgrounded: a pane the session can use, where `first_leaf` may
    /// answer the console renderer's leaf. In plain child order it could answer
    /// a stack's closed tile, and the keys would go to a tile nobody sees.
    pub fn first_unbackgrounded_leaf(&self, slot: usize) -> Option<usize> {
        let p = self.get(slot)?;
        match &p.kind {
            Kind::Leaf { .. } => (!p.backgrounded).then_some(slot),
            Kind::Container { children, active, .. } => children
                .get(*active)
                .into_iter()
                .chain(children)
                .find_map(|&c| self.first_unbackgrounded_leaf(c)),
        }
    }

    /// The number of the workspace `slot` lives in, active or not.
    pub fn workspace_number_of(&self, slot: usize) -> Option<u8> {
        self.get(slot)?;
        let top = self.top_of(slot);
        self.workspaces
            .iter()
            .find(|w| w.root == top)
            .map(|w| w.number)
    }

    /// Every leaf of `slot`'s workspace outside `slot`'s own subtree -- what
    /// the workspace keeps if `slot` goes.
    pub fn leaves_beside(&self, slot: usize) -> Vec<usize> {
        let mut out = Vec::new();
        if self.get(slot).is_some() {
            self.leaves_outside(self.top_of(slot), slot, &mut out);
        }
        out
    }

    fn leaves_outside(&self, at: usize, skip: usize, out: &mut Vec<usize>) {
        if at == skip {
            return;
        }
        match self.get(at).map(|p| &p.kind) {
            Some(Kind::Leaf { .. }) => out.push(at),
            Some(Kind::Container { children, .. }) => {
                for &c in children {
                    self.leaves_outside(c, skip, out);
                }
            }
            None => {}
        }
    }

    /// HALCYON-WORKSPACES, "Under a session": does the pane at `slot` stay,
    /// empty and fresh, when its tile goes? `seat(n)`: surface n is the
    /// declared seat's (a session tile); `system(n)`: a live system surface
    /// (the console renderer's). Only while the session goes on -- a seat
    /// surface is hosted outside `slot`, so the session's last tile of all
    /// still closes outright and ends it -- and only when `slot` is the last
    /// usable pane of its workspace (`rest_unusable`). The principals are the
    /// caller's to answer: the tree holds surfaces, not who owns them.
    pub fn keeps_place(
        &self,
        slot: usize,
        seat: impl Fn(usize) -> bool,
        system: impl Fn(usize) -> bool,
    ) -> bool {
        let inside = self.subtree_surfaces(slot);
        let goes_on = self
            .hosted_leaves()
            .iter()
            .any(|&(_, n)| !inside.contains(&n) && seat(n));
        goes_on && self.rest_unusable(slot, system)
    }

    /// Would `slot`'s going leave its workspace without a pane a session can
    /// use -- every other leaf there hosting a system surface? An empty leaf
    /// is usable (its placard offers a shell), and so is one hosting a dead
    /// or a session surface. Vacuously true for a workspace's root.
    pub fn rest_unusable(&self, slot: usize, system: impl Fn(usize) -> bool) -> bool {
        self.leaves_beside(slot)
            .iter()
            .all(|&l| self.leaf_surface(l).is_some_and(&system))
    }

    /// Re-stamp every EMPTY leaf `from` owns to `to` (a session takeover: the
    /// seat's empty panes are the new seat's). Returns how many.
    pub fn restamp_empties(&mut self, from: u32, to: u32) -> usize {
        let mut n = 0;
        for p in self.panes.iter_mut().flatten() {
            if p.owner_principal == from && matches!(p.kind, Kind::Leaf { surface: None }) {
                p.owner_principal = to;
                n += 1;
            }
        }
        n
    }

    fn alloc(&mut self, parent: Option<usize>, kind: Kind) -> Option<usize> {
        let live = self.panes.iter().filter(|p| p.is_some()).count();
        if live >= MAX_PANES {
            return None;
        }
        // Ids are never reused, so exhaustion REFUSES rather than wraps (a
        // wrap would alias a live id); 2^32 allocations away, but the
        // counter is driven by a client verb, so it fails clean.
        let id = self.id_seq.checked_add(1)?;
        self.id_seq = id;
        let p = Pane {
            id,
            parent,
            kind,
            role: Role::Content,
            focusable: true,
            tag: String::new(),
            rect: Rect::ZERO,
            content: Rect::ZERO,
            tagbar: Rect::ZERO,
            status: Status::Resting,
            visible: false,
            claim_token: None,
            owner_principal: 0,
            creator_conn: 0,
            creator_peer: 0,
            backgrounded: false,
            fresh: false,
            weight: DEFAULT_WEIGHT,
            dividers: Vec::new(),
            separator: Rect::ZERO,
        };
        let slot = match self.panes.iter().position(|s| s.is_none()) {
            Some(i) => {
                self.panes[i] = Some(p);
                i
            }
            None => {
                self.panes.push(Some(p));
                self.panes.len() - 1
            }
        };
        Some(slot)
    }

    pub fn get(&self, slot: usize) -> Option<&Pane> {
        self.panes.get(slot).and_then(|p| p.as_ref())
    }
    pub fn get_mut(&mut self, slot: usize) -> Option<&mut Pane> {
        self.panes.get_mut(slot).and_then(|p| p.as_mut())
    }

    pub fn slot_of_id(&self, id: u32) -> Option<usize> {
        self.panes
            .iter()
            .position(|p| p.as_ref().map_or(false, |p| p.id == id))
    }

    pub fn id_of(&self, slot: usize) -> Option<u32> {
        self.get(slot).map(|p| p.id)
    }

    /// All live (slot, id) pairs, slot-ordered (readdir).
    pub fn live_ids(&self) -> Vec<(usize, u32)> {
        self.panes
            .iter()
            .enumerate()
            .filter_map(|(i, p)| p.as_ref().map(|p| (i, p.id)))
            .collect()
    }

    pub fn is_leaf(&self, slot: usize) -> bool {
        matches!(self.get(slot).map(|p| &p.kind), Some(Kind::Leaf { .. }))
    }

    pub fn leaf_surface(&self, slot: usize) -> Option<usize> {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Leaf { surface }) => *surface,
            _ => None,
        }
    }

    /// H-4b-2: is `slot` an EMPTY leaf (a leaf hosting no surface)? The
    /// unit the claim mint and the session reap both key on -- ownership
    /// (`owner_principal`) is meaningful only for these.
    pub fn is_empty_leaf(&self, slot: usize) -> bool {
        matches!(
            self.get(slot).map(|p| &p.kind),
            Some(Kind::Leaf { surface: None })
        )
    }

    /// H-4b-2: the recorded owner principal of `slot` (0 = the renderer's /
    /// the environment, and the default for a missing slot). Meaningful for
    /// an empty leaf; an occupied leaf's real owner is its surface's.
    pub fn pane_owner_principal(&self, slot: usize) -> u32 {
        self.get(slot).map_or(0, |p| p.owner_principal)
    }

    /// H-4b-2: stamp `slot`'s owner principal (called after `split` with
    /// the splitting actor's principal, and by the reap to hand a reaped
    /// root-leaf back to the environment).
    pub fn set_owner_principal(&mut self, slot: usize, principal: u32) {
        if let Some(p) = self.get_mut(slot) {
            p.owner_principal = principal;
        }
    }

    /// H-4d: the conn that split `slot` into being (0 = none / released).
    pub fn pane_creator(&self, slot: usize) -> u64 {
        self.get(slot).map_or(0, |p| p.creator_conn)
    }

    /// H-4d: stamp `slot`'s creator conn (after a ctl `split`, on both
    /// resulting empties -- the splitter's, like the owner principal).
    pub fn set_creator(&mut self, slot: usize, conn: u64, peer: u64) {
        if let Some(p) = self.get_mut(slot) {
            p.creator_conn = conn;
            p.creator_peer = peer;
        }
    }

    /// H-4d: release every reservation `conn` holds (its retire). Returns
    /// how many EMPTY leaves were reserved to it -- the count the session
    /// compositor must be told about (a released leaf is now claimable by
    /// the principal's other conns, and no geometry changes to announce it).
    pub fn release_creator(&mut self, conn: u64) -> usize {
        if conn == 0 {
            return 0;
        }
        let mut released = 0;
        for p in self.panes.iter_mut().flatten() {
            if p.creator_conn == conn {
                p.creator_conn = 0;
                p.creator_peer = 0;
                if matches!(p.kind, Kind::Leaf { surface: None }) {
                    released += 1;
                }
            }
        }
        released
    }

    /// The leaf hosting surface `n` (linear scan; the table is small).
    pub fn find_hosting(&self, n: usize) -> Option<usize> {
        self.panes.iter().enumerate().find_map(|(i, p)| match p {
            Some(Pane {
                kind: Kind::Leaf { surface: Some(s) },
                ..
            }) if *s == n => Some(i),
            _ => None,
        })
    }

    /// Where hosted surface `n` shows: its pane's content rect. None while
    /// the pane is hidden.
    pub fn content_of(&self, n: usize) -> Option<Rect> {
        let p = self.get(self.find_hosting(n)?)?;
        p.visible.then_some(p.content)
    }

    /// The VISIBLE hosted surface whose pane content rect contains display
    /// point (x, y), with that content rect (the caller translates to
    /// surface-relative coords -- G-7c pointer routing: events go to the
    /// surface UNDER the pointer). Visible content rects never overlap
    /// (the geometry pass tiles them; zoom hides every other pane), so
    /// the first hit is the only hit.
    pub fn surface_at(&self, x: u32, y: u32) -> Option<(usize, Rect)> {
        self.panes.iter().flatten().find_map(|p| match p.kind {
            Kind::Leaf { surface: Some(n) }
                if p.visible
                    && x >= p.content.x
                    && x < p.content.x.saturating_add(p.content.w)
                    && y >= p.content.y
                    && y < p.content.y.saturating_add(p.content.h) =>
            {
                Some((n, p.content))
            }
            _ => None,
        })
    }

    /// Split leaf `slot`: same-mode parents FLATTEN (sibling insert),
    /// different-mode ones NEST. Returns the NEW empty leaf's slot; focus
    /// moves to it (the auto-host target).
    ///
    /// Under the Instrument profile the node split is `split_target`'s --
    /// a stacked leaf's split-mode split acts on its STACK (HALCYON-INSTRUMENT
    /// 6.1, 2026-09-16) -- so no caller can nest a container inside one.
    pub fn split(&mut self, slot: usize, mode: Mode) -> Option<usize> {
        self.split_for(slot, mode, true)
    }

    /// `split`; `takes_focus` false leaves the focus where it is, and every container open on the child
    /// it was open on: the new leaf is there and nobody's keys go to it.
    pub fn split_for(&mut self, slot: usize, mode: Mode, takes_focus: bool) -> Option<usize> {
        if !self.is_leaf(slot) {
            return None;
        }
        let slot = self.split_target(slot, mode)?;
        let parent = self.get(slot)?.parent;
        if let Some(pi) = parent {
            let same = matches!(self.get(pi)?.kind,
                Kind::Container { mode: m, .. } if m == mode);
            if same {
                // The newcomer takes an equal share of the container: the
                // mean of its siblings' weights, computed BEFORE it joins,
                // so the siblings' ratios among themselves stand.
                let share = self.sibling_mean(pi);
                let new_leaf = self.alloc(Some(pi), Kind::Leaf { surface: None })?;
                if let Some(Kind::Container {
                    children, active, ..
                }) = self.get_mut(pi).map(|p| &mut p.kind)
                {
                    let at = children.iter().position(|&c| c == slot).unwrap_or(0);
                    children.insert(at + 1, new_leaf);
                    if takes_focus {
                        *active = at + 1;
                    } else if *active > at {
                        *active += 1; // the same child, one place on
                    }
                }
                self.get_mut(new_leaf).unwrap().weight = share;
                // Round 1 F2, the FLATTEN branch. `split` moves focus in TWO
                // places, and a guard on one of them is not a property of the
                // function -- the same shape as W-1a F2, where the zoom guard
                // went on one carve of two and the other was the one that
                // shipped. Same reason as the nest branch: `host_for` places
                // the next surface at `self.focused`.
                if takes_focus && self.in_active_root(new_leaf) {
                    self.set_focus(new_leaf);
                }
                self.epoch = self.epoch.saturating_add(1);
                return Some(new_leaf);
            }
        }
        // Nest: the node's position becomes a container [node, new-leaf] --
        // the node a leaf, or under Instrument a whole stack.
        // The container stands where the node stood, so it takes the node's
        // weight in the parent; inside it the two halve (equal defaults).
        let leaf_weight = self.get(slot)?.weight;
        let container = self.alloc(
            parent,
            Kind::Container {
                mode,
                children: Vec::new(),
                active: usize::from(takes_focus),
            },
        )?;
        let new_leaf = match self.alloc(Some(container), Kind::Leaf { surface: None }) {
            Some(l) => l,
            None => {
                self.panes[container] = None; // roll back the container
                return None;
            }
        };
        match parent {
            Some(pi) => {
                if let Some(Kind::Container { children, .. }) =
                    self.get_mut(pi).map(|p| &mut p.kind)
                {
                    if let Some(at) = children.iter().position(|&c| c == slot) {
                        children[at] = container;
                    }
                }
            }
            None => self.reseat_root(slot, container),
        }
        self.get_mut(slot).unwrap().parent = Some(container);
        self.get_mut(slot).unwrap().weight = DEFAULT_WEIGHT;
        self.get_mut(container).unwrap().weight = leaf_weight;
        if let Some(Kind::Container { children, .. }) = self.get_mut(container).map(|p| &mut p.kind)
        {
            children.push(slot);
            children.push(new_leaf);
        }
        // Round 1 F2: a split of a DORMANT pane must not drag focus out of
        // the active tree. Not cosmetic -- `host_for` places the next surface
        // at `self.focused`, so the next client would be hosted into an
        // invisible workspace and never seen.
        if takes_focus && self.in_active_root(new_leaf) {
            self.set_focus(new_leaf);
        }
        self.epoch = self.epoch.saturating_add(1);
        Some(new_leaf)
    }

    /// HALCYON-INSTRUMENT 6.1 (2026-09-16): the node a split of leaf `slot`
    /// in `mode` acts on. Under the Instrument profile a stack's members are
    /// TILES, so a split never nests inside a `Stacked` or `Tabbed`
    /// container:
    ///
    /// - a split mode (`SplitH` / `SplitV`) on a tile of one acts on the
    ///   STACK -- the new pane lands beside it, as the kit's `splitFocused`
    ///   replaces the whole pane;
    /// - the stack's OWN mode joins it (a flatten, the new tile);
    /// - the other stack-like mode could only build a container inside the
    ///   stack, so there is no target (`None`).
    ///
    /// The walk climbs while the parent is stack-like, so even a tree that
    /// already holds a stack inside a stack (built under legacy, before the
    /// rule) is split beside its outermost one rather than deeper into it.
    /// The leaf itself under legacy, and for a leaf whose parent is a split.
    pub fn split_target(&self, slot: usize, mode: Mode) -> Option<usize> {
        if self.profile != Profile::Instrument {
            return Some(slot);
        }
        let mut t = slot;
        loop {
            let Some(pi) = self.get(t).and_then(|p| p.parent) else {
                return Some(t);
            };
            match self.get(pi).map(|p| &p.kind) {
                Some(Kind::Container {
                    mode: pm @ (Mode::Stacked | Mode::Tabbed),
                    ..
                }) => {
                    if *pm == mode {
                        return if self.is_leaf(t) { Some(t) } else { None };
                    }
                    if !matches!(mode, Mode::SplitH | Mode::SplitV) {
                        return None;
                    }
                    t = pi;
                }
                _ => return Some(t),
            }
        }
    }

    /// The mode of `slot`'s parent when that parent is a stack (`Stacked` or
    /// `Tabbed`) -- the container a new tile beside `slot` joins.
    pub fn stack_parent_mode(&self, slot: usize) -> Option<Mode> {
        let pi = self.get(slot)?.parent?;
        match self.get(pi).map(|p| &p.kind) {
            Some(Kind::Container {
                mode: m @ (Mode::Stacked | Mode::Tabbed),
                ..
            }) => Some(*m),
            _ => None,
        }
    }

    /// HALCYON-INSTRUMENT 6.1 (Super+N, 2026-09-16): the mode a NEW TILE
    /// beside leaf `slot` is split in -- its stack's own mode when `slot` is
    /// a tile of one, so the newcomer joins it; else `Stacked`, so a lone
    /// tile becomes a stack of two.
    pub fn new_tile_mode(&self, slot: usize) -> Mode {
        self.stack_parent_mode(slot).unwrap_or(Mode::Stacked)
    }

    /// HALCYON-INSTRUMENT 6.1 (2026-09-16): is a `mode` on `slot` refused
    /// because it would make a CONTAINER a stack member? Under the Instrument
    /// profile a stack-like mode on a target holding a container child is --
    /// the refusal `Super+S`, `Super+Shift+T` and the `mode` verb all meet,
    /// through `set_mode`. False under legacy and for the split modes.
    pub fn stacking_refused(&self, slot: usize, mode: Mode) -> bool {
        if self.profile != Profile::Instrument || !matches!(mode, Mode::Stacked | Mode::Tabbed) {
            return false;
        }
        let Some(t) = self.mode_target(slot) else {
            return false;
        };
        match self.get(t).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.iter().any(|&c| !self.is_leaf(c)),
            _ => false,
        }
    }

    /// The mean of the weights of the children `container` divides, round
    /// half up, at least 1 -- the equal share a newcomer takes (5.2). A
    /// backgrounded child takes no share of the division (`divide_list`,
    /// F2), so its weight has no say in the mean. `DEFAULT_WEIGHT` for a
    /// container with no children or a non-container.
    fn sibling_mean(&self, container: usize) -> u16 {
        let kids: Vec<usize> = match self.get(container).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) if !children.is_empty() => {
                Self::divide_list(children, |c| self.is_bg_subtree(c))
            }
            _ => return DEFAULT_WEIGHT,
        };
        let sum: u64 = kids.iter().map(|&c| self.get(c).map_or(1, |p| p.weight) as u64).sum();
        let n = kids.len() as u64;
        (((sum + n / 2) / n).clamp(1, u16::MAX as u64)) as u16
    }

    /// HALCYON-INSTRUMENT 5.2: set `slot`'s weight in its parent's division
    /// (`1..=65535`; a root has no division). False = refused; the epoch
    /// moves only when the value did.
    pub fn set_weight(&mut self, slot: usize, w: u16) -> bool {
        if w == 0 {
            return false;
        }
        let p = match self.get_mut(slot) {
            Some(p) if p.parent.is_some() => p,
            _ => return false,
        };
        if p.weight != w {
            p.weight = w;
            self.epoch = self.epoch.saturating_add(1);
        }
        true
    }

    /// Host surface `n` into the focused leaf if empty, else split the
    /// focused leaf (orientation by aspect) and host into the new leaf.
    /// Returns the hosting slot (None: pane table exhausted).
    pub fn host(&mut self, n: usize) -> Option<usize> {
        self.host_for(n, 0, 0)
    }

    /// `host`, for a surface conn `conn` of process `peer` creates: a
    /// focused EMPTY leaf that another live PROCESS split (`creator_conn`
    /// + `creator_peer`, H-4d) is that process's until its conn goes --
    /// treated as occupied here, so the surface splits beside it instead of
    /// taking a restore tool's leaf out from under its tag (the claim mint
    /// already refused such a leaf; a claim-less create fell through to this
    /// focused-leaf fallback). Keyed on the PROCESS, not the conn: a program
    /// that splits on one conn and hosts on another (the battery's control
    /// conn + its per-surface conns) fills its own leaf as before. `conn` 0
    /// = the environment, never held off.
    pub fn host_for(&mut self, n: usize, conn: u64, peer: u64) -> Option<usize> {
        self.host_with(n, conn, peer, true)
    }

    /// `host_for`, for a surface that may say it takes no focus (`create ... nofocus`): it stands beside the
    /// focused tile, which keeps the keys. An empty leaf that has the focus still takes the surface, and keeps it.
    pub fn host_with(&mut self, n: usize, conn: u64, peer: u64, takes_focus: bool) -> Option<usize> {
        let f = self.focused;
        let reserved_elsewhere = conn != 0
            && self.get(f).map_or(false, |p| {
                p.creator_conn != 0 && p.creator_conn != conn && p.creator_peer != peer
            });
        if !reserved_elsewhere {
            if let Some(p) = self.get_mut(f) {
                if let Kind::Leaf { surface: s @ None } = &mut p.kind {
                    *s = Some(n);
                    // A new program takes the tile: its status starts fresh.
                    p.status = Status::Resting;
                    p.claim_token = None;
                    p.fresh = false;
                    // r2 F2 (P0): the H-4d reservation has SERVED ITS PURPOSE
                    // the moment the leaf is FILLED. Holding it past that made
                    // `subtree_reserved` true for every leaf halcyond ever
                    // split -- its session conn outlives the session's tiles --
                    // which silently disabled the ratified vanish rule.
                    p.creator_conn = 0;
                    p.creator_peer = 0;
                    self.epoch = self.epoch.saturating_add(1);
                    return Some(f);
                }
            }
        }
        let r = self.get(f)?.content;
        let mut mode = if r.w >= r.h {
            Mode::SplitH
        } else {
            Mode::SplitV
        };
        if self.profile == Profile::Instrument {
            if let Some(pm) = self.stack_parent_mode(f) {
                // HALCYON-INSTRUMENT 6.1 (2026-09-16): a window opened from a
                // stacked tile JOINS THE STACK as a new tile. An aspect split
                // here would nest a split inside the stack slot -- the blank
                // header and vanishing tiles the operator hit with tyr-quake.
                // A join that will not fit is refused like a full pane table.
                if !self.split_fits(f, pm) {
                    return None;
                }
                mode = pm;
            } else if !self.split_fits(f, mode) {
                // HALCYON-INSTRUMENT 5.2: the minima hold on every growth.
                // When the aspect split would leave a pane below them, the
                // new tile joins the focused leaf's STACK instead (a fresh
                // stack of two nests here) -- the mockup's own answer to a
                // full pane; and when even that will not fit, the host is
                // refused like a full pane table.
                if self.split_fits(f, Mode::Stacked) {
                    mode = Mode::Stacked;
                } else {
                    return None;
                }
            }
        }
        let leaf = self.split_for(f, mode, takes_focus)?;
        if let Some(Kind::Leaf { surface }) = self.get_mut(leaf).map(|p| &mut p.kind) {
            *surface = Some(n);
        }
        self.epoch = self.epoch.saturating_add(1);
        Some(leaf)
    }

    /// H-4b: host surface `n` into the SPECIFIC empty leaf `slot` (the
    /// claim-token placement path) -- never splits, never moves focus (the
    /// tool arranges the whole skeleton, then sets focus once). Returns
    /// `slot` on success; None if `slot` is not an empty leaf (a container,
    /// a bad slot, or a leaf hosted since the claim was minted). Clears the
    /// leaf's claim regardless of the surface it now holds.
    pub fn host_into(&mut self, n: usize, slot: usize) -> Option<usize> {
        let p = self.get_mut(slot)?;
        if let Kind::Leaf { surface: s @ None } = &mut p.kind {
            *s = Some(n);
            p.status = Status::Resting;
            p.claim_token = None;
            p.fresh = false;
            // r2 F2 (P0): filled means the reservation is spent. See `host_for`.
            p.creator_conn = 0;
            p.creator_peer = 0;
            self.epoch = self.epoch.saturating_add(1);
            Some(slot)
        } else {
            None
        }
    }

    /// H-4b: mint a placement claim on the empty leaf `slot`. Returns false
    /// (nothing stored) unless `slot` is an EMPTY leaf -- an occupied leaf
    /// or a container is not claimable. Last mint wins (a fresh read
    /// re-tokens the leaf); a matching `create claim=` consumes it.
    pub fn mint_claim(&mut self, slot: usize, token: u128) -> bool {
        match self.get_mut(slot) {
            Some(Pane {
                kind: Kind::Leaf { surface: None },
                claim_token,
                ..
            }) => {
                *claim_token = Some(token);
                true
            }
            _ => false,
        }
    }

    /// H-4b: the empty leaf whose live claim matches `token`, if any
    /// (non-consuming; `consume_claim` spends it).
    fn find_claim(&self, token: u128) -> Option<usize> {
        self.panes.iter().position(|p| {
            matches!(
                p,
                Some(Pane {
                    kind: Kind::Leaf { surface: None },
                    claim_token: Some(t),
                    ..
                }) if *t == token
            )
        })
    }

    /// H-4b: spend the claim `token` -- clear it (one-shot) and return the
    /// empty leaf it named. None if no empty leaf carries it (a bad/stale
    /// token, or the leaf was hosted since the mint). The caller hosts into
    /// the returned slot; a replay of the same token lands nothing.
    pub fn consume_claim(&mut self, token: u128) -> Option<usize> {
        let slot = self.find_claim(token)?;
        if let Some(p) = self.get_mut(slot) {
            p.claim_token = None;
        }
        Some(slot)
    }

    /// Close a pane. A leaf is removed (root: stays as an empty leaf); a
    /// container closes its whole subtree. Single-child containers
    /// dissolve. Returns the surfaces unhosted by the close.
    pub fn close(&mut self, slot: usize) -> Vec<usize> {
        let mut unhosted = Vec::new();
        self.close_inner(slot, &mut unhosted);
        self.epoch = self.epoch.saturating_add(1);
        unhosted
    }

    fn close_inner(&mut self, slot: usize, unhosted: &mut Vec<usize>) {
        // Collect the subtree's hosted surfaces first.
        self.collect_surfaces(slot, unhosted);
        if let Some(wi) = self.workspace_of_root(slot) {
            // The root never leaves; it collapses back to an empty leaf.
            let kids: Vec<usize> = match self.get(slot).map(|p| &p.kind) {
                Some(Kind::Container { children, .. }) => children.clone(),
                _ => Vec::new(),
            };
            if let Some(p) = self.get_mut(slot) {
                p.kind = Kind::Leaf { surface: None };
                p.status = Status::Resting;
                p.claim_token = None;
                // r2 F2 (P0): a collapsed root is a PRISTINE root -- the rest
                // of this block already says so. A reservation that outlived
                // the tile it was stamped beside pinned the workspace forever.
                //
                // r3 F2, the cost, recorded rather than hidden: any peer may
                // close an EMPTY leaf (`subtree_surfaces` is empty, so the
                // ownership walk's `.all()` is vacuously true -- deliberate,
                // see server.rs), so a peer closing a reserved skeleton root
                // now lets that workspace VANISH where it used to persist.
                // Accepted: the `claim_token = None` on the line above already
                // destroyed the tool's placement, and a stale claim degrades
                // to focus placement rather than failing.
                p.creator_conn = 0;
                p.creator_peer = 0;
                p.fresh = false;
                // Nor does the last program's `role` or tag outlive it.
                p.role = Role::Content;
                p.focusable = true;
                p.tag.clear();
                p.weight = DEFAULT_WEIGHT;
                p.dividers.clear();
                p.separator = Rect::ZERO;
            }
            // HALCYON-WORKSPACES 4: free only THIS root's descendants.
            // Before workspaces this freed the WHOLE POOL -- "the subtree was
            // the whole tree" was true with one root and is false with nine:
            // it would annihilate every other workspace's tree and leave
            // `workspaces` pointing at freed slots. The children must be read
            // BEFORE the kind above is replaced, or there is nothing to walk.
            for c in kids {
                self.free_subtree(c);
            }
            // Round 1 F1 (P0): this arm tested `slot == self.root()` -- the
            // ACTIVE root -- so an INACTIVE workspace's root fell through to
            // the parentless early return below and freed nothing, unhosted
            // nothing, and still handed the caller every surface
            // `collect_surfaces` had collected. The leaf went on naming a
            // surface slot the caller then freed, and surface slots ARE
            // reused (first-free), so the next client's surface surfaced
            // inside another principal's pane.
            if wi == self.active {
                self.set_focus(slot);
            } else if let Some(id) = self.id_of(slot) {
                self.workspaces[wi].focused = id;
            }
            return;
        }
        let parent = match self.get(slot).and_then(|p| p.parent) {
            Some(p) => p,
            None => return,
        };
        self.free_subtree(slot);
        self.drop_child(parent, slot);
        // Fix focus if it pointed into the closed subtree.
        if self.get(self.focused).is_none() {
            let f = self.first_leaf(parent).unwrap_or(self.root());
            self.set_focus(f);
        }
        self.dissolve_if_single(parent);
    }

    /// Take `slot` out of `parent`'s children. HALCYON-INSTRUMENT 6.5, the
    /// successor rule: the open child is then the one at the removed index, else
    /// the previous one. Removing a child BEFORE the open one shifts the open one
    /// down by a slot, so the index follows it -- without this the open tile of
    /// [A, B, C*, D] became D when A went (the index stayed 2 and now named D).
    fn drop_child(&mut self, parent: usize, slot: usize) {
        if let Some(Kind::Container {
            children, active, ..
        }) = self.get_mut(parent).map(|p| &mut p.kind)
        {
            if let Some(at) = children.iter().position(|&c| c == slot) {
                children.remove(at);
                if at < *active {
                    *active -= 1;
                } else if *active >= children.len() && !children.is_empty() {
                    *active = children.len() - 1;
                }
            }
        }
    }

    /// Every hosted surface in the subtree at `slot` (the pane-tree trust
    /// model's ownership question: a client owns a subtree iff every one of
    /// these is its own).
    pub fn subtree_surfaces(&self, slot: usize) -> Vec<usize> {
        let mut out = Vec::new();
        self.collect_surfaces(slot, &mut out);
        out
    }

    /// F2: every hosted leaf in `slot`'s subtree as (leaf slot, surface) --
    /// the ownership walk's input, so a caller can consult the LEAF's stable
    /// tree `backgrounded` flag rather than the surface's visibility-derived
    /// one (which clears the moment a tab hides the leaf).
    pub fn subtree_hosted(&self, slot: usize) -> Vec<(usize, usize)> {
        let mut out = Vec::new();
        self.collect_hosted(slot, &mut out);
        out
    }

    fn collect_hosted(&self, slot: usize, out: &mut Vec<(usize, usize)>) {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Leaf { surface: Some(n) }) => out.push((slot, *n)),
            Some(Kind::Container { children, .. }) => {
                for &c in children.clone().iter() {
                    self.collect_hosted(c, out);
                }
            }
            _ => {}
        }
    }

    fn collect_surfaces(&self, slot: usize, out: &mut Vec<usize>) {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Leaf { surface: Some(n) }) => out.push(*n),
            Some(Kind::Container { children, .. }) => {
                for &c in children.clone().iter() {
                    self.collect_surfaces(c, out);
                }
            }
            _ => {}
        }
    }

    fn free_subtree(&mut self, slot: usize) {
        let kids: Vec<usize> = match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.clone(),
            _ => Vec::new(),
        };
        for c in kids {
            self.free_subtree(c);
        }
        self.panes[slot] = None;
    }

    /// A container left with one child dissolves: the child takes its
    /// place (in the grandparent, or as root).
    fn dissolve_if_single(&mut self, slot: usize) {
        let (only, gp, weight) = match self.get(slot) {
            Some(Pane {
                kind: Kind::Container { children, .. },
                parent,
                weight,
                ..
            }) if children.len() == 1 => (children[0], *parent, *weight),
            _ => return,
        };
        // The survivor stands where the container stood, and takes its
        // share of the grandparent's division (5.2).
        self.get_mut(only).unwrap().weight = weight;
        match gp {
            Some(g) => {
                if let Some(Kind::Container { children, .. }) = self.get_mut(g).map(|p| &mut p.kind)
                {
                    if let Some(at) = children.iter().position(|&c| c == slot) {
                        children[at] = only;
                    }
                }
                self.get_mut(only).unwrap().parent = Some(g);
            }
            None => {
                self.reseat_root(slot, only);
                self.get_mut(only).unwrap().parent = None;
            }
        }
        self.panes[slot] = None;
        if self.focused == slot {
            let f = self.first_leaf(only).unwrap_or(self.root());
            self.set_focus(f);
        }
    }

    /// The first focusable leaf under `slot` (depth-first, active-first
    /// for tab/stack containers).
    pub fn first_leaf(&self, slot: usize) -> Option<usize> {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Leaf { .. }) => Some(slot),
            Some(Kind::Container {
                children, active, ..
            }) => {
                let mut order: Vec<usize> = Vec::new();
                if *active < children.len() {
                    order.push(children[*active]);
                }
                for &c in children.iter() {
                    if !order.contains(&c) {
                        order.push(c);
                    }
                }
                for c in order {
                    if let Some(l) = self.first_leaf(c) {
                        return Some(l);
                    }
                }
                None
            }
            None => None,
        }
    }

    /// Focus a leaf (containers focus their first leaf). False = no
    /// focusable leaf there.
    pub fn focus(&mut self, slot: usize) -> bool {
        // Round 1 F2: `slot_of_id` is global BY DESIGN, so an id names a pane
        // in any workspace -- and every focus-moving verb funnels through
        // here. A dormant target routed keys to an invisible tile, pulled
        // `host_for` (which places the next surface at `self.focused`) into
        // the wrong tree, and was then PERSISTED as the workspace's
        // remembered focus by the next switch. W-1a's guard fixed what got
        // DRAWN; this fixes what can be REACHED.
        if !self.in_active_root(slot) {
            return false;
        }
        match self.first_leaf(slot) {
            Some(l) => {
                self.set_focus(l);
                true
            }
            None => false,
        }
    }

    /// The one place that moves the focus: `leaf`, of the active workspace,
    /// takes it and becomes the open child of every container above it. In a tab
    /// or a stack that puts it on the screen, so the keys never go to a tile
    /// nobody sees; in a split it is what the container opens on if it is made a
    /// stack later.
    fn set_focus(&mut self, leaf: usize) {
        if self.focused != leaf {
            self.focused = leaf;
            self.epoch = self.epoch.saturating_add(1);
        }
        let mut cur = leaf;
        while let Some(pi) = self.get(cur).and_then(|p| p.parent) {
            if let Some(Kind::Container {
                children, active, ..
            }) = self.get_mut(pi).map(|p| &mut p.kind)
            {
                if let Some(at) = children.iter().position(|&c| c == cur) {
                    if *active != at {
                        *active = at;
                        self.epoch = self.epoch.saturating_add(1);
                    }
                }
            }
            cur = pi;
        }
    }

    /// The container a `mode` on `slot` acts on: the pane itself, or a
    /// leaf's parent (the i3 shape). None = nothing to act on.
    pub fn mode_target(&self, slot: usize) -> Option<usize> {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { .. }) => Some(slot),
            Some(Kind::Leaf { .. }) => self.get(slot).and_then(|p| p.parent),
            None => None,
        }
    }

    /// Set a container's mode (a leaf targets its parent container --
    /// the i3 shape). False = no container to act on, or (Instrument) a
    /// stacking that would make a container a stack member
    /// (`stacking_refused`).
    pub fn set_mode(&mut self, slot: usize, mode: Mode) -> bool {
        if self.stacking_refused(slot, mode) {
            return false;
        }
        let target = self.mode_target(slot);
        match target {
            Some(t) => {
                if let Some(Kind::Container { mode: m, .. }) = self.get_mut(t).map(|p| &mut p.kind)
                {
                    if *m != mode {
                        *m = mode;
                        self.epoch = self.epoch.saturating_add(1);
                    }
                    true
                } else {
                    false
                }
            }
            None => false,
        }
    }

    /// The zoomed pane's public id (None = not zoomed).
    pub fn zoom_id(&self) -> Option<u32> {
        self.zoomed_id
    }

    /// Toggle zoom on a LEAF: zoomed fills the display alone (recompute
    /// hides everything else; the tree is untouched). Zooming focuses the
    /// leaf; re-zooming the zoomed pane restores the layout.
    pub fn zoom_toggle(&mut self, slot: usize) -> bool {
        // Refuse a target outside the active tree at the SETTER. Both carves
        // already decline to honour such a zoom, but relying on two
        // independent carves to ignore a bad value is precisely the shape
        // that produced W-1a F2, where one of the two forgot -- and the
        // shipped one was the one that forgot.
        if !self.is_leaf(slot) || !self.in_active_root(slot) {
            return false;
        }
        let id = match self.id_of(slot) {
            Some(id) => id,
            None => return false,
        };
        if self.zoomed_id == Some(id) {
            self.zoomed_id = None;
        } else {
            self.zoomed_id = Some(id);
            self.focus(slot);
        }
        self.epoch = self.epoch.saturating_add(1);
        true
    }

    /// Drop the zoom (structural mutations restore the layout first --
    /// the tmux rule). No-op when not zoomed.
    pub fn unzoom(&mut self) {
        if self.zoomed_id.take().is_some() {
            self.epoch = self.epoch.saturating_add(1);
        }
    }

    /// Move focus SPATIALLY (G-6c; the Super+arrow walk): among visible
    /// focusable leaves, pick the nearest one strictly in `dir` with
    /// orthogonal overlap. False = no candidate (edge of the screen, or
    /// zoomed -- only one leaf is visible then).
    pub fn focus_dir(&mut self, dir: Dir) -> bool {
        match self.neighbor_dir(dir) {
            Some(s) => self.focus(s),
            None => false,
        }
    }

    /// The leaf `focus_dir` would move to, without moving (the pane-tree
    /// gate asks before it lets a client walk focus onto a tile).
    pub fn neighbor_dir(&self, dir: Dir) -> Option<usize> {
        let fr = match self.get(self.focused) {
            Some(p) => p.rect,
            None => return None,
        };
        let overlap = |a1: u32, l1: u32, a2: u32, l2: u32| -> u32 {
            let lo = a1.max(a2);
            let hi = (a1 + l1).min(a2 + l2);
            hi.saturating_sub(lo)
        };
        let mut best: Option<(usize, u32, u32)> = None; // (slot, dist, overlap)
        for (slot, _) in self.live_ids() {
            if slot == self.focused || !self.is_leaf(slot) {
                continue;
            }
            let p = self.get(slot).unwrap();
            if !p.visible || !p.focusable {
                continue;
            }
            let r = p.rect;
            let (ok, dist, ov) = match dir {
                Dir::Left => (
                    r.x + r.w <= fr.x,
                    fr.x - (r.x + r.w).min(fr.x),
                    overlap(r.y, r.h, fr.y, fr.h),
                ),
                Dir::Right => (
                    fr.x + fr.w <= r.x,
                    r.x.saturating_sub(fr.x + fr.w),
                    overlap(r.y, r.h, fr.y, fr.h),
                ),
                Dir::Up => (
                    r.y + r.h <= fr.y,
                    fr.y - (r.y + r.h).min(fr.y),
                    overlap(r.x, r.w, fr.x, fr.w),
                ),
                Dir::Down => (
                    fr.y + fr.h <= r.y,
                    r.y.saturating_sub(fr.y + fr.h),
                    overlap(r.x, r.w, fr.x, fr.w),
                ),
            };
            if !ok || ov == 0 {
                continue;
            }
            let better = match best {
                None => true,
                Some((_, bd, bo)) => dist < bd || (dist == bd && ov > bo),
            };
            if better {
                best = Some((slot, dist, ov));
            }
        }
        best.map(|(s, _, _)| s)
    }

    /// The nearest tab/stack ancestor of `slot` (the container `tab_cycle`
    /// acts on from there). None: no tabbed or stacked ancestor.
    pub fn tab_ancestor(&self, slot: usize) -> Option<usize> {
        let mut cur = slot;
        loop {
            let p = self.get(cur).and_then(|p| p.parent)?;
            if matches!(
                self.get(p).map(|q| &q.kind),
                Some(Kind::Container {
                    mode: Mode::Tabbed | Mode::Stacked,
                    ..
                })
            ) {
                return Some(p);
            }
            cur = p;
        }
    }

    /// Detach a leaf from its parent (the parent dissolves if left
    /// single). The leaf stays allocated, parentless; the caller
    /// re-inserts it (move) -- never exposed un-reinserted.
    fn detach_leaf(&mut self, slot: usize) {
        let parent = match self.get(slot).and_then(|p| p.parent) {
            Some(p) => p,
            None => return,
        };
        self.drop_child(parent, slot);
        self.get_mut(slot).unwrap().parent = None;
        self.dissolve_if_single(parent);
    }

    /// Move a leaf directionally (G-6c; the D6 live-reparent verb, the i3
    /// shape). Within a matching-axis ancestor: swap with the adjacent
    /// sibling; nested deeper: pull the leaf out beside its subtree; at
    /// the far edge with no outer matching level: no-op (false). A pure
    /// cross-axis move at the root wraps the root in a fresh axis
    /// container. Horizontal moves also walk tab order (Tabbed matches
    /// the h axis, Stacked the v axis). The moved leaf keeps focus.
    pub fn move_dir(&mut self, slot: usize, dir: Dir) -> bool {
        if !self.is_leaf(slot) {
            return false;
        }
        // r2 F1: round 1 closed the cross-workspace class at the FOCUS
        // chokepoint, and this is a STRUCTURAL verb taking a caller-supplied
        // slot -- `slot_of_id` is global by design, so a dormant pane's id is
        // reachable by verb. Its root-wrap branch below reads `self.root()`
        // (the ACTIVE root) unconditionally, so it would graft the pane out of
        // its own workspace and re-parent a root the caller never named.
        // Refusing matches `focus`'s precedent; teaching the wrap to re-seat
        // the pane's OWN workspace root would be a new feature, not a fix.
        if !self.in_active_root(slot) {
            return false;
        }
        let horiz = dir.horizontal();
        let before = dir.before();
        let axis_match = |m: Mode| {
            if horiz {
                matches!(m, Mode::SplitH | Mode::Tabbed)
            } else {
                matches!(m, Mode::SplitV | Mode::Stacked)
            }
        };
        let mut sub = slot;
        let mut saw_axis_edge = false;
        loop {
            let anc = match self.get(sub).and_then(|p| p.parent) {
                Some(a) => a,
                None => {
                    // Ran out of ancestors. Past a matching container's far
                    // edge this is the screen edge -- no-op; with NO
                    // matching level anywhere it is a cross-axis move --
                    // wrap the root in a fresh axis container.
                    if sub == slot || saw_axis_edge {
                        return false;
                    }
                    let mode = if horiz { Mode::SplitH } else { Mode::SplitV };
                    let c = match self.alloc(
                        None,
                        Kind::Container {
                            mode,
                            children: Vec::new(),
                            active: 0,
                        },
                    ) {
                        Some(c) => c,
                        None => return false, // pane table full: untouched
                    };
                    self.detach_leaf(slot);
                    let oldroot = self.root(); // re-read: detach may dissolve
                    if let Some(Kind::Container { children, .. }) =
                        self.get_mut(c).map(|p| &mut p.kind)
                    {
                        if before {
                            children.push(slot);
                            children.push(oldroot);
                        } else {
                            children.push(oldroot);
                            children.push(slot);
                        }
                    }
                    self.get_mut(oldroot).unwrap().parent = Some(c);
                    self.get_mut(slot).unwrap().parent = Some(c);
                    // A fresh two-way division: equal halves.
                    self.get_mut(oldroot).unwrap().weight = DEFAULT_WEIGHT;
                    self.get_mut(slot).unwrap().weight = DEFAULT_WEIGHT;
                    self.reseat_root(oldroot, c);
                    self.epoch = self.epoch.saturating_add(1);
                    self.focus(slot);
                    return true;
                }
            };
            let (mode, kids) = match self.get(anc).map(|p| &p.kind) {
                Some(Kind::Container { mode, children, .. }) => (*mode, children.clone()),
                _ => return false,
            };
            if !axis_match(mode) {
                sub = anc;
                continue;
            }
            let i = match kids.iter().position(|&c| c == sub) {
                Some(i) => i,
                None => return false,
            };
            if sub == slot {
                // Direct child: swap with the neighbor, or escalate past
                // the edge to the next matching level. The neighbour is the
                // nearest sibling the user can see: a backgrounded one is
                // transparent (F2), and a swap with it would change the tree
                // and nothing on the screen.
                let seen = |k: &usize| !self.is_bg_subtree(kids[*k]);
                let j = if before {
                    (0..i).rev().find(seen)
                } else {
                    (i + 1..kids.len()).find(seen)
                };
                match j {
                    Some(j) => {
                        if let Some(Kind::Container { children, .. }) =
                            self.get_mut(anc).map(|p| &mut p.kind)
                        {
                            children.swap(i, j);
                        }
                        self.epoch = self.epoch.saturating_add(1);
                        self.focus(slot);
                        return true;
                    }
                    None => {
                        saw_axis_edge = true;
                        sub = anc;
                        continue;
                    }
                }
            }
            // Nested deeper inside child `sub`: pull the leaf out and
            // insert it beside that subtree. The index stays valid across
            // detach_leaf's dissolution (a dissolving container is
            // REPLACED in place at its own index).
            let at = if before { i } else { i + 1 };
            self.detach_leaf(slot);
            // The leaf joins `anc`'s division as a newcomer: an equal share.
            let share = self.sibling_mean(anc);
            if let Some(Kind::Container { children, .. }) = self.get_mut(anc).map(|p| &mut p.kind) {
                let at = at.min(children.len());
                children.insert(at, slot);
            }
            self.get_mut(slot).unwrap().parent = Some(anc);
            self.get_mut(slot).unwrap().weight = share;
            self.epoch = self.epoch.saturating_add(1);
            self.focus(slot);
            return true;
        }
    }

    /// Cycle the ACTIVE child of the nearest tabbed/stacked ancestor of
    /// the focused leaf (G-6c; Super+Tab). Focus follows into the newly
    /// revealed child. False = no tab/stack ancestor.
    pub fn tab_cycle(&mut self, forward: bool) -> bool {
        let mut cur = self.focused;
        loop {
            let p = match self.get(cur).and_then(|p| p.parent) {
                Some(p) => p,
                None => return false,
            };
            let is_tab = matches!(
                self.get(p).map(|q| &q.kind),
                Some(Kind::Container {
                    mode: Mode::Tabbed | Mode::Stacked,
                    ..
                })
            );
            if is_tab {
                // F2 structural transparency: cycle over the NON-backgrounded
                // children, so `tab next/prev` never lands on a stepped-back
                // console leaf. Snapshot children first (releasing the borrow),
                // flag bg-ness, then advance under the mut borrow.
                let kids: Vec<usize> = match self.get(p).map(|q| &q.kind) {
                    Some(Kind::Container { children, .. }) => children.clone(),
                    _ => return false,
                };
                let bg: Vec<bool> = kids.iter().map(|&c| self.is_bg_subtree(c)).collect();
                let target = match self.get_mut(p).map(|q| &mut q.kind) {
                    Some(Kind::Container {
                        children, active, ..
                    }) => {
                        let n = children.len();
                        if n == 0 {
                            return false;
                        }
                        let mut next = *active;
                        for _ in 0..n {
                            next = if forward {
                                (next + 1) % n
                            } else {
                                (next + n - 1) % n
                            };
                            if !bg.get(next).copied().unwrap_or(false) {
                                break;
                            }
                        }
                        *active = next;
                        children[*active]
                    }
                    _ => return false,
                };
                self.epoch = self.epoch.saturating_add(1);
                return self.focus(target);
            }
            cur = p;
        }
    }

    /// The direct child of `container` on the focused path (None: focus
    /// is not inside it). Drives the strip focus-highlight.
    pub fn focus_child_of(&self, container: usize) -> Option<usize> {
        let mut cur = self.focused;
        loop {
            let p = self.get(cur)?.parent?;
            if p == container {
                return Some(cur);
            }
            cur = p;
        }
    }

    /// The strip rows a tabbed/stacked container carves (0 = too small
    /// to carve; children then get the full rect and no strip paints).
    fn strip_h(mode: Mode, n: u32, rect: Rect, unit: u32) -> u32 {
        let total = match mode {
            Mode::Tabbed => unit,
            Mode::Stacked => unit * n.max(1),
            _ => 0,
        };
        if total == 0 || rect.h < total + 8 || rect.w < 8 {
            0
        } else {
            total
        }
    }

    /// Every visible tabbed/stacked container with a carved strip:
    /// (container slot, strip area, mode, children, active index). The
    /// chrome painter's input (D7 glyph-free segments).
    pub fn visible_strips(&self) -> Vec<(usize, Rect, Mode, Vec<usize>, usize)> {
        self.panes
            .iter()
            .enumerate()
            .filter_map(|(i, p)| match p {
                Some(Pane {
                    kind:
                        Kind::Container {
                            mode: m @ (Mode::Tabbed | Mode::Stacked),
                            children,
                            active,
                        },
                    visible: true,
                    rect,
                    ..
                }) => {
                    // F2 structural transparency: a BACKGROUNDED leaf is not a
                    // strip segment. Filter to the effective children and remap
                    // the active into that list (clamped in range).
                    let eff: Vec<usize> = children
                        .iter()
                        .copied()
                        .filter(|&c| !self.is_bg_subtree(c))
                        .collect();
                    if eff.is_empty() {
                        return None;
                    }
                    let strip = Self::strip_h(*m, eff.len() as u32, *rect, self.metrics.tab_strip_h as u32);
                    if strip == 0 {
                        return None;
                    }
                    let eff_active = children
                        .get(*active)
                        .and_then(|&ac| eff.iter().position(|&c| c == ac))
                        .unwrap_or(0);
                    Some((
                        i,
                        Rect {
                            x: rect.x,
                            y: rect.y,
                            w: rect.w,
                            h: strip,
                        },
                        *m,
                        eff,
                        eff_active,
                    ))
                }
                _ => None,
            })
            .collect()
    }

    /// The number of visible leaves after the last `recompute` -- the
    /// border-inset decision input + the scanout-mode predicate.
    pub fn visible_leaf_count(&self) -> usize {
        self.panes
            .iter()
            .filter(|p| {
                matches!(
                    p,
                    Some(Pane {
                        kind: Kind::Leaf { .. },
                        visible: true,
                        ..
                    })
                )
            })
            .count()
    }

    /// Visible leaves that are not backgrounded: the count the chrome inset
    /// keys on. A backgrounded leaf is visible with a zero rect, so counting
    /// it would put a ring + tag bar on a lone foreground leaf the Direct
    /// scanout then shows at the display origin.
    pub fn foreground_leaf_count(&self) -> usize {
        self.panes
            .iter()
            .filter(|p| {
                matches!(
                    p,
                    Some(Pane {
                        kind: Kind::Leaf { .. },
                        visible: true,
                        backgrounded: false,
                        ..
                    })
                )
            })
            .count()
    }

    /// Recompute geometry + visibility for the whole tree inside `area`
    /// (`workspace`: the display under legacy, less a registered status bar;
    /// the workspace between the rails under Instrument; under both less the
    /// strip of the lost disks), for `profile`. The two carves are separate functions on purpose: the
    /// legacy one is the pre-profile code, byte for byte (the compose gate
    /// at 1.0 and 2.0 and ls-halcyon witness it).
    pub fn recompute(&mut self, area: Rect, gaps: u32, metrics: theme::Metrics, profile: Profile) {
        self.metrics = metrics;
        self.profile = profile;
        self.area = area;
        // Pass 1: mark everything hidden, then walk the visible tree.
        for p in self.panes.iter_mut().flatten() {
            p.visible = false;
            p.rect = Rect::ZERO;
            p.content = Rect::ZERO;
            p.tagbar = Rect::ZERO;
            p.dividers.clear();
            p.separator = Rect::ZERO;
        }
        match profile {
            Profile::Legacy => self.recompute_legacy(area, gaps),
            Profile::Instrument => self.recompute_instrument(area),
        }
    }

    /// The legacy carve (Tapestry G-6; HALCYON-VISUAL 2-4), on `area`: the
    /// display, less what lies over and under it (`workspace`).
    fn recompute_legacy(&mut self, area: Rect, gaps: u32) {
        // A zoomed leaf preempts the walk: it alone fills the area
        // (one visible leaf -> no inset -> borderless, the stage-0 look).
        // A stale zoom target (closed/retired) self-clears here.
        if let Some(zid) = self.zoomed_id {
            match self.slot_of_id(zid) {
                // HALCYON-WORKSPACES 4: the SAME guard the Instrument carve
                // carries, and it has to be on BOTH. `slot_of_id` is global,
                // so without it a zoom made in a dormant workspace resolves
                // here and paints that pane over the active tree. W-1a added
                // it to one carve and then claimed, in the commit body and in
                // the AUDIT-TRIGGERS row, that "the zoom" was guarded -- true
                // of the carve I was reading, false of the system, and Legacy
                // is the profile that actually ships.
                Some(z) if self.is_leaf(z) && self.in_active_root(z) => {
                    let p = self.get_mut(z).unwrap();
                    p.visible = true;
                    p.rect = area;
                    p.content = area;
                    return;
                }
                _ => self.zoomed_id = None,
            }
        }
        let root = self.root();
        self.layout_pane(root, area);
        // Pass 2: the content inset -- the Daylight chrome ring per leaf iff
        // >1 FOREGROUND leaf visible (a backgrounded zero-rect leaf does not
        // count). A single fullscreen leaf stays borderless (the stage-0
        // look). The ring = floor(`gaps`, the tunable gap) +
        // bevel(2) + hairline(1); the bevel+hairline is fixed structural
        // chrome (HALCYON-VISUAL section 2/2.4), the floor is the tunable
        // inter-pane gap (section 2.3 -- at gaps=1 the two abutting floors
        // give the 2px inter-pane floor).
        let chrome = (self.metrics.bevel + self.metrics.hairline) as u32;
        let inset = if self.foreground_leaf_count() > 1 {
            gaps + chrome
        } else {
            0
        };
        // The Daylight tag bar (HALCYON-VISUAL 3.2/4): every inset leaf carves a
        // `header_h` strip off the TOP of its inner rect (inside the ring),
        // above the client content. Gated with the ring (>1 leaf) -- a single
        // fullscreen leaf stays borderless AND bar-free (stage-0). A leaf too
        // short to spare the strip stays bar-free (the `+ tag_h` client floor,
        // mirroring strip_h's `+ 8`).
        let tag_h = self.metrics.header_h as u32;
        for p in self.panes.iter_mut().flatten() {
            if !p.visible {
                continue;
            }
            let r = p.rect;
            if inset > 0
                && matches!(p.kind, Kind::Leaf { .. })
                && r.w > 2 * inset
                && r.h > 2 * inset
            {
                let mut c = Rect {
                    x: r.x + inset,
                    y: r.y + inset,
                    w: r.w - 2 * inset,
                    h: r.h - 2 * inset,
                };
                if c.h > tag_h + tag_h {
                    p.tagbar = Rect {
                        x: c.x,
                        y: c.y,
                        w: c.w,
                        h: tag_h,
                    };
                    c.y += tag_h;
                    c.h -= tag_h;
                }
                p.content = c;
            } else {
                p.content = r;
            }
        }
    }


    /// The Instrument carve (HALCYON-INSTRUMENT 5): the workspace `area`
    /// (between the rails) padded `outer_pad`, then the tree -- a split
    /// container divides its rect among its foreground children by weight
    /// with a track between each pair (5.2); a stack, and every lone leaf,
    /// which renders as a stack of one (6.1), is a 1 px frame holding its
    /// tiles' headers and the open tile's body (5.4); a tabbed container is
    /// the legacy mode, its active child shown as a stack of one (6.6).
    /// Every rect is clipped to its parent's, so nothing published leaves
    /// the display however small the area gets. A zoomed leaf fills the
    /// workspace alone, frame-less (5.6).
    fn recompute_instrument(&mut self, area: Rect) {
        if let Some(zid) = self.zoomed_id {
            match self.slot_of_id(zid) {
                // HALCYON-WORKSPACES 4: `slot_of_id` is GLOBAL, so without
                // this the zoom set in one workspace would still resolve
                // after a switch and zoom another workspace's pane over the
                // active tree. A zoom belongs to the tree it was made in.
                Some(z) if self.is_leaf(z) && self.in_active_root(z) => {
                    let p = self.get_mut(z).unwrap();
                    p.visible = true;
                    p.rect = area;
                    p.content = area;
                    return;
                }
                _ => self.zoomed_id = None,
            }
        }
        let root = self.root();
        let pad = self.metrics.outer_pad.max(0) as u32;
        self.carve(root, inset(area, pad));
    }

    fn carve(&mut self, slot: usize, rect: Rect) {
        enum Next {
            Leaf,
            Split(Mode, Vec<usize>),
            Tab(Vec<usize>, usize),
            Stack(Vec<usize>, usize),
        }
        let next = match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Leaf { .. }) => Next::Leaf,
            Some(Kind::Container {
                mode,
                children,
                active,
            }) => match mode {
                Mode::SplitH | Mode::SplitV => Next::Split(*mode, children.clone()),
                Mode::Tabbed => Next::Tab(children.clone(), *active),
                Mode::Stacked => Next::Stack(children.clone(), *active),
            },
            None => return,
        };
        match next {
            Next::Leaf => self.place_frame(rect, &[slot], 0, 1),
            Next::Split(mode, children) => {
                self.show_container(slot, rect);
                if children.is_empty() {
                    return;
                }
                // F2 structural transparency, exactly as the legacy division:
                // a backgrounded subtree is out of the division (a zero rect,
                // kept visible) unless every child is.
                let divide = Self::divide_list(&children, |c| self.is_bg_subtree(c));
                for &c in children.iter() {
                    if !divide.contains(&c) {
                        self.carve(c, Rect::ZERO);
                    }
                }
                let horizontal = mode == Mode::SplitH;
                let t = self.metrics.track.max(0) as u32;
                let weights: Vec<u16> = divide
                    .iter()
                    .map(|&c| self.get(c).map_or(DEFAULT_WEIGHT, |p| p.weight))
                    .collect();
                let minima: Vec<u32> = divide
                    .iter()
                    .map(|&c| {
                        let (w, h) = self.min_size_hyp(c, None);
                        if horizontal {
                            w
                        } else {
                            h
                        }
                    })
                    .collect();
                let (origin, extent) = if horizontal {
                    (rect.x, rect.w)
                } else {
                    (rect.y, rect.h)
                };
                let spans = carve::split_spans(origin, extent, t, &weights, &minima);
                let mut dividers: Vec<Rect> = Vec::new();
                for (i, &c) in divide.iter().enumerate() {
                    let sp = spans[i];
                    let child = if horizontal {
                        Rect {
                            x: sp.start,
                            y: rect.y,
                            w: sp.len(),
                            h: rect.h,
                        }
                    } else {
                        Rect {
                            x: rect.x,
                            y: sp.start,
                            w: rect.w,
                            h: sp.len(),
                        }
                    };
                    self.carve(c, child.intersect(rect));
                    if i + 1 < divide.len() {
                        let track = if horizontal {
                            Rect {
                                x: sp.end,
                                y: rect.y,
                                w: t,
                                h: rect.h,
                            }
                        } else {
                            Rect {
                                x: rect.x,
                                y: sp.end,
                                w: rect.w,
                                h: t,
                            }
                        };
                        dividers.push(track.intersect(rect));
                    }
                }
                self.get_mut(slot).unwrap().dividers = dividers;
            }
            Next::Tab(children, active) => {
                self.show_container(slot, rect);
                let eff: Vec<usize> = children
                    .iter()
                    .copied()
                    .filter(|&c| !self.is_bg_subtree(c))
                    .collect();
                let shown = children
                    .get(active)
                    .copied()
                    .filter(|&a| !self.is_bg_subtree(a))
                    .or_else(|| eff.first().copied());
                if let Some(a) = shown {
                    self.place_frame(rect, &[a], 0, eff.len());
                }
            }
            Next::Stack(children, active) => {
                self.show_container(slot, rect);
                let eff: Vec<usize> = children
                    .iter()
                    .copied()
                    .filter(|&c| !self.is_bg_subtree(c))
                    .collect();
                if eff.is_empty() {
                    return;
                }
                let open = children
                    .get(active)
                    .and_then(|&a| eff.iter().position(|&c| c == a))
                    .unwrap_or(0);
                self.place_frame(rect, &eff, open, eff.len());
            }
        }
    }

    fn show_container(&mut self, slot: usize, rect: Rect) {
        if let Some(p) = self.get_mut(slot) {
            p.visible = true;
            p.rect = rect;
            p.content = rect;
        }
    }

    /// A frame at `rect` holding `tiles` (a stack's effective children, or
    /// one lone leaf) with `tiles[open]` expanded: the 1 px frame, each
    /// tile's header rect (5.4: the collapsed ones stacked before and after
    /// the open one, the open one directly above its body), the open body.
    /// A collapsed leaf is hidden with a ZERO body and its header; a tile
    /// that is itself a container takes the header slot and, when open, has
    /// its subtree carved into the body. `members` is how many tiles the
    /// container shows as its own: the Tab arm renders one of several.
    fn place_frame(&mut self, rect: Rect, tiles: &[usize], open: usize, members: usize) {
        let m = self.metrics;
        let f = m.frame.max(0) as u32;
        let inner = inset(rect, f);
        let (headers, body) = carve::stack_alloc(
            inner.y,
            inner.h,
            tiles.len(),
            open,
            m.header_h.max(0) as u32,
            m.hairline.max(0) as u32,
        );
        let body_rect = Rect {
            x: inner.x,
            y: body.start,
            w: inner.w,
            h: body.len(),
        }
        .intersect(inner);
        // HALCYON-INSTRUMENT 14.6, the empty pane: a lone EMPTY leaf is the
        // N = 0 exception -- no 32 px header (no tile exists); its `tagbar`
        // is the whole interior, where its chrome surface paints the
        // placard, and its body is ZERO. An empty leaf inside a stack of
        // several keeps a header row like any tile -- a tab of several as
        // well, though the Tab arm hands over the open one alone.
        if members == 1 && tiles.len() == 1 && self.is_empty_leaf(tiles[0]) {
            let p = self.get_mut(tiles[0]).unwrap();
            // Dormant when the clip left it no interior (r1 A-F1; r2 C-F1:
            // judged on the carved placard, not the frame rect -- a rect of
            // 2 px has a frame and nothing inside it).
            p.visible = !inner.is_empty();
            p.rect = rect;
            p.tagbar = inner;
            p.content = Rect::ZERO;
            return;
        }
        // The 1 px separator after the open body: reserved by stack_alloc
        // between the body and the header that follows it (none when the
        // open tile is the last).
        let sep = if open + 1 < tiles.len() {
            Rect {
                x: inner.x,
                y: body.end,
                w: inner.w,
                h: m.hairline.max(0) as u32,
            }
            .intersect(inner)
        } else {
            Rect::ZERO
        };
        for (i, &t) in tiles.iter().enumerate() {
            let header = Rect {
                x: inner.x,
                y: headers[i].start,
                w: inner.w,
                h: headers[i].len(),
            }
            .intersect(inner);
            let is_open = i == open;
            if self.is_leaf(t) {
                let p = self.get_mut(t).unwrap();
                // A tile the clip left no BODY (the tree outgrew the minima
                // through a path the fits-check does not guard: a scale step,
                // a display resize, a restore onto a smaller display) is
                // dormant exactly like a collapsed one: nothing hosted
                // composes there and it may not keep focus (r1 A-F1). Judged
                // on the carved body, not the frame rect: a rect of 34 rows
                // holds a frame and a header and no body (r2 C-F1).
                p.visible = is_open && !body_rect.is_empty();
                p.rect = rect;
                p.tagbar = header;
                p.content = if is_open { body_rect } else { Rect::ZERO };
                p.separator = if is_open { sep } else { Rect::ZERO };
            } else {
                if is_open {
                    self.carve(t, body_rect);
                }
                let p = self.get_mut(t).unwrap();
                p.tagbar = header;
                p.separator = if is_open { sep } else { Rect::ZERO };
                if !is_open {
                    p.rect = rect;
                }
            }
        }
    }

    /// A subtree's minimum outer size under Instrument (5.2): a pane is
    /// `min_pane_w` wide and, as a stack of N tiles, `2 + 32 N + 1 + 54`
    /// tall (the separator only when N > 1); a split sums its foreground
    /// children's minima along its axis plus the tracks and takes the max
    /// across; a container tile inside a stack or tab adds its own minimum
    /// to the body's. With `hyp = Some((leaf, mode))` the leaf is judged
    /// as if already split in `mode` -- flattened into a same-mode parent
    /// as one more sibling, nested as a fresh two-way container otherwise
    /// -- which is how a split is refused before it is made.
    fn min_size_hyp(&self, slot: usize, hyp: Option<(usize, Mode)>) -> (u32, u32) {
        let m = self.metrics;
        let f = m.frame.max(0) as u32;
        let t = m.track.max(0) as u32;
        let hdr = m.header_h.max(0) as u32;
        let sep = m.hairline.max(0) as u32;
        let pane_w = m.min_pane_w.max(0) as u32;
        let body_h = m.min_body_h.max(0) as u32;
        let leaf_min = (pane_w, carve::stack_min_h(1, hdr, sep, body_h, f));
        let nested = |mode: Mode| -> (u32, u32) {
            match mode {
                Mode::SplitH => (2 * leaf_min.0 + t, leaf_min.1),
                Mode::SplitV => (leaf_min.0, 2 * leaf_min.1 + t),
                Mode::Tabbed => leaf_min,
                Mode::Stacked => (pane_w, carve::stack_min_h(2, hdr, sep, body_h, f)),
            }
        };
        let is_hyp = |c: usize| matches!(hyp, Some((l, _)) if l == c);
        match self.get(slot).map(|p| &p.kind) {
            None => (0, 0),
            Some(Kind::Leaf { .. }) => match hyp {
                Some((l, mode)) if l == slot => nested(mode),
                _ => leaf_min,
            },
            // HALCYON-INSTRUMENT 6.1: the hypothetical split's node is a
            // whole STACK (`split_target`), nested beside a new leaf. Only a
            // split mode reaches here -- a stack-like split of a container
            // has no target -- so the container's own minimum sits beside a
            // leaf's along the axis.
            Some(Kind::Container { .. }) if is_hyp(slot) => {
                let own = self.min_size_hyp(slot, None);
                match hyp {
                    Some((_, Mode::SplitV)) => (own.0.max(leaf_min.0), own.1.saturating_add(t).saturating_add(leaf_min.1)),
                    _ => (own.0.saturating_add(t).saturating_add(leaf_min.0), own.1.max(leaf_min.1)),
                }
            }
            Some(Kind::Container { mode, children, .. }) => {
                let eff: Vec<usize> = {
                    let fg: Vec<usize> = children
                        .iter()
                        .copied()
                        .filter(|&c| !self.is_bg_subtree(c))
                        .collect();
                    if fg.is_empty() {
                        children.clone()
                    } else {
                        fg
                    }
                };
                match mode {
                    Mode::SplitH | Mode::SplitV => {
                        let horizontal = *mode == Mode::SplitH;
                        let mut parts: Vec<(u32, u32)> = Vec::with_capacity(eff.len() + 1);
                        for &c in &eff {
                            // The hypothetical node under a same-mode split
                            // flattens: one more leaf beside it. The node is
                            // a leaf, or under Instrument a whole stack.
                            let flat = matches!(hyp, Some((l, hm)) if l == c && hm == *mode);
                            if flat {
                                parts.push(self.min_size_hyp(c, None));
                                parts.push(leaf_min);
                            } else {
                                parts.push(self.min_size_hyp(c, hyp));
                            }
                        }
                        let n = parts.len() as u32;
                        let (along, across) = parts.iter().fold((0u32, 0u32), |(a, x), &(w, h)| {
                            let (pa, px) = if horizontal { (w, h) } else { (h, w) };
                            (a.saturating_add(pa), x.max(px))
                        });
                        let along = along.saturating_add(n.saturating_sub(1).saturating_mul(t));
                        if horizontal {
                            (along, across)
                        } else {
                            (across, along)
                        }
                    }
                    Mode::Stacked => {
                        let mut n = eff.len();
                        let mut w = pane_w;
                        let mut body = body_h;
                        for &c in &eff {
                            if matches!(hyp, Some((l, Mode::Stacked)) if l == c) {
                                n += 1; // one more tile in this stack
                                continue;
                            }
                            if self.is_leaf(c) && !is_hyp(c) {
                                continue;
                            }
                            // A container tile (or a leaf about to become
                            // one): its subtree must fit the body.
                            let (cw, ch) = self.min_size_hyp(c, hyp);
                            w = w.max(cw.saturating_add(2 * f));
                            body = body.max(ch);
                        }
                        (w, carve::stack_min_h(n, hdr, sep, body, f))
                    }
                    Mode::Tabbed => {
                        let mut w = pane_w;
                        let mut body = body_h;
                        for &c in &eff {
                            if matches!(hyp, Some((l, Mode::Tabbed)) if l == c) {
                                continue; // one more tab: nothing grows
                            }
                            if self.is_leaf(c) && !is_hyp(c) {
                                continue;
                            }
                            let (cw, ch) = self.min_size_hyp(c, hyp);
                            w = w.max(cw.saturating_add(2 * f));
                            body = body.max(ch);
                        }
                        (w, carve::stack_min_h(1, hdr, sep, body, f))
                    }
                }
            }
        }
    }

    /// The tree's minimum outer size under the current carve (5.2); (0, 0)
    /// under legacy, which has no minima.
    pub fn min_size(&self) -> (u32, u32) {
        if self.profile != Profile::Instrument {
            return (0, 0);
        }
        self.min_size_hyp(self.root(), None)
    }

    /// HALCYON-INSTRUMENT 5.2: would splitting leaf `slot` in `mode` keep
    /// every minimum inside the workspace? Judged on the tree as it WOULD
    /// be, before anything changes, so a refusal leaves the tree untouched.
    /// Judged on the node `split` actually splits (`split_target`: a
    /// stacked leaf's stack), or a check and its mutation would disagree
    /// about which node grows. True when there is no target -- `split`
    /// answers that with its own refusal. Always true under legacy.
    pub fn split_fits(&self, slot: usize, mode: Mode) -> bool {
        if self.profile != Profile::Instrument || !self.is_leaf(slot) {
            return true;
        }
        let Some(slot) = self.split_target(slot, mode) else {
            return true;
        };
        let pad = self.metrics.outer_pad.max(0) as u32;
        let root = inset(self.area, pad);
        // F8: from the SLOT'S OWN root. `self.root()` is the ACTIVE root, so
        // a split in a dormant workspace was judged against a tree the
        // hypothetical leaf is not in -- `min_size_hyp` never encountered it,
        // the walk returned the active tree's ordinary minima, and the check
        // passed VACUOUSLY. A dormant split was unbounded.
        let (w, h) = self.min_size_hyp(self.top_of(slot), Some((slot, mode)));
        w <= root.w && h <= root.h
    }

    /// The children a split container divides (the list its tracks index,
    /// 5.5): the foreground ones, or all of them when every child is
    /// backgrounded (the F2 rule `carve` applies).
    fn divide_list(children: &[usize], is_bg: impl Fn(usize) -> bool) -> Vec<usize> {
        let fg: Vec<usize> = children.iter().copied().filter(|&c| !is_bg(c)).collect();
        if fg.is_empty() {
            children.to_vec()
        } else {
            fg
        }
    }

    /// HALCYON-INSTRUMENT 9.2 (I-6): the split container's divided children
    /// in track order -- track `i` separates `divide_of(slot)[i]` from
    /// `[i + 1]`. Empty for a leaf, a stack, a tab.
    pub fn divide_of(&self, slot: usize) -> Vec<usize> {
        match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container {
                mode: Mode::SplitH | Mode::SplitV,
                children,
                ..
            }) => Self::divide_list(children, |c| self.is_bg_subtree(c)),
            _ => Vec::new(),
        }
    }

    /// The divider track under display point (x, y): the split container's
    /// slot and the track's index in its `dividers` (9.1: a track routes to
    /// the compositor itself). Only a carved container publishes tracks
    /// (`recompute` clears them first), so a hidden or zoomed-over track is
    /// never hit.
    pub fn track_at(&self, x: u32, y: u32) -> Option<(usize, usize)> {
        // A per-motion path: no allocation (as `surface_at`).
        self.panes.iter().enumerate().find_map(|(slot, p)| {
            let p = p.as_ref()?;
            if !p.visible {
                return None;
            }
            p.dividers.iter().position(|d| d.contains(x, y)).map(|i| (slot, i))
        })
    }

    /// The pair of children track `idx` of `slot` separates, with the
    /// facts a drag needs along the container's axis: (first child, second
    /// child, origin, first extent, second extent, first minimum, second
    /// minimum, horizontal). None when the track does not exist.
    fn track_pair(&self, slot: usize, idx: usize) -> Option<(usize, usize, u32, u32, u32, u32, u32, bool)> {
        let horizontal = match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { mode: Mode::SplitH, .. }) => true,
            Some(Kind::Container { mode: Mode::SplitV, .. }) => false,
            _ => return None,
        };
        if self.get(slot).map_or(true, |p| idx >= p.dividers.len()) {
            return None;
        }
        let divide = self.divide_of(slot);
        let (&a, &b) = (divide.get(idx)?, divide.get(idx + 1)?);
        let (ra, rb) = (self.get(a)?.rect, self.get(b)?.rect);
        let along = |r: Rect| if horizontal { (r.x, r.w) } else { (r.y, r.h) };
        let (origin, ea) = along(ra);
        let (_, eb) = along(rb);
        let min_along = |c: usize| {
            let (w, h) = self.min_size_hyp(c, None);
            if horizontal {
                w
            } else {
                h
            }
        };
        Some((a, b, origin, ea, eb, min_along(a), min_along(b), horizontal))
    }

    /// Re-weight a split container so its children's weights ARE their
    /// pixel extents along the axis, with the pair `(a, b)` at `(ea, eb)`:
    /// the extents are a fixed point of the flex rule (they sum to the
    /// usable extent and each clears its minimum), so the next carve lays
    /// the boundary exactly where the pair says, and the neighbours keep
    /// their extents to the pixel. Weights are `1..=65535` (a display is
    /// narrower than that; a clipped child of 0 counts as 1). True when
    /// some weight changed.
    fn set_pair_extents(&mut self, slot: usize, a: usize, b: usize, ea: u32, eb: u32, horizontal: bool) -> bool {
        let mut changed = false;
        for c in self.divide_of(slot) {
            let e = if c == a {
                ea
            } else if c == b {
                eb
            } else {
                let r = self.get(c).map_or(Rect::ZERO, |p| p.rect);
                if horizontal {
                    r.w
                } else {
                    r.h
                }
            };
            let w = e.clamp(1, u16::MAX as u32) as u16;
            let before = self.get(c).map(|p| p.weight);
            if self.set_weight(c, w) && before != Some(w) {
                changed = true;
            }
        }
        changed
    }

    /// HALCYON-INSTRUMENT 9.2 (I-6): a divider drag -- track `idx` of split
    /// container `slot` follows display point `pos` along the axis. The
    /// two adjacent children take `carve::drag_pair`'s extents (the
    /// mockup's ratio, the 22..78 band, the minima); the rest of the
    /// container keeps its extents. `Refused` when the pair is in the
    /// carve's overflow (nothing changes); `Unchanged` when the clamps put
    /// the boundary where it already is.
    pub fn drag_track(&mut self, slot: usize, idx: usize, pos: (u32, u32)) -> DragVerdict {
        let Some((a, b, origin, ea, eb, ma, mb, horizontal)) = self.track_pair(slot, idx) else {
            return DragVerdict::Refused;
        };
        let t = self.metrics.track.max(0) as u32;
        let p = if horizontal { pos.0 } else { pos.1 } as i64;
        match carve::drag_pair(origin, ea, eb, t, ma, mb, p) {
            Some((na, nb)) if self.set_pair_extents(slot, a, b, na, nb, horizontal) => DragVerdict::Changed,
            Some(_) => DragVerdict::Unchanged,
            None => DragVerdict::Refused,
        }
    }

    /// Double-click on a track (9.2): the two adjacent children equalised
    /// (`carve::equalise_pair`, the same clamps); the neighbours untouched.
    pub fn equalise_track(&mut self, slot: usize, idx: usize) -> DragVerdict {
        let Some((a, b, _, ea, eb, ma, mb, horizontal)) = self.track_pair(slot, idx) else {
            return DragVerdict::Refused;
        };
        match carve::equalise_pair(ea, eb, ma, mb) {
            Some((na, nb)) if self.set_pair_extents(slot, a, b, na, nb, horizontal) => DragVerdict::Changed,
            Some(_) => DragVerdict::Unchanged,
            None => DragVerdict::Refused,
        }
    }

    /// Does the workspace rooted at `root` fit the padded area (5.2)? Always
    /// under legacy. Every workspace is carved to the SAME area (the carve is
    /// display-level), so one area serves them all.
    fn min_fits_root(&self, root: usize) -> bool {
        if self.profile != Profile::Instrument {
            return true;
        }
        let pad = self.metrics.outer_pad.max(0) as u32;
        let area = inset(self.area, pad);
        let (w, h) = self.min_size_hyp(root, None);
        w <= area.w && h <= area.h
    }

    /// HALCYON-INSTRUMENT 5.2 (r1 A-F1's owed half, I-6): would `mutate`
    /// leave the tree past the minima that it clears today? Judged on a
    /// COPY, before anything changes, so a refusal leaves the tree
    /// untouched. A tree already past its minima (a layout restored onto a
    /// smaller display) stays mutable: only a mutation that CREATES the
    /// overflow is refused, since the moves that would cure one are also
    /// mutations. True when the mutation itself is a no-op (the real call
    /// answers with its own refusal). Always true under legacy.
    pub fn fits_after(&self, mutate: impl FnOnce(&mut Layout) -> bool) -> bool {
        if self.profile != Profile::Instrument {
            return true;
        }
        // F8: judged PER WORKSPACE. This walked from `self.root()` -- the
        // ACTIVE root -- so a mutation in a DORMANT workspace was measured
        // against a tree it does not live in and was never refused, however
        // far it overflowed. `set_mode` carries no active-root guard and the
        // `mode` verb gates on OWNERSHIP, so that path is reachable by verb.
        //
        // Keyed by NUMBER rather than index: a mutation may create or vanish
        // a workspace, and S4 made the number the identity while the index
        // shifts under an insert.
        //
        // NOT "every root must fit" -- the tempting one-liner, wrong in the
        // other direction: a dormant workspace already past its minima (a
        // layout restored onto a smaller display) would freeze the workspace
        // the user is actually looking at. 5.2's rule is preserved PER ROOT,
        // so only a workspace that FIT before and does not after is refused.
        let before: Vec<(u8, bool)> = self
            .workspaces
            .iter()
            .map(|w| (w.number, self.min_fits_root(w.root)))
            .collect();
        let mut trial = self.clone();
        if !mutate(&mut trial) {
            return true;
        }
        for w in trial.workspaces.iter() {
            if trial.min_fits_root(w.root) {
                continue;
            }
            let fit_before = before
                .iter()
                .find(|(n, _)| *n == w.number)
                .map(|(_, f)| *f)
                .unwrap_or(true);
            if fit_before {
                return false;
            }
        }
        true
    }

    fn layout_pane(&mut self, slot: usize, rect: Rect) {
        enum Next {
            Done,
            Split(Mode, Vec<usize>),
            Tab(Mode, Vec<usize>, usize),
        }
        let next = {
            let p = match self.get_mut(slot) {
                Some(p) => p,
                None => return,
            };
            p.visible = true;
            p.rect = rect;
            match &p.kind {
                Kind::Leaf { .. } => Next::Done,
                Kind::Container {
                    mode,
                    children,
                    active,
                } => match mode {
                    // Tab/stack: only the active child is visible, in the
                    // rect below the indicator strip (G-6c; strip_h = 0
                    // when the rect is too small to carve).
                    // The effective children (backgrounded leaves skipped) and
                    // the strip carve are resolved OUTSIDE this `&mut p` borrow
                    // -- `is_bg_leaf` needs `&self` -- so hand them to the
                    // `Next::Tab` arm below.
                    m @ (Mode::Tabbed | Mode::Stacked) => Next::Tab(*m, children.clone(), *active),
                    m => Next::Split(*m, children.clone()),
                },
            }
        };
        match next {
            Next::Done => {}
            Next::Tab(mode, children, active) => {
                // F2 structural transparency: a BACKGROUNDED leaf is not a
                // tab/stack segment and never the shown child. Carve the strip
                // for the EFFECTIVE count and show the effective active child
                // (the raw active never lands on a backgrounded leaf after
                // `tab_cycle`, but fall back to the first effective child).
                let eff: Vec<usize> = children
                    .iter()
                    .copied()
                    .filter(|&c| !self.is_bg_subtree(c))
                    .collect();
                let strip = Self::strip_h(mode, eff.len() as u32, rect, self.metrics.tab_strip_h as u32);
                let shown = children
                    .get(active)
                    .copied()
                    .filter(|&a| !self.is_bg_subtree(a))
                    .or_else(|| eff.first().copied());
                if let Some(a) = shown {
                    self.layout_pane(
                        a,
                        Rect {
                            x: rect.x,
                            y: rect.y + strip,
                            w: rect.w,
                            h: rect.h - strip,
                        },
                    );
                }
            }
            Next::Split(mode, children) => {
                if children.is_empty() {
                    return;
                }
                // F2 (d-1b tiling completion): exclude a BACKGROUNDED leaf (a
                // non-session renderer while a session holds the display) from
                // the division -- it gets a ZERO rect (kept visible, so the
                // post-recompute vis/bg accounting is untouched) and the
                // foreground siblings divide the FULL rect. Guard: if EVERY
                // child is backgrounded, divide among all (never blank a
                // container). Only the Split arm consults `backgrounded`; a
                // Tab/Stack ACTIVE child rides the One path above regardless,
                // so a backgrounded-but-active leaf is shown, never blanked.
                let divide: Vec<usize> = {
                    let fg: Vec<usize> = children
                        .iter()
                        .copied()
                        .filter(|&c| !self.is_bg_subtree(c))
                        .collect();
                    if fg.is_empty() {
                        children.clone()
                    } else {
                        fg
                    }
                };
                for &c in children.iter() {
                    if !divide.contains(&c) {
                        self.layout_pane(c, Rect::ZERO);
                    }
                }
                let n = divide.len() as u32;
                if mode == Mode::SplitH {
                    let each = rect.w / n;
                    let mut x = rect.x;
                    for (i, &c) in divide.iter().enumerate() {
                        let w = if i as u32 == n - 1 {
                            rect.x + rect.w - x
                        } else {
                            each
                        };
                        self.layout_pane(
                            c,
                            Rect {
                                x,
                                y: rect.y,
                                w,
                                h: rect.h,
                            },
                        );
                        x += w;
                    }
                } else {
                    let each = rect.h / n;
                    let mut y = rect.y;
                    for (i, &c) in divide.iter().enumerate() {
                        let h = if i as u32 == n - 1 {
                            rect.y + rect.h - y
                        } else {
                            each
                        };
                        self.layout_pane(
                            c,
                            Rect {
                                x: rect.x,
                                y,
                                w: rect.w,
                                h,
                            },
                        );
                        y += h;
                    }
                }
            }
        }
    }

    /// Visible hosted surfaces: (leaf slot, surface index, content rect).
    pub fn visible_hosted(&self) -> Vec<(usize, usize, Rect)> {
        self.panes
            .iter()
            .enumerate()
            .filter_map(|(i, p)| match p {
                Some(Pane {
                    kind: Kind::Leaf { surface: Some(n) },
                    visible: true,
                    content,
                    ..
                }) => Some((i, *n, *content)),
                _ => None,
            })
            .collect()
    }

    /// F2: every hosted leaf (leaf slot, surface index), regardless of
    /// visibility -- the pre-recompute input for the backgrounding decision.
    /// It must NOT depend on visibility (recompute has not run yet); the
    /// visibility-filtered twin is `visible_hosted`.
    pub fn hosted_leaves(&self) -> Vec<(usize, usize)> {
        self.panes
            .iter()
            .enumerate()
            .filter_map(|(i, p)| match p {
                Some(Pane {
                    kind: Kind::Leaf { surface: Some(n) },
                    ..
                }) => Some((i, *n)),
                _ => None,
            })
            .collect()
    }

    /// F2: stamp the backgrounded set on every pane (true iff its slot is in
    /// `bg`), called by reconcile BEFORE recompute. One pass clears stale
    /// flags and sets the current set, so a leaf that stops being backgrounded
    /// (the session logs out) is un-stamped the same reconcile.
    pub fn apply_backgrounded(&mut self, bg: &[usize]) {
        for (i, p) in self.panes.iter_mut().enumerate() {
            if let Some(p) = p {
                p.backgrounded = bg.contains(&i);
            }
        }
        // HALCYON-WORKSPACES 4: the d-1b predicate, ONE WORKSPACE WIDER --
        // every pane of an inactive root is dormant too. Stamped here rather
        // than by the caller because only the tree knows its own roots, and a
        // caller-supplied set would be a second copy able to fall out of step.
        for r in self.inactive_roots() {
            self.stamp_bg_subtree(r);
        }
    }

    /// Stamp `backgrounded` on a whole subtree (an inactive workspace's).
    fn stamp_bg_subtree(&mut self, slot: usize) {
        let kids: Vec<usize> = match self.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.clone(),
            _ => Vec::new(),
        };
        if let Some(p) = self.get_mut(slot) {
            p.backgrounded = true;
        }
        for c in kids {
            self.stamp_bg_subtree(c);
        }
    }

    /// F2: is `slot` a backgrounded LEAF (the structural-transparency
    /// predicate)? Restricted to leaves: a container's backgrounding is its
    /// leaves'. This is the TREE flag (owner-based, set before recompute),
    /// stable across a tab hiding the leaf -- unlike `Surface.backgrounded`,
    /// which is visibility-derived and clears once a tab hides the leaf.
    pub fn is_bg_leaf(&self, slot: usize) -> bool {
        self.get(slot)
            .is_some_and(|p| p.backgrounded && matches!(p.kind, Kind::Leaf { .. }))
    }

    /// Is `slot` backgrounded as a whole: a backgrounded leaf, or a container
    /// whose every child is. The transparency predicate for a CHILD of a
    /// division/tab/cycle -- a system-only container beside a session must
    /// vanish exactly like a lone system leaf does.
    pub fn is_bg_subtree(&self, slot: usize) -> bool {
        match self.get(slot) {
            Some(Pane {
                kind: Kind::Leaf { .. },
                backgrounded,
                ..
            }) => *backgrounded,
            Some(Pane {
                kind: Kind::Container { children, .. },
                ..
            }) => !children.is_empty() && children.iter().all(|&c| self.is_bg_subtree(c)),
            None => false,
        }
    }

    /// The focused leaf's hosted surface (input routing).
    pub fn focused_surface(&self) -> Option<usize> {
        self.leaf_surface(self.focused)
    }

    /// The focused leaf's public id.
    pub fn focused_id(&self) -> Option<u32> {
        self.id_of(self.focused)
    }

    /// The layout text (the `layout` file read): one pane per line,
    /// depth-indented; `*` marks the focused leaf.
    pub fn render_text(&self) -> String {
        let mut s = String::new();
        // S4: the ascending list of LIVE NUMBERS, never a count. The set is
        // sparse, so a reader told "3" cannot know whether that means 1,2,3
        // or 1,3,4 -- and the rail has to label its chips from this.
        let mut nums = String::new();
        for (i, w) in self.workspaces.iter().enumerate() {
            if i > 0 {
                nums.push(',');
            }
            let _ = core::fmt::write(&mut nums, format_args!("{}", w.number));
        }
        let _ = core::fmt::write(
            &mut s,
            format_args!(
                // HALCYON-WORKSPACES 4: the ratified channel for the bar and
                // the tool -- one header line, no `workspace/` subtree.
                // `workspaces` is the ascending comma-separated list of live
                // workspace NUMBERS, and `active` is the active workspace's
                // NUMBER (S4, 2026-09-15): both are identities, never
                // positions. The rows below stay the ACTIVE root's.
                "epoch {} focused {} workspaces {} active {}",
                self.epoch,
                self.id_of(self.focused).unwrap_or(0),
                nums,
                self.active_number()
            ),
        );
        if let Some(z) = self.zoomed_id {
            let _ = core::fmt::write(&mut s, format_args!(" zoomed {}", z));
        }
        s.push('\n');
        self.render_pane(&mut s, self.root(), 0);
        s
    }

    fn render_pane(&self, s: &mut String, slot: usize, depth: usize) {
        let p = match self.get(slot) {
            Some(p) => p,
            None => return,
        };
        for _ in 0..depth {
            s.push_str("  ");
        }
        let star = if slot == self.focused { "*" } else { "" };
        match &p.kind {
            Kind::Leaf { surface } => {
                let _ = core::fmt::write(s, format_args!("{}{} leaf", p.id, star));
                match surface {
                    Some(n) => {
                        let _ = core::fmt::write(s, format_args!(" surface={}", n));
                    }
                    None => s.push_str(" empty"),
                }
            }
            Kind::Container {
                mode,
                children,
                active,
            } => {
                let _ = core::fmt::write(
                    s,
                    format_args!(
                        "{}{} {} n={} active={}",
                        p.id,
                        star,
                        mode.name(),
                        children.len(),
                        active
                    ),
                );
            }
        }
        let c = p.content;
        let _ = core::fmt::write(s, format_args!(" [{},{},{},{}]", c.x, c.y, c.w, c.h));
        // HALCYON-INSTRUMENT 5.3: a non-default weight rides after the rect
        // (`layout save` reads it; every older reader reads past it), so
        // the equal-weight dump is byte-identical to the pre-I-2 one.
        if p.weight != DEFAULT_WEIGHT {
            let _ = core::fmt::write(s, format_args!(" w={}", p.weight));
        }
        if p.backgrounded {
            s.push_str(" backgrounded");
        }
        if p.fresh {
            s.push_str(" fresh");
        }
        let _ = core::fmt::write(
            s,
            format_args!("{}\n", if p.visible { "" } else { " hidden" }),
        );
        if let Kind::Container { children, .. } = &p.kind {
            for &c in children {
                self.render_pane(s, c, depth + 1);
            }
        }
    }
}

/// The `motion 0|1` verb's word (HALCYON-INSTRUMENT 10 + 9.5 as amended).
///
/// Pure, and in the lib for the reason `track_glow` is: `server.rs` is
/// bin-only, so a verb parsed there has no host witness at all and a
/// widened or narrowed vocabulary would land unmeasured.
///
/// The accepted set is deliberately SMALL and symmetric. It is not
/// `motion::admitted`'s rule and must not be confused with it: that rule
/// reads a user's `/env` file, where "absent means on" is the whole point,
/// and reaching this verb at all means the session HAS decided. A word this
/// does not know is an error rather than a default, because the sender is
/// the seat and a seat that cannot spell its own verb is a bug, not a user.
pub fn motion_word(rest: &str) -> Option<bool> {
    match rest.trim() {
        "1" | "on" => Some(true),
        "0" | "off" => Some(false),
        _ => None,
    }
}

/// The split flash at one instant (HALCYON-INSTRUMENT section 10; the kit's
/// `.split-flash`).
///
/// One rect carries both the translucent fill and the 1 px border, because
/// the kit draws them on one element: `inset: 5px; border: 1px solid
/// var(--amber); background: rgba(213,154,66,.04)`.
#[derive(Debug, Clone, Copy, PartialEq)]
pub struct SplitFlash {
    /// The pane's interior inset 5 logical px, at `pct`.
    pub rect: Rect,
    /// The fill: section 10's LITERAL amber, its .04 faded by the curve.
    pub fill: u32,
    pub fill_alpha: u8,
    /// The border: the theme's `amber` TOKEN -- section 10 says only the
    /// fill is a literal -- at full opacity faded by the same curve.
    pub border: u32,
    pub border_alpha: u8,
    pub border_w: u32,
}

/// The split flash `elapsed_ms` into its 250 ms, or None once it is over.
///
/// Pure, and in the lib because `server.rs` has no host witness -- the same
/// reason `track_glow` and `menu_effects` live here.
///
/// The curve fades BOTH inks together, which is what `opacity` on one element
/// means: the kit's `@keyframes flash { to { opacity: 0 } }` animates the
/// element, not its background. Writing the fill as fading while the border
/// held would be a different picture entirely, and a plausible one.
///
/// The kit's keyframe also carries `transform: scale(.99)`. Section 10 states
/// the fill, the border and the duration and NOT the scale, so it is not
/// built; it is recorded here so a later reader can tell a deliberate
/// omission from an oversight.
pub fn split_flash(pane: Rect, amber: u32, pct: u16, elapsed_ms: u64) -> Option<SplitFlash> {
    use libhalcyon::instrument::effects;
    let dur = effects::SPLIT_FLASH_MS as u64;
    if elapsed_ms >= dur {
        return None;
    }
    let inset = libhalcyon::scale::ipx(SPLIT_FLASH_INSET, pct).max(0) as u32;
    // A pane too small to hold both insets has no interior to flash. Checked
    // before the subtraction, which is unsigned.
    if pane.w <= inset * 2 || pane.h <= inset * 2 {
        return None;
    }
    let rect = Rect {
        x: pane.x + inset,
        y: pane.y + inset,
        w: pane.w - inset * 2,
        h: pane.h - inset * 2,
    };
    // opacity 1 -> 0 on CSS `ease-out`, so the remaining opacity is 1 minus
    // the eased progress.
    let progress = elapsed_ms as f32 / dur as f32;
    let opacity = 1.0 - libhalcyon::motion::ease_out(progress);
    let fade = |a: u8| ((a as f32) * opacity + 0.5) as u8;
    Some(SplitFlash {
        rect,
        fill: effects::SPLIT_FLASH,
        fill_alpha: fade(effects::SPLIT_FLASH_ALPHA),
        border: amber,
        border_alpha: fade(255),
        border_w: libhalcyon::scale::ipx(1, pct).max(1) as u32,
    })
}

/// The kit's `.split-flash { inset: 5px }`, in logical px.
const SPLIT_FLASH_INSET: i32 = 5;

#[cfg(test)]
mod tests {
    /// The flash's geometry and its fade, against the kit's own rule
    /// (`inset: 5px`, a 1 px amber border, `rgba(213,154,66,.04)`, 250 ms
    /// `ease-out` to opacity 0).
    ///
    /// The assertion that matters is the last block: BOTH inks fade
    /// together. `opacity` in the kit applies to the element, so a version
    /// that faded the fill while the border held would be a different and
    /// entirely plausible picture -- and one no endpoint check would catch,
    /// since both agree at 0 ms and the whole thing is gone at 250.
    #[test]
    fn the_split_flash_insets_five_and_fades_both_inks_together() {
        use libhalcyon::instrument::effects;
        let pane = Rect { x: 100, y: 40, w: 400, h: 300 };
        let amber = 0xFFAB_CDEF;

        let f = split_flash(pane, amber, 100, 0).expect("live at 0 ms");
        assert_eq!(f.rect, Rect { x: 105, y: 45, w: 390, h: 290 }, "inset 5 on every side");
        assert_eq!(f.fill, effects::SPLIT_FLASH, "the fill is section 10's literal");
        assert_eq!(f.border, amber, "the border is the TOKEN, not a literal");
        assert_eq!(f.fill_alpha, effects::SPLIT_FLASH_ALPHA, "full strength at 0 ms");
        assert_eq!(f.border_alpha, 255);

        assert!(split_flash(pane, amber, 100, 250).is_none(), "over at the duration");
        assert!(split_flash(pane, amber, 100, 9_999).is_none());

        // At 200 the inset doubles; the interior shrinks by 2 x 10.
        let g = split_flash(pane, amber, 200, 0).expect("live at 200 %");
        assert_eq!(g.rect, Rect { x: 110, y: 50, w: 380, h: 280 });

        // A pane that cannot hold both insets has no interior to flash --
        // and the guard runs BEFORE an unsigned subtraction that would wrap.
        assert!(split_flash(Rect { x: 0, y: 0, w: 10, h: 300 }, amber, 100, 0).is_none());
        assert!(split_flash(Rect { x: 0, y: 0, w: 400, h: 10 }, amber, 100, 0).is_none());
        assert!(split_flash(Rect::ZERO, amber, 100, 0).is_none());

        // Both inks fade, monotonically, on ONE curve.
        let mut prev = (255u8, 255u8);
        for ms in [0u64, 40, 80, 120, 160, 200, 240] {
            let f = split_flash(pane, amber, 100, ms).expect("live");
            assert!(f.fill_alpha <= prev.0 && f.border_alpha <= prev.1, "not monotonic at {}", ms);
            // The ratio the two inks hold is the one they started with: a
            // border that stopped fading would break this at every step.
            let want = (effects::SPLIT_FLASH_ALPHA as u32 * f.border_alpha as u32 + 127) / 255;
            assert!(
                (f.fill_alpha as i32 - want as i32).abs() <= 1,
                "the inks came apart at {} ms: fill {} border {} (want ~{})",
                ms, f.fill_alpha, f.border_alpha, want
            );
            prev = (f.fill_alpha, f.border_alpha);
        }
        assert!(
            split_flash(pane, amber, 100, 240).unwrap().border_alpha < 40,
            "nearly gone at 240 of 250 ms"
        );
    }

    /// The verb's vocabulary, pinned in BOTH directions -- an accepted word
    /// that should not be, and a refused word that should not be. The
    /// `/env` rule is the discrimination that matters: there, absence and an
    /// empty file both mean ON (section 9.5 as amended), and if this verb
    /// shared that rule a malformed push from the seat would silently read
    /// as "animate". It does not; it refuses.
    #[test]
    fn the_motion_verb_refuses_what_the_env_rule_would_admit() {
        assert_eq!(motion_word("1"), Some(true));
        assert_eq!(motion_word("on"), Some(true));
        assert_eq!(motion_word("0"), Some(false));
        assert_eq!(motion_word("off"), Some(false));
        assert_eq!(motion_word(" 1 \n"), Some(true), "trimmed, as the lever is");
        assert_eq!(motion_word(""), None, "an empty word is NOT on -- the /env rule's default does not reach here");
        assert_eq!(motion_word("true"), None);
        assert_eq!(motion_word("00"), None, "only the exact words");
        assert_eq!(motion_word("1 1"), None);
    }

    use super::*;
    use alloc::vec;

    /// `bars_around` subtracts: the four bands must tile `outer` minus
    /// `inner` exactly, with no overlap and nothing lost. Its two existing
    /// callers had no host witness at all before this.
    #[test]
    fn bars_around_subtracts_exactly() {
        let outer = Rect { x: 10, y: 10, w: 100, h: 80 };
        let inner = Rect { x: 40, y: 30, w: 20, h: 20 };
        let b = bars_around(outer, inner);
        let area: u32 = b.iter().map(|r| r.w * r.h).sum();
        assert_eq!(area, outer.w * outer.h - inner.w * inner.h, "area conserved");
        for (i, p) in b.iter().enumerate() {
            assert!(p.intersect(inner).is_empty(), "band {} overlaps the hole", i);
            assert_eq!(p.intersect(outer), *p, "band {} escapes outer", i);
            for (j, q) in b.iter().enumerate() {
                if i < j {
                    assert!(p.intersect(*q).is_empty(), "bands {} and {} overlap", i, j);
                }
            }
        }
    }

    /// An empty hole subtracts nothing, and a hole covering the whole of
    /// `outer` subtracts everything. The pair matters: the first alone is
    /// satisfied by a function that always returns `outer`.
    #[test]
    fn bars_around_handles_both_degenerate_holes() {
        let outer = Rect { x: 4, y: 4, w: 20, h: 20 };
        assert_eq!(bars_around(outer, Rect::ZERO)[0], outer);
        let full = bars_around(outer, outer);
        assert!(full.iter().all(|r| r.is_empty()), "a hole the size of outer leaves nothing");
    }

    /// The class is one optional WORD after the coordinates, and only the
    /// one: a bare placement is a menu (an owner that predates the class
    /// keeps its grammar), `dialog` is a dialog, and everything else is
    /// malformed rather than guessed at.
    #[test]
    fn menu_place_takes_an_optional_dialog_word() {
        let p = |s: &str| menu_place_args(s.split_ascii_whitespace());
        assert_eq!(p("7 10 20"), Some((7, 10, 20, MenuClass::Menu)));
        assert_eq!(p("7 10 20 dialog"), Some((7, 10, 20, MenuClass::Dialog)));
        assert_eq!(p("7 10 20 menu"), None, "only the one word: the default is not spelled");
        assert_eq!(p("7 10 20 Dialog"), None, "exact, not case-folded");
        assert_eq!(p("7 10 20 dialog x"), None, "a fifth word");
        assert_eq!(p("7 10"), None, "a missing coordinate");
        assert_eq!(p("x 10 20"), None);
        assert_eq!(p("7 -1 20"), None, "coordinates are unsigned");
        assert_eq!(p(""), None);
        assert_eq!(MenuClass::Dialog.name(), "dialog");
        assert_eq!(MenuClass::Menu.name(), "menu");
    }

    /// The hull of two rects, where an empty one contributes NOTHING -- the
    /// case a naive min/max gets wrong, since `Rect::ZERO` sits at the
    /// origin and would drag every hull to it.
    #[test]
    fn rect_union_is_the_hull_and_ignores_empties() {
        let a = Rect { x: 10, y: 20, w: 30, h: 40 };
        let b = Rect { x: 50, y: 5, w: 10, h: 10 };
        assert_eq!(rect_union(a, b), Rect { x: 10, y: 5, w: 50, h: 55 });
        assert_eq!(rect_union(a, Rect::ZERO), a);
        assert_eq!(rect_union(Rect::ZERO, b), b);
        assert_eq!(rect_union(a, Rect { x: 0, y: 0, w: 0, h: 9 }), a, "zero width is empty too");
        assert_eq!(rect_union(a, a), a);
    }

    #[test]
    fn grow_clamped_grows_then_clips_to_the_display() {
        let g = |x, y, w, h, by| grow_clamped(Rect { x, y, w, h }, by, 1280, 800);
        assert_eq!(g(100, 100, 50, 40, 3), Rect { x: 97, y: 97, w: 56, h: 46 }, "interior");
        assert_eq!(g(1, 2, 10, 10, 3), Rect { x: 0, y: 0, w: 14, h: 15 }, "clipped at the origin");
        assert_eq!(g(1270, 790, 10, 10, 3), Rect { x: 1267, y: 787, w: 13, h: 13 }, "clipped at the far edge");
        assert_eq!(g(100, 100, 50, 40, 0), Rect { x: 100, y: 100, w: 50, h: 40 }, "by 0 is the rect");
        assert_eq!(g(1300, 10, 10, 10, 3), Rect::ZERO, "wholly off the display");
        assert_eq!(g(100, 100, 0, 40, 3), Rect::ZERO, "an empty rect grows to nothing");
        let huge = grow_clamped(Rect { x: u32::MAX - 5, y: 0, w: 5, h: 5 }, 10, u32::MAX, u32::MAX);
        assert_eq!(huge.x, u32::MAX - 15, "saturates rather than wrapping");
    }

    /// Subtraction, pixel by pixel on a small grid: every pixel of `r`
    /// outside the holes is covered EXACTLY once, and nothing else is -- the
    /// three ways a piece list can be wrong (a gap, an overlap, a spill).
    #[test]
    fn subtract_rects_covers_exactly_what_the_holes_leave() {
        let r = Rect { x: 2, y: 3, w: 20, h: 15 };
        let cases: [&[Rect]; 6] = [
            &[],
            &[Rect { x: 5, y: 5, w: 4, h: 4 }],
            &[Rect { x: 0, y: 0, w: 8, h: 30 }, Rect { x: 15, y: 10, w: 20, h: 3 }],
            &[Rect { x: 6, y: 6, w: 6, h: 6 }, Rect { x: 9, y: 9, w: 6, h: 6 }],
            &[Rect { x: 0, y: 0, w: 40, h: 40 }],
            &[Rect { x: 30, y: 30, w: 5, h: 5 }, Rect::ZERO],
        ];
        for (ci, holes) in cases.iter().enumerate() {
            let pieces = subtract_rects(r, holes);
            for y in 0..40 {
                for x in 0..40 {
                    let n = pieces.iter().filter(|p| p.contains(x, y)).count();
                    let want = r.contains(x, y) && !holes.iter().any(|h| h.contains(x, y));
                    assert_eq!(n, want as usize, "case {} pixel ({}, {})", ci, x, y);
                }
            }
            assert!(pieces.iter().all(|p| !p.is_empty()), "case {}: no empty piece", ci);
        }
        assert!(subtract_rects(Rect::ZERO, &[]).is_empty());
    }

    /// A MENU carries the kit's `.theme-menu` shadow and nothing else: no
    /// backdrop, and a region that is the shadow's REACH -- the displaced
    /// card grown by the executor's clamp (32), not by the requested 55.
    /// Pinned ABSOLUTELY: a painter reaching for a theme token, or a region
    /// sized from the unclamped radius, reads differently here.
    #[test]
    fn a_menu_carries_only_the_theme_menus_shadow() {
        let card = Rect { x: 100, y: 100, w: 200, h: 150 };
        let e = menu_effects(card, MenuClass::Menu, true, 100, 1280, 800).expect("instrument, non-degenerate");
        assert_eq!(e.backdrop, None, "a menu has no backdrop");
        assert_eq!(e.shadow.color, 0xFF00_0000, "black, not a token");
        assert_eq!(e.shadow.alpha, 82, ".32");
        assert_eq!(e.shadow.radius, 55, "the REQUESTED blur; the executor clamps to 32");
        assert_eq!(e.shadow.rect, Rect { x: 100, y: 120, w: 200, h: 150 }, "straight down by 20");
        assert_eq!(e.region, Rect { x: 68, y: 88, w: 264, h: 214 }, "the reach at the CLAMPED 32");
    }

    /// A DIALOG carries the backdrop across the whole display and the help
    /// card's heavier shadow.
    #[test]
    fn a_dialog_carries_the_backdrop_and_the_help_cards_shadow() {
        let card = Rect { x: 400, y: 200, w: 480, h: 300 };
        let e = menu_effects(card, MenuClass::Dialog, true, 100, 1280, 800).expect("instrument");
        let b = e.backdrop.expect("a dialog has a backdrop");
        assert_eq!(b.color, 0xFF03_0404, "rgb(3,4,4), not a ground token");
        assert_eq!(b.alpha, 184, ".72");
        assert_eq!(b.radius, 3);
        assert_eq!(e.shadow.alpha, 90, ".35");
        assert_eq!(e.shadow.radius, 80);
        assert_eq!(e.shadow.rect, Rect { x: 400, y: 224, w: 480, h: 300 }, "straight down by 24");
        assert_eq!(e.region, Rect { x: 0, y: 0, w: 1280, h: 800 }, "the whole display -- no edge to see");
        // Paint order is the kit's: the backdrop blurs and tints the scene,
        // and the card's shadow falls on top of the tinted result. The
        // upload witness below cannot see an order swap -- its reference is
        // built from these same lists -- so the order is pinned here.
        let (blur, blend) = effect_cartoons(&e);
        assert!(matches!(blur.ops.as_slice(), [cartoon::Op::Blur { radius: 3, .. }]), "the blur alone, first");
        assert!(
            matches!(blend.ops.as_slice(), [cartoon::Op::RectAlpha { alpha: 184, .. }, cartoon::Op::Glow { alpha: 90, .. }]),
            "the tint, then the shadow over it"
        );
    }

    /// At 200 % every stated length doubles through the metrics' own `ipx`
    /// -- and the menu's reach does NOT, because the clamp is a pixel bound
    /// in the executor, not a stated length.
    #[test]
    fn the_card_effects_scale_but_the_reach_keeps_the_clamp() {
        let card = Rect { x: 100, y: 100, w: 200, h: 150 };
        let m = menu_effects(card, MenuClass::Menu, true, 200, 2560, 1600).expect("menu");
        assert_eq!(m.shadow.rect.y, 140, "dy 20 doubled");
        assert_eq!(m.shadow.radius, 110, "55 doubled, still clamped at paint");
        assert_eq!(m.region, Rect { x: 68, y: 108, w: 264, h: 214 }, "grown by 32, not 110");
        let d = menu_effects(card, MenuClass::Dialog, true, 200, 2560, 1600).expect("dialog");
        assert_eq!(d.backdrop.map(|b| b.radius), Some(6), "3 doubled");
        assert_eq!(d.shadow.radius, 160);
        assert_eq!(d.shadow.rect.y, 148, "dy 24 doubled");
    }

    /// Section 10 is the INSTRUMENT visual: no effects under legacy, none
    /// for a degenerate card or display, and none for a menu whose shadow
    /// reaches no pixel of the display -- a card four pixels tall at the
    /// very bottom at 200 %, where the 40 px offset outruns the 32 px reach.
    #[test]
    fn card_effects_are_instrument_only_and_refuse_degenerates() {
        let card = Rect { x: 100, y: 100, w: 200, h: 150 };
        for class in [MenuClass::Menu, MenuClass::Dialog] {
            assert!(menu_effects(card, class, false, 100, 1280, 800).is_none(), "legacy");
            assert!(menu_effects(Rect::ZERO, class, true, 100, 1280, 800).is_none(), "no card");
            assert!(menu_effects(card, class, true, 100, 0, 800).is_none(), "no display");
            assert!(menu_effects(card, class, true, 100, 1280, 800).is_some(), "the control");
        }
        let sliver = Rect { x: 0, y: 1596, w: 10, h: 4 };
        assert!(menu_effects(sliver, MenuClass::Menu, true, 200, 2560, 1600).is_none(), "a shadow off the display");
        assert!(menu_effects(sliver, MenuClass::Dialog, true, 200, 2560, 1600).is_some(), "a dialog still dims");
    }

    /// Every pixel the executor's shadow actually changes lies inside the
    /// menu's region -- the dismiss re-uploads that region, so a painted
    /// pixel outside it would outlive the menu on the display.
    #[test]
    fn a_menus_region_holds_every_pixel_its_shadow_paints() {
        let (w, h) = (360usize, 300usize);
        for pct in [100u16, 200] {
            let card = Rect { x: 120, y: 60, w: 90, h: 50 };
            let e = menu_effects(card, MenuClass::Menu, true, pct, w as u32, h as u32).expect("menu");
            let field = alloc::vec![0xFFFF_FFFFu32; w * h];
            let mut px = field.clone();
            let (blur, blend) = effect_cartoons(&e);
            assert!(blur.ops.is_empty(), "a menu blurs nothing");
            let atlas = cartoon::AtlasStore { gen: 0, pages: Vec::new(), glyphs: Vec::new() };
            cartoon::execute(&blend, &atlas, &cartoon::BlobStore::new(), &mut px, w, None);
            let mut painted = 0;
            for y in 0..h {
                for x in 0..w {
                    if px[y * w + x] != field[y * w + x] {
                        painted += 1;
                        assert!(e.region.contains(x as u32, y as u32), "pct {} painted ({}, {}) outside {:?}", pct, x, y, e.region);
                    }
                }
            }
            assert!(painted > 1000, "the control: the shadow painted ({} px)", painted);
        }
    }

    /// Which part of an upload a card or an effect can change, and what the
    /// application must save: a menu's is the touched part alone (its blends
    /// read nothing but their own pixel), a dialog's grows by the backdrop's
    /// blur, because a blur READS around what it writes.
    #[test]
    fn an_overlay_plan_touches_only_what_the_card_or_an_effect_can_change() {
        let card = Rect { x: 400, y: 200, w: 480, h: 300 };
        let menu = menu_effects(card, MenuClass::Menu, true, 100, 1280, 800).unwrap();
        let far = Rect { x: 0, y: 0, w: 40, h: 40 };
        assert_eq!(overlay_plan(far, Some(&menu), card, 1280, 800), None, "a plain upload");
        let r = Rect { x: 300, y: 150, w: 200, h: 100 };
        let p = overlay_plan(r, Some(&menu), card, 1280, 800).expect("touches the shadow");
        assert_eq!(p.touch, r.intersect(rect_union(menu.region, card)));
        assert_eq!(p.save, p.touch, "no blur, nothing read beyond the touch");
        let dialog = menu_effects(card, MenuClass::Dialog, true, 100, 1280, 800).unwrap();
        let p = overlay_plan(far, Some(&dialog), card, 1280, 800).expect("a dialog covers the display");
        assert_eq!(p.touch, far);
        assert_eq!(p.save, Rect { x: 0, y: 0, w: 43, h: 43 }, "grown by the blur's 3, clipped at the origin");
        // Legacy: the card alone.
        assert_eq!(overlay_plan(far, None, card, 1280, 800), None);
        let p = overlay_plan(r, None, card, 1280, 800).expect("touches the card");
        assert_eq!(p.touch, r.intersect(card));
        assert_eq!(p.save, p.touch);
        // No card and no effects: nothing, anywhere.
        assert_eq!(overlay_plan(r, None, Rect::ZERO, 1280, 800), None);
    }

    /// THE witness for the mechanism: an upload that lays the card and its
    /// effects over ONLY the pixels it carries -- blur under the grown
    /// clip, blends and the card under the touch -- shows exactly the pixels
    /// of laying them over the WHOLE display, and leaves the buffer exactly
    /// the scene once its save is restored.
    ///
    /// Random scenes and cards, both classes at both scales, the legacy
    /// card-only overlay, a card with no frame yet (`Rect::ZERO`), and
    /// hundreds of upload rects including the whole field, single pixels at
    /// the corners and rects straddling the card's edge -- where a backdrop
    /// blur reads the SCENE under the card, which is only there to read
    /// because the card is never stored in the buffer.
    #[test]
    fn an_upload_shows_exactly_the_whole_display_overlay() {
        let (w, h) = (96usize, 64usize);
        let mut seed = 0x2545_F491_4F6C_DD1Du64;
        let mut rnd = move || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed
        };
        let atlas = cartoon::AtlasStore { gen: 0, pages: Vec::new(), glyphs: Vec::new() };
        let blobs = cartoon::BlobStore::new();
        let clip_of = |r: Rect| cartoon::ClipRect {
            x0: r.x as i32,
            y0: r.y as i32,
            x1: (r.x + r.w) as i32,
            y1: (r.y + r.h) as i32,
        };
        let card = Rect { x: 30, y: 20, w: 24, h: 16 };
        let mut checked = 0u64;
        let configs: [(Option<MenuClass>, u16, bool); 7] = [
            (Some(MenuClass::Menu), 100, true),
            (Some(MenuClass::Menu), 200, true),
            (Some(MenuClass::Dialog), 100, true),
            (Some(MenuClass::Dialog), 200, true),
            (Some(MenuClass::Dialog), 100, false),
            (Some(MenuClass::Menu), 100, false),
            (None, 100, true),
        ];
        for (class, pct, card_live) in configs {
            let scene: Vec<u32> = (0..w * h).map(|_| rnd() as u32 | 0xFF00_0000).collect();
            let face: Vec<u32> = (0..(card.w * card.h) as usize).map(|_| rnd() as u32 | 0xFF00_0000).collect();
            let fx = class.and_then(|c| menu_effects(card, c, true, pct, w as u32, h as u32));
            assert_eq!(fx.is_some(), class.is_some(), "the configuration builds what it names");
            let shown_card = if card_live { card } else { Rect::ZERO };
            let lay_card = |px: &mut [u32], within: Rect| {
                let i = within.intersect(shown_card);
                for y in i.y..i.y + i.h {
                    for x in i.x..i.x + i.w {
                        px[y as usize * w + x as usize] = face[((y - card.y) * card.w + (x - card.x)) as usize];
                    }
                }
            };
            // The whole-display reference.
            let mut want = scene.clone();
            if let Some(e) = &fx {
                let (blur, blend) = effect_cartoons(e);
                cartoon::execute(&blur, &atlas, &blobs, &mut want, w, None);
                cartoon::execute(&blend, &atlas, &blobs, &mut want, w, None);
            }
            lay_card(&mut want, Rect { x: 0, y: 0, w: w as u32, h: h as u32 });
            let mut uploads: Vec<Rect> = alloc::vec![
                Rect { x: 0, y: 0, w: w as u32, h: h as u32 },
                Rect { x: 0, y: 0, w: 1, h: 1 },
                Rect { x: w as u32 - 1, y: h as u32 - 1, w: 1, h: 1 },
                Rect { x: 28, y: 18, w: 5, h: 5 },
                Rect { x: 52, y: 34, w: 6, h: 6 },
                Rect { x: 0, y: 25, w: w as u32, h: 1 },
            ];
            for _ in 0..150 {
                let x = (rnd() % w as u64) as u32;
                let y = (rnd() % h as u64) as u32;
                let rw = (rnd() % (w as u64 - x as u64)) as u32 + 1;
                let rh = (rnd() % (h as u64 - y as u64)) as u32 + 1;
                uploads.push(Rect { x, y, w: rw, h: rh });
            }
            for r in uploads {
                let mut buf = scene.clone();
                match overlay_plan(r, fx.as_ref(), shown_card, w as u32, h as u32) {
                    None => {
                        for y in r.y..r.y + r.h {
                            for x in r.x..r.x + r.w {
                                let i = y as usize * w + x as usize;
                                assert_eq!(want[i], scene[i], "{:?} {} r {:?}: a plain upload owes nothing at ({}, {})", class, pct, r, x, y);
                            }
                        }
                    }
                    Some(p) => {
                        if let Some(e) = &fx {
                            let (blur, blend) = effect_cartoons(e);
                            cartoon::execute(&blur, &atlas, &blobs, &mut buf, w, Some(clip_of(p.save)));
                            cartoon::execute(&blend, &atlas, &blobs, &mut buf, w, Some(clip_of(p.touch)));
                        }
                        lay_card(&mut buf, r);
                        for y in r.y..r.y + r.h {
                            for x in r.x..r.x + r.w {
                                let i = y as usize * w + x as usize;
                                assert_eq!(buf[i], want[i], "{:?} {} live {} r {:?} at ({}, {})", class, pct, card_live, r, x, y);
                                checked += 1;
                            }
                        }
                        // Everything written lies inside the save: restoring it
                        // returns the buffer to the scene, everywhere.
                        for y in 0..h as u32 {
                            for x in 0..w as u32 {
                                if !p.save.contains(x, y) {
                                    let i = y as usize * w + x as usize;
                                    assert_eq!(buf[i], scene[i], "{:?} r {:?}: wrote ({}, {}) outside the save {:?}", class, r, x, y, p.save);
                                }
                            }
                        }
                    }
                }
            }
        }
        assert!(checked > 100_000, "the comparison ran: {}", checked);
    }

    /// An upload's bands are the upload, each row once and in order, and none
    /// has more rows to save than the scratch holds: at every width a mode may
    /// have, for both cards at every scale, wherever the upload begins.
    #[test]
    fn the_bands_of_an_upload_are_all_of_it_and_fit_the_scratch() {
        let mut many = 0;
        for (dw, dh) in [(320u32, 200u32), (1280, 800), (2560, 1664), (3840, 2160)] {
            let card = Rect { x: dw / 4, y: dh / 4, w: dw / 2, h: dh / 2 };
            for (class, pct, radius) in [
                (MenuClass::Menu, 100, None),
                (MenuClass::Menu, 400, None),
                (MenuClass::Dialog, 100, None),
                (MenuClass::Dialog, 100, Some(1000)),
            ] {
                let mut fx = menu_effects(card, class, true, pct, dw, dh);
                if let (Some(b), Some(radius)) = (fx.as_mut().and_then(|e| e.backdrop.as_mut()), radius) {
                    b.radius = radius;
                }
                for (y, h) in [(0, dh), (1, dh - 1), (dh / 4 - 1, 2), (dh / 2, 1), (dh / 3, dh / 3), (dh - 1, 1)] {
                    let r = Rect { x: 0, y, w: dw, h };
                    let touch = overlay_plan(r, fx.as_ref(), card, dw, dh).map_or(Rect::ZERO, |p| p.touch);
                    let (mut next, mut bands, mut touched) = (r.y, 0, 0);
                    for b in overlay_bands(r, touch, save_rows(dw)) {
                        assert_eq!((b.x, b.y, b.w), (r.x, next, r.w), "{:?} {} {:?}", class, pct, r);
                        assert!(b.h > 0);
                        next += b.h;
                        bands += 1;
                        if let Some(p) = overlay_plan(b, fx.as_ref(), card, dw, dh) {
                            touched += p.touch.h;
                            let need = p.save.w as u64 * p.save.h as u64 * 4;
                            assert!(need <= save_scratch_bytes(dw), "{:?} {} {:?}: {} bytes", class, pct, b, need);
                        }
                    }
                    assert_eq!(next, r.y + r.h, "to the last row");
                    assert_eq!(touched, touch.h, "what the card can change, once");
                    assert_eq!(bands, touch.h.div_ceil(save_rows(dw)).max(1), "no more bands than needed");
                    many += u32::from(bands > 1);
                }
            }
        }
        assert!(many > 10, "uploads of several bands: {}", many);
        // An upload no card meets is one.
        let r = Rect { x: 5, y: 7, w: 30, h: 2000 };
        assert_eq!(overlay_bands(r, Rect::ZERO, 128).collect::<Vec<_>>(), [r]);
        // One whose touched rows end with a band has none after it.
        let two = Rect { x: 0, y: 10, w: 30, h: 2 * 128 };
        assert_eq!(overlay_bands(r, two, 128).count(), 2);
    }

    /// The scratch is one run of memory at every width a display may have, and
    /// up to 2730 pixels a band has all its 128 rows.
    #[test]
    fn the_scratch_is_one_block_at_any_width() {
        for w in 1..=7000u32 {
            assert!(save_scratch_bytes(w) <= SAVE_RUN, "{w}");
            assert!((8..=128).contains(&save_rows(w)), "{w}");
        }
        assert_eq!([1280, 2560, 2730, 2731, 3840].map(save_rows), [128, 128, 128, 127, 72]);
        assert_eq!(save_rows(u32::MAX), 8);
        assert_eq!(save_rows(0), 128);
    }

    /// The bands laid on, carried and taken off one after the other show what
    /// the upload would as a whole. `an_upload_shows_exactly_the_whole_display_overlay`
    /// is the same claim for one band.
    #[test]
    fn an_upload_in_bands_shows_what_it_would_whole() {
        let (w, h) = (96usize, 64usize);
        let mut seed = 0x9E37_79B9_7F4A_7C15u64;
        let mut rnd = move || {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed
        };
        let atlas = cartoon::AtlasStore { gen: 0, pages: Vec::new(), glyphs: Vec::new() };
        let blobs = cartoon::BlobStore::new();
        let card = Rect { x: 30, y: 20, w: 24, h: 16 };
        let scene: Vec<u32> = (0..w * h).map(|_| rnd() as u32 | 0xFF00_0000).collect();
        let mut several = 0;
        for class in [MenuClass::Menu, MenuClass::Dialog] {
            let fx = menu_effects(card, class, true, 200, w as u32, h as u32).unwrap();
            let (blur, blend) = effect_cartoons(&fx);
            // One upload of `q`: what the display gets of it, the buffer as before.
            let send = |buf: &mut Vec<u32>, display: &mut Vec<u32>, q: Rect| {
                let clean = buf.clone();
                let p = overlay_plan(q, Some(&fx), card, w as u32, h as u32);
                if let Some(p) = p {
                    let clip = |r: Rect| {
                        Some(cartoon::ClipRect { x0: r.x as i32, y0: r.y as i32, x1: (r.x + r.w) as i32, y1: (r.y + r.h) as i32 })
                    };
                    cartoon::execute(&blur, &atlas, &blobs, buf, w, clip(p.save));
                    cartoon::execute(&blend, &atlas, &blobs, buf, w, clip(p.touch));
                    let c = q.intersect(card);
                    for y in c.y..c.y + c.h {
                        for x in c.x..c.x + c.w {
                            buf[y as usize * w + x as usize] = 0xFF00_0000 | (y << 8) | x;
                        }
                    }
                }
                for y in q.y..q.y + q.h {
                    for x in q.x..q.x + q.w {
                        display[y as usize * w + x as usize] = buf[y as usize * w + x as usize];
                    }
                }
                if let Some(s) = p.map(|p| p.save) {
                    for y in s.y..s.y + s.h {
                        for x in s.x..s.x + s.w {
                            buf[y as usize * w + x as usize] = clean[y as usize * w + x as usize];
                        }
                    }
                }
            };
            for _ in 0..60 {
                let (x, y) = ((rnd() % 90) as u32, (rnd() % 60) as u32);
                let r = Rect { x, y, w: (rnd() % (96 - x as u64)) as u32 + 1, h: (rnd() % (64 - y as u64)) as u32 + 1 };
                let touch = overlay_plan(r, Some(&fx), card, w as u32, h as u32).map_or(Rect::ZERO, |p| p.touch);
                let (mut buf, mut whole) = (scene.clone(), alloc::vec![0u32; w * h]);
                send(&mut buf, &mut whole, r);
                for rows in [1, 5, 16] {
                    let mut banded = alloc::vec![0u32; w * h];
                    let bands: Vec<Rect> = overlay_bands(r, touch, rows).collect();
                    several += usize::from(bands.len() > 1);
                    bands.into_iter().for_each(|b| send(&mut buf, &mut banded, b));
                    assert!(banded == whole, "{:?} {:?} in bands of {}", class, r, rows);
                    assert!(buf == scene, "the buffer is the scene again");
                }
            }
        }
        assert!(several > 200, "uploads of several bands: {}", several);
    }

    /// A dragged rule under Instrument at 100 %: section 10's literal, its
    /// .25 alpha and blur 10, on exactly the rule's own box.
    #[test]
    fn a_dragged_rule_glows_with_section_tens_literal() {
        let rule = Rect { x: 640, y: 70, w: 2, h: 600 };
        let g = track_glow(rule, true, true, 100).expect("the dragged rule glows");
        assert_eq!(g.color, 0xFFD5_9A42, "10's rgba(213,154,66)");
        assert_eq!(g.alpha, 64, ".25");
        assert_eq!(g.radius, 10, "blur 10 at 100 %");
        assert_eq!((g.x, g.y, g.w, g.h), (640, 70, 2, 600), "the rule's own box");
    }

    /// The three states that carry NO glow. Without these the positive is
    /// satisfied by a rule that glows everything.
    #[test]
    fn only_the_dragged_rule_glows() {
        let rule = Rect { x: 640, y: 70, w: 2, h: 600 };
        assert_eq!(track_glow(rule, false, true, 100), None, "hovered or resting");
        assert_eq!(track_glow(rule, true, false, 100), None, "legacy has no tracks");
        let empty = Rect { x: 640, y: 70, w: 0, h: 600 };
        assert_eq!(track_glow(empty, true, true, 100), None, "a degenerate rule");
    }

    /// The blur follows the display scale through the SAME `ipx` the
    /// metrics take, so the glow cannot drift a pixel from the rule it
    /// sits on. Not clamped here -- the executor owns that bound.
    #[test]
    fn the_glow_radius_follows_the_display_scale() {
        let rule = Rect { x: 640, y: 70, w: 2, h: 600 };
        assert_eq!(track_glow(rule, true, true, 200).unwrap().radius, 20, "blur 10 at 200 %");
        assert_eq!(track_glow(rule, true, true, 150).unwrap().radius, 15);
    }

    /// Section 10: the effect is a LITERAL, not a token. This is the
    /// control whose absence let the status glow ship as `inst.success`;
    /// written here BEFORE the same mistake could be made twice.
    #[test]
    fn the_drag_glow_is_not_the_amber_token() {
        let rule = Rect { x: 640, y: 70, w: 2, h: 600 };
        let g = track_glow(rule, true, true, 100).unwrap();
        assert_ne!(g.color, libhalcyon::instrument::builtin().amber, "not `amber`");
        assert_ne!(g.color, libhalcyon::instrument::builtin().amber_muted, "not `amber_muted`");
    }

    /// A well-formed status-bar registration on an undeclared display: the
    /// console renderer's own case. Every test below moves exactly ONE field
    /// off this base, so a verdict change names its cause.
    fn base() -> StatusReq {
        StatusReq {
            bar_registered: false,
            w: 1280,
            h: 20,
            disp_w: 1280,
            disp_h: 800,
            status_h: 20,
            session_declared: false,
            requester_is_session: false,
        }
    }

    #[test]
    fn the_console_may_take_the_bar_while_no_session_is_declared() {
        assert_eq!(admit_status_bar(&base()), StatusAdmit::Admit);
    }

    #[test]
    fn a_second_bar_is_refused() {
        let r = StatusReq {
            bar_registered: true,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::Malformed);
    }

    #[test]
    fn the_bar_is_exactly_the_strip() {
        // Not the display width -- neither narrower nor wider, since the bar
        // is never cropped or letterboxed (HALCYON.md 13.6).
        for w in [1279u32, 1281] {
            let r = StatusReq { w, ..base() };
            assert_eq!(admit_status_bar(&r), StatusAdmit::Malformed, "w={}", w);
        }
        // Not the one vertical unit.
        for h in [19u32, 21] {
            let r = StatusReq { h, ..base() };
            assert_eq!(admit_status_bar(&r), StatusAdmit::Malformed, "h={}", h);
        }
    }

    #[test]
    fn a_display_no_taller_than_its_own_strip_has_no_room_for_one() {
        // The carve would leave zero rows for content, so the request is
        // refused rather than producing a bar-only display.
        for disp_h in [19u32, 20] {
            let r = StatusReq {
                disp_h,
                h: 20,
                ..base()
            };
            assert_eq!(admit_status_bar(&r), StatusAdmit::Malformed, "disp_h={}", disp_h);
        }
        // One row of content is enough.
        let r = StatusReq {
            disp_h: 21,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::Admit);
    }

    /// THE HANDOVER RULE (@9d5f38ee), which had no witness of any kind until
    /// this test: while a session is declared, the backgrounded SYSTEM
    /// console renderer may not take the display's status-bar slot. Retiring
    /// its bar at the declare does not close this on its own -- the console
    /// re-arms on the relayout the retire causes and races for the slot.
    #[test]
    fn a_system_renderer_may_not_take_a_declared_sessions_bar() {
        let r = StatusReq {
            session_declared: true,
            requester_is_session: false,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::NotYours);
    }

    /// The positive control one variable away: the SAME declared display
    /// admits the SESSION's own bar. Without this, the test above is
    /// satisfied by a rule that refuses every request once a session exists.
    #[test]
    fn the_declared_session_may_take_its_own_bar() {
        let r = StatusReq {
            session_declared: true,
            requester_is_session: true,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::Admit);
    }

    /// The other control: a session-principal requester is not what admits
    /// the base case, so `requester_is_session` alone changes nothing while
    /// no session is declared.
    #[test]
    fn the_principal_axis_is_inert_while_no_session_is_declared() {
        let r = StatusReq {
            requester_is_session: true,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::Admit);
    }

    /// Order matters and is load-bearing at the call site: the malformed
    /// arms answer E_INVAL and the ownership arm answers E_PERM, so a
    /// refactor that judged ownership first would change the errno a client
    /// sees for a malformed request. Pinned here because nothing else looks.
    #[test]
    fn malformed_is_judged_before_ownership() {
        let r = StatusReq {
            bar_registered: true,
            session_declared: true,
            requester_is_session: false,
            ..base()
        };
        assert_eq!(admit_status_bar(&r), StatusAdmit::Malformed);
    }

    // ---- HALCYON-INSTRUMENT 8: the top rail's admission (I-4) --------------

    /// A well-formed rail registration on an undeclared Instrument display:
    /// the console renderer's own case. Every test below moves exactly ONE
    /// field off this base.
    fn rail_base() -> RailReq {
        RailReq {
            rail_registered: false,
            w: 1280,
            h: 34,
            disp_w: 1280,
            disp_h: 800,
            rail_h: 34,
            instrument: true,
            session_declared: false,
            requester_is_session: false,
        }
    }

    #[test]
    fn the_console_may_take_the_rail_while_no_session_is_declared() {
        assert_eq!(admit_rail(&rail_base()), StatusAdmit::Admit);
    }

    #[test]
    fn no_rail_exists_under_legacy() {
        // The legacy carve reserves no top strip: refused as MALFORMED (there
        // is no rect to be exactly), whoever asks -- the renderer included.
        let r = RailReq { instrument: false, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::Malformed);
        // And a zero `rail_h` (the legacy table's value) is the same refusal
        // even if the profile word said otherwise.
        let r = RailReq { rail_h: 0, h: 0, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::Malformed);
    }

    #[test]
    fn the_rail_is_exactly_the_top_strip_and_one_per_display() {
        for w in [1279u32, 1281] {
            assert_eq!(admit_rail(&RailReq { w, ..rail_base() }), StatusAdmit::Malformed, "w={}", w);
        }
        for h in [33u32, 35] {
            assert_eq!(admit_rail(&RailReq { h, ..rail_base() }), StatusAdmit::Malformed, "h={}", h);
        }
        assert_eq!(
            admit_rail(&RailReq { rail_registered: true, ..rail_base() }),
            StatusAdmit::Malformed
        );
        for disp_h in [33u32, 34] {
            assert_eq!(admit_rail(&RailReq { disp_h, ..rail_base() }), StatusAdmit::Malformed, "disp_h={}", disp_h);
        }
        assert_eq!(admit_rail(&RailReq { disp_h: 35, ..rail_base() }), StatusAdmit::Admit);
    }

    #[test]
    fn a_system_renderer_may_not_take_a_declared_sessions_rail() {
        let r = RailReq { session_declared: true, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::NotYours);
        // The declared session takes its own; the principal axis is inert
        // with no session declared.
        let r = RailReq { session_declared: true, requester_is_session: true, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::Admit);
        let r = RailReq { requester_is_session: true, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::Admit);
        // Geometry before ownership, as for the bar: a malformed request
        // from the wrong principal reads Malformed.
        let r = RailReq { session_declared: true, h: 20, ..rail_base() };
        assert_eq!(admit_rail(&r), StatusAdmit::Malformed);
    }

    // ---------------------------------------------------------------------
    // HALCYON-INSTRUMENT 5 (I-2): the Instrument carve, the weights, the
    // minima -- and the legacy carve pinned where it was.
    // ---------------------------------------------------------------------

    fn r(x: u32, y: u32, w: u32, h: u32) -> Rect {
        Rect { x, y, w, h }
    }
    fn inst100() -> theme::Metrics {
        libhalcyon::instrument::INSTRUMENT_BASE.at(100)
    }
    fn weight(l: &Layout, slot: usize) -> u16 {
        l.get(slot).unwrap().weight
    }
    fn parent(l: &Layout, slot: usize) -> usize {
        l.get(slot).unwrap().parent.unwrap()
    }

    /// The reference layout (`fixtures.json`, the 1440 x 900 golden): the
    /// root divides [p1 | [p2 / p3]] at 515:485 and 49:51; p1 a stack of
    /// four with the second open (focused), p2 of three with the first
    /// open, p3 of three with the second open. Built through the same verbs
    /// a session would use, so the weight rules are exercised on the way.
    fn reference() -> (Layout, [usize; 3], [Vec<usize>; 3]) {
        let mut l = Layout::new();
        let p1 = l.root();
        let p2 = l.split(p1, Mode::SplitH).unwrap();
        let p3 = l.split(p2, Mode::SplitV).unwrap();
        let splitv = parent(&l, p2);
        assert!(l.set_weight(p1, 515) && l.set_weight(splitv, 485));
        assert!(l.set_weight(p2, 49) && l.set_weight(p3, 51));
        let t2 = l.split(p1, Mode::Stacked).unwrap();
        let t3 = l.split(t2, Mode::Stacked).unwrap();
        let t4 = l.split(t3, Mode::Stacked).unwrap();
        let u2 = l.split(p2, Mode::Stacked).unwrap();
        let u3 = l.split(u2, Mode::Stacked).unwrap();
        let v2 = l.split(p3, Mode::Stacked).unwrap();
        let v3 = l.split(v2, Mode::Stacked).unwrap();
        assert!(l.focus(p2) && l.focus(v2) && l.focus(t2));
        (l, [p1, p2, p3], [vec![p1, t2, t3, t4], vec![p2, u2, u3], vec![p3, v2, v3]])
    }

    /// Every rect the browser laid out for the reference (the geometry
    /// dump + the PNG, JOURNAL run 46o "I-2"), reproduced: the workspace
    /// root, both dividers, the three frames, every header and both open
    /// bodies -- at 1440 x 900 with the rails carved off (34 + 25).
    #[test]
    fn the_instrument_carve_reproduces_the_reference_layout() {
        let (mut l, [p1, p2, p3], [s1, s2, s3]) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        assert_eq!(l.get(root).unwrap().rect, r(3, 37, 1434, 835), "the root: the workspace padded 3");
        assert_eq!(l.get(root).unwrap().dividers, vec![r(738, 37, 7, 835)], "the root track on columns 738..744");
        // p1: the focused stack of four, the second open.
        let f1 = parent(&l, p1);
        assert_eq!(l.get(f1).unwrap().rect, r(3, 37, 735, 835));
        assert_eq!(l.get(f1).unwrap().dividers, Vec::<Rect>::new());
        let heads: Vec<Rect> = s1.iter().map(|&t| l.get(t).unwrap().tagbar).collect();
        assert_eq!(heads, vec![r(4, 38, 733, 32), r(4, 70, 733, 32), r(4, 807, 733, 32), r(4, 839, 733, 32)]);
        let vis: Vec<bool> = s1.iter().map(|&t| l.get(t).unwrap().visible).collect();
        assert_eq!(vis, vec![false, true, false, false], "one open tile");
        assert_eq!(l.get(s1[1]).unwrap().content, r(4, 102, 733, 704), "the open body: 737 - 32 - 1");
        for &t in [s1[0], s1[2], s1[3]].iter() {
            assert_eq!(l.get(t).unwrap().content, Rect::ZERO, "a collapsed body is ZERO");
            assert_eq!(l.get(t).unwrap().rect, r(3, 37, 735, 835), "a stacked leaf's frame is its stack's");
        }
        // The right column and its track.
        let splitv = parent(&l, parent(&l, p2));
        assert_eq!(l.get(splitv).unwrap().rect, r(745, 37, 692, 835));
        assert_eq!(l.get(splitv).unwrap().dividers, vec![r(745, 443, 692, 7)], "the column's track on rows 443..449");
        // p2: three tiles, the first open.
        let f2 = parent(&l, p2);
        assert_eq!(l.get(f2).unwrap().rect, r(745, 37, 692, 406));
        let heads: Vec<Rect> = s2.iter().map(|&t| l.get(t).unwrap().tagbar).collect();
        assert_eq!(heads, vec![r(746, 38, 690, 32), r(746, 378, 690, 32), r(746, 410, 690, 32)]);
        assert_eq!(l.get(p2).unwrap().content, r(746, 70, 690, 307));
        assert!(l.get(p2).unwrap().visible && !l.get(s2[1]).unwrap().visible);
        // p3: three tiles, the second open.
        let f3 = parent(&l, p3);
        assert_eq!(l.get(f3).unwrap().rect, r(745, 450, 692, 422));
        let heads: Vec<Rect> = s3.iter().map(|&t| l.get(t).unwrap().tagbar).collect();
        assert_eq!(heads, vec![r(746, 451, 690, 32), r(746, 483, 690, 32), r(746, 839, 690, 32)]);
        assert_eq!(l.get(s3[1]).unwrap().content, r(746, 515, 690, 323));
        // Focus: p1's open tile; its stack is the focused pane.
        assert_eq!(l.focused, s1[1]);
        // The dump carries the weights after the rects, nothing else moved.
        let t = l.render_text();
        let starred = t.lines().find_map(|row| row.split_whitespace().next()?.strip_suffix('*')?.parse().ok());
        assert!(starred.is_some() && l.focused_id() == starred, "{t}");
        assert!(t.contains(" w=515\n") && t.contains(" w=485\n") && t.contains(" w=49\n") && t.contains(" w=51\n"), "{t}");
        assert!(t.contains("[4,102,733,704]\n"), "{t}");
        assert!(t.contains("[0,0,0,0] hidden\n"), "{t}");
        // At 200 % in a 2880 x 1800 framebuffer the same tree doubles: the
        // root track at 1476, the frames 2 px, the headers 64.
        l.recompute(r(0, 68, 2880, 1682), 1, libhalcyon::instrument::INSTRUMENT_BASE.at(200), Profile::Instrument);
        assert_eq!(l.get(root).unwrap().rect, r(6, 74, 2868, 1670));
        assert_eq!(l.get(root).unwrap().dividers, vec![r(1476, 74, 14, 1670)]);
        assert_eq!(l.get(s1[1]).unwrap().tagbar, r(8, 140, 1466, 64));
        assert_eq!(l.get(s1[1]).unwrap().content, r(8, 204, 1466, 1408), "1670 - 4 - 3 x 64 - 64 - 2");
    }

    // ---------------------------------------------------------------------
    // HALCYON-INSTRUMENT 9.2 (I-6): the divider tracks as pointer targets,
    // the drag, the double-click, the clamps -- and the fits-check on a
    // mutation judged on a copy.
    // ---------------------------------------------------------------------

    /// A track is hit by the point inside it and names the pair it
    /// separates; a point in a body, a header or the pad hits nothing.
    #[test]
    fn a_track_is_hit_and_names_its_pair() {
        let (mut l, [p1, p2, p3], _) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        let f1 = parent(&l, p1);
        let splitv = parent(&l, parent(&l, p2));
        assert_eq!(l.track_at(738, 400), Some((root, 0)), "the root track's first column");
        assert_eq!(l.track_at(744, 870), Some((root, 0)), "its last column, last row");
        assert_eq!(l.track_at(745, 400), None, "the right column's frame");
        assert_eq!(l.track_at(737, 400), None, "the left stack's frame");
        assert_eq!(l.track_at(1000, 443), Some((splitv, 0)), "the column's track");
        assert_eq!(l.track_at(1000, 450), None, "p3's frame");
        assert_eq!(l.track_at(1, 1), None);
        assert_eq!(l.divide_of(root), vec![f1, splitv]);
        assert_eq!(l.divide_of(splitv), vec![parent(&l, p2), parent(&l, p3)]);
        assert!(l.divide_of(f1).is_empty(), "a stack has no tracks");
        assert!(l.divide_of(p3).is_empty(), "a leaf has no tracks");
    }

    /// The drag (9.2): the root track follows the pointer by the mockup's
    /// ratio -- 100 px right of the track's centre puts the boundary at
    /// 837 (`carve::drag_pair`'s 834 + the origin 3) -- the weights become
    /// the extents (834 : 593), the right column keeps its own division
    /// (49 : 51, its track on the same rows), and a second drag to the same
    /// point changes nothing.
    #[test]
    fn a_drag_moves_the_track_and_the_weights_become_the_extents() {
        let (mut l, [p1, p2, p3], _) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        let f1 = parent(&l, p1);
        let splitv = parent(&l, parent(&l, p2));
        assert_eq!(l.drag_track(root, 0, (841, 400)), DragVerdict::Changed);
        assert_eq!((weight(&l, f1), weight(&l, splitv)), (834, 593));
        assert_eq!((weight(&l, parent(&l, p2)), weight(&l, parent(&l, p3))), (49, 51), "the column's weights untouched");
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        assert_eq!(l.get(root).unwrap().dividers, vec![r(837, 37, 7, 835)], "the track at the pointer less r * t");
        assert_eq!(l.get(f1).unwrap().rect, r(3, 37, 834, 835));
        assert_eq!(l.get(splitv).unwrap().rect, r(844, 37, 593, 835));
        assert_eq!(l.get(splitv).unwrap().dividers, vec![r(844, 443, 593, 7)], "the column's track on its rows");
        assert_eq!(l.drag_track(root, 0, (841, 400)), DragVerdict::Unchanged);
        // A vertical track reads the pointer's y: the column's pair (406,
        // 422 tall, minima 153 each) is held by the band -- 22 % of 828 is
        // 183 -- when the pointer goes to the top.
        assert_eq!(l.drag_track(splitv, 0, (1000, 0)), DragVerdict::Changed);
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        assert_eq!(l.get(splitv).unwrap().dividers, vec![r(844, 220, 593, 7)], "37 + 183");
        assert_eq!(l.get(parent(&l, p2)).unwrap().rect.h, 183);
        assert_eq!(l.get(parent(&l, p3)).unwrap().rect.h, 645);
        assert_eq!(l.get(root).unwrap().dividers, vec![r(837, 37, 7, 835)], "the root untouched by the column's drag");
    }

    /// The clamps (5.2): the band where it is tighter (78 % of the root's
    /// 1427 is 1113, past which the pointer cannot pull), and the overflow
    /// refused -- a 500 px workspace cannot hold two 260 minima, so the
    /// pair is not draggable at all and nothing changes.
    #[test]
    fn a_drag_is_clamped_and_the_overflow_is_refused() {
        let (mut l, [p1, p2, _], _) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        let f1 = parent(&l, p1);
        let splitv = parent(&l, parent(&l, p2));
        assert_eq!(l.drag_track(root, 0, (5000, 400)), DragVerdict::Changed);
        assert_eq!((weight(&l, f1), weight(&l, splitv)), (1113, 314));
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        assert_eq!(l.get(root).unwrap().dividers, vec![r(1116, 37, 7, 835)]);
        assert_eq!(l.get(splitv).unwrap().rect.w, 314, "the column past its minimum still");
        // The overflow: at 500 wide the root's usable 487 is short of 520.
        let (mut l, _, _) = reference();
        l.recompute(r(0, 34, 500, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        let before: Vec<u16> = l.divide_of(root).iter().map(|&c| weight(&l, c)).collect();
        assert_eq!(l.drag_track(root, 0, (300, 400)), DragVerdict::Refused);
        assert_eq!(l.equalise_track(root, 0), DragVerdict::Refused);
        let after: Vec<u16> = l.divide_of(root).iter().map(|&c| weight(&l, c)).collect();
        assert_eq!(before, after, "a refused drag changes no weight");
        // No such track.
        assert_eq!(l.drag_track(root, 5, (300, 400)), DragVerdict::Refused);
        assert_eq!(l.drag_track(l.focused, 0, (300, 400)), DragVerdict::Refused, "a leaf has no track");
    }

    /// Double-click (9.2): the root's pair halves (714 : 713 of 1427), the
    /// track moving from 738 to 717; the column is untouched.
    #[test]
    fn a_double_click_equalises_the_pair() {
        let (mut l, [p1, p2, _], _) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        let f1 = parent(&l, p1);
        let splitv = parent(&l, parent(&l, p2));
        assert_eq!(l.equalise_track(root, 0), DragVerdict::Changed);
        assert_eq!((weight(&l, f1), weight(&l, splitv)), (714, 713));
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        assert_eq!(l.get(root).unwrap().dividers, vec![r(717, 37, 7, 835)]);
        assert_eq!(l.get(splitv).unwrap().dividers, vec![r(724, 443, 713, 7)]);
        assert_eq!(l.equalise_track(root, 0), DragVerdict::Unchanged);
    }

    /// The fits-check on a copy (5.2; r1 A-F1's owed half): turning the
    /// reference root vertical needs 505 rows (185 for the stack of four,
    /// 313 for the column, a track), so in a 400-tall workspace it is
    /// refused and the tree is untouched; in 841 it fits; a tree ALREADY
    /// past its minima stays mutable; a no-op mutation is never refused.
    #[test]
    fn a_mutation_that_would_create_an_overflow_is_judged_on_a_copy() {
        let (mut l, [p1, _, _], _) = reference();
        l.recompute(r(0, 34, 1440, 841), 1, inst100(), Profile::Instrument);
        let root = l.root();
        assert!(l.fits_after(|t| t.set_mode(root, Mode::SplitV)), "505 <= 835");
        l.recompute(r(0, 34, 1440, 400), 1, inst100(), Profile::Instrument);
        let epoch = l.epoch;
        assert!(!l.fits_after(|t| t.set_mode(root, Mode::SplitV)), "505 > 394");
        assert_eq!(l.epoch, epoch, "the copy was mutated, not the tree");
        assert!(matches!(l.get(root).unwrap().kind, Kind::Container { mode: Mode::SplitH, .. }));
        assert!(l.fits_after(|t| t.set_mode(root, Mode::SplitH)), "the same mode: a no-op");
        assert!(l.fits_after(|_| false), "a mutation that fails is not judged");
        assert!(l.fits_after(|t| t.set_mode(p1, Mode::SplitV)), "the left stack as a column: 373 <= 394");
        // Already past the minima (294 < 313): every mutation stays open.
        l.recompute(r(0, 34, 1440, 300), 1, inst100(), Profile::Instrument);
        assert!(l.fits_after(|t| t.set_mode(root, Mode::SplitV)));
        // Legacy has no minima.
        l.recompute(r(0, 0, 1440, 900), 1, theme::builtin().metrics.at(100), Profile::Legacy);
        assert!(l.fits_after(|t| t.set_mode(root, Mode::SplitV)));
    }

    /// F8 (tracked from round 1, fixed here): the minima were judged from
    /// `self.root()` -- the ACTIVE root -- in BOTH directions, so a mutation
    /// in a DORMANT workspace was measured against a tree it does not live
    /// in. `min_size_hyp` never encountered the hypothetical leaf, so the
    /// walk returned the active tree's ordinary minima and the check passed
    /// VACUOUSLY: a dormant split was unbounded.
    ///
    /// SABOTAGE: restore `self.root()` in `split_fits` and the dormant leg
    /// returns true.
    #[test]
    fn a_split_in_a_dormant_workspace_is_still_bounded() {
        let mut l = Layout::new();
        let area = r(0, 34, 600, 300); // root 594 x 235
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        l.recompute(area, 1, inst100(), Profile::Instrument);

        // THE CONTROL, while it is still active: 3 x 260 + 14 = 794 > 594.
        assert!(!l.split_fits(b, Mode::SplitH), "refused while active");

        assert!(l.switch_workspace(2, 0), "workspace 1 goes dormant");
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert!(!l.in_active_root(b), "the premise: b is in the dormant tree");

        // Same tree, same area, same answer -- the walk must start from B's
        // OWN root, not from whichever workspace happens to be on screen.
        assert!(
            !l.split_fits(b, Mode::SplitH),
            "a dormant split is bounded by ITS workspace, not the active one"
        );
    }

    /// F8's other direction: `fits_after` judged the ACTIVE tree only, so a
    /// `mode` verb naming a dormant container (server.rs gates it on
    /// ownership, not on the active root, and `set_mode` has no such guard)
    /// was never refused however far it overflowed.
    ///
    /// SABOTAGE: restore the active-root-only `min_fits` and this returns
    /// true.
    #[test]
    fn a_mode_flip_in_a_dormant_workspace_is_still_judged() {
        let (mut l, [_, _, _], _) = reference();
        l.recompute(r(0, 34, 1440, 400), 1, inst100(), Profile::Instrument);
        let ws1_root = l.root();

        // THE CONTROL, while active: turning it vertical needs 505 > 394.
        assert!(!l.fits_after(|t| t.set_mode(ws1_root, Mode::SplitV)), "505 > 394");

        assert!(l.switch_workspace(2, 0), "workspace 1 goes dormant");
        l.recompute(r(0, 34, 1440, 400), 1, inst100(), Profile::Instrument);
        assert!(!l.in_active_root(ws1_root), "the premise: it is dormant");

        assert!(
            !l.fits_after(|t| t.set_mode(ws1_root, Mode::SplitV)),
            "the overflow it would create is still an overflow when dormant"
        );
    }

    /// THE INVERSE CONTROL, and the reason F8 is not a one-liner. Widening
    /// the check to "every root must fit" would close the hole above and open
    /// a worse one: a DORMANT workspace already past its minima -- a layout
    /// restored onto a smaller display, say -- would freeze the workspace the
    /// user is actually looking at.
    ///
    /// This passes BEFORE the fix as well as after; it is not a regression
    /// witness, it is a guard against over-correcting. Its sabotage is the
    /// WRONG fix: make `fits_after` require every root to fit and it fails.
    #[test]
    fn a_dormant_overflow_does_not_freeze_the_active_workspace() {
        let (mut l, [_, _, _], _) = reference();
        // 294 rows against the reference's 313: workspace 1 is already past
        // its minima and, per 5.2, stays mutable rather than being frozen.
        l.recompute(r(0, 34, 1440, 300), 1, inst100(), Profile::Instrument);
        let ws1_root = l.root();
        assert!(
            l.fits_after(|t| t.set_mode(ws1_root, Mode::SplitV)),
            "the premise: already past its minima, so still mutable"
        );

        assert!(l.switch_workspace(2, 0), "and now it is dormant AND overflowing");
        let b_root = l.root();
        let _ = l.split(b_root, Mode::SplitH).expect("a container to act on");
        l.recompute(r(0, 34, 1440, 300), 1, inst100(), Profile::Instrument);
        let c = l.root();
        assert!(matches!(l.get(c).unwrap().kind, Kind::Container { .. }));

        assert!(
            l.fits_after(|t| t.set_mode(c, Mode::SplitV)),
            "the ACTIVE workspace stays mutable -- a dormant overflow is not \
             the active tree's problem"
        );
    }

    /// The children of `slot`'s parent, and the one the parent is open on.
    fn siblings(l: &Layout, slot: usize) -> (Vec<usize>, usize) {
        match &l.get(l.get(slot).unwrap().parent.unwrap()).unwrap().kind {
            Kind::Container { children, active, .. } => (children.clone(), children[*active]),
            Kind::Leaf { .. } => panic!("a leaf has no children"),
        }
    }

    /// A tool's surface, or a split of a tool's, that takes no focus: whichever way the tree grows, the keys go on
    /// to the tile that had them, its container stays open on it, and nothing changes when the tool's part goes.
    #[test]
    fn a_quiet_surface_and_a_quiet_split_leave_the_keys_where_they_are() {
        for (mode, profile, what) in [(Mode::SplitH, Profile::Legacy, "a row"), (Mode::Stacked, Profile::Instrument, "a stack")] {
            let mut l = Layout::new();
            l.recompute(r(0, 0, 1440, 900), 1, inst100(), profile);
            let shell = l.host_for(1, 7, 7).expect("the shell's tile");
            let beside = l.split(shell, mode).expect("a tile beside it");
            assert_eq!(l.host_into(2, beside), Some(beside));
            assert_eq!((l.focused, siblings(&l, shell).1), (beside, beside), "a split takes the focus");
            assert!(l.focus(shell));

            // Beside the focused tile, in its container and before the tile that was open or not.
            let ph = l.host_with(3, 8, 8, false).expect("the tool's tile");
            assert_eq!((l.focused, l.focused_surface()), (shell, Some(1)), "{what}: the shell keeps the keys");
            assert_eq!(siblings(&l, shell).1, shell, "{what}: and is the one its container is open on");
            assert_eq!(l.leaf_surface(ph), Some(3));

            // The skeleton: a split of the other kind nests, one of the same kind joins, before the open child too.
            let grown = l.split_for(ph, Mode::SplitV, false).expect("a leaf below it");
            let more = l.split_for(grown, Mode::SplitH, false).expect("a leaf beside that");
            assert!(l.get(more).is_some());
            assert_eq!((l.focused, siblings(&l, shell).1), (shell, shell), "{what}");
            l.close(ph);
            assert_eq!((l.focused, siblings(&l, shell).1), (shell, shell), "{what}: the tool's tile went");
        }
    }

    #[test]
    fn a_quiet_split_before_the_open_child_leaves_it_open() {
        let mut l = Layout::new();
        l.recompute(r(0, 0, 1440, 900), 1, inst100(), Profile::Legacy);
        let first = l.host_for(1, 7, 7).expect("a tile");
        let open = l.host_for(2, 7, 7).expect("a second, which has the focus");
        let new = l.split_for(first, Mode::SplitH, false).expect("a leaf between them");
        assert_eq!(siblings(&l, open), (vec![first, new, open], open));
        assert_eq!(l.focused, open);

        // The focused tile itself, in a container of its own now: it is the open one there.
        let under = l.split_for(open, Mode::SplitV, false).expect("a leaf below it");
        assert_eq!(siblings(&l, open), (vec![open, under], open));
        assert_eq!(l.focused, open);

        // On a workspace that is not shown nobody gets the focus, and a split that takes it opens the new leaf.
        assert!(l.switch_workspace(2, 7));
        let far = l.split(first, Mode::SplitV).expect("a leaf over there");
        assert_eq!(siblings(&l, first), (vec![first, far], far));
        assert!(l.focused != far);
    }

    #[test]
    fn a_quiet_surface_takes_an_empty_leaf_that_has_the_focus() {
        let mut l = Layout::new();
        let root = l.root();
        assert_eq!(l.host_with(1, 7, 7, false), Some(root));
        assert_eq!((l.focused, l.leaf_surface(root)), (root, Some(1)));
    }

    /// The chrome bind's judgement (9.1; r1 A-F6): a session may decorate
    /// its own tile or its own empty leaf, never another principal's tile,
    /// and an empty leaf another principal split is not its to placard.
    #[test]
    fn a_chrome_bind_is_admitted_only_over_its_owners_pane() {
        assert!(chrome_bind_admitted(1001, Some(1001), 0));
        assert!(!chrome_bind_admitted(1001, Some(1002), 1001), "another principal's tile, whatever the leaf's record");
        assert!(chrome_bind_admitted(1001, None, 1001));
        assert!(!chrome_bind_admitted(1001, None, 0), "the environment's empty leaf");
        assert!(!chrome_bind_admitted(1001, None, 1002));
    }

    /// One tile on a display is still a stack of one inside a frame under
    /// two rails (5.6): frame, header, body -- never the legacy borderless
    /// leaf. A zoom is the explicit exception and fills the workspace.
    #[test]
    fn a_lone_tile_is_framed_and_a_zoom_fills_the_workspace() {
        let mut l = Layout::new();
        let a = l.root();
        // A TILE: hosted (an empty lone leaf is the 14.6 placard, tested
        // beside this one).
        assert_eq!(l.host_into(1, a), Some(a));
        l.recompute(r(0, 34, 1280, 661), 1, inst100(), Profile::Instrument);
        let p = l.get(a).unwrap();
        assert!(p.visible);
        assert_eq!(p.rect, r(3, 37, 1274, 655));
        assert_eq!(p.tagbar, r(4, 38, 1272, 32));
        assert_eq!(p.content, r(4, 70, 1272, 621));
        assert!(p.dividers.is_empty());
        assert!(l.zoom_toggle(a));
        l.recompute(r(0, 34, 1280, 661), 1, inst100(), Profile::Instrument);
        let p = l.get(a).unwrap();
        assert_eq!((p.rect, p.content, p.tagbar), (r(0, 34, 1280, 661), r(0, 34, 1280, 661), Rect::ZERO));
        // A workspace too small for anything: nothing published leaves it,
        // nothing panics.
        l.unzoom();
        l.recompute(r(0, 34, 5, 5), 1, inst100(), Profile::Instrument);
        let p = l.get(a).unwrap();
        assert!(p.rect.is_empty() && p.content.is_empty() && p.tagbar.is_empty());
        l.recompute(Rect::ZERO, 1, inst100(), Profile::Instrument);
        assert!(l.get(a).unwrap().rect.is_empty());
    }

    /// The legacy carve is what it was before the profile existed: the
    /// same numbers the compose gate and ls-halcyon measure -- a single
    /// leaf borderless and bar-free, two leaves each with the 4 px ring
    /// (gap 1 + bevel 2 + hairline 1) and the 20 px tag bar, at 1.0 and
    /// 2.0; no dividers, no weights in the dump.
    #[test]
    fn the_legacy_carve_is_pinned() {
        let m = theme::builtin().metrics;
        let mut l = Layout::new();
        let a = l.root();
        l.recompute(r(0, 0, 1280, 780), 1, m.at(100), Profile::Legacy);
        let p = l.get(a).unwrap();
        assert_eq!((p.rect, p.content, p.tagbar), (r(0, 0, 1280, 780), r(0, 0, 1280, 780), Rect::ZERO));
        let b = l.split(a, Mode::SplitH).unwrap();
        l.recompute(r(0, 0, 1280, 780), 1, m.at(100), Profile::Legacy);
        let pa = l.get(a).unwrap();
        let pb = l.get(b).unwrap();
        assert_eq!((pa.rect, pa.tagbar, pa.content), (r(0, 0, 640, 780), r(4, 4, 632, 20), r(4, 24, 632, 752)));
        assert_eq!((pb.rect, pb.tagbar, pb.content), (r(640, 0, 640, 780), r(644, 4, 632, 20), r(644, 24, 632, 752)));
        assert!(l.get(l.root()).unwrap().dividers.is_empty());
        assert!(!l.render_text().contains(" w="), "{}", l.render_text());
        // 2.0: ring 1 + 4 + 2 = 7, the bar 40.
        l.recompute(r(0, 0, 2560, 1560), 1, m.at(200), Profile::Legacy);
        let pa = l.get(a).unwrap();
        assert_eq!((pa.rect, pa.tagbar, pa.content), (r(0, 0, 1280, 1560), r(7, 7, 1266, 40), r(7, 47, 1266, 1506)));
        // A weight set under legacy changes no legacy rect (the division
        // is equal) but travels to the dump for a later Instrument carve.
        assert!(l.set_weight(a, 3));
        l.recompute(r(0, 0, 1280, 780), 1, m.at(100), Profile::Legacy);
        assert_eq!(l.get(a).unwrap().rect, r(0, 0, 640, 780));
        assert!(l.render_text().contains(" w=3\n"));
        assert_eq!(l.min_size(), (0, 0), "no minima under legacy");
        assert!(l.split_fits(a, Mode::SplitH) && l.split_fits(b, Mode::SplitV));
    }

    /// docs/BOARD-CARD-LOSS.md: with the disks there the workspace is what it
    /// was before there was a strip; without them the strip and the area
    /// share those rows, the strip on top, and neither leaves the display.
    #[test]
    fn the_strip_of_the_lost_disks_takes_its_rows_from_the_workspace_alone() {
        for (dw, dh) in [(1280, 800), (1280, 720), (2560, 1600), (640, 60), (640, 59), (320, 40), (320, 12), (0, 0)] {
            for (rail, status) in [(34, 25), (68, 50), (0, 0)] {
                for bar in [0, 20.min(dh)] {
                    let before = [(Profile::Legacy, r(0, 0, dw, dh - bar)),
                        (Profile::Instrument, r(0, rail.min(dh), dw, dh.saturating_sub(rail).saturating_sub(status)))];
                    for (profile, was) in before {
                        let there = workspace(profile, dw, dh, dh - bar, rail, status, 0);
                        assert_eq!(there, (was, r(0, was.y, dw, 0)), "{dw}x{dh}");
                        for high in [20u32, 40, 5000] {
                            let (area, strip) = workspace(profile, dw, dh, dh - bar, rail, status, high);
                            assert_eq!(strip, r(0, was.y, dw, high.min(was.h)), "{dw}x{dh}, {high}");
                            assert_eq!(area, r(0, was.y + strip.h, dw, was.h - strip.h), "{dw}x{dh}, {high}");
                        }
                    }
                }
            }
        }
    }

    /// The display goes to one surface only where that hides nothing, and off
    /// only where there is nothing to show; the strip is something to show.
    #[test]
    fn a_display_is_composed_wherever_something_would_be_hidden() {
        for shown in 0..4 {
            for leaves in shown..5 {
                for bits in 0..8 {
                    let (over, strip, fills) = (bits & 1 != 0, bits & 2 != 0, bits & 4 != 0);
                    let want = if over || leaves > 1 {
                        Show::Composed
                    } else if shown == 0 {
                        if strip { Show::Composed } else { Show::Nothing }
                    } else if fills {
                        Show::Alone
                    } else {
                        Show::Composed
                    };
                    assert_eq!(show(shown, leaves, over, strip, fills), want, "{shown} of {leaves}, over {over}, strip {strip}, fills {fills}");
                }
            }
        }
        // What `fills` is asked of: with the strip up no area is the display.
        for (dw, dh) in [(1280, 800), (2560, 1600), (320, 200)] {
            for profile in [Profile::Legacy, Profile::Instrument] {
                assert_ne!(workspace(profile, dw, dh, dh, 0, 0, 20).0, r(0, 0, dw, dh));
                assert_eq!(workspace(profile, dw, dh, dh, 0, 0, 0).0, r(0, 0, dw, dh));
            }
        }
    }

    /// Whatever a carve makes, it makes the same `down` rows lower when its
    /// area begins there, and nothing of it lies over the area: no pane, no
    /// header, no track, and no place where the pointer finds a surface.
    #[test]
    fn a_carve_that_begins_lower_is_the_same_carve_moved_down() {
        type Made = (Vec<(usize, bool, Rect, Rect, Rect, Rect, Vec<Rect>)>, Vec<(usize, Rect)>);
        fn made(l: &Layout) -> Made {
            let panes = l.live_ids().into_iter().map(|(s, _)| {
                let p = l.get(s).unwrap();
                (s, p.visible, p.rect, p.content, p.tagbar, p.separator, p.dividers.clone())
            }).collect();
            (panes, l.visible_strips().into_iter().map(|(s, area, ..)| (s, area)).collect())
        }
        // A rect that is there. An empty one stands for "none" and has no place.
        let drop = |x: Rect, by: u32| if x.is_empty() { x } else { Rect { y: x.y + by, ..x } };
        for profile in [Profile::Legacy, Profile::Instrument] {
            for shape in 0..5 {
                let mut l = Layout::new();
                let a = l.root();
                if shape > 0 {
                    let b = l.split(a, Mode::SplitH).unwrap();
                    let c = l.split(b, if shape == 3 { Mode::Tabbed } else { Mode::Stacked }).unwrap();
                    let d = l.split(a, Mode::SplitV).unwrap();
                    assert!([(7, d), (8, c), (9, b)].iter().all(|&(n, at)| l.host_into(n, at).is_some()));
                    if shape == 2 { assert!(l.zoom_toggle(d)); }
                    if shape == 4 { assert!(l.zoom_toggle(c)); }
                }
                assert!(l.host_into(6, a).is_some());
                let m = if profile == Profile::Legacy { theme::builtin().metrics.at(100) } else { inst100() };
                l.recompute(r(0, 0, 1280, 700), 1, m, profile);
                let high = made(&l);
                for down in [20, 54] {
                    l.recompute(r(0, down, 1280, 700), 1, m, profile);
                    let low = made(&l);
                    let moved = (high.0.iter().map(|(s, v, a, b, c, d, e)| {
                        (*s, *v, drop(*a, down), drop(*b, down), drop(*c, down), drop(*d, down), e.iter().map(|x| drop(*x, down)).collect())
                    }).collect(), high.1.iter().map(|(s, x)| (*s, drop(*x, down))).collect());
                    assert_eq!(low, moved, "{profile:?}, shape {shape}, {down} rows");
                    assert!(low.0.iter().any(|p| p.1 && p.3.y >= down && !p.3.is_empty()), "nothing is shown: shape {shape}");
                    for x in (0..1280).step_by(16) {
                        for y in 0..down { assert!(l.surface_at(x, y).is_none(), "a surface at {x},{y}"); }
                    }
                }
            }
        }
    }

    /// The weight rules (5.2): a newcomer to a container takes the mean of
    /// its siblings; a nesting split's container takes the leaf's weight
    /// and the two inside halve; a dissolved container's survivor takes the
    /// container's; a root has no division; 0 is refused.
    #[test]
    fn weights_follow_the_split_and_dissolve_rules() {
        let mut l = Layout::new();
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        assert_eq!((weight(&l, a), weight(&l, b)), (1, 1));
        assert!(l.set_weight(a, 3) && l.set_weight(b, 5));
        let c = l.split(b, Mode::SplitH).unwrap();
        assert_eq!(weight(&l, c), 4, "the mean of 3 and 5");
        let d = l.split(c, Mode::SplitV).unwrap();
        let cont = parent(&l, c);
        assert_eq!((weight(&l, cont), weight(&l, c), weight(&l, d)), (4, 1, 1));
        let _ = l.close(d);
        assert_eq!(weight(&l, c), 4, "the survivor takes the container's share");
        assert_eq!(parent(&l, c), l.root());
        assert!(!l.set_weight(l.root(), 7), "a root has no division");
        assert!(!l.set_weight(a, 0));
        let e = l.epoch;
        assert!(l.set_weight(a, 3) && l.epoch == e, "the same value moves no epoch");
        assert!(l.set_weight(a, 65535) && l.epoch == e + 1);
        // The mean rounds half up and never reads 0: siblings 1 and 2 -> 2.
        let mut l = Layout::new();
        let a = l.root();
        let b = l.split(a, Mode::SplitV).unwrap();
        assert!(l.set_weight(b, 2));
        let c = l.split(b, Mode::SplitV).unwrap();
        assert_eq!(weight(&l, c), 2);
    }

    /// A session's row, as the device builds it: the console renderer's
    /// leaf first (backgrounded beside a session, so out of the division),
    /// then two tiles whose weights a drag and a double-click have made
    /// their pixel extents. Returns (layout, area, console, row, s, t).
    fn session_row() -> (Layout, Rect, usize, usize, usize, usize) {
        let area = r(0, 34, 1280, 741);
        let mut l = Layout::new();
        let console = l.root();
        let s = l.split(console, Mode::SplitH).unwrap();
        let t = l.split(s, Mode::SplitH).unwrap();
        let row = parent(&l, s);
        assert_eq!(parent(&l, t), row, "premise: one row of three");
        l.apply_backgrounded(&[console]);
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert_eq!(l.divide_of(row), vec![s, t], "premise: the console leaf is out of the division");
        assert_eq!(l.drag_track(row, 0, (400, 300)), DragVerdict::Changed);
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert_eq!(l.equalise_track(row, 0), DragVerdict::Changed);
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert!(weight(&l, s) > 100 && weight(&l, t) > 100, "premise: the weights are extents");
        assert_eq!(weight(&l, console), DEFAULT_WEIGHT, "premise: the console leaf keeps the default");
        (l, area, console, row, s, t)
    }

    /// 5.2's equal share is a share of the DIVISION. On the device the
    /// console leaf's weight of 1 entered the mean beside two extents of
    /// ~634, and the new pane took 313 px against 471 and 470.
    #[test]
    fn a_newcomer_is_not_shortchanged_by_a_backgrounded_sibling() {
        let (mut l, area, _, row, s, t) = session_row();
        let want = ((weight(&l, s) as u32 + weight(&l, t) as u32 + 1) / 2) as u16;
        let n = l.split(t, Mode::SplitH).unwrap();
        assert_eq!(parent(&l, n), row, "the split flattens into the row");
        assert_eq!(weight(&l, n), want, "the mean of the divided siblings");
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let w: Vec<u32> = [s, t, n].iter().map(|&c| l.get(c).unwrap().rect.w).collect();
        assert!(w.iter().max().unwrap() - w.iter().min().unwrap() <= 1, "three equal panes: {:?}", w);
    }

    /// The other newcomer: a tile pulled out of a nested split joins the
    /// row with the same equal share.
    #[test]
    fn a_tile_moved_into_a_row_is_not_shortchanged_by_a_backgrounded_sibling() {
        let (mut l, area, _, row, s, t) = session_row();
        let u = l.split(t, Mode::SplitV).unwrap();
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert!(l.move_dir(u, Dir::Right));
        assert_eq!(parent(&l, u), row, "premise: the tile joined the row");
        let want = ((weight(&l, s) as u32 + weight(&l, t) as u32 + 1) / 2) as u16;
        assert_eq!(weight(&l, u), want, "the mean of the divided siblings");
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let w: Vec<u32> = [s, t, u].iter().map(|&c| l.get(c).unwrap().rect.w).collect();
        assert!(w.iter().max().unwrap() - w.iter().min().unwrap() <= 1, "three equal panes: {:?}", w);
    }

    /// A move trades places with the nearest tile the user can see. On the
    /// device a move left from the row's first tile traded places with the
    /// hidden console leaf: the tree changed and the screen did not.
    #[test]
    fn a_move_never_trades_places_with_a_backgrounded_sibling() {
        let kids = |l: &Layout, c: usize| match &l.get(c).unwrap().kind {
            Kind::Container { children, .. } => children.clone(),
            _ => Vec::new(),
        };
        let (mut l, _, console, row, s, t) = session_row();
        assert_eq!(kids(&l, row), vec![console, s, t], "premise: the console leaf first");
        let e = l.epoch;
        assert!(!l.move_dir(s, Dir::Left), "the first visible tile is at the edge");
        assert_eq!((kids(&l, row), l.epoch), (vec![console, s, t], e), "and nothing changed");
        assert!(l.move_dir(t, Dir::Left));
        assert_eq!(kids(&l, row), vec![console, t, s], "the visible neighbour");
        // A backgrounded leaf between two tiles is stepped over.
        let mut l = Layout::new();
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        let c = l.split(b, Mode::SplitH).unwrap();
        let row = parent(&l, a);
        l.apply_backgrounded(&[b]);
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        assert!(l.move_dir(a, Dir::Right));
        assert_eq!(kids(&l, row), vec![c, b, a], "the tiles trade places across it");
        assert!(l.move_dir(a, Dir::Left));
        assert_eq!(kids(&l, row), vec![a, b, c], "and back");
        assert!(!l.move_dir(a, Dir::Left), "the edge");
    }

    /// The positive control for the rule's other arm: a container whose every
    /// child is backgrounded divides among all of them, so the mean is over
    /// all of them. A dormant workspace is such a tree, and a `split` verb
    /// reaches it.
    #[test]
    fn an_all_backgrounded_container_still_shares_by_the_mean() {
        let mut l = Layout::new();
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        assert!(l.set_weight(a, 3) && l.set_weight(b, 5));
        assert!(l.switch_workspace(2, 0));
        l.apply_backgrounded(&[]);
        assert!(l.is_bg_subtree(a) && l.is_bg_subtree(b), "premise: the dormant panes are stamped");
        let c = l.split(b, Mode::SplitH).unwrap();
        assert_eq!(weight(&l, c), 4, "the mean of 3 and 5 over the all-backgrounded row");
    }

    /// A move steps over a backgrounded CONTAINER as over a leaf.
    #[test]
    fn a_move_steps_over_a_backgrounded_container_too() {
        let kids = |l: &Layout, c: usize| match &l.get(c).unwrap().kind {
            Kind::Container { children, .. } => children.clone(),
            _ => Vec::new(),
        };
        let mut l = Layout::new();
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        let c = l.split(b, Mode::SplitH).unwrap();
        let d = l.split(b, Mode::SplitV).unwrap();
        let row = parent(&l, a);
        let mid = parent(&l, b);
        assert_eq!(parent(&l, d), mid);
        assert_eq!(kids(&l, row), vec![a, mid, c], "premise: a container in the middle");
        l.apply_backgrounded(&[b, d]);
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        assert!(l.is_bg_subtree(mid) && !l.is_bg_leaf(mid), "premise: an all-backgrounded container");
        assert!(l.move_dir(a, Dir::Right));
        assert_eq!(kids(&l, row), vec![c, mid, a], "a trades places with c across the container");
    }

    /// r1 A-F1: a split past the minima through the tree's OWN api (the
    /// chord path, before its fits-check) lays every child at its minimum
    /// from the origin and the clip takes the overflow to ZERO; such a tile
    /// is DORMANT -- not visible, nothing composes there -- so its owner
    /// cannot lose keys into a tile with no pixels.
    #[test]
    fn a_tile_carved_to_zero_is_dormant() {
        let mut l = Layout::new();
        let area = r(0, 34, 1280, 741); // 1280x800 between the rails: 1274 usable
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let mut f = l.root();
        let mut refused_at = None;
        for i in 0..6 {
            if refused_at.is_none() && !l.split_fits(f, Mode::SplitH) {
                refused_at = Some(i);
            }
            f = l.split(f, Mode::SplitH).unwrap();
            l.recompute(area, 1, inst100(), Profile::Instrument);
        }
        assert_eq!(refused_at, Some(3), "5 x 260 + 4 x 7 = 1328 > 1274: the 4th split is the first refused");
        let newest = l.get(f).unwrap();
        assert!(newest.rect.is_empty(), "the 7th tile is carved to ZERO");
        assert!(!newest.visible && newest.content.is_empty(), "and dormant");
        // Every visible leaf keeps pixels, and at least the four that fit.
        let with_pixels = l
            .live_ids()
            .iter()
            .filter(|&&(slot, _)| l.is_leaf(slot) && l.get(slot).unwrap().visible)
            .inspect(|&&(slot, _)| assert!(!l.get(slot).unwrap().rect.is_empty()))
            .count();
        assert!(with_pixels >= 4 && with_pixels < 7, "{}", with_pixels);
    }

    /// r2 C-F1: dormancy is judged on the carved BODY, not the frame rect.
    /// A lone hosted leaf whose rect is 34 rows tall (2 px of frame + the
    /// 32 px header) has no body and is dormant; one row taller it lives.
    /// An empty leaf's placard is dormant at the frame's own bound.
    #[test]
    fn a_tile_with_a_frame_but_no_body_is_dormant() {
        // The band measured at 1280 wide: workspace heights 7..=40 leave a
        // rect of 1..=34 rows with a ZERO body; 41 is the first with one.
        for (h, dormant) in [(7u32, true), (40, true), (41, false)] {
            let mut l = Layout::new();
            let area = r(0, 34, 1280, h);
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let slot = l.host(1).expect("the root hosts surface 1");
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let p = l.get(slot).unwrap();
            assert!(!p.rect.is_empty(), "h={}: the frame rect is never empty here", h);
            assert_eq!(p.visible, !dormant, "h={}: visible", h);
            assert_eq!(p.content.is_empty(), dormant, "h={}: the body", h);
        }
        // The placard's bound is the frame alone: a rect of 2 rows has no
        // interior; 3 rows has one.
        for (h, dormant) in [(8u32, true), (9, false)] {
            let mut l = Layout::new();
            let area = r(0, 34, 1280, h);
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let p = l.get(l.root()).unwrap();
            assert_eq!(p.visible, !dormant, "placard h={}: visible", h);
        }
    }

    /// The minima (5.2): a split that cannot keep every pane at 260 wide,
    /// every stack at its header budget plus a 54 px body, is refused
    /// before the tree changes; a host that cannot split stacks instead.
    #[test]
    fn a_split_past_the_minima_is_refused_untouched_and_a_host_stacks_instead() {
        let mut l = Layout::new();
        let area = r(0, 34, 600, 300); // root 594 x 235
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let a = l.root();
        assert_eq!(l.min_size(), (260, 88));
        assert!(l.split_fits(a, Mode::SplitH), "2 x 260 + 7 = 527 <= 594");
        let b = l.split(a, Mode::SplitH).unwrap();
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert_eq!(l.min_size(), (527, 88));
        assert!(!l.split_fits(b, Mode::SplitH), "3 x 260 + 14 = 794 > 594");
        assert!(l.split_fits(b, Mode::SplitV), "b's column: 2 x 88 + 7 = 183 <= 235");
        assert!(l.split_fits(b, Mode::Stacked), "2 + 64 + 1 + 54 = 121 <= 235");
        assert!(l.split_fits(b, Mode::Tabbed));
        // The compositor's own placement: b is focused and empty, so a
        // host lands in it; the next host must split b -- by aspect that is
        // a horizontal split, which does not fit, so the tile joins a stack.
        assert_eq!(l.host(1), Some(b));
        let c = l.host(2).unwrap();
        let stack = parent(&l, c);
        assert!(matches!(l.get(stack).unwrap().kind, Kind::Container { mode: Mode::Stacked, .. }));
        assert_eq!(parent(&l, b), stack);
        l.recompute(area, 1, inst100(), Profile::Instrument);
        assert_eq!(l.min_size(), (527, 121));
        // A stack of two in 235 rows: the open tile is c (the newcomer).
        assert!(l.get(c).unwrap().visible && !l.get(b).unwrap().visible);
        assert_eq!(l.get(b).unwrap().tagbar.h, 32);
        // A workspace that fits nothing: every host past the first is refused.
        let mut l = Layout::new();
        l.recompute(r(0, 34, 300, 150), 1, inst100(), Profile::Instrument);
        let a = l.root();
        assert!(!l.split_fits(a, Mode::SplitH) && !l.split_fits(a, Mode::SplitV));
        assert!(l.split_fits(a, Mode::Stacked), "2 + 64 + 1 + 54 = 121 <= 144");
        assert_eq!(l.host(1), Some(a));
        assert!(l.host(2).is_some(), "the second tile stacks");
        l.recompute(r(0, 34, 300, 150), 1, inst100(), Profile::Instrument);
        let (e, n) = (l.epoch, l.live_ids().len());
        assert_eq!(l.host(3), None, "a third tile would need 2 + 96 + 1 + 54 = 153 > 144: refused");
        assert_eq!((l.epoch, l.live_ids().len()), (e, n), "and the tree is untouched");
    }
    // ---- HALCYON-INSTRUMENT 6.1 (2026-09-16): a stack's members are TILES ---

    fn kids(l: &Layout, slot: usize) -> alloc::vec::Vec<usize> {
        match l.get(slot).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.clone(),
            _ => alloc::vec::Vec::new(),
        }
    }

    /// Section 6.2 invariant 9, as a walk over every live pane.
    fn stack_members_are_leaves(l: &Layout) -> bool {
        l.live_ids().iter().all(|&(slot, _)| match l.get(slot).map(|p| &p.kind) {
            Some(Kind::Container {
                mode: Mode::Stacked | Mode::Tabbed,
                children,
                ..
            }) => children.iter().all(|&c| l.is_leaf(c)),
            _ => true,
        })
    }

    /// [a | (b / c)] with the right column stacked, every leaf hosted and b
    /// focused -- the shape the operator ran tyr-quake from.
    fn stacked_right(profile: Profile) -> (Layout, usize, usize, usize) {
        let area = r(0, 34, 1440, 832);
        let mut l = Layout::new();
        l.recompute(area, 1, inst100(), profile);
        let a = l.root();
        let b = l.split(a, Mode::SplitH).unwrap();
        let c = l.split(b, Mode::SplitV).unwrap();
        assert!(l.set_mode(b, Mode::Stacked));
        assert_eq!(l.host_into(1, a), Some(a));
        assert_eq!(l.host_into(2, b), Some(b));
        assert_eq!(l.host_into(3, c), Some(c));
        assert!(l.focus(b));
        l.recompute(area, 1, inst100(), profile);
        (l, a, b, c)
    }

    /// The kit's split acts on the PANE: Super+H / Super+V on a stacked tile
    /// put the new pane beside the WHOLE stack, flattening into the stack's
    /// parent when the modes agree and nesting the stack otherwise.
    #[test]
    fn a_split_on_a_stacked_tile_splits_the_whole_stack() {
        let (mut l, a, b, c) = stacked_right(Profile::Instrument);
        let stack = parent(&l, b);
        let root = l.root();
        assert_eq!(parent(&l, stack), root);
        let d = l.split(b, Mode::SplitH).unwrap();
        assert_eq!(parent(&l, d), root, "beside the stack, in the root's own row");
        assert_eq!(kids(&l, root), vec![a, stack, d], "right after the stack");
        assert_eq!(kids(&l, stack), vec![b, c], "the stack itself is untouched");
        assert_eq!(l.focused, d, "the new pane takes focus");
        let e = l.split(c, Mode::SplitV).unwrap();
        let col = parent(&l, e);
        assert!(matches!(l.get(col).unwrap().kind, Kind::Container { mode: Mode::SplitV, .. }));
        assert_eq!(kids(&l, col), vec![stack, e], "the whole stack above, the new pane below");
        assert_eq!(parent(&l, col), root);
        assert_eq!(kids(&l, stack), vec![b, c]);
        assert!(stack_members_are_leaves(&l));
        // A stack that IS the root splits into a new root.
        let mut l = Layout::new();
        l.recompute(r(0, 34, 1440, 832), 1, inst100(), Profile::Instrument);
        let a = l.root();
        let b = l.split(a, Mode::Stacked).unwrap();
        let stack = l.root();
        let c = l.split(b, Mode::SplitH).unwrap();
        let top = l.root();
        assert_ne!(top, stack, "a new root");
        assert_eq!(kids(&l, top), vec![stack, c]);
        assert_eq!(kids(&l, stack), vec![a, b]);
        assert!(stack_members_are_leaves(&l));
    }

    /// A window opened from a stacked tile JOINS the stack (c065ec06): the
    /// host lands in the same stack, right after the focused tile, and open.
    /// Legacy keeps its i3 aspect split -- which is exactly the nest the
    /// operator saw, so the control is also the defect.
    #[test]
    fn a_window_from_a_stacked_tile_joins_the_stack() {
        let (mut l, _, b, c) = stacked_right(Profile::Instrument);
        let stack = parent(&l, b);
        let d = l.host(4).expect("the join fits");
        assert_eq!(parent(&l, d), stack);
        assert_eq!(kids(&l, stack), vec![b, d, c]);
        assert_eq!(l.leaf_surface(d), Some(4));
        assert_eq!(l.focused, d);
        assert!(stack_members_are_leaves(&l));
        let (mut g, _, b, _) = stacked_right(Profile::Legacy);
        let stack = parent(&g, b);
        let d = g.host(4).unwrap();
        assert_ne!(parent(&g, d), stack, "legacy nests beside the tile");
        assert!(!stack_members_are_leaves(&g), "and the walk sees the container member");
    }

    /// The one path left to the shape once splits and windows no longer nest
    /// (operator-answered 2026-09-16): stacking a parent that holds a split.
    /// From the welcome layout with its right pane split, Super+S on the LEFT
    /// tile is refused; on a right-hand tile it stacks the right side.
    #[test]
    fn stacking_a_group_that_holds_a_split_is_refused() {
        let area = r(0, 34, 1440, 832);
        let mut l = Layout::new();
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let left = l.root();
        let r1 = l.split(left, Mode::SplitH).unwrap();
        let r2 = l.split(r1, Mode::SplitV).unwrap();
        let root = l.root();
        let e = l.epoch;
        for m in [Mode::Stacked, Mode::Tabbed] {
            assert!(l.stacking_refused(left, m), "{}", m.name());
            assert!(!l.set_mode(left, m), "{}", m.name());
        }
        assert_eq!(l.epoch, e, "refused: nothing moved");
        assert!(matches!(l.get(root).unwrap().kind, Kind::Container { mode: Mode::SplitH, .. }));
        assert!(!l.stacking_refused(left, Mode::SplitV), "a split mode is not a stacking");
        assert!(!l.stacking_refused(r1, Mode::Stacked), "r1's parent holds only tiles");
        assert!(l.set_mode(r1, Mode::Stacked));
        assert_eq!(parent(&l, r1), parent(&l, r2));
        assert!(matches!(l.get(parent(&l, r1)).unwrap().kind, Kind::Container { mode: Mode::Stacked, .. }));
        // Legacy keeps the i3 tree: not refused there.
        let mut g = Layout::new();
        g.recompute(area, 1, inst100(), Profile::Legacy);
        let left = g.root();
        let r1 = g.split(left, Mode::SplitH).unwrap();
        let _ = g.split(r1, Mode::SplitV).unwrap();
        assert!(!g.stacking_refused(left, Mode::Stacked));
        assert!(g.set_mode(left, Mode::Stacked));
    }

    /// Super+N: a tile of a stack gets a newcomer in its own stack's mode, a
    /// lone tile (or a split's) a fresh stack of two.
    #[test]
    fn a_new_tile_joins_its_stack_or_makes_one() {
        let (mut l, a, b, c) = stacked_right(Profile::Instrument);
        assert!(l.new_tile_mode(a) == Mode::Stacked, "a tile of a split");
        assert!(l.new_tile_mode(b) == Mode::Stacked, "a tile of a stack");
        let stack = parent(&l, b);
        let d = l.split(c, l.new_tile_mode(c)).unwrap();
        assert_eq!(kids(&l, stack), vec![b, c, d], "joined, after the focused tile");
        let e = l.split(a, l.new_tile_mode(a)).unwrap();
        let fresh = parent(&l, e);
        assert_eq!(kids(&l, fresh), vec![a, e], "a stack of two where the lone tile stood");
        assert!(matches!(l.get(fresh).unwrap().kind, Kind::Container { mode: Mode::Stacked, .. }));
        assert!(l.set_mode(e, Mode::Tabbed));
        assert!(l.new_tile_mode(e) == Mode::Tabbed, "a tabbed parent joins with ITS mode");
        assert!(stack_members_are_leaves(&l));
    }

    /// Why a restore grows a stack by joining it (vote M111): at 1280x800 a
    /// stack takes tiles whose row the minima refuse.
    #[test]
    fn a_stack_takes_tiles_whose_row_does_not_fit() {
        let area = r(0, 36, 1280, 740);
        let grown = |mode: Mode| {
            let mut l = Layout::new();
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let mut at = l.root();
            for n in 1..6 {
                if !l.split_fits(at, mode) { return n; }
                at = l.split(at, mode).unwrap();
                l.recompute(area, 1, inst100(), Profile::Instrument);
            }
            6
        };
        assert_eq!(grown(Mode::SplitH), 4, "a fifth column passes the width");
        assert_eq!(grown(Mode::Stacked), 6);
        assert_eq!(grown(Mode::Tabbed), 6);
        for (arg, mode) in [("h", Mode::SplitH), ("v", Mode::SplitV), ("stacked", Mode::Stacked), ("tabbed", Mode::Tabbed)] {
            assert!(Mode::of_split_arg(arg) == Some(mode));
        }
        for no in ["", "splith", "Stacked", "h v"] { assert!(Mode::of_split_arg(no).is_none(), "{}", no); }
    }

    /// Section 6.2 invariant 9, ATTEMPTED: every way the tree grows at a
    /// stacked tile, each on a fresh tree, and the walk after each. The
    /// growth itself is asserted too -- a mutation that did nothing would
    /// satisfy the walk trivially.
    #[test]
    fn no_mutation_builds_a_container_inside_a_stack() {
        type Attempt = fn(&mut Layout, usize, usize) -> bool;
        let attempts: [(&str, Attempt, bool); 8] = [
            ("split h", |l, _, b| l.split(b, Mode::SplitH).is_some(), true),
            ("split v", |l, _, b| l.split(b, Mode::SplitV).is_some(), true),
            ("split stacked", |l, _, b| l.split(b, Mode::Stacked).is_some(), true),
            ("split tabbed", |l, _, b| l.split(b, Mode::Tabbed).is_some(), false),
            ("host", |l, _, _| l.host(9).is_some(), true),
            ("new tile", |l, _, b| {
                let m = l.new_tile_mode(b);
                l.split(b, m).is_some()
            }, true),
            ("move", |l, _, b| l.move_dir(b, Dir::Left), true),
            ("stack the root", |l, a, _| l.set_mode(a, Mode::Stacked), false),
        ];
        for (what, go, grows) in attempts {
            let (mut l, a, b, _) = stacked_right(Profile::Instrument);
            let e = l.epoch;
            assert_eq!(go(&mut l, a, b), grows, "{}", what);
            assert_eq!(l.epoch != e, grows, "{}: the tree changed iff the attempt succeeded", what);
            assert!(stack_members_are_leaves(&l), "{}: a container inside a stack", what);
        }
        // The control, one variable away: the same split under legacy DOES
        // nest, so the walk can fail and the profile rule is what prevents it.
        let (mut g, _, b, _) = stacked_right(Profile::Legacy);
        assert!(g.split(b, Mode::SplitH).is_some());
        assert!(!stack_members_are_leaves(&g));
    }

    /// The minima are judged on the node the split actually splits. A root
    /// stack of three is 2 + 3 x 32 + 1 + 54 = 153 tall; Super+V on a tile of
    /// it nests [stack / new] at 153 + 7 + 88 = 248 -- not the leaf-level
    /// nest the check would otherwise judge (2 + 96 + 1 + (88 + 7 + 88) =
    /// 282). And [a / stack(b, c)] split V at a stacked tile flattens a
    /// THIRD row beside the stack, whose own 121 counts -- not a tile's 88:
    /// 88 + 121 + 88 + 2 x 7 = 311 tall (a tile's minimum there would say
    /// 278). Width cannot pin that base: a stack is as narrow as a tile.
    #[test]
    fn a_split_on_a_stack_is_judged_on_the_stack() {
        for (h, fits) in [(248u32, true), (247, false)] {
            let area = r(0, 34, 600, h + 6);
            let mut l = Layout::new();
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let b = l.root();
            let c = l.split(b, Mode::Stacked).unwrap();
            let _ = l.split(c, Mode::Stacked).unwrap();
            l.recompute(area, 1, inst100(), Profile::Instrument);
            assert_eq!(l.min_size().1, 153, "h={}", h);
            assert_eq!(l.split_fits(c, Mode::SplitV), fits, "h={}", h);
        }
        for (h, fits) in [(311u32, true), (310, false)] {
            let area = r(0, 34, 600, h + 6);
            let mut l = Layout::new();
            l.recompute(area, 1, inst100(), Profile::Instrument);
            let a = l.root();
            let b = l.split(a, Mode::SplitV).unwrap();
            let _ = l.split(b, Mode::Stacked).unwrap();
            l.recompute(area, 1, inst100(), Profile::Instrument);
            assert_eq!(l.min_size().1, 88 + 7 + 121, "h={}", h);
            assert_eq!(l.split_fits(b, Mode::SplitV), fits, "h={}", h);
        }
    }

    /// HALCYON-INSTRUMENT 14.6 + 6.4 (I-3): a lone EMPTY leaf is the N = 0
    /// pane -- no header row, its `tagbar` the whole interior (the placard's
    /// surface) and its body ZERO; hosted, it is a stack of one again. The
    /// 1 px separator after an open body exists only when a header follows
    /// (the golden's row 806 / 377: `separator`; the last tile's bottom row
    /// is the frame's).
    #[test]
    fn an_empty_lone_leaf_is_the_placard_and_the_separator_follows_an_open_body() {
        let mut l = Layout::new();
        let root = l.root();
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        let p = l.get(root).unwrap();
        assert!(p.visible && l.is_empty_leaf(root));
        assert_eq!(p.rect, r(3, 37, 1274, 735), "the frame");
        assert_eq!(p.tagbar, r(4, 38, 1272, 733), "the placard fills the interior");
        assert_eq!(p.content, Rect::ZERO, "no body: no tile exists");
        assert_eq!(p.separator, Rect::ZERO);
        // Hosted: the header returns.
        assert_eq!(l.host(7), Some(root));
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        let p = l.get(root).unwrap();
        assert_eq!(p.tagbar, r(4, 38, 1272, 32));
        assert_eq!(p.content, r(4, 70, 1272, 701));
        assert_eq!(p.separator, Rect::ZERO, "a lone open tile is last: no separator");
        // A stack of two with the FIRST open: the separator row sits after
        // the body, before the second header; the collapsed second has none.
        let b = l.split(root, Mode::Stacked).unwrap();
        assert_eq!(l.host(8), Some(b));
        assert!(l.focus(root));
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        let (pa, pb) = (l.get(root).unwrap(), l.get(b).unwrap());
        assert_eq!(pa.tagbar, r(4, 38, 1272, 32));
        assert_eq!(pa.content, r(4, 70, 1272, 668), "body: 733 - 32 - 32 - 1");
        assert_eq!(pa.separator, r(4, 738, 1272, 1), "the row after the open body");
        assert_eq!(pb.tagbar, r(4, 739, 1272, 32), "the second header follows the separator");
        assert_eq!(l.content_of(7), Some(pa.content), "where a held pointer is mapped to");
        assert_eq!(l.content_of(8), None, "a collapsed tile shows nowhere");
        assert_eq!(l.content_of(9), None, "nor does a surface no pane hosts");
        assert_eq!(pb.separator, Rect::ZERO);
        assert!(!pb.visible && pb.content.is_empty());
        // The SECOND open: last in the stack, no separator anywhere.
        assert!(l.focus(b));
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        let (pa, pb) = (l.get(root).unwrap(), l.get(b).unwrap());
        assert_eq!(pa.separator, Rect::ZERO);
        assert_eq!(pb.separator, Rect::ZERO);
        assert_eq!(pb.tagbar, r(4, 70, 1272, 32));
        assert_eq!(pb.content, r(4, 102, 1272, 669), "body: 733 - 64, no separator row");
        // An EMPTY leaf inside a stack of two keeps a header row (no placard).
        let c = l.split(b, Mode::Stacked).unwrap();
        l.recompute(r(0, 34, 1280, 741), 1, inst100(), Profile::Instrument);
        let pc = l.get(c).unwrap();
        assert!(l.is_empty_leaf(c) && pc.visible);
        assert_eq!(pc.tagbar, r(4, 102, 1272, 32), "a header, not a placard");
        assert_eq!(pc.content, r(4, 134, 1272, 637));
        // The legacy carve is untouched by both rules.
        l.recompute(r(0, 0, 1280, 780), 1, theme::builtin().metrics.at(100), Profile::Legacy);
        for slot in [root, b, c] {
            assert_eq!(l.get(slot).unwrap().separator, Rect::ZERO);
        }
    }

    /// 14.6 under Tabbed: the Tab arm renders the open member alone, and an
    /// EMPTY open tab of several is still an empty leaf among several -- a
    /// header row and a body, never the placard. halcyond judges the placard
    /// on the shown count, so the placard's geometry here had it paint a
    /// header across the whole pane.
    ///
    /// SABOTAGE: drop `members == 1` and the tab's tagbar is the interior.
    #[test]
    fn an_empty_tab_among_several_keeps_a_header_row() {
        let area = r(0, 34, 1280, 741);
        let mut l = Layout::new();
        let root = l.root();
        assert_eq!(l.host(7), Some(root));
        let b = l.split(root, Mode::Tabbed).unwrap();
        assert!(l.focus(b), "the empty tab is the open one");
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let pb = l.get(b).unwrap();
        assert!(l.is_empty_leaf(b) && pb.visible);
        assert_eq!(pb.tagbar, r(4, 38, 1272, 32), "a header, not a placard");
        assert_eq!(pb.content, r(4, 70, 1272, 701));
        // One variable away: with the other tab backgrounded, the container
        // shows one member, and its empty tab IS the placard.
        l.apply_backgrounded(&[root]);
        l.recompute(area, 1, inst100(), Profile::Instrument);
        let pb = l.get(b).unwrap();
        assert_eq!(pb.tagbar, r(4, 38, 1272, 733), "the placard fills the interior");
        assert_eq!(pb.content, Rect::ZERO);
    }

    /// HALCYON-INSTRUMENT 6.5, the successor rule, and the defect the rule
    /// exposed: closing a tile BEFORE the open one must not move the open
    /// tile (the index shifts with it); closing the open one opens the
    /// tile now at its index; closing the open LAST one opens the previous.
    #[test]
    fn closing_a_stacked_tile_keeps_or_hands_on_the_open_one_by_the_successor_rule() {
        let stack = |l: &mut Layout| -> Vec<usize> {
            let a = l.root();
            let b = l.split(a, Mode::Stacked).unwrap();
            let c = l.split(b, Mode::Stacked).unwrap();
            let d = l.split(c, Mode::Stacked).unwrap();
            for (i, s) in [a, b, c, d].iter().enumerate() {
                assert_eq!(l.host_into(10 + i, *s), Some(*s));
            }
            vec![a, b, c, d]
        };
        let active_of = |l: &Layout, s: usize| -> usize {
            match &l.get(parent(l, s)).unwrap().kind {
                Kind::Container { children, active, .. } => children[*active],
                _ => unreachable!(),
            }
        };
        // [A, B, C*, D]: close A -> C stays open (the index followed it).
        let mut l = Layout::new();
        let t = stack(&mut l);
        assert!(l.focus(t[2]));
        l.close(t[0]);
        assert_eq!(active_of(&l, t[2]), t[2], "the open tile survived a close before it");
        assert_eq!(l.focused, t[2]);
        // [A, B*, C, D]: close B (the open one) -> C, the tile now at its index.
        let mut l = Layout::new();
        let t = stack(&mut l);
        assert!(l.focus(t[1]));
        l.close(t[1]);
        assert_eq!(active_of(&l, t[2]), t[2]);
        assert_eq!(l.focused, t[2], "focus follows the successor");
        // [A, B, C, D*]: close D (open, last) -> C, the previous one.
        let mut l = Layout::new();
        let t = stack(&mut l);
        assert!(l.focus(t[3]));
        l.close(t[3]);
        assert_eq!(active_of(&l, t[2]), t[2]);
        assert_eq!(l.focused, t[2]);
        // [A*, B, C, D]: close D (after the open one) -> A stays.
        let mut l = Layout::new();
        let t = stack(&mut l);
        assert!(l.focus(t[0]));
        l.close(t[3]);
        assert_eq!(active_of(&l, t[0]), t[0]);
        assert_eq!(l.focused, t[0]);
    }

    #[test]
    fn layout_text_distinguishes_background_from_hidden() {
        let mut l = Layout::new();
        let root = l.root();
        l.get_mut(root).unwrap().backgrounded = true;
        let text = l.render_text();
        assert!(text.contains(" backgrounded"));
        l.get_mut(root).unwrap().backgrounded = false;
        l.get_mut(root).unwrap().visible = false;
        let text = l.render_text();
        assert!(text.contains(" hidden"));
        assert!(!text.contains(" backgrounded"));
    }

    // ---- HALCYON-WORKSPACES 4 (W-1): the live roots ----

    fn ws_disp() -> Rect {
        Rect {
            x: 0,
            y: 0,
            w: 1280,
            h: 800,
        }
    }

    fn ws_lay(l: &mut Layout) {
        l.apply_backgrounded(&[]);
        l.recompute(ws_disp(), 1, theme::builtin().metrics, Profile::Legacy);
    }

    #[test]
    fn a_switch_creates_any_free_number_and_focus_is_per_workspace() {
        let mut l = Layout::new();
        let a_root = l.root();
        assert_eq!(l.workspace_count(), 1);
        assert_eq!(l.active_number(), 1);

        // S4: a SKIPPED number is CREATED, not refused -- the INVERSE of the
        // assertion this replaces. The old "only the next free number" rule
        // kept a dense vector hole-free, a property of the representation,
        // and it was attributed to i3, which creates workspace 5 on Super+5
        // whether or not 2, 3 and 4 exist.
        assert!(l.switch_workspace(3, 0), "a skipped number is CREATED (i3)");
        assert_eq!(l.workspace_count(), 2);
        assert_eq!(l.active_number(), 3);
        assert_eq!(l.workspace_numbers(), alloc::vec![1u8, 3], "the set is SPARSE");
        assert_ne!(l.root(), a_root, "the new workspace has its own root");
        assert!(!l.in_active_root(a_root), "the old root is not in this tree");

        assert!(!l.switch_workspace(MAX_WORKSPACES as u8 + 1, 0), "past the bound");
        assert!(!l.switch_workspace(0, 0), "zero is not a workspace");
        assert!(!l.switch_workspace(3, 0), "already active");

        let b_focus = l.focused;
        assert!(l.switch_workspace(1, 0));
        assert_eq!(l.focused, a_root, "workspace 1's focus came back");
        assert!(l.switch_workspace(3, 0));
        assert_eq!(l.focused, b_focus, "and workspace 3's did too");
    }

    /// `ensure_workspace` INSERTS by number to keep the set sorted, and an
    /// insert at or below `active` shifts the active index -- which must move
    /// with it, or the seat silently changes workspace under the user.
    ///
    /// Creating a LOWER number while a higher one is active is the only way
    /// to reach that line, and every other workspace test creates in
    /// ascending order, so without this one it is unexercised: a sabotage
    /// there would not fire and the coverage would be shape, not bound.
    ///
    /// SABOTAGE: drop `if at <= self.active { self.active += 1; }` and the
    /// active number becomes 2 -- the seat moved on its own.
    #[test]
    fn creating_a_lower_number_keeps_the_seat_where_it_was() {
        let mut l = Layout::new();
        assert!(l.switch_workspace(4, 0), "to 4, skipping 2 and 3");
        let four_root = l.root();
        assert_eq!(l.active_number(), 4);
        let _ = l.host_for(7, 0, 0).expect("a tile to move");

        // Creating 2 sorts it BELOW the active workspace 4, shifting 4's
        // index from 1 to 2.
        assert!(
            l.move_focused_to_workspace(2, 0, false),
            "create 2 below the active 4"
        );
        assert_eq!(
            l.workspace_numbers(),
            alloc::vec![1u8, 2, 4],
            "inserted in order, not appended"
        );
        assert_eq!(l.active_number(), 4, "and the seat stayed on 4");

        // The moved leaf WAS workspace 4's root, and `detach_leaf` no-ops on a
        // parentless pane -- so that branch mints a FRESH empty root to leave
        // behind rather than leaving one slot rooted in two workspaces.
        // Asserting the root was UNCHANGED would contradict that design (it is
        // what this test first claimed, and the failure was the premise, not
        // the code). What must hold: 4 keeps a root of its own, now empty, and
        // the tile is found in 2.
        assert_ne!(l.root(), four_root, "workspace 4 got a fresh root");
        assert!(
            l.leaf_surface(l.root()).is_none(),
            "and it is an empty placeholder"
        );
        assert!(l.switch_workspace(2, 0));
        assert_eq!(
            l.leaf_surface(l.root()),
            Some(7),
            "the tile landed in workspace 2"
        );
    }

    /// S4 (operator-ratified 2026-09-15): a workspace's NUMBER is its
    /// identity, so a vanish must not renumber the survivors. Identity was
    /// the vector index, and dropping an empty MIDDLE workspace shifted every
    /// higher one down -- the user's tiles stayed alive but Super+4 stopped
    /// reaching them and made a fresh empty workspace instead.
    ///
    /// SABOTAGE: have `ensure_workspace` push instead of inserting by number
    /// (or drop `Workspace.number` and index again) and the survivor comes
    /// back as 2 rather than 4.
    #[test]
    fn a_vanish_does_not_renumber_the_survivors() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "workspace 2, left empty");
        assert!(l.switch_workspace(4, 0), "workspace 4");
        let four = l.host_for(8, 0, 0).expect("workspace 4's tile");
        assert_eq!(l.workspace_numbers(), alloc::vec![1u8, 2, 4]);

        assert!(l.switch_workspace(1, 0), "back to 1, so 2 is inactive AND empty");
        assert_eq!(l.reap_empty_workspaces(), 1, "the empty middle one goes");
        assert_eq!(
            l.workspace_numbers(),
            alloc::vec![1u8, 4],
            "and 4 is STILL 4 -- a vanish never renumbers the survivors"
        );
        assert_eq!(l.active_number(), 1, "the seat did not move");
        assert!(l.switch_workspace(4, 0), "Super+4 still reaches the same work");
        assert_eq!(l.leaf_surface(four), Some(8), "with its tile intact");
    }

    #[test]
    fn an_inactive_workspace_is_dormant_and_carves_to_nothing() {
        let mut l = Layout::new();
        let a_root = l.root();
        let _ = l.host_for(7, 0, 0);
        assert!(l.switch_workspace(2, 0));
        let _ = l.host_for(8, 0, 0);
        ws_lay(&mut l);
        let a = l.get(a_root).expect("the other root outlives the switch");
        assert!(a.backgrounded, "an inactive root is stamped dormant");
        assert!(!a.visible, "and the carve leaves it invisible");
        assert!(a.rect.is_empty(), "with no pixels");
        let b = l.get(l.root()).unwrap();
        assert!(!b.backgrounded, "the active root is not dormant");
        assert!(b.visible);
    }

    #[test]
    fn closing_the_active_root_leaves_every_other_workspace_alive() {
        // The defect this exists for: `close_inner`'s root arm used to free
        // the WHOLE POOL -- "the subtree was the whole tree" was true with
        // one root and annihilates every other workspace with nine.
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0);
        assert!(l.switch_workspace(2, 0));
        let _ = l.host_for(8, 0, 0);
        let b_root = l.root();
        assert!(l.switch_workspace(1, 0));
        let a_root = l.root();
        l.close(a_root);
        assert!(l.get(b_root).is_some(), "the other root SURVIVES the close");
        assert_eq!(l.workspace_count(), 2);
        assert!(l.switch_workspace(2, 0));
        assert_eq!(l.root(), b_root);
        assert_eq!(l.leaf_surface(b_root), Some(8), "and still hosts its tile");
    }

    #[test]
    fn an_empty_inactive_workspace_vanishes_and_the_active_one_never_does() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0);
        assert!(l.switch_workspace(2, 0)); // empty AND active
        assert_eq!(l.reap_empty_workspaces(), 0, "the active one never goes");
        assert_eq!(l.workspace_count(), 2);
        assert!(l.switch_workspace(1, 0)); // now the empty one is inactive
        assert_eq!(l.reap_empty_workspaces(), 1, "i3: the empty one goes");
        assert_eq!(l.workspace_count(), 1);
        assert_eq!(l.active_number(), 1);
    }

    /// F1 (the W-2b architecture review, verified): `dissolve_if_single`
    /// re-seated `workspaces[active].root` UNCONDITIONALLY, so dissolving an
    /// INACTIVE workspace's root moved the ACTIVE workspace onto a pane in
    /// another tree and then freed the slot the inactive one still named --
    /// both corrupted, from one `close` in a workspace nobody was looking at.
    /// Reachable because `slot_of_id` is global.
    ///
    /// SABOTAGE: restore the active-based `set_root(only)` and the first
    /// assertion fails. No existing workspace test could catch this -- every
    /// one of them closes the ACTIVE root.
    #[test]
    fn a_dissolve_in_an_inactive_workspace_leaves_the_active_root_alone() {
        let mut l = Layout::new();
        let one = l.host_for(7, 0, 0).expect("workspace 1, first tile");
        let two = l.host_for(8, 0, 0).expect("workspace 1, second tile");
        assert_ne!(one, two, "the premise: workspace 1's root is a container");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let ws2_root = l.root();
        // Close a tile INSIDE the dormant workspace. Its root then has one
        // child left and dissolves -- the moment the old code re-seated the
        // wrong workspace.
        let _ = l.close(one);
        assert_eq!(
            l.root(),
            ws2_root,
            "the ACTIVE workspace's root must not move when another workspace dissolves"
        );
        assert!(l.in_active_root(ws2_root));
        assert!(l.switch_workspace(1, 0), "back to workspace 1");
        assert!(
            l.get(l.root()).is_some(),
            "workspace 1's root is a live slot, not the freed container"
        );
        assert_eq!(
            l.leaf_surface(l.root()),
            Some(8),
            "and it is the tile that survived the close"
        );
    }

    /// F2 (the same review, verified): the cross-workspace zoom guard was
    /// added to `recompute_instrument` ONLY, while `recompute_legacy` -- the
    /// profile that SHIPS -- had none, and the W-1a commit body and audit row
    /// both claimed "the zoom" was guarded.
    ///
    /// NOTE THE ORDER: a switch CLEARS `zoomed_id` (the test above pins
    /// that), so this state is reachable only by zooming a foreign slot
    /// AFTER the switch. Zoom-then-switch would pass with the guard deleted,
    /// which is the check that cannot fail.
    ///
    /// SABOTAGE: drop `&& self.in_active_root(z)` from `recompute_legacy` and
    /// the dormant pane is painted at the full display rect over the active
    /// tree.
    /// ROUND 1 F2, the SETTER half. The test below used to construct its
    /// state with `zoom_toggle(dormant)` and assert only on the carve -- so
    /// it passed while the reaching defect was live, which is exactly how the
    /// round found it. The setter now refuses, and this pins that.
    ///
    /// SABOTAGE: drop `|| !self.in_active_root(slot)` from `zoom_toggle` and
    /// the first assertion fails.
    #[test]
    fn a_zoom_targeting_another_workspace_is_refused_at_the_setter() {
        let mut l = Layout::new();
        let dormant = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        assert!(
            !l.zoom_toggle(dormant),
            "a pane in another workspace is not zoomable"
        );
        assert!(l.zoom_id().is_none(), "and nothing was recorded");
    }

    /// F2 (the W-2b architecture review, verified): the cross-workspace zoom
    /// guard was added to `recompute_instrument` ONLY, while
    /// `recompute_legacy` -- the profile that SHIPS -- had none, and the W-1a
    /// commit body and audit row both claimed "the zoom" was guarded.
    ///
    /// The public path can no longer reach this state (the setter refuses,
    /// and a switch clears `zoomed_id`), so the field is set DIRECTLY here.
    /// That is deliberate: the carve guard is defence in depth for a state
    /// the tree should never hold, and a guard worth keeping is worth
    /// testing even once its reachability is closed.
    ///
    /// SABOTAGE: drop `&& self.in_active_root(z)` from `recompute_legacy` and
    /// the dormant pane is painted at the full display rect over the active
    /// tree.
    #[test]
    fn the_legacy_carve_refuses_a_zoom_that_lives_in_another_workspace() {
        let mut l = Layout::new();
        let dormant = l.host_for(7, 0, 0).expect("workspace 1's tile");
        let dormant_id = l.id_of(dormant).expect("its id");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        l.zoomed_id = Some(dormant_id); // unreachable via the verbs; see above
        ws_lay(&mut l); // Profile::Legacy -- the shipped one
        let z = l.get(dormant).expect("the dormant leaf outlives the switch");
        assert!(!z.visible, "a dormant workspace's zoom must not be painted");
        assert!(z.rect.is_empty(), "and must claim no pixels");
        assert!(
            l.get(l.root()).unwrap().visible,
            "while the active workspace carves normally"
        );
    }

    /// ROUND 1 F1 [P0]. `close_inner`'s root arm tested `slot == self.root()`
    /// -- the ACTIVE root -- so an INACTIVE workspace's root fell through to
    /// the parentless early return, freeing nothing and unhosting nothing,
    /// while `collect_surfaces` had ALREADY handed the caller every surface
    /// in it. The leaf went on naming a surface slot the caller then freed,
    /// and surface slots are reused first-free.
    ///
    /// SABOTAGE: restore `if slot == self.root()` and the leaf keeps hosting
    /// surface 8 after the close.
    #[test]
    fn closing_an_inactive_workspace_root_really_collapses_it() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let ws2_root = l.root();
        let _ = l.host_for(8, 0, 0).expect("workspace 2's tile");
        assert_eq!(l.leaf_surface(ws2_root), Some(8));
        assert!(l.switch_workspace(1, 0), "back to workspace 1");

        let unhosted = l.close(ws2_root);
        assert_eq!(unhosted, alloc::vec![8], "the surface is reported unhosted");
        assert!(l.get(ws2_root).is_some(), "the root itself never leaves");
        assert_eq!(
            l.leaf_surface(ws2_root),
            None,
            "and it must NOT still name the surface it just released"
        );
        // The I-32 half: a workspace stuck hosting a dead index could never
        // be reaped, leaking the workspace and its pane slots for the session.
        assert_eq!(
            l.reap_empty_workspaces(),
            1,
            "an emptied inactive workspace can now vanish"
        );
    }

    /// ROUND 1 F2, the FOCUS half. `slot_of_id` is global by design, so every
    /// focus-moving verb could name a pane in a dormant workspace; keys then
    /// routed to an invisible tile.
    ///
    /// SABOTAGE: drop the `in_active_root` guard at the head of `focus` and
    /// the focus moves into workspace 1.
    #[test]
    fn focus_refuses_a_pane_in_another_workspace() {
        let mut l = Layout::new();
        let dormant = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let here = l.focused;
        assert!(!l.focus(dormant), "a dormant pane is not focusable");
        assert_eq!(l.focused, here, "and focus did not move");
        assert!(l.in_active_root(l.focused));
    }

    /// ROUND 1 F2, the SPLIT half -- and the one with teeth: `host_for`
    /// places the next surface at `self.focused`, so a split that dragged
    /// focus into a dormant workspace hosted the NEXT CLIENT there, where it
    /// was never seen.
    ///
    /// SABOTAGE: drop `split`'s `in_active_root` tests and
    /// the new surface lands in workspace 1.
    #[test]
    fn a_split_in_a_dormant_workspace_does_not_capture_focus() {
        let mut l = Layout::new();
        let dormant = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let here = l.focused;
        // The NEST branch: `dormant` is workspace 1's parentless root.
        let made = l.split(dormant, Mode::SplitH).expect("the tree still splits");
        assert!(!l.in_active_root(made), "the new leaf is in workspace 1");
        assert_eq!(l.focused, here, "but focus stayed in workspace 2");

        // The FLATTEN branch, which is a DIFFERENT assignment in the same
        // function: `made` now has a same-mode parent, so this one inserts a
        // sibling instead of nesting. Guarding only the nest branch would
        // leave this path live, and no test above would have said so.
        let flat = l.split(made, Mode::SplitH).expect("a same-mode sibling");
        assert!(!l.in_active_root(flat), "still workspace 1");
        assert_eq!(l.focused, here, "and focus STILL stayed in workspace 2");

        let landed = l.host_for(9, 0, 0).expect("the next client");
        assert!(
            l.in_active_root(landed),
            "so the next surface is hosted where the user is looking"
        );
    }

    /// ROUND 1 F4. `move_focused_to_workspace` ran `detach_leaf` BEFORE its
    /// last allocation, so on an exhausted pane table the container alloc
    /// failed AFTER the detach and the function returned false with the leaf
    /// PARENTLESS: in no tree, still hosting its surface, invisible,
    /// un-reapable, and still addressable by id through the global `pane/`
    /// readdir. `move_dir` already had this ordering right ("pane table
    /// full: untouched"); this path had inverted it.
    ///
    /// The parent must keep >= 2 children after the detach, or the dissolve
    /// frees a slot, the old code's alloc SUCCEEDS, and this passes for the
    /// wrong reason. Same-mode splits FLATTEN, so repeated SplitH builds one
    /// wide container rather than a binary chain.
    ///
    /// SABOTAGE: restore the detach-then-alloc order and the leaf is orphaned.
    #[test]
    fn a_move_refused_by_a_full_pane_table_leaves_the_leaf_attached() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let _ = l
            .host_for(8, 0, 0)
            .expect("workspace 2's tile -- so its root is NOT a placeholder");
        assert!(l.switch_workspace(1, 0), "back to workspace 1");

        let mut last = l.focused;
        while let Some(made) = l.split(l.focused, Mode::SplitH) {
            last = made;
        }
        assert_eq!(l.focused, last, "focus followed the last split");
        // The move refuses an EMPTY tile outright -- `!is_leaf ||
        // leaf_surface().is_none()` is its first line -- so without a surface
        // here the refusal would come from THAT guard and the test would pass
        // having never reached the allocation it exists to constrain. The
        // sabotage caught exactly this: asserting the shape is not exercising
        // the bound.
        let _ = l.host_for(9, 0, 0).expect("host into the focused empty leaf");
        assert_eq!(l.leaf_surface(last), Some(9), "the tile is occupied");
        let parent = l
            .get(last)
            .and_then(|p| p.parent)
            .expect("the filled tree gave it a parent");
        let kids = match l.get(parent).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.len(),
            _ => 0,
        };
        assert!(
            kids >= 3,
            "the premise: a detach here must dissolve nothing (children={})",
            kids
        );

        assert!(
            !l.move_focused_to_workspace(2, 0, false),
            "an exhausted pane table refuses the move"
        );
        assert_eq!(
            l.get(last).and_then(|p| p.parent),
            Some(parent),
            "and a refused move must leave the leaf IN the tree"
        );
        assert!(l.in_active_root(last), "exactly where it was");
    }

    /// ROUND 1 F3. `Workspace.focused` stored a SLOT, and `alloc` hands out
    /// the first FREE slot -- so a pane created in another workspace could
    /// land on the remembered slot and sail through the `is_leaf` restore
    /// guard as a genuinely live leaf. Ids are never reused, so storing the
    /// id makes a dead remembered focus resolve to nothing, which is exactly
    /// the fallback wanted.
    ///
    /// SABOTAGE: store `self.focused` (the slot) in `switch_workspace` and
    /// restore with `is_leaf(want)` -- focus comes back on a workspace-1 leaf.
    #[test]
    fn a_reused_slot_cannot_resurrect_a_remembered_focus() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let ws2_root = l.root();
        let t2 = l.split(ws2_root, Mode::SplitH).expect("a second tile here");
        assert!(l.focus(t2));
        let remembered = l.focused;
        assert!(l.switch_workspace(1, 0), "to workspace 1 -- t2's slot is saved");

        // t2 dies while we are away, and workspace 1 then allocates enough
        // panes to reuse its slot.
        let _ = l.close(t2);
        assert!(l.get(remembered).is_none(), "the slot really is free");
        let mut reused = false;
        for _ in 0..4 {
            if let Some(made) = l.split(l.focused, Mode::SplitH) {
                if made == remembered {
                    reused = true;
                }
            }
        }
        assert!(reused, "the premise: workspace 1 took the freed slot");

        assert!(l.switch_workspace(2, 0), "back to workspace 2");
        assert!(
            l.in_active_root(l.focused),
            "focus must not be resurrected onto another workspace's pane"
        );
    }

    /// ROUND 1 S5 (my own self-audit, not the agent's). The vanish rule
    /// tested only for HOSTED surfaces, so a workspace holding nothing but a
    /// RESERVED empty leaf -- the skeleton a layout-restore tool builds,
    /// stamped with its `creator_conn` by H-4d precisely so the session's own
    /// compositor cannot fill it mid-build -- read as empty and was destroyed
    /// at the next reconcile. The vanish rule was deleting the very thing
    /// that reservation exists to protect.
    ///
    /// SABOTAGE: drop `&& !self.subtree_reserved(r)` and the first assertion
    /// fails -- the half-built workspace vanishes under its builder.
    #[test]
    fn a_workspace_holding_a_reserved_skeleton_does_not_vanish() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let skeleton = l.root();
        l.set_creator(skeleton, 42, 7); // a restore tool is building here
        assert!(l.switch_workspace(1, 0), "back to workspace 1");

        assert_eq!(
            l.reap_empty_workspaces(),
            0,
            "a reserved skeleton is not an empty workspace"
        );
        assert_eq!(l.workspace_count(), 2);

        // The builder goes: the reservation lifts and the ordinary rule
        // applies again.
        l.release_creator(42);
        assert_eq!(
            l.reap_empty_workspaces(),
            1,
            "and once nothing is reserved, the empty workspace vanishes"
        );
    }

    /// S4: the header carries the ascending LIST of live numbers and the
    /// ACTIVE number -- identities, not positions.
    ///
    /// The sparse case is the load-bearing one: with workspaces 1 and 3 a
    /// COUNT would render "2", so asserting "1,3" is the only form a count
    /// cannot satisfy. Asserting the dense case alone would pass under either
    /// design, which is a check that cannot fail.
    #[test]
    fn the_layout_header_carries_the_list_and_the_active_number() {
        let mut l = Layout::new();
        let first = l.render_text();
        let head = first.lines().next().unwrap();
        assert!(head.contains("workspaces 1 active 1"), "{}", head);

        assert!(l.switch_workspace(3, 0), "skip 2 -- the set goes sparse");
        let second = l.render_text();
        let head = second.lines().next().unwrap();
        assert!(head.contains("workspaces 1,3 active 3"), "{}", head);
    }

    #[test]
    fn a_zoom_does_not_survive_a_workspace_switch() {
        let mut l = Layout::new();
        let a_root = l.root();
        let _ = l.host_for(7, 0, 0);
        assert!(l.zoom_toggle(a_root));
        assert!(l.zoom_id().is_some());
        assert!(l.switch_workspace(2, 0));
        assert!(l.zoom_id().is_none(), "the zoom belonged to the tree it was made in");
        ws_lay(&mut l);
        assert!(!l.get(a_root).unwrap().visible, "the other tree stays dark");
        assert!(l.get(l.root()).unwrap().visible, "this one carves normally");
    }

    #[test]
    fn a_moved_tile_keeps_its_surface_and_leaves_no_aliased_root() {
        let mut l = Layout::new();
        let a_root = l.root();
        let _ = l.host_for(7, 0, 0);
        assert!(l.switch_workspace(2, 0));
        assert!(l.switch_workspace(1, 0));
        // The focused leaf IS this workspace's root: `detach_leaf` no-ops on
        // a parentless pane, so without the re-seat this slot would end up
        // rooted in BOTH workspaces.
        assert_eq!(l.focused, a_root);
        assert!(l.move_focused_to_workspace(2, 0, false));
        assert_ne!(l.root(), a_root, "the workspace it left was re-seated");
        assert!(l.switch_workspace(2, 0));
        assert_eq!(l.leaf_surface(a_root), Some(7), "the tile kept its surface");
        assert!(l.in_active_root(a_root), "and lives in the target tree now");
    }

    /// r2 F2 (P0): S5 taught the vanish rule to respect a placement
    /// RESERVATION, but `creator_conn` was never cleared when the leaf it
    /// reserved was FILLED or when the root it sat on COLLAPSED. The rail's
    /// SPLIT H stamps halcyond's own session conn -- alive for the whole
    /// session -- so every workspace a session had split in stopped
    /// vanishing, silently, for the rest of that session.
    ///
    /// The battery cannot see this: it never issues a `split` VERB, so its
    /// roots keep `creator_conn == 0` and vanish normally.
    ///
    /// SABOTAGE: drop the `creator_conn` clear in `host_into` and the reap
    /// returns 0 -- the emptied workspace is pinned for good.
    #[test]
    fn a_workspace_a_session_split_and_emptied_still_vanishes() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let a = l.host_for(8, 0, 0).expect("tile A");

        // The rail's SPLIT H as `pane_cmd` performs it: the new empty leaf is
        // RESERVED to the conn that split it (H-4d).
        let b = l.split(a, Mode::SplitH).expect("the split");
        l.set_creator(b, 99, 5);
        let _ = l.host_into(9, b).expect("tile B fills the reserved leaf");

        let _ = l.close(a);
        assert_eq!(l.root(), b, "the dissolve promoted B to be the root");
        let _ = l.close(b);
        assert!(l.is_empty_leaf(b), "the root collapsed back to an empty leaf");

        assert!(l.switch_workspace(1, 0), "back to workspace 1");
        assert_eq!(
            l.reap_empty_workspaces(),
            1,
            "a workspace whose tiles are gone vanishes -- split in or not"
        );
    }

    /// r2 F1: round 1 closed the cross-workspace class at the FOCUS
    /// chokepoint. `move_dir` is a STRUCTURAL verb and read the ACTIVE root
    /// unconditionally, so its root-wrap branch grafted a pane out of a
    /// DORMANT workspace onto the active root -- re-parenting a root the user
    /// never asked about, and taking a tile from the workspace holding it.
    /// `slot_of_id` is global by design, so the id is reachable by verb.
    ///
    /// The tile needs a PARENT for the walk to reach the wrap branch: a
    /// parentless one returns false at `sub == slot` and the test would pass
    /// having never reached the line it exists to constrain.
    ///
    /// SABOTAGE: drop the `in_active_root` guard and this returns true with
    /// the active root re-parented under a fresh container.
    #[test]
    fn a_directional_move_refuses_a_pane_in_another_workspace() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let t1 = l.host_for(8, 0, 0).expect("workspace 2's first tile");
        let t2 = l.split(t1, Mode::SplitH).expect("a second tile beside it");
        let _ = l.host_into(9, t2).expect("fill it");
        assert!(l.get(t2).and_then(|p| p.parent).is_some(), "it has a parent");
        assert!(l.switch_workspace(1, 0), "back to workspace 1");
        let a_root = l.root();

        assert!(
            !l.move_dir(t2, Dir::Up),
            "a pane in another workspace is not movable from this seat"
        );
        assert_eq!(l.root(), a_root, "the active root was not re-parented");
        assert!(!l.in_active_root(t2), "and the tile stayed where it was");
    }

    /// r2 F3: `reap_empty_workspaces` was taught to respect a reservation
    /// (S5); this path was not. The move judges "placeholder" on EMPTINESS
    /// alone, so an arriving tile freed a restore tool's reserved skeleton
    /// root and the tool's later `create claim=` found nothing.
    ///
    /// SABOTAGE: drop the `subtree_reserved` conjunct and the skeleton slot
    /// is freed by `free_subtree`.
    #[test]
    fn a_move_does_not_destroy_a_reserved_skeleton_root() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("the tile that will move");
        assert!(l.switch_workspace(3, 0), "to workspace 3");
        let skeleton = l.root();
        l.set_creator(skeleton, 42, 7); // a restore tool is building here
        assert!(l.switch_workspace(1, 0), "back to workspace 1");

        assert!(l.move_focused_to_workspace(3, 0, false), "the move lands");
        assert!(
            l.get(skeleton).is_some(),
            "the reserved skeleton survived the arriving tile"
        );
    }

    /// r2 F4: a move refused by an exhausted pane table must leave NOTHING
    /// behind -- and the commit body claimed exactly that, having closed only
    /// one of the two doors. The empty-tile refusal is judged before the
    /// ensure; the ALLOCATION refusals were not.
    ///
    /// The premise needs care: the strand only occurs when the focused leaf is
    /// its own workspace's ROOT (so a replacement must be allocated) AND the
    /// target is absent (so the ensure mints one). Filling the pool from
    /// ANOTHER workspace keeps workspace 1 a single parentless hosted leaf,
    /// and freeing exactly one slot leaves room for the ensure but not for
    /// the leaf after it -- which is the window.
    ///
    /// SABOTAGE: move the `pre_fresh` alloc back below the ensure and the
    /// count goes to 2 -- workspace 5 exists, empty and unasked-for.
    #[test]
    fn a_move_refused_by_a_full_pane_table_mints_no_workspace() {
        let mut l = Layout::new();
        let home = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "fill the pool from somewhere else");
        while l.split(l.focused, Mode::SplitH).is_some() {}

        // Free EXACTLY one slot: a leaf whose parent keeps >= 2 children
        // dissolves nothing, so one close frees one pane.
        let parent = l
            .get(l.focused)
            .and_then(|p| p.parent)
            .expect("the fill nested it");
        let kids = match l.get(parent).map(|p| &p.kind) {
            Some(Kind::Container { children, .. }) => children.clone(),
            _ => Vec::new(),
        };
        assert!(kids.len() >= 3, "the premise: closing one dissolves nothing");
        assert!(l.is_leaf(kids[0]), "and the one closed is a leaf");
        let _ = l.close(kids[0]);

        assert!(l.switch_workspace(1, 0), "back to workspace 1");
        assert_eq!(l.focused, home, "its focused leaf IS its root");
        assert!(l.get(home).and_then(|p| p.parent).is_none(), "parentless");
        let before = l.workspace_count();

        assert!(
            !l.move_focused_to_workspace(5, 0, false),
            "one free slot is not two"
        );
        assert_eq!(
            l.workspace_count(),
            before,
            "and the refusal minted no workspace"
        );
    }

    /// Under a session the workspaces are the SESSION's (HALCYON-WORKSPACES):
    /// the root a switch mints records the owner its caller names, so the
    /// session may bind its placard to the empty pane and claim the pane for
    /// a shell. The environment-owned root refused both -- on the device the
    /// placard's chrome create was E_PERM and Open shell never appeared.
    ///
    /// SABOTAGE: drop the stamp in `ensure_workspace` and the owner reads 0.
    #[test]
    fn a_workspace_minted_under_a_session_is_the_sessions() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 1001), "the session's Super+2");
        let r = l.root();
        assert!(l.is_empty_leaf(r), "the premise: its root is the empty pane");
        assert_eq!(l.pane_owner_principal(r), 1001);
        assert!(chrome_bind_admitted(1001, None, l.pane_owner_principal(r)), "its placard binds");
        // One variable away: minted with no session, the root is the
        // environment's, and the same session may not bind it.
        assert!(l.switch_workspace(1, 1001));
        assert!(l.switch_workspace(3, 0), "no session declared");
        let r3 = l.root();
        assert_eq!(l.pane_owner_principal(r3), 0);
        assert!(!chrome_bind_admitted(1001, None, l.pane_owner_principal(r3)));
        // A workspace that exists is found, never re-stamped.
        assert!(l.switch_workspace(2, 2002));
        assert_eq!(l.pane_owner_principal(l.root()), 1001);
    }

    /// The other root a workspace move mints: moving a workspace's only tile
    /// (its root) away leaves a fresh empty root behind, on the workspace the
    /// user still stands on -- the session's as well, so its placard offers
    /// Open shell there.
    ///
    /// SABOTAGE: drop the stamp on the hoisted leaf and the owner reads 0.
    #[test]
    fn the_root_a_move_leaves_behind_is_the_sessions() {
        let mut l = Layout::new();
        let t = l.host_for(7, 0, 0).expect("the lone tile");
        assert!(
            l.focused == t && l.get(t).and_then(|p| p.parent).is_none(),
            "the premise: the tile IS the root"
        );
        assert!(
            l.move_focused_to_workspace(2, 1001, false),
            "the session's Super+Shift+2"
        );
        let left = l.root();
        assert!(
            left != t && l.is_empty_leaf(left),
            "a fresh empty root stays behind"
        );
        assert_eq!(l.pane_owner_principal(left), 1001);
        // The control: the environment's move leaves the environment's root.
        assert!(l.switch_workspace(2, 0));
        assert_eq!(l.focused, t, "the moved tile is workspace 2's root");
        assert!(l.move_focused_to_workspace(1, 0, false));
        let left2 = l.root();
        assert!(left2 != t && l.is_empty_leaf(left2));
        assert_eq!(l.pane_owner_principal(left2), 0);
    }

    /// A fresh pane is one the COMPOSITOR made so that a workspace has a
    /// pane; a tile in it clears the flag, and a split leaves it as it was --
    /// the new half is the tile the split asked for. The dump says ` fresh`
    /// before ` hidden`, so a reader keying on the row's end still finds it.
    ///
    /// SABOTAGE: drop the mark in `ensure_workspace`, the clear in
    /// `host_into` or the one in `host_for`, and an assert below fails.
    #[test]
    fn a_fresh_pane_is_the_compositors_until_a_tile_takes_it() {
        let mut l = Layout::new();
        let t = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(
            !l.get(t).unwrap().fresh,
            "the boot root is no workspace mint"
        );
        assert!(l.switch_workspace(2, 1001), "Super+2");
        let r = l.root();
        assert!(l.get(r).unwrap().fresh, "a new workspace's root is fresh");
        let text = l.render_text();
        let row = text.lines().nth(1).unwrap();
        assert!(
            row.ends_with(" leaf empty [0,0,0,0] fresh hidden"),
            "the dump: {}",
            row
        );
        let b = l.split(r, Mode::SplitH).expect("a split of the fresh pane");
        assert!(
            !l.get(b).unwrap().fresh,
            "the split's new half is asked for"
        );
        assert!(
            l.get(r).unwrap().fresh,
            "the pane it acted on stays as it was"
        );
        let _ = l.host_into(9, r).expect("a claimed program takes it");
        assert!(!l.get(r).unwrap().fresh, "hosted by claim: no longer fresh");
        assert!(l.switch_workspace(3, 1001));
        let r3 = l.root();
        assert_eq!(
            l.host_for(11, 0, 0),
            Some(r3),
            "hosted INTO the focused empty root"
        );
        assert!(
            !l.get(r3).unwrap().fresh,
            "hosted by focus: no longer fresh"
        );
    }

    /// A restore onto a new workspace hosts its placeholder INTO the fresh
    /// root, splits beside it and drops it, so the anchor ends up the lone
    /// empty root -- and must not be fresh: the restore asked for it, and a
    /// session that waited on it would show a placard where the tile goes.
    ///
    /// SABOTAGE: have `dissolve_if_single` mark a survivor that becomes a
    /// root fresh (a SHAPE rule) and the last assert fails.
    #[test]
    fn a_restore_onto_a_new_workspace_leaves_no_fresh_pane() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(4, 1001), "halcyon workspace 4");
        let r = l.root();
        assert_eq!(
            l.host_for(20, 0, 0),
            Some(r),
            "the placeholder lands IN the fresh root"
        );
        let anchor = l.split(r, Mode::SplitH).expect("the anchor split");
        let _ = l.close(r);
        assert_eq!(
            l.root(),
            anchor,
            "the container dissolved: the anchor is the root"
        );
        assert!(l.is_empty_leaf(anchor), "the premise: a lone empty root");
        assert!(
            !l.get(anchor).unwrap().fresh,
            "the restore asked for this pane"
        );
    }

    /// [console leaf (system, backgrounded), S (a session tile)]: the tree the
    /// session's first workspace has once its tour is gone.
    fn console_and_tile() -> (Layout, usize, usize) {
        let mut l = Layout::new();
        let console = l.host_for(0, 0, 0).expect("the console renderer's leaf");
        let s = l
            .split(console, Mode::SplitH)
            .expect("the session tile's leaf");
        let _ = l.host_into(5, s).expect("the session tile");
        l.apply_backgrounded(&[console]);
        (l, console, s)
    }

    /// The last usable pane stays when its tile moves away: every other leaf
    /// of the workspace hosts a backgrounded system surface, so the move
    /// leaves a FRESH empty pane at the tile's index with its share, focused
    /// -- where it used to leave [console] alone, with the keys on a renderer
    /// nobody could see.
    ///
    /// SABOTAGE: mint `pre_fresh` only for a root (ignore keep_place) and the
    /// in-place asserts fail; the control shows that old dissolve.
    #[test]
    fn a_move_keeps_the_last_usable_pane_in_place() {
        let (mut l, console, s) = console_and_tile();
        l.get_mut(s).unwrap().weight = 700;
        let parent = l
            .get(s)
            .unwrap()
            .parent
            .expect("the premise: a split child");
        assert!(l.move_focused_to_workspace(2, 1001, true), "Super+Shift+2");
        let kids = match &l.get(parent).unwrap().kind {
            Kind::Container { children, .. } => children.clone(),
            _ => panic!("the container dissolved"),
        };
        assert_eq!(kids[0], console);
        let f = kids[1];
        assert!(
            f != s && l.is_empty_leaf(f) && l.get(f).unwrap().fresh,
            "a fresh pane took the tile's index"
        );
        assert_eq!(l.get(f).unwrap().parent, Some(parent));
        assert_eq!(l.get(f).unwrap().weight, 700, "and its share");
        assert_eq!(l.pane_owner_principal(f), 1001);
        assert_eq!(
            l.focused, f,
            "the keys go to the pane, not the console leaf"
        );
        assert!(l.switch_workspace(2, 1001));
        assert_eq!(l.focused, s, "the tile is workspace 2's");
        // The control, one variable away: no pane kept, the pair dissolves.
        let (mut l, console, _) = console_and_tile();
        assert!(l.move_focused_to_workspace(2, 1001, false));
        assert_eq!(l.root(), console, "[console] alone: what the keep prevents");
    }

    /// A tile sent away hands the focus to the tile its stack opens in its
    /// place, as a close does: not to the workspace's first pane, and never to
    /// a tile the stack keeps closed, where the keys would go unseen.
    ///
    /// SABOTAGE: walk the children in plain order in
    /// `first_unbackgrounded_leaf` and both legs fail.
    #[test]
    fn a_move_out_of_a_stack_focuses_the_tile_the_stack_opens() {
        let legacy = |l: &mut Layout| {
            let m = theme::builtin().metrics.at(100);
            l.recompute(r(0, 0, 1440, 900), 1, m, Profile::Legacy);
        };
        // [first, [second*, third]]: the second goes, the third is open.
        let mut l = Layout::new();
        let first = l.host_for(1, 0, 0).expect("the first tile");
        let second = l.split(first, Mode::SplitH).expect("beside it");
        let _ = l.host_into(2, second).expect("the second tile");
        let third = l.split(second, Mode::Stacked).expect("under the second");
        let _ = l.host_into(3, third).expect("the third tile");
        assert!(l.focus(second), "the premise: the stack shows the second");
        assert!(l.move_focused_to_workspace(2, 0, false));
        assert_eq!(l.focused, third, "the stack's tile, not the first pane");
        // [[a, b, c*]]: the stack is the whole workspace, and closed is a.
        let mut l = Layout::new();
        let a = l.host_for(1, 0, 0).expect("a");
        let b = l.split(a, Mode::Stacked).expect("b's leaf");
        let _ = l.host_into(2, b).expect("b");
        let c = l.split(b, Mode::Stacked).expect("c's leaf");
        let _ = l.host_into(3, c).expect("c");
        assert_eq!(l.focused, c, "the premise: the stack shows its last");
        assert!(l.move_focused_to_workspace(2, 0, false));
        legacy(&mut l);
        assert!(!l.get(a).unwrap().visible, "the premise: a is closed");
        assert!(l.get(b).unwrap().visible, "and b is what the stack shows");
        assert_eq!(l.focused, b, "the keys go to the tile on the screen");
    }

    /// Two sequences that left the keys on a closed tile: a workspace entered at
    /// the tile that was moved there, and made a stack; and a split of a tile its
    /// tab keeps closed.
    ///
    /// SABOTAGE: assign `focused` alone in `switch_workspace`, or in `split`, and
    /// the leg of that name fails.
    #[test]
    fn a_focus_that_moves_opens_what_holds_it() {
        let shown = |l: &mut Layout| {
            let m = theme::builtin().metrics.at(100);
            l.recompute(r(0, 0, 1440, 900), 1, m, Profile::Legacy);
            l.get(l.focused).unwrap().visible
        };
        // Workspace 2 shows a. b is moved there from workspace 1.
        let mut l = Layout::new();
        let _ = l.host_for(1, 0, 0).expect("b");
        let b = l.focused;
        assert!(l.switch_workspace(2, 0));
        let a = l.host_for(2, 0, 0).expect("a");
        assert!(l.switch_workspace(1, 0));
        assert!(l.move_focused_to_workspace(2, 0, false));
        assert!(l.switch_workspace(2, 0));
        assert_eq!(l.focused, b, "the premise: the moved tile has the focus");
        assert!(l.set_mode(b, Mode::Stacked), "Super+S");
        assert!(shown(&mut l), "the stack opens on it");
        assert!(!l.get(a).unwrap().visible, "and not on the other");
        // [c, d*] in tabs; the closed c is split.
        let mut l = Layout::new();
        let c = l.host_for(1, 0, 0).expect("c");
        let d = l.split(c, Mode::Tabbed).expect("d's leaf");
        let _ = l.host_into(2, d).expect("d");
        assert!(shown(&mut l) && !l.get(c).unwrap().visible, "the premise: c is closed");
        let e = l.split(c, Mode::SplitH).expect("beside c");
        assert_eq!(l.focused, e, "the new pane has the focus");
        assert!(shown(&mut l), "and its tab is open");
    }

    /// A tile pulled out from before the open one leaves the open one open.
    ///
    /// SABOTAGE: only clamp the index in `drop_child` and the stack opens on c.
    #[test]
    fn a_tile_pulled_out_of_a_stack_leaves_it_open_where_it_was() {
        let mut l = Layout::new();
        let first = l.host_for(9, 0, 0).expect("a tile beside the stack");
        let a = l.split(first, Mode::SplitH).expect("a");
        let b = l.split(a, Mode::Stacked).expect("b");
        let c = l.split(b, Mode::Stacked).expect("c");
        assert!(l.focus(b), "the premise: the stack is open on b");
        let stack = l.get(b).unwrap().parent.unwrap();
        assert!(l.move_dir(a, Dir::Left), "a leaves the stack");
        assert_eq!(l.get(b).unwrap().parent, Some(stack));
        match &l.get(stack).unwrap().kind {
            Kind::Container { children, active, .. } => {
                assert_eq!((children.as_slice(), *active), (&[b, c][..], 0), "still open on b");
            }
            _ => panic!("the stack dissolved"),
        }
    }

    /// Whatever verbs run, in whatever order, the focus is a live tile of the
    /// workspace on the screen and every container above it is open on it.
    ///
    /// SABOTAGE: write `focused` alone in `switch_workspace`, in the move to a
    /// workspace, in `host_for`, in either arm of `split` or in `focus`. The other
    /// callers' leaf is open already whenever this run reaches them, so a bare write
    /// there passes.
    #[test]
    fn no_run_of_verbs_hides_the_focused_tile() {
        const MODES: [Mode; 4] = [Mode::SplitH, Mode::SplitV, Mode::Tabbed, Mode::Stacked];
        const DIRS: [Dir; 4] = [Dir::Left, Dir::Right, Dir::Up, Dir::Down];
        // A renderer beside a session, in half the runs: backgrounded wherever it goes.
        const CONSOLE: usize = 1000;
        let m = theme::builtin().metrics.at(100);
        for profile in [Profile::Legacy, Profile::Instrument] {
            for seed in 1..=300u64 {
                let mut x = seed;
                let mut l = Layout::new();
                if seed % 2 == 0 {
                    let _ = l.host_for(CONSOLE, 0, 0);
                }
                l.recompute(r(0, 0, 3840, 2160), 1, m, profile);
                let mut done: Vec<(u64, usize, usize)> = Vec::new();
                for step in 0..80usize {
                    x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
                    let v = (x >> 33) as usize;
                    let (verb, arg) = ((v % 12) as u64, v / 12);
                    let ids = l.live_ids();
                    let any = ids[arg % ids.len()].0;
                    let (mode, dir) = (MODES[arg / 64 % 4], DIRS[arg / 64 % 4]);
                    let n = (arg / 64 % 3 + 1) as u8;
                    match verb {
                        0 | 1 => { let _ = l.host_for(step, 0, 0); }
                        2 => { let _ = l.split(any, mode); }
                        3 => { let _ = l.close(any); }
                        4 => { let _ = l.set_mode(any, mode); }
                        5 => { let _ = l.focus(any); }
                        6 => { let _ = l.move_dir(any, dir); }
                        7 => { let _ = l.focus_dir(dir); }
                        8 => { let _ = l.tab_cycle(arg % 2 == 0); }
                        9 => { let _ = l.switch_workspace(n, 0); }
                        10 => { let _ = l.move_focused_to_workspace(n, 0, arg % 2 == 0); }
                        _ => { let _ = l.keep_as_fresh(any, 0); }
                    }
                    done.push((verb, any, arg / 64 % 4));
                    l.reap_empty_workspaces();
                    let bg: Vec<usize> = l.live_ids().iter().map(|p| p.0).filter(|&i| l.leaf_surface(i) == Some(CONSOLE)).collect();
                    l.apply_backgrounded(&bg);
                    l.recompute(r(0, 0, 3840, 2160), 1, m, profile);
                    let f = l.focused;
                    assert!(l.is_leaf(f) && l.in_active_root(f), "{profile:?} seed {seed}: {done:?}");
                    let mut cur = f;
                    while let Some(p) = l.get(cur).unwrap().parent {
                        if let Kind::Container { children, active, .. } = &l.get(p).unwrap().kind {
                            assert_eq!(children.get(*active), Some(&cur), "{profile:?} seed {seed}: {done:?}");
                        }
                        cur = p;
                    }
                    if profile == Profile::Legacy && !l.is_bg_leaf(f) {
                        assert!(l.get(f).unwrap().visible, "seed {seed}: {done:?}");
                    }
                }
            }
        }
    }

    /// A backgrounded leaf -- the console renderer's beside a session -- is
    /// not moved: the logout would never show the login prompt it carried off.
    ///
    /// SABOTAGE: drop the `is_bg_leaf` term and the refused move lands.
    #[test]
    fn a_move_refuses_the_backgrounded_console_leaf() {
        let (mut l, console, _) = console_and_tile();
        assert!(
            l.focus(console),
            "the premise: the console leaf holds the focus"
        );
        let before = l.workspace_count();
        assert!(!l.move_focused_to_workspace(2, 1001, false), "refused");
        assert_eq!(
            l.workspace_count(),
            before,
            "and no workspace was minted for it"
        );
        // The control: the same leaf, not backgrounded (no session), moves.
        l.apply_backgrounded(&[]);
        assert!(l.move_focused_to_workspace(2, 0, false));
    }

    /// The pane a close keeps: emptied IN PLACE under a NEW id -- the old one
    /// is spent (a session holds it in its respawn guard, which would refuse
    /// the ask too) -- fresh, the owner's, focused, in its place and share,
    /// its surfaces handed back and its command gone; a kept container frees
    /// its descendants; a spent id space changes nothing.
    ///
    /// SABOTAGE: keep the old id and the id asserts fail; drop the mark and
    /// the fresh assert fails.
    #[test]
    fn a_kept_pane_is_emptied_in_place_under_a_new_id() {
        let (mut l, console, s) = console_and_tile();
        l.get_mut(s).unwrap().weight = 700;
        l.get_mut(s).unwrap().tag = String::from("hx notes.txt");
        let old = l.id_of(s).unwrap();
        assert!(l.focus(console));
        assert_eq!(
            l.keep_as_fresh(s, 1001),
            Some(vec![5]),
            "its surface is handed back"
        );
        let new = l.id_of(s).unwrap();
        assert!(new > old, "a new id: ids are never reused");
        assert_eq!(l.slot_of_id(old), None, "the old id names nothing");
        assert!(l.is_empty_leaf(s) && l.get(s).unwrap().fresh);
        assert_eq!(l.pane_owner_principal(s), 1001);
        assert_eq!(l.get(s).unwrap().weight, 700, "its place and share");
        assert!(
            l.get(s).unwrap().tag.is_empty(),
            "no command rides into the new pane"
        );
        assert_eq!(l.focused, s, "the keys follow the kept pane");
        // A container: one fresh leaf where it stood, its tiles unhosted.
        let (mut l, _, s) = console_and_tile();
        let b = l.split(s, Mode::SplitV).expect("a nest under the tile");
        let _ = l.host_into(6, b).expect("a second tile");
        let c = l.get(s).unwrap().parent.unwrap();
        let mut got = l.keep_as_fresh(c, 1001).expect("kept");
        got.sort_unstable();
        assert_eq!(got, vec![5, 6]);
        assert!(
            l.is_empty_leaf(c) && l.get(s).is_none() && l.get(b).is_none(),
            "descendants freed"
        );
        // In a dormant workspace: its remembered focus names the new id.
        let (mut l, _, s) = console_and_tile();
        assert!(l.switch_workspace(2, 1001));
        let _ = l.keep_as_fresh(s, 1001).expect("kept");
        assert_eq!(l.workspaces[0].focused, l.id_of(s).unwrap());
        // A spent id space: None, and nothing moved.
        let (mut l, _, s) = console_and_tile();
        l.id_seq = u32::MAX;
        assert_eq!(l.keep_as_fresh(s, 1001), None);
        assert_eq!(l.leaf_surface(s), Some(5), "untouched");
    }

    /// What the departed program set on its own pane (the `role` file: a
    /// role, `nofocus`) does not outlive it -- neither in a kept pane nor in
    /// a collapsed root -- or a pane nobody has asked for yet could not be
    /// reached by Super+arrow (`neighbor_dir` skips a non-focusable leaf).
    ///
    /// SABOTAGE: drop the role/focusable reset from `keep_as_fresh`, or from
    /// `close_inner`'s root arm, and its half fails.
    #[test]
    fn a_kept_or_collapsed_pane_is_the_one_alloc_makes() {
        let (mut l, _, s) = console_and_tile();
        let p = l.get_mut(s).unwrap();
        p.role = Role::PinTarget;
        p.focusable = false;
        p.backgrounded = true;
        let _ = l.keep_as_fresh(s, 1001).expect("kept");
        let p = l.get(s).unwrap();
        assert!(
            p.role == Role::Content && p.focusable && !p.backgrounded,
            "the kept pane is an allocated one"
        );
        // A workspace's root collapsing under a plain close.
        let mut l = Layout::new();
        let r = l.host_for(7, 0, 0).expect("the root's tile");
        assert_eq!(r, l.root());
        let p = l.get_mut(r).unwrap();
        p.role = Role::PinTarget;
        p.focusable = false;
        p.tag = String::from("hx notes.txt");
        assert_eq!(l.close(r), vec![7]);
        let p = l.get(l.root()).unwrap();
        assert!(
            p.role == Role::Content && p.focusable && p.tag.is_empty(),
            "a collapsed root is a pristine root"
        );
    }

    /// Super+N on a fresh pane asks for its tile: the flag clears once, and
    /// nothing else is ever asked.
    ///
    /// SABOTAGE: return true without clearing and the second assert fails.
    #[test]
    fn asking_for_a_fresh_pane_clears_it_once() {
        let mut l = Layout::new();
        let t = l.host_for(7, 0, 0).unwrap();
        assert!(l.switch_workspace(2, 1001));
        let r = l.root();
        let e = l.epoch;
        assert!(l.ask_fresh(r));
        assert!(!l.get(r).unwrap().fresh && l.epoch > e);
        assert!(!l.ask_fresh(r), "asked already");
        assert!(!l.ask_fresh(t), "a hosted pane is not asked");
        assert!(l.fresh_ids().is_empty());
    }

    /// A takeover re-stamps the old seat's EMPTY panes to the new one; a
    /// hosted pane's stamp (inert) and another principal's panes stay.
    ///
    /// SABOTAGE: drop the emptiness term and the hosted assert fails.
    #[test]
    fn a_takeover_restamps_only_the_old_seats_empty_panes() {
        let mut l = Layout::new();
        let t = l.host_for(7, 0, 0).unwrap();
        l.set_owner_principal(t, 1001);
        assert!(l.switch_workspace(2, 1001));
        let r2 = l.root();
        assert!(l.switch_workspace(3, 3003));
        let r3 = l.root();
        assert_eq!(l.restamp_empties(1001, 2002), 1);
        assert_eq!(l.pane_owner_principal(r2), 2002);
        assert_eq!(l.pane_owner_principal(r3), 3003);
        assert_eq!(
            l.pane_owner_principal(t),
            1001,
            "a hosted pane is untouched"
        );
    }

    /// The keep rule, whole: a pane stays only while the session goes on
    /// elsewhere AND the rest of its workspace is system surfaces only.
    /// Surface 0 is the console (system), 5 and 6 the seat's tiles.
    ///
    /// SABOTAGE: drop `goes_on` and the last-tile assert fails; drop the
    /// `rest_unusable` term and the shared-workspace assert fails.
    #[test]
    fn a_pane_is_kept_only_as_its_workspaces_last_while_the_session_goes_on() {
        let seat = |n: usize| n == 5 || n == 6;
        let system = |n: usize| n == 0;
        let (mut l, console, s) = console_and_tile();
        // The session's last tile of all: it closes, and the session ends.
        assert!(
            !l.keeps_place(s, seat, system),
            "the last tile ends the session"
        );
        // A tile on workspace 2 keeps the session going: S is kept.
        assert!(l.switch_workspace(2, 1001));
        let _ = l.host_for(6, 0, 0).expect("workspace 2's tile");
        assert!(l.switch_workspace(1, 1001));
        assert!(
            l.keeps_place(s, seat, system),
            "ws 1's last usable pane stays"
        );
        assert!(l.rest_unusable(s, system));
        // The console leaf itself is never "the last usable" beside a tile.
        assert!(!l.keeps_place(console, seat, system));
        // A second tile beside S: the workspace keeps a usable pane anyway.
        let b = l.split(s, Mode::SplitH).expect("a sibling");
        assert!(
            !l.keeps_place(s, seat, system),
            "an empty sibling is usable"
        );
        let _ = l.host_into(6, b);
        assert!(!l.keeps_place(s, seat, system), "a tile sibling is usable");
        assert_eq!(l.leaves_beside(s), vec![console, b]);
        assert_eq!(l.workspace_number_of(b), Some(1));
        assert_eq!(
            l.first_unbackgrounded_leaf(l.root()),
            Some(b),
            "the open tile"
        );
        assert!(l.focus(console), "the premise: the console leaf is the open child");
        assert_eq!(
            l.first_unbackgrounded_leaf(l.root()),
            Some(s),
            "never the console leaf"
        );
    }

    /// r2 F2, the HOST half in isolation. The end-to-end vanish test covers
    /// this clear and `close_inner`'s TOGETHER -- measured: reverting either
    /// one alone leaves that test green, because along its path the other
    /// still lifts the reservation. A property with no per-site witness is
    /// shape, not bound, so each site gets its own.
    ///
    /// SABOTAGE: drop the clear in `host_into` and the second assert fails.
    #[test]
    fn filling_a_reserved_leaf_spends_its_reservation() {
        let mut l = Layout::new();
        let a = l.host_for(7, 0, 0).expect("a tile");
        let b = l.split(a, Mode::SplitH).expect("the split's new leaf");
        l.set_creator(b, 99, 5);
        assert!(l.subtree_reserved(b), "the premise: the split reserved it");

        let _ = l.host_into(9, b).expect("a program takes the tile");
        assert!(
            !l.subtree_reserved(b),
            "a FILLED leaf is no longer spoken for -- the reservation existed \
             to keep it empty until its builder arrived"
        );
    }

    /// r2 F2, the COLLAPSE half in isolation. The stamp sits on the root
    /// CONTAINER, which `host_into` never touches, so only the root-collapse
    /// arm's clear can lift it.
    ///
    /// SABOTAGE: drop the clear in `close_inner`'s root arm and the reap
    /// returns 0.
    #[test]
    fn a_collapsed_root_drops_its_reservation() {
        let mut l = Layout::new();
        let _ = l.host_for(7, 0, 0).expect("workspace 1's tile");
        assert!(l.switch_workspace(2, 0), "to workspace 2");
        let a = l.host_for(8, 0, 0).expect("tile A");
        let b = l.split(a, Mode::SplitH).expect("tile B's leaf");
        let _ = l.host_into(9, b).expect("fill it");
        let root = l.root();
        assert!(!l.is_leaf(root), "the premise: the root is a CONTAINER");
        l.set_creator(root, 99, 5);
        assert!(l.subtree_reserved(root), "and it is reserved");

        let _ = l.close(root);
        assert!(l.is_empty_leaf(root), "the root collapsed to an empty leaf");
        assert!(
            !l.subtree_reserved(root),
            "a COLLAPSED root is a pristine root -- its reservation went with \
             the tiles it was stamped beside"
        );

        assert!(l.switch_workspace(1, 0), "back to workspace 1");
        assert_eq!(l.reap_empty_workspaces(), 1, "so the workspace vanishes");
    }

    /// r3 F1: the THIRD clear site. The r2 fix touched `host_for`, `host_into`
    /// and `close_inner`, and r2 wrote witnesses for the last two while its
    /// own commit body said "each site got its own isolating test and BOTH now
    /// fire" -- two tests for three sites, and the word "both" was the tell.
    /// MEASURED before writing this: reverting the `host_for` clear left all
    /// 65 tests green, so the site was genuinely unwitnessed.
    ///
    /// `host_for` is the GENERAL production fill path -- the claim-less create
    /// AND a claimed create whose `host_into` failed both land here.
    ///
    /// SABOTAGE: drop the `creator_conn` clear in `host_for` and the last
    /// assert fails.
    #[test]
    fn filling_a_reserved_leaf_through_host_for_spends_its_reservation() {
        let mut l = Layout::new();
        let a = l.host_for(7, 0, 0).expect("a tile");
        let b = l.split(a, Mode::SplitH).expect("the split's new leaf");
        l.set_creator(b, 99, 5);
        assert!(l.focus(b), "focus the reserved leaf");
        assert_eq!(l.focused, b, "the premise: host_for fills the FOCUSED leaf");
        assert!(l.subtree_reserved(b), "and it is reserved");

        // The SAME conn fills its own reservation, so `reserved_elsewhere` is
        // false and the fill arm runs rather than splitting beside it.
        let got = l.host_for(9, 99, 5).expect("the reserving conn fills it");
        assert_eq!(got, b, "it filled that leaf rather than splitting beside it");
        assert!(
            !l.subtree_reserved(b),
            "a FILLED leaf is no longer spoken for, on this path too"
        );
    }

    /// r3 F5: an out-of-range number must be refused BEFORE anything is
    /// allocated for it. `ensure_workspace` range-checks as its first act, so
    /// with the alloc hoisted above it (r2 F4) a bad `n` allocated a pane,
    /// rolled it back, and burned a monotonic id for a move that was never
    /// legal -- contradicting this function's own "untouched" contract.
    ///
    /// The refusal ALREADY returned false before the fix, so asserting that
    /// proves nothing; the burned id is the only observable. Two layouts built
    /// identically but for the refused calls is the control ONE VARIABLE away.
    ///
    /// SABOTAGE: drop the hoisted range check and the ids diverge.
    #[test]
    fn an_out_of_range_move_allocates_nothing() {
        let probe_id = |refuse: bool| -> Option<u32> {
            let mut l = Layout::new();
            let a = l.host_for(7, 0, 0).expect("a hosted root leaf");
            assert!(
                l.get(a).and_then(|p| p.parent).is_none(),
                "the premise: the focused leaf IS the root, so a move would \
                 have to allocate a replacement for it"
            );
            if refuse {
                assert!(
                    !l.move_focused_to_workspace(0, 0, false),
                    "zero is not a workspace"
                );
                assert!(
                    !l.move_focused_to_workspace(MAX_WORKSPACES as u8 + 1, 0, false),
                    "past the bound"
                );
            }
            let probe = l.split(a, Mode::SplitH).expect("a probe pane");
            l.id_of(probe)
        };
        assert_eq!(
            probe_id(true),
            probe_id(false),
            "a refused out-of-range move allocated nothing and burned no id"
        );
    }

    /// r3 F4's witness ON THIS SIDE -- and a real claim in its own right: the
    /// ratified bound is NINE, because Super+1..9 is the whole keyboard's
    /// worth (HALCYON-WORKSPACES 4).
    ///
    /// Every other bound assertion in this file is written RELATIVE to the
    /// constant (`MAX_WORKSPACES as u8 + 1`), so lowering it moves the
    /// goalposts with it and none of them can notice. MEASURED, not supposed:
    /// setting the shared const to 8 left the whole tapestryd suite green
    /// while the halcyond suite went red. **A VALUE'S WITNESS MUST BE
    /// ABSOLUTE**; a test phrased in terms of the value can never see it move.
    ///
    /// SABOTAGE: set `libhalcyon::layout::MAX_WORKSPACES` to 8 and this fails
    /// -- which is also the only proof that THIS crate reads the shared
    /// definition rather than a private copy that merely agrees today.
    #[test]
    fn the_ratified_bound_is_nine_workspaces() {
        assert_eq!(MAX_WORKSPACES, 9, "HALCYON-WORKSPACES 4: Super+1..9");
        let mut l = Layout::new();
        assert!(l.switch_workspace(9, 0), "workspace 9 is reachable");
        assert_eq!(l.active_number(), 9);
        assert_eq!(
            l.workspace_numbers(),
            alloc::vec![1u8, 9],
            "and the set is sparse, 1 and 9 with nothing between"
        );
    }
}
