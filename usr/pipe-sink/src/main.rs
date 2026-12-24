// /pipe-sink -- U-6d-a multi-element pipeline test fixture (sink side).
//
// Reads fd 0 (stdin) to EOF into a stack buffer and exits with a status
// that encodes what it saw. In a pipeline, fd 0 is the kernel-installed
// pipe read end (the upstream element's stdout end).
//
// Exit status is BINARY at v1.0:
//   0 -- read exactly EXPECT.
//   1 -- anything else (read error / EOF-empty / mismatch / overflow).
//
// This sink returns just 0 (clean) or 1 (any failure) by design: the
// pipeline's wait only needs pass/fail from it, so a richer code would add
// nothing here. (#91 landed: sys_exits_handler now preserves a child's real
// exit byte -- distinct codes WOULD survive -- but this fixture does not need
// them, so it keeps the simple 0/1.)
//
// Two pipeline probes consume this:
//   `pipe-src | pipe-sink`  -> 0  (data transfer + correct wiring)
//   `hello-rs | pipe-sink`  -> 1  (hello-rs writes via SYS_PUTS, never
//                                  fd 1, so the pipe carries no bytes;
//                                  sink sees EOF -> returns 1; pipefail
//                                  reports the rightmost non-zero = 1)
//
// `pipe-sink late <seconds>` is another program under the same roof: it reads
// nothing for so long, says LATE-START, reads to EOF whatever comes and says
// COUNT <bytes>. It holds a pipe full while something happens to the writer
// (tools/interactive/net-reset.exp). A script cannot do it: ut gives a program
// that a script starts an empty input.

#![no_std]
#![no_main]

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

// Must match pipe-src's PAYLOAD. 13 bytes.
const EXPECT: &[u8] = b"PIPE-DATA-OK\n";

fn late(seconds: u64) -> i64 {
    if libthyla_rs::time::sleep(libthyla_rs::time::Duration::from_secs(seconds)).is_err() {
        return 1;
    }
    libthyla_rs::println!("LATE-START");
    let mut buf = [0u8; 4096];
    let mut total = 0u64;
    loop {
        // SAFETY: t_read is the raw SYS_READ SVC wrapper; buf is live and as long as said.
        let n = unsafe { libthyla_rs::t_read(0, buf.as_mut_ptr(), buf.len()) };
        if n < 0 {
            return 1;
        }
        if n == 0 {
            break;
        }
        total += n as u64;
    }
    libthyla_rs::println!("COUNT {}", total);
    0
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    let mut args = libthyla_rs::env::args().operands();
    if args.next() == Some(&b"late"[..]) {
        let seconds = args.next().and_then(|a| core::str::from_utf8(a).ok()).and_then(|a| a.parse().ok());
        return seconds.map_or(1, late);
    }
    let mut buf = [0u8; 64];
    let mut total = 0usize;
    loop {
        if total >= buf.len() {
            return 1; // more than EXPECT.len() bytes -- mismatch
        }
        // SAFETY: t_read is the raw SYS_READ SVC wrapper; (ptr+total,
        // len-total) stays within buf.
        let n = unsafe {
            libthyla_rs::t_read(0, buf.as_mut_ptr().add(total), buf.len() - total)
        };
        if n < 0 {
            return 1; // read error
        }
        if n == 0 {
            break; // EOF
        }
        total += n as usize;
    }
    if total != EXPECT.len() {
        return 1; // EOF-empty or wrong length
    }
    let mut i = 0usize;
    while i < total {
        if buf[i] != EXPECT[i] {
            return 1;
        }
        i += 1;
    }
    0
}
