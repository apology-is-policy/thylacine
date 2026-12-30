//! Letters in a line of typed bytes, for whoever edits one. The console's and a terminal's line
//! editing, and the trusted key prompt, erase a letter: half of one is nothing that a person can see.

fn follows(b: u8) -> bool { b & 0xC0 == 0x80 }

/// How many bytes the last letter takes: 1 to 4, and 0 of an empty line. A letter that is not
/// whole yet goes as one; what is no UTF-8 goes a byte at a time. As `cons_last_letter` in kernel/cons.c.
pub fn last_letter(line: &[u8]) -> usize {
    for (i, &b) in line.iter().rev().take(4).enumerate() {
        if follows(b) { continue; }
        let whole = match b { 0xC2..=0xDF => 2, 0xE0..=0xEF => 3, 0xF0..=0xF4 => 4, _ => 1 };
        return if i < whole { i + 1 } else { 1 };
    }
    line.len().min(1)
}

/// How many letters, one that is not whole yet among them.
pub fn letters(line: &[u8]) -> usize { line.iter().filter(|&&b| !follows(b)).count() }

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn the_last_letter_goes_whole() {
        for (line, n) in [("", 0), ("a", 1), ("aě", 2), ("€", 3), ("a€", 3), ("😀", 4), ("ě😀", 4), ("ěa", 1), ("\u{1b}", 1)] {
            assert_eq!(last_letter(line.as_bytes()), n, "{line:?}");
        }
        for (line, n) in [(&b"a\xC4"[..], 1), (b"a\xE2\x82", 2), (b"\xF0\x9F\x98", 3), (b"a\x9B", 1), (b"\xC4\x9B\x9B", 1),
                          (b"\x80\x80\x80\x80\x80", 1), (b"\x80\x80", 1), (b"\xE9a", 1), (b"a\xE9", 1), (b"\xF5\x80", 1), (b"\xC1\x80", 1),
                          (b"\xE2\x82\xAC\x80", 1), (b"\xF0\x9F\x98\x80\x80", 1)] {
            assert_eq!(last_letter(line), n, "{line:x?}");
        }
    }

    #[test]
    fn letters_are_counted_from_their_first_byte() {
        for (line, n) in [("", 0), ("hesl", 4), ("heslě", 5), ("€😀", 2)] {
            assert_eq!(letters(line.as_bytes()), n, "{line:?}");
        }
        assert_eq!(letters(b"hesl\xC4"), 5, "as soon as it begins");
    }
}
