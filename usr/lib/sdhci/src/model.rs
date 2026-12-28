// A controller and a card that are made up. It ends the test when it is asked for something that the
// standards do not allow, and it can be told to go wrong at any command.

use crate::card::{Regs, SECTOR};
use std::collections::BTreeMap;
use std::vec::Vec;

pub const HOST_HZ: u32 = 100_000_000;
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
    /// Block `n` never comes, or is never taken.
    DataLate(u32),
    /// The card's answer has these bits as well.
    Says(u32),
    /// So does its answer at the end of several blocks.
    SaysAtTheEnd(u32),
    /// It goes on being busy after a write, for ever.
    BusyForEver,
    /// It is taken out.
    Removed,
    /// Another one is there instead.
    Swapped,
    /// It is taken out and put in again just when the command is over, and answers as if nothing had been.
    OutAndIn,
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
    /// Commands so far.
    pub commands: usize,
    pub seen: Vec<u8>,
    pub present: bool,
    // What kind of card.
    pub first_version: bool,
    pub standard_capacity: bool,
    pub locked: bool,
    pub csd_form: u32,
    pub protected: bool,
    pub four_lines: bool,
    pub high_speed: bool,
    pub gets_up_after: u32,
    pub program_ns: u64,
    /// Its second line of four is broken.
    pub broken_line: bool,
    pub zero_address_first: bool,
    pub version: u32,
    pub reset_hangs: bool,
    pub input_hz: u32,
    /// The controller sees whether there is a card.
    pub tells: bool,
    /// Its line for that goes up and down for no reason.
    pub noisy: bool,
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
    // The controller.
    regs: [u32; 64],
    status: u32,
    later: Vec<(u64, u32)>,
    moving: Option<Move>,
    last_set: Option<(u64, u32, u32)>,
    fault: Option<Fault>,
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
            commands: 0,
            seen: Vec::new(),
            present: true,
            first_version: false,
            standard_capacity: false,
            locked: false,
            csd_form: 1,
            protected: false,
            four_lines: true,
            high_speed: true,
            gets_up_after: 3,
            program_ns: 700_000,
            broken_line: false,
            zero_address_first: false,
            version: 2,
            reset_hangs: false,
            input_hz: HOST_HZ,
            tells: false,
            noisy: false,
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
            regs: [0; 64],
            status: 0,
            later: Vec::new(),
            moving: None,
            last_set: None,
            fault: None,
        }
    }

    fn reg(&mut self, at: u32) -> &mut u32 {
        &mut self.regs[at as usize / 4]
    }

    fn card_hz(&mut self) -> u32 {
        let c = *self.reg(0x2c);
        if c & 5 != 5 {
            return 0;
        }
        let n = c >> 8 & 0xff | (c >> 6 & 3) << 8;
        if n == 0 { self.input_hz } else { self.input_hz / (2 * n) }
    }

    fn raise(&mut self, after: u64, bits: u32) {
        self.later.push((self.t + after, bits));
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

    /// Two writes to registers within two rounds of a slow clock: the first one is lost.
    fn lost(&mut self, at: u32) {
        let hz = self.card_hz();
        if let Some((when, reg, old)) = self.last_set {
            if hz != 0 && hz <= 400_000 && reg != 0x20 && at != 0x20 && self.t - when < 2_000_000_000 / hz as u64 {
                self.regs[reg as usize / 4] = old;
                panic!("the write to {reg:#x} is lost: the next one, to {at:#x}, came {} ns later", self.t - when);
            }
        }
    }

    /// The card leaves the slot, or another one comes into it, and the controller sees that if it can.
    pub fn moved(&mut self) {
        if self.tells {
            self.status |= 0x80 & self.regs[0x34 / 4];
        }
    }

    /// The event that a command is over, and what comes with it.
    fn over(&mut self, after: u64, bits: u32) {
        let out = matches!(self.fault, Some(Fault::OutAndIn)) as u32;
        self.raise(after, bits | out << 7);
    }

    fn says(&mut self, bits: u32) -> u32 {
        if bits & !(3 << 22) != 0 {
            self.told_at = Some(self.commands);
        }
        bits
    }

    fn card_status(&mut self) -> u32 {
        let ready = matches!(self.state, State::Transfer | State::Standby | State::Idle) as u32;
        let a = (self.state as u32) << 9 | ready << 8 | self.told | (self.locked as u32) << 25 | (self.application as u32) << 5;
        self.told = 0;
        a
    }

    fn command(&mut self, word: u32) {
        let hz = self.card_hz();
        assert!(hz != 0, "a command without a clock");
        assert!(*self.reg(0x28) >> 8 & 1 == 1, "a command without power");
        let (index, argument) = ((word >> 24 & 0x3f) as u8, *self.reg(8));
        let ending = index == 12;
        assert!(self.moving.is_none() || matches!(index, 12 | 13), "CMD{index} while data is on its way");
        self.commands += 1;
        self.seen.push(index);
        self.fault = self.plan.iter().find(|(n, _)| *n == self.commands).map(|(_, f)| *f);
        match self.fault {
            Some(Fault::Removed) => {
                self.present = false;
                self.moved();
            }
            Some(Fault::Swapped) => {
                self.moved();
                self.state = State::Idle;
                self.fill = 0x77;
                self.data.clear();
            }
            Some(Fault::Silence) => return,
            _ => {}
        }
        if self.noisy {
            self.status |= 0xc0 & self.regs[0x34 / 4];
        }
        let long = matches!(index, 2 | 9);
        let application = core::mem::replace(&mut self.application, false);
        if !self.present || matches!(self.fault, Some(Fault::NoAnswer)) {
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
        if let Some(Fault::Says(bits)) = self.fault {
            a[0] |= self.says(bits);
        }
        let keep = self.regs[0x1c / 4];
        self.regs[4..8].copy_from_slice(&a);
        if !long {
            self.regs[0x1c / 4] = keep;
        }
        if matches!(self.fault, Some(Fault::AnswerSpoiled)) {
            self.moving = None;
            self.raise(60_000, 1 << 17);
            return;
        }
        if word >> 16 & 3 == 3 {
            let busy = self.busy_until.saturating_sub(self.t);
            self.raise(3_000, 1);
            self.over(busy + 5_000, 2);
        } else if word >> 21 & 1 == 1 {
            self.raise(3_000, 1);
        } else {
            self.over(3_000, 1);
        }
        if word >> 21 & 1 == 1 {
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
        match (index, application, self.state) {
            (0, _, _) => {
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
                if core::mem::replace(&mut self.zero_address_first, false) {
                    return one(3 << 9 | 1 << 8);
                }
                one(ADDRESS << 16 | 3 << 9 | 1 << 8)
            }
            (9, _, Standby) if addressed => {
                let size = (self.sectors / 1024 - 1) as u128;
                let csd = (self.csd_form as u128) << 126 | size << 48 | (self.protected as u128) << 12 | 0xa5;
                let r = csd >> 8;
                Some([r as u32, (r >> 32) as u32, (r >> 64) as u32, (r >> 96) as u32])
            }
            (7, _, Standby) if addressed => {
                let a = self.card_status();
                self.state = Transfer;
                one(a)
            }
            (13, _, s) if addressed && !matches!(s, Idle | Ready | Ident) => one(self.card_status()),
            (12, _, Sending) | (12, _, Receiving) => {
                assert!(word >> 22 & 3 == 3, "a CMD12 that is not marked as one that ends");
                let a = self.card_status();
                self.stop();
                self.moving = None;
                one(a)
            }
            (55, _, Transfer) if addressed => {
                self.application = true;
                one(self.card_status())
            }
            (42, true, Transfer) => one(self.card_status()),
            (6, true, Transfer) => {
                assert!(argument == 2 && self.four_lines);
                self.card_lines = 4;
                one(self.card_status())
            }
            (51, true, Transfer) => {
                let scr = std::vec![0x02, 0x01 | (self.four_lines as u8) << 2, 0, 0, 0, 0, 0, 0];
                self.special(8, scr)
            }
            (6, false, Transfer) => {
                let mut s = std::vec![0u8; 64];
                (s[12], s[13]) = (0x80, 0x01 | (self.high_speed as u8) << 1);
                if argument & 0xf == 1 && self.high_speed {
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
                assert!(!several || word >> 2 & 3 == 1, "a transfer of several blocks that nobody ends");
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
        match self.fault {
            Some(Fault::DataSpoiled(k)) if k == n => {
                m.open = false;
                self.raise(20_000, 1 << 21);
                return;
            }
            Some(Fault::DataLate(k)) if k == n => {
                m.open = false;
                self.raise(400_000_000, 1 << 20);
                return;
            }
            _ if !agree => {
                m.open = false;
                self.raise(20_000, 1 << 21);
                return;
            }
            _ => {}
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
                let s = self.data.get(&at).copied().unwrap_or([self.fill; SECTOR]);
                self.moving.as_mut().unwrap().buffer = s.to_vec();
            }
            self.raise(20_000, 1 << 5);
        } else {
            m.buffer = Vec::new();
            self.raise(2_000, 1 << 4);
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
        if several {
            let mut a = self.card_status();
            if let Some(Fault::SaysAtTheEnd(bits)) = self.fault {
                a |= self.says(bits);
            }
            *self.reg(0x1c) = a;
        }
        self.stop();
        if !to_host && matches!(self.fault, Some(Fault::BusyForEver)) {
            self.busy_until = u64::MAX;
        }
        let busy = if to_host { 0 } else { self.program_ns / 2 };
        self.over(5_000 + busy, 2);
    }
}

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
                let stuck = matches!(self.fault, Some(Fault::Silence)) as u32;
                (commanding | stuck) | (self.moving.is_some() as u32) << 1
            }
            0x30 => self.status,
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
                }
            }
            0x2c => {
                let before = *self.reg(0x2c);
                let divider = 0xffc0;
                assert!(before & 4 == 0 || value & 4 == 0 || before & divider == value & divider, "the clock changes while the card has it");
                if value & 1 << 24 != 0 {
                    self.regs = [0; 64];
                    (self.status, self.moving) = (0, None);
                    self.later.clear();
                    *self.reg(0x2c) = if self.reset_hangs { 1 << 24 } else { 0 };
                    if self.tells && self.present {
                        self.raise(100_000, 0x40);
                    }
                    return;
                }
                if value & 3 << 25 != 0 {
                    assert!(value & 3 << 25 == 3 << 25);
                    self.moving = None;
                    self.later.clear();
                    if matches!(self.fault, Some(Fault::Silence)) {
                        self.fault = None;
                    }
                }
                let stable = if value & 1 != 0 { 2 } else { 0 };
                *self.reg(0x2c) = value & 0x00ff_fffd | stable;
            }
            0x0c => {
                let busy = self.get(0x24);
                assert!(busy & 1 == 0, "a command while another one is on its way");
                assert!(busy & 2 == 0 || matches!(value >> 24 & 0x3f, 12 | 13), "data while other data is on its way");
                assert!(self.status == 0, "a command over what the last one left: {:#x}", self.status);
                let detection = if self.tells { 0 } else { 0xc0 };
                assert!(self.regs[0x38 / 4] == 0 && self.regs[0x34 / 4] == !detection);
                *self.reg(0x0c) = value;
                self.command(value);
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
        self.t += ns;
    }
}
