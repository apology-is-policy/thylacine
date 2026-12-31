// realm [--color[=WHEN]] PATH... -- print each path's namespace realm.
//
// The Thylacine answer to "what KIND of thing is this in the namespace?": a real
// filesystem object (fs), a device (dev), a live kernel-served graft, or a mount
// point -- `remote` when a member mounted there comes from a 9P session declared
// remote, else `mount` (read from the caller's own /proc/<pid>/ns, ahead of the
// fstat inference). A graft is a path `readdir` lists but `fstat` cannot cross
// (no stat_native) and the mount list does not name -- the distinction Unix has
// no word for. Sharpens to the exact Dev class once a kernel SYS_FD_DEVCLASS
// lands (COREUTILS-THYLACINE-DESIGN.md). A presentation tool -> color on the
// console (auto).

#![no_std]
#![no_main]
#![allow(clippy::write_with_newline)] // a trailing \n in a color-formatted line reads naturally

extern crate alloc;
use alloc::vec::Vec;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use alloc::format;
use core::fmt::Write as _;
use coreutils::color::{self, ColorMode};
use coreutils::nsmount::MountRealms;
use coreutils::{boxd, meta, palette, usage};
use libthyla_rs::env::{self, Args};
use libthyla_rs::fs;
use coreutils::complain;
use libthyla_rs::io;

const USAGE: &str = "\
usage: realm [--color[=WHEN]] PATH...
  Print each PATH's namespace realm: fs (a filesystem object), dev (a
  device), graft (a live kernel-served namespace, which fstat cannot
  cross), or for a mount point mount -- remote when it is a network mount.
  --color[=WHEN]  colorize: always | never | auto (default)
  --help          show this help

Examples:
  realm /               # fs
  realm /srv            # mount (a mount point)
";

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

/// `(realm, color)` for `path`. Empty realm means "no such path" (the parent
/// does not list it either).
fn realm_of(realms: &MountRealms, path: &str) -> (&'static str, &'static str) {
    match coreutils::path::abs(path).and_then(|a| realms.realm(&a)) {
        Some("remote") => return ("remote", palette::EMBER),
        Some(r) => return (r, palette::VIOLET),
        None => {}
    }
    match fs::metadata(path) {
        Ok(m) => {
            let k = meta::kind_of(&m);
            (k.realm(), k.color())
        }
        // fstat failed: a graft (the parent lists it -- a mount point with no
        // stat_native) vs a path that does not exist.
        Err(_) => {
            if parent_lists(path) {
                ("graft", palette::VIOLET)
            } else {
                ("", palette::FG)
            }
        }
    }
}

/// Whether `path`'s parent directory lists its basename (so the path EXISTS even
/// though fstat could not cross into it -- the graft signature).
fn parent_lists(path: &str) -> bool {
    let trimmed = path.trim_end_matches('/');
    let (parent, base) = match trimmed.rfind('/') {
        Some(0) => ("/", &trimmed[1..]),
        Some(i) => (&trimmed[..i], &trimmed[i + 1..]),
        None => (".", trimmed),
    };
    if base.is_empty() {
        return false;
    }
    if let Ok(rd) = fs::read_dir(parent) {
        for ent in rd.flatten() {
            if ent.file_name() == base {
                return true;
            }
        }
    }
    false
}

fn run(args: Args) -> i64 {
    if let Some(rc) = usage::help_if_requested(args, USAGE) {
        return rc;
    }
    let mut mode = ColorMode::Auto; // color iff console (the H-1 SYS_FD_DEVCLASS unification)
    let mut paths: Vec<&str> = Vec::new();
    let mut opts_done = false;
    let mut i = 1;
    while let Some(a) = args.get_str(i) {
        i += 1;
        if !opts_done {
            if a == "--" {
                opts_done = true;
                continue;
            }
            if a == "--color" {
                mode = ColorMode::Always;
                continue;
            }
            if let Some(w) = a.strip_prefix("--color=") {
                match ColorMode::parse_when(w) {
                    Some(m) => mode = m,
                    None => return usage::die("realm", &format!("invalid --color value -- '{}'", w)),
                }
                continue;
            }
            if a.starts_with('-') && a != "-" && a.len() > 1 {
                return usage::die("realm", &format!("invalid option -- '{}'", a));
            }
        }
        paths.push(a);
    }
    if paths.is_empty() {
        return usage::die("realm", "missing operand");
    }

    let on = mode.resolve(stdout_is_console);
    let mut out = io::OutSink::new();
    let mut status = 0;
    let realms = meta::mount_realms();
    if realms.truncated() {
        meta::warn_mount_list_cut("realm");
    }
    let found: Vec<(&str, &'static str, &'static str)> =
        paths.iter().map(|p| { let (r, c) = realm_of(&realms, p); (*p, r, c) }).collect();
    let rw = found.iter().map(|(_, r, _)| r.len()).max().unwrap_or(0).max(5);
    for (path, realm, color) in found {
        if realm.is_empty() {
            complain!("realm: {}: no such path", path);
            status = 1;
            continue;
        }
        let _ = write!(
            out,
            "{}{:<rw$}{}  {}{}{}\n",
            color::col(color, on),
            realm,
            color::reset(on),
            color::col(color, on),
            boxd::shown(path, on),
            color::reset(on),
            rw = rw
        );
    }
    out.finish("realm", status)
}

/// `--color=auto`: stdout is the interactive console iff its Dev class is
/// `'c'` (`SYS_FD_DEVCLASS`; H-1 closed the long-parked `true` stub).
fn stdout_is_console() -> bool {
    libthyla_rs::stdout_is_terminal()
}
