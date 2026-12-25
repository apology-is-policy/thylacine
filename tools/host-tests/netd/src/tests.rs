//! usr/netd/src/server.rs takes this file as its `tests` module: the self-tests netd runs
//! at every start, and what a network or a program could end it with, or keep it busy with.
use super::*;
use std::collections::VecDeque;

/// netd's tables and its end of a cable.
struct Machine {
    net: Net,
    nic: NicDevice,
}

/// Of a test that says what the time is.
fn machine(ip: [u8; 4], mut nic: NicDevice, base: Instant) -> Machine {
    let mac = EthernetAddress([2, 0, 0, 0, 0, ip[3]]);
    let mut config = Config::new(HardwareAddress::Ethernet(mac));
    config.random_seed = 0x1000 + ip[3] as u64;
    let ts = SmolInstant::from_millis(base.elapsed().as_millis() as i64);
    let iface = Interface::new(config, &mut nic, ts);
    let ifc = IfConfig {
        mtu: 1500,
        ..IfConfig::empty()
    };
    let mut net = Net::new(iface, SocketSet::new(Vec::new()), base, ifc, None);
    net.enable_loopback();
    net.ifc_set_static(ip, 24, None);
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
        "add 10.0.0.7 24 0.0.0.0",
        "add 10.0.0.7 24 239.1.1.1",
    ] {
        assert_eq!(m.net.ipifc_ctl(bad.as_bytes()), Err(()), "{bad}");
        assert_eq!(m.net.ifc.addr, [10, 0, 0, 1], "{bad}");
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
    assert!(!m.net.behind());
    for _ in 0..1000 {
        m.nic.bring(ping([10, 0, 0, 2]));
    }
    m.net.poll(&mut m.nic);
    let left = (m.nic.waiting(), m.net.behind());
    assert_eq!(left, (1000 - INGRESS_STEPS, true));
    while m.net.behind() {
        m.net.poll(&mut m.nic);
    }
    assert_eq!(m.nic.waiting(), 0);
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
    assert_eq!((carried(&far).len(), m.net.behind()), (EGRESS_STEPS, true));
    m.net.poll(&mut m.nic);
    assert_eq!((carried(&far).len(), m.net.behind()), (many, false));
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
/// adds up. An echo request goes whole or not at all.
#[test]
fn an_echo_has_its_size() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    let n = m.clone(PROTO_ICMP);
    m.net.icmp_connect(n, [10, 0, 0, 2]).unwrap();
    let most = ICMP_TX_BUF - ICMP_HDR;
    for size in [200_000, most + 1] {
        assert_eq!(m.net.data_send(n, &vec![0xff; size]), 0);
        assert_eq!(m.net.slot_err(n), Some("icmp send failed"));
    }
    assert_eq!(m.net.data_send(n, &vec![0xff; most]), most);
    m.turn();
    far.lose();
    assert_eq!(m.net.data_send(n, b"hello"), 5);
    m.turn();
    let sent = far.rx.take();
    assert_eq!(
        (sent.len(), sent[0][23], &sent[0][42..47]),
        (1, 1, &b"hello"[..])
    );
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

/// Answer what the machine asks of a DHCP server for `secs` seconds. The server speaks from
/// `source` and gives `address` and `router`, for ten minutes; `times` are its T1 and T2.
fn served(
    source: [u8; 4],
    [address, router]: [[u8; 4]; 2],
    times: [Option<u32>; 2],
    secs: u64,
) -> Machine {
    let (mut m, far) = on_a_cable();
    m.net.ifc_clear();
    m.net.dhcp = Some(m.net.sockets.add(dhcpv4::Socket::new()));
    for _ in 0..secs / 10 {
        for _ in 0..4 {
            let up = m.net.ifc.up;
            m.turn();
            // It is renewed before it ends.
            assert!(m.net.ifc.up || !up, "{times:?}");
            for f in far.rx.borrow_mut().drain(..) {
                if f[12..14] != [8, 0] || f[23] != 17 {
                    continue;
                }
                // Op, hardware, xid, and the client's hardware address stay as they were.
                let mut q = f[42..42 + 236].to_vec();
                let option = |code: u8| {
                    let mut o = &f[42 + 240..];
                    while o[0] != code {
                        o = &o[2 + o[1] as usize..];
                    }
                    o[2]
                };
                let kind = if option(53) == 1 { 2 } else { 5 };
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
                m.nic.bring(answer);
            }
        }
        later(&mut m, 10);
    }
    m
}

#[test]
fn no_lease_ends_the_machine() {
    let server = [10, 0, 0, 2];
    let mine = [10, 0, 0, 7];
    let leased = |m: &Machine| m.net.ifc.up.then_some((m.net.ifc.addr, m.net.ifc.gw));
    let good = [[None, None], [Some(100), None], [Some(100), Some(500)]];
    // Times that are not in their order are not used.
    let odd = [
        [Some(700), None],
        [None, Some(700)],
        [Some(500), Some(100)],
        [Some(u32::MAX), Some(u32::MAX)],
        [Some(0), Some(0)],
    ];
    for times in good.into_iter().chain(odd) {
        let m = served(server, [mine, server], times, 1200);
        assert_eq!(leased(&m), Some((mine, Some(server))), "{times:?}");
    }
    assert_eq!(
        leased(&served([0; 4], [mine, server], [None; 2], 700)),
        None
    );
    for address in [[127, 0, 0, 1], [240, 0, 0, 1], [0, 0, 0, 9]] {
        assert_eq!(
            leased(&served(server, [address, server], [None; 2], 700)),
            None
        );
    }
    // A router that is no host's is none, and nothing beyond this network is asked for.
    for router in [[0; 4], [224, 0, 0, 1], [255; 4]] {
        let mut m = served(server, [mine, router], [None; 2], 60);
        assert_eq!(leased(&m), Some((mine, None)), "{router:?}");
        let n = m.clone(PROTO_UDP);
        let _ = m.net.udp_connect(n, [192, 0, 2, 1], 9);
        m.net.data_send(n, b"x");
        m.turn();
    }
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
