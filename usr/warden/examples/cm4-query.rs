//! Private RAM diagnostic. No card service or login.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::ask_only()
}
