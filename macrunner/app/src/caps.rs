// Caps Lock, which the Mac and the guest each have one of. The Mac says with every key whether its own is on. The
// guest has a key for its own, and lights the keyboard's lamp by it, which QEMU passes on. So the app presses that
// key when the two differ, and they stay together over whatever the app does not see: the Mac's key pressed in
// another program, a guest that starts anew, a machine that was saved.
use std::cell::Cell;
use std::time::{Duration, Instant};

// For this long after a press the lamp may still be as it was before. A lamp that has not followed by then never
// will: the press was lost, as in a guest that is still starting.
const ANSWER: Duration = Duration::from_secs(2);
// QEMU_CAPS_LOCK_LED, in the `Modifiers` of org.qemu.Display1.Keyboard.
const CAPS_LAMP: u32 = 4;

#[derive(Default)]
pub struct Caps {
    // It keeps its properties up to date by itself, from QEMU's signals.
    keyboard: Option<zbus::Proxy<'static>>,
    pressed: Cell<Option<(bool, Instant)>>,
}
impl Caps {
    pub fn new(keyboard: Option<zbus::Proxy<'static>>) -> Caps {
        Caps { keyboard, pressed: Cell::new(None) }
    }
    // Whether the guest's key is to be pressed, once, for its lock to be as the Mac's. Whoever asks presses it.
    pub fn differs(&self, on: bool) -> bool {
        self.differs_at(on, self.lamp(), Instant::now())
    }
    // None: this QEMU does not say.
    pub fn lamp(&self) -> Option<bool> {
        let lamps = self.keyboard.as_ref()?.cached_property::<u32>("Modifiers");
        Some(lamps.ok()?? & CAPS_LAMP != 0)
    }
    fn differs_at(&self, on: bool, lamp: Option<bool>, now: Instant) -> bool {
        let pressed = self.pressed.get().filter(|(_, at)| lamp.is_none() || now.duration_since(*at) < ANSWER);
        let guest = pressed.map(|(on, _)| on).or(lamp).unwrap_or(false);
        if guest != on {
            self.pressed.set(Some((on, now)));
        }
        guest != on
    }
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
        assert!(!caps.differs_at(true, Some(true), t + 4 * ANSWER));
        assert!(caps.differs_at(true, Some(false), t + 5 * ANSWER));
    }

    #[test]
    fn without_a_lamp_the_presses_are_counted() {
        let t = Instant::now();
        let caps = Caps::default();
        let ask = |on, n| caps.differs_at(on, None, t + n * ANSWER);
        assert_eq!([ask(false, 0), ask(true, 1), ask(true, 9), ask(false, 10), ask(false, 30)], [false, true, false, true, false]);
        assert_eq!(caps.lamp(), None);
    }
}
