//! What the card and the line do to who sends: a card that is full or stuck, what is sent again
//! and what is not, and where a conversation goes that is told anew.
use super::*;
use smoltcp::phy::Device;

/// The conversation of the first connection to port 80, by its place.
fn called(m: &mut Box9, far: &NicDevice, seq: u32) -> (u32, u32, u32) {
    let (ln, _) = listen(m, "*!80");
    let (d, ours) = called_by_hand(m, far, ln, [10, 0, 0, 2], seq);
    (m.slot(ln + 1), d, ours)
}

/// A datagram conversation with port 9 of 10.0.0.2, by its place.
fn to_the_far_end(m: &mut Box9) -> u32 {
    let (n, _) = m.socket("udp").unwrap();
    m.verb("udp", n, "connect 10.0.0.2!9").unwrap();
    m.slot(n)
}

/// The next look is when the stack has something to do, but not over and over, and not never; and
/// soon when somebody waits, or when something is due already.
#[test]
fn a_look_is_neither_too_soon_nor_too_late() {
    let (mut m, far) = on_a_cable();
    let (_, d, ours) = called(&mut m, &far, 7);
    let rests = |m: &mut Box9| [true, false].map(|p| m.net.rest_ms(p));
    assert_eq!(rests(&mut m), [ACTIVE_POLL_MAX_MS, IDLE_POLL_MAX_MS]);
    // An answer is due in a moment.
    let mut data = Seg::new([10, 0, 0, 2], 8, ours.wrapping_add(1), ACK);
    data.data = b"x".to_vec();
    m.nic.bring(data.frame());
    m.turn();
    assert!((3..50).contains(&m.net.poll_delay_ms().unwrap()));
    assert_eq!(rests(&mut m), [ACTIVE_POLL_MAX_MS, IDLE_POLL_MIN_MS]);
    libthyla_rs::time::pass(20);
    assert_eq!(m.net.poll_delay_ms(), Some(0));
    assert_eq!(rests(&mut m), [1, 1]);
    assert_eq!(m.read(d, ASK, 9).unwrap(), b"x");
}

/// What a full card held up is looked at again soon, not when the next timer is due.
#[test]
fn a_full_card_is_looked_at_again_soon() {
    let (mut m, far) = on_a_cable();
    m.nic.bring(arp_reply([10, 0, 0, 2]));
    m.turn();
    far.lose();
    assert_eq!(m.net.hurry_ms(), None);
    let n = to_the_far_end(&mut m);
    m.nic.room = 2;
    for _ in 0..5 {
        assert_eq!(m.net.data_send(n, b"x"), 1);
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
    assert_eq!(m.net.data_send(n, b"x"), 1);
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
    assert_eq!(m.net.data_send(n, b"x"), 1);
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
    let other = to_the_far_end(&mut m);
    assert_eq!(m.net.data_send(n, b"x"), 1);
    let mut card = Fickle {
        nic: card_of(&mut m),
        takes: 0,
        refuses: 1,
    };
    m.net.poll(&mut card);
    assert_eq!((far.lose(), m.net.hurry_ms()), (0, Some(CARD_FULL_MS)));
    m.net.poll(&mut card);
    assert_eq!((far.lose(), m.net.hurry_ms()), (1, None));
    // Nor is one made good in the same pass a reason to look again.
    for n in [n, other] {
        assert_eq!(m.net.data_send(n, b"x"), 1);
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

/// What the card has no room for, or is more than one pass sends, is no reason to sleep.
#[test]
fn what_is_left_to_send_is_told() {
    let (mut m, far) = on_a_cable();
    let (n, _, _) = called(&mut m, &far, 6);
    let many = EGRESS_STEPS + 8;
    assert_eq!(m.net.data_send(n, &pattern(many * 536)), many * 536);
    m.net.poll(&mut m.nic);
    assert_eq!((carried(&far).len(), m.net.behind), (EGRESS_STEPS, true));
    m.net.poll(&mut m.nic);
    assert_eq!((carried(&far).len(), m.net.behind), (many, false));
}

/// The peer lacks one segment and tells so three times: that one goes again, and none of
/// those after it, which the peer has.
#[test]
fn what_is_not_lost_is_not_sent_again() {
    let (mut m, far) = on_a_cable();
    let peer = [10, 0, 0, 2];
    let (n, _, ours) = called(&mut m, &far, 6);
    let all = pattern(10 * 536);
    assert_eq!(m.net.data_send(n, &all), all.len());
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

/// A peer without room tells of its room once, and that packet is lost: it is asked again, for
/// as long as something waits for it and no longer.
#[test]
fn a_lost_word_of_room_is_asked_for() {
    let (mut m, far) = on_a_cable();
    let peer = [10, 0, 0, 2];
    let (n, _, ours) = called(&mut m, &far, 7);
    assert_eq!(m.net.data_send(n, b"hi"), 2);
    m.turn();
    let word = |window: u16, ack: u32| {
        let mut s = Seg::new(peer, 8, ours + ack, ACK);
        s.window = window;
        s.frame()
    };
    m.nic.bring(word(0, 3));
    m.turn();
    assert_eq!(m.net.data_send(n, b"more"), 4);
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

/// A caller that resets its call, before or after anybody could take it, ends neither the
/// listener nor the next caller's call.
#[test]
fn a_call_that_is_reset_ends_no_listener() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    // The two come together, or the call has waited a while.
    for (k, waited) in [(10, false), (11, true)] {
        let gone = [10, 0, 0, k];
        m.nic.bring(arp_reply(gone));
        m.nic.bring(Seg::new(gone, 7, 0, SYN).frame());
        m.turn();
        let ours = segments(&far).last().unwrap().0.wrapping_add(1);
        m.nic.bring(Seg::new(gone, 8, ours, ACK).frame());
        if waited {
            m.turn();
        }
        m.nic.bring(Seg::new(gone, 8, ours, RST).frame());
        m.turn();
        far.lose();
        let (d, _) = called_by_hand(&mut m, &far, ln, [10, 0, 0, k + 10], 7);
        let from = format!("10.0.0.{}!4000", k + 10);
        assert_eq!(ends(&mut m, d).1, Some(from));
    }
}

/// What a conversation is told next decides whether it is on the card or on the loopback: a
/// datagram goes where the last address says, and only there, from the port it had.
#[test]
fn a_conversation_goes_where_it_is_told() {
    let (mut m, far) = on_a_cable();
    // Whatever goes out on the card, and is for nobody there, is seen here.
    m.net.ifc_set_static([10, 0, 0, 1], 24, Some([10, 0, 0, 3]));
    m.nic.bring(arp_reply([10, 0, 0, 3]));
    m.turn();
    for proto in ["udp", "icmp"] {
        let (n, d) = m.socket(proto).unwrap();
        let mut ports = vec![];
        for (to, lo) in [
            ("127.0.0.1", true),
            ("10.0.0.3", false),
            ("127.0.0.1", true),
        ] {
            let port = if proto == "udp" { "!9" } else { "" };
            m.verb(proto, n, &format!("connect {to}{port}")).unwrap();
            let local = m.end(proto, n, "local");
            if proto == "udp" {
                ports.push(port_of(&local));
            }
            far.lose();
            assert_eq!(m.write(d, 0, b"echo"), Ok(4));
            m.turn();
            assert_eq!(far.waiting(), !lo as usize, "{proto} {to}");
            if lo && proto == "icmp" {
                let t = m.start_read(d, 0, 99);
                assert_eq!(&m.wait(t).unwrap()[4..], b"echo", "{to}");
            }
        }
        assert!(ports.iter().all(|&p| p == ports[0]), "{ports:?}");
    }
}

/// Who announced once and then dials does so as anybody: the dial ends in its time.
#[test]
fn a_dial_after_an_announce_has_its_end() {
    let (mut m, _far) = on_a_cable();
    let (n, _) = listen(&mut m, "*!80");
    m.verb("tcp", n, "hangup").unwrap();
    m.turn();
    m.verb("tcp", n, "connect 10.0.0.9!80").unwrap();
    let (_, t) = m.start_open(&format!("tcp/{n}/data"), 2).unwrap();
    for (secs, waits) in [(14, true), (2, false)] {
        later(&mut m, secs);
        m.turn();
        m.turn();
        let ends = m.answer(t);
        assert_eq!(ends.is_none(), waits, "{secs}");
        assert!(waits || ends == Some(Err(p9::E_TIMEDOUT)));
    }
}

/// A name nobody was asked for in the end leaves nothing to do: the resolver's socket stays, and
/// what it waited for is over.
#[test]
fn a_question_that_was_given_up_is_no_reason_to_look() {
    // A resolver that does not answer, and one there is no way to.
    for server in [[10, 0, 0, 9], [192, 0, 2, 9]] {
        let (mut m, _far) = on_a_cable();
        m.net.reseed_resolver(Some(server));
        let q = m.net.dns_query_start(b"a.name").unwrap();
        m.turn();
        m.net.dns_cancel(q);
        for _ in 0..3 {
            later(&mut m, 2);
            m.turn();
        }
        assert_eq!(m.net.rest_ms(false), IDLE_POLL_MAX_MS, "{server:?}");
    }
}

/// An address that comes or goes is no matter of who talks at home: nobody there waits for it.
#[test]
fn a_new_address_stops_nobody_at_home() {
    let (mut m, _far) = on_a_cable();
    let (ln, _) = listen(&mut m, "127.0.0.1!80");
    let (_, a) = dial(&mut m, "127.0.0.1!80", &mut []).unwrap();
    let (_, b) = accept(&mut m, ln, &mut []).unwrap();
    for k in 1..9 {
        m.net.ifc_set_static([10, 0, 0, k], 24, None);
        let t0 = m.net.now_ms();
        assert_eq!(m.write(a, 0, b"on"), Ok(2));
        assert_eq!(m.read(b, ASK, 9).unwrap(), b"on");
        assert!(m.net.now_ms() - t0 < 100, "{k}");
    }
}

/// An echo request that has no way is refused, not said to be sent; and goes once there is one.
#[test]
fn an_echo_without_a_way_is_refused() {
    let (mut m, far) = lease::asks();
    let (n, d) = m.socket("icmp").unwrap();
    m.verb("icmp", n, "connect 192.0.2.9").unwrap();
    assert_eq!(m.write(d, 0, b"echo"), Err(p9::E_NETUNREACH));
    m.net.ifc_set_static([10, 0, 0, 1], 24, None);
    assert_eq!(m.write(d, 0, b"echo"), Err(p9::E_NETUNREACH));
    m.net.ifc_set_static([10, 0, 0, 1], 24, Some([10, 0, 0, 3]));
    m.nic.bring(arp_reply([10, 0, 0, 3]));
    m.turn();
    far.lose();
    assert_eq!(m.write(d, 0, b"echo"), Ok(4));
    m.turn();
    assert_eq!(far.lose(), 1);
}

/// A datagram that waited for room while its address went does not leave under it.
#[test]
fn a_held_datagram_does_not_use_a_lost_address() {
    for (now, says) in [
        ([10, 0, 0, 5], Err(p9::E_ADDRNOTAVAIL)),
        ([10, 0, 0, 1], Ok(1)),
    ] {
        let (mut m, far) = on_a_cable();
        let (n, d) = m.socket("udp").unwrap();
        m.verb("udp", n, "connect 10.0.0.9!9").unwrap();
        for _ in 0..UDP_META_SLOTS {
            assert_eq!(m.write(d, 0, b"x"), Ok(1));
        }
        let held = m.start_write(d, 0, b"y");
        m.turn();
        assert!(m.answer(held).is_none());
        m.net.ifc_set_static(now, 24, None);
        m.nic.bring(arp_reply_to([10, 0, 0, 9], now));
        for _ in 0..3 {
            m.turn();
        }
        let said = m.answer(held).unwrap().map(|b| count(&b));
        assert_eq!(said, says, "{now:?}");
        far.lose();
    }
}

/// Who shut its own half first sits out a time after the peer's end. What came before that end
/// is read however late it is asked for, and then the end.
#[test]
fn an_end_waits_for_a_slow_reader() {
    for late in [2, 60] {
        let (mut a, mut b) = two();
        let (ln, _) = listen(&mut b, "*!80");
        let (an, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
        let (bn, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
        a.verb("tcp", an, "shutdown write").unwrap();
        assert_eq!(read_from(&mut b, bd, 9, &mut [&mut a]).unwrap(), b"");
        assert_eq!(b.write(bd, 0, b"the answer"), Ok(10));
        b.verb("tcp", bn, "shutdown write").unwrap();
        until(&mut [&mut a, &mut b], |m| m[0].size(ad) == 10);
        for _ in 0..late {
            later(&mut a, 1);
            later(&mut b, 1);
            turn(&mut [&mut a, &mut b]);
        }
        assert_eq!(a.read(ad, ASK, 4).unwrap(), b"the ", "{late}");
        assert_eq!(a.read(ad, ASK, 99).unwrap(), b"answer", "{late}");
        assert_eq!(a.read(ad, ASK, 99).unwrap(), b"", "{late}");
    }
}

/// The peer has all of our bytes and not our end, and says three times over which byte it
/// waits for: the end goes again.
#[test]
fn an_end_that_is_asked_for_goes_again() {
    let (mut m, far) = on_a_cable();
    let (ln, _) = listen(&mut m, "*!80");
    let peer = [10, 0, 0, 2];
    let (d, ours) = called_by_hand(&mut m, &far, ln, peer, 6);
    assert_eq!(m.write(d, ASK, b"abc"), Ok(3));
    m.verb("tcp", ln + 1, "shutdown write").unwrap();
    m.turn();
    for _ in 0..5 {
        m.nic.bring(Seg::new(peer, 7, ours + 4, ACK).frame());
        m.turn();
    }
    far.lose();
    for _ in 0..30 {
        later(&mut m, 1);
        m.turn();
    }
    assert!(carried(&far).contains(&(ours + 4, vec![], true)));
}

/// A server that sends back what it reads, and reads nothing while it cannot write: both
/// directions are full, and it goes on without a wait for a clock.
#[test]
fn full_both_ways_goes_on() {
    let (mut a, mut b) = two();
    let (ln, _) = listen(&mut b, "*!80");
    let (_, ad) = dial(&mut a, "10.0.0.2!80", &mut [&mut b]).unwrap();
    let (_, bd) = accept(&mut b, ln, &mut [&mut a]).unwrap();
    const ALL: usize = 4 << 20;
    let piece = vec![7u8; 16_001];
    let (mut sent, mut back, mut held) = (0, 0, Vec::new());
    let (mut still, mut full) = (0, 0);
    while back < ALL {
        let mut moved = 0;
        if sent < ALL {
            if let Ok(k) = a.write(ad, NOWAIT, &piece[..piece.len().min(ALL - sent)]) {
                sent += k;
                moved += k;
            }
        }
        if held.is_empty() {
            held = b.read(bd, ASK | NOWAIT, 7_777).unwrap_or_default();
            moved += held.len();
        }
        if !held.is_empty() {
            match b.write(bd, NOWAIT, &held) {
                Ok(k) => {
                    held.drain(..k);
                    moved += k;
                }
                Err(_) => full += (sent < ALL && b.size(bd) >= 65_535) as u32,
            }
        }
        // The client reads only when it can send no more.
        if moved == 0 || sent == ALL {
            let k = a.read(ad, ASK | NOWAIT, 15_999).map_or(0, |v| v.len());
            back += k;
            moved += k;
        }
        turn(&mut [&mut a, &mut b]);
        still = if moved == 0 { still + 1 } else { 0 };
        assert!(still < 200, "still after {sent} there and {back} back");
    }
    assert!(full > 9, "it was full {full} times");
}
