//! Single service owner for registration, clipboard decisions and cancellation.
//!
//! One HIA request sequence, one transport slot, and no second authority table.
//! Trusted event delivery precedes completion dispatch in each executor pass.
//! Local cancellation never frees an in-flight slot: only its exact completion
//! does. Transport storage still follows Channel's separate CQE/drop discipline.
//! No kernel peer sampling or application wire dispatch is performed here.
use crate::{
    clipboard::{Kept, Owner},
    clipbroker::{Broker, Completed, Target, ADMISSION_MS},
    controllers::{Controllers, ModeReport, Modes, Peer, RouteKey, Terminal},
};
use libhalcyon::{
    interaction_body::Scope,
    interaction_control::{Op, Reply, Request},
    interaction_wire::{Failure, Mode},
};

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
enum Kind {
    Control,
    Publish,
    Clipboard,
}
#[derive(Clone, Copy)]
struct Flight {
    request: Request,
    route: Option<RouteKey>,
    kind: Kind,
    usable: bool,
    started: u64,
    reported: bool,
}

#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub enum Completion {
    Control {
        request: Request,
        result: Result<Reply, Failure>,
    },
    Published {
        request: Request,
        result: Result<Scope, Failure>,
    },
    Clipboard(Completed),
}
pub struct Interaction {
    controllers: Controllers,
    broker: Broker,
    normal: Option<u64>,
    flight: Option<Flight>,
    closed: bool,
    parked: bool,
}
const _: () = assert!(core::mem::size_of::<Interaction>() <= 18 * 1024);

impl Interaction {
    pub fn new(session: u64, principal: u32) -> Result<Self, Failure> {
        Self::resume(session, principal, &mut Kept::default())
    }
    /// The next lane's: what was copied on the last one, `kept`, is still the value. If this
    /// fails, `kept` has it as before.
    pub fn resume(session: u64, principal: u32, kept: &mut Kept) -> Result<Self, Failure> {
        Ok(Self {
            controllers: Controllers::new(session, principal)?,
            broker: Broker::resume(session, kept)?,
            normal: None,
            flight: None,
            closed: false,
            parked: false,
        })
    }
    /// The lane is over: what the next one goes on from.
    pub fn keep(self) -> Kept {
        self.broker.keep()
    }
    fn idle(&self) -> Result<(), Failure> {
        if self.flight.is_some() {
            Err(Failure::Busy)
        } else if self.closed || self.normal.is_none() {
            Err(Failure::Denied)
        } else {
            Ok(())
        }
    }
    fn start(
        &mut self,
        request: Request,
        route: Option<RouteKey>,
        kind: Kind,
        now: u64,
    ) -> Request {
        self.flight = Some(Flight {
            request,
            route,
            kind,
            usable: true,
            started: now,
            reported: false,
        });
        request
    }
    pub fn request(&self) -> Option<Request> { self.flight.map(|f| f.request) }
    pub fn registered(&self, peer: Peer, scope: Scope) -> bool {
        self.controllers.authority(peer, scope).is_ok()
    }
    pub fn busy(&self) -> bool {
        self.flight.is_some()
    }
    /// Internal authenticated host setup, never application-selected authority.
    pub fn control(
        &mut self,
        op: Op,
        route: RouteKey,
        binder_pid: u32,
        binding: u64,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        if route.incarnation == 0 || !matches!(op, Op::Bind | Op::Unbind) {
            return Err(Failure::Invalid);
        }
        let r = Request {
            op,
            request: self.broker.control_id()?,
            leaf: route.leaf,
            binder_pid,
            binding,
            foreground: 0,
            subject: 0,
            controller: 0,
            context: 0,
            epoch: 0,
        };
        if Request::decode(&r.encode()) != Some(r) {
            return Err(Failure::Invalid);
        }
        if op == Op::Unbind {
            // Local invalidation precedes transport; a failed unbind cannot
            // restore transfers for a terminal the host has already retired.
            self.route_gone(route);
        }
        Ok(self.start(r, Some(route), Kind::Control, now))
    }
    /// Production terminal registration takes its route from the walked fid,
    /// its observation from the authenticated host table, and its peer from
    /// the accepted kernel connection. HIN1 supplies only context names.
    pub fn publish_on(
        &mut self,
        bindings: &crate::hostbindings::Bindings,
        desired: &crate::hostbindings::Desired,
        route: crate::paneroute::Route,
        peer: Peer,
        context: u64,
        epoch: u64,
        now: u64,
    ) -> Result<Request, Failure> {
        let (binding, foreground) = bindings.observed(desired, route).ok_or(Failure::Gone)?;
        self.publish(Terminal {
            route: RouteKey { leaf: route.leaf, incarnation: route.incarnation },
            binding, foreground, context, epoch,
        }, peer, now)
    }
    pub fn publish(
        &mut self,
        terminal: Terminal,
        peer: Peer,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        let id = self.broker.control_id()?;
        let r = self.controllers.prepare(terminal, peer, id)?;
        Ok(self.start(r, Some(terminal.route), Kind::Publish, now))
    }
    /// A program with a tile of its own. No table here knows it: the compositor looks
    /// for a tile of the peer's, now and at each check.
    pub fn publish_own(
        &mut self,
        peer: Peer,
        context: u64,
        epoch: u64,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        let id = self.broker.control_id()?;
        let r = self.controllers.prepare_own(context, epoch, peer, id)?;
        Ok(self.start(r, Some(RouteKey::own(r.binding)), Kind::Publish, now))
    }
    pub fn begin(
        &mut self,
        peer: Peer,
        scope: Scope,
        target: Target,
        length: usize,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        let a = self.controllers.authority(peer, scope)?;
        let r = self.broker.begin(a, target, length, now)?;
        Ok(self.start(r, None, Kind::Clipboard, now))
    }
    pub fn get(
        &mut self,
        peer: Peer,
        scope: Scope,
        target: Target,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        let a = self.controllers.authority(peer, scope)?;
        let r = self.broker.get(a, target, now)?;
        Ok(self.start(r, None, Kind::Clipboard, now))
    }
    pub fn commit(
        &mut self,
        peer: Peer,
        scope: Scope,
        target: Target,
        transfer: u64,
        expected: u64,
        now: u64,
    ) -> Result<Request, Failure> {
        self.idle()?;
        now.checked_add(ADMISSION_MS).ok_or(Failure::Invalid)?;
        let a = self.controllers.authority(peer, scope)?;
        let r = self.broker.commit(a, target, transfer, expected, now)?;
        Ok(self.start(r, None, Kind::Clipboard, now))
    }
    /// What the user copied out of a tile's transcript. The session took the
    /// key itself, and the compositor gives a key only to the focused tile of
    /// the normal seat: that is its admission, so no CHECK is asked and focus
    /// that moved since does not matter. The seat does: nothing is copied from
    /// when a trusted episode is known here until it has ended. An
    /// application's commit still being decided loses to this one.
    pub fn put(&mut self, data: alloc::vec::Vec<u8>) -> Result<u64, Failure> {
        self.broker.put(data)
    }
    /// Apply all observed invalidations before calling. `fresh` is required for
    /// publication; it is freshly sampled kernel metadata, not a cached Hello.
    pub fn complete(
        &mut self,
        request: Request,
        fresh: Option<Peer>,
        result: Result<Reply, Failure>,
        now: u64,
    ) -> Option<Completion> {
        let f = self.flight?;
        if f.request != request {
            return None;
        }
        self.flight = None;
        if f.reported {
            return None;
        }
        let result = if Self::overdue(f, now) {
            Err(Failure::Timeout)
        } else {
            result
        };
        self.deliver(f, fresh, result, now)
    }
    fn overdue(f: Flight, now: u64) -> bool {
        now.checked_sub(f.started)
            .is_none_or(|elapsed| elapsed >= ADMISSION_MS)
    }
    fn deliver(
        &mut self,
        f: Flight,
        fresh: Option<Peer>,
        result: Result<Reply, Failure>,
        now: u64,
    ) -> Option<Completion> {
        let request = f.request;
        let result = if f.usable { result } else { Err(Failure::Gone) };
        match f.kind {
            Kind::Control => {
                let result = result.and_then(|r| {
                    if r.op != request.op
                        || r.request != request.request
                        || self.normal != Some(r.seat)
                        || r.focus == 0
                        || r.focus == u64::MAX
                        || (request.op == Op::Bind && r.foreground == 0)
                        || (request.op == Op::Unbind && r.foreground != 0)
                    {
                        Err(Failure::Gone)
                    } else {
                        Ok(r)
                    }
                });
                Some(Completion::Control { request, result })
            }
            Kind::Publish => {
                let p = fresh.unwrap_or(Peer {
                    connection: 0,
                    stripes: 0,
                    principal: 0,
                    alive: false,
                });
                let b = &mut self.broker;
                let result = self.controllers.finish(request, p, result, |owner| {
                    b.drop_owner(owner);
                });
                Some(Completion::Published { request, result })
            }
            Kind::Clipboard => self
                .broker
                .complete(request.request, result, now)
                .map(Completion::Clipboard),
        }
    }
    /// Called only with records from the authenticated ordered compositor stream.
    pub fn observe(
        &mut self,
        body: libhalcyon::interaction_events::Body,
    ) -> Result<Option<Completed>, Failure> {
        use libhalcyon::interaction_events::Body;
        let (leaf, binding) = match body {
            Body::FocusLost { leaf, binding, .. }
            | Body::Terminal { leaf, binding, .. }
            | Body::Retired { leaf, binding } => (leaf, binding),
            // The leaf it names is where the focus is; the registration has none.
            Body::FocusGained { binding, .. } => (0, binding),
            Body::Reset => {
                let normal = self.normal;
                let done = self.seat(None);
                self.seat(normal);
                return Ok(done);
            }
            _ => return Err(Failure::Invalid),
        };
        let route = self
            .controllers
            .route_for_binding(leaf, binding)
            .or_else(|| {
                self.flight
                    .filter(|f| f.request.leaf == leaf && f.request.binding == binding)
                    .and_then(|f| f.route)
            });
        let Some(route) = route else {
            return Ok(None);
        };
        Ok(match body {
            Body::FocusGained { leaf, .. } => {
                self.controllers.own_focus(binding, Some(leaf));
                None
            }
            Body::FocusLost { epoch, .. } => {
                self.controllers.own_focus(binding, None);
                self.focus_lost(route, epoch)
            }
            Body::Terminal {
                foreground,
                subject,
                ..
            } => self.terminal_state(route, foreground, subject),
            Body::Retired { .. } => self.route_gone(route),
            _ => unreachable!(),
        })
    }
    pub fn report(
        &mut self,
        peer: Peer,
        scope: Scope,
        sequence: u64,
        mode: Mode,
        readonly: bool,
        label: &str,
    ) -> Result<(), Failure> {
        self.controllers
            .report(peer, scope, sequence, mode, readonly, label)
    }
    pub fn mode(&self, route: RouteKey) -> Option<ModeReport> {
        self.controllers.mode(route)
    }
    pub fn modes(&self) -> Modes {
        self.controllers.modes()
    }
    pub fn write(
        &mut self,
        peer: Peer,
        scope: Scope,
        transfer: u64,
        offset: usize,
        bytes: &[u8],
        now: u64,
    ) -> Result<usize, Failure> {
        let a = self.controllers.authority(peer, scope)?;
        self.broker.write(a.owner, transfer, offset, bytes, now)
    }
    pub fn read(
        &mut self,
        peer: Peer,
        scope: Scope,
        transfer: u64,
        offset: usize,
        count: usize,
        now: u64,
    ) -> Result<&[u8], Failure> {
        let a = self.controllers.authority(peer, scope)?;
        self.broker.read(a.owner, transfer, offset, count, now)
    }
    pub fn cancel_transfer(
        &mut self,
        peer: Peer,
        scope: Scope,
        transfer: u64,
    ) -> Result<bool, Failure> {
        let a = self.controllers.authority(peer, scope)?;
        self.broker.cancel_transfer(a.owner, transfer)
    }
    pub fn cancel_pending(&mut self, target: Target) -> Option<Completed> {
        self.broker.cancel_pending(target)
    }
    /// While the seat is away from normal the compositor answers nothing, so a
    /// flight cannot be late. It gets its full time back from the first pass
    /// that sees the seat return, however long after the last parked pass.
    pub fn age(&mut self, now: u64, parked: bool) -> Option<Completion> {
        let returned = self.parked && !parked;
        self.parked = parked;
        if parked || returned {
            if let Some(f) = self.flight.as_mut().filter(|f| !f.reported) {
                f.started = now;
            }
        }
        self.expire(now)
    }
    pub fn expire(&mut self, now: u64) -> Option<Completion> {
        let done = if let Some(f) = self
            .flight
            .filter(|f| !f.reported && Self::overdue(*f, now))
        {
            self.flight.as_mut().unwrap().reported = true;
            self.deliver(f, None, Err(Failure::Timeout), now)
        } else {
            None
        };
        let expired = self.broker.expire(now).map(Completion::Clipboard);
        done.or(expired)
    }
    pub fn drain_required(&self) -> bool {
        self.flight.is_some_and(|f| f.reported)
    }
    pub fn deadline(&self) -> Option<u64> {
        let control = self
            .flight
            .filter(|f| !f.reported)
            .map(|f| f.started + ADMISSION_MS);
        match (control, self.broker.deadline()) {
            (Some(a), Some(b)) => Some(a.min(b)),
            (a, b) => a.or(b),
        }
    }
    /// Only after closing/joining the channel has retired its borrowed I/O.
    pub fn transport_closed(&mut self, now: u64) -> Option<Completion> {
        self.closed = true;
        let done = self
            .flight
            .take()
            .filter(|f| !f.reported)
            .and_then(|f| self.deliver(f, None, Err(Failure::Gone), now));
        self.seat(None);
        done
    }
    pub fn generation(&self) -> u64 {
        self.broker.generation()
    }
    pub fn payload_reservation(&self) -> usize {
        self.broker.payload_reservation()
    }

    fn retire(b: &mut Broker, flight: &mut Option<Flight>, owner: Owner) -> Option<Completed> {
        if let Some(f) = flight.as_mut() {
            if f.request.controller == owner.scope.controller {
                f.usable = false;
            }
        }
        b.drop_owner(owner)
    }
    pub fn terminal_state(
        &mut self,
        route: RouteKey,
        epoch: u64,
        subject: u64,
    ) -> Option<Completed> {
        let mut done = None;
        let b = &mut self.broker;
        let f = &mut self.flight;
        self.controllers.terminal_state(route, epoch, subject, |o| {
            if let Some(c) = Self::retire(b, f, o) {
                done = Some(c);
            }
        });
        done
    }
    pub fn route_gone(&mut self, route: RouteKey) -> Option<Completed> {
        // A Bind has no controller entry yet; retain its local incarnation too.
        if let Some(f) = self.flight.as_mut() {
            if f.route == Some(route) {
                f.usable = false;
            }
        }
        let mut done = None;
        let b = &mut self.broker;
        let f = &mut self.flight;
        self.controllers.route_gone(route, |o| {
            if let Some(c) = Self::retire(b, f, o) {
                done = Some(c);
            }
        });
        done
    }
    pub fn disconnect(&mut self, connection: u64) -> Option<Completed> {
        let mut done = None;
        let b = &mut self.broker;
        let f = &mut self.flight;
        self.controllers.disconnect(connection, |o| {
            if let Some(c) = Self::retire(b, f, o) {
                done = Some(c);
            }
        });
        // Also remove any application target whose registration was already retired.
        self.broker.drop_connection(connection).or(done)
    }
    pub fn unbind(&mut self, peer: Peer, scope: Scope) -> Result<Option<Completed>, Failure> {
        let mut done = None;
        let b = &mut self.broker;
        let f = &mut self.flight;
        self.controllers.unbind(peer, scope, |o| {
            done = Self::retire(b, f, o);
        })?;
        Ok(done)
    }
    pub fn focus_lost(&mut self, route: RouteKey, epoch: u64) -> Option<Completed> {
        let mut done = None;
        let b = &mut self.broker;
        self.controllers.on_route(route, |a| {
            done = b.lose_focus(a.owner, epoch);
        });
        done
    }
    pub fn seat(&mut self, normal: Option<u64>) -> Option<Completed> {
        let normal = if self.closed { None } else { normal };
        // Generation zero is the initial normal seat; only None revokes it.
        if self.normal == normal {
            return None;
        }
        self.normal = normal;
        if let Some(f) = self.flight.as_mut() {
            f.usable = false;
        }
        let mut done = None;
        let b = &mut self.broker;
        self.controllers.seat(normal, |owner| {
            if let Some(c) = b.drop_owner(owner) {
                done = Some(c);
            }
        });
        self.broker.seat(normal).or(done)
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use crate::clipbroker::{Outcome, ADMISSION_MS};
    use alloc::vec::Vec;
    fn peer() -> Peer {
        Peer {
            connection: 7,
            stripes: 17,
            principal: 1000,
            alive: true,
        }
    }
    fn terminal() -> Terminal {
        Terminal {
            route: RouteKey {
                leaf: 2,
                incarnation: 3,
            },
            binding: 4,
            foreground: 5,
            context: 6,
            epoch: 7,
        }
    }
    fn target() -> Target {
        Target {
            connection: 7,
            fid: 8,
            request: 9,
        }
    }
    fn owner() -> Interaction {
        let mut i = Interaction::new(1, 1000).unwrap();
        i.seat(Some(2));
        i
    }
    fn receipt(q: Request, focus: u64) -> Reply {
        Reply {
            op: q.op,
            request: q.request,
            focus,
            seat: 2,
            foreground: match q.op {
                Op::Bind => 5,
                Op::Unbind => 0,
                _ => q.foreground,
            },
        }
    }
    fn finish(i: &mut Interaction, q: Request, focus: u64) -> Option<Completion> {
        i.complete(q, Some(peer()), Ok(receipt(q, focus)), 0)
    }
    fn register(i: &mut Interaction) -> Scope {
        let q = i.publish(terminal(), peer(), 0).unwrap();
        match finish(i, q, 10).unwrap() {
            Completion::Published { result: Ok(s), .. } => s,
            other => panic!("{other:?}"),
        }
    }
    fn stage(i: &mut Interaction, s: Scope, bytes: &[u8]) -> u64 {
        let q = i.begin(peer(), s, target(), bytes.len(), 0).unwrap();
        let Some(Completion::Clipboard(Completed {
            result: Ok(Outcome::Begun(id)),
            ..
        })) = finish(i, q, 10)
        else {
            panic!()
        };
        assert_eq!(i.write(peer(), s, id, 0, bytes, 0), Ok(bytes.len()));
        id
    }
    fn copy(i: &mut Interaction, s: Scope, bytes: &[u8]) {
        let id = stage(i, s, bytes);
        let q = i
            .commit(peer(), s, target(), id, i.generation(), 0)
            .unwrap();
        assert!(matches!(
            finish(i, q, 10),
            Some(Completion::Clipboard(Completed {
                result: Ok(Outcome::Committed(_)),
                ..
            }))
        ));
    }
    fn read(i: &mut Interaction, s: Scope) -> (u64, Vec<u8>) {
        let q = i.get(peer(), s, target(), 0).unwrap();
        read_reply(i, s, q)
    }
    fn read_reply(i: &mut Interaction, s: Scope, q: Request) -> (u64, Vec<u8>) {
        let Some(Completion::Clipboard(Completed { result: Ok(Outcome::Clipboard(c)), .. })) = finish(i, q, 10)
        else {
            panic!()
        };
        let bytes = i.read(peer(), s, c.transfer, 0, 64, 0).unwrap().to_vec();
        i.cancel_transfer(peer(), s, c.transfer).unwrap();
        (c.generation, bytes)
    }
    #[test]
    fn the_sessions_own_copy_needs_the_normal_seat_and_no_check() {
        let mut i = Interaction::new(1, 1000).unwrap();
        assert_eq!(i.put(b"early".to_vec()), Err(Failure::Denied), "before the seat is known");
        i.seat(Some(2));
        assert_eq!(i.put(b"one".to_vec()), Ok(1));
        assert!(i.request().is_none() && i.deadline().is_none(), "nothing is asked of the compositor");
        let s = register(&mut i);
        assert_eq!(read(&mut i, s), (1, b"one".to_vec()));
        i.seat(None);
        assert_eq!(i.put(b"during".to_vec()), Err(Failure::Denied), "a trusted episode");
        i.seat(Some(3));
        assert_eq!(i.generation(), 1);
        assert_eq!(i.put(b"after".to_vec()), Ok(2));
        i.transport_closed(0);
        assert_eq!(i.put(b"closed".to_vec()), Err(Failure::Denied));
        assert_eq!(i.generation(), 2);
    }
    /// A compositor that is started anew gets another lane, with a number of its own.
    #[test]
    fn what_was_copied_outlives_the_lane_and_a_transfer_does_not() {
        let mut i = owner();
        let s = register(&mut i);
        copy(&mut i, s, b"one");
        copy(&mut i, s, b"two");
        let staged = stage(&mut i, s, b"never committed");
        let mut kept = i.keep();
        assert!(Interaction::resume(0, 1000, &mut kept).is_err(), "premise: no session has the number 0");
        let mut i = Interaction::resume(2, 1000, &mut kept).unwrap();
        assert_eq!(i.generation(), 2, "a program that knew the value knows it still");
        assert_eq!(Interaction::resume(3, 1000, &mut kept).unwrap().generation(), 0, "one lane took it");
        i.seat(Some(2));
        let s = register(&mut i);
        assert_eq!(i.cancel_transfer(peer(), s, staged), Ok(false), "it went with its lane");
        assert_eq!(read(&mut i, s), (2, b"two".to_vec()));
        copy(&mut i, s, b"three");
        assert_eq!(read(&mut i, s), (3, b"three".to_vec()));
    }

    #[test]
    fn the_sessions_own_copy_goes_before_what_an_application_waits_for() {
        let mut i = owner();
        let s = register(&mut i);
        copy(&mut i, s, b"old");
        // A paste being admitted has its value already.
        let q = i.get(peer(), s, target(), 0).unwrap();
        assert_eq!(i.put(b"user".to_vec()), Ok(2));
        assert_eq!(read_reply(&mut i, s, q), (1, b"old".to_vec()));
        // A copy being admitted was made over a value that is gone.
        let id = stage(&mut i, s, b"app");
        let q = i.commit(peer(), s, target(), id, 2, 0).unwrap();
        assert_eq!(i.put(b"again".to_vec()), Ok(3));
        assert!(matches!(
            finish(&mut i, q, 10),
            Some(Completion::Clipboard(Completed { result: Err(Failure::Conflict), .. }))
        ));
        assert_eq!(read(&mut i, s), (3, b"again".to_vec()));
        copy(&mut i, s, b"app");
        assert_eq!(read(&mut i, s), (4, b"app".to_vec()));
    }
    #[test]
    fn observed_registration_uses_kernel_nomination_and_fresh_completion_peer() {
        use crate::{hostbindings::{Bindings, Desired, Host}, paneroute::Routes};
        let mut routes = Routes::empty(); assert!(routes.insert(123, 1));
        let route = *routes.get(&123).unwrap();
        let mut desired = Desired::empty();
        let host = Host { route, pid: 11, binding: 9 };
        assert!(desired.announce(&routes, host));
        let mut bindings = Bindings::new();
        let mut i = Interaction::new(1, 1000).unwrap(); i.seat(Some(2));
        let action = bindings.plan(&desired, Some(2)).unwrap();
        let q = i.control(Op::Bind, RouteKey { leaf: 1, incarnation: route.incarnation }, 11, 9, 0).unwrap();
        assert!(bindings.started(action, q, 2));
        bindings.terminal_state(1, 9, 5);
        assert_eq!(i.publish_on(&bindings, &desired, route, peer(), 1, 1, 0), Err(Failure::Gone));
        assert!(bindings.complete(q, Ok(()))); finish(&mut i, q, 10).unwrap();
        // Before Publish ACK, an unacknowledged nomination has subject zero.
        i.observe(libhalcyon::interaction_events::Body::Terminal {
            leaf: 1, binding: 9, foreground: 5, subject: 0,
        }).unwrap();
        let q = i.publish_on(&bindings, &desired, route, peer(), 1, 1, 0).unwrap();
        assert_eq!((q.binding, q.foreground, q.subject), (9, 5, peer().stripes));
        let mut dead = peer(); dead.alive = false;
        assert!(matches!(i.complete(q, Some(dead), Ok(receipt(q, 10)), 0),
            Some(Completion::Published { result: Err(Failure::Gone), .. })));
        let q = i.publish_on(&bindings, &desired, route, peer(), 1, 2, 0).unwrap();
        // The ACK's ordered Terminal event precedes its successful decision.
        i.observe(libhalcyon::interaction_events::Body::Terminal {
            leaf: 1, binding: 9, foreground: 5, subject: peer().stripes,
        }).unwrap();
        let scope = match finish(&mut i, q, 10).unwrap() {
            Completion::Published { result: Ok(s), .. } => s, other => panic!("{other:?}")
        };
        i.report(peer(), scope, 1, Mode::Normal, false, "terminal").unwrap();
        i.seat(None); i.seat(Some(2));
        assert!(i.report(peer(), scope, 2, Mode::Visual, false, "stale").is_err());
        let q = i.publish_on(&bindings, &desired, route, peer(), 2, 1, 0).unwrap();
        i.route_gone(RouteKey { leaf: 1, incarnation: route.incarnation });
        assert!(matches!(finish(&mut i, q, 10),
            Some(Completion::Published { result: Err(Failure::Gone), .. })));
        routes.remove_leaf(1); assert!(routes.insert(123, 1)); desired.retain(&routes);
        assert_eq!(i.publish_on(&bindings, &desired, *routes.get(&123).unwrap(), peer(), 1, 1, 0), Err(Failure::Gone));
    }
    #[test]
    fn initial_zero_seat_registers_copies_and_retires_without_revival() {
        let mut i = Interaction::new(1, 1000).unwrap();
        assert_eq!(i.publish(terminal(), peer(), 0), Err(Failure::Denied));
        i.seat(Some(0));
        let published = i.publish(terminal(), peer(), 0);
        assert_eq!(
            published.as_ref().map(|_| ()),
            Ok(()),
            "initial normal seat must admit publication"
        );
        let q = published.unwrap();
        let Some(Completion::Published {
            result: Ok(scope), ..
        }) = i.complete(
            q,
            Some(peer()),
            Ok(Reply {
                seat: 0,
                ..receipt(q, 10)
            }),
            0,
        )
        else {
            panic!("initial publication failed")
        };
        i.report(peer(), scope, 1, Mode::Normal, false, "nora")
            .unwrap();
        let q = i.begin(peer(), scope, target(), 2, 0).unwrap();
        let Some(Completion::Clipboard(Completed {
            result: Ok(Outcome::Begun(id)),
            ..
        })) = i.complete(
            q,
            None,
            Ok(Reply {
                seat: 0,
                ..receipt(q, 10)
            }),
            0,
        )
        else {
            panic!("initial copy staging failed")
        };
        assert_eq!(i.write(peer(), scope, id, 0, b"hi", 0), Ok(2));
        let q = i.commit(peer(), scope, target(), id, 0, 0).unwrap();
        assert!(matches!(
            i.complete(
                q,
                None,
                Ok(Reply {
                    seat: 0,
                    ..receipt(q, 10)
                }),
                0
            ),
            Some(Completion::Clipboard(Completed {
                result: Ok(Outcome::Committed(1)),
                ..
            }))
        ));
        let q = i.get(peer(), scope, target(), 0).unwrap();
        let Some(Completion::Clipboard(Completed {
            result: Ok(Outcome::Clipboard(snapshot)),
            ..
        })) = i.complete(
            q,
            None,
            Ok(Reply {
                seat: 0,
                ..receipt(q, 10)
            }),
            0,
        )
        else {
            panic!("initial paste snapshot failed")
        };
        assert_eq!(
            i.read(peer(), scope, snapshot.transfer, 0, 2, 0),
            Ok(&b"hi"[..])
        );
        i.seat(Some(0)); // An unchanged live sample must not retire the owner.
        assert!(i.mode(terminal().route).is_some());
        i.seat(None);
        assert_eq!(i.mode(terminal().route), None);
        assert!(i.read(peer(), scope, snapshot.transfer, 0, 2, 0).is_err());
        i.seat(Some(0));
        assert!(i
            .report(peer(), scope, 2, Mode::Normal, false, "nora")
            .is_err());
        let q = i.publish(terminal(), peer(), 0).unwrap();
        assert!(q.controller > scope.controller);
        assert!(matches!(
            i.complete(
                q,
                Some(peer()),
                Ok(Reply {
                    seat: 0,
                    ..receipt(q, 10)
                }),
                0
            ),
            Some(Completion::Published { result: Ok(_), .. })
        ));
    }
    fn register_own(i: &mut Interaction) -> (Request, Scope) {
        let q = i.publish_own(peer(), 6, 7, 0).unwrap();
        match finish(i, q, 10).unwrap() {
            Completion::Published { result: Ok(s), .. } => (q, s),
            other => panic!("{other:?}"),
        }
    }
    #[test]
    fn an_owner_copies_pastes_and_loses_its_work_with_the_focus() {
        use libhalcyon::interaction_events::Body;
        let mut i = owner();
        let (bound, s) = register_own(&mut i);
        copy(&mut i, s, b"from a tile");
        i.report(peer(), s, 1, Mode::Insert, false, "address").unwrap();
        let q = i.get(peer(), s, target(), 0).unwrap();
        assert_eq!((q.op, q.leaf, q.binding, q.foreground), (Op::Check, 0, bound.binding, 0));
        let lost = |binding, epoch| Body::FocusLost { leaf: 0, binding, epoch };
        assert_eq!(i.observe(lost(bound.binding + 1, 9)), Ok(None));
        i.observe(lost(bound.binding, 11)).unwrap();
        let Some(Completion::Clipboard(done)) = finish(&mut i, q, 10) else { panic!() };
        let Ok(Outcome::Clipboard(snapshot)) = done.result else { panic!("admitted before the loss") };
        assert_eq!(i.read(peer(), s, snapshot.transfer, 0, 100, 0), Ok(&b"from a tile"[..]));
        i.cancel_transfer(peer(), s, snapshot.transfer).unwrap();
        let q = i.get(peer(), s, target(), 0).unwrap();
        i.observe(lost(bound.binding, 13)).unwrap();
        let Some(Completion::Clipboard(done)) = finish(&mut i, q, 14) else { panic!() };
        assert_eq!(done.result, Err(Failure::Gone));
        assert!(i.registered(peer(), s), "the registration stays");
    }
    #[test]
    fn a_program_s_mode_comes_and_goes_with_the_focus_in_its_own_tile() {
        use libhalcyon::interaction_events::Body;
        let mut i = owner();
        let gained = |leaf, binding| Body::FocusGained { leaf, binding };
        let (bound, s) = register_own(&mut i);
        i.report(peer(), s, 1, Mode::Insert, true, "").unwrap();
        assert_eq!(i.modes().of_own(9), None, "it has not the focus");
        i.observe(gained(9, bound.binding + 1)).unwrap();
        assert_eq!(i.modes().of_own(9), None, "nobody registered that");
        i.observe(gained(9, bound.binding)).unwrap();
        assert_eq!(i.modes().of_own(9), Some((Mode::Insert, true)));
        i.observe(gained(8, bound.binding)).unwrap();
        assert_eq!((i.modes().of_own(9), i.modes().of_own(8)), (None, Some((Mode::Insert, true))));
        i.observe(Body::FocusLost { leaf: 0, binding: bound.binding, epoch: 11 }).unwrap();
        assert_eq!(i.modes().of_own(8), None);
        i.observe(gained(8, bound.binding)).unwrap();
        i.observe(Body::Reset).unwrap();
        assert_eq!(i.modes().of_own(8), None, "after a trusted screen");
    }
    #[test]
    fn an_owner_s_end_takes_its_own_registration_and_no_later_one() {
        use libhalcyon::interaction_events::Body;
        let mut i = owner();
        let t = register(&mut i);
        let (bound, s) = register_own(&mut i);
        let retired = |binding| Body::Retired { leaf: 0, binding };
        i.observe(retired(bound.binding)).unwrap();
        assert!(!i.registered(peer(), s) && i.registered(peer(), t));
        let (next, s) = register_own(&mut i);
        assert!(next.binding > bound.binding);
        i.observe(retired(bound.binding)).unwrap();
        assert!(i.registered(peer(), s), "told of the one before");
        i.observe(retired(next.binding)).unwrap();
        // Its last tile closes before the decision is read.
        let q = i.publish_own(peer(), 6, 7, 0).unwrap();
        i.observe(retired(q.binding)).unwrap();
        assert!(matches!(finish(&mut i, q, 10),
            Some(Completion::Published { result: Err(Failure::Gone), .. })));
        let (_, s) = register_own(&mut i);
        i.seat(None);
        i.seat(Some(2));
        assert!(!i.registered(peer(), s));
    }
    /// The compositor merges what nobody has read yet. Told one by one or merged, the same
    /// happenings leave a reader the same.
    #[test]
    fn a_merged_journal_tells_a_reader_no_less() {
        use crate::{hostbindings::{Bindings, Desired, Host}, paneroute::Routes};
        use libhalcyon::interaction_events::{Body, Journal};
        // The reader is two: this owner, and the terminals' hosts beside it.
        let mut routes = Routes::empty();
        assert!(routes.insert(123, 2));
        let route = *routes.get(&123).unwrap();
        let mut desired = Desired::empty();
        assert!(desired.announce(&routes, Host { route, pid: 11, binding: 4 }));
        let hosts = || {
            let (mut b, mut i) = (Bindings::new(), owner());
            let action = b.plan(&desired, Some(2)).unwrap();
            let key = RouteKey { leaf: 2, incarnation: route.incarnation };
            let q = i.control(Op::Bind, key, 11, 4, 0).unwrap();
            assert!(b.started(action, q, 2));
            b.terminal_state(2, 4, 5);
            assert!(b.complete(q, Ok(())));
            b
        };
        let mut seed = 1u64;
        let mut some = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        for round in 0..5000 {
            let waits = some(6);
            let start = || {
                let mut i = owner();
                let t = register(&mut i);
                let (bound, o) = register_own(&mut i);
                i.report(peer(), o, 1, Mode::Insert, false, "").unwrap();
                copy(&mut i, t, b"text");
                // One transfer at a time each: with a copy open, the other one reads.
                let (s, reader) = if waits % 2 == 0 { (t, o) } else { (o, t) };
                let staged = stage(&mut i, s, b"half");
                let q = match waits / 2 {
                    0 => Some(i.get(peer(), reader, target(), 0).unwrap()),
                    1 => Some(i.commit(peer(), s, target(), staged, i.generation(), 0).unwrap()),
                    _ => None,
                };
                (i, q, [t, o], s, staged, bound.binding)
            };
            let hear = |i: &mut Interaction, b: &mut Bindings, q: Option<Request>, body: Body| match body {
                Body::Decision { result, .. } => i.complete(q.unwrap(), Some(peer()), Ok(result.unwrap()), 0),
                body => {
                    match body {
                        Body::Retired { leaf, binding } => b.retired(leaf, binding),
                        Body::Terminal { leaf, binding, foreground, .. } => b.terminal_state(leaf, binding, foreground),
                        _ => {}
                    }
                    i.observe(body).unwrap().map(Completion::Clipboard)
                }
            };
            let (mut told_hosts, mut merged_hosts) = (hosts(), hosts());
            let (mut told, q, scopes, s, staged, own) = start();
            let mut merged = start().0;
            let mut journal = Journal::new(1).unwrap();
            journal.pop().unwrap();
            let (mut of_told, mut of_merged) = (alloc::vec::Vec::new(), alloc::vec::Vec::new());
            let (mut epoch, mut job) = (10, 5);
            let (count, decided) = (some(12), some(12));
            for k in 0..=count {
                if let Some(q) = q.filter(|_| k == decided.min(count)) {
                    let body = Body::decision(q, Ok(receipt(q, epoch)));
                    of_told.extend(hear(&mut told, &mut told_hosts, Some(q), body));
                    journal.push(body).unwrap();
                }
                epoch += 1;
                job += some(3) / 2;
                let body = match some(24) {
                    20..=23 => Body::FocusGained { leaf: 5 + some(2) as u32, binding: own },
                    0..=5 => Body::FocusLost { leaf: 2, binding: 4, epoch },
                    6..=11 => Body::FocusLost { leaf: 0, binding: own, epoch },
                    12..=16 => Body::Terminal { leaf: 2, binding: 4, foreground: job, subject: some(2) * 17 },
                    17 => Body::Retired { leaf: 2, binding: 4 },
                    18 => Body::Retired { leaf: 0, binding: own },
                    _ => Body::Reset,
                };
                of_told.extend(hear(&mut told, &mut told_hosts, q, body));
                journal.push(body).unwrap();
                if some(3) == 0 {
                    let r = journal.pop().unwrap().unwrap();
                    of_merged.extend(hear(&mut merged, &mut merged_hosts, q, r.body));
                }
            }
            while let Some(r) = journal.pop().unwrap() {
                of_merged.extend(hear(&mut merged, &mut merged_hosts, q, r.body));
            }
            let rest = |i: &mut Interaction| {
                (scopes.map(|s| i.registered(peer(), s)), i.busy(), i.modes(), i.write(peer(), s, staged, 0, b"half", 0))
            };
            assert_eq!(alloc::format!("{of_merged:?}"), alloc::format!("{of_told:?}"), "round {round}");
            assert_eq!(rest(&mut merged), rest(&mut told), "round {round}");
            let seen = |b: &Bindings| b.observed(&desired, route);
            assert_eq!(seen(&merged_hosts), seen(&told_hosts), "round {round}");
        }
    }
    fn control_request(i: &mut Interaction, publish: bool, now: u64) -> Request {
        if publish {
            i.publish(terminal(), peer(), now).unwrap()
        } else {
            i.control(Op::Bind, terminal().route, 42, 4, now).unwrap()
        }
    }
    fn failure(done: Option<Completion>) -> Option<Failure> {
        match done {
            Some(Completion::Control { result: Err(e), .. })
            | Some(Completion::Published { result: Err(e), .. }) => Some(e),
            Some(Completion::Clipboard(Completed { result: Err(e), .. })) => Some(e),
            _ => None,
        }
    }
    #[test]
    fn cancelled_check_still_requests_transport_drain_at_its_deadline() {
        let mut i = owner();
        let s = register(&mut i);
        let q = i.get(peer(), s, target(), 0).unwrap();
        assert!(i.cancel_pending(target()).is_some());
        assert!(!i.drain_required());
        assert_eq!(i.expire(ADMISSION_MS), None);
        assert!(i.drain_required());
        assert!(i.busy());
        assert_eq!(i.deadline(), None);
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(!i.drain_required());
    }
    #[test]
    fn a_flight_held_across_an_episode_gets_its_full_time_back() {
        for publish in [false, true] {
            let mut i = owner();
            control_request(&mut i, publish, 17);
            // An episode can outlast the admission time, and the compositor is parked.
            assert_eq!(i.age(17 + ADMISSION_MS, true), None);
            assert!(!i.drain_required());
            assert_eq!(i.age(17 + 3 * ADMISSION_MS, true), None);
            assert_eq!(i.deadline(), Some(17 + 4 * ADMISSION_MS));
            // The first pass back at normal comes just before that bound: the
            // flight's time starts again there, not at the last parked pass.
            assert_eq!(i.age(16 + 4 * ADMISSION_MS, false), None);
            assert_eq!(i.deadline(), Some(16 + 5 * ADMISSION_MS));
            assert_eq!(i.age(15 + 5 * ADMISSION_MS, false), None);
            // Back at normal, the ordinary bound holds again.
            assert_eq!(failure(i.age(16 + 5 * ADMISSION_MS, false)), Some(Failure::Timeout));
            assert!(i.drain_required());
            // A parked seat cannot undo a drain already owed.
            assert_eq!(i.age(17 + 5 * ADMISSION_MS, true), None);
            assert!(i.drain_required());
            assert_eq!(i.deadline(), None);
        }
    }
    #[test]
    fn control_expiry_reports_once_and_holds_slot_until_exact_drain() {
        for publish in [false, true] {
            let mut i = owner();
            let q = control_request(&mut i, publish, 17);
            assert_eq!(i.deadline(), Some(17 + ADMISSION_MS));
            assert_eq!(i.expire(16 + ADMISSION_MS), None);
            assert_eq!(failure(i.expire(17 + ADMISSION_MS)), Some(Failure::Timeout));
            assert!(i.busy());
            assert_eq!(i.deadline(), None);
            assert_eq!(i.expire(18 + ADMISSION_MS), None);
            assert_eq!(
                i.publish(terminal(), peer(), 18 + ADMISSION_MS),
                Err(Failure::Busy)
            );
            assert_eq!(
                i.complete(
                    Request { binding: 99, ..q },
                    Some(peer()),
                    Ok(receipt(q, 10)),
                    18 + ADMISSION_MS
                ),
                None
            );
            assert!(i.busy());
            assert_eq!(
                i.complete(q, Some(peer()), Ok(receipt(q, 10)), 18 + ADMISSION_MS),
                None
            );
            assert!(!i.busy());
            let p = i.publish(terminal(), peer(), 18 + ADMISSION_MS).unwrap();
            assert!(p.request > q.request);
            assert!(!publish || p.controller > q.controller);
        }
    }
    #[test]
    fn delayed_control_completion_checks_time_without_an_expiry_pass() {
        for publish in [false, true] {
            for now in [16, 17 + ADMISSION_MS - 1, 17 + ADMISSION_MS] {
                let mut i = owner();
                let q = control_request(&mut i, publish, 17);
                let done = i.complete(q, Some(peer()), Ok(receipt(q, 10)), now);
                assert_eq!(
                    failure(done),
                    if now == 17 + ADMISSION_MS - 1 {
                        None
                    } else {
                        Some(Failure::Timeout)
                    }
                );
                assert!(!i.busy());
            }
        }
    }
    #[test]
    fn control_clock_regression_expires_and_overflow_cannot_start() {
        for publish in [false, true] {
            let mut i = owner();
            let q = control_request(&mut i, publish, 17);
            assert_eq!(failure(i.expire(16)), Some(Failure::Timeout));
            assert_eq!(i.complete(q, Some(peer()), Ok(receipt(q, 10)), 17), None);
        }
        let mut i = owner();
        let late = u64::MAX - ADMISSION_MS + 1;
        assert_eq!(i.publish(terminal(), peer(), late), Err(Failure::Invalid));
        assert_eq!(
            i.control(Op::Bind, terminal().route, 42, 4, late),
            Err(Failure::Invalid)
        );
        let s = register(&mut i);
        assert_eq!(s.controller, 1);
        assert_eq!(i.begin(peer(), s, target(), 2, late), Err(Failure::Invalid));
        assert!(!i.busy());
        assert_eq!(i.payload_reservation(), 0);
        let q = i
            .control(Op::Unbind, terminal().route, 0, 4, u64::MAX - ADMISSION_MS)
            .unwrap();
        assert_eq!(i.deadline(), Some(u64::MAX));
        assert_eq!(
            failure(i.complete(q, None, Ok(receipt(q, 10)), u64::MAX)),
            Some(Failure::Timeout)
        );
    }
    #[test]
    fn transport_close_is_terminal_and_does_not_duplicate_expired_results() {
        for publish in [false, true] {
            for expire in [false, true] {
                let mut i = owner();
                let q = control_request(&mut i, publish, 0);
                if expire {
                    assert_eq!(failure(i.expire(ADMISSION_MS)), Some(Failure::Timeout));
                }
                let done = i.transport_closed(ADMISSION_MS);
                assert_eq!(
                    failure(done),
                    if expire { None } else { Some(Failure::Gone) }
                );
                assert!(!i.busy());
                assert_eq!(i.deadline(), None);
                assert_eq!(i.transport_closed(ADMISSION_MS), None);
                i.seat(Some(2));
                assert_eq!(
                    i.publish(terminal(), peer(), ADMISSION_MS),
                    Err(Failure::Denied)
                );
                assert_eq!(i.complete(q, Some(peer()), Ok(receipt(q, 10)), 0), None);
            }
        }
    }
    #[test]
    fn transport_close_retires_registered_modes_payload_and_pending_check() {
        let mut i = owner();
        let s = register(&mut i);
        i.report(peer(), s, 1, Mode::Normal, false, "nora").unwrap();
        let id = stage(&mut i, s, b"secret");
        let q = i.commit(peer(), s, target(), id, 0, 0).unwrap();
        assert_eq!(failure(i.transport_closed(1)), Some(Failure::Gone));
        assert_eq!(i.mode(terminal().route), None);
        assert_eq!(i.payload_reservation(), 0);
        assert_eq!(i.generation(), 0);
        i.seat(Some(2));
        assert!(i.report(peer(), s, 2, Mode::Normal, false, "nora").is_err());
        assert_eq!(finish(&mut i, q, 10), None);
        assert_eq!(i.transport_closed(2), None);
    }
    #[test]
    fn control_publication_and_clipboard_share_one_sequence_and_slot() {
        let mut i = owner();
        let q = i.control(Op::Bind, terminal().route, 42, 4, 0).unwrap();
        assert_eq!(q.request, 1);
        assert_eq!(i.publish(terminal(), peer(), 0), Err(Failure::Busy));
        assert!(matches!(
            finish(&mut i, q, 10),
            Some(Completion::Control { result: Ok(_), .. })
        ));
        let p = i.publish(terminal(), peer(), 0).unwrap();
        assert_eq!(p.request, 2);
        assert_eq!(
            i.control(Op::Unbind, terminal().route, 0, 4, 0),
            Err(Failure::Busy)
        );
        let Some(Completion::Published { result: Ok(s), .. }) = finish(&mut i, p, 10) else {
            panic!()
        };
        let c = i.begin(peer(), s, target(), 0, 0).unwrap();
        assert_eq!(c.request, 3);
        assert_eq!(i.publish(terminal(), peer(), 0), Err(Failure::Busy));
        assert!(finish(&mut i, c, 10).is_some());
        assert_eq!(
            i.control(Op::Unbind, terminal().route, 0, 4, 0)
                .unwrap()
                .request,
            4
        );
    }
    #[test]
    fn cancellation_holds_transport_slot_until_exact_completion() {
        let mut i = owner();
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 3, 0).unwrap();
        let wrong = Target {
            fid: 88,
            ..target()
        };
        assert_eq!(i.cancel_pending(wrong), None);
        assert!(i.cancel_pending(target()).is_some());
        assert!(i.busy());
        assert_eq!(i.begin(peer(), s, wrong, 0, 0), Err(Failure::Busy));
        assert_eq!(finish(&mut i, Request { binding: 99, ..q }, 10), None);
        assert!(i.busy());
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(!i.busy());
        let next = i.begin(peer(), s, wrong, 0, 0).unwrap();
        assert!(next.request > q.request);
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(i.busy());
        assert!(finish(&mut i, next, 10).is_some());
    }
    #[test]
    fn bind_retirement_uses_incarnation_even_without_controller() {
        for old_event in [true, false] {
            let mut i = owner();
            let route = terminal().route;
            let q = i.control(Op::Bind, route, 42, 4, 0).unwrap();
            i.route_gone(if old_event {
                RouteKey {
                    incarnation: 1,
                    ..route
                }
            } else {
                route
            });
            assert!(i.busy());
            let Some(Completion::Control { result, .. }) = finish(&mut i, q, 10) else {
                panic!()
            };
            assert_eq!(result.is_ok(), old_event);
        }
    }
    #[test]
    fn pending_publication_cannot_survive_retirement_or_missing_peer() {
        for cause in 0..5 {
            let mut i = owner();
            let q = i.publish(terminal(), peer(), 0).unwrap();
            match cause {
                0 => {
                    i.disconnect(peer().connection);
                }
                1 => {
                    i.route_gone(terminal().route);
                }
                2 => {
                    i.terminal_state(terminal().route, 5, 99);
                }
                3 => {
                    i.seat(None);
                    i.seat(Some(2));
                }
                _ => {}
            }
            assert!(i.busy());
            assert!(matches!(
                i.complete(
                    q,
                    if cause == 4 { None } else { Some(peer()) },
                    Ok(receipt(q, 10)),
                    0
                ),
                Some(Completion::Published { result: Err(_), .. })
            ));
            let s = register(&mut i);
            assert!(s.controller > q.controller);
        }
    }
    #[test]
    fn same_epoch_subject_retirement_cancels_payload_and_mode_together() {
        let mut i = owner();
        let s = register(&mut i);
        i.report(peer(), s, 1, Mode::Normal, false, "nora").unwrap();
        let id = stage(&mut i, s, b"hello");
        let q = i.commit(peer(), s, target(), id, 0, 0).unwrap();
        assert!(i.terminal_state(terminal().route, 5, 99).is_some());
        assert_eq!(i.mode(terminal().route), None);
        assert!(i.busy());
        assert_eq!(i.payload_reservation(), 0);
        assert_eq!(finish(&mut i, q, 10), None);
        assert_eq!(i.generation(), 0);
        assert!(i.report(peer(), s, 2, Mode::Normal, false, "nora").is_err());
    }
    #[test]
    fn focus_retains_mode_and_earliest_boundary_for_snapshot_reads() {
        for focus in [10, 11, 12, 99] {
            let mut i = owner();
            let s = register(&mut i);
            copy(&mut i, s, b"proportional \xc3\xa9");
            i.report(peer(), s, 1, Mode::Visual, true, "selection")
                .unwrap();
            let q = i.get(peer(), s, target(), 0).unwrap();
            assert_eq!(i.focus_lost(terminal().route, 11), None);
            i.focus_lost(terminal().route, 13);
            assert_eq!(i.mode(terminal().route).unwrap().mode, Mode::Visual);
            let Some(Completion::Clipboard(done)) = finish(&mut i, q, focus) else {
                panic!()
            };
            if focus < 11 {
                let Outcome::Clipboard(snapshot) = done.result.unwrap() else {
                    panic!()
                };
                assert_eq!(
                    i.read(peer(), s, snapshot.transfer, 0, 100, 0),
                    Ok(&b"proportional \xc3\xa9"[..])
                );
                i.disconnect(peer().connection);
                assert!(i.read(peer(), s, snapshot.transfer, 0, 100, 0).is_err());
            } else {
                assert_eq!(done.result, Err(Failure::Gone));
            }
        }
    }
    #[test]
    fn focus_loss_cancels_begin_but_does_not_release_flight() {
        let mut i = owner();
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 5, 0).unwrap();
        assert!(i.focus_lost(terminal().route, 11).is_some());
        assert!(i.busy());
        assert_eq!(finish(&mut i, q, 10), None);
        assert_eq!(i.payload_reservation(), 0);
        assert!(i.begin(peer(), s, target(), 1, 0).is_ok());
    }
    #[test]
    fn expiry_and_sak_drain_without_publishing_or_restoring_authority() {
        for sak in [false, true] {
            let mut i = owner();
            let s = register(&mut i);
            let id = stage(&mut i, s, b"private");
            let q = i.commit(peer(), s, target(), id, 0, 0).unwrap();
            assert_eq!(i.deadline(), Some(ADMISSION_MS));
            let done = if sak {
                i.seat(None).map(Completion::Clipboard)
            } else {
                i.expire(ADMISSION_MS)
            };
            assert!(matches!(
                done,
                Some(Completion::Clipboard(Completed { result: Err(_), .. }))
            ));
            assert!(i.busy());
            if sak {
                i.seat(Some(3));
            }
            assert_eq!(i.publish(terminal(), peer(), 0), Err(Failure::Busy));
            assert_eq!(finish(&mut i, q, 10), None);
            assert_eq!(i.generation(), 0);
            assert!(!i.busy());
            if sak {
                assert!(i.report(peer(), s, 1, Mode::Normal, false, "").is_err());
            }
        }
    }
    #[test]
    fn seat_round_trip_cannot_revive_pending_host_control() {
        let mut i = owner();
        let q = i.control(Op::Bind, terminal().route, 42, 4, 0).unwrap();
        i.seat(None);
        i.seat(Some(2));
        assert!(i.busy());
        assert!(matches!(
            finish(&mut i, q, 10),
            Some(Completion::Control {
                result: Err(Failure::Gone),
                ..
            })
        ));
        assert!(!i.busy());
    }
    #[test]
    fn invalid_controls_and_receipts_never_authorize() {
        let mut i = owner();
        let r = terminal().route;
        assert_eq!(i.control(Op::Bind, r, 0, 4, 0), Err(Failure::Invalid));
        let q = i.control(Op::Bind, r, 42, 4, 0).unwrap();
        assert_eq!(q.request, 2);
        assert!(matches!(
            finish(&mut i, q, 0),
            Some(Completion::Control {
                result: Err(Failure::Gone),
                ..
            })
        ));
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 5, 0).unwrap();
        assert_eq!(
            finish(&mut i, q, 0),
            Some(Completion::Clipboard(Completed {
                target: target(),
                result: Err(Failure::Gone)
            }))
        );
        assert_eq!(i.payload_reservation(), 0);
    }
    #[test]
    fn host_unbind_retires_locally_even_when_transport_refuses() {
        let mut i = owner();
        let s = register(&mut i);
        let id = stage(&mut i, s, b"retire");
        let q = i.control(Op::Unbind, terminal().route, 0, 4, 0).unwrap();
        assert!(i.write(peer(), s, id, 0, b"x", 0).is_err());
        assert_eq!(i.payload_reservation(), 0);
        assert!(matches!(
            i.complete(q, None, Err(Failure::Denied), 0),
            Some(Completion::Control { result: Err(_), .. })
        ));
        assert!(i.begin(peer(), s, target(), 0, 0).is_err());
    }
    #[test]
    fn stream_events_match_binding_before_resolving_local_route() {
        use libhalcyon::interaction_events::Body;
        let mut i = owner();
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 3, 0).unwrap();
        assert_eq!(
            i.observe(Body::Retired {
                leaf: terminal().route.leaf,
                binding: 99
            }),
            Ok(None)
        );
        assert_eq!(
            i.observe(Body::FocusLost {
                leaf: terminal().route.leaf,
                binding: 99,
                epoch: 11
            }),
            Ok(None)
        );
        assert!(i
            .observe(Body::FocusLost {
                leaf: terminal().route.leaf,
                binding: 4,
                epoch: 11
            })
            .unwrap()
            .is_some());
        assert_eq!(finish(&mut i, q, 10), None);
        let q = i.begin(peer(), s, target(), 3, 0).unwrap();
        assert!(i
            .observe(Body::Terminal {
                leaf: terminal().route.leaf,
                binding: 4,
                foreground: 5,
                subject: 99
            })
            .unwrap()
            .is_some());
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(i.begin(peer(), s, target(), 0, 0).is_err());
    }
    #[test]
    fn stream_reset_retires_without_granting_seat_membership() {
        use libhalcyon::interaction_events::Body;
        let mut i = owner();
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 1, 0).unwrap();
        assert!(i.observe(Body::Reset).unwrap().is_some());
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(i.begin(peer(), s, target(), 0, 0).is_err());
        let s2 = register(&mut i);
        assert!(s2.controller > s.controller);
        i.seat(None);
        i.observe(Body::Reset).unwrap();
        assert_eq!(i.publish(terminal(), peer(), 0), Err(Failure::Denied));
    }
    /// The same of two terminals with a program in each: what is told of one says nothing of
    /// the other.
    #[test]
    fn a_merged_journal_says_nothing_of_another_terminal() {
        use crate::{hostbindings::{Bindings, Desired, Host}, paneroute::Routes};
        use libhalcyon::interaction_events::{Body, Journal};
        // The reader is two: this owner, and the terminals' hosts beside it.
        let at = [terminal(), Terminal { route: RouteKey { leaf: 3, incarnation: 3 }, binding: 9, ..terminal() }];
        let by = [peer(), Peer { connection: 27, stripes: 19, ..peer() }];
        let mut routes = Routes::empty();
        let mut desired = Desired::empty();
        let route = [0, 1].map(|n| {
            assert!(routes.insert(123 + n as u128, at[n].route.leaf));
            let route = *routes.get(&(123 + n as u128)).unwrap();
            assert!(desired.announce(&routes, Host { route, pid: 11 + n as u32, binding: at[n].binding }));
            route
        });
        let hosts = || {
            let mut b = Bindings::new();
            for _ in 0..2 {
                let action = b.plan(&desired, Some(2)).unwrap();
                let n = usize::from(action.host.binding == at[1].binding);
                let key = RouteKey { leaf: at[n].route.leaf, incarnation: route[n].incarnation };
                let q = owner().control(Op::Bind, key, 11 + n as u32, at[n].binding, 0).unwrap();
                assert!(b.started(action, q, 2));
                b.terminal_state(at[n].route.leaf, at[n].binding, 5);
                assert!(b.complete(q, Ok(())));
            }
            b
        };
        let mut seed = 1u64;
        let mut some = |n: u64| {
            seed ^= seed << 13;
            seed ^= seed >> 7;
            seed ^= seed << 17;
            seed % n
        };
        let to = |n: usize| Target { connection: by[n].connection, ..target() };
        for round in 0..5000 {
            let (waits, whose) = (some(3), some(2) as usize);
            let start = || {
                let mut i = owner();
                let s = [0, 1].map(|n| {
                    let q = i.publish(at[n], by[n], 0).unwrap();
                    match i.complete(q, Some(by[n]), Ok(receipt(q, 10)), 0).unwrap() {
                        Completion::Published { result: Ok(s), .. } => s,
                        other => panic!("{other:?}"),
                    }
                });
                copy(&mut i, s[0], b"text");
                let staged = [0, 1].map(|n| {
                    if waits == 0 && n == whose {
                        return 0;
                    }
                    let q = i.begin(by[n], s[n], to(n), 4, 0).unwrap();
                    let begun = i.complete(q, Some(by[n]), Ok(receipt(q, 10)), 0);
                    let Some(Completion::Clipboard(Completed { result: Ok(Outcome::Begun(id)), .. })) = begun else {
                        panic!("{begun:?}")
                    };
                    assert_eq!(i.write(by[n], s[n], id, 0, b"half", 0), Ok(4));
                    id
                });
                let n = whose;
                let q = match waits {
                    0 => Some(i.get(by[n], s[n], to(n), 0).unwrap()),
                    1 => Some(i.commit(by[n], s[n], to(n), staged[n], i.generation(), 0).unwrap()),
                    _ => None,
                };
                (i, q, s, staged)
            };
            let hear = |i: &mut Interaction, b: &mut Bindings, q: Option<Request>, body: Body| match body {
                Body::Decision { result, .. } => i.complete(q.unwrap(), Some(by[whose]), Ok(result.unwrap()), 0),
                body => {
                    match body {
                        Body::Retired { leaf, binding } => b.retired(leaf, binding),
                        Body::Terminal { leaf, binding, foreground, .. } => b.terminal_state(leaf, binding, foreground),
                        _ => {}
                    }
                    i.observe(body).unwrap().map(Completion::Clipboard)
                }
            };
            let (mut told_hosts, mut merged_hosts) = (hosts(), hosts());
            let (mut told, q, s, staged) = start();
            let mut merged = start().0;
            let mut journal = Journal::new(1).unwrap();
            journal.pop().unwrap();
            let (mut of_told, mut of_merged) = (alloc::vec::Vec::new(), alloc::vec::Vec::new());
            let (mut epoch, mut job) = (10, [5; 2]);
            let (count, decided) = (some(20), some(20));
            for k in 0..=count {
                if let Some(q) = q.filter(|_| k == decided.min(count)) {
                    let body = Body::decision(q, Ok(receipt(q, epoch)));
                    of_told.extend(hear(&mut told, &mut told_hosts, Some(q), body));
                    journal.push(body).unwrap();
                }
                epoch += 1;
                let n = some(2) as usize;
                let (leaf, binding) = (at[n].route.leaf, at[n].binding);
                job[n] += some(3) / 2;
                let body = match some(16) {
                    0..=6 => Body::FocusLost { leaf, binding, epoch },
                    7..=13 => Body::Terminal { leaf, binding, foreground: job[n], subject: some(2) * by[n].stripes },
                    14 => Body::Retired { leaf, binding },
                    _ => Body::Reset,
                };
                of_told.extend(hear(&mut told, &mut told_hosts, q, body));
                journal.push(body).unwrap();
                if some(3) == 0 {
                    let r = journal.pop().unwrap().unwrap();
                    of_merged.extend(hear(&mut merged, &mut merged_hosts, q, r.body));
                }
            }
            while let Some(r) = journal.pop().unwrap() {
                of_merged.extend(hear(&mut merged, &mut merged_hosts, q, r.body));
            }
            let rest = |i: &mut Interaction| {
                let each = [0, 1].map(|n| (i.registered(by[n], s[n]), i.write(by[n], s[n], staged[n], 0, b"half", 0)));
                (each, i.busy())
            };
            assert_eq!(alloc::format!("{of_merged:?}"), alloc::format!("{of_told:?}"), "round {round}");
            assert_eq!(rest(&mut merged), rest(&mut told), "round {round}");
            let seen = |b: &Bindings| [0, 1].map(|n| b.observed(&desired, route[n]));
            assert_eq!(seen(&merged_hosts), seen(&told_hosts), "round {round}");
        }
    }
    #[test]
    fn explicit_unbind_cancels_the_real_broker_and_retains_slot() {
        let mut i = owner();
        let s = register(&mut i);
        let q = i.begin(peer(), s, target(), 5, 0).unwrap();
        assert!(i.unbind(peer(), s).unwrap().is_some());
        assert!(i.busy());
        assert_eq!(finish(&mut i, q, 10), None);
        assert!(i.begin(peer(), s, target(), 0, 0).is_err());
        assert!(register(&mut i).controller > s.controller);
    }
}
