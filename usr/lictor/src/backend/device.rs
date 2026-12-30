//! Normal GPU admission. Every request is decoded in full before this layer.
//! The authenticated connection owner supplies object references; only this
//! layer resolves them into device resources and pinned backing addresses.
use alloc::vec::Vec;
use libdriver::Error;
use crate::{limits::CTX_HOSTMEM_MAX, texture::{host_bytes, Shape}, objects::{free_run, Objects, Kind, Retirement, Room, TRUSTED_ID_START}, gpu_api::*, wire::Wire};
use super::{gpu::Gpu, import::Pin};
#[derive(Clone, Copy)]
pub enum Presentation {
    None,
    Image { resource: u32, width: u32, height: u32 },
    Blob { resource: u32, width: u32, height: u32, format: u32, stride: u32 },
}
/// How the seat's restore left scanout 0.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Restored {
    /// The compositor's last frame is bound again.
    Rebound,
    /// Nothing is bound: there was no frame, the ledger no longer holds its
    /// resource, or the device refused it.
    Blank,
}
/// Why the seat's restore is not done.
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum Unrestored {
    /// The device has not answered, because a stall stands: ask again.
    Waiting,
    /// The engine is dead, or the device refused to disable the scanout.
    Lost,
}
/// Where the retire of a gone compositor's objects stands (`Device::retire_step`).
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Retire {
    /// A step went to the device, a step waits on chains that end either
    /// way, or the device has retirements to finish.
    Going,
    /// No compositor can use the display: the engine is dead, or scanout 0 may
    /// still name the gone one's frame. Every pin is kept.
    Stuck,
    /// The owner is reset, and the next compositor may bind. This many of the
    /// gone one's objects and links are set aside (vote M108): they keep their
    /// ids and pins under its stripes, which no later compositor has.
    Done(usize),
}
/// A retire's step that left its object in place. `answered`: the device was
/// asked, so the answer stays the same; else a debt was full, which can change.
#[derive(Clone, Copy)]
struct Refused { owner: u64, step: RetireStep, answered: bool }
struct Backing { resource: u32, _pin: Pin }
/// The latch lever's size (`create 97 89`, tools/interactive/ls-gpu-dead.exp):
/// only resources created at it can fire the lever, so a boot probe's
/// retirement never does.
#[cfg(feature = "test-mode")]
const TEST_LATCH_SIZE: (u32, u32) = (97, 89);
#[cfg(feature = "test-mode")]
const TEST_LATCH_TARGETS: usize = 16;
#[cfg(feature = "test-mode")]
const TEST_BLIND_MS: u64 = 5000;
/// `done`: the device freed it. `unlinking`: it was freed with a context link
/// left in the ledger, and the links are owed a detach (`Device::reap`).
struct Retiring { resource: u32, ticket: Retirement, done: bool, unlinking: bool }
impl Retiring {
    fn new(resource: u32, ticket: Retirement) -> Self { Self { resource, ticket, done: false, unlinking: false } }
}
/// A host object and the share given out for it, 0 before one is asked for.
struct Shared { host: HostRing, share: u64 }
impl Shared {
    fn unshare(&mut self) {
        let share = core::mem::take(&mut self.share);
        // Refused when a program has claimed it: its mapping holds the object now.
        if share != 0 { unsafe { libthyla_rs::t_weft_unshare(share); } }
    }
}
pub struct Device {
    // Drop order matters: reset the GPU before releasing any imported pins.
    pub gpu: Gpu,
    objects: Objects,
    backings: Vec<Backing>,
    retiring: Vec<Retiring>,
    rings: Vec<Shared>,
    owner: u64,
    pub presentation: Presentation,
    refused_retirements: u64,
    taken_frees: u64,
    taken_rings: u64,
    /// A client's scanout bind was accepted since `take_bound` last looked.
    bound: bool,
    /// Steps not asked again, of the gone compositor's and of those set aside.
    retire_refused: Vec<Refused>,
    /// The step whose answer a stall took, and that stall (`Gpu::late_answer`).
    retire_late: Option<(u64, RetireStep, u32)>,
    /// When the retire under way asked its first step (`RETIRE_MS`).
    retire_began: Option<libthyla_rs::time::Instant>,
    /// What was left at the last pass of the retire's end, and since when.
    retire_still: Option<(usize, libthyla_rs::time::Instant)>,
    /// Where the next compositor starts its ids, as the last retire left it.
    first: First,
    /// The earlier compositors with something set aside, at the last look, and
    /// when that look found nothing to ask (`retire_leftover`).
    leftover: usize,
    leftover_rests: Option<libthyla_rs::time::Instant>,
    /// The kernel's command line declared this boot one whose levers may be
    /// armed (`TEST_LEVERS_WORD`). The compositor asks for the arming and is
    /// not trusted to: every shot below breaks a trusted takeover.
    #[cfg(feature = "test-mode")]
    test_declared: bool,
    /// The same for the chained shots (`TEST_CHAINED_WORD`).
    #[cfg(feature = "test-mode")]
    test_chained_declared: bool,
    /// The same for the restore shot (`TEST_RESTORE_WORD`).
    #[cfg(feature = "test-mode")]
    test_restore_declared: bool,
    /// The first retire takes one free as refused (`TEST_SET_ASIDE_WORD`).
    #[cfg(feature = "test-mode")]
    test_set_aside: bool,
    /// Every command of a gap, the field's, the pointer's and the retire's, is
    /// answered past its deadline (`TEST_GAP_LATE_WORD`).
    #[cfg(feature = "test-mode")]
    pub test_gap_late: bool,
    /// The same for a stall of a chosen length (`TEST_STALL_FOR_WORD`).
    #[cfg(feature = "test-mode")]
    test_stall_for_declared: bool,
    /// Such a stall stands: when it began, and how long it is.
    #[cfg(feature = "test-mode")]
    test_stall_for: Option<(libthyla_rs::time::Instant, u32)>,
    /// The fence hold (`Request::TestHoldCtx`) outlived its compositor: the next
    /// one's first client context ends it, so what was held retires beside it.
    #[cfg(feature = "test-mode")]
    test_hold_orphaned: bool,
    /// A refused arming has been said, per lever: a client that repeats the
    /// request gets the refusal and no second line.
    #[cfg(feature = "test-mode")]
    test_refusal_said: [bool; 4],
    /// Latch lever shots left: 2 = the revive shot is next, 1 = the hold.
    #[cfg(feature = "test-mode")]
    test_latch_shots: u8,
    #[cfg(feature = "test-mode")]
    test_latch_targets: Vec<u32>,
    /// Resources whose retirement fired a shot: their completed retirement
    /// is said, the witness's proof that the retirement ran.
    #[cfg(feature = "test-mode")]
    test_latch_fired: Vec<u32>,
    /// Seat shots left, one per trusted takeover (`test_latch_seat_shot`).
    #[cfg(feature = "test-mode")]
    test_seat_shots: u8,
    /// Chained shots left (`Request::TestArmChained`), taken before any seat shot.
    #[cfg(feature = "test-mode")]
    test_chained_shots: u8,
    /// Restore shots left (`Request::TestArmRestore`), taken before any other.
    #[cfg(feature = "test-mode")]
    test_restore_shots: u8,
    /// The next restore's rebind of the client's frame is refused (`SeatShot::RefuseRestore`).
    #[cfg(feature = "test-mode")]
    pub test_refuse_restore: bool,
    #[cfg(feature = "test-mode")]
    test_blind_armed: bool,
    /// The connection whose next request a `TestStallShot` rides.
    #[cfg(feature = "test-mode")]
    test_stall_shot_for: Option<i64>,
    /// The context whose reachable owed frees the pay pass passes over, and
    /// since when (`Request::TestOwedDefer`).
    #[cfg(feature = "test-mode")]
    test_owed_defer: Option<(u32, libthyla_rs::time::Instant)>,
    /// Defer-lever arms left this boot.
    #[cfg(feature = "test-mode")]
    test_owed_defers: u8,
    /// The resource whose owed free's next repeat command the stall shot
    /// rides, and since when (`Request::TestOwedStall`).
    #[cfg(feature = "test-mode")]
    test_owed_stall: Option<(u32, libthyla_rs::time::Instant)>,
    /// Owed-stall shots left this boot.
    #[cfg(feature = "test-mode")]
    test_owed_stalls: u8,
}
/// Defer-lever arms per boot: the readback leg's attempts at BUSY, LIFT and
/// APART, which arms twice.
#[cfg(feature = "test-mode")]
const TEST_OWED_DEFERS: u8 = 16;
/// How long one arm of the defer lever lasts at most; an owed-stall shot
/// no repeat took is gone as soon.
#[cfg(feature = "test-mode")]
const TEST_OWED_DEFER_MS: u64 = 2000;
/// Owed-stall shots per boot: the readback leg's attempts at YIELD, APART
/// and LIFT.
#[cfg(feature = "test-mode")]
const TEST_OWED_STALLS: u8 = 12;
/// How the lever breaks a trusted takeover's return, in firing order.
#[cfg(feature = "test-mode")]
#[derive(Clone, Copy, PartialEq, Eq)]
pub enum SeatShot {
    /// A controlq stall between exclusion and bind; the device retires it.
    StallAfterExclusion,
    /// A controlq stall on the takeover's first paint; the device retires it.
    StallInPaint,
    /// The same stall with its retirement withheld past the kernel's deadline.
    HoldAfterExclusion,
    /// The device refuses the trusted bind: an answer, so the takeover fails at once.
    RefuseBind,
    /// A readback stands ahead of the takeover's commands for longer than their bound.
    BehindReadback,
    /// A controlq stall on the episode's first frame; the device retires it.
    StallInFrame,
    /// The device refuses the episode's first frame: an answer, so the episode fails.
    RefuseFrame,
    /// The ordinary return's restore waits with keys left in the ring.
    HoldRestore,
    /// A cursor stall inside exclusion whose retirement is held 8 s: the takeover waits it out.
    CursorStall,
    /// The same cursor stall, held past the abandonment bound.
    CursorAbandon,
    /// The kernel's RESTORED refused after a completed restore.
    RefuseRestored,
    /// A controlq stall standing when the ordinary return's restore begins; the
    /// device retires it.
    StallInRestore,
    /// A controlq stall begun by the restore's own first command; the device retires it.
    StallInsideRestore,
    /// A controlq stall under the trusted scanout whose retirement is
    /// withheld: the engine dies.
    StallHeld,
    /// A controlq stall after exclusion held 8 s, then a cursor stall held past
    /// every bound: the takeover's bound from the chord abandons the lane. At 34 s
    /// from the chord a controlq stall is withheld and the seat fails behind it:
    /// only the restore waits on that one, so no bound may judge it.
    ControlThenCursor,
    /// A cursor stall held 8 s, then a controlq stall withheld for good: the
    /// takeover's bound from the chord kills the engine.
    CursorThenControl,
    /// The device refuses the restore's rebind of the compositor's frame: the
    /// restore gives the frame up and the seat returns to a blank output.
    RefuseRestore,
}
/// A test build leaves a pattern at both ends of each new host object, because the
/// host may hand its memory out zeroed: what the compositor's self-test then reads
/// as zero is the compositor's own clearing. Says whether it did (`RingInfo::soiled`).
fn soil(va: u64, size: u64) -> bool {
    #[cfg(feature = "test-mode")]
    for at in [0, size - 8] {
        unsafe { core::ptr::write_volatile((va + at) as *mut u64, 0xA5A5_A5A5_A5A5_A5A5) };
    }
    let _ = (va, size);
    cfg!(feature = "test-mode")
}

impl Device {
    pub fn new(mut gpu: Gpu, owner: u64) -> Result<Self, Error> {
        gpu.enable_retirement_journal();
        gpu.begin_serving();
        Ok(Self { gpu, objects: Objects::default(), backings: Vec::new(),
            retiring: Vec::new(), rings: Vec::new(), owner, presentation: Presentation::None,
            refused_retirements: 0,
            taken_frees: 0, taken_rings: 0,
            bound: false,
            retire_refused: Vec::new(),
            retire_late: None,
            retire_began: None,
            retire_still: None,
            first: First::default(),
            leftover: 0,
            leftover_rests: None,
            #[cfg(feature = "test-mode")] test_declared: false,
            #[cfg(feature = "test-mode")] test_chained_declared: false,
            #[cfg(feature = "test-mode")] test_restore_declared: false,
            #[cfg(feature = "test-mode")] test_set_aside: false,
            #[cfg(feature = "test-mode")] test_gap_late: false,
            #[cfg(feature = "test-mode")] test_hold_orphaned: false,
            #[cfg(feature = "test-mode")] test_refusal_said: [false; 4],
            #[cfg(feature = "test-mode")] test_latch_shots: 0,
            #[cfg(feature = "test-mode")] test_seat_shots: 0,
            #[cfg(feature = "test-mode")] test_chained_shots: 0,
            #[cfg(feature = "test-mode")] test_restore_shots: 0,
            #[cfg(feature = "test-mode")] test_refuse_restore: false,
            #[cfg(feature = "test-mode")] test_blind_armed: false,
            #[cfg(feature = "test-mode")] test_stall_shot_for: None,
            #[cfg(feature = "test-mode")] test_owed_defer: None,
            #[cfg(feature = "test-mode")] test_owed_defers: TEST_OWED_DEFERS,
            #[cfg(feature = "test-mode")] test_stall_for_declared: false,
            #[cfg(feature = "test-mode")] test_stall_for: None,
            #[cfg(feature = "test-mode")] test_owed_stall: None,
            #[cfg(feature = "test-mode")] test_owed_stalls: TEST_OWED_STALLS,
            #[cfg(feature = "test-mode")] test_latch_targets: Vec::new(),
            #[cfg(feature = "test-mode")] test_latch_fired: Vec::new() })
    }
    #[cfg(feature = "test-mode")]
    pub fn test_declare(&mut self, declared: bool) { self.test_declared = declared; }
    #[cfg(feature = "test-mode")]
    pub fn test_declare_chained(&mut self, declared: bool) { self.test_chained_declared = declared; }
    #[cfg(feature = "test-mode")]
    pub fn test_declare_restore(&mut self, declared: bool) { self.test_restore_declared = declared; }
    #[cfg(feature = "test-mode")]
    pub fn test_declare_set_aside(&mut self, declared: bool) { self.test_set_aside = declared; }
    #[cfg(feature = "test-mode")]
    pub fn test_declare_gap_late(&mut self, declared: bool) { self.test_gap_late = declared; }
    #[cfg(feature = "test-mode")]
    pub fn test_declare_stall_for(&mut self, declared: bool) { self.test_stall_for_declared = declared; }
    /// The next synchronous command, one of the gap's, is answered late.
    #[cfg(feature = "test-mode")]
    pub fn test_gap_late_next(&mut self) { if self.test_gap_late { self.gpu.test_stall_next(); } }
    /// It asked for none: the pointer's lane, or a free taken as a debt.
    #[cfg(feature = "test-mode")]
    pub fn test_gap_late_over(&mut self) { if self.test_gap_late { let _ = self.gpu.test_stall_set_aside(); } }
    /// A late answer was taken for what the gap asked: said once for each.
    #[cfg(feature = "test-mode")]
    pub fn test_gap_late_said(&self, asked: impl core::fmt::Debug, accepted: bool) {
        if self.test_gap_late {
            super::diagnostic(&alloc::format!("lictor: test-gap-late: {:?} answered late, accepted={}\n", asked, accepted));
        }
    }
    #[cfg(feature = "test-mode")]
    fn test_undeclared(&mut self, lever: usize, word: &[u8]) -> Error {
        if !core::mem::replace(&mut self.test_refusal_said[lever], true) {
            super::diagnostic(&alloc::format!(
                "lictor: test lever arming refused: this boot's command line does not declare {}\n",
                core::str::from_utf8(word).unwrap_or("its word")));
        }
        Error::BadField
    }
    pub fn bind_owner(&mut self, owner: u64) -> bool {
        if owner == 0 || (self.owner != 0 && self.owner != owner) { return false; }
        self.owner = owner; true
    }
    /// The stripes of the compositor the ledger's objects are held for; 0 for none.
    pub fn owner(&self) -> u64 { self.owner }
    /// The owner's ledger entries, retiring or not, and links.
    pub fn owner_objects(&self) -> usize { self.objects.count_of(self.owner) }
    /// Whether a client's scanout bind was accepted since the last call.
    pub fn take_bound(&mut self) -> bool { core::mem::take(&mut self.bound) }
    fn presented(&mut self, presentation: Presentation) {
        self.presentation = presentation;
        self.bound = true;
    }
    /// One step of the retire of a gone compositor's objects
    /// (COMPOSITOR-SUPERVISION.md section 4), at seat phase 0 with no
    /// connection served: its links, resources, contexts and host rings, in
    /// that order, each as the compositor's own request would have run
    /// (`run_step`), so each waits for the chains that can reach its object as
    /// that request does, and its pins go only with the device's proven
    /// retirement (`reap`). What it does not get to in `RETIRE_MS` is set aside.
    /// At most one device command per call. Scanout 0 must already be off the
    /// compositor's frame: a free of a resource the display names waits for a
    /// later accepted bind, and none comes before the next compositor is
    /// admitted.
    pub fn retire_step(&mut self) -> Retire {
        if self.owner == 0 { return Retire::Done(0); }
        if self.gpu.engine_dead() || !matches!(self.presentation, Presentation::None) { return Retire::Stuck; }
        self.take_late_step();
        let owner = self.owner;
        let order = self.retire_steps(owner);
        #[cfg(feature = "test-mode")]
        if self.test_set_aside {
            // The lowest: a compositor that starts its ids afresh would ask for it.
            if let Some(&step) = order.iter().find(|s| matches!(s, RetireStep::Unref(_))) {
                self.test_set_aside = false;
                super::diagnostic(&alloc::format!("lictor: test-set-aside: {:?} taken as refused\n", step));
                self.retire_refused.push(Refused { owner, step, answered: true });
            }
        }
        let began = *self.retire_began.get_or_insert_with(libthyla_rs::time::Instant::now);
        let spent = began.elapsed().as_millis() as u64 >= RETIRE_MS;
        match retire_pick(&order, &self.refused_of(owner), spent, |step| self.retirement_hold(&step.request())) {
            RetirePick::Ask(step) => {
                #[cfg(feature = "test-mode")]
                self.test_gap_late_next();
                self.ask_step(owner, step, order.len());
                #[cfg(feature = "test-mode")]
                self.test_gap_late_over();
                Retire::Going
            }
            RetirePick::Wait => Retire::Going,
            RetirePick::Settle | RetirePick::Stuck => {
                // A program may have let go of a parked ring since.
                if self.gpu.reap_hostmem_parked() > 0 { return Retire::Going; }
                let left = self.objects.count_of(self.owner);
                let working = self.retiring.iter()
                    .filter(|r| r.ticket.owner() == self.owner && !self.gpu.ring_parked(r.resource)).count();
                let since = match self.retire_still {
                    Some((n, since)) if n == left => since,
                    _ => libthyla_rs::time::Instant::now(),
                };
                self.retire_still = Some((left, since));
                match settle(left, working, since.elapsed().as_millis() as u64) {
                    Settle::Wait => return Retire::Going,
                    Settle::Done | Settle::SetAside => {}
                }
                self.owner = 0;
                let owners = self.objects.owners();
                self.retire_refused.retain(|r| r.answered && owners.binary_search(&r.owner).is_ok());
                self.leftover = owners.len();
                self.retire_began = None;
                self.retire_still = None;
                // What the device said of the compositor's chains is for no one
                // now. What it says later of one that has not ended names a seam
                // context the next compositor never makes (`first`).
                let _ = self.gpu.take_completions();
                let _ = self.gpu.take_vindications();
                let mut seams = self.gpu.seams_named();
                self.first = First {
                    resource: self.objects.free_from(Kind::Resource),
                    context: self.objects.free_from(Kind::Context),
                    seam: if seams.is_empty() { 0 } else { free_run(&mut seams, TRUSTED_ID_START) },
                };
                #[cfg(feature = "test-mode")]
                {
                    self.test_latch_targets.clear();
                    self.test_owed_defer = None;
                    self.test_owed_stall = None;
                    self.test_hold_orphaned = self.gpu.test_hold_ctx_current().is_some();
                }
                Retire::Done(left)
            }
        }
    }
    /// One step for what the compositors before this one left (vote M108), at seat
    /// phase 0, outside any request and with no retire under way: the chain that
    /// held a context or a ring back may have ended since, a retire may have run
    /// out of time, and a program may have let go of a parked ring, whoever it was
    /// made under. Rests a second once there is nothing to ask, and after a stall.
    pub fn retire_leftover(&mut self) {
        if self.leftover_rests.is_some_and(|t| (t.elapsed().as_millis() as u64) < LEFTOVER_LOOK_MS)
            || !self.gpu.takes_commands() { return; }
        self.leftover_rests = None;
        self.take_late_step();
        let rings = self.gpu.reap_hostmem_parked();
        if rings > 0 {
            if self.leftover > 0 {
                super::diagnostic(&alloc::format!("lictor: {} host ring(s) that no program maps now are freed or owed\n", rings));
            }
            return;
        }
        let mut owners = self.objects.owners();
        owners.retain(|&o| o != self.owner);
        if owners.len() < self.leftover {
            super::diagnostic(&alloc::format!(
                "lictor: all that was set aside of an earlier compositor's is gone ({} others still have some)\n", owners.len()));
        }
        self.leftover = owners.len();
        for owner in owners {
            let order = self.retire_steps(owner);
            let step = leftover_pick(&order, &self.refused_of(owner), |step| self.retirement_hold(&step.request()));
            if let Some(step) = step {
                let stalls = self.gpu.stalls();
                self.ask_step(owner, step, order.len());
                if self.gpu.stalls() == stalls { return; }
                break;
            }
        }
        self.leftover_rests = Some(libthyla_rs::time::Instant::now());
    }
    /// Milliseconds to `retire_leftover`'s next look, while there is something to look for.
    /// `asked`: the next pass will ask for it, as no episode and no retire is on.
    pub fn leftover_look(&self, asked: bool) -> Option<u64> {
        if self.gpu.engine_dead() || (self.leftover == 0 && !self.gpu.rings_parked()) { return None; }
        // No rest yet: a step was taken, or the engine takes none.
        let due = self.leftover_rests.map_or(crate::rest::PACE_MS as u64,
            |t| LEFTOVER_LOOK_MS.saturating_sub(t.elapsed().as_millis() as u64));
        Some(crate::rest::look(due, asked && self.gpu.takes_commands()))
    }
    /// Retirements or frees the device can still finish.
    pub fn owes(&self) -> bool {
        self.gpu.owes_frees() || (!self.gpu.engine_dead() && self.retiring.iter().any(|r| r.done))
    }
    /// This boot declared levers, whose shots end on clocks no poll knows.
    pub fn levers(&self) -> bool {
        #[cfg(feature = "test-mode")]
        return self.test_declared || self.test_chained_declared || self.test_restore_declared || self.test_gap_late
            || self.test_stall_for_declared || self.test_owed_defer.is_some() || self.test_owed_stall.is_some();
        #[cfg(not(feature = "test-mode"))]
        false
    }
    fn refused_of(&self, owner: u64) -> Vec<RetireStep> {
        self.retire_refused.iter().filter(|r| r.owner == owner).map(|r| r.step).collect()
    }
    /// Ask one step of `owner`'s retire, of the `left` it has, and keep what its
    /// answer means for the next: refused, or taken by a stall.
    fn ask_step(&mut self, owner: u64, step: RetireStep, left: usize) {
        let stalls = self.gpu.stalls();
        let answered = self.retirement_hold(&step.request()) == Hold::Clear;
        if answered {
            let _ = self.run_step(owner, step);
        } else if let RetireStep::Unref(resource_id) = step {
            self.take_unref(owner, resource_id);
        }
        if self.gpu.engine_dead() || self.retire_steps(owner).len() < left { return; }
        if self.gpu.stalls() != stalls {
            self.retire_late = Some((owner, step, self.gpu.stalls()));
        } else {
            self.retire_refused.push(Refused { owner, step, answered });
        }
    }
    /// The answer a stall took from a step, now that its chain has retired: the
    /// step is finished or refused as if it had come in time. Asked again instead,
    /// it could come late every time.
    fn take_late_step(&mut self) {
        let Some((owner, step, stall)) = self.retire_late.take() else { return };
        let answer = self.gpu.late_answer(stall);
        #[cfg(feature = "test-mode")]
        if let Some(accepted) = answer { self.test_gap_late_said(step, accepted); }
        match (answer, step) {
            (Some(true), RetireStep::Detach { ctx_id, resource_id }) => {
                let _ = self.objects.detached(owner, ctx_id, resource_id);
            }
            (Some(true), RetireStep::Destroy(ctx_id)) => {
                self.gpu.context_ended(ctx_id);
                if let Ok(ticket) = self.objects.retire(owner, ctx_id, Kind::Context) {
                    let _ = self.context_gone(owner, ctx_id, ticket);
                }
            }
            (Some(false), step) => self.retire_refused.push(Refused { owner, step, answered: true }),
            _ => {}
        }
    }
    fn retire_steps(&self, owner: u64) -> Vec<RetireStep> {
        let rings: Vec<u32> = self.rings.iter().map(|r| r.host.res_id)
            .filter(|&id| self.objects.check(owner, id, Kind::Resource).is_ok()).collect();
        retire_order(&self.objects.left_of(owner), &rings)
    }
    /// A request that retires one of `owner`'s objects, once no chain can reach it:
    /// the present compositor's own, or a step of a gone one's retire. The outer
    /// error is the broker's, made before the device was asked.
    fn run_step(&mut self, owner: u64, step: RetireStep) -> Result<Result<(), Error>, Error> {
        match step {
            RetireStep::Unref(resource_id) => {
                self.ordinary_resource(owner, resource_id)?;
                if matches!(self.presentation, Presentation::Image { resource, .. } | Presentation::Blob { resource, .. } if resource == resource_id) {
                    self.gpu.condemn(resource_id);
                    // The ledger refuses a retiring id, so a takeover that ends
                    // before the compositor binds a successor must restore to a
                    // blank output, not fail the seat on a resource that is gone.
                    self.presentation = Presentation::None;
                }
                let ticket = self.objects.retire(owner, resource_id, Kind::Resource).map_err(|_| Error::BadField)?;
                self.retiring.push(Retiring::new(resource_id, ticket));
                Ok(self.gpu.resource_unref(resource_id))
            }
            RetireStep::Ring(resource_id) => {
                let clear = self.retirement_hold(&step.request()) == Hold::Clear;
                self.objects.check(owner, resource_id, Kind::Resource).map_err(|_| Error::BadField)?;
                let i = self.rings.iter().position(|r| r.host.res_id == resource_id).ok_or(Error::BadField)?;
                let ticket = self.objects.retire(owner, resource_id, Kind::Resource).map_err(|_| Error::BadField)?;
                self.retiring.push(Retiring::new(resource_id, ticket));
                let mut ring = self.rings.swap_remove(i);
                // Before the count is read: a share no program claimed holds the
                // object as a mapping does, and none may be claimed after it.
                ring.unshare();
                self.gpu.retire_host3d_ring(ring.host, clear);
                Ok(Ok(()))
            }
            RetireStep::Destroy(ctx_id) => {
                let ticket = self.objects.retire(owner, ctx_id, Kind::Context).map_err(|_| Error::BadField)?;
                #[cfg(feature = "test-mode")]
                if self.test_owed_defer.is_some_and(|(c, _)| c == ctx_id) {
                    self.test_owed_defer = None;
                }
                let result = self.gpu.ctx_destroy(ctx_id);
                if result.is_ok() {
                    self.context_gone(owner, ctx_id, ticket)?;
                } else if !self.gpu.engine_dead() {
                    // Refused before staging, answered, or met by a stall: the id
                    // stays named and may be destroyed again. A repeat of one that
                    // ran is harmless: QEMU's CTX_DESTROY only drops the handle
                    // from virglrenderer's table (QEMU v10.0
                    // virgl_cmd_context_destroy, virglrenderer 1.1.0
                    // virgl_context_remove), and no create can take the id meanwhile.
                    let _ = self.objects.unretire(ticket);
                }
                Ok(result)
            }
            RetireStep::Detach { ctx_id, resource_id } => {
                self.objects.check(owner, resource_id, Kind::Resource).map_err(|_| Error::BadField)?;
                self.objects.check(owner, ctx_id, Kind::Context).map_err(|_| Error::BadField)?;
                let result = self.gpu.ctx_detach_resource(ctx_id, resource_id);
                if result.is_ok() { self.objects.detached(owner, ctx_id, resource_id).map_err(|_| Error::BadField)?; }
                Ok(result)
            }
        }
    }
    /// The device destroyed `owner`'s context: its links end, and its entry.
    fn context_gone(&mut self, owner: u64, ctx_id: u32, ticket: Retirement) -> Result<(), Error> {
        self.objects.context_destroyed(owner, ctx_id).map_err(|_| Error::Hardware)?;
        self.objects.retired(ticket).map_err(|_| Error::Hardware)
    }
    fn check(&self, id: u32, kind: Kind) -> Result<(), Error> {
        self.objects.check(self.owner, id, kind).map_err(|_| Error::BadField)
    }
    fn ordinary_resource(&self, owner: u64, id: u32) -> Result<(), Error> {
        self.objects.check(owner, id, Kind::Resource).map_err(|_| Error::BadField)?;
        // Host-ring mappings have their own reference-counted retirement path.
        // Neither a generic unref nor scanout may bypass that ownership.
        if self.rings.iter().any(|r| r.host.res_id == id) { return Err(Error::BadField); }
        Ok(())
    }
    fn reserve(&mut self, id: u32, kind: Kind) -> Result<(), Error> {
        self.objects.reserve(self.owner, id, kind).map_err(Error::from)
    }
    /// Whether there is room, asked with what the device is still to let go of. The list
    /// is made only for a program that would be told to wait. An entry whose links are
    /// owed is on its way out as that debt is, and not once the debt was given up.
    fn room(&self, ask: impl Fn(&dyn Fn(u32) -> bool) -> Room) -> Room {
        match ask(&|_| true) {
            Room::Later => {
                let coming = self.coming();
                ask(&|id| coming.binary_search(&id).is_ok())
            }
            sure => sure,
        }
    }
    /// The resources that the device is still to let go of, sorted.
    fn coming(&self) -> Vec<u32> {
        let mut coming = self.gpu.frees_coming(|ctx| self.objects.held_by(ctx));
        coming.extend(self.retiring.iter().filter(|r| r.done && !r.unlinking).map(|r| r.resource));
        coming.sort_unstable();
        coming
    }
    fn reserve_in(&mut self, id: u32, ctx: u32, len: u32) -> Result<(), Error> {
        self.room(|coming| self.objects.host_room(ctx, len.into(), coming)).admit()?;
        self.objects.reserve_in(self.owner, id, ctx, len.into()).map_err(Error::from)
    }
    /// `reserve_in` for a blob in the device's window. Where the client would be told to
    /// wait, the rings that it has let go of since are freed now, not at the next look.
    fn reserve_window(&mut self, id: u32, ctx: u32, len: u32) -> Result<(), Error> {
        let share = self.gpu.window_share();
        let room = self.room(|coming| self.objects.host_room(ctx, len.into(), coming)).admit()
            .and_then(|()| self.room(|coming| self.objects.window_room(ctx, len.into(), share, coming)).admit()
                .map_err(|e| if e == Error::Later { self.over_share(ctx, len) } else { e }));
        if room == Err(Error::Later) { self.gpu.reap_hostmem_parked(); }
        room?;
        self.objects.reserve_window(self.owner, id, ctx, len.into()).map_err(Error::from)
    }
    /// The answer to a program whose share is full only by what it gave back: to ask again, if the
    /// window has a place for it then. Of what it gave back the place may be free already.
    fn over_share(&self, ctx: u32, len: u32) -> Error {
        let coming = self.coming();
        let payer = self.objects.context_payer(ctx);
        if self.gpu.window_would_fit(len, payer, |id| coming.binary_search(&id).is_ok()) { return Error::Later; }
        Error::TooManyResources
    }
    /// The answer to a program for which the window has no place now: to ask again, if one will do
    /// that it gave back itself.
    fn no_place(&self, ctx: u32, len: u32) -> Error {
        let coming = self.coming();
        let payer = self.objects.context_payer(ctx);
        if self.gpu.window_worth_waiting(len, payer, |id| coming.binary_search(&id).is_ok()) { return Error::Later; }
        Error::TooManyResources
    }
    /// Nothing is sent: tapestryd serves everybody, so its request is not held here.
    fn create_turn(&self, ctx: u32, blob: u64) -> Result<(), Error> {
        if self.gpu.create_waits(ctx, blob) { return Err(Error::Later); }
        Ok(())
    }
    /// Room for a texture or a buffer that the device keeps in the host's memory (vote
    /// M117): the bytes it takes.
    fn texture_room(&self, payer: u64, shape: Shape) -> Result<u64, Error> {
        let bytes = host_bytes(&shape);
        self.room(|coming| self.objects.texture_room(payer, bytes, coming)).admit()?;
        Ok(bytes)
    }
    fn reserve_texture(&mut self, id: u32, payer: u64, shape: Shape) -> Result<(), Error> {
        let bytes = self.texture_room(payer, shape)?;
        self.objects.reserve_texture(self.owner, id, payer, bytes).map_err(Error::from)
    }
    /// A failed command left nothing on the device when no stall began
    /// across it and the engine lives: refused before staging, or refused by
    /// the device. Only then may its bookkeeping be undone (GPU-DESIGN 4.5.15).
    fn left_nothing(&self, stalls: u32) -> bool {
        self.gpu.stalls() == stalls && !self.gpu.engine_dead()
    }
    /// Release the reservation a failed create made. One that left nothing goes
    /// at once. A resource's that a stall met may be made yet, and its owner was
    /// told it is not, so nobody would free it: its free is owed here, as an
    /// unwind's that failed is, and the id retires once that free is paid,
    /// whichever way the create went. A context's id stays named, for its owner's
    /// destroy.
    fn unreserve(&mut self, id: u32, kind: Kind, stalls: u32) {
        let owed = kind == Kind::Resource
            && (self.gpu.owes_free(id) || !self.left_nothing(stalls) && self.gpu.owe_unsent_free(id));
        if owed || self.left_nothing(stalls) {
            if let Ok(ticket) = self.objects.retire(self.owner, id, kind) {
                if owed {
                    self.retiring.push(Retiring::new(id, ticket));
                } else {
                    let _ = self.objects.retired(ticket);
                }
            }
        }
    }
    fn attach(&mut self, connection: i64, resource: u32, source: BufferRef) -> Result<(), Error> {
        self.check(resource, Kind::Resource)?;
        if self.backings.iter().any(|b| b.resource == resource) { return Err(Error::BadField); }
        let pin = Pin::claim(connection, source)?;
        let stalls = self.gpu.stalls();
        let result = self.gpu.attach_backing(resource, pin.segments());
        // A stall (or a death) is an ambiguous device completion: retain the
        // pin through a later proven detach/unref, never unwind the DMA.
        if result.is_ok() || !self.left_nothing(stalls) {
            self.backings.push(Backing { resource, _pin: pin });
        }
        result
    }
    /// Repeat the frees the device has not acknowledged (`Gpu::pay_owed_frees`),
    /// then finish the ledger entries they paid. Never inside a request: a
    /// stall one meets would read as that request's.
    pub fn pay_owed_frees(&mut self) {
        let deferred = self.test_owed_deferred();
        let aimed = self.test_owed_stall_aimed();
        let mut fired = false;
        let objects = &self.objects;
        let unlinked = self.gpu.pay_owed_frees(
            |ctx, res| objects.holds(ctx, res),
            |ctx| objects.held_by(ctx),
            |res| deferred.is_some_and(|ctx| objects.holds(ctx, res)),
            |res| objects.links(res),
            |res| {
                let hit = !fired && aimed == Some(res);
                fired |= hit;
                hit
            },
        );
        #[cfg(feature = "test-mode")]
        if fired {
            self.test_owed_stall = None;
        }
        for (ctx, res) in unlinked {
            let _ = self.objects.unlinked(ctx, res);
        }
        self.reap();
    }
    /// Take a free that a chain which may still reach the resource stands in
    /// the way of, as a debt: the ledger entry retires now and the free is
    /// owed unsent, so the owed-free pass detaches the resource's context
    /// links and frees it once no chain can reach it. Refused instead, the
    /// entry and its pins would stay for the boot, since no client asks
    /// again. A resource on the display, a dead engine or a full debt is
    /// refused as before, its pins kept.
    fn take_unref(&mut self, owner: u64, resource_id: u32) -> bool {
        if !self.takes_unref(owner, resource_id) { return false; }
        let Ok(ticket) = self.objects.retire(owner, resource_id, Kind::Resource) else { return false };
        if !self.gpu.owe_unsent_free(resource_id) {
            let _ = self.objects.unretire(ticket);
            return false;
        }
        self.retiring.push(Retiring::new(resource_id, ticket));
        self.taken_frees += 1;
        if self.taken_frees.is_power_of_two() {
            crate::backend::diagnostic(&alloc::format!(
                "lictor: resource {} free taken while a chain can reach it -- owed until none can (pins kept until paid; {} so far)\n",
                resource_id, self.taken_frees));
        }
        true
    }
    fn takes_unref(&self, owner: u64, resource_id: u32) -> bool {
        !self.gpu.engine_dead() && self.ordinary_resource(owner, resource_id).is_ok() && self.gpu.may_owe(resource_id)
            && !matches!(self.presentation, Presentation::Image { resource, .. } | Presentation::Blob { resource, .. } if resource == resource_id)
    }
    /// Whether `request`, a retirement, would be taken as a debt now. Asked before
    /// it is admitted: one that would not be waits for its chains instead, since
    /// refused at once its object would be lost.
    pub fn takes(&self, request: &Request) -> bool {
        match *request {
            Request::ResourceUnref { resource_id } => self.takes_unref(self.owner, resource_id),
            Request::RetireHost3dRing { resource_id } => !self.gpu.engine_dead() && self.gpu.may_owe(resource_id)
                && self.check(resource_id, Kind::Resource).is_ok() && self.rings.iter().any(|r| r.host.res_id == resource_id),
            _ => false,
        }
    }
    /// Take a host object's retire that a chain which may still reach the object
    /// stands in the way of: its ledger entry retires and its share goes now, and
    /// the unmap and the free are owed (`Gpu::retire_host3d_ring`). Its owner is
    /// done with it and does not ask again, so refused it would hold its part of
    /// the window until the compositor died. A dead engine refuses it as before.
    fn take_ring(&mut self, owner: u64, resource_id: u32) -> bool {
        if self.gpu.engine_dead() || self.run_step(owner, RetireStep::Ring(resource_id)).is_err() { return false; }
        self.taken_rings += 1;
        if self.taken_rings.is_power_of_two() {
            crate::backend::diagnostic(&alloc::format!(
                "lictor: host object {} retire taken while a chain can reach it -- owed until none can ({} so far)\n",
                resource_id, self.taken_rings));
        }
        true
    }
    /// Before every completion pump, what a new chain may not go to the device
    /// past (`OwedReach`). Every serve pass begins with a pump, so a chain
    /// commits against a reach at most a pass old; a stale reach only lets a
    /// chain go to the device, where the free waits for it as for any, or
    /// keeps one parked until the next pump.
    fn refresh_owed_reach(&mut self) {
        let objects = &self.objects;
        let (holding, standing_down) = self.gpu.owed_barrier();
        let reach = OwedReach::of(
            holding,
            &standing_down,
            &self.gpu.poisoned_reach(),
            |ctx| objects.held_by(ctx),
            |set: &dyn Fn(u32) -> bool| objects.holders(set),
        );
        self.gpu.set_owed_reach(reach);
    }
    /// The context the defer lever names, while its arm lasts.
    fn test_owed_deferred(&mut self) -> Option<u32> {
        #[cfg(feature = "test-mode")]
        {
            let (ctx, since) = self.test_owed_defer?;
            if since.elapsed().as_millis() < u128::from(TEST_OWED_DEFER_MS) {
                return Some(ctx);
            }
            self.test_owed_defer = None;
            crate::backend::diagnostic(&alloc::format!("lictor: owed-free defer on ctx {} expired\n", ctx));
            None
        }
        #[cfg(not(feature = "test-mode"))]
        {
            None
        }
    }
    /// The resource the owed-stall shot is aimed at, while it lasts.
    fn test_owed_stall_aimed(&mut self) -> Option<u32> {
        #[cfg(feature = "test-mode")]
        {
            let (res, since) = self.test_owed_stall?;
            if since.elapsed().as_millis() < u128::from(TEST_OWED_DEFER_MS) {
                return Some(res);
            }
            self.test_owed_stall = None;
            crate::backend::diagnostic(&alloc::format!("lictor: owed-stall shot on resource {} expired unspent\n", res));
            None
        }
        #[cfg(not(feature = "test-mode"))]
        {
            None
        }
    }
    /// Arm the shot `connection` asked for onto this request of its, whatever
    /// it is; `test_stall_settle` spends it if no synchronous command took it.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_ride(&mut self, connection: i64) -> bool {
        if self.test_stall_shot_for != Some(connection) { return false; }
        self.test_stall_shot_for = None;
        self.gpu.test_stall_next();
        true
    }
    #[cfg(feature = "test-mode")]
    pub fn test_stall_settle(&mut self) { self.gpu.test_stall_unspent(); }
    /// A connection gone leaves no shot for whoever reuses its descriptor.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_forget(&mut self, connection: i64) {
        if self.test_stall_shot_for == Some(connection) { self.test_stall_shot_for = None; }
    }
    /// The timed stall is over: the answer it withheld is let through, and the
    /// completions that follow revive the engine.
    #[cfg(feature = "test-mode")]
    fn test_stall_for_ends(&mut self) {
        if self.test_stall_for.is_some_and(|(began, ms)| began.elapsed().as_millis() as u64 >= ms as u64) {
            self.test_stall_for = None;
            self.gpu.test_stall_release();
        }
    }
    pub fn reap(&mut self) {
        #[cfg(feature = "test-mode")]
        self.test_stall_for_ends();
        self.refresh_owed_reach();
        self.gpu.poll_completions();
        for resource in self.gpu.take_retired_resources() {
            if let Some(r) = self.retiring.iter_mut().find(|r| r.resource == resource) { r.done = true; }
        }
        let mut i = 0;
        while i < self.retiring.len() {
            let r = &mut self.retiring[i];
            // A detach the compositor asked for may have failed, or never have been
            // asked for, and the ledger keeps an id, its entry and its pins while a
            // link names it: for the life of the compositor's own context. So the
            // links are owed as an owed free's are, and its free is repeated, which
            // the device answers as no such resource.
            if r.done && !r.unlinking && !self.objects.links(r.resource).is_empty() {
                r.unlinking = self.gpu.owe_unsent_free(r.resource);
            }
            if r.done && !self.gpu.owes_free(r.resource) && self.objects.retired(r.ticket).is_ok() {
                let resource = r.resource;
                self.backings.retain(|b| b.resource != resource);
                self.retiring.swap_remove(i);
                #[cfg(feature = "test-mode")]
                if let Some(k) = self.test_latch_fired.iter().position(|&f| f == resource) {
                    self.test_latch_fired.swap_remove(k);
                    crate::backend::diagnostic(&alloc::format!(
                        "lictor: latch-lever resource {} retired after its stall (pins released)\n", resource));
                }
            } else { i += 1; }
        }
    }
    /// Used only after kernel END. Ordinary admission remains closed while a
    /// complete previous normal frame is rebound and flushed. The compositor
    /// must also observe the changed seat epoch and repaint after it resumes.
    /// Only synchronous work holds it (GPU-DESIGN 4.5.15), so neither a cursor
    /// queue poisoned on a live engine nor a client's poisoned chain costs the
    /// display.
    ///
    /// The frame is the client's, so whether it can be bound again is the
    /// client's to spoil (a backing detached, on a device that wants one) and
    /// is not the episode's to pay for: a frame the device REFUSES is given up
    /// and the output left blank until the client binds a frame again. A stall
    /// is no answer, so nothing is concluded from one and the caller asks again
    /// within the kernel's deadline; no chain a client parked reaches the device
    /// while the seat is out of NORMAL (`Gpu::hold_parked`). The one answer that
    /// leaves the seat unrestored on a live engine is a refused disable, which
    /// names nothing of a client's.
    pub fn restore(&mut self) -> Result<Restored, Unrestored> {
        if self.gpu.engine_dead() { return Err(Unrestored::Lost); }
        if !self.gpu.takes_commands() { return Err(Unrestored::Waiting); }
        let stalls = self.gpu.stalls();
        let frame = match self.presentation {
            Presentation::None => None,
            Presentation::Image { resource, width, height } =>
                Some((resource, self.rebind_image(resource, width, height))),
            Presentation::Blob { resource, width, height, format, stride } =>
                Some((resource, self.rebind_blob(resource, width, height, format, stride))),
        };
        match frame {
            Some((_, Ok(()))) => return Ok(Restored::Rebound),
            Some((resource, Err(_))) => match met(self.gpu.engine_dead(), stalls, self.gpu.stalls()) {
                Met::Dead => return Err(Unrestored::Lost),
                Met::Stalled => return Err(Unrestored::Waiting),
                Met::Refused => {
                    self.presentation = Presentation::None;
                    crate::backend::diagnostic(&alloc::format!(
                        "lictor: the compositor's frame (resource {}) was refused at the restore; the seat returns to a blank output\n",
                        resource));
                }
            },
            None => {}
        }
        match self.gpu.set_scanout_restore(0, 0, 0) {
            Ok(()) => {
                self.gpu.restores_blank = self.gpu.restores_blank.wrapping_add(1);
                Ok(Restored::Blank)
            }
            Err(_) => Err(match met(self.gpu.engine_dead(), stalls, self.gpu.stalls()) {
                Met::Stalled => Unrestored::Waiting,
                Met::Dead | Met::Refused => Unrestored::Lost,
            }),
        }
    }
    fn rebind_image(&mut self, resource: u32, width: u32, height: u32) -> Result<(), Error> {
        self.check(resource, Kind::Resource)?;
        self.test_restore_refusal()?;
        self.gpu.set_scanout_restore(resource, width, height)?;
        self.gpu.flush(resource, 0, 0, width, height)
    }
    /// The restore shot: the rebind is answered as refused, before it is sent.
    fn test_restore_refusal(&mut self) -> Result<(), Error> {
        #[cfg(feature = "test-mode")]
        if core::mem::take(&mut self.test_refuse_restore) {
            super::diagnostic("lictor: the restore's rebind refused (INJECTED by test-latch-restore)\n");
            return Err(Error::Hardware);
        }
        Ok(())
    }
    fn rebind_blob(&mut self, resource: u32, width: u32, height: u32, format: u32, stride: u32) -> Result<(), Error> {
        self.check(resource, Kind::Resource)?;
        self.test_restore_refusal()?;
        self.gpu.set_scanout_blob_restore(resource, width, height, format, stride)
    }
    /// The armed latch lever, asked of each pending request before the server
    /// admits it: a retirement of a resource created at `TEST_LATCH_SIZE`
    /// stalls the engine -- the state a command that missed its synchronous
    /// deadline leaves, met by a retirement exactly when the park decides it.
    /// The first shot's chain retires (revival); the second's is withheld
    /// (death). Each shot forgets the marks before it, so the next one needs
    /// a resource created after it.
    #[cfg(feature = "test-mode")]
    pub fn test_latch_consider(&mut self, request: &Request) {
        if self.test_latch_shots == 0 { return; }
        match *request {
            Request::DetachBacking { resource_id } | Request::ResourceUnref { resource_id }
                if self.test_latch_targets.contains(&resource_id) => {
                let hold = self.test_latch_shots == 1;
                self.test_latch_shots -= 1;
                self.test_latch_targets.clear();
                if self.gpu.test_latch_now(hold) { self.test_latch_fired.push(resource_id); }
            }
            _ => {}
        }
    }
    /// The same lever's input half: stops the serve loop as a synchronous wait stops
    /// it, and asks the device for nothing. The input thread stopped itself at the pass
    /// that read the key (`intake::test`), so the rings stay undrained until this ends.
    #[cfg(feature = "test-mode")]
    pub fn test_blind_loop(&self) {
        if !self.test_blind_armed { return; }
        super::diagnostic("lictor: serve loop stopped (INJECTED by test-latch-dead)\n");
        let _ = libthyla_rs::time::sleep(core::time::Duration::from_millis(TEST_BLIND_MS));
        super::intake::test::resume();
        super::diagnostic("lictor: serve loop resumed\n");
    }
    /// The same lever's seat half, one shot per trusted takeover in this
    /// order, so one boot walks every way an episode's return can go wrong.
    #[cfg(feature = "test-mode")]
    pub fn test_latch_seat_shot(&mut self) -> Option<SeatShot> {
        if self.test_restore_shots > 0 {
            self.test_restore_shots -= 1;
            return Some(SeatShot::RefuseRestore);
        }
        if self.test_chained_shots > 0 {
            let shot = if self.test_chained_shots == 2 { SeatShot::ControlThenCursor } else { SeatShot::CursorThenControl };
            self.test_chained_shots -= 1;
            return Some(shot);
        }
        let shot = match self.test_seat_shots {
            14 => SeatShot::StallAfterExclusion,
            13 => SeatShot::StallInPaint,
            12 => SeatShot::HoldAfterExclusion,
            11 => SeatShot::RefuseBind,
            10 => SeatShot::BehindReadback,
            9 => SeatShot::StallInFrame,
            8 => SeatShot::RefuseFrame,
            7 => SeatShot::HoldRestore,
            6 => SeatShot::CursorStall,
            5 => SeatShot::CursorAbandon,
            4 => SeatShot::RefuseRestored,
            3 => SeatShot::StallInRestore,
            2 => SeatShot::StallInsideRestore,
            1 => SeatShot::StallHeld,
            _ => return None,
        };
        self.test_seat_shots -= 1;
        Some(shot)
    }
    #[cfg(feature = "test-mode")]
    fn test_latch_mark(&mut self, resource_id: u32, w: u32, h: u32) {
        if self.test_latch_shots > 0 && (w, h) == TEST_LATCH_SIZE
            && !self.test_latch_targets.contains(&resource_id)
            && self.test_latch_targets.len() < TEST_LATCH_TARGETS {
            self.test_latch_targets.push(resource_id);
        }
    }
    /// What stands between `request` and its object, for a retirement: the
    /// device's chains that can reach that object, and no others.
    pub fn retirement_hold(&self, request: &Request) -> Hold {
        match request.retired_object() {
            Some(object) => self.gpu.retirement_hold(object, |ctx, res| self.objects.holds(ctx, res)),
            None => Hold::Clear,
        }
    }
    /// A retirement runs only once every chain that can reach its object has
    /// really retired (an abandoned chain does not qualify); the server parks
    /// it until then, and one admitted without it (`gpu_api::admit`: a hold
    /// nothing can clear, or the park bound) is refused here before any ledger
    /// change, so no `retiring` entry is left that `reap` could never finish --
    /// except a resource's free and a host object's retire, each taken as a debt
    /// the owed-free pass pays once no chain can reach it (`take_unref`,
    /// `take_ring`). The object's is answered Ok: its owner has given it back.
    pub fn execute(&mut self, connection: i64, request: Request) -> Result<Vec<u8>, Error> {
        let hold = self.retirement_hold(&request);
        if hold != Hold::Clear {
            // Answered as a refusal either way: the free has not happened.
            if let Request::ResourceUnref { resource_id } = request {
                if self.take_unref(self.owner, resource_id) { return Err(Error::Hardware); }
            }
            if let Request::RetireHost3dRing { resource_id } = request {
                if self.take_ring(self.owner, resource_id) {
                    let mut out = Vec::new();
                    Ok::<(), Error>(()).put(&mut out);
                    return Ok(out);
                }
            }
            self.refused_retirements += 1;
            if self.refused_retirements.is_power_of_two() {
                let why = if hold == Hold::Parks || self.gpu.engine_dead() {
                    "on a non-quiescent engine"
                } else {
                    "while a poisoned chain can reach its object"
                };
                crate::backend::diagnostic(&alloc::format!(
                    "lictor: retirement refused {} (pins kept; {} so far)\n",
                    why, self.refused_retirements));
            }
            return Err(Error::Hardware);
        }
        let mut out = Vec::new();
        match request {
            Request::Cursor { shape, scale, x, y, visible } => {
                self.gpu.cursor(shape, scale, x, y, visible).put(&mut out);
            }
            Request::Info => {
                Info { first: self.first, ..Info::from(&self.gpu) }.put(&mut out);
            }
            Request::PairProtocolSelftest => {
                // A test lever: a production service carries no selftest and
                // refuses the verb rather than run device work on request.
                #[cfg(feature = "test-mode")]
                self.gpu.pair_protocol_selftest().put(&mut out);
                #[cfg(not(feature = "test-mode"))]
                return Err(Error::BadField);
            }
            Request::QueryEdid => {
                let result = self.gpu.query_edid();
                result.put(&mut out);
            }
            Request::QueryDisplayInfo => {
                let result = self.gpu.query_display_info();
                result.put(&mut out);
            }
            Request::ResourceCreate2d { resource_id, w, h } => {
                if w == 0 || h == 0 || w > 8192 || h > 8192 { return Err(Error::BadField); }
                // Four bytes a pixel, on the compositor's account. A client's surface is
                // one of these too, and as much guest memory behind it is what bounds it.
                self.reserve_texture(resource_id, 0, Shape { target: 2, format: 1, width: w, height: h, ..Shape::default() })?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.resource_create_2d(resource_id, w, h);
                if result.is_err() { self.unreserve(resource_id, Kind::Resource, stalls); }
                #[cfg(feature = "test-mode")]
                if result.is_ok() { self.test_latch_mark(resource_id, w, h); }
                result.put(&mut out);
            }
            Request::AttachBacking { resource_id, backing } => {
                self.attach(connection, resource_id, backing).put(&mut out);
            }
            Request::DetachBacking { resource_id } => {
                self.check(resource_id, Kind::Resource)?;
                let result = self.gpu.detach_backing(resource_id);
                if result.is_ok() { self.backings.retain(|b| b.resource != resource_id); }
                result.put(&mut out);
            }
            Request::ResourceUnref { resource_id } => {
                self.run_step(self.owner, RetireStep::Unref(resource_id))?.put(&mut out);
            }
            Request::Condemn { res_id } => {
                self.check(res_id, Kind::Resource)?;
                let result = self.gpu.condemn(res_id);
                result.put(&mut out);
            }
            Request::ArmScanoutDisableRefusal => {
                let result = self.gpu.arm_scanout_disable_refusal();
                result.put(&mut out);
            }
            Request::TakeInjectedRefusal => {
                let result = self.gpu.take_injected_refusal();
                result.put(&mut out);
            }
            Request::CondemnedCount => {
                let result = self.gpu.condemned_count();
                result.put(&mut out);
            }
            Request::ResourceCreateBlob { .. } => {
                return Err(Error::BadField);
            }
            Request::CreateRingBlob { resource_id, backing, len } => {
                if backing.length != len as u64 { return Err(Error::BadField); }
                let pin = Pin::claim(connection, backing)?;
                if pin.count != 1 { return Err(Error::BadField); }
                self.reserve(resource_id, Kind::Resource)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.create_ring_blob(resource_id, pin.segments[0].pa, len);
                if result.is_ok() || !self.left_nothing(stalls) {
                    self.backings.push(Backing { resource: resource_id, _pin: pin });
                }
                if result.is_err() { self.unreserve(resource_id, Kind::Resource, stalls); }
                result.put(&mut out);
            }
            Request::CreateHost3dBlob { resource_id, ctx_id, blob_flags, len, blob_id } => {
                self.check(ctx_id, Kind::Context)?;
                if len == 0 || len as u64 > CTX_HOSTMEM_MAX { return Err(Error::BadField); }
                self.create_turn(ctx_id, blob_id)?;
                self.reserve_in(resource_id, ctx_id, len)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.create_host3d_blob(resource_id, ctx_id, blob_flags, len, blob_id);
                if result.is_err() { self.unreserve(resource_id, Kind::Resource, stalls); }
                result.put(&mut out);
            }
            Request::MapBlob { .. } => {
                return Err(Error::BadField);
            }
            Request::UnmapBlob { .. } => {
                return Err(Error::BadField);
            }
            Request::MintHost3dRing { res_id, ctx_id, len, blob_id } => {
                self.check(ctx_id, Kind::Context)?;
                if len == 0 || len as u64 > CTX_HOSTMEM_MAX { return Err(Error::BadField); }
                self.create_turn(ctx_id, blob_id)?;
                self.reserve_window(res_id, ctx_id, len)?;
                let stalls = self.gpu.stalls();
                let payer = self.objects.context_payer(ctx_id);
                let mut result = self.gpu.mint_host3d_ring(res_id, ctx_id, len, blob_id, payer);
                if result.is_err() { self.unreserve(res_id, Kind::Resource, stalls); }
                if matches!(result, Err(Error::TooManyResources)) { result = Err(self.no_place(ctx_id, len)); }
                let result = result.map(|ring| {
                    let soiled = soil(ring.va, ring.size);
                    let info = RingInfo { res_id: ring.res_id, size: ring.size, cache: ring.cache, soiled };
                    self.rings.push(Shared { host: ring, share: 0 }); info
                });
                result.put(&mut out);
            }
            Request::ShareHost3dRing { resource_id } => {
                self.check(resource_id, Kind::Resource)?;
                let ring = self.rings.iter_mut().find(|r| r.host.res_id == resource_id)
                    .ok_or(Error::BadField)?;
                ring.unshare();
                let share = unsafe { libthyla_rs::t_weft_share(ring.host.va, ring.host.size) };
                let result = u64::try_from(share).ok().filter(|&id| id != 0).ok_or(Error::Hardware);
                if let Ok(id) = result { ring.share = id; }
                result.put(&mut out);
            }
            Request::RetireHost3dRing { resource_id } | Request::DropHost3dRing { resource_id } => {
                self.run_step(self.owner, RetireStep::Ring(resource_id))?.put(&mut out);
            }
            Request::HostmemParkCount => {
                let result = self.gpu.hostmem_park_count();
                result.put(&mut out);
            }
            Request::HostmemReapCount => {
                let result = self.gpu.hostmem_reap_count();
                result.put(&mut out);
            }
            Request::CtxCreate { ctx_id, debug_name } => {
                if debug_name.len() > 64 { return Err(Error::BadField); }
                self.reserve(ctx_id, Kind::Context)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.ctx_create(ctx_id, &debug_name);
                if result.is_err() { self.unreserve(ctx_id, Kind::Context, stalls); }
                #[cfg(feature = "test-mode")]
                if result.is_ok() && debug_name == b"warp" && core::mem::take(&mut self.test_hold_orphaned) {
                    self.gpu.test_hold_ctx(None);
                }
                result.put(&mut out);
            }
            Request::CtxCreateVenus { ctx_id, payer } => {
                self.objects.reserve_context(self.owner, ctx_id, payer).map_err(Error::from)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.ctx_create_venus(ctx_id);
                if result.is_err() { self.unreserve(ctx_id, Kind::Context, stalls); }
                result.put(&mut out);
            }
            Request::CtxCreateCapset { ctx_id, capset_id, debug_name } => {
                if debug_name.len() > 64 { return Err(Error::BadField); }
                self.reserve(ctx_id, Kind::Context)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.ctx_create_capset(ctx_id, capset_id, &debug_name);
                if result.is_err() { self.unreserve(ctx_id, Kind::Context, stalls); }
                result.put(&mut out);
            }
            Request::CtxDestroy { ctx_id } => {
                self.run_step(self.owner, RetireStep::Destroy(ctx_id))?.put(&mut out);
            }
            Request::CtxAttachResource { ctx_id, resource_id } => {
                self.check(resource_id, Kind::Resource)?;
                self.check(ctx_id, Kind::Context)?;
                self.objects.attach(self.owner, ctx_id, resource_id).map_err(Error::from)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.ctx_attach_resource(ctx_id, resource_id);
                // Linked before the device answers; a failure that left
                // nothing unlinks, so the resource can still retire.
                if result.is_err() && self.left_nothing(stalls) {
                    let _ = self.objects.detached(self.owner, ctx_id, resource_id);
                }
                result.put(&mut out);
            }
            Request::CtxDetachResource { ctx_id, resource_id } => {
                self.run_step(self.owner, RetireStep::Detach { ctx_id, resource_id })?.put(&mut out);
            }
            Request::ResourceCreate3d { resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, payer } => {
                self.reserve_texture(resource_id, payer, Shape { target, format, width, height, depth, array_size, last_level, nr_samples })?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.resource_create_3d(resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags);
                if result.is_err() { self.unreserve(resource_id, Kind::Resource, stalls); }
                result.put(&mut out);
            }
            Request::SetScanout { resource_id, w, h } => {
                if resource_id != 0 { self.ordinary_resource(self.owner, resource_id)?; }
                let result = self.gpu.set_scanout_client(resource_id, w, h);
                if result.is_ok() { self.presented(if resource_id == 0 { Presentation::None } else { Presentation::Image { resource: resource_id, width: w, height: h } }); }
                result.put(&mut out);
            }
            Request::SetScanoutBlob { resource_id, w, h, format, stride } => {
                if resource_id != 0 { self.ordinary_resource(self.owner, resource_id)?; }
                let result = self.gpu.set_scanout_blob(resource_id, w, h, format, stride);
                if result.is_ok() { self.presented(if resource_id == 0 { Presentation::None } else { Presentation::Blob { resource: resource_id, width: w, height: h, format, stride } }); }
                result.put(&mut out);
            }
            Request::SetScanoutBlobThenFlush { resource_id, w, h, format, stride } => {
                if resource_id != 0 { self.ordinary_resource(self.owner, resource_id)?; }
                let result = self.gpu.set_scanout_blob_then_flush(resource_id, w, h, format, stride);
                if result.is_ok() { self.presented(if resource_id == 0 { Presentation::None } else { Presentation::Blob { resource: resource_id, width: w, height: h, format, stride } }); }
                result.put(&mut out);
            }
            Request::CreatePresentable { res_id, ctx_id, len, blob_id } => {
                self.check(ctx_id, Kind::Context)?;
                if len == 0 || len as u64 > CTX_HOSTMEM_MAX { return Err(Error::BadField); }
                self.create_turn(ctx_id, blob_id)?;
                self.reserve_in(res_id, ctx_id, len)?;
                let stalls = self.gpu.stalls();
                let result = self.gpu.create_presentable(res_id, ctx_id, len, blob_id);
                if result.is_err() { self.unreserve(res_id, Kind::Resource, stalls); }
                result.put(&mut out);
            }
            Request::Transfer { resource_id, offset, x, y, w, h } => {
                self.check(resource_id, Kind::Resource)?;
                let result = self.gpu.transfer(resource_id, offset, x, y, w, h);
                result.put(&mut out);
            }
            Request::Flush { resource_id, x, y, w, h } => {
                self.check(resource_id, Kind::Resource)?;
                let result = self.gpu.flush(resource_id, x, y, w, h);
                result.put(&mut out);
            }
            Request::TransferThenFlush { resource_id, offset, x, y, w, h } => {
                self.check(resource_id, Kind::Resource)?;
                let result = self.gpu.transfer_then_flush(resource_id, offset, x, y, w, h);
                result.put(&mut out);
            }
            Request::Submit3d { ctx_id, ctx_pub, stream, ring_idx } => {
                self.check(ctx_id, Kind::Context)?;
                if stream.len() > 0x9000 - 32 || stream.len() % 4 != 0 { return Err(Error::BadField); }
                if ring_idx > 3 { return Err(Error::BadField); }
                let result = self.gpu.submit_3d(ctx_id, ctx_pub, &stream, ring_idx);
                result.put(&mut out);
            }
            Request::Submit3dSync { ctx_id, stream } => {
                self.check(ctx_id, Kind::Context)?;
                if stream.len() > 0x9000 - 32 || stream.len() % 4 != 0 { return Err(Error::BadField); }
                let result = self.gpu.submit_3d_sync(ctx_id, &stream);
                result.put(&mut out);
            }
            Request::TransferTo3dSync { ctx_id, res_id, w, h, stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_to_3d_sync(ctx_id, res_id, w, h, stride);
                result.put(&mut out);
            }
            Request::TransferTo3dBoxSync { ctx_id, res_id, x, y, w, h, offset, stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_to_3d_box_sync(ctx_id, res_id, x, y, w, h, offset, stride);
                result.put(&mut out);
            }
            Request::Transfer3d { to_host, ctx_id, ctx_pub, res_id, level, x, y, z, w, h, d, offset, stride, layer_stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_3d(to_host, ctx_id, ctx_pub, res_id, level, x, y, z, w, h, d, offset, stride, layer_stride);
                result.put(&mut out);
            }
            Request::TransferFrom3dComp { ctx_id, ctx_pub, res_id, w, h, stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_from_3d_comp(ctx_id, ctx_pub, res_id, w, h, stride);
                result.put(&mut out);
            }
            Request::TransferFrom3dSync { ctx_id, res_id, w, h, stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_from_3d_sync(ctx_id, res_id, w, h, stride);
                result.put(&mut out);
            }
            Request::TransferFrom3dBoxSync { ctx_id, res_id, x, y, w, h, offset, stride } => {
                self.check(res_id, Kind::Resource)?;
                if ctx_id != 0 { self.check(ctx_id, Kind::Context)?; }
                let result = self.gpu.transfer_from_3d_box_sync(ctx_id, res_id, x, y, w, h, offset, stride);
                result.put(&mut out);
            }
            Request::PollCompletions => {
                self.refresh_owed_reach();
                let result = self.gpu.poll_completions();
                result.put(&mut out);
            }
            Request::TakeCompletions => {
                let result = self.gpu.take_completions();
                result.put(&mut out);
            }
            Request::TakeVindications => {
                let result = self.gpu.take_vindications();
                result.put(&mut out);
            }
            Request::TestHoldCtx { ctx_pub } => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_hold_ctx(ctx_pub); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestHoldCtxCurrent => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_hold_ctx_current(); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestAbandonCtx { ctx_pub } => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_abandon_ctx(ctx_pub); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestHoldCtxDied { ctx_pub } => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_hold_ctx_died(ctx_pub); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestAbandonedTotal => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_abandoned_total(); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::FencedHeld => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.fenced_held(); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestFencedFree => {
                #[cfg(feature = "test-mode")] { let result = self.gpu.test_fenced_free(); result.put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestArmLatch => {
                #[cfg(feature = "test-mode")] {
                    if !self.test_declared { return Err(self.test_undeclared(0, crate::gpu_api::TEST_LEVERS_WORD)); }
                    self.test_latch_shots = 2; self.test_seat_shots = 14;
                    self.test_blind_armed = true;
                    super::intake::test::arm();
                    ().put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestArmChained => {
                #[cfg(feature = "test-mode")] {
                    if !self.test_chained_declared { return Err(self.test_undeclared(1, crate::gpu_api::TEST_CHAINED_WORD)); }
                    self.test_chained_shots = 2; ().put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestArmRestore => {
                #[cfg(feature = "test-mode")] {
                    if !self.test_restore_declared { return Err(self.test_undeclared(2, crate::gpu_api::TEST_RESTORE_WORD)); }
                    self.test_restore_shots = 1; ().put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestStallShot => {
                #[cfg(feature = "test-mode")] { self.test_stall_shot_for = Some(connection); ().put(&mut out); }
                #[cfg(not(feature = "test-mode"))] { return Err(Error::BadField); }
            }
            Request::TestOwedDefer { ctx_id, on } => {
                #[cfg(feature = "test-mode")] {
                    // One context at a time; only its own arm ends it early.
                    self.check(ctx_id, Kind::Context)?;
                    let current = self.test_owed_deferred();
                    let done = if !on {
                        let mine = current == Some(ctx_id);
                        if mine { self.test_owed_defer = None; }
                        mine
                    } else if current.is_some_and(|c| c != ctx_id) || self.test_owed_defers == 0 {
                        false
                    } else {
                        self.test_owed_defers -= 1;
                        self.test_owed_defer = Some((ctx_id, libthyla_rs::time::Instant::now()));
                        true
                    };
                    done.put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { let _ = (ctx_id, on); return Err(Error::BadField); }
            }
            Request::TestOwedStall { resource_id } => {
                #[cfg(feature = "test-mode")] {
                    // One shot at a time, on a live resource of the caller's.
                    self.check(resource_id, Kind::Resource)?;
                    let armed = self.test_owed_stall_aimed().is_none() && self.test_owed_stalls > 0;
                    if armed {
                        self.test_owed_stalls -= 1;
                        self.test_owed_stall = Some((resource_id, libthyla_rs::time::Instant::now()));
                    }
                    armed.put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { let _ = resource_id; return Err(Error::BadField); }
            }
            Request::TestStallFor { ms } => {
                #[cfg(feature = "test-mode")] {
                    if !self.test_stall_for_declared { return Err(self.test_undeclared(3, crate::gpu_api::TEST_STALL_FOR_WORD)); }
                    if ms == 0 || ms > crate::gpu_api::TEST_STALL_FOR_MAX_MS || self.test_stall_for.is_some() || !self.gpu.test_latch_now(true) {
                        return Err(Error::BadField);
                    }
                    self.test_stall_for = Some((libthyla_rs::time::Instant::now(), ms)); ().put(&mut out);
                }
                #[cfg(not(feature = "test-mode"))] { let _ = ms; return Err(Error::BadField); }
            }
            Request::CompSlotState => {
                let result = self.gpu.comp_slot_state();
                result.put(&mut out);
            }
            Request::CtxFencesInFlight { ctx_pub } => {
                let result = self.gpu.ctx_fences_in_flight(ctx_pub);
                result.put(&mut out);
            }
            Request::CtxHasPoisonedSlot { ctx_pub } => {
                let result = self.gpu.ctx_has_poisoned_slot(ctx_pub);
                result.put(&mut out);
            }
            Request::FencedInFlight => {
                // Parked chains included: the compositor's pump publishes them.
                let result = self.gpu.fenced_outstanding();
                result.put(&mut out);
            }
            Request::EngineDead => {
                let result = self.gpu.engine_dead();
                result.put(&mut out);
            }
            Request::FreesOwed => {
                let retiring = u32::try_from(self.retiring.len()).unwrap_or(u32::MAX);
                Frees { retiring, ..self.gpu.frees_owed() }.put(&mut out);
            }
            Request::TextureUse => {
                let (all, program_peak, all_peak) = self.objects.texture_census();
                TextureUse { all, program_peak, all_peak }.put(&mut out);
            }
            Request::TextureRoom { target, format, width, height, depth, array_size, last_level, nr_samples, payer } => {
                self.texture_room(payer, Shape { target, format, width, height, depth, array_size, last_level, nr_samples }).map(|_| ()).put(&mut out);
            }
            Request::Keymap { .. } | Request::InputInfo { .. } => {
                return Err(Error::BadField);
            }
            Request::InputDrain { .. } => {
                return Err(Error::BadField);
            }
            Request::SeatState | Request::SeatQuiesced { .. } => {
                return Err(Error::BadField);
            }
        }
        self.reap();
        Ok(out)
    }
    pub fn ring(&self, resource: u32) -> Option<&HostRing> {
        self.check(resource, Kind::Resource).ok()?;
        self.rings.iter().map(|r| &r.host).find(|r| r.res_id == resource)
    }
}
