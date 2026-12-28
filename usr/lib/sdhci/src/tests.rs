use crate::card::{Card, Error, Pace, Regs, Slot, SECTOR};
use crate::disk::Disk;
use crate::model::{Fault, Model, HOST_HZ};
use crate::table::{partitions, Extent, TableError};
use std::vec::Vec;
use std::{format, println, vec};

const SECTORS: u64 = 64 * 1024;
const S: usize = SECTOR;

fn bytes(seed: u64, n: usize) -> Vec<u8> {
    let mut x = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1;
    (0..n)
        .map(|_| {
            x ^= x << 13;
            x ^= x >> 7;
            x ^= x << 17;
            (x >> 32) as u8
        })
        .collect()
}

fn model() -> Model {
    let mut m = Model::new(SECTORS);
    m.data.insert(0, bytes(7, S).try_into().unwrap());
    m
}

fn slot(m: &Model) -> Slot {
    if m.tells { Slot::Tells } else { Slot::Mute }
}

fn started(m: &mut Model) -> Card<&mut Model> {
    let slot = slot(m);
    Card::start(m, HOST_HZ, slot, Pace::Best).expect("a good card starts")
}

/// How many commands it takes to start.
fn to_start() -> usize {
    asleep_to_start(0)
}

/// The same for a driver that sleeps after each, and so asks less often whether the card is ready.
fn asleep_to_start(sleeps: u64) -> usize {
    let mut m = model();
    m.sleeps = sleeps;
    let _ = started(&mut m);
    m.commands
}

#[test]
fn a_card_starts_as_fast_as_it_can() {
    for (lines, fast, pace, want) in [
        (true, true, Pace::Best, (50_000_000, 4)),
        (true, false, Pace::Best, (25_000_000, 4)),
        (false, true, Pace::Best, (50_000_000, 1)),
        (false, false, Pace::Best, (25_000_000, 1)),
        (true, true, Pace::Careful, (25_000_000, 1)),
    ] {
        let mut m = model();
        (m.four_lines, m.high_speed) = (lines, fast);
        let c = Card::start(&mut m, HOST_HZ, Slot::Mute, pace).unwrap();
        assert_eq!((c.pace(), c.sectors(), c.read_only()), (want, SECTORS, false));
    }
}

#[test]
fn it_is_only_as_large_as_it_says() {
    for sectors in [1024, 8 * 1024 * 1024, 123_600 * 1024, 1u64 << 32] {
        let mut m = Model::new(sectors);
        assert_eq!(started(&mut m).sectors(), sectors);
    }
}

#[test]
fn whatever_the_input_clock_the_card_gets_what_it_bears() {
    // The model refuses a clock that is too fast or too slow for what the card is just doing.
    for hz in [200_000, 400_000, 400_001, 799_999, 801_000, 25_000_000, 50_000_001, 100_000_000, 199_999_999, 250_000_000, 818_400_000] {
        let mut m = model();
        m.input_hz = hz;
        let c = Card::start(&mut m, hz, Slot::Mute, Pace::Best).unwrap_or_else(|e| panic!("{hz}: {e:?}"));
        assert!(c.pace().0 <= 50_000_000);
    }
    // A rate that is said to be a little more than it is does no harm. One that is said to be less drives the card too fast.
    for (said, is, good) in [(100_000_003, 99_997_560, true), (100_000_003, 100_000_003, true), (102_000_000, 98_000_000, true), (99_997_560, 100_000_003, false)] {
        let mut m = model();
        m.input_hz = is;
        let start = std::panic::AssertUnwindSafe(|| Card::start(&mut m, said, Slot::Mute, Pace::Best).is_ok());
        assert_eq!(std::panic::catch_unwind(start).unwrap_or(false), good, "{said} for {is}");
    }
    for hz in [0, 1, 199_999, 818_400_001, u32::MAX] {
        let mut m = model();
        m.input_hz = hz;
        assert!(matches!(Card::start(&mut m, hz, Slot::Mute, Pace::Best), Err(Error::Unfit(_))), "{hz}");
        assert_eq!(m.writes, 0, "{hz}: the controller is left alone");
    }
}

#[test]
fn what_is_not_driven_is_refused_with_a_reason() {
    let unfit = |set: &dyn Fn(&mut Model), word: &str| {
        let mut m = model();
        set(&mut m);
        match Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Best).err() {
            Some(Error::Unfit(why)) => assert!(why.contains(word), "{why}"),
            other => panic!("{word}: {other:?}"),
        }
    };
    unfit(&|m| m.first_version = true, "first version");
    unfit(&|m| m.standard_capacity = true, "standard capacity");
    unfit(&|m| m.locked = true, "password");
    unfit(&|m| m.csd_form = 0, "form");
    unfit(&|m| m.csd_form = 2, "form");
    unfit(&|m| m.gets_up_after = 1000, "get up");
    unfit(&|m| m.version = 1, "older");
    unfit(&|m| m.plan = vec![(2, Fault::Says(0x200))], "3.3 V");

    unfit(&|m| m.zero_address = 9, "address");

    let mut m = model();
    m.present = false;
    assert_eq!(Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Best).err(), Some(Error::NoCard));
    let third = { let mut m = model(); let _ = started(&mut m); m.seen.iter().position(|c| *c == 3).unwrap() + 1 };
    let mut m = model();
    m.plan = vec![(third, Fault::Says(0x8000))];
    assert!(matches!(Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Careful).err(), Some(Error::Card { index: 3, .. })));
    let mut m = model();
    m.reset_hangs = true;
    assert!(matches!(Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Best).err(), Some(Error::Controller(_))));
}

#[test]
fn a_card_that_is_no_good_at_its_best_is_taken_carefully() {
    let held_back = |set: &dyn Fn(&mut Model)| {
        let mut m = model();
        set(&mut m);
        let mut c = started(&mut m);
        assert_eq!((c.pace(), c.sectors()), ((25_000_000, 1), SECTORS));
        let data = bytes(3, 9 * S);
        let mut back = vec![0; 9 * S];
        c.write(7, &data).unwrap();
        c.settle().unwrap();
        c.read(7, &mut back).unwrap();
        assert!(back == data);
        c.held_back().expect("it says why")
    };
    for (lies, word) in [((true, false), "four lines"), ((false, true), "High Speed")] {
        match held_back(&|m| m.lies = lies) {
            Error::Controller(why) => assert!(why.contains(word), "{why}"),
            other => panic!("{word}: {other:?}"),
        }
    }
    assert!(matches!(held_back(&|m| m.broken_line = true), Error::Command { index: 17, .. }));
    // The same for a fault at any of the commands of a start, once.
    let mut m = model();
    assert_eq!(started(&mut m).held_back(), None);
    let seen = m.seen.clone();
    for (i, index) in seen.iter().enumerate().filter(|(_, index)| ![0, 8].contains(*index)) {
        assert!(matches!(held_back(&|m| m.plan = vec![(i + 1, Fault::NoAnswer)]), Error::Command { index: at, .. } if at == *index), "CMD{index}, the command {}", i + 1);
    }
    // Asked to be careful it has nothing to fall back to, and a fault that stays ends both.
    let mut m = model();
    m.plan = vec![(3, Fault::NoAnswer)];
    assert!(matches!(Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Careful).err(), Some(Error::Command { index: 55, .. })));
    let mut m = model();
    m.plan = (3..200).map(|n| (n, Fault::NoAnswer)).collect();
    assert!(Card::start(&mut m, HOST_HZ, Slot::Mute, Pace::Best).is_err());
    assert!(m.commands < 12, "{} commands", m.commands);
}

/// The Warden waits 10 s for a server that is to be ready, and ends it then without its reason. The server starts the
/// card, reads the first sector for the partitions, and says that it is ready. A card may take a second to get up, some
/// take longer, and it is asked twice when it fails at its best.
#[test]
fn it_is_said_how_it_went_before_nobody_waits_any_more() {
    let slow = |plan| {
        let mut m = model();
        (m.gets_up_after, m.plan) = (190, plan);
        m
    };
    let ready = |m: &mut Model, pace| match Card::start(&mut *m, HOST_HZ, Slot::Mute, pace) {
        Ok(mut c) => (true, c.read(0, &mut [0; S]).is_ok()),
        Err(_) => (false, false),
    };
    let mut m = slow(vec![]);
    assert_eq!(ready(&mut m, Pace::Best), (true, true));
    let (all, up) = (m.commands, m.seen.iter().rposition(|c| *c == 41).unwrap());
    let mut longest = (0, format!(""));
    let mut tried = |plan: Vec<(usize, Fault)>, pace, what: &str| {
        let (mut m, short) = (slow(plan.clone()), (plan[0], plan[plan.len() - 1]));
        let good = ready(&mut m, pace);
        longest = longest.clone().max((m.t, format!("{what}, {short:?}, {pace:?}: {good:?}")));
        (m, good)
    };
    for fault in FAULTS {
        for first in (1..6).chain(up - 2..=all) {
            for last in [first, first + 1, 4 * all] {
                for pace in [Pace::Best, Pace::Careful] {
                    tried((first..=last).map(|n| (n, fault)).collect(), pace, "one kind");
                }
            }
        }
    }
    // A fault that costs the first start, and then others at the first sector.
    let mut both = 0;
    for (first, cause) in (up + 2..=all).flat_map(|n| [Fault::Silence, Fault::DataLate(0)].map(|f| (n, f))) {
        let (m, good) = tried(vec![(first, cause)], Pace::Best, "the first start");
        if good != (true, true) || m.commands < all + up {
            continue;
        }
        for fault in FAULTS {
            for last in [m.commands, m.commands + 1, 2 * m.commands] {
                let plan = [(first, cause)].into_iter().chain((m.commands..=last).map(|n| (n, fault))).collect();
                assert!(tried(plan, Pace::Best, "both").1.0);
                both += 1;
            }
        }
    }
    println!("{both} of both, and the longest: {} ms, {}", longest.0 / 1_000_000, longest.1);
    assert!(both > 900 && (4_000_000_000..8_000_000_000).contains(&longest.0));
}

#[test]
fn a_card_that_stays_at_its_speed_is_left_there() {
    let mut m = model();
    m.switch_fails = true;
    assert_eq!(started(&mut m).pace(), (25_000_000, 4));
}

#[test]
fn a_card_that_was_started_anew_is_gone_at_once() {
    let start = to_start();
    let mut m = model();
    m.plan = vec![(start + 1, Fault::Deselected)];
    let mut c = started(&mut m);
    assert_eq!(c.read(5, &mut [0; S]), Err(Error::Gone));
    assert!(c.regs().commands <= start + 3);
}

#[test]
fn an_address_of_nobody_is_not_taken() {
    let mut m = model();
    m.zero_address = 1;
    let mut c = started(&mut m);
    c.read(0, &mut [0; S]).unwrap();
}

#[test]
fn a_protected_card_is_read_and_not_written() {
    let mut m = model();
    for how in [1, 2, 3] {
        m.protected = how;
        let mut c = started(&mut m);
        assert!(c.read_only());
        c.read(5, &mut [0; S]).unwrap();
        assert_eq!(c.settle(), Ok(()));
        let no = Err(Error::Unfit("the card takes no writes"));
        assert_eq!(c.write(5, &[1; S]), no);
        assert_eq!(c.settle(), no, "a write that did not come to the card is not covered by a flush");
    }
    assert!(!m.seen.contains(&24));
}

#[test]
fn what_was_written_is_read() {
    let mut m = model();
    let mut c = started(&mut m);
    for (at, n) in [(0, 1), (1, 2), (3, 255), (300, 256), (1000, 257), (2000, 513), (SECTORS - 1, 1), (SECTORS - 300, 300)] {
        let data = bytes(at + 1, n * S);
        c.write(at, &data).unwrap();
        c.settle().unwrap();
        let mut back = vec![0; n * S];
        c.read(at, &mut back).unwrap();
        assert!(back == data, "{n} sectors at {at}");
    }
    c.write(9, &[]).unwrap();
    c.read(SECTORS, &mut []).unwrap();
}

#[test]
fn nothing_leaves_the_card() {
    let mut m = model();
    let mut c = started(&mut m);
    let mut two = [0; 2 * S];
    for at in [SECTORS - 1, SECTORS, SECTORS + 1, 1 << 32, u64::MAX - 1, u64::MAX] {
        assert_eq!(c.read(at, &mut two), Err(Error::Argument), "{at}");
        assert_eq!(c.write(at, &two), Err(Error::Argument), "{at}");
    }
    for n in [1, S - 1, S + 1] {
        assert_eq!(c.read(0, &mut two[..n]), Err(Error::Argument));
        assert_eq!(c.write(0, &two[..n]), Err(Error::Argument));
    }
    let after = m.commands;
    let mut again = model();
    let _ = started(&mut again);
    assert_eq!(after, again.commands, "nothing of it came to the card");
}

/// The last block of the card, and what it says when it looks past it.
#[test]
fn the_end_of_the_card_is_no_error_and_elsewhere_it_is() {
    let past = Fault::SaysAtTheEnd(1 << 31);
    let run = |at: u64| {
        let mut m = model();
        let start = to_start();
        m.plan = (start + 1..start + 40).map(|n| (n, past)).collect();
        started(&mut m).read(at, &mut [0; 2 * S])
    };
    assert_eq!(run(SECTORS - 2), Ok(()));
    assert!(matches!(run(SECTORS - 3), Err(Error::Card { index: 18, .. })));
}

const FAULTS: [Fault; 22] = [
    Fault::NoAnswer,
    Fault::AnswerSpoiled,
    Fault::Silence,
    Fault::DataSpoiled(0),
    Fault::DataSpoiled(2),
    Fault::DataLate(0),
    Fault::DataLate(2),
    Fault::Says(1 << 19),
    Fault::Says(1 << 21),
    Fault::Says(1 << 31),
    Fault::SaysAtTheEnd(1 << 21),
    Fault::SaysAtTheEnd(1 << 26),
    Fault::BusyForEver,
    Fault::Removed,
    Fault::Swapped,
    Fault::Says(1 << 3),
    Fault::Says(1 << 23),
    Fault::SaysAtTheEnd(1 << 31),
    Fault::Wedged,
    Fault::BusyLong,
    Fault::EndSpoiled,
    Fault::OutAndIn,
];

fn passing(f: Fault) -> bool {
    !matches!(f, Fault::BusyForEver | Fault::Removed | Fault::Swapped | Fault::OutAndIn)
}

enum Do {
    Write(u64, usize),
    Read(u64, usize),
    Settle,
}

/// Runs the same work with the plan's faults. Whatever comes back without an error has to be true. Says for each
/// step whether it had to fail.
fn work(tells: bool, plan: Vec<(usize, Fault)>, ops: &[Do]) -> (usize, Vec<Result<(), Error>>, Vec<bool>) {
    let (commands, _, results, had_to) = run(tells, 0, plan, ops);
    (commands, results, had_to)
}

/// The same, by a driver that sleeps so long after each command, and also how long it took.
fn run(tells: bool, sleeps: u64, plan: Vec<(usize, Fault)>, ops: &[Do]) -> (usize, u64, Vec<Result<(), Error>>, Vec<bool>) {
    let what = format!("{tells} {sleeps} {plan:?}");
    let one = match plan[..] {
        [(_, f)] => Some(f),
        _ => None,
    };
    let lasting = plan.iter().any(|(_, f)| !passing(*f));
    let mut m = model();
    (m.plan, m.tells, m.sleeps) = (plan, tells, sleeps);
    let (mut results, mut had_to, mut lost) = (Vec::new(), Vec::new(), false);
    // What each sector may hold.
    let mut truth: std::collections::BTreeMap<u64, Vec<Vec<u8>>> = Default::default();
    truth.insert(0, vec![bytes(7, S)]);
    let slot = slot(&m);
    let mut card = match Card::start(&mut m, HOST_HZ, slot, Pace::Best) {
        // It was swapped before anybody knew the first one.
        Ok(mut c) => match c.regs().fill {
            0 => c,
            _ => return (c.regs().commands, 0, vec![], vec![]),
        },
        Err(e) => {
            assert!(m.t < 20_000_000_000 + m.commands as u64 * sleeps, "{what}: {} ns to say {e:?}", m.t);
            // What the wire did is not said of the card.
            if matches!(one, Some(Fault::NoAnswer | Fault::AnswerSpoiled | Fault::Silence | Fault::Wedged)) {
                assert!(!matches!(e, Error::Unfit(_) | Error::NoCard), "{what}: {e:?}");
            }
            if !lasting {
                m.plan.clear();
                let _ = started(&mut m);
            }
            return (m.commands, m.t, vec![Err(e)], vec![]);
        }
    };
    for (i, op) in ops.iter().enumerate() {
        card.regs().told_at = None;
        let r = match op {
            Do::Write(at, n) => {
                let data = bytes(1000 + i as u64, n * S);
                let r = card.write(*at, &data);
                for k in 0..*n {
                    let new = data[k * S..(k + 1) * S].to_vec();
                    let slot = truth.entry(at + k as u64).or_insert_with(|| vec![vec![0; S]]);
                    if r.is_ok() {
                        slot.clear();
                    }
                    slot.push(new);
                }
                r
            }
            Do::Read(at, n) => {
                let mut buf = vec![0xee; n * S];
                let r = card.read(*at, &mut buf);
                if r.is_ok() {
                    for k in 0..*n {
                        let have = &buf[k * S..(k + 1) * S];
                        let zero = vec![vec![0; S]];
                        let may = truth.get(&(at + k as u64)).unwrap_or(&zero);
                        assert!(may.iter().any(|x| x == have), "{what}: sector {} is read wrong", at + k as u64);
                    }
                }
                r
            }
            Do::Settle => card.settle(),
        };
        // What the card itself says while it is written or asked is passed on, and stays.
        let told_at = card.regs().told_at;
        let changes = !matches!(op, Do::Read(..));
        let must = changes && told_at.is_some() || lost && matches!(op, Do::Settle);
        assert!(!must || r.is_err(), "{what}: step {i} says that all is well");
        if let (true, Some(n)) = (changes, told_at) {
            assert!(!card.regs().seen[n..].iter().any(|c| matches!(c, 24 | 25)), "{what}: step {i} is written over the card's word");
        }
        lost |= changes && r.is_err();
        had_to.push(must);
        if changes && r.is_ok() {
            assert!(card.regs().programmed(), "{what}: step {i} is over before the card has programmed");
        }
        let gone = card.gone();
        assert_eq!(gone, matches!(r, Err(Error::Gone)), "{what}: {r:?}");
        results.push(r);
    }
    let gone_at = results.iter().position(|r| *r == Err(Error::Gone));
    if let Some(g) = gone_at {
        assert!(lasting, "{what}: gone, by a fault that passes");
        assert!(results[g..].iter().all(|r| *r == Err(Error::Gone)), "{what}: it came back");
    }
    assert!(m.t < 60_000_000_000 + m.commands as u64 * sleeps, "{what}: {} ns", m.t);
    let other = m.fill != 0;
    if other && gone_at.is_some() {
        assert!(m.data.is_empty(), "{what}: the other card was written");
    }
    // The card holds the last thing that was written with success, and nothing outside.
    if !other {
        for (at, s) in &m.data {
            let may = truth.get(at).unwrap_or_else(|| panic!("{what}: sector {at} was written by nobody"));
            assert!(may.iter().any(|x| x[..] == s[..]), "{what}: sector {at}");
        }
    }
    (m.commands, m.t, results, had_to)
}

const WORK: [Do; 9] = [
    Do::Write(10, 1),
    Do::Read(10, 1),
    Do::Write(20, 4),
    Do::Settle,
    Do::Read(19, 6),
    Do::Write(22, 3),
    Do::Read(20, 5),
    Do::Settle,
    Do::Read(0, 1),
];

#[test]
fn one_fault_at_any_command() {
    let start = to_start();
    for tells in [false, true] {
        let (all, usual, clean, _) = run(tells, 0, vec![], &WORK);
        assert!(clean.iter().all(|r| r.is_ok()));
        let (mut hidden, mut told) = (0, 0);
        for n in 1..=all {
            for f in FAULTS {
                if f == Fault::OutAndIn && !tells {
                    continue;
                }
                let (_, ns, r, had_to) = run(tells, 0, vec![(n, f)], &WORK);
                if matches!(f, Fault::NoAnswer | Fault::AnswerSpoiled | Fault::DataSpoiled(_)) {
                    assert!(ns < usual + 50_000_000, "{n} {f:?}: {ns} ns against {usual}, for an error that is told at once");
                }
                if n <= start {
                    continue;
                }
                if f == Fault::OutAndIn {
                    assert!(r.contains(&Err(Error::Gone)), "{n}: nobody saw that it was out");
                }
                // One that passes is hidden by trying again, but for what the card says of itself.
                if passing(f) {
                    assert!(r.iter().zip(&had_to).all(|(r, must)| r.is_err() == *must), "{n} {f:?}: {r:?} {had_to:?}");
                    *if had_to.contains(&true) { &mut told } else { &mut hidden } += 1;
                }
            }
        }
        println!("{all} commands, {start} of them to start; {hidden} faults that nobody noticed, {told} that were told");
        assert!(hidden > 200 && told > 50);
    }
}

#[test]
fn a_fault_that_comes_again_is_told() {
    let start = to_start();
    for f in [Fault::DataSpoiled(0), Fault::DataLate(0)] {
        for op in [Do::Read(10, 1), Do::Write(10, 1), Do::Read(10, 4), Do::Write(10, 4)] {
            let read = matches!(op, Do::Read(..));
            let plan = (start + 1..start + 30).map(|n| (n, f)).collect();
            let (_, r, _) = work(false, plan, &[op, Do::Settle, Do::Settle]);
            assert!(matches!(r[0], Err(Error::Command { .. })), "{f:?}: {r:?}");
            let after = if read { Ok(()) } else { r[0] };
            assert_eq!(r[1..], [after, after], "a write that is lost stays lost");
        }
    }
}

#[test]
fn some_faults_at_random() {
    let mut x = 88172645463325252u64;
    let mut next = |n: usize| {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        (x % n as u64) as usize
    };
    // A driver that looks at once, one that sees all that a command has brought, and one between them.
    for sleeps in [0, 600_000_000, 350_000_000] {
        let start = asleep_to_start(sleeps);
        let (all, _, clean, _) = run(true, sleeps, vec![], &WORK);
        assert!(clean.iter().all(|r| r.is_ok()));
        for i in 0..1500 {
            let tells = i % 2 == 0;
            let mut fault = || FAULTS[next(if tells { FAULTS.len() } else { FAULTS.len() - 1 })];
            let (a, b, c, d) = (fault(), fault(), fault(), fault());
            // Two at one command, and one more soon after it, where the way back is.
            let at = if i % 8 == 0 { 1 + next(all) } else { start + 1 + next(all - start) };
            run(tells, sleeps, vec![(at, a), (at, b), (at + 1 + next(4), c), (1 + next(all + 10), d)], &WORK);
        }
    }
}

/// The driver comes late and finds the card's answer together with an error of the data. (Astra's cases, and the last.)
#[test]
fn an_answer_that_nobody_has_read_is_read() {
    const WORN: u32 = 1 << 19;
    let (start, slow) = (to_start(), asleep_to_start(600_000_000));
    for tells in [false, true] {
        for (what, blocks, sleeps, plan) in [
            ("the write, and its data late", 1, 600_000_000, vec![(1, Fault::Says(WORN)), (1, Fault::DataLate(0))]),
            ("the same with several", 3, 600_000_000, vec![(1, Fault::Says(WORN)), (1, Fault::DataSpoiled(0))]),
            ("the CMD12, and busy for long", 2, 600_000_000, vec![(1, Fault::DataSpoiled(1)), (3, Fault::Says(WORN)), (3, Fault::BusyLong)]),
            ("the end, and busy for long", 2, 600_000_000, vec![(1, Fault::SaysAtTheEnd(WORN)), (1, Fault::BusyLong)]),
            ("the end, and busy for longer than anybody waits", 2, 0, vec![(1, Fault::SaysAtTheEnd(WORN)), (1, Fault::BusyLong)]),
        ] {
            let plan = plan.into_iter().map(|(n, f)| (asleep_to_start(sleeps) + n, f)).collect();
            let (_, _, r, had_to) = run(tells, sleeps, plan, &[Do::Write(5, blocks), Do::Settle]);
            assert!(matches!(r[0], Err(Error::Card { answer, .. }) if answer & WORN != 0), "{what}: {r:?}");
            assert_eq!((r[1], &had_to[..]), (r[0], &[true, true][..]), "{what}");
        }
        // The same word twice is told twice.
        let mut m = model();
        m.tells = tells;
        let mut c = started(&mut m);
        for (at, more) in [(5, Fault::SaysAtTheEnd(WORN)), (7, Fault::BusyLong)] {
            let n = c.regs().commands;
            c.regs().plan = vec![(n + 1, Fault::SaysAtTheEnd(WORN)), (n + 1, more)];
            assert!(matches!(c.write(at, &[1; 2 * S]), Err(Error::Card { index: 25, .. })), "at {at}");
            assert_eq!(c.regs().seen[n..].iter().filter(|c| **c == 25).count(), 1);
        }
        // One that is spoiled is not believed, whatever it says.
        let plan = vec![(slow + 1, Fault::Says(WORN)), (slow + 1, Fault::AnswerSpoiled)];
        let (_, _, r, _) = run(tells, 600_000_000, plan, &[Do::Write(5, 1), Do::Settle]);
        assert_eq!(r, [Ok(()), Ok(())]);
        // Nor is the end's. That the transfer is over does not make it better, and the write is done again.
        let mut m = model();
        (m.tells, m.plan) = (tells, vec![(start + 1, Fault::EndSpoiled)]);
        let mut c = started(&mut m);
        assert_eq!((c.write(5, &[1; 2 * S]), c.settle()), (Ok(()), Ok(())));
        drop(c);
        assert_eq!(m.seen.iter().filter(|c| **c == 25).count(), 2);
        // Nor is an old one: what a read at the end of the card has left there, when the write has none of its own.
        let plan = vec![(slow + 1, Fault::SaysAtTheEnd(1 << 31)), (slow + 2, Fault::DataSpoiled(0))];
        let (_, _, r, _) = run(tells, 600_000_000, plan, &[Do::Read(SECTORS - 2, 2), Do::Write(5, 2), Do::Settle]);
        assert_eq!(r, [Ok(()), Ok(()), Ok(())]);
        // What is over is over, though its time ran out: the card takes it once.
        let (_, _, r, _) = run(tells, 600_000_000, vec![(slow + 1, Fault::BusyLong)], &[Do::Write(5, 2), Do::Settle]);
        assert_eq!(r, [Ok(()), Ok(())]);
        let mut m = model();
        (m.tells, m.sleeps, m.plan) = (tells, 600_000_000, vec![(slow + 1, Fault::BusyLong)]);
        started(&mut m).write(5, &[1; 2 * S]).unwrap();
        assert_eq!(m.seen.iter().filter(|c| **c == 25).count(), 1);
    }
}

/// The card tells an error once. Wherever in a write or in `settle` that is, on the way back from another fault as well,
/// it is passed on, nothing is written over it, and no later `settle` covers it. (Astra's cases.)
#[test]
fn what_the_card_says_of_itself_is_not_asked_away() {
    const WORN: u32 = 1 << 19;
    let start = to_start();
    for (what, op, plan) in [
        ("settle", Do::Settle, vec![(1, Fault::Says(WORN))]),
        ("settle, after an answer was lost", Do::Settle, vec![(1, Fault::NoAnswer), (2, Fault::Says(WORN))]),
        ("the write", Do::Write(5, 1), vec![(1, Fault::Says(WORN))]),
        ("the status after it", Do::Write(5, 1), vec![(2, Fault::Says(WORN))]),
        ("the end of several", Do::Write(5, 2), vec![(1, Fault::SaysAtTheEnd(WORN))]),
        ("the CMD12 after a spoiled block", Do::Write(5, 2), vec![(1, Fault::DataSpoiled(1)), (3, Fault::Says(WORN))]),
        ("the status after that", Do::Write(5, 2), vec![(1, Fault::DataSpoiled(1)), (4, Fault::Says(WORN))]),
    ] {
        let plan = plan.into_iter().map(|(n, f)| (start + n, f)).collect();
        let (_, r, had_to) = work(false, plan, &[op, Do::Read(9, 1), Do::Settle, Do::Write(6, 1), Do::Settle]);
        assert!(matches!(r[0], Err(Error::Card { answer, .. }) if answer & WORN != 0), "{what}: {r:?}");
        assert_eq!(r[1..], [Ok(()), r[0], Ok(()), r[0]], "{what}");
        assert_eq!(had_to, [true, false, true, false, true], "{what}");
    }
    // That a command came over wrong is the wire's.
    for op in [Do::Settle, Do::Write(5, 1), Do::Write(5, 2)] {
        for n in 1..3 {
            let (_, r, _) = work(false, vec![(start + n, Fault::Says(3 << 22))], &[op_again(&op), Do::Settle]);
            assert_eq!(r, [Ok(()), Ok(())]);
        }
    }
    // For a read it is about that read.
    let (_, r, _) = work(false, vec![(start + 1, Fault::Says(WORN))], &[Do::Read(5, 1), Do::Settle]);
    assert_eq!(r, [Ok(()), Ok(())]);
}

fn op_again(op: &Do) -> Do {
    match op {
        Do::Write(at, n) => Do::Write(*at, *n),
        Do::Read(at, n) => Do::Read(*at, *n),
        Do::Settle => Do::Settle,
    }
}

/// Part of a sector is written by reading it first, and that can fail as well.
#[test]
fn a_write_that_could_not_read_is_lost_too() {
    let start = to_start();
    let mut m = model();
    m.plan = (start + 1..start + 30).map(|n| (n, Fault::DataSpoiled(0))).collect();
    let mut c = started(&mut m);
    let d = Disk::new(Extent { first: 100, count: 40 }, true);
    assert!(matches!(d.write(&mut c, 3, &[1; 5]), Err(Error::Command { index: 17, .. })));
    c.regs().plan.clear();
    d.write(&mut c, 3, &[1; 5]).unwrap();
    assert!(c.settle().is_err());
    // One that was refused before anything was asked changes nothing.
    drop(c);
    let mut c = started(&mut m);
    assert_eq!(d.write(&mut c, 40 * S as u64, &[1; 5]), Err(Error::Argument));
    assert_eq!(c.write(SECTORS, &[1; S]), Err(Error::Argument));
    assert_eq!(c.settle(), Ok(()));
}

#[test]
fn a_slot_that_tells_is_believed() {
    let go = |c: &mut Card<&mut Model>, i: usize| match i {
        0 => c.read(5, &mut [0; S]),
        1 => c.write(5, &[1; S]),
        2 => c.write(5, &[1; 3 * S]),
        _ => c.settle(),
    };
    for i in 0..4 {
        let mut m = model();
        m.tells = true;
        // Out and in again while nobody asked for anything.
        let mut c = started(&mut m);
        let n = c.regs().commands;
        c.regs().moved();
        for _ in 0..2 {
            assert_eq!(go(&mut c, i), Err(Error::Gone));
        }
        assert!(c.gone());
        assert_eq!(c.regs().commands, n, "whatever is there now is asked nothing");
        // And together with the end of the first command.
        drop(c);
        m.plan = vec![(m.commands + to_start() + 1, Fault::OutAndIn)];
        let mut c = started(&mut m);
        let n = c.regs().commands;
        for _ in 0..2 {
            assert_eq!(go(&mut c, i), Err(Error::Gone));
        }
        assert_eq!(c.regs().commands, n + 1);
    }
    // While the lines are freed after another fault.
    let mut m = model();
    m.tells = true;
    m.plan = vec![(to_start() + 1, Fault::DataSpoiled(0))];
    let mut c = started(&mut m);
    c.regs().out_at_reset = true;
    let n = c.regs().commands;
    assert_eq!(c.read(5, &mut [0; S]), Err(Error::Gone));
    assert_eq!(c.regs().commands, n + 1);
}

#[test]
fn a_slot_that_is_mute_is_not_listened_to() {
    let mut m = model();
    m.noisy = true;
    let mut c = started(&mut m);
    c.write(5, &[1; 3 * S]).unwrap();
    c.read(5, &mut [0; 3 * S]).unwrap();
    c.settle().unwrap();
}

#[test]
fn a_card_that_is_gone_is_asked_nothing() {
    let mut m = model();
    {
        let mut c = started(&mut m);
        c.read(0, &mut [0; S]).unwrap();
    }
    let n = m.commands;
    m.plan = vec![];
    let mut m = model();
    m.plan = vec![(n, Fault::Removed)];
    let mut c = started(&mut m);
    assert_eq!(c.read(0, &mut [0; S]), Err(Error::Gone));
    for _ in 0..3 {
        assert_eq!(c.read(0, &mut [0; S]), Err(Error::Gone));
        assert_eq!(c.write(0, &[0; S]), Err(Error::Gone));
        assert_eq!(c.settle(), Err(Error::Gone));
    }
    drop(c);
    let commands = m.commands;
    assert!(commands <= n + 3, "{commands} against {n}");
}

fn table(entries: [(u8, u32, u32); 4]) -> [u8; S] {
    let mut s = [0; S];
    for (i, (kind, first, count)) in entries.iter().enumerate() {
        let e = &mut s[446 + i * 16..446 + (i + 1) * 16];
        e[4] = *kind;
        e[8..12].copy_from_slice(&first.to_le_bytes());
        e[12..16].copy_from_slice(&count.to_le_bytes());
    }
    (s[510], s[511]) = (0x55, 0xaa);
    s
}

const GOOD: [(u8, u32, u32); 4] = [(0x0c, 2048, 2048), (0x39, 4096, 1000), (0x39, 5096, 60_440), (0, 0, 0)];

#[test]
fn the_table_has_one_form() {
    assert_eq!(partitions(&table(GOOD), SECTORS), Ok([Extent { first: 4096, count: 1000 }, Extent { first: 5096, count: 60_440 }]));
    let with = |i: usize, e: (u8, u32, u32)| {
        let mut t = GOOD;
        t[i] = e;
        partitions(&table(t), SECTORS)
    };
    use TableError::*;
    assert_eq!(with(0, (0x0c, 1, 4095)).map(|_| ()), Ok(()), "from the first sector to the next one's");
    assert_eq!(with(0, (0x0b, 2048, 2048)), Err(Type { entry: 1, found: 0x0b }));
    assert_eq!(with(0, (0xee, 1, 65_535)), Err(Type { entry: 1, found: 0xee }), "a GPT");
    assert_eq!(with(1, (0x83, 4096, 1000)), Err(Type { entry: 2, found: 0x83 }));
    assert_eq!(with(2, (0, 0, 0)), Err(Type { entry: 3, found: 0 }));
    assert_eq!(with(3, (0x39, 65_536, 1)), Err(Type { entry: 4, found: 0x39 }));
    assert_eq!(with(3, (0, 1, 0)), Err(Type { entry: 4, found: 0 }));
    assert_eq!(with(0, (0x0c, 0, 2048)), Err(Bounds { entry: 1 }));
    assert_eq!(with(1, (0x39, 4096, 0)), Err(Bounds { entry: 2 }));
    assert_eq!(with(2, (0x39, 5096, 60_441)), Err(Bounds { entry: 3 }));
    assert_eq!(with(2, (0x39, u32::MAX, u32::MAX)), Err(Bounds { entry: 3 }));
    assert_eq!(with(2, (0x39, 5096, u32::MAX - 5095 + 10)), Err(Bounds { entry: 3 }), "it would end in sector 10");
    assert_eq!(with(0, (0x0c, 2048, 2049)), Err(Overlap { entry: 2 }));
    assert_eq!(with(2, (0x39, 5095, 100)), Err(Overlap { entry: 3 }));
    assert_eq!(with(2, (0x39, 100, 100)), Err(Overlap { entry: 3 }), "another order");
    let mut t = table(GOOD);
    t[510] = 0;
    assert_eq!(partitions(&t, SECTORS), Err(NoTable));
    let mut t = table(GOOD);
    t[511] = 0x55;
    assert_eq!(partitions(&t, SECTORS), Err(NoTable));
}

#[test]
fn a_disk_is_its_extent_and_no_byte_more() {
    let mut m = model();
    let mut c = started(&mut m);
    let e = Extent { first: 100, count: 40 };
    let (disk, size) = (Disk::new(e, true), 40 * S);
    assert_eq!(disk.bytes(), size as u64);
    let around = bytes(3, 200 * S);
    c.write(50, &around).unwrap();
    let mut want = around[50 * S..90 * S].to_vec();
    let mut x = 1u64;
    for i in 0..600 {
        x = x.wrapping_mul(6364136223846793005).wrapping_add(1442695040888963407);
        let off = (x >> 33) as usize % (size + 700);
        let len = [1, 31, 32, 511, 512, 513, 4096, 4128, 9000][(x >> 20) as usize % 9];
        if i % 2 == 0 {
            let data = bytes(i, len);
            let fits = off + len <= size;
            assert_eq!(disk.write(&mut c, off as u64, &data), if fits { Ok(()) } else { Err(Error::Argument) }, "{off}+{len}");
            if fits {
                want[off..off + len].copy_from_slice(&data);
            }
        } else {
            let mut buf = vec![0xcc; len];
            let n = disk.read(&mut c, off as u64, &mut buf).unwrap();
            assert_eq!(n, size.saturating_sub(off).min(len));
            assert!(n == 0 || buf[..n] == want[off..off + n], "{off}+{len}");
            assert!(buf[n..].iter().all(|b| *b == 0xcc));
        }
    }
    for off in [size as u64, size as u64 + 1, u64::MAX - 5, u64::MAX] {
        assert_eq!(disk.read(&mut c, off, &mut [0; 9]), Ok(0));
        assert_eq!(disk.write(&mut c, off, &[0; 9]), Err(Error::Argument));
    }
    let mut all = vec![0; 200 * S];
    c.read(50, &mut all).unwrap();
    assert!(all[..50 * S] == around[..50 * S] && all[90 * S..] == around[90 * S..], "its neighbours");
    assert!(all[50 * S..90 * S] == want[..]);
}

#[test]
fn a_disk_that_is_read_only_is_not_written() {
    let mut m = model();
    let mut c = started(&mut m);
    let d = Disk::new(Extent { first: 100, count: 40 }, false);
    assert_eq!(d.write(&mut c, 0, &[1; S]), Err(Error::Argument));
    assert_eq!(d.write(&mut c, 0, &[1; 3]), Err(Error::Argument));
    assert!(!d.writable());
    drop(c);
    assert!(!m.seen.contains(&24) && !m.seen.contains(&25));
}

#[test]
fn the_registers_may_be_lent() {
    fn hand<R: Regs>(mut r: R) -> u64 {
        r.pause(5);
        r.now()
    }
    let mut m = model();
    assert!(hand(&mut m) >= 5);
}
