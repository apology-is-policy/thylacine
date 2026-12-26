// echo [-n] [ARG...] -- write arguments to stdout, space-separated, with a
// trailing newline unless -n. Bytes pass through verbatim (no backslash
// escapes -- that is `echo -e`, a bash extension out of scope here).
//
// A line leaves in one write, its newline with it: a control file takes each
// write as a command of its own, and `echo add 10.0.0.5 24 > ctl` is one.

#![no_std]
#![no_main]

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::env::{self, Args};
use libthyla_rs::io::OutSink;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

const USAGE: &str = "\
usage: echo [-n] [ARG...]
  Print the ARGs separated by spaces, then a newline. Bytes pass through
  verbatim (no backslash-escape processing).
  -n      omit the trailing newline
  --help  show this help

Examples:
  echo hello world      # hello world
  echo -n 'prompt: '    # no trailing newline
";

fn run(args: Args) -> i64 {
    if let Some(rc) = coreutils::usage::help_if_requested(args, USAGE) {
        return rc;
    }

    let mut idx = 1; // argv[0] is the program name
    let mut newline = true;

    if args.get(idx) == Some(b"-n") {
        newline = false;
        idx += 1;
    }

    let mut out = OutSink::new();
    let mut first = true;
    while let Some(a) = args.get(idx) {
        if !first {
            out.put(b" ");
        }
        out.put(a);
        first = false;
        idx += 1;
    }

    if newline {
        out.put(b"\n");
    }
    out.finish("echo", 0)
}
