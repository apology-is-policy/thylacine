// What the device scans, and whose picture it is.
//
// `Scanout` is what the compositor means the display to show; this is what the
// device was last known to be told. The two part while a surface changes the
// source of its frames: the old picture stays up until the next present binds
// the new one, and for that time no intent names it. So the surface is kept
// with the resource, and a surface that goes is asked for by name. Its client's
// present consent cannot answer that: by then it may name another resource, or
// none.
//
// Pure: the bin keeps one, and the host tests run it.

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Bound {
    res: u32,
    of: Option<usize>,
}

impl Bound {
    /// The display is off, or was told to be: whether the device obeyed is
    /// the caller's `scanout_unsettled`.
    pub const NONE: Bound = Bound { res: 0, of: None };

    /// A frame of surface `n`, in its own buffer or in one its client lent.
    pub fn surface(res: u32, n: usize) -> Bound {
        if res == 0 { Bound::NONE } else { Bound { res, of: Some(n) } }
    }

    /// The compositor's own: its screen, or a self-test's image.
    pub fn own(res: u32) -> Bound {
        Bound { res, of: None }
    }

    pub fn res(self) -> u32 {
        self.res
    }

    pub fn shows(self, n: usize) -> bool {
        self.of == Some(n)
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_picture_is_its_surface_s_until_another_is_bound() {
        let b = Bound::surface(72, 3);
        assert_eq!(b.res(), 72);
        assert!(b.shows(3));
        assert!(!b.shows(2) && !b.shows(0));
        // The next bind replaces both halves at once.
        let b = Bound::surface(73, 0);
        assert!(b.shows(0) && !b.shows(3));
    }

    #[test]
    fn the_screen_and_a_dark_display_are_no_surface_s() {
        for b in [Bound::own(72), Bound::NONE, Bound::own(0), Bound::surface(0, 0)] {
            assert!((0..8).all(|n| !b.shows(n)), "{:?}", b);
        }
        assert_eq!(Bound::own(72).res(), 72);
        // Resource 0 is the device's word for "off", whoever says it.
        assert_eq!(Bound::surface(0, 5), Bound::NONE);
        assert_eq!(Bound::own(0), Bound::NONE);
    }
}
