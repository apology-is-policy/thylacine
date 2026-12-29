//! CM4 board owner and Warden's private EMC1 protocol.
//! No I/O. See BOARD-STORAGE-DESIGN section 11. Only a fresh pipe
//! from the trusted owner establishes the origin of these bytes.
#![no_std]

const CLOCK_STATE: u32 = 0x30001;
const MEASURED_HZ: u32 = 0x30047;
const GPIO_CONFIG: u32 = 0x30043;
const GPIO_STATE: u32 = 0x30041;
const EMMC2: u32 = 12;
const SELECT: u32 = 128 + 4;
const OK: u32 = 0x8000_0000;
const R8: u32 = OK | 8;
const R20: u32 = OK | 20;

// Little-endian property words. Copy into a dedicated, aligned buffer.
// Each request code is zero. Buffer capacities include the return fields.
#[rustfmt::skip]
pub const QUERY: [u32; 26] = [
    104, 0,
    CLOCK_STATE, 8, 0, EMMC2, 0,
    MEASURED_HZ, 8, 0, EMMC2, 0,
    GPIO_CONFIG, 20, 0, SELECT, 0, 0, 0, 0,
    GPIO_STATE, 8, 0, SELECT, 0,
    0,
];

const MV: u32 = 3300;
pub const CONTROLLER: u32 = 0xfe34_0000;
// One profile for the proposed read experiment. Matching these values
// cannot establish the electrical or firmware prerequisites for using it.
pub const PROFILE: ClockBounds = ClockBounds {
    min_hz: 71_000_000,
    max_hz: 140_000_000,
};
pub const SIZE: usize = 16;

#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct Observation {
    measured_hz: u32,
    io_mv: u32,
}

/// A guarantee from the board owner for the entire access lifetime.
/// The property reply alone cannot supply either bound.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub struct ClockBounds {
    pub min_hz: u32,
    pub max_hz: u32,
}

impl ClockBounds {
    fn admits(self, measured: u32) -> bool {
        if !(self.min_hz..=self.max_hz).contains(&measured)
            || !(200_000..=818_400_000).contains(&self.max_hz)
        {
            return false;
        }
        // Mirror the host's identification divider in sdhci::Input.
        // Later speed limits only reduce the divider. Card::put bases
        // its slow-clock delay on the lower endpoint at each step.
        let div = if self.max_hz <= 400_000 {
            1
        } else {
            2 * self.max_hz.div_ceil(800_000)
        };
        self.min_hz >= 200_000 * div
    }
}

/// Independent evidence required from the board owner. Seeing the
/// selector low says nothing about a preceding card power cycle.
#[derive(Clone, Copy, Debug, Eq, PartialEq)]
pub enum SlotState {
    Unknown,
    ResetAndSettled3v3,
}

impl Observation {
    /// Decode a CPU-owned copy after matching the property transaction.
    /// The expander reports status in place of each GPIO number. The live
    /// high selector is a valid observation, ineligible for a 3.3 V boot.
    #[rustfmt::skip]
    pub fn from_reply(words: &[u32]) -> Option<Self> {
        match words {
            [
                104, OK,
                CLOCK_STATE, 8, R8, EMMC2, 1,
                MEASURED_HZ, 8, R8, EMMC2, hz,
                GPIO_CONFIG, 20, R20, 0, 1, 0, _, _,
                GPIO_STATE, 8, R8, 0, level @ 0..=1,
                0,
            ] if (200_000..=818_400_000).contains(hz) => Some(Self {
                measured_hz: *hz,
                io_mv: if *level == 0 { MV } else { 1800 },
            }),
            _ => None,
        }
    }

    pub fn measured_hz(self) -> u32 {
        self.measured_hz
    }

    pub fn io_mv(self) -> u32 {
        self.io_mv
    }

    /// The private pipe identifies the provider. The caller must
    /// establish slot state and maintained bounds outside the reply.
    pub fn record(
        self,
        controller_pa: u64,
        state: SlotState,
        held: Option<ClockBounds>,
    ) -> Option<[u8; SIZE]> {
        if controller_pa != u64::from(CONTROLLER)
            || state != SlotState::ResetAndSettled3v3
            || self.io_mv != MV
            || held != Some(PROFILE)
            || !PROFILE.admits(self.measured_hz)
        {
            return None;
        }
        Some(record_bytes())
    }
}

// EMC1 names the ceiling. Exactly one agreed interval may have that
// ceiling. A second floor for the same ceiling needs a new contract.
fn record_bytes() -> [u8; SIZE] {
    let mut bytes = [0; SIZE];
    bytes[..4].copy_from_slice(b"EMC1");
    bytes[4..8].copy_from_slice(&CONTROLLER.to_le_bytes());
    bytes[8..12].copy_from_slice(&PROFILE.max_hz.to_le_bytes());
    bytes[12..].copy_from_slice(&MV.to_le_bytes());
    bytes
}

/// One fresh instance per spawn. Feed a bounded read per readable poll.
/// Discard on timeout, child failure or read error. Only EOF calls finish.
#[derive(Default)]
pub struct Receiver {
    bytes: [u8; SIZE],
    used: usize,
}

impl Receiver {
    /// A trailing byte poisons the entire transfer, even across reads.
    pub fn feed(&mut self, data: &[u8]) -> bool {
        if self.used > SIZE || data.len() > SIZE - self.used {
            self.used = SIZE + 1;
            return false;
        }
        let end = self.used + data.len();
        self.bytes[self.used..end].copy_from_slice(data);
        self.used = end;
        true
    }

    /// Always return the complete read-only suffix after the grant.
    /// All RAM comparisons must pass it intact. Only the separate
    /// qemu-owner-card rehearsal explicitly selects the two writable
    /// arguments after checking this record and the login profile.
    pub fn finish(self, expected_pa: u64) -> Option<[&'static str; 3]> {
        if self.used != SIZE || expected_pa != u64::from(CONTROLLER) || self.bytes != record_bytes()
        {
            return None;
        }
        Some([
            "emmc2-hz=71000000-140000000",
            "emmc2-io-mv=3300",
            "read-only",
        ])
    }
}

#[cfg(test)]
extern crate std;

#[cfg(test)]
mod tests {
    use super::*;
    use std::{format, vec::Vec};

    // Synthetic response, kept independent of the request constants.
    #[rustfmt::skip]
    fn response(hz: u32) -> [u32; 26] {
        [
            104, 0x80000000,
            0x30001, 8, 0x80000008, 12, 1,
            0x30047, 8, 0x80000008, 12, hz,
            0x30043, 20, 0x80000014, 0, 1, 0, 0, 0,
            0x30041, 8, 0x80000008, 0, 0,
            0,
        ]
    }

    const BASE: u64 = 0xfe34_0000;

    const SETTLED: SlotState = SlotState::ResetAndSettled3v3;

    fn receive(b: &[u8]) -> Option<[&'static str; 3]> {
        let mut r = Receiver::default();
        r.feed(b);
        r.finish(BASE)
    }

    fn low(measured: u32) -> Observation {
        Observation::from_reply(&response(measured)).unwrap()
    }

    #[test]
    fn operator_reply_and_low_selector_control() {
        let mut live = response(99_997_560);
        live[24] = 1;
        let high = Observation::from_reply(&live).unwrap();
        assert_eq!((high.measured_hz(), high.io_mv()), (99_997_560, 1800));
        assert!(high.record(BASE, SETTLED, Some(PROFILE)).is_none());
        let obs = low(99_997_560);
        assert!(obs
            .record(BASE, SlotState::Unknown, Some(PROFILE))
            .is_none());
        assert!(obs.record(BASE, SETTLED, None).is_none());
        for bounds in [
            ClockBounds {
                min_hz: 99_997_560,
                max_hz: 100_000_003,
            },
            ClockBounds {
                min_hz: 70_000_000,
                ..PROFILE
            },
            ClockBounds {
                max_hz: 139_999_999,
                ..PROFILE
            },
        ] {
            // Even plausible measurements and a different admissible
            // floor under the same ceiling cannot name this profile.
            assert!(bounds.admits(obs.measured_hz));
            assert!(obs.record(BASE, SETTLED, Some(bounds)).is_none());
        }
    }

    #[test]
    fn controller_identity_is_checked_without_narrowing() {
        let obs = low(100_000_000);
        let b = obs.record(BASE, SETTLED, Some(PROFILE)).unwrap();
        for other in [BASE + 4096, BASE + (1u64 << 32)] {
            assert!(obs.record(other, SETTLED, Some(PROFILE)).is_none());
            let mut r = Receiver::default();
            assert!(r.feed(&b));
            assert!(r.finish(other).is_none());
        }
    }

    #[test]
    fn refuse_bad_bounds_and_measurements() {
        for (min_hz, max_hz, measured) in [
            (0, 400_000, 200_000),
            (400_001, 400_000, 400_000),
            (200_000, 400_000, 400_001),
            (200_001, 400_000, 200_000),
            (70_708_953, 141_417_905, 99_997_560),
            (99_997_560, 200_000_000, 99_997_560),
            (99_997_560, u32::MAX, 99_997_560),
        ] {
            assert!(!ClockBounds { min_hz, max_hz }.admits(measured));
        }
        for hz in [70_999_999, 140_000_001] {
            assert!(low(hz).record(BASE, SETTLED, Some(PROFILE)).is_none());
        }
        for hz in [0, 199_999, 818_400_001, u32::MAX] {
            assert!(Observation::from_reply(&response(hz)).is_none());
        }
    }

    #[test]
    fn each_identification_divider_checks_both_edges() {
        for half in 1..=1023 {
            let max_hz = half * 800_000;
            let min_hz = half * 400_000;
            for upper in [(max_hz - 799_999).max(400_001), max_hz] {
                let good = ClockBounds {
                    min_hz,
                    max_hz: upper,
                };
                assert!(good.admits(upper));
                assert!(good.admits(min_hz));
                assert!(!ClockBounds {
                    min_hz: min_hz - 1,
                    ..good
                }
                .admits(upper));
            }
        }
        assert!(ClockBounds {
            min_hz: 200_000,
            max_hz: 400_000
        }
        .admits(200_000));
    }

    #[test]
    fn four_gets() {
        let mut request = response(0);
        for i in [1, 4, 6, 9, 14, 16, 22] {
            request[i] = 0;
        }
        request[15] = 132;
        request[23] = 132;
        assert_eq!(QUERY, request);
        assert!(Observation::from_reply(&QUERY).is_none());
    }

    #[test]
    fn every_split_at_both_limits() {
        for hz in [71_000_000, 99_997_560, 100_000_003, 140_000_000] {
            let b = low(hz).record(BASE, SETTLED, Some(PROFILE)).unwrap();
            assert_eq!(&b[..8], b"EMC1\x00\x00\x34\xfe");
            assert_eq!(&b[8..12], &140_000_000u32.to_le_bytes());
            assert_eq!(&b[12..], &[0xe4, 0x0c, 0, 0]);
            for i in 0..=SIZE {
                let mut r = Receiver::default();
                assert!(r.feed(&b[..i]));
                assert!(r.feed(&b[i..]));
                let [rate, voltage, mode] = r.finish(BASE).unwrap();
                assert_eq!(
                    rate,
                    format!("emmc2-hz={}-{}", PROFILE.min_hz, PROFILE.max_hz)
                );
                assert_eq!(voltage, "emmc2-io-mv=3300");
                assert_eq!(mode, "read-only");
            }
        }
    }

    #[test]
    fn a_different_valid_clock_is_not_this_profile() {
        let mut b = record_bytes();
        for hz in [
            99_997_560u32,
            100_000_000,
            139_999_999,
            140_000_001,
            818_400_000,
        ] {
            b[8..12].copy_from_slice(&hz.to_le_bytes());
            assert!(receive(&b).is_none());
        }
    }

    #[test]
    fn strict_reply_shape_and_selector() {
        let good = response(100_000_000);
        for n in 0..good.len() {
            assert!(Observation::from_reply(&good[..n]).is_none());
        }
        let mut long = Vec::from(good);
        long.push(0);
        assert!(Observation::from_reply(&long).is_none());
        for i in 0..good.len() {
            if matches!(i, 11 | 18 | 19) {
                continue;
            }
            for bad in [good[i] ^ 1, good[i] ^ OK, 0, 3, 51, 132, u32::MAX] {
                if bad != good[i] && (i != 24 || bad != 1) {
                    let mut reply = good;
                    reply[i] = bad;
                    assert!(Observation::from_reply(&reply).is_none(), "{i} = {bad:#x}");
                }
            }
        }
    }

    #[test]
    fn reject_partial_extra_stale_shape_or_wrong_voltage() {
        let b = low(100_000_000)
            .record(BASE, SETTLED, Some(PROFILE))
            .unwrap();
        for n in 0..SIZE {
            assert!(receive(&b[..n]).is_none());
        }
        for i in 0..SIZE {
            let mut bad = b;
            bad[i] ^= 1;
            assert!(receive(&bad).is_none());
        }
        let mut low = b;
        low[12..].copy_from_slice(&1800u32.to_le_bytes());
        assert!(receive(&low).is_none());
        let mut r = Receiver::default();
        for byte in b {
            assert!(r.feed(&[byte]));
        }
        assert!(!r.feed(&[0]));
        assert!(!r.feed(&[]));
        assert!(r.finish(BASE).is_none());
        assert!(receive(&[b, b].concat()).is_none());
    }
}
