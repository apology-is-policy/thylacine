// halcyond (bin) -- the body: the console renderer that owns the scanout
// and weaves the transcript (HALCYON.md sections 4 + 13). The loop is
// aurora's proven shape (drain/feed/consctl + Surface + the event loop,
// including the #129/#135 held-feed discipline, whose policy lives in the
// LIB where it is host-tested); what differs is what a frame IS: aurora
// paints a cell grid, halcyond lays transcript blocks through the cartoon
// CPU executor (the section-13.1 universal floor).
//
// Advertises `beacon rich` -- the FIRST rich advertiser (the H-1 F7/F10
// obligations land against this). Programs then emit rich frames; the
// transcript realizes them; `strip(rich)` fidelity is the emitters'
// pinned property.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::vec::Vec;

use beacon::verbs::{parse as parse_verbs, Rule};
use halcyond::input::{
    feed_drain_with, key_bytes, normal_key, wait_is_bounded, FeedLoss, Mode, NormalAct,
    FEED_PENDING_MAX, FEED_RETRY_MS,
};
use halcyond::layout::{
    cursor_pos, layout_block, layout_pending, paint_ground, paint_over, render_block, sheet_for, LaidBlock, LayoutCache,
    Sheet,
};
use halcyond::chrome::Described;
use halcyond::menu::{build_menu, hit_run, obj_of, run_line, run_rect, run_to_act, runs_on_row, step_run, tile_menu, workspace_menu, Action, Menu};
use halcyond::rail::{hints_from_chords, reset_plan, RailModel};
use crate::chromeset::ChromeAction;
use halcyond::raster::GlyphSource;
use halcyond::select::{Rows, Sel};
use halcyond::transcript::Transcript;
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{
    t_open, t_poll, t_read, t_write, TPollFd, T_OREAD, T_OWRITE, T_POLLIN, T_WALK_OPEN_FROM_ROOT,
};
use tapestry::{
    DisplayInfo, EventRing, FirstConnect, PresentWatch, Reattach, Surface, TapError, TEV_CLOSE,
    TEV_CONFIGURE, TEV_FOCUS, TEV_KEY, TEV_PTR_BTN, TEV_PTR_MOVE,
};

// The per-user SESSION compositor (the `--session` body) lives in `session.rs`
// (KT-1.5d-3, the multi-tile multiplex); the console-renderer body below is the
// `rs_main` default path.

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

mod chromeset;
mod menuset;
mod railset;
mod paneplace;
mod session_seat;
mod placesrv;
mod serviceio;
mod session;
mod statusset;

/// evdev BTN_LEFT (the tapestry PTR_BTN `code`).
const BTN_LEFT: u16 = 0x110;

fn open_path(path: &str, omode: u32) -> i64 {
    unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), omode) }
}

fn feed_drain(fd: i64, pending: &mut Vec<u8>, dropped: &mut u64, logged: &mut bool) {
    let mut w = |b: &[u8]| unsafe { t_write(fd, b.as_ptr(), b.len()) };
    let loss = feed_drain_with(&mut w, pending, FEED_PENDING_MAX, dropped);
    if loss == FeedLoss::WriteErr {
        if !*logged {
            *logged = true;
            say!(
                "halcyond: consfeed WRITE FAILED; discarded queued input (total {})",
                *dropped
            );
        }
    } else if loss == FeedLoss::OverBound {
        if !*logged {
            *logged = true;
            say!(
                "halcyond: consfeed backlog over {} bytes; dropping input (total {})",
                FEED_PENDING_MAX,
                *dropped
            );
        }
    } else if pending.is_empty() {
        *logged = false;
    }
}

fn write_ctl(fd: i64, s: &str) -> bool {
    if fd < 0 {
        return false;
    }
    unsafe { t_write(fd, s.as_ptr(), s.len()) == s.len() as i64 }
}

/// A source (item, row)'s visual extent within a laid block: the union of
/// its (possibly wrapped) lines as (y, h). None when the item laid no line
/// (evicted / empty).
fn laid_line_for(laid: &LaidBlock, item: usize, row: usize) -> Option<(i32, i32)> {
    halcyond::layout::laid_line_for(laid, item, row)
}

/// Drain the console mirror, non-blocking, bounded: at most 8 reads per
/// call. Feeds the transcript and latches the exit mark.
fn drain_console(
    drain: i64,
    t: &mut Transcript,
    buf: &mut [u8],
    eof: &mut bool,
    pending_exit: &mut Option<i64>,
) {
    if *eof {
        return;
    }
    for _ in 0..8 {
        let mut pfd = [TPollFd {
            fd: drain as i32,
            events: T_POLLIN,
            revents: 0,
        }];
        let rc = unsafe { t_poll(pfd.as_mut_ptr(), 1, 0) };
        if rc <= 0 || (pfd[0].revents & T_POLLIN) == 0 {
            break;
        }
        let n = unsafe { t_read(drain, buf.as_mut_ptr(), buf.len()) };
        if n > 0 {
            t.feed(&buf[..n as usize]);
            if let Some(code) = t.take_exit() {
                *pending_exit = Some(code);
            }
        } else if n == 0 {
            *eof = true;
            break;
        } else {
            *eof = true;
            say!("halcyond: consdrain read error {}", n);
            break;
        }
    }
}

/// H-3c: the selected obj run's rect within a laid block, when the Normal
/// cursor row lives in block `bi` (usize::MAX = the open block) and a run is
/// selected there -- the ember underline's geometry.
fn run_mark(
    mode: Mode,
    sel: Option<&Sel>,
    t: &Transcript,
    flat: &Rows,
    bi: usize,
    laid: &LaidBlock,
) -> Option<(i32, i32, i32, i32)> {
    if mode != Mode::Normal {
        return None;
    }
    let s = sel?;
    let obj = s.obj?;
    let fr = flat.get(t, s.cursor)?;
    if fr.block != bi {
        return None;
    }
    let at = run_line(t, fr, obj);
    run_rect(laid, at.item, at.row, obj)
}

/// H-3c: summon the verb menu for an obj at surface point (ax, ay) -- the
/// run's display rect rides the say line for the witnesses. Surface coords
/// become display coords through the console pane's content origin (the
/// pane's `geometry` file; the console is display-sized when no layout has
/// named its pane yet, so (0, 0) is then exact).
fn summon(
    troot: i64,
    own_pane: Option<u32>,
    menus: &mut menuset::MenuSet,
    model: Menu,
    ax: i32,
    ay: i32,
    run: (i32, i32, i32, i32),
    sheet: &Sheet,
    gs: &mut GlyphSource,
) {
    let (gx, gy) = own_pane
        .and_then(|id| chromeset::read_file(troot, &alloc::format!("pane/{}/geometry", id)))
        .and_then(|s| halcyond::chrome::parse_rect(&s))
        .map(|r| (r.0 as i32, r.1 as i32))
        .unwrap_or((0, 0));
    let d = |v: i32, o: i32| (v + o).max(0) as u32;
    let run_d = (
        d(run.0, gx),
        d(run.1, gy),
        run.2.max(0) as u32,
        run.3.max(0) as u32,
    );
    menus.open(model, d(ax, gx), d(ay, gy), run_d, sheet, gs);
}


/// The budget-residual inline-media place cap (I-47 audit F4): how many pixels the
/// `/srv/halcyon` channel may accept, given the display-scaled atlas. The
/// renderer's 64 MiB working budget -- the size its heap was fixed at until the
/// heap became growable, kept as the bound on what the place path may take -- is
/// shared by the transcript's 32 MiB content budget, the
/// atlas (which scales with the scanout -- ~6 MiB at 1280x800, ~18 MiB at 4K),
/// the layout cache + faces + misc, and the place path (peak 8 bytes/px: the
/// accumulator plus its completion `Vec<u32>`). So place gets the RESIDUAL after
/// the atlas, over 8; `PlaceServer::set_max_pixels` clamps it to the placesrv
/// floor/ceiling. This holds the full 1 Mpx (native-size images) through
/// 2560x1600 (the operator's HiDPI) and shrinks it only past ~3K, where the atlas
/// would otherwise crowd the budget.
fn place_cap_for(atlas_pages: usize) -> u64 {
    const BUDGET: u64 = 64 * 1024 * 1024;
    const TRANSCRIPT_RESERVE: u64 = 32 * 1024 * 1024; // the transcript's max_cost
    const BASELINE_RESERVE: u64 = 10 * 1024 * 1024; // layout cache + faces + misc
    const ATLAS_PAGE_BYTES: u64 = 512 * 512; // one 8-bit atlas page
    let atlas = atlas_pages as u64 * ATLAS_PAGE_BYTES;
    let residual = BUDGET.saturating_sub(TRANSCRIPT_RESERVE + BASELINE_RESERVE + atlas);
    residual / 8 // 8 bytes/px place peak; set_max_pixels clamps to [MIN, HARD]
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // KT-1.5d-1a (HALCYON 14.12): `--session` selects the per-user SESSION
    // compositor -- login spawns this AS the user, NOT joey as the system
    // console renderer. The session variant holds no g_console_renderer role:
    // it skips the /dev/cons drain/feed/consctl trio entirely and hosts the
    // session in tapestryd (later: pts tiles), never the console mirror. The
    // console-renderer body below is unchanged (the proven aurora-shaped path,
    // still selected by joey when the device names halcyond as the renderer).
    // The system mono face is a compiled-in build input; a failure here is
    // a broken artifact, surfaced loudly rather than discovered as an empty
    // grid. Ahead of the session branch so BOTH renderer paths are covered
    // -- the atlas `verify_all` this replaced sat below the branch and so
    // guarded only the console one.
    if !halcyond::raster::mono_face_ok() {
        say!("halcyond: FAIL system mono face (cornucopia subset)");
        return 1;
    }
    // build.sh's TEST_LEVERS verdict greps the built binary for this line's
    // text: present here, absent from a production build. Ahead of the
    // session branch, so both renderer paths say it.
    #[cfg(feature = "test-mode")]
    say!("halcyond: test levers compiled in (the test-mode feature; never in a production build)");
    if libthyla_rs::env::args()
        .operands()
        .any(|a| a == b"--session")
    {
        // `--home <dir>`: forwarded to every tile's shell (its $home, `cd`,
        // history and the per-user /tmp bind all key on it).
        let mut home: Option<alloc::string::String> = None;
        let mut want = false;
        for a in libthyla_rs::env::args().operands() {
            if want {
                home = core::str::from_utf8(a)
                    .ok()
                    .map(alloc::string::String::from);
                break;
            }
            want = a == b"--home";
        }
        return session::run(home);
    }
    // The renderer role: drain/feed first (fail loudly without the grant --
    // leave the scanout to whoever else presents).
    let drain = open_path("/dev/consdrain", T_OREAD);
    if drain < 0 {
        say!("halcyond: FAIL open /dev/consdrain (not the bound renderer?)");
        return 1;
    }
    let feed = open_path("/dev/consfeed", T_OWRITE);
    if feed < 0 {
        say!("halcyond: FAIL open /dev/consfeed");
        return 1;
    }
    let consctl = open_path("/dev/consctl", T_OWRITE);
    if consctl < 0 {
        say!("halcyond: /dev/consctl open failed (winsize + tier reporting off)");
    }

    // THE RICH ADVERTISEMENT (BEACON.md 12.3): halcyond is the first rich
    // renderer; ut reads /dev/beacon and exports BEACON=rich, and the
    // emitters frame their output. Best-effort like winsize; the kernel
    // resets the tier when this drain closes.
    if write_ctl(consctl, "beacon rich") {
        say!("halcyond: beacon rich advertised");
    } else if consctl >= 0 {
        say!("halcyond: beacon tier advertise failed (clients see none)");
    }

    // THE EVENT SET (H-3c-2): ONE session + ONE Loom ring for every surface
    // this renderer opens -- the console, the tag-bar tiles, the menu -- so
    // one wait wakes for any of their events and one session's reader demuxes
    // all of them. (Two sessions under one thread starved whichever the
    // thread was not waiting on: a tile's CONFIGURE landed only at the next
    // pane-tree RPC, a menu's key never -- the H-3c lever.)
    //
    // KT-1.5b: the ring is SQPOLL, so the kernel poll-thread drives the
    // session reader and posts completions off-thread. The main loop then
    // blocks in ONE poll(2) over { ring.poll_fd() | /dev/consdrain } instead
    // of the ring alone, so shell output wakes the renderer at once rather
    // than at the next compositor frame tick (the frame-coupled console
    // latency; aurora keeps the non-SQPOLL connect()). The compositor may be
    // between two incarnations (COMPOSITOR-SUPERVISION 6): console output waits
    // in the drain ring, which keeps the newest.
    let mut patience = FirstConnect::begin(monotonic_ns());
    let (mut ring, surf) = loop {
        match connect_console() {
            Ok(up) => break up,
            Err(e) => match patience.failed(monotonic_ns(), &e) {
                Some(ms) => { let _ = sleep(Duration::from_millis(ms)); }
                None => {
                    say!("halcyond: FAIL connect/create {:?}", e);
                    return 1;
                }
            },
        }
    };
    let (mut w, mut h) = (surf.w as usize, surf.h as usize);

    // H-3b-3: the per-leaf chrome, on the same session (its root serves the
    // pane 9P tree reads) and ring; the chrome set reconciles after the
    // first successful present and on every structural relayout (the main
    // surface's CONFIGURE) or a tile's own CONFIGURE (a focus-only epoch),
    // and pumps its tiles' queues every pass.
    let mut troot = ring.root();
    let mut chrome = chromeset::ChromeSet::new(ring.clone());
    let mut relayout = true;
    // H-3b-4: the exit of the last completed command, taken from the
    // transcript's exit mark and owed to the compositor as the console
    // tile's status (the gated `tag <id> status` verb). Held until the
    // tile's pane is known and the console is up; only the LAST exit
    // matters, so a newer one replaces an unsent older one. A refusal is
    // said once and the exit is dropped; the NEXT exit mark tries again
    // (the H-3b round F4: a one-shot latch turned one transient refusal
    // into a session-long loss of the live key -- display-only, so a
    // cheap retry per command is the right posture).
    let mut pending_exit: Option<i64> = None;
    let mut status_refusal_said = false;
    // The working directory the console strip's trail last showed: a `cd`
    // moves the trail with no relayout behind it, so the loop compares.
    let mut trail_painted = alloc::string::String::new();
    // H-3c: the verb table (BEACON.md 7; the system tier, read once) + the
    // one menu, the last frame's block placement (the hit map for
    // click-a-path and the keyboard menu's anchor: block id, screen y,
    // height; u64::MAX = the open block), the open block's last layout, and
    // the pointer's last surface position (a BTN event carries none).
    let rules: Vec<Rule> = match chromeset::read_file(T_WALK_OPEN_FROM_ROOT, "/lib/beacon/verbs") {
        Some(text) => parse_verbs(&text, cfg!(feature = "test-mode")),
        None => Vec::new(),
    };
    say!("halcyond: {} verb rules loaded", rules.len());
    let mut menus = menuset::MenuSet::new(ring.clone());
    // H-3d: the status bar -- one Role::Status surface on the same ring,
    // minted once the console is up (step 0d).
    let mut status = statusset::StatusBar::new(ring.clone());
    // HALCYON-INSTRUMENT 8: the top rail -- one Role::Rail surface on the
    // same ring under the Instrument profile (none under legacy), and the
    // footer's chord hints from the compositor's `chords` file, re-read
    // with every relayout.
    let mut rail = railset::RailBar::new(ring.clone());
    let mut hints: Vec<(alloc::string::String, alloc::string::String)> = Vec::new();
    let mut frame: Vec<(u64, i32, i32)> = Vec::new();
    let mut last_open_laid: Option<LaidBlock> = None;
    let mut ptr: (i32, i32) = (0, 0);

    let mut gs = GlyphSource::new_vendored(512);
    if gs.face_count() != halcyond::raster::VENDORED_FACES {
        say!("halcyond: FAIL vendored face parse");
        return 1;
    }
    // HALCYON-SCALE 6: the render brain at the COMPOSITOR's scale -- read
    // off its ctl beside the display (the compositor is the authority, the
    // ctl the channel), re-read on every relayout below; a change rebuilds
    // the sheet (a new generation), the glyph source (the mono bakes for
    // the scale; the atlas regens) and the winsize. The atlas bound follows
    // the display area (HALCYON-SCALE 7).
    // A scale the table does not know is kept out of the sheet (r2 B-F11:
    // the /env path validated, the compositor's did not); said once per value.
    let mut scale_refused: Option<u16> = None;
    let mut display = ring.display_info().unwrap_or(DisplayInfo {
        w: w as u32,
        h: h as u32,
        scale: 100,
    });
    gs.set_scale(display.scale);
    gs.set_display(display.w, display.h);
    // THE ONE PLACE this renderer resolves its theme (HALCYON-THEME 3.2/3.4).
    // The SYSTEM file only: the console renderer is nobody's session, so
    // there is no user tier to read -- and reading one would mean a console
    // wearing whichever user happened to log in last. Everything downstream
    // is handed the resolved `&Theme`, through the sheet that carries it.
    // Since I-1 the resolution is a bundle (HALCYON-INSTRUMENT 4.1): the
    // system profile word and the system theme file, no user tier.
    let system_profile =
        chromeset::read_file(T_WALK_OPEN_FROM_ROOT, libhalcyon::instrument::SYSTEM_PROFILE_PATH);
    let system_file =
        chromeset::read_file(T_WALK_OPEN_FROM_ROOT, libhalcyon::theme::SYSTEM_THEME_PATH);
    let resolved = libhalcyon::instrument::resolve_bundle(libhalcyon::instrument::Sources {
        system_profile: system_profile.as_deref(),
        system_file: system_file.as_deref(),
        ..Default::default()
    });
    for n in &resolved.notes {
        say!("halcyond: {}", n);
    }
    // One line naming the theme in force, on every path including the absent
    // one -- the witness that this renderer's load path ran at all.
    say!(
        "halcyond: theme {} ({:?}, {:?}); profile {} ({:?})",
        if resolved.name.is_empty() {
            "built-in"
        } else {
            &resolved.name
        },
        resolved.theme_tier,
        resolved.schema,
        resolved.bundle.profile.word(),
        resolved.profile_tier
    );
    // HALCYON-INSTRUMENT 8.1: the theme's name, the rail's theme control.
    let mut current_theme_id = resolved.id.clone();
    let mut theme_name = if resolved.name.is_empty() {
        alloc::string::String::from("built-in")
    } else {
        resolved.name.clone()
    };
    // HALCYON-INSTRUMENT 14.5 (I-7): the running-close confirmation's target.
    // (pane, count, protected): `protected` is 6.5's final-tile rule, which
    // the header's x carries and the Super+Q chord deliberately does not.
    let mut pending_close: Option<(u32, u32, bool)> = None;
    let bundle = resolved.bundle;
    let theme = bundle.theme;
    // The compositor cannot read this file. Measured 2026-09-09 on the
    // Nightjar lever: `tapestryd: theme built-in (no /lib/halcyon/theme.toml)`
    // while THIS process, started later, loaded the very same path -- because
    // tapestryd comes up before the pool it lives in is mounted. So the
    // chrome kept Daylight's bevel and floor around a Nightjar pane, and
    // nothing failed, which is how it would have shipped.
    //
    // The renderer is admitted to the `theme` verb unconditionally
    // (`peer_is_renderer`), so it pushes too -- the session's push is for the
    // USER tier, this one is for the system tier the compositor could not
    // reach in time.
    // The SAME helper the session uses, deliberately: this had its own inline
    // version with no `Busy` arm, so a push arriving in a service pass whose
    // per-pass layout budget was already spent got one attempt and gave up
    // permanently -- on the very path that exists because the compositor
    // cannot read the file itself.
    let _ = session::push_theme(&ring, &bundle);
    let mut sheet = sheet_for(&bundle, display.scale, display.w);
    gs.set_smooth(sheet.smooth_mem);
    gs.set_kerning(sheet.kerning);
    {
        let (cw, ch, _) = gs.mono_cell();
        say!(
            "halcyond: scale {} (cell {}x{}, atlas bound {} pages)",
            display.scale,
            cw,
            ch,
            gs.evict_pages()
        );
    }
    // The pen's default fg/bg MUST be the RESOLVED theme's, never a constant.
    // halcyond's semantic hooks are equality tests against the sheet --
    // `st.fg == sheet.ink` gates em-dim, object colouring and the raw dim
    // step, and `st.bg != sheet.theme.terminal.bg` decides "this cell has a
    // background". Seeded from a different theme's palette, every one of those
    // comparisons is false under any non-Daylight theme: the hooks go silently
    // dead and the foreign ground paints through as a literal colour. This
    // line said `daylight_palette()` until the TH-6 round, twelve lines after
    // the resolved theme was threaded into the sheet and pushed to the
    // compositor.
    let mut t = Transcript::new(theme.terminal);
    let mut cache = LayoutCache::new();

    // I-47 slice 1b: the inline-image witness. When the boot declares
    // `thylacine.viewtest` (run-vm.sh THYLACINE_VIEWTEST=1), inject a raster
    // into the transcript so the render path (Item::Image -> cartoon Op::Image)
    // shows on the real scanout -- the de-risk the host test cannot do. Reads
    // the FDT bootargs the way tapestryd reads its scale token; best-effort
    // (a missing /hw or an absent token simply injects nothing).
    {
        let ba = open_path("/hw/chosen/bootargs", T_OREAD);
        if ba >= 0 {
            let mut bbuf = [0u8; 512];
            let n = unsafe { t_read(ba, bbuf.as_mut_ptr(), bbuf.len()) };
            let _ = unsafe { libthyla_rs::t_close(ba) };
            if n > 0 && halcyond::viewtest::declared(&bbuf[..n as usize]) {
                let (iw, ih, argb) = halcyond::viewtest::raster();
                t.inject_image(iw, ih, argb);
                say!("halcyond: viewtest -- inline image injected ({}x{}; I-47 slice 1b)", iw, ih);
            }
        }
    }

    // The winsize report: the transcript is flowed, but programs wrap to a
    // COLUMN count -- report the mono-grid equivalent (foreign/plain
    // content is mono, so this is the terminal-compatible answer). The cell
    // is the glyph source's CURRENT grid cell (it follows the scale).
    let report_winsize = |ctl: i64, w: usize, h: usize, gs: &GlyphSource| {
        let (cell_w, cell_h, _) = gs.mono_cell();
        let cols = (w as i32 / cell_w).max(1);
        let rows = (h as i32 / cell_h).max(1);
        let cmd = alloc::format!("winsize {} {}", cols, rows);
        let _ = write_ctl(ctl, &cmd);
    };
    report_winsize(consctl, w, h, &gs);

    let mut mode = Mode::Insert;
    let mut scroll_up: i32 = 0; // px above the bottom anchor (0 = anchored)
    // 7.7: whether the last frame reserved the indicator's lane (the
    // content overflowed the view); the layout width follows it.
    let mut lane_reserved = false;
    let mut last_seq: u64 = u64::MAX;
    let mut dirty = true;
    // Helix-modal selection (v0, row-wise): the flat row list + the
    // selection state live only while in Normal mode; new output while
    // selecting re-flattens + clamps (the transcript keeps moving).
    let mut flat = Rows::default();
    let mut flat_seq: u64 = u64::MAX;
    let mut sel: Option<halcyond::select::Sel> = None;
    let mut yank_buf: Vec<u8> = Vec::new();
    let mut feed_pending: Vec<u8> = Vec::new();
    let mut feed_dropped: u64 = 0;
    let mut feed_logged = false;
    let mut keybuf: Vec<u8> = Vec::new();
    let mut drainbuf = [0u8; 2048];
    let mut drain_eof = false;
    let mut presents = PresentWatch::new();

    let mut announced = false;

    // I-47 (HALCYON.md 14.7): the inline-media place channel. Post /srv/halcyon
    // so a short-lived `view` can hand this renderer a decoded raster (the
    // console spike). Best-effort: without the MAY_POST_SERVICE grant (or if the
    // post races) the renderer runs unchanged and inline `view` is simply
    // unavailable -- it falls back to reporting the decode. The place fds join
    // the unified wait below so a write wakes the loop promptly.
    let mut places = placesrv::PlaceServer::post();
    let mut placed_quiet = halcyond::paneroute::Quiet::default();
    if places.is_some() {
        say!("halcyond: /srv/halcyon posted (inline media; I-47)");
    } else {
        say!("halcyond: /srv/halcyon post failed (inline media off; not a MAY_POST_SERVICE holder?)");
    }
    let mut console = Console::Up(surf);

    'pass: loop {
        // (0) The render pass runs at the TOP: pass 1 paints + presents the
        // first frame BEFORE any wait -- the scanout is first-present-wins
        // and frame ticks reach only VISIBLE surfaces, so a renderer that
        // waits before presenting stays dark and event-starved forever
        // (caught designing the first E2E: aurora paints frame 0 before its
        // loop for exactly this reason).
        // (0b) Retry held input unconditionally (#129/#135).
        feed_drain(feed, &mut feed_pending, &mut feed_dropped, &mut feed_logged);

        // No compositor (COMPOSITOR-SUPERVISION 6): the console keeps
        // draining and the place channel keeps serving, so no program blocks
        // on a full pipe; a re-attach is tried on the keeper's pace.
        let surf = match &mut console {
            Console::Up(surf) => surf,
            Console::Down(pace) => {
                let mut wait = pace.wait_ms(monotonic_ns());
                if wait_is_bounded(feed_pending.len()) {
                    wait = wait.min(FEED_RETRY_MS);
                }
                let mut fds: Vec<TPollFd> = Vec::with_capacity(1 + 4);
                if !drain_eof {
                    fds.push(TPollFd { fd: drain as i32, events: T_POLLIN, revents: 0 });
                }
                if let Some(p) = places.as_ref() {
                    p.push_fds(&mut fds);
                    if p.runnable() {
                        wait = 0;
                    }
                }
                let wait = wait.min(i32::MAX as u64);
                if fds.is_empty() {
                    let _ = sleep(Duration::from_millis(wait));
                } else {
                    let _ = unsafe { t_poll(fds.as_mut_ptr(), fds.len(), wait as i32) };
                }
                drain_console(drain, &mut t, &mut drainbuf, &mut drain_eof, &mut pending_exit);
                if serve_places(&mut places, place_cap_for(gs.evict_pages()), mode, &mut t,
                                &mut flat, &mut flat_seq, &mut sel, &mut placed_quiet) {
                    dirty = true;
                }
                let now = monotonic_ns();
                if pace.due(now) {
                    match connect_console() {
                        Ok((r, s)) => {
                            ring = r;
                            troot = ring.root();
                            chrome = chromeset::ChromeSet::new(ring.clone());
                            menus = menuset::MenuSet::new(ring.clone());
                            status = statusset::StatusBar::new(ring.clone());
                            rail = railset::RailBar::new(ring.clone());
                            let _ = session::push_theme(&ring, &sheet.bundle());
                            w = s.w as usize;
                            h = s.h as usize;
                            cache.clear();
                            report_winsize(consctl, w, h, &gs);
                            dirty = true;
                            relayout = true;
                            presents.landed();
                            say!("halcyond: console re-attached {}x{} px", w, h);
                            console = Console::Up(s);
                        }
                        Err(_) => {
                            if !pace.failed(now) {
                                say!(
                                    "halcyond: no compositor came back within {} s; exiting",
                                    tapestry::COMPOSITOR_RETURN_MS / 1000
                                );
                                return 1;
                            }
                        }
                    }
                }
                continue 'pass;
            }
        };

        // (0b') HALCYON-SCALE 6: the display + the scale, re-read whenever
        // a relayout is pending -- BEFORE the render, not beside the chrome
        // reconcile below it: the CONFIGURE that carries a scale change
        // lands at (1), and a render at (0c) ahead of this re-read would
        // present one frame at the OLD sheet into the re-carved surface
        // (the scale round's F6; the session path orders it this way and
        // never does). A scale change rebuilds the render brain: the sheet
        // at the new percent (a new generation -- every cached layout is
        // stale by key), the mono bakes + a fresh atlas, every cache that
        // held a size, the winsize, a menu sized at the old scale, and a
        // repaint of every surface (the compositor re-carved them; their
        // CONFIGUREs deliver the new sizes).
        if announced && relayout {
            if let Some(di) = ring.display_info() {
                if (di.w, di.h) != (display.w, display.h) {
                    display.w = di.w;
                    display.h = di.h;
                    gs.set_display(di.w, di.h);
                }
                if di.scale != sheet.scale && !libhalcyon::scale::is_valid_pct(di.scale) {
                    if scale_refused != Some(di.scale) {
                        say!("halcyond: display scale {} refused (not in the table); keeping {}", di.scale, sheet.scale);
                        scale_refused = Some(di.scale);
                    }
                } else if di.scale != sheet.scale {
                    let from = sheet.scale;
                    let gen = sheet.gen + 1;
                    sheet = sheet_for(&sheet.bundle(), di.scale, di.w);
                    sheet.gen = gen;
                    gs.set_scale(di.scale);
                    gs.set_smooth(sheet.smooth_mem);
                    gs.set_kerning(sheet.kerning);
                    display.scale = di.scale;
                    cache.clear();
                    frame.clear();
                    last_open_laid = None;
                    menus.close();
                    chrome.invalidate();
                    status.invalidate();
                    rail.invalidate();
                    report_winsize(consctl, w, h, &gs);
                    dirty = true;
                    let (cw, ch, _) = gs.mono_cell();
                    say!("halcyond: scale {} -> {} (cell {}x{})", from, di.scale, cw, ch);
                } else if di.w != sheet.display_w {
                    // HALCYON-INSTRUMENT 7.5: the document's paddings and
                    // H1 follow the DISPLAY width, so a resize at the same
                    // scale rebuilds the sheet (a new generation: every
                    // cached layout is stale by key).
                    let gen = sheet.gen + 1;
                    sheet = sheet_for(&sheet.bundle(), sheet.scale, di.w);
                    sheet.gen = gen;
                    // The source follows the sheet in force at EVERY rebuild
                    // (r2 B-F7), not only the scale's.
                    gs.set_smooth(sheet.smooth_mem);
                    gs.set_kerning(sheet.kerning);
                    cache.clear();
                    frame.clear();
                    last_open_laid = None;
                    dirty = true;
                }
            }
        }

        // (0c) Render when the transcript moved or the view is dirty
        // (pass 1 always: dirty starts true -- the first present).
        if t.seq != last_seq || dirty {
            last_seq = t.seq;
            dirty = false;
            // The selection paints from the list the frame lays: bring it
            // current first (between a key and the next, output moves rows).
            if mode == Mode::Normal {
                halcyond::select::refresh(&t, None, &mut flat, &mut flat_seq, sel.as_mut());
            }
            // The atlas bound, between frames. The layout cache does NOT
            // key on the generation: a laid block holds codepoints, not
            // atlas ids, so an eviction re-resolves only what the frame
            // paints -- never re-lays the history.
            gs.evict_if_full();
            // Evict layouts for blocks the budget dropped.
            {
                let frozen = t.frozen_blocks();
                let mut live: alloc::collections::BTreeSet<u64> =
                    alloc::collections::BTreeSet::new();
                for b in frozen.iter() {
                    live.insert(b.id);
                }
                cache.evict_missing(&|id| live.contains(&id));
            }
            // Lay everything; measure heights + each block's y RELATIVE to
            // the content top (the emit pass and the selection follow both
            // key off it). The gap after a block depends on the pair (a
            // prompt runs into its output as one entry) and a block that
            // laid nothing takes none -- the same rule the tile path
            // applies (Tile::render).
            let gap_after = |i: usize, lh: i32| -> i32 {
                if lh == 0 {
                    return 0;
                }
                let frozen = t.frozen_blocks();
                let this = frozen.get(i).map(|b| b.kind).unwrap_or(t.open_block().kind);
                let next = frozen.get(i + 1).map(|b| b.kind).unwrap_or(t.open_block().kind);
                halcyond::layout::block_gap_between(this, next, &sheet)
            };
            // 7.7: the indicator's lane is reserved INSIDE the viewport on
            // overflow; the layout width follows the last frame's decision
            // and a flip re-lays once, here (Tile::render's rule: narrowing
            // never shortens wrapped content, so the decision is stable).
            let lane = halcyond::indicator::lane(&sheet);
            let mut passes = 0u8;
            let (widthi, heights, total, open_rel, open_laid, pending_laid, open_h) = loop {
                passes += 1;
                let widthi = w as i32 - if lane_reserved { lane } else { 0 };
                let mut heights: Vec<(u64, i32, i32)> = Vec::new(); // (id, h, rel_y)
                let mut total: i32 = sheet.pad_top;
                for (i, b) in t.frozen_blocks().iter().enumerate() {
                    let lh = cache.get(b, widthi, &sheet, &mut gs).height;
                    heights.push((b.id, lh, total));
                    total += lh + gap_after(i, lh);
                }
                let open_rel = total;
                let open_laid = layout_block(t.open_block(), widthi, &sheet, &mut gs);
                let pending_laid = layout_pending(
                    t.pending_line(),
                    &t.open_block().styles,
                    widthi,
                    &sheet,
                    &mut gs,
                );
                let open_h = open_laid.height + pending_laid.height;
                total += open_h + sheet.pad_bottom;
                let overflow = total > h as i32;
                if lane == 0 {
                    // No lane on this sheet: the flag clears so a later
                    // Instrument sheet decides afresh, as the tile's does
                    // (r2 B-F4: a stale reservation laid 8 px narrow forever).
                    lane_reserved = false;
                    break (widthi, heights, total, open_rel, open_laid, pending_laid, open_h);
                }
                if overflow == lane_reserved {
                    break (widthi, heights, total, open_rel, open_laid, pending_laid, open_h);
                }
                // BOUNDED, the lane winning a disagreement (r2 B-F1; the
                // rule and its reasons are at `Tile::render`'s loop).
                if passes >= 2 {
                    if lane_reserved {
                        break (widthi, heights, total, open_rel, open_laid, pending_laid, open_h);
                    }
                    lane_reserved = true;
                    continue;
                }
                lane_reserved = overflow;
            };

            let viewh = h as i32;
            let max_up = (total - viewh).max(0);
            // The selection cursor drags the view (Helix: the view follows
            // the cursor, not the wheel): locate the cursor row's rel_y and
            // adjust scroll_up so it is visible BEFORE anchoring.
            if mode == Mode::Normal {
                if let Some(s) = sel.as_ref() {
                    if let Some(fr) = flat.get(&t, s.cursor) {
                        let fr = s.obj.map_or(fr, |o| run_line(&t, fr, o));
                        let (rel, lh) = if fr.block == usize::MAX {
                            match laid_line_for(&open_laid, fr.item, fr.row) {
                                Some((ly, lh)) => (open_rel + ly, lh),
                                None => (open_rel, open_laid.height.max(1)),
                            }
                        } else if let (Some(b), Some(&(_, bh, rel))) =
                            (t.frozen_blocks().get(fr.block), heights.get(fr.block))
                        {
                            let laid = cache.get(b, widthi, &sheet, &mut gs);
                            match laid_line_for(laid, fr.item, fr.row) {
                                Some((ly, lh)) => (rel + ly, lh),
                                None => (rel, bh.max(1)),
                            }
                        } else {
                            (0, 1)
                        };
                        // The row's distance from the content BOTTOM decides
                        // scroll_up directly: visible iff
                        //   scroll_up <= (total - rel - lh) <= scroll_up + viewh - lh
                        let from_bottom = total - rel - lh;
                        if from_bottom < scroll_up {
                            scroll_up = from_bottom;
                        } else if from_bottom > scroll_up + viewh - lh {
                            scroll_up = from_bottom - (viewh - lh).max(0);
                        }
                    }
                }
            }
            if scroll_up > max_up {
                scroll_up = max_up;
            }
            if scroll_up < 0 {
                scroll_up = 0;
            }
            // Bottom-anchored: the content's bottom sits at the view bottom
            // (raised by scroll_up).
            let y0 = if total <= viewh {
                0
            } else {
                viewh - total + scroll_up
            };

            // The selected rows, for the emit pass of the block they are in. With
            // a run selected and no anchor, the line it is on, as a tile bands it.
            let selected = |bi: usize| {
                let (t, flat, s) = (&t, &flat, sel.as_ref().filter(|_| mode == Mode::Normal));
                let run = s.filter(|s| s.anchor.is_none()).and_then(|s| s.obj);
                let rows = s.map(|s| s.range()).into_iter().flat_map(move |(lo, hi)| flat.within(t, lo, hi));
                rows.filter(move |fr| fr.block == bi).map(move |fr| run.map_or(fr, |o| run_line(t, fr, o)))
            };

            let mut cart = cartoon::Cartoon::new();
            cart.ops.push(cartoon::Op::Clear {
                color: sheet.ground,
            });
            let mut y = y0 + sheet.pad_top;
            frame.clear();
            for (bi, b) in t.frozen_blocks().iter().enumerate() {
                let lh = heights
                    .iter()
                    .find(|(id, _, _)| *id == b.id)
                    .map(|(_, h, _)| *h)
                    .unwrap_or(0);
                frame.push((b.id, y, lh));
                if y + lh >= 0 && y <= viewh {
                    // Bands over the grounds of the block's selected rows, then the text.
                    let laid = cache.get(b, widthi, &sheet, &mut gs);
                    paint_ground(&mut cartoon::Canvas::list(&mut cart), laid, y, &gs);
                    for fr in selected(bi) {
                        if let Some(line) = laid_line_for(laid, fr.item, fr.row) {
                            cart.ops.push(cartoon::Op::Rect {
                                x: 0,
                                y: y + line.0,
                                w: w as u32,
                                h: line.1 as u32,
                                color: sheet.sel_bg,
                            });
                        }
                    }
                    paint_over(&mut cartoon::Canvas::list(&mut cart), laid, y, &mut gs);
                    if let Some(r) = run_mark(mode, sel.as_ref(), &t, &flat, bi, laid) {
                        cart.ops.push(cartoon::Op::Rect {
                            x: r.0,
                            y: y + r.1 + r.3 - sheet.mark_w,
                            w: r.2.max(1) as u32,
                            h: sheet.mark_w as u32,
                            color: sheet.accent,
                        });
                    }
                }
                y += lh + gap_after(bi, lh);
            }
            frame.push((u64::MAX, y, open_h));
            if y + open_h >= 0 && y <= viewh {
                paint_ground(&mut cartoon::Canvas::list(&mut cart), &open_laid, y, &gs);
                for fr in selected(usize::MAX) {
                    if let Some(line) = laid_line_for(&open_laid, fr.item, fr.row) {
                        cart.ops.push(cartoon::Op::Rect {
                            x: 0,
                            y: y + line.0,
                            w: w as u32,
                            h: line.1 as u32,
                            color: sheet.sel_bg,
                        });
                    }
                }
                paint_over(&mut cartoon::Canvas::list(&mut cart), &open_laid, y, &mut gs);
                if let Some(r) = run_mark(mode, sel.as_ref(), &t, &flat, usize::MAX, &open_laid) {
                    cart.ops.push(cartoon::Op::Rect {
                        x: r.0,
                        y: y + r.1 + r.3 - sheet.mark_w,
                        w: r.2.max(1) as u32,
                        h: sheet.mark_w as u32,
                        color: sheet.accent,
                    });
                }
            }
            let py = y + open_laid.height;
            last_open_laid = Some(open_laid);
            render_block(&mut cart, &pending_laid, py, &mut gs);
            // The cursor: a beam at the pending column (Insert ink; Normal
            // renders it hollow-dim -- the mode is visible at a glance).
            let (cx, cy, ch2) = cursor_pos(&pending_laid, t.pending_col(), &sheet);
            let ccol = if mode == Mode::Insert {
                sheet.ink
            } else {
                sheet.dim
            };
            cart.ops.push(cartoon::Op::Rect {
                x: cx,
                y: py + cy,
                w: sheet.mark_w as u32,
                h: ch2.max(sheet.ipx(4)) as u32,
                color: ccol,
            });
            // 7.7: the position indicator, over everything, only while the
            // content overflows (its lane is already reserved).
            if lane_reserved {
                let scroll = (total - viewh) - scroll_up;
                if let Some((x, y, tw, th)) =
                    halcyond::indicator::thumb_rect(w as i32, 0, viewh, total, scroll, &sheet)
                {
                    cart.ops.push(cartoon::Op::Rect {
                        x,
                        y,
                        w: tw as u32,
                        h: th as u32,
                        color: sheet.inst.dim,
                    });
                }
            }

            let px = surf.pixels();
            cartoon::execute(
                &cart,
                &gs.packer.store,
                &cart.blobs,
                px,
                w,
                None,
            );
            match surf.present(None) {
                Ok(()) => {
                    presents.landed();
                    if !announced {
                        announced = true;
                        let (cell_w, cell_h, _) = gs.mono_cell();
                        say!(
                            "halcyond: console up {}x{} px (rich transcript; mono grid {}x{})",
                            w,
                            h,
                            (w as i32 / cell_w).max(1),
                            (h as i32 / cell_h).max(1)
                        );
                    }
                }
                Err(TapError::Gone) => {
                    console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                    continue 'pass;
                }
                Err(_) => {
                    // A dropped frame, never death (#31); the next pass
                    // re-renders. A live-stream-but-never-presents wedge
                    // is the backstop below.
                    dirty = true;
                    if presents.failed(monotonic_ns()) {
                        say!(
                            "halcyond: {} consecutive present failures; exiting",
                            presents.fails()
                        );
                        return 1;
                    }
                }
            }
        }

        // (0d) H-3b-3: the chrome. Only once the console is up (first-
        // present-wins scanout: chrome never precedes it), then on every
        // relayout; the pump is per pass (FRAME never queues, CONFIGURE
        // coalesces, so this is cheap when idle).
        if announced {
            if chrome.pump(&sheet, &mut gs) {
                relayout = true;
            }
            // HALCYON-INSTRUMENT 9.1 / 6.5 / 14.9: the header actions, each a
            // pane verb on the console renderer's conn (the renderer acts
            // anywhere -- the environment's authority). The console never
            // spawns into an empty pane, so the placard offers no action.
            for a in chrome.take_actions() {
                match a {
                    ChromeAction::Focus(id) => {
                        if chromeset::pane_verb(troot, id, "focus") {
                            relayout = true;
                        }
                    }
                    ChromeAction::Close { id, count } => {
                        if count <= 1 {
                            say!("halcyond: final tile is protected (pane {})", id);
                            status.notify("FINAL TILE IS PROTECTED", true);
                        } else if Some(id) == chrome.own_pane() && t.running() {
                            // HALCYON-INSTRUMENT 14.5 (I-7): a running console
                            // asks before closing; the close runs on the
                            // dialog's `close` tag.
                            let name = halcyond::chrome::console_name();
                            let cmd = halcyond::rail::sanitise_cmd(t.last_command().unwrap_or(""));
                            pending_close = Some((id, count, true));
                            if !menus.open_dialog(halcyond::dialog::Dialog::close_running(&name, &cmd), &sheet, &mut gs) {
                                // The confirmation surface could not be minted:
                                // refuse rather than close a RUNNING console
                                // unasked (14.5 (i)); retry once a surface frees.
                                pending_close = None;
                                status.notify("CANNOT CONFIRM CLOSE -- TRY AGAIN", true);
                            }
                        } else if chromeset::pane_verb(troot, id, "close") {
                            relayout = true;
                        }
                    }
                    ChromeAction::Menu { id, count, x, y } => {
                        let name = if Some(id) == chrome.own_pane() {
                            halcyond::chrome::console_name()
                        } else {
                            chromeset::read_file(troot, &alloc::format!("pane/{}/tag", id))
                                .map(|s| alloc::string::String::from(s.trim()))
                                .unwrap_or_default()
                        };
                        menus.open(tile_menu(id, &name, count, false), x, y, (x, y, 0, 0), &sheet, &mut gs);
                    }
                    ChromeAction::OpenShell(_) => {}
                }
            }
            if t.cwd() != trail_painted {
                relayout = true;
            }
            // The console tile's word on itself (HALCYON-VISUAL 4.1): its
            // program as the strip's name, its working directory as the
            // trail; under Instrument its command facts too (the header's
            // metadata). Captured by value: the reconcile borrows the chrome
            // set.
            let describe = {
                let own = chrome.own_pane();
                let cwd = alloc::string::String::from(t.cwd());
                let running = t.running();
                let last_exit = t.last_exit_code();
                move |id: u32| {
                    (Some(id) == own).then(|| Described {
                        name: halcyond::chrome::console_name(),
                        trail: cwd.clone(),
                        fate: halcyond::chrome::Fate::Live,
                        running,
                        last_exit,
                        dirty: false,
                    })
                }
            };
            if relayout {
                relayout = false;
                chrome.reconcile(troot, surf.id, &sheet, &mut gs, &describe, false, &[]);
                trail_painted = alloc::string::String::from(t.cwd());
                hints = hints_from_chords(&chromeset::read_file(troot, "chords").unwrap_or_default());
            }
            // The status bar's mint retry, UNCONDITIONALLY (TY-6 F8; it
            // was inside the `relayout` arm above): a session taking the
            // display's bar refuses this console's mint, and the console
            // is not reliably fanned a relayout when the session ends --
            // its own surface can hold one full-display rect across the
            // whole session. Free while the bar is up (`rearm` returns at
            // once), one refused mint per pass while it is down.
            status.rearm();
            // The status feed: tell the compositor the console tile's last
            // exit (it draws the live hairline + shadow from it; the strip
            // re-reads it on the reconcile below). Rides the console
            // surface's own conn -- the gate reads the CONN's peer, and
            // this process holds the renderer role. Display-only: a refusal
            // drops this exit (said once) and the next exit mark retries.
            if let (Some(code), Some(pane)) = (pending_exit, chrome.own_pane()) {
                let st = if code == 0 { "ok" } else { "err" };
                pending_exit = None;
                match surf.global_ctl(&alloc::format!("tag {} status {}", pane, st)) {
                    Ok(()) => chrome.reconcile(troot, surf.id, &sheet, &mut gs, &describe, false, &[]),
                    Err(e) => {
                        if !status_refusal_said {
                            status_refusal_said = true;
                            say!("halcyond: tag status refused {:?}; the live-tile key lags until the next exit", e);
                        }
                    }
                }
            }
            // (0d') H-3d: the status bar. Minted once the console is up
            // (never before it: first-present-wins), pumped per pass; its
            // model is re-derived per pass from the sources -- the focused
            // leaf's name + status (the last reconcile), the console's
            // directory + running-or-last command (the transcript), the
            // minute -- and painted only on a change.
            status.ensure(&sheet);
            status.pump();
            let notice = status.notice();
            let sm = statusset::model_from(
                chrome.focused(),
                chrome.own_pane(),
                t.cwd(),
                t.last_command(),
                t.last_exit_code(),
                notice,
                t.running(),
                chrome.pane_count(),
                chrome.workspaces(),
                hints.clone(),
            );
            status.refresh(&sm, &sheet, &mut gs);
            // HALCYON-INSTRUMENT 8.1: the top rail -- its context is the
            // focused tile's directory and name (the console's own, or
            // another leaf's tag), the theme in force, the minute; its
            // buttons act here as the renderer (pane ctl), the picker and
            // the help say what they are not yet.
            rail.rearm();
            let _ = rail.ensure(&sheet);
            let _ = rail.pump(&sheet, &mut gs);
            let (cwd, title) = match chrome.focused() {
                Some((id, _, _)) if Some(*id) == chrome.own_pane() => {
                    (alloc::string::String::from(t.cwd()), halcyond::chrome::console_name())
                }
                Some((_, name, _)) => (alloc::string::String::new(), name.clone()),
                None => (alloc::string::String::new(), alloc::string::String::new()),
            };
            let (hour, minute) = statusset::clock_hm();
            let rm = RailModel {
                cwd,
                title,
                theme: theme_name.clone(),
                hour,
                minute,
                ..RailModel::empty()
            };
            rail.refresh(&rm, &sheet, &mut gs);
            for a in rail.take_actions() {
                match a {
                    railset::RailAction::SplitH | railset::RailAction::SplitV => {
                        let verb = if a == railset::RailAction::SplitH { "split h" } else { "split v" };
                        if let Some((id, _, _)) = chrome.focused() {
                            if chromeset::pane_verb(troot, *id, verb) {
                                relayout = true;
                            } else {
                                status.notify("SPLIT REFUSED", true);
                            }
                        }
                    }
                    railset::RailAction::Reset => {
                        // 9.5 / 14.5 (I-7): RESET asks first; the plan runs on
                        // the dialog's `reset` tag (the menu-service arm).
                        if !menus.open_dialog(halcyond::dialog::Dialog::reset(), &sheet, &mut gs) {
                            status.notify("RESET REFUSED", true);
                        }
                    }
                    railset::RailAction::Theme { x, y } => {
                        // 9.4 (I-7): open the picker at the control's anchor.
                        let gallery = session::read_gallery();
                        if gallery.is_empty() {
                            say!("halcyond: no gallery themes to pick");
                            status.notify("NO THEMES", true);
                        } else {
                            let picker = halcyond::picker::Picker::build(gallery, &current_theme_id);
                            menus.open_picker(picker, x, y, &sheet, &mut gs);
                        }
                    }
                    railset::RailAction::Help => {
                        // 9.5 (I-7b): the keyboard reference, its rows read
                        // from the compositor's `chords` file so they name
                        // the bindings in force, never a literal.
                        let text = chromeset::read_file(troot, "chords").unwrap_or_default();
                        let h = halcyond::help::Help::from_chords(&text);
                        if h.rows.is_empty() {
                            say!("halcyond: no chords published -- no reference to show");
                            status.notify("NO CHORDS PUBLISHED", true);
                        } else {
                            menus.open_help(h, &sheet, &mut gs);
                        }
                    }
                    railset::RailAction::CloseFocused(id) => {
                        // 9.5 / 14.5 / 6.5 (I-7b): Super+Q, delivered here so
                        // a running job can be asked about. NO final-tile
                        // protection (6.5): the chord is the structural act.
                        // The console seat knows only its OWN pane's job.
                        if Some(id) == chrome.own_pane() && t.running() {
                            let name = halcyond::chrome::console_name();
                            let cmd = halcyond::rail::sanitise_cmd(t.last_command().unwrap_or(""));
                            pending_close = Some((id, 0, false));
                            if !menus.open_dialog(halcyond::dialog::Dialog::close_running(&name, &cmd), &sheet, &mut gs) {
                                pending_close = None;
                                status.notify("CANNOT CONFIRM CLOSE -- TRY AGAIN", true);
                            }
                        } else if chromeset::pane_verb(troot, id, "close") {
                            relayout = true;
                        }
                    }
                    railset::RailAction::ForgetHistory(id) => {
                        // HALCYON 14.13 / HALCYON-INSTRUMENT 9.3 (TC-1b):
                        // Super+K. The console seat hosts only its own pane;
                        // any other id is said and dropped. A byte-fed
                        // console has no span ring and no grid: everything
                        // still live is the pending line, whose tables the
                        // open block keeps, so no husk is owed.
                        if Some(id) == chrome.own_pane() {
                            t.forget(&alloc::collections::BTreeSet::new());
                            // The last frame's geometry places what is gone.
                            frame.clear();
                            last_open_laid = None;
                            dirty = true;
                            say!("halcyond: history of pane {} forgotten", id);
                        } else {
                            say!("halcyond: history chord for pane {} -- not hosted here, dropped", id);
                        }
                    }
                    railset::RailAction::Workspaces { x, y } => {
                        // The console shows ONE workspace by design
                        // (HALCYON-WORKSPACES section 4), so the list is the
                        // single-number literal rather than a feed -- stated
                        // here because "hardcoded to one" is exactly what
                        // round 1 F6 found wrong on the SESSION side, and the
                        // two cases must not be confused again.
                        menus.open(workspace_menu(&[1], 0), x, y, (x, y, 0, 0), &sheet, &mut gs);
                    }
                    // S4: `n` is already the workspace NUMBER (railset maps the
                    // chip's position through the model's list), so it is said
                    // as-is. The console does not act on it -- it renders one
                    // workspace.
                    railset::RailAction::Workspace(n) => say!("halcyond: workspace {} is active", n as u32),
                    railset::RailAction::ChipsScroll(_) => {}
                }
            }
        }

        // (0e) H-3c: the menu. A choice closes it from this side and types
        // the expanded command into the console (the tag line's "executes
        // typed text" -- the gesture is the choice); the compositor's own
        // dismiss (Esc / click-away / a chord) arrives as a closed stream.
        // While a menu is up `MenuSet::service` drains the menu's events
        // NON-blockingly off the one shared ring (the H-3c-2 event set);
        // the loop's unified poll wakes for them like the console's own.
        match menus.service(&sheet, &mut gs) {
            menuset::MenuEvent::Chosen(Action::Command(cmd)) => {
                menus.close();
                say!("halcyond: menu ran: {}", cmd);
                mode = Mode::Insert;
                sel = None;
                scroll_up = 0;
                dirty = true;
                // ^E ^U first (SA-8): ut's line editor takes them as
                // CursorEnd + KillToStart, so a half-typed draft moves to the
                // kill buffer (^Y restores it) instead of being run INTO --
                // `echo fo` + the verb typed `echo fols -l ...`. A canonical
                // reader sees VKILL; a raw-mode program sees two keys, as it
                // would from the keyboard.
                feed_pending.extend_from_slice(b"\x05\x15");
                feed_pending.extend_from_slice(cmd.as_bytes());
                feed_pending.push(b'\n');
                feed_drain(feed, &mut feed_pending, &mut feed_dropped, &mut feed_logged);
            }
            menuset::MenuEvent::Chosen(Action::Internal(act)) if act.starts_with("workspace ") => {
                // HALCYON-INSTRUMENT 14.1: the workspace list's choice -- one
                // workspace exists, and it is the active one.
                menus.close();
                say!("halcyond: workspace {} is active", act["workspace ".len()..].trim());
                dirty = true;
            }
            menuset::MenuEvent::Chosen(Action::Internal(act)) if act.starts_with("tile ") => {
                // HALCYON-INSTRUMENT 14.9: the tile verb menu's choice --
                // `tile close <id>` under the final-tile rule; a restart has
                // no meaning for the console's own tile.
                menus.close();
                let mut it = act["tile ".len()..].split_ascii_whitespace();
                match (it.next(), it.next().and_then(|v| v.parse::<u32>().ok())) {
                    (Some("close"), Some(id)) => {
                        let count = chromeset::read_file(troot, "layout")
                            .map(|l| {
                                halcyond::chrome::parse_tree(&l)
                                    .iter()
                                    .find(|x| x.leaf.id == id)
                                    .map_or(1, |x| x.count)
                            })
                            .unwrap_or(1);
                        if count <= 1 {
                            say!("halcyond: final tile is protected (pane {})", id);
                            status.notify("FINAL TILE IS PROTECTED", true);
                        } else if chromeset::pane_verb(troot, id, "close") {
                            relayout = true;
                        }
                    }
                    (Some(verb), Some(id)) => say!("halcyond: tile {} {} is not available here", verb, id),
                    _ => say!("halcyond: malformed tile action {}", act),
                }
                dirty = true;
            }
            menuset::MenuEvent::Chosen(Action::Internal(act)) => {
                // THE GATE's lever (test builds only, the #880 strip class):
                // freeze this renderer with the menu still up -- a wedged
                // owner holding a modal. The compositor must dismiss it and
                // restore input routing on its own; when this loop wakes, the
                // menu's stream is dead and the console's queue holds what
                // was typed meanwhile.
                #[cfg(feature = "test-mode")]
                {
                    match act
                        .strip_prefix("#wedge ")
                        .and_then(|v| v.trim().parse::<u64>().ok())
                    {
                        Some(ms) => {
                            say!("halcyond: wedge-test: frozen {} ms with the menu up", ms);
                            let _ = sleep(Duration::from_millis(ms));
                            say!("halcyond: wedge-test: woke");
                        }
                        None => say!("halcyond: unknown internal action {}", act),
                    }
                }
                #[cfg(not(feature = "test-mode"))]
                say!(
                    "halcyond: internal action {} ignored (production build)",
                    act
                );
            }
            menuset::MenuEvent::ThemeChosen(id) => {
                // HALCYON-INSTRUMENT 9.4 (I-7): the console seat applies the
                // theme live and persists NOTHING (no user home here; the
                // system word is the bake's) -- it says so.
                menus.close();
                match session::gallery_bundle(&id, sheet.bundle().profile) {
                    Some((newb, name)) if session::push_theme(&ring, &newb) => {
                        // 9.4 (b): the seat moves only on an ACCEPTED push, so
                        // the chrome and the panes cannot disagree.
                        let old_term = sheet.theme.terminal;
                        let gen = sheet.gen + 1;
                        sheet = sheet_for(&newb, sheet.scale, sheet.display_w);
                        sheet.gen = gen;
                        gs.set_smooth(sheet.smooth_mem);
                        gs.set_kerning(sheet.kerning);
                        // The console renders its own Transcript directly (no
                        // pts host to re-emit): re-theme it in place.
                        t.remap_palette(old_term, sheet.theme.terminal);
                        cache.clear();
                        frame.clear();
                        last_open_laid = None;
                        chrome.invalidate();
                        status.invalidate();
                        rail.invalidate();
                        dirty = true;
                        current_theme_id = id.clone();
                        theme_name = if name.is_empty() {
                            alloc::string::String::from("built-in")
                        } else {
                            name
                        };
                        say!("halcyond: theme {} applied (console; not persisted)", id);
                        status.notify(&alloc::format!("THEME \u{b7} {} (NOT SAVED)", theme_name.to_uppercase()), true);
                    }
                    Some(_) => {
                        say!("halcyond: theme {} refused by the compositor -- keeping the current", id);
                        status.notify("THEME REFUSED", true);
                        dirty = true;
                    }
                    None => {
                        say!("halcyond: theme {} refused (no gallery file)", id);
                        status.notify("THEME REFUSED", true);
                        dirty = true;
                    }
                }
            }
            menuset::MenuEvent::Dialog(tag) => {
                menus.close();
                match tag.as_str() {
                    "reset" => {
                        let plan = chromeset::read_file(troot, "layout")
                            .map(|l| reset_plan(&l))
                            .unwrap_or_default();
                        say!("halcyond: reset: {} verb(s)", plan.len());
                        let planned = plan.len();
                        let mut landed = 0usize;
                        let mut budget = chromeset::VerbBudget::pass();
                        for (id, verb) in plan {
                            if chromeset::pane_verb_in(troot, id, &verb, &mut budget) {
                                relayout = true;
                                landed += 1;
                            }
                        }
                        if planned == 0 || landed == planned {
                            status.notify("LAYOUT RESET", false);
                        } else if landed > 0 {
                            status.notify("LAYOUT RESET (PARTIAL)", true);
                        } else {
                            status.notify("RESET REFUSED", true);
                        }
                    }
                    "close" => {
                        if let Some((id, _, protected)) = pending_close.take() {
                            // Re-derive at resolution, not the snapshot taken when
                            // the dialog opened: the final-tile protection must
                            // hold against the CURRENT tree. Super+Q carries no
                            // such protection (6.5): it is the structural act.
                            if protected && session::tile_count(troot, id) <= 1 {
                                status.notify("FINAL TILE IS PROTECTED", true);
                            } else if chromeset::pane_verb(troot, id, "close") {
                                relayout = true;
                            }
                        }
                    }
                    _ => pending_close = None,
                }
                dirty = true;
            }
            menuset::MenuEvent::HelpClosed => {
                // The reference's own x (or Enter / Space): this side
                // dismisses, and the transcript under it repaints.
                menus.close();
                say!("halcyond: help closed");
                dirty = true;
            }
            menuset::MenuEvent::Closed => {
                pending_close = None;
                dirty = true;
            }
            menuset::MenuEvent::None => {}
        }

        // (1) The next event. Bounded wait while input is held (the
        // held-feed discipline's pace); otherwise the console's queue, and
        // when it is empty a wait on the RING -- any surface's event wakes
        // it (a tile's CONFIGURE, a menu key), after which this pass may
        // find the console's queue still empty and simply run the pumps.
        let mut ev = if wait_is_bounded(feed_pending.len()) {
            match surf.poll_event() {
                Ok(next) => {
                    if next.is_none() {
                        let _ = sleep(Duration::from_millis(FEED_RETRY_MS));
                    }
                    next
                }
                Err(TapError::Gone) => {
                    console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                    continue 'pass;
                }
                Err(_) => {
                    say!("halcyond: event stream ended; exiting");
                    return 1;
                }
            }
        } else {
            match surf.poll_event() {
                Ok(Some(e)) => Some(e),
                Ok(None) => {
                    // KT-1.5b-i: block in ONE poll over the SQPOLL ring AND
                    // the console mirror, so shell output wakes us at once
                    // instead of at the next compositor frame tick (the
                    // frame-coupled console latency). The ring's kthread
                    // drives the session reader and posts CQEs off-thread, so
                    // poll(ring_fd) reports POLLIN for any surface's event
                    // (console / tile / menu) exactly as the old ring.wait()
                    // woke on any completion; timeout -1 blocks indefinitely,
                    // matching it. A console-only wake leaves this surface's
                    // queue empty (take_event -> None); step (2) drains the
                    // console and the top re-renders.
                    let mut waitfds: Vec<TPollFd> = Vec::with_capacity(3 + 4);
                    waitfds.push(TPollFd {
                        fd: ring.poll_fd(),
                        events: T_POLLIN,
                        revents: 0,
                    });
                    waitfds.push(TPollFd {
                        fd: drain as i32,
                        events: T_POLLIN,
                        revents: 0,
                    });
                    // I-47: the place channel (listener + live conns) joins the
                    // wait, so an inline `view`'s write wakes the loop at once.
                    if let Some(p) = places.as_ref() {
                        p.push_fds(&mut waitfds);
                    }
                    let nfds = waitfds.len();
                    let clock = statusset::clock_timeout_ms();
                    let timeout = libhalcyon::motion::fold_timeout(clock, status.notice_timeout_ms());
                    let timeout = if places.as_ref().is_some_and(|p| p.runnable()) { 0 } else { timeout };
                    // FRAME is opt-in (TAPESTRY 18.4) and halcyond arms none,
                    // so no tick re-runs the pass: an event this poll's pump
                    // filed for a menu, chrome tile, bar or rail the last pass
                    // already drained (the ring fd no longer shows it), or a
                    // notice raised after the bar's refresh, gets one now.
                    let timeout = if ring.take_stranded() || (announced && status.notice_owed()) {
                        0
                    } else {
                        timeout
                    };
                    if unsafe { t_poll(waitfds.as_mut_ptr(), nfds, timeout) } < 0 {
                        say!("halcyond: unified poll failed; exiting");
                        return 1;
                    }
                    match surf.poll_event() {
                        Ok(next) => next,
                        Err(TapError::Gone) => {
                            console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                            continue 'pass;
                        }
                        Err(_) => {
                            say!("halcyond: event stream ended; exiting");
                            return 1;
                        }
                    }
                }
                Err(TapError::Gone) => {
                    console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                    continue 'pass;
                }
                Err(_) => {
                    say!("halcyond: event stream ended; exiting");
                    return 1;
                }
            }
        };
        while let Some(e) = ev {
            match e.kind {
                TEV_KEY => {
                    if e.value >= 1 {
                        if mode == Mode::Normal {
                            // Keep the flat list current before acting: new
                            // output during Normal mode moves the rows.
                            halcyond::select::refresh(&t, None, &mut flat, &mut flat_seq, sel.as_mut());
                            let page_rows = ((h as i32 / gs.mono_cell().1) / 2).max(1);
                            let act = normal_key(e.code, e.rune);
                            match act {
                                NormalAct::ScrollLines(n) => {
                                    // The cursor moves; the view follows at
                                    // render (Helix, not a scroll wheel).
                                    if let Some(s) = sel.as_mut() {
                                        s.mv(-n, flat.len());
                                    }
                                    dirty = true;
                                }
                                NormalAct::ScrollHalfPage(n) => {
                                    if let Some(s) = sel.as_mut() {
                                        s.mv(-n * page_rows, flat.len());
                                    }
                                    dirty = true;
                                }
                                NormalAct::Top => {
                                    if let Some(s) = sel.as_mut() {
                                        s.go(0);
                                    }
                                    dirty = true;
                                }
                                NormalAct::Bottom => {
                                    if let Some(s) = sel.as_mut() {
                                        s.go(flat.len().saturating_sub(1));
                                    }
                                    dirty = true;
                                }
                                NormalAct::ToggleSelect if e.value == 1 => {
                                    if let Some(s) = sel.as_mut() {
                                        s.toggle_anchor();
                                    }
                                    dirty = true;
                                }
                                NormalAct::Yank => {
                                    if let Some(s) = sel.as_ref() {
                                        let text = s.yank(&t, &flat);
                                        yank_buf.clear();
                                        yank_buf.extend_from_slice(text.as_bytes());
                                        say!("halcyond: yanked {} bytes", yank_buf.len());
                                    }
                                    if let Some(s) = sel.as_mut() {
                                        s.anchor = None;
                                    }
                                    dirty = true;
                                }
                                NormalAct::Paste if e.value == 1 => {
                                    // Paste = type the register into the
                                    // prompt: back to Insert, re-anchored.
                                    mode = Mode::Insert;
                                    sel = None;
                                    scroll_up = 0;
                                    if !yank_buf.is_empty() {
                                        feed_pending.extend_from_slice(&yank_buf);
                                        feed_drain(
                                            feed,
                                            &mut feed_pending,
                                            &mut feed_dropped,
                                            &mut feed_logged,
                                        );
                                    }
                                    dirty = true;
                                }
                                NormalAct::Collapse => {
                                    if let Some(s) = sel.as_mut() {
                                        s.anchor = None;
                                    }
                                    dirty = true;
                                }
                                NormalAct::ToInsert => {
                                    mode = Mode::Insert;
                                    sel = None;
                                    scroll_up = 0;
                                    dirty = true;
                                }
                                NormalAct::NextRun | NormalAct::PrevRun => {
                                    // H-3c: step the obj-run selection
                                    // (across rows); the view follows.
                                    let fwd = act == NormalAct::NextRun;
                                    if let Some(s) = sel.as_mut() {
                                        if let Some((row, obj)) =
                                            step_run(&t, &flat, s.cursor, s.obj, fwd)
                                        {
                                            s.cursor = row;
                                            s.anchor = None;
                                            s.obj = Some(obj);
                                        }
                                    }
                                    dirty = true;
                                    // Test builds: say the selected run's
                                    // CURRENT display rect + the mono row
                                    // height -- the lever's click leg aims
                                    // at it (this line itself scrolls the
                                    // transcript by one such row; the
                                    // witness subtracts it).
                                    #[cfg(feature = "test-mode")]
                                    {
                                        let at = sel.as_ref().and_then(|s| {
                                            flat.get(&t, s.cursor).map(|fr| (fr, s.obj))
                                        });
                                        if let Some((fr, Some(obj))) = at {
                                            let fr = run_line(&t, fr, obj);
                                            let key = if fr.block == usize::MAX {
                                                Some(u64::MAX)
                                            } else {
                                                t.frozen_blocks().get(fr.block).map(|b| b.id)
                                            };
                                            let by = key.and_then(|k| {
                                                frame.iter().find(|f| f.0 == k).map(|f| f.1)
                                            });
                                            let rect = if fr.block == usize::MAX {
                                                last_open_laid
                                                    .as_ref()
                                                    .and_then(|l| run_rect(l, fr.item, fr.row, obj))
                                            } else {
                                                t.frozen_blocks().get(fr.block).and_then(|b| {
                                                    let laid =
                                                        cache.get(b, w as i32, &sheet, &mut gs);
                                                    run_rect(laid, fr.item, fr.row, obj)
                                                })
                                            };
                                            if let (Some(by), Some((rx, ry, rw, rh))) = (by, rect) {
                                                let (gx, gy) = chrome
                                                    .own_pane()
                                                    .and_then(|id| {
                                                        chromeset::read_file(
                                                            troot,
                                                            &alloc::format!("pane/{}/geometry", id),
                                                        )
                                                    })
                                                    .and_then(|s| halcyond::chrome::parse_rect(&s))
                                                    .map(|r| (r.0 as i32, r.1 as i32))
                                                    .unwrap_or((0, 0));
                                                say!(
                                                    "halcyond: run at {} {} {} {} rowh {}",
                                                    gx + rx,
                                                    gy + by + ry,
                                                    rw,
                                                    rh,
                                                    gs.mono_cell().1
                                                );
                                            }
                                        }
                                    }
                                }
                                NormalAct::Act if e.value == 1 => {
                                    // H-3c: the verb menu for the selected
                                    // run (the row's first when none is; in
                                    // a `pre` that one is only selected),
                                    // anchored under the run as the last
                                    // frame laid it.
                                    let at = sel
                                        .as_ref()
                                        .and_then(|s| flat.get(&t, s.cursor).map(|fr| (fr, s.obj)));
                                    if let Some((fr, cur)) = at {
                                        let to_act = run_to_act(&t, fr, cur, || runs_on_row(&t, fr));
                                        // Nothing to act on is said in test
                                        // builds: a silent no-op is not a
                                        // diagnosable outcome on a lever run.
                                        #[cfg(feature = "test-mode")]
                                        if to_act.is_none() {
                                            say!("halcyond: act: no obj run on row {}/{} (block {} item {})",
                                                 sel.as_ref().map_or(0, |s| s.cursor), flat.len(), fr.block, fr.item);
                                        }
                                        if let Some((obj, _)) = to_act {
                                            if let Some(s) = sel.as_mut() {
                                                s.obj = Some(obj);
                                            }
                                            dirty = true;
                                        }
                                        #[cfg(feature = "test-mode")]
                                        if let Some((obj, false)) = to_act {
                                            say!("halcyond: act: selects obj {} of a pre", obj);
                                        }
                                        if let Some((obj, true)) = to_act {
                                            let fr = run_line(&t, fr, obj);
                                            let key = if fr.block == usize::MAX {
                                                Some(u64::MAX)
                                            } else {
                                                t.frozen_blocks().get(fr.block).map(|b| b.id)
                                            };
                                            let by = key.and_then(|k| {
                                                frame.iter().find(|f| f.0 == k).map(|f| f.1)
                                            });
                                            let rect = if fr.block == usize::MAX {
                                                last_open_laid
                                                    .as_ref()
                                                    .and_then(|l| run_rect(l, fr.item, fr.row, obj))
                                            } else {
                                                match t.frozen_blocks().get(fr.block) {
                                                    Some(b) => {
                                                        let laid =
                                                            cache.get(b, w as i32, &sheet, &mut gs);
                                                        run_rect(laid, fr.item, fr.row, obj)
                                                    }
                                                    None => None,
                                                }
                                            };
                                            #[cfg(feature = "test-mode")]
                                            if by.is_none() || rect.is_none() {
                                                say!("halcyond: act: obj {} unplaced (frame-y {:?} rect {:?})", obj, by, rect);
                                            }
                                            if let (Some(by), Some((rx, ry, rw, rh))) = (by, rect) {
                                                if let Some((ty, refv)) = obj_of(&t, fr.block, obj)
                                                {
                                                    let model = build_menu(&rules, ty, refv);
                                                    summon(
                                                        troot,
                                                        chrome.own_pane(),
                                                        &mut menus,
                                                        model,
                                                        rx,
                                                        // A key typed ahead of the frame
                                                        // that brings the run into view.
                                                        (by + ry + rh).clamp(0, h as i32),
                                                        (rx, by + ry, rw, rh),
                                                        &sheet,
                                                        &mut gs,
                                                    );
                                                }
                                            }
                                        }
                                    }
                                }
                                // An autorepeat of a one-shot is not another
                                // press: the press acted (a held Enter would
                                // re-summon the menu at the repeat rate -- the
                                // H-3c-2 round F6); movement keys repeat.
                                NormalAct::None
                                | NormalAct::Act
                                | NormalAct::Paste
                                | NormalAct::ToggleSelect => {}
                            }
                        } else if e.rune == 0x1b {
                            // Esc enters Normal (the Helix-modal boundary;
                            // full-screen ESC consumers live in raw-VT
                            // panes, H-3). The cursor starts on the newest
                            // row -- of everything printed so far: the
                            // console mirror is drained FIRST, so output the
                            // shell has already written (and the user has
                            // seen on any other path) is in the rows the
                            // cursor lands on. Keys are serviced before the
                            // drain within a pass; without this, an Esc sent
                            // right after a command's output froze the view
                            // one command behind (the H-3c lever caught it).
                            drain_console(
                                drain,
                                &mut t,
                                &mut drainbuf,
                                &mut drain_eof,
                                &mut pending_exit,
                            );
                            mode = Mode::Normal;
                            flat_seq = t.seq;
                            flat = Rows::of(&t, 0);
                            sel = Some(halcyond::select::Sel::at_end(
                                flat.len(),
                                halcyond::select::Stamp::of(&t, &flat),
                            ));
                            dirty = true;
                        } else {
                            keybuf.clear();
                            key_bytes(e.code, e.value, e.rune, &mut keybuf);
                            if !keybuf.is_empty() {
                                feed_pending.extend_from_slice(&keybuf);
                                feed_drain(
                                    feed,
                                    &mut feed_pending,
                                    &mut feed_dropped,
                                    &mut feed_logged,
                                );
                            }
                        }
                    }
                }
                TEV_PTR_MOVE => {
                    ptr = (
                        (e.value >> 16) as u16 as i32,
                        (e.value & 0xffff) as u16 as i32,
                    );
                }
                TEV_PTR_BTN => {
                    // H-3c click-a-path (HALCYON.md 5/6): a left press on an
                    // obj run's glyphs -- as the last frame laid them --
                    // opens its verb menu at the pointer.
                    if e.code == BTN_LEFT && e.value == 1 {
                        #[cfg(feature = "test-mode")]
                        let mut opened: Option<alloc::string::String> = None;
                        let hit = frame
                            .iter()
                            .find(|f| ptr.1 >= f.1 && ptr.1 < f.1 + f.2)
                            .copied();
                        if let Some((id, by, _)) = hit {
                            let block = if id == u64::MAX {
                                Some(usize::MAX)
                            } else {
                                t.frozen_blocks().iter().position(|b| b.id == id)
                            };
                            let found = match block {
                                Some(usize::MAX) => last_open_laid.as_ref().and_then(|l| {
                                    hit_run(l, ptr.0, ptr.1 - by)
                                        .map(|(i, r, o)| (i, r, o, run_rect(l, i, r, o)))
                                }),
                                Some(bi) => match t.frozen_blocks().get(bi) {
                                    Some(b) => {
                                        let laid = cache.get(b, w as i32, &sheet, &mut gs);
                                        hit_run(laid, ptr.0, ptr.1 - by)
                                            .map(|(i, r, o)| (i, r, o, run_rect(laid, i, r, o)))
                                    }
                                    None => None,
                                },
                                None => None,
                            };
                            if let (Some(bi), Some((_, _, obj, Some((rx, ry, rw, rh))))) =
                                (block, found)
                            {
                                if let Some((ty, refv)) = obj_of(&t, bi, obj) {
                                    #[cfg(feature = "test-mode")]
                                    {
                                        opened = Some(alloc::format!("{} {}", ty, refv));
                                    }
                                    let model = build_menu(&rules, ty, refv);
                                    summon(
                                        troot,
                                        chrome.own_pane(),
                                        &mut menus,
                                        model,
                                        ptr.0,
                                        ptr.1,
                                        (rx, by + ry, rw, rh),
                                        &sheet,
                                        &mut gs,
                                    );
                                }
                            }
                        }
                        // The receiver's witness: the compositor says
                        // nothing for a press it delivers to content, and
                        // this says after the hit test, so it cannot move
                        // the rows the press addressed.
                        #[cfg(feature = "test-mode")]
                        say!(
                            "halcyond: click at {},{} -> {}",
                            ptr.0,
                            ptr.1,
                            opened.as_deref().unwrap_or("no run")
                        );
                    }
                }
                TEV_CLOSE => {
                    say!("halcyond: CLOSE received; exiting");
                    return 0;
                }
                TEV_CONFIGURE => {
                    match surf.handle_configure(&e) {
                        // The same size asked for again, or another that was declined.
                        Ok(false) | Err(TapError::NoRoom) => {
                            dirty = true;
                            relayout = true; // a structural relayout fanned it
                        }
                        Ok(true) => {
                            w = surf.w as usize;
                            h = surf.h as usize;
                            // Width changed: every cached layout is stale
                            // by key; drop them wholesale (the reflow
                            // E2E's moment).
                            cache.clear();
                            report_winsize(consctl, w, h, &gs);
                            dirty = true;
                            relayout = true;
                        }
                        Err(TapError::Busy) => {}
                        Err(TapError::Gone) => {
                            console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                            continue 'pass;
                        }
                        Err(e2) => {
                            say!("halcyond: reweave failed {:?}; exiting", e2);
                            return 1;
                        }
                    }
                }
                TEV_FOCUS => {
                    // H-3b-3: focus moved onto or off the console -- the
                    // tag bars re-key; re-read the layout next pass.
                    relayout = true;
                }
                _ => {}
            }
            ev = match surf.poll_event() {
                Ok(next) => next,
                Err(TapError::Gone) => {
                    console = console_gone(&ring, &mut chrome, &mut menus, &mut status, &mut rail);
                    continue 'pass;
                }
                Err(_) => {
                    say!("halcyond: event stream ended; exiting");
                    return 1;
                }
            };
        }

        // (2) The drain, non-blocking, bounded per pass.
        drain_console(
            drain,
            &mut t,
            &mut drainbuf,
            &mut drain_eof,
            &mut pending_exit,
        );

        // (2b) I-47: service the inline-media place channel + inject any
        // completed rasters into the transcript. One non-blocking pass per loop
        // (cheap when idle); a completed image bumps t.seq, so the top-of-loop
        // render shows it next pass -- the same one-pass latency as the drain.
        // The place cap tracks the live atlas (F4): recomputed from the
        // current display-scaled atlas bound so a large scanout shrinks the
        // place footprint instead of OOMing the shared heap.
        if serve_places(&mut places, place_cap_for(gs.evict_pages()), mode, &mut t,
                        &mut flat, &mut flat_seq, &mut sel, &mut placed_quiet) {
            dirty = true;
        }
    }
}

/// One non-blocking pass of the inline-media place channel: each completed
/// raster freezes into the transcript. True when one came (repaint).
#[allow(clippy::too_many_arguments)]
fn serve_places(
    places: &mut Option<placesrv::PlaceServer>,
    place_cap: u64,
    mode: Mode,
    t: &mut Transcript,
    flat: &mut Rows,
    flat_seq: &mut u64,
    sel: &mut Option<Sel>,
    placed_quiet: &mut halcyond::paneroute::Quiet,
) -> bool {
    let Some(p) = places.as_mut() else {
        return false;
    };
    p.set_max_pixels(place_cap);
    p.service();
    let mut came = false;
    for img in p.take_completed() {
        let (iw, ih, n) = (img.w, img.h, img.argb.len());
        // The image freezes IN FRONT of the open block's rows -- the one
        // insert this transcript makes mid-list. Bring the selection current,
        // then move the rows at or past the insertion point down with their
        // content.
        let at = match (mode, sel.is_some()) {
            (Mode::Normal, true) => {
                halcyond::select::refresh(t, None, flat, flat_seq, sel.as_mut());
                Some(t.frozen_blocks().iter().map(|b| b.flat_rows()).sum::<usize>())
            }
            _ => None,
        };
        if t.inject_image(img.w, img.h, img.argb) {
            if let (Some(at), Some(s)) = (at, sel.as_mut()) {
                s.shift_from(at, 1);
            }
        }
        came = true;
        if let Some(k) = placed_quiet.next() {
            say!("halcyond: inline image placed ({}x{}, {} px; I-47; {} so far)", iw, ih, n, k);
        }
    }
    came
}

/// The console surface, or the pace of the re-attach that replaces it after
/// the compositor died (COMPOSITOR-SUPERVISION 6).
enum Console {
    Up(Surface),
    Down(Reattach),
}

/// The compositor died. Every surface goes at once, the console's and each
/// set's, before the kernel's orphan reaper takes their mappings; the sets
/// stay empty on the dead ring until the re-attach hands them the new one.
fn console_gone(
    ring: &EventRing,
    chrome: &mut chromeset::ChromeSet,
    menus: &mut menuset::MenuSet,
    status: &mut statusset::StatusBar,
    rail: &mut railset::RailBar,
) -> Console {
    *chrome = chromeset::ChromeSet::new(ring.clone());
    *menus = menuset::MenuSet::new(ring.clone());
    *status = statusset::StatusBar::new(ring.clone());
    *rail = railset::RailBar::new(ring.clone());
    say!(
        "halcyond: compositor gone; console re-attaching within {} s",
        tapestry::COMPOSITOR_RETURN_MS / 1000
    );
    Console::Down(Reattach::begin(monotonic_ns()))
}

/// One try at a compositor, the first or one that came back: a new SQPOLL ring
/// and the console's fullscreen surface on it. `Connect`: none is posted yet.
fn connect_console() -> Result<(EventRing, Surface), TapError> {
    let ring = EventRing::connect_sqpoll()?;
    let surf = Surface::fullscreen_on(&ring)?;
    Ok((ring, surf))
}
