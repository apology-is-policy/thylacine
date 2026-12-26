// The one line a panicking program says before it exits with status 1:
//
//   NAME: panicked at FILE:LINE: TEXT; the heap last refused N KiB
//
// TEXT only where it is fixed in the source. A message made of values can hold what the program
// was given, and some are given passphrases. The last part only where the heap has refused something,
// whether or not that is why the program ends, and in whole KiB, so it tells no passphrase's length.
// No allocation: the heap may be what failed.

use core::sync::atomic::{AtomicBool, Ordering};

static WITHHELD: AtomicBool = AtomicBool::new(false);

/// From now on this program panics without a word. For one whose death must be seen at once: while
/// a trusted episode is open the console takes no line and holds who writes one until it ends, and
/// the death of the seat's service, or of the compositor, is what ends it.
pub fn withhold() {
    WITHHELD.store(true, Ordering::Relaxed);
}

#[cfg_attr(feature = "host-test", allow(dead_code))]
pub(crate) fn withheld() -> bool {
    WITHHELD.load(Ordering::Relaxed)
}

pub(crate) const ROOM: usize = 256;

pub(crate) struct Line {
    buf: [u8; ROOM],
    len: usize,
}

impl Line {
    pub(crate) fn new(name: &[u8], file: &str, line: u32, text: Option<&str>, refused: usize) -> Line {
        let mut l = Line { buf: [0; ROOM], len: 0 };
        l.push(name);
        l.push(b": panicked at ");
        l.push(file.as_bytes());
        l.push(b":");
        l.number(line as usize);
        if let Some(text) = text {
            l.push(b": ");
            l.push(text.as_bytes());
        }
        if refused != 0 {
            l.push(b"; the heap last refused ");
            l.number(refused.div_ceil(1024));
            l.push(b" KiB");
        }
        l.buf[l.len] = b'\n';
        l.len += 1;
        l
    }

    pub(crate) fn bytes(&self) -> &[u8] {
        &self.buf[..self.len]
    }

    /// What finds no room is left out; the line's end always has some.
    fn push(&mut self, bytes: &[u8]) {
        for &b in bytes {
            if self.len == ROOM - 1 {
                return;
            }
            self.buf[self.len] = if b == b'\n' { b' ' } else { b };
            self.len += 1;
        }
    }

    fn number(&mut self, n: usize) {
        if n >= 10 {
            self.number(n / 10);
        }
        self.push(&[b'0' + (n % 10) as u8]);
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn one_line_with_the_place() {
        let said = |text| Line::new(b"cat", "src/cat.rs", 1204, text, 0);
        assert_eq!(said(None).bytes(), b"cat: panicked at src/cat.rs:1204\n");
        assert_eq!(said(Some("two\nlines")).bytes(), b"cat: panicked at src/cat.rs:1204: two lines\n");
        assert_eq!(Line::new(b"", "a", 0, None, 0).bytes(), b": panicked at a:0\n");
        assert_eq!(Line::new(b"", "a", u32::MAX, None, 0).bytes(), b": panicked at a:4294967295\n");
    }

    #[test]
    fn what_the_heap_refused_is_said_in_kib() {
        let said = |text, refused| Line::new(b"cat", "alloc.rs", 9, text, refused);
        let end = b"cat: panicked at alloc.rs:9; the heap last refused 4096 KiB\n";
        assert_eq!(said(None, 4 << 20).bytes(), end);
        for few in [1, 7, 1024] {
            assert!(said(Some("no"), few).bytes().ends_with(b":9: no; the heap last refused 1 KiB\n"));
        }
        assert!(said(None, usize::MAX).bytes().ends_with(b" refused 18014398509481984 KiB\n"));
    }

    #[test]
    fn a_long_one_is_cut_and_still_ends() {
        let long = "x".repeat(2 * ROOM);
        for l in [
            Line::new(long.as_bytes(), "a", 1, None, 1),
            Line::new(b"cat", &long, 1, None, 0),
            Line::new(b"cat", "a", 1, Some(&long), 1 << 20),
        ] {
            assert_eq!(l.bytes().len(), ROOM);
            assert_eq!(l.bytes().iter().filter(|&&b| b == b'\n').count(), 1);
            assert!(l.bytes().ends_with(b"x\n"));
        }
    }
}
