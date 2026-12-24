// Who pays for a surface's pixels (TAPESTRY.md 18.3a; SHARED-MEMORY-ACCOUNTING.md section 17).
//
// The compositor allocates them, and the program that asked pays: it sets their pages aside on its
// own account with a voucher and names the voucher in the ctl line that has them allocated. This is
// what the two ends must agree on: how much that is, and how the line says it.

use alloc::string::String;
use core::fmt::Write;

/// Triple buffering (D1): the page-aligned slots of a weave, each a whole picture.
pub const WEAVE_SLOTS: u32 = 3;
const PAGE: u64 = 4096;

/// The bytes from one slot of a `w` by `h` weave to the next. Saturates: no weave is that large.
pub fn slot_stride(w: u32, h: u32) -> u64 {
    let bytes = (w as u64 * 4).saturating_mul(h as u64);
    bytes.saturating_add(PAGE - 1) & !(PAGE - 1)
}

/// The bytes of the one object that holds a `w` by `h` weave. What it takes in pages, the kernel
/// works out from this for the voucher as for the object.
pub fn weave_bytes(w: u32, h: u32) -> u64 {
    slot_stride(w, h).saturating_mul(WEAVE_SLOTS as u64)
}

/// Adds the word that names voucher `id` to a ctl line.
pub fn push(line: &mut String, id: u64) {
    let _ = write!(line, " fund={id:016x}");
}

/// The voucher that `word` names: `None` when it is another word, `Some(None)` when it is this one
/// and malformed. Exactly sixteen hex digits, and never 0, which is no voucher's number.
pub fn parse(word: &str) -> Option<Option<u64>> {
    let hex = word.strip_prefix("fund=")?;
    if hex.len() != 16 || !hex.bytes().all(|b| b.is_ascii_hexdigit()) {
        return Some(None);
    }
    Some(u64::from_str_radix(hex, 16).ok().filter(|&id| id != 0))
}

/// The words a line may end with after its last fixed one: none, or one `fund=`.
pub fn tail<'a>(mut words: impl Iterator<Item = &'a str>) -> Result<Option<u64>, ()> {
    let Some(word) = words.next() else { return Ok(None) };
    match (parse(word), words.next()) {
        (Some(Some(id)), None) => Ok(Some(id)),
        _ => Err(()),
    }
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_weave_is_whole_pages_a_slot() {
        assert_eq!(slot_stride(1024, 1), 4096);
        assert_eq!(slot_stride(1025, 1), 8192);
        assert_eq!(weave_bytes(640, 400), 3 * 1_024_000);
        assert_eq!(weave_bytes(1, 1), 3 * 4096);
        // What nobody can have does not wrap into something that somebody can.
        assert!(weave_bytes(u32::MAX, u32::MAX) > 1 << 62);
        assert!(weave_bytes(1 << 31, 1 << 31) > 1 << 62);
    }

    #[test]
    fn a_word_is_read_as_it_was_written() {
        for id in [1u64, 0x00ab, u64::MAX, 0x8000_0000_0000_0000] {
            let mut line = String::from("resize 640 400 7");
            push(&mut line, id);
            let mut words = line.split_ascii_whitespace().skip(4);
            assert_eq!(tail(&mut words), Ok(Some(id)));
        }
    }

    #[test]
    fn another_form_names_no_voucher() {
        assert_eq!(parse("claim=0123456789abcdef"), None);
        for bad in ["fund=", "fund=1", "fund=0000000000000000", "fund=+123456789abcdef", "fund=0123456789abcdeg",
                    "fund=0123456789abcdef0"] {
            assert_eq!(parse(bad), Some(None), "{bad}");
            assert_eq!(tail([bad].into_iter()), Err(()), "{bad}");
        }
        assert_eq!(tail([].into_iter()), Ok(None));
        let one = "fund=0123456789abcdef";
        assert_eq!(tail([one, one].into_iter()), Err(()), "one line, one voucher");
        assert_eq!(tail([one, "x"].into_iter()), Err(()));
        assert_eq!(tail(["x"].into_iter()), Err(()));
    }
}
