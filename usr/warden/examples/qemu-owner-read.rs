//! Emulator only. The owner has no device, DMA pool or driver rights.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::qemu_owner_read_only()
}
