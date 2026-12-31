// libthyla-rs::alloc -- the native heap (B-1c; ARCH 6.5 "Capacity").
//
// `ThylaAlloc` is the `core::alloc::GlobalAlloc` a native binary opts into:
//
//     #[global_allocator]
//     static ALLOC: libthyla_rs::alloc::ThylaAlloc =
//         libthyla_rs::alloc::ThylaAlloc;
//     extern crate alloc;
//
// after which the `alloc` crate (Box, Vec, String, BTreeMap, ...) is usable
// throughout the binary.
//
// The heap has no fixed size: it grows until the system is out of memory and
// gives memory back as it is freed. The policy is thyla-heap's -- dlmalloc
// over lazy reservations for blocks under 256 KiB whose alignment is under
// 256 KiB too, a reservation of its own for a larger or more aligned block,
// detached when it is freed. This module supplies the
// four kernel calls it is built from: SYS_BURROW_RESERVE (124) at RW,
// SYS_BURROW_COMMIT (148), SYS_BURROW_DECOMMIT (84) and SYS_BURROW_DETACH (38,
// the range form). Nothing is reserved before the first allocation, and a
// reservation costs address space only: its pages are charged as the heap commits
// them, before it hands them out.
//
// WHY libthyla-rs DOES NOT DECLARE `#[global_allocator]` ITSELF:
// Rust requires exactly one `#[global_allocator]` per binary's dependency
// tree, and corvus declares its own static-BSS-backed allocator
// (usr/corvus/src/main.rs); a declaration here would break corvus's link.
//
// THREAD SAFETY: dlmalloc runs under a spinlock (spinning_top, the lock this
// heap has always taken), so peer threads' allocations serialize. A direct
// block's reserve, commit and detach run outside it.
//
// FAULT POLICY: an allocation the kernel refuses returns null. The default
// no_std alloc_error_handler panics on it, and libthyla-rs's #[panic_handler]
// exits 1; the fallible forms (`Vec::try_reserve` and the like) see the
// refusal instead. No store to a block that the heap gave out is refused. Memory
// that is not the heap's is still charged at its first touch, and there a refusal
// ends the program (exit status 1, docs/ERRORS.md): a stack that grows, a page of
// the program's own data (ARCH 6.5). A program that has to live lays a ballast.

use core::alloc::{GlobalAlloc, Layout};
use core::sync::atomic::{AtomicUsize, Ordering};

use alloc_crate::vec::Vec;
use thyla_heap::{Backend, Heap};

use crate::{
    t_burrow_commit, t_burrow_decommit, t_burrow_detach, t_burrow_reserve, T_BURROW_PROT_READ, T_BURROW_PROT_WRITE,
};

#[derive(Clone, Copy)]
struct Svc;

impl Backend for Svc {
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
        let rw = T_BURROW_PROT_READ | T_BURROW_PROT_WRITE;
        let va = unsafe { t_burrow_reserve(len as u64, rw, align_log2 as u64) };
        if va > 0 {
            Some(va as usize)
        } else {
            None
        }
    }

    fn commit(&self, va: usize, len: usize) -> bool {
        unsafe { t_burrow_commit(va as u64, len as u64) == 0 }
    }

    fn decommit(&self, va: usize, len: usize) -> bool {
        unsafe { t_burrow_decommit(va as u64, len as u64) == 0 }
    }

    fn detach(&self, va: usize, len: usize) -> bool {
        unsafe { t_burrow_detach(va as u64, len as u64) == 0 }
    }
}

static HEAP: Heap<Svc> = Heap::new(Svc);

/// The Thylacine global allocator. Zero-sized; the heap is this module's.
pub struct ThylaAlloc;

unsafe impl GlobalAlloc for ThylaAlloc {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        told(HEAP.alloc(layout), layout.size())
    }

    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        told(HEAP.alloc_zeroed(layout), layout.size())
    }

    unsafe fn dealloc(&self, ptr: *mut u8, layout: Layout) {
        HEAP.dealloc(ptr, layout)
    }

    unsafe fn realloc(&self, ptr: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        told(HEAP.realloc(ptr, layout, new_size), new_size)
    }
}

static REFUSED: AtomicUsize = AtomicUsize::new(0);

fn told(p: *mut u8, size: usize) -> *mut u8 {
    if p.is_null() {
        REFUSED.store(size, Ordering::Relaxed);
    }
    p
}

/// The bytes last asked for that this program was refused, 0 if it never was. The
/// line a panic says has it: a program without memory for a list and one without
/// memory for a picture end at the same line of `alloc`.
pub fn refused() -> usize {
    REFUSED.load(Ordering::Relaxed)
}

/// Bytes the heap holds from the system: dlmalloc's segments, the direct blocks
/// and the ballast. The kernel charges this much in data pages, and beside them
/// the page tables and pagemap nodes that map them, about one page in 256.
pub fn footprint() -> usize {
    HEAP.footprint()
}

/// Give back what the heap can now, rather than at the next trim a free
/// triggers (once dlmalloc's top chunk passes 2 MiB).
pub fn trim() -> bool {
    HEAP.trim()
}

/// Hold memory back for when the system refuses this program any: enough for a block
/// of `bytes`. The heap has it already, so no other program can take it, and
/// lives on it from the first refusal on. [`ballast_used`] is then true: the
/// program gives up what it can, at a place where nothing is borrowed, and asks
/// for it again. An allocation too large for it is refused, and takes nothing of
/// it. Called again, it brings the ballast to that size; false when there is no
/// room for that, and it is as it was.
pub fn lay_ballast(bytes: usize) -> bool {
    HEAP.lay_ballast(bytes)
}

/// An empty list with room for `n`, for what the program can do without: None when there is no
/// memory for it, and the ballast stays for what the program cannot.
///
/// # Safety
/// The program's `#[global_allocator]` is [`ThylaAlloc`]: the list gives its block back to it.
pub unsafe fn spare_vec<T>(n: usize) -> Option<Vec<T>> {
    // SAFETY: the caller's word, and the heap's own block.
    unsafe { vec_of(n, |l| HEAP.alloc_spare(l)) }
}

/// An empty list with room for `n`, of what the heap has free already: None when it has no such
/// block, and nobody is asked for more.
///
/// # Safety
/// As for [`spare_vec`].
pub unsafe fn at_hand_vec<T>(n: usize) -> Option<Vec<T>> {
    // SAFETY: the caller's word, and the heap's own block.
    unsafe { vec_of(n, |l| HEAP.alloc_at_hand(l)) }
}

/// # Safety
/// `block` gives one of the global allocator's, or null.
unsafe fn vec_of<T>(n: usize, block: impl FnOnce(Layout) -> *mut u8) -> Option<Vec<T>> {
    let layout = Layout::array::<T>(n).ok()?;
    if layout.size() == 0 {
        return Some(Vec::new());
    }
    let p = block(layout);
    // SAFETY: a block of the global allocator's, of a list's layout with room for `n`.
    (!p.is_null()).then(|| unsafe { Vec::from_raw_parts(p.cast(), 0, n) })
}

/// The bytes of the ballast that are there.
pub fn ballast() -> usize {
    HEAP.ballast()
}

/// The bytes that what is there of the ballast lacks to be enough for a block of `bytes`.
pub fn ballast_lacks(bytes: usize) -> usize {
    HEAP.ballast_lacks(bytes)
}

/// The ballast gets what it lacks to be enough for a block of `bytes`, or nothing.
pub fn fill_ballast(bytes: usize) -> bool {
    HEAP.fill_ballast(bytes)
}

/// So many bytes more for the ballast than are there, or none of them.
pub fn more_ballast(bytes: usize) -> bool {
    HEAP.more_ballast(bytes)
}

/// The ballast is to be enough for a block of `bytes` from now on. What it has beyond that goes
/// back, and what it lacks nobody is asked for.
pub fn size_ballast(bytes: usize) -> bool {
    HEAP.size_ballast(bytes)
}

/// Whether the ballast is not whole: the heap was refused memory, or there was no
/// room to lay it.
pub fn ballast_used() -> bool {
    HEAP.ballast_used()
}

/// Bytes of the footprint that no block has and [`trim`] cannot give back, for a block that lives
/// lies behind them. For a measurement: it looks at every block.
pub fn unused() -> usize {
    HEAP.unused()
}

/// How many reservations dlmalloc's segments occupy.
pub fn reservations() -> usize {
    HEAP.reservations()
}
