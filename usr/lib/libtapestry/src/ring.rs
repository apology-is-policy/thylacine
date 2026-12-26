// ring -- the event set's slot bookkeeping, syscall-free: everything an
// `EventRing` decides that a host test can drive without a compositor (a
// synthetic completion, a table rebuild, a full queue). `lib.rs`'s
// `RingCore` owns the Loom + the session and calls in here; the routing
// invariants live here, under test: a completion lands only in the slot AND
// generation it was armed for; a retiring slot frees on ANY completion and
// is never re-armed; EOF or an error ends a stream for good, except a
// refusal that never reached the server, which is asked again after a
// back-off; a full queue stops arming; the table index is the slot index.

use alloc::vec::Vec;

use crate::{
    Event, PopFirst, TapError, EV_CAP, EV_REGION, MAX_RING_SURFACES, SLOT_QUEUE_CAP,
    STORAGE_SUSPEND, TEVENT_LEN, TEV_LAYOUT, TEV_STORAGE, UD_ASK, UD_EVENT,
};

pub(crate) struct Slot {
    pub(crate) used: bool,
    /// The surface dropped while a read was in flight: the slot stays taken
    /// until that read's completion (the EOF after `destroy`) frees it.
    pub(crate) retiring: bool,
    pub(crate) event_fd: i32,
    pub(crate) armed: bool,
    /// Latched when the stream ends -- EOF (the surface retired server-side)
    /// or an error (the session's death): no further read is armed.
    /// Without the latch a poll caller would re-arm through the end
    /// forever, and an errored read's inline error CQE satisfies every
    /// blocking wait at once -- a spin.
    pub(crate) closed: bool,
    /// The kernel refused the last read before it reached the server
    /// (`CQE_AGAIN`): the stream is intact, and the read is asked again
    /// once the ring has waited out its back-off (`lift_refusals`).
    pub(crate) refused: bool,
    /// Bumped per join: the tag a completion must carry to be this
    /// surface's.
    pub(crate) gen: u32,
    pub(crate) pending: Vec<Event>,
    /// The owner's last take found the queue empty, and nothing has been
    /// routed here since.
    pub(crate) drained: bool,
    /// An event was routed here after the owner drained it, and no take has
    /// run since: the owner's pass already passed this slot by.
    pub(crate) late: bool,
}

pub(crate) fn new_slots() -> Vec<Slot> {
    let mut slots = Vec::with_capacity(MAX_RING_SURFACES);
    for _ in 0..MAX_RING_SURFACES {
        slots.push(Slot {
            used: false,
            retiring: false,
            event_fd: -1,
            armed: false,
            closed: false,
            refused: false,
            gen: 0,
            pending: Vec::new(),
            drained: false,
            late: false,
        });
    }
    slots
}

/// The completion tag: the slot in bits 40.., its generation in bits
/// 8..40, the op class in the low byte.
pub(crate) fn ud(slot: usize, gen: u32) -> u64 {
    ((slot as u64) << 40) | ((gen as u64) << 8) | UD_EVENT
}

/// The completion tag of the `n`th question about the session itself.
pub(crate) fn ud_ask(n: u32) -> u64 {
    ((n as u64) << 8) | UD_ASK
}

/// Take a free slot for `event_fd` (the caller then rebuilds the table).
pub(crate) fn join(slots: &mut [Slot], event_fd: i32) -> Result<u16, TapError> {
    let i = slots.iter().position(|s| !s.used).ok_or(TapError::Full)?;
    let s = &mut slots[i];
    s.used = true;
    s.retiring = false;
    s.event_fd = event_fd;
    s.armed = false;
    s.closed = false;
    s.refused = false;
    s.gen = s.gen.wrapping_add(1);
    s.pending.clear();
    s.drained = false;
    s.late = false;
    Ok(i as u16)
}

/// A surface is going: the slot frees now, or when the read in flight on
/// it completes. True when the slot was live (the caller rebuilds the
/// table).
pub(crate) fn leave(slots: &mut [Slot], slot: u16) -> bool {
    let i = slot as usize;
    if i >= slots.len() || !slots[i].used {
        return false;
    }
    let s = &mut slots[i];
    s.pending.clear();
    s.drained = false;
    s.late = false;
    if s.armed {
        s.retiring = true;
    } else {
        s.used = false;
    }
    true
}

/// The registered-handle table: index == slot index -- a live slot's event
/// fid, `placeholder` everywhere else (free, retiring, or left) -- and one
/// more `placeholder` past the slots, for the ring's own questions, which no
/// surface ever takes.
pub(crate) fn table(slots: &[Slot], placeholder: i32) -> Vec<i32> {
    slots
        .iter()
        .map(|s| {
            if s.used && !s.retiring {
                s.event_fd
            } else {
                placeholder
            }
        })
        .chain(core::iter::once(placeholder))
        .collect()
}

/// Whether a read belongs on this slot now: live, idle, its stream open,
/// no refusal's back-off pending, its queue below the cap (a full queue
/// leaves its events with the compositor, whose own cap then retires a
/// consumer that never polls).
pub(crate) fn arm_wanted(s: &Slot) -> bool {
    s.used && !s.retiring && !s.armed && !s.closed && !s.refused
        && s.pending.len() < SLOT_QUEUE_CAP
}

pub(crate) fn any_armed(slots: &[Slot]) -> bool {
    slots.iter().any(|s| s.armed)
}

/// A read the kernel refused before it reached the server: no free tag, no
/// async room, or a full send ring (kernel/9p_client.c,
/// `p9_client_submit_async`: "the session is intact"). The stream survives
/// it; the read is asked again.
pub(crate) const CQE_AGAIN: i32 = -11;

/// The longest back-off before a refused read is asked again. Only the
/// server's progress clears the shortage, so asking at once would spin while
/// it lasts; two frames at most leave a backed-up compositor's events late,
/// never lost.
pub(crate) const REFUSAL_BACKOFF_MAX_MS: u32 = 32;

/// Lift every refusal, so the refused reads are armed again. True when
/// there was one; the caller waits the back-off before it arms them.
pub(crate) fn lift_refusals(slots: &mut [Slot]) -> bool {
    let mut any = false;
    for s in slots.iter_mut() {
        any |= core::mem::take(&mut s.refused);
    }
    any
}

/// Pumps in a row that reaped only refusals, after one that reaped `routed`
/// completions, `refused` of them refusals: any other completion is progress
/// and restarts the count, and an empty reap learns nothing.
pub(crate) fn refusal_streak(prev: u32, routed: u32, refused: u32) -> u32 {
    if refused == 0 {
        if routed == 0 { prev } else { 0 }
    } else if routed > refused {
        1
    } else {
        prev.saturating_add(1)
    }
}

/// The back-off before refused reads are asked again: 1 ms after the first
/// refusal, doubling while only refusals come back, capped.
pub(crate) fn refusal_backoff_ms(streak: u32) -> u32 {
    if streak == 0 {
        return 0;
    }
    (1u32 << (streak - 1).min(16)).min(REFUSAL_BACKOFF_MAX_MS)
}

/// The kernel's device-gone completion (MENAGERIE.md section 10): the
/// session's server end vanished, and every read in flight on it ends with
/// this (kernel/9p_client.c `client_mark_dead_locked`, on the reader's clean
/// end-of-file). A compositor never answers it itself. It ends the session,
/// not one surface: the compositor is gone.
pub(crate) const CQE_GONE: i32 = -19;

/// Whether a completion says the compositor is gone: any event read's, on
/// whatever slot or generation, since a session dies whole and a read whose
/// slot has moved on still reports it; or the answer to the ring's own
/// question.
pub(crate) fn says_gone(user_data: u64, result: i32) -> bool {
    matches!(user_data & 0xff, UD_EVENT | UD_ASK) && result == CQE_GONE
}

/// What an ended stream reads: `Gone` once the ring has seen the compositor
/// go, else `Closed` (the compositor retired this surface alone).
pub(crate) fn ended(gone: bool) -> TapError {
    if gone { TapError::Gone } else { TapError::Closed }
}

/// A failed call's error, or `Gone` if the ring has seen the compositor go.
/// `Busy` is the compositor's own answer, `Full` this library's refusal and `NoRoom` the
/// compositor's or the kernel's, so none is asked about the ring (`gone` reaps it, and is called only
/// when its answer could change the error).
pub(crate) fn verdict(e: TapError, gone: impl FnOnce() -> bool) -> TapError {
    match e {
        TapError::Busy | TapError::Full | TapError::NoRoom => e,
        _ if gone() => TapError::Gone,
        _ => e,
    }
}

/// Route one completion: `user_data` names the slot + generation it was
/// armed for; `result` is the read's byte count, 0 at EOF, `CQE_AGAIN` on
/// a refusal, otherwise negative on an error; the bytes are in the slot's
/// region of `staging`. True when the
/// completion carried a TEV_LAYOUT -- also on a slot whose surface already
/// left, whose events are dropped: the compositor fans a session's
/// structural notice to ONE of its surfaces, whichever it picks, so the
/// ring is where the session learns of it, not the surface.
pub(crate) fn route_completion<'a>(
    slots: &mut [Slot], user_data: u64, result: i32,
    completed_bytes: impl FnOnce(core::ops::Range<usize>) -> Option<&'a [u8]>,
) -> bool {
    if user_data & 0xff != UD_EVENT {
        return false;
    }
    let i = (user_data >> 40) as usize;
    let gen = ((user_data >> 8) & 0xffff_ffff) as u32;
    if i >= slots.len() {
        return false;
    }
    let s = &mut slots[i];
    if !s.used || s.gen != gen {
        return false; // a completion for a slot that has moved on
    }
    s.armed = false;
    let region = (i as u64 * EV_REGION) as usize;
    let n = if result > 0 {
        (result as usize).min(EV_CAP)
    } else {
        0
    };
    // Only this matching completion's range is borrowed. Other surface reads
    // may still be in flight in the same backing allocation (SQPOLL).
    let d = if n == 0 { &[][..] } else {
        let Some(bytes) = completed_bytes(region..region+n) else { return false };
        if bytes.len() != n { return false; }
        bytes
    };
    let end = n;
    let g16 = |o: usize| u16::from_le_bytes([d[o], d[o + 1]]);
    let layout = end <= d.len()
        && (0..end)
            .step_by(TEVENT_LEN)
            .any(|o| o + TEVENT_LEN <= end && g16(o) == TEV_LAYOUT);
    if s.retiring {
        // The dropped surface's last read completed (the EOF after its
        // `destroy`, or an error): the slot may be re-minted now.
        s.used = false;
        s.retiring = false;
        return layout;
    }
    if result == CQE_AGAIN {
        s.refused = true;
        return false;
    }
    if result <= 0 {
        s.closed = true;
        return false;
    }
    if end > d.len() {
        return false;
    }
    let mut off = 0;
    if TEVENT_LEN <= end {
        if s.drained {
            s.late = true;
        }
        s.drained = false;
    }
    while off + TEVENT_LEN <= end {
        let g32 = |o: usize| u32::from_le_bytes([d[o], d[o + 1], d[o + 2], d[o + 3]]);
        let g64 = |o: usize| {
            let mut b = [0u8; 8];
            b.copy_from_slice(&d[o..o + 8]);
            u64::from_le_bytes(b)
        };
        s.pending.push(Event {
            kind: g16(off),
            code: g16(off + 2),
            value: g32(off + 4),
            rune: g32(off + 8),
            mods: g16(off + 12),
            flags: g16(off + 14),
            tick: g64(off + 16),
        });
        off += TEVENT_LEN;
    }
    layout
}

// Host fixtures own their entire synthetic staging buffer. The production
// path must use the lazy range callback above, never a whole-buffer reference.
#[cfg(test)]
fn route(slots: &mut [Slot], staging: &[u8], user_data: u64, result: i32) -> bool {
    route_completion(slots, user_data, result, |range| staging.get(range))
}

/// The next queued event for `slot`; once the backlog is drained,
/// `Err(Closed)` if its stream has ended, and `Err(Gone)` if the ring has
/// seen the compositor go (`gone`), whether or not this slot's own read has
/// ended yet.
pub(crate) fn take_event(
    slots: &mut [Slot], slot: u16, gone: bool,
) -> Result<Option<Event>, TapError> {
    let s = match slots.get_mut(slot as usize) {
        Some(s) => s,
        None => return Err(ended(gone)),
    };
    if s.pending.is_empty() && (s.closed || gone) {
        return Err(ended(gone));
    }
    let ev = s.pending.pop_first();
    if ev.is_some() {
        s.drained = false;
        s.late = false;
    } else {
        s.drained = true;
    }
    Ok(ev)
}

/// The first queued offer to give `slot`'s pixels back, ahead of the events
/// before it, whose order stands. The compositor judges an offer by its token,
/// so one answered early says nothing new.
pub(crate) fn take_suspend(slots: &mut [Slot], slot: u16) -> Option<Event> {
    let s = slots.get_mut(slot as usize)?;
    let i = s
        .pending
        .iter()
        .position(|e| e.kind == TEV_STORAGE && e.code == STORAGE_SUSPEND)?;
    Some(s.pending.remove(i))
}

/// Whether some live slot holds an event routed after its owner drained it
/// (one surface's poll reaps the whole ring, so a later pump can file an
/// event for a surface the pass already serviced, and the ring fd no longer
/// shows it). Clears every mark: a slot whose owner ignores it costs one
/// extra pass, never a spin -- routing into an undrained slot marks nothing.
pub(crate) fn take_stranded(slots: &mut [Slot]) -> bool {
    let mut any = false;
    for s in slots.iter_mut() {
        if s.late {
            any |= s.used && !s.pending.is_empty();
            s.late = false;
        }
    }
    any
}

#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec;

    /// A staging buffer with `count` records (kind = 1 + k, tick = k) at
    /// `slot`'s region; returns the byte count the kernel would report.
    fn stage(staging: &mut [u8], slot: usize, count: usize) -> i32 {
        let base = slot * EV_REGION as usize;
        for k in 0..count {
            let o = base + k * TEVENT_LEN;
            staging[o..o + 2].copy_from_slice(&((1 + k) as u16).to_le_bytes());
            staging[o + 2..o + 4].copy_from_slice(&0x2au16.to_le_bytes());
            staging[o + 4..o + 8].copy_from_slice(&1u32.to_le_bytes());
            staging[o + 8..o + 12].copy_from_slice(&0u32.to_le_bytes());
            staging[o + 12..o + 14].copy_from_slice(&0u16.to_le_bytes());
            staging[o + 14..o + 16].copy_from_slice(&0u16.to_le_bytes());
            staging[o + 16..o + 24].copy_from_slice(&(k as u64).to_le_bytes());
        }
        (count * TEVENT_LEN) as i32
    }

    fn buf() -> Vec<u8> {
        vec![0u8; MAX_RING_SURFACES * EV_REGION as usize]
    }

    /// Arm as `arm_all` would (the Loom submit is the only part left out).
    fn arm(slots: &mut [Slot], i: usize) {
        assert!(arm_wanted(&slots[i]));
        slots[i].armed = true;
    }

    #[test]
    fn an_error_completion_ends_the_stream_and_is_never_re_armed() {
        // The H-3c-2 round F1: a dead compositor posts an error; before the
        // fix the slot was re-armed forever and every blocking wait returned
        // at once. (A refusal is not an end: see CQE_AGAIN below.)
        let mut s = new_slots();
        let st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, -19);
        assert!(s[i].closed);
        assert!(!s[i].armed);
        assert!(!arm_wanted(&s[i]));
        assert!(!any_armed(&s));
        assert!(matches!(
            take_event(&mut s, i as u16, false),
            Err(TapError::Closed)
        ));
    }

    #[test]
    fn eof_ends_the_stream_after_the_backlog_drains() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let n = stage(&mut st, i, 2);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, 0);
        assert!(s[i].closed);
        let a = take_event(&mut s, i as u16, false).unwrap().unwrap();
        let b = take_event(&mut s, i as u16, false).unwrap().unwrap();
        assert_eq!((a.kind, a.tick), (1, 0));
        assert_eq!((b.kind, b.tick), (2, 1));
        assert!(matches!(
            take_event(&mut s, i as u16, false),
            Err(TapError::Closed)
        ));
    }

    #[test]
    fn a_completion_for_an_older_generation_is_dropped() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        let old = s[i].gen;
        assert!(leave(&mut s, i as u16)); // unarmed: freed at once
        assert!(!s[i].used);
        let j = join(&mut s, 11).unwrap() as usize;
        assert_eq!(i, j);
        assert_eq!(s[i].gen, old.wrapping_add(1));
        let n = stage(&mut st, i, 1);
        route(&mut s, &st, ud(i, old), n);
        assert!(s[i].pending.is_empty());
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        assert_eq!(s[i].pending.len(), 1);
    }

    #[test]
    fn a_retiring_slot_frees_on_any_completion_and_drops_its_data() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        assert!(leave(&mut s, i as u16));
        assert!(s[i].used && s[i].retiring);
        assert!(!arm_wanted(&s[i]));
        assert!(any_armed(&s)); // the read in flight still counts
        assert!(matches!(join(&mut s, 12), Ok(1))); // the slot is not reused yet
        let n = stage(&mut st, i, 3);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        assert!(!s[i].used && !s[i].retiring && !s[i].armed);
        assert!(s[i].pending.is_empty());
        assert!(matches!(join(&mut s, 13), Ok(0))); // now it is
    }

    /// Stage one record per kind at `slot`'s region; the byte count.
    fn stage_kinds(staging: &mut [u8], slot: usize, kinds: &[u16]) -> i32 {
        let base = slot * EV_REGION as usize;
        for (k, &kind) in kinds.iter().enumerate() {
            let o = base + k * TEVENT_LEN;
            staging[o..o + TEVENT_LEN].fill(0);
            staging[o..o + 2].copy_from_slice(&kind.to_le_bytes());
        }
        (kinds.len() * TEVENT_LEN) as i32
    }

    /// The compositor fans a session's TEV_LAYOUT to one of its surfaces --
    /// its lowest slot, a chrome as often as a tile -- so `route` reports one
    /// wherever it lands in a batch, and also in the last read of a surface
    /// its owner already dropped (whose events go nowhere).
    ///
    /// SABOTAGE: return false from the retiring arm, or scan only a batch's
    /// first record, and an assertion below fails.
    #[test]
    fn a_layout_notice_is_reported_wherever_it_rides() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let n = stage_kinds(&mut st, i, &[1, TEV_LAYOUT, 3]);
        let t = ud(i, s[i].gen);
        assert!(route(&mut s, &st, t, n), "second of three");
        assert_eq!(s[i].pending.len(), 3, "the batch is queued as before");
        arm(&mut s, i);
        let n = stage_kinds(&mut st, i, &[1, 3]);
        let t = ud(i, s[i].gen);
        assert!(!route(&mut s, &st, t, n), "no notice, no report");
        // Dropped with a read in flight: the read's events go nowhere, but
        // the notice among them is still the session's.
        arm(&mut s, i);
        assert!(leave(&mut s, i as u16));
        let n = stage_kinds(&mut st, i, &[TEV_LAYOUT]);
        let t = ud(i, s[i].gen);
        assert!(route(&mut s, &st, t, n), "a dropped surface's last read");
        assert!(!s[i].used && s[i].pending.is_empty());
        // Neither an EOF nor a stale generation carries one.
        let j = join(&mut s, 11).unwrap() as usize;
        arm(&mut s, j);
        let t = ud(j, s[j].gen);
        assert!(!route(&mut s, &st, t, 0), "EOF");
        let k = join(&mut s, 12).unwrap() as usize;
        let n = stage_kinds(&mut st, k, &[TEV_LAYOUT]);
        let stale = ud(k, s[k].gen.wrapping_sub(1));
        assert!(!route(&mut s, &st, stale, n), "a stale generation");
    }

    #[test]
    fn the_table_index_is_the_slot_index() {
        // The H-3c-2 round F3 / SA-4: a rebuild never moves a live slot, so
        // an SQE the kernel has not consumed yet can never be re-bound to
        // another surface's fid; a departed slot's index names the
        // placeholder.
        let mut s = new_slots();
        let ph = 7;
        assert_eq!(join(&mut s, 10).unwrap(), 0);
        assert_eq!(join(&mut s, 11).unwrap(), 1);
        assert_eq!(join(&mut s, 12).unwrap(), 2);
        let t = table(&s, ph);
        assert_eq!(t.len(), MAX_RING_SURFACES + 1);
        assert_eq!(&t[..4], &[10, 11, 12, ph]);
        assert!(leave(&mut s, 1)); // unarmed: freed
        assert_eq!(&table(&s, ph)[..4], &[10, ph, 12, ph]);
        arm(&mut s, 0);
        assert!(leave(&mut s, 0)); // armed: retiring, off the table
        assert!(s[0].used);
        assert_eq!(&table(&s, ph)[..4], &[ph, ph, 12, ph]);
        assert_eq!(join(&mut s, 13).unwrap(), 1); // the free slot, never the retiring one
        assert_eq!(&table(&s, ph)[..4], &[ph, 13, 12, ph]);
    }

    #[test]
    fn a_full_queue_stops_arming_until_it_drains() {
        // The H-3c-2 round F4: a surface its owner never polls must not
        // grow without bound client-side; the compositor's own cap takes
        // over once the ring stops reading for it.
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        let n = stage(&mut st, i, 4);
        while s[i].pending.len() < SLOT_QUEUE_CAP {
            arm(&mut s, i);
            let t = ud(i, s[i].gen);
            route(&mut s, &st, t, n);
        }
        assert_eq!(s[i].pending.len(), SLOT_QUEUE_CAP);
        assert!(!arm_wanted(&s[i]));
        assert!(!s[i].closed);
        take_event(&mut s, i as u16, false).unwrap().unwrap();
        assert!(arm_wanted(&s[i]));
    }

    #[test]
    fn a_suspend_offer_is_taken_ahead_of_a_size_offer_and_nothing_else_moves() {
        // A tile whose workspace was left has both queued, the size first: in
        // that order it would map pixels at a size nobody sees, only to give
        // them back.
        let mut s = new_slots();
        let i = join(&mut s, 10).unwrap();
        let ev = |kind, code| Event { kind, code, value: 0, rune: 0, mods: 0, flags: 0, tick: 0 };
        let of = |s: &[Slot]| s[i as usize].pending.iter().map(|e| (e.kind, e.code)).collect::<Vec<_>>();
        s[i as usize].pending = vec![
            ev(crate::TEV_CONFIGURE, 7),
            ev(TEV_STORAGE, crate::STORAGE_RESUME),
            ev(crate::TEV_KEY, 1),
            ev(TEV_STORAGE, STORAGE_SUSPEND),
            ev(crate::TEV_KEY, 2),
        ];
        let got = take_suspend(&mut s, i).unwrap();
        assert_eq!((got.kind, got.code), (TEV_STORAGE, STORAGE_SUSPEND));
        let rest = vec![
            (crate::TEV_CONFIGURE, 7),
            (TEV_STORAGE, crate::STORAGE_RESUME),
            (crate::TEV_KEY, 1),
            (crate::TEV_KEY, 2),
        ];
        assert_eq!(of(&s), rest, "the rest keep their order");
        assert!(take_suspend(&mut s, i).is_none(), "a resume offer waits its turn");
        assert_eq!(of(&s), rest);
        assert!(take_suspend(&mut s, MAX_RING_SURFACES as u16).is_none());
    }

    #[test]
    fn route_takes_whole_records_only_and_clamps_the_count() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        let n = stage(&mut st, i, 2);
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n + 5); // a partial third record
        assert_eq!(s[i].pending.len(), 2);
        s[i].pending.clear();
        stage(&mut st, i, 4);
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, 1000); // past EV_CAP: clamped to 4
        assert_eq!(s[i].pending.len(), EV_CAP / TEVENT_LEN);
        assert_eq!(s[i].pending[3].tick, 3);
    }

    #[test]
    fn a_foreign_tag_or_slot_is_ignored() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        let n = stage(&mut st, i, 1);
        arm(&mut s, i);
        let g = s[i].gen;
        route(&mut s, &st, ud(i, g) & !0xff, n); // not an event op
        route(&mut s, &st, ud(MAX_RING_SURFACES, g), n); // no such slot
        route(&mut s, &st, ud(i + 1, 0), n); // an unused slot
        assert!(s[i].pending.is_empty() && s[i].armed);
    }

    #[test]
    fn join_refuses_past_the_bound() {
        let mut s = new_slots();
        for k in 0..MAX_RING_SURFACES {
            assert_eq!(join(&mut s, k as i32).unwrap() as usize, k);
        }
        assert!(matches!(join(&mut s, 99), Err(TapError::Full)));
    }

    #[test]
    fn completion_borrows_only_its_region_after_identity_check() {
        let mut slots=new_slots();
        let a=join(&mut slots, 11).unwrap() as usize;
        let b=join(&mut slots, 12).unwrap() as usize;
        arm(&mut slots,a); arm(&mut slots,b);
        let tag=ud(b,slots[b].gen);
        assert!(!route_completion(&mut slots,tag+256,24, |_| panic!("stale borrowed bytes")));
        let bytes=[0u8;24];
        let mut called=false;
        route_completion(&mut slots,tag,24,|range| {
            assert_eq!(range,b*EV_REGION as usize..b*EV_REGION as usize+24);
            called=true; Some(&bytes)
        });
        assert!(called); assert!(slots[a].armed); assert!(!slots[b].armed);
        route_completion(&mut slots,ud(a,1),-1,|_| panic!("error borrowed bytes"));
    }

    /// One surface's poll reaps the whole ring. An event filed for a surface
    /// whose owner already drained it this pass is stranded (the ring fd no
    /// longer shows it) and must be reported before the owner blocks.
    #[test]
    fn an_event_routed_into_a_drained_slot_is_stranded_until_taken() {
        let mut s = new_slots();
        let mut st = buf();
        let a = join(&mut s, 10).unwrap() as usize;
        let b = join(&mut s, 11).unwrap() as usize;
        // b's owner drains it (empty); then a's poll reaps b's completion.
        assert!(take_event(&mut s, b as u16, false).unwrap().is_none());
        arm(&mut s, b);
        let n = stage(&mut st, b, 1);
        let t = ud(b, s[b].gen);
        route(&mut s, &st, t, n);
        assert!(take_stranded(&mut s), "filed after b's owner passed it by");
        assert!(!take_stranded(&mut s), "reported once: the mark clears");
        // The owner's next pass takes it; nothing is stranded.
        assert!(take_event(&mut s, b as u16, false).unwrap().is_some());
        assert!(!take_stranded(&mut s));
        // Taken before the check: the mark is gone, no pass is owed.
        assert!(take_event(&mut s, b as u16, false).unwrap().is_none());
        arm(&mut s, b);
        let t = ud(b, s[b].gen);
        route(&mut s, &st, t, n);
        assert!(take_event(&mut s, b as u16, false).unwrap().is_some());
        assert!(!take_stranded(&mut s), "the owner took it in the same pass");
        // Two filed late, the owner takes one and stops on purpose: a take
        // ran since, so the owner is servicing the slot -- no pass is owed.
        assert!(take_event(&mut s, b as u16, false).unwrap().is_none());
        arm(&mut s, b);
        let n2 = stage(&mut st, b, 2);
        let t = ud(b, s[b].gen);
        route(&mut s, &st, t, n2);
        assert!(take_event(&mut s, b as u16, false).unwrap().is_some());
        assert!(!take_stranded(&mut s), "a take since the route clears the mark");
        let _ = a;
    }

    /// A slot its owner never drains (or has not reached yet) is never
    /// reported, however much is routed into it: no spin on an ignored
    /// surface. And a reported-but-ignored slot is reported only once.
    #[test]
    fn an_undrained_slot_is_never_stranded_and_an_ignored_one_only_once() {
        let mut s = new_slots();
        let mut st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        let n = stage(&mut st, i, 2);
        for _ in 0..3 {
            arm(&mut s, i);
            let t = ud(i, s[i].gen);
            route(&mut s, &st, t, n);
            assert!(!take_stranded(&mut s), "never drained: nothing to strand");
        }
        // Drain fully, route once, then ignore it.
        while take_event(&mut s, i as u16, false).unwrap().is_some() {}
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        assert!(take_stranded(&mut s));
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        assert!(!take_stranded(&mut s), "still unread: routing marks only a drained slot");
        // An EOF or an error routes no event and strands nothing.
        while take_event(&mut s, i as u16, false).unwrap().is_some() {}
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, 0);
        assert!(!take_stranded(&mut s));
        // A slot that leaves takes its marks with it.
        let j = join(&mut s, 12).unwrap() as usize;
        assert!(take_event(&mut s, j as u16, false).unwrap().is_none());
        arm(&mut s, j);
        let nj = stage(&mut st, j, 1);
        let t = ud(j, s[j].gen);
        route(&mut s, &st, t, nj);
        leave(&mut s, j as u16);
        assert!(!take_stranded(&mut s), "a gone surface owes no pass");
    }

    #[test]
    fn a_device_gone_completion_ends_every_stream_as_gone_after_its_backlog() {
        // The kernel ends every read in flight on a session whose server end
        // vanished with -ENODEV (MENAGERIE 10): the compositor is gone, and
        // every surface on the ring with it, not only the one whose read
        // reported it.
        let mut s = new_slots();
        let mut st = buf();
        let a = join(&mut s, 10).unwrap() as usize;
        let b = join(&mut s, 11).unwrap() as usize;
        arm(&mut s, b);
        let n = stage(&mut st, b, 2);
        let t = ud(b, s[b].gen);
        route(&mut s, &st, t, n);
        arm(&mut s, a);
        let t = ud(a, s[a].gen);
        assert!(says_gone(t, CQE_GONE));
        route(&mut s, &st, t, CQE_GONE);
        assert!(matches!(take_event(&mut s, a as u16, true), Err(TapError::Gone)));
        // b's backlog from before the death drains first; then b reads Gone
        // too, though no read of its own has ended.
        assert!(take_event(&mut s, b as u16, true).unwrap().is_some());
        assert!(take_event(&mut s, b as u16, true).unwrap().is_some());
        assert!(!s[b].closed);
        assert!(matches!(take_event(&mut s, b as u16, true), Err(TapError::Gone)));
    }

    #[test]
    fn only_the_device_gone_completion_says_gone() {
        let t = ud(3, 7);
        assert!(says_gone(ud(5, 99), CQE_GONE), "whatever slot or generation it names");
        for r in [0, -5, CQE_AGAIN, -22, 16] {
            assert!(!says_gone(t, r), "result {r} is not the compositor's death");
        }
        assert!(!says_gone((3u64 << 40) | (7 << 8) | 0x7, CQE_GONE), "no read of this ring's");
        assert!(says_gone(ud_ask(4), CQE_GONE), "the answer to the ring's question");
        assert!(!says_gone(ud_ask(4), 16) && !says_gone(ud_ask(4), CQE_AGAIN), "a live session's answer");
        // A surface the compositor retired reads Closed while it lives.
        let mut s = new_slots();
        let st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, 0);
        assert!(matches!(take_event(&mut s, i as u16, false), Err(TapError::Closed)));
        assert!(matches!(ended(false), TapError::Closed));
        assert!(matches!(ended(true), TapError::Gone));
    }

    #[test]
    fn the_rings_own_question_has_an_entry_no_surface_takes() {
        let mut s = new_slots();
        assert_eq!(table(&s, 99), vec![99; MAX_RING_SURFACES + 1]);
        for i in 0..MAX_RING_SURFACES {
            join(&mut s, i as i32).unwrap();
        }
        assert!(matches!(join(&mut s, 7), Err(TapError::Full)));
        let t = table(&s, 99);
        assert_eq!((t.len(), t[MAX_RING_SURFACES]), (MAX_RING_SURFACES + 1, 99));
        assert!(!t[..MAX_RING_SURFACES].contains(&99));
        // Its answer is routed to no surface, and never read as an event.
        let st = buf();
        assert!(!route(&mut s, &st, ud_ask(0), 24));
        assert!(!route(&mut s, &st, ud_ask(u32::MAX), CQE_GONE));
        assert!(s.iter().all(|s| s.pending.is_empty() && !s.closed));
        assert_ne!(ud_ask(0), 0);
    }

    #[test]
    fn a_failure_on_a_gone_ring_reads_gone_unless_the_compositor_answered_it() {
        let lost = [
            TapError::Present, TapError::Protocol, TapError::Create, TapError::Map,
            TapError::Closed, TapError::Loom,
        ];
        for e in lost {
            assert!(matches!(verdict(e, || true), TapError::Gone));
        }
        assert!(matches!(verdict(TapError::Present, || false), TapError::Present));
        assert!(matches!(verdict(TapError::Busy, || true), TapError::Busy));
        assert!(matches!(verdict(TapError::Full, || true), TapError::Full));
        assert!(matches!(verdict(TapError::NoRoom, || true), TapError::NoRoom));
        let mut asked = false;
        let _ = verdict(TapError::Busy, || {
            asked = true;
            true
        });
        assert!(!asked, "a live answer does not reap the ring");
    }

    #[test]
    fn a_refused_read_keeps_its_stream_and_is_asked_again_once_lifted() {
        // The kernel refuses an async read it could not send (no free tag,
        // no async room, a full send ring) with -EAGAIN and a live session.
        // Ending the stream there told the client a live surface had been
        // retired; asking again at once would spin while the shortage lasts.
        let mut s = new_slots();
        let st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, CQE_AGAIN);
        assert!(!s[i].closed, "a refusal is not the end of the stream");
        assert!(s[i].refused && !s[i].armed);
        assert!(!arm_wanted(&s[i]), "not asked again before the back-off");
        assert!(matches!(take_event(&mut s, i as u16, false), Ok(None)));
        assert!(lift_refusals(&mut s));
        assert!(!s[i].refused);
        assert!(arm_wanted(&s[i]), "asked again once lifted");
        assert!(!lift_refusals(&mut s), "nothing left to lift");
        // The next read carries on the stream.
        arm(&mut s, i);
        let mut st = buf();
        let n = stage(&mut st, i, 1);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, n);
        assert!(take_event(&mut s, i as u16, false).unwrap().is_some());
    }

    #[test]
    fn a_retiring_slot_frees_on_a_refusal_too() {
        let mut s = new_slots();
        let st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        assert!(leave(&mut s, i as u16));
        route(&mut s, &st, t, CQE_AGAIN);
        assert!(!s[i].used && !s[i].retiring && !s[i].refused);
    }

    #[test]
    fn a_slot_joined_again_carries_no_old_refusal() {
        let mut s = new_slots();
        let st = buf();
        let i = join(&mut s, 10).unwrap() as usize;
        arm(&mut s, i);
        let t = ud(i, s[i].gen);
        route(&mut s, &st, t, CQE_AGAIN);
        assert!(leave(&mut s, i as u16));
        assert_eq!(join(&mut s, 11).unwrap() as usize, i);
        assert!(!s[i].refused);
        assert!(arm_wanted(&s[i]));
    }

    #[test]
    fn the_back_off_grows_while_only_refusals_come_back_and_restarts_on_progress() {
        assert_eq!(refusal_backoff_ms(0), 0);
        let mut last = 0;
        for k in 1..40 {
            let ms = refusal_backoff_ms(k);
            assert!(ms >= 1 && ms >= last && ms <= REFUSAL_BACKOFF_MAX_MS);
            last = ms;
        }
        assert_eq!(refusal_backoff_ms(1), 1);
        assert_eq!(refusal_backoff_ms(2), 2);
        assert_eq!(last, REFUSAL_BACKOFF_MAX_MS);
        let mut k = 0;
        for _ in 0..3 {
            k = refusal_streak(k, 2, 2);
        }
        assert_eq!(k, 3);
        assert_eq!(refusal_streak(k, 0, 0), 3, "an empty reap learns nothing");
        assert_eq!(refusal_streak(k, 3, 1), 1, "progress restarts the count");
        assert_eq!(refusal_streak(k, 2, 0), 0);
        assert_eq!(refusal_streak(u32::MAX, 1, 1), u32::MAX);
    }
}
