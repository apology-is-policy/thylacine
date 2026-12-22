//! usr/netd/src/server.rs takes this file as its `tests` module: the self-tests netd runs
//! at every start, and the contract of /net (docs/NET-DESIGN.md 3) asked over 9P.
use super::*;

#[path = "wire.rs"]
mod wire;
use wire::*;

const ASK: u64 = p9::P9_DATA_ASK;
const NOWAIT: u64 = p9::P9_DATA_NOWAIT;
const PEEK: u64 = p9::P9_DATA_PEEK;
const ADDR: u64 = p9::P9_DATA_ADDR;

#[test]
fn self_tests() {
    let base = Instant::now();
    let lo = loopback_e2e(base);
    assert!(lo.tcp && lo.udp && lo.icmp);
    assert_eq!(resident_lo_selftest(base), "PASS");
    assert_eq!(recv_blocking_e2e(base), "ok");
    assert_eq!(ready_e2e(base), "ok");
    assert!(echo_e2e(base));
    assert!(ipifc_e2e(base));
    assert!(connect_sweep_selftest(base));
    assert_eq!(dial_verdict_selftest(base), Vec::<&str>::new());
    assert!(proto_selftest());
    assert!(dns_defer_guard_selftest(base));
    assert!(dns_loopback_e2e(base));
}

#[test]
fn retirement_self_test() {
    assert_eq!(close_retirement_selftest(Instant::now()), "PASS");
}

fn header(ip: [u8; 4], port: u16) -> Vec<u8> {
    let mut h = vec![0u8; 52];
    h[10] = 0xff;
    h[11] = 0xff;
    h[12..16].copy_from_slice(&ip);
    h[48..50].copy_from_slice(&port.to_be_bytes());
    h
}

fn port_of(end: &str) -> u16 {
    end.split('!').nth(1).unwrap().parse().unwrap()
}

#[test]
fn a_datagram_crosses_the_cable() {
    let (mut a, mut b) = two();
    let (an, ad) = a.socket("udp").unwrap();
    let (bn, bd) = b.socket("udp").unwrap();
    b.verb("udp", bn, "announce 5000").unwrap();
    let mut m = header([10, 0, 0, 2], 5000);
    m.extend(b"over");
    assert_eq!(a.write(ad, ADDR, &m), Ok(56));
    let t = b.start_read(bd, ADDR, 100);
    let got = wait_with(&mut b, t, &mut [&mut a]).unwrap()[4..].to_vec();
    assert_eq!(&got[52..], b"over");
    assert_eq!(&got[12..16], &[10, 0, 0, 1]);
    assert_eq!(
        u16::from_be_bytes([got[48], got[49]]),
        port_of(&a.end("udp", an, "local"))
    );
}

#[test]
fn a_datagram_socket_says_what_it_asked_for() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    assert_eq!(m.read(d, ASK | NOWAIT, 10), Err(p9::E_AGAIN));
    assert_eq!(m.write(d, ASK, b"x"), Err(p9::E_DESTADDRREQ));
    m.verb("udp", n, "announce 127.0.0.1!0").unwrap();
    let port = port_of(&m.end("udp", n, "local"));
    assert_eq!(m.ready(d), POLLOUT);
    let mut w = header([127, 0, 0, 1], port);
    w.extend(b"itself");
    assert_eq!(m.write(d, ADDR, &w), Ok(58));
    assert_eq!(m.ready(d), POLLIN | POLLOUT);
    assert_eq!(m.read(d, PEEK, 3).unwrap(), b"its");
    assert_eq!(m.read(d, 0, 100).unwrap(), b"itself");
    assert_eq!(m.ready(d), POLLOUT);
}

#[test]
fn a_datagram_nobody_answers_for_is_given_up() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    m.verb("udp", n, "connect 10.0.0.9!5000").unwrap();
    assert_eq!(m.write(d, ASK, b"x"), Ok(1));
    let t = m.start_read(d, ASK, 10);
    assert_eq!(m.wait(t), Err(p9::E_HOSTUNREACH));
    assert_eq!(m.read(d, ASK | NOWAIT, 10), Err(p9::E_AGAIN));
}

#[test]
fn a_flushed_read_takes_nothing() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    m.verb("udp", n, "announce 127.0.0.1!0").unwrap();
    let port = port_of(&m.end("udp", n, "local"));
    let held = m.start_read(d, ASK, 10);
    m.turn();
    assert!(m.answer(held).is_none());
    m.flush(held);
    let mut w = header([127, 0, 0, 1], port);
    w.extend(b"kept");
    assert_eq!(m.write(d, ADDR, &w), Ok(56));
    assert_eq!(m.read(d, ASK, 10).unwrap(), b"kept");
    assert!(m.answer(held).is_none());
}
