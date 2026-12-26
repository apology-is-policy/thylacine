// Who pays for a surface's pixels (TAPESTRY.md 18.3a; SHARED-MEMORY-ACCOUNTING.md section 17).
//
// The compositor allocates them, and the program that asked pays: it sets their pages aside on its
// own account with a voucher and names the voucher in the ctl line that has them allocated. This is
// what the two ends must agree on: how much that is, and how the line says it.

use crate::scale;
use alloc::string::String;
use core::fmt::Write;

/// Triple buffering (D1): the page-aligned slots of a weave, each a whole picture.
pub const WEAVE_SLOTS: u32 = 3;
const PAGE: u64 = 4096;
/// The kernel makes an object of blocks of this size (`SKEIN_BLOCK`).
const BLOCK: u64 = 2 << 20;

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

/// What an object of `bytes` takes of an account, as `kobj_dma_plan_pages` has it: blocks of 2 MiB,
/// and a last one of its own power of two in pages.
const fn planned(bytes: u64) -> u64 {
    let rest = bytes % BLOCK;
    let last = if rest == 0 { 0 } else { rest.div_ceil(PAGE).next_power_of_two() * PAGE };
    (bytes - rest).saturating_add(last)
}

/// The bytes a `w` by `h` weave takes of the account that pays for it.
pub fn funded_bytes(w: u32, h: u32) -> u64 {
    planned(weave_bytes(w, h))
}

/// What an account says of the memory for pixels, in bytes: what it has taken, and the room it has
/// for more.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Figures {
    pub taken: u64,
    pub room: u64,
}

/// What the tables that map a `w` by `h` weave take of the same account, at most: one for each 2 MiB
/// begun, one more where it lies across, and one above them.
pub fn table_bytes(w: u32, h: u32) -> u64 {
    weave_bytes(w, h).div_ceil(BLOCK).saturating_add(2).saturating_mul(PAGE)
}

/// The largest card that asks whether a window may be closed, in logical pixels: a dialog with the
/// longest command it shows.
pub const CARD: (i32, i32) = (480, 256);
/// The least that `Keep::on` keeps for a program itself.
const OWN: u64 = 2 << 20;

/// The room in its account that a program keeps when it asks for pixels, in bytes. What it touches
/// next is above all the glyphs of what it shows. Without that room a window could take the bytes that
/// the caches had just given back, and the first glyph painted in it would end the program.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Keep {
    /// For its heap.
    pub own: u64,
    /// For the pixels of the card that asks about a window.
    pub card: u64,
}

impl Keep {
    pub const NONE: Keep = Keep { own: 0, card: 0 };

    /// On a `w` by `h` display at `pct` percent: a byte for each of its pixels, which no glyphs on
    /// it cover more than, and 2 MiB at the least, for all else on a small one; and a card's pixels.
    pub fn on(w: u32, h: u32, pct: u16) -> Keep {
        let pct = scale::nearest_pct(pct);
        let card = |logical| scale::ipx(logical, pct) as u32;
        Keep { own: (w as u64 * h as u64).max(OWN), card: funded_bytes(card(CARD.0), card(CARD.1)) }
    }
}

/// What a program that keeps room has left of it when it has paid for the pixels of a surface, by what
/// the surface is.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Leaves {
    /// A window's, or a picture's as large as one: what the program keeps for its heap, or a card's
    /// pixels if they are more, and what the card leaves; all that once the window is mapped.
    Most,
    /// A card's: a quarter of what is kept for the heap.
    Quarter,
    /// A bar's and a strip's: nothing. They are small, and the program speaks to its user on them.
    Nothing,
}

impl Leaves {
    /// The bytes to be left by the pixels of a `w` by `h` surface when `keep` is kept. One of a
    /// single pixel only holds its place.
    pub fn of(self, keep: Keep, w: u32, h: u32) -> u64 {
        match self {
            _ if (w, h) == (1, 1) || keep == Keep::NONE => 0,
            Leaves::Most => keep.own.max(keep.card).saturating_add(keep.own / 4).saturating_add(table_bytes(w, h)),
            Leaves::Quarter => keep.own / 4,
            Leaves::Nothing => 0,
        }
    }

    /// The room there has to be for those pixels: what they take, and what they leave.
    pub fn need(self, keep: Keep, w: u32, h: u32) -> u64 {
        funded_bytes(w, h).saturating_add(self.of(keep, w, h))
    }
}

impl Figures {
    /// From an account query. `used`, `reserved` and `limit` are those of the class pixels are
    /// charged to, `limit` all ones for none. `tightest` is the headroom the query names, when it is
    /// that class's.
    pub fn new(used: u64, reserved: u64, limit: u64, tightest: Option<u64>) -> Figures {
        let taken = used.saturating_add(reserved);
        let own = if limit == u64::MAX { u64::MAX } else { limit.saturating_sub(taken) };
        Figures { taken, room: own.min(tightest.unwrap_or(u64::MAX)) }
    }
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
    fn an_account_pays_for_whole_blocks_and_a_rounded_last_one() {
        assert_eq!(planned(PAGE), PAGE);
        assert_eq!(planned(3 * PAGE), 4 * PAGE);
        assert_eq!(planned(4 * PAGE), 4 * PAGE);
        assert_eq!(planned(BLOCK / 2 + PAGE), BLOCK);
        assert_eq!(planned(BLOCK), BLOCK);
        assert_eq!(planned(BLOCK + 5 * PAGE), BLOCK + 8 * PAGE);
        assert_eq!(planned(BLOCK + 4 * PAGE + 1), BLOCK + 8 * PAGE, "part of a page is a page");
        // Tiles and a placard of a 1280x800 display.
        assert_eq!(funded_bytes(634, 701), 6 << 20);
        assert_eq!(funded_bytes(1272, 701), (10 << 20) + (256 << 10));
        assert_eq!(funded_bytes(1272, 733), 11 << 20);
        assert!(funded_bytes(u32::MAX, u32::MAX) > 1 << 62);
    }

    #[test]
    fn the_room_is_the_nearer_of_the_limit_and_the_headroom() {
        assert_eq!(Figures::new(30, 20, 100, None), Figures { taken: 50, room: 50 });
        assert_eq!(Figures::new(30, 20, 100, Some(7)), Figures { taken: 50, room: 7 });
        assert_eq!(Figures::new(30, 20, 100, Some(70)), Figures { taken: 50, room: 50 });
        assert_eq!(Figures::new(30, 20, u64::MAX, Some(70)), Figures { taken: 50, room: 70 });
        assert_eq!(Figures::new(30, 20, u64::MAX, None), Figures { taken: 50, room: u64::MAX });
        assert_eq!(Figures::new(90, 20, 100, None).room, 0, "past its limit");
    }

    #[test]
    fn what_is_left_goes_with_what_the_surface_is() {
        let keep = Keep { own: 4 << 20, card: 3 << 20 };
        let (tile, card, bar) = ((1272, 701), (480, 192), (1280, 34));
        let most = |w, h| (5 << 20) + table_bytes(w, h);
        assert_eq!(Leaves::Most.of(keep, tile.0, tile.1), most(tile.0, tile.1));
        assert_eq!(Leaves::Most.of(Keep { card: 6 << 20, ..keep }, tile.0, tile.1), most(tile.0, tile.1) + (2 << 20));
        assert_eq!(Leaves::Quarter.of(keep, card.0, card.1), 1 << 20);
        assert_eq!(Leaves::Nothing.of(keep, bar.0, bar.1), 0);
        assert_eq!(Leaves::Most.of(keep, 1, 1), 0, "it holds a place");
        assert_ne!(Leaves::Most.of(keep, 1, 2), 0);
        assert_eq!(Leaves::Most.need(keep, tile.0, tile.1), funded_bytes(tile.0, tile.1) + most(tile.0, tile.1));
        assert_eq!(Leaves::Nothing.need(keep, bar.0, bar.1), funded_bytes(bar.0, bar.1));
        for l in [Leaves::Most, Leaves::Quarter, Leaves::Nothing] {
            assert_eq!(l.need(Keep::NONE, 640, 400), funded_bytes(640, 400), "nothing is kept: {l:?}");
        }
        assert_eq!(Leaves::Most.need(Keep { own: u64::MAX, card: 0 }, 640, 400), u64::MAX);
    }

    /// Whatever window was granted, the card that asks about it fits once the window is mapped, on
    /// every display and at every scale.
    #[test]
    fn a_card_fits_after_every_grant_to_a_window() {
        for (dw, dh) in [(0, 0), (1280, 800), (1920, 1080), (2560, 1440), (3840, 2160), (7680, 4320)] {
            for pct in (scale::SCALE_MIN..=scale::SCALE_MAX).step_by(scale::SCALE_STEP as usize) {
                let keep = Keep::on(dw, dh, pct);
                let (cw, ch) = (scale::ipx(CARD.0, pct) as u32, scale::ipx(CARD.1, pct) as u32);
                for (w, h) in [(1, 2), (634, 701), (1272, 701), (dw.max(2), dh.max(2))] {
                    let left = Leaves::Most.of(keep, w, h) - table_bytes(w, h);
                    assert!(Leaves::Quarter.need(keep, cw, ch) <= left, "{dw}x{dh} at {pct}, after {w}x{h}");
                    assert!(left >= keep.own + keep.own / 4);
                }
            }
        }
    }

    #[test]
    fn a_program_keeps_room_for_what_it_paints_and_for_a_card() {
        assert_eq!(Keep::on(1280, 800, 100), Keep { own: 2 << 20, card: 2 << 20 });
        assert_eq!(Keep::on(0, 0, 100).own, 2 << 20);
        assert_eq!(Keep::on(3840, 2160, 100).own, 3840 * 2160);
        assert_eq!(Keep::on(u32::MAX, u32::MAX, 100).own, (u32::MAX as u64).pow(2));
        assert!(Keep::on(1280, 800, 200).card > Keep::on(1280, 800, 100).card);
        assert_eq!(Keep::on(1280, 800, 0), Keep::on(1280, 800, 100), "a scale that there is not");
        assert_eq!(Keep::on(1280, 800, u16::MAX), Keep::on(1280, 800, 200));
    }

    #[test]
    fn a_table_maps_two_mib() {
        assert_eq!(table_bytes(1, 1), 3 * PAGE);
        assert_eq!(table_bytes(1272, 701), (6 + 2) * PAGE, "10.2 MiB");
        assert!(table_bytes(u32::MAX, u32::MAX) > 1 << 50);
    }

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
