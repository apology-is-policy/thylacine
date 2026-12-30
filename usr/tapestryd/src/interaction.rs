//! Terminal authority lives in the compositor's ordered event loop.
use super::{Comp, Conn};
use alloc::vec::Vec;
use libhalcyon::interaction_control::{Op, Reply, Request, OWNER};
use libthyla_rs::err::Error;
use libthyla_rs::ninep as p9;
use libthyla_rs::pty_observer::{BindingId, Watch};
use libthyla_rs::{TPollFd, TPtyInteractionState, T_POLLERR, T_POLLHUP, T_POLLIN, T_POLLNVAL};

pub(super) struct Binding {
    conn: u64,
    leaf: u32,
    surface: usize,
    generation: u32,
    id: BindingId,
    watch: Watch,
    state: TPtyInteractionState,
    context: Option<Request>,
    last_controller: u64,
    focused: bool,
}
impl Drop for Binding {
    fn drop(&mut self) {
        let _ = self.id.unbind();
    }
}
/// A program with a tile of its own: `bound` is its BindOwner, which is binding and
/// published context in one. Nothing to unbind and no observer: it lasts while the
/// program has a tile, and no longer than the normal seat it was made on.
pub(super) struct Owner {
    conn: u64,
    bound: Request,
    focused: bool,
    /// The leaf the session was last told of; 0 since a loss, and before the first.
    told: u32,
}
fn errno(e: Error) -> u32 {
    e.as_errno() as u32
}
fn state(id: BindingId) -> Result<TPtyInteractionState, u32> {
    let s = id.state().map_err(errno)?;
    if s.version != 1 || s.flags & 1 == 0 || s.binding_id != id.locator() {
        Err(p9::E_NOENT)
    } else {
        Ok(s)
    }
}
impl Comp {
    fn interaction_surface(&self, conn: u64, leaf: u32) -> Option<(usize, u32)> {
        if conn == 0 || !self.session_declared(conn) {
            return None;
        }
        let slot = self.layout.slot_of_id(leaf)?;
        let n = match self.layout.get(slot)?.kind {
            super::pane::Kind::Leaf { surface: Some(n) } => n,
            _ => return None,
        };
        let surface = self.surf(n)?;
        if surface.owner_conn != conn {
            return None;
        }
        Some((n, surface.gen))
    }
    pub fn interaction_suspend(&mut self) {
        let changed = self.owners.iter().any(Option::is_some)
            || self
                .interactions
                .iter()
                .flatten()
                .any(|b| b.context.is_some());
        self.owners.fill_with(|| None);
        self.touched = 0;
        for b in self.interactions.iter_mut().flatten() {
            b.context = None;
        }
        if changed {
            for f in self.ordered.iter_mut().flatten() {
                let _ = f.journal.push(Body::Reset);
            }
        }
    }
    /// The normal seat is of this generation, and nothing of an earlier one stands. Asked
    /// before a request is decided and before keys are handed out, so that a key that comes
    /// before the first request of a seat is not taken for one of the seat before.
    pub fn interaction_on_seat(&mut self, generation: u64) {
        if self.interaction_seat != Some(generation) {
            self.interaction_suspend();
            self.interaction_seat = Some(generation);
        }
    }
    /// Called where the layout changes, before anything is drawn, and before a request is
    /// decided. A focus that was away is told of even if it is back by then: what it
    /// cancels was begun before.
    pub fn interaction_sweep(&mut self) {
        for i in 0..self.interactions.len() {
            let stale = self.interactions[i].as_ref().is_some_and(|b| {
                self.interaction_surface(b.conn, b.leaf) != Some((b.surface, b.generation))
            });
            if stale {
                self.interaction_retire(i);
            }
        }
        for i in 0..self.owners.len() {
            let stale = self.owners[i].as_ref().is_some_and(|o| {
                !self.session_declared(o.conn) || !self.owner_has_tile(o.conn, o.bound.subject)
            });
            if stale {
                self.owner_retire(i);
            }
        }
        self.interaction_focus();
    }
    /// Process `stripes` made surface `n` itself. The session's own surfaces are its
    /// terminals', which bind as terminals.
    fn owns(&self, conn: u64, stripes: u64, n: usize) -> bool {
        self.surf(n)
            .is_some_and(|s| s.owner_peer == stripes && s.owner_conn != conn)
    }
    fn owner_has_tile(&self, conn: u64, stripes: u64) -> bool {
        self.layout
            .hosted_leaves()
            .iter()
            .any(|&(_, n)| self.owns(conn, stripes, n))
    }
    fn owner_has_focus(&self, conn: u64, stripes: u64) -> bool {
        self.layout
            .focused_surface()
            .is_some_and(|n| self.owns(conn, stripes, n))
    }
    /// Surface `n` is handed a real key press or click. It speaks for the program that has
    /// the focus, in any of its surfaces; whether it is registered yet does not matter.
    pub(super) fn interaction_touched(&mut self, n: usize) {
        let made_by = |n: usize| self.surf(n).map_or(0, |s| s.owner_peer);
        let focused = self.layout.focused_surface().map_or(0, made_by);
        if focused != 0 && made_by(n) == focused {
            self.touched = focused;
        }
    }
    fn owner_retire(&mut self, i: usize) {
        if let Some(o) = self.owners[i].take() {
            let (leaf, binding) = (0, o.bound.binding);
            let _ = self.ordered_emit(o.conn, Body::Retired { leaf, binding });
        }
    }
    /// Tells whoever had the focus and has it no more. From one tile of a program to
    /// another of its own is no loss: the program keeps the keyboard. Of such a program
    /// the session hears too which of its tiles it is.
    fn interaction_focus(&mut self) {
        let (at, epoch) = (self.layout.focused_surface(), self.layout.epoch);
        if at.and_then(|n| self.surf(n)).map(|s| s.owner_peer) != Some(self.touched) {
            self.touched = 0;
        }
        for i in 0..self.interactions.len() {
            let Some(b) = self.interactions[i].as_mut() else {
                continue;
            };
            let has = at == Some(b.surface);
            if core::mem::replace(&mut b.focused, has) && !has {
                let (conn, leaf, binding) = (b.conn, b.leaf, b.id.locator());
                let lost = Body::FocusLost {
                    leaf,
                    binding,
                    epoch,
                };
                let _ = self.ordered_emit(conn, lost);
            }
        }
        for i in 0..self.owners.len() {
            let Some((conn, bound, had)) = self.owners[i]
                .as_ref()
                .map(|o| (o.conn, o.bound, o.focused))
            else {
                continue;
            };
            let has = self.owner_has_focus(conn, bound.subject);
            let leaf = self.layout.focused_id().filter(|_| has).unwrap_or(0);
            let o = self.owners[i].as_mut().unwrap();
            o.focused = has;
            let gained = core::mem::replace(&mut o.told, leaf) != leaf && has;
            let binding = bound.binding;
            if had && !has {
                let lost = Body::FocusLost {
                    leaf: 0,
                    binding,
                    epoch,
                };
                let _ = self.ordered_emit(conn, lost);
            } else if gained {
                let _ = self.ordered_emit(conn, Body::FocusGained { leaf, binding });
            }
        }
    }
    /// A change of the focus that `reconcile` makes, whose sweep has been by then.
    pub(super) fn refocus(&mut self, slot: usize) {
        self.layout.focus(slot);
        self.interaction_focus();
    }
    fn owner_request(&mut self, conn: u64, seat: u64, r: Request) -> Result<Reply, u32> {
        if conn == 0 || !self.session_declared(conn) {
            return Err(p9::E_PERM);
        }
        let focused = self.owner_has_focus(conn, r.subject);
        if r.op == Op::BindOwner {
            if !self.owner_has_tile(conn, r.subject) {
                return Err(p9::E_NOENT);
            }
            let held = |o: &Owner| o.conn == conn;
            if self
                .owners
                .iter()
                .flatten()
                .any(|o| held(o) && o.bound.controller >= r.controller)
            {
                return Err(p9::E_INVAL);
            }
            let earlier = self.owners.iter().position(|o| {
                o.as_ref()
                    .is_some_and(|o| held(o) && o.bound.subject == r.subject)
            });
            let slot = earlier
                .or_else(|| self.owners.iter().position(Option::is_none))
                .ok_or(p9::E_NOMEM)?;
            self.owner_retire(slot);
            self.owners[slot] = Some(Owner {
                conn,
                bound: r,
                focused,
                told: 0,
            });
        } else {
            let o = self
                .owners
                .iter()
                .flatten()
                .find(|o| o.conn == conn && o.bound.binding == r.binding)
                .ok_or(p9::E_NOENT)?;
            let same = Request {
                op: r.op,
                request: r.request,
                ..o.bound
            };
            if same != r || !focused || self.touched != r.subject {
                return Err(p9::E_PERM);
            }
        }
        Ok(Reply {
            op: r.op,
            request: r.request,
            focus: self.layout.epoch,
            seat,
            foreground: 0,
        })
    }
    pub fn interaction_poll(&self, fds: &mut Vec<TPollFd>) {
        for b in self.interactions.iter().flatten() {
            fds.push(TPollFd {
                fd: b.watch.as_raw_fd(),
                events: T_POLLIN,
                revents: 0,
            });
        }
    }
    pub fn interaction_ready(&mut self, fds: &[TPollFd]) {
        for i in 0..self.interactions.len() {
            let Some(b) = self.interactions[i].as_mut() else {
                continue;
            };
            let Some(p) = fds.iter().find(|p| p.fd == b.watch.as_raw_fd()) else {
                continue;
            };
            if p.revents == 0 {
                continue;
            }
            if p.revents & (T_POLLHUP | T_POLLERR | T_POLLNVAL) != 0 {
                self.interaction_retire(i);
                continue;
            }
            match b.watch.read() {
                Ok(Some(s))
                    if s.version == 1 && s.binding_id == b.id.locator() && s.flags & 1 != 0 =>
                {
                    if s.foreground_epoch != b.state.foreground_epoch
                        || s.flags & 2 == 0
                        || b.context.is_some_and(|c| c.subject != s.subject_stripes)
                    {
                        b.context = None;
                    }
                    let changed = b.state.foreground_epoch != s.foreground_epoch
                        || b.state.subject_stripes != s.subject_stripes
                        || b.state.flags != s.flags;
                    b.state = s;
                    if changed {
                        self.interaction_notify_terminal(i);
                    }
                }
                Err(Error::WouldBlock) => {}
                _ => self.interaction_retire(i),
            }
        }
    }
    pub(super) fn interaction_request(&mut self, conn: u64, r: Request) -> Result<Reply, u32> {
        self.interaction_sweep();
        let (seat, phase) = self.gpu.seat_state().map_err(|_| p9::E_PERM)?;
        // The seat can change after the loop's initial sample. Never accept
        // a previous episode's context under a fresh generation.
        self.interaction_on_seat(seat);
        if phase != 0 || self.layout.epoch == u64::MAX {
            self.interaction_suspend();
            return Err(p9::E_PERM);
        }
        if r.binding & OWNER != 0 {
            return self.owner_request(conn, seat, r);
        }
        let (surface, generation) = self.interaction_surface(conn, r.leaf).ok_or(p9::E_PERM)?;
        let index = self
            .interactions
            .iter()
            .position(|x| x.as_ref().is_some_and(|b| b.leaf == r.leaf));
        if r.op == Op::Bind {
            if index.is_some()
                || self
                    .interactions
                    .iter()
                    .flatten()
                    .any(|b| b.id.locator() == r.binding)
            {
                return Err(p9::E_BUSY);
            }
            let id = BindingId::from_locator(r.binding).map_err(errno)?;
            let s = state(id)?;
            if s.binder_pid != r.binder_pid {
                return Err(p9::E_PERM);
            }
            let slot = self
                .interactions
                .iter()
                .position(Option::is_none)
                .ok_or(p9::E_NOMEM)?;
            let watch = id.watch().map_err(errno)?;
            self.interactions[slot] = Some(Binding {
                conn,
                leaf: r.leaf,
                surface,
                generation,
                id,
                watch,
                state: s,
                context: None,
                last_controller: 0,
                focused: self.layout.focused_surface() == Some(surface),
            });
            self.interaction_notify_terminal(slot);
            return Ok(Reply {
                op: r.op,
                request: r.request,
                focus: self.layout.epoch,
                seat,
                foreground: s.foreground_epoch,
            });
        }
        let i = index.ok_or(p9::E_NOENT)?;
        let b = self.interactions[i].as_mut().unwrap();
        if b.conn != conn || b.id.locator() != r.binding {
            return Err(p9::E_PERM);
        }
        if r.op == Op::Unbind {
            self.interaction_retire(i);
            return Ok(Reply {
                op: r.op,
                request: r.request,
                focus: self.layout.epoch,
                seat,
                foreground: 0,
            });
        }
        let s = state(b.id)?;
        let changed = b.state.foreground_epoch != s.foreground_epoch
            || b.state.subject_stripes != s.subject_stripes
            || b.state.flags != s.flags;
        if s.foreground_epoch != b.state.foreground_epoch
            || s.flags & 2 == 0
            || b.context.is_some_and(|c| c.subject != s.subject_stripes)
        {
            b.context = None;
        }
        b.state = s;
        if changed {
            self.interaction_notify_terminal(i);
        }
        let b = self.interactions[i].as_mut().unwrap();
        if r.op == Op::Publish {
            if r.controller < b.last_controller
                || (r.controller == b.last_controller
                    && !b
                        .context
                        .is_some_and(|c| c.subject == r.subject && c.epoch < r.epoch))
            {
                return Err(p9::E_INVAL);
            }
            b.context = None;
            b.id.acknowledge(r.foreground, r.subject).map_err(errno)?;
            b.context = Some(r);
            b.last_controller = r.controller;
            // ACK changes nomination even when the foreground epoch is unchanged.
            b.state = state(b.id)?;
            self.interaction_notify_terminal(i);
        } else {
            let c = b.context.ok_or(p9::E_NOENT)?;
            if (c.controller, c.context, c.epoch, c.foreground, c.subject)
                != (r.controller, r.context, r.epoch, r.foreground, r.subject)
            {
                return Err(p9::E_PERM);
            }
            if self.layout.focused_surface() != Some(surface) {
                return Err(p9::E_PERM);
            }
            b.id.check(r.foreground, r.subject).map_err(errno)?;
        }
        Ok(Reply {
            op: r.op,
            request: r.request,
            focus: self.layout.epoch,
            seat,
            foreground: r.foreground,
        })
    }
}

/// One reusable ctl transaction. Only a strictly newer request can replace it;
/// exact retries return the stored decision, including failures, without ACKing
/// or checking a second time. The broker must never reuse a consumed receipt.
#[derive(Clone, Copy, Debug, PartialEq, Eq)]
pub(super) struct Transaction {
    pub request: Request,
    pub result: Result<[u8; libhalcyon::interaction_control::REPLY_BYTES], u32>,
}
impl Conn {
    pub(super) fn interaction_control(
        &mut self,
        comp: &mut Comp,
        i: usize,
        data: &[u8],
    ) -> Result<(), u32> {
        let r = Request::decode(data).ok_or(p9::E_INVAL)?;
        if let Some(previous) = self.fids[i].as_ref().unwrap().interaction {
            if r == previous.request {
                return previous.result.map(|_| ());
            }
            if r.request <= previous.request.request {
                return Err(p9::E_INVAL);
            }
        }
        let result = comp.interaction_request(self.conn_id, r).map(Reply::encode);
        self.fids[i].as_mut().unwrap().interaction = Some(Transaction { request: r, result });
        result.map(|_| ())
    }
}

use libhalcyon::interaction_events::{Body, Journal, Record, BINDINGS};
const _: () = assert!(super::pane::MAX_PANES < BINDINGS);
pub(super) struct Feed {
    conn: u64,
    journal: Journal,
}
impl Comp {
    pub(super) fn ordered_install(&mut self, conn: u64) -> Result<(), u32> {
        if !self.session_declared(conn) || self.ordered.iter().flatten().any(|f| f.conn == conn) {
            return Err(p9::E_PERM);
        }
        let slot = self
            .ordered
            .iter()
            .position(Option::is_none)
            .ok_or(p9::E_NOMEM)?;
        let next = self.next_ordered.checked_add(1).ok_or(p9::E_NOMEM)?;
        let mut journal = Journal::new(self.next_ordered).ok_or(p9::E_NOMEM)?;
        for b in self
            .interactions
            .iter()
            .flatten()
            .filter(|b| b.conn == conn)
        {
            journal.push(terminal_event(b)).map_err(|_| p9::E_NOMEM)?;
        }
        self.next_ordered = next;
        self.ordered[slot] = Some(Feed { conn, journal });
        Ok(())
    }
    fn ordered_emit(&mut self, conn: u64, event: Body) -> Result<(), u32> {
        let Some(f) = self.ordered.iter_mut().flatten().find(|f| f.conn == conn) else {
            return Ok(());
        };
        #[cfg(feature = "test-mode")]
        let merged = f.journal.merged();
        if f.journal.push(event).is_err() {
            self.contexts_gone(conn);
            return Err(super::E_IO);
        }
        #[cfg(feature = "test-mode")]
        if f.journal.merged() / 64 != merged / 64 {
            say!(
                "tapestryd: ordered stream: {} records merged",
                f.journal.merged()
            );
        }
        Ok(())
    }
    /// The stream that told `conn` of its contexts is gone, and they with it.
    fn contexts_gone(&mut self, conn: u64) {
        for b in self
            .interactions
            .iter_mut()
            .flatten()
            .filter(|b| b.conn == conn)
        {
            b.context = None;
        }
        for o in &mut self.owners {
            if o.as_ref().is_some_and(|o| o.conn == conn) {
                *o = None;
            }
        }
    }
    pub(super) fn ordered_remove(&mut self, conn: u64) {
        for f in &mut self.ordered {
            if f.as_ref().is_some_and(|f| f.conn == conn) {
                *f = None;
            }
        }
        self.contexts_gone(conn);
    }
    pub(super) fn ordered_pop(&mut self, conn: u64) -> Result<Option<Record>, u32> {
        self.ordered
            .iter_mut()
            .flatten()
            .find(|f| f.conn == conn)
            .ok_or(p9::E_NOENT)?
            .journal
            .pop()
            .map_err(|_| super::E_IO)
    }
    fn interaction_retire(&mut self, i: usize) {
        if let Some(b) = self.interactions[i].take() {
            let _ = self.ordered_emit(
                b.conn,
                Body::Retired {
                    leaf: b.leaf,
                    binding: b.id.locator(),
                },
            );
        }
    }
    fn interaction_notify_terminal(&mut self, i: usize) {
        if let Some(b) = &self.interactions[i] {
            let (conn, event) = (b.conn, terminal_event(b));
            let _ = self.ordered_emit(conn, event);
        }
    }
}
fn terminal_event(b: &Binding) -> Body {
    Body::Terminal {
        leaf: b.leaf,
        binding: b.id.locator(),
        foreground: b.state.foreground_epoch,
        subject: if b.state.flags & 2 != 0 {
            b.state.subject_stripes
        } else {
            0
        },
    }
}
impl Conn {
    pub(super) fn ordered_control(
        &mut self,
        comp: &mut Comp,
        i: usize,
        data: &[u8],
    ) -> Result<(), u32> {
        if !comp
            .ordered
            .iter()
            .flatten()
            .any(|f| f.conn == self.conn_id && !f.journal.failed())
        {
            return Err(super::E_IO);
        }
        let r = Request::decode(data).ok_or(p9::E_INVAL)?;
        // The existing cache performs the authority operation at most once.
        let _ = self.interaction_control(comp, i, data);
        let transaction = self.fids[i]
            .as_ref()
            .unwrap()
            .interaction
            .ok_or(p9::E_INVAL)?;
        if transaction.request != r {
            return Err(p9::E_INVAL);
        }
        let result = transaction
            .result
            .and_then(|b| Reply::decode(&b, r).ok_or(super::E_IO));
        comp.ordered_emit(self.conn_id, Body::decision(r, result))?;
        // A program that registered with the focus: the session knows its binding only now.
        comp.interaction_focus();
        Ok(())
    }
}
