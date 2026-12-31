// /bin/tapestry-battery -- the G-6 compositor acceptance battery's
// in-guest half (TAPESTRY.md section 18.9, the G-6 gate: "the acceptance
// battery on synthetic clients"). One process hosts BOTH synthetic
// clients (two private libtapestry sessions) AND the layout driver (a
// third session writing the `layout` file), so the scenario is
// deterministic and single-threaded; the host half (the ls-gfx-panes
// expect scenario) types keys over QMP and pixel-asserts screendumps at
// the coordinates this binary prints.
//
// The legs, in order (each "battery: <stage> ..." line is an exp sync
// point; pixel stages sleep ~1.5 s so the host dump lands on a static
// screen):
//   focus event : TEV_FOCUS gained arrives at A's host-at-create (G-6c);
//   structure   : layout text vs pane geometry files, disjoint rects;
//   stage1      : A RED + B BLUE center pixels (the G-6a compose blit);
//   resize      : the 18.3 protocol (G-6b) -- ack negative probes, then
//                 B reweaves onto its pane's exact size;
//   multirect   : ONE present carrying TWO rects paints B's halves green
//                 + yellow -- both quarter points must land (G-6c);
//   multirect-v : the same, split TOP/BOTTOM (Warp-C C-3): a vertical
//                 asymmetry that a mirrored or displaced composition blit
//                 cannot fake -- probed, not dumped;
//   tabbed      : mode tabbed on [A/B] -- A hides, the D7 glyph-free
//                 strip paints (segment colors sampled), `tab next`
//                 cycles the active child (G-6c); the revealed A then
//                 presents red and its center is probed (the C-2d redraw
//                 contract on the composed path, Warp-C C-3);
//   zoom        : the focused-pane zoom toggle -- A alone at full
//                 display (the direct-scanout path), then restore;
//   move        : directional re-parenting (D6) -- B pulls out of the
//                 nested splitv beside it, then swaps right (G-6c);
//   focus legs  : QMP-typed keys arrive on the FOCUSED surface only;
//   chord       : QMP Super+Left moves focus compositor-side -- A gets
//                 TEV_FOCUS gained and B never sees the arrow KEY (the
//                 section 18.4 interception) (G-6c);
//   test-mode   : the section 18.6 determinism mode -- the FRAME clock
//                 freezes and `tick` drives it (G-6c);
//   hold        : TPRESENT_HOLD defers the scanout push until release
//                 (B stays blue on screen with magenta already blitted;
//                 release flips it) (G-6c);
//   close       : a compositor pane close delivers TEV_CLOSE (G-6b).
//   singleslot  : the #56 latch's real discriminator (the fullscreen-zoom
//                 bug, aux 0048): a SINGLE-SLOT client presenting PARTIAL
//                 damage stays letterboxed -- zoomed, its half-size frame
//                 scales 2x over the whole display and each partial present
//                 lands through the scale; then the one-variable-away
//                 control: the SAME surface, rotation back on, latches the
//                 accumulator crop at its second slot (the aurora class).
//
// Clipping is exercised deliberately: A (display-sized) is larger than
// its pane -> the compose blit crops it; solid fills keep the pixel
// asserts exact either way.
//
// Every pixel stage also PROBES its sample points through the compositor's
// `probe-screen` verb (Warp-C C-3): tapestryd reads the texel back from the
// composed screen -- the resource itself on a GL host, the buffer on the
// 2D device -- and says it, so the same coordinates the host dumps here are
// asserted in-guest on the GL host where no display capture exists.

#![no_std]
#![no_main]

extern crate alloc;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::string::String;

use libthyla_rs::time::{monotonic_ns, sleep, Duration};
use libthyla_rs::{
    t_close, t_open, t_read, t_setsid, t_write, T_ORDWR, T_OREAD, T_OWRITE, T_WALK_OPEN_FROM_ROOT,
};
use tapestry::{
    Event, EventRing, Rect, Surface, TapError, TEV_CLOSE, TEV_CONFIGURE, TEV_FOCUS, TEV_FRAME, TEV_KEY,
    TEV_PTR_REL,
};

macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

const RED: u32 = 0xFFFF_0000;
const BLUE: u32 = 0xFF00_00FF;
const GREEN: u32 = 0xFF00_FF00;
const YELLOW: u32 = 0xFFFF_FF00;
const MAGENTA: u32 = 0xFFFF_00FF;

/// Give up a focus-leg wait after this many non-matching events (~20 s of
/// FRAME ticks): the host harness failed; exit loudly instead of hanging.
/// FRAME is opt-in (TAPESTRY 18.4), so A and B arm it for exactly this.
const LEG_EVENT_BUDGET: u32 = 1200;

/// The static-screen window a pixel stage holds for the host dump.
const DUMP_MS: u64 = 1500;

fn nap(ms: u64) {
    let _ = sleep(Duration::from_millis(ms));
}

/// H-3b-2: mint a surface and write ONE raw `create ...` line to its ctl,
/// returning t_write's rc (negative = -errno); the minted surface is
/// destroyed again. The chrome-create gate probes need the errno, not
/// write_file's bool. The line is paid for (TAPESTRY.md 18.3a), or its refusal
/// would be for that: a line that names nobody has the errno of a malformed one.
/// One write on the battery's own conn, returning the raw rc (the errno,
/// negated) rather than a bool: the gate probes need to tell E_PERM from
/// any other refusal.
fn raw_write(root: i64, path: &str, cmd: &str) -> i64 {
    let fd = unsafe { t_open(root, path.as_ptr(), path.len(), T_OWRITE) };
    if fd < 0 {
        return fd;
    }
    let rc = unsafe { t_write(fd, cmd.as_ptr(), cmd.len()) };
    unsafe { t_close(fd) };
    rc
}

fn raw_ctl(root: i64, cmd: &str) -> i64 {
    raw_write(root, "ctl", cmd)
}

/// The pane hosting a surface that is NOT one of `ours` -- on the default
/// image the console renderer's (aurora's) leaf. None on a headless run.
fn foreign_pane(layout: &str, ours: &[u32]) -> Option<u32> {
    for line in layout.lines() {
        let line = line.trim();
        if !line.contains(" leaf ") {
            continue;
        }
        let mut it = line.split_ascii_whitespace();
        let id: u32 = it.next()?.trim_end_matches('*').parse().ok()?;
        let n: Option<u32> = it
            .find(|t| t.starts_with("surface="))
            .and_then(|t| t["surface=".len()..].parse().ok());
        if let Some(n) = n {
            if !ours.contains(&n) {
                return Some(id);
            }
        }
    }
    None
}

/// The FOCUSED empty leaf's pane id (a `<id>*` `leaf` row whose surface
/// token is the bare `empty`), if any -- a split focuses its new empty leaf.
fn empty_pane(layout: &str) -> Option<u32> {
    for line in layout.lines() {
        let line = line.trim();
        if !line.contains(" leaf ") {
            continue;
        }
        let mut it = line.split_ascii_whitespace();
        let idtok = it.next()?;
        if !idtok.ends_with('*') {
            continue;
        }
        let id: u32 = idtok.trim_end_matches('*').parse().ok()?;
        if it.any(|t| t == "empty") {
            return Some(id);
        }
    }
    None
}

/// Read one `pane/<id>/claim` mint: exactly 32 hex digits, else None.
fn read_claim(root: i64, path: &str) -> Option<u128> {
    let s = read_file(root, path)?;
    let t = s.trim();
    if t.len() != 32 {
        return None;
    }
    u128::from_str_radix(t, 16).ok()
}

fn raw_create(root: i64, cmd: &str) -> i64 {
    let ctl = unsafe { t_open(root, b"surface/new".as_ptr(), 11, T_ORDWR) };
    if ctl < 0 {
        return ctl;
    }
    let mut idbuf = [0u8; 16];
    let _ = unsafe { t_read(ctl, idbuf.as_mut_ptr(), idbuf.len()) };
    let rc = tapestry::send_funded(ctl, 64, 64, &mut String::from(cmd));
    let _ = unsafe { t_write(ctl, b"destroy".as_ptr(), 7) };
    unsafe { t_close(ctl) };
    rc
}

/// `--surface W H`: a surface for a scenario that drives one from the shell, which has no way to
/// pay for it. It is made on the connection of the session, the shell's own, and stays there.
fn leave_surface(w: Option<&str>, h: Option<&str>) -> i64 {
    let size = |s: Option<&str>| s.and_then(|s| s.parse::<u32>().ok());
    let (Some(w), Some(h)) = (size(w), size(h)) else {
        say!("surface-probe: FAIL usage: --surface W H");
        return 1;
    };
    let path = "/dev/tapestry/surface/new";
    let ctl = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, path.as_ptr(), path.len(), T_ORDWR) };
    if ctl < 0 {
        say!("surface-probe: FAIL {} ({})", path, ctl);
        return 1;
    }
    let mut idbuf = [0u8; 16];
    let _ = unsafe { t_read(ctl, idbuf.as_mut_ptr(), idbuf.len()) };
    let rc = tapestry::send_funded(ctl, w, h, &mut alloc::format!("create {} {}", w, h));
    unsafe { t_close(ctl) };
    if rc < 0 {
        say!("surface-probe: FAIL create {}x{} ({})", w, h, rc);
        return 1;
    }
    0
}

fn read_file(root: i64, path: &str) -> Option<String> {
    let fd = unsafe { t_open(root, path.as_ptr(), path.len(), T_OREAD) };
    if fd < 0 {
        return None;
    }
    let mut buf = alloc::vec![0u8; 4096];
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    unsafe { t_close(fd) };
    if n < 0 {
        return None;
    }
    buf.truncate(n as usize);
    String::from_utf8(buf).ok()
}

fn write_file(root: i64, path: &str, data: &str) -> bool {
    let fd = unsafe { t_open(root, path.as_ptr(), path.len(), T_OWRITE) };
    if fd < 0 {
        return false;
    }
    let rc = unsafe { t_write(fd, data.as_ptr(), data.len()) };
    unsafe { t_close(fd) };
    rc >= 0
}

#[derive(Clone, Copy)]
struct PaneInfo {
    id: u32,
    x: u32,
    y: u32,
    w: u32,
    h: u32,
    hidden: bool,
}

/// Parse a layout line like `5* leaf surface=1 [641,1,638,397]` for the
/// leaf hosting `surf`; returns its pane id + content rect.
/// Warp-C C-3: ask the compositor to read texel (x, y) of its composed
/// SCREEN back and say it -- `tapestryd: screen-probe (x,y) = #rrggbb via
/// readback|backing [...]` -- the pixel oracle the composed-screen gate
/// asserts on the GL host, where no display capture exists (#195). Best
/// effort: a refusal (a production build strips the verb) is not a battery
/// failure; the host-side scenario decides what to require.
fn probe(root: i64, x: u32, y: u32) {
    let _ = write_file(root, "ctl", &alloc::format!("probe-screen {} {}", x, y));
}

fn find_pane(layout: &str, surf: u32) -> Option<PaneInfo> {
    let want = alloc::format!("surface={}", surf);
    for line in layout.lines() {
        let line = line.trim();
        if !line.contains(" leaf ") || !line.split_ascii_whitespace().any(|t| t == want) {
            continue;
        }
        let idtok = line.split_ascii_whitespace().next()?;
        let id: u32 = idtok.trim_end_matches('*').parse().ok()?;
        let lb = line.find('[')?;
        let rb = line.find(']')?;
        let mut it = line[lb + 1..rb].split(',');
        let x: u32 = it.next()?.parse().ok()?;
        let y: u32 = it.next()?.parse().ok()?;
        let w: u32 = it.next()?.parse().ok()?;
        let h: u32 = it.next()?.parse().ok()?;
        return Some(PaneInfo {
            id,
            x,
            y,
            w,
            h,
            hidden: line.ends_with("hidden"),
        });
    }
    None
}

/// The surface a layout line's leaf hosts (None: not a hosted leaf line).
/// Siblings print in child order, so the line index is the ORDER witness
/// when rects cannot order two panes (a zero-rect backgrounded leaf).
fn leaf_surface(line: &str) -> Option<u32> {
    if !line.contains(" leaf ") {
        return None;
    }
    line.split_ascii_whitespace()
        .find_map(|t| t.strip_prefix("surface="))
        .and_then(|v| v.parse().ok())
}

/// The root container's pane id: the first pane line after the `epoch` header.
fn layout_root_id(layout: &str) -> Option<u32> {
    let line = layout.lines().nth(1)?;
    line.split_ascii_whitespace()
        .next()?
        .trim_end_matches('*')
        .parse()
        .ok()
}

/// A pane's content size from its `geometry` file (`x y w h`); (0, 0) when
/// unreadable -- callers treat that as the backgrounded ZERO rect, so a
/// parse failure fails closed.
fn pane_wh(root: i64, id: u32) -> (u32, u32) {
    size_in(root, id, "geometry")
}

/// The size in a pane's `geometry` or `frame`; the latter has a container's too.
fn size_in(root: i64, id: u32, file: &str) -> (u32, u32) {
    let g = read_file(root, &alloc::format!("pane/{}/{}", id, file)).unwrap_or_default();
    let mut it = g.split_ascii_whitespace().skip(2);
    let w: u32 = it.next().and_then(|t| t.parse().ok()).unwrap_or(0);
    let h: u32 = it.next().and_then(|t| t.parse().ok()).unwrap_or(0);
    (w, h)
}

/// Parse `<key> <n>` from the ctl text.
fn ctl_u64(ctl: &str, key: &str) -> Option<u64> {
    for line in ctl.lines() {
        if let Some(rest) = line.strip_prefix(key) {
            return rest.trim().parse().ok();
        }
    }
    None
}

fn fill(surf: &mut Surface, color: u32) {
    for p in surf.pixels().iter_mut() {
        *p = color;
    }
}

/// The compositor's placement, mirrored for sample points. A and B present
/// FULL-FRAME only (present(None); the multi-rect legs tile the whole
/// surface), so they never trip the #56 patchwork latch and always
/// LETTERBOX -- centered, scaled up or down -- meaning the pane center
/// always samples the fill. (The single-slot leg presents partial damage on
/// purpose, on a surface the latch must NOT trip for; its sample points
/// come from `libhalcyon::place::letterbox`, the compositor's own function.)
fn sample_point(px: u32, py: u32, pw: u32, ph: u32, _sw: u32, _sh: u32) -> (u32, u32) {
    (px + pw / 2, py + ph / 2)
}

fn overlap(a: PaneInfo, b: PaneInfo) -> bool {
    a.x < b.x + b.w && b.x < a.x + a.w && a.y < b.y + b.h && b.y < a.y + a.h
}

/// Wait for an event of `kind` on `surf`; None = budget exhausted or the
/// stream closed.
fn wait_kind(surf: &mut Surface, kind: u16, tag: &str) -> Option<Event> {
    let mut budget = LEG_EVENT_BUDGET;
    loop {
        match surf.wait_event() {
            Ok(ev) => {
                if ev.kind == kind {
                    return Some(ev);
                }
                budget -= 1;
                if budget == 0 {
                    say!("tapestry-battery: FAIL {} never arrived", tag);
                    return None;
                }
            }
            Err(e) => {
                say!("tapestry-battery: FAIL {} event stream {:?}", tag, e);
                return None;
            }
        }
    }
}

/// Wait for TEV_FOCUS gained (value 1) on `surf`, skipping everything
/// else -- including stale FOCUS-lost tails from earlier transitions.
fn wait_focus_gained(surf: &mut Surface, tag: &str) -> bool {
    let mut budget = LEG_EVENT_BUDGET;
    loop {
        match surf.wait_event() {
            Ok(ev) => {
                if ev.kind == TEV_FOCUS && ev.value == 1 {
                    return true;
                }
                budget -= 1;
                if budget == 0 {
                    say!("tapestry-battery: FAIL {} focus-gained never arrived", tag);
                    return false;
                }
            }
            Err(e) => {
                say!("tapestry-battery: FAIL {} event stream {:?}", tag, e);
                return false;
            }
        }
    }
}

/// Wait for a pressed KEY on `surf`, printing it tagged; false = budget
/// exhausted or the stream closed.
fn wait_key(surf: &mut Surface, tag: &str) -> bool {
    let mut budget = LEG_EVENT_BUDGET;
    loop {
        match surf.wait_event() {
            Ok(ev) => {
                if ev.kind == TEV_KEY && ev.value != 0 {
                    say!("battery: {} key code={} rune={:#x}", tag, ev.code, ev.rune);
                    return true;
                }
                budget -= 1;
                if budget == 0 {
                    say!("tapestry-battery: FAIL {} key never arrived", tag);
                    return false;
                }
            }
            Err(e) => {
                say!("tapestry-battery: FAIL {} event stream {:?}", tag, e);
                return false;
            }
        }
    }
}

/// Wait for a TEV_PTR_REL on `surf`; returns the decoded signed deltas.
/// Non-REL events (FRAME ticks, MOVE noise from the motion itself) count
/// down the budget -- the 60 Hz FRAME stream A arms bounds the wait.
fn wait_rel(surf: &mut Surface, tag: &str) -> Option<(i32, i32)> {
    let mut budget = LEG_EVENT_BUDGET;
    loop {
        match surf.wait_event() {
            Ok(ev) => {
                if ev.kind == TEV_PTR_REL {
                    let dx = (ev.value >> 16) as u16 as i16 as i32;
                    let dy = (ev.value & 0xFFFF) as u16 as i16 as i32;
                    return Some((dx, dy));
                }
                budget -= 1;
                if budget == 0 {
                    say!("tapestry-battery: FAIL {} rel never arrived", tag);
                    return None;
                }
            }
            Err(e) => {
                say!("tapestry-battery: FAIL {} rel stream {:?}", tag, e);
                return None;
            }
        }
    }
}

/// Read `surf`'s stream up to the next pressed KEY, counting the FRAMEs
/// before it stamped after `after`. None = the stream ended or the budget ran
/// out (with the clock frozen the budget barely moves: the harness's own wait
/// for the leg's OK line is what bounds a key that never comes).
fn frames_before_key(surf: &mut Surface, after: u64, tag: &str) -> Option<(u32, u64)> {
    let mut budget = LEG_EVENT_BUDGET;
    let (mut n, mut last) = (0u32, 0u64);
    loop {
        match surf.wait_event() {
            Ok(ev) => {
                if ev.kind == TEV_FRAME && ev.tick > after {
                    n += 1;
                    last = ev.tick;
                }
                if ev.kind == TEV_KEY && ev.value != 0 {
                    return Some((n, last));
                }
                budget -= 1;
                if budget == 0 {
                    say!("tapestry-battery: FAIL {} key never arrived", tag);
                    return None;
                }
            }
            Err(e) => {
                say!("tapestry-battery: FAIL {} event stream {:?}", tag, e);
                return None;
            }
        }
    }
}

/// TAPESTRY 18.4, FRAME opt-in, with the clock frozen (`tick` is the only
/// tick source, so delivery is exact). Each read is bounded by a key the
/// harness types on the focused A after the leg's ticks: a KEY is never
/// coalesced, so it queues behind every FRAME those ticks gave A.
/// Off: A is armed and its read idle (nothing has pumped A's ring since its
/// last wait), so the armed tick's FRAME waits in A's queue on the server;
/// `frame off` must drop it, and the two ticks after must give nothing -- A's
/// stream up to the key holds no FRAME past t0. On: re-armed, the SAME read
/// must hold exactly the next tick, the positive control one variable away.
/// `frame maybe` must be refused.
fn frame_optin_leg(root: i64, a: &mut Surface) -> bool {
    let tick = || ctl_u64(&read_file(root, "ctl").unwrap_or_default(), "tick ");
    if a.surface_ctl("frame maybe").is_ok() {
        say!("tapestry-battery: FAIL frame accepted a value that is not on|off");
        return false;
    }
    let t0 = match tick() {
        Some(t) => t,
        None => {
            say!("tapestry-battery: FAIL frame leg tick read");
            return false;
        }
    };
    if !write_file(root, "ctl", "tick") {
        say!("tapestry-battery: FAIL frame leg tick write");
        return false;
    }
    if a.frame(false).is_err() {
        say!("tapestry-battery: FAIL A frame off");
        return false;
    }
    if !write_file(root, "ctl", "tick") || !write_file(root, "ctl", "tick") {
        say!("tapestry-battery: FAIL frame leg tick write");
        return false;
    }
    say!("battery: frame-off ready");
    match frames_before_key(a, t0, "frame off") {
        Some((0, _)) => {}
        Some((n, last)) => {
            say!("tapestry-battery: FAIL disarmed A got {} FRAME(s), last tick {} (t0 {})", n, last, t0);
            return false;
        }
        None => return false,
    }
    if a.frame(true).is_err() {
        say!("tapestry-battery: FAIL A frame on again");
        return false;
    }
    if !write_file(root, "ctl", "tick") {
        say!("tapestry-battery: FAIL frame leg tick write");
        return false;
    }
    say!("battery: frame-on ready");
    match frames_before_key(a, t0 + 3, "frame on") {
        Some((1, last)) if last == t0 + 4 => true,
        Some((n, last)) => {
            say!(
                "tapestry-battery: FAIL armed A got {} FRAME(s), last tick {} (want 1 at {})",
                n,
                last,
                t0 + 4
            );
            false
        }
        None => false,
    }
}

/// Takes the events that are on their way to a surface: all that come within
/// 60 ms. The surface is on a polled ring, or none would come here.
fn drain_settle(surf: &mut Surface) {
    let end = monotonic_ns() + 60_000_000;
    loop {
        let left = end.saturating_sub(monotonic_ns()).div_ceil(1_000_000);
        if left == 0 || surf.wait_event_for(left as u32).is_err() {
            return;
        }
    }
}

/// Deliberately plain fixture for the real cursor plane. The host moves the
/// pointer, Space changes shape, Enter reports the compositor's acknowledged
/// pointer, and Escape exits. No privileged test verb or raw GPU access.
fn cursor_demo(root: i64) -> i64 {
    use tapestry::CursorShape;
    let mut surface = match Surface::fullscreen() { Ok(s) => s, Err(_) => return 1 };
    let shapes = [CursorShape::Arrow, CursorShape::Text, CursorShape::Link,
        CursorShape::ResizeHorizontal, CursorShape::ResizeVertical];
    let mut index = 0;
    fill(&mut surface, 0xff17_211d);
    if surface.present(None).is_err() || surface.set_cursor(shapes[index]).is_err() { return 1; }
    say!("cursor-demo: ready {:?}", shapes[index]);
    loop {
        let ev = match surface.wait_event() { Ok(e) => e, Err(_) => return 1 };
        if ev.kind == TEV_CONFIGURE {
            if surface.handle_configure(&ev).is_err() { return 1; }
            fill(&mut surface, 0xff17_211d);
            if surface.present(None).is_err() { return 1; }
        } else if ev.kind == TEV_CLOSE { break; }
        else if ev.kind == TEV_KEY && ev.value == 1 {
            match ev.code {
                1 => break,
                57 => {
                    index = (index + 1) % shapes.len();
                    if surface.set_cursor(shapes[index]).is_err() { return 1; }
                    say!("cursor-demo: shape {:?}", shapes[index]);
                }
                28 => {
                    let ctl = read_file(root, "ctl").unwrap_or_default();
                    if let Some(line) = ctl.lines().find(|line| line.starts_with("cursor ")) {
                        say!("pointer-probe: {}", line);
                    }
                }
                _ => {},
            }
        }
    }
    say!("cursor-demo: done");
    0
}

/// Plain fixture for motion. It says each relative motion its surface is
/// handed, a numbered mark at Enter -- what tells a driver "none" from "not
/// yet", and counts every Enter the surface was handed -- and exits at
/// Escape. No privileged test verb or raw GPU access.
fn rel_watch() -> i64 {
    let mut surface = match Surface::fullscreen() { Ok(s) => s, Err(_) => return 1 };
    fill(&mut surface, 0xff17_211d);
    if surface.present(None).is_err() { return 1; }
    say!("rel-watch: ready");
    let mut marks = 0u32;
    loop {
        let ev = match surface.wait_event() { Ok(e) => e, Err(_) => return 1 };
        if ev.kind == TEV_CONFIGURE {
            if surface.handle_configure(&ev).is_err() { return 1; }
            fill(&mut surface, 0xff17_211d);
            if surface.present(None).is_err() { return 1; }
        } else if ev.kind == TEV_CLOSE { break; }
        else if ev.kind == TEV_PTR_REL {
            let dx = (ev.value >> 16) as u16 as i16 as i32;
            let dy = (ev.value & 0xFFFF) as u16 as i16 as i32;
            say!("rel-watch: rel {} {}", dx, dy);
        } else if ev.kind == TEV_KEY && ev.value == 1 {
            match ev.code {
                1 => break,
                28 => { marks += 1; say!("rel-watch: mark {}", marks); }
                _ => {},
            }
        }
    }
    say!("rel-watch: done");
    0
}

/// Vote 136 (#880): the determinism gate's negative leg. It runs as the
/// battery's CHILD, because a process-group leader cannot setsid and the
/// battery is one under ut's job control. One conn, one variable: the probe
/// is admitted while this process is in the console-owning session it
/// inherited, then setsid moves it to a session of its own and the same
/// conn's writes are refused (tapestryd reads the peer fresh per write).
/// `tick` tells the gates apart: admitted with the mode off it answers
/// E_INVAL, refused it answers E_PERM. The scenario counts tapestryd's
/// refusal lines: this boot's first eight refusals are this child's, and
/// tapestryd says only those at a power-of-two count (1, 2, 4, 8).
fn not_console_owner(root: i64) -> i64 {
    let probe = "probe-screen 0 0";
    let rc = raw_ctl(root, probe);
    if rc != probe.len() as i64 {
        say!(
            "tapestry-battery: FAIL console-owner gate: '{}' in the console session rc {} want {}",
            probe,
            rc,
            probe.len()
        );
        return 1;
    }
    // Only `release` and `release <surface>` are ungated: a longer word that
    // starts with it meets the renderer gate like any other verb.
    let rc = raw_ctl(root, "released");
    if rc != -1 {
        say!("tapestry-battery: FAIL release word: 'released' rc {} want -1 (E_PERM)", rc);
        return 1;
    }
    let sid = unsafe { t_setsid() };
    if sid <= 0 {
        say!("tapestry-battery: FAIL console-owner gate: setsid rc {}", sid);
        return 1;
    }
    for cmd in [probe, "test-mode on", "tick"] {
        let rc = raw_ctl(root, cmd);
        if rc != -1 {
            say!(
                "tapestry-battery: FAIL console-owner gate: '{}' outside the console session rc {} want -1 (E_PERM)",
                cmd,
                rc
            );
            return 1;
        }
    }
    // A refusal that had applied the write would read `test-mode on`.
    if !read_file(root, "ctl")
        .unwrap_or_default()
        .contains("test-mode off")
    {
        say!("tapestry-battery: FAIL console-owner gate: the refused `test-mode on` applied (ctl does not read test-mode off)");
        return 1;
    }
    // A client that reconnects to repeat a refused verb: five more conns,
    // one refused `tick` each, bring the refusals to eight.
    for _ in 0..5 {
        let c = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                b"/srv/tapestry".as_ptr(),
                13,
                T_OREAD,
            )
        };
        if c < 0 {
            say!("tapestry-battery: FAIL console-owner gate: reconnect rc {}", c);
            return 1;
        }
        let rc = raw_ctl(c, "tick");
        unsafe { t_close(c); }
        if rc != -1 {
            say!("tapestry-battery: FAIL console-owner gate: 'tick' on a fresh conn rc {} want -1 (E_PERM)", rc);
            return 1;
        }
    }
    say!(
        "battery: console-owner gate OK: probe admitted in the console session; probe, test-mode on and tick refused in session {}, and tick on five fresh conns",
        sid
    );
    0
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // The driver session (layout ops are compositor-global; surfaces stay
    // on each client session per F2).
    let root = unsafe {
        t_open(
            T_WALK_OPEN_FROM_ROOT,
            b"/srv/tapestry".as_ptr(),
            13,
            T_OREAD,
        )
    };
    if root < 0 {
        say!("tapestry-battery: FAIL no /srv/tapestry ({})", root);
        return 1;
    }
    if libthyla_rs::env::args().get_str(1) == Some("--surface") {
        unsafe { t_close(root); }
        let args = libthyla_rs::env::args();
        return leave_surface(args.get_str(2), args.get_str(3));
    }
    if libthyla_rs::env::args().any(|arg| arg == b"--pointer-state") {
        let ctl = read_file(root, "ctl").unwrap_or_default();
        let line = ctl.lines().find(|line| line.starts_with("cursor "));
        match line {
            Some(line) => say!("pointer-probe: {}", line),
            None => say!("pointer-probe: FAIL missing cursor state"),
        }
        unsafe { t_close(root); }
        return if line.is_some() { 0 } else { 1 };
    }
    if libthyla_rs::env::args().any(|arg| arg == b"--rel-watch") {
        unsafe { t_close(root); }
        return rel_watch();
    }
    if libthyla_rs::env::args().any(|arg| arg == b"--cursor-demo") {
        let verdict = cursor_demo(root);
        unsafe { t_close(root); }
        return verdict;
    }
    if libthyla_rs::env::args().any(|arg| arg == b"--not-console-owner") {
        let verdict = not_console_owner(root);
        unsafe { t_close(root); }
        return verdict;
    }
    let ctl = match read_file(root, "ctl") {
        Some(s) => s,
        None => {
            say!("tapestry-battery: FAIL ctl read");
            return 1;
        }
    };
    let mut disp = (0u32, 0u32);
    for line in ctl.lines() {
        if let Some(rest) = line.strip_prefix("display ") {
            let mut it = rest.split_ascii_whitespace();
            disp = (
                it.next().and_then(|t| t.parse().ok()).unwrap_or(0),
                it.next().and_then(|t| t.parse().ok()).unwrap_or(0),
            );
        }
    }
    if disp.0 == 0 || disp.1 == 0 {
        say!("tapestry-battery: FAIL display geometry");
        return 1;
    }
    say!("battery: display {}x{}", disp.0, disp.1);

    // Client A: display-sized (will be cropped into its pane). Its
    // host-at-create takes focus -- the first TEV_FOCUS gained (G-6c).
    let mut a = match EventRing::connect_sqpoll().and_then(|r| Surface::open_on(&r, disp.0, disp.1)) {
        Ok(s) => s,
        Err(e) => {
            say!("tapestry-battery: FAIL client A {:?}", e);
            return 1;
        }
    };
    if a.frame(true).is_err() {
        say!("tapestry-battery: FAIL A frame on");
        return 1;
    }
    fill(&mut a, RED);
    if a.present(None).is_err() {
        say!("tapestry-battery: FAIL A present");
        return 1;
    }
    if !wait_focus_gained(&mut a, "A create") {
        return 1;
    }
    say!("battery: focus event OK");

    // Deterministic structure: pane::host() picks the auto-split direction
    // from the focused leaf's shape, and F2's aurora-exclusion flips A from
    // TALL (pre-F2, aurora took a column -> splitV) to WIDE (aurora excluded
    // -> splitH). The mode-sensitive legs below (unzoom compares A's original
    // geometry after a `mode splitv`; move escalates through the splitv)
    // assume a NESTED splitV [A,B]. Force it independent of host(): split A's
    // leaf splitv -- a mode different from the root splith NESTS a [A,B] splitv
    // container, and B (hosted next) lands in the focused empty child.
    {
        let l = read_file(root, "layout").unwrap_or_default();
        match find_pane(&l, a.id) {
            Some(pa0) => {
                if !write_file(root, "layout", &alloc::format!("split {} v", pa0.id)) {
                    say!("tapestry-battery: FAIL split A splitv");
                    return 1;
                }
            }
            None => {
                say!("tapestry-battery: FAIL find A pre-split");
                return 1;
            }
        }
    }

    // Client B: half-sized (fits its quarter-ish pane loosely).
    let mut b = match Surface::open(disp.0 / 2, disp.1 / 2) {
        Ok(s) => s,
        Err(e) => {
            say!("tapestry-battery: FAIL client B {:?}", e);
            return 1;
        }
    };
    if b.frame(true).is_err() {
        say!("tapestry-battery: FAIL B frame on");
        return 1;
    }
    fill(&mut b, BLUE);
    if b.present(None).is_err() {
        say!("tapestry-battery: FAIL B present");
        return 1;
    }
    // Heal both panes after the second hosting's chrome repaint.
    fill(&mut a, RED);
    fill(&mut b, BLUE);
    if a.present(None).is_err() || b.present(None).is_err() {
        say!("tapestry-battery: FAIL heal presents");
        return 1;
    }

    let layout = match read_file(root, "layout") {
        Some(s) => s,
        None => {
            say!("tapestry-battery: FAIL layout read");
            return 1;
        }
    };
    for line in layout.lines() {
        say!("battery-layout: {}", line);
    }
    let (pa, pb) = match (find_pane(&layout, a.id), find_pane(&layout, b.id)) {
        (Some(pa), Some(pb)) => (pa, pb),
        _ => {
            say!("tapestry-battery: FAIL panes not in layout");
            return 1;
        }
    };

    // Structure asserts: nonzero, disjoint, inside the display; the pane
    // geometry file agrees with the layout text (two views, one truth).
    if pa.w == 0 || pa.h == 0 || pb.w == 0 || pb.h == 0 || overlap(pa, pb) {
        say!(
            "tapestry-battery: FAIL rects (a=[{},{},{},{}] b=[{},{},{},{}])",
            pa.x,
            pa.y,
            pa.w,
            pa.h,
            pb.x,
            pb.y,
            pb.w,
            pb.h
        );
        return 1;
    }
    if pa.x + pa.w > disp.0 || pa.y + pa.h > disp.1 || pb.x + pb.w > disp.0 || pb.y + pb.h > disp.1
    {
        say!("tapestry-battery: FAIL rects out of display");
        return 1;
    }
    for (p, nm) in [(pa, "A"), (pb, "B")] {
        let path = alloc::format!("pane/{}/geometry", p.id);
        let g = read_file(root, &path).unwrap_or_default();
        let want = alloc::format!("{} {} {} {}", p.x, p.y, p.w, p.h);
        if g.trim() != want {
            say!(
                "tapestry-battery: FAIL {} geometry file '{}' != layout '{}'",
                nm,
                g.trim(),
                want
            );
            return 1;
        }
    }
    // An UNDECLARED user client (this battery has not written `session on`)
    // must not put the console renderer to sleep: its leaf keeps a real
    // column. A None here while the layout carries a foreign surface is the
    // parser drifting, not a headless run -- fail, never skip.
    match foreign_pane(&layout, &[a.id, b.id]) {
        Some(cid) => {
            let (cw, ch) = pane_wh(root, cid);
            if cw == 0 || ch == 0 {
                say!(
                    "tapestry-battery: FAIL console leaf backgrounded by an undeclared client ({} {})",
                    cw,
                    ch
                );
                return 1;
            }
            say!("battery: console leaf tiled {} {}", cw, ch);
        }
        None => {
            if layout
                .lines()
                .any(|l| leaf_surface(l).is_some_and(|n| n != a.id && n != b.id))
            {
                say!("tapestry-battery: FAIL foreign_pane found no console leaf in a layout that hosts one");
                return 1;
            }
        }
    }
    say!("tapestry-battery: structure OK");
    say!(
        "battery: stage1 centers {} {} {} {}",
        pa.x + pa.w / 2,
        pa.y + pa.h / 2,
        pb.x + pb.w / 2,
        pb.y + pb.h / 2
    );
    probe(root, pa.x + pa.w / 2, pa.y + pa.h / 2);
    probe(root, pb.x + pb.w / 2, pb.y + pb.h / 2);
    nap(DUMP_MS);

    // H-3b-1: the per-leaf Daylight tag bar. Every >1-leaf leaf carves a
    // header_h strip off its content TOP (HALCYON-VISUAL 3.2/4); the `tagbar`
    // file reports it and the compositor fills it `header`-bg -- the resting
    // fallback before a halcyond Role::Chrome surface binds. Assert A's tagbar
    // abuts its content (same x/width, meeting on y) and reads `header` at its
    // centre (the positive render witness the .exp samples).
    {
        let tbs = read_file(root, &alloc::format!("pane/{}/tagbar", pa.id)).unwrap_or_default();
        let mut it = tbs.split_whitespace();
        let tx = it.next().and_then(|s| s.parse::<u32>().ok());
        let ty = it.next().and_then(|s| s.parse::<u32>().ok());
        let tw = it.next().and_then(|s| s.parse::<u32>().ok());
        let th = it.next().and_then(|s| s.parse::<u32>().ok());
        match (tx, ty, tw, th) {
            (Some(tx), Some(ty), Some(tw), Some(th)) if th > 0 => {
                if tx != pa.x || tw != pa.w || ty + th != pa.y {
                    say!(
                        "tapestry-battery: FAIL tagbar '{}' not above A [{},{},{},{}]",
                        tbs.trim(),
                        pa.x,
                        pa.y,
                        pa.w,
                        pa.h
                    );
                    return 1;
                }
                say!("battery: tagbar A {} {}", tx + tw / 2, ty + th / 2);
                probe(root, tx + tw / 2, ty + th / 2);
                nap(DUMP_MS);
            }
            _ => {
                say!("tapestry-battery: FAIL tagbar file '{}'", tbs.trim());
                return 1;
            }
        }
    }

    // H-3b-2: the chrome-create gate. `create W H` takes optional
    // `role=<content|chrome>` + `bind=<pane-id>`; syntax is judged first
    // (E_INVAL for every peer), then a well-formed chrome request is
    // renderer-gated (E_PERM -- this battery is NOT the console renderer).
    // Four probes, two errno classes: the errno separates the parser's
    // verdict from the gate's. The positive twin (the same line from a
    // renderer, composited at A's tag bar) is halcyond's -- ls-halcyon at
    // H-3b-3. Errnos per libthyla-rs err.rs: T_E_INVAL = 22, T_E_PERM = 1.
    {
        let a_bind = alloc::format!("create 64 20 role=chrome bind={}", pa.id);
        let probes: [(&str, i64, &str); 8] = [
            ("create 64 20 role=bogus", -22, "unknown role -> E_INVAL"),
            (
                "create 64 20 role=chrome",
                -22,
                "chrome without bind -> E_INVAL",
            ),
            ("create 64 20 bind=1", -22, "bind without chrome -> E_INVAL"),
            (a_bind.as_str(), -1, "chrome from a non-renderer -> E_PERM"),
            // H-3c: the menu role takes no bind (syntax) and is renderer-gated
            // (authority) -- an ungated menu would float over any pane and
            // take its input.
            (
                "create 64 20 role=menu bind=1",
                -22,
                "menu with a bind -> E_INVAL",
            ),
            (
                "create 64 20 role=menu",
                -1,
                "menu from a non-renderer -> E_PERM",
            ),
            // H-3d: the status bar takes no bind (syntax) and is renderer-gated
            // (authority) -- an ungated status role would let any client carve
            // the display and own the bar that speaks for the system.
            (
                "create 64 20 role=status bind=1",
                -22,
                "status with a bind -> E_INVAL",
            ),
            (
                "create 64 20 role=status",
                -1,
                "status from a non-renderer -> E_PERM",
            ),
        ];
        for (cmd, want, what) in probes.iter() {
            let rc = raw_create(root, cmd);
            if rc != *want {
                say!(
                    "tapestry-battery: FAIL chrome-create gate: '{}' rc {} want {} ({})",
                    cmd,
                    rc,
                    want,
                    what
                );
                return 1;
            }
        }
        say!("battery: chrome-create gate OK");
        // H-3d: with no renderer bar the compositor's `statusbar` file reads
        // zeros -- the file exists, the rect is empty (the positive twin, a
        // real bar's rect + the carve it makes, is halcyond's: ls-halcyon).
        match read_file(root, "statusbar") {
            Some(t) if t.trim() == "0 0 0 0" => {
                say!("battery: statusbar file reads empty (no bar)")
            }
            other => {
                say!("tapestry-battery: FAIL statusbar file: {:?}", other);
                return 1;
            }
        }
    }

    // H-3b-4: the tile-status verb is a gated global verb (`tag <id> status
    // ok|err|resting`; the cfg-3 default-deny judges authority BEFORE
    // syntax, so a non-renderer sees E_PERM whatever it writes). The
    // discriminating pair: the write is REFUSED (rc -1) AND the pane's
    // `status` file -- an ungated read -- still says `resting` afterwards
    // (a refusal that had applied the write would read `err`). The
    // positive control one variable away is this same conn's determinism
    // verbs (probe-screen above, test-mode below), which succeed: the
    // battery runs in the console-owning session (vote 136). The
    // positive twin of the write is halcyond's (ls-halcyon).
    {
        let path = alloc::format!("pane/{}/status", pa.id);
        let s0 = read_file(root, &path).unwrap_or_default();
        if s0.trim() != "resting" {
            say!(
                "tapestry-battery: FAIL tag-status: fresh tile reads '{}' want resting",
                s0.trim()
            );
            return 1;
        }
        let rc = raw_ctl(root, &alloc::format!("tag {} status err", pa.id));
        if rc != -1 {
            say!(
                "tapestry-battery: FAIL tag-status: non-renderer write rc {} want -1 (E_PERM)",
                rc
            );
            return 1;
        }
        let s1 = read_file(root, &path).unwrap_or_default();
        if s1.trim() != "resting" {
            say!(
                "tapestry-battery: FAIL tag-status: the refused write changed the state to '{}'",
                s1.trim()
            );
            return 1;
        }
        say!("battery: tag-status gate OK");
    }

    // HALCYON-SCALE 4: the display scale is the seat's (the renderer or the
    // declared hosting session). A non-renderer's `scale 200` is refused
    // (rc -1, E_PERM: authority before syntax -- `scale bogus` is refused
    // the same way, never E_INVAL) AND the ctl's `scale` line -- an ungated
    // read -- still says what it said before. A refusal that had applied
    // the write would read 200 and every strip would be 40 px.
    {
        let before = read_file(root, "ctl")
            .and_then(|t| t.lines().find_map(|l| l.strip_prefix("scale ").map(|s| String::from(s.trim()))))
            .unwrap_or_default();
        if before.is_empty() {
            say!("tapestry-battery: FAIL scale: the ctl carries no `scale` line");
            return 1;
        }
        for (verb, what) in [("scale 200", "a valid scale"), ("scale bogus", "a bogus scale")] {
            let rc = raw_ctl(root, verb);
            if rc != -1 {
                say!(
                    "tapestry-battery: FAIL scale: non-renderer `{}` ({}) rc {} want -1 (E_PERM)",
                    verb,
                    what,
                    rc
                );
                return 1;
            }
        }
        let after = read_file(root, "ctl")
            .and_then(|t| t.lines().find_map(|l| l.strip_prefix("scale ").map(|s| String::from(s.trim()))))
            .unwrap_or_default();
        if after != before {
            say!(
                "tapestry-battery: FAIL scale: the refused write changed the scale {} -> {}",
                before,
                after
            );
            return 1;
        }
        say!("battery: scale gate OK (scale {})", before);
    }

    // H-3c: the menu verbs (`menu place <surface> <x> <y>` / `menu dismiss`)
    // ride the same default-deny gate: a non-renderer sees E_PERM whatever
    // it writes (authority before syntax), and the ungated `ctl` read shows
    // no menu placed afterwards (a refusal that had placed one would read a
    // rect). The positive twin -- the renderer placing a menu, the
    // compositor dismissing it against a wedged owner -- is ls-halcyon's.
    {
        let probes: [(&str, &str); 3] = [
            ("menu place 0 0 0", "place from a non-renderer"),
            ("menu dismiss", "dismiss from a non-renderer"),
            ("menu bogus", "unknown menu verb from a non-renderer"),
        ];
        for (cmd, what) in probes.iter() {
            let rc = raw_ctl(root, cmd);
            if rc != -1 {
                say!(
                    "tapestry-battery: FAIL menu gate: '{}' rc {} want -1 (E_PERM; {})",
                    cmd,
                    rc,
                    what
                );
                return 1;
            }
        }
        let ctl = read_file(root, "ctl").unwrap_or_default();
        if !ctl.lines().any(|l| l == "menu none") {
            say!("tapestry-battery: FAIL menu gate: ctl reads no `menu none` line after the refusals: {}", ctl.trim());
            return 1;
        }
        say!("battery: menu gate OK");
    }

    // The pane tree's trust model (the H-3b round F2; HALCYON.md 13.6): a
    // client acts only on what it OWNS -- a leaf hosting its own surface, a
    // subtree whose hosted surfaces are all its own -- and the renderer on
    // anything. The console renderer's leaf is neither ours nor empty, so
    // from this battery: `close` (the console-kill), `focus` (the input
    // steal) and a `tag` write (the rendered-identity forge) are all E_PERM,
    // and the pane is intact afterwards (still hosting its surface, its tag
    // unchanged). The positive control one variable away: the same `focus`
    // on OUR pane succeeds (rc >= 0). Headless (no console): the leg is
    // skipped with a line, never a hollow pass.
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        match foreign_pane(&fresh, &[a.id, b.id]) {
            None => say!("battery: pane-tree gate SKIPPED (no foreign pane -- headless)"),
            Some(cid) => {
                let tag0 = read_file(root, &alloc::format!("pane/{}/tag", cid)).unwrap_or_default();
                let tagpath = alloc::format!("pane/{}/tag", cid);
                let probes: [(&str, alloc::string::String); 3] = [
                    ("layout", alloc::format!("close {}", cid)),
                    ("layout", alloc::format!("focus {}", cid)),
                    (tagpath.as_str(), alloc::string::String::from("forged")),
                ];
                for (path, cmd) in probes.iter() {
                    let rc = raw_write(root, path, cmd);
                    if rc != -1 {
                        say!("tapestry-battery: FAIL pane-tree gate: '{}' <- '{}' rc {} want -1 (E_PERM)",
                            path, cmd, rc);
                        return 1;
                    }
                }
                let after = read_file(root, "layout").unwrap_or_default();
                if foreign_pane(&after, &[a.id, b.id]) != Some(cid) {
                    say!(
                        "tapestry-battery: FAIL pane-tree gate: the refused close changed the tree"
                    );
                    return 1;
                }
                let tag1 = read_file(root, &alloc::format!("pane/{}/tag", cid)).unwrap_or_default();
                if tag1 != tag0 {
                    say!("tapestry-battery: FAIL pane-tree gate: the refused tag write landed ('{}' -> '{}')",
                        tag0.trim(), tag1.trim());
                    return 1;
                }
                let rc = raw_write(root, "layout", &alloc::format!("focus {}", pa.id));
                if rc < 0 {
                    say!(
                        "tapestry-battery: FAIL pane-tree gate: focus on OUR pane refused rc {}",
                        rc
                    );
                    return 1;
                }
                // The positive control MOVED focus (that is the proof); put it
                // back on B, which the scenarios below assume is the active
                // child (hosted last) -- also ours, so it must succeed.
                let rc = raw_write(root, "layout", &alloc::format!("focus {}", pb.id));
                if rc < 0 {
                    say!(
                        "tapestry-battery: FAIL pane-tree gate: focus back on B refused rc {}",
                        rc
                    );
                    return 1;
                }
                say!("battery: pane-tree gate OK");
            }
        }
    }

    // Scenario 2 (G-6b, the resize protocol). B's pane content differs
    // from B's surface size, so the hosting reconcile issued B a
    // size-changing CONFIGURE offer. Negative probes first -- neither
    // consumes the standing offer: a stale serial (0 -- every real
    // serial is >= 1) answers E_AGAIN, an unknown one E_INVAL.
    match b.reweave(1, 1, 0) {
        Err(TapError::Busy) => {}
        r => {
            say!("tapestry-battery: FAIL stale-serial probe {:?}", r);
            return 1;
        }
    }
    match b.reweave(1, 1, 60000) {
        Err(TapError::Protocol) => {}
        r => {
            say!("tapestry-battery: FAIL unknown-serial probe {:?}", r);
            return 1;
        }
    }
    say!("battery: resize rejects OK");
    // The real ack: drain to the offer, reweave onto the new generation,
    // repaint at the exact pane size, present (which also retires the
    // displaced generation server-side).
    let cfg = match wait_kind(&mut b, TEV_CONFIGURE, "B CONFIGURE") {
        Some(ev) => ev,
        None => return 1,
    };
    if (cfg.value >> 16, cfg.value & 0xffff) == (b.w, b.h) {
        say!("tapestry-battery: FAIL expected a size-changing offer, got same-size");
        return 1;
    }
    match b.handle_configure(&cfg) {
        Ok(true) => {}
        r => {
            say!("tapestry-battery: FAIL reweave {:?}", r);
            return 1;
        }
    }
    // With that offer taken none stands, and an older serial is stale all the same.
    match b.reweave(1, 1, 0) {
        Err(TapError::Busy) => {}
        r => {
            say!("tapestry-battery: FAIL stale serial with no offer {:?}", r);
            return 1;
        }
    }
    // Scenario 2a (the H-arc round-1 audit, A-F2): the DRAINING refusal.
    // B has acked (the old generation drains until B's first present) but
    // not presented; a second, different-size offer arrives meanwhile (the
    // zoom: the display size) and its ack is refused E_AGAIN -- the second
    // arm, "present a frame, then re-ack", which no client implements: every
    // client drains events and acks the newest CONFIGURE. The compositor
    // therefore re-offers the standing size when the drain completes (B's
    // present), so B's normal path -- wait for a CONFIGURE, ack it -- lands
    // the zoom. Pre-fix nothing arrived and B stayed pane-sized on a zoomed
    // display until an unrelated relayout.
    {
        if !write_file(root, "layout", &alloc::format!("zoom {}", pb.id)) {
            say!("tapestry-battery: FAIL reoffer: zoom B");
            return 1;
        }
        let zcfg = match wait_kind(&mut b, TEV_CONFIGURE, "B CONFIGURE (zoom)") {
            Some(ev) => ev,
            None => return 1,
        };
        let (zw, zh) = (zcfg.value >> 16, zcfg.value & 0xffff);
        if (zw, zh) != disp {
            say!(
                "tapestry-battery: FAIL reoffer: the zoom offer is {}x{}, not the display",
                zw,
                zh
            );
            return 1;
        }
        match b.reweave(zw, zh, zcfg.code) {
            Err(TapError::Busy) => {}
            r => {
                say!("tapestry-battery: FAIL reoffer: the draining ack answered {:?}", r);
                return 1;
            }
        }
        // The drain: B's first present on its current generation.
        fill(&mut b, BLUE);
        if b.present(None).is_err() {
            say!("tapestry-battery: FAIL reoffer: the draining present");
            return 1;
        }
        // The re-offer (a fresh serial, the standing size) -- absent pre-fix.
        let again = match wait_kind(&mut b, TEV_CONFIGURE, "B CONFIGURE (re-offer after the drain)") {
            Some(ev) => ev,
            None => return 1,
        };
        if (again.value >> 16, again.value & 0xffff) != disp || again.code == zcfg.code {
            say!(
                "tapestry-battery: FAIL reoffer: got {}x{} serial {} (offer was serial {})",
                again.value >> 16,
                again.value & 0xffff,
                again.code,
                zcfg.code
            );
            return 1;
        }
        match b.handle_configure(&again) {
            Ok(true) => {}
            r => {
                say!("tapestry-battery: FAIL reoffer: reweave onto the re-offer {:?}", r);
                return 1;
            }
        }
        fill(&mut b, BLUE);
        if b.present(None).is_err() {
            say!("tapestry-battery: FAIL reoffer: present on the re-offered generation");
            return 1;
        }
        let g = read_file(root, &alloc::format!("pane/{}/geometry", pb.id)).unwrap_or_default();
        let want = alloc::format!("0 0 {} {}", disp.0, disp.1);
        if g.trim() != want {
            say!("tapestry-battery: FAIL reoffer: geometry '{}' != '{}'", g.trim(), want);
            return 1;
        }
        say!("battery: resize reoffer OK {} {}", b.w, b.h);
        // Back to the pane: unzoom offers the pane size again, on the
        // ordinary path (nothing is draining: B presented).
        if !write_file(root, "layout", &alloc::format!("zoom {}", pb.id)) {
            say!("tapestry-battery: FAIL reoffer: unzoom B");
            return 1;
        }
        let ucfg = match wait_kind(&mut b, TEV_CONFIGURE, "B CONFIGURE (unzoom)") {
            Some(ev) => ev,
            None => return 1,
        };
        match b.handle_configure(&ucfg) {
            Ok(true) => {}
            r => {
                say!("tapestry-battery: FAIL reoffer: reweave back to the pane {:?}", r);
                return 1;
            }
        }
    }
    fill(&mut b, BLUE);
    if b.present(None).is_err() {
        say!("tapestry-battery: FAIL post-reweave present");
        return 1;
    }
    // Two views, one truth again: the pane geometry file (driver view)
    // agrees with the reweaved surface dimensions (client view) -- B now
    // fits its pane exactly.
    {
        let path = alloc::format!("pane/{}/geometry", pb.id);
        let g = read_file(root, &path).unwrap_or_default();
        let want = alloc::format!("{} {} {} {}", pb.x, pb.y, b.w, b.h);
        if g.trim() != want {
            say!(
                "tapestry-battery: FAIL reweave geometry '{}' != '{}'",
                g.trim(),
                want
            );
            return 1;
        }
    }
    say!("battery: resize OK {} {}", b.w, b.h);

    // Scenario 2b (G-6c): the multi-rect present. ONE present carries TWO
    // rects (left half green, right half yellow); both must land -- a
    // rect0-only server would leave the right half blue, which the host
    // quarter-point samples catch.
    {
        let (bw, bh) = (b.w, b.h);
        let px = b.pixels();
        for y in 0..bh {
            for x in 0..bw {
                px[(y * bw + x) as usize] = if x < bw / 2 { GREEN } else { YELLOW };
            }
        }
        let rects = [
            Rect {
                x: 0,
                y: 0,
                w: bw / 2,
                h: bh,
            },
            Rect {
                x: bw / 2,
                y: 0,
                w: bw - bw / 2,
                h: bh,
            },
        ];
        if b.present_rects(&rects).is_err() {
            say!("tapestry-battery: FAIL multirect present");
            return 1;
        }
        say!(
            "battery: multirect ready {} {} {} {}",
            pb.x + bw / 4,
            pb.y + bh / 2,
            pb.x + 3 * bw / 4,
            pb.y + bh / 2
        );
        probe(root, pb.x + bw / 4, pb.y + bh / 2);
        probe(root, pb.x + 3 * bw / 4, pb.y + bh / 2);
        nap(DUMP_MS);
    }
    fill(&mut b, BLUE);
    if b.present(None).is_err() {
        say!("tapestry-battery: FAIL post-multirect restore");
        return 1;
    }
    // Scenario 2b-v (Warp-C C-3): the same two-rect present split TOP /
    // BOTTOM (green over yellow). A vertical asymmetry is what a solid
    // fill and a left/right split can never show: a composition that lands
    // rows mirrored or displaced (a blit box measured from the wrong edge)
    // reads the wrong color at one of the two quarter points, while every
    // other stage in this battery reads right. Probed, not dumped: the host
    // dump scenarios were written for the stages above and skip this line.
    {
        let (bw, bh) = (b.w, b.h);
        let px = b.pixels();
        for y in 0..bh {
            for x in 0..bw {
                px[(y * bw + x) as usize] = if y < bh / 2 { GREEN } else { YELLOW };
            }
        }
        let rects = [
            Rect {
                x: 0,
                y: 0,
                w: bw,
                h: bh / 2,
            },
            Rect {
                x: 0,
                y: bh / 2,
                w: bw,
                h: bh - bh / 2,
            },
        ];
        if b.present_rects(&rects).is_err() {
            say!("tapestry-battery: FAIL multirect-v present");
            return 1;
        }
        say!(
            "battery: multirect-v ready {} {} {} {}",
            pb.x + bw / 2,
            pb.y + bh / 4,
            pb.x + bw / 2,
            pb.y + 3 * bh / 4
        );
        probe(root, pb.x + bw / 2, pb.y + bh / 4);
        probe(root, pb.x + bw / 2, pb.y + 3 * bh / 4);
    }
    fill(&mut b, BLUE);
    if b.present(None).is_err() {
        say!("tapestry-battery: FAIL post-multirect-v restore");
        return 1;
    }

    // Scenario 2c (G-6c): tabbed mode + the D7 glyph-free strip. mode on
    // A's pane targets its parent (the [A/B] splitv). The active child
    // is B (hosted last), so A hides; the strip paints two segments --
    // A's BORDER_COLOR, B's FOCUS_COLOR (focus is inside B).
    if !write_file(root, "layout", &alloc::format!("mode {} tabbed", pa.id)) {
        say!("tapestry-battery: FAIL mode tabbed");
        return 1;
    }
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let (ta, tb) = match (find_pane(&fresh, a.id), find_pane(&fresh, b.id)) {
            (Some(ta), Some(tb)) => (ta, tb),
            _ => {
                say!("tapestry-battery: FAIL tabbed layout parse");
                return 1;
            }
        };
        if !ta.hidden || tb.hidden || tb.w == 0 {
            say!(
                "tapestry-battery: FAIL tabbed visibility (A hidden={} B hidden={})",
                ta.hidden,
                tb.hidden
            );
            return 1;
        }
        // B heals into the enlarged tab content (its bottom is cropped
        // until it re-acks; solid blue keeps the samples exact).
        fill(&mut b, BLUE);
        let _ = b.present(None);
        // The strip geometry from B's content rect: the container's outer
        // rect is content + the Daylight chrome ring on x, and strip(5) +
        // ring + tag bar(20) above it on y (TAB_STRIP_H = 5). The ring at the
        // default gaps=1 is floor(1)+bevel(2)+hairline(1) = 4 (HALCYON-VISUAL
        // section 2/2.4; tapestryd pane.rs recompute -- this driver runs on
        // the default image at default gaps). Since H-3b-1 each >1-leaf leaf
        // also carves a header_h(20) tag bar off its content TOP (section
        // 3.2/4), so B's content.y sits ring+tagbar below its rect and strip+
        // ring+tagbar below the container top.
        let inset = 4u32;
        let tagbar = 20u32; // METRICS.header_h

        // The tab strip sits at the container top. When aurora is excluded (F2
        // structural transparency) the tabbed root's active child is the ONLY
        // visible leaf, so it is borderless (no ring/tagbar) and sits at the
        // display top-left (tb.x=0, tb.y=strip). saturating_sub keeps the strip
        // coords valid there AND in the chromed >1-leaf case -- both land the
        // strip row center; a raw subtraction underflowed u32 -> OOB probe.
        let cx = tb.x.saturating_sub(inset);
        let cw = tb.w + 2 * inset;
        let sy = tb.y.saturating_sub(tagbar + inset + 5) + 2; // strip row center
        let sax = cx + cw / 4;
        let sbx = cx + 3 * cw / 4;
        say!("battery: tabbed ready {} {} {}", sy, sax, sbx);
        probe(root, sax, sy);
        probe(root, sbx, sy);
        nap(DUMP_MS);
    }
    // Cycle the active child: A reveals, B hides, focus follows into A.
    if !write_file(root, "layout", "tab next") {
        say!("tapestry-battery: FAIL tab next");
        return 1;
    }
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let (ta, tb) = match (find_pane(&fresh, a.id), find_pane(&fresh, b.id)) {
            (Some(ta), Some(tb)) => (ta, tb),
            _ => {
                say!("tapestry-battery: FAIL tab-cycle layout parse");
                return 1;
            }
        };
        if ta.hidden || !tb.hidden {
            say!("tapestry-battery: FAIL tab-cycle visibility");
            return 1;
        }
    }
    say!("battery: tab cycled");
    // Warp-C C-3 / the C-2d redraw contract on the COMPOSED path: A was
    // hidden (its presents composed nothing) and is revealed by the cycle;
    // its next present must land in the revealed pane. Present A red, then
    // probe the pane's center: the composed-screen gate requires red on
    // both device legs.
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        if let Some(ta) = find_pane(&fresh, a.id) {
            fill(&mut a, RED);
            let _ = a.present(None);
            say!(
                "battery: tab-cycled ready {} {}",
                ta.x + ta.w / 2,
                ta.y + ta.h / 2
            );
            probe(root, ta.x + ta.w / 2, ta.y + ta.h / 2);
            nap(DUMP_MS);
        }
    }
    // Restore splitv; heal both.
    if !write_file(root, "layout", &alloc::format!("mode {} splitv", pa.id)) {
        say!("tapestry-battery: FAIL mode splitv restore");
        return 1;
    }
    fill(&mut a, RED);
    fill(&mut b, BLUE);
    let _ = a.present(None);
    let _ = b.present(None);

    // Scenario 2d (G-6c): zoom. A's pane fills the display alone; A is
    // display-sized, so the scanout goes DIRECT at A's next present.
    if !write_file(root, "layout", &alloc::format!("zoom {}", pa.id)) {
        say!("tapestry-battery: FAIL zoom");
        return 1;
    }
    fill(&mut a, RED);
    if a.present(None).is_err() {
        say!("tapestry-battery: FAIL zoom present");
        return 1;
    }
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let want = alloc::format!("zoomed {}", pa.id);
        if !fresh.lines().next().unwrap_or("").contains(want.as_str()) {
            say!("tapestry-battery: FAIL zoom marker missing");
            return 1;
        }
        let g = read_file(root, &alloc::format!("pane/{}/geometry", pa.id)).unwrap_or_default();
        let wantg = alloc::format!("0 0 {} {}", disp.0, disp.1);
        if g.trim() != wantg {
            say!(
                "tapestry-battery: FAIL zoom geometry '{}' != '{}'",
                g.trim(),
                wantg
            );
            return 1;
        }
    }
    say!("battery: zoom ready");
    nap(DUMP_MS);
    // Toggle back; the layout (and A's pane rect) restore exactly.
    if !write_file(root, "layout", &alloc::format!("zoom {}", pa.id)) {
        say!("tapestry-battery: FAIL unzoom");
        return 1;
    }
    {
        let g = read_file(root, &alloc::format!("pane/{}/geometry", pa.id)).unwrap_or_default();
        let wantg = alloc::format!("{} {} {} {}", pa.x, pa.y, pa.w, pa.h);
        if g.trim() != wantg {
            say!(
                "tapestry-battery: FAIL unzoom geometry '{}' != '{}'",
                g.trim(),
                wantg
            );
            return 1;
        }
    }
    say!("battery: zoom restored");
    fill(&mut a, RED);
    fill(&mut b, BLUE);
    let _ = a.present(None);
    let _ = b.present(None);

    // Scenario 2e (G-6c): directional move (D6 re-parenting). B's parent
    // is the splitv -- a LEFT move escalates to the root splith, pulls B
    // out beside its subtree ([aurora | B | A] after the singleton
    // dissolves), then a RIGHT move swaps with A ([aurora | A | B]).
    if !write_file(root, "layout", &alloc::format!("move {} left", pb.id)) {
        say!("tapestry-battery: FAIL move left");
        return 1;
    }
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let (ma, mb) = match (find_pane(&fresh, a.id), find_pane(&fresh, b.id)) {
            (Some(ma), Some(mb)) => (ma, mb),
            _ => {
                say!("tapestry-battery: FAIL move-left layout parse");
                return 1;
            }
        };
        // B must sit BETWEEN the console leaf and A: left of A by rect, and
        // AFTER the console leaf by child order. The console leaf is
        // backgrounded (zero-rect) while the battery holds the display, so
        // only the layout text's line order places B relative to it -- a
        // pull-out landing BEFORE the console leaf would print B first.
        let leaves: alloc::vec::Vec<Option<u32>> = fresh.lines().map(leaf_surface).collect();
        let pos = |surf: u32| leaves.iter().position(|s| *s == Some(surf));
        let console = leaves
            .iter()
            .position(|s| matches!(s, Some(n) if *n != a.id && *n != b.id));
        let ordered = matches!(
            (console, pos(b.id), pos(a.id)),
            (Some(c), Some(bl), Some(al)) if c < bl && bl < al
        );
        if mb.x >= ma.x || !ordered {
            say!(
                "tapestry-battery: FAIL move-left order (B.x={} A.x={} lines console={:?} B={:?} A={:?})",
                mb.x,
                ma.x,
                console,
                pos(b.id),
                pos(a.id)
            );
            return 1;
        }
    }
    if !write_file(root, "layout", &alloc::format!("move {} right", pb.id)) {
        say!("tapestry-battery: FAIL move right");
        return 1;
    }
    let (ma, mb) = {
        let fresh = read_file(root, "layout").unwrap_or_default();
        match (find_pane(&fresh, a.id), find_pane(&fresh, b.id)) {
            (Some(ma), Some(mb)) if ma.x < mb.x => (ma, mb),
            _ => {
                say!("tapestry-battery: FAIL move-right order");
                return 1;
            }
        }
    };
    fill(&mut a, RED);
    fill(&mut b, BLUE);
    if a.present(None).is_err() || b.present(None).is_err() {
        say!("tapestry-battery: FAIL move heal presents");
        return 1;
    }
    // Fork-2 placement-aware samples (see sample_point): fit-inside
    // letterboxes (pane center), overflow crops (covered-region center).
    let (sax, say_) = sample_point(ma.x, ma.y, ma.w, ma.h, a.w, a.h);
    let (sbx, sby) = sample_point(mb.x, mb.y, mb.w, mb.h, b.w, b.h);
    say!("battery: move OK {} {} {} {}", sax, say_, sbx, sby);
    nap(DUMP_MS);

    // Focus leg 1: A takes focus; a QMP-typed key must arrive on A's
    // stream (and nowhere else -- the exp asserts no "battery: B key"
    // before the switch).
    if !write_file(root, "layout", &alloc::format!("focus {}", ma.id)) {
        say!("tapestry-battery: FAIL focus A");
        return 1;
    }
    say!("tapestry-battery: panes ready");
    if !wait_key(&mut a, "A") {
        return 1;
    }
    // Focus leg 2: switch to B via B's own pane ctl (exercising the
    // per-pane ctl verb path, vs the layout-file path used for A).
    if !write_file(root, &alloc::format!("pane/{}/ctl", mb.id), "focus") {
        say!("tapestry-battery: FAIL focus B");
        return 1;
    }
    say!("tapestry-battery: focus B");
    if !wait_key(&mut b, "B") {
        return 1;
    }

    // The chord leg (G-6c): focus sits on B; the host sends Super+Left.
    // The compositor intercepts it ABOVE the event stream (section 18.4)
    // and moves focus spatially to A -- A sees TEV_FOCUS gained, and B
    // sees the FOCUS lost WITHOUT ever seeing the arrow KEY.
    drain_settle(&mut a);
    say!("battery: chord ready");
    if !wait_focus_gained(&mut a, "chord") {
        return 1;
    }
    {
        // B's stream up to its FOCUS lost must carry no arrow key (the
        // Super press itself -- a modifier -- may appear; that is the
        // documented mods-visible behavior).
        let mut budget = LEG_EVENT_BUDGET;
        loop {
            match b.wait_event() {
                Ok(ev) => {
                    if ev.kind == TEV_KEY && matches!(ev.code, 103 | 105 | 106 | 108) {
                        say!("tapestry-battery: FAIL chord leaked arrow key {}", ev.code);
                        return 1;
                    }
                    if ev.kind == TEV_FOCUS && ev.value == 0 {
                        break;
                    }
                    budget -= 1;
                    if budget == 0 {
                        say!("tapestry-battery: FAIL B focus-lost never arrived");
                        return 1;
                    }
                }
                Err(e) => {
                    say!("tapestry-battery: FAIL chord B stream {:?}", e);
                    return 1;
                }
            }
        }
    }
    say!("battery: chord focus OK");

    // The rel legs (the relative-mouse arc): focus sits on A after the
    // chord. Leg 1 -- the mouse device: one injected QMP `rel` frame
    // must arrive as ONE exact TEV_PTR_REL (proves the third-function
    // claim + the EV_REL-without-ABS classify + the drain + the focused
    // routing, end to end). Leg 2 -- the abs-synthesis twin (the
    // abs-only-frontend mouse-look path, cocoa): two tablet abs
    // injections at the same Y; the first only SEEDS the delta base (no
    // rel), the second must arrive as the exact display-pixel delta.
    drain_settle(&mut a);
    say!("battery: rel ready");
    match wait_rel(&mut a, "mouse") {
        Some((7, 3)) => say!("battery: rel OK 7 3"),
        Some((dx, dy)) => {
            say!("tapestry-battery: FAIL mouse rel got ({}, {})", dx, dy);
            return 1;
        }
        None => return 1,
    }
    say!("battery: relsynth ready");
    match wait_rel(&mut a, "synth") {
        Some((160, 0)) => say!("battery: relsynth OK 160"),
        Some((dx, dy)) => {
            say!("tapestry-battery: FAIL synth rel got ({}, {})", dx, dy);
            return 1;
        }
        None => return 1,
    }

    // The turn leg: one pointer moved through both devices, as a frontend
    // that captures the pointer moves it. After motion from the mouse the
    // tablet's next position says only where the pointer is: it makes no
    // motion, and the position after it exactly its own. So the first REL
    // to arrive after the two positions is the second's, 160; counted from
    // the position the leg above left the tablet at, the first would have
    // arrived as -640.
    say!("battery: relturn ready");
    match wait_rel(&mut a, "turn mouse") {
        Some((5, 5)) => say!("battery: relturn mouse OK 5 5"),
        Some((dx, dy)) => {
            say!("tapestry-battery: FAIL turn mouse rel got ({}, {})", dx, dy);
            return 1;
        }
        None => return 1,
    }
    say!("battery: relturn seed ready");
    match wait_rel(&mut a, "turn") {
        Some((160, 0)) => say!("battery: relturn OK 160"),
        Some((dx, dy)) => {
            say!("tapestry-battery: FAIL turn rel got ({}, {})", dx, dy);
            return 1;
        }
        None => return 1,
    }

    // The test-mode leg (section 18.6, G-6c): freeze the FRAME clock,
    // prove it holds still, then drive it one tick by hand.
    if !write_file(root, "ctl", "test-mode on") {
        say!("tapestry-battery: FAIL test-mode on");
        return 1;
    }
    {
        let c1 = read_file(root, "ctl").unwrap_or_default();
        if !c1.contains("test-mode on") {
            say!("tapestry-battery: FAIL test-mode not reported on");
            return 1;
        }
        let t0 = ctl_u64(&c1, "tick ").unwrap_or(u64::MAX);
        nap(300);
        let t1 =
            ctl_u64(&read_file(root, "ctl").unwrap_or_default(), "tick ").unwrap_or(u64::MAX - 1);
        if t0 != t1 {
            say!(
                "tapestry-battery: FAIL frozen clock advanced ({} -> {})",
                t0,
                t1
            );
            return 1;
        }
        if !write_file(root, "ctl", "tick") {
            say!("tapestry-battery: FAIL tick write");
            return 1;
        }
        let t2 = ctl_u64(&read_file(root, "ctl").unwrap_or_default(), "tick ").unwrap_or(0);
        if t2 != t0 + 1 {
            say!("tapestry-battery: FAIL tick step ({} -> {})", t0, t2);
            return 1;
        }
    }
    say!("battery: test-mode OK");
    if !frame_optin_leg(root, &mut a) {
        return 1;
    }
    say!("battery: frame opt-in OK");

    // cfg-3: the apply-authority gate (AURORA-CONFIG.md section 3.3). The
    // battery is NOT the console renderer, so the AUTHORITY verbs must
    // refuse this conn -- while its ctl READ (the geometry parse above)
    // and the determinism verbs (the whole test-mode leg above) stay
    // live. A `mode` acceptance here would be exactly the privilege leak
    // the gate closes: any boot-chain client driving the shared display.
    if write_file(root, "ctl", "mode 640 480") {
        say!("tapestry-battery: FAIL gate: mode accepted from a non-renderer");
        return 1;
    }
    if write_file(root, "ctl", "clock-rate 30") {
        say!("tapestry-battery: FAIL gate: clock-rate accepted from a non-renderer");
        return 1;
    }
    // cfg-4: the runtime chord/gaps verbs are AUTHORITY too -- the
    // default-deny gate refuses them for this non-renderer conn by
    // construction (they are not in is_ungated_ctl). Valid commands that
    // would SUCCEED ungated, so a refusal proves the gate covers them.
    if write_file(root, "ctl", "chord super+g zoom") {
        say!("tapestry-battery: FAIL gate: chord accepted from a non-renderer");
        return 1;
    }
    if write_file(root, "ctl", "gaps 8") {
        say!("tapestry-battery: FAIL gate: gaps accepted from a non-renderer");
        return 1;
    }
    say!("battery: gate OK");

    // Warp-4 glsrc verb gate (the 2D leg): a warp ctx can never exist on
    // this box (the ctx mint is virgl-gated), so only the verb's own
    // edges are testable here -- and they must hold exactly. `off` with
    // nothing set is idempotent-Ok; naming any ctx is E_NOENT (the #178
    // fail-loud shape: the named half must exist at write); junk is
    // E_INVAL. Activation legs live in the thyla-gl quake gate. The
    // writes ride A's OWN conn (surface_ctl -- the minted ctl fd): F2
    // means the driver conn cannot even resolve A's surface dir, which
    // the first execution of these legs proved the hard way.
    if a.surface_ctl("glsrc off").is_err() {
        say!("tapestry-battery: FAIL glsrc off refused");
        return 1;
    }
    if a.surface_ctl("glsrc 1").is_ok() {
        say!("tapestry-battery: FAIL glsrc accepted a ctx that cannot exist");
        return 1;
    }
    if a.surface_ctl("glsrc bogus").is_ok() {
        say!("tapestry-battery: FAIL glsrc accepted junk");
        return 1;
    }
    if a.surface_ctl("glsrc off").is_err() {
        say!("tapestry-battery: FAIL glsrc off not idempotent");
        return 1;
    }
    say!("battery: glsrc gate OK");

    // The hold leg (TPRESENT_HOLD + release, G-6c): magenta blits into
    // the screen buffer NOW but the device push defers -- on screen B
    // stays blue until release. The host samples between the two dumps;
    // the typed key (routed to A, still focused from the chord) is the
    // sample-done handshake.
    fill(&mut b, MAGENTA);
    if b.present_hold(None).is_err() {
        say!("tapestry-battery: FAIL hold present");
        return 1;
    }
    let (hbx, hby) = sample_point(mb.x, mb.y, mb.w, mb.h, b.w, b.h);
    say!("battery: hold ready {} {}", hbx, hby);
    if !wait_key(&mut a, "hold-sync") {
        return 1;
    }
    if b.release().is_err() {
        say!("tapestry-battery: FAIL release");
        return 1;
    }
    say!("battery: released");
    nap(DUMP_MS);
    if !write_file(root, "ctl", "test-mode off") {
        say!("tapestry-battery: FAIL test-mode off");
        return 1;
    }
    if !read_file(root, "ctl")
        .unwrap_or_default()
        .contains("test-mode off")
    {
        say!("tapestry-battery: FAIL test-mode not reported off");
        return 1;
    }
    say!("battery: hold OK");

    // Determinism mode ends with the conn that turned it on: a second conn
    // freezes the clock and closes, and the mode must be off again once
    // tapestryd retires that conn -- else a battery that dies frozen leaves
    // every surface frozen for whoever comes next.
    {
        let r2 = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                b"/srv/tapestry".as_ptr(),
                13,
                T_OREAD,
            )
        };
        if r2 < 0 {
            say!("tapestry-battery: FAIL test-mode owner: second conn rc {}", r2);
            return 1;
        }
        if !write_file(r2, "ctl", "test-mode on") {
            unsafe { t_close(r2) };
            say!("tapestry-battery: FAIL test-mode owner: test-mode on from the second conn");
            return 1;
        }
        if !read_file(root, "ctl")
            .unwrap_or_default()
            .contains("test-mode on")
        {
            unsafe { t_close(r2) };
            say!("tapestry-battery: FAIL test-mode owner: the second conn's test-mode on not reported");
            return 1;
        }
        unsafe { t_close(r2) };
        let mut off = false;
        for _ in 0..30 {
            nap(100);
            if read_file(root, "ctl")
                .unwrap_or_default()
                .contains("test-mode off")
            {
                off = true;
                break;
            }
        }
        if !off {
            say!("tapestry-battery: FAIL test-mode owner: the mode outlived the conn that turned it on");
            return 1;
        }
        say!("battery: test-mode ends with the conn that turned it on");
    }

    // Scenario 3 (G-6b): the compositor-initiated pane close. Closing
    // B's pane strands the surface and queues the TEV_CLOSE exit
    // request; the surface stays live until the CLIENT destroys it
    // (drop) -- close is a request, never a forced retire.
    let b_id = b.id;
    if !write_file(root, "layout", &alloc::format!("close {}", mb.id)) {
        say!("tapestry-battery: FAIL close B pane");
        return 1;
    }
    if wait_kind(&mut b, TEV_CLOSE, "B CLOSE").is_none() {
        return 1;
    }
    if let Some(fresh) = read_file(root, "layout") {
        if find_pane(&fresh, b_id).is_some() {
            say!("tapestry-battery: FAIL B pane survived close");
            return 1;
        }
    }
    say!("battery: close event OK");
    drop(b);

    // H-4b: the one-shot placement claim (HALCYON.md 13.7 -- the layout-
    // restore placement primitive). Split OUR leaf (a new EMPTY leaf E takes
    // focus) and mint E's claim TWICE: the first token goes STALE under the
    // second (last mint wins). Move focus BACK onto A, so the focus path
    // would SPLIT A's tile. Then a create with the stale token must FALL
    // BACK to that path (it lands, but never in E, and E stays empty), and
    // a create with the live token must land in E itself -- the two legs
    // discriminate a working claim from a decorative one in both directions.
    // A malformed token is E_INVAL at the syntax gate (raw, no surface).
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let pa2 = match find_pane(&fresh, a.id) {
            Some(p) => p,
            None => {
                say!("tapestry-battery: FAIL claim: A's pane not found");
                return 1;
            }
        };
        if raw_write(root, "layout", &alloc::format!("split {} h", pa2.id)) < 0 {
            say!("tapestry-battery: FAIL claim: split A refused");
            return 1;
        }
        let fresh = read_file(root, "layout").unwrap_or_default();
        let eid = match empty_pane(&fresh) {
            Some(id) => id,
            None => {
                say!("tapestry-battery: FAIL claim: no focused empty leaf after split");
                return 1;
            }
        };
        let claim_path = alloc::format!("pane/{}/claim", eid);
        let stale = match read_claim(root, &claim_path) {
            Some(t) => t,
            None => {
                say!("tapestry-battery: FAIL claim: first mint unreadable");
                return 1;
            }
        };
        let live = match read_claim(root, &claim_path) {
            Some(t) => t,
            None => {
                say!("tapestry-battery: FAIL claim: second mint unreadable");
                return 1;
            }
        };
        if stale == live {
            say!("tapestry-battery: FAIL claim: two mints returned one token");
            return 1;
        }
        if raw_write(root, "layout", &alloc::format!("focus {}", pa2.id)) < 0 {
            say!("tapestry-battery: FAIL claim: focus back on A refused");
            return 1;
        }
        let rc = raw_create(root, "create 16 16 claim=nothex");
        if rc != -22 {
            say!(
                "tapestry-battery: FAIL claim: malformed token rc {} want -22 (E_INVAL)",
                rc
            );
            return 1;
        }
        let c1 = match Surface::open_claim(disp.0 / 2, disp.1 / 2, stale) {
            Ok(s) => s,
            Err(e) => {
                say!(
                    "tapestry-battery: FAIL claim: stale token refused {:?} (want fallback)",
                    e
                );
                return 1;
            }
        };
        let fresh = read_file(root, "layout").unwrap_or_default();
        match find_pane(&fresh, c1.id) {
            Some(pc) if pc.id != eid => {}
            other => {
                say!(
                    "tapestry-battery: FAIL claim: stale token steered into {:?} (E is {})",
                    other.map(|p| p.id),
                    eid
                );
                return 1;
            }
        }
        let e_surf = read_file(root, &alloc::format!("pane/{}/surface", eid)).unwrap_or_default();
        if e_surf.trim() != "none" {
            say!(
                "tapestry-battery: FAIL claim: E not empty after the stale fallback ('{}')",
                e_surf.trim()
            );
            return 1;
        }
        let c2 = match Surface::open_claim(disp.0 / 2, disp.1 / 2, live) {
            Ok(s) => s,
            Err(e) => {
                say!("tapestry-battery: FAIL claim: live token refused {:?}", e);
                return 1;
            }
        };
        let fresh = read_file(root, "layout").unwrap_or_default();
        match find_pane(&fresh, c2.id) {
            Some(pc) if pc.id == eid => {}
            other => {
                say!(
                    "tapestry-battery: FAIL claim: live token landed in {:?}, want E ({})",
                    other.map(|p| p.id),
                    eid
                );
                return 1;
            }
        }
        drop(c2);
        drop(c1);
        say!("battery: claim OK");
    }

    // The #56 latch's REAL discriminator (the fullscreen-zoom bug, aux 0048).
    // A SINGLE-SLOT client (thyla_tap's discipline: slot 0 IS the app's
    // framebuffer, complete by construction) presenting PARTIAL damage must
    // stay letterboxed: zoomed, its 640x400 frame scales 2x onto the whole
    // display and every partial present lands through the scale. Keyed on
    // damage coverage alone, the latch made DOSBox-X (changed scanline
    // bands, its menu bar) an "accumulator" and cropped it native at the
    // display's corner. The compositor's own one-shot placement line is the
    // witness aux's log LACKED after Super+F -- the .exp expects it for D --
    // and its latch line is a FAIL arm there. Then the one-variable-away
    // positive control: the SAME surface, rotation back on, two partial
    // presents -> the second (a second distinct slot) latches, as the aurora
    // class must.
    {
        let mut d = match Surface::open(disp.0 / 2, disp.1 / 2) {
            Ok(s) => s,
            Err(e) => {
                say!("tapestry-battery: FAIL client D {:?}", e);
                return 1;
            }
        };
        d.set_single_slot(true);
        fill(&mut d, BLUE);
        if d.present(None).is_err() {
            say!("tapestry-battery: FAIL D present");
            return 1;
        }
        say!("battery: singleslot D {}", d.id);
        let fresh = read_file(root, "layout").unwrap_or_default();
        let Some(pd) = find_pane(&fresh, d.id) else {
            say!("tapestry-battery: FAIL singleslot: D's pane not found");
            return 1;
        };
        if !write_file(root, "layout", &alloc::format!("zoom {}", pd.id)) {
            say!("tapestry-battery: FAIL singleslot: zoom D");
            return 1;
        }
        let g = read_file(root, &alloc::format!("pane/{}/geometry", pd.id)).unwrap_or_default();
        let wantg = alloc::format!("0 0 {} {}", disp.0, disp.1);
        if g.trim() != wantg {
            say!(
                "tapestry-battery: FAIL singleslot: zoom geometry '{}' != '{}'",
                g.trim(),
                wantg
            );
            return 1;
        }
        // The zoom's CONFIGURE (the display-size offer) is DECLINED: a fixed-
        // size client keeps its dims and the compositor letterboxes (fork 2).
        // The sample points are the compositor's own map of D's pixels.
        let (dw, dh) = (d.w, d.h);
        let (ox, oy, sw2, sh2) = libhalcyon::place::letterbox(dw, dh, disp.0, disp.1);
        let sx = |x: u32| ox + ((x as u64) * (sw2 as u64) / (dw as u64)) as u32;
        let sy = |y: u32| oy + ((y as u64) * (sh2 as u64) / (dh as u64)) as u32;
        // Partial present 1: the top-left quadrant goes GREEN; the rest of
        // the slot is still BLUE from the full present -- and must show so.
        {
            let px = d.pixels();
            for y in 0..dh / 4 {
                for x in 0..dw / 4 {
                    px[(y * dw + x) as usize] = GREEN;
                }
            }
        }
        if d.present(Some(Rect {
            x: 0,
            y: 0,
            w: dw / 4,
            h: dh / 4,
        }))
        .is_err()
        {
            say!("tapestry-battery: FAIL singleslot: partial present 1");
            return 1;
        }
        say!(
            "battery: singleslot zoomed {} {} {} {}",
            sx(dw / 8),
            sy(dh / 8),
            sx(3 * dw / 4),
            sy(3 * dh / 4)
        );
        probe(root, sx(dw / 8), sy(dh / 8));
        probe(root, sx(3 * dw / 4), sy(3 * dh / 4));
        nap(DUMP_MS);
        // Partial present 2 (the DOSBox steady state after Super+F): the
        // bottom-right quadrant goes YELLOW and must land through the scale.
        {
            let px = d.pixels();
            for y in 3 * dh / 4..dh {
                for x in 3 * dw / 4..dw {
                    px[(y * dw + x) as usize] = YELLOW;
                }
            }
        }
        if d.present(Some(Rect {
            x: 3 * dw / 4,
            y: 3 * dh / 4,
            w: dw - 3 * dw / 4,
            h: dh - 3 * dh / 4,
        }))
        .is_err()
        {
            say!("tapestry-battery: FAIL singleslot: partial present 2");
            return 1;
        }
        say!(
            "battery: singleslot damage {} {}",
            sx(7 * dw / 8),
            sy(7 * dh / 8)
        );
        probe(root, sx(7 * dw / 8), sy(7 * dh / 8));
        nap(DUMP_MS);
        if !write_file(root, "layout", &alloc::format!("zoom {}", pd.id)) {
            say!("tapestry-battery: FAIL singleslot: unzoom D");
            return 1;
        }
        // The control: rotation on, two partial presents. The first lands in
        // the pinned slot (no second slot yet -- no latch); the second rotates
        // to a fresh slot and MUST latch (the compositor says so).
        d.set_single_slot(false);
        let small = Rect {
            x: 0,
            y: 0,
            w: 8,
            h: 8,
        };
        if d.present(Some(small)).is_err() || d.present(Some(small)).is_err() {
            say!("tapestry-battery: FAIL singleslot: control presents");
            return 1;
        }
        say!("battery: singleslot control presented");
        drop(d);
    }
    // The partial-FIRST single-slot client (the H-arc round-1 audit, A-F6 +
    // the CPU-path half of A-F1): E never presents a full frame -- its very
    // FIRST present is one quadrant. Keyed on coverage alone (pre-fix) that
    // partial present LATCHES E an accumulator and crops it; keyed on
    // rotation (post-fix) a single-slot client never latches, so E
    // letterboxes and the quadrant lands through the scale. The strong
    // witness is the ABSENCE of a latch line for E after its first present
    // (Eopen anchors the watch; E reuses a freed surface id, so the earlier
    // control's latch on the same id sits BEFORE the anchor); the pixel
    // corroborates through a 2x zoom, where crop (native at the corner) and
    // letterbox (scaled to fill) put the quadrant's center in different
    // places. The GPU-path half -- a stale slot resource blitted whole --
    // has no HVF witness and is owed on the GL host.
    {
        let mut e = match Surface::open(disp.0 / 2, disp.1 / 2) {
            Ok(s) => s,
            Err(e) => {
                say!("tapestry-battery: FAIL client E {:?}", e);
                return 1;
            }
        };
        e.set_single_slot(true);
        let (ew, eh) = (e.w, e.h);
        {
            let px = e.pixels();
            for y in 0..eh / 4 {
                for x in 0..ew / 4 {
                    px[(y * ew + x) as usize] = GREEN;
                }
            }
        }
        // The anchor precedes the present, so the gate's latch watch sees
        // ONLY E's own present -- not the rotating control's earlier latch
        // on the same (reused) surface id.
        say!("battery: singleslot Eopen {}", e.id);
        if e.present(Some(Rect {
            x: 0,
            y: 0,
            w: ew / 4,
            h: eh / 4,
        }))
        .is_err()
        {
            say!("tapestry-battery: FAIL singleslot: E's partial-first present");
            return 1;
        }
        // Zoom E so the quadrant's scaled center is far from its native one:
        // post-fix (letterbox) the green fills the display top-left quadrant
        // and (2x-center) is green; pre-fix (crop) the native quadrant sits
        // in the display's top-left corner and the 2x-center is off it.
        let fresh = read_file(root, "layout").unwrap_or_default();
        let Some(pe) = find_pane(&fresh, e.id) else {
            say!("tapestry-battery: FAIL singleslot: E's pane not found");
            return 1;
        };
        if !write_file(root, "layout", &alloc::format!("zoom {}", pe.id)) {
            say!("tapestry-battery: FAIL singleslot: zoom E");
            return 1;
        }
        let g = read_file(root, &alloc::format!("pane/{}/geometry", pe.id)).unwrap_or_default();
        let mut it = g.split_ascii_whitespace().filter_map(|t| t.parse::<u32>().ok());
        let (Some(cx), Some(cy), Some(cw), Some(ch)) = (it.next(), it.next(), it.next(), it.next())
        else {
            say!("tapestry-battery: FAIL singleslot: E's zoom geometry '{}'", g.trim());
            return 1;
        };
        let (ox, oy, sw2, sh2) = libhalcyon::place::letterbox(ew, eh, cw, ch);
        // The green quadrant's center in source (ew/8, eh/8), through the
        // zoom's scale.
        let gx = cx + ox + ((ew as u64 / 8) * (sw2 as u64) / (ew as u64)) as u32;
        let gy = cy + oy + ((eh as u64 / 8) * (sh2 as u64) / (eh as u64)) as u32;
        say!("battery: singleslot partialfirst {} {} {}", e.id, gx, gy);
        probe(root, gx, gy);
        nap(DUMP_MS);
        // Unzoom before E drops, so the leg leaves the tree as it found it.
        let _ = write_file(root, "layout", &alloc::format!("zoom {}", pe.id));
        drop(e);
    }

    // The declared-handoff control, one variable away from the undeclared
    // check above: the SAME console leaf goes to the ZERO rect the moment the
    // conn HOSTING A declares `session on` (a standalone Surface owns its own
    // conn; `root` here is a separate, idle one -- an idle declaration holds
    // no display, by design), and gets its column back on `session off`.
    // Without it, "tiled because undeclared" is indistinguishable from
    // "backgrounding is absent".
    {
        let fresh = read_file(root, "layout").unwrap_or_default();
        let Some(cid) = foreign_pane(&fresh, &[a.id]) else {
            say!("tapestry-battery: FAIL declare control: no console leaf to background");
            return 1;
        };
        let (w0, h0) = pane_wh(root, cid);
        if w0 == 0 || h0 == 0 {
            say!("tapestry-battery: FAIL declare control: console leaf not tiled beforehand");
            return 1;
        }
        // A session's look goes with it. The Instrument bundle leaves the rows of its two
        // rails out of the panes' area, so the root container says which one is in force.
        // First a session that keeps its connection and hosts nothing any more: it is taken
        // over below.
        let instrument = alloc::format!(
            "theme {}",
            libhalcyon::theme::to_wire(&libhalcyon::instrument::Bundle::builtin(
                libhalcyon::instrument::Profile::Instrument
            ))
        );
        let area = || {
            read_file(root, "layout")
                .and_then(|l| layout_root_id(&l))
                .map_or((0, 0), |id| size_in(root, id, "frame"))
        };
        let whole = area();
        let idle = {
            let made = EventRing::connect().and_then(|r| {
                let s = Surface::open_on(&r, disp.0 / 2, disp.1 / 2)?;
                r.global_ctl("session on")?;
                r.global_ctl(&instrument)?;
                Ok((r, s))
            });
            match made {
                Ok((r, s)) => {
                    let worn = area();
                    drop(s);
                    let left = area();
                    if whole.1 == 0 || worn.1 == 0 || worn.1 >= whole.1 || left != worn {
                        say!(
                            "tapestry-battery: FAIL look control: the area is {:?}, {:?} with a session's look, {:?} with the session idle",
                            whole,
                            worn,
                            left
                        );
                        return 1;
                    }
                    r
                }
                Err(e) => {
                    say!("tapestry-battery: FAIL look control: no session with a look {:?}", e);
                    return 1;
                }
            }
        };
        if let Err(e) = a.global_ctl("session on") {
            say!(
                "tapestry-battery: FAIL declare control: session on refused {:?}",
                e
            );
            return 1;
        }
        let (w1, h1) = pane_wh(root, cid);
        if w1 != 0 || h1 != 0 {
            say!(
                "tapestry-battery: FAIL declare control: console leaf still tiled {} {} under a declared session",
                w1,
                h1
            );
            return 1;
        }
        say!("battery: console leaf backgrounded by the declaration");
        let taken = area();
        if taken != whole {
            say!(
                "tapestry-battery: FAIL look control: the area is {:?} after a takeover, want {:?}",
                taken,
                whole
            );
            return 1;
        }
        drop(idle);
        if let Err(e) = a.global_ctl(&instrument) {
            say!("tapestry-battery: FAIL look control: the push refused {:?}", e);
            return 1;
        }
        let worn = area();
        if worn.1 == 0 || worn.1 >= whole.1 {
            say!("tapestry-battery: FAIL look control: the area is {:?} with this session's look", worn);
            return 1;
        }
        say!("battery: a takeover takes the look back");
        // The round-1 C-F2 regression: a DECLARED session's `close` on the
        // container holding the (transparent, backgrounded) console leaf is
        // refused -- the destructive verb sees the whole subtree, not the
        // session's view of it. Pre-fix the close succeeded and the console
        // renderer received TEV_CLOSE.
        let Some(rid) = layout_root_id(&fresh) else {
            say!("tapestry-battery: FAIL declare control: no root container in the layout");
            return 1;
        };
        let rc = raw_write(root, &alloc::format!("pane/{}/ctl", rid), "close");
        if rc != -1 {
            say!(
                "tapestry-battery: FAIL declare control: close of the console's container rc {} want -1 (E_PERM)",
                rc
            );
            return 1;
        }
        let (wc, hc) = pane_wh(root, cid);
        if (wc, hc) != (0, 0)
            || foreign_pane(&read_file(root, "layout").unwrap_or_default(), &[a.id]).is_none()
        {
            say!("tapestry-battery: FAIL declare control: the refused close still disturbed the console leaf");
            return 1;
        }
        say!("battery: declared session cannot close the console's container");
        if let Err(e) = a.global_ctl("session off") {
            say!(
                "tapestry-battery: FAIL declare control: session off refused {:?}",
                e
            );
            return 1;
        }
        let (w2, h2) = pane_wh(root, cid);
        if (w2, h2) != (w0, h0) || area() != whole {
            say!(
                "tapestry-battery: FAIL declare control: console leaf {} {} after session off, want {} {}",
                w2,
                h2,
                w0,
                h0
            );
            return 1;
        }
        say!("battery: console leaf restored {} {}", w2, h2);
    }

    // Focus returns to the console's pane by the CLOSE path, not by a write
    // from here: focusing a pane we do not own is exactly what the pane-tree
    // gate refuses (the H-3b round F2), and when our last surface retires
    // its leaf closes and the layout re-focuses the survivor.
    // ---- HALCYON-WORKSPACES W-1b: switch, dormant, return, vanish ----
    // This harness is a CLIENT: it cannot inject Super+N, which lives on the
    // compositor's own key path, so the switch is driven by the `workspace N`
    // ctl verb. Client `a`'s tile is the witness -- the `layout` rows are the
    // ACTIVE root's, so a live tile must LEAVE those rows while another
    // workspace is up and come back when its own returns.
    {
        // The verb lives on the LAYOUT file (W-2b, ratified 2026-09-15) and is
        // authorized by PRINCIPAL, not by the conn-scoped seat -- so no
        // declaration is needed and the driver session drives it, exactly as
        // it drives `split`/`mode`/`tab`. W-1b put the verb on `ctl` and this
        // leg failed twice: once because the verb sat below a default-deny
        // gate with no conjunct, and once because the seat was a CONN and the
        // declaration rode a different session than the verb. The principal
        // rule dissolves both.
        //
        // NOT WITNESSED HERE: the authority axis. Refusal needs either a
        // non-session principal or a session hosting nothing, and this harness
        // is michael and hosts `a` -- it can construct neither. The old
        // "undeclared is refused" control was deleted rather than left to pass
        // for the wrong reason.
        // S4: `workspaces` is the ascending LIST of live numbers and `active`
        // is the active NUMBER -- identities, not a count and a position.
        let ws_header = |s: &str| -> Option<(alloc::vec::Vec<u32>, u32)> {
            let head = s.lines().next()?;
            let (mut list, mut k) = (None, None);
            let mut it = head.split_ascii_whitespace();
            while let Some(tok) = it.next() {
                match tok {
                    "workspaces" => {
                        list = it.next().map(|t| {
                            t.split(',')
                                .map(|p| p.parse::<u32>().ok())
                                .collect::<Option<alloc::vec::Vec<u32>>>()
                        })
                    }
                    "active" => k = it.next().and_then(|t| t.parse().ok()),
                    _ => {}
                }
            }
            Some((list??, k?))
        };
        let lay0 = read_file(root, "layout").unwrap_or_default();
        let Some((n0, k0)) = ws_header(&lay0) else {
            say!("tapestry-battery: FAIL workspaces: no `workspaces N active K` header");
            return 1;
        };
        if n0.as_slice() != [1] || k0 != 1 {
            say!("tapestry-battery: FAIL workspaces: header {:?} {}, want [1] 1", n0, k0);
            return 1;
        }
        if find_pane(&lay0, a.id).is_none() {
            say!("tapestry-battery: FAIL workspaces: our tile is not in workspace 1");
            return 1;
        }
        // SWITCH (and create: 2 is the next free number, the i3 rule).
        // On `a`'s RING session, never the driver session `root`: the seat is
        // a CONN, the declaration above was made on the ring, and this
        // harness holds two sessions (its own comment at the `root` open says
        // so). Driving the verb through `root` is what failed twice -- the
        // gate saw an undeclared conn that hosts nothing and refused E_PERM,
        // which `raw_ctl`'s flat `rc -1` could not tell from a tree refusal.
        if !write_file(root, "layout", "workspace 2") {
            say!("tapestry-battery: FAIL workspaces: `workspace 2` refused");
            return 1;
        }
        let lay1 = read_file(root, "layout").unwrap_or_default();
        match ws_header(&lay1) {
            Some((ref l, 2)) if l.as_slice() == [1, 2] => {}
            other => {
                say!("tapestry-battery: FAIL workspaces: header {:?} after the switch, want [1,2] 2", other);
                return 1;
            }
        }
        // DORMANT: workspace 1's tile is no longer in the active root's rows.
        if find_pane(&lay1, a.id).is_some() {
            say!("tapestry-battery: FAIL workspaces: the dormant tile is still tiled");
            return 1;
        }
        say!("battery: workspace 2 created and switched to; workspace 1 dormant");
        // S4: a SKIPPED number is CREATED, not refused -- the INVERSE of the
        // assertion this replaces. A number is an identity now, so `workspace
        // 9` makes workspace 9 whether or not 3..8 exist, which is what i3
        // actually does; the old rule existed to keep a dense vector
        // hole-free, a property of the representation.
        //
        // This is also the E2E proof of the LIST form: with 1, 2 and 9 live
        // the header must read `1,2,9`. A count could not express it -- it
        // would say `3`, and the rail would label chips that do not exist.
        if !write_file(root, "layout", "workspace 9") {
            say!("tapestry-battery: FAIL workspaces: `workspace 9` refused (S4: any free number may be made)");
            return 1;
        }
        let lay_sparse = read_file(root, "layout").unwrap_or_default();
        // [1,9], NOT [1,2,9]: leaving workspace 2 VANISHED it, because it was
        // inactive, empty and unreserved -- the i3 rule firing on the way out,
        // at the reconcile the switch triggers. This leg first asserted
        // [1,2,9] and the gate corrected it; the measurement was right and the
        // expectation was wrong.
        //
        // The gap is the better proof anyway: 1 and 9 are not contiguous, so a
        // COUNT would render `2` here and could not describe the set at all.
        match ws_header(&lay_sparse) {
            Some((ref l, 9)) if l.as_slice() == [1, 9] => {}
            other => {
                say!(
                    "tapestry-battery: FAIL workspaces: header {:?} on the sparse set, want [1,9] 9",
                    other
                );
                return 1;
            }
        }
        say!("battery: workspace 9 created from a gap; the header lists 1,9");
        // RETURN, which also VANISHES the empty inactive workspace 9 (i3).
        // Workspace 2 is already gone -- it was reaped when this leg left it
        // for 9 -- so only one empty remains to drop here.
        if !write_file(root, "layout", "workspace 1") {
            say!("tapestry-battery: FAIL workspaces: `workspace 1` refused");
            return 1;
        }
        let lay2 = read_file(root, "layout").unwrap_or_default();
        if find_pane(&lay2, a.id).is_none() {
            say!("tapestry-battery: FAIL workspaces: our tile did not come back");
            return 1;
        }
        match ws_header(&lay2) {
            Some((ref l, 1)) if l.as_slice() == [1] => {}
            other => {
                say!(
                    "tapestry-battery: FAIL workspaces: header {:?} after the return, want [1] 1 (both empties must vanish)",
                    other
                );
                return 1;
            }
        }
        say!("battery: workspace 1 returned with its tile; the empty workspace vanished");
    }

    // Vote 136 (#880): every determinism verb above was admitted because this
    // process runs in the console-owning session; the child proves the other
    // half -- the same verbs refused once it has left that session.
    match libthyla_rs::process::Command::new("/bin/tapestry-battery")
        .arg("--not-console-owner")
        .spawn()
    {
        Ok(mut child) => match child.wait() {
            Ok(st) if st.success() => {}
            Ok(st) => {
                say!("tapestry-battery: FAIL console-owner gate: the child exited {}", st.raw());
                return 1;
            }
            Err(e) => {
                say!("tapestry-battery: FAIL console-owner gate: wait {:?}", e);
                return 1;
            }
        },
        Err(e) => {
            say!("tapestry-battery: FAIL console-owner gate: spawn {:?}", e);
            return 1;
        }
    }

    unsafe { t_close(root) };
    say!("tapestry-battery: PASS");
    // `a` drops on return (`b` already did, scenario 3): the surfaces
    // retire, the panes collapse, and the console pane returns to
    // fullscreen direct scanout.
    0
}
