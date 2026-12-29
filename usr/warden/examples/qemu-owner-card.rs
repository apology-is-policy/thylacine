//! QEMU ONLY. Writable system with a simulated owner and real loss notice.
//! Never install on a board. See BOARD-CARD-WARDEN.md.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::qemu_owner_card()
}
