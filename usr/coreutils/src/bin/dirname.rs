// dirname PATH -- strip the last component.
//
// Exercises libthyla-rs::fs::Path::parent(). Its result is mapped to the
// POSIX dirname answer (DOC-GAP G08): parent() returns Some("") for a bare
// relative name (POSIX dirname -> "."), and None for "/" and "" (POSIX
// dirname -> "/" and "." respectively).

#![no_std]
#![no_main]

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libthyla_rs::env::{self, Args};
use libthyla_rs::fs::Path;
use libthyla_rs::eprintln;
use libthyla_rs::io::OutSink;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

const USAGE: &str = "\
usage: dirname PATH
  Print PATH with its last component removed (the containing directory).
  --help  show this help

Examples:
  dirname /usr/bin/ut   # /usr/bin
  dirname file.txt      # .
";

fn run(args: Args) -> i64 {
    if let Some(rc) = coreutils::usage::help_if_requested(args, USAGE) {
        return rc;
    }

    let path = match args.get_str(1) {
        Some(p) => p,
        None => {
            eprintln!("dirname: missing operand");
            return 1;
        }
    };

    let name: &str = match Path::new(path).parent() {
        Some(p) if p.as_str().is_empty() => ".", // bare relative name -> "."
        Some(p) => p.as_str(),
        None => {
            // parent() == None for "/" (and all-slashes) and for "".
            if !path.is_empty() && path.trim_end_matches('/').is_empty() {
                "/"
            } else {
                "."
            }
        }
    };

    let mut out = OutSink::new();
    out.put(name.as_bytes());
    out.put(b"\n");
    out.finish("dirname", 0)
}
