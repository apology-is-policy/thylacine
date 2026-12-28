//! power-key's pure half: which line of its controller is the power button, as the device tree
//! tells it, how a press is read from the PL061's registers, and whether the warden started it for a
//! machine without a button. The device is in main.rs.
#![cfg_attr(not(test), no_std)]

use libdriver::manifest::{SERVES_NONE, SHUTDOWN_KEEPER};
use libdriver::{BoundResources, Error};

/// `linux,code` of a power button (KEY_POWER, include/uapi/linux/input-event-codes.h).
pub const KEY_POWER: u32 = 116;

/// The flag of a GPIO specifier that says the line is low while the key is down.
const ACTIVE_LOW: u32 = 1;

/// A PL061 has eight lines.
const LINES: u32 = 8;

/// Whether the warden wants a machine kept that has no button. It is an error if anything comes with that: with hardware
/// it is not what the warden starts there, and with a name to serve it would post one that nobody looks for.
pub fn without_a_button(res: &BoundResources) -> Result<bool, Error> {
    if res.compatible != SHUTDOWN_KEEPER {
        return Ok(false);
    }
    let nothing = res.mmio.is_empty() && res.irq.is_empty() && res.dma_max == 0 && res.pci.is_none() && res.pci_extra.is_empty();
    if nothing && res.serves == SERVES_NONE {
        Ok(true)
    } else {
        Err(Error::BadField)
    }
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Button {
    pub line: u8,
    pub active_low: bool,
}

/// One property cell, or None for a value of another length.
pub fn cell(prop: &[u8]) -> Option<u32> {
    Some(u32::from_be_bytes(prop.try_into().ok()?))
}

/// The power button behind the controller with this phandle, from one child of a `gpio-keys`
/// node: its `linux,code` and its `gpios`, `<controller line flags>`. None for another key, a
/// key on another controller, and anything that does not read as one key on one line.
pub fn button(code: &[u8], gpios: &[u8], controller: u32) -> Option<Button> {
    if cell(code)? != KEY_POWER || gpios.len() != 12 {
        return None;
    }
    let (at, line, flags) = (cell(&gpios[..4])?, cell(&gpios[4..8])?, cell(&gpios[8..])?);
    if at != controller || line >= LINES {
        return None;
    }
    Some(Button {
        line: line as u8,
        active_low: flags & ACTIVE_LOW != 0,
    })
}

/// The controller's 32-bit registers (ARM DDI 0190, chapter 3).
pub trait Regs {
    fn read(&self, reg: usize) -> u32;
    fn write(&self, reg: usize, value: u32);
}

const DIR: usize = 0x400;
/// 1: the line's level is sensed, 0: an edge.
const IS: usize = 0x404;
/// 1: both edges.
const IBE: usize = 0x408;
/// 1: the rising edge, 0: the falling one.
const IEV: usize = 0x40C;
/// 1: a latched edge raises the interrupt.
const IE: usize = 0x410;
/// The latched edges, whether or not their interrupt is on.
const RIS: usize = 0x414;
/// Writing 1 clears a latched edge.
const IC: usize = 0x41C;

/// The button's line, set up to latch the edge that a press makes.
pub struct Latch<R> {
    regs: R,
    bit: u32,
}

impl<R: Regs> Latch<R> {
    /// Set the line up and turn its interrupt on, and that of no other line. An edge latched
    /// before this is kept: it raises the interrupt as soon as that is on.
    pub fn arm(regs: R, button: Button) -> Latch<R> {
        let bit = 1u32 << button.line;
        regs.write(IE, 0);
        regs.write(DIR, regs.read(DIR) & !bit);
        regs.write(IS, regs.read(IS) & !bit);
        regs.write(IBE, regs.read(IBE) & !bit);
        let rising = regs.read(IEV) & !bit;
        regs.write(
            IEV,
            if button.active_low {
                rising
            } else {
                rising | bit
            },
        );
        regs.write(IE, bit);
        Latch { regs, bit }
    }

    /// Whether the button was pressed since the last call. Only an edge that was seen is
    /// cleared, so one that comes in between stays latched. The interrupt line is low when this
    /// returns true and no press came since: the read makes the clearing reach the device.
    pub fn pressed(&self) -> bool {
        if self.regs.read(RIS) & self.bit == 0 {
            return false;
        }
        self.regs.write(IC, self.bit);
        let _ = self.regs.read(RIS);
        true
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::cell::RefCell;
    use std::rc::Rc;

    fn cells(v: &[u32]) -> Vec<u8> {
        v.iter().flat_map(|c| c.to_be_bytes()).collect()
    }

    /// What the warden writes there, and each thing that must not come with it.
    #[test]
    fn a_machine_without_a_button() {
        let bound = |text: &str| BoundResources::parse_descriptor(text).unwrap();
        let ours = "v1;inst=0;compat=thylacine,shutdown;serve=none;dma=0";
        assert_eq!(without_a_button(&bound(ours)), Ok(true));
        for more in [";mmio=9030000:1000", ";irq=39", ";pci=0.1.0", ";pci=0.1.0;pcix=0.2.0"] {
            assert_eq!(without_a_button(&bound(&format!("{ours}{more}"))), Err(Error::BadField), "{more}");
        }
        assert_eq!(without_a_button(&bound(&ours.replace("dma=0", "dma=1000"))), Err(Error::BadField));
        assert_eq!(without_a_button(&bound(&ours.replace("serve=none", "serve=/srv/power"))), Err(Error::BadField));
        let only_the_second = BoundResources { pci_extra: vec![(0, 2, 0)], ..bound(ours) };
        assert_eq!(without_a_button(&only_the_second), Err(Error::BadField));
        // The button's controller, and a name that only begins alike.
        for other in ["arm,pl061", "thylacine,shutdown2", "thylacine"] {
            let other = ours.replace("thylacine,shutdown", other);
            assert_eq!(without_a_button(&bound(&other)), Ok(false));
            assert_eq!(without_a_button(&bound(&format!("{other};mmio=9030000:1000;irq=39"))), Ok(false));
        }
    }

    #[test]
    fn qemus_power_button() {
        // virt's tree: gpio-keys { poweroff { linux,code = <116>; gpios = <&pl061 3 0>; }; }
        assert_eq!(
            button(&cells(&[116]), &cells(&[0x8003, 3, 0]), 0x8003),
            Some(Button {
                line: 3,
                active_low: false
            })
        );
        assert_eq!(
            button(&cells(&[116]), &cells(&[0x8003, 7, 1]), 0x8003),
            Some(Button {
                line: 7,
                active_low: true
            })
        );
        // The flags' other bits (open drain and the like) are not the polarity.
        assert_eq!(
            button(&cells(&[116]), &cells(&[1, 0, 6]), 1),
            Some(Button {
                line: 0,
                active_low: false
            })
        );
    }

    #[test]
    fn what_is_no_power_button() {
        let ok = cells(&[1, 3, 0]);
        assert!(button(&cells(&[116]), &ok, 1).is_some());
        assert_eq!(button(&cells(&[115]), &ok, 1), None, "another key");
        assert_eq!(
            button(&cells(&[116]), &ok, 2),
            None,
            "on another controller"
        );
        assert_eq!(
            button(&cells(&[116]), &cells(&[1, 8, 0]), 1),
            None,
            "a line it does not have"
        );
        assert_eq!(button(&[], &ok, 1), None, "no code");
        assert_eq!(button(&cells(&[116, 116]), &ok, 1), None, "two codes");
        assert_eq!(button(&cells(&[116]), &[], 1), None, "no line");
        assert_eq!(
            button(&cells(&[116]), &cells(&[1, 3]), 1),
            None,
            "half a line"
        );
        assert_eq!(
            button(&cells(&[116]), &cells(&[1, 3, 0, 1, 4, 0]), 1),
            None,
            "two lines"
        );
        assert_eq!(button(&cells(&[116]), &ok[..11], 1), None, "a cut value");
    }

    /// The controller as the TRM has it: an input's edge latches by IS, IBE and IEV whatever IE
    /// says; the interrupt is the latched and enabled lines.
    #[derive(Default)]
    struct Model {
        level: u32,
        dir: u32,
        is: u32,
        ibe: u32,
        iev: u32,
        ie: u32,
        ris: u32,
        /// An edge that comes just before the next clearing.
        press_before_clear: bool,
    }

    impl Model {
        fn drive(&mut self, line: u32, high: bool) {
            let bit = 1 << line;
            let was = self.level & bit != 0;
            self.level = if high {
                self.level | bit
            } else {
                self.level & !bit
            };
            let wanted = self.ibe & bit != 0 || (self.iev & bit != 0) == high;
            if was != high && self.dir & bit == 0 && self.is & bit == 0 && wanted {
                self.ris |= bit;
            }
        }
        fn interrupt(&self) -> bool {
            self.ris & self.ie != 0
        }
    }

    #[derive(Clone, Default)]
    struct Chip(Rc<RefCell<Model>>);

    impl Regs for Chip {
        fn read(&self, reg: usize) -> u32 {
            let m = self.0.borrow();
            match reg {
                DIR => m.dir,
                IS => m.is,
                IBE => m.ibe,
                IEV => m.iev,
                IE => m.ie,
                RIS => m.ris,
                _ => panic!("read of {reg:#x}"),
            }
        }
        fn write(&self, reg: usize, v: u32) {
            let mut m = self.0.borrow_mut();
            match reg {
                DIR => m.dir = v,
                IS => m.is = v,
                IBE => m.ibe = v,
                IEV => m.iev = v,
                IE => m.ie = v,
                IC => {
                    m.ris &= !v;
                    if core::mem::take(&mut m.press_before_clear) {
                        m.ris |= v;
                    }
                }
                _ => panic!("write of {reg:#x}"),
            }
        }
    }

    const HIGH: Button = Button {
        line: 3,
        active_low: false,
    };

    #[test]
    fn a_press_is_one_press() {
        let chip = Chip::default();
        let latch = Latch::arm(chip.clone(), HIGH);
        assert!(!latch.pressed() && !chip.0.borrow().interrupt());
        chip.0.borrow_mut().drive(3, true);
        assert!(chip.0.borrow().interrupt());
        assert!(latch.pressed());
        assert!(
            !chip.0.borrow().interrupt(),
            "the line is low again, though the key is still down"
        );
        chip.0.borrow_mut().drive(3, false);
        assert!(!latch.pressed(), "letting go is no press");
        chip.0.borrow_mut().drive(3, true);
        assert!(latch.pressed());
    }

    #[test]
    fn a_line_that_is_low_when_pressed() {
        let chip = Chip::default();
        chip.0.borrow_mut().level = 1 << 5;
        chip.0.borrow_mut().iev = 0xFF;
        let latch = Latch::arm(
            chip.clone(),
            Button {
                line: 5,
                active_low: true,
            },
        );
        chip.0.borrow_mut().drive(5, false);
        assert!(latch.pressed());
        chip.0.borrow_mut().drive(5, true);
        assert!(!latch.pressed());
        assert_eq!(
            chip.0.borrow().iev,
            0xFF & !(1 << 5),
            "the other lines keep their edge"
        );
    }

    #[test]
    fn a_press_from_before_the_driver_counts() {
        // A controller fresh from reset latches the falling edge, so the key's release.
        let chip = Chip::default();
        chip.0.borrow_mut().drive(3, true);
        chip.0.borrow_mut().drive(3, false);
        assert!(!chip.0.borrow().interrupt(), "its interrupt is off");
        let latch = Latch::arm(chip.clone(), HIGH);
        assert!(chip.0.borrow().interrupt(), "and comes with the driver");
        assert!(latch.pressed() && !latch.pressed());
    }

    #[test]
    fn whatever_state_the_controller_is_in() {
        let chip = Chip::default();
        *chip.0.borrow_mut() = Model {
            dir: 0xFF,
            is: 0xFF,
            ibe: 0xFF,
            ie: 0xFF,
            ..Model::default()
        };
        let latch = Latch::arm(chip.clone(), HIGH);
        let m = |f: fn(&Model) -> u32| f(&chip.0.borrow());
        assert_eq!(
            m(|m| m.dir),
            0xF7,
            "the button's line is an input, the others as they were"
        );
        assert_eq!((m(|m| m.is), m(|m| m.ibe), m(|m| m.iev)), (0xF7, 0xF7, 8));
        assert_eq!(m(|m| m.ie), 8, "no other line interrupts");
        chip.0.borrow_mut().drive(3, true);
        assert!(latch.pressed());
        chip.0.borrow_mut().drive(3, false);
        assert!(!latch.pressed());
    }

    #[test]
    fn another_lines_edge_is_none_and_stays() {
        let chip = Chip::default();
        let latch = Latch::arm(chip.clone(), HIGH);
        chip.0.borrow_mut().iev |= 1 << 4;
        chip.0.borrow_mut().drive(4, true);
        assert!(!latch.pressed() && !chip.0.borrow().interrupt());
        chip.0.borrow_mut().drive(3, true);
        assert!(latch.pressed());
        assert_eq!(
            chip.0.borrow().ris,
            1 << 4,
            "what is not the button's is not cleared"
        );
    }

    #[test]
    fn a_press_while_the_last_is_taken_is_not_lost() {
        let chip = Chip::default();
        let latch = Latch::arm(chip.clone(), HIGH);
        chip.0.borrow_mut().drive(3, true);
        chip.0.borrow_mut().press_before_clear = true;
        assert!(latch.pressed());
        assert!(
            chip.0.borrow().interrupt(),
            "the next one still holds the line"
        );
        assert!(latch.pressed() && !latch.pressed());
    }
}
