//! Physical owner for the RAM write comparison only (BOARD-STORAGE-DESIGN §13).
#![no_std]
#![no_main]

#[path = "../src/physical.rs"]
mod physical;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    physical::start::<true>()
}
