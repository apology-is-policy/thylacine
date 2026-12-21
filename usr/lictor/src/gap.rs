//! From a compositor's death to its successor's first accepted bind
//! (COMPOSITOR-SUPERVISION.md section 4): what a pass of the serve loop asks of
//! the device next, and what each answer means. Pure, so a scripted device can
//! drive it on the host.
use crate::gpu_api::Met;
/// Answered refusals of the neutral field before scanout 0 is disabled instead.
pub const FIELD_REFUSALS: u8 = 3;
#[derive(Default)]
pub struct Gap {
    /// Answered refusals of the neutral field so far.
    field_refusals: u8,
    /// The device accepted a bind of the field.
    field_bound: bool,
    /// The disable that stands in for a refused field was refused too.
    off_refused: bool,
    /// Hiding the gone compositor's pointer was refused.
    pointer_refused: bool,
    /// The objects the gone compositor held when its death was seen.
    pub objects: usize,
    /// Its objects are all retired and the owner is reset.
    pub retired: bool,
    /// The retire was said to be stuck.
    pub stuck_said: bool,
}
/// The device and the screen as a pass finds them.
#[derive(Clone, Copy)]
pub struct Seen {
    pub dead: bool,
    /// A command would reach the device (`Gpu::takes_commands`).
    pub takes_commands: bool,
    /// The display may name the field (`Screen::field_shown`).
    pub field_shown: bool,
    /// No client frame is presented.
    pub off_frame: bool,
    /// The gone compositor's pointer may be on the glass, and the cursor lane
    /// takes a command.
    pub pointer: bool,
}
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Next {
    /// Nothing to ask in this pass.
    Wait,
    /// Bind the neutral field.
    Field,
    /// Disable scanout 0 in the field's stead.
    Off,
    /// Hide the pointer the gone compositor left.
    Pointer,
    /// One step of the retire.
    Retire,
}
impl Gap {
    pub fn new(objects: usize) -> Self { Self { objects, ..Self::default() } }
    pub fn next(&self, seen: Seen) -> Next {
        let retire = if self.retired { Next::Wait } else { Next::Retire };
        if seen.dead { return retire; }
        // A command met by an outstanding one is refused before it is staged: that
        // is no answer of the device's, so nothing is asked until the chain ends.
        if !seen.takes_commands { return Next::Wait; }
        // `field_shown` alone is not enough: it holds from the bind's first command,
        // and a stall may have taken that bind's answer.
        if !(self.field_bound && seen.field_shown) && self.field_refusals < FIELD_REFUSALS { return Next::Field; }
        // Not while a disable still asked for may yet take scanout 0 off the frame.
        if !seen.off_frame && !self.off_refused { return Next::Off; }
        // Never waited for: the plane shows Lictor's own image, so a busy lane
        // holds no retire back.
        if seen.pointer && !self.pointer_refused { return Next::Pointer; }
        retire
    }
    /// The answer to `asked`: `None` for accepted.
    pub fn answered(&mut self, asked: Next, failed: Option<Met>) {
        match (asked, failed) {
            (Next::Field, None) => self.field_bound = true,
            (Next::Field, Some(Met::Refused)) => self.field_refusals += 1,
            (Next::Off, Some(Met::Refused)) => self.off_refused = true,
            (Next::Pointer, Some(Met::Refused)) => self.pointer_refused = true,
            // A stall is no answer: asked again once the engine takes commands.
            _ => {}
        }
    }
    /// The retire still has a step to take in the next pass.
    pub fn retiring(&self) -> bool { !self.retired && !self.stuck_said }
}
#[cfg(test)]
mod tests {
    use super::*;
    use alloc::vec::Vec;
    #[derive(Clone, Copy, PartialEq)]
    enum Reply { Ok, Refuse, Stall }
    /// Lictor's side of a gap over a device that answers from a script, then accepts.
    struct Rig { gap: Gap, seen: Seen, script: Vec<Reply>, busy: u32, asked: Vec<Next>, lane_busy: u32, shown: bool }
    impl Rig {
        fn new(script: &[Reply]) -> Self {
            Self { gap: Gap::new(3), script: script.to_vec(), busy: 0, asked: Vec::new(), lane_busy: 0, shown: false,
                seen: Seen { dead: false, takes_commands: true, field_shown: false, off_frame: false, pointer: false } }
        }
        /// One pass; a stalled chain stands for 200 passes.
        fn pass(&mut self) -> Next {
            if self.busy > 0 { self.busy -= 1; }
            self.seen.takes_commands = self.busy == 0;
            if self.lane_busy > 0 { self.lane_busy -= 1; }
            self.seen.pointer = self.shown && self.lane_busy == 0;
            let next = self.gap.next(self.seen);
            if next == Next::Pointer {
                assert!(self.seen.takes_commands && self.lane_busy == 0, "the pointer asked of a busy lane");
                self.asked.push(next);
                let reply = if self.script.is_empty() { Reply::Ok } else { self.script.remove(0) };
                if reply == Reply::Stall { self.lane_busy = 200; }
                if reply == Reply::Ok { self.shown = false; }
                self.gap.answered(next, match reply { Reply::Ok => None, Reply::Refuse => Some(Met::Refused), Reply::Stall => Some(Met::Stalled) });
            }
            if matches!(next, Next::Field | Next::Off) {
                assert!(self.seen.takes_commands, "a command asked while another is outstanding");
                self.asked.push(next);
                let reply = if self.script.is_empty() { Reply::Ok } else { self.script.remove(0) };
                if reply == Reply::Stall { self.busy = 200; }
                if next == Next::Field { self.seen.field_shown = reply != Reply::Refuse; }
                if reply == Reply::Ok { self.seen.off_frame = true; }
                self.gap.answered(next, match reply { Reply::Ok => None, Reply::Refuse => Some(Met::Refused), Reply::Stall => Some(Met::Stalled) });
            }
            next
        }
        fn until_retire(&mut self) -> usize {
            for n in 0..2000 { if self.pass() == Next::Retire { return n; } }
            panic!("the retire never began");
        }
    }
    use Reply::*;
    #[test]
    fn a_stall_before_the_field_costs_a_wait_and_no_refusal() {
        let mut r = Rig::new(&[]);
        r.busy = 200;
        assert!(r.until_retire() >= 199);
        assert_eq!(r.asked, [Next::Field]);
        assert!(r.seen.off_frame);
    }
    #[test]
    fn a_stalled_bind_is_asked_again_though_the_display_may_name_the_field() {
        let mut r = Rig::new(&[Stall]);
        r.until_retire();
        assert_eq!(r.asked, [Next::Field, Next::Field]);
        assert!(r.seen.off_frame);
    }
    #[test]
    fn three_answered_refusals_disable_the_output_instead() {
        let mut r = Rig::new(&[Refuse, Stall, Refuse, Refuse]);
        r.until_retire();
        assert_eq!(r.asked, [Next::Field, Next::Field, Next::Field, Next::Field, Next::Off]);
    }
    #[test]
    fn a_refused_disable_leaves_the_retire_to_say_it_is_stuck() {
        let mut r = Rig::new(&[Refuse, Refuse, Refuse, Stall, Refuse]);
        r.until_retire();
        assert_eq!(r.asked.iter().filter(|&&n| n == Next::Off).count(), 2);
        assert!(!r.seen.off_frame);
    }
    #[test]
    fn an_episode_that_took_the_screen_gives_the_field_back() {
        let mut r = Rig::new(&[]);
        r.until_retire();
        r.gap.retired = true;
        assert_eq!(r.pass(), Next::Wait);
        r.seen.field_shown = false;
        assert_eq!(r.pass(), Next::Field);
        assert_eq!(r.pass(), Next::Wait);
    }
    #[test]
    fn the_pointer_goes_after_the_frame_and_before_the_retire() {
        let mut r = Rig::new(&[]);
        r.shown = true;
        r.until_retire();
        assert_eq!(r.asked, [Next::Field, Next::Pointer]);
        assert!(!r.shown);
    }
    #[test]
    fn a_busy_cursor_lane_holds_no_retire_and_is_asked_once_it_is_idle() {
        let mut r = Rig::new(&[Ok, Stall]);
        r.shown = true;
        assert!(r.until_retire() < 5);
        r.gap.retired = true;
        assert_eq!(r.pass(), Next::Wait);
        for _ in 0..300 { r.pass(); }
        assert_eq!(r.asked, [Next::Field, Next::Pointer, Next::Pointer]);
        assert!(!r.shown);
    }
    #[test]
    fn a_refused_pointer_is_asked_once() {
        let mut r = Rig::new(&[Ok, Refuse]);
        r.shown = true;
        r.until_retire();
        for _ in 0..50 { r.pass(); }
        assert_eq!(r.asked, [Next::Field, Next::Pointer]);
    }
    #[test]
    fn a_dead_engine_is_asked_nothing_but_the_retires_verdict() {
        let mut r = Rig::new(&[]);
        r.shown = true;
        r.seen.dead = true;
        assert_eq!(r.pass(), Next::Retire);
        r.gap.retired = true;
        assert_eq!(r.pass(), Next::Wait);
    }
}
