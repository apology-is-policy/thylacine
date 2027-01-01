//! Who may have how much of the session's ballast (`ballast`), and room for the copy that a history is
//! read from. A copy is many blocks that cannot fail, and bytes that were only asked for are anybody's in
//! the account again before the first of them: the copy would then live on what the next frame needs. So
//! the ballast is made larger for as long as it takes, if what is there is not enough. Nobody else has
//! what is in it, and the heap finds it there when the kernel refuses it more.

use alloc::vec::Vec;
#[cfg(not(test))]
use core::sync::atomic::{AtomicUsize, Ordering};

/// What of the ballast is for what: `frame` for all that a frame takes, and `reader` more for the
/// copy of one who reads a history. Memory is short when somebody wants to know what a program said last.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Parts {
    pub frame: usize,
    pub reader: usize,
}

/// The heap that has the ballast, and the account that pays for it.
trait Heap {
    /// The bytes the ballast lacks to be enough for a block of `size`.
    fn lacks(&self, size: usize) -> usize;
    /// It has what it lacks for that, all in one ask, or nothing has changed.
    fn fill(&self, size: usize) -> bool;
    /// So many more for it than are there, in the same way.
    fn more(&self, bytes: usize) -> bool;
    /// It is to be enough for a block of `size`; what it has beyond that goes back.
    fn size(&self, size: usize);
    /// What the heap has free goes into the ballast, and to the account when that is whole.
    fn trim(&self);
    /// The bytes that the account has left, as far as it knows: another above it can have less.
    fn room(&self) -> u64;
}

impl Parts {
    pub fn whole(&self) -> usize {
        self.frame + self.reader
    }

    /// The ballast is enough for a block of `size`, after what the heap has free went into it if need be.
    /// The account is looked at first, for each no of the kernel's wakes whoever watches it.
    fn has(&self, heap: &impl Heap, size: usize) -> bool {
        let ask = || match heap.lacks(size) {
            0 => true,
            n => heap.room() >= n as u64 && heap.fill(size),
        };
        ask() || {
            // Not to the account first, where another program may have it next.
            heap.size(size.max(self.whole()));
            heap.trim();
            ask() || {
                heap.size(self.whole());
                false
            }
        }
    }

    /// What the ballast lacks, when there is room for that, and else what a frame's part lacks.
    /// Whether it is whole.
    fn lay(&self, heap: &impl Heap) -> bool {
        self.has(heap, self.whole()) || {
            self.has(heap, self.frame);
            false
        }
    }

    /// `n` bytes for a reader who begins, beyond a frame's part.
    fn for_reader(&self, heap: &impl Heap, n: usize) -> bool {
        self.frame
            .checked_add(n)
            .is_some_and(|all| self.has(heap, all))
    }

    /// `n` bytes for a row, beyond all that is there: it can land elsewhere, so nothing is given up for it.
    fn for_row(&self, heap: &impl Heap, n: usize) -> bool {
        heap.room() >= n as u64 && heap.more(n)
    }
}

/// This program's; no part of anything in one that lays no ballast.
#[cfg(not(test))]
static FRAME: AtomicUsize = AtomicUsize::new(0);
#[cfg(not(test))]
static READER: AtomicUsize = AtomicUsize::new(0);

#[cfg(not(test))]
fn parts() -> Parts {
    Parts {
        frame: FRAME.load(Ordering::Relaxed),
        reader: READER.load(Ordering::Relaxed),
    }
}

#[cfg(not(test))]
fn set_parts(parts: Parts) {
    FRAME.store(parts.frame, Ordering::Relaxed);
    READER.store(parts.reader, Ordering::Relaxed);
}

// Each test is on a thread of its own.
#[cfg(test)]
std::thread_local! {
    static PARTS: core::cell::Cell<Parts> = const { core::cell::Cell::new(Parts { frame: 0, reader: 0 }) };
}

#[cfg(test)]
fn parts() -> Parts {
    PARTS.with(|p| p.get())
}

#[cfg(test)]
fn set_parts(parts: Parts) {
    PARTS.with(|p| p.set(parts));
}

/// The ballast is to have these parts from now on. [`lay`] asks for them.
pub fn ballast_is(parts: Parts) {
    set_parts(parts);
    Own.size(parts.whole());
}

/// Ask for what the ballast lacks, as far as there is room for it. Whether it is whole.
pub fn lay() -> bool {
    parts().lay(&Own)
}

/// Whether nothing of the ballast lacks, as [`lay`] would say.
pub fn is_whole() -> bool {
    Own.lacks(parts().whole()) == 0
}

/// Held while a copy is made; one at a time.
#[must_use]
pub struct Room(());

/// For the copy of a reader who begins.
pub fn for_reader(n: usize) -> Option<Room> {
    parts().for_reader(&Own, n).then(Room::new)
}

/// For the lists of a block that a reader has too, when a row lands in it.
pub fn for_row(n: usize) -> Option<Room> {
    parts().for_row(&Own, n).then(Room::new)
}

/// An empty list with room for `n`, of what the heap has free already, or None: nobody is asked for it.
#[cfg(feature = "guest")]
pub fn at_hand<T>(n: usize) -> Option<Vec<T>> {
    // SAFETY: main.rs has ThylaAlloc for its global allocator.
    unsafe { libthyla_rs::alloc::at_hand_vec(n) }
}

/// A host's program does not know what its heap has free.
#[cfg(not(feature = "guest"))]
pub fn at_hand<T>(_n: usize) -> Option<Vec<T>> {
    #[cfg(test)]
    if crate::short::has_hole() {
        return Some(Vec::with_capacity(_n));
    }
    None
}

impl Room {
    fn new() -> Room {
        #[cfg(test)]
        crate::short::set_aside(true);
        Room(())
    }
}

impl Drop for Room {
    fn drop(&mut self) {
        #[cfg(test)]
        crate::short::set_aside(false);
        Own.size(parts().whole());
    }
}

struct Own;

#[cfg(feature = "guest")]
impl Heap for Own {
    fn lacks(&self, size: usize) -> usize {
        libthyla_rs::alloc::ballast_lacks(size)
    }
    fn fill(&self, size: usize) -> bool {
        libthyla_rs::alloc::fill_ballast(size)
    }
    fn more(&self, bytes: usize) -> bool {
        libthyla_rs::alloc::more_ballast(bytes)
    }
    fn size(&self, size: usize) {
        libthyla_rs::alloc::size_ballast(size);
    }
    fn trim(&self) {
        libthyla_rs::alloc::trim();
    }
    fn room(&self) -> u64 {
        libthyla_rs::memory::room()
    }
}

/// A host's program has no ballast: what it asks for, it has when the host gives that.
#[cfg(not(feature = "guest"))]
impl Heap for Own {
    fn lacks(&self, size: usize) -> usize {
        size
    }
    fn fill(&self, size: usize) -> bool {
        self.more(size)
    }
    fn more(&self, bytes: usize) -> bool {
        let had = crate::spare::vec::<u8>(bytes).is_some();
        #[cfg(test)]
        if had {
            crate::short::lay(bytes);
        }
        had
    }
    fn size(&self, _size: usize) {
        #[cfg(test)]
        crate::short::size(_size);
    }
    fn trim(&self) {}
    #[cfg(not(test))]
    fn room(&self) -> u64 {
        u64::MAX
    }
    #[cfg(test)]
    fn room(&self) -> u64 {
        crate::short::room()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use core::cell::Cell;

    const PARTS: Parts = Parts {
        frame: 50,
        reader: 70,
    };

    /// `there` of the ballast, of `want`; the heap has `free`, and the account `left`, of which another
    /// above it has no more than `above`.
    struct Fake {
        there: Cell<usize>,
        want: Cell<usize>,
        free: Cell<usize>,
        left: Cell<usize>,
        above: Cell<usize>,
        refused: Cell<usize>,
    }

    fn fake(there: usize, free: usize, left: usize) -> Fake {
        let [there, want, free, left, above, refused] =
            [there, PARTS.whole(), free, left, usize::MAX, 0].map(Cell::new);
        Fake {
            there,
            want,
            free,
            left,
            above,
            refused,
        }
    }

    impl Fake {
        /// What is there, free and left.
        fn is(&self) -> (usize, usize, usize) {
            (self.there.get(), self.free.get(), self.left.get())
        }
    }

    impl Heap for Fake {
        fn lacks(&self, size: usize) -> usize {
            size.saturating_sub(self.there.get())
        }
        fn fill(&self, size: usize) -> bool {
            self.more(self.lacks(size))
        }
        fn more(&self, bytes: usize) -> bool {
            assert!(
                bytes <= self.left.get(),
                "{bytes} asked of an account that has {}",
                self.left.get()
            );
            if bytes > self.above.get() {
                self.refused.set(self.refused.get() + 1);
                return false;
            }
            self.left.set(self.left.get() - bytes);
            self.there.set(self.there.get() + bytes);
            self.want.set(self.want.get().max(self.there.get()));
            true
        }
        fn size(&self, size: usize) {
            let gone = self.there.get().saturating_sub(size);
            self.there.set(self.there.get() - gone);
            self.left.set(self.left.get() + gone);
            self.want.set(size);
        }
        fn trim(&self) {
            let free = self.free.take();
            let kept = free.min(self.want.get().saturating_sub(self.there.get()));
            self.there.set(self.there.get() + kept);
            self.left.set(self.left.get() + free - kept);
        }
        fn room(&self) -> u64 {
            self.left.get() as u64
        }
    }

    #[test]
    fn a_ballast_is_laid_whole_or_else_a_frames_part_first() {
        for ((there, free, left), whole, then) in [
            ((0, 0, 120), true, (120, 0, 0)),
            ((0, 0, 119), false, (50, 0, 69)),
            ((0, 0, 50), false, (50, 0, 0)),
            ((0, 0, 49), false, (0, 0, 49)),
            ((49, 0, 1), false, (50, 0, 0)),
            ((90, 0, 29), false, (90, 0, 29)),
            ((90, 0, 30), true, (120, 0, 0)),
            ((120, 9, 0), true, (120, 9, 0)),
            ((90, 40, 0), true, (120, 0, 10)),
            ((20, 40, 0), false, (60, 0, 0)),
            ((20, 10, 25), false, (50, 0, 5)),
        ] {
            let heap = fake(there, free, left);
            assert_eq!(
                PARTS.lay(&heap),
                whole,
                "{there} there, {free} free, {left} left"
            );
            assert_eq!(
                (heap.is(), heap.want.get()),
                (then, 120),
                "{there} there, {free} free, {left} left"
            );
        }
    }

    #[test]
    fn a_reader_has_all_but_a_frames_part() {
        for (n, (there, free, left), had, then) in [
            (70, (120, 9, 9), true, (120, 9, 9)),
            (20, (70, 9, 9), true, (70, 9, 9)),
            (20, (69, 0, 1), true, (70, 0, 0)),
            (20, (69, 0, 0), false, (69, 0, 0)),
            (20, (49, 0, 21), true, (70, 0, 0)),
            (20, (40, 35, 0), true, (75, 0, 0)),
            (71, (120, 0, 1), true, (121, 0, 0)),
            (71, (120, 0, 0), false, (120, 0, 0)),
            (75, (120, 3, 1), false, (120, 0, 4)),
            (75, (120, 9, 0), true, (125, 0, 4)),
            (usize::MAX, (120, 9, 9), false, (120, 9, 9)),
        ] {
            let heap = fake(there, free, left);
            assert_eq!(
                PARTS.for_reader(&heap, n),
                had,
                "{n} of {there}, {free} and {left}"
            );
            assert_eq!(heap.is(), then, "{n} of {there}, {free} and {left}");
            let want = if had { (50 + n).max(120) } else { 120 };
            assert_eq!(heap.want.get(), want, "{n} of {there}, {free} and {left}");
        }
    }

    /// What the heap has free is the ballast's at once: from the account it could be another's by then.
    #[test]
    fn what_the_heap_has_free_does_not_go_by_the_account() {
        for (n, there, free, then) in [
            (75, 120, 9, (125, 0, 4)),
            (75, 120, 5, (125, 0, 0)),
            (20, 60, 90, (120, 0, 30)),
        ] {
            let heap = fake(there, free, 0);
            heap.above.set(0);
            assert!(PARTS.for_reader(&heap, n), "{n} of {there} and {free}");
            assert_eq!(
                (heap.is(), heap.refused.get()),
                (then, 0),
                "{n} of {there} and {free}"
            );
        }
    }

    #[test]
    fn a_row_has_nothing_of_what_is_there_and_nothing_is_given_up_for_it() {
        for (n, (there, free, left), had, then) in [
            (5, (120, 0, 5), true, (125, 0, 0)),
            (5, (120, 9, 4), false, (120, 9, 4)),
            (5, (90, 0, 5), true, (95, 0, 0)),
            (5, (90, 40, 0), false, (90, 40, 0)),
        ] {
            let heap = fake(there, free, left);
            assert_eq!(
                PARTS.for_row(&heap, n),
                had,
                "{n} of {there}, {free} and {left}"
            );
            assert_eq!(
                (heap.is(), heap.want.get()),
                (then, then.0.max(120)),
                "{n} of {there}, {free} and {left}"
            );
        }
    }

    /// An account can have more left than one above it, or than the machine.
    #[test]
    fn a_no_that_the_account_did_not_foretell_changes_nothing() {
        for (above, then, refused) in [
            (119, (50, 0, 950), 2),
            (50, (50, 0, 950), 2),
            (49, (0, 0, 1000), 4),
        ] {
            let heap = fake(0, 0, 1000);
            heap.above.set(above);
            assert!(!PARTS.lay(&heap));
            assert_eq!(
                (heap.is(), heap.want.get(), heap.refused.get()),
                (then, 120, refused),
                "{above} above it"
            );
        }
        let heap = fake(120, 3, 1000);
        heap.above.set(4);
        assert!(!PARTS.for_reader(&heap, 90) && !PARTS.for_row(&heap, 5));
        assert_eq!(
            (heap.is(), heap.want.get(), heap.refused.get()),
            ((120, 0, 1003), 120, 3)
        );
    }

    #[test]
    fn the_ballast_has_its_size_again_when_the_copy_is_made() {
        for frame in [0, 4096] {
            ballast_is(Parts {
                frame,
                reader: 2 * frame,
            });
            for (room, asked) in [
                (for_reader as fn(usize) -> Option<Room>, frame + 5000),
                (for_row, 5000),
            ] {
                let held = room(5000).unwrap();
                assert_eq!(
                    crate::short::laid(),
                    (asked, asked),
                    "a reader leaves a frame's part, a row all of it"
                );
                drop(held);
                assert_eq!(crate::short::laid(), (asked, 3 * frame));
                assert!(crate::short::without_spare(|| room(5000)).is_none());
                assert_eq!(crate::short::laid(), (asked, 3 * frame));
            }
        }
    }
}
