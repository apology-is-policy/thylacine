//! What a program does when there was no memory for the pixels of one of its
//! panes (SHARED-MEMORY-ACCOUNTING section 19): it drops its caches once,
//! watches what its account counts, and asks for the pane once more when enough
//! of it has come back. It asks again only after a further release, so a program
//! that cannot have the memory does not go on asking. A session has a pane for
//! each tile, a `Window` one.

use alloc::vec::Vec;
use libhalcyon::fund::Figures;
#[cfg(feature = "guest")]
use libthyla_rs::{
    account::{AccountQuery3, ACCOUNT_SELF, CLASS_ALLOC},
    t_account_query3_of, t_account_watch, t_close,
};

/// The pause between the first two looks at the account; each after it is
/// twice as long as the last.
pub const FIRST_PAUSE_NS: u64 = 10_000_000;
/// The looks after a refusal, or after pixels were given back: 1.27 s in all.
pub const LOOKS: u32 = 8;
/// The pause between two looks after those, for as long as a pane waits. A watch tells of a level
/// that changed, and a level has three steps: within one, much can come back with no word of it.
pub const SLOW_PAUSE_NS: u64 = 2_000_000_000;
/// How long a tile waits before the user is told.
pub const TELL_NS: u64 = 70_000_000;

/// How a tile answered an offer, one that just came or one asked for again.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Answer {
    /// It has its pixels, or has given them back.
    Done,
    /// It has no pixels and took note of the size it will have: so many bytes.
    Noted(u64),
    /// The compositor had made another offer meanwhile.
    Stale,
    /// There was no memory for so many bytes, and the offer stands.
    Refused(u64),
    /// It failed and the offer is over.
    Over,
}

/// A pane that waits for pixels.
#[derive(Clone, Copy, Debug)]
struct Want<T> {
    pane: u32,
    /// What was refused and can be asked for again.
    offer: T,
    need: u64,
    /// What the account said at the last try.
    last: Option<Figures>,
    since: u64,
    told: bool,
    /// Asked for in the look that is under way.
    tried: bool,
}

#[derive(Debug)]
pub struct Relief<T> {
    wants: Vec<Want<T>>,
    caches: bool,
    /// The pixels the session held when it last said.
    held: u64,
    looks: u32,
    look_at: Option<u64>,
}

impl<T: Copy> Default for Relief<T> {
    fn default() -> Self {
        Self::new()
    }
}

impl<T: Copy> Relief<T> {
    pub const fn new() -> Self {
        Relief { wants: Vec::new(), caches: false, held: 0, looks: 0, look_at: None }
    }

    /// `offer`, for `need` bytes of pixels in `pane`, was refused. A pane has
    /// one offer, its latest.
    pub fn refused(&mut self, pane: u32, offer: T, need: u64, now: u64) {
        let old = self.wants.iter().position(|w| w.pane == pane).map(|i| self.wants.remove(i));
        self.wants.push(Want {
            pane,
            offer,
            need,
            last: None,
            since: old.map_or(now, |w| w.since),
            told: old.is_some_and(|w| w.told),
            tried: false,
        });
        self.caches |= old.is_none();
        self.look_again(now);
    }

    /// The pane has its pixels, is hidden or gone, or has a newer offer.
    pub fn settled(&mut self, pane: u32) {
        self.keep(|p, _| p != pane);
    }

    /// What the pane waits for takes `need` bytes from now on: its size changed
    /// while it had no pixels, or it was paid for and only its mapping failed.
    /// It is asked for as if for the first time.
    pub fn needs(&mut self, pane: u32, need: u64, now: u64) {
        if let Some(w) = self.wants.iter_mut().find(|w| w.pane == pane && w.need != need) {
            w.need = need;
            w.last = None;
            self.look_again(now);
        }
    }

    /// `offer` came for the tile in `pane`, and this was its answer. An offer that
    /// another has overtaken changes nothing: it may have been a size, and what the
    /// tile waits for its pixels, which are still on offer. If that is over too,
    /// the next look finds it out.
    pub fn came(&mut self, pane: u32, offer: T, answer: Answer, now: u64) {
        match answer {
            Answer::Stale => {}
            Answer::Refused(need) => self.refused(pane, offer, need, now),
            Answer::Noted(need) => {
                self.needs(pane, need, now);
                // The compositor lays panes out anew when one went or changed its size, which
                // gives memory back. The last try stays noted: another one needs news of the account.
                if self.wants.iter().any(|w| w.pane == pane) {
                    self.look_again(now);
                }
            }
            Answer::Done | Answer::Over => self.settled(pane),
        }
    }

    /// The tile in `pane` was asked for again with what `look` gave, and this was
    /// its answer.
    pub fn asked(&mut self, pane: u32, answer: Answer, now: u64) {
        match answer {
            Answer::Refused(need) => self.needs(pane, need, now),
            Answer::Done | Answer::Noted(_) | Answer::Stale | Answer::Over => self.settled(pane),
        }
    }

    /// `asked` or `came`, for an owner that asks for all it is short of each time it lays its panes
    /// out: `looked` says that it did so for what a look read. A pane refused again then waits for
    /// more news, and any other refusal is a new one.
    pub fn tried(&mut self, pane: u32, offer: T, answer: Answer, looked: bool, now: u64) {
        if looked && self.wants.iter().any(|w| w.pane == pane) {
            self.asked(pane, answer, now);
        } else {
            self.came(pane, offer, answer, now);
        }
    }

    /// The panes that wait, and for what.
    pub fn waiting(&self) -> impl Iterator<Item = (u32, T)> + '_ {
        self.wants.iter().map(|w| (w.pane, w.offer))
    }

    /// Only these panes still wait.
    pub fn keep(&mut self, still: impl Fn(u32, &T) -> bool) {
        self.wants.retain(|w| still(w.pane, &w.offer));
        if self.wants.is_empty() {
            self.look_at = None;
            self.caches = false;
        }
    }

    /// The bytes of pixels the session holds now. Fewer than before is
    /// memory on its way back.
    pub fn holds(&mut self, bytes: u64, now: u64) {
        if bytes < self.held {
            self.eased(now);
        }
        self.held = bytes;
    }

    /// Whether the caches are to be dropped: once for each pane that begins to wait.
    pub fn take_caches(&mut self) -> bool {
        core::mem::take(&mut self.caches)
    }

    /// When to look at the account next, for the caller's wait.
    pub fn deadline(&self) -> Option<u64> {
        self.look_at
    }

    /// The same while the quick looks last. After them nothing is on its way back that the program
    /// knows of, and what can be given up is.
    pub fn soon(&self) -> Option<u64> {
        self.look_at.filter(|_| self.looks < LOOKS)
    }

    /// Memory runs less short than it did, whoever gave some back.
    pub fn eased(&mut self, now: u64) {
        if !self.wants.is_empty() {
            self.look_again(now);
        }
    }

    pub fn due(&self, now: u64) -> bool {
        self.look_at.is_some_and(|t| now >= t)
    }

    /// The account says `f`: the pane to ask for again, with its offer, the
    /// one that has waited longest of those there is room for. Called while
    /// `due`, with figures read anew each time; None ends this look.
    pub fn look(&mut self, f: Figures, now: u64) -> Option<(u32, T)> {
        // Less is taken when this account gives back; there is more room also when
        // one above it does, or when a limit was raised.
        let news = |l: Figures| f.taken < l.taken || f.room > l.room;
        let fits = |w: &&mut Want<T>| !w.tried && f.room >= w.need && w.last.is_none_or(news);
        if let Some(w) = self.wants.iter_mut().find(fits) {
            w.tried = true;
            w.last = Some(f);
            return Some((w.pane, w.offer));
        }
        self.wants.iter_mut().for_each(|w| w.tried = false);
        self.looks = (self.looks + 1).min(LOOKS);
        let pause = if self.looks < LOOKS { FIRST_PAUSE_NS << (self.looks - 1) } else { SLOW_PAUSE_NS };
        self.look_at = Some(now.saturating_add(pause));
        None
    }

    /// A pane that has waited long enough for the user to be told, once.
    pub fn tell(&mut self, now: u64) -> Option<u32> {
        let late = |w: &&mut Want<T>| !w.told && now.saturating_sub(w.since) >= TELL_NS;
        let w = self.wants.iter_mut().find(late)?;
        w.told = true;
        Some(w.pane)
    }

    fn look_again(&mut self, now: u64) {
        self.looks = 0;
        self.look_at = Some(now);
    }
}

/// What a change of the account's level asks of a program.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum News {
    /// Memory runs shorter: what can be made again goes, before anybody is refused.
    Short,
    /// It runs less short: who waits for some looks again.
    Eased,
}

/// Caches that filled again within this time are in use, and dropping them gives nothing back.
pub const AGAIN_NS: u64 = 10_000_000_000;

/// The level of the account as the program last read it, NORMAL before the first time.
#[derive(Debug, Default)]
pub struct Level {
    last: u32,
    short: Option<u64>,
}

impl Level {
    pub fn read(&mut self, level: u32, now: u64) -> Option<News> {
        let was = core::mem::replace(&mut self.last, level);
        if level < was {
            return Some(News::Eased);
        }
        let again = self.short.is_none_or(|t| now.saturating_sub(t) >= AGAIN_NS);
        (level > was && again).then(|| {
            self.short = Some(now);
            News::Short
        })
    }
}

/// A watch on the memory account of this program (SHARED-MEMORY-ACCOUNTING 18): ready when what the
/// account reads has changed since the last `news`.
#[cfg(feature = "guest")]
pub struct Watch {
    fd: i32,
    incarnation: u64,
    level: Level,
}

#[cfg(feature = "guest")]
impl Watch {
    /// None when the account has no page left for one. The program then learns of a shortage by a
    /// refusal, and by its own looks.
    pub fn new() -> Option<Watch> {
        let mut incarnation = 0;
        let fd = i32::try_from(t_account_watch(&mut incarnation)).ok().filter(|&fd| fd >= 0)?;
        Some(Watch { fd, incarnation, level: Level::default() })
    }

    /// To be polled for reading.
    pub fn poll_fd(&self) -> i32 {
        self.fd
    }

    /// Reads the account, after which the watch is ready again with the next change. `Err` when it
    /// cannot be read: it is of no more use.
    pub fn news(&mut self, now: u64) -> Result<Option<News>, i64> {
        let mut q = AccountQuery3::default();
        match t_account_query3_of(self.fd, self.incarnation, &mut q) {
            0 => Ok(self.level.read(q.q.q.level, now)),
            rc => Err(rc),
        }
    }
}

#[cfg(feature = "guest")]
impl Drop for Watch {
    fn drop(&mut self) {
        // SAFETY: the handle is this watch's own.
        unsafe { t_close(self.fd as i64) };
    }
}

/// What this program's account says of the memory for pixels. No room when it cannot be asked.
#[cfg(feature = "guest")]
pub(crate) fn figures() -> Figures {
    let mut q = AccountQuery3::default();
    if t_account_query3_of(ACCOUNT_SELF, 0, &mut q) != 0 {
        return Figures { taken: u64::MAX, room: 0 };
    }
    let (c, room) = (&q.q.q.c[CLASS_ALLOC as usize], q.room[CLASS_ALLOC as usize]);
    Figures { taken: c.used.saturating_add(c.reserved), room }
}

#[cfg(test)]
mod tests {
    use super::*;

    const MS: u64 = 1_000_000;
    const LIMIT: u64 = 100;

    fn f(taken: u64) -> Figures {
        Figures { taken, room: LIMIT.saturating_sub(taken) }
    }

    /// One look as the session makes it: every pane asked for, with `taken`
    /// as the account says it each time. Each try is refused.
    fn look(r: &mut Relief<char>, taken: u64, now: u64) -> Vec<u32> {
        let mut asked = Vec::new();
        while r.due(now) {
            match r.look(f(taken), now) {
                Some((pane, _)) => asked.push(pane),
                None => break,
            }
        }
        asked
    }

    #[test]
    fn a_release_that_makes_room_has_the_tile_asked_for_once() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        assert_eq!(look(&mut r, 90, 0), [], "nothing has come back");
        assert_eq!(look(&mut r, 80, 10 * MS), [], "less than it needs has");
        assert_eq!(look(&mut r, 70, 30 * MS), [7]);
        assert_eq!(look(&mut r, 70, 70 * MS), [], "refused with nothing given back since");
        assert_eq!(look(&mut r, 69, 150 * MS), [7], "a further release");
    }

    #[test]
    fn the_offer_it_is_asked_with_is_the_latest() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        r.refused(7, 'b', 40, MS);
        assert_eq!(r.look(f(65), MS), None, "enough for the first alone");
        assert_eq!(r.look(f(60), 11 * MS), Some((7, 'b')));
    }

    #[test]
    fn room_that_came_back_before_the_first_look_counts() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        assert_eq!(look(&mut r, 70, 0), [7]);
        assert_eq!(look(&mut r, 70, 10 * MS), [], "once");
    }

    #[test]
    fn a_look_asks_for_a_tile_once_however_much_comes_back() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        assert_eq!(r.look(f(60), 0), Some((7, 'a')));
        assert_eq!(r.look(f(50), 0), None, "the account falls at every read");
        assert_eq!(r.look(f(40), 10 * MS), Some((7, 'a')));
    }

    #[test]
    fn those_there_is_room_for_are_asked_for_in_the_order_they_came() {
        let mut r = Relief::new();
        r.refused(9, 'a', 50, 0);
        r.refused(3, 'b', 20, 0);
        r.refused(5, 'c', 20, 0);
        assert_eq!(look(&mut r, 75, 0), [3, 5], "the first needs more than there is");
        assert_eq!(look(&mut r, 50, 10 * MS), [9, 3, 5]);
    }

    #[test]
    fn it_looks_eight_times_and_then_once_in_two_seconds() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 5 * MS);
        let mut at = Vec::new();
        while let Some(t) = r.soon() {
            assert!(!r.due(t - 1) && r.due(t));
            at.push((t - 5 * MS) / MS);
            assert_eq!(look(&mut r, 90, t), []);
        }
        assert_eq!(at, [0, 10, 30, 70, 150, 310, 630, 1270]);
        for i in 1..5 {
            let t = r.deadline().expect("it still waits");
            assert_eq!(t, 5 * MS + 1270 * MS + i * SLOW_PAUSE_NS);
            assert!(!r.due(t - 1) && r.soon().is_none());
            assert_eq!(look(&mut r, 90, t), []);
        }
        r.settled(7);
        assert_eq!(r.deadline(), None, "with nobody waiting nothing runs");
    }

    /// Another program of the account gives memory back, and nothing tells this one.
    #[test]
    fn what_comes_back_with_no_word_of_it_is_found() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        let mut now = 0;
        while let Some(t) = r.soon() {
            now = t;
            assert_eq!(look(&mut r, 90, t), []);
        }
        now += SLOW_PAUSE_NS;
        assert_eq!(look(&mut r, 60, now), [7]);
        assert_eq!(look(&mut r, 60, now + SLOW_PAUSE_NS), [], "refused with nothing given back since");
        assert!(r.soon().is_none(), "a slow look does not begin the quick ones");
        r.eased(now + 9 * SLOW_PAUSE_NS);
        assert_eq!(r.soon(), Some(now + 9 * SLOW_PAUSE_NS), "a word of it does");
        r.settled(7);
        r.eased(now + 10 * SLOW_PAUSE_NS);
        assert_eq!(r.deadline(), None, "for one that waits");
    }

    #[test]
    fn a_level_that_rises_drops_the_caches_and_one_that_falls_has_it_looked_again() {
        let mut l = Level::default();
        assert_eq!(l.read(0, 0), None, "the first read of an account that has room");
        assert_eq!(l.read(1, 5), Some(News::Short));
        assert_eq!(l.read(1, 6), None, "somebody was refused, and the level is as it was");
        assert_eq!(l.read(2, 7), None, "the caches went a moment ago");
        assert_eq!(l.read(1, 8), Some(News::Eased), "for a tile that needs little");
        assert_eq!(l.read(0, 9), Some(News::Eased));
        assert_eq!(l.read(2, 4 + AGAIN_NS), None);
        assert_eq!(l.read(0, 4 + AGAIN_NS), Some(News::Eased));
        assert_eq!(l.read(2, 5 + AGAIN_NS), Some(News::Short), "they have had time to fill");
        assert_eq!(Level::default().read(2, 0), Some(News::Short), "a program that starts in a shortage");
    }

    #[test]
    fn a_late_look_counts_its_pause_from_when_it_was_made() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        look(&mut r, 90, 400 * MS);
        assert_eq!(r.deadline(), Some(410 * MS));
    }

    #[test]
    fn pixels_given_back_begin_the_looks_again() {
        let mut r = Relief::new();
        r.holds(80, 0);
        r.refused(7, 'a', 30, 0);
        while let Some(t) = r.soon() {
            look(&mut r, 90, t);
        }
        r.holds(80, 9_000 * MS);
        assert_eq!(r.soon(), None, "no fewer than before");
        r.holds(81, 9_000 * MS);
        assert_eq!(r.soon(), None, "more than before");
        r.holds(50, 9_001 * MS);
        assert_eq!(r.deadline(), Some(9_001 * MS));
        assert_eq!(look(&mut r, 60, 9_001 * MS), [7]);
        assert_eq!(r.deadline(), Some(9_011 * MS), "from the first pause");
        while let Some(t) = r.soon() {
            look(&mut r, 90, t);
        }
        r.holds(0, 20_000 * MS);
        assert_eq!(r.deadline(), Some(20_000 * MS), "the last tile went while this one waits");
    }

    #[test]
    fn with_nobody_waiting_nothing_is_looked_at() {
        let mut r = Relief::<char>::new();
        r.holds(80, 0);
        r.holds(10, MS);
        assert_eq!(r.deadline(), None);
        assert!(!r.take_caches());
        r.refused(7, 'a', 30, 0);
        r.settled(7);
        assert_eq!(r.deadline(), None);
        assert!(!r.take_caches(), "it was hidden before anything was dropped");
        assert_eq!(r.tell(u64::MAX), None);
    }

    #[test]
    fn one_that_is_settled_leaves_the_others_waiting() {
        let mut r = Relief::new();
        for pane in [1, 2, 3] {
            r.refused(pane, 'a', 30, 0);
        }
        r.settled(2);
        r.keep(|p, _| p != 1);
        assert_eq!(look(&mut r, 60, 0), [3]);
    }

    #[test]
    fn those_that_wait_are_named_with_what_they_wait_for() {
        let mut r = Relief::new();
        r.refused(1, 'a', 30, 0);
        r.refused(2, 'b', 30, 0);
        r.refused(3, 'a', 30, 0);
        r.refused(1, 'c', 30, 0);
        r.keep(|_, offer| *offer != 'b');
        assert!(r.waiting().eq([(3, 'a'), (1, 'c')]));
        while let Some(t) = r.soon() {
            look(&mut r, 90, t);
        }
        assert_eq!(r.waiting().count(), 2, "also when no look is left");
    }

    #[test]
    fn a_pane_whose_size_changed_is_asked_for_as_if_anew() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        r.refused(8, 'b', 50, 0);
        assert_eq!(look(&mut r, 70, 0), [7]);
        while let Some(t) = r.soon() {
            look(&mut r, 70, t);
        }
        let now = 5_000 * MS;
        r.needs(7, 30, now);
        r.needs(9, 10, now);
        assert_eq!(r.soon(), None, "the same size, and a pane that does not wait");
        r.needs(7, 20, now);
        assert_eq!(r.deadline(), Some(now), "the looks begin again");
        assert_eq!(r.look(f(75), now), Some((7, 'a')), "with the offer that stands");
        assert_eq!(look(&mut r, 75, now), [], "once, and the other has no room yet");
    }

    #[test]
    fn a_change_in_the_middle_of_a_look_does_not_ask_twice_in_it() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        assert_eq!(r.look(f(70), 0), Some((7, 'a')));
        r.needs(7, 0, 0);
        assert_eq!(r.look(f(70), 0), None);
        assert_eq!(r.look(f(70), 10 * MS), Some((7, 'a')));
        r.needs(7, 0, 10 * MS);
        assert_eq!(r.look(f(70), 10 * MS), None);
        assert_eq!(look(&mut r, 70, 30 * MS), [], "and then only after a release");
        assert_eq!(look(&mut r, 69, 70 * MS), [7]);
    }

    #[test]
    fn the_caches_go_once_for_a_refusal() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        assert!(r.take_caches());
        assert!(!r.take_caches());
        while let Some(t) = r.soon() {
            look(&mut r, 60, t);
            assert!(!r.take_caches(), "not at a look");
        }
        r.refused(7, 'b', 40, 0);
        assert!(!r.take_caches(), "a drag has a new size refused every frame");
        r.refused(8, 'a', 30, 0);
        assert!(r.take_caches(), "another tile");
        r.settled(7);
        r.refused(7, 'c', 30, 0);
        assert!(r.take_caches(), "it had its pixels in between");
    }

    #[test]
    fn the_caches_go_also_when_a_newer_offer_is_refused_before_they_went() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        r.refused(7, 'b', 40, 0);
        assert!(r.take_caches());
    }

    /// The room can be another's: the pool's, or that of an account above.
    #[test]
    fn room_that_another_account_makes_is_seen() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        let at = |room| Figures { taken: 50, room };
        assert_eq!(r.look(at(30), 0), Some((7, 'a')));
        assert_eq!(r.look(at(40), 0), None, "once in a look");
        assert_eq!(r.look(at(30), 10 * MS), None, "no more than at the try");
        assert_eq!(r.look(at(31), 30 * MS), Some((7, 'a')));
        assert_eq!(r.look(at(31), 30 * MS), None);
        assert_eq!(r.look(Figures { taken: 49, room: 30 }, 70 * MS), Some((7, 'a')), "or less is taken");
    }

    #[test]
    fn a_size_that_was_overtaken_leaves_a_tile_waiting_for_its_pixels() {
        let mut r = Relief::new();
        r.came(7, 'p', Answer::Refused(30), 0);
        r.came(7, 's', Answer::Stale, MS);
        assert!(r.waiting().eq([(7, 'p')]));
        r.came(7, 't', Answer::Noted(20), 2 * MS);
        assert_eq!(r.look(f(75), 2 * MS), Some((7, 'p')), "at the size it noted");
        r.asked(7, Answer::Refused(20), 2 * MS);
        assert!(r.waiting().eq([(7, 'p')]));
        r.asked(7, Answer::Stale, 3 * MS);
        assert_eq!(r.waiting().count(), 0, "what it was asked with is over");
    }

    #[test]
    fn an_event_that_changes_nothing_has_the_account_looked_at_again() {
        let mut r = Relief::new();
        r.came(7, 'p', Answer::Refused(30), 0);
        while let Some(t) = r.soon() {
            look(&mut r, 75, t);
        }
        // Another program's window went, and the compositor asks this one to draw itself anew.
        let now = 9_000 * MS;
        r.came(7, 's', Answer::Noted(30), now);
        assert_eq!(r.look(f(70), now), Some((7, 'p')), "with the offer that stands");
        r.asked(7, Answer::Refused(30), now);
        assert_eq!(r.look(f(70), now), None, "that look is over");
        r.came(7, 's', Answer::Noted(30), now + MS);
        assert_eq!(look(&mut r, 70, now + MS), [], "nothing has come back since that try");
        assert_eq!(r.deadline(), Some(now + 11 * MS), "but it is looked for");
        r.settled(7);
        r.came(7, 's', Answer::Noted(30), now + 20 * MS);
        assert_eq!(r.deadline(), None, "one that does not wait has nothing looked at");
    }

    #[test]
    fn an_owner_that_asks_for_all_at_once_asks_as_seldom() {
        let mut r = Relief::new();
        let (mut now, mut tries) = (0, 0);
        // Refused although there is room, which the figures do not explain.
        r.tried(7, (), Answer::Refused(30), false, now);
        while let Some(t) = r.soon() {
            now = t;
            let mut looked = false;
            while r.due(now) && r.look(f(50), now).is_some() {
                looked = true;
            }
            if looked {
                tries += 1;
                assert!(tries < 5, "it asks at every look");
                r.tried(7, (), Answer::Refused(30), true, now);
                r.tried(8, (), Answer::Done, true, now);
            }
        }
        assert_eq!(tries, 1, "again only with news");
        assert!(r.waiting().eq([(7, ())]));
        now += 1_000 * MS;
        r.tried(7, (), Answer::Refused(30), false, now);
        assert_eq!(r.look(f(50), now), Some((7, ())), "it was laid out anew");
        r.tried(9, (), Answer::Refused(20), true, now);
        assert_eq!(r.waiting().count(), 2, "one that is short for the first time, at a look");
        r.tried(7, (), Answer::Done, true, now);
        r.tried(9, (), Answer::Over, false, now);
        assert_eq!(r.deadline(), None);
    }

    #[test]
    fn a_tile_waits_from_a_refusal_until_an_answer_ends_it() {
        for (answer, waits) in [
            (Answer::Done, false),
            (Answer::Over, false),
            (Answer::Stale, true),
            (Answer::Noted(5), true),
            (Answer::Refused(5), true),
        ] {
            let mut r = Relief::new();
            r.came(7, 'a', answer, 0);
            assert_eq!(r.waiting().count() == 1, matches!(answer, Answer::Refused(_)), "{answer:?} of one that had pixels");
            r.came(7, 'b', Answer::Refused(30), 0);
            r.came(8, 'c', Answer::Refused(30), 0);
            r.came(7, 'd', answer, 0);
            assert_eq!(r.waiting().any(|w| w.0 == 7), waits, "{answer:?} of one that waits");
            assert!(r.waiting().any(|w| w.0 == 8), "the other still does");
            for (pane, still) in [(7, matches!(answer, Answer::Refused(_))), (8, true)] {
                let mut r = Relief::new();
                r.came(7, 'b', Answer::Refused(30), 0);
                r.came(8, 'c', Answer::Refused(30), 0);
                r.asked(7, answer, 0);
                assert_eq!(r.waiting().any(|w| w.0 == pane), still, "asked again: {answer:?}");
            }
        }
    }

    #[test]
    fn the_user_is_told_once_and_not_of_one_that_came_soon() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        r.refused(8, 'a', 30, 50 * MS);
        assert_eq!(r.tell(TELL_NS - 1), None);
        assert_eq!(r.tell(TELL_NS), Some(7));
        assert_eq!(r.tell(TELL_NS), None);
        r.refused(7, 'b', 30, 100 * MS);
        r.settled(8);
        assert_eq!(r.tell(u64::MAX), None, "it still waits, and was told of");
        r.settled(7);
        r.refused(7, 'c', 30, 500 * MS);
        assert_eq!(r.tell(500 * MS + TELL_NS), Some(7), "it had its pixels in between");
    }

    #[test]
    fn a_newer_offer_does_not_put_off_the_telling() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        r.refused(7, 'b', 30, 50 * MS);
        assert_eq!(r.tell(TELL_NS), Some(7));
    }

    /// Random histories of one account that several programs share, below another
    /// that has room of its own: whatever comes, a tile is asked for only when there
    /// is room, and again only when less is taken or there is more room than at the
    /// last try; and once nothing happens the looks end, after which no tile waits
    /// that there was room for.
    #[test]
    fn each_try_has_a_release_behind_it() {
        let mut seed = 0x9e37_79b9_7f4a_7c15u64;
        let mut rnd = move |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        let (mut tries, mut had, mut quiet) = (0u32, 0u32, 0u32);
        for _ in 0..400 {
            let mut r = Relief::new();
            let (mut now, mut taken, mut held) = (0u64, 60 + rnd(41), 60u64);
            let mut above = LIMIT;
            let says = |taken: u64, above: u64| Figures { taken, room: LIMIT.saturating_sub(taken).min(above) };
            r.holds(held, now);
            // The need of each pane that waits, and what the account said at its last try.
            let mut last: [Option<(u64, Option<Figures>)>; 4] = [None; 4];
            for _ in 0..60 {
                now += rnd(40) * MS;
                match rnd(7) {
                    0 | 1 => {
                        let (pane, need) = (rnd(4) as u32, 1 + rnd(60));
                        r.refused(pane, 'x', need, now);
                        last[pane as usize] = Some((need, None));
                    }
                    2 => {
                        held = rnd(61);
                        r.holds(held, now);
                    }
                    3 => {
                        let pane = rnd(4) as u32;
                        r.settled(pane);
                        last[pane as usize] = None;
                    }
                    4 => above = rnd(LIMIT + 1),
                    _ => taken = rnd(LIMIT + 1),
                }
                let mut asked = [false; 4];
                while r.due(now) {
                    let f = says(taken, above);
                    let Some((pane, _)) = r.look(f, now) else { break };
                    let i = pane as usize;
                    let (need, before) = last[i].expect("a pane that does not wait");
                    assert!(LIMIT - taken >= need && above >= need, "no room");
                    assert!(before.is_none_or(|b| f.taken < b.taken || f.room > b.room), "nothing came back since the last try");
                    assert!(!core::mem::replace(&mut asked[i], true), "twice in one look");
                    tries += 1;
                    if rnd(3) == 0 {
                        r.settled(pane);
                        last[i] = None;
                        taken = (taken + need).min(LIMIT);
                        had += 1;
                    } else {
                        last[i] = Some((need, Some(f)));
                        // Another program gives back or takes meanwhile.
                        taken = (taken + rnd(11)).saturating_sub(rnd(11)).min(LIMIT);
                    }
                }
            }
            // Pixels go, and their memory is free a while after.
            r.holds(0, now);
            let free_at = now + rnd(600) * MS;
            let mut looks = 0;
            while let Some(t) = r.soon() {
                now = now.max(t);
                looks += 1;
                assert!(looks <= LOOKS);
                if now >= free_at {
                    (taken, above) = (0, LIMIT);
                }
                while let Some((pane, _)) = r.look(says(taken, above), now) {
                    last[pane as usize] = None;
                    r.settled(pane);
                    if !r.due(now) {
                        break;
                    }
                }
            }
            for (need, before) in last.into_iter().flatten() {
                let all_free = before == Some(says(0, LIMIT));
                assert!(all_free || need > LIMIT, "a tile waits that there is room for");
            }
            quiet += 1;
        }
        assert!(tries > 1_000 && had > 300 && quiet == 400, "{tries} {had} {quiet}");
    }

    #[test]
    fn a_look_falls_on_the_moment_to_tell() {
        let mut r = Relief::new();
        r.refused(7, 'a', 30, 0);
        let mut told = None;
        while let Some(t) = r.soon() {
            look(&mut r, 90, t);
            if r.tell(t).is_some() {
                told = Some(t);
            }
        }
        assert_eq!(told, Some(TELL_NS));
    }
}
