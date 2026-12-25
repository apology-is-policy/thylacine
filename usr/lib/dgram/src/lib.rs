//! The datagram conversations behind `/net/udp/N` (docs/NET-DESIGN.md 3.5).
//!
//! A conversation has a local port, perhaps a peer, and a queue of the datagrams
//! nobody has read yet. What is sent to one of this machine's own addresses goes
//! straight into the receiving conversation's queue; for the rest [`Table::send`]
//! names the way out, and the caller brings back what the network delivered with
//! [`Table::arrive`].
//!
//! Two bound conversations never overlap (same port, and one address or either on
//! every address), so a datagram has at most one taker and no order of search
//! matters.

#![cfg_attr(not(test), no_std)]

extern crate alloc;

use alloc::boxed::Box;
use alloc::collections::VecDeque;
use alloc::vec::Vec;
use ninep::{
    E_ADDRINUSE, E_ADDRNOTAVAIL, E_AFNOSUPPORT, E_CONNREFUSED, E_DESTADDRREQ, E_INVAL, E_ISCONN,
    E_MSGSIZE, E_NETUNREACH, E_PIPE,
};

pub type Ip4 = [u8; 4];

/// No address: every local one for a receiver, the peer's for a sender.
pub const ANY: Ip4 = [0; 4];
pub const LOCALHOST: Ip4 = [127, 0, 0, 1];

/// The largest datagram, below what one 9P frame carries: a write the kernel had
/// to cut to the frame is still over it, and is refused instead of sent short.
pub const MAX_PAYLOAD: usize = 32_512;

/// What one conversation may hold unread, each datagram counted with
/// [`PACKET_COST`]: empty datagrams cost memory too.
pub const QUEUE_BYTES: usize = 212_992;
pub const PACKET_COST: usize = 256;

/// The ports netd picks from (RFC 6335's dynamic range).
const PICK_FIRST: u16 = 49_152;
const PICK_COUNT: u16 = 16_384;

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub struct Addr {
    pub ip: Ip4,
    pub port: u16,
}

impl Addr {
    pub const NONE: Addr = Addr { ip: ANY, port: 0 };

    pub const fn new(ip: Ip4, port: u16) -> Addr {
        Addr { ip, port }
    }
}

/// This machine as it stands at the moment of a call.
#[derive(Copy, Clone)]
pub struct Host {
    /// The leased or configured address.
    pub nic: Option<Ip4>,
    /// The largest datagram the network carries in one piece.
    pub nic_max: usize,
    /// Where the search for a free port starts: a port that can be guessed is
    /// half of a forged datagram.
    pub random: u16,
}

/// The ports a conversation may get that names none, from a random start.
pub fn ports(random: u16) -> impl Iterator<Item = u16> {
    (0..PICK_COUNT).map(move |k| PICK_FIRST + (random % PICK_COUNT + k) % PICK_COUNT)
}

pub fn is_loopback(ip: Ip4) -> bool {
    ip[0] == 127
}

impl Host {
    pub fn is_local(&self, ip: Ip4) -> bool {
        is_loopback(ip) || self.nic == Some(ip)
    }

    /// The source address of what goes to `to` from a conversation on `bound`.
    pub fn source(&self, bound: Ip4, to: Ip4) -> Result<Ip4, u32> {
        if self.is_local(to) {
            return Ok(if bound != ANY {
                bound
            } else if is_loopback(to) {
                LOCALHOST
            } else {
                to
            });
        }
        let nic = self.nic.ok_or(E_NETUNREACH)?;
        if is_loopback(bound) {
            return Err(E_INVAL);
        }
        // An address this machine has lost since the announce.
        if bound != ANY && bound != nic {
            return Err(E_ADDRNOTAVAIL);
        }
        Ok(nic)
    }
}

/// Plan 9's `Udphdr` (ip(3)), IPv4 as `::ffff:a.b.c.d`.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub struct Header {
    pub remote: Addr,
    pub local: Addr,
    pub iface: Ip4,
}

impl Header {
    pub const LEN: usize = 52;

    pub fn put(&self, out: &mut [u8]) {
        put_ip(&mut out[0..16], self.remote.ip);
        put_ip(&mut out[16..32], self.local.ip);
        put_ip(&mut out[32..48], self.iface);
        out[48..50].copy_from_slice(&self.remote.port.to_be_bytes());
        out[50..52].copy_from_slice(&self.local.port.to_be_bytes());
    }

    /// What a writer named: the destination, sixteen zero bytes for none, and the
    /// source address. The rest is ignored, as in Plan 9. `EINVAL` for less than a
    /// header, and for a destination on port 0.
    pub fn get(b: &[u8]) -> Result<Header, u32> {
        if b.len() < Header::LEN {
            return Err(E_INVAL);
        }
        let remote = Addr::new(get_ip(&b[0..16])?, u16::from_be_bytes([b[48], b[49]]));
        if remote.port == 0 && b[0..16] != [0; 16] {
            return Err(E_INVAL);
        }
        Ok(Header {
            remote,
            local: Addr::new(get_ip(&b[16..32])?, 0),
            iface: ANY,
        })
    }
}

const V4_MAPPED: [u8; 12] = [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff];

fn put_ip(out: &mut [u8], ip: Ip4) {
    out[..12].copy_from_slice(&V4_MAPPED);
    out[12..16].copy_from_slice(&ip);
}

fn get_ip(b: &[u8]) -> Result<Ip4, u32> {
    if b.iter().all(|&x| x == 0) {
        return Ok(ANY);
    }
    if b[..12] != V4_MAPPED {
        return Err(E_AFNOSUPPORT);
    }
    Ok([b[12], b[13], b[14], b[15]])
}

struct Packet {
    from: Addr,
    to: Ip4,
    via: Ip4,
    data: Box<[u8]>,
}

impl Packet {
    fn cost(&self) -> usize {
        self.data.len() + PACKET_COST
    }
}

struct Conv {
    /// 0 until the conversation has a port.
    port: u16,
    /// The address announced; `ANY` for every local one.
    bound: Ip4,
    /// The source address `connect` settled on; `ANY` with no peer.
    source: Ip4,
    peer: Option<Addr>,
    /// Told once, by the next read or write.
    failed: Option<u32>,
    hung_up: bool,
    queue: VecDeque<Packet>,
    queued: usize,
}

impl Conv {
    fn new() -> Conv {
        Conv {
            port: 0,
            bound: ANY,
            source: ANY,
            peer: None,
            failed: None,
            hung_up: false,
            queue: VecDeque::new(),
            queued: 0,
        }
    }

    fn overlaps(&self, at: Addr) -> bool {
        self.port == at.port && (self.bound == ANY || at.ip == ANY || self.bound == at.ip)
    }

    fn takes(&self, from: Addr, to: Addr) -> bool {
        self.port == to.port
            && (self.bound == ANY || self.bound == to.ip)
            && match self.peer {
                Some(p) => p == from && self.source == to.ip,
                None => true,
            }
    }
}

/// The way of a datagram [`Table::send`] accepted.
#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub enum Way {
    /// It was for this machine and is dealt with.
    Done,
    /// The caller hands it to the network.
    Out { from: Addr, to: Addr },
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub enum Recv {
    /// The bytes written to the reader's buffer, the header included.
    Data(usize),
    Empty,
    /// The conversation was hung up.
    End,
    Fail(u32),
}

#[derive(Copy, Clone, PartialEq, Eq, Debug)]
pub struct Level {
    pub readable: bool,
    pub writable: bool,
    pub failed: bool,
}

/// Every datagram conversation, under the number its directory has.
pub struct Table {
    convs: Vec<Option<Conv>>,
    dropped: u64,
}

impl Default for Table {
    fn default() -> Self {
        Self::new()
    }
}

impl Table {
    pub const fn new() -> Table {
        Table {
            convs: Vec::new(),
            dropped: 0,
        }
    }

    pub fn open(&mut self, n: u32) {
        let i = n as usize;
        if self.convs.len() <= i {
            self.convs.resize_with(i + 1, || None);
        }
        self.convs[i] = Some(Conv::new());
    }

    pub fn close(&mut self, n: u32) {
        if let Some(c) = self.convs.get_mut(n as usize) {
            *c = None;
        }
    }

    /// Datagrams dropped because their reader's queue was full.
    pub fn dropped(&self) -> u64 {
        self.dropped
    }

    fn conv(&self, n: u32) -> Option<&Conv> {
        self.convs.get(n as usize)?.as_ref()
    }

    fn conv_mut(&mut self, n: u32) -> Option<&mut Conv> {
        self.convs.get_mut(n as usize)?.as_mut()
    }

    /// The local end, once there is a port.
    pub fn local(&self, n: u32) -> Option<Addr> {
        let c = self.conv(n)?;
        if c.port == 0 {
            return None;
        }
        let ip = if c.source != ANY { c.source } else { c.bound };
        Some(Addr::new(ip, c.port))
    }

    /// Whether it was announced as `at`, or got that end by itself. A free port is any port.
    pub fn has(&self, n: u32, at: Addr) -> bool {
        self.conv(n)
            .is_some_and(|c| c.port != 0 && c.bound == at.ip && [0, c.port].contains(&at.port))
    }

    pub fn peer(&self, n: u32) -> Option<Addr> {
        self.conv(n)?.peer
    }

    /// The port the network has to deliver here, or `None` for a conversation
    /// that only this machine can reach.
    pub fn nic_port(&self, n: u32) -> Option<u16> {
        let c = self.conv(n)?;
        let inside = is_loopback(c.bound) || (c.peer.is_some() && is_loopback(c.source));
        (c.port != 0 && !inside).then_some(c.port)
    }

    fn free(&self, at: Addr) -> bool {
        !self.convs.iter().flatten().any(|c| c.overlaps(at))
    }

    fn pick(&self, ip: Ip4, random: u16) -> Result<u16, u32> {
        ports(random)
            .find(|&port| self.free(Addr::new(ip, port)))
            .ok_or(E_ADDRINUSE)
    }

    /// The `announce` verb: take a local port, a free one for port 0.
    pub fn announce(&mut self, n: u32, at: Addr, host: &Host) -> Result<(), u32> {
        let c = self.conv(n).ok_or(E_INVAL)?;
        if c.port != 0 || c.hung_up {
            return Err(E_INVAL);
        }
        if at.ip != ANY && !host.is_local(at.ip) {
            return Err(E_ADDRNOTAVAIL);
        }
        let port = if at.port == 0 {
            self.pick(at.ip, host.random)?
        } else if self.free(at) {
            at.port
        } else {
            return Err(E_ADDRINUSE);
        };
        let c = self.conv_mut(n).ok_or(E_INVAL)?;
        c.port = port;
        c.bound = at.ip;
        Ok(())
    }

    /// A conversation that sends or connects without a port gets one.
    fn settle(&mut self, n: u32, host: &Host) -> Result<(), u32> {
        if self.conv(n).ok_or(E_INVAL)?.port != 0 {
            return Ok(());
        }
        self.announce(n, Addr::NONE, host)
    }

    /// The `connect` verb: fix the peer. What others sent and nobody has read is
    /// dropped, so a reader never sees a stranger after it.
    pub fn connect(&mut self, n: u32, to: Addr, host: &Host) -> Result<(), u32> {
        let c = self.conv(n).ok_or(E_INVAL)?;
        if to.port == 0 {
            return Err(E_INVAL);
        }
        let to = named(to);
        let source = host.source(c.bound, to.ip)?;
        self.settle(n, host)?;
        let c = self.conv_mut(n).ok_or(E_INVAL)?;
        c.peer = Some(to);
        c.source = source;
        c.failed = None;
        c.queue.retain(|p| p.from == to && p.to == source);
        c.queued = c.queue.iter().map(Packet::cost).sum();
        Ok(())
    }

    /// The `disconnect` verb: no peer again, the port stays.
    pub fn disconnect(&mut self, n: u32) {
        if let Some(c) = self.conv_mut(n) {
            c.peer = None;
            c.source = ANY;
            c.failed = None;
        }
    }

    /// What became of a datagram the network took: told once, to a connected
    /// conversation, by its next read or write.
    pub fn fail(&mut self, n: u32, e: u32) {
        if let Some(c) = self.conv_mut(n) {
            if c.peer.is_some() {
                c.failed = Some(e);
            }
        }
    }

    /// The `hangup` verb: give up the port and what waits.
    pub fn hangup(&mut self, n: u32) {
        if let Some(c) = self.conv_mut(n) {
            *c = Conv::new();
            c.hung_up = true;
        }
    }

    /// One write, one datagram. `header` names a destination, the peer without
    /// one, and perhaps the source address.
    pub fn send(
        &mut self,
        n: u32,
        header: Option<&Header>,
        data: &[u8],
        host: &Host,
    ) -> Result<Way, u32> {
        let c = self.conv_mut(n).ok_or(E_INVAL)?;
        if c.hung_up {
            return Err(E_PIPE);
        }
        if let Some(e) = c.failed.take() {
            return Err(e);
        }
        let asked = header.map_or(Addr::NONE, |h| h.remote);
        let to = match c.peer {
            Some(p) if asked == Addr::NONE || named(asked) == p => p,
            Some(_) => return Err(E_ISCONN),
            None if asked == Addr::NONE => return Err(E_DESTADDRREQ),
            None if asked.port == 0 => return Err(E_INVAL),
            None => named(asked),
        };
        let mut bound = if c.source != ANY { c.source } else { c.bound };
        let from_ip = header.map_or(ANY, |h| h.local.ip);
        if from_ip != ANY {
            if !host.is_local(from_ip) || (bound != ANY && bound != from_ip) {
                return Err(E_ADDRNOTAVAIL);
            }
            bound = from_ip;
        }
        let source = host.source(bound, to.ip)?;
        let local = host.is_local(to.ip);
        if data.len() > MAX_PAYLOAD || (!local && data.len() > host.nic_max) {
            return Err(E_MSGSIZE);
        }
        self.settle(n, host)?;
        let port = self.conv(n).ok_or(E_INVAL)?.port;
        let from = Addr::new(source, port);
        if !local {
            return Ok(Way::Out { from, to });
        }
        if !self.deliver(from, to, to.ip, data) {
            self.fail(n, E_CONNREFUSED);
        }
        Ok(Way::Done)
    }

    /// A datagram from the network. One that claims to come from this machine is
    /// forged, and so is one for a loopback address, and one from an address no host
    /// has: an answer to `0.0.0.0` would stay in this machine.
    pub fn arrive(&mut self, from: Addr, to: Addr, data: &[u8], host: &Host) {
        let nobody = from.ip[0] == 0 || from.ip[0] >= 224;
        if nobody || host.is_local(from.ip) || is_loopback(to.ip) {
            return;
        }
        self.deliver(from, to, host.nic.unwrap_or(ANY), data);
    }

    /// Whether anybody takes it; a full queue drops it, as the network would.
    fn deliver(&mut self, from: Addr, to: Addr, via: Ip4, data: &[u8]) -> bool {
        let Some(c) = self.convs.iter_mut().flatten().find(|c| c.takes(from, to)) else {
            return false;
        };
        if c.queued + data.len() + PACKET_COST > QUEUE_BYTES {
            self.dropped += 1;
            return true;
        }
        let packet = Packet {
            from,
            to: to.ip,
            via,
            data: data.into(),
        };
        c.queued += packet.cost();
        c.queue.push_back(packet);
        true
    }

    /// The error a send met and that no request was told yet: this one is.
    pub fn take_error(&mut self, n: u32) -> Option<u32> {
        self.conv_mut(n)?.failed.take()
    }

    /// One read, one datagram, cut to `out`. With `header` the addresses stand
    /// before it; `peek` leaves it where it is.
    pub fn recv(&mut self, n: u32, out: &mut [u8], header: bool, peek: bool) -> Recv {
        let got = self.recv_rest(n, out, header, peek);
        if let Recv::Fail(_) = got {
            self.take_error(n);
        }
        got
    }

    /// The same for a request that has something to tell already: an error that stands goes
    /// on standing, for the next one.
    pub fn recv_rest(&mut self, n: u32, out: &mut [u8], header: bool, peek: bool) -> Recv {
        let Some(c) = self.conv_mut(n) else {
            return Recv::End;
        };
        if let Some(e) = c.failed {
            return Recv::Fail(e);
        }
        if c.hung_up {
            return Recv::End;
        }
        let Some(p) = c.queue.front() else {
            return Recv::Empty;
        };
        let mut at = 0;
        if header {
            if out.len() < Header::LEN {
                return Recv::Fail(E_INVAL);
            }
            Header {
                remote: p.from,
                local: Addr::new(p.to, c.port),
                iface: p.via,
            }
            .put(out);
            at = Header::LEN;
        }
        let k = p.data.len().min(out.len() - at);
        out[at..at + k].copy_from_slice(&p.data[..k]);
        if !peek {
            c.queued -= p.cost();
            c.queue.pop_front();
        }
        Recv::Data(at + k)
    }

    /// What a poll may be told, with nothing taken.
    pub fn level(&self, n: u32) -> Level {
        match self.conv(n) {
            Some(c) => Level {
                readable: c.hung_up || c.failed.is_some() || !c.queue.is_empty(),
                writable: !c.hung_up,
                failed: c.failed.is_some(),
            },
            None => Level {
                readable: true,
                writable: false,
                failed: false,
            },
        }
    }
}

/// `0.0.0.0` as a destination is this machine, as in every BSD.
fn named(to: Addr) -> Addr {
    if to.ip == ANY {
        Addr::new(LOCALHOST, to.port)
    } else {
        to
    }
}

#[cfg(test)]
mod tests;
