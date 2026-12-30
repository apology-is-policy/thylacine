// libtapestry -- the native client-side weave for /dev/tapestry (Tapestry
// G-3, stage 0; TAPESTRY.md section 18). The aux-track POC's client model
// (arm events -> drain -> render -> present + recycle-gate) folded onto the
// REAL substrate: the `Loom` seam trait is cashed for `libthyla_rs::loom`
// (the io_uring-inverted 9P ring), the mock surface for the live tapestryd
// protocol.
//
// NAMING: a Loom weaves threads into fabric; a Tapestry is the woven
// picture. The client maps a surface's *weave* (the shared framebuffer the
// V2 grant-is-the-share vote delivers) and operates a *Loom ring* to
// present into it.
//
// THE SESSION MODEL (F2; the H-3c-2 EVENT SET): an `EventRing` is ONE 9P
// session to /srv/tapestry (open=connect mints a fresh server conn per
// opener) + ONE Loom ring, and every Surface a client opens on it shares
// both. The compositor keys authority on the peer PROCESS, so a client's
// surfaces stay unresolvable from any other process's session -- the
// per-session isolation the design binds -- while one thread waits for ANY
// of its surfaces' events with one blocking enter (io_uring's one ring per
// thread). One session per ring is load-bearing, not convenience: a Loom
// wait pumps the session of its FIRST in-flight op only
// (loom_wait_for_completions), so a ring over two sessions would starve the
// second -- the H-3c lever measured that starvation across two rings on two
// sessions (the session-reader model), which is what this replaces.
// `Surface::fullscreen` / `open` keep a private ring + session each (the
// one-surface clients: aurora, the battery, warp-prove).
//
// THE WIRE (stage 0):
//   open /srv/tapestry            -> the session root (the ring's)
//   open surface/new (mint)      -> the surface ctl fid; read -> "<id>"
//   write ctl "create W H ..."   -> weave + GPU resource allocated
//   open surface/<id>/weave      -> read geometry; SYS_WEFT_MAP -> the
//                                    zero-copy client mapping (Tweft rides
//                                    the kernel's own session op)
//   open surface/<id>/present    -> a synchronous write of a tpresent; the
//                                    Rwrite is the D1 recycle gate
//   open surface/<id>/event      -> LOOM_OP_READ of 24-byte tevent records
//                                    on the ring's registered handle
//
// EVENT READS ARE SINGLE-SHOT, deliberately: a multishot READ re-arms into
// the SAME registered slice, so a shot landing before the client drains the
// prior one overwrites it -- droppable for FRAME, a lost KEY for the
// never-drop classes. Until Loom grows a provided-buffer pool (the io_uring
// buf_ring analog; a G-6 seam), the client re-arms after each drain --
// correct by construction, one syscall per delivery batch.

#![no_std]
// The `guest` feature is the syscall-bound half (every Surface, the ring's
// Loom + session); off, the crate is the wire types + `ring` (the slot
// bookkeeping), which the host tests drive.
#![cfg_attr(not(feature = "guest"), allow(dead_code))]

extern crate alloc;

#[cfg(feature = "guest")]
use alloc::rc::Rc;
#[cfg(feature = "guest")]
use alloc::string::String;
use alloc::vec::Vec;
#[cfg(feature = "guest")]
use core::cell::RefCell;

#[cfg(feature = "guest")]
use core::sync::atomic::{AtomicBool, Ordering};
#[cfg(feature = "guest")]
use libhalcyon::fund::{funded_bytes, Figures, Keep, Leaves};
#[cfg(feature = "guest")]
use libthyla_rs::loom::{RegisteredBuffer, Ring, Sqe, ENTER_GETEVENTS, SETUP_SQPOLL};
#[cfg(feature = "guest")]
use libthyla_rs::{
    account::ACCOUNT_SELF,
    t_close, t_open, t_poll, t_read, t_voucher_close, t_voucher_create, t_weft_map, t_write,
    TPollFd, T_ORDWR, T_OREAD, T_OWRITE, T_POLLIN, T_WALK_OPEN_FROM_ROOT,
};

pub mod admission;
pub mod offers;
pub mod ordered;
pub mod relief;
pub mod seat;
pub mod window;
mod ring;

/// H-4b-3: the env var the layout-restore tool seeds into a spawned child's
/// `/env`, carrying the one-shot placement claim for the leaf the tool placed
/// it in (13.7's opaque cookie -- the child never learns its placement).
#[cfg(feature = "guest")]
const CLAIM_ENV: &str = "TAPESTRY_CLAIM";

/// Set once the process has consumed its inherited placement claim, so only
/// the FIRST content surface claims. Later surfaces of the same process (and
/// any descendant that inherited the value) open normally. The server-side
/// consume is already one-shot -- a spent token falls back to focus placement
/// -- so this latch is a correctness-neutral optimization that also silences
/// the "claim unmatched" log line a second read would provoke.
#[cfg(feature = "guest")]
static CLAIM_TAKEN: AtomicBool = AtomicBool::new(false);

/// Take this process's inherited placement claim, exactly once. Returns the
/// token iff `TAPESTRY_CLAIM` is present and a well-formed 32-hex `u128` and
/// no earlier call has taken it. Absent/malformed -> None (the common case:
/// a normally-launched program has no such var and opens un-placed).
#[cfg(feature = "guest")]
fn take_env_claim() -> Option<u128> {
    if CLAIM_TAKEN.load(Ordering::Relaxed) {
        return None;
    }
    let v = libthyla_rs::env::var(CLAIM_ENV)?;
    let s = v.trim();
    if s.len() != 32 || !s.bytes().all(|b| b.is_ascii_hexdigit()) {
        return None;
    }
    let tok = u128::from_str_radix(s, 16).ok()?;
    // Only NOW consume the latch: an absent/malformed var leaves it unset, so
    // a later well-formed value (a child that writes its own /env) is still
    // honored, while a race between two first opens lets exactly one win.
    if CLAIM_TAKEN.swap(true, Ordering::Relaxed) {
        return None;
    }
    // Spent: drop the var from THIS process's /env (a deep copy -- the
    // spawner's is untouched) so a grandchild spawned from here does not
    // inherit a token that names a leaf already taken. Best-effort: a
    // surviving stale token only ever falls back to focus placement.
    let _ = libthyla_rs::fs::remove_file("/env/TAPESTRY_CLAIM");
    Some(tok)
}

pub const TPRESENT_LEN: usize = 32;
pub const TPRESENT_V1: u32 = 1;
/// Hold-this-frame (section 18.6; test-mode builds only): the present
/// completes normally but the scanout push defers until `release`.
pub const TPRESENT_HOLD: u32 = 1 << 0;
/// One additional damage rect (multi-rect, G-6c): rect_count k >= 2 rides
/// rects 1..k inline after the 32-byte header (payload 32 + 16*(k-1)).
pub const TRECT_LEN: usize = 16;
pub const TEVENT_LEN: usize = 24;

pub const TEV_KEY: u16 = 1;
pub const TEV_PTR_MOVE: u16 = 2;
pub const TEV_PTR_BTN: u16 = 3;
/// Relative pointer motion: value packs signed display-pixel deltas
/// dx<<16|dy (i16 each); routed to the FOCUSED surface (section 18.4).
pub const TEV_PTR_REL: u16 = 9;
pub const TEV_SCROLL: u16 = 4;
pub const TEV_FRAME: u16 = 5;
pub const TEV_CONFIGURE: u16 = 6;
pub const TEV_FOCUS: u16 = 7;
pub const TEV_CLOSE: u16 = 8;
/// The layout tree changed structurally (a split, a close, a tab flip, a
/// backgrounding): re-read `layout`. Sent to ONE surface of the DECLARED
/// session conn (`session on`), which owns leaves it hosts nothing in yet
/// -- a split of an EMPTY leaf fans no CONFIGURE and no FOCUS to anyone, so
/// without this the new empties waited for an unrelated event. `value` is
/// the layout epoch.
pub const TEV_LAYOUT: u16 = 10;
/// The pointer left this CHROME surface (HALCYON-INSTRUMENT 9.1, I-3): sent
/// only to a `Role::Chrome` surface, when the compositor's routing moves off
/// it -- onto another surface, the desktop, a track, or a placed menu's grab.
/// A header un-hovers on it; content surfaces never receive it.
pub const TEV_PTR_LEAVE: u16 = 11;

/// HALCYON-INSTRUMENT 9.3 (I-7, widened at I-7b and TC-1b): a Super chord
/// the compositor does not act on itself -- the picker, the keyboard
/// reference, the ask-before-closing-a-running-job and the tile's history
/// live in the environment, not the compositor -- delivered to the
/// REGISTERED RAIL's owner so it can act under its own authority. `code`
/// names the request (1 = picker, 2 = help, 3 = close the focused pane, 4 =
/// forget its history); `value` is 1 for the first two and the FOCUSED
/// PANE's id for the last two, so the owner acts on the compositor's focus
/// rather than re-deriving it from a layout file it may have read a wake
/// ago. Sent only when a rail is registered: with none, the picker, the
/// reference and the history chord are said and dropped (the environment
/// has none of them there), while the CLOSE falls back to the compositor's
/// own structural close.
pub const TEV_CHORD: u16 = 12;
/// Opt-in pixel storage: code 1 suspend / 2 resume, value+rune = u64 token.
pub const TEV_STORAGE: u16 = 13;
/// `TEV_STORAGE`'s codes: the compositor asks for the pixels of a surface off
/// screen, or offers a shown one new pixels.
pub const STORAGE_SUSPEND: u16 = 1;
pub const STORAGE_RESUME: u16 = 2;

/// A decoded tevent record (section 18.4; 24 bytes on the wire).
#[derive(Clone, Copy, Debug)]
pub struct Event {
    pub kind: u16,
    pub code: u16,
    pub value: u32,
    pub rune: u32,
    pub mods: u16,
    pub flags: u16,
    pub tick: u64,
}

/// A damage rectangle.
#[derive(Clone, Copy, Debug)]
pub struct Rect {
    pub x: u32,
    pub y: u32,
    pub w: u32,
    pub h: u32,
}

#[derive(Debug)]
pub enum TapError {
    /// The ring carries MAX_RING_SURFACES surfaces already.
    Full,
    Connect,
    Protocol,
    Create,
    /// The pixels could not be mapped, or, after a resume, the compositor could
    /// not allocate them: a storage surface has none, and the resume's offer is
    /// over. The next one comes the next time it is shown.
    Map,
    Loom,
    Present,
    /// This surface's event stream ended: the compositor retired it (a menu
    /// it dismissed, a destroyed surface). The ring and its other surfaces
    /// live on.
    Closed,
    /// The compositor is gone: the kernel ended this ring's session with its
    /// device-gone completion (the server end vanished; vote M98). Every
    /// surface on the ring is dead. Drop them all -- before the kernel's
    /// orphan reaper takes their weave mappings, 2 s after the death -- then
    /// re-attach with `EventRing::connect_within(COMPOSITOR_RETURN_MS, ..)`
    /// and create them again (COMPOSITOR-SUPERVISION section 6).
    Gone,
    /// The compositor answered E_AGAIN -- routine backpressure, RETRY.
    /// Either a resize ack whose serial went stale (a newer CONFIGURE
    /// superseded it -- drain events and ack that one), a prior reweave still
    /// draining (present a frame, then re-ack), or a ctl verb that landed in a
    /// service pass whose per-pass layout budget was already spent.
    Busy,
    /// No memory for it: this program's own account refused what a line would
    /// have had allocated, or, for a surface to be made or resized, the
    /// compositor could not allocate it. Nothing changed. After a resize the
    /// surface keeps its size and its pixels, and the compositor fits them into
    /// the pane. The offer stands, after a resize and after a resume: the same
    /// event can be handled again once there is memory, and another comes with
    /// the next change of the pane.
    NoRoom,
}

/// Errnos as the syscall layer returns them.
const E_AGAIN: i64 = -11;
const E_NOMEM: i64 = -12;
#[cfg(feature = "guest")]
const E_NOSPC: i64 = -28;

/// How long a client re-attaching after `Gone` waits for a compositor to
/// come back: the warden keeper's horizon (libdriver `KEEPER_HORIZON_MS`,
/// pinned by a host test), past which the keeper has started every
/// incarnation it ever will, or given up.
pub const COMPOSITOR_RETURN_MS: u64 = 159_000;

/// The re-attach's first pause and its cap: the keeper's own back-off
/// bounds (a new incarnation takes at least the first to start; the cap
/// finds a posted one within half a second).
const CONNECT_RETRY_FIRST_MS: u32 = 50;
const CONNECT_RETRY_MAX_MS: u32 = 500;

/// The pause after `attempt` failed connects (0-based), doubling to the cap.
fn connect_retry_ms(attempt: u32) -> u32 {
    (CONNECT_RETRY_FIRST_MS << (attempt.min(16))).min(CONNECT_RETRY_MAX_MS)
}

/// The pace of a re-attach after `Gone`, for a client that keeps working
/// while it waits (a console renderer keeps draining its console): the first
/// try is due at once, each failed one waits `connect_retry_ms` longer, and
/// no try is put past the bound, so the last one falls on it.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Reattach {
    end_ns: u64,
    next_ns: u64,
    attempt: u32,
}

impl Reattach {
    /// A re-attach that began at `now_ns` and gives up `within_ms` later.
    pub fn within(now_ns: u64, within_ms: u64) -> Reattach {
        Reattach {
            end_ns: now_ns.saturating_add(within_ms.saturating_mul(1_000_000)),
            next_ns: now_ns,
            attempt: 0,
        }
    }

    /// A re-attach bounded by the keeper's horizon.
    pub fn begin(now_ns: u64) -> Reattach {
        Self::within(now_ns, COMPOSITOR_RETURN_MS)
    }

    /// Whether the next try is due.
    pub fn due(&self, now_ns: u64) -> bool {
        now_ns >= self.next_ns
    }

    /// Whole milliseconds, rounded up, until the next try is due: a poll
    /// that waits this long never wakes before it.
    pub fn wait_ms(&self, now_ns: u64) -> u64 {
        self.next_ns.saturating_sub(now_ns).div_ceil(1_000_000)
    }

    /// A try made at `now_ns` failed. False once the bound has passed: the
    /// compositor is not coming back.
    pub fn failed(&mut self, now_ns: u64) -> bool {
        if now_ns >= self.end_ns {
            return false;
        }
        let pause = (connect_retry_ms(self.attempt) as u64).saturating_mul(1_000_000);
        self.next_ns = now_ns.saturating_add(pause).min(self.end_ns);
        self.attempt = self.attempt.saturating_add(1);
        true
    }
}

/// How long a renderer's presents may go on failing before it gives up. A GPU
/// stall refuses every present until the display broker has ended it, which it
/// does within 30 s: the engine answers again, or it is dead.
pub const PRESENT_GIVE_UP_MS: u64 = 60_000;
/// And how many must have failed: two failures a minute apart are no wedge.
const PRESENT_GIVE_UP_FAILS: u32 = 240;

/// The failures of a renderer's presents since the last that was answered. A
/// failed present is a dropped frame, drawn again at the next; only a
/// compositor that lives and never presents again ends the renderer.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct PresentWatch {
    since_ns: u64,
    fails: u32,
}

impl PresentWatch {
    pub const fn new() -> PresentWatch {
        PresentWatch { since_ns: 0, fails: 0 }
    }

    /// A present was answered, or the surface is another one.
    pub fn landed(&mut self) {
        self.fails = 0;
    }

    /// A present failed at `now_ns`. True: they never succeed, give up.
    pub fn failed(&mut self, now_ns: u64) -> bool {
        if self.fails == 0 {
            self.since_ns = now_ns;
        }
        self.fails = self.fails.saturating_add(1);
        self.fails >= PRESENT_GIVE_UP_FAILS
            && now_ns.saturating_sub(self.since_ns) >= PRESENT_GIVE_UP_MS * 1_000_000
    }

    /// The failures since the last present that was answered.
    pub fn fails(&self) -> u32 {
        self.fails
    }
}

/// The tries a living compositor's refusals get at a first connect, and the
/// pause between them.
const FIRST_REFUSALS: u32 = 25;
const FIRST_REFUSAL_MS: u64 = 200;

/// The patience of a console renderer's first connect. init starts one while
/// warden keeps a compositor, which may be between two incarnations just then:
/// an absence is waited out on a re-attach's pace, up to the keeper's horizon.
/// What a living compositor refuses gets `FIRST_REFUSALS` tries.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct FirstConnect {
    absent: Reattach,
    refusals: u32,
}

impl FirstConnect {
    pub fn begin(now_ns: u64) -> FirstConnect {
        FirstConnect { absent: Reattach::begin(now_ns), refusals: 0 }
    }

    /// A try made at `now_ns` failed with `e`: the milliseconds to pause before
    /// the next one, or `None` to give up.
    pub fn failed(&mut self, now_ns: u64, e: &TapError) -> Option<u64> {
        if matches!(e, TapError::Connect | TapError::Gone) {
            return self.absent.failed(now_ns).then(|| self.absent.wait_ms(now_ns));
        }
        self.refusals += 1;
        (self.refusals < FIRST_REFUSALS).then_some(FIRST_REFUSAL_MS)
    }
}

/// A negative syscall return as a `TapError`, PRESERVING E_AGAIN as `Busy`.
///
/// Every write path that can be budgeted must go through this. Flattening
/// E_AGAIN into `Protocol` does not merely lose a detail -- it makes the
/// caller's retry arm UNREACHABLE, so a routine backpressure refusal ends the
/// operation and gets logged as a protocol error. Two `global_ctl`s shipped
/// that way and their callers' `Busy` arms were dead code; `reweave` had the
/// mapping inline and worked, which is what made the difference invisible.
fn errno_to_taperror(rc: i64) -> TapError {
    match rc {
        E_AGAIN => TapError::Busy,
        E_NOMEM => TapError::NoRoom,
        _ => TapError::Protocol,
    }
}

/// What the compositor answered to a create it was paid for.
fn create_refused(rc: i64) -> TapError {
    if rc == E_NOMEM { TapError::NoRoom } else { TapError::Create }
}

/// What the compositor answered to a resume it was paid for. It ends the offer when it
/// cannot allocate, so that is not `NoRoom`, after which the offer stands.
fn resume_refused(rc: i64) -> TapError {
    if rc == E_NOMEM { TapError::Map } else { errno_to_taperror(rc) }
}

/// Sends `line`, which has the compositor allocate a `w` by `h` weave, and pays for it: its pages
/// are set aside on this program's account, the line names the voucher, and what the compositor did
/// not take comes back with the answer. Returns the write's result, or the errno of a reservation
/// that was refused, and then nothing is sent: the compositor refuses a line that names nobody.
/// That errno is `E_NOMEM` when there is no voucher to be had for now, past a limit, for want of
/// memory, on a connection that carries as many as it can or before there are random numbers.
/// `E_AGAIN` is the compositor's alone, whose next offer a caller waits for. Public for a program
/// that speaks the ctl itself; `Surface` pays for its own.
#[cfg(feature = "guest")]
pub fn send_funded(ctl: i64, w: u32, h: u32, line: &mut alloc::string::String) -> i64 {
    send_paid(ctl, w, h, line).unwrap_or_else(|rc| rc)
}

/// `send_funded` that says whose answer it is: the compositor's, or in `Err` the errno of the
/// reservation, after which nothing was sent.
#[cfg(feature = "guest")]
fn send_paid(ctl: i64, w: u32, h: u32, line: &mut alloc::string::String) -> Result<i64, i64> {
    let mut id = 0u64;
    let rc = t_voucher_create(ACCOUNT_SELF, 0, ctl as i32, libhalcyon::fund::weave_bytes(w, h), &mut id);
    match rc {
        0 => libhalcyon::fund::push(line, id),
        E_NOSPC | E_AGAIN => return Err(E_NOMEM),
        _ => return Err(rc),
    }
    let sent = unsafe { t_write(ctl, line.as_ptr(), line.len()) };
    let _ = t_voucher_close(ACCOUNT_SELF, 0, ctl as i32, id);
    Ok(sent)
}

// The ring's ONE registered buffer: an EV_REGION-byte event landing zone per
// slot (a delivery is up to 4 tevent records), and one for the answer to the
// ring's own question.
const EV_REGION: u64 = 128;
const EV_CAP: usize = 4 * TEVENT_LEN;
/// Surfaces one EventRing carries. The bound is the compositor SESSION's,
/// not the ring's: the kernel's 9P client holds one tag per in-flight RPC,
/// and a parked event read holds its tag until an event arrives -- so N
/// surfaces pin N tags nearly always, and the synchronous RPCs the same
/// thread makes on the session (presents, ctl verbs, the pane-tree reads,
/// `destroy`, the fire-and-forget clunk of every closed fd) need tags of
/// their own. The table was 64 wide when 48 was chosen; since ARCH 21.11 it
/// grows, and ring ops hold at most a quarter of it: 64 of the 256 tags that
/// a session has whatever memory there is, more where it can grow. So 48 is
/// the ring's bound, not the kernel's. halcyond's worst case is 36.
/// (The Loom registers 64 handles; the SQ holds 128.)
pub const MAX_RING_SURFACES: usize = 48;
const RING_ENTRIES: u32 = 128;
/// Events a slot holds unread before the ring stops arming its read: the
/// back-pressure that hands a consumer which never polls a surface to the
/// compositor's own per-surface cap (which retires the surface) -- as it
/// was before the event set pulled every surface's events client-side.
const SLOT_QUEUE_CAP: usize = 256;
/// The client-side rect bound: a tpresent descriptor is 32 + 16*(k-1) bytes
/// (the server caps at 64 independently).
pub const MAX_RECTS: usize = 63;
const PRESENT_MAX: usize = TPRESENT_LEN + (MAX_RECTS - 1) * TRECT_LEN;

/// Slot count this library can track ages for (GPU-DESIGN 4.5.8b). The server
/// ships 3; the bound exists so the array below is fixed-size in no_std, and
/// `attach` refuses a larger advertisement rather than truncating.
pub const MAX_SLOTS: usize = 8;

/// `slot_seen` sentinel: this slot's content is UNDEFINED -- never presented on
/// this generation, or invalidated since. `age` reports 0 for it.
const SLOT_UNSEEN: u64 = u64::MAX;

const UD_EVENT: u64 = 2;
const UD_ASK: u64 = 3;

/// Standard pointer shapes; preferences apply only over the owning surface.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum CursorShape { Arrow, Text, Link, ResizeHorizontal, ResizeVertical }

/// One mapped surface on an `EventRing` (its session + its Loom ring).
#[cfg(feature = "guest")]
pub struct Surface {
    ring: EventRing,
    /// This surface's slot on the ring (its event queue + registered handle).
    slot: u16,
    /// The ring's session root (the ring closes it; a surface never does).
    root: i64,
    ctl: i64,
    weave_fd: i64,
    present_fd: i64,
    event_fd: i64,
    pub id: u32,
    pub w: u32,
    pub h: u32,
    /// Row stride in BYTES (w * 4).
    pub stride: u32,
    slot_stride: u64,
    nslots: u32,
    map_va: u64,
    cur_slot: u32,
    /// Presents completed on this generation; the clock `slot_seen` reads.
    presents: u64,
    /// Per slot, the `presents` value at which it was last presented, or
    /// `SLOT_UNSEEN` when its content is undefined. Drives `age`.
    slot_seen: [u64; MAX_SLOTS],
    /// The single-slot discipline (thyla_tap's, the SDL class): every present
    /// names the current slot and nothing rotates, so that one slot always
    /// holds the COMPLETE frame and a partial present is a damage hint, not
    /// a patchwork. The compositor keys its #56 accumulator latch on
    /// rotation, so such a surface stays letterboxed however small its
    /// damage; a rotating client's partial present latches the crop.
    single_slot: bool,
    /// What its pixels leave of the room the ring keeps.
    leaves: Leaves,
    storage_enabled: bool,
    storage_ready: bool,
    /// The compositor holds no pixels for the surface (a suspend it accepted,
    /// not yet resumed). Pixels may also be missing here alone, when a resize
    /// it granted could not be mapped.
    dormant: bool,
}

#[cfg(feature = "guest")]
fn read_all(fd: i64, buf: &mut [u8]) -> usize {
    let n = unsafe { t_read(fd, buf.as_mut_ptr(), buf.len()) };
    if n <= 0 {
        0
    } else {
        n as usize
    }
}

#[cfg(any(feature = "guest", test))]
fn parse_two(text: &str, key: &str) -> Option<(u32, u32)> {
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix(key) {
            let mut it = rest.split_ascii_whitespace();
            let a = it.next()?.parse().ok()?;
            let b = it.next()?.parse().ok()?;
            return Some((a, b));
        }
    }
    None
}

/// The compositor's display as its global ctl reports it: the scanout
/// geometry and the display scale in percent (HALCYON-SCALE 4).
#[derive(Clone, Copy, PartialEq, Eq, Debug)]
pub struct DisplayInfo {
    pub w: u32,
    pub h: u32,
    pub scale: u16,
}

/// One integer off the ctl line that starts with `key` (`scale 150`).
#[cfg(any(feature = "guest", test))]
fn parse_one(text: &str, key: &str) -> Option<u32> {
    for line in text.lines() {
        if let Some(rest) = line.strip_prefix(key) {
            return rest.split_ascii_whitespace().next()?.parse().ok();
        }
    }
    None
}

/// The `display` and `scale` lines of the global ctl. No `display` is no answer; no `scale` is 100, as
/// a compositor that predates the line has it.
#[cfg(any(feature = "guest", test))]
fn parse_display(text: &str) -> Option<DisplayInfo> {
    let (w, h) = parse_two(text, "display ")?;
    let scale = parse_one(text, "scale ").and_then(|v| u16::try_from(v).ok()).unwrap_or(100);
    Some(DisplayInfo { w, h, scale })
}

/// What follows `key` on its line, when the line is there to its end.
#[cfg(any(feature = "guest", test))]
fn parse_rest<'a>(text: &'a str, key: &str) -> Option<&'a str> {
    text.split_inclusive('\n').find_map(|line| line.strip_prefix(key)?.strip_suffix('\n'))
}

/// The text as far as it is whole characters: a buffer that is full may end inside one.
#[cfg(any(feature = "guest", test))]
fn characters(bytes: &[u8]) -> &str {
    let whole = core::str::from_utf8(bytes).map_or_else(|e| e.valid_up_to(), str::len);
    core::str::from_utf8(&bytes[..whole]).unwrap_or("")
}

/// What `create` mints: a hosted content surface, a Role::Chrome surface
/// bound to a pane's tag bar (H-3b), a Role::Menu surface (H-3c), the
/// Role::Status bar (H-3d), the Role::Rail top rail (HALCYON-INSTRUMENT
/// 8), or a content surface steered into a claimed empty leaf (H-4b).
#[cfg(feature = "guest")]
#[derive(Clone, Copy)]
enum Mint {
    Content,
    Chrome(u32, Leaves),
    Menu,
    Status,
    Rail,
    Claim(u128),
}

#[cfg(feature = "guest")]
impl Mint {
    /// What the pixels leave of the room that `EventRing::keep_free` keeps.
    fn leaves(self) -> Leaves {
        match self {
            Mint::Content | Mint::Claim(_) => Leaves::Most,
            Mint::Chrome(_, leaves) => leaves,
            Mint::Menu => Leaves::Quarter,
            Mint::Status | Mint::Rail => Leaves::Nothing,
        }
    }
}

/// reference/139 "Frame intent": a surface's throttle posture. Static (default)
/// is throttle-eligible; Dynamic pins the compositor clock to the ctl rate
/// while the surface is visible (a game, a video). Declared with
/// `Surface::intent`.
#[cfg(feature = "guest")]
#[derive(Clone, Copy, PartialEq)]
pub enum FrameIntent {
    Static,
    Dynamic,
}

#[cfg(feature = "guest")]
impl Surface {
    /// A private ring + session, and a fullscreen surface on it (the
    /// one-surface clients; the display geometry off the session's ctl).
    pub fn fullscreen() -> Result<Surface, TapError> {
        let ring = EventRing::connect()?;
        Self::fullscreen_on(&ring)
    }

    /// A fullscreen surface on `ring`.
    pub fn fullscreen_on(ring: &EventRing) -> Result<Surface, TapError> {
        let Some((w, h)) = ring.display_dims() else {
            return Err(ring.verdict(TapError::Protocol));
        };
        Self::open_on_bound(ring, w, h, Mint::Content)
    }

    /// A fullscreen surface on a fresh private ring, for a one-surface
    /// client re-attaching after `Gone`: retried while no live compositor
    /// has posted `/srv/tapestry`, and while one that answered dies before
    /// the surface is up, for at most `within_ms` (`COMPOSITOR_RETURN_MS`).
    /// Drop the old surface first: its mapping must go before the reaper's.
    pub fn fullscreen_within(within_ms: u64) -> Result<Surface, TapError> {
        Self::made_within(within_ms, 0, Self::fullscreen_on)
    }

    fn made_within(
        within_ms: u64,
        flags: u32,
        make: impl Fn(&EventRing) -> Result<Surface, TapError>,
    ) -> Result<Surface, TapError> {
        let start = libthyla_rs::time::monotonic_ns();
        let end = start.saturating_add(within_ms.saturating_mul(1_000_000));
        let mut pace = Reattach::within(start, within_ms);
        loop {
            let now = libthyla_rs::time::monotonic_ns();
            let made = EventRing::connect_within(end.saturating_sub(now) / 1_000_000, flags)
                .and_then(|ring| make(&ring));
            match made {
                Err(TapError::Gone) => {}
                other => return other,
            }
            let now = libthyla_rs::time::monotonic_ns();
            if !pace.failed(now) {
                return Err(TapError::Connect);
            }
            let pause = pace.wait_ms(now);
            let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(pause));
        }
    }

    /// A private ring + session, and a W x H surface on it.
    pub fn open(w: u32, h: u32) -> Result<Surface, TapError> {
        let ring = EventRing::connect()?;
        Self::open_on(&ring, w, h)
    }

    /// A W x H content surface on `ring`.
    pub fn open_on(ring: &EventRing, w: u32, h: u32) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Content)
    }

    /// H-3b-2: a Role::Chrome surface bound to pane `pane_id`, on `ring`. The
    /// compositor places it at that pane's Daylight tag-bar strip (read
    /// `pane/<id>/tagbar` for the size), never hosts it in a leaf, and fans
    /// it a CONFIGURE carrying the strip size on every relayout.
    /// Renderer-gated server-side: E_PERM for a peer spawned without
    /// T_SPAWN_PERM_CONSOLE_RENDERER. A renderer owns one tag bar per
    /// visible leaf (the H-3b round R2-F2 put them on one session; the
    /// H-3c-2 event set puts them on one ring too). It `leaves` nothing as a
    /// strip, and as much as a window where it fills an empty pane.
    pub fn chrome_on(ring: &EventRing, pane_id: u32, w: u32, h: u32, leaves: Leaves) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Chrome(pane_id, leaves))
    }

    /// What its pixels leave from the next size on: a pane that is filled or
    /// emptied keeps its chrome surface, which is another thing then.
    pub fn leave(&mut self, leaves: Leaves) {
        self.leaves = leaves;
    }

    /// The room there has to be for its pixels at `w` by `h`, with what they leave.
    pub fn needs(&self, w: u32, h: u32) -> u64 {
        self.ring.needs(self.leaves, w, h)
    }

    /// H-3c: a Role::Menu surface on `ring` -- the one ephemeral menu the
    /// compositor places (`menu place <id> <x> <y> [dialog]` -- the word
    /// makes the card a dialog, with the backdrop), grabs input for, and
    /// tears down itself (Esc / click-away / a chord / the owner's death;
    /// HALCYON.md 13.6). Invisible until placed; renderer-gated server-side.
    /// Never hosted, never focusable.
    pub fn menu_on(ring: &EventRing, w: u32, h: u32) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Menu)
    }

    /// H-3d: the Role::Status surface on `ring` -- the screen-bottom status
    /// bar the compositor carves the display for and places at the bottom
    /// strip (HALCYON.md 13.6). `w` must be the display width and `h` the
    /// one vertical unit (`statusbar` / the theme's `status_h`), else the
    /// compositor refuses (E_INVAL); one per display; renderer-gated
    /// server-side. Never hosted, never focusable; a CONFIGURE offers the
    /// new width on a display resize.
    pub fn status_on(ring: &EventRing, w: u32, h: u32) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Status)
    }

    /// HALCYON-INSTRUMENT 8: the Role::Rail surface on `ring` -- the
    /// display-top rail the Instrument carve always reserves, placed there
    /// by the compositor while it is THE registered rail. `w` must be the
    /// display width and `h` the profile's `rail_h`, else E_INVAL; refused
    /// under the legacy profile (no top rail exists there); one per
    /// display; the same gate as the status bar (the renderer, or the
    /// declared session while it hosts). Never hosted, never focusable;
    /// pointer-routed like a header (9.1) for its buttons.
    pub fn rail_on(ring: &EventRing, w: u32, h: u32) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Rail)
    }

    /// H-4b: a W x H content surface hosted into the SPECIFIC empty leaf
    /// whose one-shot placement claim `token` was minted by reading that
    /// leaf's `pane/<id>/claim` -- the layout-restore placement path
    /// (HALCYON.md 13.7): the session tool arranges the empty skeleton,
    /// mints a claim per leaf, and hands each token to the child it spawns
    /// there. The token is an opaque cookie: a claim naming no live empty
    /// leaf -- stale (the leaf was re-claimed, hosted or closed since the
    /// mint), already spent, or never minted -- FALLS BACK to the ordinary
    /// focus placement, so a child never fails to create because its
    /// placement hint went stale under it (the client cannot observe
    /// placement either way). Only a MALFORMED token (not 32 hex digits) is
    /// E_INVAL. Placement only: the token confers no authority over any
    /// other tile.
    pub fn open_claim_on(
        ring: &EventRing,
        w: u32,
        h: u32,
        token: u128,
    ) -> Result<Surface, TapError> {
        Self::open_on_bound(ring, w, h, Mint::Claim(token))
    }

    /// `open_claim_on` on a private ring + session.
    pub fn open_claim(w: u32, h: u32, token: u128) -> Result<Surface, TapError> {
        let ring = EventRing::connect()?;
        Self::open_claim_on(&ring, w, h, token)
    }

    /// Opt-in terminal surface. Handle TEV_STORAGE and check is_drawable before
    /// borrowing pixels, is_ready before forwarding text input after reveal.
    pub fn open_storage_claim_on(ring: &EventRing, w: u32, h: u32, token: u128) -> Result<Surface, TapError> {
        Self::open_on_bound_inner(ring, w, h, Mint::Claim(token), true)
    }
    /// `open_storage_claim_on` where the compositor puts any new window.
    pub fn open_storage_on(ring: &EventRing, w: u32, h: u32) -> Result<Surface, TapError> {
        Self::open_on_bound_inner(ring, w, h, Mint::Content, true)
    }
    fn open_on_bound(ring: &EventRing, w: u32, h: u32, mint: Mint) -> Result<Surface, TapError> {
        Self::open_on_bound_inner(ring, w, h, mint, false)
    }
    fn open_on_bound_inner(ring: &EventRing, w: u32, h: u32, mint: Mint, storage_enabled: bool) -> Result<Surface, TapError> {
        Self::open_once(ring, w, h, mint, storage_enabled).map_err(|e| ring.verdict(e))
    }
    fn open_once(ring: &EventRing, w: u32, h: u32, mint: Mint, storage_enabled: bool) -> Result<Surface, TapError> {
        // H-4b-3: a restored child's FIRST content surface consumes the
        // placement claim the restore tool seeded in its /env (13.7's opaque
        // cookie -- plain `open` lands it in the tool's target leaf without
        // the child knowing). One-shot; an explicit open_claim or a
        // chrome/menu/status mint is untouched. A normally-launched program
        // has no such var and this is a no-op.
        let mint = match mint {
            Mint::Content => match take_env_claim() {
                Some(tok) => Mint::Claim(tok),
                None => Mint::Content,
            },
            other => other,
        };
        let root = ring.root();
        let fail = |fds: &[i64], e: TapError| {
            for &fd in fds {
                if fd >= 0 {
                    unsafe { t_close(fd) };
                }
            }
            Err(e)
        };
        // After `create` succeeded the surface exists server-side, and only
        // `destroy` (or the session's death) retires it: a failure past that
        // point says so before closing, or the slot leaks until the session
        // ends.
        let fail_created = |ctl: i64, fds: &[i64], e: TapError| {
            unsafe { t_write(ctl, b"destroy".as_ptr(), 7) };
            fail(fds, e)
        };

        // Mint: opening surface/new rebinds the fid onto the new surface's
        // ctl (the netd clone idiom); its read yields the id.
        let ctl = unsafe { t_open(root, b"surface/new".as_ptr(), 11, T_ORDWR) };
        if ctl < 0 {
            return Err(TapError::Create);
        }
        let mut idbuf = [0u8; 16];
        let n = read_all(ctl, &mut idbuf);
        let id: u32 = match core::str::from_utf8(&idbuf[..n])
            .ok()
            .and_then(|s| s.trim().parse().ok())
        {
            Some(id) => id,
            None => return fail(&[ctl], TapError::Protocol),
        };

        // create W H [role=chrome bind=<pane-id> | role=menu | role=status | role=rail | claim=<tok>], and by hand: [nofocus]
        let mut cmd = alloc::string::String::new();
        let _ = core::fmt::write(&mut cmd, format_args!("create {} {}", w, h));
        match mint {
            Mint::Content => {}
            Mint::Chrome(pid, _) => {
                let _ = core::fmt::write(&mut cmd, format_args!(" role=chrome bind={}", pid));
            }
            Mint::Menu => cmd.push_str(" role=menu"),
            Mint::Status => cmd.push_str(" role=status"),
            Mint::Rail => cmd.push_str(" role=rail"),
            // The 32-hex form `pane/<id>/claim` minted (the server refuses
            // any other width).
            Mint::Claim(tok) => {
                let _ = core::fmt::write(&mut cmd, format_args!(" claim={:032x}", tok));
            }
        }
        let leaves = mint.leaves();
        let rc = ring.pay(ctl, leaves, w, h, &mut cmd).unwrap_or_else(|rc| rc);
        if rc < 0 {
            // The mint already took a server-side slot (the per-conn cap
            // counts a Minted surface): say `destroy`, or a refused create
            // pins the slot for the session's life (the H-3c-2 round F2).
            return fail_created(ctl, &[ctl], create_refused(rc));
        }

        if storage_enabled {
            let rc = unsafe { t_write(ctl, b"storage 1".as_ptr(), 9) };
            if rc < 0 { return fail_created(ctl, &[ctl], errno_to_taperror(rc)); }
        }
        // The weave: geometry read + the zero-copy map (Tweft under the
        // kernel's SYS_WEFT_MAP).
        let mut path = alloc::string::String::new();
        let _ = core::fmt::write(&mut path, format_args!("surface/{}/weave", id));
        let weave_fd = unsafe { t_open(root, path.as_ptr(), path.len(), T_OREAD) };
        if weave_fd < 0 {
            return fail_created(ctl, &[ctl], TapError::Map);
        }
        let mut gbuf = [0u8; 128];
        let n = read_all(weave_fd, &mut gbuf);
        let parsed = core::str::from_utf8(&gbuf[..n]).ok().and_then(|t| {
            let mut it = t.split_ascii_whitespace();
            let gw: u32 = it.next()?.parse().ok()?;
            let gh: u32 = it.next()?.parse().ok()?;
            let stride: u32 = it.next()?.parse().ok()?;
            let slot_stride: u64 = it.next()?.parse().ok()?;
            let nslots: u32 = it.next()?.parse().ok()?;
            Some((gw, gh, stride, slot_stride, nslots))
        });
        let (gw, gh, stride, slot_stride, nslots) = match parsed {
            Some(v) => v,
            None => return fail_created(ctl, &[ctl, weave_fd], TapError::Protocol),
        };
        // `nslots` bounds the age bookkeeping, so it is validated against the
        // array that holds it -- a server advertising more slots than we can
        // track would silently lose invalidations, which is the one failure
        // mode `age` exists to prevent.
        if gw != w || gh != h || stride != w * 4 || nslots == 0 || nslots as usize > MAX_SLOTS {
            return fail_created(ctl, &[ctl, weave_fd], TapError::Protocol);
        }
        let map_va = unsafe { t_weft_map(weave_fd as u64, 0) };
        if map_va <= 0 {
            return fail_created(ctl, &[ctl, weave_fd], TapError::Map);
        }

        let mut ppath = alloc::string::String::new();
        let _ = core::fmt::write(&mut ppath, format_args!("surface/{}/present", id));
        let present_fd = unsafe { t_open(root, ppath.as_ptr(), ppath.len(), T_OWRITE) };
        let mut epath = alloc::string::String::new();
        let _ = core::fmt::write(&mut epath, format_args!("surface/{}/event", id));
        let event_fd = unsafe { t_open(root, epath.as_ptr(), epath.len(), T_OREAD) };
        if present_fd < 0 || event_fd < 0 {
            return fail_created(
                ctl,
                &[ctl, weave_fd, present_fd, event_fd],
                TapError::Protocol,
            );
        }

        // Join the ring: a slot (the event queue) + the event fid on its
        // registered-handle table.
        let slot = match ring.core.borrow_mut().join(event_fd as i32) {
            Ok(s) => s,
            Err(e) => return fail_created(ctl, &[ctl, weave_fd, present_fd, event_fd], e),
        };

        Ok(Surface {
            ring: ring.clone(),
            slot,
            root,
            ctl,
            weave_fd,
            present_fd,
            event_fd,
            id,
            w,
            h,
            stride,
            slot_stride,
            nslots,
            map_va: map_va as u64,
            cur_slot: 0,
            presents: 0,
            slot_seen: [SLOT_UNSEEN; MAX_SLOTS],
            single_slot: false,
            leaves,
            storage_enabled,
            storage_ready: !storage_enabled,
            dormant: false,
        })
    }

    /// Pin every present to the current slot (on) or resume rotating (off).
    /// On: the slot is the client's one framebuffer -- draw, present any
    /// damage, repeat; `age` reads 1 after the first present. Off: the
    /// rotating discipline (`age` per slot). Under the compositor's #56 rule
    /// a pinned surface never latches the accumulator crop; a rotating one
    /// does at its second slot's first partial present.
    pub fn set_single_slot(&mut self, on: bool) {
        self.single_slot = on;
    }

    /// Handle a CONFIGURE event (section 18.3). A same-size CONFIGURE is
    /// the compositor's full-REDRAW request; a size-changing one is the
    /// resize offer, which this acks and reweaves onto. Returns whether
    /// the surface geometry CHANGED (true: the old pixel view is gone --
    /// re-derive layout, then repaint). On ANY Ok return from a CONFIGURE
    /// the caller must fully repaint + present. `Err(Busy)` means the
    /// offer went stale mid-ack -- keep draining events; a newer
    /// CONFIGURE carries the current offer. `Err(NoRoom)`: the surface keeps its size
    /// and pixels, and wants the full repaint too: it was a CONFIGURE all the same.
    pub fn handle_configure(&mut self, ev: &Event) -> Result<bool, TapError> {
        if ev.kind != TEV_CONFIGURE {
            return Ok(false);
        }
        let cw = ev.value >> 16;
        let ch = ev.value & 0xffff;
        if self.storage_enabled && !self.dormant && !self.is_drawable() {
            // The last resize was granted and could not be mapped. The compositor grants no
            // other until that generation has been presented, and offers the newer size
            // again then: so once more for the one that stands, whatever size this names.
            let r = self.install_weave(Some((self.w, self.h)));
            return r.map(|()| true).map_err(|e| self.ring.verdict(e));
        }
        if cw == self.w && ch == self.h {
            // The redraw request. Geometry is unchanged, but the compositor
            // may have skipped transfers while we were hidden, so EVERY slot's
            // host-side content is now suspect (GPU-DESIGN 4.5.8b).
            self.invalidate_slots();
            return Ok(false);
        }
        let r = self.reweave(cw, ch, ev.code);
        if matches!(r, Err(TapError::NoRoom)) {
            // Declined, so nothing else marks what the compositor may have skipped
            // (GPU-DESIGN 4.5.8b).
            self.invalidate_slots();
        }
        r.map(|()| true)
    }

    /// Ack a resize offer and swap onto the new weave generation:
    /// write `resize W H <serial>` (the Rwrite is the server's generation
    /// fence), open a FRESH weave fid (the old fid's kernel-side map
    /// binding is pinned to the old generation -- fresh state needs a
    /// fresh fid), re-read the geometry, map the new weave, then clunk
    /// the old fid (the kernel unmaps the old client mapping -- the
    /// spec's ClunkMap; map-new-before-clunk-old keeps the client mapped
    /// throughout). `cur_slot` restarts at 0 -- every slot of the new
    /// generation is untouched.
    ///
    /// A failure AFTER a successful ack (map/open trouble) leaves the
    /// server on the new generation and this surface with no pixels.
    /// Callers treat an error as fatal for the surface unless it is
    /// `Busy` or `NoRoom`, except on a storage surface, which stands: it keeps its old
    /// pixels when the compositor refused, and has none when the new ones could not
    /// be mapped, until the next CONFIGURE or the next hide and reveal.
    pub fn reweave(&mut self, w: u32, h: u32, serial: u16) -> Result<(), TapError> {
        let r = self.reweave_once(w, h, serial);
        r.map_err(|e| self.ring.verdict(e))
    }

    fn reweave_once(&mut self, w: u32, h: u32, serial: u16) -> Result<(), TapError> {
        let mut cmd = alloc::string::String::new();
        let _ = core::fmt::write(&mut cmd, format_args!("resize {} {} {}", w, h, serial));
        // Only a new size has pixels allocated, and a hidden surface has none.
        let rc = if self.dormant || (w, h) == (self.w, self.h) {
            unsafe { t_write(self.ctl, cmd.as_ptr(), cmd.len()) }
        } else {
            self.ring.pay(self.ctl, self.leaves, w, h, &mut cmd).unwrap_or_else(|rc| rc)
        };
        if rc < 0 {
            return Err(errno_to_taperror(rc));
        }

        if self.dormant {
            self.w=w; self.h=h; self.stride=w*4;
            return Ok(()); // dormant geometry acknowledgement, no pixel map
        }
        match self.install_weave(Some((w,h))) {
            // The new pixels did not fit beside the old, which are no use to
            // the new generation: give those back and ask once more.
            Err(TapError::Map) => {
                self.unmap();
                self.w=w; self.h=h; self.stride=w*4;
                self.install_weave(Some((w,h)))
            }
            r => r,
        }
    }

    /// Close the pixel fids; their clunk gives the mapping back. The present fid is one of
    /// them on a storage surface alone, where each generation has its own.
    fn unmap(&mut self) {
        self.map_va=0; self.storage_ready=false; self.invalidate_slots();
        let weave = core::mem::replace(&mut self.weave_fd, -1);
        let present = if self.storage_enabled { core::mem::replace(&mut self.present_fd, -1) } else { -1 };
        for old in [weave, present] {
            if old >= 0 { unsafe { t_close(old) }; }
        }
    }

    fn install_weave(&mut self, expected: Option<(u32,u32)>) -> Result<(), TapError> {
        let mut path = alloc::string::String::new();
        let _ = core::fmt::write(&mut path, format_args!("surface/{}/weave", self.id));
        let new_fd = unsafe { t_open(self.root, path.as_ptr(), path.len(), T_OREAD) };
        if new_fd < 0 {
            return Err(TapError::Map);
        }
        let mut gbuf = [0u8; 128];
        let n = read_all(new_fd, &mut gbuf);
        let parsed = core::str::from_utf8(&gbuf[..n]).ok().and_then(|t| {
            let mut it = t.split_ascii_whitespace();
            let gw: u32 = it.next()?.parse().ok()?;
            let gh: u32 = it.next()?.parse().ok()?;
            let stride: u32 = it.next()?.parse().ok()?;
            let slot_stride: u64 = it.next()?.parse().ok()?;
            let nslots: u32 = it.next()?.parse().ok()?;
            Some((gw, gh, stride, slot_stride, nslots))
        });
        let (gw, gh, stride, slot_stride, nslots) = match parsed {
            Some(p) => p,
            None => {
                unsafe { t_close(new_fd) };
                return Err(TapError::Protocol);
            }
        };
        if expected.is_some_and(|v| v != (gw, gh)) || gw == 0 || gh == 0
            || gw.checked_mul(4) != Some(stride) || nslots != self.nslots
            || (stride as u64).checked_mul(gh as u64).is_none_or(|bytes| bytes > slot_stride) {
            unsafe { t_close(new_fd) };
            return Err(TapError::Protocol);
        }
        let map_va = unsafe { t_weft_map(new_fd as u64, 0) };
        if map_va <= 0 {
            unsafe { t_close(new_fd) };
            return Err(TapError::Map);
        }

        let (w, h) = (gw, gh);
        let present = if self.storage_enabled {
            let path = alloc::format!("surface/{}/present", self.id);
            let fd = unsafe { t_open(self.root, path.as_ptr(), path.len(), T_OWRITE) };
            if fd < 0 { unsafe { t_close(new_fd) }; return Err(TapError::Map); }
            fd
        } else { self.present_fd };
        if self.storage_enabled && self.present_fd >= 0 { unsafe { t_close(self.present_fd) }; }
        self.present_fd = present;
        self.storage_ready = !self.storage_enabled;
        // The swap: the old fid's clunk drops the old generation's client
        // mapping (its VA is dead after this line).
        if self.weave_fd >= 0 { unsafe { t_close(self.weave_fd) }; }
        self.weave_fd = new_fd;
        self.map_va = map_va as u64;
        self.w = w;
        self.h = h;
        self.stride = stride;
        self.slot_stride = slot_stride;
        self.cur_slot = 0;
        // A fresh generation: every slot is zeroed server-side, so no slot
        // carries usable content.
        self.invalidate_slots();
        Ok(())
    }

    pub fn is_drawable(&self) -> bool { self.map_va != 0 }
    /// The bytes of memory its pixels take, on the account of who made it.
    pub fn pixel_bytes(&self) -> u64 {
        if self.is_drawable() { funded_bytes(self.w, self.h) } else { 0 }
    }
    /// False until the first completed full repaint after reveal.
    pub fn is_ready(&self) -> bool { self.is_drawable() && self.storage_ready }
    fn storage_command(&mut self, verb: &str, token: u64) -> Result<(), TapError> {
        let cmd = alloc::format!("storage {} {}", verb, token);
        let rc = unsafe { t_write(self.ctl, cmd.as_ptr(), cmd.len()) };
        if rc < 0 { Err(errno_to_taperror(rc)) } else { Ok(()) }
    }
    /// Handle on the rendering owner, between completed presents. Busy means
    /// an obsolete offer. Other failures preserve the semantic surface and
    /// require a visible refusal notice. True means reveal needs a full paint.
    pub fn handle_storage(&mut self, ev: &Event) -> Result<bool, TapError> {
        let r = self.handle_storage_once(ev);
        r.map_err(|e| self.ring.verdict(e))
    }

    fn handle_storage_once(&mut self, ev: &Event) -> Result<bool, TapError> {
        if ev.kind != TEV_STORAGE || !self.storage_enabled { return Ok(false); }
        let token = (ev.rune as u64) << 32 | ev.value as u64;
        if token == 0 || ev.mods != 0 || ev.flags != 0 { return Err(TapError::Protocol); }
        match ev.code {
            STORAGE_SUSPEND => {
                // A visibility reversal can refuse: retain the old mapping
                // until Rwrite so that refusal leaves a usable resident image.
                self.storage_command("suspend", token)?;
                self.dormant=true;
                self.unmap();
                Ok(false)
            }
            STORAGE_RESUME => {
                // Paid for at the size last acknowledged. If the pane has another by now the
                // answer is Busy, and the next offer comes behind the new size.
                let mut cmd = alloc::format!("storage resume {}", token);
                match self.ring.pay(self.ctl, self.leaves, self.w, self.h, &mut cmd) {
                    Err(rc) => return Err(errno_to_taperror(rc)),
                    Ok(rc) if rc < 0 => return Err(resume_refused(rc)),
                    Ok(_) => {}
                }
                if let Err(e) = self.install_weave(None) {
                    // Failed setup holds no new fid. Retire only the exact
                    // unpresented generation; never destroy this terminal.
                    let _ = self.storage_command("abort", token);
                    return Err(e);
                }
                self.dormant=false;
                Ok(true)
            }
            _ => Err(TapError::Protocol),
        }
    }

    /// BUFFER AGE of the slot `pixels` is about to hand out (GPU-DESIGN
    /// 4.5.8b; the `EGL_EXT_buffer_age` contract). **0 means the slot's
    /// content is UNDEFINED -- repaint the whole surface.** `n >= 1` means it
    /// holds the frame presented `n` presents ago, so a client that repaints
    /// only damage must repaint the UNION of every damage rect since then.
    ///
    /// Why a client must consult this at all: slots rotate and nothing copies
    /// content between them, so a slot's non-repainted pixels are whatever
    /// this client last wrote there -- `nslots` presents back. That was
    /// invisible while one host resource per generation quietly accumulated
    /// the frames; per-slot resources (C-2d) remove that accumulator.
    ///
    /// Derived here rather than reported by the compositor because this
    /// library owns the rotation. That is sound only while every server-side
    /// invalidation reaches us as a redraw or a reweave -- the C-2d invariant
    /// in GPU-DESIGN 4.5.8b, which is the compositor's side of this contract.
    pub fn age(&self) -> u32 {
        let seen = self.slot_seen[self.cur_slot as usize];
        if seen == SLOT_UNSEEN {
            return 0;
        }
        // Saturates rather than wrapping: `presents` only ever advances past
        // a recorded `seen`, so this is a total function on real state, and a
        // corrupted one degrades to "repaint more", never to "repaint less".
        (self.presents - seen).min(u32::MAX as u64) as u32
    }

    /// Mark every slot's content undefined, so the next `nslots` presents each
    /// see `age` 0 and repaint fully (GPU-DESIGN 4.5.8b).
    ///
    /// `handle_configure` and `reweave` call this for you. It is PUBLIC for the
    /// case they cannot cover: a client that handles a `CONFIGURE` itself
    /// without routing it through `handle_configure` -- declining a degenerate
    /// resize offer, say -- takes an invalidation that no library call sees.
    /// Leaving that to be remembered is what put the invalidation out of reach
    /// in aurora's sub-floor arm.
    ///
    /// One full repaint is NOT a substitute: it fixes the slot it lands in and
    /// leaves the other `nslots - 1` stale.
    pub fn invalidate(&mut self) {
        self.invalidate_slots();
    }

    /// Mark every slot's content undefined: the next `nslots` presents each
    /// see `age` 0 and repaint fully. The compositor's redraw request and a
    /// reweave both land here -- a redraw invalidates EVERY slot, not just
    /// the one about to be drawn, so one full repaint is NOT enough.
    fn invalidate_slots(&mut self) {
        self.slot_seen = [SLOT_UNSEEN; MAX_SLOTS];
        self.presents = 0;
    }

    /// The CURRENT draw slot's pixels (u32 BGRA little-endian: 0xAARRGGBB).
    pub fn pixels(&mut self) -> &mut [u32] {
        assert!(self.is_drawable(), "pixels requested on a dormant surface");
        let base = self.map_va + (self.cur_slot as u64) * self.slot_stride;
        let count = (self.w as usize) * (self.h as usize);
        // SAFETY: the mapped weave covers nslots * slot_stride bytes and
        // slot_stride >= w*h*4. The mapping is RW while the weave fid is open
        // and the compositor lives; the kernel takes it back
        // `WEFT_REAP_GRACE_NS` (2 s) after the compositor's death, so a client
        // drops its surfaces on `Gone`, and asks `EventRing::gone` before it
        // paints after a wait of its own.
        unsafe { core::slice::from_raw_parts_mut(base as *mut u32, count) }
    }

    /// Present the current slot (None = full surface), wait for its CQE (the
    /// recycle gate), rotate to the next slot. Event CQEs reaped while
    /// waiting are queued for `poll_event`.
    pub fn present(&mut self, rect: Option<Rect>) -> Result<(), TapError> {
        match rect {
            None => self.submit_present(0, &[]),
            Some(r) => self.submit_present(0, &[r]),
        }
    }

    /// Present a MULTI-rect damage list (G-6c): rect0 rides the header,
    /// the rest inline after it. An empty list = full-surface damage.
    pub fn present_rects(&mut self, rects: &[Rect]) -> Result<(), TapError> {
        self.submit_present(0, rects)
    }

    /// Present with TPRESENT_HOLD (section 18.6; test-mode builds only):
    /// the pixel work lands but the scanout push waits for `release` --
    /// the golden-image capture primitive.
    pub fn present_hold(&mut self, rect: Option<Rect>) -> Result<(), TapError> {
        match rect {
            None => self.submit_present(TPRESENT_HOLD, &[]),
            Some(r) => self.submit_present(TPRESENT_HOLD, &[r]),
        }
    }

    /// Flush this surface's held presents (F13): `release <id>` on the
    /// session's global ctl (ownership-gated server-side).
    pub fn release(&mut self) -> Result<(), TapError> {
        let r = self.release_once();
        r.map_err(|e| self.ring.verdict(e))
    }

    fn release_once(&mut self) -> Result<(), TapError> {
        let ctl = unsafe { t_open(self.root, b"ctl".as_ptr(), 3, T_OWRITE) };
        if ctl < 0 {
            return Err(TapError::Protocol);
        }
        let mut cmd = alloc::string::String::new();
        let _ = core::fmt::write(&mut cmd, format_args!("release {}", self.id));
        let rc = unsafe { t_write(ctl, cmd.as_ptr(), cmd.len()) };
        unsafe { t_close(ctl) };
        if rc < 0 {
            return Err(TapError::Protocol);
        }
        Ok(())
    }

    /// Warp-4: write one verb on THIS surface's own ctl -- the fid the
    /// surface/new mint rebound, so it rides the owning conn by
    /// construction (F2: no other conn can even resolve this surface).
    /// The glsrc adoption half is the first consumer; present/release
    /// keep their dedicated paths.
    pub fn surface_ctl(&self, cmd: &str) -> Result<(), TapError> {
        let rc = unsafe { t_write(self.ctl, cmd.as_ptr(), cmd.len()) };
        if rc < 0 {
            return Err(self.ring.verdict(TapError::Protocol));
        }
        Ok(())
    }

    /// Choose a standard pointer shape for this surface. Images and pointer
    /// position are compositor-owned; this does not capture or warp input.
    pub fn set_cursor(&self, shape: CursorShape) -> Result<(), TapError> {
        self.surface_ctl(match shape {
            CursorShape::Arrow => "cursor arrow",
            CursorShape::Text => "cursor text",
            CursorShape::Link => "cursor link",
            CursorShape::ResizeHorizontal => "cursor resize-h",
            CursorShape::ResizeVertical => "cursor resize-v",
        })
    }

    /// reference/139 "Frame intent": declare this surface's throttle posture.
    /// Runtime-settable (a toggle) -- a video player is Dynamic while playing,
    /// Static when paused. Server-side default is Static until set.
    pub fn intent(&self, intent: FrameIntent) -> Result<(), TapError> {
        self.surface_ctl(match intent {
            FrameIntent::Static => "intent static",
            FrameIntent::Dynamic => "intent dynamic",
        })
    }

    /// TAPESTRY 18.4: arm (`true`) or disarm FRAME delivery to this surface.
    /// A surface starts disarmed and gets no clock until a pacing client
    /// arms it; a re-created surface must arm again.
    pub fn frame(&self, on: bool) -> Result<(), TapError> {
        self.surface_ctl(if on { "frame on" } else { "frame off" })
    }

    /// The display's scale in percent (`EventRing::display_scale`).
    pub fn display_scale(&self) -> Option<u16> {
        self.ring.display_scale()
    }

    /// cfg-3: write one global-ctl command on THIS connection. The
    /// apply-authority gate checks the CONN's kernel-stamped peer, so an
    /// authority verb (`mode ...`) must ride the caller's own conn --
    /// never a /dev/tapestry mount, whose peer is the mounter.
    /// Opens ctl per write (authority writes are rare).
    pub fn global_ctl(&self, cmd: &str) -> Result<(), TapError> {
        self.global_ctl_once(cmd).map_err(|e| self.ring.verdict(e))
    }

    fn global_ctl_once(&self, cmd: &str) -> Result<(), TapError> {
        let ctl = unsafe { t_open(self.root, b"ctl".as_ptr(), 3, T_OWRITE) };
        if ctl < 0 {
            return Err(TapError::Protocol);
        }
        let rc = unsafe { t_write(ctl, cmd.as_ptr(), cmd.len()) };
        unsafe { t_close(ctl) };
        if rc < 0 {
            return Err(errno_to_taperror(rc));
        }
        Ok(())
    }

    /// One ordered compositor decision; callers must keep this off clipboard UI paths.
    pub fn interaction_control(
        &self,
        request: libhalcyon::interaction_control::Request,
    ) -> Result<libhalcyon::interaction_control::Reply, TapError> {
        self.interaction_control_once(request).map_err(|e| self.ring.verdict(e))
    }

    fn interaction_control_once(
        &self,
        request: libhalcyon::interaction_control::Request,
    ) -> Result<libhalcyon::interaction_control::Reply, TapError> {
        use libhalcyon::interaction_control::{Reply, Request, REPLY_BYTES};
        let bytes = request.encode();
        if Request::decode(&bytes) != Some(request) {
            return Err(TapError::Protocol);
        }
        let fd = unsafe { t_open(self.root, b"ctl".as_ptr(), 3, libthyla_rs::T_ORDWR) };
        if fd < 0 { return Err(errno_to_taperror(fd)); }
        let owned = OwnedFd(fd);
        let n = unsafe { t_write(owned.0, bytes.as_ptr(), bytes.len()) };
        if n < 0 { return Err(errno_to_taperror(n)); }
        if n as usize != bytes.len() { return Err(TapError::Protocol); }
        // The write advances the seekable fid by REQUEST_BYTES. Read its
        // immutable receipt from zero, preserving partial-read/error semantics.
        let mut reply = [0; REPLY_BYTES];
        let mut at = 0;
        while at < reply.len() {
            let n = unsafe {
                libthyla_rs::t_pread(owned.0, reply[at..].as_mut_ptr(), reply.len()-at, at as i64)
            };
            if n < 0 { return Err(errno_to_taperror(n)); }
            if n == 0 || n as usize > reply.len()-at { return Err(TapError::Protocol); }
            at += n as usize;
        }
        Reply::decode(&reply, request).ok_or(TapError::Protocol)
    }

    fn submit_present(&mut self, flags: u32, rects: &[Rect]) -> Result<(), TapError> {
        let r = self.present_once(flags, rects);
        r.map_err(|e| self.ring.verdict(e))
    }

    fn present_once(&mut self, flags: u32, rects: &[Rect]) -> Result<(), TapError> {
        if !self.is_drawable() { return Err(TapError::Present); }
        if rects.len() > MAX_RECTS {
            return Err(TapError::Present);
        }
        let len = if rects.len() <= 1 {
            TPRESENT_LEN
        } else {
            TPRESENT_LEN + (rects.len() - 1) * TRECT_LEN
        };
        let mut d = [0u8; PRESENT_MAX];
        d[0..4].copy_from_slice(&TPRESENT_V1.to_le_bytes());
        d[4..8].copy_from_slice(&self.cur_slot.to_le_bytes());
        d[8..12].copy_from_slice(&flags.to_le_bytes());
        d[12..16].copy_from_slice(&(rects.len() as u32).to_le_bytes());
        let r0 = rects.first().copied().unwrap_or(Rect {
            x: 0,
            y: 0,
            w: 0,
            h: 0,
        });
        d[16..20].copy_from_slice(&r0.x.to_le_bytes());
        d[20..24].copy_from_slice(&r0.y.to_le_bytes());
        d[24..28].copy_from_slice(&r0.w.to_le_bytes());
        d[28..32].copy_from_slice(&r0.h.to_le_bytes());
        for (i, r) in rects.iter().enumerate().skip(1) {
            let o = TPRESENT_LEN + (i - 1) * TRECT_LEN;
            d[o..o + 4].copy_from_slice(&r.x.to_le_bytes());
            d[o + 4..o + 8].copy_from_slice(&r.y.to_le_bytes());
            d[o + 8..o + 12].copy_from_slice(&r.w.to_le_bytes());
            d[o + 12..o + 16].copy_from_slice(&r.h.to_le_bytes());
        }
        // A synchronous write: the compositor composes inside the write's
        // dispatch, so the Rwrite IS the recycle gate. It rides the ring's
        // session, and this thread is that session's reader for the call --
        // any event reply in flight is demuxed to its CQE meanwhile, for the
        // next poll to reap. (The Loom WRITE it replaces bought nothing here:
        // a present waits for its own completion either way, and a
        // registered handle per present fid halved the ring's surface count.)
        let rc = unsafe { t_write(self.present_fd, d.as_ptr(), len) };
        if rc < 0 {
            // No rotation on failure, so no slot changed hands and the age
            // bookkeeping must not advance either.
            return Err(TapError::Present);
        }
        self.storage_ready = true;
        self.slot_seen[self.cur_slot as usize] = self.presents;
        self.presents += 1;
        if !self.single_slot {
            self.cur_slot = (self.cur_slot + 1) % self.nslots;
        }
        Ok(())
    }

    /// Non-blocking event poll: reap what the ring has completed, re-arm.
    /// Once the backlog is drained, `Err(Closed)` if the compositor retired
    /// this surface, and `Err(Gone)` if the compositor is gone. An offer to
    /// give a storage surface's pixels back comes ahead of its other events:
    /// a surface off screen takes a new size without mapping it.
    pub fn poll_event(&mut self) -> Result<Option<Event>, TapError> {
        self.ring.poll()?;
        let mut core = self.ring.core.borrow_mut();
        if let Some(ev) = ring::take_suspend(&mut core.slots, self.slot) {
            return Ok(Some(ev));
        }
        core.take_event(self.slot)
    }

    /// The next offer to give this surface's pixels back, if one has come; its
    /// other events stay queued. `Err(Gone)` if the compositor is gone.
    pub fn poll_suspend(&mut self) -> Result<Option<Event>, TapError> {
        self.ring.poll()?;
        let mut core = self.ring.core.borrow_mut();
        if core.gone {
            return Err(TapError::Gone);
        }
        Ok(ring::take_suspend(&mut core.slots, self.slot))
    }

    /// Block until an event for THIS surface is available, then return it
    /// (other surfaces' events reaped meanwhile wait in their own queues;
    /// a multi-surface client waits on the ring instead -- `EventRing::wait`
    /// -- and polls each surface). An empty completion (a retired surface's
    /// EOF) yields `Err(Closed)`; the compositor's death, `Err(Gone)`.
    pub fn wait_event(&mut self) -> Result<Event, TapError> {
        loop {
            if let Some(ev) = self.ring.core.borrow_mut().take_event(self.slot)? {
                return Ok(ev);
            }
            self.ring.wait()?;
        }
    }

    /// The next event, or `None` when `ms` pass without one. For a surface on
    /// an `EventRing::connect_sqpoll` ring: on another nothing fetches events
    /// while this waits.
    pub fn wait_event_for(&mut self, ms: u32) -> Result<Option<Event>, TapError> {
        if let Some(e) = self.poll_event()? {
            return Ok(Some(e));
        }
        let mut p = TPollFd { fd: self.ring.poll_fd(), events: T_POLLIN, revents: 0 };
        // SAFETY: one record of this frame's own.
        if unsafe { t_poll(&mut p, 1, ms.min(i32::MAX as u32) as i32) } < 0 {
            return Err(self.ring.verdict(TapError::Protocol));
        }
        self.poll_event()
    }
}

#[cfg(feature = "guest")]
impl Drop for Surface {
    fn drop(&mut self) {
        // The weave fid's clunk drops the client mapping (the kernel
        // ClunkMap). The SURFACE retires server-side only on ctl `destroy`,
        // its conn's teardown, or a wedge -- a clunk is bookkeeping -- and
        // the ring's session outlives any one surface on it, so every
        // surface says `destroy` itself (the H-3b close's shared chrome
        // leaked one server-side surface per dropped tag bar without it).
        // Harmless on a surface the compositor already retired (a menu it
        // dismissed): the stale fid answers an error nobody reads. FIRST,
        // so the event read still in flight EOFs promptly and frees the
        // ring slot; then leave the ring (the registered table drops this
        // fid; the in-flight read keeps its own pin); then the fds.
        if self.ctl >= 0 {
            unsafe { t_write(self.ctl, b"destroy".as_ptr(), 7) };
        }
        self.ring.core.borrow_mut().leave(self.slot);
        for fd in [self.event_fd, self.present_fd, self.weave_fd, self.ctl] {
            if fd >= 0 {
                unsafe { t_close(fd) };
            }
        }
    }
}

/// cfg-3: read the display geometry off a throwaway connection (the
/// startup push's verify-readback; the same "display W H" line
/// Surface::fullscreen parses).
#[cfg(feature = "guest")]
pub fn display_dims() -> Option<(u32, u32)> {
    let root = unsafe {
        t_open(
            T_WALK_OPEN_FROM_ROOT,
            b"/srv/tapestry".as_ptr(),
            13,
            T_OREAD,
        )
    };
    if root < 0 {
        return None;
    }
    let gctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OREAD) };
    if gctl < 0 {
        unsafe { t_close(root) };
        return None;
    }
    let mut buf = [0u8; 256];
    let n = read_all(gctl, &mut buf);
    unsafe { t_close(gctl) };
    unsafe { t_close(root) };
    let text = core::str::from_utf8(&buf[..n]).ok()?;
    parse_two(text, "display ")
}

/// cfg-3: one-shot global-ctl write on a THROWAWAY connection -- the
/// aurora startup mode push runs BEFORE any Surface exists (so the
/// console surface is born at the pushed geometry), and the gate's
/// peer identity is per-conn, so the throwaway conn still carries the
/// CALLER's identity. Connect + write + close; fail-soft to the caller. `Gone`:
/// the compositor died under the call, so nobody refused the verb.
#[cfg(feature = "guest")]
pub fn global_ctl_once(cmd: &str) -> Result<(), TapError> {
    let root = unsafe {
        t_open(
            T_WALK_OPEN_FROM_ROOT,
            b"/srv/tapestry".as_ptr(),
            13,
            T_OREAD,
        )
    };
    if root < 0 {
        return Err(TapError::Connect);
    }
    let ctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OWRITE) };
    let rc = if ctl < 0 { ctl } else { unsafe { t_write(ctl, cmd.as_ptr(), cmd.len()) } };
    // A dead session fails every call alike, so the failed one does not say who
    // answered it: a read of the same tree does.
    let gone = rc < 0 && {
        let probe = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OREAD) };
        if probe >= 0 {
            unsafe { t_close(probe) };
        }
        probe < 0
    };
    if ctl >= 0 {
        unsafe { t_close(ctl) };
    }
    unsafe { t_close(root) };
    if gone {
        return Err(TapError::Gone);
    }
    if ctl < 0 {
        return Err(TapError::Protocol);
    }
    if rc < 0 {
        // Through the helper like every other ctl write, even though no verb
        // this function carries today can return E_AGAIN: the rule is "every
        // write path that can be budgeted goes through here", and a rule kept
        // by the current caller's choice of verb is not kept at all. Leaving
        // it flattened would put F3's defect back the day a pre-Surface
        // one-shot carries `theme` or `scale`.
        return Err(errno_to_taperror(rc));
    }
    Ok(())
}

// =============================================================================
// The event set (H-3c-2): ONE session + ONE Loom ring per client, shared by
// every Surface opened on it -- io_uring's one ring per thread. A slot per
// surface holds its event queue + its place on the registered-handle table
// (index == slot index, always: the table is replaced whole at every join
// and leave, a placeholder fid standing in every slot without a live event
// fid, so an SQE the kernel has queued but not yet consumed can never be
// re-bound to another surface's fid by a rebuild in between); a slot is
// reused only after the read in flight on it has completed (the retiring
// state), so a stale completion can never land in a re-minted surface's
// region, and its generation tag makes the check belt and braces.
// =============================================================================

/// An fd closed with its owner; declared last in `RingCore` so the session
/// root outlives the Loom (whose registered table + in-flight reads hold
/// their own Spoor refs) by construction, not by a comment.
#[cfg(feature = "guest")]
struct OwnedFd(i64);

#[cfg(feature = "guest")]
impl Drop for OwnedFd {
    fn drop(&mut self) {
        if self.0 >= 0 {
            unsafe { t_close(self.0) };
        }
    }
}

#[cfg(feature = "guest")]
struct RingCore {
    ring: Ring,
    staging: RegisteredBuffer,
    slots: Vec<ring::Slot>,
    /// A read-only `ctl` fid: the registered table's entry for every slot
    /// without a live event fid (free, retiring, or left). A stale read on
    /// it returns text nobody reads -- never another surface's event.
    placeholder: OwnedFd,
    root: OwnedFd,
    /// A TEV_LAYOUT reached the ring since the last `take_layout_hint`.
    layout_hint: bool,
    /// Pumps in a row that reaped only refused reads (`ring::refusal_streak`).
    refusals: u32,
    /// `EventRing::keep_free`.
    keep: Keep,
    /// A read ended with the kernel's device-gone completion: the compositor
    /// is gone, and every surface on this ring with it. Never cleared; a
    /// client re-attaches on a new ring.
    gone: bool,
    /// Questions asked about the session itself (`RingCore::ask_gone`).
    asks: u32,
}

/// ONE 9P session to the compositor + ONE Loom ring, shared by every
/// Surface opened on it: `wait` blocks until ANY of them has an event
/// (then poll each); `poll` reaps without blocking. Clone = another handle
/// to the same ring; the session closes with the last one.
#[cfg(feature = "guest")]
pub struct EventRing {
    core: Rc<RefCell<RingCore>>,
}

#[cfg(feature = "guest")]
impl Clone for EventRing {
    fn clone(&self) -> EventRing {
        EventRing {
            core: self.core.clone(),
        }
    }
}

#[cfg(feature = "guest")]
impl EventRing {
    /// Connect a fresh session to /srv/tapestry and set up its ring.
    pub fn connect() -> Result<EventRing, TapError> {
        let root = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                b"/srv/tapestry".as_ptr(),
                13,
                T_OREAD,
            )
        };
        if root < 0 {
            return Err(TapError::Connect);
        }
        Self::adopt(root)
    }

    /// Connect as `connect` does (`SETUP_SQPOLL` in `flags` as
    /// `connect_sqpoll`), retrying while no live compositor has posted
    /// `/srv/tapestry`, for at most `within_ms`; a client re-attaching after
    /// `Gone` passes `COMPOSITOR_RETURN_MS`. Only that absence is waited
    /// out: a failure past the open returns at once, `Gone` if the compositor
    /// died under it and this client's own otherwise.
    pub fn connect_within(within_ms: u64, flags: u32) -> Result<EventRing, TapError> {
        let mut pace = Reattach::within(libthyla_rs::time::monotonic_ns(), within_ms);
        loop {
            let root = unsafe {
                t_open(T_WALK_OPEN_FROM_ROOT, b"/srv/tapestry".as_ptr(), 13, T_OREAD)
            };
            if root >= 0 {
                return Self::adopt_flags(root, flags);
            }
            let now = libthyla_rs::time::monotonic_ns();
            if !pace.failed(now) {
                return Err(TapError::Connect);
            }
            let pause = pace.wait_ms(now);
            let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(pause));
        }
    }

    /// As `connect`, but SQPOLL (KT-1.5b): the kernel poll-thread drives
    /// this session's reader and posts completions asynchronously, so the
    /// ring fd (`poll_fd`) becomes pollable and a multiplexing client waits
    /// in one `poll(2)` over the ring + its other streams instead of
    /// blocking in `wait`.
    pub fn connect_sqpoll() -> Result<EventRing, TapError> {
        let root = unsafe {
            t_open(
                T_WALK_OPEN_FROM_ROOT,
                b"/srv/tapestry".as_ptr(),
                13,
                T_OREAD,
            )
        };
        if root < 0 {
            return Err(TapError::Connect);
        }
        Self::adopt_flags(root, SETUP_SQPOLL)
    }

    /// A ring over a session root fd the caller opened; the ring owns it
    /// from here (closed with the ring). Non-SQPOLL (the client's own
    /// blocking `wait` drives the reader).
    pub fn adopt(root: i64) -> Result<EventRing, TapError> {
        Self::adopt_flags(root, 0)
    }

    /// As `adopt`, with the Loom setup `flags` (`SETUP_SQPOLL` for a
    /// pollable, kthread-driven ring -- see `connect_sqpoll`).
    pub fn adopt_flags(root: i64, flags: u32) -> Result<EventRing, TapError> {
        if root < 0 {
            return Err(TapError::Connect);
        }
        let ring = match Ring::setup(RING_ENTRIES, flags) {
            Ok(r) => r,
            Err(_) => {
                unsafe { t_close(root) };
                return Err(TapError::Loom);
            }
        };
        let mut staging = match RegisteredBuffer::new((MAX_RING_SURFACES + 1) * EV_REGION as usize) {
            Ok(b) => b,
            Err(_) => {
                unsafe { t_close(root) };
                return Err(TapError::Loom);
            }
        };
        staging.as_mut_slice().fill(0);
        // SAFETY: owned byte storage; this client tracks submitted ranges and
        // borrows them only before submission or after their matching completion.
        if unsafe { ring.register_buffers(&[staging.buf_reg()]) }.is_err() {
            unsafe { t_close(root) };
            return Err(TapError::Loom);
        }
        let placeholder = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OREAD) };
        let slots = ring::new_slots();
        let mut core = RingCore {
            ring,
            staging,
            slots,
            placeholder: OwnedFd(placeholder),
            root: OwnedFd(root),
            layout_hint: false,
            refusals: 0,
            keep: Keep::NONE,
            gone: false,
            asks: 0,
        };
        core.reregister()?;
        if placeholder < 0 {
            return Err(if core.ask_gone() { TapError::Gone } else { TapError::Protocol });
        }
        Ok(EventRing { core: Rc::new(RefCell::new(core)) })
    }

    /// Keep so much of the room that this program's account has: pixels that would leave less than
    /// their surface has to (`Leaves`) are refused here as the account itself refuses them, with
    /// nothing sent. Heap and pixels are paid by one account, and the kernel ends a program that
    /// touches a heap page there is no room for.
    pub fn keep_free(&self, keep: Keep) {
        self.core.borrow_mut().keep = keep;
    }

    /// What this program's account says of the memory for pixels, with nothing taken off for what is
    /// kept. No room when it cannot be asked.
    pub fn figures(&self) -> Figures {
        relief::figures()
    }

    /// The room there has to be for the pixels of a `w` by `h` surface, with what they leave.
    pub fn needs(&self, leaves: Leaves, w: u32, h: u32) -> u64 {
        leaves.need(self.core.borrow().keep, w, h)
    }

    /// Whether there is that room. True when nothing is kept: the account then answers when it is
    /// asked for the pixels.
    pub fn has_room(&self, w: u32, h: u32) -> bool {
        self.admits(Leaves::Most, w, h)
    }

    fn admits(&self, leaves: Leaves, w: u32, h: u32) -> bool {
        let keep = self.core.borrow().keep;
        leaves.of(keep, w, h) == 0 || self.figures().room >= leaves.need(keep, w, h)
    }

    /// Whether the account has left what the pixels of such a surface leave.
    pub fn has_left(&self, leaves: Leaves) -> bool {
        let room = self.figures().room;
        room > 0 && room >= leaves.of(self.core.borrow().keep, 0, 0)
    }

    /// `send_paid`, for pixels that leave what they have to.
    fn pay(&self, ctl: i64, leaves: Leaves, w: u32, h: u32, line: &mut alloc::string::String) -> Result<i64, i64> {
        if self.admits(leaves, w, h) { send_paid(ctl, w, h, line) } else { Err(E_NOMEM) }
    }

    /// The session root fd (for the pane-tree files, `ctl`, ...). Owned by
    /// the ring: never close it.
    pub fn root(&self) -> i64 {
        self.core.borrow().root.0
    }

    /// Write one global-ctl verb on THIS ring's conn (the conn-keyed verbs:
    /// `session on` declares the session compositor). Opens ctl per write.
    pub fn global_ctl(&self, cmd: &str) -> Result<(), TapError> {
        self.global_ctl_once(cmd).map_err(|e| self.verdict(e))
    }

    /// `e`, or `Gone` if the compositor is. Reaps first, so a death that
    /// failed the call is seen at that failure, not at a later poll; then asks,
    /// since a death no read was in flight to see has told the ring nothing.
    pub(crate) fn verdict(&self, e: TapError) -> TapError {
        ring::verdict(e, || {
            let mut core = self.core.borrow_mut();
            let _ = core.pump(false);
            core.gone || core.ask_gone()
        })
    }

    /// `Err(Gone)` if the compositor is gone. One round trip, for a client
    /// about to act on the failure of a call it made on the session root itself.
    pub fn alive(&self) -> Result<(), TapError> {
        match self.verdict(TapError::Protocol) {
            TapError::Gone => Err(TapError::Gone),
            _ => Ok(()),
        }
    }

    /// Whether the ring has been told that the compositor is gone, reaping
    /// what has completed first. No round trip.
    pub fn gone(&self) -> bool {
        let mut core = self.core.borrow_mut();
        let _ = core.pump(false);
        core.gone
    }

    fn global_ctl_once(&self, cmd: &str) -> Result<(), TapError> {
        let root = self.root();
        let ctl = unsafe { t_open(root, b"ctl".as_ptr(), 3, T_OWRITE) };
        if ctl < 0 {
            return Err(TapError::Protocol);
        }
        let rc = unsafe { t_write(ctl, cmd.as_ptr(), cmd.len()) };
        unsafe { t_close(ctl) };
        if rc < 0 {
            return Err(errno_to_taperror(rc));
        }
        Ok(())
    }

    /// The ring's Loom fd, for `poll(2)`. Meaningful only on an SQPOLL ring
    /// (`connect_sqpoll`): the kthread posts completions off-thread there, so
    /// `poll` reports POLLIN when an event is ready. On a non-SQPOLL ring
    /// nothing drives the reads outside `wait`, so this never becomes ready.
    /// Owned by the ring: never close it.
    pub fn poll_fd(&self) -> i32 {
        self.core.borrow().ring.raw_fd()
    }

    /// This session's global ctl, or its beginning: the display's lines and the keyboard's come first,
    /// and the longest title of a layout leaves them room.
    fn ctl<'a>(&self, buf: &'a mut [u8; 512]) -> Option<&'a str> {
        let gctl = unsafe { t_open(self.root(), b"ctl".as_ptr(), 3, T_OREAD) };
        if gctl < 0 {
            return None;
        }
        let n = read_all(gctl, buf);
        unsafe { t_close(gctl) };
        Some(characters(&buf[..n]))
    }

    /// The display geometry off this session's global ctl.
    pub fn display_dims(&self) -> Option<(u32, u32)> {
        parse_two(self.ctl(&mut [0; 512])?, "display ")
    }

    /// The display geometry AND scale off ONE read of this session's global
    /// ctl (HALCYON-SCALE 4/6: a follower re-reads both on every relayout,
    /// so one RPC serves both). None when the ctl is unreadable or carries
    /// no `display` line; the scale is 100 when its line is absent.
    pub fn display_info(&self) -> Option<DisplayInfo> {
        parse_display(self.ctl(&mut [0; 512])?)
    }

    /// `display_info`, and what the same read says of the keyboard's layout (TAPESTRY 18.4): whose it
    /// is, which Option keys type, its short name and its title; empty where the compositor has no
    /// such line.
    pub fn display_and_keymap(&self) -> Option<(DisplayInfo, String)> {
        let mut buf = [0; 512];
        let text = self.ctl(&mut buf)?;
        Some((parse_display(text)?, parse_rest(text, "keymap ").unwrap_or("").into()))
    }

    /// HALCYON-SCALE 4: the display scale in percent off this session's
    /// global ctl (`scale <pct>`; 100 on a compositor that predates the
    /// line, so a follower never misreads an absent value as zero). None when
    /// the ctl gives no answer: that says nothing about the scale, and the one
    /// that was known stands.
    pub fn display_scale(&self) -> Option<u16> {
        let mut buf = [0; 512];
        let text = self.ctl(&mut buf).filter(|t| !t.is_empty())?;
        Some(parse_one(text, "scale ").and_then(|v| u16::try_from(v).ok()).unwrap_or(100))
    }

    /// How many surfaces are on the ring (a retiring slot counts until its
    /// last read completes).
    pub fn surfaces(&self) -> usize {
        self.core.borrow().slots.iter().filter(|s| s.used).count()
    }

    /// Block until at least one event has completed for SOME surface on the
    /// ring, then reap everything posted (into the surfaces' queues). Only
    /// events bound the wait: FRAME ticks count only while some surface on
    /// the ring is armed (`Surface::frame`) and visible.
    pub fn wait(&self) -> Result<(), TapError> {
        self.core.borrow_mut().pump(true)
    }

    /// Reap what has completed without blocking (re-arming idle reads). While
    /// the kernel refuses this ring's reads (a full send ring, no free tag),
    /// it sleeps the refusal back-off first, at most
    /// `ring::REFUSAL_BACKOFF_MAX_MS`.
    pub fn poll(&self) -> Result<(), TapError> {
        self.core.borrow_mut().pump(false)
    }

    /// Whether a structural notice (TEV_LAYOUT) reached this session since
    /// the last call, on ANY of its surfaces -- the compositor picks one,
    /// and a surface it picked may be one its owner never polls for it, or
    /// drops before it does -- clearing the mark. A session re-reads the
    /// layout on it.
    pub fn take_layout_hint(&self) -> bool {
        core::mem::take(&mut self.core.borrow_mut().layout_hint)
    }

    /// `take_layout_hint` without the clear: a session asks it before it
    /// blocks, so a notice reaped after its reconcile is not left waiting
    /// for an unrelated wake.
    pub fn layout_hint(&self) -> bool {
        self.core.borrow().layout_hint
    }

    /// Whether an event reached a surface after its owner drained it, since
    /// the last call (clearing the marks). Any surface's poll reaps the whole
    /// ring, so a later pump can file an event for a surface the pass has
    /// already serviced, and the ring fd no longer shows it. A multi-surface
    /// client asks this before it blocks: FRAME is opt-in (TAPESTRY 18.4), so
    /// no tick comes to re-run the pass for it.
    pub fn take_stranded(&self) -> bool {
        ring::take_stranded(&mut self.core.borrow_mut().slots)
    }
}

#[cfg(feature = "guest")]
impl RingCore {
    /// Take a slot for `event_fd` and put the fid on the table.
    fn join(&mut self, event_fd: i32) -> Result<u16, TapError> {
        let i = ring::join(&mut self.slots, event_fd)?;
        if let Err(e) = self.reregister() {
            self.slots[i as usize].used = false;
            return Err(e);
        }
        Ok(i)
    }

    /// A surface is going: off the table now; the slot frees now, or when
    /// the read in flight on it completes.
    fn leave(&mut self, slot: u16) {
        if ring::leave(&mut self.slots, slot) {
            let _ = self.reregister();
        }
    }

    /// The registered-handle table (`ring::table`): index == slot index,
    /// replaced whole (the kernel has no per-entry update;
    /// IORING_REGISTER_FILES_UPDATE's index stability, emulated). A read in
    /// flight keeps its own pin; an SQE still queued keeps its index --
    /// which names the placeholder once its slot left. A failed replace
    /// leaves the kernel's table as it was, which every index still matches.
    fn reregister(&mut self) -> Result<(), TapError> {
        let own = if self.placeholder.0 < 0 { self.root.0 } else { self.placeholder.0 };
        let fds = ring::table(&self.slots, own as i32);
        self.ring.register_handles(&fds).map_err(|_| TapError::Loom)
    }

    /// Arm a read on every slot that wants one (`ring::arm_wanted`; single-
    /// shot, see the header note). Returns how many were queued.
    fn arm_all(&mut self) -> Result<u32, TapError> {
        let mut n = 0u32;
        for i in 0..self.slots.len() {
            if !ring::arm_wanted(&self.slots[i]) {
                continue;
            }
            let gen = self.slots[i].gen;
            let sqe = Sqe::read(
                i as u32,
                0,
                EV_CAP as u32,
                0,
                (i as u64) * EV_REGION,
                ring::ud(i, gen),
            );
            self.ring.try_submit(&sqe).map_err(|_| TapError::Loom)?;
            self.slots[i].armed = true;
            n += 1;
        }
        Ok(n)
    }

    /// Submit the armed reads and reap: blocking (>= 1 completion; the
    /// kernel drives this session's reader meanwhile) or not (a submit-only
    /// enter -- the kernel demuxes replies only inside a blocking wait or
    /// this thread's own RPCs on the session, so a poll sees what those
    /// posted).
    fn pump(&mut self, block: bool) -> Result<(), TapError> {
        let n = self.arm_all()?;
        if block && !ring::any_armed(&self.slots) {
            // Nothing in flight: the kernel's wait returns at once and a
            // caller looping on `wait` would spin. Every surface here is
            // closed, full, or gone -- nothing on this ring can complete.
            return Err(ring::ended(self.gone));
        }
        let rc = if block {
            self.ring.enter(n, 1, ENTER_GETEVENTS)
        } else if n > 0 {
            self.ring.enter(n, 0, 0)
        } else {
            Ok(0)
        };
        rc.map_err(|_| TapError::Loom)?;
        self.settle(0).map(|_| ())
    }

    /// Reap everything posted, then ask the refused reads again. True when the
    /// completion tagged `ask` was among it (0 tags none).
    fn settle(&mut self, ask: u64) -> Result<bool, TapError> {
        let mut answered = false;
        let (mut routed, mut refused) = (0u32, 0u32);
        while let Some(cqe) = self.ring.reap() {
            answered |= cqe.user_data == ask;
            routed += 1;
            if cqe.result == ring::CQE_AGAIN {
                refused += 1;
            }
            self.gone |= ring::says_gone(cqe.user_data, cqe.result);
            if ring::route_completion(
                &mut self.slots,
                cqe.user_data,
                cqe.result,
                |range| self.staging.as_slice_range(range),
            ) {
                self.layout_hint = true;
            }
        }
        self.refusals = ring::refusal_streak(self.refusals, routed, refused);
        self.ask_refused_again()?;
        Ok(answered)
    }

    /// Ask the session whether its compositor is gone: a read of its own `ctl`.
    /// The kernel answers a read on a dead session at once, with the reason it
    /// died; a live compositor answers it as it does any other. The answer ends
    /// the wait, and whatever else completes meanwhile is routed as ever.
    fn ask_gone(&mut self) -> bool {
        self.asks = self.asks.wrapping_add(1);
        let ask = ring::ud_ask(self.asks);
        let zone = MAX_RING_SURFACES as u64 * EV_REGION;
        let sqe = Sqe::read(MAX_RING_SURFACES as u32, 0, EV_CAP as u32, 0, zone, ask);
        if self.ring.try_submit(&sqe).is_err() {
            return self.gone;
        }
        let mut queued = 1;
        loop {
            if self.ring.enter(queued, 1, ENTER_GETEVENTS).is_err() {
                return self.gone;
            }
            queued = 0;
            match self.settle(ask) {
                Ok(false) if !self.gone => {}
                _ => return self.gone,
            }
        }
    }

    /// Ask the refused reads again after the back-off. No pump returns with
    /// a live stream left unread: a client blocked in `poll(2)` on the ring
    /// fd would wait for a completion nothing is going to post. A read
    /// refused again posts its refusal, which wakes that client, and the
    /// next pump backs off longer -- so a lasting shortage costs a pump per
    /// back-off, never a spin.
    fn ask_refused_again(&mut self) -> Result<(), TapError> {
        if !ring::lift_refusals(&mut self.slots) {
            return Ok(());
        }
        let ms = ring::refusal_backoff_ms(self.refusals).max(1);
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(ms as u64));
        let n = self.arm_all()?;
        if n > 0 {
            self.ring.enter(n, 0, 0).map_err(|_| TapError::Loom)?;
        }
        Ok(())
    }

    fn take_event(&mut self, slot: u16) -> Result<Option<Event>, TapError> {
        ring::take_event(&mut self.slots, slot, self.gone)
    }
}

// RingCore drops by field order: the Loom (its fd close abandons any read
// still in flight), the staging buffer, the queues, then the two owned fds
// -- the placeholder, and the session root last.

/// A tiny front-pop helper (Vec as a FIFO; event volumes are small).
pub(crate) trait PopFirst<T> {
    fn pop_first(&mut self) -> Option<T>;
}
impl<T> PopFirst<T> for Vec<T> {
    fn pop_first(&mut self) -> Option<T> {
        if self.is_empty() {
            None
        } else {
            Some(self.remove(0))
        }
    }
}

#[cfg(test)]
mod ctl_tests {
    use super::*;

    #[test]
    fn the_keyboard_is_read_with_the_display_and_never_instead_of_it() {
        let text = "display 1280 800\nscale 150\nkeymap cz right CZ Czech\nsurfaces 3\n";
        let display = DisplayInfo { w: 1280, h: 800, scale: 150 };
        assert_eq!(parse_display(text), Some(display));
        assert_eq!(parse_rest(text, "keymap "), Some("cz right CZ Czech"));
        // A compositor without the line, and one whose text ends inside it.
        assert_eq!(parse_rest("display 1 2\nscale 100\n", "keymap "), None);
        assert_eq!(parse_rest("display 1 2\nkeymap cz right CZ Cze", "keymap "), None);
        // A title of four bytes a sign, cut by the buffer at each of them: the display stands.
        let long = alloc::format!("display 1280 800\nscale 150\nkeymap mac both MAC {}", "\u{1d11e}".repeat(64));
        for cut in 0..8 {
            let some = characters(&long.as_bytes()[..long.len() - cut]);
            assert_eq!(some.chars().count(), long.chars().count() - cut.div_ceil(4));
            assert_eq!(parse_display(some), Some(display));
            assert_eq!(parse_rest(some, "keymap "), None);
        }
        // The longest there is leaves the buffer room.
        let most = alloc::format!("display 16384 16384\nscale 300\nkeymap {} right ABC {}\n", "x".repeat(16), "\u{1d11e}".repeat(64));
        assert!(most.len() <= 512, "{}", most.len());
        assert_eq!(characters(&[0xff, b'x']), "");
    }
}

#[cfg(test)]
mod error_tests {
    use super::*;

    // The TH-6 round's F3: `global_ctl` flattened every negative return into
    // `Protocol`, which did not merely lose a detail -- it made both callers'
    // `Err(TapError::Busy) => retry` arms UNREACHABLE. A theme or scale push
    // that landed in a service pass whose layout budget was already spent got
    // one attempt, gave up, and logged routine backpressure as a protocol
    // error. `reweave` had the mapping inline and worked, which is exactly
    // what made the difference invisible: one path retried, two did not, and
    // nothing compared them.
    //
    // This pins the mapping so there is one named place to be right. It cannot
    // by itself prove a given call site USES it -- that is a wiring property,
    // and the wiring's witness is that `errno_to_taperror` is now the only
    // construction of `Busy` outside this test.
    #[test]
    fn the_re_attach_waits_out_the_keepers_whole_horizon() {
        // A derived pin: the keeper's policy is libdriver's, and this crate
        // cannot depend on it in the guest. A changed restart budget, window
        // or readiness wait turns this red until the figure is derived again.
        assert_eq!(COMPOSITOR_RETURN_MS, libdriver::supervise::KEEPER_HORIZON_MS);
    }

    #[test]
    fn the_re_attach_backs_off_to_its_cap() {
        assert_eq!(connect_retry_ms(0), CONNECT_RETRY_FIRST_MS);
        assert_eq!(connect_retry_ms(1), 2 * CONNECT_RETRY_FIRST_MS);
        let mut last = 0;
        for a in 0..64 {
            let ms = connect_retry_ms(a);
            assert!(ms >= last && ms <= CONNECT_RETRY_MAX_MS);
            last = ms;
        }
        assert_eq!(last, CONNECT_RETRY_MAX_MS);
        assert_eq!(CONNECT_RETRY_FIRST_MS, libdriver::supervise::BACKOFF_BASE_MS);
        assert_eq!(CONNECT_RETRY_MAX_MS, libdriver::supervise::BACKOFF_MAX_MS);
    }

    const MS: u64 = 1_000_000;

    #[test]
    fn a_re_attach_tries_at_once_then_backs_off() {
        let t0 = 7 * MS;
        let mut p = Reattach::within(t0, 10_000);
        assert!(p.due(t0));
        assert_eq!(p.wait_ms(t0), 0);
        let mut now = t0;
        for a in 0..8u32 {
            assert!(p.failed(now));
            let pause = connect_retry_ms(a) as u64;
            assert!(!p.due(now + pause * MS - 1));
            assert_eq!(p.wait_ms(now), pause);
            now += pause * MS;
            assert!(p.due(now));
        }
    }

    #[test]
    fn a_stall_the_broker_ends_never_ends_a_renderer() {
        // A present each frame at 60 Hz, all refused for 30 s.
        let mut w = PresentWatch::new();
        let frame = 1_000_000_000 / 60;
        for i in 0..30 * 60 {
            assert!(!w.failed(5 * MS + i * frame), "gave up at frame {i}");
        }
        assert_eq!(w.fails(), 1800);
        w.landed();
        assert_eq!(w.fails(), 0);
        assert!(!w.failed(90_000 * MS), "a new stretch starts at its own first failure");
    }

    #[test]
    fn presents_that_never_succeed_end_it_after_the_bound() {
        let mut w = PresentWatch::new();
        for i in 0..PRESENT_GIVE_UP_FAILS as u64 {
            assert!(!w.failed(i * MS));
        }
        assert!(!w.failed(PRESENT_GIVE_UP_MS * MS - 1));
        assert!(w.failed(PRESENT_GIVE_UP_MS * MS));
        // Few failures far apart are no wedge.
        let mut w = PresentWatch::new();
        assert!(!w.failed(0));
        assert!(!w.failed(10 * PRESENT_GIVE_UP_MS * MS));
    }

    #[test]
    fn the_last_try_falls_on_the_bound_and_then_it_ends() {
        let t0 = 3 * MS;
        let within = 2_345;
        let mut p = Reattach::within(t0, within);
        let mut now = t0;
        let mut tries = 0;
        loop {
            assert!(p.due(now));
            tries += 1;
            if !p.failed(now) {
                break;
            }
            let next = now + p.wait_ms(now) * MS;
            assert!(next <= t0 + within * MS, "a try was put past the bound");
            now = next;
        }
        assert_eq!(now, t0 + within * MS, "the last try is not on the bound");
        assert!(tries > 5);
    }

    #[test]
    fn a_poll_for_wait_ms_never_wakes_before_the_try() {
        let mut p = Reattach::within(0, 1_000);
        assert!(p.failed(MS / 3));
        let now = MS / 3 + 1;
        assert!(p.due(now + p.wait_ms(now) * MS));
        assert!(!p.due(now + (p.wait_ms(now) - 1) * MS));
    }

    #[test]
    fn the_keepers_horizon_bounds_the_default_re_attach() {
        assert_eq!(Reattach::begin(11), Reattach::within(11, COMPOSITOR_RETURN_MS));
        let mut p = Reattach::begin(0);
        assert!(p.failed(COMPOSITOR_RETURN_MS * MS - 1));
        assert!(!p.failed(COMPOSITOR_RETURN_MS * MS));
    }

    #[test]
    fn a_first_connect_waits_out_an_absence_to_the_keepers_horizon() {
        for away in [TapError::Connect, TapError::Gone] {
            let mut p = FirstConnect::begin(0);
            let mut now = 0;
            let mut tries = 0;
            while let Some(ms) = p.failed(now, &away) {
                now += ms * MS;
                tries += 1;
            }
            assert_eq!(now, COMPOSITOR_RETURN_MS * MS, "the last try is not on the horizon");
            assert!(tries > FIRST_REFUSALS, "an absence was counted as a refusal");
        }
    }

    #[test]
    fn a_living_compositors_refusals_are_few_whatever_absence_came_before() {
        let mut p = FirstConnect::begin(0);
        for _ in 0..40 {
            assert!(p.failed(0, &TapError::Connect).is_some());
        }
        for n in 1..FIRST_REFUSALS {
            assert_eq!(p.failed(0, &TapError::Create), Some(FIRST_REFUSAL_MS), "refusal {n}");
        }
        assert_eq!(p.failed(0, &TapError::Create), None);
    }

    #[test]
    fn e_again_survives_as_busy_so_a_retry_arm_stays_reachable() {
        assert!(
            matches!(errno_to_taperror(E_AGAIN), TapError::Busy),
            "E_AGAIN must reach the caller as Busy or its retry arm is dead code"
        );
        assert!(matches!(errno_to_taperror(E_NOMEM), TapError::NoRoom), "a surface lives on without room to grow");
        // A resume the compositor could not allocate has no offer left to retry.
        assert!(matches!(resume_refused(E_NOMEM), TapError::Map));
        assert!(matches!(resume_refused(E_AGAIN), TapError::Busy));
        assert!(matches!(resume_refused(-22), TapError::Protocol));
        assert!(matches!(create_refused(E_NOMEM), TapError::NoRoom));
        for rc in [E_AGAIN, -1, -2, -22] {
            assert!(matches!(create_refused(rc), TapError::Create), "create {rc}");
        }
        // Everything else is a real failure and must NOT be retried -- a
        // permission refusal retried 400 times is a hang, not a recovery.
        for rc in [-1i64, -2, -13, -22, -105] {
            assert!(
                matches!(errno_to_taperror(rc), TapError::Protocol),
                "rc {rc} must not be mistaken for backpressure"
            );
        }
    }
}
