//! Emulator RAM rehearsal only. Never include in a physical image.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::qemu_read_only()
}
