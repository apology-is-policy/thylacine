// view [--check | --embed] <file | -> -- the inline-media viewer (I-47,
// HALCYON.md 14.7). Sniff the file; a recognized image is decoded by `view-decode`,
// a process that can reach nothing but the picture (BROWSER-IPC-DESIGN 10.1), is
// reduced to the pane's current per-image limit, and
// its raster is handed to halcyond over the pane's channel. The interactive
// form passes anything else to `cat`. `--check` (decode, show nothing) and
// `--embed` (place, print only the reference) are for programs, and never do
// (HALCYON.md 14.7, the 2026-09-29 refinement).

#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec;
use alloc::vec::Vec;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::eprintln;
use libthyla_rs::env;
use libthyla_rs::err::Error;
use libthyla_rs::fs::File;
use libthyla_rs::handle::Rights;
use libthyla_rs::io;
use libthyla_rs::mycelium::{channel, Accept, Channel, Claimed, Memory};
use libthyla_rs::notes::{self, NoteTarget};
use libthyla_rs::poll::{AsFd, PollEvents, PollSet, PollTimeout};
use libthyla_rs::process::{Child, Command, Stdio};
use libthyla_rs::{t_close, t_open, t_read, t_write, T_OREAD, T_OWRITE, T_WALK_OPEN_FROM_ROOT};

use view::{fit, sniff, Answer, Kind, Raster, ANSWER_MAX, DECODER_PAGES, DECODER_PAGES_LEAST, NOT_A_PICTURE, READ_CAP};

const USAGE: &str = "usage: view [--check | --embed] <file | ->\n";

const NO_CHANNEL: &str = "this pane has no inline-image channel (pictures show in a Halcyon session pane)";

/// The longest side the channel's header admits; a raster is held to it even
/// when the pane's limit cannot be read.
const MAX_SIDE: u32 = if inlinewire::MAX_W < inlinewire::MAX_H { inlinewire::MAX_W } else { inlinewire::MAX_H };

/// How the picture is used.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Mode {
    /// Place it in this pane, with its caption and a status line; pass anything
    /// that is not a picture to `cat`.
    Show,
    /// Decode it and show nothing: the answer is the exit status.
    Check,
    /// Place it and print only its reference, for the caller to write where the
    /// picture belongs.
    Embed,
}

/// An argument as it may be echoed to a terminal: control characters shown as `?`.
fn printable(s: &str) -> String {
    s.chars().map(|c| if c.is_control() { '?' } else { c }).collect()
}

fn parse_args() -> Result<(Mode, String), i64> {
    let mut mode = Mode::Show;
    let mut operands: Vec<String> = Vec::new();
    let mut options_done = false;
    for raw in env::args().operands() {
        let Ok(arg) = core::str::from_utf8(raw) else {
            eprintln!("view: an argument is not valid UTF-8");
            return Err(2);
        };
        if !options_done && arg.starts_with('-') && arg != "-" {
            let chosen = match arg {
                "--" => {
                    options_done = true;
                    continue;
                }
                "--check" => Mode::Check,
                "--embed" => Mode::Embed,
                _ => {
                    eprintln!("view: unknown option '{}'", printable(arg));
                    io::err(USAGE.as_bytes());
                    return Err(2);
                }
            };
            if mode != Mode::Show && mode != chosen {
                eprintln!("view: --check and --embed exclude each other");
                return Err(2);
            }
            mode = chosen;
            continue;
        }
        operands.push(String::from(arg));
    }
    if operands.len() != 1 {
        io::err(USAGE.as_bytes());
        return Err(2);
    }
    Ok((mode, operands.remove(0)))
}

/// Report a failure and return its exit status: `view: <file>: <reason>` for a
/// person, the reason alone for a program, which names the file itself.
fn fail(mode: Mode, path: &str, why: &str) -> i64 {
    if mode == Mode::Show {
        eprintln!("view: {}: {}", printable(path), why);
    } else {
        eprintln!("{}", why);
    }
    1
}

/// Write the whole buffer to `fd` in bounded chunks, looping on the returned
/// count (a 9P-backed fid caps a Twrite at the negotiated msize). False on any
/// write error or a zero-progress return.
fn write_all(fd: i64, buf: &[u8]) -> bool {
    const CHUNK: usize = 60 * 1024; // conservatively under the 9P msize
    let mut off = 0usize;
    while off < buf.len() {
        let end = (off + CHUNK).min(buf.len());
        let n = unsafe { t_write(fd, buf[off..end].as_ptr(), end - off) };
        if n <= 0 {
            return false;
        }
        off += n as usize;
    }
    true
}

fn read_error(e: Error) -> String {
    match e {
        Error::NoMemory => String::from("larger than the 16 MiB view reads"),
        e => format!("cannot read: {}", e),
    }
}

/// The file's bytes, at most `READ_CAP`; `-` is standard input, so a caller can
/// hand view a file it has opened itself.
fn read_input(path: &str) -> Result<Vec<u8>, String> {
    if path == "-" {
        let mut stdin = io::stdin();
        return io::slurp_capped(&mut stdin, READ_CAP).map_err(read_error);
    }
    let mut f = File::open(path).map_err(|e| format!("cannot open: {}", e))?;
    io::slurp_capped(&mut f, READ_CAP).map_err(read_error)
}

/// The decoder, by its absolute path, as `CAT` is.
const DECODER: &str = "/bin/view-decode";

/// How long the decoder may take. A decode within the budget takes well under a second;
/// lantern gives up on `view` itself after 30, and would leave the decoder running.
const DECODER_LIMIT_MS: u32 = 20_000;

/// Start the decoder with the picture, to read, and its end of the channel: no root, no
/// capabilities, one thread, and none of the environment, which holds the pane's address.
/// The picture is also its output and its errors, so that anything it prints goes nowhere.
fn start_decoder(picture: &Memory, end: &Channel) -> Result<Child, Error> {
    let input = || -> Result<Stdio, Error> { Ok(Stdio::File(picture.share(Rights::READ)?.into_file())) };
    let start = |pages: u32| -> Result<Child, Error> {
        let end = end.share(Rights::READ | Rights::WRITE)?;
        Command::new(DECODER)
            .no_root()
            .caps(0)
            .env_clear()
            .thread_budget(1)
            .page_budget(pages)
            .stdin(input()?)
            .stdout(input()?)
            .stderr(input()?)
            .inherit_fd(end.as_raw_fd())
            .spawn()
    };
    // A `view` that may use less than that cannot give it, and is told so in no other way
    // than by a spawn that fails. Never without a budget: a failure can also mean that
    // memory is short.
    let mut pages = DECODER_PAGES;
    loop {
        match start(pages) {
            Err(Error::Io) if pages / 2 >= DECODER_PAGES_LEAST => pages /= 2,
            r => return r,
        }
    }
}

/// Wait for the decoder's answer and copy the raster out. The picture may have taken the
/// decoder over, so everything it says is checked, and the pixels are copied because it
/// can still write them.
fn take_raster(end: &Channel) -> Result<Raster, String> {
    let mut set = PollSet::new();
    set.add(end, PollEvents::READ);
    let ready = set
        .poll(PollTimeout::Millis(DECODER_LIMIT_MS))
        .map_err(|e| format!("cannot wait for the decoder: {}", e))?
        .count();
    if ready == 0 {
        return Err(format!("not decoded within {} seconds", DECODER_LIMIT_MS / 1000));
    }
    let mut buf = [0u8; ANSWER_MAX + 1];
    let n = end.receive(&mut buf).map_err(|e| format!("cannot hear the decoder: {}", e))?;
    if n == 0 {
        return Err(String::from("the decoder stopped without an answer"));
    }
    let (w, h, offer) = match Answer::parse(&buf[..n]) {
        Some(Answer::Raster { w, h, offer }) => (w, h, offer),
        Some(Answer::Refused(why)) => return Err(why),
        None => return Err(String::from("the decoder gave no usable answer")),
    };
    let size = w as u64 * h as u64 * 4;
    let claimed = end
        .claim(offer, &[Accept::memory(Rights::READ, size)])
        .map_err(|e| format!("the decoder's pixels were not to be had: {}", e))?;
    let [Claimed::Memory(pixels, there)] = &claimed[..] else {
        return Err(String::from("the decoder gave no pixels"));
    };
    if *there != size {
        return Err(String::from("the decoder gave too few pixels"));
    }
    let mut argb = Vec::with_capacity((size / 4) as usize);
    let mut chunk = vec![0u8; 64 * 1024];
    let mut at = 0;
    while at < size {
        let n = (size - at).min(chunk.len() as u64) as usize;
        pixels.read_at(&mut chunk[..n], at).map_err(|e| format!("cannot read the pixels: {}", e))?;
        argb.extend(chunk[..n].chunks_exact(4).map(|p| u32::from_le_bytes([p[0], p[1], p[2], p[3]])));
        at += n as u64;
    }
    Ok(Raster { w, h, argb })
}

/// Decode a picture, in a process of its own.
fn decode(bytes: Vec<u8>) -> Result<Raster, String> {
    let failed = |e: Error| format!("cannot start the decoder: {}", e);
    let picture = Memory::new(bytes.len() as u64).map_err(failed)?;
    picture.write_at(&bytes, 0).map_err(failed)?;
    drop(bytes);
    let (mine, its) = channel(4096).map_err(failed)?;
    let mut child = start_decoder(&picture, &its).map_err(failed)?;
    // So that a decoder that dies is heard to.
    drop(its);
    drop(picture);
    let r = take_raster(&mine);
    // It has nothing more to say, and one that a picture took over may not want to go.
    let _ = notes::send(NoteTarget::Pid(child.pid()), "kill");
    let _ = child.wait();
    r
}

/// True when `/env/HALCYON_PLACE` names this pane's session channel (14.7.2).
fn session_channel() -> bool {
    env::var("HALCYON_PLACE").is_some_and(|s| !s.is_empty())
}

/// Connect to the renderer's place service (I-47, HALCYON.md 14.7): the pane's
/// SESSION address when `/env/HALCYON_PLACE` names one (14.7.2,
/// `/srv/halcyon-<user>/<hex>/place`), else the console's `/srv/halcyon`.
/// There is NO console fallback once a session address is present -- a session
/// has no global `/srv/halcyon`, and falling back would place into the wrong
/// channel; a stale/dead address just fails. A `/srv` posted service CONNECTS on
/// open, and the resolver WALKS intermediate components rather than opening
/// them, so a single deep open cannot cross the service to reach the token dir:
/// open the service root (connect), then name `place` relative to it. Returns
/// the connected root and that relative path.
fn connect() -> Result<(i64, String), &'static str> {
    if let Some(addr) = env::var("HALCYON_PLACE") {
        if !addr.is_empty() {
            let (root_path, sub_path) = match split_service_addr(&addr) {
                Some((r, s)) => (String::from(r), String::from(s)),
                None => return Err("halcyon: malformed HALCYON_PLACE"),
            };
            let root = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, root_path.as_ptr(), root_path.len(), T_OREAD) };
            if root < 0 {
                return Err("halcyon: pane service unreachable");
            }
            return Ok((root, sub_path));
        }
    }
    const SRV: &[u8] = b"/srv/halcyon";
    let root = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, SRV.as_ptr(), SRV.len(), T_OREAD) };
    if root < 0 {
        // A name this view of /srv does not hold fails the walk. One it holds fails the open,
        // and that failure does not say whether nobody serves the name or its one connection
        // is taken.
        let why = if matches!(Error::from((-root) as i32), Error::NotFound) {
            "no /srv/halcyon (not posted, or not in this login's view)"
        } else {
            "/srv/halcyon did not connect (nobody serves it, or its one connection is taken)"
        };
        return Err(why);
    }
    Ok((root, String::from("place")))
}

/// Split `/srv/halcyon-<user>/<hex>/place` into the service root
/// (`/srv/halcyon-<user>`) and the in-service subpath (`<hex>/place`). `None` if
/// the address does not have at least two trailing components.
fn split_service_addr(addr: &str) -> Option<(&str, &str)> {
    let last = addr.rfind('/')?; // the '/' before "place"
    let prev = addr[..last].rfind('/')?; // the '/' before "<hex>"
    if prev == 0 {
        return None;
    }
    Some((&addr[..prev], &addr[prev + 1..]))
}

/// The pane's current per-image limit, read from `place` (the 2026-09-29
/// refinement). A handle of its own, so the upload's handle still starts at
/// offset 0, which the channel requires. `None` when the read fails or does not
/// parse: the raster is then held only to the header's side bound, and the
/// server judges its size.
fn read_limit(root: i64, place: &str) -> Option<u64> {
    let fd = unsafe { t_open(root, place.as_ptr(), place.len(), T_OREAD) };
    if fd < 0 {
        return None;
    }
    let mut buf = [0u8; inlinewire::LIMIT_TEXT_MAX + 1];
    let mut n = 0usize;
    while n < buf.len() {
        let got = unsafe { t_read(fd, buf[n..].as_mut_ptr(), buf.len() - n) };
        if got <= 0 {
            break;
        }
        n += got as usize;
    }
    let _ = unsafe { t_close(fd) };
    inlinewire::parse_limit(&buf[..n])
}

/// Hand a decoded raster to halcyond: connect, reduce the raster to the pane's
/// limit, then write the inlinewire header and the ARGB payload in bounded
/// chunks. `Ok` -- the id and the size placed -- only when the whole message was
/// accepted.
fn place_on_halcyon(r: Raster, mode: Mode) -> Result<(u128, u32, u32), &'static str> {
    let id = if session_channel() {
        // The reference lands in this pane's output only when stdout IS the
        // pane; `--embed` hands it to its caller instead, which composes it.
        if mode == Mode::Show {
            let tier = env::var("BEACON").and_then(|v| beacon::Tier::parse(&v)).unwrap_or(beacon::Tier::None);
            if beacon::effective_tier(tier, libthyla_rs::fd_devclass(1), beacon::BeaconMode::Auto) != beacon::Tier::Rich {
                return Err("stdout is not a rich Halcyon pane");
            }
        }
        let mut bytes = [0u8; 16];
        if unsafe { libthyla_rs::t_getrandom(bytes.as_mut_ptr(), bytes.len(), 0) } != 16 {
            return Err("cannot create image reference");
        }
        let id = u128::from_le_bytes(bytes);
        if id == 0 {
            return Err("cannot create image reference");
        }
        id
    } else if mode == Mode::Embed {
        // The console channel orders nothing: there is no reference to give.
        return Err(NO_CHANNEL);
    } else {
        0
    };
    let (root, place) = connect()?;
    let r = fit(r, read_limit(root, &place).unwrap_or(u64::MAX), MAX_SIDE);
    let fd = unsafe { t_open(root, place.as_ptr(), place.len(), T_OWRITE) };
    let _ = unsafe { t_close(root) };
    if fd < 0 {
        return Err("halcyon: pane channel unreachable");
    }
    let mut header = inlinewire::PlaceHeader::argb(r.w, r.h);
    header.id = id;
    let hdr = header.pack();
    // The payload is the ARGB u32s as their LE bytes -- aarch64 is little-endian,
    // so the in-memory bytes ARE the wire bytes the reader reconstructs with
    // from_le_bytes. SAFETY: argb is a live &[u32] (4-aligned, contiguous); the
    // reinterpreted &[u8] covers exactly its bytes and is read-only + dropped
    // before argb.
    let payload: &[u8] = unsafe { core::slice::from_raw_parts(r.argb.as_ptr() as *const u8, r.argb.len() * 4) };
    let ok = write_all(fd, &hdr) && write_all(fd, payload);
    let _ = unsafe { t_close(fd) };
    if ok {
        Ok((id, r.w, r.h))
    } else {
        Err("halcyon: the channel refused the picture")
    }
}

/// The reference that shows a placed picture: a standalone Beacon object naming
/// the raster by id, carrying readable text for anything that cannot resolve it.
fn caption(id: u128, w: u32, h: u32) -> Vec<u8> {
    let key = format!("{:032x}", id);
    let mut out = Vec::new();
    beacon::wire::open(&mut out, beacon::wire::Op::Obj, &[("type", "inline-image"), ("ref", &key)]);
    out.extend_from_slice(format!("image {}x{}", w, h).as_bytes());
    beacon::wire::close(&mut out, beacon::wire::Op::Obj);
    out.push(b'\n');
    out
}

/// The interactive form: place the picture, then report. Exit 0 only when it is
/// displayed; a decode that could not be shown says why and exits 1.
fn show(path: &str, r: Raster) -> i64 {
    let (w0, h0, px) = (r.w, r.h, r.argb.len());
    match place_on_halcyon(r, Mode::Show) {
        Ok((id, w, h)) => {
            // The object caption rides stdout, preserving its position across
            // live cells, soft wrapping and frozen scrollback.
            // Placed but unreferenced, the raster stays in the pane's cache
            // undrawn: not displayed, and said so.
            if id != 0 && !write_all(1, &caption(id, w, h)) {
                return fail(Mode::Show, path, "placed, but its reference could not be written, so it is not displayed");
            }
            if (w, h) == (w0, h0) {
                libthyla_rs::println!("view: {} placed inline ({}x{})", printable(path), w, h);
            } else {
                libthyla_rs::println!(
                    "view: {} placed inline ({}x{}, reduced from {}x{})",
                    printable(path),
                    w,
                    h,
                    w0,
                    h0
                );
            }
            0
        }
        Err(why) => {
            libthyla_rs::println!(
                "view: {} decoded {}x{} ({} argb px); not displayed ({})",
                printable(path),
                w0,
                h0,
                px,
                why
            );
            1
        }
    }
}

/// Named by its absolute path: a spawn resolves a relative name against the
/// working directory, never a search path, so a bare `cat` would run whatever
/// file of that name sits where `view` was started.
const CAT: &str = "/bin/cat";

/// Not a picture, in the interactive form: the operator's spec is "text would
/// fall back to cat". Standard input has already been read, so it is written
/// back out as it came; a file is handed to `cat`, which reads it itself, after
/// `--`, so a name that starts with '-' is not read as cat's options.
fn cat_fallback(path: &str, bytes: &[u8]) -> i64 {
    if path == "-" {
        return if write_all(1, bytes) { 0 } else { 1 };
    }
    match Command::new(CAT).arg("--").arg(path).spawn() {
        Ok(mut child) => match child.wait() {
            Ok(status) => status.code().unwrap_or(1) as i64,
            Err(e) => {
                eprintln!("view: cat {}: wait failed: {:?}", printable(path), e);
                1
            }
        },
        Err(e) => {
            eprintln!("view: cat {}: spawn failed: {:?}", printable(path), e);
            1
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let (mode, path) = match parse_args() {
        Ok(a) => a,
        Err(status) => return status,
    };
    // Asked before the decode, which is the expensive part.
    if mode == Mode::Embed && !session_channel() {
        return fail(mode, &path, NO_CHANNEL);
    }
    let bytes = match read_input(&path) {
        Ok(b) => b,
        Err(why) => return fail(mode, &path, &why),
    };
    let kind = sniff(&bytes);
    if kind == Kind::Other && mode == Mode::Show {
        return cat_fallback(&path, &bytes);
    }
    if kind == Kind::Other {
        return fail(mode, &path, NOT_A_PICTURE);
    }
    let r = match decode(bytes) {
        Ok(r) => r,
        Err(why) => return fail(mode, &path, &why),
    };
    match mode {
        Mode::Check => 0,
        Mode::Show => show(&path, r),
        Mode::Embed => match place_on_halcyon(r, mode) {
            Ok((id, w, h)) => {
                if write_all(1, &caption(id, w, h)) {
                    0
                } else {
                    fail(mode, &path, "cannot write the reference")
                }
            }
            Err(why) => fail(mode, &path, why),
        },
    }
}
