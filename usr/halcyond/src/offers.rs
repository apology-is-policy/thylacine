//! What a tile's answer to an offer of the compositor comes to: whether it still
//! waits for pixels, and for how many bytes (SHARED-MEMORY-ACCOUNTING section 19).

use crate::relief::Answer;
use libhalcyon::fund::funded_bytes;
use tapestry::{Event, TapError, TEV_CONFIGURE};

/// What only the mapping of pixels that are paid for takes: its page tables, of
/// which one is enough to say that some room is needed.
const MAPPING: u64 = 4096;

/// `took` is how the offer `e` went. After it the tile has pixels or not
/// (`drawable`), and its surface is `w` by `h`.
pub fn answer(e: &Event, took: &Result<(), TapError>, drawable: bool, (w, h): (u32, u32)) -> Answer {
    let size = e.kind == TEV_CONFIGURE;
    match took {
        // A tile with no pixels has only taken note of its size: what it waits
        // for is still on offer, at that size.
        Ok(()) if size && !drawable => Answer::Noted(funded_bytes(w, h)),
        Ok(()) => Answer::Done,
        Err(TapError::Busy) => Answer::Stale,
        Err(TapError::NoRoom) if size => Answer::Refused(funded_bytes(e.value >> 16, e.value & 0xffff)),
        Err(TapError::NoRoom) => Answer::Refused(funded_bytes(w, h)),
        // A resume whose pixels could not be mapped was given up; a size stands.
        Err(TapError::Map) if size => Answer::Refused(MAPPING),
        Err(_) => Answer::Over,
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use tapestry::TEV_STORAGE;

    #[test]
    fn what_each_answer_comes_to() {
        let e = |kind| Event { kind, code: 1, value: 640 << 16 | 400, rune: 0, mods: 0, flags: 0, tick: 0 };
        let (size, pixels) = (e(TEV_CONFIGURE), e(TEV_STORAGE));
        let has = (320, 200);
        let (offered, own) = (funded_bytes(640, 400), funded_bytes(320, 200));
        assert!(offered > own && own > MAPPING && MAPPING > 0);
        for (e, took, drawable, want) in [
            (&size, Ok(()), true, Answer::Done),
            (&size, Ok(()), false, Answer::Noted(own)),
            (&size, Err(TapError::Busy), false, Answer::Stale),
            (&size, Err(TapError::NoRoom), true, Answer::Refused(offered)),
            (&size, Err(TapError::Map), false, Answer::Refused(MAPPING)),
            (&size, Err(TapError::Protocol), true, Answer::Over),
            (&pixels, Ok(()), true, Answer::Done),
            (&pixels, Ok(()), false, Answer::Done), // it gave them back
            (&pixels, Err(TapError::Busy), true, Answer::Stale),
            (&pixels, Err(TapError::NoRoom), false, Answer::Refused(own)),
            (&pixels, Err(TapError::Map), false, Answer::Over),
            (&pixels, Err(TapError::Protocol), false, Answer::Over),
        ] {
            assert_eq!(answer(e, &took, drawable, has), want, "{} {took:?}", e.kind);
        }
    }
}
