use super::course::{arguments, entries, once, Board, Job, Living, Plan};
use super::list::{calls, Start, Tree, CHUNK, WHO};
use crate::write::Leave;
use crate::{Card, Heard, Others, Seen, World, LEAST, SECOND, SECTOR};
use core::fmt::Arguments;
use std::{collections::BTreeMap, collections::VecDeque, format, string::String, string::ToString, sync::Arc, vec, vec::Vec};

const SALT: u64 = 0x0123_4567_89ab_cdef;
const PLAN: Plan = Plan { start: Start::First, card: Card { salt: SALT, sectors: [LEAST + 5, 3 << 20] } };
const SECOND_PLAN: Plan = Plan { start: Start::Second, ..PLAN };
const CLOSED: &str = "THE POOL IS CLOSED AND READS BACK. Nobody writes to the card any more. It is safe to switch off. Whether it stays without power is for the Mac to say.";
const NOTHING: &str = "NOTHING WAS WRITTEN. No file of the card was opened for writing.";
const EARLY: &str = "THE TEST ENDED EARLY, AND SOMETHING MAY BE WRITTEN: step ";
const UNKNOWN: &str = "IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO. Step ";
const CONTROL: &str = "stratumd: /ctl/ on /srv/stratum-ctl\n";
const NOLOCK: &str = "stratumd: the server of card/3 gives no lock; that server alone keeps a second daemon out\n";
const READY: &str = "stratumd: bound and ready (serving /srv/stratum-fs)\n";
const HALT: &str = "stratumd: /ctl/halt from uid 4294967294, all is committed: stopping\n";
const SAVED: &str = "the pool's server answers that everything is saved.";
const CLEAN: &str = "stratumd: clean shutdown\n";

#[derive(Clone, PartialEq, Debug)]
struct Kept {
    mode: u32,
    uid: u32,
    gid: u32,
    links: u32,
    id: u64,
    body: Option<Arc<Vec<u8>>>,
}
type Names = BTreeMap<String, Kept>;

/// What may go wrong with one request.
#[derive(Clone, Copy, Debug, PartialEq)]
enum What {
    Nothing,
    /// It is not done, and this is the answer.
    Refused(i64),
    /// It is done, and the answer is an error all the same.
    Lied(i64),
    /// No answer, ever. Of the pool's server only for as long as that one lives.
    Never,
    /// It takes three hours, or so many seconds.
    Slow,
    Takes(u64),
    /// It is done at once, and this program itself does not run for three hours.
    Stalls,
    /// The answer 0 and no bytes, where there are bytes to give or to take.
    Empty,
    /// The pool's server ends, or says this.
    PoolEnds(i32),
    PoolSays(&'static str),
    /// The card's server is gone, or has given a request up.
    CardEnds,
    CardFails,
    WardenEnds,
    ClockBack,
    ClockStands,
}
const ALL: [What; 17] = [
    What::Empty,
    What::Refused(-5),
    What::Refused(17),
    What::Refused(1 << 40),
    What::Lied(-5),
    What::Never,
    What::Slow,
    What::Stalls,
    What::PoolEnds(0),
    What::PoolEnds(2),
    What::PoolSays("stratumd: a write has failed\n"),
    What::PoolSays(CLEAN),
    What::CardEnds,
    What::CardFails,
    What::WardenEnds,
    What::ClockBack,
    What::ClockStands,
];

struct Served {
    pid: u32,
    write: bool,
    attached: bool,
    /// It takes nobody before that.
    ready: u64,
    /// Of the pipe: what was not read yet, and from when on. It is over when the server has ended.
    says: VecDeque<(u64, u8)>,
    /// When it ends, and with what.
    ends: Option<(u64, i32)>,
    seen: bool,
}

/// A machine with a card, a Warden, both servers, and at most one thing that is not right.
struct Made {
    plan: Plan,
    now: u64,
    clock: fn(u64, u64) -> u64,
    clock_since: u64,
    takes: u64,
    /// What the request that is under way takes beside that.
    slow: u64,
    /// The fault has changed something.
    bites: bool,
    fault: (usize, What),
    jobs: Vec<Job>,
    /// When each was asked for.
    at: Vec<u64>,
    hand: Option<(u64, i64, Vec<u8>, bool)>,
    live: Names,
    disk: Names,
    ids: u64,
    open: Option<(String, bool)>,
    /// How many names of the open folder were given.
    place: usize,
    session: bool,
    part: Option<(usize, bool)>,
    /// Until then a partition is still taken, behind its last close.
    late: u64,
    taken: u64,
    server: Option<Served>,
    pids: u32,
    card_ends: Option<u64>,
    card_killed: bool,
    failed: u32,
    health: [&'static str; 3],
    asked_health: usize,
    warden: Option<(u64, i32)>,
    warden_seen: bool,
    granted: bool,
    leave: Vec<&'static [u8]>,
    hears: VecDeque<u8>,
    /// The Warden says nothing more.
    silent: bool,
    unkillable: bool,
    odd: fn(&mut Names),
    left: Living,
    /// What the program could have known: it has asked for a partition to be written to, the calls with a number, and the syncs among them that were good.
    opened_to_write: bool,
    numbers: (u32, u32),
    halted: bool,
    /// The pool's server that writes, or the one that only reads, does not end by itself.
    stubborn: Option<bool>,
    lingers: bool,
    /// So many bytes come of one read at the most.
    piece: usize,
    /// So much later comes what the pool's server says, and the end of it behind the server's own.
    pipe: [u64; 2],
    /// From this request on the pool's server says this without an end.
    floods: Option<(usize, &'static str)>,
    /// What the server that writes, or each one that only reads, says last.
    word: (bool, &'static str),
    /// What the server that writes, or each one that only reads, ends with, and which of them never says that it is ready.
    status: (bool, i32),
    mute: Option<bool>,
    /// One that is to read only opens its disk for writing too.
    opens: bool,
    /// The kernel does not say what became of the pool's server, or the end of the card's server is not heard.
    lost_from: usize,
    unheard: bool,
    /// Neither the Warden nor the other thread is there, or not the server that writes, or that only reads.
    nothing_starts: bool,
    not_served: Option<bool>,
    /// From this request on nobody can hear what the pool's server says. Nobody knows how the Warden ended, or who still runs.
    deaf_from: usize,
    warden_lost: bool,
    nobody_knows: bool,
    /// What the Warden ends with behind a good course.
    warden_with: i32,
    /// This file has a byte behind its end.
    longer: &'static str,
    said: Vec<(u64, String)>,
}

fn kept(tree: &Tree) -> Names {
    (1..).zip(&tree.names).map(|(id, (path, n))| {
        let body = n.body.as_ref().map(|b| {
            let mut all = vec![0; b.length() as usize];
            b.fill(SALT, 0, &mut all);
            Arc::new(all)
        });
        (path.clone(), Kept { mode: n.mode, uid: WHO, gid: WHO, links: 1, id, body })
    }).collect()
}

fn made(plan: Plan) -> Made {
    let live = kept(&Tree::around(SALT, plan.start).0);
    Made {
        plan,
        now: 7 * SECOND,
        clock: |now, _| now,
        clock_since: u64::MAX,
        takes: SECOND / 50,
        slow: 0,
        bites: false,
        fault: (usize::MAX, What::Nothing),
        jobs: vec![],
        at: vec![],
        hand: None,
        disk: live.clone(),
        live,
        ids: 1000,
        open: None,
        place: 0,
        session: false,
        part: None,
        late: 0,
        taken: 0,
        server: None,
        pids: 40,
        card_ends: None,
        card_killed: false,
        failed: 0,
        health: ["repeated=0 failed=0 held-back=0 khz=50000 lines=4\n"; 3],
        asked_health: 0,
        warden: None,
        warden_seen: false,
        granted: false,
        leave: vec![b"WRITE\n"],
        hears: b"STAYING\n".iter().copied().collect(),
        silent: false,
        unkillable: false,
        odd: |_| {},
        left: Living::default(),
        opened_to_write: false,
        numbers: (0, 0),
        halted: false,
        stubborn: None,
        lingers: false,
        piece: usize::MAX,
        pipe: [0; 2],
        floods: None,
        word: (true, CLEAN),
        status: (true, 0),
        mute: None,
        opens: false,
        lost_from: usize::MAX,
        unheard: false,
        nothing_starts: false,
        not_served: None,
        deaf_from: usize::MAX,
        warden_lost: false,
        nobody_knows: false,
        warden_with: 0,
        longer: "",
        said: vec![],
    }
}

impl Made {
    fn pool_lives(&self) -> bool {
        self.server.as_ref().is_some_and(|s| s.ends.is_none_or(|(at, _)| at > self.now))
    }
    fn card_lives(&self) -> bool {
        self.card_ends.is_none_or(|at| at > self.now)
    }
    fn warden_ended(&self) -> Option<i32> {
        self.warden.filter(|(at, _)| *at <= self.now).map(|w| w.1)
    }
    fn end_pool(&mut self, with: i32, behind: u64) {
        let (now, taken) = (self.now, self.taken);
        if let Some(s) = self.server.as_mut().filter(|s| s.ends.is_none()) {
            s.ends = Some((now + behind, with));
            self.late = now + behind + taken;
            if with != 0 && s.write {
                self.live = self.disk.clone();
            }
        }
        self.card_may_end();
    }
    /// The card's server lives as long as anybody has its session, and then ends by itself. The Warden asks the owner once more, and ends.
    fn card_may_end(&mut self) {
        let free = self.server.as_ref().and_then(|s| s.ends).map_or(self.server.is_none().then_some(0), |e| Some(e.0));
        if let (false, None, Some(at)) = (self.session || self.part.is_some(), self.card_ends, free) {
            let at = at.max(self.now) + SECOND / 2;
            self.card_ends = Some(at);
            self.warden_follows(at, if self.granted { self.warden_with } else { 1 });
        }
    }
    fn warden_follows(&mut self, at: u64, with: i32) {
        if self.warden.is_none() && !self.lingers {
            self.warden = Some((at + SECOND, with));
        }
    }
    fn kill_card(&mut self) {
        if self.card_lives() {
            (self.card_ends, self.card_killed) = (Some(self.now), true);
            self.warden_follows(self.now, 1);
        }
    }
    fn says_pool(&mut self, what: &str) {
        let now = self.now;
        if let Some(s) = self.server.as_mut() {
            s.says.extend(what.bytes().map(|b| (now, b)));
        }
    }

    fn folder(&self, path: &str) -> bool {
        self.live.get(path).is_some_and(|k| k.body.is_none())
    }
    fn body(&mut self) -> &mut Vec<u8> {
        let (path, write) = self.open.clone().expect("a file is open");
        assert!(write, "{path} is not open for writing");
        Arc::make_mut(self.live.get_mut(&path).unwrap().body.as_mut().unwrap())
    }

    /// What is asked for is done. A call that the kernel would not take ends the test.
    fn does(&mut self, job: &Job, room: &mut [u8]) -> i64 {
        use Job::*;
        let writes = self.server.as_ref().is_some_and(|s| s.write);
        let of_pool = matches!(job, Create { .. } | Open { .. } | Write(_) | Read(_) | Length(_) | Sync | Stat | List | Rename(..) | Remove { .. });
        if of_pool && !(self.pool_lives() && self.server.as_ref().unwrap().attached) {
            return -5;
        }
        if matches!(job, Create { .. } | Write(_) | Length(_) | Sync | Rename(..) | Remove { .. }) {
            assert!(writes, "{job:?} of a server that only reads");
        }
        if matches!(job, Part { .. } | Health) && !(self.session && self.card_lives()) {
            return -5;
        }
        match job {
            Card => {
                assert!(!self.session);
                self.session = self.card_lives();
                if self.session { 0 } else { -5 }
            }
            Part { which: 0, write: true } => -30,
            Part { which, write } => {
                assert!(self.part.is_none(), "one partition at a time");
                if *which == 1 && (self.pool_lives() || self.late > self.now) {
                    return -16;
                }
                self.part = Some((*which, *write));
                (self.plan.card.sectors[*which] * SECTOR as u64) as i64
            }
            PartClose => {
                self.part = None;
                0
            }
            Health => {
                let text = match self.failed {
                    0 => self.health[self.asked_health.min(2)].to_string(),
                    n => format!("repeated=3 failed={n} held-back=1 khz=25000 lines=4\n"),
                };
                self.asked_health += 1;
                room[..text.len()].copy_from_slice(text.as_bytes());
                text.len() as i64
            }
            CardClose => {
                self.session = false;
                self.card_may_end();
                0
            }
            Pool => {
                assert!(self.part.is_none(), "the partition is still open here");
                if !self.pool_lives() || self.server.as_ref().unwrap().ready > self.now {
                    return -5;
                }
                self.server.as_mut().unwrap().attached = true;
                0
            }
            Create { path, dir, mode } => {
                assert!(self.open.is_none());
                let of = super::list::parent(path);
                assert!(self.folder(of) && !self.live.contains_key(path), "{path}");
                self.ids += 1;
                let bound = if *dir { 0o777 } else { 0o666 };
                let mode = mode & (!bound | self.live[of].mode & bound);
                self.live.insert(path.clone(), Kept { mode, uid: WHO, gid: WHO, links: 1, id: self.ids, body: (!dir).then(Default::default) });
                self.open = Some((path.clone(), !dir));
                0
            }
            Open { path, write } => {
                assert!(self.open.is_none());
                if !self.live.contains_key(path) {
                    return -2;
                }
                self.open = Some((path.clone(), *write));
                0
            }
            Write(at) => {
                let (at, n) = (*at as usize, room.len());
                assert!(n > 0 && n <= CHUNK as usize);
                let b = self.body();
                b.resize(b.len().max(at + n), 0);
                b[at..at + n].copy_from_slice(room);
                n as i64
            }
            Read(at) => {
                let b = self.live[&self.open.as_ref().unwrap().0].body.clone().unwrap();
                let from = (*at as usize).min(b.len());
                let n = room.len().min(b.len() - from).min(self.piece);
                room[..n].copy_from_slice(&b[from..from + n]);
                if n == 0 && self.longer == self.open.as_ref().unwrap().0 { 1 } else { n as i64 }
            }
            Length(n) => {
                let n = *n as usize;
                self.body().resize(n, 0);
                0
            }
            Sync => {
                assert!(self.open.is_some());
                self.disk = self.live.clone();
                0
            }
            Stat => {
                let k = &self.live[&self.open.as_ref().unwrap().0];
                let (kind, size) = k.body.as_ref().map_or((0o040_000, 0), |b| (0o100_000, b.len() as u64));
                room[..8].copy_from_slice(&size.to_le_bytes());
                room[8..16].copy_from_slice(&k.id.to_le_bytes());
                for (at, v) in [(40, kind | k.mode), (44, k.links), (72, k.uid), (76, k.gid)] {
                    room[at..at + 4].copy_from_slice(&v.to_le_bytes());
                }
                0
            }
            List => self.lists(room),
            Close => {
                self.open = None;
                self.place = 0;
                0
            }
            Rename(p, q) => {
                let k = self.live.remove(p).expect("the old name");
                assert!(self.folder(super::list::parent(q)));
                self.live.insert(q.clone(), k);
                0
            }
            Remove { path, dir } => {
                assert_eq!(self.folder(path), *dir);
                assert!(!self.live.keys().any(|p| p.len() > 1 && super::list::parent(p) == path), "{path} is not empty");
                self.live.remove(path).expect("the name");
                0
            }
            PoolClose => {
                (self.open, self.place) = (None, 0);
                if let Some(s) = self.server.as_mut() {
                    s.attached = false;
                }
                0
            }
            Halt(pid) => {
                if !self.pool_lives() || self.server.as_ref().unwrap().pid != *pid {
                    return -5;
                }
                assert!(!self.server.as_ref().unwrap().attached, "a session is open while the server is to stop");
                self.disk = self.live.clone();
                self.says_pool(HALT);
                self.says_pool(if self.word.0 == writes { self.word.1 } else { CLEAN });
                if self.stubborn != Some(writes) {
                    self.end_pool(if self.status.0 == writes { self.status.1 } else { 0 }, self.slow + SECOND / 3);
                }
                0
            }
        }
    }

    /// A run of at most forty names, as the kernel gives it, with the two that every folder has.
    fn lists(&mut self, room: &mut [u8]) -> i64 {
        // SYS_READDIR refuses a larger room (SYS_RW_STACK).
        if room.len() > 4096 {
            return -1;
        }
        let folder = self.open.clone().unwrap().0;
        let mut names = vec![".", ".."];
        names.extend(self.live.keys().filter(|p| p.len() > 1 && super::list::parent(p) == folder).map(|p| p.rsplit('/').next().unwrap()));
        let mut at = 0;
        // A name that is there twice has a line feed behind it in this machine alone.
        for name in names.iter().skip(self.place).take(40).map(|n| n.trim_end_matches('\n')) {
            let end = at + 24 + name.len();
            if end > room.len() {
                break;
            }
            room[at + 22..at + 24].copy_from_slice(&(name.len() as u16).to_le_bytes());
            room[at + 24..end].copy_from_slice(name.as_bytes());
            (at, self.place) = (end, self.place + 1);
        }
        at as i64
    }

    fn last(&self) -> &str {
        &self.said.last().unwrap().1
    }
    fn has(&self, what: &str) -> bool {
        self.said.iter().any(|(_, s)| s.contains(what))
    }

    /// What the program has said last is true of this machine.
    fn check(&self, good: bool) {
        let all: Vec<&str> = self.said.iter().map(|s| s.1.as_str()).collect();
        let tail = format!("{:?}: {:?}", self.fault, &all[all.len().saturating_sub(6)..]);
        let gone = !self.pool_lives() && !self.card_lives() && !self.card_killed && self.failed == 0 && self.warden_ended() == Some(0);
        let numbers = format!("calls: synced={} asked={} short=none halt={}", self.numbers.0, self.numbers.1, if self.halted { "good" } else { "no" });
        assert_eq!(self.said.iter().filter(|s| [CLOSED, NOTHING].contains(&s.1.as_str()) || s.1.starts_with(EARLY) || s.1.starts_with(UNKNOWN)).count(), 1, "{tail}");
        assert_eq!(good, self.last() == CLOSED, "{tail}");
        assert_eq!(!self.opened_to_write, self.last() == NOTHING, "{tail}");
        if self.opened_to_write {
            assert!(all[all.len() - if good { 3 } else { 2 }] == numbers, "{numbers}; {tail}");
            let ends = steps(self.plan.start);
            let under_way = ends.iter().position(|e| e.0 >= self.numbers.1).map_or(0, |k| if self.numbers.1 == 0 { 0 } else { k + 1 });
            let saved = if self.halted { ends.len() } else { ends.iter().take_while(|e| e.1 != 0 && e.1 <= self.numbers.0).count() };
            assert!(good || self.last().contains(&format!("tep {saved} is saved, step {under_way} was asked for.")), "{saved} {under_way}; {tail}");
            assert!(self.hand.is_none() || self.last().starts_with(UNKNOWN), "{tail}");
            assert!(gone || self.last().starts_with(UNKNOWN), "{tail}");
        }
        // Who says that nobody has the card any more has closed all that it had itself.
        let closed = !self.session && self.part.is_none() && self.open.is_none() && !self.server.as_ref().is_some_and(|s| s.attached);
        assert!(closed || [NOTHING, UNKNOWN].iter().any(|l| self.last().starts_with(l)), "{tail}");
        if good {
            // Each file has a number of its own, and which one it is nobody has promised.
            let plain = |names: &Names| names.iter().map(|(p, k)| (p.clone(), Kept { id: 0, ..k.clone() })).collect::<Names>();
            assert!(self.halted && self.live == self.disk && plain(&self.disk) == plain(&kept(&Tree::around(SALT, self.plan.start).1)), "{tail}");
        }
    }
}

impl World for Made {
    fn now(&mut self) -> u64 {
        self.now += 1000;
        if self.now >= self.clock_since { (self.clock)(self.now, self.clock_since) } else { self.now }
    }
    fn pause(&mut self) {
        self.now += SECOND / 10;
    }
    fn say(&mut self, what: Arguments) {
        self.said.push((self.now, what.to_string()));
    }
    fn start(&mut self) -> bool {
        !self.nothing_starts
    }
    fn look(&mut self) -> Seen {
        match self.warden_ended() {
            _ if self.nothing_starts => Seen::Lost,
            None => Seen::Runs,
            Some(_) if self.warden_seen || self.warden_lost => Seen::Lost,
            Some(n) => {
                self.warden_seen = true;
                Seen::Ended(n)
            }
        }
    }
    fn hear(&mut self, into: &mut [u8]) -> Heard {
        let n = self.hears.len().min(into.len());
        match n {
            0 if self.silent || self.warden_ended().is_some() => Heard::End,
            0 => Heard::Nothing,
            _ => {
                self.hears.drain(..n).zip(into).for_each(|(b, i)| *i = b);
                Heard::Bytes(n)
            }
        }
    }
    fn others(&mut self) -> Option<Others> {
        unreachable!("`living` has all four")
    }
}

impl Leave for Made {
    fn ask(&mut self) -> bool {
        assert!(!self.pool_lives() && self.hand.is_none() && self.part.is_none(), "the leave is asked for while something else is under way");
        for word in core::mem::take(&mut self.leave) {
            self.hears.extend(word);
        }
        self.granted = self.hears == b"WRITE\n";
        self.silent = true;
        true
    }
    fn quiet(&mut self) -> bool {
        self.card_lives() || self.unheard
    }
}

impl Board for Made {
    fn begin(&mut self, job: Job, mut room: Vec<u8>) {
        assert!(self.hand.is_none(), "{job:?} while another one has no answer");
        let what = if self.jobs.len() == self.fault.0 { self.fault.1 } else { What::Nothing };
        self.jobs.push(job.clone());
        self.at.push(self.now);
        let of_pool = !matches!(job, Job::Card | Job::CardClose | Job::Health | Job::Part { .. } | Job::PartClose);
        let counts = matches!(job, Job::Create { .. } | Job::Write(_) | Job::Length(_) | Job::Sync | Job::Rename(..) | Job::Remove { .. });
        if counts {
            self.numbers.1 += 1;
        }
        self.opened_to_write |= matches!(job, Job::Part { which: 1, write: true });
        let (mut ready, now) = (self.now + self.takes, self.now);
        // What is done to a server that is not there is nothing.
        self.bites |= match what {
            What::Nothing | What::Empty => false,
            What::PoolEnds(_) | What::PoolSays(_) | What::CardFails => self.pool_lives(),
            _ => true,
        };
        match what {
            What::PoolEnds(n) if self.pool_lives() => self.end_pool(n, 0),
            What::PoolSays(line) => self.says_pool(line),
            What::CardEnds => self.kill_card(),
            // A close asks the card for nothing (usr/cardfs/src/lib.rs), and only the pool's server asks for more.
            What::CardFails if self.pool_lives() => self.failed = 1,
            What::WardenEnds => {
                self.warden = self.warden.or(Some((now, 1)));
                self.kill_card();
            }
            What::ClockBack => (self.clock, self.clock_since) = (|_, since| since - 1_000_000, now),
            What::ClockStands => (self.clock, self.clock_since) = (|_, since| since, now),
            _ => {}
        }
        self.slow = if let What::Takes(n) = what { n * SECOND } else { 0 };
        let n = match what {
            What::Refused(17) if matches!(job, Job::Write(_)) && room.len() > 17 => self.does(&job, &mut room[..17]),
            What::Refused(n) => n,
            What::Empty if matches!(job, Job::Read(_) | Job::Write(_) | Job::Stat | Job::List | Job::Health) => {
                self.bites = self.does(&job, &mut room) != 0 || job == Job::Stat;
                room.fill(0);
                0
            }
            What::Lied(n) => {
                self.does(&job, &mut room);
                n
            }
            _ => self.does(&job, &mut room),
        };
        match what {
            What::Never => ready = u64::MAX,
            What::Slow => ready += 3 * 3600 * SECOND,
            What::Takes(_) => ready += self.slow,
            _ => {}
        }
        self.opened_to_write |= matches!(job, Job::Part { which: 0, write: true }) && (n != -30 || ready > now + SECOND);
        self.hand = Some((ready, n, room, of_pool));
    }
    fn answer(&mut self) -> Option<(i64, Vec<u8>)> {
        let (ready, _, _, of_pool) = *self.hand.as_ref().map(|(a, b, _, d)| (a, b, (), d)).map(|(a, b, c, d)| Box::new((*a, *b, c, *d))).expect("nothing was asked for");
        if ready > self.now + SECOND / 10 && !(of_pool && !self.pool_lives()) {
            self.now += SECOND / 10;
            return None;
        }
        let (ready, mut n, room, _) = self.hand.take().unwrap();
        if ready > self.now + SECOND / 10 {
            n = -5;
        } else {
            self.now = self.now.max(ready);
        }
        if self.fault == (self.jobs.len() - 1, What::Stalls) {
            self.now += 3 * 3600 * SECOND;
        }
        match self.jobs.last().unwrap() {
            Job::Sync if n == 0 => self.numbers.0 = self.numbers.1,
            Job::Halt(_) if n == 0 && self.server.as_ref().is_some_and(|s| s.write) => self.halted = true,
            _ => {}
        }
        Some((n, room))
    }
    fn serve(&mut self, write: bool) -> bool {
        assert_eq!(self.part, Some((1, write)));
        assert!(!self.pool_lives());
        if self.not_served == Some(write) {
            self.server = None;
            return false;
        }
        self.pids += 1;
        let now = self.now;
        let ready = if self.mute == Some(write) { u64::MAX } else { now + SECOND / 7 };
        let serving = format!("stratumd: serving card/3 on /srv/stratum-fs (backlog=16, msize=8388608, ds=1, ro={})\n", (!write && !self.opens) as u8);
        let says = [(now, serving.as_str()), (now, CONTROL), (now, NOLOCK), (ready, READY)].into_iter().flat_map(|(at, l)| l.bytes().map(move |b| (at, b))).collect();
        self.server = Some(Served { pid: self.pids, write, attached: false, ready, says, ends: None, seen: false });
        self.open = None;
        if write {
            (self.odd)(&mut self.live);
        }
        true
    }
    fn server(&mut self) -> Seen {
        let now = self.now;
        match self.server.as_mut() {
            None => Seen::Lost,
            Some(s) => match s.ends.filter(|e| e.0 <= now) {
                Some(_) if self.jobs.len() > self.lost_from => Seen::Lost,
                Some((_, n)) => {
                    s.seen = true;
                    Seen::Ended(n)
                }
                None => Seen::Runs,
            },
        }
    }
    fn pid(&mut self) -> u32 {
        self.server.as_ref().map_or(0, |s| s.pid)
    }
    fn says(&mut self, into: &mut [u8]) -> Heard {
        let (now, lives) = (self.now, self.pool_lives());
        let flood = self.floods.filter(|f| lives && self.jobs.len() > f.0).map(|f| f.1);
        // Before there is a server there is no pipe either.
        let Some(s) = self.server.as_mut().filter(|_| self.jobs.len() <= self.deaf_from) else { return Heard::Broken };
        if let (true, Some(what)) = (s.says.is_empty(), flood) {
            s.says.extend(what.bytes().cycle().take(5000).map(|b| (now, b)));
        }
        let n = s.says.iter().take_while(|b| b.0.saturating_add(self.pipe[0]) <= now).count().min(into.len());
        match n {
            0 if s.says.is_empty() && s.ends.is_some_and(|e| e.0 + self.pipe[1] <= now) => Heard::End,
            0 => Heard::Nothing,
            _ => {
                s.says.drain(..n).zip(into).for_each(|(b, i)| *i = b.1);
                Heard::Bytes(n)
            }
        }
    }
    fn kill(&mut self) {
        if !self.unkillable {
            // One that was about to end by itself ends now.
            let now = self.now;
            if let Some(s) = self.server.as_mut().filter(|s| s.ends.is_some_and(|e| e.0 > now)) {
                s.ends = None;
            }
            self.end_pool(9, 0);
        }
    }
    fn living(&mut self) -> Option<Living> {
        if self.nobody_knows {
            return None;
        }
        let card = self.card_lives() && !self.jobs.is_empty();
        Some(Living { pool: self.pool_lives() || self.left.pool, card: card || self.left.card, owner: card || self.left.owner, warden: self.warden_ended().is_none() && !self.nothing_starts || self.left.warden })
    }
}

/// The number of the last call of each step, and of its last sync, which is 0 if it has none.
fn steps(start: Start) -> Vec<(u32, u32)> {
    static BOTH: std::sync::OnceLock<[Vec<(u32, u32)>; 2]> = std::sync::OnceLock::new();
    let of = |start: Start| {
        let (mut pool, mut n) = (Tree::around(SALT, start).0, 0);
        (1..=start.steps().len()).map(|k| {
            let mut sync = 0;
            for c in calls(start, k, &pool) {
                n += c.counts() as u32;
                sync = if c.syncs() { n } else { sync };
                pool.play(&c);
            }
            (n, sync)
        }).collect()
    };
    BOTH.get_or_init(|| [of(Start::First), of(Start::Second)])[(start == Start::Second) as usize].clone()
}

/// What the start says with one thing that is not right.
fn start(change: impl FnOnce(&mut Made)) -> (bool, Made) {
    let mut w = made(PLAN);
    change(&mut w);
    let good = once(Some(w.plan), &mut w);
    w.check(good);
    (good, w)
}

#[test]
fn both_starts_go_through() {
    for (plan, looks) in [(PLAN, 9..90), (SECOND_PLAN, 1..9)] {
        let (good, w) = start(|w| *w = made(plan));
        assert!(good, "{:#?}", &w.said[w.said.len().saturating_sub(12)..]);
        let all = plan.start.steps().len();
        assert!(w.has(&format!("step {all} of {all}, from call ")));
        let servers = w.jobs.iter().filter(|j| matches!(j, Job::Halt(_))).count();
        assert!(looks.contains(&(servers - 2)), "{servers}");
        // The card is not asked for anything more, and nobody but the card's server had partition 2.
        assert_eq!(w.jobs.last(), Some(&Job::CardClose));
        assert_eq!(w.jobs.iter().filter(|j| matches!(j, Job::Part { write: true, .. })).count(), 2);
        // `health` is asked for behind the last look, behind the writer's end, and behind the last reader's.
        let at: Vec<usize> = (0..w.jobs.len()).filter(|i| w.jobs[*i] == Job::Health).collect();
        assert_eq!(at.len(), 3);
        assert!(at.iter().all(|i| matches!(w.jobs[i - 1], Job::Halt(_))));
        assert_eq!(w.jobs[at[0] + 1], Job::Part { which: 1, write: true });
        assert_eq!(w.jobs[at[2] + 1], Job::CardClose);
    }
}

/// Every line that names what comes next has stood for 0.3 s before that is asked for, for a film shows it ten times a second.
#[test]
fn a_film_is_not_behind_the_card() {
    let (_, w) = start(|_| {});
    let steps: Vec<(u64, u32)> = w.said.iter().filter(|s| s.1.starts_with("step ")).map(|s| (s.0, s.1.split("from call ").nth(1).unwrap().split(':').next().unwrap().parse().unwrap())).collect();
    assert_eq!((steps.len(), steps[0].1), (56, 1));
    for plan in [PLAN, SECOND_PLAN] {
        let (_, w) = start(|w| *w = made(plan));
        let alone: Vec<bool> = w.said.iter().filter(|s| s.1.starts_with("step ")).map(|s| s.1.contains(": saved with halt alone: ")).collect();
        assert_eq!(alone, self::steps(plan.start).iter().map(|e| e.1 == 0).collect::<Vec<_>>());
        assert_eq!(alone.iter().filter(|a| **a).count(), 3);
    }
    let named = |s: &str| s.starts_with("step ") || ["partition 3 is opened", "all steps are through", "the pool's server is asked", "the session with the card's"].iter().any(|b| s.starts_with(b));
    for (at, line) in w.said.iter().filter(|s| named(&s.1)) {
        let next = w.at.iter().find(|a| *a >= at).unwrap();
        assert!(next - at >= 3 * SECOND / 10, "{line}");
    }
    let mut first = 1;
    let mut pool = Tree::around(SALT, Start::First).0;
    for (k, step) in (1..).zip(&steps) {
        assert_eq!(step.1, first, "step {k}");
        for c in calls(Start::First, k, &pool) {
            first += c.counts() as u32;
            pool.play(&c);
        }
    }
}

/// Which requests are worth a fault of their own: the first thirty, those around both ends of the server that writes, the last thirty, and in each of the three parts of
/// the course the first two and the last one of every kind. Between these the same code runs for the same kind.
fn places(plan: Plan) -> Vec<usize> {
    let (good, w) = start(|w| *w = made(plan));
    assert!(good);
    let n = w.jobs.len();
    let writer = w.jobs.iter().position(|j| *j == Job::Part { which: 1, write: true }).unwrap();
    let saved = writer + w.jobs[writer..].iter().position(|j| matches!(j, Job::Halt(_))).unwrap();
    let mut all: std::collections::BTreeSet<usize> = (0..30).chain(writer - 3..writer + 12).chain(saved - 20..saved + 6).chain(n - 30..n).collect();
    let mut kinds: BTreeMap<String, Vec<usize>> = BTreeMap::new();
    for i in 0..n {
        let what = match &w.jobs[i] {
            Job::Create { dir, .. } | Job::Remove { dir, .. } => format!("{dir}"),
            Job::Open { write, .. } | Job::Part { write, .. } => format!("{write}"),
            // Of a folder, or of a file.
            Job::Sync => format!("{}", matches!(w.jobs[i - 1], Job::Open { write: false, .. })),
            _ => String::new(),
        };
        kinds.entry(format!("{:?} {what} {} {}", core::mem::discriminant(&w.jobs[i]), i >= writer, i >= saved)).or_default().push(i);
    }
    for of in kinds.values() {
        all.extend(of.iter().take(2).chain(of.last()));
    }
    all.into_iter().collect()
}

/// One thing goes wrong with one request, in all the ways and at all those places. What the program says in the end has to be true each time, and the start is good
/// just when that thing has changed nothing.
#[test]
fn whatever_goes_wrong_the_last_line_is_true() {
    let places = places(PLAN);
    let (mut lasts, lanes) = ([0; 4], 4);
    std::thread::scope(|scope| {
        let all: Vec<_> = (0..lanes).map(|lane| {
            let places = &places;
            scope.spawn(move || {
                let mut lasts = [0; 4];
                for (i, &at) in places.iter().enumerate() {
                    for what in ALL.into_iter().enumerate().filter(|(f, _)| (i + f) % lanes == lane).map(|f| f.1) {
                        let (good, w) = start(|w| w.fault = (at, what));
                        assert_eq!(good, !w.bites, "{what:?} at {at}, {:?}: {}", w.jobs[at], w.last());
                        lasts[[CLOSED, NOTHING, EARLY, UNKNOWN].iter().position(|l| w.last().starts_with(l)).unwrap()] += 1;
                    }
                }
                lasts
            })
        }).collect();
        all.into_iter().for_each(|l| l.join().unwrap().iter().zip(&mut lasts).for_each(|(n, all)| *all += n));
    });
    println!("{} places, and the last lines: {lasts:?}", places.len());
    assert!(lasts.iter().all(|n| *n > 20), "{lasts:?}");
}

/// The start goes wrong, and says why and how it ended.
fn ends(last: &str, why: &str, change: impl FnOnce(&mut Made)) -> Made {
    let (good, w) = start(change);
    let tail: Vec<&str> = w.said.iter().rev().take(8).map(|s| s.1.as_str()).collect();
    assert!(!good && w.last().starts_with(last) && w.has(why), "{last} {why}: {tail:#?}");
    w
}

/// Behind the request of this number nothing was asked for but what ends a start.
fn no_more(w: &Made, at: usize) -> bool {
    w.jobs[at + 1..].iter().all(|j| matches!(j, Job::PoolClose | Job::PartClose | Job::Health | Job::CardClose))
}

/// The number of the request that opens partition 3 for writing, of the `halt` behind the list, and of the last one of all.
fn marks(plan: Plan) -> [usize; 3] {
    let w = start(|w| *w = made(plan)).1;
    let writer = w.jobs.iter().position(|j| *j == Job::Part { which: 1, write: true }).unwrap();
    [writer, writer + w.jobs[writer..].iter().position(|j| matches!(j, Job::Halt(_))).unwrap(), w.jobs.len() - 1]
}

#[test]
fn a_plan_is_one_line() {
    let good = "start=1 salt=0123456789abcdef 2=196605 3=123488256\n";
    assert_eq!(Plan::read(good.as_bytes()), Some(Plan { start: Start::First, card: Card { salt: SALT, sectors: [196_605, 123_488_256] } }));
    assert_eq!(Plan::read(good.replace("t=1", "t=2").as_bytes()).map(|p| p.start), Some(Start::Second));
    for (from, to) in [("t=1", "t=3"), ("t=1", "t=0"), ("t=1", "t=12"), ("start=1 ", ""), ("start", "Start"), (" 2=", "  2="), (" 2=1", " 2=01"), (" 3=1", " 3=01"), ("\n", ""), ("\n", "\n\n"), ("\n", " \n"), ("abcdef", "abcde"), ("abcdef", "ABCDEF"), (" 3=123488256", ""), ("salt=0123456789abcdef 2=196605", "2=196605 salt=0123456789abcdef")] {
        assert_eq!(Plan::read(good.replacen(from, to, 1).as_bytes()), None, "{from:?} {to:?}");
    }
    let mut w = made(PLAN);
    assert!(!once(None, &mut w) && w.last() == NOTHING && w.has("the image does not say what is on the card.") && w.jobs.is_empty());
}

#[test]
fn a_run_of_names_that_breaks_off_is_none() {
    let of = |names: &[&str]| -> Vec<u8> {
        names.iter().flat_map(|n| [vec![0; 22], (n.len() as u16).to_le_bytes().to_vec(), n.as_bytes().to_vec()].concat()).collect()
    };
    let all = of(&[".", "..", "a-name"]);
    assert_eq!(entries(&all).unwrap(), [&b"."[..], b"..", b"a-name"]);
    assert_eq!(entries(&[]).unwrap().len(), 0);
    let whole = [25, 51];
    assert!((1..all.len()).all(|n| entries(&all[..n]).is_some() == whole.contains(&n)));
    assert_eq!(entries(&of(&["a", "", "b"])), None);
}

/// The kernel may give fewer bytes than were asked for.
#[test]
fn a_read_may_be_short() {
    for piece in [4096, 12_345] {
        let (good, w) = start(|w| (*w, w.piece) = (made(SECOND_PLAN), piece));
        assert!(good, "{}", w.last());
    }
}

/// What a server had open may be taken for a while longer.
#[test]
fn a_partition_that_is_still_taken() {
    let (good, w) = start(|w| (*w, w.taken) = (made(SECOND_PLAN), 3 * SECOND));
    assert!(good && w.has("partition 3 was still taken, and was asked for "));
    let w = ends(NOTHING, "and answers -16.", |w| w.taken = 11 * SECOND);
    assert!(!w.has("was still taken, and was asked for 101 "));
    // Nobody here had it before, so somebody else has it.
    let w = ends(NOTHING, "partition 3 has to have 1610612736 bytes, and answers -16.", |w| w.late = 60 * SECOND);
    assert!(!w.has("was still taken"));
    assert!(w.now < 20 * SECOND, "{}", w.now);
}

#[test]
fn the_warden_gives_no_leave() {
    let all: [(&[&'static [u8]], &str); 4] = [
        (&[], "the Warden gives no leave to write."),
        (&[b"NO\n"], "the Warden says something else than a leave to write."),
        (&[b"WRIT"], "the Warden gives no leave to write."),
        (&[b"WRITE\n", b"W"], "the Warden says something else than a leave to write."),
    ];
    for (leave, why) in all {
        let w = ends(NOTHING, why, |w| w.leave = leave.to_vec());
        assert!(!w.jobs.contains(&Job::Part { which: 1, write: true }));
    }
    ends(NOTHING, "the Warden says something else than that there is a card.", |w| w.hears = b"GOING\n".iter().copied().collect());
}

#[test]
fn a_halt_that_is_refused() {
    let [_, halt, _] = marks(PLAN);
    for n in [-5, -30, -3, 1] {
        let w = ends(EARLY, &format!("the pool's server does not say that everything is saved: {n}."), |w| w.fault = (halt, What::Refused(n)));
        assert!(!w.has(SAVED));
        assert!(w.last().starts_with("THE TEST ENDED EARLY, AND SOMETHING MAY BE WRITTEN: step 53 is saved, step 56 was asked for."));
        assert_eq!(w.jobs.iter().filter(|j| matches!(j, Job::Halt(40..))).count(), w.pids as usize - 40);
    }
}

#[test]
fn a_server_that_does_not_end() {
    ends(NOTHING, "the pool's server does not end.", |w| w.stubborn = Some(false));
    let all = "tep 56 is saved, step 56 was asked for.";
    let w = ends(EARLY, "the pool's server does not end.", |w| w.stubborn = Some(true));
    assert!(w.last().contains(all) && w.has("halt=good") && w.has(SAVED));
    let w = ends(UNKNOWN, "the pool's server does not end, though it was killed.", |w| (w.stubborn, w.unkillable) = (Some(true), true));
    assert!(w.last().contains(all));
    ends(NOTHING, "the pool's server does not end, though it was killed.", |w| (w.stubborn, w.unkillable) = (Some(false), true));
}

#[test]
fn somebody_is_left() {
    let w = ends(UNKNOWN, "the Warden does not end.", |w| w.lingers = true);
    assert!(w.has("still there: the Warden."));
    for (left, who) in [
        (Living { pool: true, ..Living::default() }, "the pool's server"),
        (Living { card: true, ..Living::default() }, "the card's server"),
        (Living { owner: true, ..Living::default() }, "the slot's owner"),
        (Living { card: true, owner: true, ..Living::default() }, "the card's server, the slot's owner"),
    ] {
        ends(UNKNOWN, &format!("still there: {who}."), |w| w.left = left);
    }
}

#[test]
fn a_card_that_needed_help() {
    const HELPED: &str = "repeated=1 failed=0 held-back=0 khz=50000 lines=4\n";
    for (i, last) in [(0, NOTHING), (1, EARLY), (2, EARLY)] {
        let w = ends(last, "that is no card to write to.", |w| w.health[i] = HELPED);
        // That is asked for behind an end that was not in order as well, and there it is good enough.
        assert!(i == 0 || w.has("neither the Warden nor"));
    }
}

/// What the image wants is not there, so nothing is written. One thing each time.
#[test]
fn another_pool() {
    fn body<'a>(n: &'a mut Names, path: &str) -> &'a mut Vec<u8> {
        Arc::make_mut(n.get_mut(path).unwrap().body.as_mut().unwrap())
    }
    let all: [(fn(&mut Names), &str); 19] = [
        (|n| *body(n, "/this-pool").last_mut().unwrap() ^= 1, "/this-pool, byte 28: it is not what has to be there."),
        (|n| body(n, "/one/last-3")[599_999] ^= 1, "/one/last-3, byte 599999: it is not what has to be there."),
        (|n| body(n, "/one/change/size")[5000] = 1, "/one/change/size, byte 5000: it is not"),
        (|n| body(n, "/one/len-0").push(0), "/one/len-0 should be a file 0644 of 4294967294:4294967294 with 0 bytes and 1 link(s), and is a file 0644 of 4294967294:4294967294 with 1 bytes"),
        (|n| body(n, "/one/len-513").truncate(512), "/one/len-513 should be a file 0755"),
        (|n| drop(n.remove("/one/many/f042")), "/one/many should have f042, and has not."),
        (|n| drop(n.insert("/one/many/f200".into(), Kept { id: 999, ..n["/one/len-1"].clone() })), "/one/many has a name that it should not have, or has twice: f200"),
        (|n| drop(n.insert("/two".into(), n["/one/change"].clone())), "/ has a name that it should not have, or has twice: two"),
        (|n| drop(n.insert("/one/len-1\n".into(), Kept { id: 999, ..n["/one/len-1"].clone() })), "/one has a name that it should not have, or has twice: len-1"),
        (|n| n.get_mut("/").unwrap().mode = 0o777, "/ should be a folder 0755 of 4294967294:4294967294"),
        (|n| n.get_mut("/one/a/b/c").unwrap().mode = 0o755, "/one/a/b/c should be a folder 0700"),
        (|n| n.get_mut("/one/len-1").unwrap().mode = 0o4600, "and is a file 4600 of"),
        (|n| n.get_mut("/one/len-1").unwrap().uid = 0, "and is a file 0600 of 0:4294967294"),
        (|n| n.get_mut("/this-pool").unwrap().gid = 20, "and is a file 0644 of 4294967294:20 with 29 bytes and 1 link(s)."),
        (|n| n.get_mut("/one/change").unwrap().gid = 20, "and is a folder 0755 of 4294967294:20"),
        (|n| n.get_mut("/one/big").unwrap().links = 2, "with 8388608 bytes and 2 link(s)."),
        (|n| n.get_mut("/one/len-2".replace('2', "4095").as_str()).unwrap().id = n["/one/len-4097"].id, "is the same file as another name."),
        (|n| n.get_mut("/one/a").unwrap().body = Some(Arc::default()), "/one/a should be a folder 0755"),
        (|n| n.get_mut("/one/len-0").unwrap().body = None, "/one/len-0 should be a file 0644"),
    ];
    for (i, (change, why)) in all.into_iter().enumerate() {
        let w = ends(NOTHING, why, |w| {
            *w = made(SECOND_PLAN);
            change(&mut w.live);
            w.disk = w.live.clone();
        });
        assert!(!w.opened_to_write && w.pids == 41, "{i}");
    }
    // One salt's pool under another one's image, and a start that had its turn.
    ends(NOTHING, "/this-pool, byte 27: it is not", |w| w.plan.card.salt ^= 1);
    ends(NOTHING, "/ has a name that it should not have, or has twice: one", |w| w.live = made(SECOND_PLAN).live);
    ends(NOTHING, "/ should have one, and has not.", |w| (*w, w.live) = (made(SECOND_PLAN), made(PLAN).live));
}

/// What the writer's server has done beside what it was asked for.
#[test]
fn the_list_is_not_what_reads_back() {
    for (odd, why) in [
        ((|n| drop(n.remove("/this-pool"))) as fn(&mut Names), "/ should have this-pool, and has not."),
        (|n| n.get_mut("/this-pool").unwrap().mode = 0o600, "/this-pool should be a file 0644"),
        (|n| drop(n.insert("/lost+found".into(), n["/"].clone())), "/ has a name that it should not have, or has twice: lost+found"),
    ] {
        let w = ends(EARLY, why, |w| w.odd = odd);
        assert!(w.last().contains("step 56 is saved, step 56 was asked for."));
    }
}

/// The pool's server says more than a whole pool gives cause for, not all of a line, or the same for ever, and the other thread gets no answer meanwhile.
#[test]
fn what_the_pools_server_says() {
    let [writer, halt, _] = marks(PLAN);
    for (at, last) in [(5, NOTHING), (writer + 40, EARLY), (halt, EARLY)] {
        for (says, why) in [
            ("stratumd: the scrub has found damage\n", "says what a whole pool gives no cause for: stratumd: the scrub has found damage"),
            (READY, "says what a whole pool gives no cause for: stratumd: bound and ready"),
            // Nobody has asked for that yet, or it comes twice.
            (HALT, "says what a whole pool gives no cause for: stratumd: /ctl/halt from uid "),
            ("\n", "says what a whole pool gives no cause for: "),
        ] {
            let w = ends(last, why, |w| w.fault = (at, What::PoolSays(says)));
            assert!(no_more(&w, at), "{says} at {at}: {:?}", &w.jobs[at..]);
        }
        for says in ["x", READY, CLEAN, "\n"] {
            let w = ends(last, "says what a whole pool gives no cause for: ", |w| (w.fault, w.floods) = ((at + 1, What::Never), Some((at, says))));
            assert!(w.said.iter().all(|s| s.1.len() < 600));
        }
    }
    ends(NOTHING, "gives no cause for: stratumd: serving card/3 on /srv/stratum-fs (backlog=16, msize=8388608, ds=1, ro=0)", |w| w.opens = true);
    // Its last word, and who is asked to stop.
    for (word, why) in [
        ("", "the pool's server has ended without a word that it did so in order."),
        ("stratumd: clean shutdown", "the pool's server has ended within a line: stratumd: clean shutdown"),
        ("stratumd: clean shutdown\nand", "the pool's server has ended within a line: and"),
    ] {
        let w = ends(EARLY, why, |w| w.word = (true, word));
        assert!(w.last().contains("step 56 is saved, step 56 was asked for."));
        ends(NOTHING, why, |w| w.word = (false, word));
    }
}

/// Its last words and the end of them may come behind its own end.
#[test]
fn what_it_says_comes_late() {
    let (good, w) = start(|w| (*w, w.pipe) = (made(SECOND_PLAN), [SECOND / 2, SECOND]));
    assert!(good, "{}", w.last());
    ends(NOTHING, "what the pool's server says does not end with it.", |w| w.pipe[1] = 61 * SECOND);
}

/// Each of the three is looked at for itself, and the one that has ended is named, whatever goes with it.
#[test]
fn who_has_ended() {
    let [writer, ..] = marks(PLAN);
    for (at, [pool, other]) in [(5, [NOTHING; 2]), (writer + 40, [EARLY, UNKNOWN])] {
        for (what, last, why) in [(What::PoolEnds(2), pool, "the pool's server has ended."), (What::CardEnds, other, "the card's server has ended."), (What::WardenEnds, other, "the Warden has ended.")] {
            let w = ends(last, why, |w| w.fault = (at, what));
            // An owner that has failed ends the card's server, and what is heard first may be the pool's.
            assert_eq!(w.has("the Warden has not ended in order. Its own lines say why."), at == 5 || what != What::PoolEnds(2));
            // That is said of an answer, and not of none.
            assert!(!w.has("that is no card to write to.") && (at == 5 || what == What::PoolEnds(2) || w.has("the card's server does not say how the card has done.")));
        }
    }
}

/// What the kernel does not give, or does not say.
#[test]
fn what_cannot_be_had() {
    let [writer, ..] = marks(PLAN);
    let w = ends(NOTHING, "the Warden or this program's other thread cannot be started.", |w| w.nothing_starts = true);
    assert!(w.jobs.iter().all(|j| matches!(j, Job::PoolClose | Job::PartClose | Job::CardClose)), "{:?}", w.jobs);
    ends(NOTHING, "the pool's server cannot be started.", |w| w.not_served = Some(false));
    let w = ends(EARLY, "the pool's server cannot be started.", |w| w.not_served = Some(true));
    assert!(w.last().contains("step 0 is saved, step 0 was asked for."));
    for (at, last) in [(5, NOTHING), (writer + 40, EARLY)] {
        ends(last, "nobody can hear what the pool's server says.", |w| w.deaf_from = at);
    }
    ends(UNKNOWN, "nobody can say how the Warden ended.", |w| w.warden_lost = true);
    ends(UNKNOWN, "nobody can say who still runs.", |w| w.nobody_knows = true);
}

/// An answer that is there when the time is over is none: nothing more of the course is asked for.
#[test]
fn what_comes_late_is_no_answer() {
    let (w, [writer, halt, last]) = (start(|_| {}).1, marks(PLAN));
    for at in (5..12).chain(writer + 1..writer + 12).chain([halt - 1, halt]) {
        let w2 = ends(if at < writer { NOTHING } else { EARLY }, "it takes too long.", |w| w.fault = (at, What::Stalls));
        assert!(w2.jobs[at] == w.jobs[at] && no_more(&w2, at), "{at}: {:?}", &w2.jobs[at..]);
    }
    // Without the session nobody can ask how the card has done any more.
    ends(UNKNOWN, "it takes too long.", |w| w.fault = (last, What::Stalls));
}

#[test]
fn what_it_is_started_with() {
    let (writes, looks) = (arguments(true), arguments(false));
    assert!(!writes.contains(&"--read-only") && looks.strip_prefix(writes) == Some(&["--read-only"]));
}

#[test]
fn a_server_that_is_never_ready() {
    ends(NOTHING, "the pool's server does not say that it is ready.", |w| w.mute = Some(false));
    let w = ends(EARLY, "the pool's server does not say that it is ready.", |w| w.mute = Some(true));
    assert!(w.last().contains("step 0 is saved, step 0 was asked for."));
}

/// The answer to `halt` was good, and what comes behind it is not.
#[test]
fn an_end_that_is_not_in_order() {
    let all = "tep 56 is saved, step 56 was asked for.";
    let w = ends(EARLY, "the pool's server has ended with 3.", |w| w.status = (true, 3));
    assert!(w.last().contains(all));
    ends(NOTHING, "the pool's server has ended with 3.", |w| w.status = (false, 3));
    let w = ends(UNKNOWN, "the Warden has ended with 4.", |w| w.warden_with = 4);
    assert!(w.last().contains(all));
    // Nobody is seen any more. How it ended nobody has seen either, and that is not enough.
    ends(NOTHING, "nobody can say how the pool's server ended.", |w| w.lost_from = 0);
    let [writer, _, _] = marks(PLAN);
    let fault = (writer + 9, What::Refused(-5));
    ends(UNKNOWN, "neither the Warden nor", |w| (w.fault, w.lost_from) = (fault, writer));
    ends(UNKNOWN, "the card's server does not end.", |w| (w.fault, w.unheard) = (fault, true));
    ends(UNKNOWN, "still there: the slot's owner.", |w| (w.fault, w.left.owner) = (fault, true));
    ends(UNKNOWN, "the Warden has not ended in order.", |w| (w.fault, w.warden_with) = (fault, 2));
    ends(EARLY, "answers -5.", |w| w.fault = fault);
}

/// An answer that is not the whole one, and one that says no although the thing was done.
#[test]
fn any_other_answer_is_the_end() {
    let w = start(|_| {}).1;
    let [writer, halt, last] = marks(PLAN);
    let first = |is: fn(&Job) -> bool, from: usize| from + w.jobs[from..].iter().position(is).unwrap();
    let whole = first(|j| matches!(j, Job::Write(65536)), writer);
    // The one before it has all that one call takes.
    let w = ends(EARLY, " has to answer 65536, and answers 17.", |w| w.fault = (whole - 1, What::Refused(17)));
    // How many of its bytes are there nobody here can know.
    assert!(w.has(" short=none halt=no"));
    for (at, why) in [
        (first(|j| *j == Job::Close, writer), "a close: -5."),
        (first(|j| *j == Job::Sync, writer), " has to answer 0, and answers -5."),
        (first(|j| matches!(j, Job::Rename(..)), writer), " has to answer 0, and answers -5."),
        (first(|j| matches!(j, Job::Length(_)), writer), " has to answer 0, and answers -5."),
        (first(|j| matches!(j, Job::Remove { .. }), writer), " has to answer 0, and answers -5."),
        (halt - 1, "the session with the pool's server cannot be closed: -5."),
    ] {
        ends(EARLY, why, |w| w.fault = (at, What::Lied(-5)));
    }
    // Nobody can ask how the card has done any more.
    ends(UNKNOWN, "the session with the card's server cannot be closed: -5.", |w| w.fault = (last, What::Lied(-5)));
    ends(NOTHING, "/this-pool has to end at byte 29, and a read there answers 1.", |w| w.longer = "/this-pool");
}

/// Each part has its own time.
#[test]
fn what_takes_too_long() {
    let [writer, halt, last] = marks(PLAN);
    for (at, good, late, verdict) in [(writer + 9, 1700, 1890, EARLY), (halt - 1, 110, 141, EARLY), (halt, 290, 339, EARLY), (halt + 10, 500, 620, EARLY), (last, 50, 75, UNKNOWN)] {
        assert!(start(|w| w.fault = (at, What::Takes(good))).0, "{at} {good}");
        ends(verdict, "it takes too long.", |w| w.fault = (at, What::Takes(late)));
    }
}
