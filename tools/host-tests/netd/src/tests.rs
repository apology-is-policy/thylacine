//! usr/netd/src/server.rs takes this file as its `tests` module: the self-tests netd runs
//! at every start, and what a network or a program could end it with, or keep it busy with.
use super::*;
use std::cell::RefCell;
use std::collections::VecDeque;

/// netd's tables and its end of a cable.
struct Machine {
    net: Net,
    nic: NicDevice,
}

/// Of a test that says what the time is.
fn machine(ip: [u8; 4], nic: NicDevice, base: Instant) -> Machine {
    let mut m = begun(ip[3], nic, base, false);
    m.net.ifc_set_static(ip, 24, None);
    m
}

/// As main.rs begins: without an address, with a DHCP client or with none.
fn begun(k: u8, mut nic: NicDevice, base: Instant, leases: bool) -> Machine {
    let mac = EthernetAddress([2, 0, 0, 0, 0, k]);
    let mut config = Config::new(HardwareAddress::Ethernet(mac));
    config.random_seed = 0x1000 + k as u64;
    let ts = SmolInstant::from_millis(base.elapsed().as_millis() as i64);
    let iface = Interface::new(config, &mut nic, ts);
    let ifc = IfConfig {
        mtu: 1500,
        ..IfConfig::empty()
    };
    let mut sockets = SocketSet::new(Vec::new());
    let client = leases.then(|| sockets.add(dhcpv4::Socket::new()));
    let mut net = Net::new(iface, sockets, base, ifc, client);
    net.enable_loopback();
    Machine { net, nic }
}

/// 10.0.0.1, and the other end of its cable.
fn on_a_cable() -> (Machine, NicDevice) {
    libthyla_rs::time::pass(0);
    let (near, far) = crate::cable();
    (machine([10, 0, 0, 1], near, Instant::now()), far)
}

/// 10.0.0.1 and 10.0.0.2 on one cable.
fn two() -> (Machine, Machine) {
    libthyla_rs::time::pass(0);
    let (a, b) = crate::cable();
    let base = Instant::now();
    let (a, b) = [(1, a), (2, b)]
        .map(|(k, nic)| machine([10, 0, 0, k], nic, base))
        .into();
    (a, b)
}

/// `secs` go by, and nothing is looked at meanwhile.
fn later(m: &mut Machine, secs: u64) {
    m.net.base = m.net.base.earlier(secs);
}

impl Machine {
    /// The loop in usr/netd/src/main.rs, once, and what it made leaves.
    fn turn(&mut self) {
        self.net.poll(&mut self.nic);
        self.net.poll_dhcp();
        self.net.poll(&mut self.nic);
    }

    fn tcp(&self, n: u32) -> &tcp::Socket<'static> {
        let h = self.net.slot_socket(n).unwrap();
        self.net.set_ref(n).get(h)
    }

    /// A conversation as an open of `clone` leaves it.
    fn clone(&mut self, proto: u64) -> u32 {
        let n = match proto {
            PROTO_TCP => self.net.tcp_clone(),
            PROTO_UDP => self.net.udp_clone(),
            _ => self.net.icmp_clone(),
        };
        self.net.slot_ref(n.unwrap());
        n.unwrap()
    }

    /// Port 80 of this machine answers calls.
    fn listen(&mut self) -> u32 {
        let n = self.clone(PROTO_TCP);
        self.net.ctl_announce(n, 80.into()).unwrap();
        n
    }

    /// The call that `ln` has.
    fn accept(&mut self, ln: u32) -> Option<u32> {
        if !accept_ready(self.tcp(ln)) {
            return None;
        }
        let n = self.net.accept_swap(ln).unwrap();
        self.net.slot_ref(n);
        Some(n)
    }

    fn dial(&mut self, ip: [u8; 4], port: u16) -> u32 {
        let n = self.clone(PROTO_TCP);
        self.net.tcp_connect(n, ip, port).unwrap();
        self.turn();
        n
    }

    fn read(&mut self, n: u32) -> Vec<u8> {
        let mut b = vec![0; 70_000];
        let k = self.net.data_recv(n, &mut b);
        b.truncate(k);
        b
    }
}

fn pattern(n: usize) -> Vec<u8> {
    (0..n).map(|i| (i * 7 + (i >> 8)) as u8).collect()
}

#[test]
fn self_tests() {
    let base = Instant::now();
    assert!(loopback_e2e(base).all_ok());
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

/// A frame from `ip` to 10.0.0.1, of this type.
fn frame(ip: [u8; 4], kind: [u8; 2], body: &[u8]) -> Vec<u8> {
    let mut f = vec![2, 0, 0, 0, 0, 1, 2, 0, 1, ip[1], ip[2], ip[3]];
    f.extend(kind);
    f.extend(body);
    f
}

/// Its answer to an ARP request.
fn arp_reply(ip: [u8; 4]) -> Vec<u8> {
    let mut b = vec![0, 1, 8, 0, 6, 4, 0, 2, 2, 0, 1, ip[1], ip[2], ip[3]];
    b.extend(ip);
    b.extend([2, 0, 0, 0, 0, 1, 10, 0, 0, 1]);
    frame(ip, [8, 6], &b)
}

/// Who is asked for in `f` answers the one who asks.
fn arp_answer(f: &[u8]) -> Vec<u8> {
    let mut a = arp_reply(f[38..42].try_into().unwrap());
    a[38..42].copy_from_slice(&f[28..32]);
    a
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
fn called_by_hand(m: &mut Machine, far: &NicDevice, ln: u32, ip: [u8; 4], seq: u32) -> (u32, u32) {
    far.lose();
    m.nic.bring(arp_reply(ip));
    let mut syn = Seg::new(ip, seq, 0, SYN);
    syn.options = vec![4, 2, 1, 1, 3, 3, 0, 1]; // SACK and a window scale are understood
    m.nic.bring(syn.frame());
    m.turn();
    let ours = segments(far).last().unwrap().0;
    let ack = Seg::new(ip, seq.wrapping_add(1), ours.wrapping_add(1), ACK);
    m.nic.bring(ack.frame());
    m.turn();
    far.lose();
    (m.accept(ln).unwrap(), ours)
}

#[test]
fn only_a_machines_address_goes_onto_the_interface() {
    let (mut m, _far) = on_a_cable();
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
        assert_eq!(m.net.ipifc_ctl(bad.as_bytes()), Err(()), "{bad}");
        assert_eq!(m.net.ifc.addr, [10, 0, 0, 1], "{bad}");
    }
    // The first and the last of 256 are two machines like any other on a network of 512, on
    // one of two, and beyond this one.
    for good in [
        "add 10.0.1.0 23",
        "add 10.0.0.255 23",
        "add 10.0.0.0 31 10.0.0.1",
        "add 10.0.0.255 32",
        "add 10.0.0.7 24 10.0.1.255",
    ] {
        assert_eq!(m.net.ipifc_ctl(good.as_bytes()), Ok(()), "{good}");
    }
    assert_eq!(m.net.ipifc_ctl(b"add 10.0.0.7 24 10.0.0.2"), Ok(()));
    assert_eq!(
        (m.net.ifc.addr, m.net.ifc.gw),
        ([10, 0, 0, 7], Some([10, 0, 0, 2]))
    );
}

#[test]
fn a_caller_without_an_address_is_no_caller() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    m.nic.bring(Seg::new([0; 4], 7, 0, SYN).frame());
    m.turn();
    assert_eq!((m.tcp(ln).state(), far.waiting()), (tcp::State::Listen, 0));
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 7);
}

/// The buffer has room the window does not tell: that is counted in units of two bytes, and
/// not told anew after each read.
#[test]
fn more_than_the_window_that_was_told_is_taken() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    let mut at = 7;
    // Data, time for a late acknowledgment, and the window that one tells.
    let mut send = |m: &mut Machine, many: &[usize]| {
        for &k in many {
            let mut s = Seg::new(peer, at, ours + 1, ACK);
            s.data = vec![b'x'; k];
            at += k as u32;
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
    assert_eq!((send(&mut m, &[1001]), m.tcp(n).recv_queue()), (0, 65536));
    // A byte into a window that is closed, as some probe it, once a byte was read.
    assert_eq!(m.net.data_recv(n, &mut [0]), 1);
    assert_eq!((send(&mut m, &[1]), m.tcp(n).recv_queue()), (0, 65536));
    assert_eq!(m.read(n).len(), 65536);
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
    // What we write, whether the peer's end comes before it, whether the last descriptor goes
    // or it is hung up, and up to where the peer has it: the segment after that was lost.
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
        let ln = m.listen();
        let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
        if first {
            m.nic.bring(Seg::new(peer, 7, ours + 1, ACK | FIN).frame());
            m.turn();
        }
        assert_eq!(m.net.data_put(n, what), Ok(what.len()));
        m.turn();
        match closed {
            Some(true) => m.net.slot_unref(n),
            Some(false) => m.net.ctl_hangup(n),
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
        // Its own timer brings it.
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

/// The peer lacks one segment and tells so three times: that one goes again, and none of
/// those after it, which the peer has.
#[test]
fn what_is_not_lost_is_not_sent_again() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    let all = pattern(10 * 536);
    assert_eq!(m.net.data_put(n, &all), Ok(all.len()));
    m.turn();
    assert_eq!(carried(&far).len(), 10);
    far.lose();
    let next = ours + 1 + 536;
    for _ in 0..4 {
        m.nic.bring(Seg::new(peer, 7, next, ACK).frame());
    }
    m.turn();
    assert_eq!(carried(&far), [(next, all[536..1072].to_vec(), false)]);
}

/// Three duplicate acknowledgments ask for a segment again while the card has no room: it
/// leaves when there is, and no other does.
#[test]
fn what_found_no_room_leaves_when_there_is() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.net.data_put(n, &pattern(4 * 536)), Ok(4 * 536));
    m.net.poll(&mut m.nic);
    assert_eq!(carried(&far).len(), 4);
    far.lose();
    m.nic.room = 0;
    (0..3).for_each(|_| m.nic.bring(Seg::new(peer, 7, ours + 1, ACK).frame()));
    m.net.poll(&mut m.nic);
    assert_eq!(far.waiting(), 0);
    m.nic.room = 9;
    m.net.poll(&mut m.nic);
    assert_eq!(carried(&far), [(ours + 1, pattern(536), false)]);
}

/// Send `all` bytes from one machine to another `ms` milliseconds away. The bytes of data that
/// left, and the milliseconds it took. The card takes `room` frames at a time and the line
/// `rate` a millisecond; it loses those that `loses` says, by their number. `half` for a
/// receiver that has hung up before.
fn send_far(
    all: usize,
    room: usize,
    (ms, rate): (u64, u64),
    half: bool,
    loses: impl Fn(usize) -> bool,
) -> (usize, u64) {
    let (mut a, mut b) = two();
    let ln = b.listen();
    let from = a.dial([10, 0, 0, 2], 80);
    for _ in 0..3 {
        b.turn();
        a.turn();
    }
    let to = b.accept(ln).unwrap();
    a.nic.room = room;
    if half {
        b.net.ctl_hangup(to);
        b.turn();
        a.turn();
        assert_eq!(a.tcp(from).state(), tcp::State::CloseWait);
    }
    // What is on its way to each of them, and when it is there.
    let (mut to_a, mut to_b) = (VecDeque::new(), VecDeque::new());
    let (mut now, mut put, mut got, mut sent, mut frames) = (0, 0, 0, 0, 0);
    // When the line has sent the last of them, in parts of a frame's time.
    let mut line = 0;
    let due = |line: &mut VecDeque<(u64, Vec<u8>)>, m: &Machine, now| {
        while line.front().is_some_and(|(t, _)| *t <= now) {
            m.nic.bring(line.pop_front().unwrap().1);
        }
    };
    while got < all {
        assert!(now < 10_000, "{got} of {all} came");
        now += 1;
        libthyla_rs::time::pass(1);
        due(&mut to_a, &a, now);
        while put < all {
            match a
                .net
                .data_put(from, &vec![7; (all - put).min(32000)])
                .unwrap()
            {
                0 => break,
                k => put += k,
            }
        }
        a.turn();
        for f in b.nic.rx.take() {
            // What a segment carries, if it is one.
            let head = 34 + 4 * (f[46..].first().map_or(0, |b| b >> 4) as usize);
            if f[12..14] == [8, 0] && f.len() > head {
                frames += 1;
                sent += f.len() - head;
                if loses(frames) {
                    continue;
                }
            }
            line = line.max(now * rate) + 1;
            to_b.push_back((line / rate + ms, f));
        }
        due(&mut to_b, &b, now);
        b.turn();
        got += b.read(to).len();
        b.turn();
        to_a.extend(a.nic.rx.take().into_iter().map(|f| (now + ms, f)));
    }
    (sent, now)
}

/// Nothing is sent twice that came, over any distance, and a lost segment costs little more
/// than itself; also to a peer that has sent its end, as one does that has asked for something
/// and reads until ours.
#[test]
fn a_long_answer_is_sent_once() {
    let all = 256 << 10;
    for (half, room) in [(false, 1000), (true, 1000), (false, 3)] {
        assert_eq!(send_far(all, room, (50, 8), half, |_| false).0, all);
        let clean = send_far(all, room, (5, 8), half, |_| false);
        assert_eq!(clean.0, all);
        for lost in [60, 101] {
            let lossy = send_far(all, room, (5, 8), half, |n| n == lost);
            assert!(lossy.0 <= all + 4 * 1460, "{} for {all}", lossy.0);
            assert!(lossy.1 <= clean.1 + 50, "{clean:?} {lossy:?}");
        }
    }
    // It goes on for longer than the timer of its first byte would run.
    let long = send_far(4 * all, 1000, (50, 8), false, |_| false);
    assert!(long.0 == 4 * all && long.1 > 1500, "{long:?}");
}

/// The card takes two frames at a time, and two programs always have one more: a third one's
/// leaves too.
#[test]
fn a_full_card_gives_everyone_a_turn() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    let all = [5001, 5002, 5003].map(|port| {
        let n = m.clone(PROTO_UDP);
        m.net.udp_connect(n, [10, 0, 0, 2], port).unwrap();
        n
    });
    m.nic.room = 2;
    for n in [all[0], all[1]].repeat(UDP_META_SLOTS) {
        assert_eq!(m.net.data_send(n, b"x"), 1);
    }
    assert_eq!(m.net.data_send(all[2], b"x"), 1);
    let mut to = Vec::new();
    for _ in 0..3 {
        to.extend(far.rx.take().iter().map(|f| [f[36], f[37]]));
        m.net.poll(&mut m.nic);
    }
    assert!(to.contains(&5003u16.to_be_bytes()), "{to:?}");
}

/// The round trip of an answer that comes a month late: of one that was never awaited, for
/// the caller hung up before it was heard, and of what the machine slept over.
#[test]
fn a_clock_that_was_left_running_ends_nobody() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let month = 26 * 86400;
    for round in 0..4 {
        let gone = [10, 0, 0, 10 + round];
        far.lose();
        m.nic.bring(arp_reply(gone));
        m.nic.bring(Seg::new(gone, 7, 0, SYN).frame());
        m.turn();
        let ours = segments(&far).last().unwrap().0;
        m.nic
            .bring(Seg::new(gone, 8, ours.wrapping_add(1), RST | ACK).frame());
        m.turn();
        assert_eq!(m.tcp(ln).state(), tcp::State::Listen);
        for _ in 0..4 {
            later(&mut m, month / 4);
            m.turn();
        }
        // Nor does the next one wait for what is lost as if the network were that slow.
        let peer = [10, 0, 0, 60 + round];
        let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 7);
        let at = |k: u32| ours.wrapping_add(k);
        assert_eq!(m.net.data_put(n, b"hi"), Ok(2));
        m.turn();
        far.lose();
        later(&mut m, 2);
        m.turn();
        assert_eq!(carried(&far), [(at(1), b"hi".to_vec(), false)]);
        // The machine sleeps for a month before the answer is looked at.
        for (said, answered) in [(&b"ho"[..], at(3)), (b"", at(5))] {
            later(&mut m, month);
            m.nic.bring(Seg::new(peer, 8, answered, ACK).frame());
            m.turn();
            assert_eq!(m.tcp(n).send_queue(), 0);
            assert_eq!(m.net.data_put(n, said), Ok(said.len()));
            m.turn();
        }
        m.net.slot_unref(n);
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

/// The next look is when the stack has something to do, but not over and over, and not never; and
/// soon when somebody waits.
#[test]
fn a_look_is_neither_too_soon_nor_too_late() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let (n, ours) = called_by_hand(&mut m, &far, ln, [10, 0, 0, 3], 7);
    let rests = |m: &mut Machine| [true, false].map(|p| m.net.rest_ms(p));
    assert_eq!(rests(&mut m), [ACTIVE_POLL_MAX_MS, IDLE_POLL_MAX_MS]);
    // An answer is due in a moment.
    let mut data = Seg::new([10, 0, 0, 3], 8, ours.wrapping_add(1), ACK);
    data.data = b"x".to_vec();
    m.nic.bring(data.frame());
    m.turn();
    assert!((3..50).contains(&m.net.poll_delay_ms().unwrap()));
    assert_eq!(rests(&mut m), [ACTIVE_POLL_MAX_MS, IDLE_POLL_MIN_MS]);
    libthyla_rs::time::pass(20);
    assert_eq!(m.net.poll_delay_ms(), Some(0));
    assert_eq!(rests(&mut m), [1, IDLE_POLL_MIN_MS]);
    assert_eq!(m.read(n), b"x");
}

/// What the card has no room for, or is more than one pass sends, is no reason to sleep.
#[test]
fn what_is_left_to_send_is_told() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let (n, _) = called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 6);
    let many = EGRESS_STEPS + 8;
    assert_eq!(m.net.data_put(n, &pattern(many * 536)), Ok(many * 536));
    m.net.poll(&mut m.nic);
    assert_eq!((carried(&far).len(), m.net.behind), (EGRESS_STEPS, true));
    m.net.poll(&mut m.nic);
    assert_eq!((carried(&far).len(), m.net.behind), (many, false));
}

#[test]
fn a_count_that_is_full_stays_full() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let full = (u32::MAX, u32::MAX, u32::MAX);
    (m.net.tcp_opened, m.net.udp_opened, m.net.icmp_opened) = full;
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 2], 6);
    for proto in [PROTO_TCP, PROTO_UDP, PROTO_ICMP] {
        m.clone(proto);
    }
    assert_eq!(
        (m.net.tcp_opened, m.net.udp_opened, m.net.icmp_opened),
        full
    );
}

/// Through the ring of a mapped conversation there comes more in one piece than a checksum
/// adds up. A datagram goes whole or not at all, and who sent one that cannot go is told.
#[test]
fn a_datagram_goes_whole_or_is_refused() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    let echo = m.clone(PROTO_ICMP);
    m.net.icmp_connect(echo, [10, 0, 0, 2]).unwrap();
    let dgram = m.clone(PROTO_UDP);
    m.net.udp_connect(dgram, [10, 0, 0, 2], 9).unwrap();
    let link = 1500 - IP_HDR - 8;
    for n in [echo, dgram] {
        for size in [200_000, 4097, link + 1] {
            let sent = m.net.data_put(n, &vec![0xff; size]);
            assert_eq!(sent, Err(p9::E_INVAL), "{size}");
            m.turn();
            assert_eq!(far.lose(), 0, "{size}");
        }
        // The refusal is that one's alone.
        assert_eq!(m.net.slot_err(n), None);
        for size in [link, 5] {
            assert_eq!(m.net.data_put(n, &vec![0xff; size]), Ok(size));
            m.turn();
            let sent: Vec<usize> = far.rx.take().iter().map(|f| f.len()).collect();
            assert_eq!(sent, [14 + IP_HDR + 8 + size]);
        }
    }
    // Loopback has no link, only buffers.
    let echo = m.clone(PROTO_ICMP);
    m.net.icmp_connect(echo, [127, 0, 0, 1]).unwrap();
    let dgram = m.clone(PROTO_UDP);
    m.net.udp_connect(dgram, [127, 0, 0, 1], 9).unwrap();
    for (n, most) in [(echo, ICMP_TX_BUF - ICMP_HDR), (dgram, UDP_TX_BUF)] {
        assert_eq!(m.net.data_put(n, &vec![1; most + 1]), Err(p9::E_INVAL));
        assert_eq!(m.net.data_put(n, &vec![1; most]), Ok(most));
        m.turn();
    }
    let mut b = [0; 4096];
    // Its own request comes first, and is no answer.
    let got = [(); 2].map(|_| m.net.data_recv(echo, &mut b));
    assert_eq!(got, [0, ICMP_TX_BUF - ICMP_HDR]);
}

/// A peer without room tells of its room once, and that packet is lost: it is asked again, for
/// as long as something waits for it and no longer.
#[test]
fn a_lost_word_of_room_is_asked_for() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 7);
    assert_eq!(m.net.data_put(n, b"hi"), Ok(2));
    m.turn();
    let word = |window: u16, ack: u32| {
        let mut s = Seg::new(peer, 8, ours + ack, ACK);
        s.window = window;
        s.frame()
    };
    m.nic.bring(word(0, 3));
    m.turn();
    assert_eq!(m.net.data_put(n, b"more"), Ok(4));
    m.turn();
    far.lose();
    for _ in 0..5 {
        later(&mut m, 11);
        m.turn();
        assert!(carried(&far).iter().all(|c| c.1 != b"more"));
        assert!(far.lose() >= 1, "nobody asks");
        m.nic.bring(word(0, 3));
        m.turn();
        far.lose();
    }
    later(&mut m, 11);
    m.turn();
    far.lose();
    m.nic.bring(word(1000, 3));
    m.turn();
    assert!(carried(&far).iter().any(|c| c.1 == b"more"));
    m.nic.bring(word(1000, 7));
    m.turn();
    far.lose();
    for _ in 0..5 {
        later(&mut m, 11);
        m.turn();
        assert_eq!(far.lose(), 0, "nothing is owed");
    }
}

/// The same after the last descriptor went, while the rest and the end wait to leave.
#[test]
fn what_is_left_behind_is_asked_about() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 7);
    let word = |window: u16, ack: u32| {
        let mut s = Seg::new(peer, 8, ours + ack, ACK);
        s.window = window;
        s.frame()
    };
    m.nic.bring(word(0, 1));
    m.turn();
    assert_eq!(m.net.data_put(n, b"more"), Ok(4));
    m.net.slot_unref(n);
    m.turn();
    far.lose();
    later(&mut m, 11);
    m.turn();
    assert!(far.lose() >= 1, "nobody asks");
    m.nic.bring(word(1000, 1));
    m.turn();
    assert_eq!(carried(&far), [(ours + 1, b"more".to_vec(), true)]);
    // Its end without an answer is sent again, and then there is nothing to ask.
    far.lose();
    m.nic.bring(word(1000, 5));
    m.turn();
    later(&mut m, 3);
    m.turn();
    assert_eq!(carried(&far), [(ours + 5, vec![], true)]);
    m.nic.bring(word(1000, 6));
    m.turn();
    far.lose();
    later(&mut m, 11);
    m.turn();
    assert_eq!((far.lose(), m.net.retired.len()), (0, 1));
}

/// A window that closes over half of what was sent is asked about again and again. What asks
/// may not stand for a byte the peer lacks.
#[test]
fn a_question_is_no_byte_of_the_stream() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.net.data_put(n, &pattern(32000)), Ok(32000));
    m.net.poll(&mut m.nic);
    let went = far.lose() as u32;
    assert!((1..32000 / 536).contains(&went));
    let shut = |window: u16| {
        let mut s = Seg::new(peer, 7, ours + 1, ACK);
        s.window = window;
        s.frame()
    };
    m.nic.bring(shut(0));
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
    m.nic.bring(shut(1000));
    m.turn();
    let all = carried(&far);
    assert_eq!((all[0].0, &all[0].1[..]), (ours + 1, &pattern(536)[..]));
}

/// What a full card held up is looked at again soon, not when the next timer is due.
#[test]
fn a_full_card_is_looked_at_again_soon() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    far.lose();
    assert_eq!(m.net.hurry_ms(), None);
    let n = m.clone(PROTO_UDP);
    m.net.udp_connect(n, [10, 0, 0, 2], 9).unwrap();
    m.nic.room = 2;
    for _ in 0..5 {
        assert_eq!(m.net.data_put(n, b"x"), Ok(1));
    }
    for left in [3, 1] {
        m.net.poll(&mut m.nic);
        assert_eq!(far.lose(), 2, "{left} left");
        assert_eq!(m.net.hurry_ms(), Some(CARD_FULL_MS));
    }
    m.net.poll(&mut m.nic);
    assert_eq!((far.lose(), m.net.hurry_ms()), (1, None));

    // One that takes nothing more is asked less and less often, as time goes by and not as
    // often as somebody looks; and who waits for something else is not looked at less often
    // for it.
    m.nic.room = 0;
    assert_eq!(m.net.data_put(n, b"x"), Ok(1));
    let mut waits = vec![];
    for _ in 0..9 {
        for _ in 0..3 {
            m.net.poll(&mut m.nic);
        }
        let wait = m.net.hurry_ms().unwrap();
        assert_eq!(m.net.rest_ms(false), wait);
        assert!((1..=ACTIVE_POLL_MAX_MS).contains(&m.net.rest_ms(true)));
        waits.push(wait);
        libthyla_rs::time::pass(wait);
    }
    assert_eq!(waits, [1, 1, 2, 4, 8, 16, 32, 50, 50]);
    // One that goes on is asked again soon.
    assert_eq!(m.net.data_put(n, b"x"), Ok(1));
    m.nic.room = 1;
    m.net.poll(&mut m.nic);
    assert_eq!((far.lose(), m.net.hurry_ms()), (1, Some(CARD_FULL_MS)));
    libthyla_rs::time::pass(10);
    assert_eq!(m.net.rest_ms(true), 1);
    // Full with nothing to send is no reason to look.
    m.net.poll(&mut m.nic);
    assert_eq!(
        (m.nic.transmit(m.net.now()).is_none(), m.net.hurry_ms()),
        (true, None)
    );
    far.lose();

    // Room that comes after the refusal does not hide it.
    assert_eq!(m.net.data_put(n, b"x"), Ok(1));
    let mut card = Fickle {
        nic: m.nic,
        takes: 0,
        refuses: 1,
    };
    m.net.poll(&mut card);
    assert_eq!((far.lose(), m.net.hurry_ms()), (0, Some(CARD_FULL_MS)));
    m.net.poll(&mut card);
    assert_eq!((far.lose(), m.net.hurry_ms()), (1, None));
    // Nor is one made good in the same pass a reason to look again.
    let other = m.net.udp_clone().unwrap();
    m.net.slot_ref(other);
    m.net.udp_connect(other, [10, 0, 0, 2], 9).unwrap();
    for n in [n, other] {
        assert_eq!(m.net.data_put(n, b"x"), Ok(1));
    }
    card.nic.room = usize::MAX;
    (card.takes, card.refuses) = (1, 1);
    m.net.poll(&mut card);
    assert_eq!((card.refuses, far.lose(), m.net.hurry_ms()), (0, 2, None));
}

/// A card that takes so many packets, refuses so many and then has room.
struct Fickle {
    nic: NicDevice,
    takes: usize,
    refuses: usize,
}

impl Device for Fickle {
    type RxToken<'a> = crate::Rx;
    type TxToken<'a> = crate::Tx;

    fn receive(&mut self, now: SmolInstant) -> Option<(crate::Rx, crate::Tx)> {
        self.nic.receive(now)
    }

    fn transmit(&mut self, now: SmolInstant) -> Option<crate::Tx> {
        if self.takes > 0 {
            self.takes -= 1;
        } else if self.refuses > 0 {
            self.refuses -= 1;
            return None;
        }
        self.nic.transmit(now)
    }

    fn capabilities(&self) -> smoltcp::phy::DeviceCapabilities {
        self.nic.capabilities()
    }
}

/// One packet is no reason to hear nobody else: neither a caller's that is not there, nor one
/// after the other's.
#[test]
fn a_caller_that_falls_silent_is_given_up() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    for k in 0..3 {
        let gone = [10, 0, 0, 10 + k];
        m.nic.bring(arp_reply(gone));
        m.nic.bring(Seg::new(gone, 7, 0, SYN).frame());
        m.turn();
        m.net.sweep_stale_connects();
        assert_eq!(m.tcp(ln).state(), tcp::State::SynReceived);
        // One that is only slow is waited for.
        later(&mut m, 4);
        m.net.sweep_stale_connects();
        m.turn();
        assert_eq!(m.tcp(ln).state(), tcp::State::SynReceived);
        later(&mut m, 2);
        m.net.sweep_stale_connects();
        assert_eq!(m.tcp(ln).state(), tcp::State::Listen);
    }
    // Nor is the time of one held against the next, though nobody looked between the two.
    let (gone, peer) = ([10, 0, 0, 20], [10, 0, 0, 3]);
    m.nic.bring(arp_reply(gone));
    m.nic.bring(arp_reply(peer));
    m.nic.bring(Seg::new(gone, 7, 0, SYN).frame());
    m.turn();
    m.net.sweep_stale_connects();
    let theirs = segments(&far).last().unwrap().0;
    later(&mut m, 4);
    m.nic
        .bring(Seg::new(gone, 8, theirs.wrapping_add(1), RST).frame());
    m.nic.bring(Seg::new(peer, 7, 0, SYN).frame());
    m.turn();
    m.net.sweep_stale_connects();
    later(&mut m, 4);
    m.net.sweep_stale_connects();
    let from = m.tcp(ln).remote_endpoint().map(endpoint_octets);
    assert_eq!(from.map(|f| f.0), Some(peer));
    later(&mut m, 2);
    m.net.sweep_stale_connects();
    assert_eq!(m.tcp(ln).state(), tcp::State::Listen);
    // The same machine that calls again at once has its five seconds too.
    m.nic.bring(Seg::new(peer, 7, 0, SYN).frame());
    m.turn();
    m.net.sweep_stale_connects();
    assert_eq!(m.tcp(ln).state(), tcp::State::SynReceived);

    // A call that waits to be taken is not half done, however long it waits.
    m.net.sweep_stale_connects();
    let ours = segments(&far).last().unwrap().0;
    later(&mut m, 4);
    m.net.sweep_stale_connects();
    m.nic
        .bring(Seg::new(peer, 8, ours.wrapping_add(1), ACK).frame());
    m.turn();
    for _ in 0..3 {
        later(&mut m, 60);
        m.net.sweep_stale_connects();
        m.turn();
    }
    let n = m.accept(ln).unwrap();
    assert_eq!(m.tcp(n).state(), tcp::State::Established);
}

/// A call that is reset before anybody takes it leaves the port to the next caller.
#[test]
fn a_call_that_is_reset_ends_no_listener() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    // The two come together, or the call has waited a while.
    for (k, waited) in [(10, false), (11, true)] {
        let gone = [10, 0, 0, k];
        m.nic.bring(arp_reply(gone));
        m.nic.bring(Seg::new(gone, 7, 0, SYN).frame());
        m.turn();
        m.net.sweep_stale_connects();
        let ours = segments(&far).last().unwrap().0.wrapping_add(1);
        m.nic.bring(Seg::new(gone, 8, ours, ACK).frame());
        if waited {
            m.turn();
            m.net.sweep_stale_connects();
            assert_eq!(m.tcp(ln).state(), tcp::State::Established);
        }
        m.nic.bring(Seg::new(gone, 8, ours, RST).frame());
        m.turn();
        assert_eq!(m.tcp(ln).state(), tcp::State::Closed);
        m.net.sweep_stale_connects();
        assert_eq!(m.accept(ln), None);
        let (n, _) = called_by_hand(&mut m, &far, ln, [10, 0, 0, k + 10], 7);
        assert_eq!(m.tcp(n).state(), tcp::State::Established);
    }
    // One that was hung up stays so.
    m.net.ctl_hangup(ln);
    m.turn();
    m.net.sweep_stale_connects();
    assert_eq!(m.tcp(ln).state(), tcp::State::Closed);

    // And one that dials instead is no listener any more, whatever becomes of its call.
    let ln = m.listen();
    m.nic.bring(Seg::new([10, 0, 0, 10], 7, 0, SYN).frame());
    m.turn();
    let ours = segments(&far).last().unwrap().0.wrapping_add(1);
    m.nic.bring(Seg::new([10, 0, 0, 10], 8, ours, ACK).frame());
    m.nic.bring(Seg::new([10, 0, 0, 10], 8, ours, RST).frame());
    m.turn();
    m.net.tcp_connect(ln, [10, 0, 0, 10], 81).unwrap();
    m.net.sweep_stale_connects();
    assert_eq!(m.tcp(ln).state(), tcp::State::SynSent);
    let h = m.net.slot_socket(ln).unwrap();
    m.net.set_mut(ln).get_mut::<tcp::Socket>(h).abort();
    m.net.sweep_stale_connects();
    assert_eq!(m.tcp(ln).state(), tcp::State::Closed);
    assert!(m.net.slots[ln as usize].dial == Dial::Refused);
}

/// What a conversation is told next decides whether it is on the card or on the loopback, and one
/// that is in use is not taken from where it is.
#[test]
fn a_conversation_goes_where_it_is_told() {
    let (mut m, far) = on_a_cable();
    // Whatever goes out on the card, and is for nobody there, is seen here.
    m.net.ifc_set_static([10, 0, 0, 1], 24, Some([10, 0, 0, 3]));
    let home = [127, 0, 0, 1];
    let at_home = IpListenEndpoint::from((IpAddress::v4(127, 0, 0, 1), 80));
    let ln = m.listen();
    assert_eq!(m.net.ctl_announce(ln, at_home), Err(()));
    assert_eq!(m.net.slots[ln as usize].err, Some("announce rejected"));
    assert_eq!(m.net.tcp_connect(ln, home, 80), Err(()));
    assert_eq!(m.net.slots[ln as usize].err, Some("connect rejected"));
    assert!(!m.net.slot_on_lo(ln));
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 3], 7);

    let n = m.clone(PROTO_TCP);
    m.net.ctl_announce(n, at_home).unwrap();
    assert!(m.net.slot_on_lo(n));
    assert_eq!(m.net.ctl_announce(n, 81.into()), Err(()));
    assert_eq!(m.net.tcp_connect(n, [10, 0, 0, 3], 80), Err(()));
    let here = m.dial(home, 80);
    for _ in 0..3 {
        m.turn();
    }
    assert_eq!(m.tcp(here).state(), tcp::State::Established);
    let taken = m.accept(n).unwrap();
    m.net.ctl_hangup(n);
    far.lose();
    m.net.tcp_connect(n, [10, 0, 0, 3], 80).unwrap();
    m.turn();
    assert_eq!(segments(&far).len(), 1);
    assert!(!m.net.slot_on_lo(n) && m.net.slot_on_lo(taken));
    m.net.ctl_hangup(n);
    m.turn();
    m.net.ctl_announce(n, 81.into()).unwrap();
    m.net.ctl_hangup(n);
    m.net.ctl_announce(n, at_home).unwrap();
    m.net.ctl_hangup(n);
    m.net.ctl_announce(n, 81.into()).unwrap();
    assert!(!m.net.slot_on_lo(n));

    // A datagram goes where the last address says, and only there; its answer comes back.
    for proto in [PROTO_UDP, PROTO_ICMP] {
        let n = m.clone(proto);
        let mut ports = vec![];
        for (ip, lo) in [(home, true), ([10, 0, 0, 3], false), (home, true)] {
            m.net.ctl_connect(n, ip, 9).unwrap();
            assert_eq!(m.net.slot_on_lo(n), lo);
            let (from, port) = m.net.slots[n as usize].local.unwrap();
            assert_eq!(from, if lo { home } else { [10, 0, 0, 1] });
            ports.push(port);
            far.lose();
            assert_eq!(m.net.data_put(n, b"echo"), Ok(4));
            m.turn();
            assert_eq!(far.waiting(), !lo as usize, "{ip:?}");
            if let (Some(f), PROTO_UDP) = (far.rx.take().pop_back(), proto) {
                assert_eq!(f[34..36], port.to_be_bytes());
            }
            if lo && proto == PROTO_ICMP {
                for _ in 0..3 {
                    m.turn();
                }
                // Its own request comes first, and is no answer.
                assert_eq!([(); 2].map(|_| m.read(n)), [&b""[..], b"echo"], "{ip:?}");
            }
        }
        // Nor does one that waits to go follow it to the other side.
        assert_eq!(m.net.data_put(n, b"echo"), Ok(4));
        m.net.ctl_connect(n, [10, 0, 0, 3], 9).unwrap();
        m.turn();
        assert_eq!(far.lose(), 0);
        assert!(ports.iter().all(|&p| p == ports[0]), "{ports:?}");
    }
    // Two that are under way have two ports.
    let ports = [(); 2].map(|_| {
        let n = m.clone(PROTO_UDP);
        m.net.ctl_connect(n, [10, 0, 0, 3], 9).unwrap();
        m.net.slots[n as usize].local.unwrap().1
    });
    assert_ne!(ports[0], ports[1]);
}

/// Who announced once and then dials does so as anybody: the dial ends in its time.
#[test]
fn a_dial_after_an_announce_has_its_end() {
    let (mut m, _far) = on_a_cable();
    let n = m.listen();
    m.net.ctl_hangup(n);
    m.turn();
    m.net.tcp_connect(n, [10, 0, 0, 9], 80).unwrap();
    for (secs, waits) in [(14, true), (2, false)] {
        later(&mut m, secs);
        m.turn();
        m.net.sweep_stale_connects();
        let state = m.net.tcp_connect_state(n);
        assert_eq!(matches!(state, ConnectState::Pending), waits, "{secs}");
    }
    assert_eq!(m.net.slots[n as usize].err, Some("connect timed out"));
}

#[test]
fn a_hole_where_the_numbers_begin_anew_is_reported() {
    let (mut m, far) = on_a_cable();
    let ln = m.listen();
    let peer = [10, 0, 0, 2];
    let first = u32::MAX - 4;
    let (n, ours) = called_by_hand(&mut m, &far, ln, peer, first - 1);
    let send = |m: &mut Machine, at: u32, data: &[u8]| {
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
    assert_eq!(m.read(n), b"abcdefghijklmno");
}

/// What a DHCP server at `source` answers to `f`, and whether that asks for an offer. It gives
/// `address` and `router`, for ten minutes; `times` are its T1 and T2.
fn dhcp_answer(
    f: &[u8],
    source: [u8; 4],
    [address, router]: [[u8; 4]; 2],
    times: [Option<u32>; 2],
) -> Vec<u8> {
    // Op, hardware, xid, and the client's hardware address stay as they were.
    let mut q = f[42..42 + 236].to_vec();
    let kind = if discovers(f) { 2 } else { 5 };
    q[0] = 2;
    q[16..20].copy_from_slice(&address);
    q.extend([99, 130, 83, 99, 53, 1, kind, 54, 4, 10, 0, 0, 2]);
    q.extend([1, 4, 255, 255, 255, 0, 51, 4, 0, 0, 2, 88, 3, 4]);
    q.extend(router);
    for (code, t) in [58, 59].into_iter().zip(times) {
        if let Some(t) = t {
            q.extend([code, 4]);
            q.extend(t.to_be_bytes());
        }
    }
    q.push(255);
    let mut u = [67u16, 68, 8 + q.len() as u16, 0]
        .map(u16::to_be_bytes)
        .concat();
    u.extend(q);
    let mut answer = packet(source, [255; 4], 17, u, 6);
    answer[..6].copy_from_slice(&[255; 6]);
    answer
}

/// The same answer as another kind of message, for a lease of `secs` seconds.
fn altered(mut answer: Vec<u8>, kind: u8, secs: u32) -> Vec<u8> {
    let lease = [51, 4, 0, 0, 2, 88];
    let at = answer.windows(6).position(|w| w == lease).unwrap();
    answer[at + 2..at + 6].copy_from_slice(&secs.to_be_bytes());
    assert_eq!(answer[282..284], [53, 1]);
    answer[284] = kind;
    // Without a checksum.
    answer[40..42].fill(0);
    answer
}

/// A datagram to a DHCP server.
fn to_dhcp(f: &[u8]) -> bool {
    f[12..14] == [8, 0] && f[23] == 17 && f[36..38] == [0, 67]
}

fn discovers(f: &[u8]) -> bool {
    let mut o = &f[42 + 240..];
    while o[0] != 53 {
        o = &o[2 + o[1] as usize..];
    }
    o[2] == 1
}

/// A machine that has no address and asks for one, and the other end of its cable.
fn asks() -> (Machine, NicDevice) {
    libthyla_rs::time::pass(0);
    let (near, far) = crate::cable();
    (begun(1, near, Instant::now(), true), far)
}

/// A machine that is served by a DHCP server.
struct Served {
    m: Machine,
    far: NicDevice,
    /// How often it asked for an offer, and how often for anything.
    offers: usize,
    asked: usize,
    /// What its log tells: leases taken, refused, lost.
    told: [usize; 3],
    /// Whether the server can be reached by its address; a client that cannot asks everybody,
    /// later.
    near: bool,
    /// Seconds from one look to the next.
    step: u64,
}

impl Served {
    fn new() -> Served {
        let (m, far) = asks();
        Served {
            m,
            far,
            offers: 0,
            asked: 0,
            told: [0; 3],
            near: true,
            step: 10,
        }
    }

    /// `secs` seconds in which `answer` says what the server sends for each question.
    fn go<A: IntoIterator<Item = Vec<u8>>>(
        &mut self,
        secs: u64,
        mut answer: impl FnMut(&[u8]) -> A,
    ) {
        for _ in 0..secs / self.step {
            for _ in 0..4 {
                self.m.net.poll(&mut self.m.nic);
                match self.m.net.poll_dhcp() {
                    DhcpDelta::Renewed { .. } => self.told[0] += 1,
                    DhcpDelta::Refused { .. } => self.told[1] += 1,
                    DhcpDelta::Lost => self.told[2] += 1,
                    DhcpDelta::None => {}
                }
                self.m.net.poll(&mut self.m.nic);
                let came = self.far.rx.take();
                let asked = came
                    .iter()
                    .find(|f| f[12..14] == [8, 6] && f[38..42] == SERVER);
                if let Some(f) = asked.filter(|_| self.near) {
                    self.m.nic.bring(arp_answer(f));
                }
                for f in came.iter().filter(|f| to_dhcp(f)) {
                    self.offers += discovers(f) as usize;
                    self.asked += 1;
                    for a in answer(f) {
                        self.m.nic.bring(a);
                    }
                }
            }
            later(&mut self.m, self.step);
        }
    }

    fn leased(&self) -> Option<([u8; 4], Option<[u8; 4]>)> {
        let ifc = &self.m.net.ifc;
        let on_card = self.m.net.iface.ipv4_addr().map(|a| a.octets());
        assert_eq!(on_card, ifc.up.then_some(ifc.addr));
        ifc.up.then_some((ifc.addr, ifc.gw))
    }
}

/// What an honest server answers.
fn honest(f: &[u8]) -> Option<Vec<u8>> {
    Some(dhcp_answer(f, SERVER, [MINE, SERVER], [None; 2]))
}

const SERVER: [u8; 4] = [10, 0, 0, 2];
const MINE: [u8; 4] = [10, 0, 0, 7];

#[test]
fn no_lease_ends_the_machine() {
    let good = [[None, None], [Some(100), None], [Some(100), Some(500)]];
    // Times that are not in their order are not used.
    let odd = [
        [Some(700), None],
        [None, Some(700)],
        [Some(500), Some(100)],
        [Some(u32::MAX), Some(u32::MAX)],
        [Some(0), Some(0)],
    ];
    let all = good.into_iter().chain(odd);
    for (times, near) in all.flat_map(|t| [(t, true), (t, false)]) {
        let mut s = Served::new();
        s.near = near;
        s.go(1200, |f| {
            Some(dhcp_answer(f, SERVER, [MINE, SERVER], times))
        });
        assert_eq!(s.leased(), Some((MINE, Some(SERVER))), "{times:?}");
        // It is renewed before it ends.
        assert_eq!((s.offers, s.told), (1, [1, 0, 0]), "{times:?}");
    }
    let mut s = Served::new();
    s.go(700, |f| {
        Some(dhcp_answer(f, [0; 4], [MINE, SERVER], [None; 2]))
    });
    assert_eq!((s.leased(), s.told), (None, [0; 3]));
    // A router that is no host's is none, and nothing beyond this network is asked for.
    for router in [[0; 4], [224, 0, 0, 1], [255; 4], [10, 0, 0, 255]] {
        let mut s = Served::new();
        s.go(60, |f| {
            Some(dhcp_answer(f, SERVER, [MINE, router], [None; 2]))
        });
        assert_eq!(s.leased(), Some((MINE, None)), "{router:?}");
        let n = s.m.clone(PROTO_UDP);
        let _ = s.m.net.udp_connect(n, [192, 0, 2, 1], 9);
        let _ = s.m.net.data_put(n, b"x");
        s.m.turn();
    }
}

/// A lease that ends goes from everywhere, and the next one is as good as the first.
#[test]
fn a_lost_lease_leaves_nothing() {
    let mut s = Served::new();
    for lost in 0..2 {
        s.go(60, honest);
        assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
        assert_eq!(
            (s.told, s.m.net.iface.ip_addrs().len()),
            ([lost + 1, 0, lost], 1)
        );
        s.go(4000, |_| None);
        assert_eq!((s.leased(), s.told), (None, [lost + 1, 0, lost + 1]));
        let iface = &mut s.m.net.iface;
        assert!(iface.ip_addrs().is_empty());
        assert!(iface.routes_mut().remove_default_ipv4_route().is_none());
    }
}

/// An address no machine can have is refused, that is told, and the next lease is asked for
/// after a pause: from a server that was wrong once, or from another.
#[test]
fn a_refused_lease_is_not_the_last_word() {
    for bad in [
        [127, 0, 0, 1],
        [240, 0, 0, 1],
        [0, 0, 0, 9],
        [10, 0, 0, 255],
    ] {
        let wrong = |f: &[u8]| Some(dhcp_answer(f, SERVER, [bad, SERVER], [None; 2]));
        let mut s = Served::new();
        s.go(300, wrong);
        assert_eq!((s.leased(), s.told[0], s.told[2]), (None, 0, 0));
        // Each refusal is one question, and there is a pause between two.
        assert!((10..=30).contains(&s.told[1]), "{:?}", s.told);
        assert!(s.offers <= 31, "{}", s.offers);
        s.go(30, honest);
        assert_eq!(s.leased(), Some((MINE, Some(SERVER))));

        // The same in a lease that is renewed: the address from before is given up, for
        // nobody watches its end.
        s.go(400, wrong);
        assert_eq!(s.leased(), None);
        s.go(30, honest);
        assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
        assert_eq!(s.told[2], 0);
    }
}

/// What a server answers does not set the pace of the questions: a lease that is over as soon as
/// it is given, one that is refused and soon over, a no to every request. None of it is a loss,
/// and the first honest answer is taken.
#[test]
fn no_answer_makes_the_client_ask_faster() {
    let of = |f: &[u8], kind: u8, secs: u32, address: [u8; 4]| {
        let a = dhcp_answer(f, SERVER, [address, SERVER], [None; 2]);
        let kind = if discovers(f) { 2 } else { kind };
        Some(altered(a, kind, secs))
    };
    let nobody = [240, 0, 0, 1];
    for (kind, secs, address) in [(5, 0, MINE), (5, 0, nobody), (5, 3, nobody), (6, 600, MINE)] {
        let mut s = Served::new();
        s.step = 1;
        s.go(300, |f| of(f, kind, secs, address));
        assert_eq!(s.leased(), None);
        assert_eq!(
            (s.told[0], s.told[2]),
            (0, 0),
            "{kind} {secs}: {:?}",
            s.told
        );
        assert!((25..=31).contains(&s.offers), "{kind} {secs}: {}", s.offers);
        s.go(11, honest);
        assert_eq!((s.leased(), s.told[0]), (Some((MINE, Some(SERVER))), 1));
        // One that was had and is over, or is taken back, is told and asked for anew.
        s.go(700, |f| of(f, 6, 600, MINE));
        assert_eq!((s.leased(), s.told[2]), (None, 1), "{kind} {secs}");
        s.go(11, honest);
        assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
    }
}

/// Nor does one that gives a lease and takes it back when it is to be renewed, however long the
/// pause between two questions is.
#[test]
fn a_lease_that_is_taken_back_is_not_asked_for_at_once() {
    for pause in [10, 30] {
        let mut s = Served::new();
        s.step = 1;
        let client = s.m.net.dhcp.unwrap();
        let client = s.m.net.sockets.get_mut::<dhcpv4::Socket>(client);
        let mut config = client.get_retry_config();
        config.discover_timeout = SmolDuration::from_secs(pause);
        client.set_retry_config(config);
        s.go(10 * pause, |f| {
            let a = dhcp_answer(f, SERVER, [MINE, SERVER], [Some(1), Some(2)]);
            // A renewal says which address it is from.
            let renews = f[42 + 12..42 + 16] != [0; 4];
            Some(if renews { altered(a, 6, 600) } else { a })
        });
        assert!((9..=11).contains(&s.offers), "{pause}: {}", s.offers);
        let [taken, _, lost] = s.told;
        assert!(taken.abs_diff(s.offers) <= 1 && taken.abs_diff(lost) <= 1);
    }
}

/// Nor one that offers what nobody asked for: a no, and beside it a new offer.
#[test]
fn an_offer_without_a_question_is_none() {
    let mut s = Served::new();
    s.step = 1;
    s.go(300, |f| {
        let a = dhcp_answer(f, SERVER, [MINE, SERVER], [None; 2]);
        if discovers(f) {
            vec![a]
        } else {
            [6, 2].map(|kind| altered(a.clone(), kind, 600)).to_vec()
        }
    });
    assert!((25..=31).contains(&s.offers), "{}", s.offers);
    assert_eq!((s.asked, s.leased()), (2 * s.offers, None));
    s.go(11, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
}

/// A lease that is to be renewed at once, or is over in a moment, is not asked about at once.
#[test]
fn a_renewal_has_its_pace_too() {
    for (secs, times) in [
        (600, [Some(0), None]),
        (600, [Some(0), Some(300)]),
        (600, [Some(1), Some(2)]),
        (600, [None, Some(0)]),
        (20, [None; 2]),
    ] {
        let mut s = Served::new();
        s.step = 1;
        let mut answer = |f: &[u8]| {
            let a = dhcp_answer(f, SERVER, [MINE, SERVER], times);
            Some(altered(a, if discovers(f) { 2 } else { 5 }, secs))
        };
        s.go(5, &mut answer);
        let next = s.m.net.poll_delay_ms().unwrap();
        assert!(next >= 5000, "{secs} {times:?}: {next}");
        s.go(295, answer);
        assert_eq!((s.offers, s.told), (1, [1, 0, 0]), "{secs} {times:?}");
        assert!(
            (25..=33).contains(&s.asked),
            "{secs} {times:?}: {}",
            s.asked
        );
    }
}

/// A short lease is renewed in time too, whatever its server says of the time: the address does
/// not come and go.
#[test]
fn a_short_lease_is_kept() {
    for secs in [2, 3, 5, 10, 12] {
        for times in [[None; 2], [Some(0), None], [Some(0), Some(1)]] {
            let mut s = Served::new();
            s.step = 1;
            s.go(120, |f| {
                let a = dhcp_answer(f, SERVER, [MINE, SERVER], times);
                Some(altered(a, if discovers(f) { 2 } else { 5 }, secs))
            });
            assert_eq!((s.offers, s.told), (1, [1, 0, 0]), "{secs} {times:?}");
            assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
            assert!(
                s.asked as u32 <= 2 + 120 / (secs / 2),
                "{secs}: {}",
                s.asked
            );
        }
    }
}

/// A lease nobody asks about is as it was given: a no or another address with the number of the
/// last question is no answer, for that question has had its own.
#[test]
fn an_answer_without_a_question_changes_no_lease() {
    for (kind, told) in [(6, [1, 0, 1]), (5, [2, 0, 0])] {
        let other = [10, 0, 0, 8];
        let mut s = Served::new();
        s.step = 1;
        let mut last = Vec::new();
        // After the first request, and after a renewal.
        for (secs, asked) in [(20, 2), (300, 3)] {
            s.go(secs, |f| {
                last = f.to_vec();
                honest(f)
            });
            let a = dhcp_answer(&last, SERVER, [other, SERVER], [None; 2]);
            for kind in [6, 5, 2] {
                s.m.nic.bring(altered(a.clone(), kind, 600));
                s.go(20, honest);
                assert_eq!((s.asked, s.told), (asked, [1, 0, 0]), "{kind}");
                assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
            }
        }
        // The answer to a renewal is heard.
        s.go(300, |f| {
            let a = dhcp_answer(f, SERVER, [other, SERVER], [None; 2]);
            (!discovers(f)).then(|| altered(a, kind, 600))
        });
        assert_eq!(s.told, told, "{kind}");
    }
}

/// An address set by hand is no lease: it does not end with one, and none takes its place. One
/// that was removed stays away. Both until a lease is asked for.
#[test]
fn a_hand_set_address_outlives_the_lease() {
    let hand = [10, 0, 0, 9];
    let mut s = Served::new();
    s.go(60, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
    s.m.net.ipifc_ctl(b"add 10.0.0.9 24").unwrap();
    s.go(2000, |_| None);
    assert_eq!(s.leased(), Some((hand, None)));
    s.go(2000, honest);
    assert_eq!((s.leased(), s.offers), (Some((hand, None)), 1));
    s.m.net.ipifc_ctl(b"renew").unwrap();
    // It stays until there is another: one that is refused, or over at once, is none.
    s.go(60, |_| None);
    assert_eq!(s.leased(), Some((hand, None)));
    for (address, secs) in [([240, 0, 0, 1], 600), ([240, 0, 0, 1], 0), (MINE, 0)] {
        s.go(60, |f| {
            let a = dhcp_answer(f, SERVER, [address, SERVER], [None; 2]);
            let kind = if discovers(f) { 2 } else { 5 };
            Some(altered(a, kind, secs))
        });
        assert_eq!(s.leased(), Some((hand, None)), "{address:?} {secs}");
    }
    s.go(60, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
    // Not even when the lease that went with it changes.
    s.m.net.ipifc_ctl(b"remove").unwrap();
    s.go(2000, |f| {
        Some(dhcp_answer(f, SERVER, [MINE, [10, 0, 0, 8]], [None; 2]))
    });
    assert_eq!(s.leased(), None);
    s.m.net.ipifc_ctl(b"renew").unwrap();
    s.go(60, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
    // Somebody who sets an address while a refused lease is paused for has it for good.
    s.m.net.ipifc_ctl(b"renew").unwrap();
    s.go(10, |f| {
        Some(dhcp_answer(f, SERVER, [[240, 0, 0, 1], SERVER], [None; 2]))
    });
    s.m.net.ipifc_ctl(b"add 10.0.0.9 24").unwrap();
    s.go(60, honest);
    assert_eq!(s.leased(), Some((hand, None)));
    // A machine that never asks for a lease has nothing to renew.
    let (mut m, _far) = on_a_cable();
    assert_eq!(m.net.ipifc_ctl(b"renew"), Err(()));
}

/// Frames without an end, a millisecond apart; now and then what a DHCP server says.
struct Flood {
    nic: NicDevice,
    far: NicDevice,
    serves: bool,
    frames: usize,
}

impl Device for Flood {
    type RxToken<'a> = crate::Rx;
    type TxToken<'a> = crate::Tx;

    fn receive(&mut self, now: SmolInstant) -> Option<(crate::Rx, crate::Tx)> {
        libthyla_rs::time::pass(1);
        self.frames += 1;
        let asked = self.far.rx.take();
        let q = asked.iter().find(|f| self.serves && to_dhcp(f));
        self.nic
            .bring(q.and_then(|f| honest(f)).unwrap_or(ping([10, 0, 0, 2])));
        self.nic.receive(now)
    }

    fn transmit(&mut self, now: SmolInstant) -> Option<crate::Tx> {
        self.nic.transmit(now)
    }

    fn capabilities(&self) -> smoltcp::phy::DeviceCapabilities {
        self.nic.capabilities()
    }
}

/// A start waits for its lease and not for ever, whether the network is silent or never falls
/// silent; and what it did not get in time it gets later.
#[test]
fn a_start_waits_five_seconds_for_a_lease() {
    for flood in [false, true] {
        for serves in [false, true] {
            let (mut m, far) = asks();
            let begun = m.net.now_ms();
            let told = RefCell::new(0);
            let count = |d: &DhcpDelta| {
                assert!(!matches!(d, DhcpDelta::Lost), "of a lease nobody had");
                *told.borrow_mut() += matches!(d, DhcpDelta::Renewed { .. }) as usize;
            };
            let got = if flood {
                let nic = m.nic;
                let mut f = Flood {
                    nic,
                    far,
                    serves,
                    frames: 0,
                };
                let got = m.net.first_lease(&mut f, count);
                // A frame a millisecond: nobody rests while they come.
                assert!(f.frames > 0 && (serves || f.frames as u64 >= FIRST_LEASE_MS));
                got
            } else if serves {
                // The questions are answered as they come.
                let nic = m.nic;
                let mut f = Answers {
                    nic,
                    far,
                    said: 0,
                    lost: None,
                    takes: 0,
                    late: VecDeque::new(),
                };
                m.net.first_lease(&mut f, count)
            } else {
                m.net.first_lease(&mut m.nic, count)
            };
            assert_eq!((got, *told.borrow()), (serves, serves as usize));
            assert_eq!(m.net.ifc.up, serves);
            let took = m.net.now_ms() - begun;
            if serves {
                assert!(took < 1000, "{took}");
            } else {
                assert!(
                    (FIRST_LEASE_MS..FIRST_LEASE_MS + 200).contains(&took),
                    "{took}"
                );
            }
        }
    }
    // One lost frame, whichever, is no start without a lease.
    for lost in 0..4 {
        let (mut m, far) = asks();
        let (begun, nic) = (m.net.now_ms(), m.nic);
        let mut f = Answers {
            nic,
            far,
            said: 0,
            lost: Some(lost),
            takes: 0,
            late: VecDeque::new(),
        };
        assert!(m.net.first_lease(&mut f, |_| ()), "{lost}");
        let took = m.net.now_ms() - begun;
        assert!((900..2500).contains(&took), "{lost}: {took}");
    }
    // Nor is a server that takes longer than the pause between two questions.
    for takes in [1_500, 2_300] {
        let (mut m, far) = asks();
        let (begun, nic) = (m.net.now_ms(), m.nic);
        let mut f = Answers {
            nic,
            far,
            said: 0,
            lost: None,
            takes,
            late: VecDeque::new(),
        };
        assert!(m.net.first_lease(&mut f, |_| ()), "{takes}");
        let took = m.net.now_ms() - begun;
        assert!(
            (2 * takes..2 * takes + 100).contains(&took),
            "{takes}: {took}"
        );
    }
    let mut s = Served::new();
    assert!(!s.m.net.first_lease(&mut s.m.nic, |_| ()));
    // Later it asks as seldom as anybody.
    s.step = 1;
    s.go(300, |_| None);
    assert!((29..=36).contains(&s.offers), "{}", s.offers);
    s.go(60, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
}

/// A cable with a DHCP server at its other end.
struct Answers {
    nic: NicDevice,
    far: NicDevice,
    /// How many frames of theirs went either way, and which of them is lost.
    said: usize,
    lost: Option<usize>,
    /// How many milliseconds an answer takes; those that are on their way.
    takes: u64,
    late: VecDeque<(SmolInstant, Vec<u8>)>,
}

impl Answers {
    fn arrives(&mut self) -> bool {
        self.said += 1;
        Some(self.said - 1) != self.lost
    }
}

impl Device for Answers {
    type RxToken<'a> = crate::Rx;
    type TxToken<'a> = crate::Tx;

    fn receive(&mut self, now: SmolInstant) -> Option<(crate::Rx, crate::Tx)> {
        for f in self.far.rx.take().iter().filter(|f| to_dhcp(f)) {
            if self.arrives() && self.arrives() {
                let due = now + SmolDuration::from_millis(self.takes);
                self.late.push_back((due, honest(f)?));
            }
        }
        while self.late.front().is_some_and(|(due, _)| *due <= now) {
            self.nic.bring(self.late.pop_front()?.1);
        }
        self.nic.receive(now)
    }

    fn transmit(&mut self, now: SmolInstant) -> Option<crate::Tx> {
        self.nic.transmit(now)
    }

    fn capabilities(&self) -> smoltcp::phy::DeviceCapabilities {
        self.nic.capabilities()
    }
}

/// Whatever a DHCP server, a resolver and the machines on the way say, netd goes on, and an
/// honest server is heard after it.
#[test]
fn nothing_a_server_says_ends_the_machine() {
    let rounds: u32 = std::env::var("NETD_SAID").map_or(20_000, |v| v.parse().unwrap());
    let mut r = dice();
    let (mut m, far) = asks();
    m.net.reseed_resolver(Some(SERVER));
    let mut queries = Vec::new();
    // Leases taken, refused, lost; questions to the server and to the resolver.
    let mut seen = [0usize; 5];
    for _ in 0..rounds {
        m.net.poll(&mut m.nic);
        match m.net.poll_dhcp() {
            DhcpDelta::Renewed { .. } => seen[0] += 1,
            DhcpDelta::Refused { .. } => seen[1] += 1,
            DhcpDelta::Lost => seen[2] += 1,
            DhcpDelta::None => {}
        }
        m.net.poll(&mut m.nic);
        for f in far.rx.take() {
            if f[12..14] == [8, 6] {
                // Whoever is asked for is there, or not.
                if r(4) != 0 {
                    m.nic.bring(arp_answer(&f));
                }
                continue;
            }
            let mut a = if to_dhcp(&f) {
                seen[3] += 1;
                let mut ip = || match r(12) {
                    0 => [0; 4],
                    1 => [255; 4],
                    2 => [127, 0, 0, 1],
                    3 => [224, 0, 0, 1],
                    4 => [10, 0, 0, 255],
                    5 => [240, 0, 0, 1],
                    k => [10, 0, 0, k as u8],
                };
                let (source, gives) = (ip(), [ip(), ip()]);
                let mut t = || match r(6) {
                    0 => Some(0),
                    1 => Some(u32::MAX),
                    2 => Some(r(1200)),
                    _ => None,
                };
                let times = [t(), t()];
                let mut a = dhcp_answer(&f, source, gives, times);
                // An option's number, length or value; the mask and how long it lasts too.
                if r(2) == 0 {
                    let options = a.len() - (42 + 240);
                    for _ in 0..r(3) + 1 {
                        a[42 + 240 + r(options as u32) as usize] =
                            [0, 255, 4, r(256) as u8][r(4) as usize];
                    }
                }
                // No sum over the datagram.
                a[40..42].copy_from_slice(&[0; 2]);
                a
            } else if f[23] == 17 && f[36..38] == [0, 53] {
                seen[4] += 1;
                let mut body = f[42..].to_vec();
                body[2] = 0x81;
                body[3] = 0x80 | r(6) as u8 * (r(4) == 0) as u8;
                body[7] = r(4) as u8;
                // Names that point at themselves, before the packet and beyond it.
                for _ in 0..body[7] {
                    let at = [12, r(64) as u8, r(256) as u8][r(3) as usize];
                    body.extend([0xc0, at, 0, [1, 5, 28, r(256) as u8][r(4) as usize]]);
                    body.extend([0, 1, 0, 0, 0, 9, 0, [4, 2, 0, 255][r(4) as usize]]);
                    body.extend([[10, 0, 0, 9], [0xc0, 12, 0xc0, 40]][r(2) as usize]);
                }
                if r(4) == 0 {
                    let at = r(body.len() as u32) as usize;
                    body[at] = r(256) as u8;
                }
                if r(20) == 0 {
                    body.truncate(r(body.len() as u32) as usize);
                }
                let ports = [53, u16::from_be_bytes([f[34], f[35]])];
                let mut u = [ports[0], ports[1], 8 + body.len() as u16, 0]
                    .map(u16::to_be_bytes)
                    .concat();
                u.extend(body);
                packet(SERVER, f[26..30].try_into().unwrap(), 17, u, 6)
            } else {
                continue;
            };
            // Or somebody on the way says it cannot go there, and shows some of it.
            if r(6) == 0 {
                let mut b = vec![[3, 11, 5, 12][r(4) as usize], r(16) as u8, 0, 0];
                b.extend([0, 0, r(256) as u8, r(256) as u8]);
                b.extend(&f[14..14 + r(f.len() as u32 - 14) as usize]);
                m.nic
                    .bring(packet(SERVER, f[26..30].try_into().unwrap(), 1, b, 2));
            }
            if r(30) == 0 {
                a.truncate(r(a.len() as u32) as usize);
            }
            m.nic.bring(a);
        }
        match r(12) {
            0 => {
                let name = [&b"a.example"[..], b"x", b"b.c.d.e.f"][r(3) as usize];
                queries.extend(m.net.dns_query_start(name));
            }
            1 if queries.len() > 3 => m.net.dns_cancel(queries.swap_remove(0)),
            2 if r(20) == 0 => drop(m.net.ipifc_ctl(b"renew")),
            3 => later(&mut m, r(40) as u64),
            _ => {}
        }
        let mut k = 0;
        while k < queries.len() {
            if matches!(m.net.dns_poll(queries[k]), DnsPoll::Pending) {
                k += 1;
            } else {
                queries.swap_remove(k);
            }
        }
    }
    eprintln!("leases taken, refused, lost; asked, looked up: {seen:?}");
    assert!(seen.iter().all(|&n| n as u32 >= rounds / 2000), "{seen:?}");
    m.net.ipifc_ctl(b"renew").unwrap();
    let mut s = Served {
        m,
        far,
        offers: 0,
        asked: 0,
        told: [0; 3],
        near: true,
        step: 10,
    };
    s.go(60, honest);
    assert_eq!(s.leased(), Some((MINE, Some(SERVER))));
}

#[test]
fn an_address_nobody_has_holds_up_no_other() {
    let (mut a, mut b) = two();
    let gone = [10, 0, 0, 9];
    a.dial(gone, 80);
    assert_eq!(b.nic.asked(), [gone]);
    // One request a second, whoever else wants that address.
    a.dial(gone, 81);
    assert_eq!(b.nic.asked(), [gone]);
    b.nic.lose();
    a.dial([10, 0, 0, 2], 80);
    assert_eq!(b.nic.asked(), [[10, 0, 0, 2]]);
    b.turn();
    a.turn();
    b.nic.lose();
    later(&mut a, 1);
    a.turn();
    assert_eq!(b.nic.asked(), [gone]);
}

/// The stack remembers eight.
#[test]
fn more_strangers_than_can_be_remembered_hold_up_nobody() {
    let (mut a, b) = two();
    let stranger = |k: u8| [10, 0, 0, 100 + k];
    let mut ping_from = |ks: std::ops::Range<u8>| {
        b.nic.lose();
        ks.for_each(|k| a.nic.bring(ping(stranger(k))));
        a.turn();
        // The next are asked for later than these.
        libthyla_rs::time::pass(2);
        b.nic.asked()
    };
    for ks in [0..6, 6..12] {
        assert_eq!(ping_from(ks.clone()), ks.map(stranger).collect::<Vec<_>>());
    }
    // The oldest have given way, the last are not asked for again so soon.
    assert_eq!(ping_from(11..12), Vec::<[u8; 4]>::new());
    assert_eq!(ping_from(0..1), [stranger(0)]);
    b.nic.lose();
    a.dial([10, 0, 0, 2], 80);
    assert_eq!(b.nic.asked(), [[10, 0, 0, 2]]);
}

/// A program dials the port its own dial goes out from.
#[test]
fn a_dial_that_meets_itself_ends() {
    for ip in [[127, 0, 0, 1], [10, 0, 0, 1]] {
        let (mut m, _far) = on_a_cable();
        let port = m.net.next_local_port;
        let n = m.dial(ip, port);
        for _ in 0..40 {
            later(&mut m, 1);
            m.turn();
        }
        m.net.data_put(n, b"self").ok();
        m.turn();
        m.read(n);
        m.net.slot_unref(n);
        later(&mut m, 40);
        m.turn();
    }
}

/// Whatever programs ask of it, netd goes on, and has all it had once they are gone.
#[test]
fn nothing_that_is_asked_ends_the_machine() {
    let asked: u32 = std::env::var("NETD_ASKED").map_or(30_000, |v| v.parse().unwrap());
    let mut r = dice();
    let (mut m, far) = on_a_cable();
    let mut held: Vec<u32> = Vec::new();
    // Calls that were taken, and bytes that came: else it would prove little.
    let (mut calls, mut came) = (0, 0);
    // A few ends, so that they meet, and some that are odd.
    let ends = [80, 81, 7711, 49152, 49160, 65535, 0, 1];
    let port_of = |r: &mut dyn FnMut(u32) -> u32, next: u16| match r(4) {
        0 => next,
        1 => next.wrapping_sub(r(20) as u16),
        _ => ends[r(8) as usize],
    };
    let hosts = [
        [127, 0, 0, 1],
        [127, 0, 0, 1],
        [127, 0, 0, 1],
        [127, 255, 255, 255],
        [10, 0, 0, 1],
        [10, 0, 0, 2],
        [10, 0, 0, 255],
        [0; 4],
        [255; 4],
        [224, 0, 0, 1],
        [192, 0, 2, 1],
    ];
    for _ in 0..asked {
        let some = held.get(r(16) as usize).copied();
        let ip = hosts[r(hosts.len() as u32) as usize];
        // Often one that somebody answers.
        let heard = held.iter().filter_map(|n| m.net.slot_listen_ep(*n));
        let heard = heard.max_by_key(|e| (e.addr == Some(IpAddress::v4(127, 0, 0, 1)), e.port));
        let (ip, port) = match heard {
            Some(e) if r(2) == 0 => ([127, 0, 0, 1], e.port),
            _ => (ip, port_of(&mut r, m.net.next_local_port)),
        };
        let size = match r(8) {
            0 => 0,
            1 => 300_000,
            2 => r(3000),
            _ => r(40_000),
        } as usize;
        match (r(16), some) {
            (0 | 1, _) => {
                let new = match r(5) {
                    0 => m.net.udp_clone(),
                    1 => m.net.icmp_clone(),
                    _ => m.net.tcp_clone(),
                };
                new.inspect(|n| m.net.slot_ref(*n)).map(|n| held.push(n));
            }
            (2 | 3, Some(n)) => drop(m.net.ctl_connect(n, ip, port)),
            (4 | 5, Some(n)) => {
                let any = IpListenEndpoint::from(port);
                let one = IpListenEndpoint::from((Ipv4Address::from(ip), port));
                let _ = m.net.ctl_announce(n, if r(2) == 0 { any } else { one });
            }
            (6 | 7, _) => {
                // A dial given up has no socket any more.
                let called = held.iter().copied().find(|n| {
                    m.net.slot_proto(*n) == Some(PROTO_TCP)
                        && m.net.slot_listen_ep(*n).is_some()
                        && m.net.slot_socket(*n).is_some()
                        && accept_ready(m.tcp(*n))
                });
                if let Some(new) = called.and_then(|n| m.net.accept_swap(n)) {
                    m.net.slot_ref(new);
                    held.push(new);
                    calls += 1;
                }
            }
            (8 | 9, Some(n)) => drop(m.net.data_put(n, &vec![7; size])),
            (10 | 11, Some(n)) => {
                let got = m.net.data_recv_outcome(n, &mut vec![0; size]);
                came += matches!(got, RecvOutcome::Data(k) if k > 0) as u32;
            }
            (12, Some(n)) if r(3) == 0 => m.net.ctl_hangup(n),
            (13, Some(n)) | (12, Some(n)) => {
                held.retain(|k| *k != n);
                m.net.slot_unref(n);
            }
            (14, _) => {
                let line = match r(6) {
                    0 => "remove".into(),
                    1 => "renew".into(),
                    2 => format!("add 10.0.0.1 {}", r(40)),
                    _ => "add 10.0.0.1 24".to_string(),
                };
                let _ = m.net.ipifc_ctl(line.as_bytes());
            }
            (15, _) => later(&mut m, r(30) as u64),
            _ => {}
        }
        for path in [FK_STATUS, FK_LOCAL, FK_REMOTE] {
            if let Some(n) = some.filter(|_| r(20) == 0) {
                m.net.file_content(make_conn(PROTO_TCP, n, path));
            }
        }
        if r(3) != 0 {
            m.net.sweep_stale_connects();
            m.turn();
        }
        if r(4) == 0 {
            m.nic.bring(arp_reply([10, 0, 0, 2]));
        }
        far.lose();
    }
    println!("{calls} calls, {came} reads with something");
    assert!(calls > asked / 1000 && came > asked / 1000);
    held.into_iter().for_each(|n| m.net.slot_unref(n));
    for _ in 0..4 {
        later(&mut m, 40);
        m.turn();
    }
    let left = (m.net.tcp_active, m.net.udp_active, m.net.icmp_active);
    assert_eq!((left, m.net.retired.len()), ((0, 0, 0), 0));
    assert!(m.net.slots.iter().all(|s| !s.used));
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
    let mut ln = m.listen();
    let u = m.clone(PROTO_UDP);
    m.net.udp_connect(u, peer, 67).unwrap();
    let port = m.net.slots[u as usize].local.unwrap().1;
    // The conversation with `peer`: its number, the peer's next one, and ours.
    let mut call: Option<(u32, u32, u32)> = None;
    // Whether the program behind it reads nothing, so that the window closes, and what was
    // told of it last: a peer that goes by that sends up to there, or a little more.
    let mut deaf = false;
    let mut told = 65535;
    let mut done = 0;
    while done < frames {
        if call.is_none() {
            // Somebody else may have called, or begun to; and the last one's remains are
            // gone before the next, which comes from the same end.
            m.net.slot_unref(ln);
            for _ in 0..3 {
                later(&mut m, 30);
                m.turn();
            }
            ln = m.listen();
            let first = if r(2) == 0 {
                u32::MAX - r(200)
            } else {
                edge(&mut r)
            };
            let (n, ours) = called_by_hand(&mut m, &far, ln, peer, first);
            call = Some((n, first.wrapping_add(1), ours.wrapping_add(1)));
            deaf = r(3) == 0;
        }
        let (n, mut next, ours) = call.unwrap();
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
                    let mut u = [r(3) as u16 * 67, port, 8 + 40, 0]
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
                        let k = if told < 1400 && r(4) != 0 {
                            told + r(3)
                        } else {
                            r(1400)
                        };
                        s.data = vec![b'x'; k as usize];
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
            0 => drop(m.net.data_put(n, &vec![7; r(5000) as usize])),
            1 if !deaf => drop(m.net.data_recv(n, &mut vec![0; r(9000) as usize])),
            2 => drop(m.net.data_recv(u, &mut [0; 99])),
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
                .map_or((n, next, ours), |s| (n, s.1, s.0)),
        );
        far.lose();
        if r(200) == 0 || !m.tcp(n).is_active() {
            m.net.slot_unref(n);
            call = None;
        }
    }
    // It still serves.
    m.net.slot_unref(ln);
    later(&mut m, 60);
    m.turn();
    let ln = m.listen();
    called_by_hand(&mut m, &far, ln, [10, 0, 0, 77], 5);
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
