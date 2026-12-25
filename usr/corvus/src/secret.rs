//! A buffer for what nobody may find later.

use alloc::vec::Vec;
use core::ops::Deref;
use corvus_crypto::wipe;

/// Bytes that are wiped when they go. They never move, so no copy stays behind: what has no
/// room is refused.
pub struct Secret(Vec<u8>);

impl Secret {
    pub fn with_room(n: usize) -> Secret {
        Secret(Vec::with_capacity(n))
    }

    pub fn room(&self) -> usize {
        self.0.capacity() - self.0.len()
    }

    /// False, and nothing is taken, when there is no room for all of `b`.
    pub fn push(&mut self, b: &[u8]) -> bool {
        let fits = b.len() <= self.room();
        if fits {
            self.0.extend_from_slice(b);
        }
        fits
    }

    /// `n` zeros in place of what was there, to be filled; None when there is no room.
    pub fn zeros(&mut self, n: usize) -> Option<&mut [u8]> {
        self.clear();
        if n > self.0.capacity() {
            return None;
        }
        self.0.resize(n, 0);
        Some(&mut self.0)
    }

    /// Let `read` write behind what is there, up to the whole room, and say how much it wrote.
    pub fn fill(&mut self, read: impl FnOnce(&mut [u8]) -> Option<usize>) -> Option<usize> {
        let (had, room) = (self.0.len(), self.room());
        self.0.resize(had + room, 0);
        let got = read(&mut self.0[had..]).map(|n| n.min(room));
        self.keep(had + got.unwrap_or(0));
        got
    }

    /// Give up the first `n` bytes; the rest moves to the front.
    pub fn drop_front(&mut self, n: usize) {
        let left = self.0.len().saturating_sub(n);
        let from = self.0.len() - left;
        self.0.copy_within(from.., 0);
        self.keep(left);
    }

    pub fn clear(&mut self) {
        self.keep(0);
    }

    fn keep(&mut self, n: usize) {
        wipe(&mut self.0[n..]);
        self.0.truncate(n);
    }
}

impl Deref for Secret {
    type Target = [u8];
    fn deref(&self) -> &[u8] {
        &self.0
    }
}

impl Drop for Secret {
    fn drop(&mut self) {
        self.clear();
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    // The whole allocation, what lies behind the length too. Every byte of it has been
    // written before a test looks.
    fn all(s: &Secret) -> &[u8] {
        unsafe { core::slice::from_raw_parts(s.0.as_ptr(), s.0.capacity()) }
    }

    fn full(b: &[u8]) -> Secret {
        let mut s = Secret::with_room(b.len());
        assert!(s.push(b));
        s
    }

    #[test]
    fn a_secret_does_not_move() {
        let mut s = Secret::with_room(4);
        let at = s.0.as_ptr();
        assert!(s.push(b"abc") && !s.push(b"de") && s.push(b"d"));
        assert_eq!((&*s, s.room()), (&b"abcd"[..], 0));
        assert!(s.zeros(5).is_none() && s.is_empty());
        assert_eq!(s.zeros(4).unwrap(), &[0; 4]);
        assert_eq!(s.fill(|b| Some(b.len())), Some(0));
        assert_eq!(s.0.as_ptr(), at);
    }

    #[test]
    fn what_is_given_up_is_wiped() {
        let mut s = full(b"passwordnext");
        s.drop_front(8);
        assert_eq!(&*s, b"next");
        assert_eq!(all(&s), b"next\0\0\0\0\0\0\0\0");
        s.drop_front(5);
        assert_eq!((s.len(), all(&s)), (0, &[0; 12][..]));

        let mut s = full(b"password");
        s.clear();
        assert_eq!((s.len(), all(&s)), (0, &[0; 8][..]));

        let mut s = full(b"password");
        assert!(s.zeros(9).is_none());
        assert_eq!((s.len(), all(&s)), (0, &[0; 8][..]));
    }

    #[test]
    fn a_reader_fills_the_room() {
        let mut s = full(b"abcdefgh");
        s.drop_front(6);
        let got = s.fill(|b| {
            assert_eq!(b, &[0; 6]);
            b.copy_from_slice(b"123456");
            Some(3)
        });
        assert_eq!((got, &*s), (Some(3), &b"gh123"[..]));
        assert_eq!(all(&s), b"gh123\0\0\0", "past what it says it wrote");
        let got = s.fill(|b| {
            b.copy_from_slice(b"xyz");
            None
        });
        assert_eq!((got, all(&s)), (None, &b"gh123\0\0\0"[..]));
        assert_eq!(
            s.fill(|_| Some(99)),
            Some(3),
            "no more than there was room for"
        );
    }
}
