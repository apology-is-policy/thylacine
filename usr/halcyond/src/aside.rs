//! Who may have how much of the session's ballast (`ballast`), and room for the copy that a history is
//! read from. A copy is many blocks that cannot fail, and bytes that were only asked for are anybody's in
//! the account again before the first of them: the copy would then live on what the next frame needs. So
//! the ballast is made larger for as long as it takes, if what is there is not enough. Nobody else has
//! what is in it, and the heap finds it there when the kernel refuses it more.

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
    /// So many more for the ballast, or none.
    fn more(&self, bytes: usize) -> bool;
    /// It is to be enough for a block of `size`; what it has beyond that goes back.
    fn size(&self, size: usize);
    /// What the heap has free goes into the ballast, and to the account when that is whole.
    fn trim(&self);
    /// The bytes that the account has left.
    fn room(&self) -> u64;
}

/// Give the ballast what `lacks` says, once more after what the heap has free. The account is looked at
/// first: bytes that are asked for step by step until one step is refused would be, for that moment,
/// the page that another program of the account was about to touch.
fn had(heap: &impl Heap, lacks: impl Fn() -> usize) -> bool {
    let ask = || {
        let n = lacks();
        n == 0 || heap.room() >= n as u64 && heap.more(n)
    };
    ask() || {
        heap.trim();
        ask()
    }
}

impl Parts {
    pub fn whole(&self) -> usize {
        self.frame + self.reader
    }

    /// What the ballast lacks, when there is room for that, and else what a frame's part lacks.
    /// Whether it is whole.
    fn lay(&self, heap: &impl Heap) -> bool {
        had(heap, || heap.lacks(self.whole())) || {
            had(heap, || heap.lacks(self.frame));
            false
        }
    }

    /// `n` bytes for a reader who begins, beyond a frame's part.
    fn for_reader(&self, heap: &impl Heap, n: usize) -> bool {
        self.frame
            .checked_add(n)
            .is_some_and(|all| had(heap, || heap.lacks(all)))
    }

    /// `n` bytes for a row, beyond all that is there: it can land elsewhere.
    fn for_row(&self, heap: &impl Heap, n: usize) -> bool {
        had(heap, || n)
    }
}

/// This program's; no part of anything in one that lays no ballast.
static FRAME: AtomicUsize = AtomicUsize::new(0);
static READER: AtomicUsize = AtomicUsize::new(0);

fn parts() -> Parts {
    Parts {
        frame: FRAME.load(Ordering::Relaxed),
        reader: READER.load(Ordering::Relaxed),
    }
}

/// The ballast is to have these parts from now on. [`lay`] asks for them.
pub fn ballast_is(parts: Parts) {
    FRAME.store(parts.frame, Ordering::Relaxed);
    READER.store(parts.reader, Ordering::Relaxed);
    Own.size(parts.whole());
}

/// Ask for what the ballast lacks, as far as there is room for it. Whether it is whole.
pub fn lay() -> bool {
    parts().lay(&Own)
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
        crate::short::lay(_size);
    }
    fn trim(&self) {}
    fn room(&self) -> u64 {
        u64::MAX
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

    /// `there` of the ballast, of `want`; the heap has `free`, and the account `left`.
    struct Fake {
        there: Cell<usize>,
        want: Cell<usize>,
        free: Cell<usize>,
        left: Cell<usize>,
    }

    fn fake(there: usize, free: usize, left: usize) -> Fake {
        let [there, want, free, left] = [there, PARTS.whole(), free, left].map(Cell::new);
        Fake {
            there,
            want,
            free,
            left,
        }
    }

    impl Fake {
        fn is(&self) -> (usize, usize, usize) {
            (self.there.get(), self.free.get(), self.left.get())
        }
    }

    impl Heap for Fake {
        fn lacks(&self, size: usize) -> usize {
            size.saturating_sub(self.there.get())
        }
        fn more(&self, bytes: usize) -> bool {
            assert!(
                bytes <= self.left.get(),
                "{bytes} asked of an account that has {}",
                self.left.get()
            );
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
            assert_eq!(heap.is(), then, "{there} there, {free} free, {left} left");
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
            (71, (120, 1, 0), true, (121, 0, 0)),
            (usize::MAX, (120, 9, 9), false, (120, 9, 9)),
        ] {
            let heap = fake(there, free, left);
            assert_eq!(
                PARTS.for_reader(&heap, n),
                had,
                "{n} of {there}, {free} and {left}"
            );
            assert_eq!(heap.is(), then, "{n} of {there}, {free} and {left}");
        }
    }

    #[test]
    fn a_row_has_nothing_of_what_is_there() {
        for (n, (there, free, left), had, then) in [
            (5, (120, 0, 5), true, (125, 0, 0)),
            (5, (120, 0, 4), false, (120, 0, 4)),
            (5, (90, 0, 5), true, (95, 0, 0)),
            (5, (90, 40, 0), true, (125, 0, 5)),
            (0, (0, 0, 0), true, (0, 0, 0)),
        ] {
            let heap = fake(there, free, left);
            assert_eq!(
                PARTS.for_row(&heap, n),
                had,
                "{n} of {there}, {free} and {left}"
            );
            assert_eq!(heap.is(), then, "{n} of {there}, {free} and {left}");
        }
    }

    #[test]
    fn the_ballast_has_its_size_again_when_the_copy_is_made() {
        for room in [for_reader, for_row] {
            let held = room(5000).unwrap();
            assert_eq!(crate::short::laid(), 5000);
            drop(held);
            assert_eq!(crate::short::laid(), 0);
            assert!(crate::short::without_spare(|| room(5000)).is_none());
            assert_eq!(crate::short::laid(), 0);
        }
    }
}
