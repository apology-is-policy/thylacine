// A controller and a card that are made up. It ends the test when it is asked for something that the
// standards do not allow, and it can be told to go wrong at any command.

use crate::card::{Input, Regs, SECTOR};
use std::collections::BTreeMap;
use std::vec::Vec;

pub const HOST_HZ: u32 = 100_000_000;
pub const HOST: Input = Input::exactly(HOST_HZ);
const ADDRESS: u32 = 0xb368;

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Fault {
    /// The command gets no answer.
    NoAnswer,
    /// Its answer comes with a wrong checksum.
    AnswerSpoiled,
    /// The controller never says that the command is over.
    Silence,
    /// Block `n` of the data comes with a wrong checksum, or is refused by the card.
    DataSpoiled(u32),
    /// Block `n` never comes, or is never taken, and the controller says so.
    DataLate(u32),
    /// The same, and the controller waits for ever.
    DataNever(u32),
    /// The card's answer has these bits as well.
    Says(u32),
    /// It has not got these.
    LeavesOut(u32),
    /// So does its answer at the end of several blocks, whoever sends the CMD12.
    SaysAtTheEnd(u32),
    /// It finds that while it sends the data of a read, and says so in its next answer after that.
    SaysAfterwards(u32),
    /// It goes on sending after a long read, for the controller's CMD12 never came to it.
    SendsOn,
    /// The last block is over, and the controller never says that the transfer is.
    EndNever,
    /// The answer to the controller's own CMD12 comes spoiled, and it says so when it says that the transfer is over.
    EndSpoiled,
    /// It goes on being busy after a write, for ever.
    BusyForEver,
    /// It is taken out.
    Removed,
    /// Another one is there instead.
    Swapped,
    /// It is taken out and put in again just when the command is over, and answers as if nothing had been.
    OutAndIn,
    /// The card goes on being busy at the end for so long that the controller's time runs out, and then it is ready.
    BusyLong,
    /// The controller's lines stay taken when the command is over.
    Wedged,
    /// The card is not selected any more.
    Deselected,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum State {
    Idle = 0,
    Ready = 1,
    Ident = 2,
    Standby = 3,
    Transfer = 4,
    Sending = 5,
    Receiving = 6,
    Programming = 7,
}

struct Move {
    to_host: bool,
    at: u64,
    size: usize,
    left: u32,
    number: u32,
    several: bool,
    special: Option<Vec<u8>>,
    buffer: Vec<u8>,
    cursor: usize,
    open: bool,
}

pub struct Model {
    pub t: u64,
    pub sectors: u64,
    pub data: BTreeMap<u64, [u8; SECTOR]>,
    /// What a sector holds that nobody has written.
    pub fill: u8,
    pub plan: Vec<(usize, Fault)>,
    /// One that every command has from this one on.
    pub for_good: Option<(usize, Fault)>,
    /// Commands so far.
    pub commands: usize,
    pub seen: Vec<u8>,
    pub present: bool,
    // What kind of card.
    pub first_version: bool,
    pub standard_capacity: bool,
    pub locked: bool,
    pub csd_form: u32,
    /// Bit 0 for now, bit 1 for ever.
    pub protected: u32,
    pub four_lines: bool,
    pub high_speed: bool,
    pub gets_up_after: u32,
    pub program_ns: u64,
    /// Its second line of four is broken.
    pub broken_line: bool,
    /// Its data is wrong, and its checksums are not: with four lines, and at High Speed.
    pub lies: (bool, bool),
    /// What it says of its bus modes in place of the truth, one for each CMD6.
    pub names: Vec<u16>,
    /// It has been asked for them since its last CMD0.
    asked_modes: bool,
    /// It says that it has High Speed, and then does not change to it.
    pub switch_fails: bool,
    /// So many times it chooses the address of nobody.
    pub zero_address: u32,
    pub version: u32,
    pub reset_hangs: bool,
    /// Its clock never settles.
    pub clock_hangs: bool,
    /// It never settles when the card would get more Hz than this.
    pub clock_hangs_above: Option<u32>,
    pub input_hz: u32,
    /// From this command on it is another one.
    pub jump: Option<(usize, u32)>,
    /// The controller sees whether there is a card.
    pub tells: bool,
    /// Its line for that goes up and down for no reason.
    pub noisy: bool,
    /// The card is taken out just when the controller frees its lines.
    pub out_at_reset: bool,
    /// So long nobody looks after each command, and after the last word of a write, and after which of the commands.
    pub sleeps: u64,
    pub asleep: std::ops::Range<usize>,
    /// So much longer than it was asked for each pause is, and which of them.
    pub oversleeps: u64,
    pub overslept: std::ops::Range<usize>,
    /// Pauses so far.
    pub pauses: usize,
    /// So much longer than it might each block takes.
    pub block_ns: u64,
    /// The controller does not end a reset of its lines.
    pub lines_hang: bool,
    /// It keeps the answer to its own CMD12 to itself.
    pub end_untold: bool,
    /// The card has extensions, and among them a cache that is on or off.
    pub cache: Option<bool>,
    /// The first of the two looks at those registers goes wrong in this way, each time, or the second (0 and 1).
    pub refuses_look: Option<(usize, Fault)>,
    /// So long the card takes over each of them.
    pub look_ns: u64,
    /// Writes to registers so far.
    pub writes: usize,
    /// The last command whose answer had an error of the card in it that is not about the wire.
    pub told_at: Option<usize>,
    // The card.
    state: State,
    application: bool,
    asked: u32,
    card_lines: u32,
    card_fast: bool,
    told: u32,
    busy_until: u64,
    /// When it takes a command with data again. That is not when it has programmed.
    ready_from: u64,
    pulled_up: bool,
    /// It takes no command before.
    quiet_until: u64,
    /// It never gets out of programming.
    stuck: bool,
    // The controller.
    regs: [u32; 64],
    status: u32,
    /// Its command line, and its data lines.
    wedged: u32,
    power_at: u64,
    stable_at: u64,
    later: Vec<(u64, u32)>,
    moving: Option<Move>,
    last_set: Option<(u64, u32, u32)>,
    faults: Vec<Fault>,
}

impl Model {
    pub fn new(sectors: u64) -> Model {
        assert!(sectors % 1024 == 0);
        Model {
            t: 0,
            sectors,
            data: BTreeMap::new(),
            fill: 0,
            plan: Vec::new(),
            for_good: None,
            commands: 0,
            seen: Vec::new(),
            present: true,
            first_version: false,
            standard_capacity: false,
            locked: false,
            csd_form: 1,
            protected: 0,
            four_lines: true,
            high_speed: true,
            gets_up_after: 3,
            program_ns: 700_000,
            broken_line: false,
            lies: (false, false),
            names: Vec::new(),
            asked_modes: false,
            switch_fails: false,
            zero_address: 0,
            version: 2,
            reset_hangs: false,
            clock_hangs: false,
            clock_hangs_above: None,
            input_hz: HOST_HZ,
            jump: None,
            tells: false,
            noisy: false,
            out_at_reset: false,
            sleeps: 0,
            asleep: 0..usize::MAX,
            oversleeps: 0,
            overslept: 0..usize::MAX,
            pauses: 0,
            block_ns: 0,
            lines_hang: false,
            end_untold: false,
            cache: None,
            refuses_look: None,
            look_ns: 0,
            writes: 0,
            told_at: None,
            // Whoever had the card before us has left it here.
            state: State::Transfer,
            application: false,
            asked: 0,
            card_lines: 4,
            card_fast: true,
            told: 0,
            busy_until: 0,
            ready_from: 0,
            pulled_up: true,
            quiet_until: 0,
            stuck: false,
            // It has left the controller with interrupts on, 1.8 V, and with events.
            regs: core::array::from_fn(|i| match i * 4 {
                0x28 => 0x0f06,
                0x34 | 0x38 => 0x00ff_00ff,
                0x3c => 1 << 19,
                _ => 0,
            }),
            status: 0x83,
            wedged: 0,
            power_at: 0,
            stable_at: 0,
            later: Vec::new(),
            moving: None,
            last_set: None,
            faults: Vec::new(),
        }
    }

    fn reg(&mut self, at: u32) -> &mut u32 {
        &mut self.regs[at as usize / 4]
    }

    /// Rounded up, so that a clock a hair above a limit is above it here.
    fn card_hz(&mut self) -> u32 {
        let c = *self.reg(0x2c);
        if c & 5 != 5 {
            return 0;
        }
        self.divided(c)
    }

    fn divided(&self, c: u32) -> u32 {
        let n = c >> 8 & 0xff | (c >> 6 & 3) << 8;
        if n == 0 { self.input_hz } else { self.input_hz.div_ceil(2 * n) }
    }

    fn raise(&mut self, after: u64, bits: u32) {
        self.later.push((self.t.saturating_add(after), bits));
    }

    fn arrive(&mut self) {
        let t = self.t;
        let mut now = 0;
        self.later.retain(|(at, bits)| {
            if *at <= t {
                now |= bits;
            }
            *at > t
        });
        now &= self.regs[0x34 / 4] | !0xc0;
        assert!(now & !self.regs[0x34 / 4] == 0, "an event {now:#x} that is not switched on");
        self.status |= now;
        if now & 0xffff_0000 != 0 {
            self.status |= 1 << 15;
        }
        if self.state == State::Programming && t >= self.busy_until {
            self.state = State::Transfer;
        }
    }

    /// Two writes to registers within two rounds of a slow clock: the first one is lost. Here also within the 10 us
    /// that Linux waits when the clock is off, though nobody says that it needs them.
    fn lost(&mut self, at: u32) {
        let hz = self.card_hz();
        let apart = if hz == 0 { 10_000 } else { 2_000_000_000 / hz as u64 };
        if let Some((when, reg, old)) = self.last_set {
            if hz <= 400_000 && reg != 0x20 && at != 0x20 && self.t - when < apart {
                self.regs[reg as usize / 4] = old;
                panic!("the write to {reg:#x} is lost: the next one, to {at:#x}, came {} ns later", self.t - when);
            }
        }
    }

    /// Whether all that it took is where it stays without power.
    pub fn programmed(&mut self) -> bool {
        self.arrive();
        self.state == State::Transfer
    }

    /// It goes on programming for so long, as one does that puts its own store in order.
    pub fn tidies(&mut self, ns: u64) {
        self.state = State::Programming;
        self.busy_until = self.t + ns;
    }

    /// This stands where the controller has the answer to its own CMD12, until something else does.
    pub fn stands(&mut self, what: u32) {
        *self.reg(0x1c) = what;
    }

    /// The card leaves the slot, or another one comes into it, and the controller sees that if it can.
    pub fn moved(&mut self) {
        if self.tells {
            self.status |= 0x80 & self.regs[0x34 / 4];
        }
    }

    /// The event that a command is over, and what comes with it.
    fn over(&mut self, after: u64, bits: u32) {
        let out = self.has(Fault::OutAndIn) as u32;
        if bits & 2 != 0 && self.has(Fault::BusyLong) {
            self.raise(after, 1 << 20);
            let long = after.saturating_add(300_000_000);
            self.raise(long, bits | out << 7);
            self.busy_until = self.busy_until.max(self.t.saturating_add(long));
            self.ready_from = self.busy_until.saturating_add(150_000);
            return;
        }
        self.raise(after, bits | out << 7);
    }

    fn nap(&mut self) {
        self.t += if self.asleep.contains(&self.commands) { self.sleeps } else { 0 };
    }

    fn has(&self, f: Fault) -> bool {
        self.faults.contains(&f)
    }

    /// Notes what the card says in an answer that arrives.
    fn told(&mut self, answer: u32) {
        if answer & 0xfd39_a008 != 0 {
            self.told_at = Some(self.commands);
        }
    }

    fn card_status(&mut self) -> u32 {
        let ready = match self.state {
            State::Programming => self.busy_until != u64::MAX && self.t + self.program_ns / 2 >= self.busy_until,
            State::Transfer => self.t >= self.ready_from,
            State::Standby | State::Idle => true,
            _ => false,
        } as u32;
        let a = (self.state as u32) << 9 | ready << 8 | self.told | (self.locked as u32) << 25 | (self.application as u32) << 5;
        self.told = 0;
        a
    }

    fn command(&mut self, word: u32) {
        if let Some((_, hz)) = self.jump.filter(|(n, _)| self.commands + 1 >= *n) {
            self.input_hz = hz;
        }
        let hz = self.card_hz();
        assert!(hz != 0, "a command without a clock");
        assert!(*self.reg(0x28) >> 8 & 0xf == 0xf, "a command without power");
        assert!(self.t >= self.quiet_until, "a command less than a millisecond after CMD0");
        assert!(self.t - self.power_at > 1_000_000 + 74_000_000_000 / hz as u64, "a command before the card has its supply");
        assert!(*self.reg(0x3c) >> 16 & 8 == 0, "1.8 V");
        let (index, argument) = ((word >> 24 & 0x3f) as u8, *self.reg(8));
        let ending = index == 12;
        assert!(self.moving.is_none() || matches!(index, 12 | 13), "CMD{index} while data is on its way");
        self.commands += 1;
        self.seen.push(index);
        self.faults = self.plan.iter().filter(|(n, _)| *n == self.commands).map(|(_, f)| *f).collect();
        self.faults.extend(self.for_good.filter(|(n, _)| self.commands >= *n).map(|(_, f)| f));
        // The first look is at the function that tells where the others are.
        if let (48, Some((which, f))) = (index, self.refuses_look) {
            if which == (argument >> 27 != 0) as usize {
                self.faults.push(f);
            }
        }
        if self.has(Fault::Removed) {
            self.present = false;
            self.moved();
        }
        if self.has(Fault::Swapped) {
            self.moved();
            self.state = State::Idle;
            self.fill = 0x77;
            self.data.clear();
        }
        if self.has(Fault::Silence) {
            return;
        }
        if self.has(Fault::Wedged) {
            self.wedged = 3;
        }
        if self.has(Fault::Deselected) {
            self.state = State::Standby;
        }
        if self.noisy {
            self.status |= 0xc0 & self.regs[0x34 / 4];
        }
        let long = matches!(index, 2 | 9);
        let application = core::mem::replace(&mut self.application, false);
        if !self.present || self.has(Fault::NoAnswer) {
            // The card may have done it all the same, but not here.
            self.raise(500_000, if word >> 16 & 3 == 0 { 1 } else { 1 << 16 });
            return;
        }
        // In which form its answer comes, and whether the controller was told so.
        let form = word >> 16 & 0x1b;
        let plain = application && index == 41;
        let want = match index {
            0 => 0,
            _ if long => 0x09,
            _ if plain => 0x02,
            7 | 12 => 0x1b,
            _ => 0x1a,
        };
        assert!(form == want, "CMD{index} (application: {application}) with the answer's form {form:#x}, not {want:#x}");
        let Some(mut a) = self.answer(index, application, argument, word) else {
            self.told |= 1 << 22; // illegal
            self.raise(500_000, 1 << 16);
            return;
        };
        for f in &self.faults {
            match f {
                Fault::Says(bits) => a[0] |= bits,
                Fault::LeavesOut(bits) => a[0] &= !bits,
                _ => {}
            }
        }
        let keep = self.regs[0x1c / 4];
        self.regs[4..8].copy_from_slice(&a);
        if !long {
            self.regs[0x1c / 4] = keep;
        }
        if self.has(Fault::AnswerSpoiled) {
            // The controller has it, and says that it is not to be read.
            self.moving = None;
            self.raise(60_000, 1 << 17 | 1);
            return;
        }
        if !long && !plain && index != 8 && index != 3 {
            self.told(a[0]);
        }
        if word >> 16 & 3 == 3 {
            let busy = self.busy_until.saturating_sub(self.t);
            self.raise(3_000, 1);
            self.over(busy.saturating_add(5_000), 2);
        } else if word >> 21 & 1 == 1 {
            self.raise(3_000, 1);
        } else {
            self.over(3_000, 1);
        }
        if word >> 21 & 1 == 1 {
            assert!(*self.reg(0x2c) >> 16 & 0xf == 0xe, "data with a short time to wait");
            assert!(self.moving.is_some(), "CMD{index} has no data, and the controller waits for some");
            assert!(!ending);
            self.next_block();
        } else {
            assert!(self.moving.is_none() || matches!(index, 13), "CMD{index} has data, and the controller was not told");
        }
    }

    fn answer(&mut self, index: u8, application: bool, argument: u32, word: u32) -> Option<[u32; 4]> {
        use State::*;
        let hz = self.card_hz();
        let addressed = argument >> 16 == ADDRESS;
        let one = |a: u32| Some([a, 0, 0, 0]);
        if matches!(self.state, Idle | Ready | Ident) || index == 0 {
            if self.fill != 0 && hz > 400_000 {
                return None; // the driver cannot know yet that this is another card
            }
            assert!((200_000..=400_000).contains(&hz), "{hz} Hz for a card that nobody knows yet");
        }
        if self.state == Transfer && !matches!(index, 0 | 12 | 13) {
            assert!(self.t >= self.ready_from, "CMD{index} to a card that is not ready");
        }
        assert!(self.asked_modes || !matches!((index, application), (17 | 18 | 24 | 25 | 48, _) | (6 | 42 | 51, true)), "CMD{index} before the card has said at which voltage it is");
        match (index, application, self.state) {
            (0, _, _) => {
                self.asked_modes = false;
                self.pulled_up = true;
                // Linux gives it that long. The standard asks for less.
                self.quiet_until = self.t + 1_000_000;
                (self.state, self.asked, self.card_lines, self.card_fast, self.told) = (Idle, 0, 1, false, 0);
                one(0)
            }
            (11, _, _) => panic!("1.8 V is asked for"),
            (8, _, Idle) if !self.first_version => one(argument & 0xfff),
            (55, _, Idle) => {
                self.application = true;
                one(self.card_status())
            }
            (41, true, Idle) => {
                assert!(argument & 1 << 24 == 0, "1.8 V is asked for");
                assert!(argument & 0x0030_0000 != 0 && argument & 1 << 30 != 0);
                self.asked += 1;
                if self.asked < self.gets_up_after {
                    return one(0x00ff_8000);
                }
                self.state = Ready;
                one(0x80ff_8000 | (!self.standard_capacity as u32) << 30)
            }
            (2, _, Ready) => {
                self.state = Ident;
                Some([1, 2, 3, 4])
            }
            (3, _, Ident) | (3, _, Standby) => {
                self.state = Standby;
                if self.zero_address > 0 {
                    self.zero_address -= 1;
                    return one(3 << 9 | 1 << 8);
                }
                one(ADDRESS << 16 | 3 << 9 | 1 << 8)
            }
            (9, _, Standby) if addressed => {
                let size = (self.sectors / 1024 - 1) as u128;
                let csd = (self.csd_form as u128) << 126 | 0x0e << 112 | size << 48 | (self.protected as u128) << 12 | 0xa5;
                let r = csd >> 8;
                Some([r as u32, (r >> 32) as u32, (r >> 64) as u32, (r >> 96) as u32])
            }
            (7, _, Standby) if addressed => {
                let a = self.card_status();
                self.state = Transfer;
                self.ready_from = self.t + 200_000;
                self.busy_until = if self.has(Fault::BusyForEver) { u64::MAX } else { 0 };
                one(a)
            }
            (13, _, s) if addressed && !matches!(s, Idle | Ready | Ident) => one(self.card_status()),
            (12, _, Sending) | (12, _, Receiving) => {
                assert!(word >> 22 & 3 == 3, "a CMD12 that is not marked as one that ends");
                let a = self.card_status();
                self.stop();
                self.moving = None;
                if self.stuck || self.has(Fault::BusyForEver) {
                    self.busy_until = u64::MAX;
                }
                one(a)
            }
            (55, _, Transfer) if addressed => {
                self.application = true;
                one(self.card_status())
            }
            (42, true, Transfer) => {
                self.pulled_up = argument & 1 == 1;
                one(self.card_status())
            }
            (6, true, Transfer) => {
                assert!(argument == 2 && self.four_lines && !self.pulled_up);
                self.card_lines = 4;
                one(self.card_status())
            }
            (51, true, Transfer) => {
                let scr = std::vec![0x02, 0x01 | (self.four_lines as u8) << 2, 0, (self.cache.is_some() as u8) << 2, 0, 0, 0, 0];
                self.special(8, scr)
            }
            (48, false, Transfer) => {
                let on = self.cache.expect("CMD48 to a card that has none");
                assert!(argument >> 31 == 0 && argument >> 26 & 1 == 0);
                let (function, at, n) = (argument >> 27, (argument >> 9 & 0x1_ffff) as usize, (argument & 0x1ff) as usize + 1);
                assert!(at % SECTOR + n <= SECTOR, "over the end of a page");
                self.special(SECTOR, extension(function, on).into_iter().skip(at).take(n).chain(std::iter::repeat(0xff)).take(SECTOR).collect())
            }
            (6, false, Transfer) => {
                if !core::mem::replace(&mut self.asked_modes, true) {
                    assert!(argument >> 31 == 0, "a switch before the card has said at which voltage it is");
                    assert!(hz <= 400_000 && *self.reg(0x28) & 2 == 0, "the question for the voltage at {hz} Hz, or over four lines");
                }
                let mut s = std::vec![0u8; 64];
                (s[12], s[13]) = (0x80, 0x01 | (self.high_speed as u8) << 1);
                if !self.names.is_empty() {
                    [s[12], s[13]] = self.names.remove(0).to_be_bytes();
                }
                if argument & 0xf == 1 && self.high_speed && !(argument >> 31 == 1 && self.switch_fails) {
                    s[16] = 1;
                    if argument >> 31 == 1 {
                        self.card_fast = true;
                    }
                } else if argument & 0xf == 1 {
                    s[16] = 0xf;
                }
                self.special(64, s)
            }
            (17 | 18 | 24 | 25, _, Transfer) => {
                let a = self.card_status();
                let to_host = index < 20;
                let several = matches!(index, 18 | 25);
                let count = *self.reg(4) >> 16;
                assert!(*self.reg(4) & 0xfff == 512);
                assert!(several == (word >> 5 & 1 == 1), "one block or several?");
                assert!(!several || word >> 2 & 3 == to_host as u32, "who ends a transfer of several blocks?");
                assert!(several || count == 1);
                assert!((word >> 4 & 1 == 1) == to_host, "the wrong way");
                assert!(word >> 1 & 1 == 1, "blocks that nobody counts");
                if argument as u64 >= self.sectors {
                    return one(a | 1 << 31);
                }
                self.moving = Some(Move {
                    to_host,
                    at: argument as u64,
                    size: SECTOR,
                    left: count,
                    number: 0,
                    several,
                    special: None,
                    buffer: Vec::new(),
                    cursor: 0,
                    open: false,
                });
                self.state = if to_host { Sending } else { Receiving };
                one(a)
            }
            _ => None,
        }
    }

    fn special(&mut self, size: usize, what: Vec<u8>) -> Option<[u32; 4]> {
        let a = self.card_status();
        assert!(*self.reg(4) == (size as u32 | 1 << 16), "a block of another size");
        self.moving = Some(Move {
            to_host: true,
            at: 0,
            size,
            left: 1,
            number: 0,
            several: false,
            special: Some(what),
            buffer: Vec::new(),
            cursor: 0,
            open: false,
        });
        self.state = State::Sending;
        Some([a, 0, 0, 0])
    }

    fn stop(&mut self) {
        if self.state == State::Receiving {
            self.state = State::Programming;
            self.busy_until = self.t + self.program_ns;
            self.ready_from = self.busy_until + 150_000;
        } else {
            self.state = State::Transfer;
        }
    }

    /// Both sides have to agree on lines and speed, or nothing but wrong checksums comes over.
    fn agree(&mut self) -> bool {
        let control = *self.reg(0x28);
        let hz = self.card_hz();
        let lines = if control & 2 != 0 { 4 } else { 1 };
        lines == self.card_lines && (hz <= 25_000_000 || (self.card_fast && control & 4 != 0 && hz <= 50_000_000)) && !(self.broken_line && lines == 4)
    }

    fn next_block(&mut self) {
        let agree = self.agree();
        let Some(m) = self.moving.as_mut() else { return };
        let (n, to_host) = (m.number, m.to_host);
        if !agree || self.faults.contains(&Fault::DataSpoiled(n)) {
            m.open = false;
            self.raise(20_000, 1 << 21);
            return;
        }
        if self.faults.contains(&Fault::DataLate(n)) || self.faults.contains(&Fault::DataNever(n)) {
            m.open = false;
            if self.faults.contains(&Fault::DataLate(n)) {
                self.raise(400_000_000, 1 << 20);
            }
            return;
        }
        m.cursor = 0;
        m.open = true;
        if to_host {
            m.buffer = match &m.special {
                Some(s) => s.clone(),
                None => Vec::new(),
            };
            if m.special.is_none() {
                let at = m.at + n as u64;
                let mut s = self.data.get(&at).copied().unwrap_or([self.fill; SECTOR]);
                let (four, fast) = (self.regs[0x28 / 4] & 2 != 0, self.regs[0x28 / 4] & 4 != 0);
                s[100] ^= (self.lies.0 && four || self.lies.1 && fast) as u8;
                self.moving.as_mut().unwrap().buffer = s.to_vec();
            }
            let look = if self.seen.last() == Some(&48) { self.look_ns } else { 0 };
            self.raise(20_000 + self.block_ns + look, 1 << 5);
        } else {
            m.buffer = Vec::new();
            self.raise(2_000 + self.block_ns, 1 << 4);
        }
    }

    fn block_over(&mut self) {
        let m = self.moving.as_mut().unwrap();
        m.open = false;
        m.number += 1;
        m.left -= 1;
        if !m.to_host {
            let (at, mut s) = (m.at + m.number as u64 - 1, [0u8; SECTOR]);
            s.copy_from_slice(&m.buffer);
            assert!(at < self.sectors);
            self.data.insert(at, s);
        }
        let m = self.moving.as_ref().unwrap();
        if m.left > 0 {
            self.next_block();
            return;
        }
        let (several, to_host) = (m.several, m.to_host);
        self.moving = None;
        let end = self.faults.iter().fold(0, |all, f| if let Fault::SaysAtTheEnd(bits) = f { all | bits } else { all });
        let busy = if to_host { 0 } else { self.program_ns / 2 };
        if several && !to_host {
            // The card waits for the next block, or for a CMD12, and says in the answer to that what was wrong.
            self.told |= end;
            if self.has(Fault::BusyForEver) {
                self.stuck = true;
                return;
            }
            if self.has(Fault::EndNever) {
                return;
            }
            return self.over(5_000 + busy, 2);
        }
        let spoiled = several && self.has(Fault::EndSpoiled);
        if several {
            let a = self.card_status() | end;
            if !spoiled {
                self.told(a);
            }
            if !self.end_untold {
                *self.reg(0x1c) = if spoiled { !0 } else { a };
            }
        }
        if to_host {
            self.told |= self.faults.iter().fold(0, |all, f| if let Fault::SaysAfterwards(bits) = f { all | bits } else { all });
        }
        if !self.has(Fault::SendsOn) {
            self.stop();
        }
        if !to_host && self.has(Fault::BusyForEver) {
            self.busy_until = u64::MAX;
        }
        if self.has(Fault::EndNever) {
            return;
        }
        self.over(5_000 + busy, 2 | (spoiled as u32) << 24);
    }
}

/// The registers of one of the card's extensions. The first tells where the others are.
fn extension(function: u32, cache: bool) -> Vec<u8> {
    let mut r = std::vec![0; 0x800];
    let mut put = |at: usize, bytes: &[u8]| r[at..at + bytes.len()].copy_from_slice(bytes);
    match function {
        0 => {
            put(2, &[112, 0, 2]);
            // Power management comes first, with two sets of registers.
            put(16, &[1, 0]);
            put(16 + 40, &[72, 0, 2, 0]);
            put(16 + 44, &(1u32 << 18).to_le_bytes());
            put(16 + 48, &(1u32 << 18 | 0x200).to_le_bytes());
            put(72, &[2, 0]);
            put(72 + 40, &[0, 0, 1, 0]);
            put(72 + 44, &(PERFORMANCE.0 << 18 | PERFORMANCE.1).to_le_bytes());
        }
        n if n == PERFORMANCE.0 => {
            let at = PERFORMANCE.1 as usize;
            // It has a cache, and all around the switch says something else than the switch.
            put(at, &[1, 1, 3, 0, 1, 0, 31]);
            put(at + 257, &[1 - cache as u8, 3 * (1 - cache as u8), 0, cache as u8 | 0xfe, 0, 1 - cache as u8]);
        }
        _ => {}
    }
    r
}

/// The number of the function, and where its registers begin.
const PERFORMANCE: (u32, u32) = (5, 0x400);

impl Regs for Model {
    fn get(&mut self, at: u32) -> u32 {
        assert!(at % 4 == 0 && at < 256);
        self.t += 60;
        self.arrive();
        match at {
            0x20 => {
                let m = self.moving.as_mut().expect("the data port has nothing");
                assert!(m.to_host && m.open, "the data port has nothing");
                let c = m.cursor;
                let w = u32::from_le_bytes([m.buffer[c], m.buffer[c + 1], m.buffer[c + 2], m.buffer[c + 3]]);
                m.cursor += 4;
                if m.cursor == m.size {
                    self.block_over();
                }
                w
            }
            0x24 => {
                let commanding = self.later.iter().any(|(_, b)| b & 0x000f_0001 != 0) as u32;
                let stuck = self.has(Fault::Silence) as u32;
                (commanding | stuck) | self.wedged | (self.moving.is_some() as u32) << 1
            }
            0x30 => self.status,
            0x2c => *self.reg(at) & !((self.t < self.stable_at) as u32 * 2),
            0xfc => self.version << 16,
            _ => *self.reg(at),
        }
    }

    fn set(&mut self, at: u32, value: u32) {
        assert!(at % 4 == 0 && at < 256);
        self.t += 60;
        self.arrive();
        self.lost(at);
        self.last_set = Some((self.t, at, *self.reg(at)));
        self.writes += 1;
        match at {
            0x20 => {
                let m = self.moving.as_mut().expect("the data port takes nothing");
                assert!(!m.to_host && m.open, "the data port takes nothing");
                m.buffer.extend_from_slice(&value.to_le_bytes());
                if m.buffer.len() == m.size {
                    self.block_over();
                    if self.moving.is_none() {
                        self.nap();
                    }
                }
            }
            0x2c => {
                let before = *self.reg(0x2c);
                let divider = 0xffc0;
                if value & 1 << 24 != 0 {
                    self.regs = [0; 64];
                    (self.status, self.moving, self.wedged) = (0, None, 0);
                    self.later.clear();
                    *self.reg(0x2c) = if self.reset_hangs { 1 << 24 } else { 0 };
                    if self.tells && self.present {
                        self.raise(100_000, 0x40);
                    }
                    return;
                }
                assert!(before & 4 == 0 || before & divider == value & divider, "the clock changes while the card has it");
                let lines = value >> 25 & 3;
                if lines != 0 && self.lines_hang {
                    *self.reg(0x2c) = value;
                    return;
                }
                // Both at once do nothing in QEMU up to 11.0.0, which says that they have.
                if matches!(lines, 1 | 2) {
                    let mine = if lines == 1 { 0x000f_0001 } else { 0xfff0_ff3e };
                    self.later.iter_mut().for_each(|(_, bits)| *bits &= !mine);
                    self.later.retain(|(_, bits)| *bits != 0);
                    self.wedged &= !lines;
                    if lines == 1 {
                        self.faults.retain(|f| *f != Fault::Silence);
                    } else {
                        self.moving = None;
                        if core::mem::replace(&mut self.out_at_reset, false) {
                            self.moved();
                        }
                    }
                }
                let stable = if value & 1 != 0 { 2 } else { 0 };
                if value & 1 == 1 && (before & 1 == 0 || before & divider != value & divider) {
                    self.stable_at = if self.clock_hangs || self.clock_hangs_above.is_some_and(|hz| self.divided(value) > hz) { u64::MAX } else { self.t + 50_000 };
                }
                assert!(value & 4 == 0 || self.t >= self.stable_at, "the card gets a clock that has not settled");
                *self.reg(0x2c) = value & 0x00ff_fffd | stable;
            }
            0x0c => {
                let busy = self.get(0x24);
                assert!(busy & 1 == 0, "a command while another one is on its way");
                assert!(busy & 2 == 0 || matches!(value >> 24 & 0x3f, 12 | 13), "data while other data is on its way");
                assert!(self.status == 0, "a command over what the last one left: {:#x}", self.status);
                let detection = if self.tells { 0 } else { 0xc0 };
                assert!(self.regs[0x38 / 4] == 0 && self.regs[0x34 / 4] == !detection);
                assert!(!self.later.iter().any(|(_, bits)| bits & 2 != 0), "a command before the last one is over");
                *self.reg(0x0c) = value;
                self.command(value);
                self.nap();
            }
            0x28 => {
                if value >> 8 & 1 == 1 && *self.reg(at) >> 8 & 1 == 0 {
                    assert!(*self.reg(at) >> 9 & 7 == 7, "the power comes on before its voltage is chosen");
                    self.power_at = self.t;
                }
                *self.reg(at) = value;
            }
            0x30 => self.status &= !value,
            0x10..=0x1c | 0x24 | 0x40..=0x4c => panic!("a write to {at:#x}, which only tells"),
            _ => *self.reg(at) = value,
        }
    }

    fn now(&mut self) -> u64 {
        self.t += 20;
        self.t
    }

    fn pause(&mut self, ns: u64) {
        self.pauses += 1;
        self.t += ns + if self.overslept.contains(&self.pauses) { self.oversleeps } else { 0 };
    }
}
