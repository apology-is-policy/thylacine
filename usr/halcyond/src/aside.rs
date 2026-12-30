//! Room for the copy that a history is read from, held until that is made. A copy is many blocks that
//! cannot fail, and bytes that were only asked for are anybody's in the account again before the first
//! of them: the copy would then live on what the next frame needs of the ballast (`ballast`). So the
//! ballast is made larger for as long. Nobody else has what is in it, and the heap finds it there when
//! the kernel refuses it more.

use core::sync::atomic::{AtomicUsize, Ordering};

/// What a frame needs of the ballast, and all that is laid; 0 in a program that lays none.
static FRAME: AtomicUsize = AtomicUsize::new(0);
static WHOLE: AtomicUsize = AtomicUsize::new(0);

/// `whole` is laid, `frame` of it for a frame. What it has beyond that is a reader's.
pub fn ballast_is(frame: usize, whole: usize) {
    FRAME.store(frame, Ordering::Relaxed);
    WHOLE.store(whole, Ordering::Relaxed);
}

/// Held while the copy is made; one at a time.
#[must_use]
pub struct Room {
    /// The ballast has to go back to its size.
    larger: bool,
}

/// For a reader who begins. Memory is short when somebody wants to read what a program said last,
/// so all but a frame's part of the ballast is for them.
pub fn for_reader(n: usize) -> Option<Room> {
    beyond(FRAME.load(Ordering::Relaxed), n)
}

/// For a row that lands in a block which a reader has too. It can land elsewhere.
pub fn for_row(n: usize) -> Option<Room> {
    beyond(WHOLE.load(Ordering::Relaxed), n)
}

#[cfg(feature = "guest")]
use libthyla_rs::alloc::{ballast_holds, lay_ballast};

#[cfg(not(feature = "guest"))]
fn ballast_holds(_: usize) -> bool {
    false
}

#[cfg(not(feature = "guest"))]
fn lay_ballast(n: usize) -> bool {
    #[cfg(test)]
    crate::short::lay(n);
    crate::spare::vec::<u8>(n).is_some()
}

fn beyond(keep: usize, n: usize) -> Option<Room> {
    let larger = ask(
        keep,
        n,
        WHOLE.load(Ordering::Relaxed),
        ballast_holds,
        lay_ballast,
    )?;
    #[cfg(test)]
    crate::short::set_aside(true);
    Some(Room { larger })
}

/// Whether the ballast has `n` bytes beyond `keep`, or could be given what it lacks for that; and
/// whether it is larger than `whole` now.
fn ask(
    keep: usize,
    n: usize,
    whole: usize,
    holds: impl Fn(usize) -> bool,
    lay: impl Fn(usize) -> bool,
) -> Option<bool> {
    let all = keep.checked_add(n)?;
    if holds(all) {
        return Some(false);
    }
    let had = lay(all.max(whole));
    if !had && all > whole {
        // A refusal leaves it what it has, but not the size it is to have.
        lay(whole);
    }
    had.then_some(all > whole)
}

impl Drop for Room {
    fn drop(&mut self) {
        #[cfg(test)]
        crate::short::set_aside(false);
        if self.larger {
            lay_ballast(WHOLE.load(Ordering::Relaxed));
        }
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;
    use core::cell::{Cell, RefCell};

    /// The answer for `n` bytes beyond `keep` where 100 are laid, `there` of them are left and the
    /// account has `left`; and the sizes it was asked to have.
    fn asked(keep: usize, n: usize, there: usize, left: usize) -> (Option<bool>, Vec<usize>) {
        let (there, sizes) = (Cell::new(there), RefCell::new(Vec::new()));
        let lay = |size: usize| {
            sizes.borrow_mut().push(size);
            let had = size.saturating_sub(there.get()) <= left;
            if had {
                there.set(size);
            }
            had
        };
        let is = ask(keep, n, 100, |size| there.get() >= size, lay);
        (is, sizes.into_inner())
    }

    #[test]
    fn a_reader_has_what_a_frame_does_not_need() {
        assert_eq!(
            asked(50, 50, 100, 0),
            (Some(false), [].into()),
            "all of their part, and nothing is asked for"
        );
        assert_eq!(
            asked(50, 20, 70, 0),
            (Some(false), [].into()),
            "what somebody has left of it"
        );
        assert_eq!(
            asked(50, 20, 69, 0),
            (None, [100].into()),
            "a frame's part stays"
        );
        assert_eq!(
            asked(50, 20, 69, 31),
            (Some(false), [100].into()),
            "it is whole again for them"
        );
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

    #[test]
    fn what_is_larger_makes_the_ballast_larger_for_as_long() {
        assert_eq!(asked(50, 51, 100, 1), (Some(true), [101].into()));
        assert_eq!(
            asked(50, 51, 100, 0),
            (None, [101, 100].into()),
            "it has its size again after a refusal"
        );
        assert_eq!(
            asked(100, 1, 100, 1),
            (Some(true), [101].into()),
            "a row has none of what is there"
        );
        assert_eq!(asked(100, 1, 100, 0), (None, [101, 100].into()));
        assert_eq!(asked(50, usize::MAX, 100, usize::MAX), (None, [].into()));
    }
}
