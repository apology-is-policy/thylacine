// Compiled by tools/test-lictor-card.py with the exclusive arm of Seat::step,
// Seat::active/fail, the seat's two methods for a chosen layout, and Screen's actual
// loss and paint methods.
extern crate alloc;
use std::cell::RefCell;

thread_local! {
    static CALLS: RefCell<Vec<(u32, u64)>> = const { RefCell::new(Vec::new()) };
    static LOG: RefCell<String> = const { RefCell::new(String::new()) };
}
fn diagnostic(text: &str) { LOG.with(|log| log.borrow_mut().push_str(text)); }

mod ep {
    pub const FAIL: u32 = 1;
    pub const VISIBLE: u32 = 2;
    #[derive(Default)]
    pub struct Message {
        pub generation: u64,
        pub sequence: u64,
        pub code: u32,
        pub length: u32,
        pub data: [u8; 1],
    }
    pub fn call(op: u32, m: &mut Message) -> Result<(), ()> {
        super::CALLS.with(|calls| calls.borrow_mut().push((op, m.generation)));
        Ok(())
    }
}

struct Seat {
    phase: u32,
    generation: u64,
    active: Option<u64>,
    sequence: u64,
    masked: u32,
    model: Model,
    mods: Mods,
    next_layout: Option<InForce>,
}
// A layout is its name here, and the keys go by the one in `Mods`.
struct Layout(&'static str);
impl Layout { fn name(&self) -> &str { self.0 } }
struct InForce { both: bool, layout: Layout }
struct Mods { both: bool, layout: Layout }
impl Mods {
    fn layout(&self) -> &Layout { &self.layout }
    fn set_layout(&mut self, layout: Layout) { self.layout = layout; }
    fn at(&mut self, _: u64) {}
}
struct Model(u8);
impl Model {
    fn decode(bytes: &[u8]) -> Result<Self, ()> {
        match bytes { [v] => Ok(Self(*v)), _ => Err(()) }
    }
}

// Four markers distinguish the private model, its mask, the notice and the layout's name.
// The status payload deliberately differs from the acknowledged model.
struct Raster([u32; 4]);
impl Raster {
    fn pixels(&mut self, n: usize) -> &mut [u32] { &mut self.0[..n] }
}
mod render {
    pub fn render(out: &mut [u32], _: u32, _: u32, _: u32, backdrop: Option<&[u32]>,
                  model: &super::Model, masked: usize, keymap: &str) -> Result<(), ()> {
        assert!(backdrop.is_none());
        out.copy_from_slice(&[model.0 as u32, masked as u32, 0, keymap.as_bytes()[0] as u32]);
        Ok(())
    }
    pub fn card_strip(out: &mut [u32], _: u32, _: u32, _: u32) -> Result<(), ()> {
        out[2] = 1;
        Ok(())
    }
}
enum Error { BadField, Hardware }
enum Upload { Not }
const RESOURCES: [u32; 1] = [1];
fn dsb_sy() {}
struct Screen {
    active: bool,
    card_lost: bool,
    strip_due: bool,
    field: bool,
    raster: Raster,
    pixels: usize,
    copied: [u32; 4],
    width: u32,
    height: u32,
    scale: u32,
    image: usize,
    upload: Upload,
}

#[derive(Clone, Copy, PartialEq, Debug)]
enum Stage { Transfer, Flush }
use Stage::*;
struct Device { gpu: Gpu }
#[derive(Default)]
struct Gpu {
    pending: bool,
    fault: Option<(Stage, bool)>,
    attempts: Vec<Stage>,
}
impl Gpu {
    fn stall_pending(&self) -> bool { self.pending }
    fn attempt(&mut self, stage: Stage) -> Result<(), Error> {
        assert!(!self.pending, "paint attempted while stalled");
        self.attempts.push(stage);
        if let Some((at, stall)) = self.fault {
            if at == stage {
                self.fault = None;
                self.pending = stall;
                return Err(Error::Hardware);
            }
        }
        Ok(())
    }
    fn exclude_all_outputs(&mut self) -> Result<(), Error> { panic!("already exclusive") }
    fn transfer(&mut self, _: u32, _: u64, _: u32, _: u32, _: u32, _: u32) -> Result<(), Error> {
        self.attempt(Transfer)
    }
    fn flush(&mut self, _: u32, _: u32, _: u32, _: u32, _: u32) -> Result<(), Error> {
        self.attempt(Flush)
    }
}
mod backend {
    use super::*;
    include!("exclusive.rs");
}

const US: u32 = b'u' as u32;
const CZ: u32 = b'c' as u32;
struct Prompt { seat: Seat, screen: Screen, device: Device }
impl Prompt {
    fn lost() -> Self {
        CALLS.with(|calls| calls.borrow_mut().clear());
        LOG.with(|log| log.borrow_mut().clear());
        let seat = Seat { phase: 2, generation: 71, active: Some(71), sequence: 12,
                          masked: 5, model: Model(9),
                          mods: Mods { both: false, layout: Layout("us") }, next_layout: None };
        let mut screen = Screen {
            active: true, card_lost: false, strip_due: false, field: false, raster: Raster([0; 4]),
            pixels: 4, copied: [9, 5, 0, US], width: 4, height: 1, scale: 1, image: 0, upload: Upload::Not,
        };
        screen.lose_card();
        assert!(screen.card_lost() && screen.strip_due());
        Self { seat, screen, device: Device { gpu: Gpu::default() } }
    }
    // The prompt is up and nothing is owed; then another layout is chosen.
    fn chosen() -> Self {
        let mut p = Self::lost();
        p.screen.card_lost = false; p.screen.strip_due = false;
        p.seat.next_layout = Some(InForce { both: true, layout: Layout("cz") });
        p
    }
    fn keys(&self) -> (&str, bool) { (self.seat.mods.layout.0, self.seat.mods.both) }
    fn step(&mut self, code: u32) {
        let m = ep::Message { generation: 71, sequence: 12, code, length: 1, data: [99] };
        self.seat.exclusive(&mut self.device, &mut self.screen, m);
    }
    fn check(&self, phase: u32, due: bool, calls: &[(u32, u64)]) {
        assert_eq!((self.seat.phase, self.seat.sequence, self.seat.masked, self.seat.model.0),
                   (phase, 12, 5, 9));
        assert_eq!(self.screen.strip_due(), due);
        CALLS.with(|got| assert_eq!(&**got.borrow(), calls));
        if phase == 2 { LOG.with(|log| assert!(log.borrow().is_empty())); }
    }
    fn resume(&mut self) {
        let before = self.device.gpu.attempts.len();
        self.check(2, true, &[]);
        self.step(5);
        assert_eq!(self.device.gpu.attempts.len(), before);
        self.check(2, true, &[]);
        self.device.gpu.pending = false;
        self.step(5);
        self.check(2, false, &[]);
        assert_eq!(self.screen.copied, [9, 5, 1, US]);
        self.step(5);
        self.check(2, false, &[]);
        assert_eq!(&self.device.gpu.attempts[before..], &[Transfer, Flush]);
    }
}

#[test]
fn pending_stall_defers_paint() {
    let mut p = Prompt::lost();
    p.device.gpu.pending = true;
    p.resume();
}

#[test]
fn stall_during_upload_retries_once() {
    for stage in [Transfer, Flush] {
        let mut p = Prompt::lost();
        p.device.gpu.fault = Some((stage, true));
        p.step(5);
        assert_eq!(p.device.gpu.attempts.last(), Some(&stage));
        assert!(p.device.gpu.pending);
        p.resume();
    }
}

#[test]
fn refusal_fails_episode() {
    for stage in [Transfer, Flush] {
        let mut p = Prompt::lost();
        p.device.gpu.fault = Some((stage, false));
        p.step(5);
        assert_eq!(p.device.gpu.attempts.last(), Some(&stage));
        p.check(4, true, &[(ep::FAIL, 71)]);
        LOG.with(|log| assert_eq!(*log.borrow(), "lictor: seat failed: private frame repaint generation=71\n"));
    }
}

#[test]
fn new_frame_takes_priority() {
    let mut p = Prompt::lost();
    p.step(6);
    assert_eq!(p.screen.copied, [99, 6, 1, US]);
    assert!(!p.screen.strip_due());
    p.step(6);
    assert_eq!(p.device.gpu.attempts, [Transfer, Flush]);
    CALLS.with(|got| assert_eq!(&**got.borrow(), &[(ep::VISIBLE, 71)]));
}

#[test]
fn a_chosen_layout_is_shown_and_then_the_keys_go_by_it() {
    let mut p = Prompt::chosen();
    p.device.gpu.pending = true;
    p.step(5);
    assert_eq!((p.keys(), p.device.gpu.attempts.len()), (("us", false), 0));
    p.device.gpu.pending = false;
    p.step(5);
    p.check(2, false, &[]);
    assert_eq!((p.screen.copied, p.keys()), ([9, 5, 0, CZ], ("cz", true)));
    p.step(5);
    assert_eq!(p.device.gpu.attempts, [Transfer, Flush]);
}

#[test]
fn a_layout_whose_name_is_not_seen_is_not_typed_by() {
    for stage in [Transfer, Flush] {
        for stall in [true, false] {
            let mut p = Prompt::chosen();
            p.device.gpu.fault = Some((stage, stall));
            p.step(5);
            assert_eq!((p.keys(), p.device.gpu.attempts.last()), (("us", false), Some(&stage)));
            if !stall { p.check(4, false, &[(ep::FAIL, 71)]); continue; }
            p.check(2, false, &[]);
            p.device.gpu.pending = false;
            p.step(5);
            p.check(2, false, &[]);
            assert_eq!((p.screen.copied, p.keys()), ([9, 5, 0, CZ], ("cz", true)));
        }
    }
}

#[test]
fn a_new_frame_has_the_chosen_layouts_name() {
    let mut p = Prompt::chosen();
    p.device.gpu.fault = Some((Flush, true));
    p.step(6);
    assert_eq!(p.keys(), ("us", false));
    CALLS.with(|got| assert!(got.borrow().is_empty()));
    p.device.gpu.pending = false;
    p.step(6);
    assert_eq!((p.screen.copied, p.keys()), ([99, 6, 0, CZ], ("cz", true)));
    CALLS.with(|got| assert_eq!(&**got.borrow(), &[(ep::VISIBLE, 71)]));
}
