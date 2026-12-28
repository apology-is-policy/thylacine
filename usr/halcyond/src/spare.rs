//! Memory for what the session can do without: a picture's rows in a frame, a raster on its way to a
//! tile, a text on its way to the clipboard. Without room the answer is no, and the ballast
//! (`ballast`) stays for what no frame can be drawn without.

use alloc::vec::Vec;

/// An empty list with room for `n`, or None.
#[cfg(feature = "guest")]
pub fn vec<T>(n: usize) -> Option<Vec<T>> {
    // SAFETY: main.rs has ThylaAlloc for its global allocator.
    unsafe { libthyla_rs::alloc::spare_vec(n) }
}

#[cfg(not(feature = "guest"))]
pub fn vec<T>(n: usize) -> Option<Vec<T>> {
    #[cfg(test)]
    if !crate::short::has_spare() {
        return None;
    }
    let mut v = Vec::new();
    v.try_reserve_exact(n).ok()?;
    Some(v)
}
