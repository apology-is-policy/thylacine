#![no_std]
#![no_main]

// No QEMU card parameters in the installed hardware broker.
#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::run(None)
}
