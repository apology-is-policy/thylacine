//! The tests' heap, which refuses a thread its large blocks when a test asks for that, and counts
//! what a thread holds of it.
use core::cell::Cell;
use std::alloc::{GlobalAlloc, Layout, System};

const LARGE: usize = 64 << 10;
std::thread_local! {
    static LEFT: Cell<usize> = const { Cell::new(usize::MAX) };
    // What this thread holds, and the most it has held.
    static HELD: Cell<(isize, isize)> = const { Cell::new((0, 0)) };
    static SPARE: Cell<bool> = const { Cell::new(true) };
    // What the account has left, and whether the heap has a block free for whoever asks nobody.
    static ROOM: Cell<u64> = const { Cell::new(u64::MAX) };
    static HOLE: Cell<bool> = const { Cell::new(false) };
    // Whether room is held for a copy, and the blocks that were given while none was.
    static BARE: Cell<(bool, usize)> = const { Cell::new((false, 0)) };
    // What was last asked for this thread's ballast, and the size that it is to have.
    static LAID: Cell<(usize, usize)> = const { Cell::new((0, 0)) };
}

/// What a block of `size` takes of a guest's heap (`thyla_heap`): dlmalloc's chunk of it, or whole pages.
fn takes(size: usize) -> isize {
    let n = if size < 256 << 10 { (size + 8).next_multiple_of(16).max(32) } else { size.next_multiple_of(4096) };
    n as isize
}

fn held(more: isize) {
    // A thread that ends frees its last blocks after its counts have gone.
    let _ = HELD.try_with(|h| {
        let now = h.get().0 + more;
        h.set((now, h.get().1.max(now)));
    });
}

fn had(size: usize) -> bool {
    let _ = BARE.try_with(|b| {
        let (aside, n) = b.get();
        b.set((aside, n + usize::from(!aside)));
    });
    size < LARGE
        || LEFT.with(|left| match left.get() {
            usize::MAX => true,
            0 => false,
            n => {
                left.set(n - 1);
                true
            }
        })
}

struct Heap;
// SAFETY: the system's own blocks, or none.
unsafe impl GlobalAlloc for Heap {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        if !had(l.size()) {
            return core::ptr::null_mut();
        }
        held(takes(l.size()));
        unsafe { System.alloc(l) }
    }
    unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
        held(-takes(l.size()));
        unsafe { System.dealloc(p, l) }
    }
    unsafe fn realloc(&self, p: *mut u8, l: Layout, size: usize) -> *mut u8 {
        if !had(size) {
            return core::ptr::null_mut();
        }
        // Both blocks are held while one is copied into the other.
        held(takes(size));
        held(-takes(l.size()));
        unsafe { System.realloc(p, l, size) }
    }
}

#[global_allocator]
static HEAP: Heap = Heap;

/// What `f` gives, the most this thread held in it above what it held before, and what it holds after.
pub fn peak<R>(f: impl FnOnce() -> R) -> (R, isize, isize) {
    let before = HELD.with(|h| h.get().0);
    HELD.with(|h| h.set((before, before)));
    let r = f();
    let (after, most) = HELD.with(|h| h.get());
    (r, most - before, after - before)
}

/// This thread's `aside::Room` is there from now on, or gone.
pub fn set_aside(is: bool) {
    BARE.with(|b| b.set((is, b.get().1)));
}

/// What `f` gives, and how many blocks it was given while no `aside::Room` was held.
pub fn bare<R>(f: impl FnOnce() -> R) -> (R, usize) {
    let before = BARE.with(|b| b.get().1);
    let r = f();
    (r, BARE.with(|b| b.get().1) - before)
}

pub fn lay(n: usize) {
    LAID.with(|l| l.set((n, n)));
}

pub fn size(n: usize) {
    LAID.with(|l| l.set((l.get().0, n)));
}

pub fn laid() -> (usize, usize) {
    LAID.with(|l| l.get())
}

pub fn room() -> u64 {
    ROOM.with(|r| r.get())
}

pub fn has_hole() -> bool {
    HOLE.with(|h| h.get())
}

/// What `f` gives when the account has `room` bytes left, and the heap a block free or not.
pub fn with_room<R>(room: usize, hole: bool, f: impl FnOnce() -> R) -> R {
    ROOM.with(|r| r.set(room as u64));
    HOLE.with(|h| h.set(hole));
    let r = f();
    HOLE.with(|h| h.set(false));
    ROOM.with(|r| r.set(u64::MAX));
    r
}

/// Whether this thread has memory for what can be done without.
pub fn has_spare() -> bool {
    SPARE.with(|s| s.get())
}

/// What `f` gives when it has none.
pub fn without_spare<R>(f: impl FnOnce() -> R) -> R {
    SPARE.with(|s| s.set(false));
    let r = f();
    SPARE.with(|s| s.set(true));
    r
}

/// What `f` gives when this thread is refused every large block after `n`.
pub fn after<R>(n: usize, f: impl FnOnce() -> R) -> R {
    LEFT.with(|left| left.set(n));
    let r = f();
    LEFT.with(|left| left.set(usize::MAX));
    r
}
