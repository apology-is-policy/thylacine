// Host tests: the real dlmalloc over the real Reservations, with a backend that
// models the kernel's four calls on host memory.
//
// Run: cd usr && cargo test -p thyla-heap --target aarch64-apple-darwin
//
// The backend poisons every page it takes back -- decommitted or detached -- so a
// trim that reached a live block fails that block's pattern check, and a write
// after a detach shows up in the dead range at the end. It refuses a decommit or a
// detach outside a single live mapping, which the heap never needs; a refusal
// there is a bookkeeping bug surfacing, not a kernel rule being modelled.
//
// It counts the pages that are committed and refuses past a limit, whole. A page that is
// not committed holds nothing but what the backend put there: a store to one, which would
// end a program at a limit, is found at the end of a test.

extern crate std;

use core::sync::atomic::{AtomicUsize, Ordering};
use std::boxed::Box;
use std::sync::Mutex;
use std::vec::Vec;

use super::*;

const POISON: u8 = 0xDB;
const KIB: usize = 1024;
const MIB: usize = 1024 * KIB;

struct Map {
    base: usize,
    len: usize,
    live: bool,
}

struct Mock {
    // Every reservation is placed first-fit in one arena, as the kernel's
    // `vma_find_gap` places them in the burrow window, so a reservation lands
    // against its neighbour whenever the gap allows -- the adjacency dlmalloc
    // would merge across if a carve could fill its reservation.
    arena: usize,
    maps: Mutex<Vec<Map>>,
    decommitted: AtomicUsize,
    // The largest of them.
    at_once: AtomicUsize,
    reserves: AtomicUsize,
    // By page of the arena, and how many; under one lock.
    committed: Mutex<(Vec<bool>, usize)>,
    limit: AtomicUsize,
    commits: AtomicUsize,
}

const ARENA: usize = 1 << 30;

impl Mock {
    fn new() -> &'static Mock {
        // Over-asked and rounded, not aligned in the layout: at the allocator's own alignment
        // calloc maps it and a test pays only for what it touches, while past that alignment
        // std zeroes all of it, and each test leaks one. The placements assume a MiB boundary.
        let layout = std::alloc::Layout::from_size_align(ARENA + MIB, 16).unwrap();
        let raw = unsafe { std::alloc::alloc_zeroed(layout) } as usize;
        assert!(raw != 0);
        let arena = (raw + MIB - 1) & !(MIB - 1);
        Box::leak(Box::new(Mock {
            arena,
            maps: Mutex::new(Vec::new()),
            decommitted: AtomicUsize::new(0),
            at_once: AtomicUsize::new(0),
            reserves: AtomicUsize::new(0),
            committed: Mutex::new((std::vec![false; ARENA / PAGE], 0)),
            limit: AtomicUsize::new(usize::MAX),
            commits: AtomicUsize::new(0),
        }))
    }

    fn pages(&self, va: usize, len: usize) -> core::ops::Range<usize> {
        (va - self.arena) / PAGE..(va + len - self.arena) / PAGE
    }

    // The bytes that are committed.
    fn cost(&self) -> usize {
        self.committed.lock().unwrap().1 * PAGE
    }

    // Room for `bytes` more than what is committed now.
    fn leave(&self, bytes: usize) {
        self.limit.store((self.cost() + bytes) / PAGE, Ordering::SeqCst);
    }

    fn uncommit(&self, va: usize, len: usize) {
        let mut c = self.committed.lock().unwrap();
        for i in self.pages(va, len) {
            c.1 -= c.0[i] as usize;
            c.0[i] = false;
        }
    }

    // No page of a live mapping holds anything unless it was committed.
    fn assert_uncommitted_untouched(&self) {
        let c = self.committed.lock().unwrap();
        for m in self.maps.lock().unwrap().iter().filter(|m| m.live) {
            for i in self.pages(m.base, m.len).filter(|&i| !c.0[i]) {
                let at = self.arena + i * PAGE;
                let page = unsafe { core::slice::from_raw_parts(at as *const u8, PAGE) };
                let whole = page.iter().all(|&b| b == page[0]);
                assert!(whole && (page[0] == 0 || page[0] == POISON), "a store to {:#x}, not committed", at);
            }
        }
    }

    fn live_maps(&self) -> usize {
        self.maps.lock().unwrap().iter().filter(|m| m.live).count()
    }

    // Nothing may write a range after it was detached (until it is reserved
    // again, which zeroes it).
    fn assert_dead_untouched(&self) {
        for m in self.maps.lock().unwrap().iter().filter(|m| !m.live) {
            let bytes = unsafe { core::slice::from_raw_parts(m.base as *const u8, m.len) };
            assert!(bytes.iter().all(|&b| b == POISON), "a write after detach at {:#x}", m.base);
        }
    }
}

impl Backend for Mock {
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
        if len == 0 || !len.is_multiple_of(PAGE) {
            return None;
        }
        let align = if align_log2 == 0 { PAGE } else { 1usize.checked_shl(align_log2)? };
        let round = |v: usize| (v + align - 1) & !(align - 1);
        let mut maps = self.maps.lock().unwrap();
        let mut live: Vec<(usize, usize)> =
            maps.iter().filter(|m| m.live).map(|m| (m.base, m.base + m.len)).collect();
        live.sort();
        let mut cand = round(self.arena);
        for (b, e) in live {
            if e <= cand {
                continue;
            }
            if b >= cand && b - cand >= len {
                break;
            }
            cand = round(e);
        }
        if cand + len > self.arena + ARENA {
            return None;
        }
        // A reused range reads as zero, and is no longer dead.
        let (lo, hi) = (cand, cand + len);
        let mut kept = Vec::new();
        for m in maps.drain(..) {
            let (b, e) = (m.base, m.base + m.len);
            if m.live || e <= lo || b >= hi {
                kept.push(m);
                continue;
            }
            let (ob, oe) = (b.max(lo), e.min(hi));
            unsafe { ptr::write_bytes(ob as *mut u8, 0, oe - ob) };
            if b < lo {
                kept.push(Map { base: b, len: lo - b, live: false });
            }
            if e > hi {
                kept.push(Map { base: hi, len: e - hi, live: false });
            }
        }
        *maps = kept;
        maps.push(Map { base: cand, len, live: true });
        self.reserves.fetch_add(1, Ordering::SeqCst);
        Some(cand)
    }

    fn commit(&self, va: usize, len: usize) -> bool {
        let maps = self.maps.lock().unwrap();
        assert!(len != 0 && va.is_multiple_of(PAGE) && len.is_multiple_of(PAGE));
        assert!(maps.iter().any(|m| m.live && va >= m.base && va + len <= m.base + m.len));
        self.commits.fetch_add(1, Ordering::SeqCst);
        let mut c = self.committed.lock().unwrap();
        let lacks = self.pages(va, len).filter(|&i| !c.0[i]).count();
        if c.1 + lacks > self.limit.load(Ordering::SeqCst) {
            return false;
        }
        c.1 += lacks;
        for i in self.pages(va, len) {
            if !core::mem::replace(&mut c.0[i], true) {
                unsafe { ptr::write_bytes((self.arena + i * PAGE) as *mut u8, 0, PAGE) };
            }
        }
        true
    }

    fn decommit(&self, va: usize, len: usize) -> bool {
        if len == 0 || !va.is_multiple_of(PAGE) || !len.is_multiple_of(PAGE) {
            return false;
        }
        let maps = self.maps.lock().unwrap();
        if !maps.iter().any(|m| m.live && va >= m.base && va + len <= m.base + m.len) {
            return false;
        }
        unsafe { ptr::write_bytes(va as *mut u8, POISON, len) };
        self.uncommit(va, len);
        self.decommitted.fetch_add(len, Ordering::SeqCst);
        self.at_once.fetch_max(len, Ordering::SeqCst);
        true
    }

    fn detach(&self, va: usize, len: usize) -> bool {
        if len == 0 || !va.is_multiple_of(PAGE) || !len.is_multiple_of(PAGE) {
            return false;
        }
        let mut maps = self.maps.lock().unwrap();
        let i = match maps.iter().position(|m| m.live && va >= m.base && va + len <= m.base + m.len) {
            Some(i) => i,
            None => return false,
        };
        unsafe { ptr::write_bytes(va as *mut u8, POISON, len) };
        self.uncommit(va, len);
        let (base, end) = (maps[i].base, maps[i].base + maps[i].len);
        maps[i] = Map { base: va, len, live: false };
        if va > base {
            maps.push(Map { base, len: va - base, live: true });
        }
        if va + len < end {
            maps.push(Map { base: va + len, len: end - (va + len), live: true });
        }
        true
    }
}

fn heap(first_len: usize) -> (&'static Mock, Heap<&'static Mock>) {
    let m = Mock::new();
    (m, Heap::with_reservation_len(m, first_len))
}

struct Rng(u64);

impl Rng {
    fn next(&mut self) -> usize {
        self.0 = self.0.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        (self.0 >> 33) as usize
    }
}

// A block's pattern: its first and last 64 bytes and every 1024th byte, so every
// page a block covers holds a checked byte.
fn marks(n: usize) -> impl Iterator<Item = usize> {
    (0..n.min(64)).chain((0..n).step_by(1024)).chain(n.saturating_sub(64)..n)
}

fn byte(k: usize, i: usize) -> u8 {
    (k as u8) ^ ((i >> 3) as u8).wrapping_mul(29) ^ 0x5A
}

unsafe fn fill(p: *mut u8, n: usize, k: usize) {
    for i in marks(n) {
        *p.add(i) = byte(k, i);
    }
}

unsafe fn check(p: *mut u8, n: usize, k: usize) {
    check_upto(p, n, n, k);
}

// A block filled at `filled` bytes and since resized to `upto`: its marks below
// `upto`.
unsafe fn check_upto(p: *mut u8, filled: usize, upto: usize, k: usize) {
    for i in marks(filled).filter(|&i| i < upto) {
        assert_eq!(*p.add(i), byte(k, i), "block {} corrupted at byte {}", k, i);
    }
}

// The head segment dlmalloc keeps after a trim: the top chunk under one 64 KiB
// granule plus its foot, on a granule boundary.
const TRIMMED: usize = 128 * KIB;

#[test]
fn small_blocks_rise_and_fall() {
    let (m, h) = heap(RESERVATION_LEN);
    let mut rng = Rng(1);
    let mut blocks = Vec::new();
    for k in 0..20_000 {
        let size = 16 + rng.next() % 2048;
        let l = Layout::from_size_align(size, 8).unwrap();
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null());
        unsafe { fill(p, size, k) };
        blocks.push((p, l, k));
    }
    let high = h.footprint();
    assert!(high > 16 * MIB, "footprint {} after ~20 MiB of blocks", high);
    for i in (1..blocks.len()).rev() {
        blocks.swap(i, rng.next() % (i + 1));
    }
    for (p, l, k) in blocks {
        unsafe {
            check(p, l.size(), k);
            h.dealloc(p, l);
        }
    }
    // No explicit trim: the free that left a top chunk past 2 MiB trimmed it.
    assert!(h.footprint() <= TRIMMED, "footprint {} after freeing everything", h.footprint());
    assert!(h.peak() >= high, "the peak {} fell with the footprint", h.peak());
    assert!(m.decommitted.load(Ordering::SeqCst) >= high - TRIMMED);
    assert_eq!(h.reservations(), 1);
    assert_eq!(m.live_maps(), 1);
    m.assert_dead_untouched();
}

#[test]
fn a_refused_length_is_asked_for_again_at_half_down_to_the_carve() {
    let (m, h) = heap(RESERVATION_LEN);
    // One direct block leaves 4 MiB of the arena.
    let wall = Layout::from_size_align(ARENA - 4 * MIB, PAGE).unwrap();
    let w = unsafe { h.alloc(wall) };
    assert!(!w.is_null());
    // 256 MiB is refused, and every half down to the 4 MiB left is asked for;
    // once that is carved, the halving ends at the carve's size in a refusal.
    let l = Layout::from_size_align(64 * KIB, 8).unwrap();
    let mut blocks = Vec::new();
    loop {
        let p = unsafe { h.alloc(l) };
        if p.is_null() {
            break;
        }
        blocks.push(p);
        assert!(blocks.len() <= 64, "more than the 4 MiB left was handed out");
    }
    assert!(blocks.len() >= 56, "{} blocks from the 4 MiB left", blocks.len());
    assert_eq!(h.reservations(), 1);
    assert_eq!(m.reserves.load(Ordering::SeqCst), 2);
    for p in blocks {
        unsafe { h.dealloc(p, l) };
    }
    unsafe { h.dealloc(w, wall) };
    h.trim();
    assert!(h.footprint() <= TRIMMED);
    m.assert_dead_untouched();
}

#[test]
fn trim_moves_the_bump_back_and_the_next_carve_reuses_it() {
    let (m, h) = heap(RESERVATION_LEN);
    let l = Layout::from_size_align(64 * KIB, 16).unwrap();
    let round = |h: &Heap<&'static Mock>| -> Vec<usize> {
        let ps: Vec<*mut u8> = (0..128).map(|_| unsafe { h.alloc(l) }).collect();
        let addrs = ps.iter().map(|&p| p as usize).collect();
        for p in ps {
            unsafe { h.dealloc(p, l) };
        }
        addrs
    };
    let first = round(&h);
    let after_first = m.decommitted.load(Ordering::SeqCst);
    assert!(after_first > 0, "freeing 8 MiB trimmed nothing");
    let second = round(&h);
    assert_eq!(first, second, "the second round was not carved where the first was");
    assert_eq!(m.reserves.load(Ordering::SeqCst), 1, "a trim-then-grow opened a reservation");
    assert_eq!(m.live_maps(), 1);
}

#[test]
fn reservations_switch_and_the_emptied_ones_are_detached() {
    // A 1 MiB first reservation, doubling: ~12 MiB of small blocks crosses four.
    let (m, h) = heap(MIB);
    let l = Layout::from_size_align(100 * KIB, 16).unwrap();
    let mut ps = Vec::new();
    for k in 0..120 {
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null());
        unsafe { fill(p, l.size(), k) };
        ps.push((p, k));
    }
    let crossed = h.reservations();
    assert!(crossed >= 4, "only {} reservations for 12 MiB from a 1 MiB start", crossed);
    for (p, k) in ps {
        unsafe {
            check(p, l.size(), k);
            h.dealloc(p, l);
        }
    }
    h.trim();
    assert_eq!(h.reservations(), 1, "an emptied reservation was kept");
    assert_eq!(m.live_maps(), 1, "a reservation was dropped from the table but left mapped");
    assert!(h.footprint() <= TRIMMED);
    m.assert_dead_untouched();
}

// What no block has is what is left of the segments beside the blocks: to the byte, wherever
// the free ones lie, but for the record and the fences that dlmalloc leaves in a segment when
// it opens the next. A block has what was asked for with its header, rounded, and 16 bytes
// more where those would have been too few for a chunk of their own. One that lives at the
// end holds the room below it, and no trim gives that back.
#[test]
fn what_no_block_has_is_counted() {
    let chunk = |size: usize| (size + 8 + 15 & !15).max(32);
    let takes = |p: *mut u8, l: Layout| {
        let size = unsafe { *(p as *const usize).sub(1) } & !7;
        assert!(size == chunk(l.size()) || size == chunk(l.size()) + 16, "{} bytes for {}", size, l.size());
        size
    };
    let (_, h) = heap(MIB);
    assert_eq!(h.unused(), 0, "a heap that nobody has used");
    let mut rng = Rng(7);
    let mut live: Vec<(*mut u8, Layout)> = Vec::new();
    let mut crossed = 0;
    for step in 0..6000 {
        if rng.next() % 5 < 3 || live.is_empty() {
            let l = Layout::from_size_align(1 + rng.next() % 9000, 8).unwrap();
            live.push((unsafe { h.alloc(l) }, l));
        } else {
            let (p, l) = live.swap_remove(rng.next() % live.len());
            unsafe { h.dealloc(p, l) };
        }
        if step % 50 == 0 {
            let has: usize = live.iter().map(|&(p, l)| takes(p, l)).sum();
            let records = 128 * (h.reservations() - 1);
            let unused = h.footprint() - has;
            assert!((unused - records..=unused).contains(&h.unused()), "{} of {} at step {}", h.unused(), unused, step);
            crossed = crossed.max(h.reservations());
        }
    }
    assert!(crossed >= 3, "only {} segments", crossed);

    let (_, h) = heap(RESERVATION_LEN);
    let l = Layout::from_size_align(100 * KIB, 8).unwrap();
    let below: Vec<*mut u8> = (0..8).map(|_| unsafe { h.alloc(l) }).collect();
    let small = Layout::from_size_align(24, 8).unwrap();
    let above = unsafe { h.alloc(small) };
    h.trim();
    let (held, unused) = (h.footprint(), h.unused());
    for p in below {
        unsafe { h.dealloc(p, l) };
    }
    h.trim();
    assert_eq!(h.footprint(), held, "a trim went past a block that lives");
    assert_eq!(h.unused(), unused + 8 * chunk(l.size()), "the room below it");
    unsafe { h.dealloc(above, small) };
    h.trim();
    assert!(h.footprint() <= TRIMMED && h.unused() == h.footprint());
}

// The defect the reservations exist to prevent: under a fresh-attach-per-call
// platform with decommit as free_part, every cycle below would leave one more
// mapping behind.
#[test]
fn cycles_leave_no_mapping_behind() {
    let (m, h) = heap(MIB);
    let l = Layout::from_size_align(200 * KIB, 16).unwrap();
    for _ in 0..50 {
        let ps: Vec<*mut u8> = (0..40).map(|_| unsafe { h.alloc(l) }).collect();
        assert!(ps.iter().all(|p| !p.is_null()));
        for p in ps {
            unsafe { h.dealloc(p, l) };
        }
        h.trim();
        assert_eq!(h.reservations(), 1);
        assert_eq!(m.live_maps(), 1, "a mapping outlived its cycle");
    }
    m.assert_dead_untouched();
}

#[test]
fn a_direct_block_is_its_own_mapping_and_goes_back_whole() {
    let (m, h) = heap(RESERVATION_LEN);
    let l = Layout::from_size_align(DIRECT_MIN, 8).unwrap();
    let p = unsafe { h.alloc(l) };
    assert!(!p.is_null());
    assert_eq!(h.footprint(), DIRECT_MIN);
    assert_eq!(h.reservations(), 0, "a direct block went through dlmalloc");
    unsafe { fill(p, l.size(), 7) };
    unsafe { check(p, l.size(), 7) };
    unsafe { h.dealloc(p, l) };
    assert_eq!(h.footprint(), 0);
    assert_eq!(m.live_maps(), 0);

    // Zeroed: a fresh reservation, read without a memset.
    let z = Layout::from_size_align(3 * MIB + 5, 8).unwrap();
    let p = unsafe { h.alloc_zeroed(z) };
    assert!(unsafe { core::slice::from_raw_parts(p, z.size()) }.iter().all(|&b| b == 0));
    unsafe { h.dealloc(p, z) };

    // Aligned to DIRECT_MIN or more: direct, at the alignment asked.
    let a = Layout::from_size_align(100, DIRECT_MIN).unwrap();
    let p = unsafe { h.alloc(a) };
    assert_eq!(p as usize % DIRECT_MIN, 0);
    assert_eq!(h.footprint(), PAGE);
    unsafe { h.dealloc(p, a) };
    assert_eq!(h.footprint(), 0);
    assert_eq!(m.live_maps(), 0);
    m.assert_dead_untouched();
}

#[test]
fn a_small_block_aligned_past_a_page_is_dlmallocs() {
    let (m, h) = heap(RESERVATION_LEN);
    let mut held = Vec::new();
    for (k, align) in [2 * PAGE, 64 * KIB, DIRECT_MIN / 2].into_iter().enumerate() {
        let l = Layout::from_size_align(100 + k, align).unwrap();
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null());
        assert_eq!(p as usize % align, 0, "aligned to {}", align);
        unsafe { fill(p, l.size(), k) };
        held.push((p, l, k));
    }
    assert_eq!(h.reservations(), 1, "an aligned small block was not dlmalloc's");
    assert_eq!(m.live_maps(), 1, "an aligned small block was mapped on its own");
    for (p, l, k) in held {
        unsafe {
            check(p, l.size(), k);
            h.dealloc(p, l);
        }
    }
    h.trim();
    assert!(h.footprint() <= TRIMMED);
    m.assert_dead_untouched();
}

#[test]
fn direct_realloc_keeps_shrinks_in_place_and_moves_to_grow() {
    let (m, h) = heap(RESERVATION_LEN);
    let l = Layout::from_size_align(300_000, 8).unwrap();
    let p = unsafe { h.alloc(l) };
    unsafe { fill(p, 300_000, 1) };

    // Same page count: the same block.
    let q = unsafe { h.realloc(p, l, 300_100) };
    assert_eq!(q, p);
    let l = Layout::from_size_align(300_100, 8).unwrap();

    // Grow: a new mapping, the bytes carried, the old one detached.
    h.reset_peak();
    let q = unsafe { h.realloc(p, l, 900_000) };
    assert!(!q.is_null() && q != p);
    unsafe { check(q, 300_000, 1) };
    assert_eq!(h.footprint(), page_round(900_000).unwrap());
    assert_eq!(
        h.peak(),
        page_round(300_100).unwrap() + page_round(900_000).unwrap(),
        "the moment the grow held both blocks was not counted"
    );
    assert_eq!(m.live_maps(), 1);
    let l = Layout::from_size_align(900_000, 8).unwrap();

    // Shrink: in place, the tail detached.
    let r = unsafe { h.realloc(q, l, 400_000) };
    assert_eq!(r, q);
    assert_eq!(h.footprint(), page_round(400_000).unwrap());
    unsafe { check(r, 300_000, 1) };
    unsafe { h.dealloc(r, Layout::from_size_align(400_000, 8).unwrap()) };
    assert_eq!(h.footprint(), 0);
    h.reset_peak();
    assert_eq!(h.peak(), 0);
    assert_eq!(m.live_maps(), 0);
    m.assert_dead_untouched();
}

// A backend that reads the footprint, as a peer thread would, at each direct
// block's reserve, commit and detach: the heap's lock must be free there, and the block
// counted.
#[derive(Clone, Copy)]
struct Watcher;

static WATCHED: Heap<Watcher> = Heap::new(Watcher);
static WATCHED_MOCK: std::sync::OnceLock<&'static Mock> = std::sync::OnceLock::new();
const LOCK_HELD: usize = usize::MAX;
static AT_RESERVE: AtomicUsize = AtomicUsize::new(0);
static AT_COMMIT: AtomicUsize = AtomicUsize::new(0);
static AT_DETACH: AtomicUsize = AtomicUsize::new(0);

fn watched_footprint() -> usize {
    match WATCHED.small.try_lock() {
        Some(d) => d.allocator().footprint(),
        None => LOCK_HELD,
    }
}

impl Backend for Watcher {
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
        AT_RESERVE.store(watched_footprint(), Ordering::SeqCst);
        WATCHED_MOCK.get().unwrap().reserve(len, align_log2)
    }
    fn commit(&self, va: usize, len: usize) -> bool {
        AT_COMMIT.store(watched_footprint(), Ordering::SeqCst);
        WATCHED_MOCK.get().unwrap().commit(va, len)
    }
    fn decommit(&self, va: usize, len: usize) -> bool {
        WATCHED_MOCK.get().unwrap().decommit(va, len)
    }
    fn detach(&self, va: usize, len: usize) -> bool {
        AT_DETACH.store(watched_footprint(), Ordering::SeqCst);
        WATCHED_MOCK.get().unwrap().detach(va, len)
    }
}

#[test]
fn a_direct_block_is_counted_for_as_long_as_it_is_held() {
    let m = *WATCHED_MOCK.get_or_init(Mock::new);
    let l = Layout::from_size_align(DIRECT_MIN, 8).unwrap();
    let p = unsafe { WATCHED.alloc(l) };
    assert!(!p.is_null());
    assert_eq!(AT_RESERVE.load(Ordering::SeqCst), DIRECT_MIN, "the block was reserved before it was counted");
    assert_eq!(AT_COMMIT.load(Ordering::SeqCst), DIRECT_MIN, "its pages were asked for before it was counted");
    unsafe { WATCHED.dealloc(p, l) };
    assert_eq!(AT_DETACH.load(Ordering::SeqCst), DIRECT_MIN, "the block was uncounted before it was detached");
    assert_eq!(WATCHED.footprint(), 0);

    // Refused: counted while it was asked for, and not after.
    // An alignment that is never dlmalloc's, which would be asked next.
    let huge = Layout::from_size_align(2 * ARENA, DIRECT_MIN).unwrap();
    assert!(unsafe { WATCHED.alloc(huge) }.is_null());
    assert_eq!(AT_RESERVE.load(Ordering::SeqCst), 2 * ARENA);
    assert_eq!(WATCHED.footprint(), 0, "a refused block stayed counted");
    assert_eq!(m.live_maps(), 0);
}

// A backend that asks for a second block while the first is being reserved,
// as a peer thread could, and grants neither.
#[derive(Clone, Copy)]
struct Nester;

static NESTED: Heap<Nester> = Heap::new(Nester);
static NESTED_ASKS: AtomicUsize = AtomicUsize::new(0);

// Half the address space, less an alignment's worth: a valid layout, twice
// more than a usize can count.
fn half_of_everything() -> Layout {
    Layout::from_size_align(isize::MAX as usize - 7, 8).unwrap()
}

impl Backend for Nester {
    fn reserve(&self, _len: usize, _align_log2: u32) -> Option<usize> {
        if NESTED_ASKS.fetch_add(1, Ordering::SeqCst) == 0 {
            assert!(unsafe { NESTED.alloc(half_of_everything()) }.is_null());
        }
        None
    }
    fn commit(&self, _va: usize, _len: usize) -> bool {
        false
    }
    fn decommit(&self, _va: usize, _len: usize) -> bool {
        false
    }
    fn detach(&self, _va: usize, _len: usize) -> bool {
        false
    }
}

#[test]
fn a_block_no_system_could_hold_is_refused_before_it_is_counted() {
    assert!(unsafe { NESTED.alloc(half_of_everything()) }.is_null());
    assert_eq!(NESTED.footprint(), 0);
    assert_eq!(NESTED.peak(), 0, "a block refused before it was asked for raised the peak");
}

#[test]
fn realloc_across_the_threshold_carries_the_bytes() {
    let (m, h) = heap(RESERVATION_LEN);
    let small = Layout::from_size_align(100 * KIB, 8).unwrap();
    let p = unsafe { h.alloc(small) };
    unsafe { fill(p, small.size(), 3) };
    let q = unsafe { h.realloc(p, small, 600 * KIB) };
    unsafe { check(q, small.size(), 3) };
    let big = Layout::from_size_align(600 * KIB, 8).unwrap();
    assert!(h.footprint() >= big.size());
    let r = unsafe { h.realloc(q, big, 10 * KIB) };
    unsafe { check_upto(r, small.size(), 10 * KIB, 3) };
    unsafe { h.dealloc(r, Layout::from_size_align(10 * KIB, 8).unwrap()) };
    h.trim();
    assert!(h.footprint() <= TRIMMED);
    assert_eq!(m.live_maps(), 1, "the direct block outlived its move back");
    m.assert_dead_untouched();
}

#[test]
fn churn_keeps_every_block_intact_and_gives_everything_back() {
    let (m, h) = heap(4 * MIB);
    let mut rng = Rng(0x7419);
    let mut live: Vec<(*mut u8, Layout, usize)> = Vec::new();
    for k in 0..30_000 {
        // At most 2000 blocks live, so the arena (1 GiB) holds the direct ones.
        let op = if live.len() >= 2000 { 6 + rng.next() % 4 } else { rng.next() % 10 };
        if op < 6 || live.is_empty() {
            let size = match rng.next() % 20 {
                0 => DIRECT_MIN + rng.next() % MIB,
                1..=4 => 2 * KIB + rng.next() % (120 * KIB),
                _ => 1 + rng.next() % 512,
            };
            let align = if rng.next().is_multiple_of(50) { 8 * KIB } else { 8 };
            let l = Layout::from_size_align(size, align).unwrap();
            let p = unsafe { h.alloc(l) };
            assert!(!p.is_null());
            assert_eq!(p as usize % align, 0);
            unsafe { fill(p, size, k) };
            live.push((p, l, k));
        } else if op < 9 {
            let i = rng.next() % live.len();
            let (p, l, key) = live.swap_remove(i);
            unsafe {
                check(p, l.size(), key);
                h.dealloc(p, l);
            }
        } else {
            let i = rng.next() % live.len();
            let (p, l, key) = live[i];
            let new = 1 + rng.next() % (DIRECT_MIN * 2);
            let q = unsafe { h.realloc(p, l, new) };
            assert!(!q.is_null());
            unsafe { check_upto(q, l.size(), new, key) };
            let nl = Layout::from_size_align(new, l.align()).unwrap();
            unsafe { fill(q, new, k) };
            live[i] = (q, nl, k);
        }
    }
    m.assert_uncommitted_untouched();
    for (p, l, key) in live.drain(..) {
        unsafe {
            check(p, l.size(), key);
            h.dealloc(p, l);
        }
    }
    h.trim();
    assert!(h.footprint() <= TRIMMED, "footprint {} after the churn drained", h.footprint());
    assert_eq!(h.reservations(), 1);
    assert_eq!(m.live_maps(), 1);
    assert_eq!(h.footprint(), m.cost(), "the footprint is not what is committed");
    m.assert_dead_untouched();
    m.assert_uncommitted_untouched();
}

// Blocks until one is refused.
unsafe fn until_refused(h: &Heap<&'static Mock>, l: Layout) -> Vec<*mut u8> {
    let mut held = Vec::new();
    loop {
        let p = h.alloc(l);
        if p.is_null() {
            return held;
        }
        fill(p, l.size(), held.len());
        held.push(p);
    }
}

#[test]
fn a_refused_carve_is_a_null_block_and_costs_nothing() {
    let (m, h) = heap(4 * MIB);
    let l = Layout::from_size_align(10 * KIB, 8).unwrap();
    m.limit.store(15, Ordering::SeqCst);
    assert!(unsafe { h.alloc(l) }.is_null(), "a granule is sixteen pages");
    let left = (h.reservations(), m.live_maps(), h.footprint(), m.cost());
    assert_eq!(left, (0, 0, 0, 0), "the reservation of a refused carve stayed");

    // Past the first reservation, so that both ways of carving meet the limit.
    for limit in [MIB, 6 * MIB] {
        m.limit.store(limit / PAGE, Ordering::SeqCst);
        let held = unsafe { until_refused(&h, l) };
        assert!(held.len() * l.size() > limit * 9 / 10, "{} blocks in {}", held.len(), limit);
        assert_eq!(h.footprint(), m.cost());
        assert_eq!(m.live_maps(), h.reservations());
        for (k, &p) in held.iter().enumerate() {
            unsafe { check(p, l.size(), k) };
        }
        unsafe { h.dealloc(held[7], l) };
        let again = unsafe { h.alloc(l) };
        assert!(!again.is_null(), "a block that was freed is there for the next");
        unsafe { h.dealloc(again, l) };
        for (k, &p) in held.iter().enumerate().filter(|&(k, _)| k != 7) {
            unsafe { check(p, l.size(), k) };
            unsafe { h.dealloc(p, l) };
        }
        h.trim();
        assert!(h.footprint() <= TRIMMED);
        assert_eq!(h.footprint(), m.cost());
    }
    m.assert_dead_untouched();
    m.assert_uncommitted_untouched();
}

#[test]
fn a_refused_direct_block_gives_its_reservation_back() {
    let (m, h) = heap(RESERVATION_LEN);
    let l = Layout::from_size_align(MIB, 8).unwrap();
    m.limit.store((2 * MIB - PAGE) / PAGE, Ordering::SeqCst);
    let p = unsafe { h.alloc(l) };
    assert!(!p.is_null());
    unsafe { fill(p, l.size(), 1) };
    let commits = m.commits.load(Ordering::SeqCst);
    assert!(unsafe { h.alloc(l) }.is_null(), "a page short of two");
    assert_eq!(m.commits.load(Ordering::SeqCst), commits + 2, "for itself, and for dlmalloc");
    assert!(unsafe { h.realloc(p, l, 2 * MIB) }.is_null());
    assert_eq!((m.live_maps(), h.footprint(), m.cost()), (1, MIB, MIB));
    unsafe { check(p, l.size(), 1) };
    m.leave(MIB);
    let q = unsafe { h.alloc(l) };
    assert!(!q.is_null(), "with the page it fits");
    unsafe { h.dealloc(q, l) };
    unsafe { h.dealloc(p, l) };
    assert_eq!((m.live_maps(), h.footprint(), m.cost()), (0, 0, 0));
}

#[test]
fn a_refused_large_block_comes_from_what_the_heap_holds() {
    let (m, h) = heap(RESERVATION_LEN);
    let small = Layout::from_size_align(60 * KIB, 8).unwrap();
    let held: Vec<*mut u8> = (0..30).map(|_| unsafe { h.alloc(small) }).collect();
    for &p in &held {
        unsafe {
            fill(p, small.size(), 1);
            h.dealloc(p, small);
        }
    }
    m.leave(0);
    let (cost, maps) = (m.cost(), m.live_maps());
    assert!(cost > MIB, "fixture: what is free at the end stays with the heap");
    let l = Layout::from_size_align(DIRECT_MIN, 8).unwrap();
    let p = unsafe { h.alloc_zeroed(l) };
    assert!(!p.is_null(), "refused with {cost} bytes free");
    assert!((0..l.size()).all(|i| unsafe { *p.add(i) } == 0), "not zero");
    unsafe { fill(p, l.size(), 2) };
    // It grows, stays when it shrinks, and goes back to dlmalloc.
    let q = unsafe { h.realloc(p, l, 3 * DIRECT_MIN) };
    assert!(!q.is_null());
    unsafe { check(q, l.size(), 2) };
    let grown = Layout::from_size_align(3 * DIRECT_MIN, 8).unwrap();
    assert_eq!(unsafe { h.realloc(q, grown, 2 * DIRECT_MIN) }, q);
    let less = Layout::from_size_align(2 * DIRECT_MIN, 8).unwrap();
    assert_eq!(unsafe { h.realloc(q, less, KIB) }, q, "a shrink cannot be refused");
    unsafe { check_upto(q, l.size(), KIB, 2) };
    assert_eq!((m.cost(), h.footprint(), m.live_maps()), (cost, cost, maps));
    unsafe { h.dealloc(q, Layout::from_size_align(KIB, 8).unwrap()) };
    // With room again it is one of its own.
    m.leave(MIB);
    let p = unsafe { h.alloc(l) };
    assert_eq!((m.cost(), m.live_maps()), (cost + l.size(), maps + 1));
    unsafe { h.dealloc(p, l) };
    h.trim();
    assert!(h.footprint() <= TRIMMED && h.footprint() == m.cost());
    m.assert_dead_untouched();
    m.assert_uncommitted_untouched();
}

const BALLAST: usize = 2 * MIB;
/// What a ballast for a block of that size takes.
const WHOLE: usize = BALLAST + BESIDE;

#[test]
fn the_heap_lives_on_the_ballast_and_nobody_else_gets_it() {
    for l in [Layout::from_size_align(10 * KIB, 8).unwrap(), Layout::from_size_align(300 * KIB, 8).unwrap()] {
        let (m, h) = heap(RESERVATION_LEN);
        assert!(h.ballast() == 0 && !h.ballast_used(), "one that nobody asked for does not lack");
        m.limit.store((MIB) / PAGE, Ordering::SeqCst);
        assert!(!h.lay_ballast(BALLAST), "there is no room for one");
        assert_eq!((h.ballast(), h.ballast_used(), h.footprint(), m.cost()), (0, true, 0, 0), "nothing of it stays");
        m.limit.store((WHOLE + MIB) / PAGE, Ordering::SeqCst);
        assert!(h.lay_ballast(BALLAST));
        let commits = m.commits.load(Ordering::SeqCst);
        assert!(h.lay_ballast(BALLAST) && m.commits.load(Ordering::SeqCst) == commits, "a second is the first");
        assert_eq!((h.ballast(), h.ballast_used(), h.footprint(), m.cost()), (WHOLE, false, WHOLE, WHOLE));

        let gone = m.decommitted.load(Ordering::SeqCst);
        let mut held = Vec::new();
        while !h.ballast_used() {
            let p = unsafe { h.alloc(l) };
            assert!(!p.is_null(), "refused with a ballast at hand");
            unsafe { fill(p, l.size(), held.len()) };
            held.push(p);
        }
        let used = held.len() * l.size();
        assert!(used > MIB * 7 / 10 && used < MIB + l.size() + GRANULE, "used after {} bytes", used);
        let left = h.ballast();
        assert!(left > 0 && left < WHOLE);
        assert_eq!((m.decommitted.load(Ordering::SeqCst), m.live_maps() - held.len() * usize::from(l.size() >= DIRECT_MIN)),
            (gone, usize::from(l.size() < DIRECT_MIN)), "a page went back to the system");

        // Somebody else takes all there is; the rest of it is the heap's all the same.
        m.limit.store(m.cost() / PAGE, Ordering::SeqCst);
        assert!(!h.lay_ballast(BALLAST) && h.ballast() == left, "no room for the rest");
        let more = unsafe { until_refused(&h, l) };
        assert!(more.len() * l.size() > left * 7 / 10, "{} bytes of {left}", more.len() * l.size());
        assert_eq!(h.footprint(), m.cost());
        for (k, &p) in held.iter().enumerate() {
            unsafe { check(p, l.size(), k) };
        }

        // What is freed fills it before the system gets any.
        for (k, &p) in more.iter().enumerate() {
            unsafe {
                check(p, l.size(), k);
                h.dealloc(p, l);
            }
        }
        for &p in &held {
            unsafe { h.dealloc(p, l) };
        }
        h.trim();
        assert!(h.ballast() >= WHOLE - GRANULE, "{} bytes of it are there", h.ballast());
        m.leave(GRANULE);
        assert!(h.lay_ballast(BALLAST) && !h.ballast_used(), "a step was all it lacked");
        assert_eq!(h.footprint(), m.cost());
        assert!(h.footprint() <= WHOLE + TRIMMED);
        m.assert_dead_untouched();
        m.assert_uncommitted_untouched();
    }
}

#[test]
fn a_block_as_large_as_the_ballast_was_asked_for_fits() {
    let (m, h) = heap(RESERVATION_LEN);
    m.limit.store(WHOLE / PAGE, Ordering::SeqCst);
    assert!(h.lay_ballast(BALLAST));
    let l = Layout::from_size_align(BALLAST, 8).unwrap();
    let p = unsafe { h.alloc_zeroed(l) };
    assert!(!p.is_null() && h.ballast() <= GRANULE);
    unsafe { fill(p, l.size(), 5) };
    unsafe { h.dealloc(p, l) };
    // Its memory is not zero any more, and who asks for zeros gets them.
    let p = unsafe { h.alloc_zeroed(l) };
    assert!(!p.is_null() && (0..l.size()).all(|i| unsafe { *p.add(i) } == 0));
}

#[test]
fn what_can_be_done_without_takes_none_of_the_ballast() {
    for l in [Layout::from_size_align(10 * KIB, 8).unwrap(), Layout::from_size_align(300 * KIB, 8).unwrap()] {
        let (m, h) = heap(RESERVATION_LEN);
        m.limit.store((WHOLE + MIB) / PAGE, Ordering::SeqCst);
        assert!(h.lay_ballast(BALLAST));
        let mut held = Vec::new();
        loop {
            let p = h.alloc_spare(l);
            if p.is_null() {
                break;
            }
            unsafe { fill(p, l.size(), held.len()) };
            held.push(p);
        }
        assert!(held.len() * l.size() > MIB * 7 / 10, "all but the ballast is there for it");
        assert_eq!((h.ballast(), h.footprint()), (WHOLE, m.cost()), "{} bytes each", l.size());
        // The same, for what the program cannot do without.
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null() && h.ballast_used(), "the ballast is for this one");
        unsafe { h.dealloc(p, l) };
        for (k, &p) in held.iter().enumerate() {
            unsafe {
                check(p, l.size(), k);
                h.dealloc(p, l);
            }
        }
        m.assert_dead_untouched();
        m.assert_uncommitted_untouched();
    }
}

#[test]
fn what_the_heap_has_free_is_had_and_nobody_is_asked_for_it() {
    for size in [10 * KIB, 300 * KIB, MIB] {
        let (m, h) = heap(RESERVATION_LEN);
        let l = Layout::from_size_align(size, 8).unwrap();
        assert!(h.lay_ballast(BALLAST));
        assert!(h.alloc_at_hand(l).is_null(), "{size} bytes of a heap that has none free");
        assert_eq!((h.ballast(), h.footprint(), m.cost()), (WHOLE, WHOLE, WHOLE));
        // At the limit a block of any size is dlmalloc's, and one behind it keeps its place in the heap.
        m.leave(0);
        let small = Layout::from_size_align(KIB, 8).unwrap();
        let (first, behind) = unsafe { (h.alloc(l), h.alloc(small)) };
        assert!(!first.is_null() && !behind.is_null());
        unsafe { fill(behind, KIB, 99) };
        unsafe { h.dealloc(first, l) };
        assert!(size < DIRECT_MIN || h.alloc_spare(l).is_null(), "control: the system has none");
        let (had, commits) = ((h.ballast(), h.footprint()), m.commits.load(Ordering::SeqCst));
        m.leave(4 * MIB);
        let mut held = Vec::new();
        loop {
            let p = h.alloc_at_hand(l);
            if p.is_null() {
                break;
            }
            unsafe { fill(p, size, held.len()) };
            held.push(p);
        }
        assert!(!held.is_empty() && held.contains(&first), "{} blocks of {size} bytes", held.len());
        assert_eq!((h.ballast(), h.footprint()), had);
        assert_eq!(m.commits.load(Ordering::SeqCst), commits, "nobody was asked");
        unsafe { check(behind, KIB, 99) };
        // The next one that is needed has all there is.
        m.leave(0);
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null() && h.ballast() < had.0, "of the ballast");
        unsafe { h.dealloc(p, l) };
        for (k, &p) in held.iter().enumerate() {
            unsafe {
                check(p, size, k);
                h.dealloc(p, l);
            }
        }
        assert_eq!(h.footprint(), m.cost());
        assert!(h.alloc_at_hand(Layout::from_size_align(KIB, DIRECT_MIN).unwrap()).is_null());
        m.assert_dead_untouched();
        m.assert_uncommitted_untouched();
    }
}

/// `bytes` in blocks of several sizes, as a copy of a history is made of.
fn copied(h: &Heap<&'static Mock>, bytes: usize) -> Vec<(*mut u8, Layout)> {
    let (mut held, mut n) = (Vec::new(), 0);
    for size in [40, 3 * KIB, 90 * KIB, 300 * KIB].into_iter().cycle() {
        if n + size > bytes {
            break;
        }
        let l = Layout::from_size_align(size, 8).unwrap();
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null(), "{size} bytes after {n}");
        unsafe { fill(p, size, held.len()) };
        held.push((p, l));
        n += size;
    }
    held
}

#[test]
fn a_ballast_made_larger_for_a_copy_keeps_what_it_was_for() {
    let (frame, whole, copy) = (MIB, 2 * MIB, 3 * MIB);
    // Control: bytes that were asked for and given back are not there for the copy.
    let (m, h) = heap(RESERVATION_LEN);
    assert!(h.lay_ballast(whole));
    let l = Layout::from_size_align(copy, 8).unwrap();
    let p = h.alloc_spare(l);
    assert!(!p.is_null());
    unsafe { h.dealloc(p, l) };
    m.leave(0);
    copied(&h, copy / 2);
    assert!(h.ballast_lacks(frame) > 0, "{} left", h.ballast());

    let (m, h) = heap(RESERVATION_LEN);
    assert_eq!((h.ballast_lacks(1), h.ballast_lacks(0)), (PAGE + BESIDE, 0));
    assert!(h.lay_ballast(whole));
    assert_eq!((h.ballast_lacks(whole), h.ballast_lacks(whole + 1)), (0, PAGE));
    assert_eq!(h.ballast_lacks(usize::MAX), usize::MAX);
    // Asked for at once: a system that has too little says no before anybody has paid.
    let commits = m.commits.load(Ordering::SeqCst);
    assert!(h.fill_ballast(frame + copy) && h.ballast_lacks(frame + copy) == 0);
    assert_eq!((h.ballast(), m.commits.load(Ordering::SeqCst)), (frame + copy + BESIDE, commits + 1));
    assert!(h.fill_ballast(whole) && h.ballast() == frame + copy + BESIDE, "it has more than that");
    // Somebody else has the rest of the account, and the copy takes half of what was asked for.
    m.leave(0);
    let held = copied(&h, copy / 2);
    assert!(h.ballast_used() && h.ballast_lacks(frame + copy / 4) == 0, "{} left", h.ballast());
    // It goes back to its size, and what it had more to the account, in steps: a thread that
    // wants a block waits for one of them.
    m.at_once.store(0, Ordering::SeqCst);
    assert!(h.size_ballast(whole) && h.ballast() == whole + BESIDE && !h.ballast_used());
    assert_eq!(m.at_once.load(Ordering::SeqCst), LAY_STEP);
    assert_eq!(h.footprint(), m.cost());
    // Refused, it is as it was, its size too.
    m.leave(MIB);
    for more in [2 * MIB, usize::MAX, usize::MAX - whole] {
        assert!(!h.more_ballast(more) && h.ballast() == whole + BESIDE && !h.ballast_used());
    }
    for size in [whole + 2 * MIB, usize::MAX] {
        assert!(!h.fill_ballast(size) && h.ballast() == whole + BESIDE && !h.ballast_used());
    }
    assert_eq!(h.footprint(), m.cost());
    // A size alone asks for nothing.
    assert!(h.size_ballast(2 * whole) && h.ballast() == whole + BESIDE && h.ballast_used());
    assert!(h.more_ballast(MIB) && h.ballast() == whole + BESIDE + MIB && h.ballast_used());
    assert!(!h.size_ballast(usize::MAX) && h.ballast() == whole + BESIDE + MIB);
    assert!(h.lay_ballast(0) && h.ballast() == 0 && !h.ballast_used() && h.more_ballast(0));
    for (k, &(p, l)) in held.iter().enumerate() {
        unsafe {
            check(p, l.size(), k);
            h.dealloc(p, l);
        }
    }
    assert_eq!(h.footprint(), m.cost());
    m.assert_dead_untouched();
    m.assert_uncommitted_untouched();
}

#[test]
fn a_block_too_large_for_the_ballast_takes_none_of_it() {
    // A block from a carve, and one of its own.
    for (ballast, size) in [(16 * KIB, 200 * KIB), (2 * MIB, 3 * MIB)] {
        let (m, h) = heap(RESERVATION_LEN);
        let (l, whole) = (Layout::from_size_align(size, 8).unwrap(), ballast + BESIDE);
        m.limit.store(whole / PAGE, Ordering::SeqCst);
        assert!(h.lay_ballast(ballast));
        assert!(unsafe { h.alloc(l) }.is_null(), "{size} bytes in {ballast}");
        assert_eq!((h.ballast(), h.footprint(), m.cost(), m.live_maps()), (whole, whole, whole, 1));
        m.leave(GRANULE);
        let p = unsafe { h.alloc(Layout::from_size_align(KIB, 8).unwrap()) };
        assert!(!p.is_null() && h.ballast() == whole, "control: what there is room for leaves it alone");
        m.assert_dead_untouched();
        m.assert_uncommitted_untouched();
    }
}

#[test]
fn a_large_block_has_what_the_system_has_and_the_ballast_together() {
    let (m, h) = heap(16 * MIB);
    assert!(h.lay_ballast(2 * MIB));
    m.leave(MIB);
    let had = h.ballast();
    let l = |size| Layout::from_size_align(size, 8).unwrap();
    assert!(unsafe { h.alloc(l(4 * MIB)) }.is_null() && h.alloc_spare(l(5 * MIB / 2)).is_null());
    assert_eq!((h.ballast(), h.footprint()), (had, m.cost()), "a refusal takes nothing of it");
    let p = unsafe { h.alloc(l(5 * MIB / 2)) };
    assert!(!p.is_null() && h.ballast_used());
    unsafe { p.write_bytes(7, 5 * MIB / 2) };
    assert_eq!(h.footprint(), m.cost());
    m.assert_uncommitted_untouched();
}

#[test]
fn a_ballast_takes_another_size_and_moves_with_the_heap() {
    let (m, h) = heap(4 * MIB);
    let l = Layout::from_size_align(60 * KIB, 8).unwrap();
    for size in [MIB, 2 * MIB, MIB / 2, MIB] {
        assert!(h.lay_ballast(size));
        assert_eq!((h.ballast(), h.footprint(), m.cost()), (size + BESIDE, size + BESIDE, size + BESIDE));
    }
    let mut held = Vec::new();
    let mut take = |l: Layout| {
        let p = unsafe { h.alloc(l) };
        assert!(!p.is_null() && h.footprint() == m.cost());
        held.push((p, l));
    };
    for reservations in [2, 3] {
        while h.reservations() < reservations {
            take(l);
            assert!(!h.ballast_used());
        }
    }
    // Past the end of the reservation there is room for a block, but not for the ballast too.
    let fill = |take: &mut dyn FnMut(Layout)| {
        let asked = m.reserves.load(Ordering::SeqCst);
        while m.reserves.load(Ordering::SeqCst) == asked {
            m.leave(GRANULE);
            take(l);
        }
    };
    fill(&mut take);
    let had = MIB + BESIDE - GRANULE;
    assert_eq!((h.reservations(), h.ballast()), (3, had), "the block comes from it, and the rest of it stays");
    let larger = Layout::from_size_align(120 * KIB, 8).unwrap();
    m.leave(2 * GRANULE);
    assert!(h.alloc_spare(larger).is_null(), "there is no room for both");
    assert!(!h.lay_ballast(2 * MIB), "nor for a larger one");
    assert_eq!((h.reservations(), h.ballast(), h.footprint()), (3, had, m.cost()));
    m.limit.store(usize::MAX, Ordering::SeqCst);
    assert!(h.lay_ballast(MIB) && !h.ballast_used());
    assert_eq!((h.reservations(), h.ballast(), h.footprint()), (4, MIB + BESIDE, m.cost()), "it has moved");
    // One that is too small for the block goes, when there is room for the block alone.
    fill(&mut take);
    while h.ballast() > GRANULE {
        m.leave(0);
        take(l);
    }
    assert_eq!((h.reservations(), h.ballast()), (4, GRANULE));
    m.leave(2 * GRANULE);
    assert!(h.alloc_spare(larger).is_null(), "but not for a block that can be done without");
    assert_eq!((h.reservations(), h.ballast(), h.footprint()), (4, GRANULE, m.cost()));
    take(larger);
    assert_eq!((h.reservations(), h.ballast(), h.ballast_used()), (5, 0, true));
    for (p, l) in held {
        unsafe { h.dealloc(p, l) };
    }
    h.trim();
    assert_eq!(h.footprint(), m.cost());
    m.assert_dead_untouched();
    m.assert_uncommitted_untouched();
}

#[test]
fn churn_at_a_limit_that_moves_keeps_the_count_and_every_block() {
    let (m, h) = heap(4 * MIB);
    let mut rng = Rng(0x5eed);
    let mut live: Vec<(*mut u8, Layout, usize)> = Vec::new();
    let (mut refused, mut used, mut whole) = (0, 0, 0);
    for k in 0..15_000 {
        if rng.next().is_multiple_of(64) {
            m.leave(rng.next() % (4 * MIB));
        }
        let op = if live.len() >= 1000 { 6 + rng.next() % 4 } else { rng.next() % 11 };
        if op < 6 || live.is_empty() {
            let size = match rng.next() % 20 {
                0 => DIRECT_MIN + rng.next() % MIB,
                1..=4 => 2 * KIB + rng.next() % (120 * KIB),
                _ => 1 + rng.next() % 512,
            };
            let l = Layout::from_size_align(size, 8).unwrap();
            let had = h.ballast();
            let spare = rng.next().is_multiple_of(4);
            let p = if spare { h.alloc_spare(l) } else { unsafe { h.alloc(l) } };
            assert!(!spare || h.ballast() == had, "the ballast went for what can be done without");
            if p.is_null() {
                refused += 1;
            } else {
                unsafe { fill(p, size, k) };
                live.push((p, l, k));
            }
        } else if op < 9 {
            let (p, l, key) = live.swap_remove(rng.next() % live.len());
            unsafe {
                check(p, l.size(), key);
                h.dealloc(p, l);
            }
        } else if op == 9 {
            let i = rng.next() % live.len();
            let (p, l, key) = live[i];
            let new = 1 + rng.next() % (DIRECT_MIN * 3);
            let q = unsafe { h.realloc(p, l, new) };
            if q.is_null() {
                unsafe { check(p, l.size(), key) };
                refused += 1;
            } else {
                unsafe { check_upto(q, l.size(), new, key) };
                unsafe { fill(q, new, k) };
                live[i] = (q, Layout::from_size_align(new, 8).unwrap(), k);
            }
        } else if rng.next().is_multiple_of(8) {
            h.trim();
        } else {
            h.lay_ballast([MIB, 2 * MIB][rng.next() % 2]);
        }
        assert_eq!(h.footprint(), m.cost(), "after step {k}");
        used += usize::from(h.ballast_used());
        whole += usize::from(!h.ballast_used());
    }
    assert!(refused > 100 && used > 500 && whole > 500, "premise: {refused} refusals, {used} steps on the ballast, {whole} with a whole one");
    m.assert_uncommitted_untouched();
    m.assert_dead_untouched();
    for (p, l, key) in live.drain(..) {
        unsafe {
            check(p, l.size(), key);
            h.dealloc(p, l);
        }
    }
    h.trim();
    assert!(h.footprint() <= WHOLE + TRIMMED && h.footprint() == m.cost());
}

// A backend with a peer thread that allocates while a direct block of ours is refused.
#[derive(Clone, Copy)]
struct Pair;

static PAIRED: Heap<Pair> = Heap::new(Pair);
static PAIRED_MOCK: std::sync::OnceLock<&'static Mock> = std::sync::OnceLock::new();
static PAIRED_PEER: AtomicUsize = AtomicUsize::new(0);
const PAIRED_ARMED: usize = 1;

impl Backend for Pair {
    fn reserve(&self, len: usize, align_log2: u32) -> Option<usize> {
        PAIRED_MOCK.get().unwrap().reserve(len, align_log2)
    }
    fn commit(&self, va: usize, len: usize) -> bool {
        let done = PAIRED_MOCK.get().unwrap().commit(va, len);
        if !done && PAIRED_PEER.compare_exchange(PAIRED_ARMED, 0, Ordering::SeqCst, Ordering::SeqCst).is_ok() {
            let p = unsafe { PAIRED.alloc(Layout::from_size_align(DIRECT_MIN, 8).unwrap()) };
            PAIRED_PEER.store(p as usize, Ordering::SeqCst);
        }
        done
    }
    fn decommit(&self, va: usize, len: usize) -> bool {
        PAIRED_MOCK.get().unwrap().decommit(va, len)
    }
    fn detach(&self, va: usize, len: usize) -> bool {
        PAIRED_MOCK.get().unwrap().detach(va, len)
    }
}

#[test]
fn two_threads_lay_one_ballast_and_both_live_on_it() {
    let m = *PAIRED_MOCK.get_or_init(Mock::new);
    let l = Layout::from_size_align(DIRECT_MIN, 8).unwrap();
    std::thread::scope(|s| {
        for _ in 0..4 {
            s.spawn(|| assert!(PAIRED.lay_ballast(2 * MIB)));
        }
    });
    let whole = WHOLE;
    assert_eq!((PAIRED.ballast(), PAIRED.footprint(), m.cost()), (whole, whole, whole), "laid at once they are one");
    m.leave(0);
    PAIRED_PEER.store(PAIRED_ARMED, Ordering::SeqCst);
    let p = unsafe { PAIRED.alloc(l) };
    let q = PAIRED_PEER.load(Ordering::SeqCst);
    assert!(!p.is_null() && q > PAIRED_ARMED && p as usize != q, "both had theirs from it");
    assert!(PAIRED.ballast() > MIB);
    assert_eq!((PAIRED.footprint(), m.cost()), (whole, whole));
}
