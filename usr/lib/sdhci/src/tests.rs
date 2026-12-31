use crate::card::{performance, Card, Error, Input, Pace, Regs, Slot, SECTOR};
use crate::disk::Disk;
use crate::model::{Fault, Model, HOST};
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
    Card::start(m, HOST, slot, Pace::Best).expect("a good card starts")
}

/// How many commands it takes to start.
fn to_start() -> usize {
    let mut m = model();
    let _ = started(&mut m);
    m.commands
}

/// The driver sleeps so long after each command once the card has started. A start has an end, and would come to that.
fn sleepy(m: &mut Model, sleeps: u64) {
    (m.sleeps, m.asleep) = (sleeps, to_start() + 1..usize::MAX);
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
        let c = Card::start(&mut m, HOST, Slot::Mute, pace).unwrap();
        assert_eq!((c.pace(), c.sectors(), c.read_only()), (want, SECTORS, false));
        assert!(c.first()[..] == bytes(7, S));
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
        let c = Card::start(&mut m, Input::exactly(hz), Slot::Mute, Pace::Best).unwrap_or_else(|e| panic!("{hz}: {e:?}"));
        assert!(c.pace().0 <= 50_000_000);
    }
    // Whatever it is between the two bounds. The first pair is the one that is meant for the uConsole.
    for (least, most, pace) in [(71_000_000, 140_000_000, 35_000_000), (99_997_560, 100_000_003, 25_000_001), (200_000, 400_000, 400_000), (400_000, 800_000, 800_000), (409_200_000, 818_400_000, 45_466_667)] {
        for hz in [least, least + 1, least / 2 + most / 2, 99_997_560.clamp(least, most), most - 1, most] {
            let mut m = model();
            m.input_hz = hz;
            let c = Card::start(&mut m, Input::between(least, most), Slot::Mute, Pace::Best).unwrap_or_else(|e| panic!("{hz} of {least} to {most}: {e:?}"));
            assert_eq!(c.pace().0, pace, "{hz} of {least} to {most}");
        }
    }
    // Outside of them it is driven as nobody may drive it, and the model says so.
    for hz in [69_000_000, 145_000_000] {
        let mut m = model();
        m.input_hz = hz;
        let start = std::panic::AssertUnwindSafe(|| Card::start(&mut m, Input::between(71_000_000, 140_000_000), Slot::Mute, Pace::Best).is_ok());
        assert!(!std::panic::catch_unwind(start).unwrap_or(false), "{hz}");
    }
}

#[test]
fn bounds_that_no_divider_fits_leave_the_controller_alone() {
    // The third and the fourth are a sample divided and multiplied by the root of two, and one divided by two: each lacks
    // a divider, for the step to the next one is too large (Astra, 1215 and 1219).
    for (least, most) in [(0, 0), (1, 1), (70_708_953, 141_417_905), (99_997_560, 200_000_000), (199_999, 199_999), (199_999, 400_000), (399_999, 400_001), (409_199_999, 818_400_000),
        (818_400_001, 818_400_001), (409_200_000, 818_400_001), (100_000_001, 100_000_000), (u32::MAX, u32::MAX), (0, u32::MAX)]
    {
        let mut m = model();
        m.input_hz = most;
        assert!(matches!(Card::start(&mut m, Input::between(least, most), Slot::Mute, Pace::Best), Err(Error::Unfit(_))), "{least} to {most}");
        assert_eq!(m.writes, 0, "{least} to {most}");
    }
    // The third one is below the pair, or so high that its divider makes less than 200 kHz out of the least (Astra, 2236).
    for (least, most, never_above) in [(71_000_000, 140_000_000, 139_999_999), (200_000, 200_000, 800_000_000), (6_399_999, 6_400_000, 800_000_000)] {
        let mut m = model();
        m.input_hz = most;
        assert!(matches!(Card::start(&mut m, Input { least, most, never_above }, Slot::Mute, Pace::Best), Err(Error::Unfit(_))), "{least} to {most}, never above {never_above}");
        assert_eq!(m.writes, 0);
    }
    let mut m = model();
    m.input_hz = 6_400_000;
    assert!(Card::start(&mut m, Input { never_above: 800_000_000, ..Input::exactly(6_400_000) }, Slot::Mute, Pace::Best).is_ok());
}

/// Nobody can promise that the firmware leaves the input clock alone. Behind the identification it does not matter: whenever it jumps, and to whatever rate between the two ends, the card has a clock that it bears. The upper end is the highest that it was told, and the lower one where the card's clock would be under 200 kHz: this controller can hang there.
#[test]
fn a_clock_that_jumps_later_is_none_that_the_card_does_not_bear() {
    // Up to the highest rate that the firmware of the uConsole names, to the one of its source, and to the highest that the two dividers bear.
    let wide = Input { never_above: 800_000_000, ..Input::between(71_000_000, 140_000_000) };
    let run = |input, high_speed, pace, jump| {
        let mut m = model();
        (m.input_hz, m.high_speed, m.jump) = (100_000_000, high_speed, jump);
        let r = Card::start(&mut m, input, Slot::Mute, pace).map(|mut c| {
            let (data, mut back) = (bytes(5, 9 * S), vec![0; 9 * S]);
            let good = c.write(7, &data).is_ok() && c.settle().is_ok() && c.read(7, &mut back).is_ok() && back == data;
            (good && c.repeated().is_none() && c.held_back().is_none(), c.pace())
        });
        (r, m.seen)
    };
    for (high_speed, pace, want) in [(true, Pace::Best, (50_000_000, 4)), (false, Pace::Best, (25_000_000, 4)), (true, Pace::Careful, (25_000_000, 1))] {
        let (r, seen) = run(wide, high_speed, pace, None);
        assert_eq!(r, Ok((true, want)));
        let level = seen.iter().position(|c| *c == 6).unwrap() + 1;
        for n in level + 1..=seen.len() {
            // At the first two the card's clock is so slow that the writes to the controller have to keep the distance of the identification (round 67, F5).
            for hz in [6_400_000, 12_000_000, 20_000_000, 71_000_000, 200_000_000, 500_000_015, 750_000_023, 800_000_000] {
                assert_eq!(run(wide, high_speed, pace, Some((n, hz))).0, Ok((true, want)), "{hz} from CMD{}, the command {n}", seen[n - 1]);
            }
        }
        // A little more, and the card is over its ceiling. So it is with dividers for the pair alone. The write notices: behind the start nobody identifies the card again.
        let write = seen.iter().position(|c| matches!(*c, 24 | 25)).unwrap() + 1;
        for (input, hz) in [(wide, 800_000_016), (Input::between(71_000_000, 140_000_000), 500_000_015)] {
            assert_eq!(run(input, high_speed, pace, Some((write, hz))).0.map(|r| r.0), Ok(false), "{hz}");
        }
    }
}

/// A second try wakes the card anew, at a clock that only the pair makes a slow one. With an input that may leave the pair, a start that has left the slow clock ends with its first error (Astra, 2249).
#[test]
fn a_card_is_not_woken_anew_behind_a_clock_that_may_have_jumped() {
    let pair = Input::between(71_000_000, 140_000_000);
    let wide = Input { never_above: 800_000_000, ..pair };
    let run = |input, set: &dyn Fn(&mut Model)| {
        let mut m = model();
        m.input_hz = 100_000_000;
        set(&mut m);
        let r = Card::start(&mut m, input, Slot::Mute, Pace::Best).map(|c| c.held_back());
        assert!(r.is_ok() || m.get(0x2c) & 4 == 0, "{r:?}: the card has a clock");
        (r, m.seen)
    };
    let (_, seen) = run(wide, &|_| {});
    let level = seen.iter().position(|c| *c == 6).unwrap() + 1;
    let (mut anew, mut ended) = (0, vec![]);
    for n in 2..=seen.len() {
        for fault in [Fault::NoAnswer, Fault::AnswerSpoiled] {
            // The pair alone stands for as long as the card is used, and has its second try everywhere.
            let (plain, _) = run(pair, &|m| m.plan = vec![(n, fault)]);
            if n <= level {
                assert_eq!(run(wide, &|m| m.plan = vec![(n, fault)]).0, plain, "{fault:?} at the command {n}");
                anew += matches!(plain, Ok(Some(_))) as usize;
                continue;
            }
            for hz in [20_000_000, 100_000_000, 500_000_015] {
                let (r, all) = run(wide, &|m| (m.plan, m.jump) = (vec![(n, fault)], Some((n, hz))));
                match plain {
                    Ok(Some(e)) => assert_eq!((r, all.iter().filter(|c| **c == 0).count()), (Err(e), 1), "{hz} at the command {n}"),
                    other => assert_eq!(r, other, "{hz} at the command {n}"),
                }
            }
            if matches!(plain, Ok(Some(_))) {
                ended.push(seen[n - 1]);
            }
        }
    }
    assert!(anew > 0 && [51, 6, 17].iter().all(|c| ended.contains(c)), "{anew}, {ended:?}");
    // The clock behind the slow one is asked for and does not settle: the card may have had it. The slow one does each time, so a second try gets as far as to wake the card.
    for (input, tries) in [(pair, 2), (wide, 1)] {
        let (r, all) = run(input, &|m| m.clock_hangs_above = Some(400_000));
        assert_eq!((r, all.iter().filter(|c| **c == 0).count()), (Err(Error::Controller("its clock does not settle")), tries));
    }
}

#[test]
fn a_card_that_is_only_read_gets_no_write() {
    let mut m = model();
    let mut c = started(&mut m);
    c.only_read();
    assert!(c.read_only());
    let mut buf = [0; SECTOR];
    c.read(5, &mut buf).unwrap();
    let was = buf;
    assert_eq!(c.write(5, &bytes(9, S)), Err(Error::ReadOnly));
    c.read(5, &mut buf).unwrap();
    assert_eq!(buf, was);
    assert!(!m.seen.iter().any(|c| matches!(c, 24 | 25)), "{:?}", m.seen);
}

#[test]
fn what_is_not_driven_is_refused_with_a_reason() {
    let unfit = |set: &dyn Fn(&mut Model), word: &str| {
        let mut m = model();
        set(&mut m);
        match Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err() {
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
    assert_eq!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::NoCard));
    let third = { let mut m = model(); let _ = started(&mut m); m.seen.iter().position(|c| *c == 3).unwrap() + 1 };
    for bit in [13, 14, 15] {
        let mut m = model();
        m.plan = vec![(third, Fault::Says(1 << bit))];
        assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Careful).err(), Some(Error::Card { index: 3, .. })), "{bit}");
    }
    let mut m = model();
    m.reset_hangs = true;
    assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::Controller(_))));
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
    // The last two read the first sector, and that is tried again like any read.
    let level = seen.iter().position(|c| *c == 6).unwrap();
    for (i, index) in seen[..seen.len() - 2].iter().enumerate().filter(|(i, index)| ![0, 8].contains(*index) && *i != level) {
        assert!(matches!(held_back(&|m| m.plan = vec![(i + 1, Fault::NoAnswer)]), Error::Command { index: at, .. } if at == *index), "CMD{index}, the command {}", i + 1);
    }
    // Asked to be careful it has nothing to fall back to, and a fault that stays ends both.
    let mut m = model();
    m.plan = vec![(3, Fault::NoAnswer)];
    assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Careful).err(), Some(Error::Command { index: 55, .. })));
    let mut m = model();
    m.plan = (3..200).map(|n| (n, Fault::NoAnswer)).collect();
    assert!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).is_err());
    assert!(m.commands < 12, "{} commands", m.commands);
}

/// The Warden waits 10 s for a server that is to be ready, and ends it then without its reason. The server starts the
/// card, reads the first sector for the partitions, and says that it is ready. A card may take a second to get up, some
/// take longer, and it is asked twice when it fails at its best.
#[test]
fn it_is_said_how_it_went_before_nobody_waits_any_more() {
    // A card that says that it is sending, receiving or programming is never late with an answer.
    let faults: Vec<Fault> = FAULTS.into_iter().chain([1, 2, 3].map(|busy| Fault::Says(busy << 9))).collect();
    let slow = |plan| {
        let mut m = model();
        (m.gets_up_after, m.plan, m.cache) = (190, plan, Some(false));
        m
    };
    let ready = |m: &mut Model, pace| Card::start(&mut *m, HOST, Slot::Mute, pace).is_ok();
    let mut m = slow(vec![]);
    assert!(ready(&mut m, Pace::Best));
    let (all, up) = (m.commands, m.seen.iter().rposition(|c| *c == 41).unwrap());
    let mut longest = (0, format!(""));
    // The fault at one command, at two, or from there on, and there also so that each answer is there before anybody looks.
    let mut tried = |before: Option<(usize, Fault)>, first, fault, times, pace| {
        let mut m: Model = slow(before.into_iter().chain((first..first + times as usize % 3).map(|n| (n, fault))).collect());
        (m.for_good, m.asleep) = ((times == 0 || times > 2).then_some((first, fault)), first..usize::MAX);
        m.sleeps = if times > 2 { 5_000_000 } else { 0 };
        let good = ready(&mut m, pace);
        longest = longest.clone().max((m.t, format!("{before:?}, {fault:?} at {first}, {times} times, {pace:?}: {good}")));
        (m, good)
    };
    for &fault in &faults {
        for first in (1..6).chain(up - 2..=all) {
            for times in 0..4 {
                for pace in [Pace::Best, Pace::Careful] {
                    tried(None, first, fault, times, pace);
                }
            }
        }
    }
    // A fault that costs the first start, and then others at the first sector, with which the second one ends.
    let (mut both, mut ended) = (0, 0);
    for (first, cause) in (up + 2..=all).flat_map(|n| [Fault::Silence, Fault::DataLate(0)].map(|f| (n, f))) {
        let (m, good) = tried(None, first, cause, 1, Pace::Best);
        if !good || m.commands < all + up {
            continue;
        }
        assert_eq!(m.seen[m.commands - 2..], [17, 13]);
        for &fault in &faults {
            for (at, times) in [(m.commands - 1, 0), (m.commands - 1, 1), (m.commands - 1, 3), (m.commands, 0), (m.commands, 1), (m.commands, 2), (m.commands, 3)] {
                ended += !tried(Some((first, cause)), at, fault, times, Pace::Best).1 as usize;
                both += 1;
            }
        }
    }
    println!("{both} of both, {ended} without a card, and the longest: {} ms, {}", longest.0 / 1_000_000, longest.1);
    assert!(both > 900 && ended > 300 && (8_500_000_000..8_600_000_000).contains(&longest.0));
    // Two causes, or three, and blocks that take their time: it does not always start, and it is said before the 10 s are over.
    let mut x = 0x2545_f491_4f6c_dd1du64;
    let mut next = |n: usize| {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        (x % n as u64) as usize
    };
    let (mut late, mut good, mut longest) = (0, 0, 0);
    for _ in 0..1000 {
        let plan = (0..2 + next(2)).flat_map(|_| {
            let (first, f) = (1 + next(3 * all), faults[next(faults.len())]);
            (first..=first + [0, 1, 4 * all][next(3)]).map(move |n| (n, f)).collect::<Vec<_>>()
        });
        let mut m = slow(plan.collect());
        m.sleeps = [0, 0, 5_000_000][next(3)];
        m.for_good = (next(3) == 0).then(|| (1 + next(3 * all), faults[next(faults.len())]));
        (m.cache, m.block_ns) = ([None, Some(false)][next(2)], [0, 300_000_000, 900_000_000][next(3)]);
        let r = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).map(|_| ());
        assert!(m.t < 8_700_000_000, "{:?}, {:?}: {r:?} after {} ms", m.plan.first(), m.plan.last(), m.t / 1_000_000);
        longest = longest.max(m.t);
        late += (m.t >= 8_500_000_000) as usize;
        good += r.is_ok() as usize;
        assert!(m.t < 8_500_000_000 || r.is_err());
    }
    println!("{good} good, {late} at the end of their time, {} ms", longest / 1_000_000);
    assert!(good > 300 && late > 60);
}

/// The first sector has come late, and the card then answers at once, each time, that it is still programming. With an end of its
/// own the way back took the start past the 10 s after which nobody listens (Astra's case).
#[test]
fn the_way_back_ends_with_the_start() {
    let slow = || {
        let mut m = model();
        (m.gets_up_after, m.block_ns, m.cache) = (190, 700_000_000, Some(false));
        (m.four_lines, m.high_speed) = (false, false);
        m
    };
    let mut m = slow();
    let _ = started(&mut m);
    let last = m.commands;
    assert!(m.seen.ends_with(&[17, 13]) && m.t < 7_000_000_000);
    let mut m = slow();
    // Its answer is there before anybody looks.
    (m.sleeps, m.asleep, m.for_good) = (5_000_000, last..usize::MAX, Some((last, Fault::Says(3 << 9))));
    let e = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err();
    assert!(matches!(e, Some(Error::Card { index: 13, .. })) && (8_500_000_000..8_700_000_000).contains(&m.t), "{e:?} after {} ms", m.t / 1_000_000);
    assert_eq!(m.get(0x2c) & 4, 0, "the card has a clock");
}

/// The second start has no time left. That says nothing about the card, and what went wrong with the first one does.
#[test]
fn it_is_the_cards_fault_that_is_told() {
    let mut m = model();
    m.gets_up_after = 190;
    let _ = started(&mut m);
    let up = m.seen.iter().rposition(|c| *c == 41).unwrap();
    let all = m.commands;
    let sixth = m.seen.iter().rposition(|c| *c == 6).unwrap() + 1;
    let mut m = model();
    m.gets_up_after = 190;
    m.plan = vec![(sixth, Fault::Says(1 << 19))];
    m.plan.extend((sixth + up + 1..sixth + 2 * all).map(|n| (n, Fault::BusyForEver)));
    let e = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err();
    assert!(matches!(e, Some(Error::Card { index: 6, answer }) if answer & 1 << 19 != 0), "{e:?} after {} ms", m.t / 1_000_000);
    assert!((8_500_000_000..8_700_000_000).contains(&m.t));
    // It is not gone, either, when no time was left to look after it: the first sector is late, and the end comes.
    let mut m = model();
    m.gets_up_after = 1;
    let n = { let mut m = model(); m.gets_up_after = 1; let _ = started(&mut m); m.commands };
    (m.oversleeps, m.overslept, m.plan) = (8_000_000_000, 1..2, vec![(n - 1, Fault::DataNever(0))]);
    let e = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err();
    assert!(matches!(e, Some(Error::Command { index: 17, .. })), "{e:?} after {} ms", m.t / 1_000_000);
    assert_eq!(m.get(0x2c) & 4, 0, "the card has a clock");
    // So it is when the second start is good and the first sector then has no time left.
    let seventh = { let mut m = model(); m.gets_up_after = 100; let _ = started(&mut m); m.seen.iter().position(|c| *c == 7).unwrap() + 1 };
    let slow = |first_sector: Option<(usize, Fault)>| {
        let mut m = model();
        (m.gets_up_after, m.plan, m.for_good) = (100, vec![(seventh, Fault::BusyForEver)], first_sector);
        let r = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).map(|c| c.held_back());
        (r, m.commands, m.t)
    };
    let (r, n, t) = slow(None);
    assert!(matches!(r, Ok(Some(Error::Command { index: 7, .. }))) && t < 8_000_000_000, "{r:?} after {t}");
    let (r, _, t) = slow(Some((n - 1, Fault::DataNever(0))));
    assert!(matches!(r, Err(Error::Command { index: 7, .. })) && t >= 8_500_000_000, "{r:?} after {t}");
    let (r, _, t) = slow(Some((n - 1, Fault::Says(1 << 19))));
    assert!(matches!(r, Err(Error::Card { index: 17, .. })) && t < 8_500_000_000, "{r:?} after {t}");
    // With time left it is the second one's.
    let mut m = model();
    m.plan = vec![(m.commands + sixth - 2 * 187, Fault::Says(1 << 19))];
    m.plan.extend((sixth - 2 * 187 + 1..sixth).map(|n| (n, Fault::NoAnswer)));
    assert_eq!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::NoCard));
}

#[test]
fn what_is_said_of_a_card_that_is_only_late() {
    assert_eq!(format!("{}", Error::Card { index: 13, answer: 0x0e00 }), "the card is not ready in time, its answer to CMD13 is 0x00000e00");
    assert_eq!(format!("{}", Error::Card { index: 3, answer: 0x4500 }), "the card answers CMD3 with an error, 0x00004500");
    assert_eq!(format!("{}", Error::Card { index: 24, answer: 0x0020_0900 }), "the card answers CMD24 with an error, 0x00200900");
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

/// Without the card's word on CMD55 what comes behind it is another command: 42 a lock, and 6 a change of its functions.
#[test]
fn a_command_of_the_cards_own_waits_for_its_word() {
    let mut m = model();
    started(&mut m);
    let places: Vec<usize> = (1..=m.seen.len()).filter(|n| m.seen[n - 1] == 55).collect();
    let own: Vec<u8> = places.iter().map(|&n| m.seen[n]).collect();
    assert_eq!(own, [41, 41, 41, 51, 42, 6]);
    for n in places {
        let mut m = model();
        m.plan = vec![(n, Fault::LeavesOut(1 << 5))];
        let mut c = started(&mut m);
        assert!(matches!(c.held_back(), Some(Error::Card { index: 55, answer }) if answer & 1 << 5 == 0), "{n}: {:?}", c.held_back());
        assert_eq!(c.regs().seen[n], 0, "{n}: it is started once more, and nothing else comes before that");
    }
    let mut m = model();
    m.plan = vec![(3, Fault::LeavesOut(1 << 5)), (6, Fault::LeavesOut(1 << 5))];
    let e = Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err().unwrap();
    assert_eq!(format!("{e}"), "the card does not take CMD55 as what it is, its answer is 0x00000100");
    assert_eq!(m.seen, [0, 8, 55, 0, 8, 55]);
}

/// Good bytes that came only at the second or the third time are counted with what was wrong before, and nothing else is.
#[test]
fn what_is_good_only_when_it_is_done_again_is_counted() {
    let start = to_start();
    let run = |sectors: usize, write: bool, plan: &[(usize, Fault)]| {
        let mut m = model();
        m.plan = plan.iter().map(|&(n, f)| (start + n, f)).collect();
        let mut c = started(&mut m);
        let mut buf = vec![7; sectors * S];
        let r = if write { c.write(5, &buf) } else { c.read(5, &mut buf) };
        let told = c.repeated().map(|(n, e)| match e {
            Error::Command { index, status } => (n, index, status >> 16),
            e => panic!("{e:?}"),
        });
        (r.is_ok(), told)
    };
    let (none, spoiled) = (Fault::NoAnswer, Fault::AnswerSpoiled);
    assert_eq!(run(1, false, &[]), (true, None));
    assert_eq!(run(1, false, &[(1, none)]), (true, Some((1, 17, 1))));
    assert_eq!(run(1, true, &[(1, none)]), (true, Some((1, 24, 1))));
    // Twice wrong is one, and the last of the two is told.
    assert_eq!(run(1, false, &[(1, spoiled), (5, none)]), (true, Some((1, 17, 1))));
    assert_eq!(run(1, false, &[(1, none), (3, spoiled)]), (true, Some((1, 17, 2))));
    // What never got good is an error, and not one of these: `what_never_got_good_is_counted`.
    assert_eq!(run(1, false, &[(1, none), (3, none), (5, none)]), (false, None));
    // Each command of a long one is one.
    assert_eq!(run(300, false, &[(1, none), (5, none)]), (true, Some((2, 18, 1))));
    assert_eq!(run(300, false, &[(3, none)]), (true, Some((1, 18, 1))));
    // The first sector of all is a read like any other.
    let mut m = model();
    m.plan = vec![(start - 1, none)];
    let c = started(&mut m);
    assert!(c.held_back().is_none() && matches!(c.repeated(), Some((1, Error::Command { index: 17, .. }))));
}

/// A request that came to nothing leaves a trace of its own, whatever it came to nothing by. One that never went to the card
/// leaves none.
#[test]
fn what_never_got_good_is_counted() {
    let none = Fault::NoAnswer;
    let mut m = model();
    let mut c = started(&mut m);
    let mut buf = vec![0; S];
    assert_eq!(c.never_good(), None);
    for (n, write) in [(1, false), (2, false), (3, true)] {
        let at = c.regs().commands;
        c.regs().plan = vec![(at + 1, none), (at + 3, none), (at + 5, none)];
        assert!(if write { c.write(5, &buf) } else { c.read(5, &mut buf) }.is_err());
        let index = if write { 24 } else { 17 };
        assert!(matches!(c.never_good(), Some((k, Error::Command { index: i, .. })) if k == n && i == index), "{:?}", c.never_good());
        assert_eq!(c.repeated(), None);
    }
    // A good one does not take it back, and one past the end is the asker's mistake.
    c.read(5, &mut buf).unwrap();
    let end = c.sectors();
    assert_eq!(c.read(end, &mut buf), Err(Error::Argument));
    assert!(matches!(c.never_good(), Some((3, _))));

    let mut m = model();
    let mut c = started(&mut m);
    let at = c.regs().commands + 1;
    c.regs().plan = vec![(at, Fault::Deselected)];
    assert_eq!(c.read(5, &mut buf), Err(Error::Gone));
    assert_eq!((c.never_good(), c.repeated()), (Some((1, Error::Gone)), None));
    // It is known to be gone, so nobody asked it.
    assert_eq!(c.read(5, &mut buf), Err(Error::Gone));
    assert_eq!(c.never_good(), Some((1, Error::Gone)));
}

/// The blocks are good, and yet the wire is not: a read that the controller did not end, one behind which the card tells of a
/// spoiled command, and a first question that nobody heard. Each is one. A CMD12 too many, or a look past the end, is none.
#[test]
fn what_was_good_with_help_is_counted() {
    let start = to_start();
    for (f, want) in [
        (Fault::SendsOn, Some("the controller's CMD12 did not get to the card, which went on sending")),
        (Fault::SaysAfterwards(1 << 23), Some("the card answers CMD13 with an error, 0x00800900")),
        (Fault::SaysAfterwards(1 << 22), None),
        (Fault::SaysAfterwards(1 << 31), None),
    ] {
        let mut m = model();
        m.plan = vec![(start + 1, f)];
        let mut c = started(&mut m);
        for _ in 0..2 {
            c.read(5, &mut [0; 4 * S]).unwrap();
            assert_eq!(c.repeated().map(|(n, e)| (n, format!("{e}"))), want.map(|w| (1, w.into())), "{f:?}");
        }
    }
    for lost in [&[2][..], &[2, 4]] {
        let mut m = model();
        m.plan = lost.iter().map(|&n| (n, Fault::NoAnswer)).collect();
        let c = started(&mut m);
        assert!(c.held_back().is_none() && matches!(c.repeated(), Some((1, Error::Command { index: 8, .. }))), "{lost:?}: {:?}", c.repeated());
    }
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
        let no = Err(Error::ReadOnly);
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
    const PAST: u32 = 1 << 31;
    let start = to_start();
    let run = |at: u64, write: bool, plan: Vec<(usize, Fault)>| {
        let mut m = model();
        m.plan = plan.into_iter().map(|(n, f)| (start + n, f)).collect();
        let mut c = started(&mut m);
        let r = if write { c.write(at, &[1; 2 * S]) } else { c.read(at, &mut [0; 2 * S]) };
        (r, c.settle())
    };
    let always = || (1..40).map(|n| (n, Fault::SaysAtTheEnd(PAST))).collect::<Vec<_>>();
    assert_eq!(run(SECTORS - 2, false, always()), (Ok(()), Ok(())));
    // A read has every block then, wherever it ends.
    assert_eq!(run(SECTORS - 3, false, always()), (Ok(()), Ok(())));
    assert_eq!(run(SECTORS - 2, true, always()), (Ok(()), Ok(())));
    let (w, s) = run(SECTORS - 3, true, always());
    assert!(matches!(w, Err(Error::Card { index: 12, .. })) && s == w);
    // In the status after it, and while the way back is looked for: the data is late, then the answer to the CMD12.
    for plan in [vec![(3, Fault::Says(PAST))], vec![(1, Fault::DataSpoiled(1)), (2, Fault::Says(PAST)), (3, Fault::Says(PAST))], vec![(1, Fault::SaysAtTheEnd(PAST)), (2, Fault::BusyLong)]] {
        assert_eq!(run(SECTORS - 2, true, plan.clone()), (Ok(()), Ok(())), "{plan:?}");
        assert!(matches!(run(SECTORS - 3, true, plan.clone()), (Err(Error::Card { .. }), Err(_))), "{plan:?}");
    }
    // The driver comes when the controller's time has run out, and nobody has read the answer to the CMD12.
    for (at, want) in [(SECTORS - 2, true), (SECTORS - 3, false)] {
        let (n, mut m) = (start, model());
        sleepy(&mut m, 100_000_000);
        m.plan = vec![(n + 1, Fault::SaysAtTheEnd(PAST)), (n + 2, Fault::BusyLong)];
        let mut c = started(&mut m);
        assert_eq!(c.write(at, &[1; 2 * S]).is_ok(), want, "at {at}");
        assert_eq!(c.regs().seen[n..n + 2], [25, 12]);
        assert_eq!(c.settle().is_ok(), want);
    }
    // One sector alone is not told to stop, so there is nothing to look past.
    let mut m = model();
    m.plan = vec![(start + 2, Fault::Says(PAST))];
    let mut c = started(&mut m);
    assert!(matches!(c.write(SECTORS - 1, &[1; S]), Err(Error::Card { index: 13, .. })) && c.settle().is_err());
    // A card that has no such sector says so to the command itself, and that is no excuse.
    assert!(matches!(run(SECTORS - 2, true, vec![(1, Fault::Says(PAST))]), (Err(Error::Card { index: 25, .. }), Err(_))));
    // Every other error at the end of the card is one.
    assert!(matches!(run(SECTORS - 2, true, vec![(1, Fault::SaysAtTheEnd(PAST | 1 << 19))]), (Err(Error::Card { index: 12, .. }), Err(_))));
    // And the excuse is over with the request.
    let mut m = model();
    let mut c = started(&mut m);
    c.write(SECTORS - 2, &[1; 2 * S]).unwrap();
    let n = c.regs().commands;
    c.regs().plan = vec![(n + 1, Fault::Says(PAST))];
    assert!(matches!(c.settle(), Err(Error::Card { index: 13, .. })));
}

/// The errors in a card's status, as the standard lists them.
const ERRORS: [(u32, &str); 17] = [
    (31, "OUT_OF_RANGE"),
    (30, "ADDRESS_ERROR"),
    (29, "BLOCK_LEN_ERROR"),
    (28, "ERASE_SEQ_ERROR"),
    (27, "ERASE_PARAM"),
    (26, "WP_VIOLATION"),
    (24, "LOCK_UNLOCK_FAILED"),
    (23, "COM_CRC_ERROR"),
    (22, "ILLEGAL_COMMAND"),
    (21, "CARD_ECC_FAILED"),
    (20, "CC_ERROR"),
    (19, "ERROR"),
    (16, "CSD_OVERWRITE"),
    (15, "WP_ERASE_SKIP"),
    (13, "ERASE_RESET"),
    (3, "AKE_SEQ_ERROR"),
    (17, "reserved, and it was DEFERRED_RESPONSE"),
];

#[test]
fn every_error_of_the_card_counts() {
    let start = to_start();
    // Bits 8 to 12 are where the card stands.
    for bit in (0..8).chain(13..32) {
        let name = ERRORS[..16].iter().find(|(b, _)| *b == bit).map(|(_, name)| *name);
        for (n, op, what) in [
            (1, Do::Write(5, 1), "the answer to a write"),
            (2, Do::Write(5, 1), "the status after it"),
            (1, Do::Write(5, 2), "the answer to a long one"),
            (2, Do::Write(5, 2), "its end"),
            (1, Do::Settle, "settle"),
        ] {
            let mut m = model();
            m.plan = vec![(start + n, Fault::Says(1 << bit))];
            let mut c = started(&mut m);
            let r = match op {
                Do::Write(at, n) => c.write(at, &vec![1; n * S]),
                _ => c.settle(),
            };
            let its_own = name.is_some() && !matches!(bit, 22 | 23);
            assert_eq!(matches!(r, Err(Error::Card { answer, .. }) if answer & 1 << bit != 0), its_own, "{what}, bit {bit}, {name:?}: {r:?}");
            assert!(its_own || r == Ok(()), "{what}, bit {bit}: {r:?}");
        }
        // A read is done again for each of them.
        let mut m = model();
        m.plan = vec![(start + 1, Fault::Says(1 << bit))];
        assert_eq!(started(&mut m).read(5, &mut [0; S]), Ok(()));
        assert_eq!(m.seen[start..].iter().filter(|c| **c == 17).count(), 1 + name.is_some() as usize, "bit {bit}, {name:?}");
    }
}

/// The controller says nothing when a block is late: on the BCM2711 it would after 45 minutes.
#[test]
fn a_block_that_never_comes_is_not_waited_for() {
    const S1: u64 = 1_000_000_000;
    let start = to_start();
    for (op, n, longest) in [(Do::Read(5, 1), 0, 1_100_000_000), (Do::Read(5, 4), 2, 1_100_000_000), (Do::Write(5, 1), 0, 5 * S1), (Do::Write(5, 4), 2, 5 * S1)] {
        let mut m = model();
        m.plan = vec![(start + 1, Fault::DataNever(n))];
        let mut c = started(&mut m);
        let before = c.regs().t;
        let r = match op {
            Do::Read(at, n) => c.read(at, &mut vec![0; n * S]),
            Do::Write(at, n) => c.write(at, &vec![1; n * S]),
            Do::Settle => c.settle(),
        };
        let took = c.regs().t - before;
        assert!(r == Ok(()) && (longest..longest + S1 / 10).contains(&took), "{r:?} after {took} ns");
        assert!((longest..=took).contains(&c.took()));
        assert_eq!(c.took(), 0, "it is told once");
    }
}

/// Each block comes just in time, and all of them together do not.
#[test]
fn a_request_has_an_end_too() {
    const S1: u64 = 1_000_000_000;
    for (write, each) in [(true, 4_900_000_000), (false, 900_000_000)] {
        let mut m = model();
        let mut c = started(&mut m);
        c.regs().block_ns = each;
        let (before, n) = (c.regs().t, c.regs().commands);
        let r = if write { c.write(5, &[1; 240 * S]) } else { c.read(5, &mut [0; 240 * S]) };
        let took = c.regs().t - before;
        assert!(matches!(r, Err(Error::Command { status, .. }) if status >> 16 == 0), "{r:?}");
        assert!(format!("{}", r.unwrap_err()).ends_with("did not end in time"));
        assert!((30 * S1..31 * S1).contains(&took), "{took}");
        assert_eq!(c.regs().seen[n..].iter().filter(|c| matches!(c, 18 | 25)).count(), 1, "it is not tried again");
        // The card stands, and what was not written is not forgotten.
        assert!(!c.gone());
        c.regs().block_ns = 0;
        assert_eq!(c.settle().is_err(), write);
        c.write(5, &[2; 240 * S]).unwrap();
        // One that is slow, and ends in time.
        c.took();
        c.regs().block_ns = 900_000_000;
        assert_eq!(c.read(5, &mut [0; 5 * S]), Ok(()));
        assert!((4_500_000_000..4_600_000_000).contains(&c.took()));
        c.regs().block_ns = each;
        // Between two tries as well.
        let n = c.regs().commands;
        c.regs().plan = vec![(n + 1, Fault::DataSpoiled(if write { 5 } else { 30 }))];
        let r = if write { c.write(5, &[1; 7 * S]) } else { c.read(5, &mut [0; 40 * S]) };
        assert!(matches!(r, Err(Error::Command { status, .. }) if status >> 16 == 0), "{r:?}");
    }
}

/// The same when it is made of several: a write that begins and ends inside a sector reads both and writes three times.
#[test]
fn a_request_of_several_pieces_has_the_same_end() {
    const S1: u64 = 1_000_000_000;
    let d = Disk::new(Extent { first: 100, count: 400 }, true);
    for write in [true, false] {
        let mut m = model();
        let mut c = started(&mut m);
        c.regs().block_ns = 900_000_000;
        let (before, n) = (c.regs().t, c.regs().commands);
        let r = if write { d.write(&mut c, 7, &[1; 35 * S]) } else { d.read(&mut c, 7, &mut [0; 35 * S]).map(|_| ()) };
        let (took, pieces) = (c.regs().t - before, c.regs().seen[n..].iter().filter(|c| matches!(c, 17 | 18 | 24 | 25)).count());
        assert!(matches!(r, Err(Error::Command { status, .. }) if status >> 16 == 0) && pieces == if write { 3 } else { 2 }, "{r:?}, {pieces} pieces");
        assert!((30 * S1..30 * S1 + S1 / 5).contains(&took), "{took}");
        assert!((30 * S1..=took).contains(&c.took()));
        // The next one has its own time, whatever the last one left.
        c.regs().block_ns = 100_000_000;
        assert_eq!(c.settle().is_err(), write);
        d.write(&mut c, 7, &[2; 35 * S]).unwrap();
        c.regs().block_ns = 850_000_000;
        assert_eq!(d.read(&mut c, 7, &mut [0; 30 * S]), Ok(30 * S));
    }
}

/// How long each wait is for something that does not come.
#[test]
fn nothing_is_waited_for_longer_than_it_needs() {
    const S1: u64 = 1_000_000_000;
    let start = to_start();
    let (ok, gone) = (Ok(()), Err(Error::Gone));
    for (what, op, plan, end, longest) in [
        ("a command that is never over", Do::Read(5, 1), vec![(1, Fault::Silence)], ok, S1 / 4),
        ("the end of a read", Do::Read(5, 1), vec![(1, Fault::EndNever)], ok, 11 * S1 / 10),
        ("the end of a long read", Do::Read(5, 4), vec![(1, Fault::EndNever)], ok, 11 * S1 / 10),
        ("the end of a write", Do::Write(5, 1), vec![(1, Fault::EndNever)], ok, 5 * S1),
        ("the end of a long write", Do::Write(5, 4), vec![(1, Fault::EndNever)], ok, 5 * S1),
        ("a card that goes on sending", Do::Read(5, 4), vec![(1, Fault::SendsOn)], ok, S1 / 1000),
        ("a card that somebody started anew", Do::Settle, vec![(1, Fault::Deselected)], gone, S1 / 10),
        // Until it is ready, and as long on the way back.
        ("a card that never ends a write", Do::Write(5, 1), vec![(1, Fault::BusyForEver)], gone, 10 * S1),
        ("a card that never ends a long one", Do::Write(5, 4), vec![(2, Fault::BusyForEver)], gone, 10 * S1),
        ("the same before its CMD12", Do::Write(5, 4), vec![(1, Fault::BusyForEver)], gone, 10 * S1),
    ] {
        let mut m = model();
        m.plan = plan.into_iter().map(|(n, f)| (start + n, f)).collect();
        let mut c = started(&mut m);
        let before = c.regs().t;
        let r = match op {
            Do::Read(at, n) => c.read(at, &mut vec![0; n * S]),
            Do::Write(at, n) => c.write(at, &vec![1; n * S]),
            Do::Settle => c.settle(),
        };
        let took = c.regs().t - before;
        assert!(r == end && (longest..longest + S1 / 10).contains(&took), "{what}: {r:?} after {took} ns");
    }
    // A card that says after a read that it is programming has nothing to do: it is not given a write's time, but for the way back.
    let mut m = model();
    m.for_good = Some((start + 2, Fault::Says(3 << 9)));
    let mut c = started(&mut m);
    let before = c.regs().t;
    assert_eq!(c.read(5, &mut [0; S]), gone);
    let took = c.regs().t - before;
    assert!((51 * S1 / 10..52 * S1 / 10).contains(&took), "{took}");
    // Lines that stay taken: before a command, and then at both resets.
    let mut m = model();
    m.plan = vec![(start + 2, Fault::Wedged)];
    let mut c = started(&mut m);
    c.read(5, &mut [0; S]).unwrap();
    let before = c.regs().t;
    assert_eq!(c.settle(), ok);
    assert!((S1 / 10..S1 / 9).contains(&(c.regs().t - before)));
    // A controller that does not end its reset, and one whose clock does not settle.
    for (reset, longest) in [(true, S1 / 10), (false, 15 * S1 / 100)] {
        let mut m = model();
        (m.reset_hangs, m.clock_hangs) = (reset, !reset);
        assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Careful).err(), Some(Error::Controller(_))));
        assert!((longest..longest + S1 / 100).contains(&m.t), "{reset}: {}", m.t);
    }
    let mut m = model();
    let mut c = started(&mut m);
    let n = c.regs().commands;
    (c.regs().lines_hang, c.regs().plan) = (true, vec![(n + 1, Fault::NoAnswer)]);
    let before = c.regs().t;
    assert_eq!(c.read(5, &mut [0; S]), gone);
    assert!((S1 / 5..S1 / 4).contains(&(c.regs().t - before)));
    // The answer to CMD7 comes, and the card is busy with it for ever: five seconds, and then the other start.
    let seventh = { let mut m = model(); let _ = started(&mut m); m.seen.iter().position(|c| *c == 7).unwrap() + 1 };
    let mut m = model();
    m.plan = vec![(seventh, Fault::BusyForEver)];
    assert!(matches!(started(&mut m).held_back(), Some(Error::Command { index: 7, .. })));
    assert!((5 * S1..11 * S1 / 2).contains(&m.t), "{}", m.t);
}

/// What the card finds while it sends stands in its next answer, once. It is about that read, and is asked for with it: a
/// write or a flush after it is as innocent as it was.
#[test]
fn what_a_read_leaves_is_not_the_next_ones() {
    let start = to_start();
    for (n, untold) in [(1, false), (1, true), (4, false), (4, true)] {
        for (bit, at, times) in [(21, 5, 2), (19, 5, 2), (21, SECTORS - n as u64, 2), (31, 5, 1), (31, SECTORS - n as u64, 1), (22, 5, 1), (23, 5, 1)] {
            let what = format!("{n} sectors at {at}, bit {bit}, {untold}");
            let mut m = model();
            (m.end_untold, m.plan) = (untold, vec![(start + 1, Fault::SaysAfterwards(1 << bit))]);
            let mut c = started(&mut m);
            assert_eq!(c.read(at, &mut vec![0; n * S]), Ok(()), "{what}");
            assert_eq!(c.regs().seen[start..].iter().filter(|c| matches!(c, 17 | 18)).count(), times, "{what}");
            assert_eq!((c.write(9, &[1; S]), c.settle()), (Ok(()), Ok(())), "{what}");
            // One that says it each time does not give what it was asked for, and nothing that was written is lost.
            c.regs().plan = (0..200).map(|k| (k, Fault::SaysAfterwards(1 << 21))).collect();
            assert!(matches!(c.read(at, &mut vec![0; n * S]), Err(Error::Card { index: 13, answer }) if answer & 1 << 21 != 0), "{what}");
            c.regs().plan.clear();
            assert_eq!((c.settle(), c.write(9, &[2; S]), c.settle()), (Ok(()), Ok(()), Ok(())), "{what}");
        }
    }
}

/// A read whose blocks have all come is good, though the controller's CMD12 did not come to the card, or was one too many, or
/// the card looked past its end. It is so each time, and nothing is read twice.
#[test]
fn a_read_is_good_when_every_block_has_come() {
    let start = to_start();
    let data = bytes(3, 8 * S);
    for f in [Fault::SendsOn, Fault::SaysAfterwards(1 << 22), Fault::SaysAfterwards(1 << 23), Fault::SaysAfterwards(1 << 31), Fault::SaysAtTheEnd(1 << 31)] {
        for at in [5, SECTORS - 8, SECTORS - 9] {
            let mut m = model();
            let mut c = started(&mut m);
            c.write(at, &data).unwrap();
            c.regs().for_good = Some((start, f));
            for _ in 0..3 {
                let (mut back, n) = (vec![0; 8 * S], c.regs().commands);
                assert_eq!(c.read(at, &mut back), Ok(()), "{f:?} at {at}");
                assert!(back == data);
                assert_eq!(c.regs().seen[n..].iter().filter(|c| **c == 18).count(), 1, "{f:?} at {at}");
            }
            c.regs().for_good = None;
            assert_eq!((c.write(9, &data), c.settle()), (Ok(()), Ok(())), "{f:?} at {at}");
        }
    }
    // Without its blocks it is not. A card that has fewer sectors than it says is told by its own word, and not by the wire's.
    let mut m = model();
    m.plan = (0..3).flat_map(|k| [(start + 4 * k + 1, Fault::DataSpoiled(1)), (start + 4 * k + 4, Fault::Says(1 << 31))]).collect();
    let r = started(&mut m).read(5, &mut [0; 4 * S]);
    assert_eq!(m.seen[start..], [18, 13, 12, 13].repeat(3));
    assert!(matches!(r, Err(Error::Card { index: 13, answer }) if answer & 1 << 31 != 0), "{r:?}");
    // Nor is it when the card says at its end that the data is wrong. Only the answer to the controller's CMD12 has that, if it is one.
    let ends = |answer: Option<u32>| {
        let mut m = model();
        (m.end_untold, m.plan) = (answer.is_some(), vec![(start + 1, Fault::SaysAtTheEnd(1 << 21))]);
        let mut c = started(&mut m);
        c.regs().stands(answer.unwrap_or(0));
        let good = c.read(5, &mut [0; 4 * S]).is_ok();
        (good, m.seen[start..].iter().filter(|c| **c == 18).count())
    };
    // What stands there stands there each time.
    assert_eq!((ends(None), ends(Some(1 << 21 | 5 << 9))), ((true, 2), (false, 3)));
    assert_eq!((ends(Some(1 << 21 | 4 << 9)), ends(Some(1 << 21))), ((true, 1), (true, 1)));
    // The controller's CMD12 may still be on its way when the card is asked first. Then it needs no other one.
    let mut m = model();
    m.plan = vec![(start + 2, Fault::Says(1 << 9))];
    started(&mut m).read(5, &mut [0; 4 * S]).unwrap();
    assert_eq!(m.seen[start..], [18, 13, 13]);
    // What the card says to the one from here is as good as what it says to any other.
    let sends = |more: Option<(usize, Fault)>| {
        let mut m = model();
        m.plan = [(start + 1, Fault::SendsOn)].into_iter().chain(more).collect();
        let r = started(&mut m).read(5, &mut [0; 4 * S]);
        (r, m.seen[start..].to_vec())
    };
    let (r, seen) = sends(None);
    let stop = start + 1 + seen.iter().position(|c| *c == 12).unwrap();
    assert_eq!((r, seen.last()), (Ok(()), Some(&13)));
    for (f, reads) in [(Fault::Says(1 << 21), 2), (Fault::NoAnswer, 1), (Fault::AnswerSpoiled, 1)] {
        let (r, seen) = sends(Some((stop, f)));
        assert_eq!((r, seen.iter().filter(|c| **c == 18).count()), (Ok(()), reads), "{f:?}: {seen:?}");
    }
}

/// Whoever is not woken for long finds everything late, and it is there.
#[test]
fn what_is_there_is_not_late() {
    const S1: u64 = 1_000_000_000;
    let mut m = model();
    m.cache = Some(false);
    let _ = started(&mut m);
    // A second after any one command of a start, and at any one of its pauses.
    let (commands, pauses) = (m.commands, m.pauses);
    let naps = (1..=commands).map(|n| (n..n + 1, 0..0)).chain((1..=pauses).map(|n| (0..0, n..n + 1)));
    for (asleep, overslept) in naps {
        let mut m = model();
        m.gets_up_after = 1; // it counts how often it was asked, and a real one the time
        (m.cache, m.sleeps, m.oversleeps, m.asleep, m.overslept) = (Some(false), S1, S1, asleep.clone(), overslept.clone());
        let c = started(&mut m);
        assert_eq!((c.held_back(), c.pace()), (None, (50_000_000, 4)), "{asleep:?} {overslept:?}");
    }
    assert!(commands > 25 && pauses > 100, "{commands} commands and {pauses} pauses");
    // Six seconds at each of a request's.
    let mut m = model();
    let mut c = started(&mut m);
    c.regs().oversleeps = 6 * S1;
    let mut back = [0; S];
    c.write(5, &[7; S]).unwrap();
    c.read(5, &mut back).unwrap();
    c.settle().unwrap();
    assert!(back == [7; S]);
}

#[test]
fn a_controller_that_does_not_free_its_lines_is_the_end() {
    let start = to_start();
    for (n, tells) in [(1, false), (2, false), (1, true)] {
        let mut m = model();
        (m.tells, m.plan) = (tells, vec![(start + n, Fault::NoAnswer)]);
        let mut c = started(&mut m);
        c.regs().lines_hang = true;
        assert_eq!(c.write(5, &[1; S]), Err(Error::Gone));
        assert_eq!(c.regs().commands, start + n, "nothing is asked any more");
        c.regs().lines_hang = false;
        assert_eq!(c.settle(), Err(Error::Gone));
    }
}

/// Only the reads are ended by the controller, and nothing rests on whether it tells how that went.
#[test]
fn the_controller_may_keep_its_end_to_itself() {
    let mut m = model();
    m.end_untold = true;
    let mut c = started(&mut m);
    let data = bytes(5, 9 * S);
    let mut back = vec![0; 9 * S];
    c.write(5, &data).unwrap();
    c.read(5, &mut back).unwrap();
    assert!(back == data);
    let n = c.regs().commands;
    let mut seen = c.regs().seen.clone();
    seen.dedup();
    assert_eq!(seen[seen.len() - 5..], [25, 12, 13, 18, 13]);
    // What is wrong with a long write is told all the same.
    c.regs().plan = vec![(n + 1, Fault::SaysAtTheEnd(1 << 19))];
    assert!(matches!(c.write(5, &data), Err(Error::Card { index: 12, .. })));
}

/// A start that ends at the question for the bus modes, or at the second answer to it: so many CMD0, nothing behind it, and no clock for the card.
fn ended_at_the_level(m: &mut Model, starts: usize) {
    assert_eq!((m.seen.last(), m.seen.iter().filter(|c| **c == 0).count()), (Some(&6), starts));
    assert_eq!(m.get(0x2c) & 4, 0, "the card has a clock");
}

/// The slot keeps its power when the machine starts anew, so somebody may have left the card at 1.8 V. It says so itself.
#[test]
fn a_card_that_stayed_at_1v8_is_not_taken() {
    for pace in [Pace::Best, Pace::Careful] {
        for (names, word) in [(0x8007, "1.8 V, from"), (0x8017, "1.8 V, from"), (0x800b, "1.8 V, from"), (0x8013, "1.8 V, from"), (0x801f, "1.8 V, from"), (0, "no answer"), (3, "no answer"), (0x8002, "no answer"), (0x0380, "no answer"), (0x801e, "no answer"), (0x8023, "no answer"), (0xffff, "no answer")] {
            let mut m = model();
            m.names = vec![names];
            match Card::start(&mut m, HOST, Slot::Mute, pace).err() {
                Some(e @ Error::Level { why, word: told }) => assert!(why.contains(word) && told == names as u32 && format!("{e}").ends_with(&format!(" {names:#x}. The card gets no clock any more. Switch the machine off, take the card out and put it back: a restart is not enough. If it says so again, use another card")), "{names:#x}: {e}"),
                other => panic!("{names:#x}: {other:?}"),
            }
            assert!(!m.seen.iter().any(|c| matches!(c, 17 | 18 | 24 | 25 | 42 | 48 | 51)), "{:?}", m.seen);
            ended_at_the_level(&mut m, 1);
        }
        // No answer is none, and nobody asks again.
        let level = { let mut m = model(); let _ = started(&mut m); m.seen.iter().position(|c| *c == 6).unwrap() + 1 };
        // The others strike a second block, a write or the end of several blocks, or show at the next command.
        let here = |f: &Fault| matches!(f, Fault::NoAnswer | Fault::AnswerSpoiled | Fault::Silence | Fault::DataSpoiled(0) | Fault::DataLate(0) | Fault::DataNever(0) | Fault::Says(_) | Fault::EndNever | Fault::BusyLong | Fault::Removed | Fault::Swapped);
        assert_eq!(FAULTS.iter().filter(|f| here(f)).count(), 15);
        for f in FAULTS.into_iter().filter(here) {
            let mut m = model();
            m.plan = vec![(level, f)];
            let e = Card::start(&mut m, HOST, Slot::Mute, pace).err();
            assert!(matches!(e, Some(Error::Level { why, .. }) if why.contains(if matches!(f, Fault::Says(_)) { "and its answer is" } else { "the controller's status is" })), "{f:?}: {e:?}");
            ended_at_the_level(&mut m, 1);
        }
        // The question does not even go out, for the lines are not free.
        let mut m = model();
        m.plan = vec![(level - 1, Fault::Wedged)];
        let r = Card::start(&mut m, HOST, Slot::Mute, pace).map(|c| (c.modes(), c.held_back().is_some_and(|e| matches!(e, Error::Controller(_)))));
        if pace == Pace::Best {
            assert_eq!(r, Ok((0x8003, true)), "the second try asks it");
        } else {
            assert!(matches!(r, Err(Error::Controller(_))), "{r:?}");
            assert_eq!((m.seen.len(), m.get(0x2c) & 4), (level - 1, 0));
        }
    }
    // The second start asks again.
    let mut m = model();
    (m.lies, m.names) = ((true, false), vec![0x8003, 0x8007]);
    assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::Level { why, word: 0x8007 }) if why.contains("not those from before")));
    ended_at_the_level(&mut m, 2);
    // And a card that says something else then, good by itself, is not known either.
    let mut m = model();
    (m.lies, m.names) = ((true, false), vec![0x8003, 0x8001]);
    assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::Level { why, .. }) if why.contains("not those from before")));
    ended_at_the_level(&mut m, 2);
    // What it says when it is switched to High Speed has to be the same.
    for later in [0x8001, 0x8007, 0] {
        let mut m = model();
        m.names = vec![0x8003, later];
        assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::Level { why, .. }) if why.contains("not those from before")), "{later:#x}");
        ended_at_the_level(&mut m, 1);
    }
    // Good, and what it says is kept.
    for (names, want) in [(0x8003, (50_000_000, 4)), (0x8001, (25_000_000, 4))] {
        let mut m = model();
        m.names = vec![names];
        let c = started(&mut m);
        assert_eq!((c.modes(), c.pace(), c.held_back()), (names, want, None));
    }
}

/// Whatever a try ends with, the card has no clock behind it. In most of these nobody knows at which voltage it is.
#[test]
fn a_card_that_is_not_taken_has_no_clock() {
    let ends = |set: &dyn Fn(&mut Model), pace| {
        let mut m = model();
        set(&mut m);
        let e = Card::start(&mut m, HOST, Slot::Mute, pace).err().expect("it is not taken");
        assert_eq!(m.get(0x2c) & 4, 0, "{e:?}: the card has a clock");
    };
    for pace in [Pace::Best, Pace::Careful] {
        ends(&|m| m.present = false, pace);
        ends(&|m| m.first_version = true, pace);
        ends(&|m| m.standard_capacity = true, pace);
        ends(&|m| m.locked = true, pace);
        ends(&|m| m.gets_up_after = 1000, pace);
        ends(&|m| m.zero_address = 9, pace);
        ends(&|m| m.csd_form = 0, pace);
        ends(&|m| m.for_good = Some((3, Fault::NoAnswer)), pace);
        ends(&|m| m.for_good = Some((9, Fault::AnswerSpoiled)), pace);
        // Behind the question.
        ends(&|m| m.cache = Some(true), pace);
    }
}

/// The slot keeps its power when the machine starts anew, so somebody may have left the card with its cache on.
#[test]
fn a_card_with_its_cache_on_is_not_taken() {
    let looks = |m: &Model| m.seen.iter().filter(|c| **c == 48).count();
    for pace in [Pace::Best, Pace::Careful] {
        let mut m = model();
        m.cache = Some(true);
        match Card::start(&mut m, HOST, Slot::Mute, pace).err() {
            Some(Error::Unfit(why)) => assert!(why.contains("take the card out"), "{why}"),
            other => panic!("{other:?}"),
        }
        assert_eq!((looks(&m), m.seen.iter().any(|c| matches!(c, 24 | 25))), (2, false), "one start, and nothing is written");
        let mut m = model();
        m.cache = Some(false);
        let c = Card::start(&mut m, HOST, Slot::Mute, pace).unwrap();
        assert_eq!((c.held_back(), c.pace()), (None, if pace == Pace::Best { (50_000_000, 4) } else { (25_000_000, 1) }));
        let mut c = c;
        assert_eq!(c.took(), 0, "the start is no request");
        assert_eq!(looks(&m), 2);
    }
    let mut m = model();
    let _ = started(&mut m);
    assert_eq!(looks(&m), 0, "a card without extensions is not asked");
    let first = { let mut m = model(); m.cache = Some(false); let _ = started(&mut m); m.seen.iter().position(|c| *c == 48).unwrap() + 1 };
    // One fault at a look, whichever, and it is seen all the same.
    for n in [first, first + 1] {
        for f in FAULTS.into_iter().filter(|f| passing(*f)) {
            let mut m = model();
            (m.cache, m.plan) = (Some(true), vec![(n, f)]);
            assert!(matches!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::Unfit(_))), "{n} {f:?}");
        }
    }
    // One that has the registers and does not give them may have it on, whichever of the two looks fails, and in
    // whichever way. It is asked in both starts, and then not taken. That a look needs a second is no failure.
    let does_not_say = |r: Result<Card<&mut Model>, Error>| matches!(r.err(), Some(Error::Controller(why)) if why.contains("does not say"));
    for (which, on) in [(0, true), (1, true), (0, false), (1, false)] {
        for f in [Fault::DataSpoiled(0), Fault::Says(1 << 22), Fault::NoAnswer, Fault::DataNever(0), Fault::SaysAfterwards(1 << 19)] {
            let mut m = model();
            (m.cache, m.refuses_look) = (Some(on), Some((which, f)));
            assert!(does_not_say(Card::start(&mut m, HOST, Slot::Mute, Pace::Best)), "{which} {on} {f:?}");
            assert!(m.t < 2_600_000_000, "each look has its own end, in both starts: {}", m.t);
            if !matches!(f, Fault::DataNever(_)) {
                assert_eq!(looks(&m), 2 * (3 + which), "{f:?}");
            }
        }
        let mut m = model();
        (m.cache, m.look_ns) = (Some(on), 1_000_000_000);
        let r = Card::start(&mut m, HOST, Slot::Mute, Pace::Best);
        assert!(if on { matches!(r.err(), Some(Error::Unfit(_))) } else { r.is_ok_and(|c| c.held_back().is_none()) });
    }
    // The other start does not ask what is known.
    let mut m = model();
    (m.cache, m.lies) = (Some(false), (true, false));
    assert!(started(&mut m).held_back().is_some());
    assert_eq!(looks(&m), 2);
    // A card that does not come back from the look is started once more, and one that has gone is not there.
    let mut m = model();
    (m.cache, m.plan) = (Some(false), (first..first + 4).map(|n| (n, Fault::NoAnswer)).collect());
    let mut c = started(&mut m);
    assert!(matches!(c.held_back(), Some(Error::Controller(_))) && !c.gone());
    c.write(5, &[1; S]).unwrap();
    let mut m = model();
    (m.cache, m.plan) = (Some(false), vec![(first, Fault::Removed)]);
    assert_eq!(Card::start(&mut m, HOST, Slot::Mute, Pace::Best).err(), Some(Error::NoCard));
}

/// The card says where its registers are, and may say anything.
#[test]
fn the_cards_word_about_its_registers_is_read_with_care() {
    // The code, the next one, how many sets of registers, and where the first is.
    let info = |all: &[(usize, u16, u16, u8, u32)], count: u8| {
        let mut b = [0u8; S];
        b[4] = count;
        for (at, code, next, sets, first) in all {
            b[*at..at + 2].copy_from_slice(&code.to_le_bytes());
            b[at + 40..at + 42].copy_from_slice(&next.to_le_bytes());
            b[at + 42] = *sets;
            b[at + 44..at + 48].copy_from_slice(&first.to_le_bytes());
        }
        performance(&b)
    };
    assert_eq!(info(&[(16, 2, 0, 1, 2 << 18)], 1), Some(2 << 18));
    assert_eq!(info(&[(16, 1, 464, 1, 1 << 18), (464, 2, 0, 2, 0xff << 24 | 15 << 18 | 0x1_fefc)], 2), None, "the switch would lie past the space");
    assert_eq!(info(&[(16, 1, 464, 1, 1 << 18), (464, 2, 0, 2, 0xff << 24 | 15 << 18 | 0x1_fefb)], 2), Some(15 << 18 | 0x1_fefb));
    for (what, got) in [
        ("there is none", info(&[(16, 2, 0, 1, 0)], 0)),
        ("another function", info(&[(16, 1, 0, 1, 0)], 1)),
        ("it has no registers", info(&[(16, 2, 0, 0, 0)], 1)),
        ("it is not counted", info(&[(16, 1, 64, 1, 0), (64, 2, 0, 1, 0)], 1)),
        ("the next one is over the end", info(&[(16, 1, 465, 1, 0)], 9)),
        ("the next one is far away", info(&[(16, 1, u16::MAX, 1, 0)], 9)),
        ("the next one is the same", info(&[(16, 1, 16, 1, 0)], 255)),
        ("the next one is in the head", info(&[(16, 1, 4, 1, 0), (4, 2, 0, 1, 0)], 2)),
        ("the end of the list", info(&[(16, 1, 0, 1, 0)], 255)),
    ] {
        assert_eq!(got, None, "{what}");
    }
}

const FAULTS: [Fault; 28] = [
    Fault::NoAnswer,
    Fault::AnswerSpoiled,
    Fault::Silence,
    Fault::DataSpoiled(0),
    Fault::DataSpoiled(2),
    Fault::DataLate(0),
    Fault::DataLate(2),
    Fault::DataNever(0),
    Fault::DataNever(1),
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
    Fault::SaysAfterwards(1 << 21),
    Fault::SaysAfterwards(1 << 31),
    Fault::SendsOn,
    Fault::EndNever,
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
    (m.plan, m.tells) = (plan, tells);
    sleepy(&mut m, sleeps);
    let (mut results, mut had_to, mut lost) = (Vec::new(), Vec::new(), false);
    // What each sector may hold.
    let mut truth: std::collections::BTreeMap<u64, Vec<Vec<u8>>> = Default::default();
    truth.insert(0, vec![bytes(7, S)]);
    let slot = slot(&m);
    let mut card = match Card::start(&mut m, HOST, slot, Pace::Best) {
        // It was swapped before anybody knew the first one.
        Ok(mut c) => match c.regs().fill {
            0 => c,
            _ => return (c.regs().commands, 0, vec![], vec![]),
        },
        Err(e) => {
            // What is asked when the end has come is waited for no longer, and slept over.
            assert!(m.t < 9_000_000_000 + 5 * sleeps, "{what}: {} ns to say {e:?}", m.t);
            // What the wire did is not said of the card.
            if matches!(one, Some(Fault::NoAnswer | Fault::AnswerSpoiled | Fault::Silence | Fault::Wedged)) {
                assert!(!matches!(e, Error::Unfit(_) | Error::NoCard), "{what}: {e:?}");
            }
            if !lasting {
                m.plan.clear();
                m.sleeps = 0;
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
        let start = to_start();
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
    let start = to_start();
    for tells in [false, true] {
        for (what, blocks, sleeps, plan) in [
            ("the write, and its data late", 1, 600_000_000, vec![(1, Fault::Says(WORN)), (1, Fault::DataLate(0))]),
            ("the same with several", 3, 600_000_000, vec![(1, Fault::Says(WORN)), (1, Fault::DataSpoiled(0))]),
            ("the CMD12, and busy for long", 2, 600_000_000, vec![(1, Fault::DataSpoiled(1)), (3, Fault::Says(WORN)), (3, Fault::BusyLong)]),
            ("the end, and busy for long", 2, 600_000_000, vec![(1, Fault::SaysAtTheEnd(WORN)), (2, Fault::BusyLong)]),
            ("the end, and busy for long before it", 2, 600_000_000, vec![(1, Fault::SaysAtTheEnd(WORN)), (1, Fault::BusyLong)]),
            ("the end, and busy for longer than anybody waits", 2, 0, vec![(1, Fault::SaysAtTheEnd(WORN)), (1, Fault::BusyLong)]),
        ] {
            let plan = plan.into_iter().map(|(n, f)| (start + n, f)).collect();
            let (_, _, r, had_to) = run(tells, sleeps, plan, &[Do::Write(5, blocks), Do::Settle]);
            assert!(matches!(r[0], Err(Error::Card { answer, .. }) if answer & WORN != 0), "{what}: {r:?}");
            assert_eq!((r[1], &had_to[..]), (r[0], &[true, true][..]), "{what}");
        }
        // Two writes that go wrong in the same way are two, and none of them is done again.
        let mut m = model();
        m.tells = tells;
        let mut c = started(&mut m);
        for (at, more) in [(5, Fault::SaysAtTheEnd(WORN)), (7, Fault::BusyLong)] {
            let n = c.regs().commands;
            c.regs().plan = vec![(n + 1, Fault::SaysAtTheEnd(WORN)), (n + 1, more)];
            assert!(matches!(c.write(at, &[1; 2 * S]), Err(Error::Card { answer, .. }) if answer & WORN != 0), "at {at}");
            assert_eq!(c.regs().seen[n..].iter().filter(|c| **c == 25).count(), 1);
        }
        // One that is spoiled is not believed, whatever it says.
        let plan = vec![(start + 1, Fault::Says(WORN)), (start + 1, Fault::AnswerSpoiled)];
        let (_, _, r, _) = run(tells, 600_000_000, plan, &[Do::Write(5, 1), Do::Settle]);
        assert_eq!(r, [Ok(()), Ok(())]);
        // Nor is the end's. That the transfer is over does not make it better, and all is done again.
        for (command, plan) in [(18, vec![(start + 1, Fault::EndSpoiled)]), (25, vec![(start + 2, Fault::AnswerSpoiled), (start + 2, Fault::Says(WORN))])] {
            let mut m = model();
            (m.tells, m.plan) = (tells, plan);
            let mut c = started(&mut m);
            let r = if command == 25 { c.write(5, &[1; 2 * S]) } else { c.read(5, &mut [0; 2 * S]) };
            assert_eq!((r, c.settle()), (Ok(()), Ok(())));
            drop(c);
            assert_eq!(m.seen.iter().filter(|c| **c == command).count(), 2);
        }
        // What is over is over, though its time ran out: the card takes it once.
        let (_, _, r, _) = run(tells, 600_000_000, vec![(start + 1, Fault::BusyLong)], &[Do::Write(5, 2), Do::Settle]);
        assert_eq!(r, [Ok(()), Ok(())]);
        let mut m = model();
        (m.tells, m.plan) = (tells, vec![(start + 1, Fault::BusyLong)]);
        sleepy(&mut m, 600_000_000);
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
    assert_eq!(d.write(&mut c, 0, &[1; S]), Err(Error::ReadOnly));
    assert_eq!(d.write(&mut c, 0, &[1; 3]), Err(Error::ReadOnly));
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
