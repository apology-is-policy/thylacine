//! Compile the shipped compositor admission body against controlled boundary
//! adapters. This tests its ordering, not the kernel syscall implementation.
//! rustc --edition=2021 --test tools/host-tests/interaction-admission.rs -o /tmp/hi-admission
extern crate alloc;
extern crate self as libhalcyon;
extern crate self as libthyla_rs;
#[path = "../../usr/lib/libthyla-rs/src/pty_interaction.rs"]
mod abi;
#[path = "../../usr/lib/libhalcyon/src/interaction_control.rs"]
pub mod interaction_control;
#[path = "../../usr/lib/libhalcyon/src/interaction_events.rs"]
pub mod interaction_events;
pub mod layout { pub const MAX_PANES: usize = 32; }
const E_IO:u32=5;
pub use abi::TPtyInteractionState;
use interaction_control::{Op, Reply, Request};
use std::cell::RefCell;
pub const T_POLLIN: u16 = 1;
pub const T_POLLHUP: u16 = 16;
pub const T_POLLERR: u16 = 8;
pub const T_POLLNVAL: u16 = 32;
pub struct TPollFd {
    pub fd: i32,
    pub events: u16,
    pub revents: u16,
}
pub mod ninep {
    pub const E_PERM: u32 = 1;
    pub const E_NOENT: u32 = 2;
    pub const E_NOMEM: u32 = 12;
    pub const E_BUSY: u32 = 16;
    pub const E_INVAL: u32 = 22;
}
pub mod err {
    #[derive(Clone, Copy, Debug)]
    pub enum Error {
        WouldBlock,
        Denied,
        Missing,
        Full,
    }
    impl Error {
        pub fn as_errno(self) -> i32 {
            match self {
                Self::WouldBlock => 11,
                Self::Denied => 1,
                Self::Missing => 2,
                Self::Full => 12,
            }
        }
    }
}
#[derive(Default)]
struct Kernel {
    state: TPtyInteractionState,
    ack_fails: bool,
    watch_fails: bool,
    ready: bool,
    watch_eof: bool,
    unbinds: usize,
    closed: usize,
    checks: usize,
}
thread_local! {static K:RefCell<Kernel>=RefCell::new(Kernel::default());}
pub mod pty_observer {
    use super::*;
    #[derive(Clone, Copy)]
    pub struct BindingId(u64);
    impl BindingId {
        pub fn from_locator(n: u64) -> Result<Self, err::Error> {
            if n == 0 || n > i64::MAX as u64 {
                Err(err::Error::Denied)
            } else {
                Ok(Self(n))
            }
        }
        pub fn locator(self) -> u64 {
            self.0
        }
        pub fn state(self) -> Result<TPtyInteractionState, err::Error> {
            K.with(|k| {
                let k = k.borrow();
                if k.state.binding_id == self.0 && k.state.flags & 1 != 0 {
                    Ok(k.state)
                } else {
                    Err(err::Error::Missing)
                }
            })
        }
        pub fn unbind(self) -> Result<(), err::Error> {
            K.with(|k| k.borrow_mut().unbinds += 1);
            Ok(())
        }
        pub fn watch(self) -> Result<Watch, err::Error> {
            K.with(|k| {
                if k.borrow().watch_fails {
                    Err(err::Error::Full)
                } else {
                    Ok(Watch)
                }
            })
        }
        pub fn acknowledge(self, epoch: u64, subject: u64) -> Result<(), err::Error> {
            K.with(|k| {
                let mut k = k.borrow_mut();
                if k.ack_fails || k.state.foreground_epoch != epoch || subject != 30 {
                    return Err(err::Error::Denied);
                }
                k.state.flags = 3;
                k.state.subject_stripes = subject;
                Ok(())
            })
        }
        pub fn check(self, epoch: u64, subject: u64) -> Result<(), err::Error> {
            K.with(|k| {
                let mut k = k.borrow_mut();
                k.checks += 1;
                if k.state.foreground_epoch == epoch
                    && k.state.subject_stripes == subject
                    && k.state.flags == 3
                {
                    Ok(())
                } else {
                    Err(err::Error::Denied)
                }
            })
        }
    }
    pub struct Watch;
    impl Watch {
        pub fn as_raw_fd(&self) -> i32 {
            100
        }
        pub fn read(&mut self) -> Result<Option<TPtyInteractionState>, err::Error> {
            K.with(|k| {
                let mut k = k.borrow_mut();
                if k.watch_eof {
                    Ok(None)
                } else if k.ready {
                    k.ready = false;
                    Ok(Some(k.state))
                } else {
                    Err(err::Error::WouldBlock)
                }
            })
        }
    }
    impl Drop for Watch {
        fn drop(&mut self) {
            K.with(|k| k.borrow_mut().closed += 1);
        }
    }
}
mod pane {
    pub const MAX_PANES: usize = 2;
    pub enum Kind {
        Leaf { surface: Option<usize> },
    }
}
struct Node {
    kind: pane::Kind,
}
struct Layout {
    epoch: u64,
    leaf: u32,
    node: Node,
    focused: Option<usize>,
    /// The surfaces with a leaf besides surface 0, which has `leaf`.
    tiles: Vec<usize>,
}
impl Layout {
    fn hosted_leaves(&self) -> Vec<(usize, usize)> {
        let own = matches!(self.node.kind, pane::Kind::Leaf { surface: Some(_) });
        let all = own.then_some(0).into_iter().chain(self.tiles.iter().copied());
        all.enumerate().collect()
    }
    fn slot_of_id(&self, n: u32) -> Option<usize> {
        (n == self.leaf).then_some(0)
    }
    fn get(&self, n: usize) -> Option<&Node> {
        (n == 0).then_some(&self.node)
    }
    fn focus(&mut self, slot: usize) -> bool {
        self.focused = Some(slot);
        self.epoch += 1;
        true
    }
    fn focused_surface(&self) -> Option<usize> {
        self.focused
    }
    /// Surface n stands in leaf 10 + n.
    fn focused_id(&self) -> Option<u32> {
        self.focused.map(|n| 10 + n as u32)
    }
}
#[derive(Clone, Copy)]
struct Surface {
    owner_conn: u64,
    owner_peer: u64,
    gen: u32,
}
struct Gpu {
    seat: u64,
    phase: u32,
}
impl Gpu {
    fn seat_state(&self) -> Result<(u64, u32), ()> {
        Ok((self.seat, self.phase))
    }
}
struct Comp {
    layout: Layout,
    gpu: Gpu,
    surface: Surface,
    /// Surfaces 1 and up, as other processes made them.
    others: Vec<Option<Surface>>,
    declared: u64,
    interaction_seat: Option<u64>,
    interactions: [Option<interaction::Binding>; 2],
    owners: [Option<interaction::Owner>; 2],
    touched: u64,
    ordered: [Option<interaction::Feed>; 2],
    next_ordered: u64,
}
impl Comp {
    fn session_declared(&self, c: u64) -> bool {
        c == self.declared
    }
    fn surf(&self, n: usize) -> Option<&Surface> {
        match n.checked_sub(1) {
            None => Some(&self.surface),
            Some(i) => self.others.get(i)?.as_ref(),
        }
    }
}
struct Fid {
    interaction: Option<interaction::Transaction>,
}
struct Conn {
    conn_id: u64,
    fids: [Option<Fid>; 1],
}
#[path = "../../usr/tapestryd/src/interaction.rs"]
mod interaction;
fn setup() -> (Comp, Request) {
    K.with(|k| {
        *k.borrow_mut() = Kernel {
            state: TPtyInteractionState {
                version: 1,
                flags: 1,
                binding_id: 10,
                binder_pid: 20,
                foreground_epoch: 1,
                ..Default::default()
            },
            ..Default::default()
        }
    });
    (
        Comp {
            layout: Layout {
                epoch: 1,
                leaf: 2,
                node: Node {
                    kind: pane::Kind::Leaf { surface: Some(0) },
                },
                focused: Some(0),
                tiles: vec![],
            },
            gpu: Gpu { seat: 1, phase: 0 },
            surface: Surface {
                owner_conn: 3,
                owner_peer: 77,
                gen: 1,
            },
            others: vec![],
            declared: 3,
            interaction_seat: None,
            interactions: [None, None],
            owners: [None, None],
            touched: 0,
            ordered: [None,None],
            next_ordered: 1,
        },
        Request {
            op: Op::Bind,
            request: 1,
            leaf: 2,
            binder_pid: 20,
            binding: 10,
            foreground: 0,
            subject: 0,
            controller: 0,
            context: 0,
            epoch: 0,
        },
    )
}
fn active() -> (Comp, Request) {
    let (mut c, r) = setup();
    c.interaction_request(3, r).unwrap();
    let p = Request {
        op: Op::Publish,
        binder_pid: 0,
        foreground: 1,
        subject: 30,
        controller: 1,
        context: 1,
        epoch: 1,
        ..r
    };
    c.interaction_request(3, p).unwrap();
    (c, p)
}
fn check(c: &mut Comp, p: Request) -> bool {
    c.interaction_request(3, Request { op: Op::Check, ..p })
        .is_ok()
}
fn watch(c: &mut Comp, revents: u16) {
    c.interaction_ready(&[TPollFd {
        fd: 100,
        events: T_POLLIN,
        revents,
    }]);
}
#[test]
fn only_declared_exact_surface_and_real_host() {
    let (mut c, r) = setup();
    assert!(c.interaction_request(4, r).is_err());
    c.surface.owner_conn = 4;
    assert!(c.interaction_request(3, r).is_err());
    c.surface.owner_conn = 3;
    assert!(c
        .interaction_request(
            3,
            Request {
                binder_pid: 99,
                ..r
            }
        )
        .is_err());
    assert!(c.interaction_request(3, Request { leaf: 99, ..r }).is_err());
    c.interaction_request(3, r).unwrap();
    assert!(c.interaction_request(3, r).is_err());
}
#[test]
fn watcher_allocation_failure_leaves_no_half_binding() {
    let (mut c, r) = setup();
    K.with(|k| k.borrow_mut().watch_fails = true);
    assert!(c.interaction_request(3, r).is_err());
    assert!(c.interactions.iter().all(Option::is_none));
    K.with(|k| {
        let mut k = k.borrow_mut();
        assert_eq!(k.unbinds, 0);
        k.watch_fails = false
    });
    c.interaction_request(3, r).unwrap();
}
#[test]
fn successful_admission_carries_fresh_focus_and_seat() {
    let (mut c, p) = active();
    c.layout.epoch = 5;

    let r = c
        .interaction_request(
            3,
            Request {
                op: Op::Check,
                request: 99,
                ..p
            },
        )
        .unwrap();
    assert_eq!((r.request, r.focus, r.seat, r.foreground), (99, 5, 1, 1));
}
#[test]
fn background_and_wrong_context_never_reach_kernel_check() {
    let (mut c, p) = active();
    c.layout.focused = None;
    assert!(!check(&mut c, p));
    c.layout.focused = Some(0);
    for q in [
        Request { subject: 31, ..p },
        Request { controller: 2, ..p },
        Request { context: 2, ..p },
        Request { epoch: 2, ..p },
    ] {
        assert!(!check(&mut c, q));
    }
    K.with(|k| assert_eq!(k.borrow().checks, 0));
    assert!(check(&mut c, p));
}
#[test]
fn failed_replacement_revokes_old_context() {
    let (mut c, p) = active();
    K.with(|k| k.borrow_mut().ack_fails = true);
    assert!(c
        .interaction_request(3, Request { controller: 2, ..p })
        .is_err());
    assert!(!check(&mut c, p));
}
#[test]
fn publish_generation_and_context_replay_refused() {
    let (mut c, p) = active();
    assert!(c.interaction_request(3, p).is_err());
    let newer = Request {
        epoch: 2,
        context: 2,
        ..p
    };
    c.interaction_request(3, newer).unwrap();
    assert!(!check(&mut c, p));
    assert!(check(&mut c, newer));
}
#[test]
fn foreground_a_b_a_cannot_reuse_controller() {
    let (mut c, p) = active();
    K.with(|k| {
        let mut k = k.borrow_mut();
        k.state.foreground_epoch = 3;
        k.state.flags = 1;
        k.ready = true
    });
    watch(&mut c, T_POLLIN);
    assert!(!check(&mut c, p));
    assert!(c
        .interaction_request(
            3,
            Request {
                foreground: 3,
                epoch: 2,
                ..p
            }
        )
        .is_err());
    let next = Request {
        foreground: 3,
        controller: 2,
        ..p
    };
    c.interaction_request(3, next).unwrap();
    assert!(check(&mut c, next));
}
#[test]
fn fresh_state_detects_handover_without_poll_delivery() {
    let (mut c, p) = active();
    K.with(|k| {
        let mut k = k.borrow_mut();
        k.state.foreground_epoch = 2;
        k.state.flags = 1;
    });
    assert!(!check(&mut c, p));
}
#[test]
fn surface_reuse_retires_watch_and_binding() {
    let (mut c, p) = active();
    c.surface.gen += 1;
    c.interaction_sweep();
    assert!(!check(&mut c, p));
    K.with(|k| assert_eq!((k.borrow().closed, k.borrow().unbinds), (1, 1)));
}
#[test]
fn hup_and_eof_retire_but_wouldblock_does_not() {
    let (mut c, p) = active();
    watch(&mut c, T_POLLIN);
    assert!(check(&mut c, p));
    watch(&mut c, T_POLLHUP);
    assert!(!check(&mut c, p));
    drop(c);
    let (mut c, p) = active();
    K.with(|k| k.borrow_mut().watch_eof = true);
    watch(&mut c, T_POLLIN);
    assert!(!check(&mut c, p));
}
#[test]
fn sak_and_exhausted_focus_fail_closed() {
    let (mut c, p) = active();
    c.gpu.phase = 1;
    assert!(!check(&mut c, p));
    c.gpu.phase = 0;
    assert!(!check(&mut c, p));
    c.interaction_request(3, Request { controller: 2, ..p })
        .unwrap();
    c.layout.epoch = u64::MAX;
    assert!(!check(&mut c, Request { controller: 2, ..p }));
}
#[test]
fn reusable_fid_exact_replay_and_decode_gate() {
    let (mut c, r) = setup();
    let mut conn = Conn {
        conn_id: 3,
        fids: [Some(Fid { interaction: None })],
    };
    assert!(conn.interaction_control(&mut c, 0, b"HIA1").is_err());
    conn.interaction_control(&mut c, 0, &r.encode()).unwrap();
    let saved = conn.fids[0].as_ref().unwrap().interaction;
    assert!(conn.interaction_control(&mut c, 0, &r.encode()).is_ok());
    assert_eq!(conn.fids[0].as_ref().unwrap().interaction, saved);
    // Same ID with a changed body is neither a retry nor a new decision.
    assert!(conn.interaction_control(&mut c, 0, &Request {leaf:99,..r}.encode()).is_err());
    // A newer failed Bind is remembered, so removing the original binding
    // cannot turn a retry of that failure into a successful new Bind.
    let newer = Request {request:r.request+1,..r};
    assert!(conn.interaction_control(&mut c, 0, &newer.encode()).is_err());
    c.interactions = [None,None];
    assert!(conn.interaction_control(&mut c, 0, &newer.encode()).is_err());
    assert!(conn.interaction_control(&mut c, 0, &r.encode()).is_err());
    conn.interaction_control(&mut c, 0, &Request {request:newer.request+1,..r}.encode()).unwrap();
}

/// Process 40 has tiles 1 and 2, process 50 tile 3, and surface 4 of process 60 has
/// none. The focus is on tile 1, and a key was pressed there.
fn owners() -> (Comp, Request) {
    let (mut c, _) = setup();
    c.others = [40, 40, 50, 60]
        .map(|peer| Some(Surface { owner_conn: 100 + peer, owner_peer: peer, gen: 1 }))
        .to_vec();
    c.layout.tiles = vec![1, 2, 3];
    c.layout.focused = Some(1);
    c.interaction_on_seat(c.gpu.seat);
    c.interaction_touched(1);
    (c, by_owner(1, 40))
}
fn by_owner(controller: u64, subject: u64) -> Request {
    Request {
        op: Op::BindOwner,
        request: controller,
        leaf: 0,
        binder_pid: 0,
        binding: interaction_control::owner_binding(controller).unwrap(),
        foreground: 0,
        subject,
        controller,
        context: 8,
        epoch: 9,
    }
}
fn focus(c: &mut Comp, n: Option<usize>) {
    c.layout.focused = n;
    c.layout.epoch += 1;
    c.interaction_sweep();
}
/// The focus goes there, and somebody presses a key.
fn used(c: &mut Comp, n: usize) {
    focus(c, Some(n));
    c.interaction_touched(n);
}
/// By a loss whose epoch no record can hold.
fn poison(c: &mut Comp) {
    let epoch = std::mem::replace(&mut c.layout.epoch, u64::MAX);
    let at = c.layout.focused.take();
    c.interaction_sweep();
    (c.layout.epoch, c.layout.focused) = (epoch, at);
}
fn heard(c: &mut Comp) -> Option<interaction_events::Body> {
    c.ordered_pop(3).unwrap().map(|r| r.body)
}
#[test]
fn an_owner_binds_only_with_a_tile_it_made_itself() {
    let (mut c, r) = owners();
    assert_eq!(c.interaction_request(4, r), Err(1), "not the declared session");
    assert_eq!(c.interaction_request(3, by_owner(1, 60)), Err(2), "a surface without a tile");
    assert_eq!(c.interaction_request(3, by_owner(1, 99)), Err(2), "a process without a surface");
    assert_eq!(c.interaction_request(3, by_owner(1, 77)), Err(2), "the session's own tiles are terminals");
    let q = c.interaction_request(3, r).unwrap();
    assert_eq!((q.op, q.request, q.focus, q.seat, q.foreground), (Op::BindOwner, 1, 1, 1, 0));
    assert!(check(&mut c, r));
    K.with(|k| assert_eq!((k.borrow().checks, k.borrow().unbinds), (0, 0), "no terminal has a part in it"));
}
#[test]
fn an_owner_is_admitted_on_any_of_its_tiles_and_on_no_other() {
    let (mut c, r) = owners();
    c.interaction_request(3, r).unwrap();
    c.interaction_request(3, by_owner(2, 50)).unwrap();
    for (at, first, second) in [(Some(1), true, false), (Some(2), true, false), (Some(3), false, true),
        (Some(0), false, false), (Some(4), false, false), (None, false, false)] {
        focus(&mut c, at);
        if let Some(n) = at {
            c.interaction_touched(n);
        }
        assert_eq!((check(&mut c, r), check(&mut c, by_owner(2, 50))), (first, second), "{at:?}");
    }
    used(&mut c, 1);
    for wrong in [
        Request { subject: 50, ..r },
        Request { context: 7, ..r },
        Request { epoch: 8, ..r },
        by_owner(3, 40),
    ] {
        assert_eq!(check(&mut c, wrong), false, "{wrong:?}");
    }
    c.declared = 4;
    assert!(!check(&mut c, r));
}
#[test]
fn a_later_registration_replaces_an_owner_s_and_an_earlier_one_is_refused() {
    use interaction_events::Body;
    let (mut c, _) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    let r = by_owner(5, 40);
    c.interaction_request(3, r).unwrap();
    for old in [5, 4] {
        assert_eq!(c.interaction_request(3, by_owner(old, 40)), Err(22));
        assert_eq!(c.interaction_request(3, by_owner(old, 50)), Err(22));
    }
    assert_eq!(check(&mut c, r), true, "a refusal takes nothing away");
    let next = by_owner(6, 40);
    c.interaction_request(3, next).unwrap();
    assert_eq!(heard(&mut c), Some(Body::Retired { leaf: 0, binding: r.binding }));
    assert!(!check(&mut c, r) && check(&mut c, next));
    // Two slots: the replacement took its own, so there is one for another process.
    c.interaction_request(3, by_owner(7, 50)).unwrap();
    c.layout.tiles.push(4);
    assert_eq!(c.interaction_request(3, by_owner(8, 60)), Err(12));
    assert!(check(&mut c, next));
}
#[test]
fn an_owner_ends_with_its_last_tile_and_with_its_session() {
    use interaction_events::Body;
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    c.interaction_request(3, r).unwrap();
    c.others[0] = None;
    (c.layout.tiles, c.layout.focused) = (vec![2, 3], Some(2));
    c.interaction_sweep();
    assert_eq!(heard(&mut c), Some(Body::FocusGained { leaf: 12, binding: r.binding }));
    assert_eq!(c.ordered_pop(3), Ok(None), "it has another tile, and the focus there");
    // The slot of its other surface now holds another process's.
    c.others[1] = c.others[2];
    c.interaction_sweep();
    assert_eq!(heard(&mut c), Some(Body::Retired { leaf: 0, binding: r.binding }));
    assert!(c.owners.iter().all(Option::is_none));
    let (mut c, r) = owners();
    c.interaction_request(3, r).unwrap();
    c.declared = 4;
    c.interaction_sweep();
    c.declared = 3;
    assert!(!check(&mut c, r));
}
#[test]
fn a_focus_that_the_layout_moves_itself_and_gives_back_is_told() {
    use interaction_events::Body;
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    used(&mut c, 1);
    c.interaction_request(3, r).unwrap();
    c.refocus(3);
    let epoch = c.layout.epoch;
    c.refocus(1);
    c.interaction_sweep();
    assert_eq!(heard(&mut c), Some(Body::FocusLost { leaf: 0, binding: r.binding, epoch }));
    assert_eq!(heard(&mut c), Some(Body::FocusGained { leaf: 11, binding: r.binding }));
    assert_eq!(check(&mut c, r), false, "the press was before the focus went");
    c.interaction_touched(1);
    assert_eq!(check(&mut c, r), true, "it has the focus again");
}
#[test]
fn an_owner_loses_the_focus_when_the_last_of_its_tiles_does() {
    use interaction_events::Body;
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    c.interaction_request(3, r).unwrap();
    focus(&mut c, Some(2));
    focus(&mut c, Some(2));
    let gained = |leaf| Some(Body::FocusGained { leaf, binding: r.binding });
    assert_eq!(heard(&mut c), gained(12));
    assert_eq!(c.ordered_pop(3), Ok(None), "from one of its tiles to another is no loss");
    let lost = |epoch| Body::FocusLost { leaf: 0, binding: r.binding, epoch };
    focus(&mut c, Some(3));
    let away = c.layout.epoch;
    assert_eq!(heard(&mut c), Some(lost(away)));
    focus(&mut c, None);
    assert_eq!(c.ordered_pop(3), Ok(None), "once");
    // Its tile closes under it: the surface is gone before the focus is looked at.
    focus(&mut c, Some(1));
    assert_eq!(heard(&mut c), gained(11));
    c.others[0] = None;
    focus(&mut c, Some(0));
    let epoch = c.layout.epoch;
    assert_eq!(heard(&mut c), Some(lost(epoch)));
    // The other takes the focus and closes onto a pane that nothing is in.
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    c.interaction_request(3, r).unwrap();
    c.others[0] = None;
    c.layout.tiles = vec![2, 3];
    focus(&mut c, None);
    let away = c.layout.epoch;
    focus(&mut c, Some(2));
    assert_eq!(heard(&mut c), Some(lost(away)), "its focus was away in between");
}
/// As the session does it: by the stream it hears the answer from.
#[test]
fn the_session_hears_which_tile_of_a_program_has_the_focus() {
    use interaction_events::Body;
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    let mut conn = Conn { conn_id: 3, fids: [Some(Fid { interaction: None })] };
    conn.ordered_control(&mut c, 0, &r.encode()).unwrap();
    let decided = |b: Option<Body>| matches!(b, Some(Body::Decision { result: Ok(_), .. }));
    let gained = |leaf| Some(Body::FocusGained { leaf, binding: r.binding });
    assert_eq!(decided(heard(&mut c)), true, "the binding first");
    assert_eq!(heard(&mut c), gained(11), "it registered with the focus");
    conn.ordered_control(&mut c, 0, &Request { op: Op::Check, request: 2, ..r }.encode()).unwrap();
    assert_eq!(decided(heard(&mut c)), true);
    assert_eq!(heard(&mut c), None, "told once");
    // A second program registers without it, and gets it.
    let other = Request { request: 3, ..by_owner(2, 50) };
    conn.ordered_control(&mut c, 0, &other.encode()).unwrap();
    assert_eq!(decided(heard(&mut c)), true);
    assert_eq!(heard(&mut c), None, "it has not the focus");
    focus(&mut c, Some(3));
    let epoch = c.layout.epoch;
    assert_eq!(heard(&mut c), Some(Body::FocusLost { leaf: 0, binding: r.binding, epoch }));
    assert_eq!(heard(&mut c), Some(Body::FocusGained { leaf: 13, binding: other.binding }));
    // The same tile again is a gain again. It may stand before the other one's loss.
    focus(&mut c, Some(1));
    let epoch = c.layout.epoch;
    assert_eq!(heard(&mut c), gained(11));
    assert_eq!(heard(&mut c), Some(Body::FocusLost { leaf: 0, binding: other.binding, epoch }));
    assert_eq!(heard(&mut c), None);
}
#[test]
fn an_owner_does_not_outlive_the_seat_or_its_stream() {
    use interaction_events::Body;
    let (mut c, r) = owners();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    c.interaction_request(3, r).unwrap();
    c.gpu.seat += 1;
    c.interaction_on_seat(c.gpu.seat);
    c.interaction_touched(1);
    assert_eq!(check(&mut c, r), false, "the seat it was made on is over");
    assert_eq!(heard(&mut c), Some(Body::Reset));
    c.interaction_request(3, by_owner(2, 40)).unwrap();
    for _ in 0..1000 {
        focus(&mut c, None);
        used(&mut c, 1);
    }
    assert_eq!(check(&mut c, by_owner(2, 40)), true, "no program can fill the journal");
    poison(&mut c);
    assert_eq!(c.ordered_pop(3), Err(E_IO), "a journal that failed");
    c.interaction_touched(1);
    assert_eq!(check(&mut c, by_owner(2, 40)), false, "its stream failed");
    c.ordered_remove(3);
    c.ordered_install(3).unwrap();
    let last = by_owner(3, 40);
    c.interaction_request(3, last).unwrap();
    c.interaction_touched(1);
    assert_eq!(check(&mut c, last), true, "control");
    c.ordered_remove(3);
    assert_eq!(check(&mut c, last), false, "its stream is gone");
}

#[test]
fn an_owner_is_admitted_only_after_a_press_since_it_got_the_focus() {
    let (mut c, r) = owners();
    c.interaction_request(3, r).unwrap();
    c.interaction_request(3, by_owner(2, 50)).unwrap();
    assert_eq!(check(&mut c, r), true, "pressed before it was registered");
    focus(&mut c, Some(2));
    assert_eq!(check(&mut c, r), true, "in another tile of its own");
    for away in [Some(3), Some(0), None] {
        focus(&mut c, away);
        focus(&mut c, Some(1));
        assert_eq!(check(&mut c, r), false, "away on {away:?} and back");
        c.interaction_touched(1);
        assert_eq!(check(&mut c, r), true, "a press after {away:?}");
    }
    // Pressed on tiles of others while this one has the focus, and on none.
    focus(&mut c, None);
    for at in [0, 1, 3, 4] {
        c.interaction_touched(at);
    }
    focus(&mut c, Some(1));
    assert_eq!(check(&mut c, r), false, "pressed while nothing had the focus");
    for at in [0, 3, 4, 9] {
        c.interaction_touched(at);
        assert_eq!(check(&mut c, r), false, "a press in {at}");
    }
    c.interaction_touched(2);
    assert_eq!(check(&mut c, r), true, "in a tile of its own that has not the focus");
    // What one program was given is not another's.
    focus(&mut c, Some(3));
    assert_eq!(check(&mut c, by_owner(2, 50)), false, "the press was the other program's");
    used(&mut c, 3);
    assert_eq!((check(&mut c, by_owner(2, 50)), check(&mut c, r)), (true, false));
}
/// The session's own tiles are its terminals', whoever registers.
#[test]
fn a_press_in_a_terminal_of_the_session_is_no_owner_s() {
    let (mut c, _) = owners();
    c.others[0].as_mut().unwrap().owner_peer = 77;
    let r = by_owner(1, 77);
    c.interaction_request(3, r).unwrap();
    used(&mut c, 1);
    assert_eq!(check(&mut c, r), true, "control: in the tile it made beside them");
    used(&mut c, 0);
    assert_eq!(check(&mut c, r), false);
}
#[test]
fn a_press_does_not_outlive_the_seat() {
    let (mut c, r) = owners();
    c.interaction_request(3, r).unwrap();
    assert_eq!(check(&mut c, r), true);
    c.gpu.seat += 1;
    assert_eq!(check(&mut c, r), false, "the registration went with the seat");
    let next = by_owner(2, 40);
    c.interaction_request(3, next).unwrap();
    assert_eq!(check(&mut c, next), false, "and the press with it");
    c.interaction_touched(1);
    assert_eq!(check(&mut c, next), true);
    // The seat is back, and a key comes before the session's first request.
    c.gpu.seat += 1;
    c.interaction_on_seat(c.gpu.seat);
    c.interaction_touched(1);
    c.interaction_on_seat(c.gpu.seat);
    let last = by_owner(3, 40);
    c.interaction_request(3, last).unwrap();
    assert_eq!(check(&mut c, last), true, "a key of this seat");
}

#[test]
fn seat_generation_change_between_loop_and_request_revokes_context() {
    let (mut c, p) = active();
    c.gpu.seat += 1;
    assert!(!check(&mut c, p));
    assert!(c.interaction_request(3, Request { epoch: 2, ..p }).is_err());
    let next = Request { controller: 2, ..p };
    c.interaction_request(3, next).unwrap();
    assert!(check(&mut c, next));
}

#[test]
fn ordered_producer_replays_decision_without_repeating_kernel_authority() {
    use interaction_events::Body;
    let (mut c,r)=setup();c.ordered_install(3).unwrap();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Ready(_)));
    let mut conn=Conn {conn_id:3,fids:[Some(Fid{interaction:None})]};
    conn.ordered_control(&mut c,0,&r.encode()).unwrap();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Terminal{subject:0,..}));
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Decision{result:Ok(_),..}));
    let p=Request{op:Op::Publish,request:2,binder_pid:0,foreground:1,subject:30,controller:1,context:1,epoch:1,..r};
    conn.ordered_control(&mut c,0,&p.encode()).unwrap();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Terminal{subject:30,..}));
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Decision{result:Ok(_),..}));
    // Twice away and back before anybody reads: the first time is told.
    c.layout.epoch=9;focus(&mut c,None);focus(&mut c,Some(0));focus(&mut c,None);focus(&mut c,Some(0));
    let q=Request{op:Op::Check,request:3,..p};conn.ordered_control(&mut c,0,&q.encode()).unwrap();
    let lost=heard(&mut c);assert_eq!(matches!(lost,Some(Body::FocusLost{epoch:10,..})),true,"{lost:?}");
    let decision=c.ordered_pop(3).unwrap().unwrap();
    assert!(matches!(decision.body,Body::Decision{..}));
    let checks=K.with(|k|k.borrow().checks);conn.ordered_control(&mut c,0,&q.encode()).unwrap();
    assert_eq!(c.ordered_pop(3).unwrap().unwrap().body,decision.body);
    assert_eq!(K.with(|k|k.borrow().checks),checks);
    c.ordered_remove(3);assert!(c.interaction_request(3,q).is_err());
}

#[test]
fn a_terminal_that_is_bound_with_the_focus_is_told_of_its_first_loss() {
    use interaction_events::Body;
    let (mut c, r) = setup();
    c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    c.interaction_request(3, r).unwrap();
    assert_eq!(matches!(heard(&mut c), Some(Body::Terminal { .. })), true);
    // No other request has looked at the focus in between.
    focus(&mut c, None);
    let lost = heard(&mut c);
    assert_eq!(matches!(lost, Some(Body::FocusLost { binding: 10, .. })), true, "{lost:?}");
}

#[test]
fn ordered_overflow_retires_context_and_reopen_cannot_revive_it() {
    let (mut c,p)=active();c.ordered_install(3).unwrap();
    let first=c.ordered_pop(3).unwrap().unwrap();
    for _ in 0..1000 {focus(&mut c,None);focus(&mut c,Some(0));}
    assert!(check(&mut c,p),"no program can fill the journal");poison(&mut c);
    assert_eq!(c.ordered_pop(3),Err(E_IO));
    assert!(!check(&mut c,p));
    c.ordered_remove(3);c.ordered_install(3).unwrap();
    let next=c.ordered_pop(3).unwrap().unwrap();assert_ne!(first.body,next.body);
    assert!(!check(&mut c,p));
}
#[test]
fn ordered_same_epoch_subject_and_surface_retirement_arrive_before_decision() {
    use interaction_events::Body;
    let (mut c,p)=active();c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();c.ordered_pop(3).unwrap();
    K.with(|k| {let mut k=k.borrow_mut();k.state.subject_stripes=99;k.ready=true;});
    let mut fds=alloc::vec::Vec::new();c.interaction_poll(&mut fds);
    for f in &mut fds {f.revents=T_POLLIN;}
    c.interaction_ready(&fds);
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Terminal{foreground:1,subject:99,..}));
    assert!(!check(&mut c,p));
    c.surface.gen+=1;c.interaction_sweep();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Retired{binding:10,..}));
}

#[test]
fn ordered_initial_seat_zero_publishes_without_poison() {
    use interaction_events::Body;
    let (mut c,r)=setup(); c.gpu.seat=0; c.ordered_install(3).unwrap();
    c.ordered_pop(3).unwrap();
    let mut conn=Conn{conn_id:3,fids:[Some(Fid{interaction:None})]};
    conn.ordered_control(&mut c,0,&r.encode()).unwrap();
    c.ordered_pop(3).unwrap();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Decision{result:Ok(Reply{seat:0,..}),..}));
    let p=Request{op:Op::Publish,request:2,binder_pid:0,foreground:1,subject:30,controller:1,context:1,epoch:1,..r};
    conn.ordered_control(&mut c,0,&p.encode()).unwrap();c.ordered_pop(3).unwrap();
    assert!(matches!(c.ordered_pop(3).unwrap().unwrap().body,Body::Decision{result:Ok(Reply{seat:0,..}),..}));
    assert!(check(&mut c,p));
}
