// Caps Lock, which the Mac and the guest each have one of. The Mac says with every key whether its own is on. The
// guest has a key for its own, and lights the keyboard's lamp by it, which QEMU passes on. So the app presses that
// key when the two differ, and they stay together over whatever the app does not see: the Mac's key pressed in
// another program, a guest that starts anew, a machine that was saved.
use std::cell::Cell;
use std::time::{Duration, Instant};

// For this long after a press the lamp may still be as it was before. One that has not followed by then: the press
// was lost, or the guest is busy for longer. So the key is pressed again and given twice as long, and a guest that
// is only late is not pressed back and forth.
const ANSWER: Duration = Duration::from_secs(2);
const LONGEST: Duration = Duration::from_secs(32);
// QEMU_NUM_LOCK_LED and QEMU_CAPS_LOCK_LED, in the `Modifiers` of org.qemu.Display1.Keyboard. A guest that sets its
// lamps has Num Lock's lit from its start on. One that never does is of a system before that, which says nothing of
// its lock.
const NUM_LAMP: u32 = 2;
const CAPS_LAMP: u32 = 4;

#[derive(Clone, Copy)]
struct Press {
    on: bool,
    at: Instant,
    answer: Duration,
}

#[derive(Default)]
pub struct Caps {
    // It keeps its properties up to date by itself, from QEMU's signals.
    keyboard: Option<zbus::Proxy<'static>>,
    // The last press. None: the lamp has followed it and stayed so, or there was none.
    pressed: Cell<Option<Press>>,
}
impl Caps {
    pub fn new(keyboard: Option<zbus::Proxy<'static>>) -> Caps {
        Caps { keyboard, pressed: Cell::new(None) }
    }
    // Whether the guest's key is to be pressed, once, for its lock to be as the Mac's. Whoever asks presses it.
    pub fn differs(&self, on: bool) -> bool {
        self.differs_at(on, self.lamp(), Instant::now())
    }
    // None: nobody says.
    pub fn lamp(&self) -> Option<bool> {
        let lamps = self.keyboard.as_ref()?.cached_property::<u32>("Modifiers");
        said(lamps.ok()??)
    }
    fn differs_at(&self, on: bool, lamp: Option<bool>, now: Instant) -> bool {
        let (guest, answer) = match (self.pressed.get(), lamp) {
            (None, _) => (lamp.unwrap_or(false), ANSWER),
            // With no lamp the presses are counted.
            (Some(last), None) => (last.on, ANSWER),
            (Some(last), Some(lit)) => match now.duration_since(last.at) {
                waited if waited < last.answer => (last.on, last.answer),
                _ if lit != last.on => (lit, LONGEST.min(2 * last.answer)),
                // This may be the answer to the press before it, and its own be still to come.
                waited if waited < 2 * last.answer => (lit, last.answer),
                _ => {
                    self.pressed.set(None);
                    (lit, ANSWER)
                }
            },
        };
        if guest != on {
            self.pressed.set(Some(Press { on, at: now, answer }));
        }
        guest != on
    }
}

fn said(lamps: u32) -> Option<bool> {
    (lamps & NUM_LAMP != 0).then_some(lamps & CAPS_LAMP != 0)
}

#[cfg(test)]
mod tests {
    use super::*;

    // What a guest and its lamp are, and what an answer that comes late does.
    struct Guest {
        lock: bool,
        lamp: bool,
    }
    impl Guest {
        fn key(&mut self, caps: &Caps, mac: bool, at: Instant) -> bool {
            let press = caps.differs_at(mac, Some(self.lamp), at);
            self.lock ^= press;
            press
        }
    }

    #[test]
    fn the_guests_lock_follows_the_macs() {
        let t = Instant::now();
        let ms = |n| t + Duration::from_millis(n);
        let (caps, mut g) = (Caps::default(), Guest { lock: false, lamp: false });
        assert!(!g.key(&caps, false, ms(0)), "both are off");
        assert!(g.key(&caps, true, ms(10)));
        // The lamp is not lit yet, and more is typed.
        for at in [11, 200, 1900] {
            assert!(!g.key(&caps, true, ms(at)), "{at} ms");
        }
        // Off and on again, faster than the lamp follows.
        assert!(g.key(&caps, false, ms(1950)) && g.key(&caps, true, ms(1960)) && g.lock);
        g.lamp = g.lock;
        assert!(!g.key(&caps, true, ms(9000)));
        // The lock was turned while another program had the keys.
        assert!(g.key(&caps, false, ms(20_000)) && !g.lock);
        g.lamp = g.lock;
        assert!(!g.key(&caps, false, ms(90_000)));
    }

    #[test]
    fn a_press_that_was_lost_is_made_again() {
        let t = Instant::now();
        let caps = Caps::default();
        // A guest that is still starting reads no key.
        assert!(caps.differs_at(true, Some(false), t));
        assert!(!caps.differs_at(true, Some(false), t + ANSWER - Duration::from_millis(1)));
        assert!(caps.differs_at(true, Some(false), t + ANSWER), "the lamp never followed");
        // It starts anew, and its lock is off again.
        assert!(!caps.differs_at(true, Some(true), t + 5 * ANSWER));
        assert!(caps.differs_at(true, Some(false), t + 6 * ANSWER));
        // The lamp had followed the press before that and stayed so: this one has no longer than the first had.
        assert!(!caps.differs_at(true, Some(false), t + 7 * ANSWER - Duration::from_millis(1)));
        assert!(caps.differs_at(true, Some(false), t + 7 * ANSWER));
        // One that reads none for minutes is asked now and then, so it is not long until it has the lock once it does.
        let caps = Caps::default();
        let asked: Vec<u64> = (0..200).filter(|s| caps.differs_at(true, Some(false), t + Duration::from_secs(*s))).collect();
        assert_eq!(asked, [0, 2, 6, 14, 30, 62, 94, 126, 158, 190]);
    }

    // A letter each 200 ms with the Mac's lock on, in a guest that does all it is given `lag` later. Whoever took the
    // lamp's lateness for a loss would press the key at each end of the wait, and half of the letters would be small.
    #[test]
    fn a_guest_that_is_late_is_not_pressed_back_and_forth() {
        let t = Instant::now();
        for lag in [0, 300, 1900, 2100, 3000, 6000, 15_000, 40_000] {
            let (caps, mut presses, mut small) = (Caps::default(), Vec::new(), 0);
            for ms in (0..600_000).step_by(200) {
                let lit = presses.iter().filter(|at| **at + lag <= ms).count() % 2 == 1;
                if caps.differs_at(true, Some(lit), t + Duration::from_millis(ms)) {
                    presses.push(ms);
                }
                // It takes the keys in their order, however late.
                small += u64::from(presses.len() % 2 == 0);
            }
            let gaps: Vec<u64> = presses.windows(2).map(|two| two[1] - two[0]).collect();
            if lag < 2000 {
                assert_eq!((presses.len(), small), (1, 0), "{lag} ms");
            } else if lag < 32_000 {
                assert!(presses.len() % 2 == 1 && small * 200 <= 2 * lag, "{lag} ms: {gaps:?}, {small} small");
            } else {
                assert!(gaps[4..].iter().all(|gap| *gap >= 32_000), "{lag} ms: {gaps:?}");
            }
        }
    }

    #[test]
    fn a_guest_that_does_not_light_num_lock_says_nothing_of_its_lock() {
        assert_eq!([0, 1, 4, 5].map(said), [None; 4]);
        assert_eq!([2, 3, 6, 7].map(said), [Some(false), Some(false), Some(true), Some(true)]);
    }

    #[test]
    fn without_a_lamp_the_presses_are_counted() {
        let t = Instant::now();
        let caps = Caps::default();
        let ask = |on, n| caps.differs_at(on, None, t + n * ANSWER);
        assert_eq!([ask(false, 0), ask(true, 1), ask(true, 9), ask(false, 10), ask(false, 30)], [false, true, false, true, false]);
        assert_eq!(caps.lamp(), None);
        // A guest that is up now, and lost the presses before.
        assert!(!caps.differs_at(false, Some(false), t + 31 * ANSWER) && caps.differs_at(true, Some(false), t + 31 * ANSWER));
    }
}
