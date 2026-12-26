// /bin/aurora -- the Aurora renderer MVP (Tapestry G-4; AURORA.md section 3).
//
// The screen-side of the terminal protocol: an ORDINARY tapestryd client
// (libtapestry, the same protocol the demo proved) that interprets the
// console byte stream into a Cornucopia-set cell grid and presents it --
// the fbcon claim. The kernel side is the G-4 drain/feed pair:
//
//   /dev/consdrain  -- every EL0 console-output byte (program output +
//                      line-discipline echo) rings here; Aurora reads +
//                      interprets (vt.rs) + blits (render.rs).
//   /dev/consfeed   -- Aurora's decoded keyboard runes enter the EXISTING
//                      LS-8 line discipline (cooking/ECHO/ISIG unchanged);
//                      the echo comes back through the drain, so typing
//                      paints itself.
//
// Both leaves are SPAWN_PERM_CONSOLE_RENDERER-gated (the I-27 third console
// role -- no elevation authority, no Ctrl-C-target authority); joey spawns
// aurora WITH the perm during bringup. Kernel diagnostics (SYS_PUTS,
// extinction) stay serial-only by design -- the screen shows the SESSION.
//
// The loop BLOCKS on the tapestry event stream (wait_event) -- the 60 Hz
// FRAME clock, which aurora arms on its surface (TAPESTRY 18.4: FRAME is
// opt-in), is the heartbeat, so every pass turns within one frame. This
// is load-bearing, not a style choice: a non-SQPOLL Loom ring's completions
// are pumped by the thread BLOCKED in enter (the Loom-4 CQ-wait drives the
// elected 9P reader); a never-blocking reap loop would never pump and no
// event CQE would ever materialize (measured: the frame clock went silent
// under a poll-only loop). Each wake handles the event (KEY -> feed;
// FRAME -> cursor blink; CLOSE -> exit), drains further queued events,
// services the drain NON-blockingly (bounded reads per pass -- a burst
// larger than the pass budget rides the kernel ring's drop-oldest, the
// skip-ahead a fast scroll wants), then renders the contiguous dirty row
// span into the CURRENT slot and presents exactly that rect (slots rotate
// per present, so presenting rows the pass did not just render would
// transfer stale slot content -- the span render keeps every transferred
// row fresh).

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use aurora::{config, osd, render};

use alloc::string::String;
use alloc::vec::Vec;
use cornucopia::Atlas;
use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{
    t_close, t_open, t_poll, t_read, t_write, TPollFd, T_OREAD, T_OWRITE, T_POLLIN,
    T_WALK_OPEN_FROM_ROOT,
};
use render::{render_rows, Metrics};
use tapestry::{
    FirstConnect, PresentWatch, Reattach, Rect, Surface, TapError, TEV_CLOSE, TEV_CONFIGURE,
    TEV_FRAME, TEV_KEY,
};
use vt::Vt;

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

const BLINK_FRAMES: u64 = 30; // cursor phase flip every half second at 60 Hz
// #129: bound the held-input queue -- a console that never drains must cost
// bounded memory, and the honest failure is a reported drop of the NEWEST held
// input rather than unbounded growth. 4 KiB is ~8x the kernel ring, i.e. far
// past any burst a human or a paste can produce before the reader returns.
// (Hoisted out of `main` at #135 so the policy selftest can name it.)
const FEED_PENDING_MAX: usize = 4096;
// #135: how long a pass naps when input is HELD and the compositor has no event
// for us. It bounds only the delivery latency of already-refused keystrokes, so
// anything imperceptible will do; 50 ms sits just under tapestryd's own IDLE_HZ
// period (67 ms) and costs 20 wakes/s for exactly as long as the console is
// back-pressured. Not a retry SPIN: one write attempt per pass is unchanged
// (see `feed_drain`), this paces the PASS RATE.
const FEED_RETRY_MS: u64 = 50;

/// A try at the first connect failed: the pause before the next one, or `None` to
/// give up. Says once that no compositor is there.
fn wait_first(patience: &mut FirstConnect, said: &mut bool, e: &TapError) -> Option<()> {
    let ms = patience.failed(monotonic_ns(), e)?;
    if matches!(e, TapError::Connect | TapError::Gone) && !core::mem::replace(said, true) {
        say!("aurora: no compositor answers yet; the console waits for one");
    }
    let _ = sleep(Duration::from_millis(ms));
    Some(())
}

fn open_path(path: &str, omode: u32) -> i64 {
    unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), omode) }
}

/// #129: push held input at `/dev/consfeed`, keeping whatever the console
/// refuses. `write` is injected so the policy is testable (see
/// `feed_policy_selftest`) -- aurora is a `no_std` bin crate with no cargo-test
/// harness, and the back-pressure path is otherwise reachable only by stalling a
/// real console reader, which no E2E arranges.
///
/// `cons_feed_write` returns a SHORT count when the kernel RX ring is full --
/// back-pressure, not an error: the refused bytes were NOT taken and are still
/// ours. (Pre-#129 it returned `n` unconditionally and the kernel dropped the
/// overflow silently, which is the defect #129 closed; ignoring the count here
/// would just relocate that same loss into the compositor.)
///
/// ONE write attempt per call, deliberately. A retry loop would spin against a
/// console whose reader has legitimately stopped reading -- RX parks paused by
/// design in that case (#174-audit F3) -- and would wedge aurora for every other
/// client. The remainder rides the next pass of the event loop instead.
///
/// A negative return is a real error (bad fd / revoked gate), not back-pressure:
/// the buffer is cleared, because retrying forever against a broken fd is the
/// wedge this function exists to avoid.
///
/// Returns true iff this call dropped anything (the caller logs, latched).
/// #136-audit F5: WHY the queue lost bytes, not merely THAT it did. The two
/// events want different words -- one is back-pressure past the bound, the
/// other is the console rejecting the write outright -- and collapsing them
/// into `bool` made an I/O failure print "backlog over N bytes", sending a
/// reader looking for an overflow that never happened. That is #129's own
/// counter-rename lesson (a name that reports the wrong event is worse than
/// no name) applied to a log line instead of a counter.
#[derive(PartialEq, Eq, Clone, Copy)]
enum FeedLoss {
    None,
    OverBound,
    WriteErr,
}

fn feed_drain_with(
    write: &mut dyn FnMut(&[u8]) -> i64,
    pending: &mut Vec<u8>,
    cap: usize,
    dropped: &mut u64,
) -> FeedLoss {
    if pending.is_empty() {
        return FeedLoss::None;
    }
    let n = write(pending.as_slice());
    if n < 0 {
        *dropped += pending.len() as u64;
        pending.clear();
        return FeedLoss::WriteErr;
    }
    let took = n as usize;
    if took >= pending.len() {
        pending.clear();
        return FeedLoss::None;
    }
    if took > 0 {
        pending.drain(..took);
    }
    // #129-audit F4: drop the NEWEST, not the oldest. The drop-oldest discipline
    // belongs to `cons_drain_tap`, whose rationale is explicitly OUTPUT-specific
    // ("the newest output -- the prompt the user needs -- survives"); it does not
    // transfer to INPUT. Dropping a prefix can leave a complete but DIFFERENT
    // command where dropping a suffix leaves an incomplete one the shell
    // rejects, and Linux `n_tty` discards the newest on a full input buffer for
    // the same reason.
    if pending.len() > cap {
        let excess = pending.len() - cap;
        pending.truncate(cap);
        *dropped += excess as u64;
        return FeedLoss::OverBound;
    }
    FeedLoss::None
}

fn feed_drain(fd: i64, pending: &mut Vec<u8>, cap: usize, dropped: &mut u64,
              logged: &mut bool) {
    let mut w = |b: &[u8]| unsafe { t_write(fd, b.as_ptr(), b.len()) };
    let loss = feed_drain_with(&mut w, pending, cap, dropped);
    if loss == FeedLoss::WriteErr {
        // #136-audit F5: name the console rejecting the write, NOT a backlog.
        if !*logged {
            *logged = true;
            say!("aurora: consfeed WRITE FAILED; discarded the queued input (total {})",
                 *dropped);
        }
    } else if loss == FeedLoss::OverBound {
        // #129-audit F8: LATCH the report. Once over the bound, every subsequent
        // keystroke pushes it over again -- and `say!` routes through
        // SYS_PUTS -> cons_output_write, which takes the console TX writer role
        // and can eat the #67 room-wait per stalled byte. With autorepeat held
        // against a stalled reader, aurora would self-stall on its own
        // diagnostics: the #126 "the diagnostic costs more than the event" shape,
        // in userspace. Re-armed when the backlog clears.
        if !*logged {
            *logged = true;
            say!("aurora: consfeed backlog over {} bytes; dropping input (total {})",
                 cap, *dropped);
        }
    } else if pending.is_empty() {
        *logged = false;
    }
}

/// #135: must this pass BOUND its wait for the next compositor event?
///
/// The retry at the top of the event loop is only as frequent as the loop
/// turns, and the loop turns on compositor events. `frame_tick` reaches
/// `visible_hosted()` surfaces ONLY, so once a hidden aurora has consumed the
/// hide transition's own TEV_FOCUS it receives NOTHING further -- an untimed
/// block there parks held input until the user happens to come back, and the
/// bytes then land in whatever the shell is doing THEN.
///
/// So: block indefinitely only when there is nothing to retry.
///
/// NOT "discard held input on unfocus", the other candidate. Focus-lost also
/// fires when aurora stays VISIBLE (a `focusdir` to a sibling in a tiled
/// layout), where frames keep arriving and today's retry already delivers
/// within a tick -- discarding there would throw away input that was about to
/// be delivered correctly. Bounding the wait instead removes the STALENESS at
/// its source (the bytes land as soon as the console can take them, hidden or
/// not) rather than paying for promptness with the user's keystrokes.
fn wait_is_bounded(held: usize) -> bool {
    held != 0
}

/// #129: prove the held-input queue keeps ORDER and its BOUND under
/// back-pressure, by scripting the accept counts the console would return.
/// #135: and that a non-empty queue is COUPLED to a bounded wait.
fn feed_policy_selftest() -> bool {
    let cap = 8usize;
    let mut dropped = 0u64;

    // Scripted returns, consumed in order.
    let mut script: Vec<i64> = Vec::new();
    let mut idx = 0usize;
    let mut seen: Vec<Vec<u8>> = Vec::new();

    // (a) Full accept empties the queue and records no drop.
    let mut q: Vec<u8> = Vec::new();
    q.extend_from_slice(b"abcd");
    script.push(4);
    {
        let (sc, ix, sn) = (&script, &mut idx, &mut seen);
        let mut w = |b: &[u8]| { sn.push(b.to_vec()); let r = sc[*ix]; *ix += 1; r };
        if feed_drain_with(&mut w, &mut q, cap, &mut dropped) != FeedLoss::None { return false; }
    }
    if !q.is_empty() || seen[0].as_slice() != b"abcd" { return false; }

    // (b) ZERO accepted must lose NOTHING -- the case that matters, since a full
    //     ring is exactly when the console takes 0.
    q.extend_from_slice(b"abcd");
    script.push(0);
    {
        let (sc, ix) = (&script, &mut idx);
        let mut w = |_: &[u8]| { let r = sc[*ix]; *ix += 1; r };
        if feed_drain_with(&mut w, &mut q, cap, &mut dropped) != FeedLoss::None { return false; }
    }
    if q.as_slice() != b"abcd" || dropped != 0 { return false; }

    // (c) A partial accept removes a PREFIX and keeps the remainder IN ORDER.
    script.push(2);
    {
        let (sc, ix) = (&script, &mut idx);
        let mut w = |_: &[u8]| { let r = sc[*ix]; *ix += 1; r };
        if feed_drain_with(&mut w, &mut q, cap, &mut dropped) != FeedLoss::None { return false; }
    }
    if q.as_slice() != b"cd" { return false; }

    // (d) Over the bound with nothing accepted: the NEWEST go (F4), the oldest
    //     survive, and the loss is REPORTED rather than silent.
    q.clear();
    q.extend_from_slice(b"0123456789AB"); // 12 > cap 8
    script.push(0);
    {
        let (sc, ix) = (&script, &mut idx);
        let mut w = |_: &[u8]| { let r = sc[*ix]; *ix += 1; r };
        if feed_drain_with(&mut w, &mut q, cap, &mut dropped) != FeedLoss::OverBound {
            return false;
        }
    }
    if q.as_slice() != b"01234567" || dropped != 4 { return false; }

    // (e) A negative return is an ERROR, not back-pressure: clear and report.
    script.push(-1);
    {
        let (sc, ix) = (&script, &mut idx);
        let mut w = |_: &[u8]| { let r = sc[*ix]; *ix += 1; r };
        // #136-audit F5: assert the ERROR is reported AS an error. Before the
        // FeedLoss split this arm returned the same `true` as an over-bound
        // truncation, so the comment above was the only thing distinguishing
        // them and the log line said "backlog" for an I/O failure.
        if feed_drain_with(&mut w, &mut q, cap, &mut dropped) != FeedLoss::WriteErr {
            return false;
        }
    }
    if !q.is_empty() || dropped != 12 { return false; }

    // (f) #135: the PACING coupling. Whatever the queue holds, "non-empty" and
    //     "bounded wait" must move together -- a hidden surface receives no
    //     frame ticks, so an untimed block with bytes still held parks them
    //     until the user returns. Both directions, because the empty case must
    //     keep blocking: waking 20x/s with nothing to retry would spend idle
    //     CPU for no one (and this is the tickless-idle system, #299).
    if wait_is_bounded(0) { return false; }
    if !wait_is_bounded(1) { return false; }
    if !wait_is_bounded(FEED_PENDING_MAX) { return false; }
    true
}

/// Translate one KEY event into the terminal byte sequence a keyboard would
/// produce. Press + autorepeat feed; release is silent. Runes are fed as
/// UTF-8 (the tapestryd keymap already resolved shift/ctrl -- Enter is CR,
/// Ctrl-C is 0x03, which ISIG cooks kernel-side); non-rune keys map to the
/// classic CSI sequences ut's editor and Kaua both parse.
fn key_bytes(code: u16, value: u32, rune: u32, out: &mut Vec<u8>) {
    if value == 0 {
        return; // release
    }
    if rune != 0 {
        if let Some(ch) = char::from_u32(rune) {
            let mut b = [0u8; 4];
            out.extend_from_slice(ch.encode_utf8(&mut b).as_bytes());
        }
        return;
    }
    let seq: &[u8] = match code {
        103 => b"\x1b[A", // Up
        108 => b"\x1b[B", // Down
        106 => b"\x1b[C", // Right
        105 => b"\x1b[D", // Left
        102 => b"\x1b[H", // Home
        107 => b"\x1b[F", // End
        104 => b"\x1b[5~", // PgUp
        109 => b"\x1b[6~", // PgDn
        111 => b"\x1b[3~", // Delete
        110 => b"\x1b[2~", // Insert
        _ => return,
    };
    out.extend_from_slice(seq);
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    if !cornucopia::verify_all() {
        say!("aurora: FAIL atlas magic/version (rebake tools/bake-cornucopia.py)");
        return 1;
    }

    // #55: the winsize writer (ARCH 23.5.3). Aurora reports its cell grid via
    // the consctl `winsize <cols> <rows>` verb -- the renderer-widened mint
    // gate lets it self-serve by name like the drain/feed pair. Best-effort:
    // a failed open leaves /dev/winsize at `winsize 0 0` and clients fall
    // back to the CPR probe (the serial posture) -- degraded, never fatal.
    let consctl = open_path("/dev/consctl", T_OWRITE);
    if consctl < 0 {
        say!("aurora: /dev/consctl open failed (winsize reporting off)");
    }
    // On the primary display the log stays off the screen (DISPLAY-MODES.md 3.5). Said before
    // the drain opens, so that no line of it is in the drain; nothing is lost if aurora ends
    // here, for the log is on the serial line in any case.
    let primary = bootarg_display_is_gpu();
    if primary {
        write_consctl(consctl, "logserial 1");
    }

    // The drain/feed pair before the surface: without the renderer grant these
    // opens fail and the surface should never be created (fail loudly, leave the
    // scanout to whoever else presents).
    let drain = open_path("/dev/consdrain", T_OREAD);
    if drain < 0 {
        say!("aurora: FAIL open /dev/consdrain (not the bound renderer?)");
        return 1;
    }
    // Once more: the close of a drain ends the word, and a renderer before this one may have
    // closed its own after the first time.
    if primary {
        write_consctl(consctl, "logserial 1");
    }
    // #129: the held-input queue is the half of the fix that keeps a refused
    // keystroke from being lost in USERSPACE. ls-gfx proves only the happy path,
    // so assert the back-pressure policy here (the netd selftest pattern).
    if feed_policy_selftest() {
        say!("aurora: #129 feed selftest PASS (order + bound + #135 pacing)");
    } else {
        say!("aurora: #129 feed selftest FAIL");
    }
    let feed = open_path("/dev/consfeed", T_OWRITE);
    if feed < 0 {
        say!("aurora: FAIL open /dev/consfeed");
        return 1;
    }

    // H-1 (BEACON.md 12.3 / ARCH 23.5.4): advertise the cells tier -- aurora
    // renders the Bonfire box+SGR language and swallows Beacon frames, so
    // programs keep emitting exactly what they emit today. Once, at startup
    // (the kernel resets the tier to none when the renderer's drain closes,
    // so a respawn re-advertises here). Best-effort like winsize.
    if consctl >= 0 {
        let cmd = b"beacon cells";
        let wr = unsafe { t_write(consctl, cmd.as_ptr(), cmd.len()) };
        if wr != cmd.len() as i64 {
            say!("aurora: beacon tier advertise failed (rich clients see none)");
        }
    }

    // cfg-2a/cfg-3: the system-tier config seeds settings BEFORE the
    // connect, so the compositor tier can push AHEAD of the surface create
    // -- the console surface is then born at the configured mode (no
    // boot-time reweave) and the pre-login screen wears the persisted
    // theme (the monitor-OSD semantic).
    let mut settings = osd::Settings::new();
    config::load(&mut settings);
    let mut patience = FirstConnect::begin(monotonic_ns());
    let mut said = false;
    if let osd::Mode::Fixed(mw, mh) = settings.mode {
        // Push-on-start (AURORA-CONFIG.md section 3.1): the gated `mode`
        // verb on aurora's OWN throwaway conn (the gate's peer identity is
        // per-conn; aurora holds the renderer role). Retried only while no
        // compositor answers; best-effort -- a refused or failed push leaves
        // the default mode and the OSD still works.
        let mut pushed = false;
        let mut died = false;
        loop {
            match tapestry::global_ctl_once(&alloc::format!("mode {} {}", mw, mh)) {
                Ok(()) => {
                    pushed = true;
                    break;
                }
                // One death under the push may be chance; after a second the
                // mode is left alone for this boot, and stays configured.
                Err(TapError::Gone) if died => {
                    say!("aurora: the compositor died under the mode push ({}x{}) twice; starting at its default", mw, mh);
                    pushed = true;
                    break;
                }
                Err(e @ (TapError::Connect | TapError::Gone)) => {
                    died |= matches!(e, TapError::Gone);
                    if wait_first(&mut patience, &mut said, &e).is_none() {
                        break;
                    }
                }
                Err(e) => {
                    // A non-Connect error = the compositor REFUSED the mode
                    // (E_NOMEM: the surface weave is unallocatable; E_INVAL:
                    // out of bounds). A refused mode can never work, so
                    // SELF-HEAL the persisted config back to `auto` -- else a
                    // too-big mode the OSD wrote through would re-push + fail
                    // every boot (the reported max-resolution brick). The
                    // display then comes up at the default this boot.
                    say!("aurora: startup mode push ({}x{}) refused {:?}; resetting to auto", mw, mh, e);
                    settings.mode = osd::Mode::Auto;
                    if !config::save(&settings) {
                        say!("aurora: config self-heal (mode auto) save failed");
                    }
                    pushed = true; // reported; don't double-log below
                    break;
                }
            }
        }
        if !pushed {
            say!("aurora: startup mode push ({}x{}) no compositor", mw, mh);
        } else {
            // Verify-readback: one diagnostic line per fixed-mode boot --
            // the push is load-bearing for the whole session's geometry,
            // so its outcome must be evidence, not silence.
            match tapestry::display_dims() {
                Some((dw, dh)) if dw == mw && dh == mh => {
                    say!("aurora: mode push verified {}x{}", dw, dh);
                }
                Some((dw, dh)) => {
                    say!("aurora: mode push MISMATCH want {}x{} got {}x{}", mw, mh, dw, dh);
                }
                None => say!("aurora: mode push verify read failed"),
            }
        }
    }

    // The compositor may be between two incarnations (COMPOSITOR-SUPERVISION 6).
    // Console output waits in the drain ring, which keeps the newest.
    let mut surf = loop {
        match Surface::fullscreen() {
            Ok(s) => break s,
            Err(e) => {
                if wait_first(&mut patience, &mut said, &e).is_none() {
                    say!("aurora: FAIL connect/create {:?}", e);
                    return 1;
                }
            }
        }
    };
    let (mut w, mut h) = (surf.w as usize, surf.h as usize);
    // TAPESTRY 18.4: FRAME is opt-in, and it is this loop's heartbeat (the
    // drain rides it, the blink counts it). Unarmed, output would render
    // only when a key arrived -- so a refusal is fatal, not degraded.
    if let Err(e) = surf.frame(true) {
        say!("aurora: FAIL frame on {:?}", e);
        return 1;
    }

    // cfg-4: push the compositor tier (chords + gaps) on aurora's OWN
    // renderer conn (surf.global_ctl -- the gated ctl; aurora holds the
    // renderer role). These do NOT affect the surface geometry (unlike
    // the pre-connect mode push), so they ride the live surface conn.
    // Reset-first (the environment discipline): a config that REMOVES a
    // chord line reverts it to the compiled default. Best-effort -- a
    // refused/failed push leaves the defaults; a buggy config never
    // wedges aurora.
    push_compositor_tier(&surf, &settings);
    if !settings.chords.is_empty() || settings.gaps.is_some() {
        // A single startup record of the cfg-4 push (the honest "what did
        // the config change" line; the ls-gfx-chords skip-probe gates on
        // the config CONTENT in-guest, not this line).
        match settings.gaps {
            Some(g) => say!("aurora: cfg-4 pushed {} chord(s), gaps={}",
                            settings.chords.len(), g),
            None => say!("aurora: cfg-4 pushed {} chord(s), gaps=default",
                         settings.chords.len()),
        }
    }

    // cfg-5: the saved font-size selects the baked atlas (push-on-start).
    // Guard a saved size too LARGE for this surface (brick-resistance, the
    // mode-fix discipline): step DOWN to the largest baked size that fits
    // rather than failing the console -- a persisted font can never brick.
    // (Realistically inert: the default advance 10 fits every sane mode, even
    // 320x200; this is defense for the absurd, exactly like the mode heal.)
    let mut adv = settings.font;
    if !cornucopia::ADVANCES.contains(&adv) {
        // Normalize a bogus saved value to BOTH the local `adv` and settings
        // (unreachable today -- parse + the OSD only yield ADVANCES members --
        // but a stray settings.font must never round-trip to disk via a later
        // config::save).
        adv = cornucopia::DEFAULT_ADVANCE;
        settings.font = adv;
    }
    let mut atlas = Atlas::for_advance(adv);
    if w / atlas.cell_w() < 20 || h / atlas.cell_h() < 5 {
        for &a in cornucopia::ADVANCES.iter() {
            if a >= adv {
                continue; // only sizes strictly smaller than the failing one
            }
            let at = Atlas::for_advance(a);
            if w / at.cell_w() >= 20 && h / at.cell_h() >= 5 {
                adv = a;
                atlas = at;
                break;
            }
        }
        if adv != settings.font {
            say!("aurora: font-size {} too large for {}x{}; using {}",
                 settings.font, w, h, adv);
            settings.font = adv; // runtime fit; NOT persisted (preference survives)
        }
    }
    let mut m = Metrics {
        cell_w: atlas.cell_w(),
        cell_h: atlas.cell_h(),
        baseline: atlas.baseline(),
        off_x: 0,
        off_y: 0,
        atlas,
    };
    let mut cols = w / m.cell_w;
    let mut rows = h / m.cell_h;
    if cols < 20 || rows < 5 {
        say!("aurora: FAIL degenerate grid {}x{} on {}x{}", cols, rows, w, h);
        return 1;
    }
    let mut term = Vt::new(cols, rows);

    // The F10 settings overlay (osd.rs); settings were loaded pre-connect
    // (the theme applies here, where the Vt exists).
    if settings.theme != 0 {
        term.set_theme(settings.theme);
    }
    let mut ui = osd::Osd::new();

    // Frame 0: clear the whole mode to the theme bg (the margins outside
    // the grid stay this fill until a theme change or reweave refills) +
    // the initial empty grid + cursor.
    {
        let bg = term.pal.bg;
        let px = surf.pixels();
        for p in px.iter_mut() {
            *p = bg;
        }
        render_rows(&term, &m, px, w, 0, rows, Some((0, 0)));
    }
    if let Err(e) = surf.present(None) {
        say!("aurora: FAIL first present {:?}", e);
        return 1;
    }
    for d in term.dirty.iter_mut() {
        *d = false;
    }
    say!("aurora: console up {}x{} cells ({}x{} px, cell {}x{})",
         cols, rows, w, h, m.cell_w, m.cell_h);

    // #55: report the boot geometry -- /dev/winsize serves real cells from
    // the first present on. The 0x0 -> real transition IS a change, so the
    // kernel attempts a winch, but the bringup console owner (joey) sits in
    // the pgid-0 boot group, which notes_post_pgrp refuses -- the boot write
    // is silent by construction.
    write_winsize(consctl, cols, rows);

    // DISPLAY-MODES.md 1b: when a graphical renderer is the PRIMARY display
    // (run-vm.sh passed thylacine.display=gpu), silence EL0 program output on
    // the serial UART now that the surface is up -- the framebuffer is the sole
    // view and the sole CPR answerer. Done here, AFTER the first present, so no
    // early EL0 output falls into a gap where neither serial nor framebuffer is
    // showing. The default posture (no token -- the -nographic test harness, or
    // a serial-primary console) leaves serial LOUD, so no existing gate churns.
    // The log, this line included, stays on the serial line.
    if primary {
        write_consctl(consctl, "serialsilent 1");
        say!("aurora: display=gpu -- the screen has the console, the serial line the log (1b)");
    }

    let mut frames: u64 = 0;
    let mut blink_on = true;
    let mut prev_cursor: Option<(usize, usize)> = Some((0, 0));
    // AURORA.md 3: a program's synchronized frame holds the paint.
    let mut hold = vt::FrameHold::default();
    let mut sync_seen: u32 = 0;
    let mut keybuf: Vec<u8> = Vec::new();
    // #129: bytes the console REFUSED, held for the next loop pass.
    //
    // `cons_feed_write` now returns a SHORT count when the kernel RX ring is
    // full (back-pressure -- the byte was not taken, and the producer still owns
    // it). Before #129 it always returned `n` and the kernel silently dropped the
    // overflow, so discarding the count here was invisible; now discarding it
    // would simply MOVE the keystroke loss from the kernel into aurora, which is
    // not a fix. Holding the remainder here is what closes it end-to-end.
    //
    // Deliberately NOT a retry loop: the console reader may be stalled
    // indefinitely (a foreground child that stops reading stdin parks RX paused
    // by design -- #174-audit F3), and spinning on it would wedge the compositor
    // for every other client. So the remainder rides one pass of the existing
    // event loop, which keeps rendering meanwhile.
    let mut feed_pending: Vec<u8> = Vec::new();
    let mut feed_dropped: u64 = 0;
    let mut feed_logged = false;      // #129-audit F8: one line per episode
    let mut drainbuf = [0u8; 2048];
    let mut drain_eof = false;
    // Consecutive present failures. A transient failure (#31: a compositor
    // GPU hiccup) is a DROPPED FRAME, never death -- the dirty rows stay
    // set so the next pass re-renders + re-presents. Real compositor death
    // ends the event stream (the wait_event exit above); this backstop only
    // catches a live-stream-but-presents-never-succeed wedge.
    let mut presents = PresentWatch::new();
    // #55: a reweave hands the damage pass one FULL frame (BG-fill the whole
    // slot + render every row + present(None)) instead of the rect path --
    // the new generation's slots are zeroed, so the margins need the fill.
    // Cleared only on a successful present (slots rotate per attempt, so a
    // retry must re-fill; the same discipline as the dirty rows).
    let mut full_fill = false;
    // GPU-DESIGN 4.5.8b. Slots rotate and nothing copies content between them,
    // so a damage-only present must repaint everything that changed since the
    // slot it is about to draw into was last presented -- `surf.age()` says how
    // far back that is. Ring of the row ranges already presented, newest last;
    // a full-frame present records (0, rows), so any union reaching past one
    // widens to the whole surface, which is conservative and correct.
    let mut dmg_hist: [(usize, usize); tapestry::MAX_SLOTS] = [(0, 0); tapestry::MAX_SLOTS];
    let mut dmg_seen: usize = 0;
    let mut console = Console::Up(surf);

    'pass: loop {
        // (0) #129: retry any input the console refused last pass. This must run
        // unconditionally, NOT only when a key arrives: back-pressure clears when
        // the console's READER drains, which is an event aurora never sees. Held
        // bytes would otherwise sit until the user happened to type again --
        // arriving late and out of order, or never, if they had stopped typing
        // because the terminal appeared stuck.
        //
        // #135 closed the pacing half of that: the wait at (1) is BOUNDED
        // whenever this queue is non-empty, so a hidden surface -- which
        // receives no frame ticks at all -- keeps retrying anyway.
        feed_drain(feed, &mut feed_pending, FEED_PENDING_MAX, &mut feed_dropped,
                   &mut feed_logged);

        // (1) The next event, then drain the locally-queued backlog
        // non-blockingly. With nothing held this BLOCKS (the normal path: no
        // timer, no wakes, the whole point of an event-driven loop). With input
        // held it polls and naps instead, because tapestryd pages only
        // visible_hosted() surfaces and a tab-backgrounded aurora would
        // otherwise block here forever with the user's keystrokes in hand.
        //
        // Still not the retry SPIN the note at (0) forbids: one write attempt
        // per pass is unchanged, and a nap yields the CPU. What is bounded here
        // is the PASS RATE, not the per-pass effort.
        //
        // `None` is a legal outcome -- the drain and render passes below run on
        // their own terms, so a pass with no event is a normal short pass, not
        // a reason to `continue` past them.
        let mut ev = match &mut console {
            Console::Up(surf) if wait_is_bounded(feed_pending.len()) => match surf.poll_event() {
                Ok(next) => {
                    if next.is_none() {
                        let _ = sleep(Duration::from_millis(FEED_RETRY_MS));
                    }
                    next
                }
                Err(TapError::Gone) => {
                    console = console_gone();
                    continue 'pass;
                }
                Err(_) => {
                    say!("aurora: event stream ended; exiting");
                    return 1;
                }
            },
            Console::Up(surf) => match surf.wait_event() {
                Ok(e) => Some(e),
                Err(TapError::Gone) => {
                    console = console_gone();
                    continue 'pass;
                }
                Err(_) => {
                    say!("aurora: event stream ended; exiting");
                    return 1;
                }
            },
            // No compositor: the console keeps draining, so no program
            // blocks on a full pipe. Wait for its output or the next try.
            Console::Down(pace) => {
                let mut wait = pace.wait_ms(monotonic_ns());
                if wait_is_bounded(feed_pending.len()) {
                    wait = wait.min(FEED_RETRY_MS);
                }
                if drain_eof {
                    let _ = sleep(Duration::from_millis(wait));
                } else {
                    let mut pfd = [TPollFd { fd: drain as i32, events: T_POLLIN, revents: 0 }];
                    let _ = unsafe { t_poll(pfd.as_mut_ptr(), 1, wait.min(i32::MAX as u64) as i32) };
                }
                None
            }
        };
        while let Some(e) = ev {
            let Console::Up(surf) = &mut console else {
                break;
            };
            match e.kind {
                TEV_KEY => {
                    // The OSD is MODAL: while open, every key routes to it
                    // and nothing feeds the terminal. Bare F10 (which
                    // key_bytes always dropped -- no app ever saw it) opens
                    // it; press-only (value 1) so the opening key's own
                    // autorepeat cannot bounce it shut.
                    if ui.open {
                        match ui.handle_key(e.code, e.value, &mut settings) {
                            osd::OsdOut::ThemeChanged => {
                                term.set_theme(settings.theme);
                                // cfg-2a write-through (the monitor-OSD
                                // semantic). Best-effort: a failed save
                                // never disturbs the live settings.
                                if !config::save(&settings) {
                                    say!("aurora: config save failed ({})",
                                         config::CONFIG_PATH);
                                }
                            }
                            osd::OsdOut::SettingChanged => {
                                if !config::save(&settings) {
                                    say!("aurora: config save failed ({})",
                                         config::CONFIG_PATH);
                                }
                            }
                            osd::OsdOut::ModeApply(mode) => {
                                // cfg-3: the compositor tier rides the
                                // GATED ctl on aurora's own conn. Persist
                                // ONLY on an accepted apply -- a refused/
                                // failed write must not seed the startup
                                // push with a mode the compositor never
                                // took.
                                let cmd = match mode {
                                    osd::Mode::Auto => String::from("mode auto"),
                                    osd::Mode::Fixed(w, h) => {
                                        alloc::format!("mode {} {}", w, h)
                                    }
                                };
                                if surf.global_ctl(&cmd).is_ok() {
                                    settings.mode = mode;
                                    if !config::save(&settings) {
                                        say!("aurora: config save failed ({})",
                                             config::CONFIG_PATH);
                                    }
                                } else {
                                    say!("aurora: mode apply refused ({})", cmd);
                                }
                            }
                            osd::OsdOut::FontChanged => {
                                // cfg-5: renderer-local -- no compositor
                                // round-trip, no gate. Rebuild Metrics from the
                                // newly-selected atlas, recompute the grid from
                                // the UNCHANGED surface, resize the Vt, rewrite
                                // the winsize (the proven cfg-3 reweave tail),
                                // and persist. A size too LARGE for this display
                                // is REFUSED (revert to the current advance ==
                                // cell_w) so a cycle can never strand the fbcon.
                                let na = Atlas::for_advance(settings.font);
                                let (ncols, nrows) = (w / na.cell_w(), h / na.cell_h());
                                if ncols < 20 || nrows < 5 {
                                    say!("aurora: font-size {} too large for {}x{}; keeping {}",
                                         settings.font, w, h, m.cell_w);
                                    settings.font = m.cell_w as u8;
                                } else {
                                    m = Metrics {
                                        cell_w: na.cell_w(),
                                        cell_h: na.cell_h(),
                                        baseline: na.baseline(),
                                        off_x: 0,
                                        off_y: 0,
                                        atlas: na,
                                    };
                                    cols = ncols;
                                    rows = nrows;
                                    term.resize(cols, rows);
                                    // A reflow can shrink below the old cursor
                                    // row -- drop prev_cursor (the #55 F1 OOB
                                    // class; full_fill repaints every row).
                                    prev_cursor = None;
                                    full_fill = true;
                                    write_winsize(consctl, cols, rows);
                                    if !config::save(&settings) {
                                        say!("aurora: config save failed ({})",
                                             config::CONFIG_PATH);
                                    }
                                }
                            }
                            osd::OsdOut::Close => full_fill = true,
                            osd::OsdOut::None => {}
                        }
                    } else if e.value == 1 && e.code == osd::KEY_F10 {
                        ui.open_at(&settings);
                    } else {
                        keybuf.clear();
                        key_bytes(e.code, e.value, e.rune, &mut keybuf);
                        if !keybuf.is_empty() {
                            // #129: append-then-drain, so held bytes stay AHEAD
                            // of new ones. Writing the new keystroke first would
                            // reorder the user's typing the moment the console
                            // back-pressures.
                            feed_pending.extend_from_slice(&keybuf);
                            feed_drain(feed, &mut feed_pending, FEED_PENDING_MAX,
                                       &mut feed_dropped, &mut feed_logged);
                        }
                    }
                }
                TEV_FRAME => {
                    frames += 1;
                    if frames % BLINK_FRAMES == 0 && settings.cursor_blink {
                        blink_on = !blink_on;
                        term.dirty[term.cy] = true; // repaint the cursor cell
                    }
                }
                TEV_CLOSE => {
                    say!("aurora: CLOSE received; exiting");
                    return 0;
                }
                TEV_CONFIGURE => {
                    // The compositor's redraw/resize request (G-6,
                    // TAPESTRY.md 18.3). A same-size CONFIGURE is the
                    // full-REDRAW request: mark the whole grid dirty
                    // (structural repaints blank pane content, and the
                    // row-damage renderer would otherwise heal only rows
                    // that happen to change). A size offer is the #55
                    // REWEAVE (ARCH 23.5.3 / AURORA.md section 4) --
                    // UNLESS the offered grid is sub-floor (< 20x5
                    // cells): acking a degenerate size would strand the
                    // fbcon, so the pre-#55 ignore/crop posture is
                    // retired to exactly that case (keep the grid + old
                    // generation; the compositor crops the top-left).
                    // No diagnostic print on the hot arms: aurora shares
                    // /dev/cons with whatever it renders.
                    // A reconfigured surface cuts a synchronized frame's
                    // hold short: the program redraws for it anyway.
                    hold.cut();
                    let ow = (e.value >> 16) as usize;
                    let oh = (e.value & 0xffff) as usize;
                    let sub_floor =
                        ow / m.cell_w < 20 || oh / m.cell_h < 5;
                    if sub_floor && !(ow == w && oh == h) {
                        // This arm declines the offer and keeps the current
                        // generation, so it never reaches handle_configure --
                        // and therefore would never reach the slot
                        // invalidation living inside it (GPU-DESIGN 4.5.8b).
                        // It IS an invalidation: this CONFIGURE can be the one
                        // announcing a return to visibility, and while hidden
                        // the compositor skips transfers. Marking rows dirty is
                        // not enough on two counts -- it repaints ROWS, never
                        // the margins outside the grid, and it repaints ONE
                        // slot where every slot is suspect.
                        surf.invalidate();
                        for d in term.dirty.iter_mut() {
                            *d = true;
                        }
                    } else {
                        match surf.handle_configure(&e) {
                            Ok(false) => {
                                // Same-size: the redraw request.
                                for d in term.dirty.iter_mut() {
                                    *d = true;
                                }
                            }
                            Ok(true) => {
                                // Reweaved onto the new generation: the
                                // old pixel view is gone. Re-derive the
                                // grid, resize the Vt (cursor-anchored),
                                // and hand the damage pass a FULL frame
                                // (BG-fill + all rows + present(None) --
                                // the new generation's slots are zeroed,
                                // so the margins need the fill).
                                w = surf.w as usize;
                                h = surf.h as usize;
                                // #55 audit F3: the sub-floor gate keys on the
                                // OFFERED size, but the reweave adopts the
                                // acked surf.w/h. tapestryd acks the size it
                                // offered (verified: the G-6b resize protocol
                                // fences on the offer), so the resulting grid
                                // equals the gated one; a hypothetical
                                // ack-smaller-than-offered would slip a tiny
                                // grid past the guard -- memory-safe (.max(1)
                                // + Vt::resize handle cols/rows >= 1), only a
                                // cosmetically-small fbcon, never a panic.
                                cols = (w / m.cell_w).max(1);
                                rows = (h / m.cell_h).max(1);
                                term.resize(cols, rows);
                                full_fill = true;
                                // #55 audit F1: the reweave can SHRINK the
                                // grid below the old cursor row. prev_cursor
                                // is main-loop-local -- Vt::resize clamps
                                // term.cy but never touches it, so the step-3
                                // damage `term.dirty[prev_cursor.row]` would
                                // index past the shrunk dirty vec (an OOB
                                // panic -> no_std abort -> a dark console). A
                                // full_fill repaints every row, so the old
                                // cursor position is meaningless: drop it.
                                prev_cursor = None;
                                // The kernel relays a changed size as
                                // tty:winch to the session (iff-changed
                                // at the verb, so this is post-exact).
                                write_winsize(consctl, cols, rows);
                                // NO diagnostic print: reweaves are routine
                                // steady-state (every pane split/unsplit)
                                // and fire concurrent with session output,
                                // so a SYS_PUTS line here interleaves at
                                // the UART FIFO and tears byte patterns
                                // mid-line (it split the panes battery's
                                // own PASS marker). /dev/winsize + the
                                // ls-gfx winsize leg carry the proof.
                            }
                            Err(TapError::Busy) => {
                                // Stale offer -- a newer CONFIGURE is in
                                // the queue and carries the current one.
                            }
                            // The console stays the size it was, in the bigger or
                            // smaller pane: the sub-floor arm's case, and its repaint.
                            Err(TapError::NoRoom) => {
                                for d in term.dirty.iter_mut() {
                                    *d = true;
                                }
                            }
                            Err(TapError::Gone) => {
                                console = console_gone();
                                continue 'pass;
                            }
                            Err(e) => {
                                say!("aurora: reweave failed {:?}; exiting", e);
                                return 1;
                            }
                        }
                    }
                }
                _ => {}
            }
            ev = match surf.poll_event() {
                Ok(next) => next,
                Err(TapError::Gone) => {
                    console = console_gone();
                    continue 'pass;
                }
                Err(_) => {
                    say!("aurora: event stream ended; exiting");
                    return 1;
                }
            };
        }

        // (2) The drain, non-blocking: read while ready, bounded per pass.
        if !drain_eof {
            for _ in 0..8 {
                let mut pfd =
                    [TPollFd { fd: drain as i32, events: T_POLLIN, revents: 0 }];
                let rc = unsafe { t_poll(pfd.as_mut_ptr(), 1, 0) };
                if rc <= 0 || (pfd[0].revents & T_POLLIN) == 0 {
                    break;
                }
                let n = unsafe { t_read(drain, drainbuf.as_mut_ptr(), drainbuf.len()) };
                if n > 0 {
                    term.feed(&drainbuf[..n as usize]);
                    // cfg-2b: the in-band settings channel (OSC 7770 -- the
                    // session push). SESSION-SCOPED by scripture (3.2): the
                    // applied values are deliberately NEVER config::save'd
                    // -- only the F10 OSD persists. `reset system` re-seeds
                    // from the system file (aurora-push emits it first, so
                    // every session start = system defaults + user
                    // overrides; a stale prior-session push dies there).
                    if !term.settings_req.is_empty() {
                        let reqs: Vec<String> = term.settings_req.drain(..).collect();
                        for line in reqs {
                            let old = settings.theme;
                            if line == "reset system" {
                                // Re-seed from aurora's OWN file (the mode
                                // it carries was already pushed at boot;
                                // nothing re-pushes here).
                                settings = osd::Settings::new();
                                config::load(&mut settings);
                            } else {
                                // cfg-3: the AUTHORITY-KEY allowlist. The
                                // OSC channel is cosmetic/session-scoped
                                // by scripture (3.2/3.3) and must never
                                // carry `mode` -- a session-injected mode
                                // reaching settings would launder session
                                // authority into the OSD's config::save +
                                // the gated startup push. Only the
                                // renderer-local keys pass.
                                let key =
                                    line.split_whitespace().next().unwrap_or("");
                                if key == "theme" || key == "cursor-blink" {
                                    config::parse(&line, &mut settings);
                                } else {
                                    say!("aurora: OSC settings key {:?} refused",
                                         key);
                                }
                            }
                            if settings.theme != old {
                                term.set_theme(settings.theme);
                            }
                        }
                        term.dirty[term.cy] = true; // reflect a blink change
                    }
                    // Terminal ANSWERS (CPR [6n etc.): the reply is keyboard
                    // input -- write it into the consfeed, the same wire the
                    // key events ride. Kaua's size handshake reads it to
                    // learn the real grid (128x36, not the 80x24 fallback).
                    // A short/failed write only degrades the querier to its
                    // 80x24 fallback, but silently -- log it (G-5 SA-2).
                    //
                    // #129: this rides the SAME held-input queue as keystrokes,
                    // not a direct write. Two reasons. (a) Ordering: a direct
                    // write would jump ahead of keystrokes the console has
                    // already refused, so the querier's reply could overtake the
                    // typing that preceded it. (b) A short write here is now
                    // back-pressure rather than a lost reply -- the remainder is
                    // retried next pass instead of degrading the querier.
                    if !term.reply.is_empty() {
                        feed_pending.extend_from_slice(&term.reply);
                        term.reply.clear();
                        feed_drain(feed, &mut feed_pending, FEED_PENDING_MAX,
                                   &mut feed_dropped, &mut feed_logged);
                    }
                } else {
                    if n == 0 {
                        say!("aurora: drain EOF (backend disarmed); staying up");
                        drain_eof = true;
                    }
                    break;
                }
            }
        }

        // (2b) Follow the program's synchronized frame.
        aurora::follow_frame(
            &mut hold,
            &mut sync_seen,
            term.sync_frames(),
            term.sync_output(),
        );

        // (2c) Re-attach when a try is due, after the drain so the first
        // frame on the new surface (a full one) shows the console as it is.
        let surf = match &mut console {
            Console::Up(surf) => surf,
            Console::Down(pace) => {
                let now = monotonic_ns();
                if pace.due(now) {
                    match reattach(&settings) {
                        Ok(s) => {
                            w = s.w as usize;
                            h = s.h as usize;
                            cols = (w / m.cell_w).max(1);
                            rows = (h / m.cell_h).max(1);
                            term.resize(cols, rows);
                            write_winsize(consctl, cols, rows);
                            full_fill = true;
                            prev_cursor = None;
                            hold.cut();
                            presents.landed();
                            dmg_seen = 0;
                            say!("aurora: console re-attached {}x{} cells ({}x{} px)", cols, rows, w, h);
                            console = Console::Up(s);
                        }
                        Err(_) => {
                            if !pace.failed(now) {
                                say!(
                                    "aurora: no compositor came back within {} s; exiting",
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

        // (3) Damage: cursor movement dirties its old + new rows; then the
        // contiguous dirty span renders into the CURRENT slot + presents.
        // Blink off (the OSD setting) means always-solid, not never-shown.
        let cursor = if term.cursor_visible && (blink_on || !settings.cursor_blink) {
            Some((term.cx.min(cols - 1), term.cy))
        } else {
            None
        };
        if cursor != prev_cursor {
            // #55 audit F1: bound both marks (mirrors Vt::mark's `row < rows`
            // guard). prev_cursor is reset to None on a shrink reweave above,
            // so this is belt-and-suspenders -- a stale row can never index
            // past the (possibly just-shrunk) dirty vec.
            if let Some((_, r)) = prev_cursor {
                if r < term.dirty.len() {
                    term.dirty[r] = true;
                }
            }
            if let Some((_, r)) = cursor {
                if r < term.dirty.len() {
                    term.dirty[r] = true;
                }
            }
        }
        let mut r0 = usize::MAX;
        let mut r1 = 0usize;
        for (r, d) in term.dirty.iter().enumerate() {
            if *d {
                if r < r0 {
                    r0 = r;
                }
                r1 = r + 1;
            }
        }
        // The OSD composes over a FULL frame (slot rotation: a partial rect
        // could transfer stale panel pixels from an older slot), so an open
        // OSD routes every damaged pass through the full-frame branch.
        let osd_pass = ui.open && (ui.dirty || r0 < r1 || full_fill);
        // Age 0 = the slot we are about to draw into holds nothing usable
        // (first use on this generation, or the compositor invalidated it).
        // A damage-only present there would leave undefined pixels around the
        // fresh rows, so it routes through the full-frame branch instead.
        let stale_slot = r0 < r1 && surf.age() == 0;
        // A paint due inside an open frame waits for the close or the bound;
        // the next FRAME tick runs this pass again.
        if (full_fill || osd_pass || r0 < r1) && hold.holds(monotonic_ns()) {
            continue;
        }
        if full_fill || osd_pass || stale_slot {
            // #55: the post-reweave full frame (the frame-0 pattern applied
            // through the single present site so the retry discipline holds).
            let (dw, dh) = (surf.w, surf.h);
            {
                let bg = term.pal.bg;
                let px = surf.pixels();
                for p in px.iter_mut() {
                    *p = bg;
                }
                render_rows(&term, &m, px, w, 0, rows, cursor);
                if ui.open {
                    ui.draw(px, w, &m, cols, rows, &settings, dw, dh);
                }
            }
            if let Err(e) = surf.present(None) {
                if matches!(e, TapError::Gone) {
                    console = console_gone();
                    continue 'pass;
                }
                let wedged = presents.failed(monotonic_ns());
                if presents.fails() <= 3 || presents.fails() % 64 == 0 {
                    say!("aurora: FAIL present {:?} ({} consecutive); frame dropped", e, presents.fails());
                }
                if wedged {
                    say!("aurora: presents failing persistently; exiting");
                    return 1;
                }
                // full_fill + dirty (rows AND ui) stay set: the retry
                // re-fills + re-composes the next slot.
            } else {
                presents.landed();
                hold.painted();
                full_fill = false;
                ui.dirty = false;
                for d in term.dirty.iter_mut() {
                    *d = false;
                }
                prev_cursor = cursor;
                // A full frame covers every row (4.5.8b).
                dmg_hist[dmg_seen % tapestry::MAX_SLOTS] = (0, rows);
                dmg_seen += 1;
            }
        } else if r0 < r1 {
            // Widen to everything this slot is missing (4.5.8b): its content
            // is `age` presents old, so the union runs back over the `age - 1`
            // presents that landed in the OTHER slots since. Row ranges union
            // as (min, max) -- rows in the gap are repainted too, which costs
            // a little redraw and cannot be wrong.
            let (dirty0, dirty1) = (r0, r1);
            let back = (surf.age() as usize).saturating_sub(1).min(dmg_seen).min(tapestry::MAX_SLOTS);
            let (mut u0, mut u1) = (r0, r1);
            for k in 0..back {
                let (a, b) = dmg_hist[(dmg_seen - 1 - k) % tapestry::MAX_SLOTS];
                if a < b {
                    if a < u0 {
                        u0 = a;
                    }
                    if b > u1 {
                        u1 = b;
                    }
                }
            }
            let (r0, r1) = (u0, u1);
            {
                let px = surf.pixels();
                render_rows(&term, &m, px, w, r0, r1, cursor);
            }
            let rect = Rect {
                x: 0,
                y: (m.off_y + r0 * m.cell_h) as u32,
                w: w as u32,
                h: ((r1 - r0) * m.cell_h) as u32,
            };
            if let Err(e) = surf.present(Some(rect)) {
                if matches!(e, TapError::Gone) {
                    console = console_gone();
                    continue 'pass;
                }
                let wedged = presents.failed(monotonic_ns());
                if presents.fails() <= 3 || presents.fails() % 64 == 0 {
                    say!("aurora: FAIL present {:?} ({} consecutive); frame dropped", e, presents.fails());
                }
                if wedged {
                    say!("aurora: presents failing persistently; exiting");
                    return 1;
                }
                // Keep the dirty rows + prev_cursor: slots rotate per
                // present, so the retry MUST re-render before re-presenting.
            } else {
                presents.landed();
                hold.painted();
                for d in term.dirty[r0..r1].iter_mut() {
                    *d = false;
                }
                prev_cursor = cursor;
                // Record the DAMAGE (the originally-dirty span), not the
                // widened repaint. The history answers "what changed since
                // slot X was last presented", and what changed between two
                // presents is exactly the dirty span -- the widening only
                // says how much of it THIS slot had to catch up on. Recording
                // the widened range instead is correct but never converges:
                // one full-rows entry (any scroll) re-enters every later
                // union, so every present after it repaints all rows forever
                // and the damage path is dead. With the dirty span, a full
                // entry falls out of the window after `nslots` presents.
                dmg_hist[dmg_seen % tapestry::MAX_SLOTS] = (dirty0, dirty1);
                dmg_seen += 1;
            }
        }
    }
}

// #55: write `winsize <cols> <rows>` to the consctl fd (the ARCH 23.5.3
// verb). Best-effort -- a short/failed write only leaves /dev/winsize stale
// (clients fall back to CPR); the renderer must never die over it.
/// The console surface, or the pace of the re-attach that replaces it after
/// the compositor died (COMPOSITOR-SUPERVISION 6).
enum Console {
    Up(Surface),
    Down(Reattach),
}

/// The compositor died. The surface goes at once, before the kernel's orphan
/// reaper takes its mapping, and a re-attach begins on the keeper's pace.
fn console_gone() -> Console {
    say!(
        "aurora: compositor gone; re-attaching within {} s",
        tapestry::COMPOSITOR_RETURN_MS / 1000
    );
    Console::Down(Reattach::begin(monotonic_ns()))
}

/// One try at a compositor that came back, in the boot's order: the
/// configured mode first so the surface is born at it, then the surface, its
/// frame heartbeat and the compositor tier. `Connect`: none is posted yet.
fn reattach(settings: &osd::Settings) -> Result<Surface, TapError> {
    if let osd::Mode::Fixed(mw, mh) = settings.mode {
        match tapestry::global_ctl_once(&alloc::format!("mode {} {}", mw, mh)) {
            Ok(()) => {}
            Err(e @ (TapError::Connect | TapError::Gone)) => return Err(e),
            Err(e) => say!("aurora: re-attach mode push ({}x{}) refused {:?}", mw, mh, e),
        }
    }
    let surf = Surface::fullscreen()?;
    surf.frame(true)?;
    push_compositor_tier(&surf, settings);
    Ok(surf)
}

/// The compositor tier (chords and gaps, cfg-4) on the surface's own
/// renderer conn, reset-first; best-effort.
fn push_compositor_tier(surf: &Surface, settings: &osd::Settings) {
    if !settings.chords.is_empty() {
        let _ = surf.global_ctl("chord-reset");
        for (combo, action) in &settings.chords {
            let _ = surf.global_ctl(&alloc::format!("chord {} {}", combo, action));
        }
    }
    if let Some(g) = settings.gaps {
        let _ = surf.global_ctl(&alloc::format!("gaps {}", g));
    }
}

fn write_winsize(fd: i64, cols: usize, rows: usize) {
    if fd < 0 {
        return;
    }
    let mut buf = [0u8; 24];
    let mut n = 0usize;
    for b in b"winsize " {
        buf[n] = *b;
        n += 1;
    }
    n += fmt_dec(&mut buf[n..], cols);
    buf[n] = b' ';
    n += 1;
    n += fmt_dec(&mut buf[n..], rows);
    let wr = unsafe { t_write(fd, buf.as_ptr(), n) };
    if wr < n as i64 {
        say!("aurora: consctl winsize write short/failed ({} of {})", wr, n);
    }
}

// DISPLAY-MODES.md 1b: is thylacine.display=gpu on the kernel cmdline? Read
// /hw/chosen/bootargs (the /hw FDT mount, the same channel joey's bootarg_has
// and debug-probe use) and substring-search for the FULL key=value token, so
// `gpu` never matches `console`. Absent / unreadable / unmatched -> false (the
// default LOUD posture). devhw is `.seekable = false`, so this is a single
// sequential read.
fn bootarg_display_is_gpu() -> bool {
    let fd = open_path("/hw/chosen/bootargs", T_OREAD);
    if fd < 0 {
        return false;
    }
    let mut buf = [0u8; 256];
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    unsafe { t_close(fd) };
    if n <= 0 {
        return false;
    }
    let hay = &buf[..n as usize];
    let needle = b"thylacine.display=gpu";
    hay.windows(needle.len()).any(|w| w == needle)
}

// DISPLAY-MODES.md 1b: one of the consctl verbs that route output (renderer-writable,
// like winsize). Best-effort: a write that fails leaves the routing as it was; the
// renderer must never die over it.
fn write_consctl(fd: i64, verb: &str) {
    if fd < 0 {
        return;
    }
    let wr = unsafe { t_write(fd, verb.as_ptr(), verb.len()) };
    if wr < verb.len() as i64 {
        say!(
            "aurora: consctl {} write short/failed ({} of {})",
            verb,
            wr,
            verb.len()
        );
    }
}

// Render `v` (clamped to the u16 band the verb accepts) in decimal.
fn fmt_dec(out: &mut [u8], v: usize) -> usize {
    let mut v = if v > 65535 { 65535 } else { v };
    let mut tmp = [0u8; 5];
    let mut t = 0usize;
    loop {
        tmp[t] = b'0' + (v % 10) as u8;
        t += 1;
        v /= 10;
        if v == 0 {
            break;
        }
    }
    for i in 0..t {
        out[i] = tmp[t - 1 - i];
    }
    t
}
