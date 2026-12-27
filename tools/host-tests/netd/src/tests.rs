//! usr/netd/src/server.rs takes this file as its `tests` module: the self-tests netd runs
//! at every start, and the contract of /net (docs/NET-DESIGN.md 3) asked over 9P.
use super::*;

#[path = "wire.rs"]
mod wire;
use wire::*;
#[path = "lease.rs"]
mod lease;
#[path = "line.rs"]
mod line;
#[path = "storm.rs"]
mod storm;

#[cfg(feature = "pouch")]
#[path = "pouch.rs"]
mod pouch;
#[cfg(feature = "pouch")]
#[path = "proc.rs"]
mod proc;

const ASK: u64 = p9::P9_DATA_ASK;
const NOWAIT: u64 = p9::P9_DATA_NOWAIT;
const PEEK: u64 = p9::P9_DATA_PEEK;
const ADDR: u64 = p9::P9_DATA_ADDR;
const REST: u64 = p9::P9_DATA_REST;
const ENDS: u64 = p9::P9_DATA_ENDS;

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

fn pattern(n: usize) -> Vec<u8> {
    (0..n).map(|i| (i * 7 + i / 251) as u8).collect()
}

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
    match wait_with(m, t, others) {
        Ok(open) => assert_eq!(open[..13], m.qid(fid)),
        Err(e) => {
            m.close(fid);
            return Err(e);
        }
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
    assert_eq!(a.ready(ad), POLLOUT);
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
    assert_eq!(b.ready(bd), POLLIN | POLLOUT);
    assert_eq!(b.write(bd, 0, b"answer"), Ok(6));
    b.verb("tcp", bn, "hangup").unwrap();
    assert_eq!(b.ready(bd), POLLIN | POLLOUT | POLLHUP);
    until(&mut [&mut a, &mut b], |m| {
        m[0].end("tcp", an, "status") == "Closed"
    });
    assert_eq!(a.net.retired.len(), 1);
    assert_eq!(a.size(ad), 6);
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
    for _ in 0..stream::BACKLOG {
        dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    }
    // The next call is on its way while one of these is taken: there is room for it.
    let (n, _) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "connect 10.0.0.2!80").unwrap();
    a.turn();
    b.start_open(&format!("tcp/{ln}/listen"), 2).unwrap();
    b.clients.answer(&mut b.net);
    until(&mut [&mut b, &mut a], |m| {
        m[1].end("tcp", n, "status") == "Established"
    });
}

#[test]
fn calls_that_come_together_are_all_heard() {
    let (mut a, mut b) = two();
    listen(&mut b, "*!80");
    // The first call settles who has which hardware address.
    dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let calls: Vec<u32> = (0..3).map(|_| a.socket("tcp").unwrap().0).collect();
    for n in &calls {
        a.verb("tcp", *n, "connect 10.0.0.2!80").unwrap();
    }
    until(&mut [&mut a, &mut b], |m| {
        let mut all = calls.iter();
        all.all(|&n| m[0].end("tcp", n, "status") == "Established")
    });
    let calls: Vec<u32> = (0..3).map(|_| b.socket("tcp").unwrap().0).collect();
    for n in &calls {
        b.verb("tcp", *n, "connect 127.0.0.1!80").unwrap();
    }
    until(&mut [&mut b], |m| {
        let mut all = calls.iter();
        all.all(|&n| m[0].end("tcp", n, "status") == "Established")
    });
}

#[test]
fn a_late_syn_is_still_the_same_call() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "10.0.0.2!80");
    let mut old = Vec::new();
    for _ in 0..2 {
        let (_, d) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        old.push((d, accept(&mut b, ln, &mut [&mut a]).unwrap().1));
    }
    let (n, d) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "connect 10.0.0.2!80").unwrap();
    a.turn();
    b.turn();
    assert!(a.nic.lose() > 0);
    // The old ones end, and their places in the set, before that call's, are free.
    for (d, bd) in old {
        a.close(d);
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
        b.close(bd);
    }
    until(&mut [&mut a, &mut b], |m| m[1].net.retired.is_empty());
    let (_, d2) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    later(&mut a, 2);
    a.turn();
    b.turn();
    assert_eq!(
        b.net.listeners[0].ears.len(),
        2 + 2,
        "two calls and the idle ear of each stack"
    );
    later(&mut b, 2);
    until(&mut [&mut a, &mut b], |m| {
        m[0].end("tcp", n, "status") == "Established"
    });
    for d in [d, d2] {
        let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        assert_eq!(a.write(d, 0, &[d as u8]), Ok(1));
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), [d as u8]);
    }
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
    // A caller that thinks better of it resets its call.
    let (n, _) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "connect 10.0.0.2!80").unwrap();
    a.turn();
    b.turn();
    a.verb("tcp", n, "hangup").unwrap();
    assert_eq!(b.net.listeners[0].ears.len(), ears + 1);
    a.turn();
    b.turn();
    assert_eq!(b.net.listeners[0].ears.len(), ears);
    // Once the handshake is done, a call waits as long as it takes.
    let (_, d) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    b.turn();
    later(&mut b, 100);
    for _ in 0..5 {
        turn(&mut [&mut a, &mut b]);
    }
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(a.write(d, 0, b"still here"), Ok(10));
    let got = read_from(&mut b, bd, 99, &mut [&mut a]);
    assert_eq!(got.unwrap(), b"still here");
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
        assert!(b.net.slot_on_lo(b.slot(n)));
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
    assert_eq!(m.write(d, ADDR, &[0; 60]), Err(p9::E_OPNOTSUPP));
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
    let (third, _) = m.socket("tcp").unwrap();
    m.verb("tcp", third, &format!("bind 10.0.0.1!{port}"))
        .unwrap();
    assert_eq!(
        m.verb("tcp", other, "connect 10.0.0.9!80"),
        Err(p9::E_INVAL)
    );
    assert_eq!(
        m.verb("tcp", n, "connect 192.168.7.7!80"),
        Err(p9::E_NETUNREACH)
    );
    assert_eq!(
        m.verb("tcp", n, "connect 224.0.0.1!80"),
        Err(p9::E_NETUNREACH)
    );
    assert_eq!(m.verb("tcp", n, "connect 10.0.0.9!0"), Err(p9::E_INVAL));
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
    let ends = |m: &mut Box9| (m.end("tcp", n, "local"), m.end("tcp", n, "remote"));
    let before = ends(&mut m);
    let refused = dial_on(&mut m, n, "127.0.0.1!80", &mut []);
    assert_eq!(refused, Err(p9::E_CONNREFUSED));
    assert_eq!(ends(&mut m), before);
    assert_eq!(m.read(d, ASK, 9), Err(p9::E_NOTCONN));
    // Without the open that waits: whoever asks first hears it.
    for ask in 0..3 {
        m.verb("tcp", n, "connect 127.0.0.1!80").unwrap();
        until(&mut [&mut m], |m| {
            m[0].ready(d) == POLLIN | POLLOUT | POLLERR | POLLHUP
        });
        assert_eq!(m.read(d, ASK | REST, 9), Err(p9::E_CONNREFUSED));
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
    // Who dials again to learn how the last dial ended is told, and nothing is dialed.
    m.verb("tcp", n, "connect 127.0.0.1!80").unwrap();
    until(&mut [&mut m], |m| m[0].ready(d) & POLLERR != 0);
    let (ln, _) = listen(&mut m, "*!80");
    let again = m.verb("tcp", n, "connect 127.0.0.1!80");
    assert_eq!(again, Err(p9::E_CONNREFUSED));
    assert_eq!(m.end("tcp", n, "status"), "Closed");
    dial_on(&mut m, n, "127.0.0.1!80", &mut []).unwrap();
    accept(&mut m, ln, &mut []).unwrap();
    assert_eq!(m.ready(d), POLLOUT);
    assert_eq!(m.read(d, ASK | NOWAIT, 9), Err(p9::E_AGAIN));
    // The end that `bind` took stays through a failure.
    let (n, _) = m.socket("tcp").unwrap();
    m.verb("tcp", n, "bind 127.0.0.1!0").unwrap();
    let mine = m.end("tcp", n, "local");
    let refused = dial_on(&mut m, n, "127.0.0.1!81", &mut []);
    assert_eq!(refused, Err(p9::E_CONNREFUSED));
    assert_eq!(m.end("tcp", n, "local"), mine);
    let (other, _) = m.socket("tcp").unwrap();
    assert_eq!(
        m.verb("tcp", other, &format!("bind {mine}")),
        Err(p9::E_ADDRINUSE)
    );
    dial_on(&mut m, n, "127.0.0.1!80", &mut []).unwrap();
    assert_eq!(m.end("tcp", n, "local"), mine);
}

#[test]
fn a_port_is_picked_that_nobody_has() {
    let (mut a, mut b) = two();
    libthyla_rs::random_is(0);
    let (ln, _) = listen(&mut b, "*!80");
    let mut calls = Vec::new();
    for port in 49152..49155 {
        let (n, d) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        assert_eq!(port_of(&a.end("tcp", n, "local")), port);
        calls.push((d, accept(&mut b, ln, &mut [&mut a]).unwrap()));
        if port == 49153 {
            // Its transport still waits for the other end's FIN.
            a.close(calls[0].0);
        }
    }
}

#[test]
fn two_ends_have_one_connection() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (n, d) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "bind *!5000").unwrap();
    dial_on(&mut a, n, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    a.close(d);
    let (n, d) = a.socket("tcp").unwrap();
    a.verb("tcp", n, "bind *!5000").unwrap();
    let state = |m: &Box9| {
        let r = m.net.retired[0];
        m.net.stack(r.lo).get::<tcp::Socket>(r.handle).state()
    };
    until(&mut [&mut a, &mut b], |m| {
        state(m[0]) == tcp::State::FinWait2
    });
    let again = a.verb("tcp", n, "connect 10.0.0.2!80");
    assert_eq!(again, Err(p9::E_ADDRINUSE));
    b.close(bd);
    until(&mut [&mut a, &mut b], |m| {
        state(m[0]) == tcp::State::TimeWait
    });
    dial_on(&mut a, n, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(a.write(d, 0, b"the new one"), Ok(11));
    let got = read_from(&mut b, bd, 99, &mut [&mut a]);
    assert_eq!(got.unwrap(), b"the new one");
}

#[test]
fn a_box_without_a_transport_says_so() {
    let mut m = alone();
    let (bound, _) = m.socket("tcp").unwrap();
    m.verb("tcp", bound, "bind *!80").unwrap();
    let (plain, _) = m.socket("tcp").unwrap();
    let before = m.end("tcp", plain, "local");
    fill_transports(&mut m.net, u64::MAX);
    assert_eq!(m.verb("tcp", bound, "announce"), Err(p9::E_NOBUFS));
    assert_eq!(m.end("tcp", bound, "local"), "0.0.0.0!80");
    assert_eq!(m.verb("tcp", plain, "announce *!81"), Err(p9::E_NOBUFS));
    assert_eq!(m.end("tcp", plain, "local"), before);
    let dialed = m.verb("tcp", plain, "connect 127.0.0.1!80");
    assert_eq!(dialed, Err(p9::E_NOBUFS));
    assert_eq!(m.net.tcp_transports(), MAX_TCP_TRANSPORTS);
    // It passes.
    m.turn();
    m.verb("tcp", bound, "announce").unwrap();
    m.verb("tcp", plain, "announce *!81").unwrap();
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
        let bn = b.slot(bn);
        let h = b.net.slot_socket(bn).unwrap();
        b.net.set_mut(bn).get_mut::<tcp::Socket>(h).abort();
        until(&mut [&mut a, &mut b], |m| m[0].ready(ad) & POLLERR != 0);
        assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLERR | POLLHUP);
        // The rest of a write that was partly taken fails, but its writer never hears
        // why: the error stands for the next request.
        assert_eq!(a.write(ad, ASK | REST, b"x"), Err(p9::E_CONNRESET));
        if reads {
            assert_eq!(a.read(ad, ASK, 5).unwrap(), b"last ");
            assert_eq!(a.size(ad), 5);
            assert_eq!(a.read(ad, ASK, 99).unwrap(), b"words");
            assert_eq!(a.read(ad, ASK | REST, 99), Err(p9::E_CONNRESET));
            assert_eq!(a.read(ad, ASK, 99), Err(p9::E_CONNRESET));
        } else {
            assert_eq!(a.write(ad, ASK, b"x"), Err(p9::E_CONNRESET));
            assert_eq!(a.read(ad, ASK, 99).unwrap(), b"last words");
        }
        assert_eq!(a.read(ad, ASK, 99).unwrap(), b"");
        assert_eq!(a.write(ad, ASK, b"x"), Err(p9::E_PIPE));
        assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLHUP);
    }
    // The same for the rest of a write that waits when the reset comes.
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (bn, _) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    fill(&mut a, ad, &mut b);
    let held = a.start_write(ad, ASK | REST, b"x");
    a.turn();
    assert!(a.answer(held).is_none());
    let bn = b.slot(bn);
    let h = b.net.slot_socket(bn).unwrap();
    b.net.set_mut(bn).get_mut::<tcp::Socket>(h).abort();
    let r = wait_with(&mut a, held, &mut [&mut b]);
    assert_eq!(r, Err(p9::E_CONNRESET));
    assert_eq!(a.read(ad, ASK, 99), Err(p9::E_CONNRESET));
    assert_eq!(a.read(ad, ASK, 99).unwrap(), b"");
}

#[test]
fn who_writes_to_nobody_is_told() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    // What nobody read before the close is thrown away without a word. What was written
    // before it arrives, also where the other end has no room yet and sends meanwhile.
    assert_eq!(a.write(ad, 0, b"unread"), Ok(6));
    until(&mut [&mut a, &mut b], |m| m[1].size(bd) == 6);
    let last = fill(&mut b, bd, &mut a);
    b.close(bd);
    assert_eq!(a.write(ad, 0, b"on the way"), Ok(10));
    for _ in 0..5 {
        turn(&mut [&mut a, &mut b]);
    }
    let mut got = 0;
    while got < last {
        got += read_from(&mut a, ad, 9000, &mut [&mut b]).unwrap().len();
    }
    assert_eq!(got, last);
    until(&mut [&mut a, &mut b], |m| m[0].ready(ad) & POLLHUP != 0);
    // Its end was told before the reset, so reading is no error.
    assert_eq!(a.read(ad, ASK, 9).unwrap(), b"");
    assert_eq!(a.write(ad, ASK, b"x"), Err(p9::E_PIPE));
    until(&mut [&mut a, &mut b], |m| m[1].net.retired.is_empty());
    // Who sends nothing more sees a clean end.
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(a.write(ad, 0, b"unread"), Ok(6));
    until(&mut [&mut a, &mut b], |m| m[1].size(bd) == 6);
    b.close(bd);
    assert_eq!(read_from(&mut a, ad, 9, &mut [&mut b]).unwrap(), b"");
    for _ in 0..5 {
        turn(&mut [&mut a, &mut b]);
    }
    assert_eq!(a.ready(ad), POLLIN | POLLOUT);
    assert_eq!(b.net.retired.len(), 1);
}

#[test]
fn a_peer_that_falls_silent_is_given_up() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(a.write(ad, 0, b"hello"), Ok(5));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"hello");
    let owes = |m: &Box9| {
        let n = (0..m.net.slots.len() as u32).find(|&n| m.net.slot_socket(n).is_some());
        let h = m.net.slot_socket(n.unwrap()).unwrap();
        m.net.stack(false).get::<tcp::Socket>(h).send_queue()
    };
    until(&mut [&mut a, &mut b], |m| owes(m[0]) == 0);
    a.turn();
    // Nothing is owed: silence is no fault.
    later(&mut a, 2000);
    for _ in 0..5 {
        turn(&mut [&mut a, &mut b]);
    }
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

/// Write until neither end has room, and say how much that was.
fn fill(a: &mut Box9, ad: u32, b: &mut Box9) -> usize {
    let piece = [7u8; 30_000];
    let mut sent = 0;
    loop {
        let r = a.write(ad, NOWAIT, &piece);
        if let Ok(k) = r {
            sent += k;
            continue;
        }
        assert_eq!(r, Err(p9::E_AGAIN));
        for _ in 0..50 {
            turn(&mut [&mut *a, &mut *b]);
        }
        match a.write(ad, NOWAIT, &piece) {
            Ok(k) => sent += k,
            Err(_) => return sent,
        }
    }
}

#[test]
fn a_little_room_is_no_room() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, idle) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    accept(&mut b, ln, &mut [&mut a]).unwrap();
    let (n, d) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    fill(&mut a, idle, &mut b);
    fill(&mut a, d, &mut b);
    let piece = [7u8; 30_000];
    // A connection nobody reads holds up nobody but itself.
    let stuck = a.start_write(idle, 0, &piece);
    let held = a.start_write(d, 0, &piece);
    let behind = a.start_write(d, 0, b"behind it");
    let mut little = false;
    let taken = loop {
        read_from(&mut b, bd, 2_000, &mut [&mut a]).unwrap();
        for _ in 0..5 {
            turn(&mut [&mut a, &mut b]);
        }
        if let Some(r) = a.answer(held) {
            break count(&r.unwrap());
        }
        let h = a.net.slot_socket(a.slot(n)).unwrap();
        let s = a.net.stack(false).get::<tcp::Socket>(h);
        little |= s.send_queue() < s.send_capacity();
        assert_eq!(a.ready(d), 0);
        assert!(a.answer(behind).is_none(), "the second write went first");
    };
    assert!(little);
    let small = loop {
        if let Some(r) = a.answer(behind) {
            break count(&r.unwrap());
        }
        read_from(&mut b, bd, 2_000, &mut [&mut a]).unwrap();
    };
    assert_eq!(small, 9);
    assert!((stream::ROOM..piece.len()).contains(&taken), "{taken}");
    assert!(a.answer(stuck).is_none());
    // Hung up while it is full: nothing waits for room any more.
    fill(&mut a, d, &mut b);
    let held = a.start_write(d, 0, b"x");
    a.verb("tcp", n, "hangup").unwrap();
    a.turn();
    assert_eq!(a.answer(held), Some(Err(p9::E_PIPE)));
    assert_eq!(a.write(d, NOWAIT, b"x"), Err(p9::E_PIPE));
    assert_eq!(a.ready(d), POLLOUT);
}

#[test]
fn a_write_waits_for_room() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    let piece = [7u8; 30_000];
    let sent = fill(&mut a, ad, &mut b);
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
fn a_half_of_a_connection_is_shut() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (an, ad) = a.socket("tcp").unwrap();
    assert_eq!(a.verb("tcp", an, "shutdown both"), Err(p9::E_NOTCONN));
    dial_on(&mut a, an, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(a.verb("tcp", an, "shutdown"), Err(p9::E_INVAL));
    assert_eq!(a.verb("tcp", an, "shutdown all"), Err(p9::E_INVAL));
    // A reader that waits is let go, and the peer hears nothing of it.
    let held = a.start_read(ad, ASK, 9);
    a.turn();
    assert!(a.answer(held).is_none());
    a.verb("tcp", an, "shutdown read").unwrap();
    assert_eq!(count(&a.wait(held).unwrap()), 0);
    assert_eq!(a.ready(ad), POLLIN | POLLOUT);
    assert_eq!(b.write(bd, 0, b"late"), Ok(4));
    assert_eq!(b.ready(bd), POLLOUT);
    until(&mut [&mut a, &mut b], |m| m[0].size(ad) == 4);
    assert_eq!(a.read(ad, ASK, 9).unwrap(), b"late");
    assert_eq!(a.read(ad, ASK, 9).unwrap(), b"");
    assert_eq!(a.write(ad, 0, b"on"), Ok(2));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"on");
    a.verb("tcp", an, "shutdown write").unwrap();
    assert_eq!(a.ready(ad), POLLIN | POLLOUT | POLLHUP);
    assert_eq!(a.write(ad, 0, b"x"), Err(p9::E_PIPE));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
    // Who shuts the writing half waits for bytes as before.
    let (cn, cd) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    a.verb("tcp", cn, "shutdown write").unwrap();
    assert_eq!(a.ready(cd), POLLOUT);
    assert_eq!(a.read(cd, ASK | NOWAIT, 9), Err(p9::E_AGAIN));
    // The other end shuts its own half only, and reads on.
    b.verb("tcp", bn, "shutdown write").unwrap();
    until(&mut [&mut a, &mut b], |m| {
        m[1].end("tcp", bn, "status") == "Closed"
    });
    assert_eq!(b.verb("tcp", bn, "shutdown read"), Err(p9::E_NOTCONN));
}

#[test]
fn shutdown_keeps_the_port() {
    let mut m = alone();
    let (n, _) = m.socket("tcp").unwrap();
    m.verb("tcp", n, "bind 127.0.0.1!7000").unwrap();
    m.verb("tcp", n, "announce").unwrap();
    m.verb("tcp", n, "shutdown write").unwrap();
    assert_eq!(m.end("tcp", n, "status"), "Listen");
    let (_, held) = m.start_open(&format!("tcp/{n}/listen"), 2).unwrap();
    m.turn();
    m.verb("tcp", n, "shutdown read").unwrap();
    assert_eq!(m.wait(held), Err(p9::E_INVAL));
    assert_eq!(
        dial(&mut m, "127.0.0.1!7000", &mut []).err(),
        Some(p9::E_CONNREFUSED)
    );
    m.verb("tcp", n, "announce").unwrap();
    assert_eq!(m.end("tcp", n, "local"), "127.0.0.1!7000");
    dial(&mut m, "127.0.0.1!7000", &mut []).unwrap();
    // A dial that is shut has failed.
    for (at, left) in [("bind *!7001", "0.0.0.0!7001"), ("", "")] {
        let (d, _) = m.socket("tcp").unwrap();
        if !at.is_empty() {
            m.verb("tcp", d, at).unwrap();
        }
        m.verb("tcp", d, "connect 10.0.0.9!80").unwrap();
        assert_eq!(m.end("tcp", d, "remote"), "");
        assert!(m.end("tcp", d, "local").starts_with("10.0.0.1!"));
        let (_, t) = m.start_open(&format!("tcp/{d}/data"), 2).unwrap();
        m.verb("tcp", d, "shutdown read").unwrap();
        assert_eq!(m.wait(t), Err(p9::E_CONNABORTED));
        assert_eq!(m.end("tcp", d, "local"), left);
    }
}

#[test]
fn a_datagram_socket_is_shut_whole() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    assert_eq!(m.verb("udp", n, "shutdown both"), Err(p9::E_NOTCONN));
    m.verb("udp", n, "connect 127.0.0.1!9").unwrap();
    assert_eq!(m.verb("udp", n, "shutdown read"), Err(p9::E_OPNOTSUPP));
    assert_eq!(m.verb("udp", n, "shutdown write"), Err(p9::E_OPNOTSUPP));
    m.verb("udp", n, "shutdown both").unwrap();
    assert_eq!(m.read(d, ASK, 9).unwrap(), b"");
}

#[test]
fn a_small_write_leaves_at_once() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    for _ in 0..3 {
        turn(&mut [&mut a, &mut b]);
    }
    // Nothing of the peer's is heard between the two.
    assert_eq!(a.write(ad, 0, b"one"), Ok(3));
    a.turn();
    assert_eq!(a.write(ad, 0, b"two"), Ok(3));
    a.turn();
    b.turn();
    assert_eq!(b.size(bd), 6);
    assert_eq!(b.read(bd, ASK, 9).unwrap(), b"onetwo");
    assert_eq!(b.size(bd), 0);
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
    let mut more = Vec::new();
    while let Ok((_, d)) = m.socket("tcp") {
        more.push(d);
    }
    assert_eq!(more.len(), MAX_SLOTS - 201);
    // The place they took goes with them.
    for d in more
        .into_iter()
        .chain(pairs.iter().flat_map(|p| [p.0, p.1]))
    {
        m.close(d);
    }
    assert_eq!(m.net.slots.len(), 1);
}

// ---- what a client, or the network, can do to netd

#[test]
fn only_a_machines_address_goes_onto_the_interface() {
    let mut m = alone();
    for bad in [
        "add 224.0.0.1 24",
        "add 255.255.255.255 24",
        "add 0.0.0.0 24",
        "add 127.0.0.1 8",
        "add 10.0.0.7 0",
        "add 10.0.0.0 24",
        "add 10.0.0.255 24",
        "add 10.0.0.7 24 0.0.0.0",
        "add 10.0.0.7 24 239.1.1.1",
        "add 10.0.0.7 24 10.0.0.0",
        "add 10.0.0.7 24 10.0.0.255",
    ] {
        let ctl = m.open("ipifc/0/ctl").unwrap();
        assert_eq!(m.write(ctl, 0, bad.as_bytes()), Err(p9::E_INVAL), "{bad}");
        m.close(ctl);
    }
    assert!(m.cat("ipifc/0/local").contains("10.0.0.1"));
    // The first and the last of 256 are two machines like any other on a network of 512, on
    // one of two, and beyond this one.
    for good in [
        "add 10.0.1.0 23",
        "add 10.0.0.255 23",
        "add 10.0.0.0 31 10.0.0.1",
        "add 10.0.0.255 32",
        "add 10.0.0.7 24 10.0.1.255",
        "add 10.0.0.1 24",
    ] {
        let ctl = m.open("ipifc/0/ctl").unwrap();
        assert_eq!(m.write(ctl, 0, good.as_bytes()), Ok(good.len()), "{good}");
        m.close(ctl);
    }
    // Nobody's address is this machine to a ping as well.
    let (n, d) = m.socket("icmp").unwrap();
    m.verb("icmp", n, "connect 0.0.0.0").unwrap();
    assert_eq!(m.write(d, 0, b"self"), Ok(4));
    let t = m.start_read(d, 0, 9);
    assert_eq!(&m.wait(t).unwrap()[4..], b"self");
}

#[test]
fn anyone_dials_and_the_system_alone_changes_the_address() {
    let mut m = alone();
    let (n, _) = m.socket("tcp").unwrap();
    let conn = |file: &str| format!("tcp/{n}/{file}");
    for path in ["cs", "dns"] {
        assert_eq!(
            m.mode_and_owner(path),
            (0o020666, T_PRINCIPAL_SYSTEM),
            "{path}"
        );
    }
    for path in ["tcp/clone", "udp/clone", "icmp/clone"]
        .map(String::from)
        .into_iter()
        .chain([conn("ctl"), conn("listen")])
    {
        assert_eq!(
            m.mode_and_owner(&path),
            (0o100666, T_PRINCIPAL_SYSTEM),
            "{path}"
        );
    }
    assert_eq!(
        m.mode_and_owner(&conn("data")),
        (0o140666, T_PRINCIPAL_SYSTEM)
    );
    assert_eq!(
        m.mode_and_owner("ipifc/0/ctl"),
        (0o100644, T_PRINCIPAL_SYSTEM)
    );
    for path in [
        "ipifc/0/status",
        "ipifc/0/local",
        "ndb",
        "summary",
        "tcp/stats",
    ]
    .map(String::from)
    .into_iter()
    .chain([conn("status"), conn("local"), conn("remote")])
    {
        assert_eq!(
            m.mode_and_owner(&path),
            (0o100444, T_PRINCIPAL_SYSTEM),
            "{path}"
        );
    }
    assert_eq!(m.mode_and_owner("ipifc/0"), (0o040555, T_PRINCIPAL_SYSTEM));
}

#[test]
fn a_look_at_the_end_is_the_end() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    assert_eq!(b.write(bd, 0, b"end"), Ok(3));
    b.verb("tcp", bn, "shutdown write").unwrap();
    until(&mut [&mut a, &mut b], |m| m[0].size(ad) == 3);
    assert_eq!(a.read(ad, PEEK, 9).unwrap(), b"end");
    assert_eq!(a.read(ad, ASK, 9).unwrap(), b"end");
    let t = a.start_read(ad, PEEK, 9);
    assert_eq!(count(&wait_with(&mut a, t, &mut [&mut b]).unwrap()), 0);
    assert_eq!(a.read(ad, PEEK | NOWAIT, 9).unwrap(), b"");
    assert_eq!(a.ready(ad), POLLIN | POLLOUT);
}

#[test]
fn a_reader_that_pauses_keeps_its_connection() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    let sent = fill(&mut a, ad, &mut b);
    for _ in 0..8 {
        later(&mut a, 300);
        later(&mut b, 300);
        for _ in 0..4 {
            turn(&mut [&mut a, &mut b]);
        }
    }
    assert_eq!(a.ready(ad), 0);
    let mut got = 0;
    while got < sent {
        got += read_from(&mut b, bd, 9000, &mut [&mut a]).unwrap().len();
    }
    assert_eq!(got, sent);
    assert_eq!(a.write(ad, 0, b"on"), Ok(2));
}

#[test]
fn an_unanswered_end_is_given_up() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (an, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    accept(&mut b, ln, &mut [&mut a]).unwrap();
    // The other end is gone, and never answers the FIN.
    a.verb("tcp", an, "shutdown write").unwrap();
    a.turn();
    let held = a.start_read(ad, ASK, 9);
    a.turn();
    assert!(a.answer(held).is_none());
    later(&mut a, 930);
    assert_eq!(a.wait(held), Err(p9::E_TIMEDOUT));
}

#[test]
fn an_end_after_a_long_quiet_is_an_end() {
    for half_closed in [false, true] {
        let (mut a, mut b) = two();
        let (ln, _) = listen(&mut b, "*!80");
        let (an, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        if half_closed {
            b.verb("tcp", bn, "shutdown write").unwrap();
            assert_eq!(read_from(&mut a, ad, 9, &mut [&mut b]).unwrap(), b"");
        }
        turn(&mut [&mut a, &mut b]);
        later(&mut a, 1000);
        later(&mut b, 1000);
        turn(&mut [&mut a, &mut b]);
        // The peer's silence counts from the FIN.
        a.verb("tcp", an, "shutdown write").unwrap();
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
        let answer = b.write(bd, ASK, b"heard");
        assert_eq!(answer, if half_closed { Err(p9::E_PIPE) } else { Ok(5) });
        let rest: &[u8] = if half_closed { b"" } else { b"heard" };
        assert_eq!(read_from(&mut a, ad, 9, &mut [&mut b]).unwrap(), rest);
    }
}

#[test]
fn what_a_datagram_leaves_behind_is_bounded() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    let before = m.net.sockets.iter().count();
    for _ in 0..3 * MAX_UDP_LEAVING {
        m.verb("udp", n, "connect 10.0.0.9!9").unwrap();
        assert_eq!(m.write(d, ASK, b"x"), Ok(1));
        m.verb("udp", n, "connect 127.0.0.1!9").unwrap();
    }
    assert_eq!(m.net.udp_leaving.len(), MAX_UDP_LEAVING);
    assert_eq!(m.net.sockets.iter().count(), before + MAX_UDP_LEAVING);
    later(&mut m, 4);
    m.turn();
    assert_eq!(m.net.sockets.iter().count(), before);
}

#[test]
fn an_empty_datagram_has_its_own_time() {
    let mut m = alone();
    let (n, d) = m.socket("udp").unwrap();
    m.verb("udp", n, "connect 10.0.0.9!5000").unwrap();
    assert_eq!(m.write(d, ASK, b""), Ok(0));
    later(&mut m, 2);
    m.turn();
    assert_eq!(m.write(d, ASK, b"x"), Ok(1));
    later(&mut m, 2);
    m.turn();
    m.turn();
    assert_eq!(m.read(d, ASK | NOWAIT, 9), Err(p9::E_AGAIN));
    later(&mut m, 2);
    m.turn();
    assert_eq!(m.read(d, ASK | NOWAIT, 9), Err(p9::E_HOSTUNREACH));
    // Given up, it is no reason to look.
    later(&mut m, 2);
    m.turn();
    assert_eq!(m.net.rest_ms(false), IDLE_POLL_MAX_MS);
    // One that is closed at once still has its time to leave.
    assert_eq!(m.write(d, ASK, b""), Ok(0));
    m.close(d);
    assert_eq!(m.net.udp_leaving.len(), 1);
    m.turn();
    assert_eq!(m.net.udp_leaving.len(), 1);
    later(&mut m, 4);
    m.turn();
    assert_eq!(m.net.udp_leaving.len(), 0);
}

#[test]
fn a_dial_does_not_meet_the_other_end_of_the_last_one() {
    let mut m = alone();
    let (ln, _) = listen(&mut m, "*!80");
    for round in 0..3 {
        let (n, d) = m.socket("tcp").unwrap();
        m.verb("tcp", n, "bind 127.0.0.1!5000").unwrap();
        let t0 = m.net.now_ms();
        dial_on(&mut m, n, "127.0.0.1!80", &mut []).unwrap();
        // Heard by the listener at once. The other end of the last one would have made it
        // wait until its SYN went out again.
        assert!(m.net.now_ms() - t0 < 100, "{round}");
        let (_, s) = accept(&mut m, ln, &mut []).unwrap();
        // The server ends it first, so its end sits out the TIME-WAIT.
        m.close(s);
        let t = m.start_read(d, ASK, 9);
        assert_eq!(count(&m.wait(t).unwrap()), 0, "{round}");
        m.close(d);
        until(&mut [&mut m], |m| {
            let r = m[0].net.retired.iter();
            let set = &m[0].net;
            r.clone().count() == 1
                && r.clone().all(|r| {
                    let s = set.stack(r.lo).get::<tcp::Socket>(r.handle);
                    s.state() == tcp::State::TimeWait
                })
        });
    }
    // Nor is its port picked for a dial that names none.
    let waits = m.net.tcp_ports_used();
    assert!(waits.contains(&5000));
}

#[test]
fn a_caller_from_the_network_is_not_this_machine() {
    let (mut a, mut b) = two();
    let (ln, ld) = listen(&mut b, "*!80");
    for forged in [[127, 0, 0, 1], [10, 0, 0, 2]] {
        let buffer = || tcp::SocketBuffer::new(vec![0u8; 100]);
        let mut s = tcp::Socket::new(buffer(), buffer());
        let end =
            |ip: [u8; 4], port| IpEndpoint::new(IpAddress::v4(ip[0], ip[1], ip[2], ip[3]), port);
        let to = end([10, 0, 0, 2], 80);
        s.connect(a.net.iface.context(), to, end(forged, 4000))
            .unwrap();
        let h = a.net.sockets.add(s);
        for _ in 0..50 {
            turn(&mut [&mut a, &mut b]);
        }
        assert_eq!(
            a.net.sockets.get::<tcp::Socket>(h).state(),
            tcp::State::SynSent
        );
        a.net.sockets.remove(h);
        assert_eq!(b.ready(ld), 0);
        assert_eq!(b.net.listeners[0].ears.len(), 2);
    }
    dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    accept(&mut b, ln, &mut [&mut a]).unwrap();
}

#[test]
fn a_dial_says_where_it_comes_from() {
    let mut m = alone();
    let (ln, _) = listen(&mut m, "*!80");
    for proto in ["tcp", "udp"] {
        let (n, _) = m.socket(proto).unwrap();
        let named = format!("connect 127.0.0.1!80 127.0.0.1!{}", 5000);
        m.verb(proto, n, &named).unwrap();
        assert_eq!(m.end(proto, n, "local"), "127.0.0.1!5000");
        let (n, _) = m.socket(proto).unwrap();
        for bad in ["connect 127.0.0.1!80!r", "connect 127.0.0.1!80 5000x"] {
            assert_eq!(m.verb(proto, n, bad), Err(p9::E_INVAL), "{proto} {bad}");
        }
    }
    accept(&mut m, ln, &mut []).unwrap();
    // A refused dial leaves the conversation without an end.
    let (n, _) = m.socket("tcp").unwrap();
    let r = m.verb("tcp", n, "connect 192.0.2.1!80 127.0.0.1!5001");
    assert_eq!(r, Err(p9::E_INVAL));
    assert_eq!(m.end("tcp", n, "local"), "");
    m.verb("tcp", n, "bind *!5001").unwrap();
    let (n, _) = m.socket("udp").unwrap();
    let r = m.verb("udp", n, "connect 192.0.2.1!80 127.0.0.1!5001");
    assert_eq!(r, Err(p9::E_INVAL));
    assert_eq!(m.end("udp", n, "local"), "");
    // One that failed may be repeated as it was, told of the failure first.
    for (local, port) in [("5002", 5002), ("127.0.0.1!0", 0)] {
        let (n, d) = m.socket("tcp").unwrap();
        let dial = format!("connect 127.0.0.1!81 {local}");
        m.verb("tcp", n, &dial).unwrap();
        assert_eq!(m.verb("tcp", n, &dial), Err(p9::E_ALREADY));
        until(&mut [&mut m], |m| m[0].ready(d) & POLLERR != 0);
        let mine = m.end("tcp", n, "local");
        assert_eq!(m.verb("tcp", n, &dial), Err(p9::E_CONNREFUSED));
        m.verb("tcp", n, &dial).unwrap();
        assert_eq!(
            m.end("tcp", n, "local").rsplit('!').next(),
            mine.rsplit('!').next()
        );
        assert!(port == 0 || mine.ends_with("!5002"));
        until(&mut [&mut m], |m| m[0].ready(d) & POLLERR != 0);
        assert_eq!(m.read(d, ASK, 0), Err(p9::E_CONNREFUSED));
        let other = "connect 127.0.0.1!81 127.0.0.1!5003";
        assert_eq!(m.verb("tcp", n, other), Err(p9::E_INVAL));
        dial_on(&mut m, n, "127.0.0.1!80", &mut []).unwrap();
        assert_eq!(m.verb("tcp", n, &dial), Err(p9::E_ISCONN));
    }
    // A datagram socket moves from peer to peer, with the end it has.
    let (n, _) = m.socket("udp").unwrap();
    for (to, local) in [(7, "*!5010"), (7, "*!5010"), (8, "*!0"), (8, "5010")] {
        m.verb("udp", n, &format!("connect 127.0.0.1!{to} {local}"))
            .unwrap();
        assert_eq!(m.end("udp", n, "local"), "127.0.0.1!5010");
    }
    for local in ["*!5011", "127.0.0.1!5010"] {
        let dial = format!("connect 127.0.0.1!7 {local}");
        assert_eq!(m.verb("udp", n, &dial), Err(p9::E_INVAL), "{local}");
    }
}

#[test]
fn a_dial_that_went_through_is_told_once() {
    let mut m = alone();
    listen(&mut m, "*!80");
    let again = "connect 127.0.0.1!80";
    for ask in 0..4 {
        let (n, d) = m.socket("tcp").unwrap();
        m.verb("tcp", n, again).unwrap();
        until(&mut [&mut m], |m| m[0].ready(d) == POLLOUT);
        // Nobody was told: neither by a look nor by a dial that says yes.
        m.verb("tcp", n, again).unwrap();
        m.verb("tcp", n, again).unwrap();
        assert_eq!(m.ready(d), POLLOUT);
        match ask {
            0 => assert_eq!(m.read(d, ASK, 0).unwrap(), b""),
            1 => assert_eq!(m.write(d, ASK, b"x"), Ok(1)),
            2 => m.verb("tcp", n, "hangup").unwrap(),
            _ => drop(m.open(&format!("tcp/{n}/data")).unwrap()),
        }
        assert_eq!(m.verb("tcp", n, again), Err(p9::E_ISCONN), "{ask}");
    }
    // An open that waited for the dial was told by its answer.
    let (n, _) = dial(&mut m, "127.0.0.1!80", &mut []).unwrap();
    assert_eq!(m.verb("tcp", n, again), Err(p9::E_ISCONN));
}

#[test]
fn a_question_that_may_not_wait_is_answered() {
    let mut m = alone();
    let (_, d) = m.socket("udp").unwrap();
    let ask = |events: u16| p9::P9_DATA_READY | events as u64;
    let held = m.start_read(d, ask(POLLIN), 4);
    assert!(m.answer(held).is_none());
    let none = m.read(d, ask(POLLIN) | NOWAIT, 4);
    assert_eq!(none.unwrap(), [0; 4]);
    let out = m.read(d, ask(POLLIN | POLLOUT) | NOWAIT, 4);
    assert_eq!(out.unwrap(), [POLLOUT as u8, 0, 0, 0]);
}

#[test]
fn one_conversation_does_not_hold_every_request() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let mut ends = Vec::new();
    for _ in 0..2 {
        let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        accept(&mut b, ln, &mut [&mut a]).unwrap();
        fill(&mut a, ad, &mut b);
        ends.push(ad);
    }
    let held: Vec<u16> = (0..MAX_HELD_WRITES_ONE)
        .map(|_| a.start_write(ends[0], ASK, b"x"))
        .collect();
    assert!(held.iter().all(|&t| a.answer(t).is_none()));
    assert_eq!(a.write(ends[0], ASK, b"x"), Err(p9::E_NOBUFS));
    let other = a.start_write(ends[1], ASK, b"x");
    a.turn();
    assert!(a.answer(other).is_none());
}

// ---- BSD sockets in one open (NET-DESIGN 3.6)

fn ends(m: &mut Box9, d: u32) -> (Option<String>, Option<String>) {
    let b = m.read(d, ASK | ENDS, 99).unwrap();
    assert_eq!(b.len(), 52);
    let end = |ip: &[u8], port: &[u8]| {
        let at = (ip[..12] == [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0xff, 0xff]).then(|| {
            let port = u16::from_be_bytes([port[0], port[1]]);
            format!("{}.{}.{}.{}!{port}", ip[12], ip[13], ip[14], ip[15])
        });
        assert!(at.is_some() || (ip.iter().chain(port)).all(|&b| b == 0));
        at
    };
    (end(&b[16..32], &b[50..52]), end(&b[..16], &b[48..50]))
}

#[test]
fn a_number_is_not_soon_given_again() {
    let mut m = alone();
    let (n, d) = m.socket("tcp").unwrap();
    m.close(d);
    // The slot is taken again at once, and the name is nobody's.
    let (k, d) = m.socket("udp").unwrap();
    assert_eq!((n, k, m.slot(k)), (1, 2, 0));
    for gone in [
        "tcp/1/accept",
        "udp/1/ctl",
        "tcp/2/ctl",
        "tcp/0/ctl",
        "udp/0/ctl",
    ] {
        assert_eq!(m.open(gone), Err(p9::E_NOENT), "{gone}");
    }
    // Whoever tells the number tells the same one: stat, a listing, `ctl`, `summary`.
    let number = |path: &[u8]| u64::from_le_bytes(path.try_into().unwrap()) >> 8 & N_MASK;
    assert_eq!(number(&m.qid(d)[5..]), 2);
    let (dir, t) = m.start_open("udp", 0).unwrap();
    m.wait(t).unwrap();
    let mut ask = dir.to_le_bytes().to_vec();
    ask.extend([0; 8]);
    ask.extend(4096u32.to_le_bytes());
    let t = m.start(p9::P9_TREADDIR, &ask);
    let all = m.wait(t).unwrap();
    // The last entry: qid[13] cookie[8] kind[1] name[s].
    let last = &all[all.len() - 25..];
    assert_eq!((number(&last[5..13]), &last[22..]), (2, &b"\x01\x002"[..]));
    assert_eq!(m.cat("udp/2/ctl").trim(), "2");
    assert!(m.cat("summary").contains("\nudp 2 "));
    // They come round, past the ones in use and past 0.
    m.net.last_number = N_MASK as u32 - 1;
    let more = [(); 3].map(|_| m.socket("tcp").unwrap().0);
    assert_eq!(more, [N_MASK as u32, 1, 3]);
    assert_eq!(m.end("tcp", N_MASK as u32, "status"), "Closed");
}

/// A note may end a read or write only where it can wait, and the kernel knows that by the
/// file's type. A listing gives the same type as a stat.
#[test]
fn a_file_that_can_wait_says_so() {
    let mut m = alone();
    m.socket("tcp").unwrap();
    m.socket("udp").unwrap();
    let mut can = Vec::new();
    let mut dirs = vec![String::new()];
    let mut seen = 0;
    while let Some(dir) = dirs.pop() {
        let (fid, t) = m.start_open(&dir, 0).unwrap();
        m.wait(t).unwrap();
        let mut ask = fid.to_le_bytes().to_vec();
        ask.extend([0; 8]);
        ask.extend(4096u32.to_le_bytes());
        let t = m.start(p9::P9_TREADDIR, &ask);
        let all = m.wait(t).unwrap();
        let mut at = 4;
        while at < all.len() {
            // qid[13] cookie[8] kind[1] name[s]
            let kind = all[at + 21] as u32;
            let n = u16::from_le_bytes([all[at + 22], all[at + 23]]) as usize;
            let name = std::str::from_utf8(&all[at + 24..at + 24 + n]).unwrap();
            let path = format!("{dir}{name}");
            at += 24 + n;
            seen += 1;
            let fid = m.walk(&path).unwrap();
            let mode = m.mode(fid);
            assert_eq!(kind, mode >> 12, "{path}");
            match kind {
                4 => dirs.push(path + "/"),
                8 => {}
                _ => can.push((path, mode)),
            }
        }
    }
    can.sort();
    let is = |path: &str, mode| (path.to_string(), mode);
    assert_eq!(
        can,
        [
            is("cs", 0o020666),
            is("dns", 0o020666),
            is("tcp/1/data", 0o140666),
            is("udp/2/data", 0o140666),
        ]
    );
    assert!(seen > 25, "{seen}");
}

#[test]
fn one_open_makes_a_socket_and_one_takes_a_call() {
    let (mut a, mut b) = two();
    let socket = |m: &mut Box9, proto: &str| m.open(&format!("{proto}/socket")).unwrap();
    let ld = socket(&mut b, "tcp");
    assert_eq!(ends(&mut b, ld), (None, None));
    let take = |m: &mut Box9| m.open("tcp/1/accept");
    assert_eq!(take(&mut b), Err(p9::E_INVAL));
    b.verb("tcp", 1, "announce *!80").unwrap();
    assert_eq!(ends(&mut b, ld), (Some("0.0.0.0!80".into()), None));
    assert_eq!(take(&mut b), Err(p9::E_AGAIN));
    let ad = socket(&mut a, "tcp");
    dial_on(&mut a, 1, "10.0.0.2!80", &mut [&mut b]).unwrap();
    until(&mut [&mut a, &mut b], |m| m[1].ready(ld) == POLLIN);
    let bd = take(&mut b).unwrap();
    assert_eq!(take(&mut b), Err(p9::E_AGAIN));
    let (here, there) = ends(&mut a, ad);
    assert_eq!(there.as_deref(), Some("10.0.0.2!80"));
    assert_eq!(ends(&mut b, bd), (there, here));
    // The mark also goes with what the kernel adds for O_NONBLOCK, and takes nothing.
    assert_eq!(a.read(ad, ASK | NOWAIT | ENDS, 16).unwrap().len(), 16);
    assert_eq!(a.write(ad, ASK | ENDS, b"x"), Err(p9::E_INVAL));
    assert_eq!(a.write(ad, 0, b"over"), Ok(4));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"over");
    // Each holds its conversation, and nothing else does.
    b.close(bd);
    b.close(ld);
    assert_eq!(b.net.slots.iter().filter(|s| s.used).count(), 0);
    let (d, e) = (socket(&mut a, "udp"), a.open("udp/2/accept"));
    assert_eq!(e, Err(p9::E_NOENT));
    a.verb("udp", 2, "connect 10.0.0.2!53").unwrap();
    let (here, there) = ends(&mut a, d);
    assert_eq!(there.as_deref(), Some("10.0.0.2!53"));
    assert!(here.unwrap().starts_with("10.0.0.1!"));
}

#[test]
fn a_call_that_cannot_be_taken_is_no_reason_to_wait() {
    let (mut a, mut b) = two();
    let (ln, ld) = listen(&mut b, "*!80");
    let take = |m: &mut Box9| m.open(&format!("tcp/{ln}/accept"));
    let mut rest = Vec::new();
    while let Ok(d) = b.open("tcp/socket") {
        rest.push(d);
    }
    assert_eq!(b.net.slots.iter().filter(|s| s.used).count(), MAX_SLOTS);
    assert_eq!(b.open("tcp/socket"), Err(p9::E_NOBUFS));
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    until(&mut [&mut a, &mut b], |m| m[1].ready(ld) == POLLIN);
    assert_eq!(take(&mut b), Err(p9::E_NOBUFS));
    // The call still waits, and the next free slot is its own.
    b.close(rest.pop().unwrap());
    let bd = take(&mut b).unwrap();
    assert_eq!(a.write(ad, 0, b"hello"), Ok(5));
    assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"hello");
    // A caller that left before it was taken is forgotten.
    let (an, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    until(&mut [&mut a, &mut b], |m| m[1].ready(ld) == POLLIN);
    let an = a.slot(an);
    let h = a.net.slot_socket(an).unwrap();
    a.net.set_mut(an).get_mut::<tcp::Socket>(h).abort();
    until(&mut [&mut a, &mut b], |m| m[1].ready(ld) == 0);
    assert_eq!(take(&mut b), Err(p9::E_AGAIN));
    a.close(ad);
}

/// A frame from `ip` to 10.0.0.1, of this type.
fn frame(ip: [u8; 4], kind: [u8; 2], body: &[u8]) -> Vec<u8> {
    let mut f = vec![2, 0, 0, 0, 0, 1, 2, 0, 1, ip[1], ip[2], ip[3]];
    f.extend(kind);
    f.extend(body);
    f
}

/// Its answer to an ARP request.
fn arp_reply(ip: [u8; 4]) -> Vec<u8> {
    arp_reply_to(ip, [10, 0, 0, 1])
}

fn arp_reply_to(ip: [u8; 4], to: [u8; 4]) -> Vec<u8> {
    let mut b = vec![0, 1, 8, 0, 6, 4, 0, 2, 2, 0, 1, ip[1], ip[2], ip[3]];
    b.extend(ip);
    b.extend([2, 0, 0, 0, 0, 1]);
    b.extend(to);
    frame(ip, [8, 6], &b)
}

fn sum(b: &[u8]) -> [u8; 2] {
    let words = b.chunks(2).map(|w| [w[0], *w.get(1).unwrap_or(&0)]);
    let mut s: u32 = words.map(|w| u16::from_be_bytes(w) as u32).sum();
    while s >> 16 != 0 {
        s = (s & 0xffff) + (s >> 16);
    }
    (!s as u16).to_be_bytes()
}

/// A packet of protocol `kind` from `ip` to `to` in its frame. The checksum in its body, at
/// `at`, is filled in.
fn packet(ip: [u8; 4], to: [u8; 4], kind: u8, mut body: Vec<u8>, at: usize) -> Vec<u8> {
    let len = body.len() as u16;
    let mut pseudo = [ip, to, [0, kind, (len >> 8) as u8, len as u8]].concat();
    if kind == 1 {
        pseudo.clear();
    }
    pseudo.extend(&body);
    body[at..at + 2].copy_from_slice(&sum(&pseudo));
    let mut b = vec![0x45, 0, 0, 0, 0, 0, 0, 0, 64, kind, 0, 0];
    b[2..4].copy_from_slice(&(20 + len).to_be_bytes());
    b.extend([ip, to].concat());
    let head = sum(&b);
    b[10..12].copy_from_slice(&head);
    b.extend(body);
    frame(ip, [8, 0], &b)
}

/// An echo request, which this machine answers.
fn ping(ip: [u8; 4]) -> Vec<u8> {
    packet(ip, [10, 0, 0, 1], 1, vec![8, 0, 0, 0, 0, 7, 0, 1], 2)
}

const FIN: u8 = 1;
const SYN: u8 = 2;
const RST: u8 = 4;
const ACK: u8 = 16;

/// A segment from port 4000 of `ip` to port 80 here.
struct Seg {
    ip: [u8; 4],
    seq: u32,
    ack: u32,
    flags: u8,
    window: u16,
    /// In whole words.
    options: Vec<u8>,
    data: Vec<u8>,
}

impl Seg {
    fn new(ip: [u8; 4], seq: u32, ack: u32, flags: u8) -> Self {
        let (options, data) = Default::default();
        Seg {
            ip,
            seq,
            ack,
            flags,
            window: 60000,
            options,
            data,
        }
    }

    fn frame(&self) -> Vec<u8> {
        let mut b = vec![4000u16.to_be_bytes(), 80u16.to_be_bytes()].concat();
        b.extend(self.seq.to_be_bytes());
        b.extend(self.ack.to_be_bytes());
        b.extend([(5 + self.options.len() as u8 / 4) << 4, self.flags]);
        b.extend(self.window.to_be_bytes());
        b.extend([0; 4]);
        b.extend(&self.options);
        b.extend(&self.data);
        packet(self.ip, [10, 0, 0, 1], 6, b, 16)
    }
}

/// The segments among the frames that wait at `nic`: sequence number, acknowledgment,
/// flags and options.
fn segments(nic: &NicDevice) -> Vec<(u32, u32, u8, Vec<u8>)> {
    let rx = nic.rx.borrow();
    let tcp = rx.iter().filter(|f| f[12..14] == [8, 0] && f[23] == 6);
    tcp.map(|f| {
        let word = |at: usize| u32::from_be_bytes(f[at..at + 4].try_into().unwrap());
        let head = (f[46] >> 4) as usize * 4;
        (word(38), word(42), f[47], f[54..34 + head].to_vec())
    })
    .collect()
}

/// Port 80 here is called from `ip` by hand, with `seq` as the caller's first number: the
/// call as accepted, and the number our side began with.
fn called_by_hand(m: &mut Box9, far: &NicDevice, ln: u32, ip: [u8; 4], seq: u32) -> (u32, u32) {
    m.nic.bring(arp_reply(ip));
    let mut syn = Seg::new(ip, seq, 0, SYN);
    syn.options = vec![4, 2, 1, 1, 3, 3, 0, 1]; // SACK and a window scale are understood
    m.nic.bring(syn.frame());
    m.turn();
    let ours = segments(far).last().unwrap().0;
    m.nic
        .bring(Seg::new(ip, seq.wrapping_add(1), ours.wrapping_add(1), ACK).frame());
    m.turn();
    far.lose();
    (accept(m, ln, &mut []).unwrap().1, ours)
}

/// A machine, and the other end of its cable.
fn on_a_cable() -> (Box9, crate::NicDevice) {
    on_our_own();
    let (near, far) = crate::cable();
    (machine([10, 0, 0, 1], near, Instant::now()), far)
}

#[test]
fn a_caller_without_an_address_is_no_caller() {
    let (mut m, far) = on_a_cable();
    let (ln, ld) = listen(&mut m, "*!80");
    m.nic.bring(Seg::new([0; 4], 7, 0, SYN).frame());
    m.turn();
    m.turn();
    assert_eq!((m.ready(ld), far.waiting()), (0, 0));
    assert_eq!(m.net.listeners[0].ears.len(), 2);
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 7);
}

/// The buffer has room the window does not tell: that is counted in units of two bytes, and
/// not told anew after each read.
#[test]
fn more_than_the_window_that_was_told_is_taken() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    let mut at = 7;
    // Data, time for a late acknowledgment, and the window that one tells.
    let mut send = |m: &mut Box9, many: &[usize]| {
        for &n in many {
            let mut s = Seg::new(peer, at, ours + 1, ACK);
            s.data = vec![b'x'; n];
            at += n as u32;
            m.nic.bring(s.frame());
            m.turn();
        }
        later(m, 1);
        m.turn();
        let last = far.rx.borrow().back().unwrap()[48..50].to_vec();
        far.lose();
        u16::from_be_bytes(last.try_into().unwrap())
    };
    let fill = [&[1460; 44][..], &[295]].concat();
    assert_eq!(send(&mut m, &fill), 500);
    assert_eq!((send(&mut m, &[1001]), m.size(d)), (0, 65536));
    // A byte into a window that is closed, as some probe it, once a byte was read.
    assert_eq!(m.read(d, ASK, 1).unwrap(), b"x");
    assert_eq!((send(&mut m, &[1]), m.size(d)), (0, 65536));
    let mut all = 0;
    while m.size(d) > 0 {
        all += m.read(d, ASK, 8192).unwrap().len();
    }
    assert_eq!(all, 65536);
}

/// The segments that wait at `nic` and carry something: the number of each, its data, and
/// whether it is the end.
fn carried(nic: &NicDevice) -> Vec<(u32, Vec<u8>, bool)> {
    let mut all = Vec::new();
    for f in nic.rx.borrow().iter() {
        if f[12..14] != [8, 0] || f[23] != 6 {
            continue;
        }
        let head = 34 + (f[46] >> 4) as usize * 4;
        let end = 14 + u16::from_be_bytes([f[16], f[17]]) as usize;
        let seq = u32::from_be_bytes(f[38..42].try_into().unwrap());
        if end > head || f[47] & FIN != 0 {
            all.push((seq, f[head..end].to_vec(), f[47] & FIN != 0));
        }
    }
    all
}

/// A client sends its request, shuts down its half and reads until the end, and one segment
/// of ours is lost, in each state that has something in flight.
#[test]
fn what_is_lost_is_sent_again() {
    let peer = [10, 0, 0, 2];
    let long = [b'h'; 3000];
    // What we write, whether the peer's end comes before it, whether we close or only shut
    // down, and up to where the peer has it: the segment after that was lost.
    for (what, first, closed, had) in [
        (&b"hi"[..], true, Some(true), 2),
        (b"hi", true, Some(false), 2),
        (b"hi", false, Some(false), 2),
        (b"h", true, Some(true), 0),
        (b"hi", false, None, 0),
        (&long, true, None, 536),
        (&long, true, Some(true), 2680),
    ] {
        let (mut m, far) = on_a_cable();
        let (ln, _) = listen(&mut m, "*!80");
        let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
        let n = ln + 1;
        if first {
            m.nic.bring(Seg::new(peer, 7, ours + 1, ACK | FIN).frame());
            m.turn();
        }
        assert_eq!(m.write(d, ASK, what), Ok(what.len()));
        m.turn();
        match closed {
            Some(true) => m.close(d),
            Some(false) => m.verb("tcp", n, "shutdown write").unwrap(),
            None => {}
        }
        m.turn();
        far.lose();
        let (seq, flags) = if first { (8, ACK) } else { (7, ACK | FIN) };
        let next = ours + 1 + had;
        m.nic.bring(Seg::new(peer, seq, next, flags).frame());
        let mut pass = |secs: u64| {
            for _ in 0..secs {
                m.turn();
                later(&mut m, 1);
            }
            carried(&far)
        };
        let is = format!("{:?} {first} {closed:?} {had}", what.len());
        let owed = &what[had as usize..];
        // Its own timer brings it, long before the first question whether the peer is there.
        let soon = pass(3);
        let again = soon.iter().find(|s| s.0 == next).expect(&is);
        let all = pass(9);
        assert!(
            owed.starts_with(&again.1) && (again.2 || !again.1.is_empty()),
            "{is}"
        );
        // Nothing goes under a number whose byte or end the peer may lack but that itself.
        for (at, data, _) in all {
            let have = &what[(at - ours - 1).min(what.len() as u32) as usize..];
            assert!(
                have.starts_with(&data),
                "{is}: {data:?} at {}",
                at - ours - 1
            );
        }
    }
}

/// A program writes more than its peer has room for and closes in the same breath. The rest
/// goes when the peer has room again, though its word of that is lost; and a peer that never
/// has any hears that the connection is over.
#[test]
fn what_is_left_behind_is_asked_about() {
    for reads in [true, false] {
        let (mut a, mut b) = two();
        let (ln, _) = listen(&mut b, "*!80");
        let (_, d) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        let all = pattern(96000);
        assert_eq!(a.write(d, ASK, &all[..32000]), Ok(32000));
        (0..4).for_each(|_| turn(&mut [&mut a, &mut b]));
        let last = [32000, 64000].map(|k| a.start_write(d, ASK, &all[k..k + 32000]));
        a.close(d);
        last.map(|t| assert_eq!(count(&a.answer(t).unwrap().unwrap()), 32000));
        (0..4).for_each(|_| turn(&mut [&mut a, &mut b]));
        let mut got = Vec::new();
        if reads {
            while let Ok(v) = b.read(bd, ASK | NOWAIT, 32000) {
                got.extend(v);
            }
            assert!(got.len() < all.len());
            b.net.poll(&mut b.nic);
            assert!(a.nic.lose() > 0);
        }
        for _ in 0..3 {
            [&mut a, &mut b].map(|m| later(m, 11));
            (0..4).for_each(|_| turn(&mut [&mut a, &mut b]));
        }
        // A second for the reset to leave, and then nothing of it is left here.
        later(&mut a, 2);
        a.turn();
        assert!(a.net.retired.is_empty() || reads);
        let end = loop {
            match b.read(bd, ASK | NOWAIT, 32000) {
                Ok(v) if !v.is_empty() => got.extend(v),
                end => break end,
            }
        };
        if reads {
            assert_eq!((got.len(), end), (all.len(), Ok(Vec::new())));
        } else {
            assert_eq!(end, Err(p9::E_CONNRESET));
        }
        assert_eq!(got, all[..got.len()]);
    }
}

/// A window that closes over half of what was sent is asked about again and
/// again. What asks may not stand for a byte the peer lacks.
#[test]
fn a_probe_is_no_byte_of_the_stream() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.write(d, ASK, &pattern(32000)), Ok(32000));
    m.net.poll(&mut m.nic);
    let went = far.lose() as u32;
    assert!((1..32000 / 536).contains(&went));
    let mut shut = Seg::new(peer, 7, ours + 1, ACK);
    shut.window = 0;
    m.nic.bring(shut.frame());
    m.turn();
    far.lose();
    // First the time runs out that what went has for its answer.
    later(&mut m, 11);
    m.turn();
    assert_eq!(carried(&far), []);
    later(&mut m, 11);
    m.turn();
    assert_eq!(carried(&far), [(ours, vec![0], false)]);
    far.lose();
    m.nic.bring(Seg::new(peer, 7, ours + 1, ACK).frame());
    m.turn();
    let all = carried(&far);
    assert_eq!((all[0].0, &all[0].1[..]), (ours + 1, &pattern(536)[..]));
}

/// What the network answers no poll tells of: netd looks again soon, whatever is held.
#[test]
fn it_looks_again_soon_while_anything_is_held() {
    for kind in 0..6 {
        let (mut m, far) = on_a_cable();
        let (ln, _) = listen(&mut m, "*!80");
        let (d, _) = called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 6);
        m.net.reseed_resolver(Some([10, 0, 0, 2]));
        m.round();
        assert!(libthyla_rs::slept() >= 50);
        let t = match kind {
            0 => m.start_read(d, ASK, 9),
            1 => m.start_read(d, p9::P9_DATA_READY | POLLIN as u64, 4),
            2 => {
                while m.write(d, ASK | NOWAIT, &[7; 32000]).is_ok() {}
                m.start_write(d, ASK, &[7; 32000])
            }
            3 => {
                let (n, _) = m.socket("tcp").unwrap();
                m.verb("tcp", n, "connect 10.0.0.2!9").unwrap();
                m.start_open(&format!("tcp/{n}/data"), 2).unwrap().1
            }
            4 => m.start_open(&format!("tcp/{ln}/listen"), 2).unwrap().1,
            _ => {
                let dns = m.open("dns").unwrap();
                assert_eq!(m.write(dns, 0, b"a.test"), Ok(6));
                m.start_read(dns, 0, 99)
            }
        };
        // Several passes, for what one does not send.
        (0..5).for_each(|_| m.turn());
        m.round();
        let ms = libthyla_rs::slept();
        assert!(m.answer(t).is_none(), "{kind}");
        assert!((1..=2).contains(&ms), "{kind}: {ms}");
    }
}

/// The card takes two frames at a time, and two programs always have one more: a third one's
/// leaves too.
#[test]
fn a_full_card_gives_everyone_a_turn() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    let all = [5001, 5002, 5003].map(|port| {
        let (n, d) = m.socket("udp").unwrap();
        m.verb("udp", n, &format!("connect 10.0.0.2!{port}"))
            .unwrap();
        d
    });
    m.nic.room = 2;
    for d in [all[0], all[1]].repeat(9) {
        assert_eq!(m.write(d, ASK, b"x"), Ok(1));
    }
    assert_eq!(m.write(all[2], ASK, b"x"), Ok(1));
    let mut to = Vec::new();
    for _ in 0..3 {
        to.extend(far.rx.take().iter().map(|f| [f[36], f[37]]));
        m.net.poll(&mut m.nic);
    }
    assert!(to.contains(&5003u16.to_be_bytes()), "{to:?}");
}

/// What the card has no room for waits for the card and not for the idle time, and what is
/// more than one pass sends does not wait.
#[test]
fn it_does_not_sleep_over_what_is_to_be_sent() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let (d, _) = called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 6);
    m.nic.room = 0;
    assert_eq!(m.write(d, ASK, &pattern(40 * 536)), Ok(40 * 536));
    m.round();
    assert!((1..=2).contains(&libthyla_rs::slept()));
    m.nic.room = usize::MAX;
    m.round();
    assert_eq!((carried(&far).len(), libthyla_rs::slept()), (32, 0));
    m.round();
    assert_eq!(carried(&far).len(), 40);
    assert!(libthyla_rs::slept() >= 50);
}

/// A peer is asked whether it is there while it owes an answer, and not once more after it.
#[test]
fn who_has_answered_is_not_asked() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.write(d, ASK, b"all of it"), Ok(9));
    m.turn();
    assert!(far.lose() > 0);
    m.nic.bring(Seg::new(peer, 7, ours + 1 + 9, ACK).frame());
    m.turn();
    for _ in 0..3 {
        later(&mut m, 11);
        m.turn();
        assert_eq!(far.waiting(), 0);
    }
}

/// The peer has every byte and our FIN, and has not hung up: when its time is over the socket
/// goes without a word.
#[test]
fn who_has_everything_is_not_reset() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.write(d, ASK, b"all of it"), Ok(9));
    m.close(d);
    m.turn();
    assert!(far.lose() > 0);
    m.nic
        .bring(Seg::new(peer, 7, ours + 1 + 9 + 1, ACK).frame());
    m.turn();
    assert_eq!(m.net.retired.len(), 1);
    for _ in 0..4 {
        later(&mut m, 11);
        m.turn();
    }
    assert_eq!((m.net.retired.len(), m.net.tcp_retire_expired), (0, 1));
    assert_eq!(far.waiting(), 0);
}

/// Three duplicate acknowledgments ask for a segment again while the card has no room: it
/// leaves when there is, and no other does.
#[test]
fn what_found_no_room_leaves_when_there_is() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.write(d, ASK, &pattern(4 * 536)), Ok(4 * 536));
    m.net.poll(&mut m.nic);
    assert_eq!(carried(&far).len(), 4);
    far.lose();
    m.nic.room = 0;
    (0..3).for_each(|_| m.nic.bring(Seg::new(peer, 7, ours + 1, ACK).frame()));
    m.net.poll(&mut m.nic);
    assert_eq!(far.waiting(), 0);
    m.nic.room = 9;
    m.net.poll(&mut m.nic);
    let again = carried(&far);
    assert_eq!(again.len(), 1);
    assert_eq!((again[0].0, &again[0].1[..]), (ours + 1, &pattern(536)[..]));
}

/// A caller hangs up before it is heard; the next one on that ear is heard weeks later.
#[test]
fn a_clock_that_was_left_running_ends_nobody() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let month = 26 * 86400;
    for round in 0..4 {
        for k in 0..stream::BACKLOG as u8 {
            let ip = [10, 0, 0, 10 + k];
            m.nic.bring(arp_reply(ip));
            m.nic.bring(Seg::new(ip, 7, 0, SYN).frame());
            m.turn();
        }
        let (ours, last) = (segments(&far).last().unwrap().0, 9 + stream::BACKLOG as u8);
        m.nic
            .bring(Seg::new([10, 0, 0, last], 8, ours.wrapping_add(1), RST | ACK).frame());
        m.turn();
        for _ in 0..4 {
            later(&mut m, month / 4);
            m.turn();
        }
        // Nor does the next one wait for what is lost as if the network were that slow.
        let peer = [10, 0, 0, 60 + round];
        let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 7);
        assert_eq!(m.write(d, ASK, b"hi"), Ok(2));
        m.turn();
        far.lose();
        later(&mut m, 2);
        m.turn();
        assert_eq!(
            carried(&far),
            [(ours.wrapping_add(1), b"hi".to_vec(), false)]
        );
        // The machine sleeps for a month before the answer is looked at.
        later(&mut m, month);
        m.nic
            .bring(Seg::new(peer, 8, ours.wrapping_add(3), ACK).frame());
        m.turn();
        assert_eq!(m.write(d, ASK, b"ho"), Ok(2));
        m.turn();
        later(&mut m, month);
        m.nic
            .bring(Seg::new(peer, 8, ours.wrapping_add(5), ACK).frame());
        m.turn();
        m.close(d);
        far.lose();
    }
}

#[test]
fn a_flood_leaves_the_programs_their_turn() {
    let (mut m, _far) = on_a_cable();
    m.net.poll(&mut m.nic);
    assert!(!m.net.behind);
    for _ in 0..1000 {
        m.nic.bring(ping([10, 0, 0, 2]));
    }
    m.net.poll(&mut m.nic);
    let left = (m.nic.waiting(), m.net.hurry_ms());
    assert_eq!(left, (1000 - INGRESS_STEPS, Some(0)));
    assert_eq!([true, false].map(|p| m.net.rest_ms(p)), [0, 0]);
    while m.net.behind {
        m.net.poll(&mut m.nic);
    }
    assert_eq!(m.nic.waiting(), 0);
}

#[test]
fn a_count_that_is_full_stays_full() {
    let mut m = alone();
    (m.net.tcp_opened, m.net.udp_opened, m.net.icmp_opened) = (u32::MAX, u32::MAX, u32::MAX);
    let (ln, _) = listen(&mut m, "127.0.0.1!80");
    m.socket("udp").unwrap();
    m.open("icmp/clone").unwrap();
    dial(&mut m, "127.0.0.1!80", &mut []).unwrap();
    accept(&mut m, ln, &mut []).unwrap();
    let all = m.cat("tcp/stats") + &m.cat("udp/stats") + &m.cat("icmp/stats");
    assert_eq!(all.matches("4294967295").count(), 3, "{all}");
}

/// This machine's own requests come back to who sent them, and are not what a read waits for.
#[test]
fn echoes_are_read_in_their_order() {
    let mut m = alone();
    let (n, d) = m.socket("icmp").unwrap();
    m.verb("icmp", n, "connect 127.0.0.1").unwrap();
    let reads = [(); 2].map(|_| m.start_read(d, ASK, 99));
    for (t, what) in reads.into_iter().zip([b"one", b"two"]) {
        assert_eq!(m.write(d, ASK, what), Ok(3));
        assert_eq!(m.wait(t).unwrap()[4..], what[..]);
    }
    assert_eq!(m.write(d, ASK, b"three"), Ok(5));
    m.turn();
    assert_eq!(m.read(d, ASK | NOWAIT, 99).unwrap(), b"three");
}

/// An echo request goes whole or not at all, and through a mapped ring there comes more in
/// one write than any packet holds.
#[test]
fn an_echo_has_its_size() {
    let mut m = on_a_cable().0;
    for (to, most) in [("127.0.0.1", 2040), ("10.0.0.2", 1472)] {
        let ctl = m.open("icmp/clone").unwrap();
        let n = String::from_utf8(m.read(ctl, 0, 16).unwrap()).unwrap();
        let n: u32 = n.trim().parse().unwrap();
        m.verb("icmp", n, &format!("connect {to}")).unwrap();
        let d = m.open(&format!("icmp/{n}/data")).unwrap();
        assert_eq!(m.write(d, 0, &vec![7; most]), Ok(most));
        assert_eq!(m.write(d, 0, &vec![7; most + 1]), Err(p9::E_MSGSIZE));
        if to == "127.0.0.1" {
            // Its own request lies before the answer in what the conversation received.
            assert_eq!(m.read(d, ASK, 4096).unwrap(), vec![7; most]);
        }
        let t = m.start(p9::P9_TWEFT, &d.to_le_bytes());
        m.wait(t).unwrap();
        let ring = m.net.slots[m.slot(n) as usize].weft.unwrap();
        let bytes = (ring.ring_va as usize + 4096) as *mut u8;
        unsafe { bytes.write_bytes(0xff, ring.ring_size as usize - 4096) };
        let t = m.start(
            p9::P9_TWEFTIO,
            &[d, 4096, 200_000, p9::WEFT_DIR_WRITE]
                .map(u32::to_le_bytes)
                .concat(),
        );
        assert_eq!(m.wait(t), Err(p9::E_MSGSIZE));
    }
}

/// A guest may die between the ring's request and its answer, and then nobody claims the
/// share: it ends with the flow, not with netd. The flow has one, and says so to who asks again.
#[test]
fn a_share_nobody_came_for_ends_with_its_flow() {
    let mut m = alone();
    for claimed in [false, true] {
        let ctl = m.open("udp/clone").unwrap();
        let n = String::from_utf8(m.read(ctl, 0, 16).unwrap()).unwrap();
        let n: u32 = n.trim().parse().unwrap();
        let d = m.open(&format!("udp/{n}/data")).unwrap();
        let asked = [(); 2].map(|_| {
            let t = m.start(p9::P9_TWEFT, &d.to_le_bytes());
            m.wait(t).unwrap()
        });
        assert_eq!(asked[0], asked[1]);
        let at = m.slot(n) as usize;
        let ring = m.net.slots[at].weft.unwrap();
        assert_eq!(asked[0][..8], ring.share_id.to_le_bytes());
        assert!(!claimed || libthyla_rs::claim(ring.share_id));
        for fid in [ctl, d] {
            let t = m.start(p9::P9_TCLUNK, &fid.to_le_bytes());
            m.wait(t).unwrap();
        }
        assert!(m.net.slots[at].weft.is_none());
        assert!(!libthyla_rs::claim(ring.share_id), "claimed: {claimed}");
        let gone = unsafe { libthyla_rs::t_burrow_protect(ring.ring_va, ring.ring_size, 0, 0) };
        assert_eq!(gone, -12);
    }
}

#[test]
fn a_hole_where_the_numbers_begin_anew_is_reported() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let first = u32::MAX - 4;
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, first - 1);
    let send = |m: &mut Box9, at: u32, data: &[u8]| {
        let mut s = Seg::new(peer, first.wrapping_add(at), ours + 1, ACK);
        s.data = data.to_vec();
        m.nic.bring(s.frame());
        m.turn();
    };
    send(&mut m, 10, b"klmno");
    let got = segments(&far);
    let edges = [5u32.to_be_bytes(), 10u32.to_be_bytes()].concat();
    let sack = got.iter().find(|s| s.3.windows(8).any(|w| w == edges));
    assert_eq!(sack.map(|s| s.1), Some(first), "{got:?}");
    send(&mut m, 0, b"abcdefghij");
    assert_eq!(m.read(d, ASK, 99).unwrap(), b"abcdefghijklmno");
}

fn start_dial(m: &mut Box9, to: &str) {
    let (n, _) = m.socket("tcp").unwrap();
    m.verb("tcp", n, &format!("connect {to}")).unwrap();
    m.turn();
}

#[test]
fn an_address_nobody_has_holds_up_no_other() {
    let (mut a, mut b) = two();
    let gone = [10, 0, 0, 9];
    start_dial(&mut a, "10.0.0.9!80");
    assert_eq!(b.nic.asked(), [gone]);
    // One request a second, whoever else wants that address.
    start_dial(&mut a, "10.0.0.9!81");
    assert_eq!(b.nic.asked(), [gone]);
    b.nic.lose();
    start_dial(&mut a, "10.0.0.2!80");
    assert_eq!(b.nic.asked(), [[10, 0, 0, 2]]);
    turn(&mut [&mut b, &mut a]);
    b.nic.lose();
    later(&mut a, 1);
    a.turn();
    assert_eq!(b.nic.asked(), [gone]);
}

#[test]
fn more_strangers_than_can_be_remembered_hold_up_nobody() {
    let (mut a, b) = two();
    a.net.ifc_set_static([10, 0, 0, 1], 16, None);
    let stranger = |k: usize| [10, 0, 1 + (k / 200) as u8, 1 + (k % 200) as u8];
    let mut ping_from = |ks: std::ops::Range<usize>| {
        b.nic.lose();
        ks.for_each(|k| a.nic.bring(ping(stranger(k))));
        while a.nic.waiting() > 0 {
            a.turn();
        }
        // The next are asked for later than these.
        libthyla_rs::time::pass(2);
        b.nic.asked()
    };
    for ks in [0..200, 200..300] {
        assert_eq!(ping_from(ks.clone()), ks.map(stranger).collect::<Vec<_>>());
    }
    // The oldest have given way, the last are not asked for again so soon.
    assert_eq!(ping_from(299..300), Vec::<[u8; 4]>::new());
    assert_eq!(ping_from(0..1), [stranger(0)]);
    b.nic.lose();
    start_dial(&mut a, "10.0.0.2!80");
    assert_eq!(b.nic.asked(), [[10, 0, 0, 2]]);
}

#[test]
fn every_neighbour_has_its_place() {
    let (mut a, b) = two();
    let (_, d) = a.socket("udp").unwrap();
    let all = || (10..210u8).map(|k| [10, 0, 0, k]);
    all().for_each(|ip| a.nic.bring(arp_reply(ip)));
    while a.nic.waiting() > 0 {
        a.turn();
    }
    for ip in all() {
        let mut m = header(ip, 5000);
        m.push(b'x');
        assert_eq!(a.write(d, ADDR, &m), Ok(53));
        a.turn();
    }
    assert_eq!((b.nic.asked().len(), b.nic.waiting()), (0, 200));
}

/// Numbers below what is asked for, from NETD_SEED on.
fn dice() -> impl FnMut(u32) -> u32 {
    let seed: u64 = std::env::var("NETD_SEED").map_or(1, |v| v.parse().unwrap());
    let mut state = seed.wrapping_mul(0x9e37_79b9_7f4a_7c15) | 1;
    move |n: u32| {
        state ^= state << 13;
        state ^= state >> 7;
        state ^= state << 17;
        (state >> 32) as u32 % n
    }
}

/// Whatever comes from the network, netd goes on: every sum in the stack that overflows and
/// every assumption that does not hold is a panic, and a panic is the end of /net.
#[test]
fn nothing_that_comes_ends_the_machine() {
    let frames: u32 = std::env::var("NETD_FRAMES").map_or(30_000, |v| v.parse().unwrap());
    let mut r = dice();
    // Numbers at which a sum goes wrong, or that are only odd.
    let edge = |r: &mut dyn FnMut(u32) -> u32| match r(6) {
        0 => 0,
        1 => u32::MAX,
        2 => 1 << 31,
        3 => (1 << 31) - 1,
        4 => r(70_000),
        _ => r(u32::MAX),
    };
    let peer = [10, 0, 0, 2];
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let (_, u) = m.socket("udp").unwrap();
    // The conversation with `peer`: its `data`, the peer's next number, and ours.
    let mut call: Option<(u32, u32, u32)> = None;
    // Whether the program behind it reads nothing, so that the window closes, and what was
    // told of it last: a peer that goes by that sends up to there, or a little more.
    let mut deaf = false;
    let mut told = 65535;
    let mut done = 0;
    while done < frames {
        if call.is_none() {
            // The last one's remains are gone before the next.
            for _ in 0..3 {
                later(&mut m, 30);
                m.turn();
            }
            while m
                .open(&format!("tcp/{ln}/accept"))
                .map(|d| m.close(d))
                .is_ok()
            {}
            let first = if r(2) == 0 {
                u32::MAX - r(200)
            } else {
                edge(&mut r)
            };
            let (d, ours) = called_by_hand(&mut m, &far, ln, peer, first);
            call = Some((d, first.wrapping_add(1), ours.wrapping_add(1)));
            deaf = r(3) == 0;
        }
        let (d, mut next, ours) = call.unwrap();
        for _ in 0..r(8) + 1 {
            done += 1;
            let ip = match r(12) {
                0 => [0; 4],
                1 => [255; 4],
                2 => [10, 0, 0, 1],
                3 => [127, 0, 0, 1],
                4 => [10, 0, 0, 255],
                5 => [224, 0, 0, 1],
                _ => peer,
            };
            let mut f = match r(10) {
                0 => ping(ip),
                1 => arp_reply(ip),
                2 => {
                    let mut u = [r(3) as u16 * 67, 68, 8 + 40, 0]
                        .map(u16::to_be_bytes)
                        .concat();
                    u.extend((0..40).map(|_| r(256) as u8));
                    packet(ip, [10, 0, 0, 1], 17, u, 6)
                }
                _ => {
                    let near = |r: &mut dyn FnMut(u32) -> u32, x: u32| match r(8) {
                        0 => edge(r),
                        1 | 2 => x,
                        3 => x.wrapping_sub(r(3000)),
                        _ => x.wrapping_add(r(70_000)),
                    };
                    let flags = if r(3) == 0 { r(64) as u8 } else { ACK };
                    let mut s = Seg::new(ip, near(&mut r, next), ours, flags);
                    s.ack = if r(2) == 0 { ours } else { near(&mut r, ours) };
                    s.window = edge(&mut r) as u16;
                    s.options = (0..r(3) * 4).map(|_| r(12) as u8).collect();
                    s.data = vec![b'x'; r(1400) as usize * r(2) as usize];
                    if deaf && r(8) != 0 {
                        s = Seg::new(peer, next, ours, ACK);
                        let n = if told < 1400 && r(4) != 0 {
                            told + r(3)
                        } else {
                            r(1400)
                        };
                        s.data = vec![b'x'; n as usize];
                        next = next.wrapping_add(s.data.len() as u32);
                    }
                    s.frame()
                }
            };
            // Damage the sums do not show, and some that they do.
            if r(8) == 0 {
                let at = r(f.len() as u32) as usize;
                f[at] = r(256) as u8;
            }
            if r(40) == 0 {
                f.truncate(r(f.len() as u32) as usize);
            }
            m.nic.bring(f);
        }
        m.turn();
        // What a program does meanwhile.
        match r(8) {
            0 => drop(m.write(d, ASK | NOWAIT, &vec![7; r(5000) as usize])),
            1 if !deaf => drop(m.read(d, ASK | NOWAIT, r(9000))),
            2 => drop(m.read(u, ADDR | NOWAIT, 99)),
            3 => later(&mut m, r(20) as u64),
            _ => {}
        }
        if let Some(f) = far
            .rx
            .borrow()
            .iter()
            .rfind(|f| f[12..14] == [8, 0] && f[23] == 6)
        {
            told = u16::from_be_bytes([f[48], f[49]]) as u32 * 2;
        }
        call = Some(
            segments(&far)
                .last()
                .map_or((d, next, ours), |s| (d, s.1, s.0)),
        );
        far.lose();
        if r(200) == 0 || m.ready(d) & POLLHUP != 0 {
            m.close(d);
            call = None;
        }
    }
    // It still serves.
    while m
        .open(&format!("tcp/{ln}/accept"))
        .map(|d| m.close(d))
        .is_ok()
    {}
    later(&mut m, 60);
    m.turn();
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 77], 5);
}

/// A machine that knows a resolver at 10.0.0.2, whose hardware address it knows too.
fn with_a_resolver() -> (Box9, crate::NicDevice) {
    let (mut m, far) = on_a_cable();
    m.net.reseed_resolver(Some([10, 0, 0, 2]));
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    far.lose();
    (m, far)
}

/// The questions that wait at the resolver: the port each came from, and its message.
fn questions(far: &crate::NicDevice) -> Vec<(u16, Vec<u8>)> {
    let mut rx = far.rx.borrow_mut();
    let asked = |f: &Vec<u8>| f[12..14] == [8, 0] && f[23] == 17 && f[36..38] == [0, 53];
    let port = |f: &Vec<u8>| u16::from_be_bytes([f[34], f[35]]);
    let all = rx.iter().filter(|f| asked(f));
    let all = all.map(|f| (port(f), f[42..].to_vec())).collect();
    rx.clear();
    all
}

fn labels(name: &str) -> Vec<u8> {
    let mut b = Vec::new();
    for l in name.split('.') {
        b.push(l.len() as u8);
        b.extend(l.as_bytes());
    }
    b.push(0);
    b
}

/// The answer to `q`, with these flags and records: whose, and an address or an alias's target.
fn answer(q: &(u16, Vec<u8>), flags: u16, records: &[(&str, Result<[u8; 4], &str>)]) -> Vec<u8> {
    let mut b = vec![0, 53];
    b.extend(q.0.to_be_bytes());
    b.extend([0; 4]);
    b.extend(&q.1[..2]);
    b.extend((0x8180 | flags).to_be_bytes());
    b.extend([0, 1, 0, records.len() as u8, 0, 0, 0, 0]);
    b.extend(&q.1[12..]);
    for (name, what) in records {
        let (kind, data) = match what {
            Ok(ip) => (1, ip.to_vec()),
            Err(target) => (5, labels(target)),
        };
        b.extend(labels(name));
        b.extend([0, kind, 0, 1, 0, 0, 0, 60, 0, data.len() as u8]);
        b.extend(data);
    }
    let len = (b.len() as u16).to_be_bytes();
    b[4..6].copy_from_slice(&len);
    packet([10, 0, 0, 2], [10, 0, 0, 1], 17, b, 6)
}

/// The frame of an answer that is a DNS header and nothing else.
fn header_alone(q: &(u16, Vec<u8>), flags: u16) -> Vec<u8> {
    let mut b = vec![0, 53];
    b.extend(q.0.to_be_bytes());
    b.extend([0, 20, 0, 0]);
    b.extend(&q.1[..2]);
    b.extend((0x8180 | flags).to_be_bytes());
    b.extend([0; 8]);
    packet([10, 0, 0, 2], [10, 0, 0, 1], 17, b, 6)
}

/// What /net/dns says of a.test when this is the resolver's answer.
fn told(flags: u16, records: &[(&str, Result<[u8; 4], &str>)]) -> R<String> {
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 999);
    m.turn();
    assert!(m.answer(t).is_none());
    let q = questions(&far);
    assert_eq!(q.len(), 1);
    assert_eq!(
        q[0].1[12..],
        [&labels("a.test")[..], &[0, 1, 0, 1]].concat()
    );
    m.nic.bring(answer(&q[0], flags, records));
    m.turn();
    let r = m.answer(t).expect("answered at once");
    // Whoever reads on gets the next line and then the end, or the same errno.
    let mut all = match r {
        Ok(b) => b[4..].to_vec(),
        Err(e) => {
            assert_eq!(m.read(d, 0, 9), Err(e));
            return Err(e);
        }
    };
    let mut more = all.clone();
    while !more.is_empty() {
        assert_eq!(more.iter().position(|&b| b == b'\n'), Some(more.len() - 1));
        more = m.read(d, 0, 999).unwrap();
        all.extend(&more);
    }
    Ok(String::from_utf8(all).unwrap())
}

#[test]
fn a_name_leads_to_all_its_addresses() {
    let three = [[1, 2, 3, 4], [5, 6, 7, 8], [1, 1, 1, 1]].map(|ip| ("a.test", Ok(ip)));
    assert_eq!(told(0, &three).unwrap(), "1.2.3.4\n5.6.7.8\n1.1.1.1\n");
    let many: Vec<_> = (0..20).map(|n| ("a.test", Ok([9, 9, 9, n]))).collect();
    assert_eq!(told(0, &many).unwrap().lines().count(), 16);

    let (mut m, far) = with_a_resolver();
    let d = m.open("cs").unwrap();
    assert_eq!(m.write(d, 0, b"tcp!a.test!http"), Ok(15));
    let t = m.start_read(d, 0, 999);
    m.turn();
    m.nic.bring(answer(&questions(&far)[0], 0, &three));
    m.turn();
    assert_eq!(m.wait(t).unwrap()[4..], *b"/net/tcp/clone 1.2.3.4!80\n");
    // A line that is longer than the read comes in pieces.
    assert_eq!(m.read(d, 0, 20).unwrap(), b"/net/tcp/clone 5.6.7");
    assert_eq!(m.read(d, 0, 20).unwrap(), b".8!80\n");
    let last = b"/net/tcp/clone 1.1.1.1!80\n";
    assert_eq!(m.read(d, 0, 99).unwrap(), last);
    assert_eq!(m.read(d, 0, 99).unwrap(), b"");
}

/// Go asks `cs` for what it hands to `announce` too: every address, and any port.
#[test]
fn a_listener_asks_for_every_address() {
    let mut m = alone();
    let d = m.open("cs").unwrap();
    for (ask, line) in [
        ("tcp!*!8080", "/net/tcp/clone *!8080\n"),
        ("udp!*!0", "/net/udp/clone *!0\n"),
        ("tcp!127.0.0.1!0", "/net/tcp/clone 127.0.0.1!0\n"),
        ("tcp!0.0.0.0!http", "/net/tcp/clone 0.0.0.0!80\n"),
        ("tcp!127.0.0.1!", ""),
        ("tcp!127.0.0.1!65536", ""),
        ("tcp!::1!0", ""),
    ] {
        assert_eq!(m.write(d, 0, ask.as_bytes()), Ok(ask.len()));
        assert_eq!(m.read(d, 0, 99).unwrap(), line.as_bytes(), "{ask}");
        if let Some((_, at)) = line.trim().split_once(' ') {
            let proto = &ask[..3];
            let (n, _) = m.socket(proto).unwrap();
            m.verb(proto, n, &format!("announce {at}")).unwrap();
        }
    }
}

/// The empty answer says that there is no such name: a program remembers that. Everything
/// else that came to nothing is an error.
#[test]
fn no_such_name_is_not_nobody_knew() {
    assert_eq!(told(3, &[]), Ok(String::new()));
    assert_eq!(told(0, &[]), Ok(String::new()));
    assert_eq!(told(0, &[("b.test", Ok([1, 2, 3, 4]))]), Ok(String::new()));
    assert_eq!(told(0, &[("a.test", Err("b.test"))]), Ok(String::new()));
    for refused in [1, 2, 4, 5] {
        assert_eq!(told(refused, &[]), Err(p9::E_IO));
    }
    // A server may refuse with its header alone; "no error" without the question is no answer.
    for (code, end) in [
        (1, Some(Err(p9::E_IO))),
        (4, Some(Err(p9::E_IO))),
        (0, None),
    ] {
        let (mut m, far) = with_a_resolver();
        let d = m.open("dns").unwrap();
        assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
        let t = m.start_read(d, 0, 99);
        m.turn();
        m.nic.bring(header_alone(&questions(&far)[0], code));
        m.turn();
        assert_eq!(m.answer(t), end, "{code}");
    }
    // Cut off before any address; with one the rest is not missed.
    assert_eq!(told(0x200, &[]), Err(p9::E_IO));
    assert_eq!(told(0x200, &[("a.test", Err("b.test"))]), Err(p9::E_IO));
    let cut = told(0x200, &[("a.test", Ok([1, 2, 3, 4]))]);
    assert_eq!(cut.unwrap(), "1.2.3.4\n");

    // Nobody answers.
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    assert_eq!(m.write(d, 0, b"a.test a"), Ok(8));
    let t = m.start_read(d, 0, 99);
    m.turn();
    later(&mut m, 9);
    m.turn();
    assert!(m.answer(t).is_none());
    assert!(questions(&far).len() > 1);
    later(&mut m, 2);
    m.turn();
    assert_eq!(m.answer(t), Some(Err(p9::E_TIMEDOUT)));

    // There is nobody to ask, from the start or since the lease said so.
    let (mut none, _) = on_a_cable();
    m.net.reseed_resolver(None);
    for m in [&mut none, &mut m] {
        for (file, ask) in [("dns", "a.test"), ("cs", "tcp!a.test!80")] {
            let d = m.open(file).unwrap();
            assert_eq!(m.write(d, 0, ask.as_bytes()), Ok(ask.len()));
            assert_eq!(m.read(d, 0, 99), Err(p9::E_NETUNREACH));
            // What needs nobody is known all the same.
            let ask = ask.replace("a.test", "LocalHost");
            assert_eq!(m.write(d, 0, ask.as_bytes()), Ok(ask.len()));
            assert!(!m.read(d, 0, 99).unwrap().is_empty());
        }
    }

    // What is no name, or a kind of address this machine has not.
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    let long = "x".repeat(64) + ".test";
    for ask in [
        "a..test",
        &long,
        "a.test aaaa",
        "a.test IPv6",
        "",
        "::1",
        "2001:db8::1",
    ] {
        assert_eq!(m.write(d, 0, ask.as_bytes()), Ok(ask.len()));
        assert_eq!(m.read(d, 0, 99), Ok(Vec::new()), "{ask}");
    }
    // Of these netd knows nothing, and says so.
    for ask in ["a.test mx", "4.3.2.1.in-addr.arpa ptr", "localhost txt"] {
        assert_eq!(m.write(d, 0, ask.as_bytes()), Ok(ask.len()));
        assert_eq!(m.read(d, 0, 99), Err(p9::E_OPNOTSUPP), "{ask}");
    }
    assert_eq!(m.write(d, 0, b"\xff\xfe"), Ok(2));
    assert_eq!(m.read(d, 0, 99), Ok(Vec::new()));
    assert!(questions(&far).is_empty());
}

#[test]
fn an_alias_leads_to_its_target_wherever_that_stands() {
    let ip = [1, 2, 3, 4];
    let (a, b) = (("a.test", Err("b.test")), ("b.test", Err("c.test")));
    let c = ("c.test", Ok(ip));
    for order in [
        [a, b, c],
        [a, c, b],
        [b, a, c],
        [b, c, a],
        [c, a, b],
        [c, b, a],
    ] {
        assert_eq!(told(0, &order).unwrap(), "1.2.3.4\n");
    }
    let spelled = [("A.TEST", Err("Www.B.test")), ("www.b.TEST", Ok(ip))];
    assert_eq!(told(0, &spelled).unwrap(), "1.2.3.4\n");
    // A way that is given up says nothing of the name: round in a circle, or too long.
    let circle = [a, ("b.test", Err("a.test"))];
    assert_eq!(told(0, &circle), Err(p9::E_IO));
    let names: Vec<_> = (0..18).map(|i| format!("{i}.test")).collect();
    let way = |aliases: usize| {
        let mut all = vec![("a.test", Err(names[1].as_str()))];
        all.extend((1..aliases).map(|i| (names[i].as_str(), Err(names[i + 1].as_str()))));
        all.push((names[aliases].as_str(), Ok(ip)));
        told(0, &all)
    };
    assert_eq!(way(16).unwrap(), "1.2.3.4\n");
    assert_eq!(way(17), Err(p9::E_IO));
}

/// Who asked one server hears no other, whoever speaks from where, and a question takes no
/// other socket's datagrams.
#[test]
fn only_the_server_that_was_asked_may_answer() {
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 99);
    m.turn();
    let q = questions(&far).remove(0);
    // A conversation has the port that was drawn for the question.
    let (n, c) = m.socket("udp").unwrap();
    m.verb("udp", n, &format!("announce *!{}", q.0)).unwrap();
    let theirs = answer(&q, 0, &[("a.test", Ok([6, 6, 6, 6]))])[34..].to_vec();
    let mut told = 0;
    for (from, port, id) in [
        ([10, 0, 0, 77], 53u16, 0),
        ([10, 0, 0, 77], 5353, 0),
        ([10, 0, 0, 2], 5353, 0),
        ([10, 0, 0, 2], 53, 1),
    ] {
        for flags in [0, 3] {
            let mut b = theirs.clone();
            b[..2].copy_from_slice(&port.to_be_bytes());
            b[6..8].fill(0);
            b[8] ^= id;
            b[11] |= flags;
            m.nic.bring(packet(from, [10, 0, 0, 1], 17, b, 6));
            m.turn();
            told += 1;
            assert!(m.answer(t).is_none(), "{from:?} {port} {id} {flags}");
        }
    }
    assert_eq!(m.ready(c) & POLLIN, POLLIN);
    let mut heard = 0;
    while m.ready(c) & POLLIN != 0 {
        m.read(c, ASK, 999).unwrap();
        heard += 1;
    }
    assert_eq!(heard, told);
    m.nic.bring(answer(&q, 0, &[("a.test", Ok([1, 2, 3, 4]))]));
    m.turn();
    assert_eq!(m.answer(t).unwrap().unwrap()[4..], *b"1.2.3.4\n");
    assert_eq!(m.ready(c) & POLLIN, 0);
}

/// An answer that breaks off changes nothing: the question is still the same.
#[test]
fn half_an_answer_is_none() {
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 99);
    m.turn();
    let q = questions(&far).remove(0);
    let whole = answer(
        &q,
        0,
        &[("a.test", Err("b.test")), ("b.test", Ok([1, 2, 3, 4]))],
    );
    let mut part = whole[34..whole.len() - 5].to_vec();
    let len = (part.len() as u16).to_be_bytes();
    part[4..6].copy_from_slice(&len);
    part[6..8].fill(0);
    m.nic
        .bring(packet([10, 0, 0, 2], [10, 0, 0, 1], 17, part, 6));
    m.turn();
    assert!(m.answer(t).is_none());
    later(&mut m, 2);
    m.turn();
    assert_eq!(questions(&far), [q]);
    m.nic.bring(whole);
    m.turn();
    assert_eq!(m.answer(t).unwrap().unwrap()[4..], *b"1.2.3.4\n");

    // The server says that it broke off: that is the answer, with what came before.
    for (aliases, want) in [(true, Err(p9::E_IO)), (false, Ok(b"5.6.7.8\n".to_vec()))] {
        assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
        let t = m.start_read(d, 0, 99);
        m.turn();
        let q = questions(&far).remove(0);
        let first = if aliases {
            Err("b.test")
        } else {
            Ok([5, 6, 7, 8])
        };
        let last = if aliases { "b.test" } else { "a.test" };
        let whole = answer(&q, 0x200, &[("a.test", first), (last, Ok([1, 2, 3, 4]))]);
        let mut part = whole[34..whole.len() - 5].to_vec();
        let len = (part.len() as u16).to_be_bytes();
        part[4..6].copy_from_slice(&len);
        part[6..8].fill(0);
        m.nic
            .bring(packet([10, 0, 0, 2], [10, 0, 0, 1], 17, part, 6));
        m.turn();
        assert_eq!(m.answer(t).unwrap().map(|b| b[4..].to_vec()), want);
    }
}

/// A reader whom a signal took away comes back and reads the answer to the same question.
#[test]
fn a_reader_who_comes_back_gets_the_answer() {
    let (mut m, far) = with_a_resolver();
    let d = m.open("dns").unwrap();
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 99);
    m.turn();
    m.flush(t);
    let t = m.start_read(d, 0, 99);
    m.turn();
    assert!(m.answer(t).is_none());
    // One waits; the other is told so.
    assert_eq!(m.read(d, 0, 99), Err(p9::E_BUSY));
    let q = questions(&far);
    assert_eq!(q.len(), 1);
    m.nic
        .bring(answer(&q[0], 0, &[("a.test", Ok([1, 2, 3, 4]))]));
    m.turn();
    assert_eq!(m.answer(t).unwrap().unwrap()[4..], *b"1.2.3.4\n");

    // The answer may come while nobody reads, and nobody may be left to read it.
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 99);
    m.turn();
    m.flush(t);
    let q = questions(&far);
    m.nic
        .bring(answer(&q[0], 0, &[("a.test", Ok([5, 6, 7, 8]))]));
    m.turn();
    assert_eq!(m.read(d, 0, 99), Ok(b"5.6.7.8\n".to_vec()));
    assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
    let t = m.start_read(d, 0, 99);
    m.turn();
    m.flush(t);
    m.close(d);
    later(&mut m, 2);
    m.turn();
    assert_eq!(questions(&far).len(), 1); // the first; none is sent again
}

/// ChaCha20's key stream under the key of 32 ones, as OpenSSL makes it.
const STREAM: [&str; 6] = [
    "023f37203a2476c42566a61cc55c3ca875dbb4cc41c0deb789f8e7bf88183638",
    "1ecc3686b60ee3b84b6c7d321d70d5c06e9dac63a4d0a79d731b17c0d04d030d",
    "01274dd1ee5216c204fb698daea45b52e98b6f0fdd046dcc3a86bb079e36f024",
    "147e4b875d59a9ef432b8e45b04a98c4b19dc8c7475f5dce4259b4ca2dd67282",
    "b478b8702c1d2569fe52e5d7dbadec6223cd10fd4b504dabac7fff23a37363d1",
    "7a6be91ffe4a647d174bda477f2bbda5839c502d174ebc8d1d856f3651ad13d5",
];

/// What a question carries that a forged answer would have to guess comes from there.
#[test]
fn the_random_numbers_are_a_cipher_s() {
    let hex = STREAM.concat();
    let word = |i: usize| {
        let b: [u8; 4] = std::array::from_fn(|j| {
            let at = (i * 4 + j) * 2;
            u8::from_str_radix(&hex[at..at + 2], 16).unwrap()
        });
        let n = u32::from_le_bytes(b);
        (n ^ n >> 16) as u16
    };
    let (mut m, far) = with_a_resolver();
    let mut said = Vec::new();
    for _ in 0..20 {
        let d = m.open("dns").unwrap();
        assert_eq!(m.write(d, 0, b"a.test"), Ok(6));
        m.turn();
        let (port, message) = questions(&far).remove(0);
        said.extend([u16::from_be_bytes([message[0], message[1]]), port]);
        m.close(d);
    }
    // The stack may have used some before the first question.
    let from = (0..8).find(|&i| word(i) == said[0]).unwrap();
    let stream: Vec<_> = (from..from + 40).map(word).collect();
    assert_eq!(said, stream);
}

/// What is tested here is what netd is built with.
#[test]
fn netd_has_the_same_stack() {
    let stack = |toml: &'static str| {
        let at = toml.find("\nsmoltcp = {").unwrap();
        toml[at..].split("] }").next().unwrap()
    };
    let netd = include_str!("../../../../usr/netd/Cargo.toml");
    assert_eq!(stack(include_str!("../Cargo.toml")), stack(netd));
}
