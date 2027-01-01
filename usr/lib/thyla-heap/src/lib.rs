//! thyla-heap -- the native heap's policy (B-1c; ARCH 6.5 "Capacity";
//! `dec-2026-09-24-native-heap-large-blocks`).
//!
//! A block smaller than [`DIRECT_MIN`] and aligned to less than it comes from
//! dlmalloc (dlmalloc-rs, the copy the Rust standard library vendors) over
//! [`Reservations`]. Any other block is a lazy reservation of its own, detached
//! when it is freed. Both halves grow until the system refuses, and both give
//! memory back: dlmalloc's trim decommits the top segment's tail and releases a
//! reservation it has emptied, and a direct block takes its pages with it.
//!
//! What the heap hands out is committed first: a reservation costs address space
//! only, and its pages are charged at their first touch, where a refusal ends the
//! program. So a refusal is met here, as a null allocation (SHARED-MEMORY-ACCOUNTING
//! 21). [`Heap::lay_ballast`] is for a program that has to live past one. A large
//! block that the system refuses comes from dlmalloc, if that has the room: what it
//! holds free is the program's already.
//!
//! The kernel calls belong to a [`Backend`]. libthyla-rs supplies the
//! syscalls; a host test supplies its own, so what it measures is the guest's
//! policy.

#![no_std]

use core::alloc::{GlobalAlloc, Layout};
use core::cell::RefCell;
use core::cmp;
use core::ptr;

use dlmalloc::{Allocator, Dlmalloc};
use spinning_top::{const_spinlock, Spinlock};

/// The page the kernel maps at.
pub const PAGE: usize = 4096;

/// A block this size or larger is mapped on its own. This is C dlmalloc's
/// DEFAULT_MMAP_THRESHOLD, which the Rust port dropped: there every block lives
/// in a segment, and one freed below a live block keeps its pages.
pub const DIRECT_MIN: usize = 256 * 1024;

/// The first reservation's length. Each reservation opened while others are
/// live doubles it, up to [`RESERVATION_DOUBLINGS`] times, so a heap of any
/// size stays a handful of segments. A reservation costs address space only:
/// its pages are charged when they are committed, a carve at a time.
pub const RESERVATION_LEN: usize = 256 << 20;

/// 256 MiB doubled seventeen times is 32 TiB: seventeen reservations reach
/// half the 64 TiB burrow window, and an eighteenth of that size cannot fit.
const RESERVATION_DOUBLINGS: u32 = 17;

/// At most this many reservations are live. A length the kernel refuses is
/// asked for again at half, down to the carve's own size, so past the doubled
/// ones the table holds the smaller reservations a full or fragmented window
/// still grants; it fills only once the window is all but exhausted.
const RESERVATIONS_MAX: usize = 64;

/// dlmalloc asks for its segments in steps of this much, a block's own overhead
/// included.
const GRANULE: usize = 64 * 1024;

/// What a ballast has beyond the block it is for: dlmalloc asks for a block with up to
/// a step more, and what it keeps at its end after a trim is up to another.
const BESIDE: usize = 2 * GRANULE;

/// The bytes of a ballast that is enough for a block of `size`; none for none.
fn ballast_for(size: usize) -> Option<usize> {
    if size == 0 { Some(0) } else { page_round(size)?.checked_add(BESIDE) }
}

/// So much of a ballast goes back in one hold of the heap's lock.
const LAY_STEP: usize = 4 * GRANULE;

/// The kernel calls the heap is built from. A refusal (`None` or `false`)
/// changes nothing.
pub trait Backend {
    /// A lazy, read-write, demand-zero reservation of `len` bytes (a page
    /// multiple), its base aligned to `2^align_log2` (0 means a page).
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize>;
    /// Pay for every page of `[va, va + len)`, part of a reservation, and have it
    /// there: no write to it is refused from now on.
    fn commit(&self, va: usize, len: usize) -> bool;
    /// Return the pages of `[va, va + len)`. The range stays reserved and reads
    /// as zero when it is next touched.
    fn decommit(&self, va: usize, len: usize) -> bool;
    /// Unmap `[va, va + len)`: its pages and its address space.
    fn detach(&self, va: usize, len: usize) -> bool;
}

impl<T: Backend + ?Sized> Backend for &T {
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
        (**self).reserve(len, align_log2)
    }
    fn commit(&self, va: usize, len: usize) -> bool {
        (**self).commit(va, len)
    }
    fn decommit(&self, va: usize, len: usize) -> bool {
        (**self).decommit(va, len)
    }
    fn detach(&self, va: usize, len: usize) -> bool {
        (**self).detach(va, len)
    }
}

/// `size` rounded up to a page, or `None` if that overflows.
pub fn page_round(size: usize) -> Option<usize> {
    size.checked_add(PAGE - 1).map(|s| s & !(PAGE - 1))
}

/// Whether a block of this shape is mapped on its own rather than taken from
/// dlmalloc. A small block aligned past a page is dlmalloc's too (memalign pads
/// it inside a segment); a mapping of its own would spend a VMA on each one, and
/// the kernel's VMA cap would refuse memory that is free. Only an alignment of
/// `DIRECT_MIN` or more, which dlmalloc would pad by as much, is the kernel's to
/// place.
pub fn is_direct(size: usize, align: usize) -> bool {
    size >= DIRECT_MIN || align >= DIRECT_MIN
}

#[derive(Clone, Copy)]
struct Reservation {
    base: usize,
    len: usize,
    /// dlmalloc's segment in this reservation is `[base, bump)`.
    bump: usize,
}

const UNUSED: Reservation = Reservation { base: 0, len: 0, bump: 0 };

struct Table {
    /// `live[..n]`, oldest first; only the last one is carved from.
    live: [Reservation; RESERVATIONS_MAX],
    n: usize,
    /// The carved part of every reservation: dlmalloc's segments.
    carved: usize,
    /// Page-rounded bytes of the direct blocks, each counted from before it is
    /// reserved until after it is detached. They are the heap's, not
    /// dlmalloc's, and are counted here so one lock covers the footprint.
    direct: usize,
    /// The most `held` has been since the last reset.
    peak: usize,
    /// The ballast: so many bytes behind the latest reservation's bump are committed,
    /// and nobody was given them.
    ahead: usize,
    /// How many of them there are to be; `ahead` is never more.
    want: usize,
    /// Who may be asked for the block that dlmalloc is making room for.
    asks: Asks,
}

#[derive(Clone, Copy, PartialEq, Eq)]
enum Asks {
    /// The system, and the ballast when that refuses.
    Both,
    /// The system: whoever wants the block can do without.
    System,
    /// Nobody: dlmalloc has it free, or there is none.
    Nobody,
}

impl Table {
    fn held(&self) -> usize {
        self.carved + self.direct + self.ahead
    }

    fn grew(&mut self) {
        self.peak = cmp::max(self.peak, self.held());
    }

    /// Whether `len` bytes more can be: no system holds more than `isize::MAX`, and past
    /// it the counts could overflow.
    fn counts(&self, len: usize) -> bool {
        self.held().checked_add(len).is_some_and(|f| f <= isize::MAX as usize)
    }

    /// Whether the latest reservation has room for `size` bytes behind the ballast, and
    /// strictly more: see [`Reservations`].
    fn fits(&self, size: usize) -> bool {
        self.n > 0 && {
            let r = &self.live[self.n - 1];
            r.base + r.len - r.bump - self.ahead > size
        }
    }

    /// Where the ballast ends, or would begin. There is a reservation.
    fn end(&self) -> usize {
        self.live[self.n - 1].bump + self.ahead
    }

    /// dlmalloc gets the next `size` bytes, which are committed.
    fn take(&mut self, size: usize) -> usize {
        let r = &mut self.live[self.n - 1];
        let va = r.bump;
        r.bump += size;
        self.carved += size;
        self.grew();
        va
    }
}

/// dlmalloc's platform: the lazy reservations its segments are carved from.
///
/// dlmalloc takes [`Allocator::free_part`] to shrink a segment for good, so
/// the tail must not stay mapped behind its back. Mapped with a fresh attach
/// per `alloc` call and a decommit per trim, every decommitted tail would stay
/// a live VMA that dlmalloc had forgotten, and the segment's later release would
/// orphan it: one VMA per trim-and-release cycle, until the kernel's cap refused
/// memory that was free. So every segment is carved at a bump pointer inside a
/// reservation this type owns. A trim decommits the tail and moves the bump back
/// over it, and only a whole reservation is ever detached.
///
/// The ballast lies behind the latest bump, so a segment that is refused more grows
/// into it without a call to the system: nobody else can have had the memory in between.
/// What a trim gives up fills it again first.
///
/// Reservations never merge in dlmalloc's view. A carve never fills its
/// reservation, so each reservation's tail stays mapped and no new reservation
/// can land at a segment's end (dlmalloc would extend). A first carve always
/// ends inside its own reservation, so it can never meet a segment's base
/// (dlmalloc would prepend). One reservation is therefore one segment and one
/// VMA, and the segment dlmalloc trims is always the latest reservation's.
pub struct Reservations<B> {
    backend: B,
    first_len: usize,
    table: RefCell<Table>,
}

impl<B> Reservations<B> {
    const fn new(backend: B, first_len: usize) -> Self {
        Reservations {
            backend,
            first_len,
            table: RefCell::new(Table {
                live: [UNUSED; RESERVATIONS_MAX],
                n: 0,
                carved: 0,
                direct: 0,
                peak: 0,
                ahead: 0,
                want: 0,
                asks: Asks::Both,
            }),
        }
    }

    /// The bytes dlmalloc holds: the carved part of every reservation.
    pub fn carved(&self) -> usize {
        self.table.borrow().carved
    }

    /// How many reservations are live.
    pub fn count(&self) -> usize {
        self.table.borrow().n
    }

    fn footprint(&self) -> usize {
        self.table.borrow().held()
    }

    fn peak(&self) -> usize {
        self.table.borrow().peak
    }

    fn reset_peak(&self) {
        let mut t = self.table.borrow_mut();
        t.peak = t.held();
    }

    /// Count a direct block, unless no system could hold it.
    fn add_direct(&self, len: usize) -> bool {
        let mut t = self.table.borrow_mut();
        let counts = t.counts(len);
        if counts {
            t.direct += len;
            t.grew();
        }
        counts
    }

    fn sub_direct(&self, len: usize) {
        self.table.borrow_mut().direct -= len;
    }

    /// What of the segments no block has. dlmalloc says nothing about it, but each of its chunks begins with
    /// two words, of which the second is its size with two flags; the next chunk is behind it, and the last
    /// one ends where the segment does.
    fn unused(&self) -> usize {
        const WORD: usize = core::mem::size_of::<usize>();
        const IN_USE: usize = 1 << 1;
        const FLAGS: usize = 7;
        let t = self.table.borrow();
        let mut unused = 0;
        for r in &t.live[..t.n] {
            let mut chunk = r.base;
            while chunk + 2 * WORD <= r.bump {
                // SAFETY: a segment is committed whole, and dlmalloc's lock is held.
                let head = unsafe { *((chunk + WORD) as *const usize) };
                let size = head & !FLAGS;
                if size == 0 || size > r.bump - chunk {
                    break;
                }
                if head & IN_USE == 0 {
                    unused += size;
                }
                chunk += size;
            }
        }
        unused
    }

    /// Whether `va` is in a segment of dlmalloc's.
    fn holds(&self, va: usize) -> bool {
        let t = self.table.borrow();
        t.live[..t.n].iter().any(|r| r.base <= va && va < r.bump)
    }
}

impl<B: Backend> Reservations<B> {
    /// The next `size` bytes of the latest reservation, or the first of a new one. Those
    /// that the system refuses come from the ballast, unless their asker can do without; what
    /// the ballast lacks for them, from the system.
    fn carve(&self, size: usize) -> Option<usize> {
        if size == 0 || !size.is_multiple_of(PAGE) {
            return None;
        }
        let t = &mut *self.table.borrow_mut();
        if t.asks == Asks::Nobody || !t.counts(size) {
            return None;
        }
        let had = if t.fits(size) { self.backend.commit(t.end(), size) } else { self.open(t, size) };
        if !had {
            if t.asks != Asks::Both || t.ahead == 0 {
                return None;
            }
            if t.ahead < size {
                let lacks = size - t.ahead;
                if !t.fits(lacks) || !self.backend.commit(t.end(), lacks) {
                    return None;
                }
                t.ahead = size;
            }
            t.ahead -= size;
        }
        Some(t.take(size))
    }

    /// A new latest reservation, `size` bytes at its start committed and the ballast
    /// behind them. There is none without room for both: what is asked for then comes
    /// from the ballast where that is. One too small for a block that is needed goes back.
    fn open(&self, t: &mut Table, size: usize) -> bool {
        if t.n == RESERVATIONS_MAX {
            return false;
        }
        let Some(least) = size.checked_add(t.want).and_then(|l| l.checked_add(PAGE)) else {
            return false;
        };
        let doublings = cmp::min(t.n as u32, RESERVATION_DOUBLINGS);
        let mut len = match self.first_len.checked_mul(1usize << doublings) {
            Some(len) => cmp::max(len, least),
            None => return false,
        };
        let base = loop {
            if let Some(base) = self.backend.reserve(len, 0) {
                break base;
            }
            if len == least {
                return false;
            }
            len = cmp::max(len / 2 / PAGE * PAGE, least);
        };
        let has = |len| len == 0 || self.backend.commit(base, len);
        let mut ahead = t.ahead;
        if !has(size + ahead) {
            if t.asks != Asks::Both || ahead == 0 || ahead >= size || !has(size) {
                self.backend.detach(base, len);
                return false;
            }
            ahead = 0;
        }
        if t.ahead != 0 {
            self.backend.decommit(t.end() - t.ahead, t.ahead);
        }
        t.ahead = ahead;
        t.live[t.n] = Reservation { base, len, bump: base };
        t.n += 1;
        t.grew();
        true
    }

    /// The ballast has as many bytes after this as `all` says, given those it has, or nothing
    /// has changed. What it lacks is asked for in one call, under the lock: the system looks whether
    /// there is room for all of it before anybody pays. Asked for in pieces, those before the
    /// one that is refused would have been, for that moment, the page that a sibling or another
    /// program was about to touch.
    fn lay(&self, all: impl FnOnce(usize) -> Option<usize>) -> bool {
        let t = &mut *self.table.borrow_mut();
        let Some(all) = all(t.ahead) else {
            return false;
        };
        let lacks = all.saturating_sub(t.ahead);
        if lacks == 0 {
            return true;
        }
        let want = t.want;
        t.want = cmp::max(want, all);
        if !t.fits(lacks) && !self.open(t, 0) || !self.backend.commit(t.end(), lacks) {
            t.want = want;
            return false;
        }
        t.ahead = all;
        t.grew();
        true
    }

    /// The ballast is to have `want` bytes. Up to `LAY_STEP` of what it has beyond that goes
    /// back to the system, and what is still there is what it is to have for as long. Whether
    /// there is more to give back.
    fn cut(&self, want: usize) -> bool {
        let t = &mut *self.table.borrow_mut();
        let step = cmp::min(t.ahead.saturating_sub(want), LAY_STEP);
        let cut = step != 0 && self.backend.decommit(t.end() - step, step);
        if cut {
            t.ahead -= step;
        }
        t.want = cmp::max(want, t.ahead);
        cut && t.ahead > want
    }

    fn shrink(&self, ptr: *mut u8, old: usize, new: usize) -> bool {
        let t = &mut *self.table.borrow_mut();
        if t.n == 0 {
            return false;
        }
        let r = &mut t.live[t.n - 1];
        let base = ptr as usize;
        if base != r.base || r.bump - r.base != old || new > old || !(old - new).is_multiple_of(PAGE) {
            return false;
        }
        let kept = cmp::min(old - new, t.want - t.ahead);
        let gone = old - new - kept;
        if gone != 0 && !self.backend.decommit(r.bump + t.ahead - gone, gone) {
            return false;
        }
        r.bump = base + new;
        t.ahead += kept;
        t.carved -= old - new;
        true
    }

    fn release(&self, ptr: *mut u8, size: usize) -> bool {
        let mut t = self.table.borrow_mut();
        let base = ptr as usize;
        let n = t.n;
        let i = match t.live[..n].iter().position(|r| r.base == base) {
            Some(i) => i,
            None => return false,
        };
        let r = t.live[i];
        if r.bump - r.base != size {
            return false;
        }
        if !self.backend.detach(r.base, r.len) {
            return false;
        }
        if i == n - 1 {
            t.ahead = 0;
        }
        t.live.copy_within(i + 1..n, i);
        t.n -= 1;
        t.carved -= size;
        true
    }
}

unsafe impl<B: Backend + Send> Allocator for Reservations<B> {
    fn alloc(&self, size: usize) -> (*mut u8, usize, u32) {
        match self.carve(size) {
            Some(va) => (va as *mut u8, size, 0),
            None => (ptr::null_mut(), 0, 0),
        }
    }

    // dlmalloc 0.2.14 makes no mmapped chunk, the only kind it remaps.
    fn remap(&self, _ptr: *mut u8, _oldsize: usize, _newsize: usize, _can_move: bool) -> *mut u8 {
        ptr::null_mut()
    }

    fn free_part(&self, ptr: *mut u8, oldsize: usize, newsize: usize) -> bool {
        self.shrink(ptr, oldsize, newsize)
    }

    fn free(&self, ptr: *mut u8, size: usize) -> bool {
        self.release(ptr, size)
    }

    fn can_release_part(&self, _flags: u32) -> bool {
        true
    }

    // The ballast may lie where a segment was before a trim.
    fn allocates_zeros(&self) -> bool {
        false
    }

    fn page_size(&self) -> usize {
        PAGE
    }
}

/// The heap: small blocks from dlmalloc over [`Reservations`], the rest
/// mapped on their own. It implements `GlobalAlloc` for any backend.
pub struct Heap<B: Backend + Copy + Send + Sync> {
    /// Also the lock over the footprint, the direct blocks' part included.
    small: Spinlock<Dlmalloc<Reservations<B>>>,
    backend: B,
}

impl<B: Backend + Copy + Send + Sync> Heap<B> {
    pub const fn new(backend: B) -> Self {
        Self::with_reservation_len(backend, RESERVATION_LEN)
    }

    /// A heap whose first reservation is `first_len` bytes (a page multiple);
    /// a test uses a small one to cross reservations cheaply.
    pub const fn with_reservation_len(backend: B, first_len: usize) -> Self {
        Heap {
            small: const_spinlock(Dlmalloc::new_with_allocator(Reservations::new(backend, first_len))),
            backend,
        }
    }

    /// The bytes the heap holds from the system: dlmalloc's segments, the direct
    /// blocks and the ballast. All of them are committed, so this is what the heap
    /// costs, and a reader on any thread never sees less.
    pub fn footprint(&self) -> usize {
        self.small.lock().allocator().footprint()
    }

    /// The most the footprint has been since [`Heap::reset_peak`]: counted where
    /// it grows, so a realloc's moment holding both blocks counts, as does a
    /// direct block the system then refused.
    pub fn peak(&self) -> usize {
        self.small.lock().allocator().peak()
    }

    /// Start [`Heap::peak`] again from the footprint now.
    pub fn reset_peak(&self) {
        self.small.lock().allocator().reset_peak()
    }

    /// The bytes of dlmalloc's segments that no block has: free room between blocks that live, which a
    /// trim cannot give back and the next blocks get first, and what a trim leaves at the end. For a
    /// measurement: it looks at every block, under the lock.
    pub fn unused(&self) -> usize {
        self.small.lock().allocator().unused()
    }

    /// How many reservations dlmalloc's segments occupy.
    pub fn reservations(&self) -> usize {
        self.small.lock().allocator().count()
    }

    /// Return what dlmalloc can: the top segment's free tail and every
    /// reservation it has emptied. A free already does this once the top chunk
    /// passes dlmalloc's trim threshold (2 MiB); this is the explicit form.
    pub fn trim(&self) -> bool {
        unsafe { self.small.lock().trim(0) }
    }

    /// Hold memory back, committed, that nobody is given: enough for a block of `size`
    /// bytes. What the system refuses the heap from now on comes from there, and the
    /// program finds that out ([`Heap::ballast_used`]) at a place of its own choosing. A
    /// block that is too large for that and all the system has is refused, and takes nothing of it. What is
    /// trimmed fills it again; so does this call, when there is room. False when there is
    /// not: then nothing has changed but the size it is to have. With a `size` of 0 there is none.
    pub fn lay_ballast(&self, size: usize) -> bool {
        self.size_ballast(size) && self.fill_ballast(size)
    }

    /// The ballast is to be enough for a block of `size` bytes from now on. What it has
    /// beyond that goes back; what it lacks nobody is asked for. False for a size that no
    /// system has.
    pub fn size_ballast(&self, size: usize) -> bool {
        let Some(want) = ballast_for(size) else {
            return false;
        };
        while self.small.lock().allocator().cut(want) {}
        true
    }

    /// The ballast gets what it lacks to be enough for a block of `size` bytes, or nothing. If
    /// it is larger then than it was to be, that is its size, until [`Heap::size_ballast`].
    pub fn fill_ballast(&self, size: usize) -> bool {
        self.small.lock().allocator().lay(|_| ballast_for(size))
    }

    /// The same with `bytes` more than are there.
    pub fn more_ballast(&self, bytes: usize) -> bool {
        self.small.lock().allocator().lay(|there| page_round(bytes)?.checked_add(there))
    }

    /// The bytes of the ballast that are there.
    pub fn ballast(&self) -> usize {
        self.small.lock().allocator().table.borrow().ahead
    }

    /// The bytes that what is there of the ballast lacks to be enough for a block of `size`.
    pub fn ballast_lacks(&self, size: usize) -> usize {
        ballast_for(size).map_or(usize::MAX, |n| n.saturating_sub(self.ballast()))
    }

    /// Whether some of the ballast lacks: the heap was refused memory and lives on it, or
    /// there was no room to lay it.
    pub fn ballast_used(&self) -> bool {
        let small = self.small.lock();
        let t = small.allocator().table.borrow();
        t.ahead < t.want
    }

    /// As `GlobalAlloc::alloc`, for what the program can do without: null when the system
    /// has no memory for it, and the ballast stays for what the program cannot.
    pub fn alloc_spare(&self, layout: Layout) -> *mut u8 {
        if is_direct(layout.size(), layout.align()) {
            return self.direct_alloc(layout.size(), layout.align());
        }
        self.alloc_asking(layout, Asks::System)
    }

    /// As `GlobalAlloc::alloc`, of what the heap has free already, a block of any size: null when it
    /// has none, and nobody is asked for more. A hole between blocks that live is had that way, which
    /// no trim gives back.
    pub fn alloc_at_hand(&self, layout: Layout) -> *mut u8 {
        if layout.align() >= DIRECT_MIN {
            return ptr::null_mut();
        }
        self.alloc_asking(layout, Asks::Nobody)
    }

    fn alloc_asking(&self, layout: Layout, asks: Asks) -> *mut u8 {
        let mut small = self.small.lock();
        small.allocator().table.borrow_mut().asks = asks;
        // SAFETY: dlmalloc's own lock is held, and any size has an answer.
        let p = unsafe { small.malloc(layout.size(), layout.align()) };
        small.allocator().table.borrow_mut().asks = Asks::Both;
        p
    }

    /// A block that is mapped on its own, or from dlmalloc when the system refuses that.
    fn large_alloc(&self, size: usize, align: usize, zeroed: bool) -> *mut u8 {
        let p = self.direct_alloc(size, align);
        if !p.is_null() || align >= DIRECT_MIN {
            return p;
        }
        // SAFETY: any size has an answer.
        let p = unsafe { self.small.lock().malloc(size, align) };
        if zeroed && !p.is_null() {
            // SAFETY: the block just had. Of dlmalloc's memory nothing is known to be zero.
            unsafe { ptr::write_bytes(p, 0, size) };
        }
        p
    }

    unsafe fn large_free(&self, p: *mut u8, size: usize, align: usize) {
        let mut small = self.small.lock();
        if small.allocator().holds(p as usize) {
            small.free(p, size, align);
            return;
        }
        drop(small);
        self.direct_free(p, size)
    }

    fn direct_alloc(&self, size: usize, align: usize) -> *mut u8 {
        let len = match page_round(size) {
            Some(len) => len,
            None => return ptr::null_mut(),
        };
        let align_log2 = if align > PAGE { align.trailing_zeros() } else { 0 };
        // Counted before the reservation exists, as a free uncounts only after
        // the detach, so the footprint is never below what the heap holds.
        if !self.small.lock().allocator().add_direct(len) {
            return ptr::null_mut();
        }
        if let Some(va) = self.backend.reserve(len, align_log2) {
            if self.backend.commit(va, len) {
                return va as *mut u8;
            }
            self.backend.detach(va, len);
        }
        self.small.lock().allocator().sub_direct(len);
        ptr::null_mut()
    }

    fn direct_free(&self, p: *mut u8, size: usize) {
        // The block was allocated, so its size rounds.
        let len = page_round(size).unwrap_or(0);
        if self.backend.detach(p as usize, len) {
            self.small.lock().allocator().sub_direct(len);
        }
    }

    /// A direct block where it is, `new` bytes long, or null if it has to move for that.
    unsafe fn direct_resize(&self, p: *mut u8, old: usize, align: usize, new: usize) -> *mut u8 {
        let (Some(old_len), Some(new_len)) = (page_round(old), page_round(new)) else {
            return ptr::null_mut();
        };
        if !is_direct(new, align) || new_len > old_len {
            return ptr::null_mut();
        }
        if new_len < old_len {
            if !self.backend.detach(p as usize + new_len, old_len - new_len) {
                return ptr::null_mut();
            }
            self.small.lock().allocator().sub_direct(old_len - new_len);
        }
        p
    }
}

unsafe impl<B: Backend + Copy + Send + Sync> GlobalAlloc for Heap<B> {
    unsafe fn alloc(&self, layout: Layout) -> *mut u8 {
        if is_direct(layout.size(), layout.align()) {
            self.large_alloc(layout.size(), layout.align(), false)
        } else {
            self.small.lock().malloc(layout.size(), layout.align())
        }
    }

    // A direct block is a fresh reservation, and what a commit puts there is zero.
    unsafe fn alloc_zeroed(&self, layout: Layout) -> *mut u8 {
        if is_direct(layout.size(), layout.align()) {
            self.large_alloc(layout.size(), layout.align(), true)
        } else {
            self.small.lock().calloc(layout.size(), layout.align())
        }
    }

    unsafe fn dealloc(&self, p: *mut u8, layout: Layout) {
        if is_direct(layout.size(), layout.align()) {
            self.large_free(p, layout.size(), layout.align())
        } else {
            self.small.lock().free(p, layout.size(), layout.align())
        }
    }

    unsafe fn realloc(&self, p: *mut u8, layout: Layout, new_size: usize) -> *mut u8 {
        let (old, align) = (layout.size(), layout.align());
        let large = is_direct(new_size, align);
        let mut small = self.small.lock();
        let inside = !is_direct(old, align) || small.allocator().holds(p as usize);
        if inside && (new_size <= old || !large) {
            return small.realloc(p, old, align, new_size);
        }
        drop(small);
        let mut q = if inside { ptr::null_mut() } else { self.direct_resize(p, old, align, new_size) };
        if !q.is_null() {
            return q;
        }
        if large {
            q = self.direct_alloc(new_size, align);
        }
        if q.is_null() && align < DIRECT_MIN {
            let mut small = self.small.lock();
            if inside {
                return small.realloc(p, old, align, new_size);
            }
            q = small.malloc(new_size, align);
        }
        if !q.is_null() {
            ptr::copy_nonoverlapping(p, q, cmp::min(old, new_size));
            self.dealloc(p, layout);
        }
        q
    }
}

#[cfg(test)]
mod tests;
