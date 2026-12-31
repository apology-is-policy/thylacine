// nora -- the binary: wire the pure editor engine (nora::{editor,view}) to the
// Kaua backend (Terminal output + PollSource input) and to file I/O.
//
// This is the only nora file that touches a terminal or libthyla-rs; it is
// behind the crate's `backend` feature (default-on for the device build,
// dropped for `cargo test --lib`). The engine it drives is host-tested.
//
// CONSOLE DISCIPLINE (KAUA.md 3.5 / 5; I-27): nora acquires the SCREEN on fd 1
// (Terminal) and reads input on fd 0 (PollSource); it NEVER touches the line
// discipline (consctl). Raw termios is `ut`'s job, set via its private consctl
// fd before nora is spawned (the T-4 dance); nora reads fd 0 assuming bytes
// already arrive raw. nora is never console-attached -> I-27 untouched. On a
// clean exit Terminal::Drop restores the screen; `no_std` panic = abort means
// Drop does NOT run on a crash, so `ut`'s post-reap restore is the backstop.
//
// SIZE: nora fills its terminal. The size is in the terminal's own file, and a
// serial console, which has none, is asked with a CPR round-trip at launch
// (kaua::query::terminal_size); 80x24 when nobody answers. A `tty:winch` has the
// file read again. A UART brings no such note, so there the launch size stays.

#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use alloc::string::String;
use alloc::vec::Vec;

use libthyla_rs::alloc::ThylaAlloc;
use libthyla_rs::env;
use libthyla_rs::err::{Error, Result};
use libthyla_rs::fs::{self, File};
use libthyla_rs::io::{slurp_capped, Write};
use libthyla_rs::poll::PollTimeout;
use libthyla_rs::process::{Command, Stdio};
use libthyla_rs::{eprintln, t_putstr};
use libthyla_rs::time::Instant;

use kaua::event::Event;
use kaua::rect::Rect;
use kaua::source::{EventSource, PollSource};
use kaua::term::Terminal;

use parley::transport::{Mux, Ready, Tag};

use nora::cells;
use nora::editor::{DapRequest, Editor, Mode, Request};
use nora::save::{self, Failed, Here, Kept, Saved, Stamp};
use nora::theme;
use nora::view;

mod clip_host;
mod dap_host;
mod disk;
mod lsp_host;
use clip_host::{Clip, TAG_CLIP};
use dap_host::{Dap, TAG_DAP_ERR, TAG_DAP_IN, TAG_DAP_OUT};
use disk::Disk;
use lsp_host::{Lsp, TAG_LSP_ERR, TAG_LSP_IN, TAG_LSP_OUT, TAG_NOTES, TAG_STDIN};

#[global_allocator]
static GLOBAL_ALLOCATOR: ThylaAlloc = ThylaAlloc;

/// Fallback console geometry when the terminal does not answer CPR (see the
/// module header's SIZE note).
const COLS: u16 = 80;
const ROWS: u16 = 24;
/// Viewport bounds applied to a queried size: reject a 0 (parse already does)
/// and cap the max so a garbled reply can't drive a huge buffer allocation. A
/// real terminal is far under 1000 cells per side.
const MIN_DIM: u16 = 1;
const MAX_DIM: u16 = 1000;
/// How long to wait for the CPR reply before falling back. A real round-trip is
/// sub-millisecond; this is generous headroom, paid once at launch and only in
/// full when the terminal never answers.
// The launch CPR-probe budget. Generous enough for a hypervisor (HVF) serial
// round-trip, which is slower + dribbled vs the local console; the deadline-based
// probe (kaua::query) returns as soon as the reply lands, so this only bounds the
// wait when the terminal does NOT answer (a one-time launch cost). A late reply
// past this budget is still caught by the steady-state resize backstop
// (bug_nora_hvf_cpr_handshake).
const SIZE_QUERY_TIMEOUT_MS: u32 = 150;
/// The largest file nora will load (matches the Stratum POC's 2 MiB cap; it
/// was set to leave headroom under what was then a fixed 4 MiB heap).
const MAX_FILE: usize = 2 * 1024 * 1024;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // Follow the session theme, if any, before the first render (theme::
    // set_palette's once-before-render contract). A console with no session
    // palette keeps Bonfire, so this is invisible outside a Halcyon session.
    adopt_session_palette();

    let (readonly, filename) = parse_args();

    // Any failure but absence ends here, before we touch the screen, so the
    // message reaches the cooked console.
    let there = match filename.as_deref().map(load) {
        Some(Ok(c)) => c,
        Some(Err(e)) => {
            eprintln!("nora: {}: {}", cells::printable(filename.as_deref().unwrap_or("")), e);
            return 1;
        }
        None => None,
    };

    let mut ed = Editor::new(filename.clone(), text_of(&there), readonly);
    if let Some(p) = &filename {
        mark(&mut ed, p, &there);
    }

    // Take the terminal's size (its file, else a CPR round-trip) and fill it; fall
    // back to 80x24 when the terminal does not answer. The console is already raw (ut set it
    // before the spawn) and we have not yet entered the alt-screen, so the probe
    // saves/restores the cursor and leaves the visible screen undisturbed.
    let probe = kaua::query::terminal_size(SIZE_QUERY_TIMEOUT_MS);
    let (cols, rows) = probe
        .size
        .map(|(c, r)| (c.clamp(MIN_DIM, MAX_DIM), r.clamp(MIN_DIM, MAX_DIM)))
        .unwrap_or((COLS, ROWS));

    let mut term = match Terminal::enter(Rect::new(0, 0, cols, rows)) {
        Ok(t) => t,
        Err(_) => {
            eprintln!("nora: cannot acquire the console screen");
            return 1;
        }
    };
    // Replay any keystroke typed during the launch probe so type-ahead is not
    // lost (kaua::query #117-audit F2).
    let mut src = PollSource::with_probe(probe);

    // #55c: the console-resize signal. Open the editor's note queue so a
    // `tty:winch` (posted to the session pgrp when the renderer reweaves)
    // wakes the loop -> read the size again -> Terminal::resize. Opening a notes fd makes nora
    // SELF-MANAGING (LS-5): an uncaught `interrupt` note now queues here
    // instead of default-terminating -- deliberate for a fullscreen editor
    // (Ctrl-C in the raw console arrives as the 0x03 BYTE anyway [ISIG off],
    // and dying mid-edit to a stray note is exactly what an editor must not
    // do; :q is the exit). Best-effort: a failed open just leaves resize on
    // the launch size (the pre-#55 behavior). #55 audit F5: self-managing
    // also queues (instead of default-terminating) tty:hup/tty:quit. The
    // console posts no tty:hup; on a pts the hangup is the master's close, so
    // fd 0 reads as ended and the loop leaves by that (kill/snare are
    // unaffected).
    let notes = libthyla_rs::notes::Notes::open_self().ok();

    // Bring up whichever server claims this buffer (gopls for .go, clangd for
    // C/C++). Unclaimed / absent / unspawnable all mean "no language server"
    // -- a fully supported state in which nora behaves exactly as it did
    // before 8e (NORA-IDE-UX section 6: never block the UI). The dispatch
    // lives in `Lsp::start`, so there is nothing here to keep in sync with the
    // language table.
    let mut lsp = ed.filename.as_deref().and_then(Lsp::start);
    // No debug session until the user runs `:debug` (8e-3e). It spawns Ambush
    // then; a buffer that never debugs pays nothing.
    let mut dap: Option<Dap> = None;
    // Without a session endpoint or the private ring this is None, and the shared
    // clipboard keys say so. Local registers are unaffected and no other path is tried.
    let mut clip = Clip::start();

    let mut code = run(
        &mut term,
        &mut src,
        &mut ed,
        &mut lsp,
        &mut dap,
        &mut clip,
        notes.as_ref(),
    );
    // Every end but the person's own: the terminal is gone, or cannot be
    // written. First of all, for nobody knows how long this process has.
    let mut kept: Vec<String> = Vec::new();
    if !ed.quit {
        let here = here();
        for (name, text) in ed.unsaved() {
            code = 1;
            let of = name.as_deref().unwrap_or("[No Name]");
            let text = text.as_bytes();
            let end = match save::keep(&mut Disk, name.as_deref(), &here, text) {
                Kept::OnDisk(to) => format!("in {}", to),
                Kept::Taken(to) => format!("in {}, but on no disk", to),
                Kept::Lost => String::from("lost"),
            };
            kept.push(cells::printable(&format!("nora: the unsaved text of {} is {}", of, end)) + "\n");
        }
    }
    // Neither child may outlive the editor: an orphaned gopls holds the
    // workspace, and an orphaned Ambush holds its debuggee (and the ptrace
    // stop). Compose #68 close-at-exit.
    if let Some(mut l) = lsp {
        // The goodbye can take seconds (gopls answers behind its first
        // workspace load): say so rather than sit on the last frame.
        if !l.is_dead() {
            ed.set_status(format!("ending {} ...", l.name()));
            let _ = redraw(&mut term, &mut ed);
        }
        let t0 = Instant::now();
        let end = l.shutdown();
        // Beside `nora: EXIT`, for the serial log: nora-demo.exp keys on it.
        t_putstr(&format!("nora: lsp end={} ms={}\n", end.as_str(), t0.elapsed().as_millis()));
    }
    if let Some(mut d) = dap {
        d.shutdown(&mut ed);
    }
    // Explicit restore (Drop also runs it; both are idempotent).
    let _ = term.leave();
    // To whoever has the standard error; the log has it when that is the terminal that is gone.
    for line in &kept {
        if libthyla_rs::io::stderr().write_all(line.as_bytes()).is_err() {
            t_putstr(line);
        }
    }
    code as i64
}

/// The event loop: poll input, dispatch keys, execute any file request, redraw
/// when the state changed. Returns the process exit code.
fn run(
    term: &mut Terminal,
    src: &mut PollSource,
    ed: &mut Editor,
    lsp: &mut Option<Lsp>,
    dap: &mut Option<Dap>,
    clip: &mut Option<Clip>,
    notes: Option<&libthyla_rs::notes::Notes>,
) -> i32 {
    if let Err(e) = redraw(term, ed) {
        t_putstr(&format!("nora: EXIT path=redraw1 code=1 err={:?}\n", e));
        return 1;
    }
    // F1: take the launch type-ahead (and anything else already typed) NOW,
    // before the poll loop. nora's mux polls fd 0's readiness, which never fires
    // for bytes the launch probe already pulled, so waiting on the mux alone
    // would strand a typed-ahead command (a complete `:q` would read as a hang)
    // until the next real keystroke. A typed-ahead quit exits here; a change
    // repaints. (LSP on_saved re-syncs on the next real key -- a rare type-ahead
    // `:w` does not lose its save, only the immediate LSP re-check.)
    {
        let mut dirty = false;
        let mut saved = false;
        let quit = match dispatch_burst(src, ed, term, &mut dirty, &mut saved) {
            Ok(q) => q,
            Err(er) => {
                t_putstr(&format!(
                    "nora: EXIT path=pollerr-preloop code=1 err={:?}\n",
                    er
                ));
                return 1;
            }
        };
        let _ = saved;
        if quit {
            t_putstr("nora: EXIT path=quit code=0\n");
            return 0;
        }
        dirty |= drive_clipboard(clip, false, ed);
        if dirty {
            if let Err(e) = redraw(term, ed) {
                t_putstr(&format!("nora: EXIT path=redraw-preloop code=1 err={:?}\n", e));
                return 1;
            }
        }
    }
    let mut mux = Mux::new();
    loop {
        if src.is_eof() {
            let code = i32::from(!ed.unsaved().is_empty());
            t_putstr(&format!("nora: EXIT path=eof code={}\n", code));
            return code;
        }
        // ONE poll(2) over fd 0 and any live server pipes -- gopls (8e-2),
        // Ambush (8e-3e), the note queue (#55c: tty:winch) and the clipboard's
        // ring. A keystroke, a diagnostic, a debugger stop, a console resize and a
        // copy's reply all wake the loop identically -- there is no tick, so a
        // message nothing polls for never repaints.
        let polled = poll_all(
            src.poll_fd(),
            &mut mux,
            lsp.as_ref(),
            dap.as_ref(),
            clip.as_ref(),
            notes.map(|n| {
                use libthyla_rs::poll::AsFd;
                n.as_raw_fd()
            }),
        );
        let (ready, debug_deadline) = match polled {
            Some(r) => r,
            // fd 0 gone (no console) -> exit cleanly rather than spin.
            None => {
                t_putstr("nora: EXIT path=pollnone code=1\n");
                return 1;
            }
        };
        let mut dirty = false;
        let mut saved = false;
        // Nothing ready means the poll waited out its timeout, and only when that
        // was the debug session's does it say anything about the debug session.
        let timed_out = ready.is_empty() && debug_deadline;
        let mut clip_woke = false;
        for r in ready {
            match r.tag {
                TAG_STDIN => {
                    // The mux (poll_fd = the pts ready fd, or fd 0) found input:
                    // take what is queued, a key at a time, up to a quit. A wake
                    // with no decoded key (a bare HUP) loops; is_eof breaks at
                    // the top. The console read is #811 death-interruptible, so a
                    // dying nora unwinds here rather than wedging. Quit is handled
                    // by the loop tail's ed.quit check, so the result is ignored.
                    if let Err(er) = dispatch_burst(src, ed, term, &mut dirty, &mut saved) {
                        t_putstr(&format!("nora: EXIT path=pollerr code=1 err={:?}\n", er));
                        return 1;
                    }
                }
                TAG_NOTES => {
                    // #55c: drain the queue; a tty:winch means the terminal
                    // resized. Its size is in a file -- the console's in
                    // /dev/winsize, a pts's (a Halcyon tile) in its ctl. When
                    // that will not open, ask the terminal: the reply rides
                    // fd 0 and the PollSource delivers it as Event::Resize, as
                    // it does a late answer to the launch probe. Every other note is drained + dropped
                    // (informational; kill never surfaces through the fd; snare
                    // terminates before delivery).
                    let mut winch = false;
                    if let Some(nq) = notes {
                        while let Ok(Some(note)) = nq.try_read() {
                            if note.name == "tty:winch" {
                                winch = true;
                            }
                        }
                    }
                    // A quitting nora asks nothing: the shell would read the answer.
                    if winch && !ed.quit {
                        if let Some((c, r)) = kaua::query::read_winsize() {
                            take_size(term, c, r);
                            dirty = true;
                        } else {
                            kaua::query::request_resize_probe();
                        }
                    }
                }
                TAG_LSP_OUT | TAG_LSP_ERR | TAG_LSP_IN => {
                    if let Some(l) = lsp.as_mut() {
                        dirty |= l.on_ready(&r, ed);
                    }
                }
                TAG_DAP_OUT | TAG_DAP_ERR | TAG_DAP_IN => {
                    if let Some(d) = dap.as_mut() {
                        dirty |= d.on_ready(&r, ed);
                    }
                }
                TAG_CLIP => clip_woke = true,
                // Unknown tag: the fd set is ours, so this cannot happen --
                // ignore rather than assume.
                _ => {}
            }
        }
        if let Some(d) = dap.as_mut() {
            dirty |= d.on_deadline(timed_out, ed);
        }
        if ed.quit {
            t_putstr("nora: EXIT path=quit code=0\n");
            return 0;
        }
        if let Some(l) = lsp.as_mut() {
            // A save re-checks the file; otherwise push the buffer only at a
            // typing boundary (leaving Insert), never per keystroke -- see
            // lsp_host's module header on the byte-storm discipline. Both
            // gates are O(1) (a revision compare), so this is free when
            // nothing changed.
            if saved {
                l.on_saved(ed);
            } else if ed.mode != Mode::Insert {
                l.sync(ed);
            }
            // A key may have asked the server something (`gd` / `K` / Ctrl-N).
            // Fired here rather than in the key handler so the editor stays
            // free of the client, and always AFTER the sync above so the
            // question is asked about the text on screen.
            if let Some(req) = ed.take_lsp_request() {
                l.request(req, ed);
            }
            // A server answer can itself raise a file op -- a cross-file
            // go-to-definition asks for the target to be opened. The per-key
            // drain above only covers requests a KEY raised, so without this
            // the jump would park forever.
            if let Some(req) = ed.take_request() {
                handle_request(ed, req);
                dirty = true;
            }
            // `:e` / buffer switches change which file is on screen.
            l.open_current(ed);
            // A server that died takes its session with it: drop the handle so
            // its fds leave the poll set for good and nothing tries to talk to
            // a corpse. The editor carries on without diagnostics.
            if l.is_dead() {
                *lsp = None;
            }
        }
        // Debugger commands + lifecycle (8e-3e), independent of the LSP block.
        // A `:` debug verb raised a request: `:debug` starts a session, the
        // rest act on the live one.
        if let Some(req) = ed.take_dap_request() {
            drive_dap(dap, req, ed);
            dirty = true;
        }
        // A session that died / exited takes its debuggee with it: drop the
        // handle so its fds leave the poll set for good. A `:debug` that was
        // waiting for it starts now.
        if let Some(d) = dap.as_mut() {
            if d.is_dead() {
                let next = d.take_relaunch();
                *dap = None;
                if let Some(prog) = next {
                    *dap = Dap::start(&prog, ed);
                    dirty = true;
                }
            }
        }
        dirty |= drive_clipboard(clip, clip_woke, ed);
        if dirty {
            if let Err(e) = redraw(term, ed) {
                t_putstr(&format!("nora: EXIT path=redraw2 code=1 err={:?}\n", e));
                return 1;
            }
        }
    }
}

/// The terminal has this size now. The next frame draws all of it, also when nora had the
/// same size already: the terminal may have been smaller in between, and what it cut off
/// is gone from it while nora still counts it as drawn.
fn take_size(term: &mut Terminal, cols: u16, rows: u16) {
    term.resize(Rect::new(
        0,
        0,
        cols.clamp(MIN_DIM, MAX_DIM),
        rows.clamp(MIN_DIM, MAX_DIM),
    ));
}

/// Handle one burst of input (kaua::intake): what fd 0 already holds, a key at
/// a time. Returns true once a key quit the editor -- and stops there, so the
/// keys typed behind `:q` were never read and go to the shell.
fn dispatch_burst(
    src: &mut PollSource,
    ed: &mut Editor,
    term: &mut Terminal,
    dirty: &mut bool,
    saved: &mut bool,
) -> libthyla_rs::err::Result<bool> {
    let mut burst = src.burst(PollTimeout::Zero);
    while let Some(ev) = burst.next()? {
        match ev {
            Event::Key(k) => {
                ed.handle_key(k);
                *dirty = true;
                if let Some(req) = ed.take_request() {
                    *saved |= matches!(req, Request::Save { .. });
                    handle_request(ed, req);
                }
                if ed.quit {
                    return Ok(true);
                }
            }
            // A late CPR the launch probe missed under HVF (the slow serial
            // answered after the deadline): resize to the real console, swapping
            // the 80x24 fallback for fullscreen + repainting
            // (bug_nora_hvf_cpr_handshake -- the steady-state backstop).
            // An answer says what was true when the terminal read the question; the
            // file, if it has a size by now, what is.
            Event::Resize(c, r) => {
                let (c, r) = kaua::query::read_winsize().unwrap_or((c, r));
                take_size(term, c, r);
                *dirty = true;
            }
            _ => {}
        }
    }
    Ok(false)
}

/// Register fd 0 plus any live gopls and Ambush pipes and block for one of them.
fn poll_all(
    stdin_fd: i32,
    mux: &mut Mux,
    lsp: Option<&Lsp>,
    dap: Option<&Dap>,
    clip: Option<&Clip>,
    notes_fd: Option<i32>,
) -> Option<(Vec<Ready>, bool)> {
    // stdin_fd = src.poll_fd(): the pts `/dev/pts/<n>ready` sibling on a hosted
    // tile, or fd 0 on the console (F2 -- the pts data fd is POLLIN-always, so
    // fd 0 is unpollable; the ready sibling gives accurate wakes so notes/LSP/DAP
    // can multiplex against real keystrokes instead of a parked read).
    let mut fds: Vec<(i32, Tag)> = alloc::vec![(stdin_fd, TAG_STDIN)];
    let mut writes: Vec<(i32, Tag)> = Vec::new();
    if let Some(nfd) = notes_fd {
        fds.push((nfd, TAG_NOTES)); // #55c: tty:winch
    }
    if let Some(l) = lsp {
        fds.extend(l.poll_fds());
        writes.extend(l.write_fds());
    }
    if let Some(d) = dap {
        fds.extend(d.poll_fds());
        writes.extend(d.write_fds());
    }
    if let Some(c) = clip {
        fds.extend(c.poll_fd());
    }
    // An ending debug session must wake the loop at its deadline even if
    // nothing arrives, and so must what the clipboard client owes.
    let debug = dap.and_then(|d| d.deadline_ms());
    let owed = clip.and_then(|c| c.deadline_ms());
    let timeout = match debug.into_iter().chain(owed).min() {
        Some(ms) => PollTimeout::Millis(ms),
        None => PollTimeout::Block,
    };
    let debug_deadline = debug.is_some_and(|ms| owed.is_none_or(|o| ms <= o));
    let ready = mux.poll_rw(&fds, &writes, timeout).ok()?;
    Some((ready, debug_deadline))
}

/// What keys asked of the clipboard, then whatever its ring has ready. Returns true
/// when the editor should repaint.
fn drive_clipboard(clip: &mut Option<Clip>, woke: bool, ed: &mut Editor) -> bool {
    let request = ed.take_clipboard_request();
    let Some(c) = clip.as_mut() else {
        if request.is_none() {
            return false;
        }
        ed.set_status(String::from("no session clipboard here"));
        return true;
    };
    c.report_mode(ed);
    let asked = request.is_some();
    if let Some(request) = request {
        c.request(request, ed);
    }
    c.service(woke, ed) || asked
}

/// Act on a debugger command. `:debug` (re)starts a session; the rest need a
/// live one, reporting rather than acting when there is none.
fn drive_dap(dap: &mut Option<Dap>, req: DapRequest, ed: &mut Editor) {
    match req {
        DapRequest::Launch(prog) => match dap.as_mut() {
            // A live session ends first; the loop starts `prog` once it is
            // reaped.
            Some(d) if !d.is_dead() => d.relaunch(prog, ed),
            // `Dap::start` sets the status either way (launching / not
            // installed); nothing to add here.
            _ => *dap = Dap::start(&prog, ed),
        },
        other => match dap.as_mut() {
            Some(d) => d.command(other, ed),
            None => ed.set_status(String::from("no debug session (:debug <program> first)")),
        },
    }
}

/// Scroll to the cursor, render the editor into the back buffer, place the
/// cursor, and flush one diff frame to fd 1.
fn redraw(term: &mut Terminal, ed: &mut Editor) -> Result<()> {
    let area = term.area();
    // The text region (above the one-row status line, below the optional tab
    // strip); soft-wrap needs the width. In dashboard mode the editor is a
    // sub-rect, so scroll to THAT width -- `render` splits the same way, and a
    // mismatch would desync the wrapped cursor.
    let ed_area = view::editor_area(ed, area);
    let (_, tw, text_h) = view::text_metrics(ed_area, ed.text.line_count(), ed.show_tabs());
    ed.scroll_to(tw, text_h);
    let cur;
    {
        let buf = term.back_mut();
        buf.reset();
        cur = view::render(ed, area, buf);
    }
    // In text modes the painted block (mode colour) IS the cursor, so hide the
    // real terminal cursor; on the command line show the real cursor instead.
    term.set_cursor(if ed.block_cursor() { None } else { Some(cur) });
    term.flush()
}

/// Execute a file request raised by the editor (save / open), reporting the
/// outcome back through the editor's status line.
fn handle_request(ed: &mut Editor, req: Request) {
    match req {
        Request::Save { to, over } => {
            let Some(p) = to.or_else(|| ed.filename.clone()) else {
                return ed.save_refused(String::from("no file name (use :w <name>)"));
            };
            // By its name alone, before a formatter runs for nothing.
            if let Err(why) = ed.may_replace(&p, None, true, &Disk) {
                return ed.save_refused(save::not_saved(&p, &why));
            }
            // Stage 6: format-on-save for Go sources -- pipe the buffer
            // THROUGH gofmt (stdin -> stdout) BEFORE the durable write,
            // so one write lands the formatted bytes and unformatted
            // content never touches disk. The save is NEVER blocked:
            // a gofmt reject (syntax error mid-edit) or an absent
            // toolchain saves the buffer as-is.
            let mut bytes = ed.text.content();
            let mut fmt_note: Option<String> = None;
            if p.ends_with(".go") {
                match gofmt_source(&bytes) {
                    FmtOutcome::Formatted(new) => {
                        if new != bytes {
                            ed.text.replace_content(&new);
                            ed.modified = true;
                            bytes = new;
                        }
                    }
                    FmtOutcome::Rejected(msg) => fmt_note = Some(msg),
                    FmtOutcome::Unavailable => {}
                }
            }
            let may = |there| ed.may_replace(&p, there, over, &Disk);
            let data = bytes.as_bytes();
            match save::save(&mut Disk, &p, &here(), data, ed.spares(), may) {
                Ok((how, now)) => {
                    match how {
                        Saved::OnDisk => {
                            ed.drop_spares(&p);
                            ed.mark_saved(p, &bytes, now);
                        }
                        Saved::Taken => ed.mark_taken(p, &bytes, now),
                    }
                    if let Some(msg) = fmt_note {
                        ed.add_status(&format!("; not formatted: {}", msg));
                    }
                }
                Err(Failed::Untouched(why)) => ed.save_refused(why),
                Err(Failed::Unsaved { why, now, spare }) => ed.save_failed(&p, why, now, spare),
            }
        }
        Request::Open(p) => {
            // Open in a new buffer (T3).
            match load(&p) {
                Ok(there) => {
                    let stamp = there.as_ref().and_then(|(_, stamp)| *stamp);
                    if !stamp.is_some_and(|s| ed.show_file(&p, s, &Disk)) {
                        ed.open_buffer(Some(p.clone()), text_of(&there));
                        mark(ed, &p, &there);
                    }
                }
                Err(e) => ed.open_failed(format!("{}: {}", p, e)),
            }
        }
        Request::Reload(p) => match load(&p) {
            Ok(Some((text, stamp))) => {
                ed.reload(&text, stamp);
                mark(ed, &p, &Some((text, stamp)));
            }
            Ok(None) => ed.set_status(format!("{}: {}", p, Error::NotFound)),
            Err(e) => ed.set_status(format!("{}: {}", p, e)),
        },
        Request::ListDir(dir) => match list_dir_files(&dir) {
            Ok(names) => ed.open_file_picker(names),
            Err(e) => ed.set_status(format!("{}: {}", dir, e)),
        },
    }
}

/// List `dir`'s file entries (names, sorted; directories skipped) for the fuzzy
/// file picker (Space-f). A flat cwd listing -- a recursive walk and directory
/// navigation in the picker are documented v1.x niceties (KAUA.md seam).
fn list_dir_files(dir: &str) -> Result<Vec<String>> {
    let mut names = Vec::new();
    for ent in fs::read_dir(dir)? {
        let ent = ent?;
        if !ent.is_dir() {
            names.push(String::from(ent.file_name()));
        }
    }
    names.sort();
    Ok(names)
}

fn here() -> Here {
    Here {
        home: env::var("HOME"),
        cwd: env::current_dir().ok(),
    }
}

/// The text of a file, and which file it is.
type Loaded = (String, Option<Stamp>);

fn text_of(there: &Option<Loaded>) -> &str {
    there.as_ref().map_or("", |(text, _)| text)
}

/// Tell the editor where the text in sight is from, and what an earlier editor left of it.
fn mark(ed: &mut Editor, path: &str, there: &Option<Loaded>) {
    if let Some((text, stamp)) = there {
        ed.mark_from_disk(text, *stamp);
    }
    let text = there.as_ref().map(|(text, _)| text.as_bytes());
    ed.mark_left(save::left_over(&Disk, path, &here(), text));
}

/// What a buffer for `path` starts with; None for one that is not there, which `:w` makes. Any
/// other failure is told: an empty buffer would hide what is there.
fn load(path: &str) -> Result<Option<Loaded>> {
    match read_file(path) {
        Ok(text) => Ok(Some(text)),
        Err(Error::NotFound) => Ok(None),
        Err(e) => Err(e),
    }
}

/// Read `path` as UTF-8 text, bounded by `MAX_FILE`. A non-UTF-8 or oversized
/// file is reported (the editor is text-only); the bytes are never partially
/// loaded. The stamp is taken first: of a file that somebody writes in the meantime it is one
/// of the past, and a save will ask.
fn read_file(path: &str) -> Result<Loaded> {
    let mut f = File::open(path)?;
    let stamp = disk::stamp(&f);
    let bytes = slurp_capped(&mut f, MAX_FILE)?;
    let s = core::str::from_utf8(&bytes).map_err(|_| Error::InvalidArgument)?;
    Ok((String::from(s), stamp))
}

/// Where the Go toolchain ships in the default image (Stage 6); matches ut's
/// static `$path` entry. A namespace without it (a non-bake image, a confined
/// Proc) fails the spawn -> `Unavailable` -> the save proceeds unformatted.
const GOFMT_PATH: &str = "/goroot/bin/gofmt";
/// stderr drain cap: go/parser bails out after ~10 errors per file, so real
/// diagnostics are far under this (and under the 4 KiB kernel pipe ring --
/// which is why draining stdout BEFORE stderr cannot deadlock).
const GOFMT_STDERR_CAP: usize = 4096;

/// Outcome of piping a buffer through gofmt.
enum FmtOutcome {
    /// rc 0: the formatted source (may equal the input).
    Formatted(String),
    /// gofmt rejected the input (syntax error mid-edit is the normal case);
    /// the first diagnostic line, for the status bar. The save proceeds
    /// with the UNFORMATTED buffer -- a formatter must never block a save.
    Rejected(String),
    /// No usable formatter (absent binary / spawn failure / output pathology).
    /// Silently save as-is.
    Unavailable,
}

/// Format Go source by piping it THROUGH gofmt: write the buffer to the
/// child's stdin, close it, read the formatted result from stdout. No
/// tempfile, no `-w` + reload -- one durable write later lands the formatted
/// bytes, and unformatted content never touches disk.
///
/// Deadlock-freedom: gofmt slurps ALL of stdin before emitting anything
/// (processFile does io.ReadAll first), so write-all -> close -> read-all is
/// safe; stderr stays under the pipe ring (see GOFMT_STDERR_CAP).
///
/// Console discipline: all three stdio slots are Piped -- the child can never
/// scribble on nora's raw-mode alt-screen (fd 1) or read its keystrokes
/// (fd 0). nora is not self-managing (no notes fd), so a `pipe` note from a
/// died-early gofmt is dropped by the kernel and the failed write surfaces
/// here as a plain Err (LS-5: only `interrupt` default-terminates).
fn gofmt_source(input: &str) -> FmtOutcome {
    let mut child = match Command::new(GOFMT_PATH)
        .stdin(Stdio::Piped)
        .stdout(Stdio::Piped)
        .stderr(Stdio::Piped)
        .spawn()
    {
        Ok(c) => c,
        Err(_) => {
            return FmtOutcome::Unavailable;
        }
    };
    // Feed the buffer; the drop closes the write end so gofmt sees EOF. A
    // write error (child died early) falls through -- the exit status decides.
    let mut stdin_ok = false;
    if let Some(mut si) = child.stdin.take() {
        stdin_ok = si.write_all(input.as_bytes()).is_ok();
    }
    // Drain stdout first (the big stream), then stderr. On overflow
    // slurp_capped errors (never truncates) -> empty -> the guards below
    // refuse the result rather than adopt a partial one.
    let out = match child.stdout.take() {
        Some(mut so) => slurp_capped(&mut so, MAX_FILE).unwrap_or_default(),
        None => Vec::new(),
    };
    let err_text = match child.stderr.take() {
        Some(mut se) => slurp_capped(&mut se, GOFMT_STDERR_CAP).unwrap_or_default(),
        None => Vec::new(),
    };
    // ALWAYS reap -- nora is long-lived; an unreaped child is a zombie leak.
    let ok = match child.wait() {
        Ok(st) => st.success() && stdin_ok,
        Err(_) => false,
    };
    if !ok {
        // First diagnostic line ("<standard input>:LINE:COL: message"),
        // clipped for the one-line status bar.
        let first = err_text.split(|&b| b == b'\n').next().unwrap_or(&[]);
        let msg = core::str::from_utf8(first).unwrap_or("(non-utf8 diagnostic)");
        let msg = if msg.is_empty() { "formatter failed" } else { msg };
        let clipped: String = msg.chars().take(120).collect();
        return FmtOutcome::Rejected(clipped);
    }
    // rc 0: adopt the output -- guarded so a pathological empty/oversized/
    // non-UTF-8 result can never clobber the user's buffer.
    if out.is_empty() && !input.is_empty() {
        return FmtOutcome::Unavailable;
    }
    match String::from_utf8(out) {
        Ok(s) => FmtOutcome::Formatted(s),
        Err(_) => FmtOutcome::Unavailable,
    }
}

/// Parse `[-R] [file]` from argv operands. `-R` opens read-only (a viewer);
/// the first non-flag operand is the file to edit.
fn parse_args() -> (bool, Option<String>) {
    let mut readonly = false;
    let mut filename = None;
    for op in env::args().operands() {
        if op == b"-R" {
            readonly = true;
        } else if filename.is_none() {
            if let Ok(s) = core::str::from_utf8(op) {
                filename = Some(String::from(s));
            }
        }
    }
    (readonly, filename)
}

/// Adopt the session's theme over nora's Bonfire default, so an editor launched
/// inside a Halcyon session follows the session palette instead of painting
/// Bonfire on a light ground (s7). Precedence: the user's nora palette dotfile >
/// the session's `/env/HALCYON_PALETTE` > `BONFIRE`. Any source that is absent
/// or unparseable simply does not apply -- an unthemed console keeps Bonfire.
/// Called once, before the first render (theme::set_palette's contract).
fn adopt_session_palette() {
    let mut p = theme::BONFIRE;
    if let Some(env_text) = env::var("HALCYON_PALETTE") {
        p = p.with_overrides(&env_text);
    }
    if let Some(dot_text) = read_palette_dotfile() {
        p = p.with_overrides(&dot_text);
    }
    theme::set_palette(p);
}

/// The user's nora palette dotfile: `$HOME/.config/nora/palette`, the same
/// `role=RRGGBB` format as `/env/HALCYON_PALETTE`. Absent `HOME`, an absent
/// file, or a read error all mean "no dotfile" -- a best-effort override.
fn read_palette_dotfile() -> Option<String> {
    let home = env::var("HOME")?;
    let mut path = String::with_capacity(home.len() + 21);
    path.push_str(&home);
    path.push_str("/.config/nora/palette");
    read_file(&path).ok().map(|(text, _)| text)
}
