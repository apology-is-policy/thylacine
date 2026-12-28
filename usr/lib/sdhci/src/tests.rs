use crate::card::{Card, Error, Pace, Regs, SECTOR};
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

fn started(m: &mut Model) -> Card<&mut Model> {
    Card::start(m, HOST_HZ, Pace::Best).expect("a good card starts")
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
        let c = Card::start(&mut m, HOST_HZ, pace).unwrap();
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
        let c = Card::start(&mut m, hz, Pace::Best).unwrap_or_else(|e| panic!("{hz}: {e:?}"));
        assert!(c.pace().0 <= 50_000_000);
    }
    for hz in [0, 818_400_001, u32::MAX] {
        assert!(matches!(Card::start(model(), hz, Pace::Best), Err(Error::Unfit(_))), "{hz}");
    }
}

#[test]
fn what_is_not_driven_is_refused_with_a_reason() {
    let unfit = |set: &dyn Fn(&mut Model), word: &str| {
        let mut m = model();
        set(&mut m);
        match Card::start(&mut m, HOST_HZ, Pace::Best).err() {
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

    let mut m = model();
    m.present = false;
    assert_eq!(Card::start(&mut m, HOST_HZ, Pace::Best).err(), Some(Error::NoCard));
    let mut m = model();
    m.reset_hangs = true;
    assert!(matches!(Card::start(&mut m, HOST_HZ, Pace::Best).err(), Some(Error::Controller(_))));
    let mut m = model();
    m.broken_line = true;
    assert!(Card::start(&mut m, HOST_HZ, Pace::Best).is_err());
    assert!(Card::start(&mut m, HOST_HZ, Pace::Careful).is_ok(), "one line is whole");
}

#[test]
fn an_address_of_nobody_is_not_taken() {
    let mut m = model();
    m.zero_address_first = true;
    let mut c = started(&mut m);
    c.read(0, &mut [0; S]).unwrap();
}

#[test]
fn a_protected_card_is_read_and_not_written() {
    let mut m = model();
    m.protected = true;
    let mut c = started(&mut m);
    assert!(c.read_only());
    c.read(5, &mut [0; S]).unwrap();
    assert_eq!(c.write(5, &[1; S]), Err(Error::Argument));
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
        let start = {
            let mut probe = model();
            let _ = started(&mut probe);
            probe.commands
        };
        m.plan = (start + 1..start + 40).map(|n| (n, past)).collect();
        started(&mut m).read(at, &mut [0; 2 * S])
    };
    assert_eq!(run(SECTORS - 2), Ok(()));
    assert!(matches!(run(SECTORS - 3), Err(Error::Card { index: 18, .. })));
}

const FAULTS: [Fault; 16] = [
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
];

fn passing(f: Fault) -> bool {
    !matches!(f, Fault::BusyForEver | Fault::Removed | Fault::Swapped)
}

enum Do {
    Write(u64, usize),
    Read(u64, usize),
    Settle,
}

/// Runs the same work with the plan's faults. Whatever comes back without an error has to be true.
fn work(plan: Vec<(usize, Fault)>, ops: &[Do]) -> (usize, Vec<Result<(), Error>>) {
    let what = format!("{plan:?}");
    let lasting = plan.iter().any(|(_, f)| !passing(*f));
    let mut m = model();
    m.plan = plan;
    let mut results = Vec::new();
    // What each sector may hold.
    let mut truth: std::collections::BTreeMap<u64, Vec<Vec<u8>>> = Default::default();
    truth.insert(0, vec![bytes(7, S)]);
    let mut card = match Card::start(&mut m, HOST_HZ, Pace::Best) {
        // It was swapped before anybody knew the first one.
        Ok(mut c) => match c.regs().fill {
            0 => c,
            _ => return (c.regs().commands, vec![]),
        },
        Err(e) => {
            assert!(m.t < 20_000_000_000, "{what}: {} ns to say {e:?}", m.t);
            if !lasting {
                m.plan.clear();
                let _ = started(&mut m);
            }
            return (m.commands, vec![Err(e)]);
        }
    };
    for (i, op) in ops.iter().enumerate() {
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
        let gone = card.gone();
        assert_eq!(gone, matches!(r, Err(Error::Gone)), "{what}: {r:?}");
        results.push(r);
    }
    let gone_at = results.iter().position(|r| *r == Err(Error::Gone));
    if let Some(g) = gone_at {
        assert!(lasting, "{what}: gone, by a fault that passes");
        assert!(results[g..].iter().all(|r| *r == Err(Error::Gone)), "{what}: it came back");
    }
    assert!(m.t < 60_000_000_000, "{what}: {} ns", m.t);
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
    (m.commands, results)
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
    let (all, clean) = work(vec![], &WORK);
    assert!(clean.iter().all(|r| r.is_ok()));
    let start = {
        let mut m = model();
        let _ = started(&mut m);
        m.commands
    };
    let mut hidden = 0;
    for n in 1..=all {
        for f in FAULTS {
            let (_, r) = work(vec![(n, f)], &WORK);
            if n <= start {
                continue;
            }
            // One that passes is hidden by trying again. Only settle passes on what the card tells it.
            let told = r.iter().zip(&WORK).filter(|(r, _)| r.is_err()).all(|(_, op)| matches!(op, Do::Settle));
            if passing(f) {
                assert!(told, "{n} {f:?}: {r:?}");
                hidden += 1;
            }
        }
    }
    println!("{all} commands, {start} of them to start; {hidden} faults that nobody noticed");
    assert!(hidden > 200);
}

#[test]
fn a_fault_that_comes_again_is_told() {
    let start = {
        let mut m = model();
        let _ = started(&mut m);
        m.commands
    };
    for f in [Fault::DataSpoiled(0), Fault::DataLate(0)] {
        for op in [Do::Read(10, 1), Do::Write(10, 1), Do::Read(10, 4), Do::Write(10, 4)] {
            let plan = (start + 1..start + 30).map(|n| (n, f)).collect();
            let (_, r) = work(plan, &[op, Do::Settle]);
            assert!(matches!(r[0], Err(Error::Command { .. })), "{f:?}: {r:?}");
            assert_eq!(r[1], Ok(()), "the card stands, and says so");
        }
    }
}

#[test]
fn two_faults_at_random() {
    let (all, _) = work(vec![], &WORK);
    let mut x = 88172645463325252u64;
    let mut next = |n: usize| {
        x ^= x << 13;
        x ^= x >> 7;
        x ^= x << 17;
        (x % n as u64) as usize
    };
    for _ in 0..3000 {
        let plan = vec![(1 + next(all), FAULTS[next(16)]), (1 + next(all + 10), FAULTS[next(16)]), (1 + next(all + 10), FAULTS[next(16)])];
        work(plan, &WORK);
    }
}

#[test]
fn an_error_that_the_card_tells_at_settle_is_passed_on() {
    let run = |fault| {
        let mut m = model();
        let start = {
            let mut p = model();
            let _ = started(&mut p);
            p.commands
        };
        m.plan = vec![(start + 1, fault)];
        started(&mut m).settle()
    };
    assert!(matches!(run(Fault::Says(1 << 19)), Err(Error::Card { index: 13, .. })));
    assert_eq!(run(Fault::AnswerSpoiled), Ok(()), "that was the wire and not the card");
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
