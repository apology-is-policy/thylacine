//! Shared `--help` / bad-usage plumbing so every tool behaves the GNU way: a
//! `--help` anywhere prints the tool's usage to stdout and exits 0; a usage
//! error prints to stderr with a `Try 'tool --help'` hint and exits 2.
//!
//! Backend-gated (uses libthyla-rs io); each tool keeps its own `USAGE` string.

use libthyla_rs::env::Args;
use libthyla_rs::eprintln;
use libthyla_rs::io::OutSink;

/// If any argument (before a `--` terminator) is `--help`, print `usage` to
/// stdout and return the status -- the caller `return`s it. Position-independent.
pub fn help_if_requested(args: Args, usage: &str) -> Option<i64> {
    help_or(args, usage, 1)
}

/// The same for a tool whose exit 1 is a verdict: help that could not be written
/// is `failed`.
pub fn help_or(args: Args, usage: &str, failed: i64) -> Option<i64> {
    let mut i = 1;
    while let Some(a) = args.get_str(i) {
        if a == "--" {
            break;
        }
        if a == "--help" {
            let prog = args.get_str(0).unwrap_or("help");
            let mut out = OutSink::new();
            out.put(usage.as_bytes());
            let status = out.finish(prog.rsplit('/').next().unwrap_or(prog), 0);
            return Some(if status == 0 { 0 } else { failed });
        }
        i += 1;
    }
    None
}

/// The `Try 'PROG --help' for more information.` hint (stderr). Pair it with the
/// tool's specific error message + a `return 2`.
pub fn hint(prog: &str) {
    eprintln!("Try '{} --help' for more information.", prog);
}

/// `PROG: MSG` + the hint, returning 2 (GNU's bad-usage exit). The one-call form
/// for an option/operand error.
pub fn die(prog: &str, msg: &str) -> i64 {
    eprintln!("{}: {}", prog, msg);
    hint(prog);
    2
}
