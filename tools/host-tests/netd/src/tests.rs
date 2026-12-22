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

// ---- streams (NET-DESIGN 3.6)

fn listen(m: &mut Box9, at: &str) -> (u32, u32) {
    let (n, d) = m.socket("tcp").unwrap();
    m.verb("tcp", n, &format!("announce {at}")).unwrap();
    (n, d)
}

/// connect(2) as the C library does it, on a conversation that is there.
fn dial_on(m: &mut Box9, n: u32, to: &str, others: &mut [&mut Box9]) -> R<()> {
    m.verb("tcp", n, &format!("connect {to}"))?;
    let (fid, t) = m.start_open(&format!("tcp/{n}/data"), 2)?;
    let r = wait_with(m, t, others);
    m.close(fid);
    r.map(|_| ())
}

fn dial(m: &mut Box9, to: &str, others: &mut [&mut Box9]) -> R<(u32, u32)> {
    let (n, d) = m.socket("tcp").unwrap();
    dial_on(m, n, to, others).map(|()| (n, d))
}

/// accept(2): the new conversation and its `data`.
fn accept(m: &mut Box9, n: u32, others: &mut [&mut Box9]) -> R<(u32, u32)> {
    let (fid, t) = m.start_open(&format!("tcp/{n}/listen"), 2)?;
    if let Err(e) = wait_with(m, t, others) {
        m.close(fid);
        return Err(e);
    }
    let new = String::from_utf8(m.read(fid, 0, 16).unwrap()).unwrap();
    let new = new.trim().parse().unwrap();
    let d = m.open(&format!("tcp/{new}/data")).unwrap();
    m.close(fid);
    Ok((new, d))
}

fn read_from(m: &mut Box9, d: u32, n: u32, others: &mut [&mut Box9]) -> R<Vec<u8>> {
    let t = m.start_read(d, ASK, n);
    wait_with(m, t, others).map(|b| b[4..].to_vec())
}

fn later(m: &mut Box9, secs: u64) {
    m.net.base = m.net.base.earlier(secs);
}

#[test]
fn a_call_crosses_the_cable_and_ends() {
    let (mut a, mut b) = two();
    let (ln, ld) = listen(&mut b, "*!80");
    assert_eq!(b.end("tcp", ln, "status"), "Listen");
    assert_eq!(b.ready(ld), 0);
    let (an, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    until(&mut [&mut a, &mut b], |m| m[1].ready(ld) == POLLIN);
    let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(b.ready(ld), 0);
    assert_eq!(a.end("tcp", an, "local"), b.end("tcp", bn, "remote"));
    assert_eq!(a.end("tcp", an, "remote"), "10.0.0.2!80");
    assert_eq!(b.end("tcp", bn, "local"), "10.0.0.2!80");
    assert_eq!(a.ready(ad), POLLOUT);
    assert_eq!(a.read(ad, ASK | NOWAIT, 9), Err(p9::E_AGAIN));
    assert_eq!(a.write(ad, 0, b"question"), Ok(8));
    assert_eq!(read_from(&mut b, bd, 5, &mut [&mut a]).unwrap(), b"quest");
    assert_eq!(b.read(bd, PEEK, 9).unwrap(), b"ion");
    assert_eq!(b.ready(bd), POLLIN | POLLOUT);
    assert_eq!(b.read(bd, 0, 9).unwrap(), b"ion");
    // The answer is written after the question's end, and read after everything ended.
    a.verb("tcp", an, "hangup").unwrap();
    assert_eq!(a.write(ad, 0, b"x"), Err(p9::E_PIPE));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
    assert_eq!(b.write(bd, 0, b"answer"), Ok(6));
    b.verb("tcp", bn, "hangup").unwrap();
    until(&mut [&mut a, &mut b], |m| {
        m[0].end("tcp", an, "status") == "Closed"
    });
    assert_eq!(a.net.retired.len(), 1);
    later(&mut a, 11);
    until(&mut [&mut a, &mut b], |m| m[0].net.tcp_transports() == 0);
    assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLHUP);
    assert_eq!(a.read(ad, PEEK, 3).unwrap(), b"ans");
    assert_eq!(a.read(ad, 0, 9).unwrap(), b"answer");
    assert_eq!(a.read(ad, 0, 9).unwrap(), b"");
    until(&mut [&mut a, &mut b], |m| {
        m[1].end("tcp", bn, "status") == "Closed"
    });
    assert_eq!(b.read(bd, ASK, 0).unwrap(), b"");
    assert_eq!(b.write(bd, 0, b"x"), Err(p9::E_PIPE));
}

#[test]
fn a_listener_keeps_the_calls_in_their_order() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "10.0.0.2!80");
    let mut calls = Vec::new();
    for _ in 0..stream::BACKLOG {
        calls.push(dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap());
    }
    let more = dial(&mut a, "10.0.0.2!80", &mut [&mut b]);
    assert_eq!(more.err(), Some(p9::E_CONNREFUSED));
    for (k, &(n, d)) in calls.iter().enumerate() {
        let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        assert_eq!(a.write(d, 0, &[k as u8]), Ok(1), "conversation {n}");
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), [k as u8]);
    }
    dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
}

#[test]
fn a_repeated_syn_is_the_same_call() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    // One call that is taken and one that waits, each with every packet twice.
    let mut calls = Vec::new();
    for take in [true, false] {
        let (n, d) = a.socket("tcp").unwrap();
        a.verb("tcp", n, "connect 10.0.0.2!80").unwrap();
        for _ in 0..8 {
            a.turn();
            b.nic.repeat();
            b.turn();
        }
        assert_eq!(a.end("tcp", n, "status"), "Established");
        if take {
            calls.push((d, accept(&mut b, ln, &mut [&mut a]).unwrap().1));
        } else {
            let waiting = b.net.listeners[0].ears.len();
            assert_eq!(
                waiting,
                1 + 1 + 1,
                "one call and the idle ear of each stack"
            );
            calls.push((d, accept(&mut b, ln, &mut [&mut a]).unwrap().1));
        }
    }
    for (d, bd) in calls {
        assert_eq!(a.write(d, 0, b"alive"), Ok(5));
        a.turn();
        b.nic.repeat();
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"alive");
        assert_eq!(b.write(bd, 0, b"too"), Ok(3));
        assert_eq!(read_from(&mut a, d, 9, &mut [&mut b]).unwrap(), b"too");
    }
}

#[test]
fn a_caller_that_falls_silent_is_given_up() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "10.0.0.2!80");
    let ears = b.net.listeners[0].ears.len();
    // The first call settles who has which hardware address.
    dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    accept(&mut b, ln, &mut [&mut a]).unwrap();
    let (n, _) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "connect 10.0.0.2!80").unwrap();
    a.turn();
    b.turn();
    assert!(a.nic.lose() > 0);
    assert_eq!(b.net.listeners[0].ears.len(), ears + 1);
    later(&mut b, 21);
    b.turn();
    b.turn();
    assert_eq!(b.net.listeners[0].ears.len(), ears);
}

#[test]
fn a_listener_does_not_grow_the_set_of_sockets() {
    let mut m = alone();
    let (ln, _) = listen(&mut m, "127.0.0.1!80");
    let mut last = None;
    let mut place = 0;
    for _ in 0..40 {
        let (_, d) = dial(&mut m, "127.0.0.1!80", &mut []).unwrap();
        let (_, sd) = accept(&mut m, ln, &mut []).unwrap();
        if let Some((d, sd)) = last.replace((d, sd)) {
            m.close(d);
            m.close(sd);
        }
        later(&mut m, 11);
        m.turn();
        let highest = m.net.stack(true).iter().map(|(h, _)| h).max().unwrap();
        place = format!("{highest}")[1..].parse().unwrap();
    }
    assert!(
        place < 12,
        "a set of {place} places for a handful of sockets"
    );
}

#[test]
fn every_address_of_this_machine_is_heard() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    for to in ["127.0.0.1!80", "127.9.9.9!80", "10.0.0.2!80", "0.0.0.0!80"] {
        let (n, d) = dial(&mut b, to, &mut [&mut a]).expect(to);
        let (_, sd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        assert_eq!(b.write(d, 0, to.as_bytes()), Ok(to.len()));
        assert_eq!(read_from(&mut b, sd, 99, &mut []).unwrap(), to.as_bytes());
        assert!(b.net.slot_on_lo(n));
    }
    dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    // Loopback is not the network, and the network is not loopback.
    let (inside, _) = listen(&mut b, "127.0.0.1!81");
    assert_eq!(
        dial(&mut a, "10.0.0.2!81", &mut [&mut b]).err(),
        Some(p9::E_CONNREFUSED)
    );
    b.verb("tcp", inside, "hangup").unwrap();
    assert_eq!(
        dial(&mut b, "127.0.0.1!81", &mut []).err(),
        Some(p9::E_CONNREFUSED)
    );
}

#[test]
fn a_verb_says_what_is_wrong() {
    let mut m = alone();
    let (n, d) = m.socket("tcp").unwrap();
    assert_eq!(m.ready(d), POLLOUT | POLLHUP);
    assert_eq!(m.read(d, ASK, 9), Err(p9::E_NOTCONN));
    assert_eq!(m.write(d, ASK, b"x"), Err(p9::E_NOTCONN));
    assert_eq!(m.read(d, ADDR, 99), Err(p9::E_OPNOTSUPP));
    assert_eq!(m.verb("tcp", n, "bind"), Err(p9::E_INVAL));
    assert_eq!(
        m.verb("tcp", n, "bind 10.0.0.7!80"),
        Err(p9::E_ADDRNOTAVAIL)
    );
    m.verb("tcp", n, "bind *!0").unwrap();
    let port = port_of(&m.end("tcp", n, "local"));
    assert!(port >= 49152);
    assert_eq!(m.verb("tcp", n, "bind *!0"), Err(p9::E_INVAL));
    assert_eq!(m.verb("tcp", n, "announce *!80"), Err(p9::E_INVAL));
    let (other, _) = m.socket("tcp").unwrap();
    let taken = format!("bind 127.0.0.1!{port}");
    assert_eq!(m.verb("tcp", other, &taken), Err(p9::E_ADDRINUSE));
    m.verb("tcp", n, "announce").unwrap();
    m.verb("tcp", n, "announce").unwrap();
    assert_eq!(port_of(&m.end("tcp", n, "local")), port);
    assert_eq!(m.read(d, ASK, 9), Err(p9::E_NOTCONN));
    assert_eq!(m.verb("tcp", n, "connect 127.0.0.1!80"), Err(p9::E_ISCONN));
    m.verb("tcp", n, "hangup").unwrap();
    m.verb("tcp", other, &taken).unwrap();
    assert_eq!(
        m.verb("tcp", other, "connect 10.0.0.9!80"),
        Err(p9::E_INVAL)
    );
    assert_eq!(
        m.verb("tcp", n, "connect 192.168.7.7!80"),
        Err(p9::E_NETUNREACH)
    );
    m.verb("tcp", n, "connect 10.0.0.9!80").unwrap();
    assert_eq!(m.verb("tcp", n, "connect 10.0.0.9!80"), Err(p9::E_ALREADY));
    assert_eq!(m.verb("tcp", n, "announce"), Err(p9::E_INVAL));
    assert_eq!(m.ready(d), 0);
    assert_eq!(m.write(d, NOWAIT, b"x"), Err(p9::E_AGAIN));
    let (fid, t) = m.start_open(&format!("tcp/{n}/data"), 2).unwrap();
    m.verb("tcp", n, "hangup").unwrap();
    assert_eq!(m.wait(t), Err(p9::E_CONNABORTED));
    m.close(fid);
    assert_eq!(m.net.tcp_transports(), 0);
}

#[test]
fn a_dial_that_fails_is_told_once_and_may_be_repeated() {
    let mut m = alone();
    let (n, d) = m.socket("tcp").unwrap();
    let refused = dial_on(&mut m, n, "127.0.0.1!80", &mut []);
    assert_eq!(refused, Err(p9::E_CONNREFUSED));
    assert_eq!(m.read(d, ASK, 9), Err(p9::E_NOTCONN));
    // Without the open that waits: whoever asks first hears it.
    for ask in 0..3 {
        m.verb("tcp", n, "connect 127.0.0.1!80").unwrap();
        until(&mut [&mut m], |m| {
            m[0].ready(d) == POLLIN | POLLOUT | POLLERR | POLLHUP
        });
        let told = match ask {
            0 => m.read(d, ASK, 0).map(|_| ()),
            1 => m.read(d, ASK, 9).map(|_| ()),
            _ => m.write(d, ASK, b"x").map(|_| ()),
        };
        assert_eq!(told, Err(p9::E_CONNREFUSED));
        assert_eq!(m.read(d, ASK, 0).unwrap(), b"");
        assert_eq!(m.write(d, ASK, b"x"), Err(p9::E_NOTCONN));
    }
    m.verb("tcp", n, "connect 10.0.0.9!80").unwrap();
    let held = m.start_read(d, ASK, 9);
    m.turn();
    later(&mut m, 16);
    assert_eq!(m.wait(held), Err(p9::E_TIMEDOUT));
    let (ln, _) = listen(&mut m, "*!80");
    dial_on(&mut m, n, "127.0.0.1!80", &mut []).unwrap();
    accept(&mut m, ln, &mut []).unwrap();
}

#[test]
fn a_reset_is_told_once_after_what_came_before_it() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    for reads in [true, false] {
        let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        assert_eq!(b.write(bd, 0, b"last words"), Ok(10));
        until(&mut [&mut a, &mut b], |m| m[0].ready(ad) & POLLIN != 0);
        let h = b.net.slot_socket(bn).unwrap();
        b.net.set_mut(bn).get_mut::<tcp::Socket>(h).abort();
        until(&mut [&mut a, &mut b], |m| m[0].ready(ad) & POLLERR != 0);
        assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLERR | POLLHUP);
        if reads {
            assert_eq!(a.read(ad, ASK, 99).unwrap(), b"last words");
            assert_eq!(a.read(ad, ASK, 99), Err(p9::E_CONNRESET));
        } else {
            assert_eq!(a.write(ad, ASK, b"x"), Err(p9::E_CONNRESET));
            assert_eq!(a.read(ad, ASK, 99).unwrap(), b"last words");
        }
        assert_eq!(a.read(ad, ASK, 99).unwrap(), b"");
        assert_eq!(a.write(ad, ASK, b"x"), Err(p9::E_PIPE));
        assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLHUP);
    }
}

#[test]
fn a_peer_that_falls_silent_is_given_up() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    accept(&mut b, ln, &mut [&mut a]).unwrap();
    // Nothing is owed: silence is no fault.
    later(&mut a, 2000);
    until(&mut [&mut a, &mut b], |m| m[0].nic.waiting() == 0);
    assert_eq!(a.ready(ad), POLLOUT);
    assert_eq!(a.write(ad, 0, b"anyone?"), Ok(7));
    a.turn();
    later(&mut a, 900);
    a.turn();
    assert_eq!(a.ready(ad), POLLOUT);
    later(&mut a, 30);
    a.turn();
    assert_eq!(a.read(ad, ASK, 9), Err(p9::E_TIMEDOUT));
}

#[test]
fn a_write_waits_for_room() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    let piece = [7u8; 30_000];
    let mut sent = 0;
    // As much as both ends hold while nobody reads.
    loop {
        match a.write(ad, NOWAIT, &piece) {
            Ok(k) => sent += k,
            Err(e) => {
                assert_eq!(e, p9::E_AGAIN);
                let before = sent;
                for _ in 0..50 {
                    turn(&mut [&mut a, &mut b]);
                }
                if let Ok(k) = a.write(ad, NOWAIT, &piece) {
                    sent += k;
                }
                if before == sent {
                    break;
                }
            }
        }
    }
    // Both buffers, but for a last piece of the window too short for a segment.
    assert!(sent > 2 * 65_536 - 1_460, "{sent}");
    assert_eq!(a.ready(ad), 0);
    let first = a.start_write(ad, 0, &piece);
    let second = a.start_write(ad, 0, b"behind it");
    let given_up = a.start_write(ad, 0, b"never");
    for _ in 0..50 {
        turn(&mut [&mut a, &mut b]);
    }
    assert!(a.answer(first).is_none() && a.answer(second).is_none());
    a.flush(given_up);
    assert_eq!(a.write(ad, NOWAIT, b"x"), Err(p9::E_AGAIN));
    let mut got = Vec::new();
    let mut taken = None;
    let mut small = None;
    while taken.is_none() || small.is_none() {
        got.extend(read_from(&mut b, bd, 9_000, &mut [&mut a]).unwrap());
        if let Some(r) = a.answer(first) {
            taken = Some(count(&r.unwrap()));
        }
        if let Some(r) = a.answer(second) {
            assert!(taken.is_some(), "the second write went first");
            small = Some(count(&r.unwrap()));
        }
    }
    let taken = taken.unwrap();
    assert!((stream::ROOM..=piece.len()).contains(&taken), "{taken}");
    assert_eq!(small, Some(9));
    while got.len() < sent + taken + 9 {
        got.extend(read_from(&mut b, bd, 30_000, &mut [&mut a]).unwrap());
    }
    assert!(got[..sent + taken].iter().all(|&c| c == 7));
    assert_eq!(&got[sent + taken..], b"behind it");
}

#[test]
fn a_listener_that_hangs_up_lets_everyone_go() {
    let (mut a, mut b) = two();
    let (ln, ld) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (first, t) = b.start_open(&format!("tcp/{ln}/listen"), 2).unwrap();
    wait_with(&mut b, t, &mut [&mut a]).unwrap();
    let (_, waits) = b.start_open(&format!("tcp/{ln}/listen"), 2).unwrap();
    let (_, ad2) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    wait_with(&mut b, waits, &mut [&mut a]).unwrap();
    let (_, ad3) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    b.verb("tcp", ln, "hangup").unwrap();
    let (_, none) = b.start_open(&format!("tcp/{ln}/listen"), 2).unwrap();
    assert_eq!(b.wait(none), Err(p9::E_INVAL));
    until(&mut [&mut a, &mut b], |m| m[0].ready(ad3) & POLLERR != 0);
    assert_eq!(a.read(ad3, ASK, 9), Err(p9::E_CONNRESET));
    // The calls that were taken go on.
    assert_eq!((a.ready(ad), a.ready(ad2)), (POLLOUT, POLLOUT));
    assert_eq!(b.ready(ld), POLLOUT | POLLHUP);
    b.close(first);
    until(&mut [&mut a, &mut b], |m| m[0].ready(ad) & POLLIN != 0);
    // An open that waits when the listener goes is told so.
    b.verb("tcp", ln, "announce *!80").unwrap();
    let (_, held) = b.start_open(&format!("tcp/{ln}/listen"), 2).unwrap();
    b.turn();
    b.verb("tcp", ln, "hangup").unwrap();
    assert_eq!(b.wait(held), Err(p9::E_INVAL));
}

#[test]
fn a_box_has_room_for_many() {
    let mut m = alone();
    let (ln, _) = listen(&mut m, "127.0.0.1!80");
    let mut pairs = Vec::new();
    for _ in 0..100 {
        let (_, d) = dial(&mut m, "127.0.0.1!80", &mut []).unwrap();
        pairs.push((d, accept(&mut m, ln, &mut []).unwrap().1));
    }
    for (k, &(d, sd)) in pairs.iter().enumerate() {
        assert_eq!(m.write(d, 0, &[k as u8]), Ok(1));
        assert_eq!(read_from(&mut m, sd, 9, &mut []).unwrap(), [k as u8]);
    }
    let mut more = 0;
    while m.socket("tcp").is_ok() {
        more += 1;
    }
    assert_eq!(more, MAX_SLOTS - 201);
}
