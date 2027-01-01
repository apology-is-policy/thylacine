//! The course of a start (docs/BOARD-STORAGE-DESIGN.md section 14). Everything is decided here, by the thread that has the clock. It never makes
//! a call itself that a file server could leave without an answer: another thread makes them, one at a time, and while it waits this one looks
//! at the time, the Warden, the card's server and the pool's server, and empties what that one says.

use alloc::format;
use alloc::string::{String, ToString};
use alloc::vec;
use alloc::vec::Vec;
use core::fmt;

use super::list::{self, Call, Start, Tree, CHUNK, WHO};
use crate::write::{healthy, leave, shown, Leave, STANDING};
use crate::{hears, Card, Seen, Until, OUTLIVING, PARTS, READING, READ_ONLY, SECOND, SECTOR, STARTING, THERE};

/// For all steps together. Each one waits for a commit of the whole pool, and the longest writes 8 MiB.
pub const WRITING: u64 = 1800 * SECOND;
pub const CLOSING: u64 = 120 * SECOND;
pub const HALTING: u64 = 300 * SECOND;
/// A server that has nothing left to do, and the Warden's last question.
pub const SOON: u64 = 60 * SECOND;
/// The kernel may send the end of a closed file a little later, and a partition is given to one at a time.
pub const FREED: u64 = 10 * SECOND;
/// The same minute for an end that is not in order. The clock may be what was wrong, so pauses are counted.
pub const PATIENT: u32 = 600;

const BUSY: i64 = -16;
/// The kernel takes no larger room for a run of names.
const NAMES: usize = 4096;
const SYSTEM: usize = 0;
const POOL: usize = 1;

/// What the card's maker wrote beside the card, in the image.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub struct Plan {
    pub start: Start,
    pub card: Card,
}

impl Plan {
    /// `start=1 ` or `start=2 `, and the line that a reader gets: `salt=<16 hex digits> 2=<sectors> 3=<sectors>` and the end of the line.
    pub fn read(text: &[u8]) -> Option<Plan> {
        let (start, card) = match text.strip_prefix(b"start=")? {
            [b'1', b' ', rest @ ..] => (Start::First, rest),
            [b'2', b' ', rest @ ..] => (Start::Second, rest),
            _ => return None,
        };
        let plain = !card.windows(4).any(|w| matches!(w, b" 2=0" | b" 3=0"));
        Card::read(card).filter(|_| plain).map(|card| Plan { start, card })
    }
}

/// What the other thread can be asked for. An answer is 0 or more, or an errno below 0. One session with the card's server, one with the pool's,
/// one partition and one file are all that it has open at any time. To close what is not open is answered with 0.
#[derive(Clone, Debug, PartialEq, Eq)]
pub enum Job {
    /// A session with the card's server.
    Card,
    /// This partition opened: how many bytes it has.
    Part { which: usize, write: bool },
    /// Its name here is given up. The pool's server may have another one.
    PartClose,
    /// What the card's server says of the card, opened anew: how long it is, and the text in the room.
    Health,
    /// All of the session.
    CardClose,
    /// A session with the pool's server, opened as joey opens it.
    Pool,
    Create { path: String, dir: bool, mode: u32 },
    Open { path: String, write: bool },
    /// The room's bytes: how many were taken.
    Write(u64),
    /// As many as the room holds: how many came.
    Read(u64),
    Length(u64),
    Sync,
    /// The kernel's record of it, in the room.
    Stat,
    /// The next run of names, as the kernel gives them: how many bytes, and 0 behind the last one.
    List,
    Close,
    Rename(String, String),
    Remove { path: String, dir: bool },
    /// The file if there is one, and all of the session.
    PoolClose,
    /// The pool's server, if it has this pid, is to save everything and to stop: 0 when it says that all is saved.
    Halt(u32),
}

/// Who of those that have a part in the card lives.
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Living {
    pub pool: bool,
    pub card: bool,
    pub owner: bool,
    pub warden: bool,
}

/// What this program can do beside what goes between the Warden and a writer. Nothing here waits for a server, and there is nothing else that the thread with the clock could call.
pub trait Board: Leave {
    /// The other thread has nothing in hand, and gets this, with a room for what goes in or comes out.
    fn begin(&mut self, job: Job, room: Vec<u8>);
    /// Its answer, for which this waits a tenth of a second at the most.
    fn answer(&mut self) -> Option<(i64, Vec<u8>)>;
    /// Stratum's server is started, with the partition that is open as its disk.
    fn serve(&mut self, write: bool) -> bool;
    fn server(&mut self) -> Seen;
    /// 0: there is none.
    fn pid(&mut self) -> u32;
    /// What it has said, without waiting for it.
    fn says(&mut self, into: &mut [u8]) -> crate::Heard;
    fn kill(&mut self);
    /// None: the kernel does not say.
    fn living(&mut self) -> Option<Living>;
}

/// How far the pool is, as far as this program knows (BOARD-POOL-LIST section 7).
#[derive(Clone, Copy, Debug, Default, PartialEq, Eq)]
pub struct Far {
    /// A partition was asked for to be written to.
    pub may: bool,
    pub saved: usize,
    pub asked: usize,
    /// The number of the last sync that was answered as good, and of the last call that was asked for.
    pub synced: u32,
    pub call: u32,
    pub halted: bool,
}

impl fmt::Display for Far {
    /// The Mac's judge takes these. `short` would say that no byte of the last write behind so many is there. This program cannot know that: the kernel answers with the
    /// bytes of the requests before one that failed, and that one may have been carried out (kernel/syscall.c, pwrite).
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        write!(f, "calls: synced={} asked={} short=none halt={}", self.synced, self.call, if self.halted { "good" } else { "no" })
    }
}

/// What the pool's server is started with. It is what joey starts it with (sd_argv, sd_tail and save_after of usr/joey/joey.c) without `--corvus-socket`, and a look has
/// `--read-only` behind it. tools/test-board-pool.py holds the two beside each other.
pub const ARGUMENTS: [&str; 16] = [
    "card/3",
    "--device-fd",
    "3",
    "--listen",
    "/srv/stratum-fs",
    "--keyfile",
    "/bin/system.key",
    "--ctl-listen",
    "/srv/stratum-ctl",
    "--system-uid",
    "4294967294",
    "--fs-workers",
    "4",
    "--commit-interval",
    "5",
    "--read-only",
];

pub fn arguments(write: bool) -> &'static [&'static str] {
    &ARGUMENTS[..ARGUMENTS.len() - write as usize]
}

/// What the pool's server says, each line once and in this order, and nothing else. It says more when it finds something wrong. With `ro=1` it opens its disk for reading alone.
fn lines(write: bool) -> [&'static str; CLEAN] {
    [
        if write { "stratumd: serving card/3 on /srv/stratum-fs (backlog=16, msize=8388608, ds=1, ro=0)" } else { "stratumd: serving card/3 on /srv/stratum-fs (backlog=16, msize=8388608, ds=1, ro=1)" },
        "stratumd: /ctl/ on /srv/stratum-ctl",
        "stratumd: the server of card/3 gives no lock; that server alone keeps a second daemon out",
        "stratumd: bound and ready (serving /srv/stratum-fs)",
        "stratumd: /ctl/halt from uid 4294967294, all is committed: stopping",
        "stratumd: clean shutdown",
    ]
}
const READY: usize = 4;
const CLEAN: usize = 6;

#[derive(Default)]
struct Lines {
    /// Of the one that writes.
    write: bool,
    line: Vec<u8>,
    /// How many are through.
    past: usize,
    /// It was asked to stop. Before that it has no cause for the last two.
    asked: bool,
    /// Nobody speaks any more, or nobody has begun to.
    over: bool,
}

struct Run<'a, B: Board> {
    w: &'a mut B,
    until: Until,
    /// Where the bytes are, while the other thread has nothing in hand.
    room: Vec<u8>,
    busy: bool,
    lines: Lines,
    /// Whose end is no surprise any more is looked for by who waits for it, and not at every turn.
    warden: bool,
    server: bool,
    pool: bool,
    /// The partition was open before.
    had: bool,
    /// The comparison has seen a wrong byte.
    proven: bool,
    far: Far,
    /// The number of the sync with which the present step is saved.
    saves: Option<u32>,
}

macro_rules! void {
    ($r:expr, $($what:tt)*) => {{
        $r.w.say(format_args!($($what)*));
        return None;
    }};
}

macro_rules! timely {
    ($r:expr, $asked:expr) => {
        match $asked {
            Ok(it) => it,
            Err(why) => void!($r, "{why}."),
        }
    };
}

/// One start. Whether everything was good.
pub fn once(plan: Option<Plan>, w: &mut impl Board) -> bool {
    w.say(format_args!("this machine runs from memory. Partition 3 of the card is a pool: it is looked at, then files are written to it, and it is looked at again. RAM diagnostic only. Nothing is started from the card, nobody can log in, and nothing is tried twice."));
    let Some(plan) = plan else {
        w.say(format_args!("the image does not say what is on the card."));
        return last(false, Far::default(), false, w);
    };
    let until = match Until::new(w, STARTING) {
        Ok(until) => until,
        Err(why) => {
            w.say(format_args!("{why}."));
            return last(false, Far::default(), false, w);
        }
    };
    let mut r = Run { w, until, room: Vec::new(), busy: false, lines: Lines { over: true, ..Lines::default() }, warden: false, server: false, pool: false, had: false, proven: false, far: Far::default(), saves: None };
    let good = r.all(&plan).is_some();
    let known = good || r.stop();
    let far = r.far;
    last(good, far, known, w)
}

/// The one place for the last line.
fn last(good: bool, far: Far, known: bool, w: &mut impl Board) -> bool {
    let Far { may, saved, asked, .. } = far;
    if may {
        w.say(format_args!("{far}"));
    }
    match (good, may, known) {
        (true, ..) => {
            w.say(format_args!("whether the card needed help stands above, in the last line that begins with cardfs: and nowhere else. This program cannot see whether that line came out. Without it nobody knows."));
            w.say(format_args!("THE POOL IS CLOSED AND READS BACK. Nobody writes to the card any more. It is safe to switch off. Whether it stays without power is for the Mac to say."))
        }
        (_, false, _) => w.say(format_args!("NOTHING WAS WRITTEN. No file of the card was opened for writing.")),
        (_, _, true) => w.say(format_args!("THE TEST ENDED EARLY, AND SOMETHING MAY BE WRITTEN: step {saved} is saved, step {asked} was asked for. Nobody has the card any more.")),
        _ => w.say(format_args!("IT IS NOT KNOWN WHETHER THE CARD IS STILL WRITTEN TO. Step {saved} is saved, step {asked} was asked for.")),
    }
    good
}

impl<B: Board> Run<'_, B> {
    fn all(&mut self, plan: &Plan) -> Option<()> {
        let (before, after) = Tree::around(plan.card.salt, plan.start);
        let salt = plan.card.salt;
        if !self.w.start() {
            void!(self, "the Warden or this program's other thread cannot be started.");
        }
        self.warden = true;
        hears(&THERE, false, &mut self.until, self.w)?;
        timely!(self, self.until.next(self.w, READING));
        // Behind that look: `hears` comes back without one, and what the start took is no time that the slot has stood.
        let there = self.until.before;
        self.zero(Job::Card, "the card's server cannot be reached")?;
        self.server = true;
        self.card(plan)?;
        let mut times = 0;
        while times == 0 || self.until.before - there < STANDING {
            self.look(plan, &before, salt)?;
            times += 1;
        }
        self.w.say(format_args!("the pool is what this image wants, whole, looked at {times} time(s) in {} s.", (self.until.before - there) / SECOND));
        self.health(true)?;
        // The Warden's leave is asked for with nothing else under way.
        leave(&mut self.until, self.w)?;
        timely!(self, self.until.next(self.w, WRITING));
        self.write(plan, before)?;
        self.look_back(plan, &after, salt)?;
        self.end()
    }

    /// At every turn of every wait.
    fn watch(&mut self) -> Option<()> {
        timely!(self, self.until.look(self.w));
        self.listen()?;
        if self.warden && !matches!(self.w.look(), Seen::Runs) {
            void!(self, "the Warden has ended.");
        }
        if self.server && !self.w.quiet() {
            void!(self, "the card's server has ended.");
        }
        if self.pool && !matches!(self.w.server(), Seen::Runs) {
            void!(self, "the pool's server has ended.");
        }
        Some(())
    }

    fn pause(&mut self) -> Option<()> {
        self.w.pause();
        self.watch()
    }

    /// What the pool's server has said is taken, and has to be its next line.
    fn listen(&mut self) -> Option<()> {
        let mut some = [0; 256];
        while !self.lines.over {
            match self.w.says(&mut some) {
                crate::Heard::Nothing => break,
                crate::Heard::End => self.lines.over = true,
                crate::Heard::Broken => void!(self, "nobody can hear what the pool's server says."),
                crate::Heard::Bytes(n) => {
                    for b in &some[..n.min(some.len())] {
                        if *b != b'\n' {
                            self.lines.line.push(*b);
                            if self.lines.line.len() <= 400 {
                                continue;
                            }
                        }
                        let line = core::mem::take(&mut self.lines.line);
                        let all = if self.lines.asked { CLEAN } else { READY };
                        if lines(self.lines.write)[..all].get(self.lines.past).is_none_or(|l| l.as_bytes() != line) {
                            void!(self, "the pool's server says what a whole pool gives no cause for: {}", String::from_utf8_lossy(&line));
                        }
                        self.lines.past += 1;
                    }
                }
            }
        }
        if self.lines.over && !self.lines.line.is_empty() {
            void!(self, "the pool's server has ended within a line: {}", String::from_utf8_lossy(&self.lines.line));
        }
        Some(())
    }

    /// One request, and its answer.
    fn ask(&mut self, job: Job) -> Option<i64> {
        let room = core::mem::take(&mut self.room);
        self.busy = true;
        self.w.begin(job, room);
        loop {
            if let Some((n, room)) = self.w.answer() {
                (self.busy, self.room) = (false, room);
                return Some(n);
            }
            self.watch()?;
        }
    }

    /// The same, and everything is looked at once more: what comes late is no answer.
    fn call(&mut self, job: Job) -> Option<i64> {
        let n = self.ask(job)?;
        self.watch()?;
        Some(n)
    }

    fn zero(&mut self, job: Job, what: &str) -> Option<()> {
        let n = self.call(job)?;
        if n != 0 {
            void!(self, "{what}: {n}.");
        }
        Some(())
    }

    /// Partition 2 is not to be written, and both are as long as they have to be.
    fn card(&mut self, plan: &Plan) -> Option<()> {
        // Until that is refused it is a file that was asked for to be written to.
        self.far.may = true;
        let n = self.ask(Job::Part { which: SYSTEM, write: true })?;
        self.far.may = n != -READ_ONLY;
        self.watch()?;
        if n != -READ_ONLY {
            void!(self, "partition 2 opened for writing has to answer {}, and answers {n}.", -READ_ONLY);
        }
        self.part(plan, SYSTEM, false)?;
        self.zero(Job::PartClose, "partition 2 cannot be closed")
    }

    /// A partition is opened. Where this program had it before it is asked for again, for the kernel may send the end of a closed file later.
    fn part(&mut self, plan: &Plan, which: usize, write: bool) -> Option<()> {
        let wanted = (plan.card.sectors[which] * SECTOR as u64) as i64;
        let mut again = 0;
        let since = self.until.before;
        let n = loop {
            let n = self.call(Job::Part { which, write })?;
            if n != BUSY || !self.had || which != POOL || self.until.before - since >= FREED {
                break n;
            }
            again += 1;
            self.pause()?;
        };
        if again > 0 {
            self.w.say(format_args!("partition {} was still taken, and was asked for {again} time(s) more.", PARTS[which]));
        }
        if n != wanted {
            void!(self, "partition {} has to have {wanted} bytes, and answers {n}.", PARTS[which]);
        }
        self.had |= which == POOL;
        Some(())
    }

    /// Stratum's server over partition 3, and a session with it.
    fn serve(&mut self, plan: &Plan, write: bool) -> Option<()> {
        self.part(plan, POOL, write)?;
        self.lines = Lines { write, ..Lines::default() };
        if !self.w.serve(write) {
            void!(self, "the pool's server cannot be started.");
        }
        self.pool = true;
        self.zero(Job::PartClose, "partition 3 cannot be given up here")?;
        let since = self.until.before;
        while self.lines.past < READY {
            if self.until.before - since >= SOON {
                void!(self, "the pool's server does not say that it is ready.");
            }
            self.pause()?;
        }
        self.zero(Job::Pool, "the pool's server cannot be reached")
    }

    /// Everything closed, `halt`, the end of the pool's server. Each of the three has its own time where something was written.
    fn finish(&mut self, write: bool) -> Option<()> {
        if write {
            timely!(self, self.until.next(self.w, CLOSING));
            self.w.say(format_args!("all steps are through. The session with the pool's server is closed."));
            shown(self.w);
        }
        self.zero(Job::PoolClose, "the session with the pool's server cannot be closed")?;
        let pid = self.w.pid();
        if write {
            timely!(self, self.until.next(self.w, HALTING));
            self.w.say(format_args!("the pool's server is asked to save everything and to stop."));
            shown(self.w);
        }
        // It may end as soon as it has answered.
        (self.pool, self.lines.asked) = (false, true);
        let n = self.ask(Job::Halt(pid))?;
        if write && n == 0 {
            self.far.halted = true;
            self.far.saved = self.far.asked;
        }
        self.watch()?;
        if n != 0 {
            void!(self, "the pool's server does not say that everything is saved: {n}.");
        }
        if write {
            self.w.say(format_args!("the pool's server answers that everything is saved."));
            // Longer than the wait below, which says who it is that does not end.
            timely!(self, self.until.next(self.w, SOON + FREED));
        }
        let since = self.until.before;
        loop {
            match self.w.server() {
                Seen::Ended(0) if self.lines.over => break,
                Seen::Runs | Seen::Ended(0) if self.until.before - since < SOON => self.pause()?,
                Seen::Runs => void!(self, "the pool's server does not end."),
                Seen::Ended(0) => void!(self, "what the pool's server says does not end with it."),
                Seen::Ended(n) => void!(self, "the pool's server has ended with {n}."),
                Seen::Lost => void!(self, "nobody can say how the pool's server ended."),
            }
        }
        if self.lines.past != CLEAN {
            void!(self, "the pool's server has ended without a word that it did so in order.");
        }
        Some(())
    }

    /// The pool over a server of its own that cannot write, which reads everything from the card.
    fn look(&mut self, plan: &Plan, pool: &Tree, salt: u64) -> Option<()> {
        self.serve(plan, false)?;
        self.compare(pool, salt)?;
        self.finish(false)
    }

    fn compare(&mut self, pool: &Tree, salt: u64) -> Option<()> {
        let mut met = Vec::new();
        for (path, node) in &pool.names {
            self.zero(Job::Open { path: path.clone(), write: false }, path)?;
            self.room = vec![0; 88];
            self.zero(Job::Stat, path)?;
            let Some(it) = Stat::read(&self.room) else { void!(self, "{path} is neither a file nor a folder.") };
            let wanted = Stat { dir: node.body.is_none(), mode: node.mode, uid: WHO, gid: WHO, id: it.id, size: node.body.as_ref().map_or(it.size, |b| b.length()), links: if node.body.is_none() { it.links } else { 1 } };
            if it != wanted {
                void!(self, "{path} should be {wanted}, and is {it}.");
            }
            match &node.body {
                None => self.names(path, pool)?,
                Some(body) => {
                    if met.contains(&it.id) {
                        void!(self, "{path} is the same file as another name.");
                    }
                    met.push(it.id);
                    self.bytes(path, body, salt)?;
                }
            }
            self.zero(Job::Close, path)?;
        }
        Some(())
    }

    fn names(&mut self, folder: &str, pool: &Tree) -> Option<()> {
        let mut wanted: Vec<&str> = pool.within(folder).collect();
        loop {
            self.room = vec![0; NAMES];
            let n = self.call(Job::List)?;
            if n == 0 {
                break;
            }
            let Some(run) = usize::try_from(n).ok().and_then(|n| self.room.get(..n)) else { void!(self, "{folder} cannot be listed: {n}.") };
            let Some(names) = entries(run) else { void!(self, "{folder} has a list that is none.") };
            for name in names.into_iter().filter(|n| !matches!(n.as_slice(), b"." | b"..")) {
                match wanted.iter().position(|w| w.as_bytes() == name) {
                    Some(i) => drop(wanted.swap_remove(i)),
                    None => void!(self, "{folder} has a name that it should not have, or has twice: {}", String::from_utf8_lossy(&name)),
                }
            }
        }
        if let Some(name) = wanted.first() {
            void!(self, "{folder} should have {name}, and has not.");
        }
        Some(())
    }

    fn bytes(&mut self, path: &str, body: &list::Body, salt: u64) -> Option<()> {
        let (size, mut at, mut want) = (body.length(), 0, vec![0; CHUNK as usize]);
        while at < size {
            let asked = (size - at).min(CHUNK) as usize;
            self.room = vec![0; asked];
            let n = self.call(Job::Read(at))?;
            if n <= 0 || n as usize > asked {
                void!(self, "{path}, byte {at}: {asked} bytes asked for, answer {n}.");
            }
            let n = n as usize;
            body.fill(salt, at, &mut want[..n]);
            if let Some(i) = differs(&want[..n], &self.room[..n]) {
                void!(self, "{path}, byte {}: it is not what has to be there.", at + i as u64);
            }
            if !self.proven {
                self.room[n - 1] ^= 1;
                if differs(&want[..n], &self.room[..n]) != Some(n - 1) {
                    void!(self, "a wrong byte is not seen: this comparison is worth nothing.");
                }
                self.proven = true;
            }
            at += n as u64;
        }
        self.room = vec![0; 1];
        let n = self.call(Job::Read(size))?;
        if n != 0 {
            void!(self, "{path} has to end at byte {size}, and a read there answers {n}.");
        }
        Some(())
    }

    /// The list, and the end of the server that has written it.
    fn write(&mut self, plan: &Plan, mut pool: Tree) -> Option<()> {
        // Before it is asked for: that call may hang, and the pool's server writes before the first step does.
        self.far.may = true;
        self.w.say(format_args!("partition 3 is opened for writing. From here on something may be written."));
        shown(self.w);
        self.serve(plan, true)?;
        let steps = plan.start.steps();
        for (k, step) in (1..).zip(steps) {
            let calls = list::calls(plan.start, k, &pool);
            let last = calls.iter().rposition(Call::syncs).map(|i| calls[..=i].iter().filter(|c| c.counts()).count() as u32);
            self.saves = last.map(|n| self.far.call + n);
            // Whoever reads a film takes the step before the last one that it shows for a saved one.
            let with = if last.is_some() { "" } else { "saved with halt alone: " };
            self.w.say(format_args!("step {k} of {}, from call {}: {with}{step:?}", steps.len(), self.far.call + 1));
            shown(self.w);
            self.watch()?;
            for call in calls {
                self.make(&call, k, plan.card.salt)?;
                pool.play(&call);
            }
        }
        self.finish(true)
    }

    fn make(&mut self, call: &Call, k: usize, salt: u64) -> Option<()> {
        let open = |path: &str, write| Job::Open { path: path.to_string(), write };
        match call {
            Call::Open(path) => self.zero(open(path, true), path),
            Call::Close => self.zero(Job::Close, "a close"),
            Call::Create { path, dir, mode } => self.counted(Job::Create { path: path.clone(), dir: *dir, mode: *mode }, 0, k),
            Call::Write { at, len, stream } => {
                self.room = vec![0; *len as usize];
                list::bytes(salt, *stream, *at, &mut self.room);
                self.counted(Job::Write(*at), *len as i64, k)
            }
            Call::Length(n) => self.counted(Job::Length(*n), 0, k),
            Call::Sync => self.counted(Job::Sync, 0, k),
            Call::SyncDir(path) => {
                self.zero(open(path, false), path)?;
                self.counted(Job::Sync, 0, k)?;
                self.zero(Job::Close, path)
            }
            Call::Rename(p, q) => self.counted(Job::Rename(p.clone(), q.clone()), 0, k),
            Call::Remove { path, dir } => self.counted(Job::Remove { path: path.clone(), dir: *dir }, 0, k),
        }
    }

    /// A call that has a number. What is known of it is kept before anything else can end the start.
    fn counted(&mut self, job: Job, wanted: i64, k: usize) -> Option<()> {
        let syncs = job == Job::Sync;
        (self.far.asked, self.far.call) = (k, self.far.call + 1);
        let n = self.ask(job)?;
        if syncs && n == wanted {
            self.far.synced = self.far.call;
            if self.saves == Some(self.far.call) {
                self.far.saved = k;
            }
        }
        self.watch()?;
        if n != wanted {
            void!(self, "call {} has to answer {wanted}, and answers {n}.", self.far.call);
        }
        Some(())
    }

    fn look_back(&mut self, plan: &Plan, after: &Tree, salt: u64) -> Option<()> {
        timely!(self, self.until.next(self.w, READING));
        self.health(true)?;
        self.look(plan, after, salt)?;
        let (files, folders, bytes) = after.sums();
        self.w.say(format_args!("{files} files with {bytes} bytes and {folders} folders are read back from the card, and are what the list leaves."));
        self.health(true)
    }

    /// What the card's server says of the card. `whole`: nothing was repeated. Else: nothing has failed for good.
    fn health(&mut self, whole: bool) -> Option<()> {
        self.room = vec![0; 128];
        let n = if whole { self.call(Job::Health)? } else { self.patiently(Job::Health)? };
        let said = usize::try_from(n).ok().and_then(|n| self.room.get(..n));
        let Some(said) = said else { void!(self, "the card's server does not say how the card has done.") };
        let good = if whole { healthy(said) } else { said.starts_with(b"repeated=") && said.windows(10).any(|w| w == b" failed=0 ") };
        self.w.say(format_args!("the card's server says: {}", String::from_utf8_lossy(said).trim_end()));
        if !good {
            void!(self, "that is no card to write to.");
        }
        Some(())
    }

    /// Everybody ends, each by itself, in the order in which they need each other.
    fn end(&mut self) -> Option<()> {
        timely!(self, self.until.next(self.w, SOON));
        self.w.say(format_args!("the session with the card's server is closed."));
        shown(self.w);
        // Both may be through before the close has an answer. How the Warden ended is asked below.
        (self.server, self.warden) = (false, false);
        self.zero(Job::CardClose, "the session with the card's server cannot be closed")?;
        while self.w.quiet() {
            self.pause()?;
        }
        timely!(self, self.until.next(self.w, SOON));
        loop {
            match self.w.look() {
                Seen::Ended(0) => break,
                Seen::Ended(n) => void!(self, "the Warden has ended with {n}."),
                Seen::Lost => void!(self, "nobody can say how the Warden ended."),
                Seen::Runs => self.pause()?,
            }
        }
        if !self.nobody() {
            return None;
        }
        Some(())
    }

    /// Nobody of those four lives, looked at for five seconds.
    fn nobody(&mut self) -> bool {
        for _ in 0..OUTLIVING {
            match self.w.living() {
                Some(l) if l == Living::default() => return true,
                Some(_) => self.w.pause(),
                None => break,
            }
        }
        let who = match self.w.living() {
            None => "nobody can say who still runs.".to_string(),
            Some(l) => {
                let all = [(l.pool, "the pool's server"), (l.card, "the card's server"), (l.owner, "the slot's owner"), (l.warden, "the Warden")];
                let there: Vec<&str> = all.iter().filter(|a| a.0).map(|a| a.1).collect();
                format!("still there: {}.", there.join(", "))
            }
        };
        self.w.say(format_args!("{who}"));
        false
    }

    /// An answer that counts whatever the clock says, for a minute.
    fn patiently(&mut self, job: Job) -> Option<i64> {
        if !self.busy {
            let room = core::mem::take(&mut self.room);
            self.busy = true;
            self.w.begin(job, room);
        }
        for _ in 0..PATIENT {
            if let Some((n, room)) = self.w.answer() {
                (self.busy, self.room) = (false, room);
                return Some(n);
            }
        }
        self.w.say(format_args!("a request has no answer for a minute."));
        None
    }

    /// A start that is over before its end. Whether it is known that nobody has the card any more, and that no command to it is under way.
    fn stop(&mut self) -> bool {
        let may = self.far.may;
        if may {
            self.w.say(format_args!("the start ends here. So far: step {} is saved, step {} was asked for; {}", self.far.saved, self.far.asked, self.far));
            shown(self.w);
        }
        (self.server, self.warden, self.pool) = (false, false, false);
        // Its file of the card goes with it, and whoever waits for an answer from it gets one.
        let ended = self.end_of_pool();
        if self.busy && self.patiently(Job::Close).is_none() {
            let _ = self.nobody();
            return false;
        }
        let closed = self.patiently(Job::PoolClose).is_some() && self.patiently(Job::PartClose).is_some();
        // A command that was given up need not be over on the card. Nothing is asked of a card's server that has let a request without an answer.
        let whole = closed && (!may || self.health(false).is_some());
        let left = !self.busy && self.patiently(Job::CardClose).is_some();
        let gone = left && self.sooner(|w| !w.quiet(), "the card's server does not end.");
        let mut with = None;
        let over = self.sooner(|w| match w.look() {
            Seen::Runs => false,
            seen => {
                with = Some(seen);
                true
            }
        }, "the Warden does not end.");
        let well = matches!(with, Some(Seen::Ended(0)));
        if over && !well {
            // What was seen first need not be what went wrong first: an owner that gives its card up ends the card's server, and the pool's server complains of that.
            self.w.say(format_args!("the Warden has not ended in order. Its own lines say why."));
        }
        let nobody = self.nobody();
        if nobody {
            self.w.say(format_args!("neither the Warden nor the slot's owner, the card's server or the pool's server runs any more."));
        }
        ended && whole && gone && well && nobody
    }

    /// The pool's server is killed if it runs, and waited for.
    fn end_of_pool(&mut self) -> bool {
        if self.w.pid() == 0 || matches!(self.w.server(), Seen::Ended(_)) {
            return true;
        }
        self.w.kill();
        self.sooner(|w| !matches!(w.server(), Seen::Runs), "the pool's server does not end, though it was killed.") && matches!(self.w.server(), Seen::Ended(_))
    }

    /// What comes by itself is waited for, for a minute.
    fn sooner(&mut self, mut is: impl FnMut(&mut B) -> bool, or: &str) -> bool {
        for _ in 0..PATIENT {
            if is(self.w) {
                return true;
            }
            self.w.pause();
        }
        self.w.say(format_args!("{or}"));
        false
    }
}

fn differs(want: &[u8], got: &[u8]) -> Option<usize> {
    // Almost always they are the same, and that is found many bytes at a time.
    if want == got { None } else { (0..want.len()).find(|&i| want[i] != got[i]) }
}

/// What is compared of the kernel's record of a file (struct t_stat, 88 bytes), and the number that the file has in its pool.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
struct Stat {
    dir: bool,
    mode: u32,
    uid: u32,
    gid: u32,
    id: u64,
    size: u64,
    links: u32,
}

impl Stat {
    /// None of what is neither a file nor a folder.
    fn read(b: &[u8]) -> Option<Stat> {
        let four = |at: usize| Some(u32::from_le_bytes(b.get(at..at + 4)?.try_into().ok()?));
        let eight = |at: usize| Some(u64::from_le_bytes(b.get(at..at + 8)?.try_into().ok()?));
        let mode = four(40)?;
        let dir = match mode & 0o170_000 {
            0o040_000 => true,
            0o100_000 => false,
            _ => return None,
        };
        Some(Stat { dir, mode: mode & 0o7777, uid: four(72)?, gid: four(76)?, id: eight(8)?, size: eight(0)?, links: four(44)? })
    }
}

impl fmt::Display for Stat {
    fn fmt(&self, f: &mut fmt::Formatter) -> fmt::Result {
        let what = if self.dir { "folder" } else { "file" };
        write!(f, "a {what} {:04o} of {}:{} with {} bytes and {} link(s)", self.mode, self.uid, self.gid, self.size, self.links)
    }
}

/// The names of a run as the kernel gives it: 13 bytes of a qid, 8 of a place, 1 of a kind, 2 of a length, the name. None of a run that breaks off.
pub(super) fn entries(mut run: &[u8]) -> Option<Vec<Vec<u8>>> {
    let mut all = Vec::new();
    while !run.is_empty() {
        let len = u16::from_le_bytes(run.get(22..24)?.try_into().ok()?) as usize;
        all.push(run.get(24..24 + len).filter(|n| !n.is_empty())?.to_vec());
        run = &run[24 + len..];
    }
    Some(all)
}
