//! Private physical RAM comparison. Requires the independent slot evidence of section 11.
#![no_std]
#![no_main]

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    warden::cm4::read_only()
}
