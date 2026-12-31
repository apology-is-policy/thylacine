// tcpproxy -- a sequential TCP port forwarder: bind a local port, accept a
// connection, dial an upstream, and splice the two together until both close.
// Useful (expose a loopback-only service; bridge two ports) AND a deliberate
// throughput TORTURE: every byte crosses netd's stack twice (client -> proxy ->
// upstream and back), so a `tcpproxy` in front of an echo/sink doubles the
// per-byte work and stresses the optimization the throughput arc is chasing.
//
//   tcpproxy LPORT HOST PORT        -- announce *!LPORT, forward each call to HOST:PORT
//   tcpproxy ADDR:LPORT HOST PORT   -- announce ADDR!LPORT alone (127.0.0.1: this machine)
//
// Connections are served one at a time (the netd listener backlog is 1); the
// proxy loops forever (Ctrl-C to stop). The bidirectional splice lives in
// `coreutils::netpump` (shared with the splice half of the design). Status uses
// the Bonfire palette. netd owns the NIC (I-5); tcpproxy touches no hardware and
// reaches only the `/net` its territory grants (I-1/I-23/I-28).

#![no_std]
#![no_main]

extern crate alloc;
use core::fmt::Write;
use alloc::format;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use coreutils::color::{self, ColorMode};
use coreutils::{boxd, netpump, palette};
use libthyla_rs::env::{self, Args};
use libthyla_rs::net::{self, Ipv4Addr, SocketAddrV4, TcpListener, TcpStream};
use libthyla_rs::time::Duration;
use libthyla_rs::eprintln;
use libthyla_rs::io::OutSink;

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run(env::args())
}

const USAGE: &str = "\
usage: tcpproxy [--color[=WHEN]] [ADDR:]LPORT HOST PORT
  Forward each inbound connection on LPORT to HOST:PORT (one at a time).
  ADDR            listen on this local address only
  --color[=WHEN]  colorize status: always | never | auto (default)
  --help          show this help

Examples:
  tcpproxy 8080 127.0.0.1 80      # expose loopback :80 on :8080
  tcpproxy 9000 example.com 80    # bridge :9000 to a remote service
  tcpproxy 127.0.0.1:9000 example.com 80   # the same, for this machine only
";

// Bounded upstream dial so an unreachable upstream drops the call, not the proxy.
const DIAL_TIMEOUT: Duration = Duration::from_secs(10);

fn run(args: Args) -> i64 {
    if let Some(rc) = coreutils::usage::help_if_requested(args, USAGE) {
        return rc;
    }

    let mut mode = ColorMode::Auto; // color iff console (the H-1 SYS_FD_DEVCLASS unification)
    let mut pos: [&str; 3] = [""; 3];
    let mut npos = 0usize;
    let mut i = 1;
    while let Some(a) = args.get_str(i) {
        i += 1;
        if a == "--color" {
            mode = ColorMode::Always;
            continue;
        }
        if let Some(w) = a.strip_prefix("--color=") {
            match ColorMode::parse_when(w) {
                Some(m) => mode = m,
                None => return coreutils::usage::die("tcpproxy", &format!("invalid --color value -- '{}'", w)),
            }
            continue;
        }
        if a == "--" {
            continue;
        }
        if npos >= 3 {
            return coreutils::usage::die("tcpproxy", "too many operands");
        }
        pos[npos] = a;
        npos += 1;
    }
    if npos != 3 {
        return coreutils::usage::die("tcpproxy", "need [ADDR:]LPORT HOST PORT");
    }
    let listen = match parse_listen(pos[0]) {
        Some(l) => l,
        None => return coreutils::usage::die("tcpproxy", "invalid [ADDR:]LPORT"),
    };
    let uport = match parse_port(pos[2]) {
        Some(p) => p,
        None => return coreutils::usage::die("tcpproxy", "invalid upstream PORT"),
    };

    let on = mode.resolve(stdout_is_console);
    let dim = color::col(palette::DIM, on);
    let rst = color::reset(on);
    let gold = color::col(palette::GOLD, on);
    let grn = color::col(palette::GREEN, on);
    let emb = color::col(palette::EMBER, on);

    // Resolve the upstream once, up front (fail fast if it cannot be resolved).
    let upaddr = match net::resolve(pos[1], uport) {
        Ok(a) => a,
        Err(_) => {
            eprintln!("{}tcpproxy:{} cannot resolve upstream '{}'", emb, rst, boxd::shown(pos[1], true));
            return 1;
        }
    };

    let shown = if listen.ip().is_unspecified() {
        format!("*:{}", listen.port())
    } else {
        format!("{}", listen)
    };
    let listener = match TcpListener::bind(listen) {
        Ok(l) => l,
        Err(_) => {
            eprintln!("{}tcpproxy:{} cannot announce {} (is netd running?)", emb, rst, shown);
            return 1;
        }
    };
    // The log is beside the work: each line has a sink of its own, so one that
    // is refused is lost and the next is tried.
    let _ = writeln!(OutSink::new(), "{}tcpproxy:{} listening on {}{}{} {}->{} {}{}{}", dim, rst, gold, shown, rst, dim, rst, gold, upaddr, rst);

    loop {
        let (mut client, peer) = match listener.accept() {
            Ok(x) => x,
            Err(_) => {
                eprintln!("{}tcpproxy:{} accept failed", emb, rst);
                return 1;
            }
        };
        let _ = writeln!(OutSink::new(), "{}tcpproxy:{} {}+{} {}{}{}", dim, rst, grn, rst, gold, peer, rst);

        let mut up = match TcpStream::connect_timeout(upaddr, DIAL_TIMEOUT) {
            Ok(s) => s,
            Err(_) => {
                eprintln!("{}tcpproxy:{} upstream {} unreachable -- dropping {}", emb, rst, upaddr, peer);
                continue; // client drops here; serve the next call
            }
        };

        let _ = netpump::splice(&mut client, &mut up, "tcpproxy");
        let _ = writeln!(OutSink::new(), "{}tcpproxy:{} {}-{} {}{}{}", dim, rst, dim, rst, gold, peer, rst);
    }
}

/// A TCP port is 1..=65535 (netd's `announce`/`connect` need a concrete,
/// non-zero port).
fn parse_port(s: &str) -> Option<u16> {
    match s.parse::<u16>() {
        Ok(p) if p > 0 => Some(p),
        _ => None,
    }
}

/// `LPORT` alone announces netd's `*`, `ADDR:LPORT` that local address.
fn parse_listen(s: &str) -> Option<SocketAddrV4> {
    let (ip, port) = match s.rsplit_once(':') {
        Some((a, p)) => (Ipv4Addr::parse(a).ok()?, p),
        None => (Ipv4Addr::UNSPECIFIED, s),
    };
    Some(SocketAddrV4::new(ip, parse_port(port)?))
}

/// `--color=auto`: stdout is the interactive console iff its Dev class is
/// `'c'` (`SYS_FD_DEVCLASS`; H-1 closed the long-parked `true` stub).
fn stdout_is_console() -> bool {
    libthyla_rs::stdout_is_terminal()
}
