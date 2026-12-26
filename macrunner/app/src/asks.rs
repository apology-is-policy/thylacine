// When a guest has come so far that a person can answer it: its first start asks for an owner, and every later
// one for a name. It is what makes a new version of the system a good one (systems).

/// As login and the first start's program write them to the log (usr/founding/src/lib.rs, whose tests look for
/// them in here).
const ASKS: [&str; 2] = ["login: asks for a name", "founding: asks for an owner"];

/// So much of a line's end is kept at least.
const LINE: usize = 256;

/// Looks for one of them in what a guest says, as it comes.
#[derive(Default)]
pub struct Listener {
    line: Vec<u8>,
    heard: bool,
}

impl Listener {
    /// Whether these bytes, after those before, are the first to end such a line.
    pub fn hears(&mut self, bytes: &[u8]) -> bool {
        if self.heard {
            return false;
        }
        for &b in bytes {
            if b != b'\n' {
                if self.line.len() == 2 * LINE {
                    self.line.drain(..LINE);
                }
                self.line.push(b);
                continue;
            }
            // What another program wrote without an end may stand before it.
            let line = String::from_utf8_lossy(&self.line);
            self.heard = ASKS.iter().any(|a| line.trim_end().ends_with(a));
            self.line.clear();
            if self.heard {
                return true;
            }
        }
        false
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn either_of_the_two_once_however_it_is_cut() {
        for asks in ASKS {
            let said = format!("joey: a line\r\n\r\n{asks}\r\n\r\nThylacine login: \r\n{asks}\r\n");
            let end = said.find(asks).unwrap() + asks.len() + 2;
            for piece in [1, 2, 7, 4096] {
                let (mut l, mut at) = (Listener::default(), Vec::new());
                let mut read = 0;
                for part in said.as_bytes().chunks(piece) {
                    read += part.len();
                    if l.hears(part) {
                        at.push(read);
                    }
                }
                let first = end.next_multiple_of(piece).min(said.len());
                assert_eq!(at, [first], "{asks}, {piece} at a time");
            }
        }
        // What stood there without an end of its own, however long.
        for before in [1, LINE, 2 * LINE - 5, 2 * LINE, 9 * LINE + 1] {
            let mut l = Listener::default();
            let said = format!("{}login: asks for a name\r\n", "x".repeat(before));
            assert!(l.hears(said.as_bytes()), "{before}");
            assert!(l.line.capacity() <= 4 * LINE);
        }
    }

    #[test]
    fn nothing_else() {
        let mut l = Listener::default();
        let long = format!("login: asks for a name{}\n", "x".repeat(9 * LINE));
        for said in [
            "Thylacine login: \r\n",
            "login: asks for a name of a file\r\n",
            "login: asks for a\r\n name\r\n",
            "login: consctl ok (line discipline via inherited fd)\r\n",
            &long,
            "login: asks for a name",
        ] {
            assert!(!l.hears(said.as_bytes()), "{said:?}");
        }
        assert!(l.hears(b"\n"), "and then its line ends");
    }
}
