use super::*;
use core::fmt::Arguments;
use std::{collections::HashMap, collections::VecDeque, format, fs::File, os::unix::fs::FileExt, string::String, string::ToString, vec, vec::Vec};

const PLAN: Plan = Plan { card: Card { salt: 0x0123_4567_89ab_cdef, sectors: [LEAST + 5, 3 << 20] }, new: 0xfedc_ba98_7654_3210 };
const GOOD: &[u8] = b"repeated=0 failed=0 held-back=0 khz=50000 lines=4\n";
const ALL: usize = usize::MAX;
const BOTH: Option<Others> = Some(Others { server: true, owner: true });

/// A machine whose card is right, and one thing that is not.
struct Made {
    plan: Plan,
    /// Partition 3: what is not here is nought.
    pool: HashMap<u64, [u8; SECTOR]>,
    /// Or a file that is a card, and where it begins there.
    file: Option<(File, u64)>,
    sizes: [u64; 2],
    now: u64,
    /// What a read and a write take, and the Warden's start.
    takes: u64,
    starts: u64,
    says: VecDeque<Option<&'static [u8]>>,
    /// What the Warden answers, and how long after the question. An empty piece is a tenth of a second without a word.
    leave: Vec<Option<&'static [u8]>>,
    after: u64,
    asked: Option<u64>,
    health: Option<&'static [u8]>,
    to_write: i64,
    /// Partition 3 can be written, and how many bytes it has by then if not the same.
    both: bool,
    again: Option<u64>,
    /// The Warden ends, and the card's server does, when so many requests were done.
    dies: usize,
    ends: usize,
    with: i32,
    /// So long behind that request the Warden still runs.
    lives: u64,
    /// When the last request was answered.
    last: u64,
    closed: Option<u64>,
    requests: usize,
    writes: Vec<(u64, usize)>,
    /// Which requests these were.
    asked_at: Vec<usize>,
    /// What the first read from this request on answers, and how much one reads at the most.
    misreads: Option<(usize, i64)>,
    most: usize,
    /// What write call number so and so answers in place of its length, and how many of its bytes the card has all the same.
    fails: Option<(usize, i64, usize)>,
    /// The sector that a written one goes to.
    maps: fn(u64) -> u64,
    /// Write calls that are answered and do nothing.
    lost: fn(usize) -> bool,
    /// The rest of a sector that is written in part is nought behind it.
    zeroes: bool,
    settles: i64,
    log: Vec<&'static str>,
    said: Vec<String>,
    /// When each of these was said.
    spoke: Vec<u64>,
    /// So many writes were answered, and so many bytes of the next one.
    answered: (usize, u64),
}

fn made() -> Made {
    let list = List::new(PLAN);
    let mut pool = HashMap::new();
    for p in list.all() {
        let p = list.around(*p);
        for s in p.at / S..(p.at + p.len) / S {
            pool.insert(s, list.sector(s, 0));
        }
    }
    Made {
        plan: PLAN,
        pool,
        file: None,
        sizes: PLAN.card.sectors.map(|n| n * S),
        now: 7 * SECOND,
        takes: SECOND / 10,
        starts: 0,
        says: [Some(&b"STAYING\n"[..])].into(),
        leave: vec![Some(b"WRITE\n"), None],
        after: SECOND,
        asked: None,
        health: Some(GOOD),
        to_write: 30,
        both: false,
        again: None,
        dies: usize::MAX,
        ends: usize::MAX,
        with: 0,
        lives: 0,
        last: 0,
        closed: None,
        requests: 0,
        writes: vec![],
        asked_at: vec![],
        misreads: None,
        most: usize::MAX,
        fails: None,
        maps: |s| s,
        lost: |_| false,
        zeroes: false,
        settles: 0,
        log: vec![],
        said: vec![],
        spoke: vec![],
        answered: (0, 0),
    }
}

impl Made {
    fn note(&mut self, what: &'static str) {
        self.now += 1;
        if self.log.last() != Some(&what) {
            self.log.push(what);
        }
    }
    /// What somebody has of a machine that stands now: the last line with numbers on the monitor, and that is painted ten times a second. So
    /// many writes were answered, so many bytes of the next one, and so many more may have been asked for.
    fn film(&self) -> Option<(usize, u64, u64)> {
        let seen = self.spoke.iter().filter(|&&at| at + 3 * SECOND / 10 <= self.now).count();
        self.said[..seen].iter().rev().find_map(|s| {
            let n: Vec<u64> = s.split(|c: char| !c.is_ascii_digit()).filter_map(|d| d.parse().ok()).collect();
            match () {
                _ if s.starts_with("write ") && s.contains(" from its byte ") => Some((n[0] as usize - 1, n[2], n[3])),
                _ if s.starts_with("all ") && s.contains(" writes were answered") => Some((n[0] as usize, 0, 0)),
                _ if s.contains(" write(s) were answered, then ") => Some((n[0] as usize, n[1], n[2])),
                _ => None,
            }
        })
    }
    /// Behind the first write that is asked of every request: the Mac holds the card to the film.
    fn filmed(&self) {
        if !self.writes.is_empty() {
            let (k, done, _) = self.film().unwrap();
            assert_eq!((k, done), self.answered, "the film is not where the card is: {:?}", self.said.last());
        }
    }
    fn get(&self, s: u64) -> [u8; SECTOR] {
        let mut b = [0; SECTOR];
        match &self.file {
            Some((f, begin)) => f.read_exact_at(&mut b, begin + s * S).unwrap(),
            None => b = self.pool.get(&s).copied().unwrap_or(b),
        }
        b
    }
    fn set(&mut self, s: u64, b: [u8; SECTOR]) {
        match &self.file {
            Some((f, begin)) => f.write_all_at(&b, begin + s * S).unwrap(),
            None => drop(self.pool.insert(s, b)),
        }
    }
}

impl World for Made {
    /// It moves in what enters the kernel, and to look at it does not.
    fn now(&mut self) -> u64 {
        self.now
    }
    fn pause(&mut self) {
        self.now += SECOND / 10;
        assert!(self.now < 9000 * SECOND, "it waits for ever");
    }
    fn say(&mut self, what: Arguments) {
        self.now += 1;
        self.said.push(what.to_string());
        self.spoke.push(self.now);
    }
    fn start(&mut self) -> bool {
        self.note("start");
        self.now += self.starts;
        true
    }
    fn look(&mut self) -> Seen {
        self.now += 1;
        let over = self.requests >= self.dies && (self.requests > self.dies || self.now > self.last + self.lives) || self.closed.is_some_and(|at| self.now > at + SECOND);
        if over { Seen::Ended(self.with) } else { Seen::Runs }
    }
    fn others(&mut self) -> Option<Others> {
        self.now += 1;
        if self.closed.is_none() && self.requests < self.dies { BOTH } else { Some(Others { server: false, owner: false }) }
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        self.now += 1;
        if self.says.is_empty() && self.asked.is_some_and(|at| self.now >= at + self.after) {
            self.says = core::mem::take(&mut self.leave).into();
        }
        match self.says.pop_front() {
            None | Some(Some(b"")) => Heard::Nothing,
            Some(None) => Heard::End,
            Some(Some(piece)) => {
                into[..piece.len()].copy_from_slice(piece);
                Heard::Bytes(piece.len())
            }
        }
    }
}

impl Session for Made {
    fn attach(&mut self) -> bool {
        self.note("attach");
        true
    }
    fn open_to_write(&mut self, which: usize) -> i64 {
        assert_eq!(which, 0, "the other one is not tried");
        self.note("write 2");
        self.to_write
    }
    fn open(&mut self, which: usize) -> Option<u64> {
        self.note(["open 2", "open 3"][which]);
        Some(self.sizes[which])
    }
    fn read(&mut self, which: usize, at: u64, into: &mut [u8]) -> i64 {
        assert_eq!(which, POOL);
        self.filmed();
        self.note("read");
        self.now += self.takes;
        self.requests += 1;
        self.last = self.now;
        if let Some((_, answer)) = self.misreads.filter(|m| self.requests >= m.0) {
            self.misreads = None;
            return if answer > 0 { into.len() as i64 + answer } else { answer };
        }
        let n = into.len().min((self.sizes[POOL] - at) as usize).min(self.most);
        each_sector(at, &mut into[..n], |s, from, part| part.copy_from_slice(&self.get(s)[from..from + part.len()]));
        n as i64
    }
    fn close(&mut self) {
        self.filmed();
        self.note("close");
        self.closed = Some(self.now);
    }
}

impl Hand for Made {
    fn open_both(&mut self) -> Option<u64> {
        assert!(self.asked.is_some_and(|asked| self.now >= asked + self.after), "nobody gave leave");
        self.note("open 3 to write");
        assert!(!core::mem::replace(&mut self.both, true), "once in the whole start");
        self.again.or(Some(self.sizes[POOL]))
    }
    fn write(&mut self, at: u64, bytes: &[u8]) -> i64 {
        assert!(self.both, "the file is open for reading alone");
        self.note("write");
        // Whoever has only the film sees what is asked for now, and not what was.
        assert_eq!(self.film(), Some((self.answered.0, self.answered.1, bytes.len() as u64)), "{:?}", self.said.last());
        assert!(self.said.last().unwrap().ends_with(&format!(": {} bytes at byte {at}.", bytes.len())), "{:?}", self.said.last());
        self.now += self.takes;
        self.requests += 1;
        self.last = self.now;
        self.writes.push((at, bytes.len()));
        self.asked_at.push(self.requests);
        let k = self.writes.len();
        let (answer, does) = match self.fails {
            Some((n, answer, does)) if n == k => (answer, does),
            _ => (bytes.len() as i64, if (self.lost)(k) { 0 } else { ALL }),
        };
        // The card gets whole sectors from its server, also where a write ends within one.
        let does = if does < bytes.len() { ((at + does as u64) / S * S).saturating_sub(at) as usize } else { does };
        self.answered.1 += if (1..=bytes.len() as i64).contains(&answer) { answer as u64 } else { 0 };
        if calls_of(self.plan, self.answered.0 + 1) == k && answer == bytes.len() as i64 {
            self.answered = (self.answered.0 + 1, 0);
        }
        if does > 0 {
            each_sector(at, &mut bytes[..does.min(bytes.len())].to_vec(), |s, from, part| {
                let s = (self.maps)(s);
                let mut b = if self.zeroes { [0; SECTOR] } else { self.get(s) };
                b[from..from + part.len()].copy_from_slice(part);
                self.set(s, b);
            });
        }
        answer
    }
    fn settle(&mut self) -> i64 {
        self.filmed();
        self.note("flush");
        self.settles
    }
    fn health<'a>(&mut self, into: &'a mut [u8]) -> Option<&'a [u8]> {
        self.note("health");
        let text = self.health?;
        into[..text.len()].copy_from_slice(text);
        Some(&into[..text.len()])
    }
}

impl Leave for Made {
    fn ask(&mut self) -> bool {
        self.note("ask");
        assert_eq!(self.asked.replace(self.now), None, "once in the whole start");
        true
    }
    fn quiet(&mut self) -> bool {
        self.now += 1;
        self.requests < self.ends
    }
}

const RIGHT: &str = "THE CARD GIVES BACK WHAT WAS WRITTEN. Whether it stays without power is for the Mac to say.";
const NOTHING: &str = "NOTHING WAS WRITTEN. This says nothing of the card.";
const EARLY: &str = "THE TEST ENDED EARLY, AND SOMETHING WAS WRITTEN: ";
const LAST: &str = "RAM diagnostic only. Nothing was started from the card. No login or retry.";
const SO_FAR: &str = "so far: ";

fn run(mut w: Made) -> (bool, Made) {
    let good = once(Some(PLAN), &mut vec![0; 2 * CHUNK], &mut w);
    assert_eq!(w.said.last().unwrap(), LAST);
    let verdicts = [RIGHT, NOTHING, EARLY].map(|v| w.said.iter().filter(|s| s.starts_with(v)).count());
    assert_eq!(verdicts, if good { [1, 0, 0] } else if w.writes.is_empty() { [0, 1, 0] } else { [0, 0, 1] }, "{:?}", w.said);
    (good, w)
}

/// Why it ended, and the verdict. Where that was among the writes or behind them, the verdict's numbers stand in between, said before the close.
fn not(w: Made) -> (String, String, Made) {
    let (good, w) = run(w);
    assert!(!good);
    let at = w.said.iter().position(|s| s == NOTHING || s.starts_with(EARLY)).unwrap();
    let early = w.said[at - 1].strip_prefix(SO_FAR);
    assert!(early.is_none_or(|far| w.said[at] == format!("{EARLY}{far} The Mac says what is there.")), "{:?}", w.said);
    // An end of the Warden's own behind a good course has its numbers in the line that all were answered.
    assert!(early.is_some() || w.said[at] == NOTHING || w.with != 0, "{:?}", w.said);
    (w.said[at - 1 - early.is_some() as usize].clone(), w.said[at].clone(), w)
}

/// How many calls there are for the first `k` writes.
fn calls(k: usize) -> usize {
    calls_of(PLAN, k)
}

fn calls_of(plan: Plan, k: usize) -> usize {
    List::new(plan).all()[..k].iter().map(|p| p.len.div_ceil(CHUNK as u64) as usize).sum()
}

#[test]
fn a_right_card_is_written_and_read_back() {
    let (good, w) = run(made());
    assert!(good, "{:?}", w.said);
    let list = List::new(PLAN);
    // Each write is one of the list, whole and in its order, and before each one but the first its place is read.
    let (mut at, mut lines) = (0, vec![]);
    for (k, p) in list.all().iter().enumerate() {
        let mut far = 0;
        while far < p.len {
            assert_eq!(w.writes[at], (p.at + far, (p.len - far).min(CHUNK as u64) as usize));
            lines.push(format!("write {} of {} from its byte {far}: {} bytes at byte {}.", k + 1, list.n, w.writes[at].1, p.at + far));
            far += w.writes[at].1 as u64;
            at += 1;
        }
    }
    assert_eq!(at, w.writes.len());
    // And each call has its line, and what was answered in the end has one.
    lines.push(format!("all {} writes were answered. Now the flush, and everything is read again.", list.n));
    lines.push(format!("all {} writes were answered and are read back right, with what lies beside them.", list.n));
    let first = w.said.iter().position(|s| s.starts_with("write ")).unwrap();
    assert_eq!(w.said[first..first + lines.len()], lines);
    let mut log = vec!["start", "attach", "write 2", "open 2", "open 3", "read", "health", "ask", "open 3 to write", "write"];
    log.extend(list.all()[1..].iter().flat_map(|_| ["read", "write"]));
    log.extend(["flush", "read", "close"]);
    assert_eq!(w.log, log);
    // What the card has is what the whole list leaves, and the sectors beside it are as they were.
    let fresh = made();
    for (s, b) in &w.pool {
        let of = list.all().iter().any(|p| p.at / S <= *s && *s < (p.at + p.len).div_ceil(S));
        assert_eq!(*b, list.sector(*s, list.n));
        assert_eq!(*b != fresh.pool[s], of, "sector {s}");
    }
    assert_eq!(w.pool.len(), fresh.pool.len());
    assert_eq!(w.said.iter().filter(|s| *s == "5 writes that are not the next one of the list were asked for and refused.").count(), 1);
    assert!(w.said.contains(&"neither the card's server nor the slot's owner runs. Both did while the card was served.".into()));
    assert!(!w.said.iter().any(|s| s.contains("NOT CLEAN") || s.contains("had to be repeated")));
}

#[test]
fn the_list_is_within_the_partition_and_in_its_order() {
    for n in [LEAST, LEAST + 1, 3 << 20, 123_488_256, u32::MAX as u64] {
        let list = List::new(Plan { card: Card { salt: 1, sectors: [LEAST, n] }, new: 2 });
        let all = list.all();
        let bits = (0..64).take_while(|&b| 1 << b < n).count();
        assert_eq!(all.len(), 9 + bits + 64 + 4);
        assert_eq!((all[0], all[1]), (Place { at: 0, len: 4096 }, Place { at: n * S - 4096, len: 4096 }));
        assert_eq!(all[8].at + all[8].len, n * S, "the card's last byte");
        for b in 0..bits {
            assert_eq!(all[9 + b], Place { at: S << b, len: S });
        }
        let last = &all[all.len() - 4..];
        assert_eq!((last[0], last[1], last[2]), (all[0], Place { at: (n - 1) * S, len: S }, all[9 + bits]));
        assert_ne!(all[2].at % 4096, 0);
        for p in all {
            let a = list.around(*p);
            assert!(p.len > 0 && p.at + p.len <= n * S);
            assert!(a.at % S == 0 && a.len % S == 0 && a.at <= p.at && a.at + a.len >= p.at + p.len && a.at + a.len <= n * S);
            assert_eq!(p.at / S - a.at / S, (p.at / S).min(8));
            assert_eq!((a.at + a.len) / S - (p.at + p.len).div_ceil(S), (n - (p.at + p.len).div_ceil(S)).min(8));
        }
    }
}

/// No two writes have the same bytes for a sector, and none has the old ones.
#[test]
fn a_sector_says_which_write_it_had_last() {
    let list = List::new(PLAN);
    let mut seen = std::collections::HashSet::new();
    for s in [0, 1, 7, 8, 2051, 4099, (3 << 20) - 1] {
        assert!(seen.insert(list.sector(s, 0)));
        for k in 0..list.n {
            assert!(seen.insert(list.payload(s, k)), "{s} {k}");
        }
    }
    // Written in part: the rest stays, and a later part lies over an earlier one.
    let (old, then) = (list.sector(0, 0), list.sector(0, 5));
    assert_eq!(list.sector(0, 1), list.payload(0, 0));
    assert_eq!(then[..100], list.payload(0, 0)[..100]);
    assert_eq!((&then[100..511], then[511]), (&list.payload(0, 3)[100..511], list.payload(0, 4)[511]));
    assert_ne!(old, then);
    let last = (3 << 20) - 1;
    let end = list.sector(last, 9);
    assert_eq!((&end[..412], &end[412..]), (&list.payload(last, 1)[..412], &list.payload(last, 8)[412..]));
    assert!(list.tells());
}

/// Writes 4 and 5 of this one have the same byte for the end of sector 0 (Astra found it).
#[test]
fn a_plan_whose_writes_cannot_be_told_apart_is_none() {
    let plan = Plan { card: Card { salt: 1, sectors: [LEAST, LEAST] }, new: 0xf0 };
    let list = List::new(plan);
    assert_eq!((list.sector(0, 4), list.sector(0, 4)[511]), (list.sector(0, 5), 118));
    assert!(!list.tells());
    let mut w = Made { sizes: plan.card.sectors.map(|n| n * S), ..made() };
    assert!(!once(Some(plan), &mut vec![0; 2 * CHUNK], &mut w));
    assert_eq!((w.log, w.said[1].as_str(), w.said[2].as_str()), (vec![], "two writes of this image's plan leave the same bytes. It is no plan.", NOTHING));
}

/// The one function that writes takes the next piece of the list and nothing else.
#[test]
fn nothing_but_the_next_piece_is_written() {
    let list = List::new(PLAN);
    let mut out = vec![0; CHUNK];
    let mut way = Way::default();
    let mut noted = vec![];
    while let Some(next) = way.next(&list) {
        let k = way.write;
        let len = next.len as usize;
        list.fill(k, next.at, &mut out[..len]);
        let before = way;
        let no = |way: &mut Way, k, at, b: &mut [u8]| {
            assert_eq!(way.put(&list, k, at, b, |_, _| panic!("it was written")), Err(No::Refused));
            assert_eq!(*way, before);
        };
        no(&mut way, k + 1, next.at, &mut out[..len]);
        no(&mut way, k.wrapping_sub(1), next.at, &mut out[..len]);
        for at in [next.at + 1, next.at.wrapping_sub(1), next.at + S, next.at ^ 1 << 40, u64::MAX] {
            no(&mut way, k, at, &mut out[..len]);
        }
        no(&mut way, k, next.at, &mut out[..len - 1]);
        // Another write's bytes, under its own number and under this one.
        list.fill(k + 1, next.at, &mut out[..len]);
        no(&mut way, k + 1, next.at, &mut out[..len]);
        no(&mut way, k, next.at, &mut out[..len]);
        list.fill(k, next.at, &mut out[..len]);
        no(&mut way, k, next.at, &mut []);
        for i in [0, len / 2, len - 1] {
            out[i] ^= 0x10;
            no(&mut way, k, next.at, &mut out[..len]);
            out[i] ^= 0x10;
        }
        // One that fails is still the next one, but nobody asks for it again.
        for answer in [-5, 0, len as i64 + 1, i64::MIN, i64::MAX] {
            assert_eq!(way.put(&list, k, next.at, &mut out[..len], |_, _| answer), Err(No::Failed(answer)));
            assert_eq!(way, before);
        }
        // What was taken of it counts.
        let mut short = way;
        assert_eq!(short.put(&list, k, next.at, &mut out[..len], |_, b| b.len() as i64 - 1), Err(No::Failed(len as i64 - 1)));
        assert_eq!(short, Way { write: k, done: way.done + len as u64 - 1 });
        assert_eq!(way.put(&list, k, next.at, &mut out[..len], |at, b| { noted.push((at, b.len())); b.len() as i64 }), Ok(()));
    }
    assert_eq!(noted.len(), calls(list.n));
    assert_eq!(way.put(&list, list.n, 0, &mut out[..1], |_, _| panic!("behind the last one")), Err(No::Refused));
    assert_eq!(refuses(&list, &mut out), Some(5));
}

/// Whatever is wrong before the leave, no write goes out.
#[test]
fn nothing_is_written_when_something_is_wrong_before() {
    let health = |h: &'static [u8]| Made { health: Some(h), ..made() };
    let leave = |l: &[Option<&'static [u8]>]| Made { leave: l.to_vec(), ..made() };
    for (w, why) in [
        (Made { says: [None].into(), ..made() }, "the Warden has no card for us."),
        (Made { says: [Some(&b"STAYING\nW"[..])].into(), ..made() }, "the Warden says something else than that there is a card."),
        (Made { says: [Some(&b"STAYING\n"[..]), None].into(), ..made() }, "the Warden gives no leave to write."),
        (Made { says: [Some(&b"STAYING\n"[..]), Some(b"WRITE\n"), None].into(), after: 0, ..made() }, "the Warden says something else than a leave to write."),
        (Made { says: [Some(&b"STAYING\n"[..]), Some(b"WRITE\n")].into(), leave: vec![None], after: 0, ..made() }, "the Warden says something else than a leave to write."),
        (Made { to_write: 0, ..made() }, "partition 2 opened for writing has to answer 30, and answers 0."),
        (Made { sizes: [made().sizes[0], made().sizes[1] - S], ..made() }, "partition 3 has Some(1610612224) bytes, and should have 1610612736."),
        (Made { sizes: [made().sizes[0] + S, made().sizes[1]], ..made() }, "partition 2 has Some(4197376) bytes, and should have 4196864."),
        (Made { dies: 0, ..made() }, "the Warden has ended before the card was read."),
        (Made { dies: 7, ..made() }, "the Warden has ended."),
        (Made { ends: 7, ..made() }, "the card's server has ended."),
        (Made { health: None, ..made() }, "that is no card to write to."),
        (health(b""), "that is no card to write to."),
        (health(b"repeated=1 failed=0 held-back=0 khz=50000 lines=4\n"), "that is no card to write to."),
        (health(b"repeated=0 failed=1 held-back=0 khz=50000 lines=4\n"), "that is no card to write to."),
        (health(b"repeated=0 failed=0 held-back=1 khz=25000 lines=4\n"), "that is no card to write to."),
        (health(b"repeated=0 failed=0 held-back=0 khz=35000 lines=4\n"), "that is no card to write to."),
        (health(b"repeated=0 failed=0 held-back=0 khz=25000 lines=1\n"), "that is no card to write to."),
        (health(b"repeated=0 failed=0 held-back=0 khz=50000 lines=4"), "that is no card to write to."),
        (health(b"repeated=0 failed=0 held-back=0 khz=50000 lines=4\n\n"), "that is no card to write to."),
        (leave(&[None]), "the Warden gives no leave to write."),
        (leave(&[Some(b"WRITE"), None]), "the Warden gives no leave to write."),
        (leave(&[Some(b"WRITE\n")]), "it takes too long."),
        (leave(&[]), "it takes too long."),
        (leave(&[Some(b"SAME\n"), None]), "the Warden says something else than a leave to write."),
        (leave(&[Some(b"WRITE\nW"), None]), "the Warden says something else than a leave to write."),
        (leave(&[Some(b"WRITE\n"), Some(b"W"), None]), "the Warden says something else than a leave to write."),
        (Made { after: 18 * SECOND + SECOND / 5, ..made() }, "it takes too long."),
        (Made { again: Some(made().sizes[1] - S), ..made() }, "partition 3 has Some(1610612224) bytes, and should have 1610612736."),
    ] {
        // What it said before the question is none, and then nobody asks.
        let early = w.says.len() > 1;
        let (said, _, w) = not(w);
        assert!(!early || w.asked.is_none(), "{:?}", w.said);
        assert_eq!((said.as_str(), w.writes.len(), w.log.contains(&"flush")), (why, 0, false), "{:?}", w.said);
    }
    let (good, w) = run(Made { after: 17 * SECOND + SECOND / 2, health: Some(b"repeated=0 failed=0 held-back=0 khz=25000 lines=4\n"), leave: vec![Some(b"WR"), Some(b""), Some(b"ITE\n"), Some(b""), None], ..made() });
    assert!(good, "{:?}", w.said);
}

/// The card is read for half a minute, however fast it is, and at least once however slow.
#[test]
fn the_slot_has_stood_for_a_while() {
    for (takes, times) in [(SECOND / 10, 3..=3), (SECOND / 100, 24..=29), (SECOND, 1..=1)] {
        let (good, w) = run(Made { takes, ..made() });
        assert!(good, "{:?}", w.said);
        let said = w.said.iter().find(|s| s.starts_with("the old bytes are all there")).unwrap();
        let n: usize = said.split(' ').nth(11).unwrap().parse().unwrap();
        assert!(times.contains(&n), "{said}");
        assert!(w.asked.unwrap() >= 37 * SECOND);
    }
    // What came before the Warden's word does not count, also where the word is there at the first look.
    let (good, w) = run(Made { starts: 40 * SECOND, ..made() });
    assert!(good && w.asked.unwrap() >= 77 * SECOND, "{:?}", w.said);
}

/// One wrong bit of the old bytes, in each place and beside it, and nothing is written.
#[test]
fn another_card_is_not_written() {
    let list = List::new(PLAN);
    for (i, p) in list.all().iter().enumerate() {
        let a = list.around(*p);
        for s in [a.at / S, p.at / S, (a.at + a.len) / S - 1] {
            let mut w = made();
            w.pool.get_mut(&s).unwrap()[i * 4] ^= 1;
            let (said, _, w) = not(w);
            assert_eq!((said, w.writes.len()), (format!("partition 3, byte {}: it is not what has to be there behind 0 write(s).", s * S + i as u64 * 4), 0));
        }
    }
    // Also when a read brings less than was asked for: the rest is asked for anew.
    let slow = || Made { most: 1000, takes: SECOND / 1000, ..made() };
    let (good, w) = run(slow());
    assert!(good, "{:?}", w.said);
    let mut w = slow();
    w.pool.get_mut(&(2051 + 2047)).unwrap()[SECTOR - 1] ^= 1;
    let (said, _, w) = not(w);
    assert_eq!((said, w.writes.len()), (format!("partition 3, byte {}: it is not what has to be there behind 0 write(s).", 4099 * S - 1), 0));
    let (said, _, _) = not(Made { pool: HashMap::new(), ..made() });
    assert_eq!(said, "partition 3, byte 0: it is not what has to be there behind 0 write(s).");
}

#[test]
fn what_goes_wrong_among_the_writes_is_the_end_of_them() {
    let list = List::new(PLAN);
    let n = list.n;
    let answered = |k: usize, done: usize, out: usize| format!("{EARLY}{k} write(s) were answered, then {done} bytes of the next one, and {out} more were asked for. The Mac says what is there.");
    // The first, one in the middle of the long one, one of a part of a sector, the last: an error, or fewer bytes.
    for (k, call, done, out) in [(0, 1, 0, 4096), (2, 5, 2 * CHUNK, CHUNK), (3, calls(3) + 1, 0, 1000), (n - 1, calls(n), CHUNK, 200_000 - CHUNK)] {
        // The third number is what was answered of the call.
        for (answer, does, took) in [(-5, 0, 0), (-5, ALL, 0), (0, 0, 0), (1, 1, 1), (512, ALL, 512), (out as i64 - 1, ALL, out - 1), (out as i64 + 1, ALL, 0), (1 << 20 | 1, ALL, 0)] {
            let (said, verdict, w) = not(Made { fails: Some((call, answer, does)), ..made() });
            assert!(said.starts_with(&format!("write {}, byte ", k + 1)) && said.ends_with(&format!("answer {answer}.")), "{said}");
            assert_eq!((verdict, w.writes.len()), (answered(k, done + took, out - took), call));
            assert!(!w.log.contains(&"flush"));
        }
    }
    // A read that fails, has nothing, or more than was asked for: before the writes, among them, and behind them.
    let whole = { let (_, w) = run(made()); w };
    for (call, k) in [(3, 0), (whole.requests - 200, 1), (whole.requests - 1, n)] {
        for answer in [-5, -1, 0, 1] {
            let (said, verdict, _) = not(Made { misreads: Some((call, answer)), ..made() });
            let (asked, got) = said.split_once(" bytes asked for, answer ").unwrap_or_else(|| panic!("{said}"));
            let asked: i64 = asked.rsplit(' ').next().unwrap().parse().unwrap();
            assert_eq!(got, format!("{}.", if answer > 0 { asked + answer } else { answer }));
            assert!(if k == 0 { verdict == NOTHING } else if k == n { verdict == answered(n, 0, 0) } else { verdict.starts_with(EARLY) }, "{verdict}");
        }
    }
    // One that is answered and does nothing is seen at the next write to that place, or in the end.
    let (said, verdict, _) = not(Made { lost: |k| k == 1, ..made() });
    assert_eq!((said, verdict), ("partition 3, byte 100: it is not what has to be there behind 3 write(s).".into(), answered(3, 0, 0)));
    let (said, verdict, _) = not(Made { lost: |k| k == calls(9) + 5, ..made() });
    assert_eq!((said, verdict), (format!("partition 3, byte {}: it is not what has to be there behind {n} write(s).", 16 * S), answered(n, 0, 0)));
    let (said, _, _) = not(Made { lost: |_| true, ..made() });
    assert_eq!(said, "partition 3, byte 100: it is not what has to be there behind 3 write(s).");
    // The rest of a sector is not kept.
    let (said, _, _) = not(Made { zeroes: true, ..made() });
    assert!(said.starts_with("partition 3, byte ") && !said.contains(" 0 write(s)"), "{said}");
    // A bit of the address is lost.
    for lost in [|s: u64| s & !(1 << 3), |s| s & !(1 << 11), |s| s & !(1 << 21), |s| s ^ 1] {
        let (said, _, w) = not(Made { maps: lost, ..made() });
        assert!(said.contains("it is not what has to be there behind") && !w.writes.is_empty(), "{said}");
    }
    for settles in [-5, 1] {
        let (said, verdict, _) = not(Made { settles, ..made() });
        assert_eq!((said, verdict), (format!("the flush behind the writes answers {settles}."), answered(n, 0, 0)));
    }
    // The Warden or the card's server ends: nothing goes out behind that.
    let before = whole.requests;
    for (dies, ends, why) in [(before - 200, usize::MAX, "the Warden has ended."), (usize::MAX, before - 200, "the card's server has ended.")] {
        let (said, verdict, w) = not(Made { dies, ends, ..made() });
        assert!(said == why && verdict.starts_with(EARLY) && w.requests == before - 200, "{said} {verdict}");
    }
    // Behind an answer within the long one: what was answered of it is said, and that no more was asked for.
    let first = whole.asked_at[4];
    for (dies, ends) in [(first, usize::MAX), (usize::MAX, first)] {
        let (_, verdict, w) = not(Made { dies, ends, ..made() });
        assert_eq!((verdict, w.writes.len()), (answered(2, 3 * CHUNK, 0), 5));
    }
    // It ends while the film is waited for: the look at the next place does not go out, nor the next part of a write, nor the flush.
    for (call, k, done) in [(calls(3), 3, 0), (5, 2, 3 * CHUNK), (calls(n), n, 0)] {
        let (said, verdict, w) = not(Made { dies: whole.asked_at[call - 1], lives: SECOND / 7, ..made() });
        assert_eq!((said.as_str(), verdict, w.requests, w.writes.len()), ("the Warden has ended.", answered(k, done, 0), whole.asked_at[call - 1], call));
        assert!(!w.log.contains(&"flush"), "{:?}", w.log);
    }
    // All was right, and the Warden's end says that the slot was not.
    let (said, verdict, _) = not(Made { with: 1, ..made() });
    assert_eq!((said.as_str(), verdict), ("the Warden has ended with 1.", answered(n, 0, 0)));
}

#[test]
fn the_line_of_the_card() {
    let good = b"new=fedcba9876543210 salt=0123456789abcdef 2=8197 3=3145728\n";
    assert_eq!(Plan::read(good), Some(PLAN));
    let text = core::str::from_utf8(good).unwrap();
    for bad in [
        text.trim_end().into(),
        text[21..].into(),
        text.replace("new=", "New="),
        text.replace("fed", "Fed"),
        text.replace("fed", "+ed"),
        text.replace("fedcba9876543210", "0123456789abcdef"),
        text.replace("0 salt", "0  salt"),
        text.replace("0 salt", "0salt"),
        text.replace("3=3145728", "3=8191"),
        text.replace("3=3145728", "3=03145728"),
        text.replace("2=8197", "2=08197"),
        text.replace("3=3145728", "3=4294967296"),
        text.replace("2=8197", "2=4294967296"),
        // One table has them both.
        text.replace("3=3145728", "3=4294959099"),
        format!("{text} "),
        String::new(),
        "new=".into(),
        "new=\u{e9}\u{e9}\u{e9}\u{e9}\u{e9}\u{e9}\u{e9}\u{e9}".into(),
    ] {
        assert_eq!(Plan::read(bad.as_bytes()), None, "{bad}");
    }
    let most = text.replace("3=3145728", "3=4294959098");
    assert_eq!(List::new(Plan::read(most.as_bytes()).unwrap()).n, 9 + 32 + 64 + 4);
    let mut w = made();
    assert!(!once(None, &mut vec![0; 2 * CHUNK], &mut w));
    assert_eq!(w.log, [""; 0]);
    let mut w = made();
    assert!(!once(Some(PLAN), &mut vec![0; CHUNK], &mut w) && w.writes.is_empty(), "no room is no start");
}

/// The cards of tools/board-write-card.py, whose list was made without this one. The tool looks at what is left (tools/test-board-write.py).
#[test]
fn the_cards_of_the_maker_are_written() {
    let Ok(dir) = std::env::var("CARDS") else { panic!("tools/test-board-write.py makes the cards") };
    let stops = std::fs::read_to_string(format!("{dir}/stops")).unwrap();
    for stop in stops.split_whitespace() {
        let plan = Plan::read(&std::fs::read(format!("{dir}/line")).unwrap()).unwrap();
        let file = std::fs::OpenOptions::new().read(true).write(true).open(format!("{dir}/{stop}")).unwrap();
        let begin = file.metadata().unwrap().len() - plan.card.sectors[POOL] * S;
        let sizes = plan.card.sectors.map(|n| n * S);
        let name = stop.trim_end_matches(['+', '~', '=', '-']);
        let (answer, does) = match &stop[name.len()..] {
            "+" => (-5, ALL),
            "~" => (-5, 50_000),
            "=" => (49_152, 70_000),
            "-" => (49_152, 30_000),
            _ => (-5, 0),
        };
        let fails = name.parse().ok().map(|n| (n, answer, does));
        let mut w = Made { plan, file: Some((file, begin)), sizes, fails, ..made() };
        assert_eq!(once(Some(plan), &mut vec![0; 2 * CHUNK], &mut w), fails.is_none(), "{stop}: {:?}", w.said);
        std::fs::write(format!("{dir}/{stop}.said"), w.said.join("\n")).unwrap();
    }
}
