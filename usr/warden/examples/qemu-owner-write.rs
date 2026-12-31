//! Only for the RAM write comparison (BOARD-STORAGE-DESIGN §13).
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::qemu_owner_write()
}
