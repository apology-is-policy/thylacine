//! Shared `/net` plumbing for the native network tools (`nc`, `con`,
//! `tcpproxy`): dial-string resolution through `/net/cs` and the non-blocking
//! byte pumps. Backend-gated -- needs the libthyla-rs syscall surface, like
//! `meta`/`usage`.
//!
//! A pump serves both directions from one thread, so it must never wait for one of
//! them alone: a peer that writes before it reads would then wait for this end, and this
//! end for the peer. It writes with `try_write` once POLLOUT says there is room, and
//! keeps one chunk in flight per direction.

use libthyla_rs::eprintln;
use libthyla_rs::err::{Error, Result};
use libthyla_rs::fs::OpenOptions;
use libthyla_rs::io::{self, Read, Write};
use libthyla_rs::net::{Ipv4Addr, SocketAddrV4, TcpStream, UdpSocket};
use libthyla_rs::poll::{PollEvents, PollSet, PollTimeout};
use libthyla_rs::time::{Duration, Instant};

use crate::usage::close_stdout;

// Staging size. Larger than netd's 4 KiB TCP window (so a read rarely fragments
// a chunk) but small enough to keep stack frames modest.
const BUF: usize = 8 * 1024;
// The most a datagram carries over Ethernet: 1500 bytes less the IP and UDP headers. netd
// refuses a longer one.
const DATAGRAM: usize = 1472;
// fd 0 is stdin (the literal avoids importing the AsFd trait for a constant).
const STDIN_FD: i32 = 0;

/// Resolve a Plan 9 dial string (`proto!host!service`) through netd's connection
/// server `/net/cs` -- the one query that resolves BOTH the host (numeric ->
/// ndb-static -> DNS) and a named service (`http` -> 80). The reply line is
/// `<clone-file> <ip>!<port>`; the second field carries the resolved `ip!port`.
/// `NotFound` on an empty/unresolvable reply, `InvalidArgument` on a malformed
/// one.
pub fn cs_resolve(dialstr: &str) -> Result<SocketAddrV4> {
    let mut cs = OpenOptions::new().read(true).write(true).open("/net/cs")?;
    cs.write_all(dialstr.as_bytes())?;
    let mut buf = [0u8; 128];
    let k = cs.read(&mut buf)?;
    if k == 0 {
        return Err(Error::NotFound);
    }
    let line = core::str::from_utf8(&buf[..k]).map_err(|_| Error::InvalidArgument)?;
    let dial = line.split_whitespace().nth(1).ok_or(Error::NotFound)?;
    let (ip_s, port_s) = dial.rsplit_once('!').ok_or(Error::InvalidArgument)?;
    let ip = Ipv4Addr::parse(ip_s)?;
    let port: u16 = port_s.trim().parse().map_err(|_| Error::InvalidArgument)?;
    Ok(SocketAddrV4::new(ip, port))
}

/// The exit status of a pump whose stdout took no more, None while it does. A
/// reader that went away is no error, as for any filter. But a pump has two
/// outputs: while the peer is `owed` input, ending cuts that one short.
fn lost(wrote: Result<()>, owed: bool, prog: &str) -> Option<i64> {
    match wrote {
        Ok(()) => None,
        Err(Error::BrokenPipe) if owed => {
            eprintln!("{}: the reader left before all input was sent", prog);
            Some(1)
        }
        Err(Error::BrokenPipe) => Some(0),
        Err(e) => {
            eprintln!("{}: write error: {}", prog, e);
            Some(1)
        }
    }
}

/// Pump bytes between stdin/stdout and a TCP connection (the `nc`/`con` core).
/// Polls fd 0 and the connection's readiness sibling: stdin -> socket and socket
/// -> stdout, half-duplex-buffered, waiting on POLLOUT under window backpressure.
/// On stdin EOF the send side half-closes (a FIN) so a request/response peer sees
/// the request terminate; the socket then drains until the peer FINs. A connection
/// that takes no more bytes ends the sending alone: what the peer sent before it
/// hung up is still printed. `prog` prefixes diagnostics. Returns 0 when the peer
/// FINs (the normal close) or the reader of stdout has left and no input is owed, 1
/// on any other end.
pub fn stdio_pump(stream: &mut TcpStream, prog: &str) -> i64 {
    let ready = match stream.ready_fd() {
        Ok(r) => r,
        Err(_) => {
            eprintln!("{}: cannot open the readiness fd", prog);
            return 1;
        }
    };
    let ready_fd = ready.as_raw_fd();

    let mut rbuf = [0u8; BUF]; // socket -> stdout staging
    let mut obuf = [0u8; BUF]; // stdin  -> socket staging
    let mut o_len = 0usize;
    let mut o_off = 0usize;
    let mut stdin_open = true;
    let mut want_fin = false;
    let mut failed = false;
    // What somebody types has no end to wait for.
    let typed = libthyla_rs::stdin_is_terminal();

    loop {
        let pending = o_off < o_len;
        if want_fin && !pending {
            let _ = stream.shutdown();
            want_fin = false;
        }

        let mut ps = PollSet::new();
        if stdin_open && !pending {
            ps.add_raw(STDIN_FD, PollEvents::READ);
        }
        let sock_ev = if pending {
            PollEvents::READ | PollEvents::WRITE
        } else {
            PollEvents::READ
        };
        ps.add_raw(ready_fd, sock_ev);

        let results = match ps.poll(PollTimeout::Block) {
            Ok(r) => r,
            Err(_) => {
                eprintln!("{}: poll failed", prog);
                return 1;
            }
        };
        let mut sock_r = false;
        let mut sock_w = false;
        let mut in_r = false;
        for e in results {
            if e.fd == ready_fd {
                if e.is_readable() || e.is_hup() || e.is_err() {
                    sock_r = true;
                }
                if e.is_writable() {
                    sock_w = true;
                }
            } else if e.fd == STDIN_FD && (e.is_readable() || e.is_hup()) {
                in_r = true;
            }
        }

        // Refill from stdin only once the prior chunk is fully sent. Before the inbound
        // side, which has to know whether the input has ended.
        if stdin_open && !pending && in_r {
            match io::stdin().read(&mut obuf) {
                Ok(0) => {
                    stdin_open = false;
                    want_fin = true;
                }
                Ok(n) => {
                    o_len = n;
                    o_off = 0;
                }
                Err(_) => {
                    stdin_open = false;
                    want_fin = true;
                }
            }
        }

        // Inbound: socket -> stdout. A 0-read is the peer's FIN: done.
        if sock_r {
            match stream.read(&mut rbuf) {
                Ok(0) => return close_stdout(prog, failed as i64),
                Err(_) => {
                    // Said already by a write that it refused.
                    if !failed {
                        eprintln!("{}: the connection broke off", prog);
                    }
                    return close_stdout(prog, 1);
                }
                Ok(n) => {
                    let owed = o_off < o_len || (stdin_open && !typed);
                    if let Some(rc) = lost(io::stdout().write_all(&rbuf[..n]), owed, prog) {
                        return rc.max(failed as i64);
                    }
                }
            }
        }

        // Outbound: obuf -> socket.
        if pending && sock_w {
            match stream.try_write(&obuf[o_off..o_len]) {
                Err(Error::WouldBlock) => {}
                Ok(n) => {
                    o_off += n;
                    if o_off >= o_len {
                        o_len = 0;
                        o_off = 0;
                    }
                }
                Err(_) => {
                    eprintln!("{}: connection write failed", prog);
                    failed = true;
                    stdin_open = false;
                    o_len = 0;
                    o_off = 0;
                }
            }
        }
    }
}

/// One direction of a socket-to-socket splice: a fixed staging buffer with a
/// fully-sent / pending cursor plus the half-close bookkeeping.
struct Leg {
    buf: [u8; BUF],
    len: usize,
    off: usize,
    src_eof: bool, // the source's read side closed
    finned: bool,  // the destination's send side already half-closed
    failed: bool,  // the destination takes no more bytes
}

impl Leg {
    fn new() -> Leg {
        Leg {
            buf: [0u8; BUF],
            len: 0,
            off: 0,
            src_eof: false,
            finned: false,
            failed: false,
        }
    }
    fn pending(&self) -> bool {
        self.off < self.len
    }
    fn done(&self) -> bool {
        self.failed || (self.src_eof && !self.pending())
    }
    /// The destination refused a write. This direction is over, with nothing left
    /// to send and no FIN owed; the other one still has its own bytes to carry. The
    /// source is read on and what it sends is dropped: one that nobody reads can
    /// stop in the middle of a send, and never take what the other leg has for it.
    fn fail(&mut self) {
        self.failed = true;
        self.finned = true;
        self.len = 0;
        self.off = 0;
    }
}

/// How long a side may take nothing once the other is gone: netd gives a
/// connection that was closed as long to hand on what it still has.
const STALL: Duration = Duration::from_secs(30);

/// Splice two TCP connections bidirectionally until both directions close (the
/// `tcpproxy` core). Each direction is an independent half-duplex `Leg` (read its
/// source, write its destination, waiting on POLLOUT under backpressure); when a
/// source FINs, its destination's send side is half-closed so the FIN
/// propagates. A destination that takes no more bytes ends its own leg alone, so
/// a server's answer still reaches a client whose request it cut short. That
/// connection is gone, so what is left of the other leg is what came before, and
/// a side that takes none of it for `STALL` ends the splice. Returns 0
/// on a clean close of both directions, 1 on a poll/write error.
pub fn splice(a: &mut TcpStream, b: &mut TcpStream, prog: &str) -> i64 {
    let a_ready = match a.ready_fd() {
        Ok(r) => r,
        Err(_) => {
            eprintln!("{}: cannot open the readiness fd", prog);
            return 1;
        }
    };
    let b_ready = match b.ready_fd() {
        Ok(r) => r,
        Err(_) => {
            eprintln!("{}: cannot open the readiness fd", prog);
            return 1;
        }
    };
    let af = a_ready.as_raw_fd();
    let bf = b_ready.as_raw_fd();

    let mut a2b = Leg::new(); // read a, write b
    let mut b2a = Leg::new(); // read b, write a
    let mut moved = Instant::now(); // once a leg has failed: that, or the other's last write

    loop {
        if a2b.done() && b2a.done() {
            return (a2b.failed || b2a.failed) as i64;
        }
        let mut wait = PollTimeout::Block;
        if a2b.failed || b2a.failed {
            let left = STALL.saturating_sub(moved.elapsed());
            if left.is_zero() {
                eprintln!("{}: one side is gone and the other takes nothing", prog);
                return 1;
            }
            wait = PollTimeout::Millis(left.as_millis() as u32 + 1);
        }
        // Propagate each FIN once its carrying leg has drained.
        if a2b.src_eof && !a2b.pending() && !a2b.finned {
            let _ = b.shutdown();
            a2b.finned = true;
        }
        if b2a.src_eof && !b2a.pending() && !b2a.finned {
            let _ = a.shutdown();
            b2a.finned = true;
        }

        // a's readiness: POLLIN to read for a2b (when free), POLLOUT to write for
        // b2a (when it has data for a). b's is the mirror.
        let mut a_ev = PollEvents::NONE;
        if !a2b.src_eof && !a2b.pending() {
            a_ev |= PollEvents::READ;
        }
        if b2a.pending() {
            a_ev |= PollEvents::WRITE;
        }
        let mut b_ev = PollEvents::NONE;
        if !b2a.src_eof && !b2a.pending() {
            b_ev |= PollEvents::READ;
        }
        if a2b.pending() {
            b_ev |= PollEvents::WRITE;
        }

        let mut ps = PollSet::new();
        if !a_ev.is_empty() {
            ps.add_raw(af, a_ev);
        }
        if !b_ev.is_empty() {
            ps.add_raw(bf, b_ev);
        }
        if ps.is_empty() {
            // Nothing left to wait on but not "done": both FINned + drained.
            return (a2b.failed || b2a.failed) as i64;
        }

        let results = match ps.poll(wait) {
            Ok(r) => r,
            Err(_) => {
                eprintln!("{}: poll failed", prog);
                return 1;
            }
        };
        let (mut a_r, mut a_w, mut b_r, mut b_w) = (false, false, false, false);
        for e in results {
            if e.fd == af {
                if e.is_readable() || e.is_hup() || e.is_err() {
                    a_r = true;
                }
                if e.is_writable() {
                    a_w = true;
                }
            } else if e.fd == bf {
                if e.is_readable() || e.is_hup() || e.is_err() {
                    b_r = true;
                }
                if e.is_writable() {
                    b_w = true;
                }
            }
        }

        let wrote =
            pump_leg(&mut a2b, a, b, a_r, b_w, prog) | pump_leg(&mut b2a, b, a, b_r, a_w, prog);
        if wrote && (a2b.failed || b2a.failed) {
            moved = Instant::now();
        }
    }
}

/// Service one splice leg: flush pending bytes to `dst` if `dst_w`, then refill
/// from `src` if `src_r`. A `src` read of 0 sets `src_eof`; a refused write ends
/// the leg. Whether the destination answered a write, by taking bytes or by
/// refusing them.
fn pump_leg(
    leg: &mut Leg,
    src: &mut TcpStream,
    dst: &mut TcpStream,
    src_r: bool,
    dst_w: bool,
    prog: &str,
) -> bool {
    let mut wrote = false;
    if leg.pending() && dst_w {
        match dst.try_write(&leg.buf[leg.off..leg.len]) {
            Err(Error::WouldBlock) => {}
            Ok(n) => {
                wrote = true;
                leg.off += n;
                if leg.off >= leg.len {
                    leg.len = 0;
                    leg.off = 0;
                }
            }
            Err(_) => {
                eprintln!("{}: connection write failed", prog);
                wrote = true;
                leg.fail();
            }
        }
    }
    if !leg.src_eof && !leg.pending() && src_r {
        match src.read(&mut leg.buf) {
            Ok(0) => leg.src_eof = true,
            Ok(_) if leg.failed => {}
            Ok(n) => {
                leg.len = n;
                leg.off = 0;
            }
            Err(_) => leg.src_eof = true,
        }
    }
    wrote
}

// After stdin EOF, drain replies for this long before exiting -- UDP has no FIN,
// so a request/response peer's reply still arrives, while a pure source/sink run
// finds nothing and exits promptly.
const UDP_DRAIN_MS: u32 = 2000;

/// Pump datagrams between stdin/stdout and a connected UDP socket (the `nc -u`
/// core). Each stdin read, of `DATAGRAM` bytes at most, becomes one datagram to the
/// connected peer; each received datagram is written to stdout. UDP has no connection
/// close, so on stdin EOF this drains replies for `UDP_DRAIN_MS` (extended by each
/// arrival) then exits. A datagram netd has no room for waits here for POLLOUT, and what
/// comes in is printed meanwhile; one that netd refuses ends the pump. Returns 0 on a clean
/// finish or when the reader of stdout has left and no input is owed, 1 on any other end.
pub fn udp_pump(sock: &mut UdpSocket, prog: &str) -> i64 {
    let ready = match sock.ready_fd() {
        Ok(r) => r,
        Err(_) => {
            eprintln!("{}: cannot open the readiness fd", prog);
            return 1;
        }
    };
    let rfd = ready.as_raw_fd();

    let mut rbuf = [0u8; BUF];
    let mut obuf = [0u8; DATAGRAM];
    let mut held = 0; // the length of the datagram in `obuf` that has not left
    let mut stdin_open = true;
    let typed = libthyla_rs::stdin_is_terminal();

    loop {
        let mut ps = PollSet::new();
        if held > 0 {
            ps.add_raw(rfd, PollEvents::READ | PollEvents::WRITE);
        } else {
            if stdin_open {
                ps.add_raw(STDIN_FD, PollEvents::READ);
            }
            ps.add_raw(rfd, PollEvents::READ);
        }
        let timeout = if stdin_open || held > 0 {
            PollTimeout::Block
        } else {
            PollTimeout::Millis(UDP_DRAIN_MS)
        };

        let results = match ps.poll(timeout) {
            Ok(r) => r,
            Err(_) => {
                eprintln!("{}: poll failed", prog);
                return 1;
            }
        };
        let mut sock_r = false;
        let mut in_r = false;
        let mut any = false;
        for e in results {
            any = true;
            if e.fd == rfd {
                if e.is_readable() || e.is_hup() || e.is_err() {
                    sock_r = true;
                }
            } else if e.fd == STDIN_FD && (e.is_readable() || e.is_hup()) {
                in_r = true;
            }
        }

        // The next chunk of stdin, before the inbound side asks whether any is owed.
        if held == 0 && in_r {
            match io::stdin().read(&mut obuf) {
                Ok(0) | Err(_) => stdin_open = false, // EOF: enter the drain window
                Ok(n) => held = n,
            }
        }

        // Inbound: one datagram -> stdout.
        if sock_r {
            match sock.recv(&mut rbuf) {
                Ok(0) => {}
                Ok(n) => {
                    let owed = held > 0 || (stdin_open && !typed);
                    if let Some(rc) = lost(io::stdout().write_all(&rbuf[..n]), owed, prog) {
                        return rc;
                    }
                }
                Err(_) => {}
            }
        }

        // Outbound: one stdin chunk -> one datagram.
        if held > 0 {
            match sock.try_send(&obuf[..held]) {
                Ok(_) => held = 0,
                Err(Error::WouldBlock) => {}
                Err(_) => {
                    eprintln!("{}: the network refused a datagram", prog);
                    return 1;
                }
            }
        } else if !stdin_open && !any {
            // The drain window elapsed with no datagram: the transfer is done.
            return close_stdout(prog, 0);
        }
    }
}
