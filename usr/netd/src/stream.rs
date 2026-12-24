//! TCP conversations (docs/NET-DESIGN.md 3.6): the verbs, the listeners and their ears,
//! and what a read, a write and a poll of `data` get. The rest of `impl Net` is server.rs.
use super::*;
use dgram::{Addr, ANY, LOCALHOST};
use smoltcp::socket::Socket;
use smoltcp::time::Duration as SmolDuration;

/// Calls a listener holds on each stack that nobody has taken yet.
pub(super) const BACKLOG: usize = 16;
/// How long a caller may be silent halfway through the handshake.
const HALF_OPEN: SmolDuration = SmolDuration::from_secs(20);
/// How long a peer may be silent with bytes of ours unanswered: Linux's patience.
const SILENCE: SmolDuration = SmolDuration::from_secs(924);
/// How often a peer is asked that has bytes to take and says nothing.
const PROBE: SmolDuration = SmolDuration::from_secs(10);
/// The room a write waits for, unless it is shorter itself; `POLLOUT` promises it.
pub(super) const ROOM: usize = 16_384;
/// How long a reset may take to leave: smoltcp sends it when it next looks at the socket.
const RESET_MS: u64 = 1_000;

/// What a TCP conversation is, beside what its transport knows.
#[derive(Default)]
pub(super) struct Stream {
    pub(super) stage: Stage,
    /// The local end a verb took: no other conversation gets its port.
    pub(super) bound: Option<Addr>,
    /// How the last dial failed, for whoever opens `data`.
    pub(super) refused: Option<u32>,
    /// An error no request was told yet.
    pub(super) tell: Option<u32>,
    /// The dial went through, and no request was told yet.
    pub(super) news: bool,
    /// `shutdown read`: nobody waits for bytes any more.
    pub(super) deaf: bool,
}

#[derive(Default)]
pub(super) enum Stage {
    #[default]
    Idle,
    /// Until this time, in [`Net::now_ms`]'s milliseconds.
    Dialing(u64),
    Listening,
    /// Its transport's state is the truth.
    Open,
    /// Both ends are done with the connection. The bytes nobody has read, and how many
    /// of them were read since.
    Over(Vec<u8>, usize),
}

/// The calls of one conversation that listens.
pub(super) struct Listener {
    n: u32,
    at: Addr,
    /// In the order they were made, so in the order the calls came. On each stack the
    /// last one listens, unless the queue is full.
    pub(super) ears: Vec<Ear>,
}

#[derive(Copy, Clone)]
pub(super) struct Ear {
    pub(super) h: SocketHandle,
    lo: bool,
}

fn endpoint(a: Addr) -> IpEndpoint {
    IpEndpoint::new(IpAddress::v4(a.ip[0], a.ip[1], a.ip[2], a.ip[3]), a.port)
}

fn socket() -> tcp::Socket<'static> {
    let rx = tcp::SocketBuffer::new(alloc::vec![0u8; TCP_RX_BUF]);
    let tx = tcp::SocketBuffer::new(alloc::vec![0u8; TCP_TX_BUF]);
    let mut s = tcp::Socket::new(rx, tx);
    s.set_nagle_enabled(false);
    s
}

fn room(s: &tcp::Socket) -> usize {
    s.send_capacity() - s.send_queue()
}

/// Whether our FIN is still to be sent or to be acknowledged, and every byte before it.
pub(super) fn fin_is_owed(s: &tcp::Socket) -> bool {
    matches!(
        s.state(),
        tcp::State::FinWait1 | tcp::State::Closing | tcp::State::LastAck
    )
}

/// Let smoltcp ask a peer for what it owes us an answer to, and give it up when it stays
/// silent. It counts a peer's silence also when nothing is asked of it. Nor does it ask a peer
/// without room for more: only a probe tells one that does not read from one that is gone, and
/// brings a lost window.
pub(super) fn ask_what_is_owed(s: &mut tcp::Socket) {
    // An unanswered FIN is owed an answer like any byte.
    let owes = s.send_queue() > 0 || fin_is_owed(s);
    if owes != s.timeout().is_some() {
        s.set_timeout(owes.then_some(SILENCE));
        s.set_keep_alive(owes.then_some(PROBE));
    }
}

/// Put `s` into the first free place of `set` behind `last`.
fn add_behind(
    set: &mut SocketSet<'static>,
    s: tcp::Socket<'static>,
    last: Option<SocketHandle>,
) -> SocketHandle {
    // A set gives its first free place, so the places before `last` are filled meanwhile.
    let nothing = || udp::PacketBuffer::new(Vec::new(), Vec::new());
    let mut fill = Vec::new();
    loop {
        let h = set.add(udp::Socket::new(nothing(), nothing()));
        if Some(h) > last {
            let _ = set.remove(h);
            break;
        }
        fill.push(h);
    }
    let h = set.add(s);
    for f in fill {
        let _ = set.remove(f);
    }
    h
}

impl Net {
    pub(super) fn stack(&self, lo: bool) -> &SocketSet<'static> {
        match &self.lo {
            Some(l) if lo => &l.sockets,
            _ => &self.sockets,
        }
    }

    pub(super) fn stack_mut(&mut self, lo: bool) -> &mut SocketSet<'static> {
        match &mut self.lo {
            Some(l) if lo => &mut l.sockets,
            _ => &mut self.sockets,
        }
    }

    /// Whether the way to `ip` is the loopback stack.
    pub(super) fn by_lo(&self, ip: [u8; 4]) -> bool {
        self.lo.is_some() && self.here().is_local(ip)
    }

    fn stream(&mut self, n: u32) -> &mut Stream {
        &mut self.slots[n as usize].tcp
    }

    fn tcp_free(&self, at: Addr) -> bool {
        let same = |b: Addr| b.port == at.port && (b.ip == ANY || at.ip == ANY || b.ip == at.ip);
        !self.slots.iter().filter_map(|s| s.tcp.bound).any(same)
    }

    /// Every port a TCP socket of this machine has.
    pub(super) fn tcp_ports_used(&self) -> Vec<u16> {
        let slots = self.slots.iter().filter(|s| s.proto == PROTO_TCP);
        let mut used: Vec<u16> = slots.filter_map(|s| s.local).map(|l| l.1).collect();
        let retired = self.retired.iter().filter_map(|r| {
            let s = self.stack(r.lo).get::<tcp::Socket>(r.handle);
            s.local_endpoint()
        });
        used.extend(retired.map(|e| e.port));
        // Both ends of a loopback connection are here, and the one that outlives the
        // other still answers for its port.
        let lo = self.lo.iter().flat_map(|l| l.sockets.iter());
        used.extend(lo.filter_map(|(_, s)| match s {
            Socket::Tcp(s) => s.remote_endpoint().map(|e| e.port),
            _ => None,
        }));
        used
    }

    /// A port none of them has, from an unpredictable start.
    fn tcp_pick(&self) -> Result<u16, u32> {
        let used = self.tcp_ports_used();
        let mut r = [0u8; 2];
        // Unfilled on a refusal: the port is then one that can be guessed.
        let _ = unsafe { libthyla_rs::t_getrandom(r.as_mut_ptr(), r.len(), 0) };
        dgram::ports(u16::from_le_bytes(r))
            .find(|p| !used.contains(p))
            .ok_or(p9::E_ADDRINUSE)
    }

    // ---- the verbs

    /// `bind [ip!]port`: the local end, port 0 for a free one.
    pub(super) fn tcp_bind(&mut self, n: u32, at: Addr) -> Result<(), u32> {
        let t = self.stream(n);
        if t.bound.is_some() || !matches!(t.stage, Stage::Idle) {
            return Err(p9::E_INVAL);
        }
        if at.ip != ANY && !self.here().is_local(at.ip) {
            return Err(p9::E_ADDRNOTAVAIL);
        }
        let at = match at.port {
            0 => Addr::new(at.ip, self.tcp_pick()?),
            _ if self.tcp_free(at) => at,
            _ => return Err(p9::E_ADDRINUSE),
        };
        self.stream(n).bound = Some(at);
        self.slots[n as usize].local = Some((at.ip, at.port));
        Ok(())
    }

    pub(super) fn tcp_unbind(&mut self, n: u32) {
        self.stream(n).bound = None;
        self.slots[n as usize].local = None;
    }

    /// `announce [[ip!]port]`: listen, at the end `bind` took if none is named.
    pub(super) fn tcp_announce(&mut self, n: u32, at: Option<Addr>) -> Result<(), u32> {
        let bound = self.stream(n).bound.is_some();
        match (&self.stream(n).stage, at) {
            (Stage::Listening, None) => return Ok(()),
            (Stage::Idle, None) if bound => {}
            (Stage::Idle, _) => self.tcp_bind(n, at.unwrap_or(Addr::new(ANY, 0)))?,
            _ => return Err(p9::E_INVAL),
        }
        let at = self.stream(n).bound.ok_or(p9::E_INVAL)?;
        self.listeners.push(Listener {
            n,
            at,
            ears: Vec::new(),
        });
        let k = self.listeners.len() - 1;
        self.tcp_arm(k, false);
        self.tcp_arm(k, true);
        if self.listeners[k].ears.is_empty() {
            self.listeners.pop();
            if !bound {
                self.tcp_unbind(n);
            }
            return Err(p9::E_NOBUFS);
        }
        *self.stream(n) = Stream {
            stage: Stage::Listening,
            bound: Some(at),
            ..Stream::default()
        };
        self.slots[n as usize].err = None;
        Ok(())
    }

    pub(super) fn tcp_connect(&mut self, n: u32, ip: [u8; 4], port: u16) -> Result<(), u32> {
        self.tcp_connect_from(n, None, ip, port)
    }

    /// `connect ip!port [at]`. Who asks again to learn how the last dial ended is told
    /// that, if nobody was yet, and nothing is dialed. A dial that is refused gives up the
    /// local end it took.
    pub(super) fn tcp_connect_from(
        &mut self,
        n: u32,
        at: Option<Addr>,
        ip: [u8; 4],
        port: u16,
    ) -> Result<(), u32> {
        let t = self.stream(n);
        match t.stage {
            Stage::Idle => {
                if let Some(e) = self.tcp_tell(n, false) {
                    return Err(e);
                }
            }
            Stage::Dialing(_) => return Err(p9::E_ALREADY),
            _ if t.news => return Ok(()),
            _ => return Err(p9::E_ISCONN),
        }
        let bound = self.stream(n).bound;
        // A free port is any, also the one an earlier dial got.
        let has = |at: Addr| bound.is_some_and(|b| at == b || at == Addr::new(b.ip, 0));
        let Some(at) = at.filter(|&at| !has(at)) else {
            return self.tcp_dial(n, ip, port);
        };
        self.tcp_bind(n, at)?;
        let r = self.tcp_dial(n, ip, port);
        if r.is_err() {
            self.tcp_unbind(n);
        }
        r
    }

    fn tcp_dial(&mut self, n: u32, ip: [u8; 4], port: u16) -> Result<(), u32> {
        let to = Addr::new(if ip == ANY { LOCALHOST } else { ip }, port);
        let bound = self.stream(n).bound;
        let here = self.here();
        let mut from = Addr::new(here.source(bound.map_or(ANY, |b| b.ip), to.ip)?, 0);
        let one = to.ip[0] < 224;
        if !here.is_local(to.ip) && !(one && self.routes(to.ip)) {
            return Err(p9::E_NETUNREACH);
        }
        from.port = match bound {
            Some(b) => b.port,
            None => self.tcp_pick()?,
        };
        let lo = self.by_lo(to.ip);
        self.tcp_yield_tuple(lo, from, to)?;
        if lo {
            // The other end of the last connection between these two is here as well, and
            // would take the new one's SYN.
            self.tcp_yield_tuple(lo, to, from)?;
        }
        if !self.tcp_admit() {
            return Err(p9::E_NOBUFS);
        }
        let mut s = socket();
        let iface = match &mut self.lo {
            Some(l) if lo => &mut l.iface,
            _ => &mut self.iface,
        };
        s.connect(iface.context(), endpoint(to), endpoint(from))
            .map_err(|_| p9::E_NETUNREACH)?;
        let h = self.stack_mut(lo).add(s);
        let until = self.now_ms() + CONNECT_TIMEOUT_MS;
        let slot = &mut self.slots[n as usize];
        slot.socket = Some(h);
        slot.lo = lo;
        slot.local = Some((from.ip, from.port));
        slot.remote = Some((to.ip, to.port));
        slot.err = None;
        slot.tcp = Stream {
            stage: Stage::Dialing(until),
            bound,
            ..Stream::default()
        };
        Ok(())
    }

    /// A second connection between the same two ends needs the first one gone: only one
    /// that sits out its TIME-WAIT makes room.
    fn tcp_yield_tuple(&mut self, lo: bool, from: Addr, to: Addr) -> Result<(), u32> {
        let ends = (Some(endpoint(from)), Some(endpoint(to)));
        let old = self.stack(lo).iter().find_map(|(h, s)| match s {
            Socket::Tcp(s) if (s.local_endpoint(), s.remote_endpoint()) == ends => {
                Some((h, s.state()))
            }
            _ => None,
        });
        let Some((h, state)) = old else {
            return Ok(());
        };
        let i = self
            .retired
            .iter()
            .position(|r| (r.handle, r.lo) == (h, lo));
        match i {
            Some(i) if state == tcp::State::TimeWait => {
                self.retired.swap_remove(i);
                let _ = self.stack_mut(lo).remove(h);
                Ok(())
            }
            _ => Err(p9::E_ADDRINUSE),
        }
    }

    pub(super) fn tcp_hangup(&mut self, n: u32) {
        let i = n as usize;
        match self.stream(n).stage {
            Stage::Open => {
                self.tcp_told(n);
                if let Some(h) = self.slots[i].socket {
                    let lo = self.slots[i].lo;
                    self.stack_mut(lo).get_mut::<tcp::Socket>(h).close();
                }
            }
            Stage::Over(..) => {}
            _ => {
                self.tcp_drop(n);
                *self.stream(n) = Stream::default();
                self.slots[i].local = None;
                self.slots[i].remote = None;
            }
        }
    }

    /// `shutdown read|write|both`: shutdown(2). The port stays, unlike with `hangup`.
    pub(super) fn tcp_shutdown(&mut self, n: u32, read: bool, write: bool) -> Result<(), u32> {
        let t = self.stream(n);
        match t.stage {
            Stage::Idle | Stage::Over(..) => return Err(p9::E_NOTCONN),
            Stage::Listening if !read => {}
            Stage::Open => {
                t.deaf |= read;
                if write {
                    self.tcp_hangup(n);
                }
            }
            Stage::Dialing(_) | Stage::Listening => {
                let bound = t.bound;
                self.tcp_hangup(n);
                self.stream(n).bound = bound;
                self.slots[n as usize].local = bound.map(|b| (b.ip, b.port));
            }
        }
        Ok(())
    }

    /// Give up what the conversation holds of either stack.
    pub(super) fn tcp_drop(&mut self, n: u32) {
        let i = n as usize;
        if let Some(h) = self.slots[i].socket.take() {
            if let Stage::Dialing(_) = self.slots[i].tcp.stage {
                let _ = self.set_mut(n).remove(h);
            } else {
                self.retire_tcp(h, self.slots[i].lo);
            }
        }
        let Some(k) = self.listeners.iter().position(|l| l.n == n) else {
            return;
        };
        for e in self.listeners.swap_remove(k).ears {
            let s = self.stack_mut(e.lo).get_mut::<tcp::Socket>(e.h);
            if s.state() == tcp::State::Listen {
                let _ = self.stack_mut(e.lo).remove(e.h);
            } else {
                s.abort();
                self.retire(e.h, e.lo, RESET_MS);
            }
        }
    }

    // ---- the listeners

    /// Every listener hears again on a stack that just took or lost something.
    pub(super) fn tcp_tend(&mut self, lo: bool) {
        for k in 0..self.listeners.len() {
            self.tcp_arm(k, lo);
        }
    }

    /// Forget the ears of listener `k` that lost their caller, and see to it that one is
    /// idle. smoltcp gives a segment to the first socket of its set that takes it, and an
    /// idle ear takes any SYN for its port: it stands behind all others with that port, or
    /// the repeated SYN of a call that is there already would open a second one, and that
    /// one take the first one's segments.
    fn tcp_arm(&mut self, k: usize, lo: bool) {
        let at = self.listeners[k].at;
        let hears = if lo {
            self.lo.is_some() && (at.ip == ANY || self.here().is_local(at.ip))
        } else {
            self.lo.is_none() || !is_loopback_v4(at.ip)
        };
        if !hears {
            return;
        }
        let mut ears = core::mem::take(&mut self.listeners[k].ears);
        let here = self.here();
        let apart = !lo && self.lo.is_some();
        let set = self.stack_mut(lo);
        let newest = ears.iter().filter(|e| e.lo == lo).next_back().map(|e| e.h);
        let mut idle = false;
        ears.retain(|e| {
            if e.lo != lo {
                return true;
            }
            let s = set.get_mut::<tcp::Socket>(e.h);
            // A caller on the network that has an address of this machine is forged.
            let forged = apart
                && s.remote_endpoint()
                    .is_some_and(|r| here.is_local(endpoint_octets(r).0));
            let keep = match s.state() {
                _ if forged => false,
                tcp::State::Closed => false,
                tcp::State::Listen => Some(e.h) == newest,
                tcp::State::SynReceived => true,
                _ => {
                    s.set_timeout(None);
                    true
                }
            };
            idle |= keep && s.state() == tcp::State::Listen;
            if !keep {
                let _ = set.remove(e.h);
            }
            keep
        });
        let calls = ears.iter().filter(|e| e.lo == lo).count();
        self.listeners[k].ears = ears;
        if idle || calls >= BACKLOG || !self.tcp_admit() {
            return;
        }
        let mut ears = core::mem::take(&mut self.listeners[k].ears);
        let set = self.stack_mut(lo);
        // The one a call just came to moves into the first free place, so that the set
        // does not grow with every call.
        if let Some(e) = ears.iter_mut().find(|e| e.lo == lo && Some(e.h) == newest) {
            if let Socket::Tcp(s) = set.remove(e.h) {
                e.h = set.add(s);
            }
        }
        let same = set.iter().filter_map(|(h, s)| match s {
            Socket::Tcp(s) if s.local_endpoint().map(|l| l.port) == Some(at.port) => Some(h),
            _ => None,
        });
        let last = same.max();
        let mut s = socket();
        s.set_timeout(Some(HALF_OPEN));
        let addr = (at.ip != ANY).then_some(endpoint(at).addr);
        let port = at.port;
        if s.listen(IpListenEndpoint { addr, port }).is_ok() {
            let h = add_behind(set, s, last);
            ears.push(Ear { h, lo });
        }
        self.listeners[k].ears = ears;
    }

    /// The call that came to listener `n` first: which listener, which ear.
    fn tcp_call(&self, n: u32) -> Option<(usize, usize)> {
        let k = self.listeners.iter().position(|l| l.n == n)?;
        let mut ears = self.listeners[k].ears.iter();
        let j = ears.position(|e| accept_ready(self.stack(e.lo).get::<tcp::Socket>(e.h)))?;
        Some((k, j))
    }

    pub(super) fn tcp_listens(&self, n: u32) -> bool {
        self.slot_proto(n) == Some(PROTO_TCP)
            && matches!(self.slots[n as usize].tcp.stage, Stage::Listening)
    }

    /// Make the call that came to listener `n` first a conversation of its own, with
    /// refs 0: whoever asked for it refs it. None while there is no call or no slot.
    pub(super) fn tcp_accept(&mut self, n: u32) -> Option<u32> {
        let (k, j) = self.tcp_call(n)?;
        let m = self.free_slot()?;
        let ear = self.listeners[k].ears.remove(j);
        let s = self.stack(ear.lo).get::<tcp::Socket>(ear.h);
        let (local, remote) = (s.local_endpoint(), s.remote_endpoint());
        let number = self.next_number();
        self.slots[m as usize] = Slot {
            used: true,
            proto: PROTO_TCP,
            socket: Some(ear.h),
            lo: ear.lo,
            local: local.map(endpoint_octets),
            remote: remote.map(endpoint_octets),
            number,
            tcp: Stream {
                stage: Stage::Open,
                ..Stream::default()
            },
            ..Slot::empty()
        };
        self.tcp_active += 1;
        self.tcp_opened = self.tcp_opened.saturating_add(1);
        self.tcp_arm(k, ear.lo);
        Some(m)
    }

    /// The same for an open that does not wait.
    pub(super) fn tcp_accept_now(&mut self, n: u32) -> Result<u32, u32> {
        if !self.tcp_listens(n) {
            return Err(p9::E_INVAL);
        }
        if self.tcp_call(n).is_none() {
            return Err(p9::E_AGAIN);
        }
        self.tcp_accept(n).ok_or(p9::E_NOBUFS)
    }

    /// Answer the held opens of `listen`: with a call each, or with the news that their
    /// listener was hung up.
    pub fn poll_accepts(&mut self) -> Vec<AcceptDone> {
        let mut done = Vec::new();
        let mut i = 0;
        while i < self.pending.len() {
            let p = self.pending[i];
            // A held open refs its listener, so its slot is still the same one; the
            // number says so if that ever stops being true.
            let there = self.tcp_listens(p.listening_n)
                && self.slots[p.listening_n as usize].number == p.listening_number;
            let new_n = if there {
                let Some(m) = self.tcp_accept(p.listening_n) else {
                    i += 1;
                    continue;
                };
                Ok(m)
            } else {
                Err(p9::E_INVAL)
            };
            self.pending.remove(i);
            done.push(AcceptDone {
                conn_id: p.conn_id,
                tag: p.tag,
                fid: p.fid,
                new_n,
            });
        }
        done
    }

    // ---- what became of the connections

    /// See what the last packets, or with `late` the clock, did to the conversations of
    /// one stack.
    pub(super) fn tcp_settle(&mut self, lo: bool, late: bool) {
        for n in 0..self.slots.len() {
            if self.slots[n].proto == PROTO_TCP && self.slots[n].lo == lo {
                self.tcp_settle_one(n as u32, late);
            }
        }
    }

    fn tcp_settle_one(&mut self, n: u32, late: bool) {
        let i = n as usize;
        let Some(h) = self.slots[i].socket else {
            return;
        };
        let now = self.now_ms();
        let s = self.set_mut(n).get_mut::<tcp::Socket>(h);
        let state = s.state();
        if let Stage::Dialing(until) = self.slots[i].tcp.stage {
            match state {
                tcp::State::Closed => return self.tcp_dial_failed(n, p9::E_CONNREFUSED),
                tcp::State::SynSent | tcp::State::SynReceived if now < until => return,
                tcp::State::SynSent | tcp::State::SynReceived => {
                    return self.tcp_dial_failed(n, p9::E_TIMEDOUT)
                }
                _ => {
                    self.slots[i].tcp.stage = Stage::Open;
                    self.slots[i].tcp.news = true;
                }
            }
        }
        match state {
            tcp::State::Closed | tcp::State::TimeWait => self.tcp_over(n, late),
            _ => {
                ask_what_is_owed(self.set_mut(n).get_mut::<tcp::Socket>(h));
            }
        }
    }

    /// The dial ended without a connection. Its socket goes at once, and not by `abort`:
    /// to send the reset smoltcp would ask for ever for a neighbour nobody answers for.
    fn tcp_dial_failed(&mut self, n: u32, e: u32) {
        let slot = &mut self.slots[n as usize];
        slot.tcp.stage = Stage::Idle;
        slot.tcp.refused = Some(e);
        slot.tcp.tell = Some(e);
        slot.local = slot.tcp.bound.map(|b| (b.ip, b.port));
        slot.remote = None;
        slot.err = Some(if e == p9::E_TIMEDOUT {
            "connect timed out"
        } else {
            "connection refused"
        });
        if let Some(h) = slot.socket.take() {
            let _ = self.set_mut(n).remove(h);
        }
    }

    /// Both ends are done with the connection: keep what nobody has read, and let the
    /// transport go.
    fn tcp_over(&mut self, n: u32, late: bool) {
        let i = n as usize;
        let Some(h) = self.slots[i].socket.take() else {
            return;
        };
        let lo = self.slots[i].lo;
        let s = self.stack_mut(lo).get_mut::<tcp::Socket>(h);
        let mut rest = Vec::new();
        let end = loop {
            let got = s.recv(|b| {
                rest.extend_from_slice(b);
                (b.len(), ())
            });
            if let Err(e) = got {
                break e;
            }
        };
        self.retire_tcp(h, lo);
        let slot = &mut self.slots[i];
        slot.tcp.stage = Stage::Over(rest, 0);
        if end != tcp::RecvError::Finished {
            let (e, why) = if late {
                (p9::E_TIMEDOUT, "connection timed out")
            } else {
                (p9::E_CONNRESET, "connection reset")
            };
            slot.tcp.tell = Some(e);
            slot.err = Some(why);
        }
    }

    // ---- `data`

    pub(super) fn data_open_verdict(&self, n: u32) -> DataOpen {
        if self.slot_proto(n) != Some(PROTO_TCP) {
            return DataOpen::Open;
        }
        let t = &self.slots[n as usize].tcp;
        match (&t.stage, t.refused) {
            (Stage::Dialing(_), _) => DataOpen::Hold,
            (_, Some(e)) => DataOpen::Refuse(e),
            _ => DataOpen::Open,
        }
    }

    /// Neither connected nor dialing nor listening: a dial that was hung up.
    pub(super) fn tcp_idle(&self, n: u32) -> bool {
        matches!(self.slots[n as usize].tcp.stage, Stage::Idle)
    }

    /// The error no request was told yet: this one is, unless it is the `rest` of one whose
    /// caller hears only how far it went.
    pub(super) fn tcp_tell(&mut self, n: u32, rest: bool) -> Option<u32> {
        let tell = &mut self.stream(n).tell;
        if rest {
            *tell
        } else {
            tell.take()
        }
    }

    /// A request that says so was told that the dial went through.
    pub(super) fn tcp_told(&mut self, n: u32) {
        self.stream(n).news = false;
    }

    pub(super) fn tcp_put(&mut self, n: u32, data: &[u8], rest: bool, wait: bool) -> Put {
        let why = match self.stream(n).stage {
            Stage::Open => None,
            Stage::Dialing(_) => return Put::Full(None),
            Stage::Over(..) => Some(p9::E_PIPE),
            _ => Some(p9::E_NOTCONN),
        };
        if let Some(e) = why {
            return Put::Fail(self.tcp_tell(n, rest).unwrap_or(e));
        }
        self.tcp_told(n);
        let Some(h) = self.slot_socket(n) else {
            return Put::Fail(p9::E_PIPE);
        };
        let s = self.set_mut(n).get_mut::<tcp::Socket>(h);
        let need = if wait { data.len().min(ROOM) } else { 1 };
        if !s.may_send() {
            Put::Fail(p9::E_PIPE)
        } else if room(s) < need {
            Put::Full(None)
        } else {
            s.send_slice(data).map_or(Put::Fail(p9::E_PIPE), Put::Taken)
        }
    }

    pub(super) fn tcp_take(&mut self, n: u32, out: &mut [u8], ask: p9::DataAsk) -> RecvOutcome {
        let p9::DataAsk {
            peek, rest: more, ..
        } = ask;
        match &mut self.stream(n).stage {
            Stage::Open => {}
            Stage::Dialing(_) => return RecvOutcome::WouldBlock,
            Stage::Over(rest, read) if *read < rest.len() => {
                let k = out.len().min(rest.len() - *read);
                out[..k].copy_from_slice(&rest[*read..*read + k]);
                if !peek {
                    *read += k;
                }
                return RecvOutcome::Data(k);
            }
            Stage::Over(..) => {
                return self
                    .tcp_tell(n, more)
                    .map_or(RecvOutcome::Eof, RecvOutcome::Fail)
            }
            _ => return RecvOutcome::Fail(self.tcp_tell(n, more).unwrap_or(p9::E_NOTCONN)),
        }
        let deaf = self.stream(n).deaf;
        let Some(h) = self.slot_socket(n) else {
            return RecvOutcome::Eof;
        };
        let s = self.set_mut(n).get_mut::<tcp::Socket>(h);
        let got = match peek.then(|| s.peek_slice(out)) {
            // A peek does not say whether more can come.
            Some(Ok(0)) | None if peek => s.recv_slice(&mut []),
            Some(seen) => seen,
            None => s.recv_slice(out),
        };
        match got {
            Ok(0) if deaf => RecvOutcome::Eof,
            Ok(0) => RecvOutcome::WouldBlock,
            Ok(k) => RecvOutcome::Data(k),
            Err(tcp::RecvError::Finished) => RecvOutcome::Eof,
            // Reset since the stack was last looked at: tcp_settle will say so.
            Err(tcp::RecvError::InvalidState) => RecvOutcome::WouldBlock,
        }
    }

    /// The bytes that wait to be read.
    pub(super) fn tcp_unread(&self, n: u32) -> usize {
        let slot = &self.slots[n as usize];
        match (&slot.tcp.stage, slot.socket) {
            (Stage::Open, Some(h)) => self.set_ref(n).get::<tcp::Socket>(h).recv_queue(),
            (Stage::Over(rest, read), _) => rest.len() - read,
            _ => 0,
        }
    }

    /// Every event that stands on the conversation.
    pub(super) fn tcp_events(&self, n: u32) -> u16 {
        let i = n as usize;
        let t = &self.slots[i].tcp;
        let events = match (&t.stage, self.slots[i].socket) {
            (Stage::Dialing(_), _) => 0,
            (Stage::Listening, _) => self.tcp_call(n).map_or(0, |_| POLLIN),
            (Stage::Open, Some(h)) => {
                let s = self.set_ref(n).get::<tcp::Socket>(h);
                let ended = t.deaf
                    || !matches!(
                        s.state(),
                        tcp::State::Established | tcp::State::FinWait1 | tcp::State::FinWait2
                    );
                let mute = !s.may_send();
                let readable = if ended || s.can_recv() { POLLIN } else { 0 };
                let writable = if mute || room(s) >= ROOM { POLLOUT } else { 0 };
                readable | writable | if ended && mute { POLLHUP } else { 0 }
            }
            (Stage::Idle, _) if t.tell.is_none() => POLLOUT | POLLHUP,
            _ => POLLIN | POLLOUT | POLLHUP,
        };
        events | if t.tell.is_some() { POLLERR } else { 0 }
    }

    pub(super) fn tcp_state(&self, n: u32) -> &'static str {
        let i = n as usize;
        let state = match (&self.slots[i].tcp.stage, self.slots[i].socket) {
            (Stage::Listening, _) => tcp::State::Listen,
            (_, Some(h)) => self.set_ref(n).get::<tcp::Socket>(h).state(),
            _ => tcp::State::Closed,
        };
        match state {
            tcp::State::Closed => "Closed",
            tcp::State::Listen => "Listen",
            tcp::State::SynSent => "Syn-Sent",
            tcp::State::SynReceived => "Syn-Received",
            tcp::State::Established => "Established",
            tcp::State::FinWait1 => "Fin-Wait-1",
            tcp::State::FinWait2 => "Fin-Wait-2",
            tcp::State::CloseWait => "Close-Wait",
            tcp::State::Closing => "Closing",
            tcp::State::LastAck => "Last-Ack",
            tcp::State::TimeWait => "Time-Wait",
        }
    }
}
