//! Shared `--help` / bad-usage plumbing so every tool behaves the GNU way: a
//! `--help` anywhere prints the tool's usage to stdout and exits 0; a usage
//! error prints to stderr with a `Try 'tool --help'` hint and exits 2.
//!
//! Backend-gated (uses libthyla-rs io); each tool keeps its own `USAGE` string.

use libthyla_rs::env::Args;
use libthyla_rs::eprintln;
use libthyla_rs::io::{self, OutSink};

/// If any argument (before a `--` terminator) is `--help`, print `usage` to
/// stdout and return the exit status -- the caller `return`s it: 0, or 1 when
/// stdout did not take it. Position-independent.
pub fn help_if_requested(args: Args, usage: &str) -> Option<i64> {
    help_or(args, usage, 1)
}

/// The same for a tool whose status 1 is an answer: `trouble` when stdout did not
/// take the help.
pub fn help_or(args: Args, usage: &str, trouble: i64) -> Option<i64> {
    let mut i = 1;
    while let Some(a) = args.get_str(i) {
        if a == "--" {
            break;
        }
        if a == "--help" {
            let prog = args.get_str(0).and_then(|p| p.rsplit('/').next()).unwrap_or("");
            let mut out = OutSink::new();
            out.put(usage.as_bytes());
            return Some(if out.finish(prog, 0) == 0 { 0 } else { trouble });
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

/// The exit status of a tool that wrote to stdout itself, once all it wrote was
/// taken: `status`, or 1 with a line when the close says that the last of it was
/// not (`io::Stdout::close`). `OutSink::finish` does the same for the others.
pub fn close_stdout(prog: &str, status: i64) -> i64 {
    match io::stdout().close() {
        Ok(()) => status,
        Err(e) => {
            eprintln!("{}: write error: {}", prog, e);
            1
        }
    }
}
