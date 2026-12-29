//! Negative control for the installed login path in QEMU only.
//! Substitute for /bin/cardfs in a private ramfs. Leave the readiness
//! pipe open without writing to it. Never touch the slot or post a name.
#![no_std]
#![no_main]

extern crate alloc;

use alloc::format;
use libdriver::supervise::READY_WAIT_MS;
use libthyla_rs::time::{sleep, Duration};

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

const PERIOD_MS: u64 = 500;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    // The kernel log is separate from fd 1. A series of ticks distinguishes
    // a live child from a failed spawn or an exit during the readiness wait.
    for n in 0..(2 * READY_WAIT_MS / PERIOD_MS) {
        let line = format!("QEMU ONLY silent-card: tick {n}\n");
        if libthyla_rs::t_putstr(&line) < 0 || sleep(Duration::from_millis(PERIOD_MS)).is_err() {
            break;
        }
    }
    // A missed kill must not make the fixture run forever.
    libthyla_rs::t_putstr("QEMU ONLY silent-card: failed\n");
    1
}
