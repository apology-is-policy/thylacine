//! From a compositor's death to its successor's first accepted bind
//! (COMPOSITOR-SUPERVISION.md section 4): what a pass of the serve loop asks of
//! the device next, and what each answer means. Everything it touches is behind
//! `Glass`, so a scripted device can drive it on the host.
use crate::gpu_api::Met;
/// Answered refusals of the neutral field before scanout 0 is disabled instead.
pub const FIELD_REFUSALS: u8 = 3;
/// How long after the death a new compositor's connection is held rather than
/// refused. While one is held the kernel names a living compositor, which cannot
/// answer the secure attention key; a gap this long waits on the device, and a
/// refused start is tried again uncounted.
pub const HOLD_MS: u64 = 2000;
/// A command whose deadline passed, by the stall it began.
#[derive(Clone, Copy)]
struct Late { asked: Next, stall: u32, generation: u64 }
#[derive(Default)]
pub struct Gap {
    /// Answered refusals of the neutral field so far.
    field_refusals: u8,
    /// The device accepted a bind of the field.
    field_bound: bool,
    /// It answered the flush that puts the bound field on the glass.
    field_flushed: bool,
    /// The disable that stands in for a refused field was refused too.
    off_refused: bool,
    /// Hiding the gone compositor's pointer was refused.
    pointer_refused: bool,
    /// What a stall took the answer of.
    late: Option<Late>,
    began_ms: u64,
    /// The objects the gone compositor held when its death was seen.
    pub objects: usize,
    /// Its objects are all retired or set aside, and the owner is reset.
    pub retired: bool,
    /// The retire was said to be stuck.
    pub stuck_said: bool,
}
/// The device, the screen and the seat as a pass finds them.
#[derive(Clone, Copy)]
pub struct Seen {
    pub dead: bool,
    /// A command would reach the device (`Gpu::takes_commands`).
    pub takes_commands: bool,
    /// The image holds the field (`Screen::field_ready`).
    pub field_ready: bool,
    /// The display may name the field (`Screen::field_shown`).
    pub field_shown: bool,
    /// No client frame is presented.
    pub off_frame: bool,
    /// The gone compositor's pointer may be on the glass, and the cursor lane
    /// takes a command.
    pub pointer: bool,
    /// The seat's generation: it moves with every episode.
    pub generation: u64,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Next {
    /// Nothing to ask in this pass.
    Wait,
    /// Upload the neutral field.
    Upload,
    /// Bind it to scanout 0.
    Bind,
    /// Have the display show it.
    Flush,
    /// Disable scanout 0 in the field's stead.
    Off,
    /// Hide the pointer the gone compositor left: clear pixels go up by the engine,
    /// then two commands by a lane of the pointer's own.
    Pointer,
    /// One step of the retire: the caller's.
    Retire,
}
/// What a pass asks and is answered through.
pub trait Glass {
    fn seen(&self) -> Seen;
    /// Stalls begun since boot.
    fn stalls(&self) -> u32;
    /// What the device answered the command that began `stall` (`Gpu::late_answer`).
    fn late_answer(&mut self, stall: u32) -> Option<bool>;
    /// One command to the device.
    fn ask(&mut self, next: Next) -> Result<(), Met>;
    /// `asked` was answered, `None` for accepted; `late`, after its deadline. The
    /// answer is that of the command the stall began at: for the pointer, its pixels.
    fn answered(&mut self, asked: Next, failed: Option<Met>, late: bool);
}
impl Gap {
    pub fn new(objects: usize, now_ms: u64) -> Self { Self { objects, began_ms: now_ms, ..Self::default() } }
    /// Whether a new compositor's connection is held for the retire's end.
    pub fn holds(&self, now_ms: u64) -> bool { !self.retired && now_ms.saturating_sub(self.began_ms) < HOLD_MS }
    fn next(&self, seen: Seen) -> Next {
        let retire = if self.retired { Next::Wait } else { Next::Retire };
        if seen.dead { return retire; }
        // A command met by an outstanding one is refused before it is staged: that
        // is no answer of the device's, so nothing is asked until the chain ends.
        if !seen.takes_commands { return Next::Wait; }
        // `field_shown` alone is not enough: it holds from the bind's first command,
        // and a stall may have taken that bind's answer.
        if !(self.field_bound && seen.field_shown) && self.field_refusals < FIELD_REFUSALS {
            return if seen.field_ready { Next::Bind } else { Next::Upload };
        }
        // A step of its own: the bind also frees what waited for it, and a stall
        // there would take a flush sent after it in the same pass.
        if self.field_bound && seen.field_shown && !self.field_flushed { return Next::Flush; }
        // Not while a disable still asked for may yet take scanout 0 off the frame.
        if !seen.off_frame && !self.off_refused { return Next::Off; }
        // Its lane is never waited for: the plane shows Lictor's own image, so a busy
        // one holds no retire back.
        if seen.pointer && !self.pointer_refused { return Next::Pointer; }
        retire
    }
    /// One pass: a late answer, or one command and its answer. Says which command.
    pub fn pass(&mut self, glass: &mut impl Glass) -> Next {
        let seen = glass.seen();
        // A chain that has retired ran, however late, and is not asked again: a
        // device that is late every time would hold the gap here for good. An
        // episode since then took scanout 0 and the image for itself.
        let late = if seen.dead || !seen.takes_commands { None } else { self.late.take() };
        let late = late.filter(|l| l.generation == seen.generation)
            .and_then(|l| Some((l.asked, glass.late_answer(l.stall)?)));
        let (asked, failed) = match late {
            Some((asked, ran)) => (asked, (!ran).then_some(Met::Refused)),
            None => {
                let next = self.next(seen);
                if matches!(next, Next::Wait | Next::Retire) { return next; }
                let stalls = glass.stalls();
                let failed = glass.ask(next).err();
                // A stall of the pointer's lane is counted nowhere here, and the
                // pointer is asked for again once the lane is idle.
                if failed == Some(Met::Stalled) && glass.stalls() != stalls {
                    self.late = Some(Late { asked: next, stall: glass.stalls(), generation: seen.generation });
                }
                (next, failed)
            }
        };
        match (asked, failed) {
            (Next::Bind, None) => (self.field_bound, self.field_flushed) = (true, false),
            (Next::Flush, None | Some(Met::Refused)) => self.field_flushed = true,
            (Next::Upload | Next::Bind, Some(Met::Refused)) => self.field_refusals += 1,
            (Next::Off, Some(Met::Refused)) => self.off_refused = true,
            (Next::Pointer, Some(Met::Refused)) => self.pointer_refused = true,
            _ => {}
        }
        glass.answered(asked, failed, late.is_some());
        asked
    }
    /// The retire still has a step to take in the next pass.
    pub fn retiring(&self) -> bool { !self.retired && !self.stuck_said }
}
#[cfg(test)]
mod tests {
    use super::*;
    use crate::gpu_api::{LateAnswers, RESP_OK_NODATA};
    use alloc::vec::Vec;
    #[derive(Clone, Copy, PartialEq)]
    enum Reply {
        Ok,
        Refuse,
        /// The deadline passes; the chain retires 200 passes later, accepted.
        Late,
        /// The same, refused.
        LateRefused,
        /// The same, and its answer is not kept.
        Lost,
        /// Accepted, and another command sent behind it is refused 200 passes later.
        Behind,
        /// The pointer's lane misses its deadline, and is idle 200 passes later.
        Lane,
    }
    /// The device, the screen and the seat over a script, then `rest` for good.
    struct Rig { seen: Seen, script: Vec<Reply>, rest: Reply, busy: u32, stalls: u32, answers: LateAnswers,
        /// The answer the outstanding chain will leave.
        due: Option<u32>, asked: Vec<Next>, lane_busy: u32, shown: bool,
        /// The pointer's clear pixels are up: its lane is all that is left of it.
        cleared: bool }
    impl Rig {
        fn new(script: &[Reply]) -> (Gap, Self) {
            (Gap::new(3, 0), Self { script: script.to_vec(), rest: Reply::Ok, busy: 0, stalls: 0,
                answers: LateAnswers::default(), due: None, asked: Vec::new(), lane_busy: 0, shown: false, cleared: false,
                seen: Seen { dead: false, takes_commands: true, field_ready: false, field_shown: false, off_frame: false,
                    pointer: false, generation: 1 } })
        }
        fn pass(&mut self, gap: &mut Gap) -> Next {
            if self.busy > 0 {
                self.busy -= 1;
                if self.busy == 0 { if let Some(resp) = self.due.take() { self.answers.keep(self.stalls, resp); } }
            }
            self.seen.takes_commands = self.busy == 0;
            if self.lane_busy > 0 { self.lane_busy -= 1; }
            self.seen.pointer = self.shown && self.lane_busy == 0;
            gap.pass(self)
        }
        fn until_retire(&mut self, gap: &mut Gap) -> usize {
            for n in 0..2000 { if self.pass(gap) == Next::Retire { return n; } }
            panic!("the retire never began");
        }
        /// What an episode leaves: its own pixels in the image, and the gone
        /// compositor's last frame bound again.
        fn episode(&mut self) {
            self.seen.generation += 1;
            (self.seen.field_ready, self.seen.field_shown, self.seen.off_frame) = (false, false, false);
        }
    }
    impl Glass for Rig {
        fn seen(&self) -> Seen { self.seen }
        fn stalls(&self) -> u32 { self.stalls }
        fn late_answer(&mut self, stall: u32) -> Option<bool> { self.answers.take(stall) }
        fn ask(&mut self, next: Next) -> Result<(), Met> {
            assert!(self.seen.takes_commands, "a command asked while another is outstanding");
            self.asked.push(next);
            if next == Next::Bind {
                assert!(self.seen.field_ready, "what the image holds is not the field");
                self.seen.field_shown = true;
            }
            let reply = if self.script.is_empty() { self.rest } else { self.script.remove(0) };
            if next == Next::Pointer {
                assert!(self.lane_busy == 0, "the pointer asked of a busy lane");
                if reply == Reply::Lane || (self.cleared && !matches!(reply, Reply::Ok | Reply::Refuse)) {
                    (self.cleared, self.lane_busy) = (true, 200);
                    return Err(Met::Stalled);
                }
            }
            if matches!(reply, Reply::Late | Reply::LateRefused | Reply::Lost | Reply::Behind) {
                self.busy = 200;
                self.stalls += 1;
                self.due = match reply { Reply::Late => Some(RESP_OK_NODATA), Reply::Lost => None, _ => Some(0x1200) };
            }
            match reply { Reply::Ok | Reply::Behind => Result::Ok(()), Reply::Refuse => Err(Met::Refused), _ => Err(Met::Stalled) }
        }
        fn answered(&mut self, asked: Next, failed: Option<Met>, late: bool) {
            match (asked, failed) {
                (Next::Upload, None) => self.seen.field_ready = true,
                (Next::Bind, Some(Met::Refused)) => self.seen.field_shown = false,
                (Next::Bind | Next::Off, None) => self.seen.off_frame = true,
                (Next::Pointer, None) if late => self.cleared = true,
                (Next::Pointer, None) => self.shown = false,
                _ => {}
            }
        }
    }
    use Reply::*;
    #[test]
    fn a_stall_before_the_field_costs_a_wait_and_no_refusal() {
        let (mut g, mut r) = Rig::new(&[]);
        r.busy = 200;
        assert!(r.until_retire(&mut g) >= 199);
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush]);
        assert!(r.seen.off_frame);
    }
    #[test]
    fn a_late_answer_is_taken_and_a_lost_one_asked_for_again() {
        for (script, asked) in [
            (&[Late][..], &[Next::Upload, Next::Bind, Next::Flush][..]),
            (&[Ok, Late][..], &[Next::Upload, Next::Bind, Next::Flush][..]),
            (&[Ok, Ok, Late][..], &[Next::Upload, Next::Bind, Next::Flush][..]),
            (&[Lost][..], &[Next::Upload, Next::Upload, Next::Bind, Next::Flush][..]),
            (&[Ok, Lost][..], &[Next::Upload, Next::Bind, Next::Bind, Next::Flush][..]),
            (&[Ok, Ok, Lost][..], &[Next::Upload, Next::Bind, Next::Flush, Next::Flush][..]),
        ] {
            let (mut g, mut r) = Rig::new(script);
            r.until_retire(&mut g);
            assert_eq!(r.asked, asked);
            assert!(r.seen.off_frame);
        }
    }
    #[test]
    fn a_device_late_every_time_still_lets_the_retire_begin() {
        for (rest, shown) in [(Late, false), (Late, true), (LateRefused, false), (LateRefused, true)] {
            let (mut g, mut r) = Rig::new(&[]);
            (r.rest, r.shown) = (rest, shown);
            let passes = r.until_retire(&mut g);
            assert!(passes <= 1200, "{passes} passes, the pointer shown: {shown}");
            assert_eq!(r.seen.off_frame, rest == Late);
        }
    }
    #[test]
    fn a_stall_behind_the_accepted_bind_costs_the_flush_a_wait_and_no_more() {
        let (mut g, mut r) = Rig::new(&[Ok, Behind]);
        assert!(r.until_retire(&mut g) >= 199);
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush]);
    }
    #[test]
    fn a_refused_flush_is_asked_once() {
        let (mut g, mut r) = Rig::new(&[Ok, Ok, Refuse]);
        r.until_retire(&mut g);
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush]);
    }
    #[test]
    fn three_answered_refusals_disable_the_output_instead() {
        let (mut g, mut r) = Rig::new(&[Refuse, LateRefused, Ok, Refuse]);
        r.until_retire(&mut g);
        assert_eq!(r.asked, [Next::Upload, Next::Upload, Next::Upload, Next::Bind, Next::Off]);
        assert!(r.seen.off_frame);
    }
    #[test]
    fn a_refused_disable_leaves_the_retire_to_say_it_is_stuck() {
        for (last, offs) in [(LateRefused, 1), (Lost, 2)] {
            let (mut g, mut r) = Rig::new(&[Refuse, Refuse, Refuse, last, Refuse]);
            r.until_retire(&mut g);
            assert_eq!(r.asked.iter().filter(|&&n| n == Next::Off).count(), offs);
            assert!(!r.seen.off_frame);
        }
    }
    #[test]
    fn an_episode_that_took_the_screen_gives_the_field_back() {
        let (mut g, mut r) = Rig::new(&[]);
        r.until_retire(&mut g);
        g.retired = true;
        assert_eq!(r.pass(&mut g), Next::Wait);
        r.episode();
        for next in [Next::Upload, Next::Bind, Next::Flush, Next::Wait] { assert_eq!(r.pass(&mut g), next); }
    }
    #[test]
    fn an_answer_from_before_an_episode_says_nothing_after_it() {
        for (script, first) in [(&[Late][..], Next::Upload), (&[Ok, Late][..], Next::Upload),
            (&[Ok, Ok, Late][..], Next::Upload), (&[Refuse, Refuse, Refuse, Late][..], Next::Off)] {
            let (mut g, mut r) = Rig::new(script);
            for _ in 0..10 { if r.stalls == 0 { r.pass(&mut g); } }
            assert_eq!(r.stalls, 1, "the scripted stall was never reached");
            // The chord waits for the chain; the episode then runs whole.
            while r.busy > 1 { assert_eq!(r.pass(&mut g), Next::Wait); }
            r.episode();
            let sent = r.asked.len();
            assert_eq!(r.pass(&mut g), first);
            assert_eq!(r.asked.len(), sent + 1, "nothing was sent: the answer was the old one");
            r.until_retire(&mut g);
            assert!(r.seen.off_frame);
        }
    }
    #[test]
    fn the_pointer_goes_after_the_frame_and_before_the_retire() {
        let (mut g, mut r) = Rig::new(&[]);
        r.shown = true;
        r.until_retire(&mut g);
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush, Next::Pointer]);
        assert!(!r.shown);
    }
    #[test]
    fn the_pointers_late_pixels_count_and_only_its_lane_is_left_to_ask() {
        for (last, asks) in [(Late, 2), (Lost, 2), (LateRefused, 1)] {
            let (mut g, mut r) = Rig::new(&[Ok, Ok, Ok, last]);
            r.shown = true;
            assert!(r.until_retire(&mut g) >= 199);
            assert_eq!(r.asked.iter().filter(|&&n| n == Next::Pointer).count(), asks);
            assert_eq!((r.cleared, r.shown), (last == Late, last == LateRefused));
        }
    }
    #[test]
    fn a_busy_cursor_lane_holds_no_retire_and_is_asked_once_it_is_idle() {
        let (mut g, mut r) = Rig::new(&[Ok, Ok, Ok, Lane]);
        r.shown = true;
        assert!(r.until_retire(&mut g) < 6);
        g.retired = true;
        assert_eq!(r.pass(&mut g), Next::Wait);
        for _ in 0..300 { r.pass(&mut g); }
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush, Next::Pointer, Next::Pointer]);
        assert!(!r.shown);
    }
    #[test]
    fn a_busy_lane_takes_no_other_commands_late_answer() {
        let (mut g, mut r) = Rig::new(&[Ok, Behind, Ok, Lane]);
        r.shown = true;
        r.until_retire(&mut g);
        g.retired = true;
        for _ in 0..300 { r.pass(&mut g); }
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush, Next::Pointer, Next::Pointer]);
        assert!(!r.shown);
    }
    #[test]
    fn a_refused_pointer_is_asked_once() {
        let (mut g, mut r) = Rig::new(&[Ok, Ok, Ok, Refuse]);
        r.shown = true;
        r.until_retire(&mut g);
        for _ in 0..50 { r.pass(&mut g); }
        assert_eq!(r.asked, [Next::Upload, Next::Bind, Next::Flush, Next::Pointer]);
    }
    #[test]
    fn a_dead_engine_is_asked_nothing_but_the_retires_verdict() {
        let (mut g, mut r) = Rig::new(&[]);
        r.shown = true;
        r.seen.dead = true;
        assert_eq!(r.pass(&mut g), Next::Retire);
        g.retired = true;
        assert_eq!(r.pass(&mut g), Next::Wait);
    }
    #[test]
    fn a_start_is_held_early_in_the_gap_and_not_past_it() {
        let mut g = Gap::new(3, 500);
        assert!(g.holds(500) && g.holds(500 + HOLD_MS - 1));
        assert!(!g.holds(500 + HOLD_MS));
        g.retired = true;
        assert!(!g.holds(500));
    }
}
