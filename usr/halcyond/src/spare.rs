//! Memory for what the session can do without: a picture's rows in a frame, a raster on its way to a
//! tile, a text on its way to the clipboard. Without room the answer is no, and the ballast
//! (`ballast`) stays for what no frame can be drawn without.

use alloc::vec::Vec;
use core::sync::atomic::{AtomicUsize, Ordering};

/// What a frame needs of the ballast; all there is until the session has laid one.
static FRAME: AtomicUsize = AtomicUsize::new(usize::MAX);

/// The ballast has `bytes` for a frame, and what it has beyond them is a reader's.
pub fn frame_needs(bytes: usize) {
    FRAME.store(bytes, Ordering::Relaxed);
}

/// Whether there is room for the `n` bytes that reading a history takes. Memory is short when
/// somebody wants to read what a program said last, so the ballast has a part for one reader.
pub fn for_reader(n: usize) -> bool {
    #[cfg(feature = "guest")]
    // SAFETY: main.rs has ThylaAlloc for its global allocator.
    return unsafe { libthyla_rs::alloc::spare_vec_beyond::<u8>(n, FRAME.load(Ordering::Relaxed)) }.is_some();
    #[cfg(not(feature = "guest"))]
    vec::<u8>(n).is_some()
}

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
