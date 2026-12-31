// id [-u | -g] -- print the calling user's uid + gid.
//
// v1.0 is NUMERIC + primary-group-only: uid->name resolution and getgroups (the
// supplementary-group set) are recorded v1.x seams (ARCH §22.6 / LS-K). `-u`
// prints just the uid, `-g` just the gid (the common scripting forms); no-arg
// prints "uid=N gid=M groups=M". `-n` (names) and `id <user>` need the name
// service and are rejected.

#![no_std]
#![no_main]

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use core::fmt::Write;
use libthyla_rs::env::{self, Args};
use libthyla_rs::io::OutSink;
use coreutils::complain;
use libthyla_rs::{eprintln, identity};

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

const USAGE: &str = "\
usage: id [-u | -g]
  Print the caller's identity. No flag: 'uid=N gid=M groups=M'. -u prints
  only the numeric uid; -g only the gid. (Numeric only -- no name service.)
  --help  show this help

Examples:
  id          # uid=1000 gid=1000 groups=1000
  id -u       # 1000
";

fn run(args: Args) -> i64 {
    if let Some(rc) = coreutils::usage::help_if_requested(args, USAGE) {
        return rc;
    }

    let mut only_u = false;
    let mut only_g = false;
    let mut idx = 1;
    while let Some(a) = args.get_str(idx) {
        match a {
            "-u" => only_u = true,
            "-g" => only_g = true,
            "-n" => {
                eprintln!("id: -n (names) unsupported at v1.0 (no name service)");
                return 1;
            }
            _ => {
                if a.starts_with('-') {
                    complain!("id: invalid option '{}'", a);
                } else {
                    eprintln!("id: operands unsupported at v1.0 (no name service)");
                }
                return 1;
            }
        }
        idx += 1;
    }
    if only_u && only_g {
        eprintln!("id: cannot print both -u and -g");
        return 1;
    }

    let uid = identity::uid();
    let gid = identity::gid();
    let mut out = OutSink::new();
    if only_u {
        let _ = writeln!(out, "{}", uid);
    } else if only_g {
        let _ = writeln!(out, "{}", gid);
    } else {
        // No getgroups at v1.0, so "groups" is the primary gid alone.
        let _ = writeln!(out, "uid={} gid={} groups={}", uid, gid, gid);
    }
    out.finish("id", 0)
}
