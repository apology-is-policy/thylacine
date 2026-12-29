// The seam's public warp context ids. A pub is the only name the broker's
// released-stream record (GPU-DESIGN 4.5.13) and a client's paths know a
// context by, and the 32-bit sequence wraps, so a pub is reissued only once
// nothing that carried it can still be named.

/// The pub after `seq`: never 0 (`warp_ctx_vindicate`'s "no condemned slot"
/// sentinel) and never one `held` names. `held` names at most a slot's worth
/// of values, so the search ends.
pub fn next_ctx_pub(seq: u32, held: impl Fn(u32) -> bool) -> u32 {
    let mut p = seq;
    loop {
        p = p.wrapping_add(1);
        if p != 0 && !held(p) {
            return p;
        }
    }
}

/// Must `conn` wait before it is given another slot? While a slot it asked for, whose
/// create a stall met (`asker`), still owes its destroy (`owed`). A client asks again
/// every few milliseconds, so without this one client on a device that stalls again and
/// again takes a slot for each stall, until no other client finds one.
pub fn waits_for_its_own(owed: &[bool], asker: &[Option<u64>], conn: u64) -> bool {
    owed.iter().zip(asker).any(|(&o, &a)| o && a == Some(conn))
}

/// Whether `payer` has a context on its way out that still has a place in the device's window. The
/// broker does not know that yet: it hears of the places when the context's last work is done.
/// Each context is who pays for it, whether it retires, and whether it has such a place.
pub fn window_comes_back(ctxs: impl IntoIterator<Item = (u64, bool, bool)>, payer: u64) -> bool {
    payer != 0 && ctxs.into_iter().any(|(whose, retiring, place)| whose == payer && retiring && place)
}

/// The span one compositor's fixed device-context ids lie in: each is
/// `ctx_base` and an offset below this.
pub const CTX_BAND: u32 = 0x1000;

/// Where a compositor's fixed device-context ids start: 0, or, past what an
/// earlier compositor left in use (`first`, lictor's `First::context`), the next
/// multiple of `CTX_BAND`, so an offset reads the same in every id.
pub fn ctx_base(first: u32) -> u32 {
    if first <= 1 { 0 } else { first.next_multiple_of(CTX_BAND) }
}

/// What a sequence that is incremented before each use starts at, so that its
/// first id is `usual + 1`, or `first` where that is higher.
pub fn seq_base(usual: u32, first: u32) -> u32 {
    usual.max(first.saturating_sub(1))
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn a_compositor_with_nothing_left_behind_starts_where_the_first_one_does() {
        assert_eq!((ctx_base(0), ctx_base(1)), (0, 0));
        assert_eq!((seq_base(0x40, 0), seq_base(0x40, 1), seq_base(0, 0)), (0x40, 0x40, 0));
        assert_eq!(seq_base(0x40, 0x41), 0x40, "a leftover below the usual start is in no one's way");
    }

    #[test]
    fn every_id_a_compositor_uses_lies_past_what_an_earlier_one_left() {
        for first in [2, 9, 0x101, 0x486, CTX_BAND - 1, CTX_BAND, CTX_BAND + 1, 0x1101, 1 << 30] {
            let base = ctx_base(first);
            assert!(base + 1 >= first, "the lowest id, at {first:#x}");
            assert_eq!(base % CTX_BAND, 0);
            assert!(base < first + CTX_BAND, "and no further than it must, at {first:#x}");
        }
        assert_eq!(seq_base(0x40, 0x47) + 1, 0x47);
        assert_eq!(next_ctx_pub(seq_base(0, 3), |_| false), 3);
    }

    #[test]
    fn a_client_waits_for_the_slot_its_own_stalled_create_holds() {
        let asker = [None, Some(7), Some(8), Some(9)];
        let owed = [true, true, true, false];
        assert!(waits_for_its_own(&owed, &asker, 7));
        assert!(waits_for_its_own(&owed, &asker, 8));
        assert!(!waits_for_its_own(&owed, &asker, 9), "its destroy has run");
        assert!(!waits_for_its_own(&owed, &asker, 1), "another client's slots are no reason");
        assert!(!waits_for_its_own(&[false; 4], &asker, 7));
    }

    #[test]
    fn a_program_waits_for_the_window_only_beside_a_context_of_its_own_that_goes_with_a_place() {
        let goes = (7, true, true);
        assert!(window_comes_back([(7, false, true), goes], 7));
        for beside in [(8, true, true), (7, false, true), (7, true, false)] {
            assert!(!window_comes_back([beside], 7), "{beside:?} brings nothing back to it");
            assert!(window_comes_back([beside, goes], 7));
        }
        assert!(!window_comes_back([(0, true, true)], 0), "the compositor's own are nobody's share");
        assert!(!window_comes_back([], 7));
    }

    #[test]
    fn the_sequence_counts_up_and_skips_zero_at_the_wrap() {
        assert_eq!(next_ctx_pub(0, |_| false), 1);
        assert_eq!(next_ctx_pub(41, |_| false), 42);
        assert_eq!(next_ctx_pub(u32::MAX, |_| false), 1);
    }

    #[test]
    fn a_held_pub_is_never_reissued_even_across_the_wrap() {
        let held = [1u32, 2, 5];
        let h = |p: u32| held.contains(&p);
        assert_eq!(next_ctx_pub(u32::MAX, h), 3, "0, 1 and 2 are skipped");
        assert_eq!(next_ctx_pub(4, h), 6);
        assert_eq!(next_ctx_pub(u32::MAX - 1, |p| p == u32::MAX), 1);
    }
}
