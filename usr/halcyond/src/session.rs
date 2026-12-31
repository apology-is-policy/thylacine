// halcyond::session (bin) -- the per-user session compositor's MULTI-TILE
// body (HALCYON.md 14.11.6/.7/.9/.10 + 14.12, KT-1.5d-3). One `kaua-term`
// process + content Surface + `Tile` model per compositor leaf, reconciled
// off the `layout` file each relayout; every tile's up-pipe folds into ONE
// poll { ring | up_0..up_N }; input reaches the focused tile because the
// compositor delivers KEY only to the focused surface (server key_event ->
// layout.focused_surface), so a per-surface event drain is inherently
// focus-routed -- halcyond never reads focus for routing. A tile's exit,
// crash, or close is contained to that tile (14.11.10); the session logs out
// when the last tile is gone.
//
// d-2 was the single-tile special case of this loop; d-3 generalizes it.
// Which panes get a new tile is worked out in the host-tested
// `halcyond::tiles`; this module is the I/O half of the 13.1 lib/bin split:
// connect, spawn, claim, poll, ingest -- none of it host-buildable (guest
// syscalls + Surface).

use alloc::collections::{BTreeMap, BTreeSet};
use alloc::format;
use alloc::vec::Vec;

use alloc::string::String;
use beacon::verbs::{parse as parse_verbs, Rule};
use halcyond::ballast::{self, Ballast};
use halcyond::chrome::{abbrev_home, body_of_placard, parse_leaves_all, parse_rect, tile_name};
use halcyond::downq::DownQueue;
use halcyond::input::{paste_key, Act};
#[cfg(feature = "test-mode")]
use halcyond::inspect::Motion;
use halcyond::inspect::Note;
use halcyond::layout::{sheet_for, Sheet};
use kaua_term::key::map_key;
use halcyond::menu::{build_menu, under_run, Action, Menu, Pointer};
use halcyond::mouse::Release;
use halcyond::paneroute::Quiet;
use halcyond::raster::GlyphSource;
use halcyond::session_init;
use halcyond::tile::{Clip, Tile};
use halcyond::tiles::{ends_the_session, plan_tiles, when_none_is_left, Next, Seen};
use halcyond::turns::{Turn, Turns};
use kaua_term::wire::{encode_input, parse_record, FrameDecoder, Input};
use kaua_term::Record;
#[cfg(feature = "test-mode")]
use kaua_term::ScreenMode;
use libhalcyon::scale;
use libhalcyon::instrument;
use libhalcyon::tag::tile_command;
use libhalcyon::theme::{self, env_palette};
use libthyla_rs::fs::{self, File};
use libthyla_rs::io::Write;
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::{
    memory, t_getrandom, t_poll, t_read, t_write, TPollFd, T_MREPL, T_POLLHUP, T_POLLIN, T_POLLOUT,
};
use tapestry::offers;
use tapestry::relief::{Answer, News, Relief, Watch};
use tapestry::{
    DisplayInfo, EventRing, PresentWatch, Reattach, Surface, TapError, TEV_CLOSE, TEV_CONFIGURE,
    TEV_FOCUS, TEV_KEY, TEV_LAYOUT, TEV_PTR_BTN, TEV_PTR_LEAVE, TEV_PTR_MOVE, TEV_SCROLL, TEV_STORAGE,
};
use halcyond::rebinds::{Rebinds, Step};
use halcyond::relayout::{self, Copies};
use halcyond::turns::Sight;
use libhalcyon::dump::{self, Dump};
use libhalcyon::fund::{Keep, Leaves};
use libhalcyon::layout::LayoutNode;
use libhalcyon::skeleton;

use crate::chromeset::{self, read_file, ChromeAction};
use crate::railset;
use crate::paneplace::PanePlaceServer;
use crate::menuset::{self, MenuEvent};
use crate::statusset;
use halcyond::chrome::{Described, Fate};
use halcyond::keymap;
use halcyond::menu::{tile_menu, workspace_menu};
use halcyond::rail::{hints_from_chords, reset_plan, RailModel};

/// evdev BTN_LEFT (the tapestry PTR_BTN `code`).
const BTN_LEFT: u16 = 0x110;

/// H-4d: a request to summon the verb menu over one tile: the built menu,
/// the anchor point and the obj run's rect, all in the tile's SURFACE
/// coordinates (the loop adds the tile's content origin).
struct MenuReq {
    model: Menu,
    ax: i32,
    ay: i32,
    run: (i32, i32, i32, i32),
}

macro_rules! say {
    ($($arg:tt)*) => {{
        let mut s = alloc::string::String::new();
        let _ = core::fmt::write(&mut s, format_args!($($arg)*));
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

/// Whether a key asks for the menu of what is at the caret.
fn opens(e: &tapestry::Event) -> bool {
    e.value == 1 && matches!(e.rune, 0x0a | 0x0d)
}

const CONNECT_TRIES: u32 = 200;
const CONNECT_DELAY_MS: u64 = 25;
/// A layout verb (`close`) can be refused E_AGAIN by the compositor's
/// per-pass mutation budget; retry through it, as the restore tool does.
use crate::chromeset::{E_AGAIN, VERB_NAP_MS, VERB_RETRIES};
const INGEST_BUF: usize = 8192;

/// The shared geometry: the mono cell size (for cols/rows) and the display
/// size (the create hint for a claim-placed surface, corrected by CONFIGURE).
#[derive(Clone, Copy)]
struct Geom {
    cell_w: i32,
    cell_h: i32,
    disp_w: u32,
    disp_h: u32,
}

/// How far one step of the wheel moves a tile's view, in cells of its grid.
/// The lines of the history are taller.
const WHEEL_ROWS: i32 = 3;

/// The scrollback budget ONE session shares across all its tiles (their sum
/// must fit the renderer's 64 MiB working budget; each tile's share moves as
/// tiles come and go).
const SESSION_SCROLLBACK_BUDGET: usize = 32 << 20;

/// The most entries this loop gives one poll: as many as the kernel polls
/// without a block of its heap (poll.h `POLL_FEW_NFDS`). The loop reads a
/// refused poll as "compositor gone", and that one cannot be refused. At most
/// 30 tiles exist (`MAX_PANES` 32 holds the root container + the console
/// leaf), so the ring + one POLLIN + one POLLOUT per tile is 61 -- the
/// ceiling below is a defence against a raised pane cap, not a live bound.
const POLL_MAX_NFDS: usize = 64;

/// The bounded wait when a tile's POLLOUT entry did not fit the poll set
/// (unreachable at today's pane cap; the defence a raised cap would need).
const DOWN_OMITTED_POLL_MS: i32 = 10;
/// While the session init child (halcyon.rc / the default restore) runs, the
/// idle wait is bounded so its exit is reaped promptly (a zombie holds a
/// proc-table slot until the next wake otherwise).
const INIT_REAP_POLL_MS: i32 = 200;

/// H-4d: the mark this compositor leaves in the session's /env (every tile
/// and the init child inherit it): a `halcyon layout restore` that sees it
/// only TAGS the leaves it builds -- the compositor hosts each tag in a
/// terminal tile once the tool's conn is gone.
const SESSION_ENV_PATH: &str = "/env/HALCYON_SESSION";
/// The session's resolved theme palette, published for the programs its tiles
/// run (s7a-3). A hosted pts program (nora) reads it to follow Daylight instead
/// of a hardcoded palette; the format is `libhalcyon::theme::env_palette`.
const HALCYON_PALETTE_ENV_PATH: &str = "/env/HALCYON_PALETTE";
/// The user's display-scale preference (HALCYON-SCALE 6): a percent the
/// session writes ONCE as the compositor's gated `scale` verb at start. A
/// preference, never a source -- the compositor stays the authority and its
/// ctl the channel, so the carve and the paint cannot disagree.
const HALCYON_SCALE_ENV_PATH: &str = "/env/HALCYON_SCALE";
/// The user's motion preference (HALCYON-INSTRUMENT 9.5 as amended at I-8):
/// motion is ON and `0` is the opt-out. Read at session start exactly as the
/// scale is, and for the same stated reason -- a user's preference rather
/// than a guess made on their behalf.
///
/// It is read ONCE, here, and used twice: halcyond's own paint (section 10's
/// caret blink) and the compositor's, which learns it as the `motion` verb.
/// tapestryd reads no file of any kind, so section 9.5's "the compositor
/// following" can only mean the seat forwarding what it read -- one reader of
/// the user's preference, one owner of the motion it drives (section 10 as
/// amended 2026-09-16).
const HALCYON_MOTION_ENV_PATH: &str = "/env/HALCYON_MOTION";
/// The per-pane inline-media place address (I-47, HALCYON.md 14.7.2):
/// `/srv/halcyon-<user>/<hex(token)>/place`. Written per tile BEFORE its spawn
/// and removed after -- the child snapshots it via the /env copy-at-spawn, so
/// every program in the pane inherits ITS pane's address and the compositor's
/// own /env stays clean between spawns. `view` opens it to place inline.
const HALCYON_PLACE_ENV_PATH: &str = "/env/HALCYON_PLACE";
const HALCYON_INTERACTION_ENV_PATH: &str = "/env/HALCYON_INTERACTION";

/// How many connect iterations tolerate a refused `session on` before the
/// compositor runs UNDECLARED: the seat may be mid-handover (the previous
/// compositor's conn not yet retired), which clears within milliseconds.
const DECLARE_TRIES: u32 = 40;

/// Write one layout verb (`close <leaf>`) to the compositor `layout` file,
/// retried through the per-pass mutation budget. Best-effort: a wedged
/// compositor is caught by the ring/poll error path, and the `closed` set is
/// the authoritative respawn guard regardless of this verb's fate.
fn layout_verb(troot: i64, cmd: &str) -> bool {
    layout_verb_in(troot, cmd, &mut chromeset::VerbBudget::pass())
}

/// Closes a pane. A terminal in it is counted no more from here on, though it stays
/// in the map until its surface ends.
fn close_pane(troot: i64, tiles: &mut BTreeMap<u32, SessionTile>, id: u32) -> bool {
    let took = layout_verb(troot, &format!("close {}", id));
    if let Some(t) = tiles.get_mut(&id) {
        t.goes |= took;
    }
    took
}

/// Whether closing `id` would end the session.
fn is_the_last(tiles: &BTreeMap<u32, SessionTile>, id: u32) -> bool {
    ends_the_session(tiles.iter().map(|(&id, t)| (id, t.goes)), id)
}

/// `layout_verb` on a shared retry budget: a plan of many verbs (the reset)
/// naps at most one verb's worth across the whole pass (r2 C-F8).
fn layout_verb_in(troot: i64, cmd: &str, budget: &mut chromeset::VerbBudget) -> bool {
    layout_rc_in(troot, cmd, budget) >= 0
}

/// `layout_verb_in` with the compositor's rc (the budget spent reads as
/// `E_AGAIN`), for an executor that checks every verb.
fn layout_rc_in(troot: i64, cmd: &str, budget: &mut chromeset::VerbBudget) -> i64 {
    loop {
        // The path's LENGTH is the slice's: this said 5 for six bytes since
        // I-3 -- opening `layou` -- and no gate had written a layout verb
        // from the session until I-4's rail pressed SPLIT H.
        let path = b"layout";
        let fd = unsafe { libthyla_rs::t_open(troot, path.as_ptr(), path.len(), libthyla_rs::T_OWRITE) };
        if fd < 0 {
            say!("halcyond: layout verb \"{}\": open failed rc {}", cmd, fd);
            return fd;
        }
        let rc = unsafe { t_write(fd, cmd.as_ptr(), cmd.len()) };
        unsafe { libthyla_rs::t_close(fd) };
        if rc != E_AGAIN {
            if rc < 0 {
                say!("halcyond: layout verb \"{}\" refused rc {}", cmd, rc);
            }
            return rc;
        }
        if !budget.nap() {
            say!("halcyond: layout verb \"{}\" still busy after {} tries (the pass's budget)", cmd, VERB_RETRIES);
            return E_AGAIN;
        }
        let _ = sleep(Duration::from_millis(VERB_NAP_MS));
    }
}

/// HALCYON-INSTRUMENT 14.9: parse a tile menu action `tile <verb> <id>`.
fn tile_verb(act: &str) -> Option<(&str, u32)> {
    let mut it = act.strip_prefix("tile ")?.split_ascii_whitespace();
    let verb = it.next()?;
    let id: u32 = it.next()?.parse().ok()?;
    if it.next().is_some() {
        return None;
    }
    Some((verb, id))
}

/// The size of the stack holding leaf `id`, off the layout (1 for a stack
/// of one).
pub(crate) fn tile_count(troot: i64, id: u32) -> u32 {
    read_file(troot, "layout")
        .map(|l| {
            halcyond::chrome::parse_tree(&l)
                .iter()
                .find(|t| t.leaf.id == id)
                .map_or(1, |t| t.count)
        })
        .unwrap_or(1)
}

/// Whether the empty pane `id` may be this session's to fill: not when another
/// principal's program made it. Which of our own did, only a claim tells.
fn may_be_ours(troot: i64, id: u32) -> bool {
    read_file(troot, &format!("pane/{}/owner", id))
        .and_then(|s| s.trim().parse::<u32>().ok())
        .is_none_or(|p| p == libthyla_rs::identity::uid())
}

/// Mint + read the one-shot placement claim on leaf `id` (`pane/<id>/claim`).
/// The offset-0 read mints a fresh token iff the reader OWNS the empty leaf
/// (server-side owner+emptiness authority, HALCYON.md 13.7); a failed read
/// (E_PERM: not ours or occupied, E_NOENT: not a leaf) yields None, which the
/// caller treats as "not mine to fill". Read-to-EOF via `read_file` spends one
/// mint (the token is pinned to the fid).
fn mint_claim(troot: i64, id: u32) -> Option<u128> {
    let s = read_file(troot, &format!("pane/{}/claim", id))?;
    u128::from_str_radix(s.trim(), 16).ok()
}

/// The size (w, h) that a terminal in the empty leaf `id` gets, so that its
/// surface is minted at it: one of the display's size would be made anew at
/// once, with both held meanwhile. `geometry` says it, or for a pane that shows
/// its placard and has no body yet, `tagbar`. The display's size if neither can
/// be read; a CONFIGURE corrects any staleness.
fn leaf_size(troot: i64, id: u32, geom: Geom, sheet: &Sheet) -> (u32, u32) {
    let rect = |name| read_file(troot, &format!("pane/{}/{}", id, name)).and_then(|s| parse_rect(&s));
    rect("geometry")
        .filter(|r| r.2 != 0 && r.3 != 0)
        .map(|r| (r.2, r.3))
        .or_else(|| body_of_placard(rect("tagbar")?, sheet.metrics.header_h))
        .unwrap_or((geom.disp_w, geom.disp_h))
}

/// One session tile: a `kaua-term` child hosting `ut`, its content Surface in
/// leaf `leaf`, the two pipe ends (kept alive by value so their fds stay
/// open), and the `Tile` grid+scrollback model fed by the child's records.
struct SessionTile {
    leaf: u32,
    /// None while the compositor is gone (COMPOSITOR-SUPERVISION 6): the
    /// program runs on and its records are still taken in.
    surf: Option<Surface>,
    /// The leaf's tag when the tile was made (its command line; empty for
    /// the shell), given to the pane a rebuild returns the tile to.
    tag: String,
    child: Child,
    // The parent pipe ends: fd 0 = down (we write Key/Resize Input), fd 1 =
    // up (child writes Records). Held by value so the fds outlive the tile.
    _down: File,
    _up: File,
    down_fd: i64,
    up_fd: i64,
    /// Encoded Key/Resize input not yet delivered down the pipe (bounded).
    down: DownQueue,
    drop_said: bool,
    tile: Tile,
    dec: FrameDecoder,
    cols: u16,
    rows: u16,
    dirty: bool,
    /// Whether `surf` has the size the compositor gave it. A rebuild mints it
    /// at one pixel, as does a session with no other tile, and until its size
    /// comes nothing is laid out for it.
    sized: bool,
    /// The compositor took the close of its pane, and its surface has yet to end.
    goes: bool,
    /// The binding announcements its sealed host may still make.
    announces: halcyond::hostbindings::Announces,
    /// One came since the session last looked.
    announced: bool,
    /// The one-shot "this tile presents objects" witness (test builds).
    #[cfg(feature = "test-mode")]
    objs_said: bool,
    /// The one-shot witnesses that a synchronized frame held this tile's
    /// paint (test builds): shown when its program closed it, abandoned at
    /// its bound, or cut short.
    #[cfg(feature = "test-mode")]
    sync_said: bool,
    #[cfg(feature = "test-mode")]
    sync_late_said: bool,
    #[cfg(feature = "test-mode")]
    sync_cut_said: bool,
    /// The latency record's first unanswered key (monotonic ns, 0 = none),
    /// whether the program has written since it, whether it has written since
    /// this tile's last present inside a burst, and whether it took one of the
    /// open burst's keys (test builds).
    #[cfg(feature = "test-mode")]
    lat_key_ns: u64,
    #[cfg(feature = "test-mode")]
    lat_echoed: bool,
    #[cfg(feature = "test-mode")]
    lat_out: bool,
    #[cfg(feature = "test-mode")]
    lat_took: bool,
    /// The stamped key's leg marks so far, and when this tile's last render
    /// finished its pixels (test builds).
    #[cfg(feature = "test-mode")]
    lat_legs: halcyond::latency::Legs,
    /// Whose turn it is in an inspection, and the event that waits: for the next
    /// frame there (`waits`), or for the program's to be shown whole (`too_early`).
    turns: Turns<tapestry::Event>,
    /// The `inspect` action came while the program held its frame. It is
    /// carried out, and the tile's events go on, when that is shown.
    asked: bool,
    /// What the bar is to say of the tile, inspected or not.
    note: Option<Note>,
    /// The view's offset from the content bottom (pixels); the caret of an
    /// inspected transcript drags it, and leaving that re-anchors it at 0.
    scroll_up: i32,
    /// None = live; Some(code) = the child is gone. Under the legacy
    /// profile a clean exit closes the leaf immediately (reaped there) and
    /// anything else keeps the tile as a frozen affordance (14.11.10) --
    /// its pipe skipped, its last frame held -- reaped only when the user
    /// closes the leaf. Under Instrument every gone child is a RETAINED
    /// tile (HALCYON-INSTRUMENT 14.6) with a `fate`.
    exit: Option<i32>,
    /// HALCYON-INSTRUMENT 14.6: what became of the child, once gone -- the
    /// header's metadata word and the body's mark (`Tile.fate` mirrors it).
    fate: Fate,
    /// The command line the tile hosts (`tile_command`), kept for a
    /// Restart (14.6: a distinct NEW process in the same leaf).
    argv: Vec<String>,
    /// The tile's program (`tile_name`: `ut` for the shell) -- the strip's
    /// name (HALCYON-VISUAL 4.1).
    program: String,
    /// The working directory the strip's trail last showed: a `cd` moves
    /// the trail with no relayout to repaint it, so the loop compares.
    trail_painted: String,
}

/// What one ingest pass concluded for a tile.
enum Ingested {
    /// Records applied (or a harmless empty wake); the tile is live.
    Live,
    /// `Control::Exit` with this status (interleaved, or at the EOF that
    /// follows it): the tile's program ended. Legacy: a clean one closes
    /// the pane (tmux rule), a non-clean one freezes; Instrument: retained
    /// as `EXIT n` (14.6).
    Ended(i32),
    /// An up-pipe EOF with NO exit reported: the connection went without a
    /// word (14.6 `DISCONNECTED`; legacy: frozen).
    Disconnected,
    /// A `WireError` (an oversize / malformed frame from the crash-isolated
    /// parser): the stream desynced (14.6 `CRASHED`; legacy: frozen).
    Crashed,
}

impl SessionTile {
    /// Spawn a `kaua-term` hosting `argv` (the tile's command line: the
    /// shell, or the leaf's tag -- `tile_command`) for a surface of `size`,
    /// wired to the two pipes. `surf` has that size, or gets its own yet.
    fn spawn(
        leaf: u32,
        surf: Surface,
        size: (u32, u32),
        geom: Geom,
        argv: &[String],
        tag: &str,
        budget: usize,
        place_addr: Option<&str>,
        // The RESOLVED theme's terminal palette (HALCYON-THEME 3.4). The tile
        // is born in it AND the child is told it, from this one value, so the
        // grid and the transcript beside it cannot disagree.
        palette: vt::Palette,
    ) -> Option<SessionTile> {
        let cols = ((size.0 as i32 / geom.cell_w).max(1)) as u16;
        let rows = ((size.1 as i32 / geom.cell_h).max(1)) as u16;
        let sized = (surf.w, surf.h) == size;
        let mut cmd = Command::new("/bin/kaua-term");
        cmd.arg("--interaction");
        // Everything this compositor DECLARES to the tile: the RICH render
        // tier (halcyond rasterizes the transcript, which is what arms a tile
        // shell's zones and a tool's objects -- KAUA-TERM.md R1), and the
        // palette its cells are born in (HALCYON-THEME 3.1 -- the seam ships
        // resolved RGB, so this is the only moment the theme can be chosen).
        // Built by `session_init::tile_argv`, which is host-tested against the
        // parser the child actually runs.
        for a in session_init::tile_argv(kaua_term::cmdline::Tier::Rich, &palette, cols, rows, argv)
        {
            cmd.arg(a);
        }
        // The identity axis stops here whatever the parent holds: a tile's
        // programs never spawn as another principal (login masks it too; this
        // is the second hop's own guard).
        cmd.caps(!libthyla_rs::T_CAP_SET_IDENTITY)
            // The terminal host must be sealed before it can bind an observer.
            // The ordinary application spawned on its slave does not inherit seals.
            .perm(libthyla_rs::T_SPAWN_PERM_SEAL)
            .stdin(Stdio::Piped)
            .stdout(Stdio::Piped)
            .stderr(Stdio::Inherit);
        // I-47 (14.7.2): publish THIS pane's inline-media place address into
        // /env just before the spawn, so the child (and every program it runs)
        // snapshots it via the /env copy-at-spawn -- then remove it, so the
        // compositor's own /env and the NEXT tile's snapshot are unaffected.
        // F3 (I-1): CLEAR any prior value FIRST, unconditionally -- a pane with
        // NO channel (place_addr None, e.g. a CSPRNG short-read) must not
        // inherit a previous pane's token via a failed remove, which would let
        // its `view` place into a DIFFERENT pane. So a no-channel pane's child
        // snapshots an ABSENT env var, never a stale one.
        let _ = libthyla_rs::fs::remove_file(HALCYON_PLACE_ENV_PATH);
        let _ = libthyla_rs::fs::remove_file(HALCYON_INTERACTION_ENV_PATH);
        if let Some(addr) = place_addr {
            if File::create(HALCYON_PLACE_ENV_PATH)
                .and_then(|mut f| f.write_all(addr.as_bytes()))
                .is_err()
            {
                say!("halcyond: could not write {}", HALCYON_PLACE_ENV_PATH);
            } else {
                say!("halcyond: pane leaf={} inline {}", leaf, addr);
            }
        }
        if let Some(addr) = place_addr.filter(|_| cfg!(feature="interaction-qualification")).and_then(|a| a.strip_suffix("/place")) {
            let locator = alloc::format!("{}/interaction", addr);
            if File::create(HALCYON_INTERACTION_ENV_PATH)
                .and_then(|mut f| f.write_all(locator.as_bytes())).is_err() {
                let _ = libthyla_rs::fs::remove_file(HALCYON_INTERACTION_ENV_PATH);
            }
        }
        let spawned = cmd.spawn();
        let _ = libthyla_rs::fs::remove_file(HALCYON_PLACE_ENV_PATH);
        let _ = libthyla_rs::fs::remove_file(HALCYON_INTERACTION_ENV_PATH);
        let mut child = spawned.ok()?;
        let pid = child.pid();
        // Stdio::Piped guarantees both ends, but never leak a spawned kaua-term:
        // Child has no reaping Drop, so a missing end must kill + reap here.
        let (down, up) = match (child.stdin.take(), child.stdout.take()) {
            (Some(d), Some(u)) => (d, u),
            _ => {
                let _ = child.kill();
                let _ = child.wait();
                return None;
            }
        };
        let down_fd = down.as_raw_fd() as i64;
        let up_fd = up.as_raw_fd() as i64;
        say!(
            "halcyond: session tile leaf={} spawned pid={} {}x{} {}",
            leaf,
            pid,
            cols,
            rows,
            argv.join(" ")
        );
        Some(SessionTile {
            leaf,
            surf: Some(surf),
            tag: String::from(tag),
            child,
            _down: down,
            _up: up,
            down_fd,
            up_fd,
            down: DownQueue::new(),
            drop_said: false,
            tile: Tile::with_budget(cols as usize, rows as usize, palette, budget),
            dec: FrameDecoder::new(),
            cols,
            rows,
            dirty: true,
            sized,
            goes: false,
            announces: halcyond::hostbindings::Announces::at_spawn(),
            announced: false,
            #[cfg(feature = "test-mode")]
            objs_said: false,
            #[cfg(feature = "test-mode")]
            sync_said: false,
            #[cfg(feature = "test-mode")]
            sync_late_said: false,
            #[cfg(feature = "test-mode")]
            sync_cut_said: false,
            #[cfg(feature = "test-mode")]
            lat_key_ns: 0,
            #[cfg(feature = "test-mode")]
            lat_echoed: false,
            #[cfg(feature = "test-mode")]
            lat_out: false,
            #[cfg(feature = "test-mode")]
            lat_took: false,
            #[cfg(feature = "test-mode")]
            lat_legs: halcyond::latency::Legs::default(),
            program: tile_name(tag, argv),
            trail_painted: String::new(),
            turns: Turns::new(),
            asked: false,
            note: None,
            scroll_up: 0,
            exit: None,
            fate: Fate::Live,
            argv: argv.to_vec(),
        })
    }

    /// Mark the tile retained with `fate` (14.6): the child is killed and
    /// reaped if it can be (a gone child costs one non-blocking wait), the
    /// pipe drops out of the poll set (`exit`), the body repaints with its
    /// state mark and no caret, the header's metadata says the word.
    fn retain(&mut self, fate: Fate, code: i32) {
        self.exit = Some(code);
        self.fate = fate;
        self.tile.fate = fate;
        self.dirty = true;
        let _ = self.child.kill();
        let _ = self.child.try_wait();
    }

    /// Take the surface and the command line out of a retained tile for a
    /// Restart (14.6): the terminal is hung up and reaped (killed past the
    /// grace); the surface stays live, so the leaf keeps its place, its
    /// weight and its frame.
    fn into_parts(self) -> (Option<Surface>, Vec<String>, String) {
        let SessionTile {
            surf,
            argv,
            tag,
            mut child,
            _down,
            leaf,
            ..
        } = self;
        drop(_down);
        end_terminal(&mut child, leaf);
        (surf, argv, tag)
    }

    /// The surface's size in pixels; 0 while the compositor is gone, when
    /// nothing is laid out or painted.
    fn surf_w(&self) -> i32 {
        self.surf.as_ref().map_or(0, |s| s.w as i32)
    }

    fn surf_h(&self) -> i32 {
        self.surf.as_ref().map_or(0, |s| s.h as i32)
    }

    /// Whether the tile has pixels to paint into.
    fn drawable(&self) -> bool {
        self.sized && self.surf.as_ref().is_some_and(|s| s.is_drawable())
    }

    /// Whether the tile's surface takes input.
    fn ready(&self) -> bool {
        self.sized && self.surf.as_ref().is_some_and(|s| s.is_ready())
    }

    /// What the tile shows to who types at it.
    fn sight(&self) -> Sight {
        match (self.ready(), self.drawable()) {
            (true, _) => Sight::Shown,
            (false, true) => Sight::Due,
            (false, false) => Sight::Nothing,
        }
    }

    /// Whether `e` is a key that was typed before the picture it is for: it is read behind that. A
    /// key let go of is nothing to anybody here, and takes no room.
    fn early(&self, e: &tapestry::Event) -> bool {
        e.kind == TEV_KEY && e.value != 0 && self.sight() == Sight::Due
    }

    /// The wheel over the tile (+1 = up): the view goes through the history
    /// and stays there until a key goes to the program. The caret of an inspection
    /// goes along, or it would pull the view back. A program that has the whole
    /// screen shows no history.
    fn wheel(&mut self, delta: i32, gs: &GlyphSource) {
        let reads = self.tile.insp().is_some();
        if !reads && !self.tile.holds_normal_frame() {
            return;
        }
        let rows = delta.saturating_mul(WHEEL_ROWS);
        let to = self.scroll_up.saturating_add(rows.saturating_mul(gs.mono_cell().1)).max(0);
        if to == self.scroll_up {
            return;
        }
        if reads {
            self.tile.view_moved();
            self.turns.owes(Turn::Wheel);
        }
        if self.scroll_up == 0 {
            self.tile.at_the_end();
        }
        self.scroll_up = to;
        self.dirty = true;
    }

    /// Whether `e` waits for the next frame, which is to show what came before
    /// it. Where no picture is shown nothing waits here: see `Turns::waits`.
    fn waits(&self, e: &tapestry::Event) -> bool {
        let sight = self.sight();
        if sight != Sight::Shown {
            return false;
        }
        let Some(i) = self.tile.insp() else {
            // A press behind the key that ended an inspection is on what comes then.
            return e.kind == TEV_PTR_BTN && e.code == BTN_LEFT && e.value == 1 && self.turns.waits(Turn::Place, sight);
        };
        self.turns.waits(match e.kind {
            TEV_SCROLL => Turn::Wheel,
            TEV_KEY if opens(e) && i.asking().is_none() => Turn::Place,
            TEV_KEY => Turn::Key,
            _ => return false,
        }, sight)
    }

    /// The surface is gone, and with it what came on it and still waits. No
    /// release comes from the compositor that saw the press.
    fn drop_surface(&mut self) {
        self.surf = None;
        self.goes = false;
        self.turns = Turns::new();
        self.asked = false;
        self.tile.let_go();
    }

    /// Whether nothing of the tile's is read for now: a search looks for its end, and the keys typed
    /// behind it begin there, or the `inspect` action waits, and those behind it are the reader's.
    fn stands(&self) -> bool {
        self.asked || self.tile.insp().is_some_and(|i| i.keeps_keys_waiting())
    }

    /// Back to the live prompt, and not by a key: what still waits was meant for the reader, not for the
    /// program, and so are the keys behind it that nobody has read.
    fn end_normal(&mut self) {
        let stood = self.stands();
        self.turns.gone(stood);
        self.leave_normal();
    }

    /// Back to the live prompt, re-anchored at the bottom. The keys behind the one that ends an
    /// inspection are for the program.
    fn leave_normal(&mut self) {
        self.tile.leave_inspection();
        self.scroll_up = 0;
        self.dirty = true;
        self.turns.handed_on();
        self.turns.owes(Turn::Key);
        #[cfg(feature = "test-mode")]
        say!("halcyond: session tile leaf={} insert mode", self.leaf);
    }

    /// Begin an inspection, or say that there is no memory for one.
    fn begin(&mut self) {
        if self.tile.inspect() {
            self.dirty = true;
            // Its first frame takes the caret to the view, as one behind a step of the wheel
            // does: a key waits for that.
            self.turns.owes(Turn::Wheel);
            // A program's own screen has no history over it.
            if self.tile.insp().is_some_and(|i| i.app) {
                self.scroll_up = 0;
            }
            self.say_normal();
        } else {
            self.note = Some(Note::NoMemory);
        }
    }

    /// Say that an inspection began, and over what (test builds).
    fn say_normal(&self) {
        #[cfg(feature = "test-mode")]
        if let Some(i) = self.tile.insp() {
            say!(
                "halcyond: session tile leaf={} normal mode ({} rows)",
                self.leaf,
                i.row_count()
            );
            // The history's share of those rows: what Super+K deletes
            // (the rest is the live grid, which it never touches).
            let (cols, rows) = self.tile.grid.dims();
            say!(
                "halcyond: session tile leaf={} history {} rows over a {}x{} grid",
                self.leaf,
                i.history_rows(),
                cols,
                rows
            );
        }
    }

    /// A key of the transcript (`Tile::modal_key`), the Esc that begins its
    /// inspection among them. The menu it opens, if it does.
    fn normal_input(
        &mut self,
        e: &tapestry::Event,
        rules: &[Rule],
        sheet: &Sheet,
        gs: &mut GlyphSource,
        places: &mut Option<PanePlaceServer>,
    ) -> Option<MenuReq> {
        if self.tile.insp().is_none() {
            // The key that ended an inspection may still be down.
            if e.value == 1 {
                self.begin();
            }
            return None;
        }
        self.dirty = true;
        let (_, cell_h, _) = gs.mono_cell();
        let half = ((self.surf_h() / cell_h) / 2).max(1);
        let act = self
            .tile
            .inspect_key((e.code, e.rune, e.mods, e.value), half, sheet, gs);
        match act {
            Act::Insert => self.leave_normal(),
            Act::Yank | Act::Paste | Act::ClipCopy | Act::ClipPaste => {
                let clipboard = places.as_ref().is_some_and(|p| p.has_clipboard());
                match self.tile.clip(act, clipboard, self.exit.is_none()) {
                    Some(Clip::Copy(text)) => {
                        #[cfg(feature = "test-mode")]
                        say!("halcyond: session tile leaf={} copy of {} bytes", self.leaf, text.len());
                        if !places.as_mut().is_some_and(|p| p.copy(text)) {
                            if let Some(i) = self.tile.insp_mut() {
                                i.taken(false);
                                i.say(Note::NotCopied);
                            }
                        }
                    }
                    Some(Clip::Paste) => {
                        self.leave_normal();
                        let mut rec = Vec::new();
                        encode_input(&Input::Key(paste_key()), &mut rec);
                        let taken = self.queue_key(&rec);
                        #[cfg(feature = "test-mode")]
                        say!("halcyond: session tile leaf={} paste key {}", self.leaf, if taken { "sent" } else { "dropped" });
                        #[cfg(not(feature = "test-mode"))]
                        let _ = taken;
                    }
                    None => {}
                }
            }
            Act::Open => match self.tile.object_at_caret(sheet, gs) {
                Some(_) if !self.runs_verbs() => {}
                Some((run, ty, refv)) => {
                    return Some(MenuReq {
                        model: build_menu(rules, &ty, &refv),
                        ax: run.0,
                        ay: under_run(run.1, run.3, self.surf_h()),
                        run,
                    });
                }
                None => {
                    #[cfg(feature = "test-mode")]
                    say!("halcyond: session tile leaf={} act: no object on the caret's row", self.leaf);
                }
            },
            #[cfg(feature = "test-mode")]
            Act::Move(Motion::NextObject | Motion::PrevObject, _) => {
                if let Some((i, sb)) = self.tile.reads() {
                    let begins = i.on_objects_start(sb);
                    match i.object(sb).filter(|_| begins) {
                        Some((_, _, ty, refv)) => say!(
                            "halcyond: session tile leaf={} object -> row {} {} {}",
                            self.leaf,
                            i.caret().0,
                            ty,
                            refv
                        ),
                        None => say!(
                            "halcyond: session tile leaf={} no object that way from row {}",
                            self.leaf,
                            i.caret().0
                        ),
                    }
                }
            }
            _ => {}
        }
        None
    }

    /// Whether an object's verb can be run here: it is typed for the reader,
    /// and only a prompt may take it. The bar says so when none is there.
    fn runs_verbs(&mut self) -> bool {
        let runs = self.exit.is_none() && self.tile.at_prompt();
        if !runs {
            self.note = Some(Note::NoRun);
        }
        runs
    }

    /// Whether an event is about what the screen shows while the tile already
    /// holds part of the program's next frame: a press on the text, or the key
    /// that begins an inspection of it. It waits as the paint does. So does one on a page
    /// whose repaint is on its way. Where no picture is shown a press is aimed at nothing, and
    /// would be read before the keys that came early.
    fn too_early(&mut self, e: &tapestry::Event) -> bool {
        if self.sight() != Sight::Shown {
            return false;
        }
        let about = match e.kind {
            TEV_PTR_BTN => e.code == BTN_LEFT && e.value == 1,
            TEV_KEY => self.tile.begins(e.code, e.rune, e.mods, e.value),
            _ => false,
        };
        about
            && (self.unsettled()
                || self.exit.is_none() && self.drawable() && self.tile.page.holds(libthyla_rs::time::monotonic_ns()))
    }

    /// Whether the tile holds part of a frame that the screen does not show. A frame that was opened
    /// under an inspection held no paint yet: its bound begins here, and the paint comes at its end.
    fn unsettled(&mut self) -> bool {
        let part = self.exit.is_none() && self.drawable() && self.tile.holds(libthyla_rs::time::monotonic_ns());
        self.dirty |= part;
        part
    }

    /// The `inspect` action, now or as soon as there is a whole frame.
    fn asked(&mut self) {
        self.asked = self.unsettled();
        if !self.asked && self.tile.insp().is_none() {
            self.begin();
        }
    }

    /// The mouse did something to the tile; `was` it inspected before that.
    fn moused(&mut self, was: bool) {
        if self.tile.insp().is_some() {
            self.dirty = true;
            if !was {
                self.say_normal();
            }
        }
    }

    /// The left button went down at the pointer: twice there it selects a
    /// word, three times a line.
    fn press(&mut self, sheet: &Sheet, gs: &mut GlyphSource) {
        let (was, h) = (self.tile.insp().is_some(), self.surf_h());
        self.tile.press(libthyla_rs::time::monotonic_ns(), h, &mut self.scroll_up, sheet, gs);
        self.moused(was);
    }

    /// Take a drag to where the pointer is.
    fn drag(&mut self, sheet: &Sheet, gs: &mut GlyphSource) {
        let (was, h) = (self.tile.insp().is_some(), self.surf_h());
        if self.tile.drag(libthyla_rs::time::monotonic_ns(), h, &mut self.scroll_up, sheet, gs) {
            self.moused(was);
        }
    }

    /// The left button came up. A click on an object opens its verb menu at
    /// the pointer, while the tile has a program to run a verb.
    fn release(&mut self, rules: &[Rule], sheet: &Sheet, gs: &mut GlyphSource) -> Option<MenuReq> {
        let (was, h, at) = (self.tile.insp().is_some(), self.surf_h(), self.tile.pointer_at()?);
        let up = self.tile.release(libthyla_rs::time::monotonic_ns(), h, &mut self.scroll_up, sheet, gs);
        self.moused(was);
        #[cfg(feature = "test-mode")]
        if let (Release::Selected, Some((a, b))) = (&up, self.tile.insp().and_then(|i| i.selection())) {
            say!(
                "halcyond: session tile leaf={} selected row {} column {} to row {} column {}",
                self.leaf,
                a.0,
                a.1,
                b.0,
                b.1
            );
        }
        let object = match up {
            Release::Click(object) => object,
            Release::NoMemory => {
                self.note = Some(Note::NoMemory);
                return None;
            }
            Release::Selected | Release::Nothing => return None,
        };
        let object = object.filter(|_| self.runs_verbs());
        // The receiver's witness (the compositor says nothing for a press it
        // delivers to content).
        #[cfg(feature = "test-mode")]
        say!(
            "halcyond: tile {} click -> {}",
            self.leaf,
            if object.is_some() { "menu" } else { "no run" }
        );
        let (run, ty, refv) = object?;
        self.tile.opened_a_menu();
        let mut model = build_menu(rules, &ty, &refv);
        model.pointer = Pointer::Opener;
        Some(MenuReq { model, ax: at.0, ay: at.1, run })
    }

    /// Re-derive the grid from the surface at `geom`'s cell -- a CONFIGURE,
    /// or a scale change (the cell moved under the same surface): the model
    /// reshapes and the Resize goes down the wire when the grid changed. A
    /// dead tile keeps its last grid (its terminal is gone).
    fn fit_to_surface(&mut self, geom: Geom, wire_out: &mut Vec<u8>) {
        if self.surf.is_none() || !self.sized {
            return;
        }
        self.tile.surface((self.surf_w(), self.surf_h()));
        let nc = ((self.surf_w() / geom.cell_w).max(1)) as u16;
        let nr = ((self.surf_h() / geom.cell_h).max(1)) as u16;
        if (nc != self.cols || nr != self.rows) && self.exit.is_none() {
            self.cols = nc;
            self.rows = nr;
            self.tile.resize(nc as usize, nr as usize);
            wire_out.clear();
            encode_input(&Input::Resize { cols: nc, rows: nr }, wire_out);
            self.queue_resize(wire_out);
            // The resize's witness (test builds): a divider drag reaches a
            // tile as a CONFIGURE, and this is where it becomes the pts
            // winsize (HALCYON-INSTRUMENT 9.2, the existing path).
            #[cfg(feature = "test-mode")]
            say!(
                "halcyond: session tile leaf={} fit {}x{} px -> {} cols {} rows",
                self.leaf,
                self.surf_w(),
                self.surf_h(),
                nc,
                nr
            );
        }
    }

    /// Take a size or a residency the compositor offers, a first time or
    /// again.
    fn take_offer(&mut self, e: &tapestry::Event, geom: Geom, wire_out: &mut Vec<u8>) -> Result<(), TapError> {
        let Some(surf) = self.surf.as_mut() else {
            return Err(TapError::Closed);
        };
        let has_size = if e.kind == TEV_STORAGE {
            surf.handle_storage(e)?
        } else {
            surf.handle_configure(e)?;
            true
        };
        if has_size {
            self.sized = true;
            self.fit_to_surface(geom, wire_out);
        }
        // A press that waits was aimed at the old picture.
        self.turns.forget(|e| e.kind == TEV_PTR_BTN);
        self.dirty = true;
        // A synchronized frame's hold is cut short (HALCYON 14.3): the slots
        // are new or suspect, and the program redraws anyway.
        self.tile.hold.cut();
        #[cfg(feature = "test-mode")]
        if e.kind == TEV_STORAGE {
            say!("halcyond: tile {} pixels {}", self.leaf, if self.drawable() { "resident" } else { "dormant" });
        }
        Ok(())
    }

    /// What came of an offer it took, or could not.
    fn answer(&self, e: &tapestry::Event, took: &Result<(), TapError>) -> Answer {
        let Some(s) = self.surf.as_ref() else { return Answer::Over };
        offers::answer(e, took, self.drawable(), (s.w, s.h), |w, h| s.needs(w, h))
    }

    /// Render + present the tile if dirty. A failed present is returned (the
    /// caller counts failures globally; `Gone` says the compositor died).
    fn render_if_dirty(
        &mut self,
        cart: &mut cartoon::Cartoon,
        gs: &mut GlyphSource,
        sheet: &Sheet,
    ) -> Result<(), TapError> {
        if !self.dirty || !self.drawable() {
            return Ok(()); // retain semantic dirtiness while pixels are absent
        }
        self.dirty = false;
        self.turns.painted();
        let (sw, sh) = (self.surf_w() as usize, self.surf_h() as usize);
        let Some(surf) = self.surf.as_mut() else {
            return Ok(());
        };
        let mut to = cartoon::Canvas::onto(cart, surf.pixels(), sw);
        self.tile.render_onto(&mut to, sw, sh, gs, sheet, &mut self.scroll_up);
        #[cfg(feature = "test-mode")]
        {
            self.lat_legs.rendered = libthyla_rs::time::monotonic_ns();
        }
        let presented = surf.present(None);
        if presented.is_err() {
            // A dropped frame, never death (#31); re-render next pass.
            self.dirty = true;
        }
        presented
    }

    /// The tile's paint reached the screen: whatever its synchronized frame
    /// held is shown, and the next paint it defers starts a new bound.
    fn painted(&mut self) {
        let held = self.tile.hold.painted();
        // Test builds: the premise the device leg measures -- a frame's
        // records spanned reads, so without the hold a torn screen showed.
        #[cfg(feature = "test-mode")]
        match held {
            vt::Held::UntilClose(n) if !self.sync_said => {
                self.sync_said = true;
                say!(
                    "halcyond: session tile leaf={} synchronized frame shown ({} paint(s) held)",
                    self.leaf,
                    n
                );
            }
            vt::Held::UntilTimeout(n) if !self.sync_late_said => {
                self.sync_late_said = true;
                say!(
                    "halcyond: session tile leaf={} synchronized frame abandoned at its bound ({} paint(s) held)",
                    self.leaf,
                    n
                );
            }
            vt::Held::Cut(n) if !self.sync_cut_said => {
                self.sync_cut_said = true;
                say!(
                    "halcyond: session tile leaf={} synchronized frame cut short ({} paint(s) held)",
                    self.leaf,
                    n
                );
            }
            _ => {}
        }
        #[cfg(not(feature = "test-mode"))]
        let _ = held;
    }

    /// Drain one wake's worth of records from the up-pipe into the tile.
    fn ingest(&mut self, buf: &mut [u8], places: &mut Option<PanePlaceServer>) -> Ingested {
        // SAFETY: SVC wrapper over the caller's stack buffer.
        let n = unsafe { t_read(self.up_fd, buf.as_mut_ptr(), buf.len()) };
        if n <= 0 {
            // EOF. If the child already reported a clean exit we handled it;
            // an unexpected EOF (no Exit record) is an abnormal death.
            return match self.tile.exited() {
                Some(c) => Ingested::Ended(c),
                None => Ingested::Disconnected,
            };
        }
        self.dec.push(&buf[..n as usize]);
        loop {
            match self.dec.next_frame() {
                Some(Ok((tag, payload))) => match parse_record(tag, &payload) {
                    Ok(rec) => {
                        if let Record::Control(kaua_term::Control::TerminalBinding(id)) = rec {
                            // A sealed host announces once at spawn and once per Rebind
                            // (vote M101). Kernel observer validation follows; this
                            // locator alone never registers a controller.
                            if !self.announces.take() { return Ingested::Crashed; }
                            self.announced = true;
                            // A tile between panes has none to bind on: it is
                            // asked again once it has.
                            if relayout::is_waiting(self.leaf) { continue; }
                            // No compositor I/O on the UI owner. The executor validates
                            // this exact route and kernel binding on its ordered lane.
                            if let Some(p) = places.as_mut() {
                                if !p.bind_host(self.leaf, self.child.pid() as u32, id) {
                                    // A pane may legitimately have no media route
                                    // (e.g. token allocation refused). Keep its terminal;
                                    // only interaction registration is unavailable.
                                    say!("halcyond: terminal interaction unavailable leaf={}", self.leaf);
                                }
                            }
                            continue;
                        }
                        #[cfg(feature = "test-mode")]
                        match &rec {
                            Record::Mode(ScreenMode::AltScreen) => {
                                say!("halcyond: session tile leaf={} screenmode -> AltScreen", self.leaf)
                            }
                            Record::Mode(ScreenMode::Normal) => {
                                say!("halcyond: session tile leaf={} screenmode -> Normal", self.leaf)
                            }
                            _ => {}
                        }
                        self.tile.apply(rec);
                        self.dirty = true;
                    }
                    // A malformed record from the untrusted parser: desync.
                    Err(_) => return Ingested::Crashed,
                },
                // An oversize frame: unrecoverable stream desync.
                Some(Err(_)) => return Ingested::Crashed,
                None => break,
            }
        }
        // Test builds: the first time this tile's transcript holds a Beacon
        // object, say so -- the witness that a tagged program's rich frames
        // reached the renderer's model (the welcome's tour, a menu-run `ls`).
        #[cfg(feature = "test-mode")]
        if !self.objs_said {
            let sb = &self.tile.scrollback;
            let n = sb.open_block().objs.len()
                + sb.frozen_blocks()
                    .iter()
                    .map(|b| b.objs.len())
                    .sum::<usize>();
            if n > 0 {
                self.objs_said = true;
                say!(
                    "halcyond: session tile leaf={} presents objs ({})",
                    self.leaf,
                    n
                );
            }
        }
        // An exit arrived interleaved in the record stream.
        match self.tile.exited() {
            Some(c) => Ingested::Ended(c),
            None => Ingested::Live,
        }
    }

    /// Kill + reap the child so it never lingers as a zombie, then let the
    /// Queue an encoded key record for the tile's kaua-term (delivered by
    /// `drain_down`). Bounded: past the cap the NEWEST keys drop, said once.
    /// Whether the queue took it.
    fn queue_key(&mut self, bytes: &[u8]) -> bool {
        let taken = self.down.push_key(bytes);
        if !taken && !self.drop_said {
            self.drop_said = true;
            say!("halcyond: session tile input dropped (its terminal is not draining)");
        }
        taken
    }

    /// Queue the geometry record: never dropped, delivered before any
    /// further key (see `DownQueue`).
    fn queue_resize(&mut self, bytes: &[u8]) {
        self.down.push_resize(bytes);
    }

    /// HALCYON-INSTRUMENT 9.4 (I-7): tell the tile's pts host the new
    /// palette; never dropped, ahead of keys (like the geometry record).
    fn queue_palette(&mut self, bytes: &[u8]) {
        self.down.push_palette(bytes);
    }

    /// Vote M101: ask the tile's pts host to bind afresh after a compositor
    /// restart; each Rebind queued is one more announcement accepted.
    fn queue_rebind(&mut self) {
        let mut rec = Vec::new();
        encode_input(&Input::Rebind, &mut rec);
        if self.down.push_rebind(&rec) {
            self.announces.asked();
        }
    }

    /// Deliver queued input without ever blocking the compositor: natives
    /// cannot mark a pipe non-blocking, and a whole-key write that does not
    /// fit the ring parks the writer -- but POLLOUT means at least one free
    /// byte and this thread is the pipe's only writer, so a one-byte write
    /// after a ready POLLOUT can never block. Stops at the first "no room".
    fn drain_down(&mut self) {
        while let Some(b) = self.down.next_byte() {
            let mut pfd = [TPollFd {
                fd: self.down_fd as i32,
                events: T_POLLOUT,
                revents: 0,
            }];
            // SAFETY: SVC wrapper over this thread's own array.
            if unsafe { t_poll(pfd.as_mut_ptr(), 1, 0) } <= 0 || pfd[0].revents & T_POLLOUT == 0 {
                break;
            }
            let byte = [b];
            // SAFETY: SVC wrapper over this thread's own buffer, one byte.
            let w = unsafe { t_write(self.down_fd, byte.as_ptr(), 1) };
            if w <= 0 {
                break;
            }
            self.down.advance();
        }
    }

    /// Hang the terminal up: its down channel closes and its surface goes
    /// (Surface::drop says `destroy`). The caller reaps it (`reap_dying`).
    fn hang_up(self, now_ns: u64) -> Dying {
        let SessionTile { child, _down, _up, surf, leaf, .. } = self;
        drop(_down);
        drop(surf);
        Dying { child, leaf, _up, since: now_ns }
    }
}

/// A terminal hung up and not yet reaped. The session runs on meanwhile: a
/// wait of the grace's length would outlast the grace the kernel gives a dead
/// compositor's mappings.
struct Dying {
    child: Child,
    leaf: u32,
    /// Its output end stays open, so that it can finish.
    _up: File,
    since: u64,
}

/// Reap the terminals that have exited, and kill those past the grace.
fn reap_dying(dying: &mut Vec<Dying>) {
    dying.retain_mut(|d| {
        let ms = libthyla_rs::time::monotonic_ns().saturating_sub(d.since) / 1_000_000;
        match d.child.try_wait() {
            Ok(Some(_)) | Err(_) => {
                #[cfg(feature = "test-mode")]
                say!("halcyond: tile {} hung up ({} ms)", d.leaf, ms);
                false
            }
            Ok(None) if ms >= TEARDOWN_GRACE_MS => {
                let _ = d.child.kill();
                let _ = d.child.wait();
                say!("halcyond: tile {} killed after the hangup grace", d.leaf);
                false
            }
            Ok(None) => true,
        }
    });
}

/// The teardown's grace: on the down channel's EOF the kaua-term hangs its
/// program up and exits by itself once it has REAPED it (the program's
/// zombie is its parent's to collect, never joey's -- an orphaned zombie
/// keeps its namespace, the user's home mount, until init reaps it, and init
/// cannot while login waits on the session: the logout stall measured at
/// I-4, the r1 B-F4 finding). A program of the shell's that holds the pts does
/// not hold the terminal up. Past the grace the kill is the fallback, for a
/// shell that does not come down (it hangs in its last close).
const TEARDOWN_GRACE_MS: u64 = 2_000;
const TEARDOWN_POLL_MS: u64 = 25;

/// Hang up: `down` is already closed by the caller. Wait for the terminal
/// to exit within the grace, else kill it; reaped either way.
fn end_terminal(child: &mut Child, leaf: u32) {
    let mut waited = 0u64;
    loop {
        match child.try_wait() {
            Ok(Some(_)) | Err(_) => {
                #[cfg(feature = "test-mode")]
                say!("halcyond: tile {} hung up ({} ms)", leaf, waited);
                return;
            }
            Ok(None) => {}
        }
        if waited >= TEARDOWN_GRACE_MS {
            break;
        }
        let _ = sleep(Duration::from_millis(TEARDOWN_POLL_MS));
        waited += TEARDOWN_POLL_MS;
    }
    let _ = child.kill();
    let _ = child.wait();
    say!("halcyond: tile {} killed after the hangup grace", leaf);
}

/// The session's user name for `/srv/halcyon-<user>` (I-47, 14.7.2), from the
/// `/env/USER` login seeds. None -> no per-user place service (inline media
/// unavailable, a clean degrade). Validated to a safe path component as
/// defense-in-depth even though login is trusted.
fn session_user() -> Option<String> {
    let raw = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, "/env/USER")?;
    let u = raw.trim();
    halcyond::user_ok(u).then(|| String::from(u))
}

/// A fresh unguessable per-pane token from the kernel CSPRNG (I-47, 14.7.2).
/// Zero on failure -- the caller treats zero as "no channel" and skips the
/// /env write, so a pane simply has no inline media rather than a weak token.
fn mint_place_token() -> u128 {
    let mut b = [0u8; 16];
    let n = unsafe { t_getrandom(b.as_mut_ptr(), b.len(), 0) };
    if n != b.len() as i64 {
        return 0;
    }
    u128::from_le_bytes(b)
}

/// The per-image pixel cap for the session place channel (I-47, 14.7.2): the
/// 64 MiB working-budget residual after the shared 32 MiB scrollback budget, the ~10 MiB
/// baseline, and the display-scaled atlas, DIVIDED by the server's MAX_CONNS so
/// the aggregate of all in-flight transfers still fits the residual (8 bytes/px
/// peak: the accumulator + its completion Vec). `ImageLimits::of` holds it to
/// [PLACE_MIN_PIXELS, PLACE_MAX_PIXELS_HARD]. Mirrors main.rs `place_cap_for`,
/// divided for the multi-connection session service.
fn place_residual(gs: &GlyphSource) -> u64 {
    const BUDGET: u64 = 64 * 1024 * 1024;
    const TRANSCRIPT_RESERVE: u64 = SESSION_SCROLLBACK_BUDGET as u64;
    const BASELINE_RESERVE: u64 = 10 * 1024 * 1024;
    const ATLAS_PAGE_BYTES: u64 = 512 * 512;
    let atlas = gs.evict_pages() as u64 * ATLAS_PAGE_BYTES;
    BUDGET.saturating_sub(TRANSCRIPT_RESERVE + BASELINE_RESERVE + atlas
        + (libthyla_rs::service_worker::STACK_BYTES + libthyla_rs::service_worker::GUARD_BYTES + if cfg!(feature="interaction-qualification") { halcyond::servicepool::WORKING_RESERVE as u64 } else { 64 * 1024 }))
}

/// The pixels an image may have now. The panes keep it in what they have for images, `kept`, and it is
/// not to take the room that the ballast is laid in, which is not in `room`. No `room`: there is no ballast.
fn place_limits(gs: &GlyphSource, kept: u64, room: Option<u64>) -> halcyond::inlineaccum::ImageLimits {
    use crate::paneplace::{MAX_CONNS, PLACE_MAX_PIXELS_HARD, PLACE_MIN_PIXELS};
    let conns = MAX_CONNS as u64;
    let share = place_residual(gs) / (8 * conns);
    halcyond::inlineaccum::ImageLimits::of(share, kept, room, conns, PLACE_MIN_PIXELS, PLACE_MAX_PIXELS_HARD)
}

/// Mint + register a pane's inline-media channel (I-47, 14.7.2): a fresh token
/// bound to `leaf` in the place server, and the `/env/HALCYON_PLACE` address
/// its programs open. `(0, None)` when no server/user (inline media off) or the
/// CSPRNG failed -- the caller then spawns the tile with no channel.
fn pane_channel(places: &mut Option<PanePlaceServer>, leaf: u32) -> Option<String> {
    let p = places.as_mut()?;
    let token = mint_place_token();
    if token == 0 {
        return None;
    }
    if !p.register(token, leaf) { return None; }
    Some(p.place_address(token))
}

/// Bring the tile set in line with the layout: spawn tiles for new empty leaves
/// we own (claim-gated). It ends none: only a tile's surface says that its pane
/// is gone. `closed` is the permanent respawn guard; `opened` holds the fresh
/// panes the placard's Open shell asked to fill (`plan_tiles`); `not_ours` those
/// that gave no claim. Returns the layout it read, the session's copy of the
/// workspace on screen (vote M99).
fn reconcile(
    ring: &EventRing,
    troot: i64,
    tiles: &mut BTreeMap<u32, SessionTile>,
    closed: &mut BTreeSet<u32>,
    opened: &BTreeSet<u32>,
    geom: Geom,
    home: Option<&str>,
    places: &mut Option<PanePlaceServer>,
    sheet: &Sheet,
    status: &mut statusset::StatusBar,
    relief: &mut Relief<Ask>,
    not_ours: &mut BTreeSet<u32>,
) -> Option<String> {
    let layout = read_file(troot, "layout")?;
    let leaves = parse_leaves_all(&layout);
    not_ours.retain(|&id| leaves.iter().any(|l| l.id == id));
    let have: Vec<u32> = tiles.keys().copied().collect();
    let closed_v: Vec<u32> = closed.iter().copied().collect();
    let opened_v: Vec<u32> = opened.iter().copied().collect();
    // A tile of ours that is not in the layout stands: on another workspace, or its
    // surface has yet to say what became of its pane.
    let create = plan_tiles(&leaves, &have, &closed_v, &opened_v);
    // One that waits is asked for by the looks, for the size its pane has now;
    // one whose pane went, was filled or is hidden waits no more.
    relief.keep(|leaf, ask| !matches!(ask, Ask::Open) || create.contains(&leaf));
    for leaf in create {
        let now = libthyla_rs::time::monotonic_ns();
        if relief.waiting().any(|(pane, _)| pane == leaf) {
            let (w, h) = leaf_size(troot, leaf, geom, sheet);
            relief.needs(leaf, ring.needs(Leaves::Most, w, h), now);
        } else if let Err(need) =
            open_tile(ring, troot, leaf, tiles, closed, not_ours, geom, home, places, sheet, status)
        {
            say!("halcyond: pane {} waits for memory to open its terminal", leaf);
            relief.refused(leaf, Ask::Open, need, now);
        }
    }
    // Every tile's share of the ONE scrollback budget follows the tile count.
    let share = SESSION_SCROLLBACK_BUDGET / tiles.len().max(1);
    for t in tiles.values_mut() {
        t.tile.set_content_budget(share);
    }
    Some(layout)
}

/// Open a terminal in the empty pane `leaf`: its surface, and in that its
/// program. `Err` when there was no memory for the pixels, for which this much
/// room is needed: nothing was opened and the pane stands. All else is dealt
/// with here.
///
/// The room is looked at before the claim is minted: a claim reserves its pane, and
/// a workspace with one in it does not vanish when it is left. A pane that gave no
/// claim before has to give one first: nobody waits for what another will fill.
///
/// With no tile left the display is not the session's alone, and the pane has the
/// size it has beside what came forward. So its first pixels hold the place only,
/// and the size the pane then gets is asked for with nothing else held.
fn open_tile(
    ring: &EventRing,
    troot: i64,
    leaf: u32,
    tiles: &mut BTreeMap<u32, SessionTile>,
    closed: &mut BTreeSet<u32>,
    not_ours: &mut BTreeSet<u32>,
    geom: Geom,
    home: Option<&str>,
    places: &mut Option<PanePlaceServer>,
    sheet: &Sheet,
    status: &mut statusset::StatusBar,
) -> Result<(), u64> {
    let (w, h) = leaf_size(troot, leaf, geom, sheet);
    if !ring.has_room(w, h) {
        if !may_be_ours(troot, leaf) || not_ours.contains(&leaf) && mint_claim(troot, leaf).is_none() {
            return Ok(());
        }
        not_ours.remove(&leaf);
        return Err(ring.needs(Leaves::Most, w, h));
    }
    // The claim IS the owner+emptiness authority: a leaf that is not ours
    // (or already taken) fails here and is skipped.
    let Some(token) = mint_claim(troot, leaf) else {
        not_ours.insert(leaf);
        return Ok(());
    };
    not_ours.remove(&leaf);
    // H-4d: the leaf's tag is the tile's command line (a restore tool
    // names the leaves it builds and leaves them to us); empty = the
    // shell. Read AFTER the mint: the mint is the ownership proof, and a
    // tag written before the tool's conn went is what the mint's
    // reservation guaranteed we did not race.
    let tag = read_file(troot, &format!("pane/{}/tag", leaf)).unwrap_or_default();
    let argv = tile_command(tag.trim_end_matches('\n'), home);
    let (first_w, first_h) = if tiles.is_empty() { (UNSIZED, UNSIZED) } else { (w, h) };
    let surf = match Surface::open_storage_claim_on(ring, first_w, first_h, token) {
        Ok(s) => s,
        Err(TapError::NoRoom) => return Err(ring.needs(Leaves::Most, w, h)),
        Err(e) => {
            say!("halcyond: session tile leaf={} refused {:?} -- closing", leaf, e);
            refuse_tile(troot, closed, status, leaf, "display resources unavailable");
            return Ok(());
        }
    };
    let budget = SESSION_SCROLLBACK_BUDGET / (tiles.len() + 1);
    // I-47 (14.7.2): mint + register this pane's inline-media channel and
    // pass its /env address to the spawn (child snapshots it).
    let place_addr = pane_channel(places, leaf);
    match SessionTile::spawn(
        leaf,
        surf,
        (w, h),
        geom,
        &argv,
        tag.trim_end_matches('\n'),
        budget,
        place_addr.as_deref(),
        sheet.theme.terminal,
    ) {
        Some(t) => {
            tiles.insert(leaf, t);
        }
        None => {
            // The token was registered; the tile never lived -- drop the
            // route so a stale token cannot resolve.
            if let Some(p) = places.as_mut() {
                p.unregister_leaf(leaf);
            }
            say!("halcyond: session tile leaf={} spawn failed -- closing", leaf);
            refuse_tile(troot, closed, status, leaf, "its program did not start");
        }
    }
    Ok(())
}

/// A leaf no terminal can be had for must not stay empty and focused with the
/// keyboard routed into it: say so once and close it. Like any closed leaf it is
/// not filled again unasked, also when the verb is refused.
fn refuse_tile(troot: i64, closed: &mut BTreeSet<u32>, status: &mut statusset::StatusBar, leaf: u32, why: &str) {
    closed.insert(leaf);
    status.notify(&format!("Cannot open terminal: {}", why), true);
    layout_verb(troot, &format!("close {}", leaf));
}

/// HALCYON-THEME 3.4: push our RESOLVED theme to the compositor, so the
/// chrome it paints and the content we paint are the same theme.
///
/// Only a DECLARED session may: the verb is seat-gated exactly like `scale`.
/// And only a push can carry it -- the user's theme file lives in the user's
/// home, which tapestryd is not entitled to read, so the compositor would
/// otherwise be stuck on the system file while the pane inside it was
/// something else.
///
/// A refusal is SAID, never silently absorbed: the visible result would be a
/// pane in one theme inside chrome in another, and the operator deserves to
/// know which half failed.
/// `pub(crate)` so the CONSOLE renderer uses this one too. It had its own
/// inline version with no `Busy` arm at all, so a push landing in a service
/// pass whose four-verb layout budget was already spent got exactly one
/// attempt and gave up for the life of the boot -- and the console's push is
/// the LOAD-BEARING one, since tapestryd comes up before the pool it would
/// read the theme file from is mounted. One implementation, both renderers.
pub(crate) fn push_theme(ring: &EventRing, bundle: &libhalcyon::instrument::Bundle) -> bool {
    let cmd = format!("theme {}", libhalcyon::theme::to_wire(bundle));
    for _ in 0..VERB_RETRIES {
        match ring.global_ctl(&cmd) {
            Ok(()) => {
                say!("halcyond: theme pushed to the compositor");
                return true;
            }
            Err(TapError::Busy) => {
                let _ = sleep(Duration::from_millis(VERB_NAP_MS));
            }
            Err(e) => {
                say!(
                    "halcyond: theme push refused ({:?}) -- the chrome keeps its own",
                    e
                );
                return false;
            }
        }
    }
    say!("halcyond: theme push kept busy -- the chrome keeps its own");
    false
}

/// HALCYON-INSTRUMENT 9.4 (I-7): the picker's registry -- every
/// `/lib/halcyon/themes/*.toml` that loads as an Instrument theme, as a
/// `PickerTheme` (id, name, tagline, group, rank; the four miniature colours
/// = the theme's own desktop / open / structure / amber). A file that fails
/// to load, or is a legacy-schema theme, is skipped. Read at every open (13
/// small files), so a theme dropped in appears without a restart.
pub(crate) fn read_gallery() -> Vec<halcyond::picker::PickerTheme> {
    let mut out = Vec::new();
    let rd = match fs::read_dir(instrument::GALLERY_DIR) {
        Ok(rd) => rd,
        Err(_) => return out,
    };
    for ent in rd.flatten() {
        let name = ent.file_name();
        // The preview set must equal the committable set: require the stem to be
        // a gallery id (gallery_bundle re-validates the same at commit), which
        // also holds the dirent name to a single path component -- a hostile 9P
        // server bound over the gallery dir cannot inject a "../" name here
        // (defense in depth; halcyond has only the user's own authority).
        let Some(stem) = name.strip_suffix(".toml") else {
            continue;
        };
        if !instrument::is_gallery_id(stem) {
            continue;
        }
        let mut path = String::from(instrument::GALLERY_DIR);
        path.push('/');
        path.push_str(name);
        let Some(text) = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, &path) else {
            continue;
        };
        if let Ok(instrument::LoadedAny::Instrument(l)) = theme::load(&text) {
            out.push(halcyond::picker::PickerTheme {
                id: l.id,
                name: l.name,
                tagline: l.tagline,
                group: l.group,
                rank: l.rank,
                pv_bg: l.theme.desktop,
                pv_pane: l.theme.open,
                pv_rule: l.theme.structure,
                pv_signal: l.theme.amber,
            });
        }
    }
    out
}

/// The resolved bundle for a gallery id under `profile` (9.4's commit): read
/// the gallery file, load it, project to the profile. `(bundle, name)`, or
/// None (the id names no loadable gallery file).
pub(crate) fn gallery_bundle(id: &str, profile: instrument::Profile) -> Option<(instrument::Bundle, String)> {
    let path = instrument::gallery_path(id)?;
    let text = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, &path)?;
    let any = theme::load(&text).ok()?;
    let name = String::from(any.name());
    Some((any.bundle(profile), name))
}

/// Durable-write a choice's word to `$HOME/lib/halcyon/<file>` (9.4), `theme` or `keymap`: mkdir
/// -p the two components, then the swap. False on any failure -- the choice is
/// in force either way; only its persistence failed.
fn write_user_pick(home: Option<&str>, file: &str, word: &str) -> bool {
    let Some(home) = home else { return false };
    let base = alloc::format!("{}/lib", home.trim_end_matches('/'));
    let dir = alloc::format!("{}/halcyon", base);
    for d in [&base, &dir] {
        match fs::create_dir(d) {
            Ok(()) => {}
            Err(e) if e == libthyla_rs::err::Error::Exists => {}
            Err(_) => return false,
        }
    }
    let path = alloc::format!("{}/{}", dir, file);
    let tmp = alloc::format!("{}.tmp", path);
    match File::create(&tmp) {
        Ok(f) => fs::install(f, &tmp, &path, word.as_bytes()).is_ok(),
        Err(_) => false,
    }
}

/// HALCYON-SCALE 6: the scale this session states at its start, written
/// once as the gated `scale` verb (retried through the per-pass verb
/// budget): the user's `/env/HALCYON_SCALE` when it holds one of the five
/// values, `scale auto` otherwise. Sent whatever the word, as the motion
/// verb is: an override is the seat's and stands until it is replaced or
/// put down, so a session that said nothing would begin at the scale the
/// one before it left. Refused (the seat is not ours): said -- the
/// compositor's own scale stands.
fn request_env_scale(ring: &EventRing) {
    let text = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, HALCYON_SCALE_ENV_PATH);
    let (arg, why) = match scale::stated(text.as_deref()) {
        scale::Stated::Pct(p) => (format!("{}", p), "set"),
        scale::Stated::Auto if text.is_none() => (String::from("auto"), "absent"),
        scale::Stated::Auto => (String::from("auto"), "set"),
        scale::Stated::Unknown => {
            say!(
                "halcyond: {} ignored: {:?} is not one of 100/125/150/175/200 or auto",
                HALCYON_SCALE_ENV_PATH,
                text.as_deref().unwrap_or("").trim()
            );
            (String::from("auto"), "ignored")
        }
    };
    request_scale(ring, &arg, &format!("{} {}", HALCYON_SCALE_ENV_PATH, why));
}

/// The gated `scale` verb; `why` says where the value came from.
fn request_scale(ring: &EventRing, arg: &str, why: &str) {
    request(ring, &format!("scale {}", arg), why);
}

/// The keyboard's layout by the gated `keymap` verb (TAPESTRY 18.4): what the menu sent or a person's
/// file holds. True when it is in force from here on, on the trusted screen too.
fn request_keymap(ring: &EventRing, choice: &str, why: &str) -> bool {
    request(ring, &format!("{}{}", keymap::VERB, choice), why)
}

/// A gated verb of the seat's, retried through the per-pass verb budget; whether it was taken.
fn request(ring: &EventRing, cmd: &str, why: &str) -> bool {
    for _ in 0..VERB_RETRIES {
        match ring.global_ctl(cmd) {
            Ok(()) => {
                say!("halcyond: {} requested ({})", cmd, why);
                return true;
            }
            Err(TapError::Busy) => {
                let _ = sleep(Duration::from_millis(VERB_NAP_MS));
            }
            Err(e) => {
                say!("halcyond: {} refused {:?} ({})", cmd, e, why);
                return false;
            }
        }
    }
    say!("halcyond: {} not admitted (budget) ({})", cmd, why);
    false
}

/// Forward the motion preference to the compositor as the gated `motion`
/// verb (section 10 as amended). The seat-held-while-hosting rule admits it
/// exactly as it admits `scale`; undeclared it would be refused, so the
/// caller gates on `declared` and the compositor's own default (on) stands.
///
/// Sent even when it agrees with that default: the compositor cannot tell
/// "the user asked for motion" from "nobody has said anything yet", and a
/// preference that is only transmitted when it differs is a preference the
/// receiver can never distinguish from silence.
fn request_env_motion(ring: &EventRing, on: bool) {
    let cmd = if on { "motion 1" } else { "motion 0" };
    for _ in 0..VERB_RETRIES {
        match ring.global_ctl(cmd) {
            Ok(()) => {
                say!("halcyond: {} forwarded ({})", cmd, HALCYON_MOTION_ENV_PATH);
                return;
            }
            Err(TapError::Busy) => {
                let _ = sleep(Duration::from_millis(VERB_NAP_MS));
            }
            Err(e) => {
                say!("halcyond: {} refused {:?}", cmd, e);
                return;
            }
        }
    }
    say!("halcyond: {} not admitted (budget)", cmd);
}

/// The motion preference's WORD, said once with the posture it resolves to.
///
/// The word is kept rather than the verdict because `motion::admitted` folds
/// it with a live clock sample, and the clock is the second condition:
/// `monotonic_ns` is fail-soft 0, so a session that cannot read it degrades
/// to 9.5's static caret -- a mode scripture already specifies -- instead of
/// to a caret frozen mid-step, which would read as a hung compositor.
fn env_motion_word() -> Option<String> {
    let word = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, HALCYON_MOTION_ENV_PATH);
    let now = libthyla_rs::time::monotonic_ns();
    // The STATED preference outranks the clock in this message, though both
    // turn motion off: a user who wrote `0` and is then told the clock is
    // unreadable would go hunting a fault they caused on purpose.
    let why = match (word.as_deref().map(str::trim), now) {
        (Some("0"), _) => "=0",
        (_, 0) => "monotonic clock unreadable",
        (None, _) => "absent: on by default since I-8",
        (Some(w), _) if w.is_empty() => "empty: not the opt-out word",
        _ => "set",
    };
    say!(
        "halcyond: motion {} ({} {})",
        if libhalcyon::motion::admitted(word.as_deref(), now) { "on" } else { "off" },
        HALCYON_MOTION_ENV_PATH,
        why
    );
    word
}

/// HALCYON-SCALE 6: the compositor's scale changed (its ctl says a new
/// percent): rebuild the render brain at it -- the Sheet (a new generation,
/// so every layout cache re-lays), the glyph source (the mono bakes for the
/// scale; the atlas regens), the cell geometry, and every tile: its cached
/// heights dropped, its grid re-fitted to its surface at the new cell (a
/// Resize down the wire when it changed), a repaint. The chrome, the status
/// bar and the menu are the caller's (they live beside the tiles).
fn rescale(
    pct: u16,
    display_w: u32,
    sheet: &mut Sheet,
    gs: &mut GlyphSource,
    geom: &mut Geom,
    tiles: &mut BTreeMap<u32, SessionTile>,
    wire_out: &mut Vec<u8>,
) {
    let from = sheet.scale;
    let gen = sheet.gen + 1;
    *sheet = sheet_for(&sheet.bundle(), pct, display_w);
    sheet.gen = gen;
    gs.set_scale(pct);
    gs.set_smooth(sheet.smooth_mem);
    gs.set_kerning(sheet.kerning);
    let (cw, ch, _) = gs.mono_cell();
    geom.cell_w = cw;
    geom.cell_h = ch;
    for t in tiles.values_mut() {
        t.tile.invalidate_heights();
        t.fit_to_surface(*geom, wire_out);
        t.dirty = true;
    }
    say!("halcyond: scale {} -> {} (cell {}x{})", from, pct, cw, ch);
}

/// Connect to tapestryd as the user + take a fullscreen surface (d-2's proven
/// bootstrap, with the console path's bounded connect retry). SQPOLL from the
/// start: the unified poll needs the ring pollable off-thread. Returns whether
/// the display handoff was DECLARED: a refused declaration (the seat held by
/// another principal's live tiles, or a conn without a session principal) is
/// retried through `DECLARE_TRIES` and then tolerated -- the session runs
/// UNDECLARED, its tiles beside the console like any user window. Degraded,
/// but a session; exiting here would hand login a non-zero status and the
/// seat a re-prompt loop.
fn connect() -> Option<(EventRing, Surface, bool)> {
    let mut undeclared_said = false;
    for i in 0..CONNECT_TRIES {
        let r = match new_ring() {
            Ok(r) => r,
            Err(e) => {
                if i == CONNECT_TRIES - 1 {
                    say!("halcyond: FAIL session connect {:?}", e);
                    return None;
                }
                let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
                continue;
            }
        };
        // The display handoff is an explicit act of the session compositor,
        // declared on its own conn BEFORE its first surface hosts: a program
        // merely drawing a window never takes the display from the console.
        let declared = match r.global_ctl("session on") {
            Ok(()) => true,
            Err(e) => {
                if i + 1 < DECLARE_TRIES {
                    let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
                    continue;
                }
                if !undeclared_said {
                    undeclared_said = true;
                    say!(
                        "halcyond: session declare refused {:?} -- running UNDECLARED beside the console",
                        e
                    );
                }
                false
            }
        };
        // A display's size, and as every tile's its pixels go back while it is
        // off screen.
        let first = r.display_dims().ok_or(TapError::Protocol)
            .and_then(|(w, h)| Surface::open_storage_on(&r, w, h));
        match first {
            Ok(s) => {
                // Re-verify now that a surface hosts: between the
                // declaration and this mint the conn held nothing, so an
                // idle re-claimer could take the seat back in that window;
                // a repeat `session on` is idempotent for the holder and a
                // takeover of an idle usurper, and its verdict is the one
                // that describes the session that actually runs.
                let declared = declared && r.global_ctl("session on").is_ok();
                if !declared && !undeclared_said {
                    say!("halcyond: session declaration lost before the first surface -- running UNDECLARED");
                }
                return Some((r, s, declared));
            }
            Err(e) => {
                if i == CONNECT_TRIES - 1 {
                    say!("halcyond: FAIL session connect/create {:?}", e);
                    return None;
                }
                let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
            }
        }
    }
    None
}

/// Find the leaf hosting surface `sid` (our bootstrap root), so the root tile
/// keys on the same leaf id the reconcile diff uses.
fn leaf_hosting(troot: i64, sid: u32) -> Option<u32> {
    let layout = read_file(troot, "layout")?;
    parse_leaves_all(&layout)
        .into_iter()
        .find(|l| l.surface == Some(sid))
        .map(|l| l.id)
}

pub fn run(home: Option<String>) -> i64 {
    let (mut ring, root_surf, mut declared) = match connect() {
        Some(x) => x,
        None => return 1,
    };
    let mut troot = ring.root();

    // The render brain (HALCYON.md 14.12: the per-user compositor REUSES the
    // console render brain) -- ONE mono glyph source + Daylight sheet shared
    // across every tile.
    let mut gs = GlyphSource::new_vendored(512);
    if gs.face_count() != halcyond::raster::VENDORED_FACES {
        say!("halcyond: FAIL vendored face parse");
        return 1;
    }
    // HALCYON-SCALE 6: the scale the session states first -- written as the
    // gated verb only once declared and hosting (the seat-held-while-hosting
    // rule admits it; undeclared it would be refused) -- then the brain at the
    // COMPOSITOR's scale, read off its ctl with the display (re-read on
    // every relayout below). The atlas bound follows the display area.
    if declared {
        request_env_scale(&ring);
    }
    // Read unconditionally -- halcyond's own caret needs it whether or not the
    // declare took -- but FORWARDED only once declared and hosting, which is
    // the only state in which the compositor will accept the verb.
    let motion_word = env_motion_word();
    if declared {
        // The STATED word, not `admitted`'s verdict: the clock conjunct is
        // the reader's, and the compositor's clock is its own frame tick.
        request_env_motion(&ring, libhalcyon::motion::stated(motion_word.as_deref()));
    }
    // A scale the table does not know is kept out of the sheet (r2 B-F11:
    // the /env path validated, the compositor's did not); said once per value.
    let mut scale_refused: Option<u16> = None;
    let mut display = ring.display_info().unwrap_or(DisplayInfo {
        w: root_surf.w,
        h: root_surf.h,
        scale: 100,
    });
    gs.set_scale(display.scale);
    gs.set_display(display.w, display.h);
    // THE ONE PLACE the session resolves its theme (HALCYON-THEME 3.2/3.4):
    // the system file, then the user's own, with the built-in as the floor
    // nothing can remove. Every note is SAID -- a refused theme file that
    // fell back quietly is indistinguishable from one that applied and
    // happened to look the same (4.2).
    // Since I-1 the resolution is a BUNDLE (HALCYON-INSTRUMENT 4.1): the
    // profile word (user, then system), then the theme -- the picker's
    // gallery choice, the user's file, the system's -- in either schema, the
    // other side projected. The pick is a WORD; it becomes a path only once
    // `gallery_path` has accepted it as an id (never `../`, never a slash).
    let under_home = |rel: &str| {
        home.as_deref()
            .map(|h| alloc::format!("{}{}", h.trim_end_matches('/'), rel))
            .and_then(|p| read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, &p))
    };
    // The keyboard's layout that this person chose, before a key is typed in the session. With none the
    // compositor's own stands: a choice ends with the session that made it.
    let kept = under_home(keymap::USER_REL).filter(|_| declared);
    let kept = kept.as_deref().and_then(keymap::kept);
    let mut keymap_asked = kept.filter(|choice| request_keymap(&ring, choice, "kept")).map(String::from);
    let mut keys = keymap::InForce::default();
    let system_profile = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, instrument::SYSTEM_PROFILE_PATH);
    let user_profile = under_home(instrument::USER_PROFILE_REL);
    let user_pick = under_home(instrument::USER_PICK_REL);
    let pick_file = user_pick
        .as_deref()
        .and_then(instrument::pick_id)
        .and_then(instrument::gallery_path)
        .and_then(|p| read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, &p));
    let system_file = read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, theme::SYSTEM_THEME_PATH);
    let user_file = under_home(theme::USER_THEME_REL);
    let resolved = instrument::resolve_bundle(instrument::Sources {
        system_profile: system_profile.as_deref(),
        user_profile: user_profile.as_deref(),
        user_pick: user_pick.as_deref(),
        pick_file: pick_file.as_deref(),
        user_file: user_file.as_deref(),
        system_file: system_file.as_deref(),
    });
    for n in &resolved.notes {
        say!("halcyond: {}", n);
    }
    say!(
        "halcyond: theme {} ({:?}, {:?}, {} inherited); profile {} ({:?})",
        if resolved.name.is_empty() {
            "built-in"
        } else {
            &resolved.name
        },
        resolved.theme_tier,
        resolved.schema,
        resolved.inherited.len(),
        resolved.bundle.profile.word(),
        resolved.profile_tier
    );
    // HALCYON-INSTRUMENT 8.1: the theme's name, the rail's theme control.
    let mut current_theme_id = resolved.id.clone();
    let mut theme_name = if resolved.name.is_empty() {
        String::from("built-in")
    } else {
        resolved.name.clone()
    };
    let bundle = resolved.bundle;
    let theme = bundle.theme;
    // The compositor paints the chrome around our panes and cannot read the
    // user's file; a declared seat is the only party that can tell it.
    if declared {
        let _ = push_theme(&ring, &bundle);
    }
    let mut sheet = sheet_for(&bundle, display.scale, display.w);
    gs.set_smooth(sheet.smooth_mem);
    gs.set_kerning(sheet.kerning);
    let (cell_w, cell_h, _) = gs.mono_cell();
    let (disp_w, disp_h) = (root_surf.w, root_surf.h);
    let mut geom = Geom {
        cell_w,
        cell_h,
        disp_w,
        disp_h,
    };
    say!(
        "halcyond: scale {} (cell {}x{}, atlas bound {} pages)",
        display.scale,
        cell_w,
        cell_h,
        gs.evict_pages()
    );

    // The root tile, keyed on the leaf that hosts the bootstrap surface.
    let root_leaf = match leaf_hosting(troot, root_surf.id) {
        Some(l) => l,
        None => {
            say!("halcyond: FAIL locate session root leaf");
            return 1;
        }
    };
    // H-4d: mark the session for the tools its tiles run (a restore defers
    // hosting to this compositor while the mark is set). Best-effort: without
    // it a restore spawns its tags itself, the console-path behaviour.
    if File::create(SESSION_ENV_PATH)
        .and_then(|mut f| f.write_all(b"on"))
        .is_err()
    {
        say!("halcyond: could not mark {}", SESSION_ENV_PATH);
    }
    // s7a-3: publish the session palette so a tile's programs (nora, ut)
    // follow the session theme. Written BEFORE the first tile spawn, so every
    // descendant inherits it via /env; best-effort, an unset value just leaves
    // the program on its own default.
    // DERIVED from the resolved bundle (3.5), not a second hand-kept list:
    // one direction, file -> Bundle -> env, never back. Keyed on the PROFILE:
    // under Instrument the export also carries the prompt roles and the
    // class-named syntax roles (HALCYON-INSTRUMENT 7.4), under legacy the
    // eleven it always did.
    let palette = env_palette(&bundle);
    match File::create(HALCYON_PALETTE_ENV_PATH).and_then(|mut f| f.write_all(palette.as_bytes())) {
        Ok(()) => say!(
            "halcyond: palette published ({} bytes) to {}",
            palette.len(),
            HALCYON_PALETTE_ENV_PATH
        ),
        Err(_) => say!("halcyond: could not write {}", HALCYON_PALETTE_ENV_PATH),
    }
    // I-47 (HALCYON.md 14.7.2): the per-user inline-media place service. Posted
    // once (login granted MAY_POST_SERVICE, one hop, as it does for the home
    // proxy); each tile gets a per-pane routing token. A
    // failure before publication leaves inline media unavailable. Once published,
    // failure must end the poster so its registry name is retired.
    let user = session_user();
    let mut places: Option<PanePlaceServer> = match user.as_deref().map(|u| PanePlaceServer::post_on(u,&ring)) {
        Some(Ok(server)) => Some(server),
        Some(Err(crate::paneplace::PostError::Published(error))) => {
            say!("halcyond: published media service failed: {:?}; ending session", error);
            return 1;
        }
        _ => None,
    };
    let (mut placed_quiet, mut refused_quiet) = (Quiet::default(), Quiet::default());
    match (&places, user.as_deref()) {
        (Some(_), Some(u)) => say!("halcyond: inline-media service /srv/halcyon-{}", u),
        _ => say!("halcyond: inline-media service unavailable (no user or post failed)"),
    }

    let mut tiles: BTreeMap<u32, SessionTile> = BTreeMap::new();
    let mut closed: BTreeSet<u32> = BTreeSet::new();
    let mut opened: BTreeSet<u32> = BTreeSet::new();
    let mut not_ours: BTreeSet<u32> = BTreeSet::new();
    let shell = tile_command("", home.as_deref());
    let root_addr = pane_channel(&mut places, root_leaf);
    let root_size = (root_surf.w, root_surf.h);
    match SessionTile::spawn(
        root_leaf,
        root_surf,
        root_size,
        geom,
        &shell,
        "",
        SESSION_SCROLLBACK_BUDGET,
        root_addr.as_deref(),
        theme.terminal,
    ) {
        Some(t) => {
            tiles.insert(root_leaf, t);
        }
        None => {
            say!("halcyond: FAIL session root tile spawn");
            return 1;
        }
    }

    // H-4d: the verb table (BEACON.md 7, the system tier, read once) + the
    // one menu on this session's ring (the H-3c-2 event set: its keys wake
    // the unified poll like a tile's), and the tile it was opened over.
    let rules: Vec<Rule> = match read_file(libthyla_rs::T_WALK_OPEN_FROM_ROOT, "/lib/beacon/verbs")
    {
        Some(text) => parse_verbs(&text, cfg!(feature = "test-mode")),
        None => Vec::new(),
    };
    say!("halcyond: {} verb rules loaded", rules.len());
    let mut menus = menuset::MenuSet::new(ring.clone());
    let mut menu_leaf: Option<u32> = None;
    // HALCYON-INSTRUMENT I-3: header actions awaiting the pass that acts on
    // them (the pump's, and the tile menu's choices), and a Restart request.
    let mut tile_actions: Vec<ChromeAction> = Vec::new();
    let mut restart_req: Option<u32> = None;
    // HALCYON-INSTRUMENT 14.5 (I-7): the tile a running-close confirmation is
    // asking about ((id, count)); the plan runs on the dialog's `close` tag.
    // (pane, count, protected): `protected` is 6.5's final-tile rule, which
    // the header's x carries and the Super+Q chord deliberately does not.
    let mut pending_close: Option<(u32, u32, bool)> = None;
    let inst_profile = bundle.profile == instrument::Profile::Instrument;
    // H-3b/H-3d: the per-leaf tag bars + the one display status bar, on the SAME
    // session ring (the H-3c-2 event set: their CONFIGUREs wake the unified
    // poll). The session compositor wires the Daylight chrome the single-tile
    // console path (main.rs) already drives; tapestryd carves each leaf's tagbar
    // rect and the session tags its own leaves, so the chrome only needs minting
    // + painting here.
    let mut chrome = chromeset::ChromeSet::new(ring.clone());
    let mut status = statusset::StatusBar::new(ring.clone());
    // HALCYON-INSTRUMENT 8: the top rail (a Role::Rail surface on the same
    // ring, under Instrument only) and the footer's chord hints from the
    // compositor's `chords` file, re-read with every relayout.
    let mut rail = railset::RailBar::new(ring.clone());
    let mut hints: Vec<(String, String)> = Vec::new();
    // The tile-status feed's one-shot refusal notice (the H-3b round F4
    // posture: a refusal drops that exit, the next exit mark retries).
    #[cfg(feature="interaction-qualification")]
    say!("halcyond: interaction qualification enabled");
    let mut status_refusal_said = false;

    let mut cart = cartoon::Cartoon::new();
    let mut inbuf = [0u8; INGEST_BUF];
    let mut wire_out: Vec<u8> = Vec::new();
    let mut relayout = true;
    // A layout change moves tag bars too; a chrome-surface CONFIGURE (the
    // focus move the compositor sends only to the chrome) sets it independently.
    let mut chrome_dirty = true;
    let mut up_announced = false;
    let mut ingest_announced = false;
    // The blink's POST-marker, in the same shape as the two above: `motion
    // on` at startup says what was RESOLVED, this says a step actually
    // reached a tile. Only the second one can tell a live blink from a lever
    // that parsed and then animated nothing -- the whole chain (clock ->
    // phase -> `paints_caret` -> dirty) has to have run for it to print.
    let mut caret_announced = false;
    // A present that never succeeds is a wedge, not a dropped frame: it ends
    // the session rather than spinning, whichever tiles it fails on.
    let mut presents = PresentWatch::new();
    let mut logout: Option<i32> = None;
    // Some while the compositor is gone: the pace of the re-attach
    // (COMPOSITOR-SUPERVISION 6).
    let mut down: Option<Reattach> = None;
    // Each workspace's tree as last seen on screen (vote M99).
    let mut copies = Copies::new();
    // The terminals still to bind afresh after a re-attach (vote M101), when
    // the tiles that wait for a pane are next offered to the compositor, and
    // the terminals hung up and not yet reaped.
    let mut rebinds = Rebinds::new();
    let mut waiting_due: u64 = 0;
    // The panes whose pixels there was no memory for.
    let mut relief: Relief<Ask> = Relief::new();
    // Says when the memory account runs short, and when it no longer does.
    let mut watch = Watch::new();
    if watch.is_none() {
        say!("halcyond: no watch on the memory account");
    }
    // What the heap lives on when it is refused (SHARED-MEMORY-ACCOUNTING 21).
    let parts = ballast::parts_for(display.w, display.h);
    halcyond::aside::ballast_is(parts);
    let mut ballast = Ballast::new(parts.frame, halcyond::aside::lay(), libthyla_rs::time::monotonic_ns());
    // Whether the memory no allocation asks for is had, and whether to ask for it.
    let (mut own, mut own_due) = (false, false);
    // Whether much was freed since the heap last gave back what it has free: a history, or a tile
    // of those there were.
    let mut freed = false;
    // When to say what the heap has, a while after it gave back what it could.
    #[cfg(feature = "test-mode")]
    let mut rests: Option<u64> = None;
    let mut tiles_were: Vec<u32> = Vec::new();
    let mut dying: Vec<Dying> = Vec::new();
    // The session init child (H-4c: rio's `-i` idiom), spawned once after the
    // first present; reaped at the loop top; killed at logout.
    let mut init: Option<Child> = None;
    let mut init_spawned = false;
    #[cfg(feature = "test-mode")]
    let mut lat = halcyond::latency::Latency::new();
    #[cfg(feature = "test-mode")]
    let mut idle = halcyond::latency::IdleTally::new();
    // The idle line a burst's first wake ended, said after that burst's own
    // line: said at once, its console write would sit inside the burst.
    #[cfg(feature = "test-mode")]
    let mut idle_line: Option<String> = None;

    loop {
        #[cfg(feature = "test-mode")]
        if !lat.is_open() {
            idle.iteration();
        }
        // The atlas bound, between frames: every tile re-lays its visible
        // blocks each pass and the chrome/status/menu surfaces look their
        // glyphs up afresh on repaint, so an eviction here costs one frame's
        // re-pack and nothing holds a stale id across it.
        gs.evict_if_full();

        // The heap was refused something in the last pass and lives on its
        // ballast: here nothing is borrowed, and what can go goes.
        let there = halcyond::aside::is_whole();
        let turn = ballast.turn(
            there,
            libthyla_rs::time::monotonic_ns(),
            halcyond::aside::lay,
            || ring.figures().room,
        );
        match turn {
            ballast::Turn::Same => {}
            ballast::Turn::Used { tell } => {
                drop_caches(&ring, &mut gs, Leaves::Most);
                if tell || cfg!(feature = "test-mode") {
                    let (own, room) = (libthyla_rs::alloc::ballast() >> 10, ring.figures().room >> 10);
                    say!("halcyond: the ballast is used, {} KiB of it left and {} KiB of the account", own, room);
                }
                if tell {
                    status.notify("Memory is short; history stops growing until some is free", true);
                }
            }
            ballast::Turn::Back => {
                for t in tiles.values_mut() {
                    t.tile.stop_growing(false);
                }
                own_due = !own;
                #[cfg(feature = "test-mode")]
                say!("halcyond: the ballast is back, {} KiB left", ring.figures().room >> 10);
            }
        }
        if ballast.used() {
            // Each pass, for the tiles that came in the last one.
            for t in tiles.values_mut() {
                t.tile.stop_growing(true);
            }
        }
        // What the heap keeps free is paid for (SHARED-MEMORY-ACCOUNTING 21).
        if !tiles.keys().eq(&tiles_were) {
            freed |= tiles_were.iter().any(|leaf| !tiles.contains_key(leaf));
            tiles_were.clear();
            tiles_were.extend(tiles.keys());
        }
        if freed && ring.has_left(Leaves::Most) {
            freed = false;
            let _ = libthyla_rs::alloc::trim();
            #[cfg(feature = "test-mode")]
            {
                rests = Some(libthyla_rs::time::monotonic_ns() + 500_000_000);
            }
        }
        #[cfg(feature = "test-mode")]
        if rests.is_some_and(|at| libthyla_rs::time::monotonic_ns() >= at) {
            rests = None;
            let (has, unused) = (libthyla_rs::alloc::footprint() >> 10, libthyla_rs::alloc::unused() >> 10);
            say!("halcyond: heap at rest with {} tiles: {} KiB, {} of them unused", tiles.len(), has, unused);
        }
        if core::mem::take(&mut own_due) {
            own = memory::have_own(STACK_AHEAD, ballast.beside as u64);
            #[cfg(feature = "test-mode")]
            say!("halcyond: stack and program {}, {} KiB left", if own { "had" } else { "wait" }, ring.figures().room >> 10);
        }

        // (0) Reap the session init child when it exits (the bounded poll
        // below keeps this reachable while it runs).
        if let Some(c) = init.as_mut() {
            if let Ok(Some(st)) = c.try_wait() {
                say!(
                    "halcyond: session init exited (code {})",
                    st.code().unwrap_or(-1)
                );
                init = None;
            }
        }
        reap_dying(&mut dying);

        // (0c) The compositor is gone (COMPOSITOR-SUPERVISION 6): nothing is
        // painted and no surface event is read, but every tile is still
        // drained below, so no program blocks on a full pipe. A try at the
        // compositor that came back when one is due; past the keeper's
        // horizon the session ends.
        let now = libthyla_rs::time::monotonic_ns();
        if down.as_ref().is_some_and(|p| p.due(now)) {
            match reattach_session(
                &mut tiles,
                &copies,
                &mut places,
                &mut rebinds,
                inst_profile,
                motion_word.as_deref(),
                keymap_asked.as_deref(),
                &sheet,
                &display,
            ) {
                Ok(back) => {
                    ring = back.ring;
                    troot = ring.root();
                    declared = back.declared;
                    copies = back.copies;
                    geom.disp_w = back.disp.0;
                    geom.disp_h = back.disp.1;
                    chrome = chromeset::ChromeSet::new(ring.clone());
                    menus = menuset::MenuSet::new(ring.clone());
                    status = statusset::StatusBar::new(ring.clone());
                    rail = railset::RailBar::new(ring.clone());
                    // The old compositor's pane ids mean nothing on this one.
                    closed.clear();
                    opened.clear();
                    not_ours.clear();
                    for t in tiles.values_mut() {
                        t.tile.hold.cut();
                        t.dirty = true;
                    }
                    if back.waiting > 0 {
                        status.notify("TILES WAITING FOR ROOM", true);
                    }
                    waiting_due = now + WAITING_RETRY_NS;
                    presents.landed();
                    relayout = true;
                    chrome_dirty = true;
                    down = None;
                    say!(
                        "halcyond: session re-attached ({} tile(s), {} waiting for a pane)",
                        tiles.len(),
                        back.waiting
                    );
                    mount_tapestry();
                }
                Err(e) => {
                    if !down.as_mut().is_some_and(|p| p.failed(now)) {
                        say!(
                            "halcyond: the compositor did not come back within {} s ({:?}); ending the session",
                            tapestry::COMPOSITOR_RETURN_MS / 1000,
                            e
                        );
                        logout = Some(1);
                        break;
                    }
                }
            }
        }

        // Whether the caret blinks this pass: the wait below folds its step,
        // and nothing blinks while the compositor is gone.
        let mut motion = false;
        // A search reads a slice of the history a pass, so that nothing else
        // waits for all of it.
        for t in tiles.values_mut() {
            if t.tile.search() {
                t.dirty = true;
                #[cfg(feature = "test-mode")]
                if let Some(i) = t.tile.insp() {
                    let (row, col) = i.caret();
                    say!("halcyond: session tile leaf={} search ended at row {} column {}", t.leaf, row, col);
                }
            }
        }
        if down.is_none() {
            // (0b) H-4d: the menu. A choice closes it from this side and types
            // the expanded command into the tile it was opened over (the tag
            // line's "executes typed text" -- the gesture is the choice); the
            // compositor's own dismiss (Esc / click-away / a chord) arrives as a
            // closed stream. `^E ^U` first (SA-8): ut's line editor takes them as
            // CursorEnd + KillToStart, so a half-typed draft moves to the kill
            // buffer instead of being run INTO. One Text record: the down-queue
            // drops it whole or not at all, never half a command.
            match menus.service(&sheet, &mut gs) {
                MenuEvent::Chosen(Action::Command(cmd)) => {
                    menus.close();
                    // The program may have changed since the menu came up: one that has
                    // the whole screen now would read the command as keys.
                    let t = menu_leaf.take().and_then(|l| tiles.get_mut(&l));
                    if let Some(t) = t.and_then(|t| t.runs_verbs().then_some(t)) {
                        say!("halcyond: menu ran: {}", cmd);
                        t.end_normal();
                        let mut bytes: Vec<u8> = b"\x05\x15".to_vec();
                        bytes.extend_from_slice(cmd.as_bytes());
                        bytes.push(b'\n');
                        wire_out.clear();
                        encode_input(&Input::Text(bytes), &mut wire_out);
                        t.queue_key(&wire_out);
                    }
                }
                MenuEvent::Chosen(Action::Internal(act)) => {
                    menus.close();
                    menu_leaf = None;
                    // HALCYON-INSTRUMENT 14.9: the tile verb menu's items are
                    // `tile <verb> <id>`, interpreted here under the session's
                    // own authority -- never a shell command.
                    if let Some(n) = act.strip_prefix("workspace ") {
                        // 14.1: the workspace list's choice, acted on under this
                        // session's own authority -- the compositor's `workspace`
                        // verb on the layout file (W-2b). This used to only SAY
                        // the choice, which read as working precisely because the
                        // list it came from was itself hardcoded to one row.
                        let _ = layout_verb(troot, &format!("workspace {}", n.trim()));
                        continue;
                    }
                    if let Some(choice) = act.strip_prefix(keymap::VERB) {
                        let what = keymap::said(choice, &keymap::listed(&read_file(troot, keymap::LIST).unwrap_or_default()));
                        if !request_keymap(&ring, choice, "chosen") {
                            status.notify("KEYBOARD LAYOUT REFUSED", true);
                            continue;
                        }
                        keymap_asked = Some(String::from(choice));
                        let saved = write_user_pick(home.as_deref(), "keymap", choice);
                        say!("halcyond: keymap {} {}", choice, if saved { "written" } else { "not written (no home or write failed)" });
                        status.notify(&format!("{}{}", what, if saved { "" } else { " (NOT SAVED)" }), !saved);
                        continue;
                    }
                    match tile_verb(&act) {
                        Some(("close", id)) => tile_actions.push(ChromeAction::Close {
                            id,
                            count: tile_count(troot, id),
                        }),
                        Some(("restart", id)) => restart_req = Some(id),
                        Some((verb, id)) => {
                            say!("halcyond: tile {} {} is not available yet", verb, id)
                        }
                        None => {
                            // The console path's lever: this program reads
                            // nothing for a while (ls-halcyon-tile-lost).
                            #[cfg(feature = "test-mode")]
                            if let Some(ms) = act.strip_prefix("#wedge ").and_then(|v| v.trim().parse::<u64>().ok()) {
                                say!("halcyond: wedge-test: frozen {} ms", ms);
                                let _ = sleep(Duration::from_millis(ms));
                                say!("halcyond: wedge-test: woke");
                                continue;
                            }
                            say!("halcyond: internal action {} ignored (session)", act)
                        }
                    }
                }
                MenuEvent::ThemeChosen(id) => {
                    // HALCYON-INSTRUMENT 9.4 (I-7): the live theme transaction.
                    menus.close();
                    menu_leaf = None;
                    match gallery_bundle(&id, sheet.bundle().profile) {
                        Some((newb, name)) if push_theme(&ring, &newb) => {
                            let old_term = sheet.theme.terminal;
                            // The push was ACCEPTED by the compositor (9.4 (b)):
                            // only now does the seat move, so the chrome and the
                            // panes can never disagree. A refused push (the arm
                            // below) keeps the previous bundle whole.
                            // Rebuild the render brain at the new theme (a new
                            // generation: every cached layout re-lays in the new
                            // colours); the geometry does not move.
                            let gen = sheet.gen + 1;
                            sheet = sheet_for(&newb, sheet.scale, sheet.display_w);
                            sheet.gen = gen;
                            gs.set_smooth(sheet.smooth_mem);
                            gs.set_kerning(sheet.kerning);
                            let new_term = sheet.theme.terminal;
                            // Re-theme every tile's retained history in place and
                            // tell its pts host the new palette (its own re-emit
                            // overwrites the live grid).
                            for t in tiles.values_mut() {
                                t.tile.set_palette(old_term, new_term);
                                wire_out.clear();
                                encode_input(&Input::Palette(new_term), &mut wire_out);
                                t.queue_palette(&wire_out);
                                t.dirty = true;
                            }
                            // Re-publish /env for FUTURE spawns (a running
                            // program is not reached -- 9.4 / 13).
                            let palette = env_palette(&newb);
                            let _ = File::create(HALCYON_PALETTE_ENV_PATH)
                                .and_then(|mut f| f.write_all(palette.as_bytes()));
                            chrome.invalidate();
                            status.invalidate();
                            rail.invalidate();
                            chrome_dirty = true;
                            current_theme_id = id.clone();
                            theme_name = if name.is_empty() { String::from("built-in") } else { name };
                            say!("halcyond: theme {} applied", id);
                            // Only the session seat persists the pick (9.4).
                            if write_user_pick(home.as_deref(), "theme", &id) {
                                say!("halcyond: theme {} written", id);
                                status.notify(&format!("THEME \u{b7} {}", theme_name.to_uppercase()), false);
                            } else {
                                say!("halcyond: theme {} not written (no home or write failed)", id);
                                status.notify(&format!("THEME \u{b7} {} (NOT SAVED)", theme_name.to_uppercase()), true);
                            }
                        }
                        Some(_) => {
                            // gallery_bundle succeeded but the compositor refused
                            // the push (E_PERM final, or the busy cadence spent):
                            // the previous bundle, check and colours stand (9.4 (b)).
                            say!("halcyond: theme {} refused by the compositor -- keeping the current", id);
                            status.notify("THEME REFUSED", true);
                        }
                        None => {
                            say!("halcyond: theme {} refused (no gallery file)", id);
                            status.notify("THEME REFUSED", true);
                        }
                    }
                }
                MenuEvent::Dialog(tag) => {
                    menus.close();
                    menu_leaf = None;
                    match tag.as_str() {
                        "reset" => {
                            let plan = read_file(troot, "layout").map(|l| reset_plan(&l)).unwrap_or_default();
                            say!("halcyond: reset: {} verb(s)", plan.len());
                            let planned = plan.len();
                            let mut landed = 0usize;
                            let mut budget = chromeset::VerbBudget::pass();
                            for (id, verb) in plan {
                                let (word, args) = verb.split_once(' ').unwrap_or((verb.as_str(), ""));
                                let cmd = if args.is_empty() {
                                    format!("{} {}", word, id)
                                } else {
                                    format!("{} {} {}", word, id, args)
                                };
                                if layout_verb_in(troot, &cmd, &mut budget) {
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
                                // Asked again at resolution, not the answer of when the
                                // dialog opened: the final-tile
                                // protection must hold against the CURRENT tiles.
                                // Super+Q carries no such protection (6.5): it is
                                // the structural act, by which a person ends the
                                // session with its last tile.
                                if protected && is_the_last(&tiles, id) {
                                    status.notify("FINAL TILE IS PROTECTED", true);
                                } else {
                                    close_pane(troot, &mut tiles, id);
                                    relayout = true;
                                }
                            }
                        }
                        _ => {
                            // Cancel (or an unknown tag): nothing.
                            pending_close = None;
                        }
                    }
                }
                MenuEvent::HelpClosed => {
                    // The reference's own x (or Enter / Space): this side
                    // dismisses, and the tile it covered repaints.
                    menus.close();
                    say!("halcyond: help closed");
                    if let Some(t) = menu_leaf.take().and_then(|l| tiles.get_mut(&l)) {
                        t.dirty = true;
                    }
                }
                MenuEvent::Closed => {
                    // A dismissed dialog is a Cancel; drop any pending close.
                    pending_close = None;
                    if let Some(t) = menu_leaf.take().and_then(|l| tiles.get_mut(&l)) {
                        t.dirty = true;
                    }
                }
                MenuEvent::None => {}
            }

            // (0e) HALCYON-INSTRUMENT section 10's caret: `steps(2, start)` over
            // 1100 ms with opacity 0 at 55 %. Resolved ONCE per pass from the
            // monotonic clock -- the phase is free-running, as a CSS animation
            // with no restart trigger is, so no caret carries an origin -- and
            // PUSHED into the tiles, because a tick that marks nothing paints
            // nothing: `render_if_dirty` returns early unless the tile is dirty,
            // and the poll wake below would otherwise be a wake for no reason.
            //
            // `inst_profile`, not the sheet's, is the profile word here on
            // purpose: it is what decides whether a dead child's tile is RETAINED
            // (the two arms below), and `paints_caret`'s 14.6 conjunct reads the
            // `fate` that retention sets. A caret that judged itself by a
            // different word than the retention did could suppress on a tile the
            // session never retained.
            let now_ns = libthyla_rs::time::monotonic_ns();
            motion = libhalcyon::motion::admitted(motion_word.as_deref(), now_ns);
            // Under reduced motion the caret is STATIC, which is painted, not
            // absent (9.5) -- so the step's resting value is up, not down.
            let caret_on = !motion || libhalcyon::motion::caret_visible(now_ns / 1_000_000);
            for t in tiles.values_mut() {
                if t.tile.set_caret_on(caret_on, inst_profile) {
                    t.dirty = true;
                    if !caret_announced {
                        caret_announced = true;
                        say!(
                            "halcyond: session caret blink live (leaf {} -> {})",
                            t.leaf,
                            if caret_on { "on" } else { "off" }
                        );
                    }
                }
            }

            // (1) Render dirty tiles at the TOP: the root's first present precedes
            // any wait (first-present-wins scanout; frame ticks reach only visible
            // surfaces).
            // A wait since the last pass may have outlasted the mappings of a
            // compositor that died: its word is taken in before any is touched.
            let mut gone = ring.gone();
            for t in tiles.values_mut() {
                if gone { break; }
                if !t.drawable() { continue; }
                // HALCYON 14.3: an open synchronized frame holds this tile's
                // paint, and only this tile's; a gone child's never waits.
                if t.dirty && t.exit.is_none() && t.tile.holds(now_ns) {
                    continue;
                }
                let was_dirty = t.dirty;
                #[cfg(feature = "test-mode")]
                let frame_start = libthyla_rs::time::monotonic_ns();
                let painted = t.render_if_dirty(&mut cart, &mut gs, &sheet);
                if matches!(painted, Err(TapError::Gone)) {
                    gone = true;
                    break;
                }
                let ok = painted.is_ok();
                if !was_dirty {
                    continue;
                }
                if let Some((words, refusal)) = t.tile.insp_mut().and_then(|i| i.take_note()).map(|n| n.words()) {
                    status.notify(words, refusal);
                }
                #[cfg(feature = "test-mode")]
                if ok {
                    let now = libthyla_rs::time::monotonic_ns();
                    if !lat.is_open() {
                        idle.presented();
                    }
                    lat.frame(frame_start, t.lat_legs.rendered, now);
                    if t.lat_out {
                        lat.output_presented(now);
                        t.lat_out = false;
                    }
                    if t.lat_key_ns != 0 && t.lat_echoed {
                        t.lat_legs.frame = frame_start;
                        lat.answered(t.lat_key_ns, t.lat_legs, now);
                        t.lat_key_ns = 0;
                        t.lat_echoed = false;
                    }
                }
                if ok {
                    t.painted();
                    presents.landed();
                    // "session up" witnesses a SUCCESSFUL present (the post-present
                    // marker rule), not merely the connect -- printed once, on the
                    // first tile that presents.
                    if !up_announced {
                        up_announced = true;
                        own_due = true;
                        say!(
                            "halcyond: session up {}x{} px{}",
                            disp_w,
                            disp_h,
                            if declared { "" } else { " (undeclared)" }
                        );
                    }
                    if up_announced && !init_spawned {
                        init_spawned = true;
                        init = spawn_session_init(home.as_deref());
                    }
                } else {
                    if presents.failed(libthyla_rs::time::monotonic_ns()) {
                        say!(
                            "halcyond: {} consecutive present failures; exiting",
                            presents.fails()
                        );
                        logout = Some(1);
                    }
                }
            }
            if logout.is_some() {
                break;
            }

            // (2) Drain every tile's surface events (CONFIGURE/CLOSE/KEY). A KEY
            // reaches only the focused surface (compositor-routed), so per-surface
            // drain is inherently focus-routed (14.11.9). A CLOSE (the user closed
            // the leaf, or a leaf collapse) marks the tile for reap.
            let mut reap: Vec<u32> = Vec::new();
            let mut lost: Vec<u32> = Vec::new();
            let mut menu_req: Option<(u32, MenuReq)> = None;
            for (&leaf, t) in tiles.iter_mut() {
                if t.asked {
                    t.asked();
                }
                loop {
                    if t.stands() {
                        break;
                    }
                    let sight = t.sight();
                    let Some(surf) = t.surf.as_mut() else { break };
                    let next = t.turns.next(sight).map_or_else(|| surf.poll_event(), |e| Ok(Some(e)));
                    if let Ok(Some(e)) = next {
                        if e.kind == TEV_KEY && t.turns.stale() {
                            continue;
                        }
                        if t.early(&e) {
                            t.dirty = true;
                            if !t.turns.early(e) && !t.drop_said {
                                t.drop_said = true;
                                say!("halcyond: session tile input dropped (its next picture does not come)");
                            }
                            continue;
                        }
                        if t.too_early(&e) || t.waits(&e) {
                            t.turns.keep(e);
                            break;
                        }
                    }
                    match next {
                        Ok(Some(e)) => match {
                            #[cfg(feature = "test-mode")]
                            if !lat.is_open() {
                                idle.event(e.kind);
                            }
                            e.kind
                        } {
                            // The end of its events may be right behind: a tile
                            // that was closed is not one that lost its surface.
                            TEV_CLOSE => {
                                reap.push(leaf);
                                break;
                            }
                            TEV_STORAGE | TEV_CONFIGURE => {
                                let size = e.kind == TEV_CONFIGURE;
                                let took = t.take_offer(&e, geom, &mut wire_out);
                                if matches!(took, Err(TapError::Gone)) {
                                    gone = true;
                                    break;
                                }
                                let answer = t.answer(&e, &took);
                                // It may have added or removed leaves.
                                relayout |= size && answer != Answer::Stale;
                                // The tile and its program stand: only these
                                // pixels could not be had. What it has is
                                // painted again, as after any CONFIGURE.
                                if let (Err(why), true) = (&took, answer != Answer::Stale) {
                                    t.dirty = true;
                                    say!("halcyond: tile {} {} refused {:?}", leaf,
                                        if size { "resize" } else { "storage" }, why);
                                    if answer == Answer::Over {
                                        status.notify(no_pixels(why), true);
                                    }
                                }
                                relief.came(leaf, Ask::Offer(e), answer, libthyla_rs::time::monotonic_ns());
                            }
                            // A tile only ever sees KEY when focused (compositor
                            // routing), so this is the focus-routed input path.
                            TEV_KEY if t.ready() => {
                                // H-4d: on the VT's normal screen, Esc begins an
                                // inspection of the transcript, which keeps every
                                // key (the Helix-modal boundary, HALCYON.md 4); a
                                // full-screen app (the alt screen) owns Esc, until
                                // the normal screen's repaint is on the grid, and
                                // Ctrl+Shift+Esc begins one over either. A
                                // dead tile's text can still be read; every other
                                // key drops there (its ut is gone).
                                if t.tile.modal_key(e.code, e.rune, e.mods, e.value) {
                                    let reads = t.tile.insp().is_some();
                                    if let Some(req) = t.normal_input(&e, &rules, &sheet, &mut gs, &mut places) {
                                        menu_req = Some((leaf, req));
                                    }
                                    if t.dirty && reads {
                                        t.turns.owes(Turn::Key);
                                    }
                                } else if t.exit.is_some() {
                                } else if let Some(kev) = map_key(e.code, e.rune, e.mods, e.value) {
                                    wire_out.clear();
                                    encode_input(&Input::Key(kev), &mut wire_out);
                                    let taken = t.queue_key(&wire_out);
                                    // What is typed is seen: back to the prompt.
                                    if t.scroll_up > 0 {
                                        t.scroll_up = 0;
                                        t.dirty = true;
                                    }
                                    #[cfg(feature = "test-mode")]
                                    if taken {
                                        let now = libthyla_rs::time::monotonic_ns();
                                        let stamped = t.lat_key_ns == 0;
                                        if stamped {
                                            t.lat_key_ns = now;
                                            t.lat_echoed = false;
                                            t.lat_legs = Default::default();
                                        }
                                        t.lat_took = true;
                                        lat.key(now, stamped);
                                    } else {
                                        lat.dropped();
                                    }
                                    #[cfg(not(feature = "test-mode"))]
                                    let _ = taken;
                                }
                            }
                            TEV_PTR_MOVE => t.tile.pointer((
                                (e.value >> 16) as u16 as i32,
                                (e.value & 0xffff) as u16 as i32,
                            )),
                            // Its release, if one comes, is not the reader's.
                            TEV_PTR_LEAVE => t.tile.let_go(),
                            TEV_SCROLL if t.ready() => t.wheel(e.value as i32, &gs),
                            // The compositor focused the tile on the press.
                            TEV_PTR_BTN if e.code == BTN_LEFT && e.value == 1 => {
                                if t.ready() {
                                    t.press(&sheet, &mut gs);
                                }
                            }
                            TEV_PTR_BTN if e.code == BTN_LEFT => {
                                if let Some(req) = t.release(&rules, &sheet, &mut gs) {
                                    menu_req = Some((leaf, req));
                                }
                            }
                            // A focus move may follow a split of an EMPTY leaf
                            // (nothing hosted yet, so no CONFIGURE arrives), and
                            // a structural change with no hosted surface in it
                            // fans only TEV_LAYOUT to the declared conn: let the
                            // reconcile see the new leaves now, not later.
                            TEV_FOCUS | TEV_LAYOUT => relayout = true,
                            _ => {}
                        },
                        Ok(None) => {
                            t.turns.all_read();
                            break;
                        }
                        Err(TapError::Gone) => {
                            gone = true;
                            break;
                        }
                        // The compositor lives and took this one surface: too
                        // many events stood unread in it.
                        Err(_) => {
                            lost.push(leaf);
                            break;
                        }
                    }
                }
                // Once for all the motion of the pass, and on time past an
                // edge; not into a search that has yet to say where it ends,
                // and no further than the reader has been shown.
                let waits = t.tile.insp().is_some_and(|i| i.keeps_keys_waiting());
                if t.drawable() && !waits && !(t.dirty && t.tile.drag_due().is_some()) {
                    t.drag(&sheet, &mut gs);
                }
                if let Some((words, refusal)) = t.note.take().map(|n| n.words()) {
                    status.notify(words, refusal);
                }
            }
            if gone {
                down = Some(session_gone(
                    &ring, &mut tiles, &mut places, &mut chrome, &mut menus, &mut status, &mut rail,
                ));
                rebinds.clear();
                relief.keep(|_, _| false);
                menu_leaf = None;
                pending_close = None;
                restart_req = None;
                tile_actions.clear();
            }
            for leaf in reap {
                if let Some(t) = tiles.remove(&leaf) {
                    closed.insert(leaf);
                    if let Some(p) = places.as_mut() {
                        p.unregister_leaf(leaf);
                    }
                    dying.push(t.hang_up(libthyla_rs::time::monotonic_ns()));
                    // The others share the history's budget without it.
                    relayout = true;
                }
            }
            for leaf in lost.into_iter().filter(|_| !gone) {
                surface_lost(&mut tiles, &mut places, leaf);
                if menu_leaf == Some(leaf) {
                    menu_leaf = None;
                }
                waiting_due = 0;
                relayout = true;
            }
            let seen = if gone { Seen::Nobody } else { Seen::Before };
            match when_none_is_left(!tiles.is_empty(), !opening(&relief).is_empty(), seen) {
                Next::GoOn => {}
                Next::ReadLayout => relayout = true,
                Next::End => break,
            }
            if gone {
                continue;
            }
            // (2a) After a re-attach: the next terminal to bind afresh, and the
            // tiles no pane took, offered again.
            while let Some(step) = rebinds.step(libthyla_rs::time::monotonic_ns()) {
                match step {
                    Step::Ask(leaf) => match tiles.get_mut(&leaf).filter(|t| t.exit.is_none()) {
                        Some(t) => t.queue_rebind(),
                        None => rebinds.settled(leaf),
                    },
                    Step::GaveUp(leaf) => {
                        say!("halcyond: terminal {} did not bind afresh; no clipboard or modal state there", leaf);
                    }
                }
            }
            if tiles.keys().any(|&k| relayout::is_waiting(k)) {
                let now = libthyla_rs::time::monotonic_ns();
                if now >= waiting_due {
                    waiting_due = now + WAITING_RETRY_NS;
                    match place_waiting(&ring, &mut tiles, &mut places, &mut rebinds) {
                        Ok(any) => relayout |= any,
                        Err(_) => continue, // the next pass takes the death in
                    }
                }
            }
            // (2b) H-4d: summon the requested menu at display coordinates -- the
            // tile's content origin (its pane's `geometry`) plus the surface
            // point; the run's display rect rides the say line for the witnesses.
            if let Some((leaf, req)) = menu_req.take().filter(|(leaf, _)| tiles.contains_key(leaf)) {
                let (gx, gy) = read_file(troot, &format!("pane/{}/geometry", leaf))
                    .and_then(|s| parse_rect(&s))
                    .map(|r| (r.0 as i32, r.1 as i32))
                    .unwrap_or((0, 0));
                let d = |v: i32, o: i32| (v + o).max(0) as u32;
                let run_d = (
                    d(req.run.0, gx),
                    d(req.run.1, gy),
                    req.run.2.max(0) as u32,
                    req.run.3.max(0) as u32,
                );
                if menus.open(req.model, d(req.ax, gx), d(req.ay, gy), run_d, &sheet, &mut gs) {
                    menu_leaf = Some(leaf);
                }
            }

            // (3) Reconcile if a relayout happened (a split added a leaf; a close
            // removed one). New tiles come up dirty; the loop re-renders below.
            // The compositor's TEV_LAYOUT rides whichever of our surfaces it
            // picks -- a chrome, the bar, a menu as often as a tile, and one we
            // may drop before polling it -- so the ring, which sees every
            // surface's events as they arrive, says it.
            if ring.take_layout_hint() {
                relayout = true;
            }
            if relayout {
                relayout = false;
                if let Some(text) = reconcile(
                    &ring,
                    troot,
                    &mut tiles,
                    &mut closed,
                    &opened,
                    geom,
                    home.as_deref(),
                    &mut places,
                    &sheet,
                    &mut status,
                    &mut relief,
                    &mut not_ours,
                ) {
                    copies.note(&text);
                }
                if when_none_is_left(!tiles.is_empty(), !opening(&relief).is_empty(), Seen::Now) == Next::End {
                    break;
                }
                // HALCYON-SCALE 6: the display + the scale, re-read where the
                // layout is re-read; a change rebuilds the render brain
                // (`rescale`) and drops what was sized beside it: a menu at the
                // old scale, the strips and the bar (the compositor re-carved
                // them; their CONFIGUREs deliver the new sizes).
                if let Some((di, line)) = ring.display_and_keymap() {
                    keys = keymap::InForce::parse(&line);
                    if (di.w, di.h) != (display.w, display.h) {
                        display.w = di.w;
                        display.h = di.h;
                        gs.set_display(di.w, di.h);
                        let parts = ballast::parts_for(di.w, di.h);
                        ballast.beside = parts.frame;
                        halcyond::aside::ballast_is(parts);
                        // What it lacks then the next pass finds, as after a refusal.
                        let _ = halcyond::aside::lay();
                    }
                    if di.scale != sheet.scale && !scale::is_valid_pct(di.scale) {
                        if scale_refused != Some(di.scale) {
                            say!("halcyond: display scale {} refused (not in the table); keeping {}", di.scale, sheet.scale);
                            scale_refused = Some(di.scale);
                        }
                    } else if di.scale != sheet.scale {
                        rescale(di.scale, di.w, &mut sheet, &mut gs, &mut geom, &mut tiles, &mut wire_out);
                        display.scale = di.scale;
                        scale_refused = None;
                        menus.close();
                        menu_leaf = None;
                        chrome.invalidate();
                        status.invalidate();
                        rail.invalidate();
                    } else if di.w != sheet.display_w {
                        // HALCYON-INSTRUMENT 7.5: the document's paddings and
                        // H1 follow the DISPLAY width, so a resize at the same
                        // scale rebuilds the sheet (a new generation) and every
                        // tile re-lays.
                        let gen = sheet.gen + 1;
                        sheet = sheet_for(&sheet.bundle(), sheet.scale, di.w);
                        sheet.gen = gen;
                        // The source follows the sheet in force at EVERY rebuild
                        // (r2 B-F7), not only the scale's.
                        gs.set_smooth(sheet.smooth_mem);
                        gs.set_kerning(sheet.kerning);
                        for t in tiles.values_mut() {
                            t.tile.invalidate_heights();
                            t.dirty = true;
                        }
                    }
                    ring.keep_free(Keep::on(di.w, di.h, sheet.scale));
                }
                hints = hints_from_chords(&read_file(troot, "chords").unwrap_or_default());
                // A relayout re-arms the status bar's mint retry (the console
                // path's H-3d F5 cadence): the compositor retires a bar of the
                // old height on a scale change, and the re-mint at the new one
                // must not wait on a further relayout if its first try raced.
                status.rearm();
                chrome_dirty = true;
            }

            // (3a) What there was no memory for (SHARED-MEMORY-ACCOUNTING 19),
            // asked for again when enough has come back. Behind the reconcile,
            // which has dropped the panes that went, were filled or are hidden.
            let now = libthyla_rs::time::monotonic_ns();
            relief.keep(|leaf, ask| matches!(ask, Ask::Open) || tiles.contains_key(&leaf));
            let held = pixels_held(&tiles, &chrome, &menus);
            relief.holds(held, now);
            chrome.holds(held, now);
            if relief.take_caches() | chrome.take_caches() {
                drop_caches(&ring, &mut gs, Leaves::Most);
            }
            let mut lost = false;
            let slow = relief.soon().is_none();
            while relief.due(now) {
                let Some((leaf, ask)) = relief.look(ring.figures(), now) else { break };
                let Ask::Offer(e) = ask else {
                    match open_tile(
                        &ring, troot, leaf, &mut tiles, &mut closed, &mut not_ours, geom, home.as_deref(), &mut places,
                        &sheet, &mut status,
                    ) {
                        Ok(()) => {
                            relief.settled(leaf);
                            relayout = true;
                        }
                        Err(need) => relief.needs(leaf, need, now),
                    }
                    continue;
                };
                let Some(t) = tiles.get_mut(&leaf) else { continue };
                let took = t.take_offer(&e, geom, &mut wire_out);
                if matches!(took, Err(TapError::Gone)) {
                    lost = true;
                    break;
                }
                let answer = t.answer(&e, &took);
                relayout |= took.is_ok() && e.kind == TEV_CONFIGURE;
                if took.is_ok() && t.drawable() {
                    let left = ring.figures().room >> 10;
                    let how = if slow { " (a slow look)" } else { "" };
                    say!("halcyond: tile {} has its pixels after a refusal, {} KiB left{}", leaf, left, how);
                }
                if let (Err(why), Answer::Over) = (&took, answer) {
                    say!("halcyond: tile {} refused again {:?}", leaf, why);
                    status.notify(no_pixels(why), true);
                }
                relief.asked(leaf, answer, now);
            }
            if lost {
                continue; // the next pass takes the death in
            }
            chrome_dirty |= chrome.look(|| ring.figures(), now);
            if relief.soon().is_none() {
                // The quick looks are over, and a terminal without a display is not opened.
                for leaf in opening(&relief) {
                    relief.settled(leaf);
                    chrome_dirty = true;
                    // Only a pane that is still empty and ours gives a claim, and
                    // only that is closed: another program's window may be in it.
                    if mint_claim(troot, leaf).is_some() {
                        say!("halcyond: session tile leaf={} refused NoRoom -- closing", leaf);
                        refuse_tile(troot, &mut closed, &mut status, leaf, "no memory for its display");
                        relayout = true;
                    } else {
                        not_ours.insert(leaf); // not waited for again on trust
                    }
                }
                if when_none_is_left(!tiles.is_empty(), false, Seen::Before) == Next::ReadLayout {
                    relayout = true;
                    continue;
                }
            }
            while let Some(leaf) = relief.tell(now) {
                if opening(&relief).contains(&leaf) {
                    continue; // told of when it is given up
                }
                // Nothing tells a tile without pixels that it was hidden.
                let hidden = |text: String| {
                    !parse_leaves_all(&text).iter().any(|l| l.id == leaf && !l.hidden && !l.backgrounded)
                };
                if read_file(troot, "layout").is_some_and(hidden) {
                    relief.settled(leaf);
                    continue;
                }
                say!("halcyond: tile {} waits for memory for its pixels", leaf);
                status.notify(no_pixels(&TapError::NoRoom), true);
            }

            // (3b) H-3b/H-3d: the chrome. Only once a tile is up (first-present-wins:
            // chrome never precedes content), then per pass -- the pumps are cheap
            // idle (CONFIGURE coalesces, FRAME never queues) and refresh repaints
            // only on a change. A chrome CONFIGURE (a relayout or a focus move)
            // requests a reconcile; own_surface = u32::MAX matches no leaf, so
            // reconcile skips the console self-naming (the session's leaves are
            // described by their tiles: the program as the name, the working
            // directory as the trail) while still minting + keying every tag bar
            // and reading the focused leaf. The status bar draws the focused
            // tile's name/condition + its cwd + running-or-last command + last
            // exit (its transcript).
            if up_announced {
                // The tile-status feed (H-3b-4 on the session path): a tile's
                // transcript latches its shell's exit mark; the compositor
                // records it as the tile's status -- the live key, the hairline
                // and the bar's condition all read that ONE record. On the
                // ring's conn: the conn hosting the tile is what the gate
                // admits. Display-only: a refusal drops this exit (said once)
                // and the next exit mark retries.
                for (&leaf, t) in tiles.iter_mut().filter(|(_, t)| t.surf.is_some()) {
                    if let Some(code) = t.tile.scrollback.take_exit() {
                        let st = if code == 0 { "ok" } else { "err" };
                        match ring.global_ctl(&format!("tag {} status {}", leaf, st)) {
                            Ok(()) => chrome_dirty = true,
                            Err(e) => {
                                if !status_refusal_said {
                                    status_refusal_said = true;
                                    say!(
                                        "halcyond: tag status refused {:?}; the live-tile key lags until the next exit",
                                        e
                                    );
                                }
                            }
                        }
                    }
                    // A `cd` moves the strip's trail with no relayout behind it.
                    if t.tile.scrollback.cwd() != t.trail_painted {
                        chrome_dirty = true;
                    }
                }
                if chrome.pump(&sheet, &mut gs) {
                    chrome_dirty = true;
                }
                // HALCYON-INSTRUMENT 9.1 / 6.5 / 14.9 / 14.6: the header
                // actions the pump collected, each a pane verb under THIS
                // session's authority (the compositor judges every write; a
                // refused one is a no-op here). Focus expands the tile (the
                // container's `active` follows focus); `x` closes it through
                // the tile's existing lifecycle, and the pane goes with its
                // only one, unless it is the last tile of all, which is
                // protected (the status notice says so);
                // a secondary press summons the tile menu; the placard's
                // action re-admits a closed empty leaf to the spawn plan.
                tile_actions.extend(chrome.take_actions());
                for a in core::mem::take(&mut tile_actions) {
                    match a {
                        ChromeAction::Focus(id) => {
                            layout_verb(troot, &format!("focus {}", id));
                            relayout = true;
                        }
                        ChromeAction::Close { id, count } => {
                            if is_the_last(&tiles, id) {
                                say!("halcyond: final tile is protected (pane {})", id);
                                status.notify("FINAL TILE IS PROTECTED", true);
                            } else if tiles.get(&id).is_some_and(|t| t.tile.running()) {
                                // HALCYON-INSTRUMENT 14.5 (I-7): a tile whose last
                                // command is RUNNING asks before closing; the
                                // close runs on the dialog's `close` tag.
                                let t = tiles.get(&id).unwrap();
                                let name = if t.tile.title.trim().is_empty() {
                                    t.program.clone()
                                } else {
                                    String::from(t.tile.title.trim())
                                };
                                let cmd = halcyond::rail::sanitise_cmd(t.tile.scrollback.last_command().unwrap_or(""));
                                pending_close = Some((id, count, true));
                                if !menus.open_dialog(halcyond::dialog::Dialog::close_running(&name, &cmd), &sheet, &mut gs) {
                                    // The confirmation surface could not be minted
                                    // (surfaces scarce): refuse rather than close a
                                    // RUNNING tile unasked (14.5 (i)); the user can
                                    // retry once a surface frees.
                                    pending_close = None;
                                    status.notify("CANNOT CONFIRM CLOSE -- TRY AGAIN", true);
                                }
                            } else {
                                close_pane(troot, &mut tiles, id);
                                relayout = true;
                            }
                        }
                        ChromeAction::Menu { id, x, y, .. } => {
                            let (name, retained) = tiles
                                .get(&id)
                                .map(|t| (t.program.clone(), t.fate != Fate::Live))
                                .unwrap_or_default();
                            if menus.open(tile_menu(id, &name, !is_the_last(&tiles, id), retained), x, y, (x, y, 0, 0), &sheet, &mut gs) {
                                menu_leaf = None;
                            }
                        }
                        ChromeAction::OpenShell(id) => {
                            closed.remove(&id);
                            opened.insert(id);
                            relayout = true;
                        }
                    }
                }
                if let Some(leaf) = restart_req.take() {
                    // 14.6 Restart: a distinct NEW process in the same leaf --
                    // the surface (and so the leaf's place, weight and frame)
                    // survives; the transcript starts fresh.
                    if let Some(old) = tiles.remove(&leaf) {
                        if old.fate == Fate::Live {
                            say!("halcyond: tile {} is live; restart refused", leaf);
                            tiles.insert(leaf, old);
                        } else {
                            let sized = old.sized;
                            let (surf, argv, tag) = old.into_parts();
                            let budget = SESSION_SCROLLBACK_BUDGET / tiles.len().max(1);
                            // Restart revokes the previous program's routing token.
                            if let Some(p) = places.as_mut() { p.unregister_leaf(leaf); }
                            let place_addr = pane_channel(&mut places, leaf);
                            let again = surf.and_then(|surf| {
                                let size = if sized { (surf.w, surf.h) } else { leaf_size(troot, leaf, geom, &sheet) };
                                SessionTile::spawn(
                                    leaf, surf, size, geom, &argv, &tag, budget, place_addr.as_deref(), sheet.theme.terminal,
                                )
                            });
                            match again {
                                Some(t) => {
                                    say!("halcyond: tile {} restarted", leaf);
                                    tiles.insert(leaf, t);
                                }
                                None => {
                                    // The surface went with the failed spawn (its
                                    // drop destroys it): the leaf closes.
                                    say!("halcyond: tile {} restart failed -- closing", leaf);
                                    if let Some(p) = places.as_mut() { p.unregister_leaf(leaf); }
                                    closed.insert(leaf);
                                }
                            }
                            chrome_dirty = true;
                            // The old terminal's wait may have outlasted a dead
                            // compositor's mappings.
                            if ring.gone() {
                                continue;
                            }
                        }
                    }
                }
                if chrome_dirty {
                    chrome_dirty = false;
                    // The name: what the tile's program calls itself -- ut's
                    // `mark k=prog` at every prompt (BEACON.md 12.12), or a
                    // foreign program's OSC 0/2 title, latest wins -- else the
                    // command line's program (a tile whose program has not
                    // spoken yet, or never does). The fate and the command
                    // facts ride along for the Instrument header's metadata.
                    let describe = |leaf: u32| {
                        tiles.get(&leaf).map(|t| {
                            let title = t.tile.title.trim();
                            Described {
                                name: if title.is_empty() {
                                    t.program.clone()
                                } else {
                                    String::from(title)
                                },
                                trail: abbrev_home(t.tile.scrollback.cwd(), home.as_deref()),
                                fate: t.fate,
                                running: t.tile.running(),
                                last_exit: t.tile.scrollback.last_exit_code(),
                                dirty: false,
                            }
                        })
                    };
                    chrome.reconcile(troot, u32::MAX, &sheet, &mut gs, &describe, true, &opening(&relief));
                    for t in tiles.values_mut() {
                        t.trail_painted = String::from(t.tile.scrollback.cwd());
                    }
                }
                // Unconditionally, like the console path (TY-6 F8): free while
                // the bar is up, and a session whose first mint raced the
                // console's retire must not then wait on a relayout it may
                // never be fanned.
                status.rearm();
                status.ensure(&sheet);
                status.pump();
                let focused_leaf = chrome.focused().map(|(id, _, _)| *id);
                let (cwd, cmd, exit_code) = focused_leaf
                    .and_then(|l| tiles.get(&l))
                    .map(|t| {
                        (
                            t.tile.scrollback.cwd(),
                            t.tile.scrollback.last_command(),
                            t.tile.scrollback.last_exit_code(),
                        )
                    })
                    .unwrap_or(("", None, None));
                // The context's directory folds home to `~` like the trail (the
                // mockups' `transcript · ~/thylacine · ut ~`).
                let cwd = abbrev_home(cwd, home.as_deref());
                let notice = status.notice();
                let running = focused_leaf
                    .and_then(|l| tiles.get(&l))
                    .map_or(false, |t| t.tile.running());
                let mut sm = statusset::model_from(
                    chrome.focused(),
                    focused_leaf,
                    &cwd,
                    cmd,
                    exit_code,
                    notice,
                    running,
                    chrome.pane_count(),
                    chrome.workspaces(),
                    hints.clone(),
                );
                let reported = focused_leaf.and_then(|leaf| places.as_ref()?.reported(leaf));
                // A leaf without a terminal of the session's has only what is reported there.
                let tile = focused_leaf.and_then(|leaf| tiles.get(&leaf));
                sm.set_inspection(tile.and_then(|t| t.tile.insp()), reported);
                status.refresh(&sm, &sheet, &mut gs);
                // HALCYON-INSTRUMENT 8.1: the top rail -- the focused tile's
                // directory and name, the theme in force, the minute; its
                // buttons act under THIS session's authority (the layout
                // file), the picker and the help say what they are not yet.
                rail.rearm();
                if rail.ensure(&sheet) {
                    status.notify("NO MEMORY FOR THE TOP BAR", true);
                }
                let _ = rail.pump(&sheet, &mut gs);
                let title = focused_leaf
                    .and_then(|l| tiles.get(&l))
                    .map(|t| {
                        let title = t.tile.title.trim();
                        if title.is_empty() {
                            t.program.clone()
                        } else {
                            String::from(title)
                        }
                    })
                    .or_else(|| chrome.focused().map(|f| f.1.clone()))
                    .unwrap_or_default();
                let (hour, minute) = statusset::clock_hm();
                // Round 1 F6: the rail's chips and the workspace list were BOTH
                // pinned to a single workspace -- `RailModel::empty()` sets
                // `workspaces: 1` and the list opened with `workspace_menu(1, 0)`
                // -- so neither could ever show a second workspace, and the
                // session gate's leg (the menu opens, Esc dismisses) passed
                // either way. The real pair already existed on the ChromeSet,
                // feeding the bar; it simply never reached here. The header's
                // `active` is ONE-based, `RailModel.active` zero-based.
                let (ws_list, ws_active) = chrome
                    .workspaces()
                    .unwrap_or_else(|| (alloc::vec![1], 1));
                // S4: the model paints from POSITIONS and labels from NUMBERS, so
                // the active number is resolved to its position here -- the same
                // resolution `statusset::model_from` does for the bar.
                let ws_pos = ws_list.iter().position(|&n| n == ws_active).unwrap_or(0) as u8;
                let rm = RailModel {
                    cwd: cwd.clone(),
                    title,
                    theme: theme_name.clone(),
                    hour,
                    minute,
                    workspaces: ws_list.clone(),
                    active: ws_pos,
                    keymap: keys.name.clone(),
                    ..RailModel::empty()
                };
                rail.refresh(&rm, &sheet, &mut gs);
                for a in rail.take_actions() {
                    match a {
                        railset::RailAction::SplitH | railset::RailAction::SplitV => {
                            let dir = if a == railset::RailAction::SplitH { "h" } else { "v" };
                            if let Some(id) = focused_leaf {
                                if layout_verb(troot, &format!("split {} {}", id, dir)) {
                                    relayout = true;
                                } else {
                                    say!("halcyond: split {} on pane {} refused", dir, id);
                                    status.notify("SPLIT REFUSED", true);
                                }
                            }
                        }
                        railset::RailAction::Reset => {
                            // HALCYON-INSTRUMENT 9.5 / 14.5 (I-7): RESET asks
                            // first now -- the plan runs on the dialog's `reset`
                            // tag (the menu-service Dialog arm), never here.
                            if !menus.open_dialog(halcyond::dialog::Dialog::reset(), &sheet, &mut gs) {
                                status.notify("RESET REFUSED", true);
                            }
                        }
                        railset::RailAction::Theme { x, y } => {
                            // HALCYON-INSTRUMENT 9.4 (I-7): open the picker at the
                            // control's anchor, focused on the current theme.
                            let gallery = read_gallery();
                            if gallery.is_empty() {
                                say!("halcyond: no gallery themes to pick");
                                status.notify("NO THEMES", true);
                            } else {
                                let picker = halcyond::picker::Picker::build(gallery, &current_theme_id);
                                if menus.open_picker(picker, x, y, &sheet, &mut gs) {
                                    menu_leaf = None;
                                }
                            }
                        }
                        railset::RailAction::Help => {
                            // HALCYON-INSTRUMENT 9.5 (I-7b): the keyboard
                            // reference. Its rows are read from the compositor's
                            // `chords` file at every open, so they name the
                            // bindings in force -- never a literal, and a rebind
                            // is a rebind of the reference.
                            let text = read_file(troot, "chords").unwrap_or_default();
                            let h = halcyond::help::Help::from_chords(&text);
                            if h.rows.is_empty() {
                                say!("halcyond: no chords published -- no reference to show");
                                status.notify("NO CHORDS PUBLISHED", true);
                            } else if menus.open_help(h, &sheet, &mut gs) {
                                menu_leaf = None;
                            }
                        }
                        railset::RailAction::CloseFocused(id) => {
                            // 9.5 / 14.5 / 6.5 (I-7b): Super+Q, delivered here so
                            // that a running job can be asked about -- only this
                            // side knows there is one. NO final-tile protection
                            // (6.5): the chord is the structural act.
                            if let Some(t) = tiles.get(&id).filter(|t| t.tile.running()) {
                                let name = if t.tile.title.trim().is_empty() {
                                    t.program.clone()
                                } else {
                                    String::from(t.tile.title.trim())
                                };
                                let cmd = halcyond::rail::sanitise_cmd(t.tile.scrollback.last_command().unwrap_or(""));
                                pending_close = Some((id, 0, false));
                                if !menus.open_dialog(halcyond::dialog::Dialog::close_running(&name, &cmd), &sheet, &mut gs) {
                                    // The same refusal the header's x makes: never
                                    // close a RUNNING tile unasked (14.5 (i)).
                                    pending_close = None;
                                    status.notify("CANNOT CONFIRM CLOSE -- TRY AGAIN", true);
                                }
                            } else if close_pane(troot, &mut tiles, id) {
                                relayout = true;
                            } else {
                                // The compositor refused it (a pane this seat does
                                // not own). Say so: a chord that silently does
                                // nothing is worse than one that reports.
                                say!("halcyond: close of pane {} refused", id);
                                status.notify("CLOSE REFUSED", true);
                            }
                        }
                        railset::RailAction::ForgetHistory(id) => {
                            // HALCYON 14.13 / HALCYON-INSTRUMENT 9.3 (TC-1b):
                            // Super+K forgets the history of the tile this
                            // session hosts under `id`. Any other pane's is said
                            // and dropped: the record is never the compositor's,
                            // so there is nobody else to hand it to.
                            match tiles.get_mut(&id) {
                                Some(t) => {
                                    if t.tile.insp().is_some() {
                                        t.end_normal();
                                    }
                                    t.tile.forget_history();
                                    t.dirty = true;
                                    freed = true;
                                    say!("halcyond: session tile leaf={} history forgotten", id);
                                }
                                None => say!(
                                    "halcyond: history chord for pane {} -- no tile here, dropped",
                                    id
                                ),
                            }
                        }
                        railset::RailAction::Inspect(id) => match tiles.get_mut(&id) {
                            Some(t) => t.asked(),
                            None => say!("halcyond: inspect chord for pane {} -- no tile here, dropped", id),
                        },
                        railset::RailAction::Keymap { right, y } => {
                            let list = keymap::listed(&read_file(troot, keymap::LIST).unwrap_or_default());
                            if list.is_empty() {
                                say!("halcyond: no keyboard layouts to choose from");
                                status.notify("NO KEYBOARD LAYOUTS", true);
                            } else if menus.open_under(keymap::menu(&keys, &list), right, y, &sheet, &mut gs) {
                                menu_leaf = None;
                            }
                        }
                        railset::RailAction::Workspaces { x, y } => {
                            let wm = workspace_menu(&ws_list, ws_pos);
                            if menus.open(wm, x, y, (x, y, 0, 0), &sheet, &mut gs) {
                                menu_leaf = None;
                            }
                        }
                        railset::RailAction::Workspace(n) => {
                            // The chip ACTS, under this session's own authority,
                            // the way every other rail button does: the
                            // compositor's `workspace` verb on the layout file
                            // (W-2b). It used to only log.
                            //
                            // S4: `n` is already the workspace NUMBER -- railset
                            // maps the chip's position through the model's list --
                            // so it goes on the wire as-is. Adding one here would
                            // switch to the wrong workspace the moment the set is
                            // sparse.
                            let _ = layout_verb(troot, &format!("workspace {}", n as u32));
                        }
                        railset::RailAction::ChipsScroll(_) => {}
                    }
                }
            }

            // If any tile needs a paint (a new tile, a resize), render before we
            // block, so no dirty tile waits on the next wake. A live tile whose
            // paint a synchronized frame holds waits in the poll instead, for the
            // rest of its frame or the hold's deadline; looping back for it would
            // spin without ever reading the frame's close (14.3).
            if tiles
                .values()
                .any(|t| t.drawable() && t.dirty && !(t.exit.is_none() && t.tile.waits()))
            {
                continue;
            }
            // Likewise a TEV_LAYOUT reaped after the reconcile above (the pumps
            // below it poll the chrome, the bar and the rail): reconcile before
            // blocking, or the notice waits for an unrelated wake.
            if ring.layout_hint() {
                continue;
            }
            // FRAME is opt-in (TAPESTRY 18.4) and halcyond arms none, so no tick
            // re-runs a pass any more. An event a later pump filed for a surface
            // this pass already drained (the ring fd no longer shows it), and a
            // notice a rail action raised after the bar's refresh, get it here.
            if ring.take_stranded() || (up_announced && status.notice_owed()) {
                continue;
            }
        }

        // (4) Block: poll { ring | each LIVE tile's up-pipe }. A dead/crashed
        // tile's pipe is skipped (EOF'd); its surface events still arrive via
        // the ring. While the compositor is gone there is no ring to wait on.
        let mut fds: Vec<TPollFd> = Vec::with_capacity(1 + tiles.len());
        if down.is_none() {
            fds.push(TPollFd {
                fd: ring.poll_fd(),
                events: T_POLLIN,
                revents: 0,
            });
        }
        // up_leaves[i] <-> fds[i + base].
        let base = fds.len();
        let mut up_leaves: Vec<u32> = Vec::with_capacity(tiles.len());
        for (&leaf, t) in tiles.iter() {
            if t.exit.is_none() {
                fds.push(TPollFd {
                    fd: t.up_fd as i32,
                    events: T_POLLIN,
                    revents: 0,
                });
                up_leaves.push(leaf);
            }
        }
        // (4a) I-47 (14.7.2): the per-pane inline-media place service joins the
        // wait so a `view` write wakes the loop. Appended AFTER the up entries
        // (the up_leaves[i] <-> fds[i + base] map is untouched) and BEFORE the down
        // entries (so it counts toward the POLL_MAX_NFDS cap); serviced below by
        // its own non-blocking pass. One worker notice fd represents the whole
        // service; parsing and image delivery still run on this UI thread.
        if let Some(p) = places.as_ref() {
            p.push_fds(&mut fds);
        }
        // The account's word that memory runs short or no longer does.
        let watched = watch.as_ref().map(|w| {
            fds.push(TPollFd { fd: w.poll_fd(), events: T_POLLIN, revents: 0 });
            fds.len() - 1
        });
        // Undelivered input wakes the loop when its pipe has room. Appended
        // AFTER the up entries, so the up_leaves[i] <-> fds[i + base] map holds;
        // capped at the kernel's set ceiling. A tile left OUT has nothing
        // watching its pipe, and a quiet session would park on it forever
        // (a lost wake: readiness the set cannot see) -- so the wait is then
        // bounded instead, and the omitted tile is drained on that tick.
        let mut omitted = false;
        for t in tiles.values() {
            if t.exit.is_none() && !t.down.is_empty() {
                if fds.len() >= POLL_MAX_NFDS {
                    omitted = true;
                    break;
                }
                fds.push(TPollFd {
                    fd: t.down_fd as i32,
                    events: T_POLLOUT,
                    revents: 0,
                });
            }
        }
        let nfds = fds.len();
        let searching = tiles.values().any(|t| t.tile.insp().is_some_and(|i| i.searching()));
        let timeout = if searching {
            0 // The next slice.
        } else if places.as_ref().is_some_and(|p| p.runnable()) {
            0 // Buffered complete service frames need no new descriptor edge.
        } else if init.is_some() {
            INIT_REAP_POLL_MS
        } else if omitted {
            DOWN_OMITTED_POLL_MS
        } else {
            -1
        };
        // A transient status notice expires on the clock (8.2): wake for it,
        // so the live model returns without waiting on an unrelated event;
        // and the rails' clocks turn with the minute.
        let clock = statusset::clock_timeout_ms();
        let timeout = libhalcyon::motion::fold_timeout(timeout, Some(clock));
        let timeout = libhalcyon::motion::fold_timeout(timeout, status.notice_timeout_ms());
        // Section 10's caret blink is the THIRD deadline. It is the distance
        // to the next STEP, not `FRAME_MS`: a two-valued function changes
        // twice per period, so a frame-rate wake would paint nothing on 33 of
        // every 34 wakes (68.75 frames per 1100 ms, two of them useful).
        // Folded only while a caret is
        // actually on screen -- every tile may be retained, or every child
        // may have hidden its cursor, and then there is nothing to wake for.
        // Re-sampled here rather than reused from (0e) so the deadline is
        // measured from the wait it bounds.
        let caret_tick = if motion && tiles.values().any(|t| t.drawable() && t.tile.paints_caret(inst_profile)) {
            Some(libhalcyon::motion::caret_next_step_ms(
                libthyla_rs::time::monotonic_ns() / 1_000_000,
            ))
        } else {
            None
        };
        let timeout = libhalcyon::motion::fold_timeout(timeout, caret_tick);
        // A held paint is due at its bound whatever the program does
        // (HALCYON 14.3), so the wait ends there at the latest.
        let hold_now = libthyla_rs::time::monotonic_ns();
        let hold_due = tiles
            .values()
            .filter(|t| t.drawable() && t.dirty && t.exit.is_none())
            .filter_map(|t| t.tile.hold.due_ms(hold_now))
            .min();
        let timeout = libhalcyon::motion::fold_timeout(timeout, hold_due);
        // A press that waits for a page's repaint is due then too, unless it waits
        // for the program's own frame first.
        let page_due = tiles
            .values()
            .filter(|t| t.turns.keeps() && !t.tile.waits())
            .filter_map(|t| t.tile.page.due_ms(hold_now))
            .min();
        let timeout = libhalcyon::motion::fold_timeout(timeout, page_due);
        // A terminal hung up is reaped soon after it exits; one to bind afresh
        // and a tile waiting for a pane have their times.
        let timeout = libhalcyon::motion::fold_timeout(
            timeout,
            (!dying.is_empty()).then_some(TEARDOWN_POLL_MS as i32),
        );
        // Again, for what went since (3a).
        let held = pixels_held(&tiles, &chrome, &menus);
        relief.holds(held, hold_now);
        chrome.holds(held, hold_now);
        let due = [
            rebinds.deadline(),
            (down.is_none() && tiles.keys().any(|&k| relayout::is_waiting(k))).then_some(waiting_due),
            relief.deadline(),
            chrome.deadline(),
            ballast.deadline(halcyond::aside::is_whole(), hold_now),
            // What (3a) and the chrome changed is reconciled in the next pass.
            (relayout && down.is_none()).then_some(hold_now),
            tiles.values().filter(|t| t.drawable() && !t.dirty).filter_map(|t| t.tile.drag_due()).min(),
        ];
        let timeout = libhalcyon::motion::fold_timeout(
            timeout,
            due.into_iter().flatten().min().map(|t| {
                (t.saturating_sub(hold_now).div_ceil(1_000_000)).min(i32::MAX as u64) as i32
            }),
        );
        // While the compositor is gone the wait ends at the next try.
        let timeout = libhalcyon::motion::fold_timeout(
            timeout,
            down.as_ref().map(|p| {
                p.wait_ms(libthyla_rs::time::monotonic_ns()).min(i32::MAX as u64) as i32
            }),
        );
        // Test builds: an open latency burst says its line once it is over, so
        // the wait ends there at the latest; an idle session has none open.
        #[cfg(feature = "test-mode")]
        let timeout = {
            let now = libthyla_rs::time::monotonic_ns();
            let queued = tiles.values().filter(|t| t.lat_took && !t.down.is_empty()).count() as u32;
            if let Some(burst) = lat.end(now, queued) {
                // One write: no other program's line falls between the two.
                say!("{}\n{}", burst.split, burst.line);
                if let Some(line) = idle_line.take() {
                    say!("{}", line);
                }
                for t in tiles.values_mut() {
                    t.lat_key_ns = 0;
                    t.lat_echoed = false;
                    t.lat_out = false;
                    t.lat_took = false;
                }
            }
            lat.waiting(now);
            let due = lat.due_ms(now, queued).map(|ms| ms.min(i32::MAX as u64) as i32);
            libhalcyon::motion::fold_timeout(timeout, due)
        };
        // While the compositor is gone the set can be empty (every tile
        // retained, no media service), which the native poll refuses: the
        // wait is then a sleep to the next try.
        let polled = if nfds == 0 {
            let _ = sleep(Duration::from_millis(timeout.max(0) as u64));
            0
        } else {
            unsafe { t_poll(fds.as_mut_ptr(), nfds, timeout) }
        };
        // Test builds: while no burst is open, why the loop woke.
        #[cfg(feature = "test-mode")]
        {
            let now = libthyla_rs::time::monotonic_ns();
            lat.woke(now);
            if lat.is_open() {
                if let Some(line) = idle.stretch_end(now) {
                    idle_line = Some(line);
                }
            } else if polled >= 0 {
                let n_up = up_leaves.len();
                let ring_ready = base == 1 && fds[0].revents != 0;
                let up_ready = fds[base..base + n_up].iter().any(|f| f.revents != 0);
                let other_ready = fds[base + n_up..].iter().any(|f| f.revents != 0);
                if let Some(line) = idle.polled(now, timeout, polled, ring_ready, up_ready, other_ready) {
                    say!("{}", line);
                }
            }
        }
        if polled < 0 {
            say!("halcyond: session poll failed; exiting");
            logout = Some(1);
            break;
        }
        // (4b) Before anybody is refused the caches go, and what others gave back is
        // looked for (SHARED-MEMORY-ACCOUNTING 19).
        if let (Some(w), Some(_)) = (watch.as_mut(), watched.filter(|&i| fds[i].revents != 0)) {
            let now = libthyla_rs::time::monotonic_ns();
            match w.news(now) {
                Ok(Some(News::Short)) => {
                    #[cfg(feature = "test-mode")]
                    say!("halcyond: memory runs short");
                    drop_caches(&ring, &mut gs, Leaves::Most);
                }
                Ok(Some(News::Eased)) => {
                    relief.eased(now);
                    chrome.eased(now);
                    ballast.eased(now);
                    own_due = !own;
                }
                Ok(None) => {}
                Err(rc) => {
                    say!("halcyond: the watch on the memory account ended: {}", rc);
                    watch = None;
                }
            }
        }
        for t in tiles.values_mut() {
            if t.exit.is_none() && !t.down.is_empty() {
                t.drain_down();
                #[cfg(feature = "test-mode")]
                if t.lat_key_ns != 0 && t.lat_legs.written == 0 && t.down.is_empty() {
                    t.lat_legs.written = libthyla_rs::time::monotonic_ns();
                }
            }
        }

        // (4b) The text stream orders inline objects; the per-tile raster
        // cache owns retention. Text and rasters each receive half of the
        // ONE session budget. Admit against the smallest live cache as well
        // as the heap residual, so a successful upload fits its pane even
        // after the budget was redistributed by a new split. MAX_PANES bounds
        // this share above the place server's 64 Kpx admission floor, unless
        // the tiles have stopped growing: then there is no image.
        if let Some(p) = places.as_mut() {
            let stored_cap = tiles.values().map(|t| t.tile.media.max_pixels())
                .min().unwrap_or(0);
            let room = (!ballast.used()).then(|| ring.figures().room.saturating_sub(ballast.beside as u64));
            p.set_budget(place_limits(&gs, stored_cap, room), place_residual(&gs));
            if let Err(error) = p.service() {
                say!("halcyond: media readiness failed: {:?}; ending session", error);
                logout = Some(1);
                break;
            }
            if let Some(done) = p.take_copied() {
                for t in tiles.values_mut() {
                    t.dirty |= t.tile.insp_mut().is_some_and(|i| i.taken(done.is_ok()));
                }
                #[cfg(feature = "test-mode")]
                say!("halcyond: session clipboard {:?}", done);
                let (words, refusal) = Note::of_copy(done).words();
                status.notify(words, refusal);
            }
            for img in p.take_completed() {
                if let Some(t) = tiles.get_mut(&img.leaf) {
                    if !t.tile.place_image(img.id, img.w, img.h, img.argb) {
                        if let Some(n) = refused_quiet.next() {
                            say!("halcyond: session inline leaf={} cache refused ({} so far)", img.leaf, n);
                        }
                        continue;
                    }
                    if let Some(n) = placed_quiet.next() {
                        say!("halcyond: session inline leaf={} {}x{} ({} so far)", img.leaf, img.w, img.h, n);
                    }
                    t.dirty = true;
                }
            }
        }

        // (5) Ingest each readable tile's records. up_leaves[i] <-> fds[i + base].
        let mut reap: Vec<u32> = Vec::new();
        for (i, &leaf) in up_leaves.iter().enumerate() {
            if fds[i + base].revents & (T_POLLIN | T_POLLHUP) == 0 {
                continue;
            }
            let Some(t) = tiles.get_mut(&leaf) else {
                continue;
            };
            let ingested = t.ingest(&mut inbuf, &mut places);
            if core::mem::take(&mut t.announced) {
                rebinds.settled(leaf);
            }
            match ingested {
                Ingested::Live => {
                    #[cfg(feature = "test-mode")]
                    {
                        if t.lat_key_ns != 0 {
                            if !t.lat_echoed {
                                t.lat_legs.echoed = libthyla_rs::time::monotonic_ns();
                            }
                            t.lat_echoed = true;
                        }
                        if lat.is_open() && t.lat_took {
                            t.lat_out = true;
                        }
                    }
                    if !ingest_announced {
                        ingest_announced = true;
                        say!("halcyond: session tile ingest live");
                    }
                }
                Ingested::Ended(code) if !inst_profile => {
                    if code == 0 {
                        say!(
                            "halcyond: session tile leaf={} exited (code {}) -- closing",
                            leaf,
                            code
                        );
                        // The shell exited: collapse the leaf (tmux rule). The
                        // `closed` set guarantees no respawn even if the verb is
                        // refused; the tile is reaped here.
                        t.exit = Some(code);
                        closed.insert(leaf);
                        // While the compositor is gone, or the tile waits for
                        // a pane, there is none to close.
                        if t.surf.is_some() {
                            layout_verb(troot, &format!("close {}", leaf));
                        }
                        relayout = true;
                        reap.push(leaf);
                    } else {
                        // Legacy: a non-clean end freezes the tile as an
                        // affordance (14.11.10), as it always did.
                        say!(
                            "halcyond: session tile leaf={} crashed -- affordance held",
                            leaf
                        );
                        t.exit = Some(1);
                        t.dirty = true;
                        let _ = t.child.kill();
                    }
                }
                Ingested::Disconnected | Ingested::Crashed if !inst_profile => {
                    // The crash-isolated parser died or the stream desynced:
                    // freeze the tile as an affordance (14.11.10), stop polling
                    // its pipe, kill the kaua-term. Reaped when the user closes
                    // the leaf. Contained -- the environment lives on.
                    say!(
                        "halcyond: session tile leaf={} crashed -- affordance held",
                        leaf
                    );
                    t.exit = Some(1);
                    t.dirty = true;
                    let _ = t.child.kill();
                }
                // HALCYON-INSTRUMENT 14.6: under Instrument a gone child is a
                // RETAINED tile -- header, order, body and title kept, the
                // metadata its word, no caret -- until the user closes or
                // restarts it; nothing is cleared, nothing restarts itself.
                Ingested::Ended(code) => {
                    say!(
                        "halcyond: session tile leaf={} ended (exit {}) -- retained",
                        leaf,
                        code
                    );
                    t.retain(Fate::Ended(code), code);
                    chrome_dirty = true;
                }
                Ingested::Disconnected => {
                    say!("halcyond: session tile leaf={} disconnected -- retained", leaf);
                    t.retain(Fate::Disconnected, 1);
                    chrome_dirty = true;
                }
                Ingested::Crashed => {
                    say!("halcyond: session tile leaf={} crashed -- retained", leaf);
                    t.retain(Fate::Crashed, 1);
                    chrome_dirty = true;
                }
            }
        }
        for leaf in reap {
            if let Some(t) = tiles.remove(&leaf) {
                if let Some(p) = places.as_mut() {
                    p.unregister_leaf(leaf);
                }
                dying.push(t.hang_up(libthyla_rs::time::monotonic_ns()));
            }
        }
        // One that waits to be opened may get the memory of the last one that went,
        // and one that was split since the layout was read is seen in the next pass.
        let seen = if down.is_some() { Seen::Nobody } else { Seen::Before };
        match when_none_is_left(!tiles.is_empty(), !opening(&relief).is_empty(), seen) {
            Next::GoOn => {}
            Next::ReadLayout => relayout = true,
            Next::End => break,
        }
    }

    // Teardown: every surviving tile (its Surface drop says `destroy`; the
    // child is killed + reaped). login's wait() then returns -> getty -> the
    // next login -> aurora un-backgrounds + resumes (14.12 step 4).
    let code = logout.unwrap_or(0);
    say!("halcyond: session logout (code {})", code);
    // A still-running init script does not outlive the session.
    if let Some(mut c) = init.take() {
        let _ = c.kill();
        let _ = c.wait();
    }
    // One grace for all (r2 C-F3): every tile is hung up first, then all
    // are waited against a single deadline, then the stragglers killed --
    // not N serial graces (up to 64 s at MAX_PANES before login could
    // start unbinding).
    end_terminals(core::mem::take(&mut tiles).into_values().collect(), dying);
    code as i64
}

/// The compositor died (COMPOSITOR-SUPERVISION 6, votes M98 and M100): every
/// surface goes at once, each tile's and each set's, before the kernel's
/// orphan reaper takes their mappings, and the seat lane set up on that
/// compositor owes nothing now. The tiles run on; the sets stay empty on the
/// dead ring until the re-attach hands them the new one.
fn session_gone(
    ring: &EventRing,
    tiles: &mut BTreeMap<u32, SessionTile>,
    places: &mut Option<PanePlaceServer>,
    chrome: &mut chromeset::ChromeSet,
    menus: &mut menuset::MenuSet,
    status: &mut statusset::StatusBar,
    rail: &mut railset::RailBar,
) -> Reattach {
    if let Some(p) = places.as_mut() {
        p.compositor_gone();
    }
    for t in tiles.values_mut() {
        t.drop_surface();
    }
    *chrome = chromeset::ChromeSet::new(ring.clone());
    *menus = menuset::MenuSet::new(ring.clone());
    *status = statusset::StatusBar::new(ring.clone());
    *rail = railset::RailBar::new(ring.clone());
    say!(
        "halcyond: compositor gone; session re-attaching within {} s",
        tapestry::COMPOSITOR_RETURN_MS / 1000
    );
    Reattach::begin(libthyla_rs::time::monotonic_ns())
}

/// The compositor took a tile's surface, and the pane with it. The tile and its
/// program go on, and wait for another pane (`place_waiting`).
fn surface_lost(tiles: &mut BTreeMap<u32, SessionTile>, places: &mut Option<PanePlaceServer>, leaf: u32) {
    let Some(mut t) = tiles.remove(&leaf) else {
        return;
    };
    let key = relayout::free_waiting_key(|k| tiles.contains_key(&k));
    t.drop_surface();
    t.sized = false;
    t.goes = false;
    t.leaf = key;
    if let Some(p) = places.as_mut() {
        if !p.rehome(leaf, key) {
            say!("halcyond: pane route of tile {} not kept", leaf);
        }
    }
    tiles.insert(key, t);
    say!("halcyond: tile {} lost its surface and waits for a pane; its program runs on", leaf);
}

/// A new session with the compositor, whose surfaces leave this program the room it
/// needs for itself.
fn new_ring() -> Result<EventRing, TapError> {
    let r = EventRing::connect_sqpoll()?;
    let d = r.display_info().unwrap_or(DisplayInfo { w: 0, h: 0, scale: scale::SCALE_MIN });
    r.keep_free(Keep::on(d.w, d.h, d.scale));
    Ok(r)
}

/// The size a rebuild mints every surface at, and a session with no other tile its
/// only one. A tile's pixels are three slots of
/// its size out of one budget that holds a display's worth for a few tiles only,
/// so the compositor sizes each tile when it shows it.
const UNSIZED: u32 = 1;

/// One try at a compositor that came back: a new SQPOLL ring, the session
/// declared on it again (a refusal retried as at the start, then tolerated),
/// and the session's first surface there, which holds its place and is then
/// the surface of the tile rebuilt in its pane.
fn attach_once() -> Result<(EventRing, Surface, bool), TapError> {
    let r = new_ring()?;
    let mut declared = false;
    for i in 0..DECLARE_TRIES {
        match r.global_ctl("session on") {
            Ok(()) => {
                declared = true;
                break;
            }
            Err(TapError::Gone) => return Err(TapError::Gone),
            Err(_) if i + 1 < DECLARE_TRIES => {
                let _ = sleep(Duration::from_millis(CONNECT_DELAY_MS));
            }
            Err(e) => say!("halcyond: session declare refused {:?} -- running UNDECLARED", e),
        }
    }
    let s = Surface::open_storage_on(&r, UNSIZED, UNSIZED)?;
    let declared = declared && r.global_ctl("session on").is_ok();
    Ok((r, s, declared))
}

/// The session's theme, scale, motion and keyboard layout, said again to a compositor that came
/// back before anything is laid out on it. A scale chosen while the session ran
/// was the old compositor's: the same display coming back at another one gets
/// it again.
fn restate(ring: &EventRing, motion_word: Option<&str>, keymap_asked: Option<&str>, sheet: &Sheet, display: &DisplayInfo) {
    let _ = push_theme(ring, &sheet.bundle());
    request_env_scale(ring);
    if ring
        .display_info()
        .is_some_and(|d| (d.w, d.h) == (display.w, display.h) && d.scale != sheet.scale)
    {
        request_scale(ring, &format!("{}", sheet.scale), "as before the compositor restart");
    }
    request_env_motion(ring, libhalcyon::motion::stated(motion_word));
    if let Some(choice) = keymap_asked {
        request_keymap(ring, choice, "as before the compositor restart");
    }
}

/// Mount the compositor's tree at /dev/tapestry in this namespace, which each
/// terminal spawned from now on copies (vote M106). The mount newns made at
/// login named the compositor that died; terminals already running keep it.
/// A failure is said and ends nothing.
fn mount_tapestry() {
    const SERVICE: &str = "/srv/tapestry";
    const POINT: &str = "/dev/tapestry";
    // SAFETY: SVC wrappers over static paths; the mount holds its own
    // reference to the root, so the descriptor is closed either way.
    let rc = unsafe {
        let root = libthyla_rs::t_open(
            libthyla_rs::T_WALK_OPEN_FROM_ROOT,
            SERVICE.as_ptr(),
            SERVICE.len(),
            libthyla_rs::T_OREAD,
        );
        if root < 0 {
            root
        } else {
            let rc = libthyla_rs::t_mount(POINT.as_ptr(), POINT.len(), root, T_MREPL);
            let _ = libthyla_rs::t_close(root);
            rc
        }
    };
    if rc < 0 {
        say!("halcyond: {} not mounted again: {}", POINT, libthyla_rs::err::Error::from(-(rc as i32)));
    } else {
        say!("halcyond: {} mounted again", POINT);
    }
}

/// What a re-attach made: the new ring and the session's state on it.
struct Reattached {
    ring: EventRing,
    declared: bool,
    /// The display (the create hint for later tiles).
    disp: (u32, u32),
    /// Each rebuilt workspace's dump, under the new pane ids.
    copies: Copies,
    /// Tiles no pane took, which run on and wait for one.
    waiting: usize,
}

/// One try at a compositor that came back (COMPOSITOR-SUPERVISION 6 and 10,
/// votes M99 and M100): the session's theme, scale and motion are said again,
/// every workspace's last-seen tree is rebuilt and each tile returned to its
/// pane (`rebuild`). A tile no pane takes keeps its program and waits
/// (`place_waiting`). Then the tiles and their routes take the new pane ids,
/// the seat lane re-joins before any present on the new connection, and every
/// tile's status is said again. On an error every surface the try made is
/// dropped and nothing has moved.
fn reattach_session(
    tiles: &mut BTreeMap<u32, SessionTile>,
    copies: &Copies,
    places: &mut Option<PanePlaceServer>,
    rebinds: &mut Rebinds,
    instrument: bool,
    motion_word: Option<&str>,
    keymap_asked: Option<&str>,
    sheet: &Sheet,
    display: &DisplayInfo,
) -> Result<Reattached, TapError> {
    let (ring, first, declared) = attach_once()?;
    let disp = ring.display_dims().ok_or(TapError::Protocol)?;
    if declared {
        restate(&ring, motion_word, keymap_asked, sheet, display);
    }
    let (mut moved, fresh) = match rebuild(&ring, first, declared, tiles, copies, instrument) {
        Ok(x) => x,
        Err(e) => {
            for t in tiles.values_mut() {
                t.drop_surface();
            }
            return Err(e);
        }
    };
    let mut waiting = 0;
    for (old, mut t) in core::mem::take(tiles) {
        let new = match moved.iter().find(|&&(o, _)| o == old) {
            Some(&(_, new)) => new,
            None => {
                let key = relayout::waiting_key(waiting);
                waiting += 1;
                moved.push((old, key));
                say!("halcyond: tile {} waits for a pane; its program runs on", old);
                key
            }
        };
        t.leaf = new;
        t.sized = false;
        tiles.insert(new, t);
    }
    if let Some(p) = places.as_mut() {
        if !p.rekey(&moved) {
            say!("halcyond: pane routes not moved to the new panes");
        }
        // Before any present on the new connection (vote M100); until the
        // owner has joined, the lane admits nothing.
        if let Err(e) = p.rejoin(&ring) {
            say!("halcyond: seat lane not rejoined ({:?}); clipboard and terminal interaction unavailable", e);
        }
        // The old compositor's death retired every terminal's binding
        // (vote M101): each host binds afresh against this one, in turn.
        let mut n = 0;
        for (&leaf, t) in tiles.iter() {
            if t.surf.is_some() && t.exit.is_none() {
                rebinds.add(leaf);
                n += 1;
            }
        }
        say!("halcyond: {} terminals to bind afresh", n);
    }
    if declared {
        for (&leaf, t) in tiles.iter() {
            restate_status(&ring, leaf, t);
        }
    }
    Ok(Reattached {
        ring,
        declared,
        disp,
        copies: fresh,
        waiting,
    })
}

/// A tile's last exit, said to a compositor that has not heard it.
fn restate_status(ring: &EventRing, leaf: u32, t: &SessionTile) {
    if t.surf.is_none() {
        return;
    }
    if let Some(code) = t.tile.scrollback.last_exit_code() {
        let st = if code == 0 { "ok" } else { "err" };
        let _ = ring.global_ctl(&format!("tag {} status {}", leaf, st));
    }
}

/// What the user is told of a tile that has no pixels, or keeps those of its old
/// size. To be shown anew is what makes the compositor offer them again.
fn no_pixels(why: &TapError) -> &'static str {
    match why {
        // It is asked for again by itself; after the other two its offer is over.
        TapError::NoRoom => "No memory for this tile's display; it returns when memory is free",
        TapError::Map => "No memory for this tile's display; switch away and back to retry",
        _ => "Tile display unavailable; switch away and back to retry",
    }
}

/// How often a tile without a pane is offered to the compositor again.
const WAITING_RETRY_NS: u64 = 1_000_000_000;

/// One try for the tiles no pane took: each goes where the compositor puts any
/// new window, on the workspace shown, until one is refused. True if any found
/// a pane.
fn place_waiting(
    ring: &EventRing,
    tiles: &mut BTreeMap<u32, SessionTile>,
    places: &mut Option<PanePlaceServer>,
    rebinds: &mut Rebinds,
) -> Result<bool, TapError> {
    let keys: Vec<u32> = tiles.keys().copied().filter(|&k| relayout::is_waiting(k)).collect();
    let mut any = false;
    for key in keys {
        let surf = match Surface::open_storage_on(ring, UNSIZED, UNSIZED) {
            Ok(s) => s,
            Err(TapError::Gone) => return Err(TapError::Gone),
            Err(_) => break,
        };
        let Some(leaf) = leaf_hosting(ring.root(), surf.id) else {
            break;
        };
        let Some(mut t) = tiles.remove(&key) else {
            continue;
        };
        tag_pane(ring.root(), leaf, &t.tag);
        t.leaf = leaf;
        t.surf = Some(surf);
        t.sized = false;
        t.dirty = true;
        if let Some(p) = places.as_mut() {
            if !p.rehome(key, leaf) {
                say!("halcyond: pane route not moved to pane {}", leaf);
            }
            if t.exit.is_none() {
                rebinds.add(leaf);
            }
        }
        restate_status(ring, leaf, &t);
        tiles.insert(leaf, t);
        any = true;
        say!("halcyond: a waiting tile found pane {}", leaf);
    }
    Ok(any)
}

/// The tree under the session root, with its pane ids.
fn read_dump(troot: i64) -> Option<Dump> {
    read_file(troot, "layout").and_then(|t| dump::parse_dump(&t))
}

/// One write on a file under the session root; the rc.
fn root_write(troot: i64, rel: &str, data: &str) -> i64 {
    // SAFETY: SVC wrappers over this thread's own buffers.
    let fd = unsafe { libthyla_rs::t_open(troot, rel.as_ptr(), rel.len(), libthyla_rs::T_OWRITE) };
    if fd < 0 {
        return fd;
    }
    let rc = unsafe { t_write(fd, data.as_ptr(), data.len()) };
    unsafe { libthyla_rs::t_close(fd) };
    rc
}

/// One layout verb, retried through its own budget; the rc.
fn verb_rc(troot: i64, cmd: &str) -> i64 {
    layout_rc_in(troot, cmd, &mut chromeset::VerbBudget::pass())
}

/// A pane's tag is its tile's command line (`tile_command`).
fn tag_pane(troot: i64, leaf: u32, tag: &str) {
    if !tag.is_empty() {
        let _ = root_write(troot, &format!("pane/{}/tag", leaf), tag);
    }
}

/// The pane a workspace a switch makes fresh starts from: its one root leaf,
/// which is the session's (tapestryd stamps the session's principal on the
/// roots it mints while a session is declared).
fn fresh_root(troot: i64, n: u8) -> Option<u32> {
    if verb_rc(troot, &format!("workspace {}", n)) < 0 {
        return None;
    }
    match read_dump(troot)?.rows.as_slice() {
        [(_, dump::DumpRow::Leaf { id, surface: None })] => Some(*id),
        _ => None,
    }
}

/// Close a pane of the rebuild's that ended up with no tile, so that no later
/// reconcile fills it with a shell. Another client's window may be in it.
fn close_empty(troot: i64, leaf: u32) {
    let empty = dump::DumpRow::Leaf { id: leaf, surface: None };
    if read_dump(troot).is_some_and(|d| d.rows.iter().any(|(_, r)| *r == empty)) {
        let _ = verb_rc(troot, &format!("close {}", leaf));
    }
}

/// Close every empty leaf on screen but `keep`, so a build that stopped part
/// way leaves no pane a later reconcile would fill with a shell.
fn undo_build(troot: i64, keep: &[u32]) {
    let Some(d) = read_dump(troot) else {
        return;
    };
    for (_, r) in &d.rows {
        if let dump::DumpRow::Leaf { id, surface: None } = r {
            if !keep.contains(id) {
                let _ = verb_rc(troot, &format!("close {}", id));
            }
        }
    }
}

/// Grow `tree` out of the pane `leaf`: the plan, and the pane of each of its
/// leaves. A tree that moved while it grew (another client re-attached a
/// window into it) is undone and grown once more from what stands.
fn grow(
    troot: i64,
    leaf: u32,
    tree: &LayoutNode,
) -> Result<(skeleton::Plan, Vec<Option<u32>>), dump::BuildError> {
    let mut again = true;
    loop {
        let prev = read_dump(troot).ok_or(dump::BuildError::Unreadable)?;
        let keep = prev.leaf_ids();
        let plan = skeleton::plan(tree, prev.parent_mode_of(leaf));
        match dump::build(&plan, leaf, prev, |c| verb_rc(troot, c), || read_dump(troot)) {
            Ok(ids) => return Ok((plan, ids)),
            Err(e) => {
                undo_build(troot, &keep);
                if !again || !matches!(e, dump::BuildError::Diverged { .. }) {
                    return Err(e);
                }
                again = false;
            }
        }
    }
}

/// A surface in the empty pane `leaf`, for tile `old`. None: said.
fn claim_pane(ring: &EventRing, leaf: u32, old: u32) -> Result<Option<Surface>, TapError> {
    let Some(token) = mint_claim(ring.root(), leaf) else {
        say!("halcyond: pane {} not claimable; tile {} is placed anew", leaf, old);
        return Ok(None);
    };
    match Surface::open_storage_claim_on(ring, UNSIZED, UNSIZED, token) {
        Ok(s) => Ok(Some(s)),
        Err(TapError::Gone) => Err(TapError::Gone),
        Err(e) => {
            say!("halcyond: pane {} refused tile {} ({:?}); it is placed anew", leaf, old, e);
            Ok(None)
        }
    }
}

/// Rebuild every workspace's last-seen tree on the session's own connection
/// and return each tile to its pane (vote M99). The workspace the compositor
/// opened on grows out of the pane of `first`, the session's first surface,
/// which the tile planned there takes over; every other one out of the root a
/// switch makes. Each is finished -- tiles hosted, focus replayed -- before the
/// next, so the vanish rule never takes it. A tile no copy places (moved to a
/// workspace not seen since) or whose pane could not be made goes where the
/// compositor puts any new window: on the workspace that was on screen, which
/// is restored last, else on one with room. Returns the new pane of each tile
/// that has one, as (old, new), and the new copies.
fn rebuild(
    ring: &EventRing,
    first: Surface,
    declared: bool,
    tiles: &mut BTreeMap<u32, SessionTile>,
    copies: &Copies,
    instrument: bool,
) -> Result<(Vec<(u32, u32)>, Copies), TapError> {
    let troot = ring.root();
    let text = read_file(troot, "layout").ok_or(TapError::Protocol)?;
    let (_, w0) = halcyond::chrome::parse_workspaces(&text).ok_or(TapError::Protocol)?;
    let at = dump::parse_dump(&text)
        .and_then(|d| d.leaf_hosting(first.id))
        .ok_or(TapError::Protocol)?;
    let mut first = Some(first);
    let mut moved: Vec<(u32, u32)> = Vec::new();
    // The tiles off screen at the end, which owe the compositor their pixels.
    let mut away: Vec<u32> = Vec::new();
    // The tile with the focus on the workspace shown at the end.
    let mut focused: Option<u32> = None;
    let mut fresh = Copies::new();
    let shown = if declared { copies.active().unwrap_or(w0) } else { w0 };
    let order = copies
        .iter()
        .filter(|&(n, _)| n == w0)
        .chain(copies.iter().filter(|&(n, _)| n != w0));
    for (n, saved) in order {
        // An undeclared connection may not switch workspaces: its tiles are
        // placed anew below.
        if n != w0 && !declared {
            continue;
        }
        // A stale copy may name a tile another copy already placed.
        let live = |id: u32| tiles.get(&id).is_some_and(|t| t.surf.is_none());
        let Some(tree) = relayout::fold(saved, live, instrument) else {
            continue;
        };
        if n == shown {
            focused = relayout::focused_tile(&tree);
        }
        let Some(root) = (if n == w0 { Some(at) } else { fresh_root(troot, n) }) else {
            say!("halcyond: workspace {} not rebuilt (no pane to grow it from)", n);
            continue;
        };
        let (plan, ids) = match grow(troot, root, &tree) {
            Ok(x) => x,
            Err(e) => {
                say!("halcyond: workspace {} rebuild stopped ({:?}); its tiles are placed anew", n, e);
                continue;
            }
        };
        let mut placed: Vec<u32> = Vec::new();
        for pl in &plan.leaves {
            let (Some(Some(leaf)), Some(old)) = (ids.get(pl.leaf).copied(), relayout::tile_of(&pl.tag)) else {
                continue;
            };
            let Some(t) = tiles.get_mut(&old) else {
                close_empty(troot, leaf);
                continue;
            };
            let surf = match first.take_if(|_| leaf == at) {
                Some(s) => Some(s),
                None => claim_pane(ring, leaf, old)?,
            };
            let Some(surf) = surf else {
                close_empty(troot, leaf);
                continue;
            };
            tag_pane(troot, leaf, &t.tag);
            t.surf = Some(surf);
            placed.push(old);
        }
        // The panes as they are now: what another client did to the tree
        // meanwhile may have moved a tile, or closed it.
        let now = read_dump(troot).ok_or(TapError::Protocol)?;
        for old in placed {
            let Some(t) = tiles.get_mut(&old) else { continue };
            match t.surf.as_ref().and_then(|s| now.leaf_hosting(s.id)) {
                Some(leaf) => {
                    moved.push((old, leaf));
                    if n != shown {
                        away.push(old);
                    }
                }
                None => {
                    say!("halcyond: tile {} lost its pane; it is placed anew", old);
                    t.drop_surface();
                }
            }
        }
        for &f in &plan.focus {
            if let Some(Some(leaf)) = ids.get(f).copied() {
                if moved.iter().any(|&(_, l)| l == leaf) {
                    let _ = verb_rc(troot, &format!("focus {}", leaf));
                }
            }
        }
        if let Some(t) = read_file(troot, "layout") {
            fresh.note(&t);
        }
    }
    if declared {
        let _ = verb_rc(troot, &format!("workspace {}", shown));
    }
    // The first surface, if no tile took it. One placed anew may, on the
    // workspace shown. On another it stays until a tile of the session's has a
    // pane, because who hosts none may not switch workspaces.
    let (mut spare, mut anchor) = if w0 == shown { (first, None) } else { (None, first.filter(|_| moved.is_empty())) };
    let live = read_file(troot, "layout")
        .and_then(|t| halcyond::chrome::parse_workspaces(&t))
        .map_or(Vec::new(), |(live, _)| live);
    let mut elsewhere = relayout::spill_order(shown, &live).filter(|_| declared);
    let mut here = shown;
    let strays: Vec<u32> = tiles.iter().filter(|(_, t)| t.surf.is_none()).map(|(&k, _)| k).collect();
    let anew = !strays.is_empty();
    'strays: for old in strays {
        let Some(t) = tiles.get_mut(&old) else { continue };
        loop {
            let got = match spare.take() {
                Some(s) => Ok(s),
                None => Surface::open_storage_on(ring, UNSIZED, UNSIZED),
            };
            match got {
                Ok(surf) => {
                    if let Some(leaf) = leaf_hosting(troot, surf.id) {
                        tag_pane(troot, leaf, &t.tag);
                        t.surf = Some(surf);
                        moved.push((old, leaf));
                        anchor = None;
                        if here != shown {
                            say!("halcyond: tile {} moved to workspace {}: no room on {}", old, here, shown);
                            away.push(old);
                        }
                        break;
                    }
                }
                Err(TapError::Gone) => return Err(TapError::Gone),
                Err(e) => say!("halcyond: tile {} not placed on workspace {} ({:?})", old, here, e),
            }
            // Full: the next workspace, for this tile and the ones after it.
            loop {
                let Some(n) = elsewhere.next() else { break 'strays };
                if here != shown {
                    if let Some(t) = read_file(troot, "layout") {
                        fresh.note(&t);
                    }
                }
                if verb_rc(troot, &format!("workspace {}", n)) >= 0 {
                    here = n;
                    break;
                }
            }
        }
    }
    // A first surface nobody took leaves before the copies are.
    drop(spare);
    if here != shown {
        if let Some(t) = read_file(troot, "layout") {
            fresh.note(&t);
        }
        let _ = verb_rc(troot, &format!("workspace {}", shown));
    }
    drop(anchor);
    // A pane made for a tile placed anew takes the focus. It goes back to the tile
    // that had it, which may be one of those, unless that one is off screen now.
    let had = focused.filter(|t| anew && !away.contains(t));
    if let Some(&(_, leaf)) = had.and_then(|t| moved.iter().find(|m| m.0 == t)) {
        let _ = verb_rc(troot, &format!("focus {}", leaf));
    }
    if let Some(text) = read_file(troot, "layout") {
        fresh.note(&text);
        let hidden = parse_leaves_all(&text);
        away.extend(moved.iter().filter(|&&(_, l)| hidden.iter().any(|h| h.id == l && h.hidden)).map(|&(o, _)| o));
    }
    give_back_pixels(tiles, &away)?;
    // Only a living compositor's answers are kept: `fresh` replaces the copies
    // the next rebuild grows from, which a death part way through leaves
    // short. One that died again gives them back at the next try.
    ring.alive()?;
    Ok((moved, fresh))
}

/// How long a rebuild waits for the compositor to ask for the pixels of the
/// tiles it does not show.
const GIVE_BACK_NS: u64 = 500_000_000;

/// Give back what can be made again (SHARED-MEMORY-ACCOUNTING 19): the caches
/// of the renderer, then what the heap has free and still holds. That only while
/// the account has the room left that the surface it is done for leaves, to touch
/// it anew: else it is what the session lives on.
pub(crate) fn drop_caches(ring: &EventRing, gs: &mut GlyphSource, leaves: Leaves) {
    #[cfg(feature = "test-mode")]
    let before = libthyla_rs::alloc::footprint();
    gs.give_back();
    if ring.has_left(leaves) {
        let _ = libthyla_rs::alloc::trim();
    }
    #[cfg(feature = "test-mode")]
    say!("halcyond: caches dropped, heap {} -> {} KiB", before >> 10, libthyla_rs::alloc::footprint() >> 10);
}

/// How much deeper the session's calls may go: its frames, and those of a panic that says why. Had with
/// all else that a touch and no allocation asks for, before a limit that others reach ends the session
/// by it (SHARED-MEMORY-ACCOUNTING 21).
const STACK_AHEAD: usize = 1 << 20;

/// What a pane there was no memory for waits for.
#[derive(Clone, Copy)]
enum Ask {
    /// The size or the residency its tile was offered.
    Offer(tapestry::Event),
    /// To have a terminal opened in it.
    Open,
}

/// The bytes of the pixels the session holds that come and go.
fn pixels_held(
    tiles: &BTreeMap<u32, SessionTile>,
    chrome: &chromeset::ChromeSet,
    menus: &menuset::MenuSet,
) -> u64 {
    let of_tiles: u64 = tiles.values().filter_map(|t| t.surf.as_ref()).map(Surface::pixel_bytes).sum();
    of_tiles + chrome.pixel_bytes() + menus.pixel_bytes()
}

/// The empty panes where a terminal waits to be opened.
fn opening(relief: &Relief<Ask>) -> Vec<u32> {
    relief.waiting().filter(|(_, ask)| matches!(ask, Ask::Open)).map(|(leaf, _)| leaf).collect()
}

/// The tiles off screen give their pixels back before any tile takes its size:
/// a size offered while a workspace was being rebuilt is then only noted, and
/// the budget stays with what is on screen.
fn give_back_pixels(tiles: &mut BTreeMap<u32, SessionTile>, away: &[u32]) -> Result<(), TapError> {
    let end = libthyla_rs::time::monotonic_ns() + GIVE_BACK_NS;
    loop {
        let mut left = false;
        for old in away {
            let Some(surf) = tiles.get_mut(old).and_then(|t| t.surf.as_mut()) else {
                continue;
            };
            if !surf.is_drawable() {
                continue;
            }
            if let Some(ev) = surf.poll_suspend()? {
                // Refused: a newer offer is on its way.
                if matches!(surf.handle_storage(&ev), Err(TapError::Gone)) {
                    return Err(TapError::Gone);
                }
            }
            left |= surf.is_drawable();
        }
        if !left || libthyla_rs::time::monotonic_ns() >= end {
            return Ok(());
        }
        let _ = sleep(Duration::from_millis(1));
    }
}

/// Every tile's terminal at once, at the session's end: hung up together, with
/// those hung up before, then waited for.
fn end_terminals(tiles: Vec<SessionTile>, mut dying: Vec<Dying>) {
    let now = libthyla_rs::time::monotonic_ns();
    dying.extend(tiles.into_iter().map(|t| t.hang_up(now)));
    loop {
        reap_dying(&mut dying);
        if dying.is_empty() {
            return;
        }
        let _ = sleep(Duration::from_millis(TEARDOWN_POLL_MS));
    }
}

/// Spawn the session's startup command (HALCYON.md 13.7, H-4c): the user's
/// `$home/lib/halcyon.rc` under `ut --home`, else the device `default`
/// layout's restore through the session tool, else nothing. AS the user (the
/// compositor already is), under the tile cap mask (the identity axis stops
/// here, as for every tile program); stdin from /dev/null (a script never
/// reads the console), stdout/stderr the compositor's own (its lines land in
/// the daemon log beside ours). None = nothing to run, or the spawn failed
/// (said; the session lives on -- an rc is a convenience, never a gate).
fn spawn_session_init(home: Option<&str>) -> Option<Child> {
    let init = session_init::decide(
        home,
        |p: &str| fs::exists(p),
        fs::exists(session_init::DEVICE_DEFAULT_PATH),
    );
    let argv = session_init::argv(&init)?;
    let mut cmd = Command::new(argv[0].clone());
    for a in &argv[1..] {
        cmd.arg(a.clone());
    }
    let stdin = match File::open("/dev/null") {
        Ok(f) => Stdio::File(f),
        Err(_) => Stdio::Inherit,
    };
    cmd.caps(!libthyla_rs::T_CAP_SET_IDENTITY)
        .stdin(stdin)
        .stdout(Stdio::Inherit)
        .stderr(Stdio::Inherit);
    match cmd.spawn() {
        Ok(c) => {
            say!(
                "halcyond: session init: {} (pid {})",
                argv.join(" "),
                c.pid()
            );
            Some(c)
        }
        Err(e) => {
            say!("halcyond: session init spawn failed: {:?}", e);
            None
        }
    }
}
