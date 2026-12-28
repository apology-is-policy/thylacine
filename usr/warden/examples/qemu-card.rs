//! Test-only Warden executable for the synthetic raspi4b CM4 tree.
//! Install as /bin/warden only in a private emulator ramfs.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    libthyla_rs::t_putstr("warden: QEMU ONLY card clock and signalling fixture\n");
    warden::run(Some(100_000_000))
}
