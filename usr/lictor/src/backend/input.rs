// The virtio-input (keyboard) device half of tapestryd (Tapestry G-3).
//
// Transport: virtio-keyboard-PCI -- the SAME co-page rule that moved the GPU
// off the MMIO bank at G-1 applies verbatim to input (virtio-input's MMIO
// slot shares the one page-exclusive 4-KiB slot page with stratumd's disk),
// so the RESIDENT input claim rides its own PCI function; the MMIO keyboard
// stays wired for the one-shot P4-K kernel-test probe (the gpu0/gpu-mmio0
// split, applied to kbd). The transport machinery mirrors gpu.rs (netdev
// VirtioNetPci lineage); the eventq's drain + recycle discipline is the audited
// P4-K-events probe's, verbatim.
//
// Each function has an interrupt endpoint of its own, and Lictor's input thread
// (intake.rs) sleeps on them all. A ticket holds its source masked from the
// dispatch to `complete`, and what the device posts meanwhile raises the source
// again at that moment: the line is a level that the ISR read lowered, and a
// masked MSI-X vector stays pending. So the order is ISR, ring, COMPLETE, and no
// report waits for the next one.

use libdriver::Error;
use libthyla_rs::handle::Rights;
use libthyla_rs::hardware::{
    mmio_read16, mmio_read32, mmio_read8, mmio_write16, mmio_write32, mmio_write64, mmio_write8,
    Dma, PciDev, PciIrq, PciIrqMode, PciRegion,
};
use libthyla_rs::{poll::AsFd, virtio_rmb, TPciIrqEvent, T_PROT_READ, T_PROT_WRITE};

use super::gpu::{dsb_sy, prewarm, PAGE_SIZE};
use crate::eventq::{self, DEPTH_MAX};
use crate::keymap::{EV_LED, LED_CAPSL, LED_NUML};

/// The VirtIO device id for an input device (VIRTIO 1.2 section 5.8).
pub const VIRTIO_DEVICE_ID_INPUT: u32 = 18;

const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;

const VIRTIO_F_VERSION_1_BIT_HI: u32 = 1 << 0;

const CCFG_DEVICE_FEATURE_SELECT: u64 = 0x00;
const CCFG_DEVICE_FEATURE: u64 = 0x04;
const CCFG_DRIVER_FEATURE_SELECT: u64 = 0x08;
const CCFG_DRIVER_FEATURE: u64 = 0x0C;
const CCFG_DEVICE_STATUS: u64 = 0x14;
const CCFG_QUEUE_SELECT: u64 = 0x16;
const CCFG_QUEUE_SIZE: u64 = 0x18;
const CCFG_QUEUE_ENABLE: u64 = 0x1C;
const CCFG_QUEUE_NOTIFY_OFF: u64 = 0x1E;
const CCFG_QUEUE_DESC: u64 = 0x20;
const CCFG_QUEUE_DRIVER: u64 = 0x28;
const CCFG_QUEUE_DEVICE: u64 = 0x30;
const CCFG_MIN_LEN: u32 = 0x38;

// virtio-input specifics (VIRTIO 1.2 section 5.8).
const INPUT_QUEUE_EVENT: u16 = 0;
const INPUT_QUEUE_STATUS: u16 = 1;
const VIRTIO_INPUT_EVENT_LEN: u32 = 8;

// Event types (linux/input-event-codes.h, mirrored by VIRTIO 5.8.6.2).
pub const EV_SYN: u16 = 0;
pub const EV_KEY: u16 = 1;
pub const EV_REL: u16 = 2;
pub const EV_ABS: u16 = 3;

// The tablet vocabulary (G-7c): absolute axes + buttons + the wheel
// (tablets still report the wheel as EV_REL).
pub const ABS_X: u16 = 0;
pub const ABS_Y: u16 = 1;
pub const REL_X: u16 = 0;
pub const REL_Y: u16 = 1;
pub const REL_WHEEL: u16 = 8;
pub const BTN_LEFT: u16 = 0x110;
#[allow(dead_code)] // wire vocabulary; consumers match code ranges
pub const BTN_RIGHT: u16 = 0x111;
#[allow(dead_code)]
pub const BTN_MIDDLE: u16 = 0x112;

// virtio-input device-config selects (VIRTIO 1.2 5.8.4; struct
// virtio_input_config: select u8 @0, subsel u8 @1, size u8 @2, payload
// @8). EV_BITS answers "which event types/codes does this device
// support" -- the G-7c CLASSIFIER: a device answering a non-zero bitmap
// for subsel EV_ABS is the tablet, else the keyboard (order-independent,
// so QEMU device ordering never matters). ABS_INFO yields the axis range
// (virtio_input_absinfo: min u32 @0, max u32 @4, ...).
const INPUT_CFG_EV_BITS: u8 = 0x11;
const INPUT_CFG_ABS_INFO: u8 = 0x12;
const INPUT_CFG_SELECT_OFF: u64 = 0;
const INPUT_CFG_SUBSEL_OFF: u64 = 1;
const INPUT_CFG_SIZE_OFF: u64 = 2;
const INPUT_CFG_PAYLOAD_OFF: u64 = 8;

// Eventq DMA layout: one page, sized for the deepest ring, with the statusq behind it.
pub const INPUT_DMA_SIZE: usize = PAGE_SIZE as usize;

const DESC_OFF: u64 = 0x000;
const AVAIL_OFF: u64 = 0x400;
const USED_OFF: u64 = 0x500;
const EVENT_POOL_OFF: u64 = 0x800;

/// The statusq has one descriptor in use: a lamp is told of its next state once the
/// device has read the last.
const LAMP_DEPTH: u16 = 2;
const LAMP_DESC_OFF: u64 = 0xA00;
const LAMP_AVAIL_OFF: u64 = 0xA40;
const LAMP_USED_OFF: u64 = 0xA80;
const LAMP_EVENT_OFF: u64 = 0xAC0;

const VIRTQ_DESC_F_WRITE: u16 = 2;
const VIRTQ_AVAIL_F_NO_INTERRUPT: u16 = 1;

const _: () = {
    let depth = DEPTH_MAX as u64;
    assert!(DESC_OFF + depth * 16 <= AVAIL_OFF);
    assert!(AVAIL_OFF + 6 + depth * 2 <= USED_OFF);
    assert!(USED_OFF & 3 == 0);
    assert!(USED_OFF + 6 + depth * 8 <= EVENT_POOL_OFF);
    assert!(EVENT_POOL_OFF + depth * (VIRTIO_INPUT_EVENT_LEN as u64) <= LAMP_DESC_OFF);
    let depth = LAMP_DEPTH as u64;
    assert!(LAMP_DESC_OFF + depth * 16 <= LAMP_AVAIL_OFF);
    assert!(LAMP_AVAIL_OFF + 6 + depth * 2 <= LAMP_USED_OFF);
    assert!(LAMP_USED_OFF & 3 == 0);
    assert!(LAMP_USED_OFF + 6 + depth * 8 <= LAMP_EVENT_OFF);
    assert!(LAMP_EVENT_OFF + VIRTIO_INPUT_EVENT_LEN as u64 <= INPUT_DMA_SIZE as u64);
};

/// A raw virtio_input_event record.
#[derive(Clone, Copy)]
pub struct RawInputEvent {
    pub etype: u16,
    pub code: u16,
    pub value: u32,
}

/// What one drain pass found, in ring order. The ring's own notes travel with the events
/// because the thread that drains it must never print: a console write parks during a
/// trusted episode, and that thread must not.
#[derive(Clone, Copy)]
pub enum Report {
    Event(RawInputEvent),
    /// Test-mode only: the device had at most three descriptors left at this pass.
    Low { free: u16, depth: u16, avail: u16, used: u16 },
    Malformed { id: u32, len: u32 },
    /// The device's interrupt failed: from here its ring is read on a clock.
    Deaf,
}

#[inline(always)]
unsafe fn r32(addr: u64) -> u32 {
    mmio_read32(addr)
}
#[inline(always)]
unsafe fn w32(addr: u64, v: u32) {
    mmio_write32(addr, v)
}
#[inline(always)]
unsafe fn r16(addr: u64) -> u16 {
    mmio_read16(addr)
}
#[inline(always)]
unsafe fn w16(addr: u64, v: u16) {
    mmio_write16(addr, v)
}
#[inline(always)]
unsafe fn w64(addr: u64, v: u64) {
    mmio_write64(addr, v)
}
#[inline(always)]
unsafe fn r8(addr: u64) -> u8 {
    mmio_read8(addr)
}
#[inline(always)]
unsafe fn w8(addr: u64, v: u8) {
    mmio_write8(addr, v)
}

fn populate_eventq(dma_va: u64, dma_pa: u64, depth: u16) {
    let avail_va = dma_va + AVAIL_OFF;
    let event_pool_pa = dma_pa + EVENT_POOL_OFF;

    for i in 0..(depth as u64) * (VIRTIO_INPUT_EVENT_LEN as u64) {
        unsafe { w8(dma_va + EVENT_POOL_OFF + i, 0) };
    }

    for k in 0..depth {
        let d_off = DESC_OFF + (k as u64) * 16;
        let buf_pa = event_pool_pa + (k as u64) * (VIRTIO_INPUT_EVENT_LEN as u64);
        unsafe {
            w64(dma_va + d_off + 0, buf_pa);
            w32(dma_va + d_off + 8, VIRTIO_INPUT_EVENT_LEN);
            w16(dma_va + d_off + 12, VIRTQ_DESC_F_WRITE);
            w16(dma_va + d_off + 14, 0); // no chaining
        };
        unsafe { w16(avail_va + 4 + (k as u64) * 2, k) };
    }

    // An interrupt for every used buffer (VIRTIO 1.2 2.7.7.1).
    unsafe { w16(avail_va + 0, 0) };
    dsb_sy();
    unsafe { w16(avail_va + 2, depth) };
    dsb_sy();
}

/// A keyboard's lamps, told over the statusq.
struct Lamp {
    notify_va: u64,
    /// The avail index: how many states the device was given.
    told: u16,
    /// Caps Lock's as it was told last. None: the lamp is as the last driver left it.
    lit: Option<bool>,
    /// Num Lock's is lit.
    num: bool,
}

impl Lamp {
    /// Set the statusq up, between FEATURES_OK and DRIVER_OK, for a device that has lamps.
    /// None also when it offers no such queue: a keyboard types without its lamp.
    fn set_up(pci: &PciDev, common: u64, dma_va: u64, dma_pa: u64) -> Option<Lamp> {
        if ev_bits_size(pci, EV_LED as u8) == 0 {
            return None;
        }
        let (notify_base, notify_len) = pci.region(PciRegion::Notify)?;
        // SAFETY: the common configuration region this device answered with, and the rings'
        // own part of the page that `probe` made.
        unsafe {
            w16(common + CCFG_QUEUE_SELECT, INPUT_QUEUE_STATUS);
            let off = u64::from(r16(common + CCFG_QUEUE_NOTIFY_OFF)) * u64::from(pci.notify_off_multiplier());
            if r16(common + CCFG_QUEUE_SIZE) < LAMP_DEPTH || off + 2 > u64::from(notify_len) {
                return None;
            }
            w64(dma_va + LAMP_DESC_OFF, dma_pa + LAMP_EVENT_OFF);
            w32(dma_va + LAMP_DESC_OFF + 8, VIRTIO_INPUT_EVENT_LEN);
            w32(dma_va + LAMP_DESC_OFF + 12, 0); // the device reads it, and no other follows
            w16(dma_va + LAMP_AVAIL_OFF, VIRTQ_AVAIL_F_NO_INTERRUPT);
            for slot in 0..u64::from(LAMP_DEPTH) {
                w16(dma_va + LAMP_AVAIL_OFF + 4 + slot * 2, 0);
            }
            dsb_sy();
            w16(common + CCFG_QUEUE_SIZE, LAMP_DEPTH);
            w64(common + CCFG_QUEUE_DESC, dma_pa + LAMP_DESC_OFF);
            w64(common + CCFG_QUEUE_DRIVER, dma_pa + LAMP_AVAIL_OFF);
            w64(common + CCFG_QUEUE_DEVICE, dma_pa + LAMP_USED_OFF);
            w16(common + CCFG_QUEUE_ENABLE, 1);
            Some(Lamp { notify_va: notify_base + off, told: 0, lit: None, num: false })
        }
    }
}

/// One EV_BITS config query: the payload byte count the device answers for event type
/// `ev` (0 = the type is unsupported). The select/subsel registers are plain device-config
/// bytes, written only once the features are agreed.
fn ev_bits_size(pci: &PciDev, ev: u8) -> u8 {
    let Some((cfg, len)) = pci.region(PciRegion::Device) else { return 0 };
    if (len as u64) < INPUT_CFG_PAYLOAD_OFF {
        return 0;
    }
    unsafe {
        w8(cfg + INPUT_CFG_SELECT_OFF, INPUT_CFG_EV_BITS);
        w8(cfg + INPUT_CFG_SUBSEL_OFF, ev);
        dsb_sy();
        r8(cfg + INPUT_CFG_SIZE_OFF)
    }
}

/// A claimed virtio-input function: PCI transport, interrupt endpoint, eventq, and the
/// statusq of one with lamps.
/// G-7c generalizes the G-3 keyboard-only claim: the SAME bring-up serves
/// the keyboard AND the tablet (both are virtio-input id 18, reached as
/// enumeration instances nth 0/1); the ROLE is classified afterward via
/// the EV_BITS config probe, never assumed from ordering.
pub struct InputDev {
    dma_va: u64,
    depth: u16,
    last_used_idx: u16,
    avail_idx: u16,
    isr_va: u64,
    /// None once it has failed (`deafen`).
    irq: Option<PciIrq>,
    lamp: Option<Lamp>,
    pci: PciDev,
    _dma: Dma,
}

impl InputDev {
    /// Claim + bring up the nth virtio-input PCI function.
    pub fn probe(nth: u32, bar_window_va: u64, dma_va: u64) -> Result<InputDev, Error> {
        let pci = unsafe { PciDev::claim_nth(VIRTIO_DEVICE_ID_INPUT, nth, bar_window_va) }
            .map_err(|e| {
                say!("tapestryd: input[{}] PCI claim/map failed {:?}", nth, e);
                Error::Hardware
            })?;

        let (common, common_len) = pci.region(PciRegion::Common).ok_or_else(|| {
            say!("tapestryd: input no common-cfg region");
            Error::Hardware
        })?;
        if common_len < CCFG_MIN_LEN {
            say!(
                "tapestryd: input common-cfg region too small ({})",
                common_len
            );
            return Err(Error::Hardware);
        }

        let isr_va = pci
            .region(PciRegion::Isr)
            .ok_or_else(|| {
                say!("tapestryd: input no ISR region");
                Error::Hardware
            })?
            .0;
        // Resets the device and gives the eventq its vector, so before the queue.
        let irq = PciIrq::for_virtio(&pci, &[INPUT_QUEUE_EVENT]).map_err(|_| {
            say!("tapestryd: input[{}] PCI interrupt endpoint creation failed", nth);
            Error::Hardware
        })?;

        let rw_map = Rights::READ | Rights::WRITE | Rights::MAP;
        let prot = T_PROT_READ | T_PROT_WRITE;
        let dma = unsafe { Dma::new(INPUT_DMA_SIZE, rw_map, dma_va, prot) }.map_err(|_| {
            say!("tapestryd: SYS_DMA_CREATE(input eventq) failed");
            Error::Hardware
        })?;
        prewarm(dma.base_va() as u64, INPUT_DMA_SIZE);
        let dma_pa = dma.paddr();
        let depth;
        let lamp;

        unsafe {
            w8(common + CCFG_DEVICE_STATUS, STATUS_ACKNOWLEDGE);
            w8(
                common + CCFG_DEVICE_STATUS,
                STATUS_ACKNOWLEDGE | STATUS_DRIVER,
            );

            w32(common + CCFG_DEVICE_FEATURE_SELECT, 0);
            let _lo = r32(common + CCFG_DEVICE_FEATURE);
            w32(common + CCFG_DEVICE_FEATURE_SELECT, 1);
            let hi = r32(common + CCFG_DEVICE_FEATURE);
            if hi & VIRTIO_F_VERSION_1_BIT_HI == 0 {
                say!("tapestryd: input lacks VIRTIO_F_VERSION_1");
                w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                return Err(Error::Hardware);
            }

            w32(common + CCFG_DRIVER_FEATURE_SELECT, 0);
            w32(common + CCFG_DRIVER_FEATURE, 0);
            w32(common + CCFG_DRIVER_FEATURE_SELECT, 1);
            w32(common + CCFG_DRIVER_FEATURE, VIRTIO_F_VERSION_1_BIT_HI);

            w8(
                common + CCFG_DEVICE_STATUS,
                STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK,
            );
            if r8(common + CCFG_DEVICE_STATUS) & STATUS_FEATURES_OK == 0 {
                say!("tapestryd: input FEATURES_OK rejected");
                w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                return Err(Error::Hardware);
            }

            w16(common + CCFG_QUEUE_SELECT, INPUT_QUEUE_EVENT);
            let offered = r16(common + CCFG_QUEUE_SIZE);
            depth = match eventq::depth(offered) {
                Some(depth) => depth,
                None => {
                    say!("tapestryd: input eventq offers {}, no usable ring", offered);
                    w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                    return Err(Error::Hardware);
                }
            };
            w16(common + CCFG_QUEUE_SIZE, depth);
            w64(common + CCFG_QUEUE_DESC, dma_pa + DESC_OFF);
            w64(common + CCFG_QUEUE_DRIVER, dma_pa + AVAIL_OFF);
            w64(common + CCFG_QUEUE_DEVICE, dma_pa + USED_OFF);
            // No notify doorbell: the eventq is device-filled (RX-only) and
            // virtio-input has no notify-on-RX semantic.

            populate_eventq(dma_va, dma_pa, depth);
            w16(common + CCFG_QUEUE_ENABLE, 1);
            lamp = Lamp::set_up(&pci, common, dma_va, dma_pa);

            w8(
                common + CCFG_DEVICE_STATUS,
                STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
            );
        }

        if irq.mode() == PciIrqMode::Intx {
            let _ = unsafe { r8(isr_va) };
        }
        dsb_sy();
        if irq.arm().is_err() {
            // Stop the device's DMA before the ring's memory unwinds.
            unsafe { w8(common + CCFG_DEVICE_STATUS, 0) };
            dsb_sy();
            say!("tapestryd: input[{}] PCI interrupt arm failed", nth);
            return Err(Error::Hardware);
        }
        say!(
            "tapestryd: input[{}] up (eventq depth {}, PCI IRQ mode={:?} vector={})",
            nth, depth, irq.mode(), irq.vector()
        );
        Ok(InputDev {
            dma_va,
            depth,
            last_used_idx: 0,
            avail_idx: depth,
            isr_va,
            irq: Some(irq),
            lamp,
            pci,
            _dma: dma,
        })
    }

    /// What to poll for this device's interrupt. None: it has none any more.
    pub fn irq_fd(&self) -> Option<i32> {
        self.irq.as_ref().map(PciIrq::as_raw_fd)
    }

    /// Take the ticket of an interrupt that poll reported and quiet the line, before
    /// the ring is read. `Err`: the endpoint failed.
    pub fn take_interrupt(&mut self) -> Result<Option<TPciIrqEvent>, ()> {
        let Some(irq) = self.irq.as_ref() else { return Ok(None) };
        // A nanosecond: poll said there is one, and nothing else takes it.
        let ticket = irq.wait_timeout(1).map_err(|_| ())?;
        if ticket.is_some() && irq.mode() == PciIrqMode::Intx {
            let _ = unsafe { r8(self.isr_va) };
        }
        Ok(ticket)
    }

    /// Give the ticket back once the ring is read. A line another report has raised
    /// again keeps it, and poll reports it once more when the kernel's retry falls due.
    pub fn complete(&mut self, ticket: TPciIrqEvent) -> Result<(), ()> {
        dsb_sy();
        match self.irq.as_ref().map(|irq| irq.complete(ticket)) {
            None | Some(Ok(()) | Err(libthyla_rs::err::Error::WouldBlock)) => Ok(()),
            Some(Err(_)) => Err(()),
        }
    }

    /// Go on without the interrupt: the ring works as before, and the caller reads it
    /// on a clock. The keyboard is the way to the trusted screen, so a failed endpoint
    /// must not cost it.
    pub fn deafen(&mut self) {
        // SAFETY: the avail ring's flags word, in this device's own mapped page.
        unsafe { w16(self.dma_va + AVAIL_OFF, VIRTQ_AVAIL_F_NO_INTERRUPT) };
        dsb_sy();
        self.irq = None;
    }

    /// The endpoint is switched off under the input thread, which then finds it failed.
    #[cfg(feature = "test-mode")]
    pub fn test_fail_interrupt(&self) {
        if let Some(irq) = self.irq.as_ref() {
            let _ = irq.disable();
        }
    }

    /// Light the Caps Lock lamp or put it out, if there is one and it is not so already, and
    /// Num Lock's once that has been told: whoever sees Num Lock's lit can go by the other.
    /// `false`: more is to be told, and the device has to read what it has first.
    pub fn lamp(&mut self, on: bool) -> bool {
        let Some(lamp) = self.lamp.as_mut() else { return true };
        let (led, lit) = match lamp.lit {
            Some(was) if was == on && lamp.num => return true,
            Some(was) if was == on => (LED_NUML, true),
            _ => (LED_CAPSL, on),
        };
        // SAFETY: the statusq's part of this device's own mapped page, and its doorbell.
        unsafe {
            if r16(self.dma_va + LAMP_USED_OFF + 2) != lamp.told {
                return false;
            }
            virtio_rmb();
            w16(self.dma_va + LAMP_EVENT_OFF, EV_LED);
            w16(self.dma_va + LAMP_EVENT_OFF + 2, led);
            w32(self.dma_va + LAMP_EVENT_OFF + 4, lit.into());
            dsb_sy();
            lamp.told = lamp.told.wrapping_add(1);
            w16(self.dma_va + LAMP_AVAIL_OFF + 2, lamp.told);
            dsb_sy();
            w16(lamp.notify_va, INPUT_QUEUE_STATUS);
        }
        if led == LED_NUML {
            lamp.num = true;
        } else {
            lamp.lit = Some(on);
        }
        lamp.num
    }

    /// G-7c role classifier: a device supporting EV_ABS is the tablet.
    pub fn supports_abs(&self) -> bool {
        ev_bits_size(&self.pci, EV_ABS as u8) != 0
    }

    /// Relative-mouse classifier: EV_REL WITHOUT EV_ABS is the mouse.
    /// The ABS check must run first -- the tablet also reports EV_REL
    /// (its wheel), so REL alone does not discriminate.
    pub fn supports_rel(&self) -> bool {
        ev_bits_size(&self.pci, EV_REL as u8) != 0
    }

    /// The inclusive max of absolute axis `axis` (ABS_INFO), or the QEMU
    /// virtio-tablet default 0x7FFF when the device answers nothing --
    /// fail-soft: a wrong max mis-scales the pointer, never faults.
    pub fn abs_max(&self, axis: u8) -> u32 {
        let (cfg, len) = match self.pci.region(PciRegion::Device) {
            Some(r) => r,
            None => return 0x7FFF,
        };
        if (len as u64) < INPUT_CFG_PAYLOAD_OFF + 8 {
            return 0x7FFF;
        }
        let max = unsafe {
            w8(cfg + INPUT_CFG_SELECT_OFF, INPUT_CFG_ABS_INFO);
            w8(cfg + INPUT_CFG_SUBSEL_OFF, axis);
            dsb_sy();
            if r8(cfg + INPUT_CFG_SIZE_OFF) < 8 {
                return 0x7FFF;
            }
            r32(cfg + INPUT_CFG_PAYLOAD_OFF + 4)
        };
        if max == 0 {
            0x7FFF
        } else {
            max
        }
    }

    /// Drain every pending eventq record, invoking `f` per record; recycle
    /// each descriptor back to the device. Bounded by the ring size per call.
    /// Answers whether the device may have dropped a report since the last drain.
    pub fn drain(&mut self, mut f: impl FnMut(Report)) -> bool {
        let used_va = self.dma_va + USED_OFF;
        let avail_va = self.dma_va + AVAIL_OFF;
        let pool_va = self.dma_va + EVENT_POOL_OFF;

        let cur_used = unsafe { r16(used_va + 2) };
        // I-6: the low-water mark, read BEFORE the recycle below AND before
        // the nothing-new return. The device can only deliver into
        // descriptors this driver has published and it has not yet consumed,
        // so `avail_idx - cur_used` is exactly what it had to work with while
        // the serve loop was away. At zero it had none, and an event it could
        // not place did not arrive -- whatever the transport did with it.
        #[cfg(feature = "test-mode")]
        {
            let free = self.avail_idx.wrapping_sub(cur_used);
            if free <= 3 {
                f(Report::Low { free, depth: self.depth, avail: self.avail_idx, used: cur_used });
            }
        }
        if cur_used == self.last_used_idx {
            return eventq::may_have_dropped(self.avail_idx, cur_used);
        }
        // VIRTIO 1.2 2.7.13.2: order the used.idx observation before the
        // used.ring / event-pool reads (the P4-K phantom-EV_SYN lesson).
        virtio_rmb();

        let mut idx = self.last_used_idx;
        let entry_avail = self.avail_idx;
        let mut consumed = 0u16;
        while idx != cur_used && consumed < self.depth {
            let slot = (idx % self.depth) as u64;
            let elem_va = used_va + 4 + slot * 8;
            let desc_id = unsafe { r32(elem_va + 0) };
            let used_len = unsafe { r32(elem_va + 4) };

            if desc_id < self.depth as u32 && used_len == VIRTIO_INPUT_EVENT_LEN {
                let evt_va = pool_va + (desc_id as u64) * (VIRTIO_INPUT_EVENT_LEN as u64);
                let ev = RawInputEvent {
                    etype: unsafe { r16(evt_va + 0) },
                    code: unsafe { r16(evt_va + 2) },
                    value: unsafe { r32(evt_va + 4) },
                };
                f(Report::Event(ev));

                // Recycle: re-publish this descriptor to the avail ring.
                let avail_slot = (self.avail_idx % self.depth) as u64;
                unsafe { w16(avail_va + 4 + avail_slot * 2, desc_id as u16) };
                self.avail_idx = self.avail_idx.wrapping_add(1);
            } else {
                f(Report::Malformed { id: desc_id, len: used_len });
            }
            idx = idx.wrapping_add(1);
            consumed += 1;
        }
        self.last_used_idx = idx;

        if self.avail_idx != entry_avail {
            // Publications visible before the idx bump (VIRTIO 1.2 2.7.13.1).
            dsb_sy();
            unsafe { w16(avail_va + 2, self.avail_idx) };
            dsb_sy();
            // No notify: virtio-input's eventq has no notify-on-RX semantic.
        }
        // The device kept consuming through this whole pass on what it had at entry, so
        // what that left it is known only now.
        eventq::may_have_dropped(entry_avail, unsafe { r16(used_va + 2) })
    }
}
