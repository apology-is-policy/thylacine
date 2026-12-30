//! Native storage generation checks through the real compositor protocol.
//! Owns two surfaces in the console's temporary graphical session; no peer
//! surface or process is touched. Some of the checks need the kernel to refuse a
//! map, so all of them run in a program that was started with a budget (`start`).
use crate::fund::{self, Meter};
use alloc::format;
use alloc::vec::Vec;
use libhalcyon::fund::weave_bytes;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::io::Read;
use libthyla_rs::process::Command;
use libthyla_rs::{t_open, t_pread, t_weft_map, t_write, T_OREAD, T_OWRITE};
use tapestry::{Event, EventRing, Rect, Surface, TapError, TEV_CONFIGURE, TEV_FOCUS, TEV_STORAGE};
pub type Result<T = ()> = core::result::Result<T, &'static str>;
pub fn check(ok: bool, why: &'static str) -> Result {
    if ok {
        Ok(())
    } else {
        Err(why)
    }
}
pub fn open(r: &EventRing, path: &str, mode: u32) -> Result<File> {
    let fd = unsafe { t_open(r.root(), path.as_ptr(), path.len(), mode) };
    check(fd >= 0, "open")?;
    Ok(unsafe { File::from_raw_fd(fd as i32, Rights::READ | Rights::WRITE) })
}
fn leaf(r: &EventRing, s: &Surface) -> Result<u32> {
    let mut text = alloc::string::String::new();
    open(r, "layout", T_OREAD as u32)?
        .read_to_string(&mut text)
        .map_err(|_| "layout")?;
    for l in text.lines() {
        let mut w = l.split_whitespace();
        let Some(id) = w.next() else { continue };
        if w.next() == Some("leaf") && w.next() == Some(format!("surface={}", s.id).as_str()) {
            return id.trim_end_matches('*').parse().map_err(|_| "leaf id");
        }
    }
    Err("leaf missing")
}
fn pane(r: &EventRing, id: u32, cmd: &str) -> Result {
    let f = open(r, &format!("pane/{id}/ctl"), T_OWRITE as u32)?;
    check(
        unsafe { t_write(f.as_raw_fd() as i64, cmd.as_ptr(), cmd.len()) } == cmd.len() as i64,
        "pane ctl",
    )
}
fn paint(s: &mut Surface) -> Result {
    if s.is_drawable() {
        s.pixels().fill(0xff183042);
        s.present(None).map_err(|_| "full paint")?;
    }
    Ok(())
}
fn configure(s: &mut Surface, e: &Event) -> Result {
    match s.handle_configure(e) {
        Ok(_) => paint(s),
        Err(TapError::Busy) => Ok(()),
        Err(_) => Err("configure"),
    }
}
// Read until the requested storage event, processing resize offers but leaving
// storage commands under explicit test control. Deadline uses guest monotonic
// time; no sleep is mistaken for acknowledgement of a transition.
fn offer(r: &EventRing, s: &mut Surface, kind: u16) -> Result<Event> {
    let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
    loop {
        r.poll().map_err(|_| "ring poll")?;
        while let Some(e) = s.poll_event().map_err(|_| "event")? {
            if e.kind == TEV_STORAGE && e.code == kind {
                return Ok(e);
            }
            if e.kind == TEV_CONFIGURE {
                configure(s, &e)?;
            }
        }
        check(
            libthyla_rs::time::monotonic_ns() < end,
            "storage offer deadline",
        )?;
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
}
fn token(e: &Event) -> u64 {
    (e.rune as u64) << 32 | e.value as u64
}
fn raw_present(f: &File) -> i64 {
    let mut b = [0u8; 32];
    b[..4].copy_from_slice(&1u32.to_le_bytes());
    unsafe { t_write(f.as_raw_fd() as i64, b.as_ptr(), b.len()) }
}
fn geometry(f: &File) -> i64 {
    let mut b = [0u8; 128];
    unsafe { t_pread(f.as_raw_fd() as i64, b.as_mut_ptr(), b.len(), 0) }
}
fn run_inner() -> Result {
    let r = EventRing::connect_sqpoll().map_err(|_| "connect")?;
    r.global_ctl("session on").map_err(|_| "declare")?;
    let meter = Meter::start()?;
    let mut a = Surface::open_storage_claim_on(&r, 640, 400, 0).map_err(|_| "surface A")?;
    meter.holds(a.w, a.h)?;
    r.global_ctl("session on").map_err(|_| "redeclare")?;
    let al = leaf(&r, &a)?;
    pane(&r, al, "focus")?;
    paint(&mut a)?;
    pane(&r, al, "split h")?;
    let mut b = Surface::open_on(&r, 640, 400).map_err(|_| "legacy B")?;
    let bl = leaf(&r, &b)?;
    paint(&mut b)?;
    pane(&r, bl, "zoom")?;
    let stale = offer(&r, &mut a, 1)?;
    pane(&r, al, "focus")?;
    check(
        matches!(a.handle_storage(&stale), Err(TapError::Busy)),
        "stale suspend accepted",
    )?;
    check(a.is_drawable(), "stale suspend lost pixels")?;
    // Drain the unzoom resize before opening the retained handles. Repeating
    // hide/show later also covers CONFIGURE interleaving with storage events.
    pane(&r, bl, "focus")?;
    pane(&r, bl, "zoom")?;
    let hide = offer(&r, &mut a, 1)?;
    let oldw = open(&r, &format!("surface/{}/weave", a.id), T_OREAD as u32)?;
    let oldp = open(&r, &format!("surface/{}/present", a.id), T_OWRITE as u32)?;
    check(geometry(&oldw) > 0, "old geometry before suspend")?;
    let meter = Meter::beside(a.w, a.h)?;
    a.handle_storage(&hide).map_err(|_| "suspend")?;
    check(!a.is_drawable(), "suspend retained client mapping")?;
    meter.is_clear()?;
    let meter = Meter::start()?;
    check(geometry(&oldw) < 0, "dormant old geometry accepted")?;
    check(raw_present(&oldp) == -116, "dormant old present not ESTALE")?;
    pane(&r, al, "focus")?;
    let show = offer(&r, &mut a, 2)?;
    a.handle_storage(&show).map_err(|_| "resume")?;
    meter.holds(a.w, a.h)?;
    check(
        a.is_drawable() && !a.is_ready(),
        "resume published before paint",
    )?;
    check(
        geometry(&oldw) < 0 && raw_present(&oldp) == -116,
        "old generation revived",
    )?;
    check(
        a.present(Some(Rect {
            x: 0,
            y: 0,
            w: 1,
            h: 1,
        }))
        .is_err(),
        "partial first paint accepted",
    )?;
    check(a.present_hold(None).is_err(), "held first paint accepted")?;
    paint(&mut a)?;
    check(a.is_ready(), "full repaint not ready")?;
    check(
        a.surface_ctl(&format!("storage abort {}", token(&show)))
            .is_err(),
        "abort retired published image",
    )?;
    drop(oldw);
    drop(oldp);
    libthyla_rs::println!("STORAGE stale offers, fresh fids and first full paint PASS");
    // Simulate the client's post-allocation map/setup failure using the exact
    // public resume/abort sequence; this is not an injected kernel ENOMEM.
    pane(&r, bl, "focus")?;
    pane(&r, bl, "zoom")?;
    let hide = offer(&r, &mut a, 1)?;
    a.handle_storage(&hide).map_err(|_| "second suspend")?;
    pane(&r, al, "focus")?;
    let show = offer(&r, &mut a, 2)?;
    let t = token(&show);
    let ctl = open(&r, &format!("surface/{}/ctl", a.id), T_OWRITE as u32)?;
    let resume = || fund::pay(&ctl, a.w, a.h, &format!("storage resume {t}"));
    check(resume() > 0, "raw resume")?;
    let abandoned = open(&r, &format!("surface/{}/weave", a.id), T_OREAD as u32)?;
    check(geometry(&abandoned) > 0, "allocated resume geometry")?;
    a.surface_ctl(&format!("storage abort {t}"))
        .map_err(|_| "raw abort")?;
    check(geometry(&abandoned) < 0, "aborted generation accepted")?;
    check(resume() == fund::EAGAIN, "aborted token replay")?;
    drop(ctl);
    drop(abandoned);
    let end = libthyla_rs::time::monotonic_ns() + 100_000_000;
    while libthyla_rs::time::monotonic_ns() < end {
        r.poll().map_err(|_| "abort poll")?;
        while let Some(e) = a.poll_event().map_err(|_| "abort event")? {
            check(e.kind != TEV_STORAGE, "failed reveal retries on idle")?;
            if e.kind == TEV_CONFIGURE {
                configure(&mut a, &e)?;
            }
        }
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
    pane(&r, bl, "focus")?;
    pane(&r, bl, "zoom")?;
    pane(&r, al, "focus")?;
    let fresh = offer(&r, &mut a, 2)?;
    check(token(&fresh) != t, "retry reused token")?;
    a.handle_storage(&fresh).map_err(|_| "retry resume")?;
    paint(&mut a)?;
    check(a.is_ready() && leaf(&r, &a)? == al, "retry lost identity")?;
    libthyla_rs::println!("STORAGE abort, idle suppression and later reveal retry PASS");
    resized_while_hidden(&r, &mut a, al, bl)?;
    refused_and_asked_again(&r, &mut a, al, bl)?;
    // Legacy surface remains usable after every opt-in generation retirement.
    pane(&r, bl, "focus")?;
    paint(&mut b)?;
    libthyla_rs::println!("STORAGE legacy sibling PASS");
    closed_without_pixels(&r, a, al, &mut b, bl)?;
    drop(b);
    raw_generations(&r)?;
    no_room_beside(&r)?;
    fund::refusals(&r)?;
    fund::sent_or_not(&r)?;
    fund::reckoned(&r)
}

// A tile closes that has the focus and has not taken its pixels back yet. The one beside it is
// told that the keys are its own now, and gets the room, with nothing else happening.
fn closed_without_pixels(r: &EventRing, mut a: Surface, al: u32, b: &mut Surface, bl: u32) -> Result {
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    let hide = offer(r, &mut a, 1)?;
    a.handle_storage(&hide).map_err(|_| "last suspend")?;
    // What it was told of the focus so far is not what is asked about.
    let quiet = libthyla_rs::time::monotonic_ns() + 200_000_000;
    until(r, b, "a pause", |_| libthyla_rs::time::monotonic_ns() >= quiet)?;
    pane(r, al, "focus")?;
    offer(r, &mut a, 2)?;
    hears_focus(r, b, 0, "the loss of the focus")?;
    let beside = b.w;
    check(!a.is_drawable(), "pixels that nobody asked for")?;
    drop(a);
    hears_focus(r, b, 1, "the focus of a tile that closed without pixels")?;
    until(r, b, "the room of a tile that closed without pixels", |b| b.w > beside)?;
    libthyla_rs::println!("STORAGE a tile without pixels closes PASS");
    Ok(())
}
fn hears_focus(r: &EventRing, s: &mut Surface, value: u32, why: &'static str) -> Result {
    let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
    let mut heard = false;
    while !heard {
        check(libthyla_rs::time::monotonic_ns() < end, why)?;
        r.poll().map_err(|_| "ring poll")?;
        while let Some(e) = s.poll_event().map_err(|_| "event")? {
            heard |= e.kind == TEV_FOCUS && e.value == value;
            if e.kind == TEV_CONFIGURE {
                configure(s, &e)?;
            }
        }
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
    Ok(())
}
// The pane gets another size between the offer to resume and the answer, which is paid for at the
// size before. Nothing is allocated; the new size comes first, and then another offer.
fn resized_while_hidden(r: &EventRing, a: &mut Surface, al: u32, bl: u32) -> Result {
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    let hide = offer(r, a, 1)?;
    a.handle_storage(&hide).map_err(|_| "third suspend")?;
    let before = (a.w, a.h);
    let meter = Meter::start()?;
    pane(r, al, "focus")?;
    let show = offer(r, a, 2)?;
    pane(r, al, "zoom")?;
    check(
        matches!(a.handle_storage(&show), Err(TapError::Busy)) && !a.is_drawable(),
        "a resume paid for at another size",
    )?;
    meter.is_clear()?;
    let again = offer(r, a, 2)?;
    check(token(&again) != token(&show), "the same offer twice")?;
    check((a.w, a.h) != before && !a.is_drawable(), "the new size comes before the offer")?;
    a.handle_storage(&again).map_err(|_| "resume at the new size")?;
    meter.holds(a.w, a.h)?;
    paint(a)?;
    check(a.is_ready(), "repaint at the new size")?;
    pane(r, al, "zoom")?;
    libthyla_rs::println!("FUND resume at another size PASS");
    Ok(())
}
// The program's own account refuses what an offer takes. Nothing was sent, so the offer stands, and
// the same event is taken once there is room (SHARED-MEMORY-ACCOUNTING 19).
fn refused_and_asked_again(r: &EventRing, a: &mut Surface, al: u32, bl: u32) -> Result {
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    let hide = offer(r, a, 1)?;
    a.handle_storage(&hide).map_err(|_| "fourth suspend")?;
    pane(r, al, "focus")?;
    let show = offer(r, a, 2)?;
    fund::with_none_to_be_had(r, || {
        check(
            matches!(a.handle_storage(&show), Err(TapError::NoRoom)) && !a.is_drawable(),
            "a resume there is no room for",
        )?;
        check(matches!(Surface::open_on(r, 64, 64), Err(TapError::NoRoom)), "a surface there is no room for")
    })?;
    // Nor does another size of the pane end the offer, once it is acknowledged.
    pane(r, al, "zoom")?;
    let size = another_size(r, a)?;
    let before = (a.w, a.h);
    check(
        matches!(a.handle_configure(&size), Ok(true)) && (a.w, a.h) != before && !a.is_drawable(),
        "another size while there are no pixels",
    )?;
    check(matches!(a.handle_storage(&show), Ok(true)), "the same resume once there is room")?;
    paint(a)?;
    check(a.is_ready(), "repaint after a refusal")?;
    pane(r, al, "zoom")?;
    let size = another_size(r, a)?;
    let before = (a.w, a.h);
    fund::with_none_to_be_had(r, || {
        check(
            matches!(a.handle_configure(&size), Err(TapError::NoRoom)) && (a.w, a.h) == before && a.is_drawable(),
            "a size there is no room for",
        )
    })?;
    check(
        matches!(a.handle_configure(&size), Ok(true)) && (a.w, a.h) != before,
        "the same size once there is room",
    )?;
    paint(a)?;
    libthyla_rs::println!("FUND refused and asked again PASS");
    Ok(())
}
// The CONFIGURE that offers `s` another size, not answered.
fn another_size(r: &EventRing, s: &mut Surface) -> core::result::Result<Event, &'static str> {
    let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
    loop {
        r.poll().map_err(|_| "ring poll")?;
        while let Some(e) = s.poll_event().map_err(|_| "event")? {
            if e.kind == TEV_CONFIGURE {
                if (e.value >> 16, e.value & 0xffff) != (s.w, s.h) {
                    return Ok(e);
                }
                configure(s, &e)?;
            }
        }
        check(libthyla_rs::time::monotonic_ns() < end, "no other size is offered")?;
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
}
// Drain `s` until it has another size, which `done` recognises, or fail after five seconds.
fn until(r: &EventRing, s: &mut Surface, why: &'static str, done: impl Fn(&Surface) -> bool) -> Result {
    let end = libthyla_rs::time::monotonic_ns() + 5_000_000_000;
    loop {
        r.poll().map_err(|_| "ring poll")?;
        while let Some(e) = s.poll_event().map_err(|_| "event")? {
            if e.kind == TEV_CONFIGURE {
                configure(s, &e)?;
            }
        }
        if done(s) {
            return Ok(());
        }
        check(libthyla_rs::time::monotonic_ns() < end, why)?;
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(1));
    }
}
// Map the pixels that `s` has once more, and again, until the kernel has no room for them.
fn map_until_refused(r: &EventRing, s: &Surface, held: &mut Vec<File>) -> Result {
    for _ in 0..256 {
        let f = open(r, &format!("surface/{}/weave", s.id), T_OREAD as u32)?;
        let va = unsafe { t_weft_map(f.as_raw_fd() as u64, 0) };
        if va <= 0 {
            return check(va == fund::ENOMEM, "a map past this program's budget is refused as no room");
        }
        held.push(f);
    }
    Err("did not reach this program's budget")
}
// `s` goes back from the whole display to its pane while the kernel has room for fewer pixels
// than the pane needs: the new ones are refused beside the old, and mapped once those have gone.
fn shrinks_without_room(r: &EventRing, s: &mut Surface, beside: &Surface) -> Result {
    let small = weave_bytes(s.w, s.h);
    let l = leaf(r, s)?;
    pane(r, l, "focus")?;
    pane(r, l, "zoom")?;
    until(r, s, "zoomed", |s| weave_bytes(s.w, s.h) > small)?;
    let big = weave_bytes(s.w, s.h);
    let mut held = Vec::new();
    map_until_refused(r, s, &mut held)?;
    check(!held.is_empty(), "the same pixels are not mapped twice")?;
    map_until_refused(r, beside, &mut held)?;
    pane(r, l, "zoom")?;
    until(r, s, "back in its pane", |s| weave_bytes(s.w, s.h) < big)?;
    check(
        weave_bytes(s.w, s.h) >= weave_bytes(beside.w, beside.h),
        "there was room beside the old pixels",
    )?;
    check(s.is_drawable(), "a resize without room lost the pixels")?;
    paint(s)
}
// `s` grows from its pane to the whole display while the kernel has no room to map the new pixels,
// also with the old ones gone: a storage surface stands without any. The compositor has granted the
// size and keeps the old pixels until the new are presented. So the next CONFIGURE, whatever size it
// names, maps those that stand, and the size of the pane comes behind their picture.
fn grows_without_a_map(r: &EventRing, s: &mut Surface, beside: &Surface) -> Result {
    let small = (s.w, s.h);
    let l = leaf(r, s)?;
    pane(r, l, "focus")?;
    let mut held = Vec::new();
    map_until_refused(r, s, &mut held)?;
    map_until_refused(r, beside, &mut held)?;
    pane(r, l, "zoom")?;
    let size = another_size(r, s)?;
    let big = (size.value >> 16, size.value & 0xffff);
    check(weave_bytes(big.0, big.1) > 2 * weave_bytes(small.0, small.1), "control: twice the pixels")?;
    check(
        matches!(s.handle_configure(&size), Err(TapError::Map)) && !s.is_drawable() && (s.w, s.h) == big,
        "pixels there is no room to map",
    )?;
    drop(held);
    pane(r, l, "zoom")?;
    let size = another_size(r, s)?;
    check((size.value >> 16, size.value & 0xffff) == small, "control: the size of its pane")?;
    check(
        matches!(s.handle_configure(&size), Ok(true)) && s.is_drawable() && (s.w, s.h) == big,
        "the pixels that stand come first",
    )?;
    paint(s)?;
    until(r, s, "and then those of its pane", |s| (s.w, s.h) == small)?;
    check(s.is_drawable(), "a size without a map lost the pixels")?;
    libthyla_rs::println!("STORAGE a size there was no room to map PASS");
    Ok(())
}
// Of the two kinds of surface, each in turn.
fn no_room_beside(r: &EventRing) -> Result {
    let mut a = Surface::open_storage_on(r, 640, 400).map_err(|_| "roomless A")?;
    let al = leaf(r, &a)?;
    pane(r, al, "focus")?;
    until(r, &mut a, "A has a pane", |s| (s.w, s.h) != (640, 400))?;
    let whole = weave_bytes(a.w, a.h);
    pane(r, al, "split h")?;
    let mut b = Surface::open_on(r, 640, 400).map_err(|_| "roomless B")?;
    until(r, &mut b, "B has a pane", |s| (s.w, s.h) != (640, 400))?;
    until(r, &mut a, "A makes way for B", |s| weave_bytes(s.w, s.h) < whole)?;
    shrinks_without_room(r, &mut a, &b)?;
    shrinks_without_room(r, &mut b, &a)?;
    grows_without_a_map(r, &mut a, &b)?;
    libthyla_rs::println!("STORAGE resize without room for both sizes PASS");
    Ok(())
}
/// The pages of 4 KiB that the checks may map of others' memory, 128 MiB. A program is held to its
/// page budget for that as for its own memory, each apart, and without one to as much as the machine has.
const MAY_MAP: u32 = 32768;

/// The checks, in a program with a budget. It says itself how they went, if it gets to that.
pub fn start() -> i64 {
    let ran = Command::new("/bin/kaua-term-probe").arg("--storage-within").page_budget(MAY_MAP).spawn();
    match ran.and_then(|mut c| c.wait()).map(|s| s.raw()) {
        Ok(rc @ (0 | 1)) => rc.into(),
        other => {
            libthyla_rs::println!("storage-probe: FAIL -- the checks ended with {:?}", other);
            1
        }
    }
}

pub fn run() -> i64 {
    match run_inner() {
        Ok(()) => {
            libthyla_rs::println!("storage-probe: PASS");
            0
        }
        Err(why) => {
            libthyla_rs::println!("storage-probe: FAIL -- {}", why);
            1
        }
    }
}

// A raw owned surface keeps the mapped fids of generations that have gone, which a
// libtapestry Surface closes.
struct RawSurface {
    id: u32,
    ctl: File,
    /// The size last acknowledged, which a resume is paid for at.
    size: (u32, u32),
    /// The offer of another that waits for that: its serial and size.
    told: Option<(u16, u32, u32)>,
    /// Sizes are noted and not acknowledged.
    mute: bool,
}
impl RawSurface {
    /// Without pixels a size costs nothing, so the line names nobody. A stale offer is refused, and
    /// the newer one is on its way.
    fn acknowledge(&mut self) {
        let Some((serial, w, h)) = self.told.take() else {
            return;
        };
        if write(&self.ctl, &format!("resize {w} {h} {serial}")).is_ok() {
            self.size = (w, h);
        }
    }
    fn hide(&mut self, events: &File) -> Result {
        let hide = raw_offer(self, events, 1)?;
        write(&self.ctl, &format!("storage suspend {hide}"))?;
        self.acknowledge();
        Ok(())
    }
    /// The next offer to resume that is for the size acknowledged. One that is not has nothing
    /// allocated, and another follows the new size.
    fn reveal(&mut self, events: &File) -> Result<u64> {
        for _ in 0..8 {
            let show = raw_offer(self, events, 2)?;
            match fund::pay(&self.ctl, self.size.0, self.size.1, &format!("storage resume {show}")) {
                1.. => return Ok(show),
                fund::EAGAIN => {}
                _ => return Err("raw resume"),
            }
        }
        Err("raw resume at no size")
    }
}
impl Drop for RawSurface {
    fn drop(&mut self) {
        let _ = write(&self.ctl, "destroy");
    }
}
pub fn write(f: &File, s: &str) -> Result {
    check(
        unsafe { t_write(f.as_raw_fd() as i64, s.as_ptr(), s.len()) } == s.len() as i64,
        "raw ctl",
    )
}
fn raw_offer(raw: &mut RawSurface, f: &File, kind: u16) -> Result<u64> {
    for _ in 0..128 {
        let mut b = [0u8; 24];
        let n = unsafe { libthyla_rs::t_read(f.as_raw_fd() as i64, b.as_mut_ptr(), b.len()) };
        check(n == 24, "raw event size")?;
        let (what, code) = (u16::from_le_bytes([b[0], b[1]]), u16::from_le_bytes([b[2], b[3]]));
        if what == TEV_CONFIGURE {
            let size = u32::from_le_bytes(b[4..8].try_into().unwrap());
            raw.told = Some((code, size >> 16, size & 0xffff));
            if kind == 2 && !raw.mute {
                raw.acknowledge();
            }
        }
        if what == TEV_STORAGE && code == kind {
            let lo = u32::from_le_bytes(b[4..8].try_into().unwrap());
            let hi = u32::from_le_bytes(b[8..12].try_into().unwrap());
            return Ok((hi as u64) << 32 | lo as u64);
        }
    }
    Err("raw offer flood")
}
fn raw_generations(r: &EventRing) -> Result {
    let mut ctl = open(r, "surface/new", libthyla_rs::T_ORDWR as u32)?;
    let mut id = alloc::string::String::new();
    ctl.read_to_string(&mut id).map_err(|_| "raw id")?;
    let mut raw = RawSurface {
        id: id.trim().parse().map_err(|_| "raw id parse")?,
        ctl,
        size: (640, 400),
        told: None,
        mute: false,
    };
    check(fund::pay(&raw.ctl, 640, 400, "create 640 400") > 0, "raw create")?;
    write(&raw.ctl, "storage 1")?;
    let mut text = alloc::string::String::new();
    open(r, "layout", T_OREAD as u32)?
        .read_to_string(&mut text)
        .map_err(|_| "raw layout")?;
    let al = text
        .lines()
        .find_map(|l| {
            let mut w = l.split_whitespace();
            let id = w.next()?;
            if w.next()? == "leaf" && w.next()? == format!("surface={}", raw.id) {
                id.trim_end_matches('*').parse::<u32>().ok()
            } else {
                None
            }
        })
        .ok_or("raw leaf")?;
    let events = open(r, &format!("surface/{}/event", raw.id), T_OREAD as u32)?;
    let old = open(r, &format!("surface/{}/weave", raw.id), T_OREAD as u32)?;
    let oldva = unsafe { t_weft_map(old.as_raw_fd() as u64, 0) };
    check(oldva > 0, "raw initial map")?;
    unsafe { (oldva as *mut u32).write_volatile(0xff123456) };
    pane(r, al, "split h")?;
    let mut b = Surface::open_on(r, 640, 400).map_err(|_| "raw sibling")?;
    let bl = leaf(r, &b)?;
    paint(&mut b)?;
    pane(r, bl, "zoom")?;
    raw.hide(&events)?;
    check(geometry(&old) < 0, "raw dormant geometry")?;
    check(
        unsafe { (oldva as *const u32).read_volatile() } == 0xff123456,
        "old pinned map freed",
    )?;
    pane(r, al, "focus")?;
    raw.reveal(&events)?;
    let current = open(r, &format!("surface/{}/weave", raw.id), T_OREAD as u32)?;
    let va = unsafe { t_weft_map(current.as_raw_fd() as u64, 0) };
    check(va > 0, "raw fresh map")?;
    unsafe {
        (va as *mut u32).write_volatile(0xffabcdef);
        (oldva as *mut u32).write_volatile(0xff654321)
    };
    check(
        unsafe { (va as *const u32).read_volatile() } == 0xffabcdef,
        "old map aliases fresh",
    )?;
    let p = open(r, &format!("surface/{}/present", raw.id), T_OWRITE as u32)?;
    check(raw_present(&p) == 32, "raw full present")?;
    drop(old);
    drop(p);
    libthyla_rs::println!("STORAGE retained old mapping remains pinned and cannot alias PASS");
    // Keep the test process's old mappings charged until its budget has no room
    // for a new generation. This uses ordinary owned fids and a budget that any
    // program may start another with, not a test syscall or a fault-injection switch.
    let mut retained = alloc::vec![current];
    let mut refused = false;
    for _ in 0..64 {
        pane(r, bl, "focus")?;
        pane(r, bl, "zoom")?;
        raw.hide(&events)?;
        pane(r, al, "focus")?;
        let show = raw.reveal(&events)?;
        let next = open(r, &format!("surface/{}/weave", raw.id), T_OREAD as u32)?;
        let nextva = unsafe { t_weft_map(next.as_raw_fd() as u64, 0) };
        if nextva <= 0 {
            drop(next);
            write(&raw.ctl, &format!("storage abort {show}"))?;
            refused = true;
            break;
        }
        retained.push(next);
        let p = open(r, &format!("surface/{}/present", raw.id), T_OWRITE as u32)?;
        check(raw_present(&p) == 32, "pressure full present")?;
    }
    check(refused, "the budget refused no generation")?;
    libthyla_rs::println!(
        "STORAGE real map refusal after {} retained generations",
        retained.len()
    );
    drop(retained);
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    pane(r, al, "focus")?;
    raw.reveal(&events)?;
    let fresh = open(r, &format!("surface/{}/weave", raw.id), T_OREAD as u32)?;
    check(
        unsafe { t_weft_map(fresh.as_raw_fd() as u64, 0) } > 0,
        "map retry after release",
    )?;
    let p = open(r, &format!("surface/{}/present", raw.id), T_OWRITE as u32)?;
    check(raw_present(&p) == 32, "pressure recovery paint")?;
    libthyla_rs::println!("STORAGE actual mapping refusal, abort and recovery PASS");
    // The size stays what the last resume had, so what is refused is the voucher.
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    raw.hide(&events)?;
    pane(r, al, "focus")?;
    let show = raw_offer(&mut raw, &events, 2)?;
    fund::short_resume(&raw.ctl, raw.size.0, raw.size.1, show)?;
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    pane(r, al, "focus")?;
    let next = raw.reveal(&events)?;
    check(next != show, "the offer that was refused comes again")?;
    libthyla_rs::println!("FUND short resume PASS");
    // The pane changes under an offer and comes back. Whoever holds the size that it has again has
    // nothing to acknowledge, and is offered its pixels all the same.
    pane(r, bl, "focus")?;
    pane(r, bl, "zoom")?;
    raw.hide(&events)?;
    pane(r, al, "focus")?;
    let show = raw_offer(&mut raw, &events, 2)?;
    let (w, h) = raw.size;
    pane(r, al, "zoom")?;
    let early = fund::pay(&raw.ctl, w, h, &format!("storage resume {show}"));
    check(early == fund::EAGAIN, "a resume at a size that the pane has no more")?;
    pane(r, al, "zoom")?;
    raw.mute = true;
    let next = raw_offer(&mut raw, &events, 2)?;
    let resumed = fund::pay(&raw.ctl, w, h, &format!("storage resume {next}"));
    check(next != show && resumed > 0, "a resume once the pane is back at its size")?;
    libthyla_rs::println!("STORAGE a pane that comes back to its size PASS");
    Ok(())
}
