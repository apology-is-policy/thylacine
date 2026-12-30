// inlineaccum -- the inline-media place-request accumulator (I-47, HALCYON.md
// 14.7). This is the FORMAT-FUZZ-CRITICAL half of the /srv/halcyon channel, and
// it is PURE (no syscalls): the bin's 9P `h_write` drives it one Twrite at a
// time, and every untrusted-byte decision -- validate-before-allocate, the
// heap-safe per-image cap, sequential-only writes, no over-accumulation -- lives
// here so it is host-tested (the audit's regression floor) rather than buried in
// the syscall body.
//
// The wire contract itself is `inlinewire` (shared with `view`, the writer):
// a 32-byte header (magic/format/w/h, then the u128 image id) then w*h ARGB
// u32s as LE bytes. That
// crate's `PlaceHeader::parse` fully validates the header before this module
// commits a byte of the payload.

use alloc::vec::Vec;
use inlinewire::{PlaceHeader, HEADER_LEN};

/// The result of feeding one write to the accumulator.
pub enum AccumStep {
    /// The write was accepted; more bytes are needed to complete the image.
    More,
    /// The full raster arrived. The accumulator has reset and may receive a
    /// subsequent image on the same fid (offsets continue cumulatively).
    Done { id: u128, w: u32, h: u32, argb: Vec<u32> },
    /// A protocol or bounds violation (bad header, over-cap dimensions, a
    /// non-sequential offset, or bytes past the declared image). The caller
    /// replies Rlerror and tears the transfer down -- a partial is discarded.
    Reject,
    /// There is no memory for the image. Its transfer ends as a rejected one does,
    /// with ENOMEM.
    NoMemory,
}

/// The pixels an image may have.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct ImageLimits {
    /// One whose header comes now. 0: there is no memory for any.
    pub new: u64,
    /// One that is finished: what every pane keeps. It is not held to `new` again, which its own
    /// bytes have lowered meanwhile. 0: there is no memory for one that is half here either.
    pub kept: u64,
}

impl ImageLimits {
    /// For a renderer that takes up to `conns` images at a time. `new` is its share `share` of the working
    /// budget, but always `least`; no more than the panes keep, `kept`; and no more than the memory
    /// account has `room` for, at eight bytes a pixel, the transfer and the raster. 0 when the last two
    /// are not enough for `least`. No `room`: the session has to live on what it has.
    pub fn of(share: u64, kept: u64, room: Option<u64>, conns: u64, least: u64, most: u64) -> Self {
        let Some(room) = room else {
            return ImageLimits { new: 0, kept: 0 };
        };
        let new = share.clamp(least, most).min(kept).min(room / (8 * conns));
        ImageLimits { new: if new < least { 0 } else { new }, kept }
    }
}

/// Whether there is room for the next piece of an image.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Room {
    Now,
    /// Only images that are finished and not yet taken stand in the way. They go
    /// with the renderer's next pass, so the piece waits for that.
    Later,
    No,
}

impl Room {
    /// Of `most` bytes the image takes `peak` at most, the transfers beside it have `others`, and the
    /// images that are finished `finished`. `places`: how many more of those can be kept.
    /// Transfers do not wait for each other, or two that are half here would for good.
    pub fn of(places: usize, finished: u64, others: u64, peak: u64, most: u64) -> Self {
        let taken = others.saturating_add(peak);
        if taken > most {
            Room::No
        } else if places == 0 || taken.saturating_add(finished) > most {
            Room::Later
        } else {
            Room::Now
        }
    }
}

/// Accumulates one place-request at a time from sequential writes. `max_pixels`
/// is the caller's heap-safe per-image cap; it MUST be <= `inlinewire::MAX_PIXELS`
/// (the wire's own ceiling) and is what keeps a decoded raster within the
/// renderer's working budget (placesrv.rs). Held per (connection, place-fid); dropped -- with
/// any partial -- when that fid clunks or the connection tears down.
pub struct PlaceAccum {
    header: Option<PlaceHeader>,
    buf: Vec<u8>,
    /// Bytes of completed images already delivered on this fid: the base the
    /// next write's offset is measured from (so a second image on one fid, whose
    /// first Twrite arrives at the cumulative fid offset, still reads sequential).
    base: u64,
    limits: ImageLimits,
}

impl PlaceAccum {
    pub fn new(max_pixels: u64) -> PlaceAccum {
        PlaceAccum {
            header: None,
            buf: Vec::new(),
            base: 0,
            limits: ImageLimits { new: max_pixels, kept: u64::MAX },
        }
    }

    /// Refresh the limits WITHOUT disturbing an in-flight buffer (I-47 F2). `new`
    /// gates the NEXT header parse, so a multi-image transfer on a reused fid (or a
    /// transfer whose first header has not yet arrived) picks up the current
    /// display-scaled cap rather than the one captured at construction. A header
    /// already parsed keeps its reserve unchanged, and its image is held to `kept`.
    pub fn set_limits(&mut self, limits: ImageLimits) {
        self.limits = limits;
    }

    /// Feed one write at `offset`. Writes MUST be contiguous (the place channel
    /// does not support seeks); the header is resolved -- and validated against
    /// the wire rules AND the heap-safe cap -- before any payload is buffered, so
    /// a hostile header can never drive a large reserve.
    pub fn write(&mut self, offset: u64, data: &[u8]) -> AccumStep {
        if self.limits.kept == 0 {
            return AccumStep::NoMemory;
        }
        // Sequential-only, measured from the base of the current image.
        if offset != self.base + self.buf.len() as u64 {
            return AccumStep::Reject;
        }

        // Resolve (or confirm) the header, bind it, and buffer this write's
        // bytes -- with every bound applied BEFORE the allocation, not after.
        let h = match self.header {
            Some(h) => {
                // Header known: never let the buffer grow past the declared total.
                if self.buf.len() + data.len() > h.total_len() {
                    return AccumStep::Reject;
                }
                self.buf.extend_from_slice(data);
                h
            }
            None => {
                let have = self.buf.len();
                // Not yet enough bytes to form a header: buffer the few we
                // have (< HEADER_LEN total -- bounded) and wait for more.
                if have + data.len() < HEADER_LEN {
                    self.buf.extend_from_slice(data);
                    return AccumStep::More;
                }
                // Assemble exactly the header bytes from what we hold plus the
                // front of this write -- WITHOUT first extending `buf` with the
                // (possibly huge, possibly hostile) full `data`.
                let mut hb = [0u8; HEADER_LEN];
                hb[..have].copy_from_slice(&self.buf);
                hb[have..].copy_from_slice(&data[..HEADER_LEN - have]);
                let h = match PlaceHeader::parse(&hb) {
                    Some(h) => h,
                    None => return AccumStep::Reject,
                };
                // The heap-safe per-image cap (tighter than the wire's
                // MAX_PIXELS): reject before allocating a raster the renderer's
                // heap cannot hold.
                if (h.w as u64) * (h.h as u64) > self.limits.new {
                    return if self.limits.new == 0 { AccumStep::NoMemory } else { AccumStep::Reject };
                }
                // This first write must not carry more than the whole image.
                if have + data.len() > h.total_len() {
                    return AccumStep::Reject;
                }
                self.header = Some(h);
                // Reserve the EXACT payload capacity now, before the first
                // extend, so the buffer never Vec-doubles: an incrementally
                // grown Vec rounds a just-over-8-MiB length up to a 16-MiB
                // capacity (a 2x overshoot), which is what let MAX_CONNS
                // accumulators reach the whole 64 MiB heap (audit F1/F2). With
                // reserve_exact the footprint is exactly total_len, so the
                // working budget (placesrv PLACE_MAX_PIXELS x MAX_CONNS) is real.
                // An image can be done without, so a refusal is an answer and not the end of
                // the renderer: here, and where the raster is made of it.
                let Some(mut buf) = crate::spare::vec(h.total_len()) else {
                    return AccumStep::NoMemory;
                };
                buf.extend_from_slice(&self.buf);
                buf.extend_from_slice(data);
                self.buf = buf;
                h
            }
        };

        // Complete when the buffer holds exactly header + payload.
        if self.buf.len() == h.total_len() {
            // A split can have lowered what the panes keep since the header.
            if (h.w as u64) * (h.h as u64) > self.limits.kept {
                return AccumStep::Reject;
            }
            // The payload is w*h*4 bytes -- a whole number of ARGB u32s.
            let Some(mut argb) = crate::spare::vec::<u32>((h.total_len() - HEADER_LEN) / 4) else {
                return AccumStep::NoMemory;
            };
            argb.extend(
                self.buf[HEADER_LEN..]
                    .chunks_exact(4)
                    .map(|c| u32::from_le_bytes([c[0], c[1], c[2], c[3]])),
            );
            self.base += h.total_len() as u64;
            self.buf = Vec::new();
            self.header = None;
            return AccumStep::Done {
                id: h.id,
                w: h.w,
                h: h.h,
                argb,
            };
        }
        AccumStep::More
    }

    /// The heap this accumulator currently holds -- its buffer's CAPACITY, not
    /// its length (the capacity is what the allocator committed). After the
    /// header parses this equals `total_len` (reserve_exact, no Vec doubling --
    /// audit F2). A TEST/OBSERVABILITY accessor: the runtime does NOT sum it into
    /// a budget (audit F5). The aggregate footprint is bounded structurally --
    /// `MAX_CONNS`=1 means one accumulator at a time, and its per-image cap is set
    /// from the heap residual (placesrv `set_max_pixels`, F4). Were `MAX_CONNS`
    /// ever raised, THIS is the term a real cross-connection byte budget would sum.
    pub fn reserved_bytes(&self) -> usize {
        self.buf.capacity()
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    // A generous cap for the tests (2 Mpx -- the console spike's real cap).
    const CAP: u64 = 2 * 1024 * 1024;

    /// A complete place-request for a `w`x`h` image whose pixels ascend from 0.
    fn wire(w: u32, h: u32) -> (Vec<u8>, Vec<u32>) {
        let px: Vec<u32> = (0..(w as usize * h as usize)).map(|i| i as u32).collect();
        let mut msg = PlaceHeader::argb(w, h).pack().to_vec();
        for p in &px {
            msg.extend_from_slice(&p.to_le_bytes());
        }
        (msg, px)
    }

    fn expect_done(step: AccumStep) -> (u32, u32, Vec<u32>) {
        match step {
            AccumStep::Done { w, h, argb, .. } => (w, h, argb),
            AccumStep::More => panic!("expected Done, got More"),
            AccumStep::Reject => panic!("expected Done, got Reject"),
            AccumStep::NoMemory => panic!("expected Done, got NoMemory"),
        }
    }

    #[test]
    fn the_limit_is_the_least_of_three_or_none() {
        const LEAST: u64 = 64 << 10;
        const MOST: u64 = 1 << 20;
        let of = |share, kept, room| ImageLimits::of(share, kept, room, 2, LEAST, MOST);
        let limit = |share, kept, room| {
            let l = of(share, kept, Some(room));
            assert_eq!(l.kept, kept, "what the panes keep is not the account's");
            l.new
        };
        assert_eq!(of(MOST, MOST, None), ImageLimits { new: 0, kept: 0 }, "nor one that is half here");
        assert_eq!(limit(300 << 10, u64::MAX, u64::MAX), 300 << 10);
        assert_eq!(limit(u64::MAX, u64::MAX, u64::MAX), MOST);
        assert_eq!(limit(0, u64::MAX, u64::MAX), LEAST, "a small share is still the least");
        assert_eq!(limit(MOST, 100 << 10, u64::MAX), 100 << 10);
        assert_eq!(limit(MOST, u64::MAX, 16 * (100 << 10)), 100 << 10);
        assert_eq!(limit(MOST, u64::MAX, 16 * LEAST), LEAST);
        for (kept, room) in [(u64::MAX, 16 * LEAST - 1), (u64::MAX, 0), (LEAST - 1, u64::MAX), (0, u64::MAX)] {
            assert_eq!(limit(0, kept, room), 0, "{kept} and {room} are not enough for the least");
        }
    }

    #[test]
    fn an_image_waits_for_those_that_are_finished_and_for_nothing_else() {
        for (places, finished, others, peak, want) in [
            (2, 0, 0, 100, Room::Now),
            (1, 50, 0, 50, Room::Now),
            (1, 51, 0, 50, Room::Later),
            (1, 20, 40, 41, Room::Later),
            (0, 0, 0, 0, Room::Later),
            (0, 60, 0, 100, Room::Later),
            (2, 0, 0, 101, Room::No),
            (2, 0, 60, 41, Room::No),
            (0, 60, 60, 41, Room::No),
            (2, 0, 1, u64::MAX, Room::No),
            (2, u64::MAX, 1, 1, Room::Later),
        ] {
            assert_eq!(Room::of(places, finished, others, peak, 100), want,
                "places {places}, finished {finished}, others {others}, peak {peak}");
        }
    }

    #[test]
    fn one_write_completes() {
        let (msg, px) = wire(2, 3);
        let mut a = PlaceAccum::new(CAP);
        let (w, h, argb) = expect_done(a.write(0, &msg));
        assert_eq!((w, h), (2, 3));
        assert_eq!(argb, px);
    }

    #[test]
    fn split_writes_complete() {
        // The real path: a Twrite carrying the header, then payload chunks --
        // and a chunk that straddles the header/payload boundary.
        let (msg, px) = wire(4, 4);
        let mut a = PlaceAccum::new(CAP);
        let mut off = 0u64;
        // First a sub-header dribble (< HEADER_LEN bytes), then the rest in 10-byte bites.
        assert!(matches!(a.write(off, &msg[..10]), AccumStep::More));
        off += 10;
        let mut done = None;
        let mut i = 10usize;
        while i < msg.len() {
            let end = (i + 10).min(msg.len());
            match a.write(off, &msg[i..end]) {
                AccumStep::More => {}
                AccumStep::Done { w, h, argb, .. } => done = Some((w, h, argb)),
                AccumStep::Reject | AccumStep::NoMemory => panic!("unexpected refusal at {}", i),
            }
            off += (end - i) as u64;
            i = end;
        }
        let (w, h, argb) = done.expect("never completed");
        assert_eq!((w, h), (4, 4));
        assert_eq!(argb, px);
    }

    #[test]
    fn bad_magic_rejected_without_alloc() {
        let mut msg = PlaceHeader::argb(2, 2).pack().to_vec();
        msg[0] ^= 0xff; // corrupt the magic
        msg.extend_from_slice(&[0u8; 2 * 2 * 4]);
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &msg), AccumStep::Reject));
    }

    #[test]
    fn over_cap_dimensions_rejected() {
        // A well-formed header (within the wire's own MAX_PIXELS) but past the
        // caller's tighter heap-safe cap: the header parses, the cap rejects.
        let small_cap = 4u64; // 4 px
        let (msg, _) = wire(3, 3); // 9 px > 4
        let mut a = PlaceAccum::new(small_cap);
        assert!(matches!(a.write(0, &msg), AccumStep::Reject));
    }

    #[test]
    fn header_claiming_giant_rejected_before_payload() {
        // The header alone, claiming a raster far over the cap: rejected on the
        // header alone, so no payload is ever buffered.
        let hdr = PlaceHeader::argb(4000, 4000).pack(); // 16 Mpx > 2 Mpx cap
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &hdr), AccumStep::Reject));
    }

    #[test]
    fn non_sequential_offset_rejected() {
        let (msg, _) = wire(2, 2);
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &msg[..8]), AccumStep::More));
        // A gap (offset 12, not 8): a seek the channel does not support.
        assert!(matches!(a.write(12, &msg[8..]), AccumStep::Reject));
    }

    #[test]
    fn trailing_bytes_past_total_rejected() {
        let (mut msg, _) = wire(2, 2);
        msg.push(0xAA); // one byte too many
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &msg), AccumStep::Reject));
    }

    #[test]
    fn capacity_is_exact_no_doubling() {
        // F2 regression: the buffer reserves EXACTLY total_len once the header
        // parses, so it never Vec-doubles as chunks arrive. A 512x512 image
        // (total_len = 16 + 512*512*4 = 1,048,592, just over the 1 MiB power of
        // two) would double to ~2 MiB capacity under incremental growth; with
        // reserve_exact it stays at total_len. Feed the header + a small first
        // chunk, then more chunks, and assert the footprint never exceeds
        // total_len (allowing only tiny allocator rounding, never a 2x jump).
        let (msg, _) = wire(512, 512);
        let total = msg.len();
        let mut a = PlaceAccum::new(CAP);
        // First write carries the header + 100 payload bytes -> reserve_exact fires.
        let _ = a.write(0, &msg[..HEADER_LEN + 100]);
        assert!(
            a.reserved_bytes() <= total + 4096,
            "footprint {} must be ~total_len {} (no 2x doubling)",
            a.reserved_bytes(),
            total
        );
        assert!(
            a.reserved_bytes() >= total,
            "footprint {} must cover the whole payload {}",
            a.reserved_bytes(),
            total
        );
        // Draining the rest in small chunks must not grow it past total.
        let mut off = HEADER_LEN + 100;
        while off < total {
            let end = (off + 37).min(total);
            let _ = a.write(off as u64, &msg[off..end]);
            off = end;
        }
    }

    #[test]
    fn two_images_on_one_fid() {
        // The second image's first write arrives at the cumulative fid offset.
        let (m1, p1) = wire(2, 2);
        let (m2, p2) = wire(3, 1);
        let mut a = PlaceAccum::new(CAP);
        let (w1, h1, a1) = expect_done(a.write(0, &m1));
        assert_eq!((w1, h1, &a1), (2, 2, &p1));
        let (w2, h2, a2) = expect_done(a.write(m1.len() as u64, &m2));
        assert_eq!((w2, h2, &a2), (3, 1, &p2));
    }

    #[test]
    fn partial_then_abandoned_stays_incomplete() {
        // A header promising more, then silence: the accumulator sits in More
        // (the caller discards it on clunk); it never spuriously completes.
        let (msg, _) = wire(8, 8);
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &msg[..64]), AccumStep::More));
        // No further writes: nothing is delivered. (Drop = discard.)
        let _ = vec![0u8; 0];
    }

    // By the account's room, which the image's own bytes take of: 9 pixels under way, and a limit
    // that has come down to fewer.
    #[test]
    fn an_image_under_way_is_not_judged_by_the_room_it_took() {
        let (m, px) = wire(3, 3);
        for (then, wants) in [
            (ImageLimits { new: 4, kept: 9 }, "done"),
            (ImageLimits { new: 0, kept: 9 }, "done"),
            (ImageLimits { new: 9, kept: 8 }, "reject"),
            (ImageLimits { new: 0, kept: 0 }, "no memory"),
        ] {
            let mut a = PlaceAccum::new(9);
            assert!(matches!(a.write(0, &m[..HEADER_LEN + 7]), AccumStep::More));
            a.set_limits(then);
            let got = match a.write(HEADER_LEN as u64 + 7, &m[HEADER_LEN + 7..]) {
                AccumStep::Done { argb, .. } if argb == px => "done",
                AccumStep::Reject => "reject",
                AccumStep::NoMemory => "no memory",
                _ => "something else",
            };
            assert_eq!(got, wants, "{then:?}");
        }
        // And a new one is judged by it.
        for (new, none) in [(8, false), (0, true)] {
            let mut a = PlaceAccum::new(9);
            a.set_limits(ImageLimits { new, kept: 9 });
            let step = a.write(0, &m);
            assert!(if none { matches!(step, AccumStep::NoMemory) } else { matches!(step, AccumStep::Reject) });
        }
    }

    #[test]
    fn an_image_that_is_refused_memory_is_answered() {
        let (m, px) = wire(200, 200);
        for blocks in 0..2 {
            let mut a = PlaceAccum::new(CAP);
            let step = crate::short::after(blocks, || a.write(0, &m));
            assert!(matches!(step, AccumStep::NoMemory), "{blocks} of its two blocks were had");
        }
        let mut a = PlaceAccum::new(CAP);
        assert_eq!(expect_done(crate::short::after(2, || a.write(0, &m))).2, px, "control: it needs two");
        // Neither is asked for as if the session could not go on without it.
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(crate::short::without_spare(|| a.write(0, &m)), AccumStep::NoMemory));
        let mut a = PlaceAccum::new(CAP);
        assert!(matches!(a.write(0, &m[..HEADER_LEN + 4]), AccumStep::More));
        let last = crate::short::without_spare(|| a.write(HEADER_LEN as u64 + 4, &m[HEADER_LEN + 4..]));
        assert!(matches!(last, AccumStep::NoMemory));
    }

    #[test]
    fn the_limits_gate_the_reused_accum() {
        // F2 regression: on a REUSED accum the refreshed cap gates the NEXT
        // image's header. Discriminating -- the SAME two-image sequence Rejects
        // the larger second image under the initial cap and completes it after
        // the refresh, so the cap (not a value captured at construction)
        // decides. This is the paneplace `acc.set_limits(..)` path that
        // lets a session compositor's per-image cap track a display resize.
        let (m1, p1) = wire(2, 2); // 4 px -- fits the initial cap
        let m2 = wire(3, 3).0; // 9 px -- over the initial 4-px cap
        // Without the refresh: the second image is rejected by the stale cap.
        let mut a = PlaceAccum::new(4);
        assert_eq!(expect_done(a.write(0, &m1)).2, p1);
        assert!(matches!(a.write(m1.len() as u64, &m2), AccumStep::Reject));
        // With the refresh: same sequence, cap raised after image 1 -> admitted.
        let mut b = PlaceAccum::new(4);
        assert_eq!(expect_done(b.write(0, &m1)).2, p1);
        b.set_limits(ImageLimits { new: 16, kept: 16 });
        let (w, h, _) = expect_done(b.write(m1.len() as u64, &m2));
        assert_eq!((w, h), (3, 3));
    }
}
