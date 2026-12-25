//! What a DHCP server, and the network's silence, can do to a machine: the lease it gets, keeps
//! and loses, how often it asks, and what a start without one is like.
use super::*;
use std::cell::RefCell;
use std::collections::VecDeque;

const SERVER: [u8; 4] = [10, 0, 0, 2];
const MINE: [u8; 4] = [10, 0, 0, 7];

/// What a DHCP server at `source` answers to `f`, and whether that asks for an offer. It gives
/// `address` and `router`, for ten minutes, and names itself to resolve names; `times` are its
/// T1 and T2.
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
    q.extend([6, 4, 10, 0, 0, 2]);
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

/// Who is asked for in `f` answers the one who asks.
fn arp_answer(f: &[u8]) -> Vec<u8> {
    let mut a = arp_reply(f[38..42].try_into().unwrap());
    a[38..42].copy_from_slice(&f[28..32]);
    a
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
pub fn asks() -> (Box9, NicDevice) {
    on_our_own();
    let (near, far) = crate::cable();
    let mut m = begun(1, near, Instant::now(), true);
    m.net.enable_loopback();
    (m, far)
}

/// A machine that is served by a DHCP server.
struct Served {
    m: Box9,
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
        // What this machine says to its own address stays at home.
        let lo = self.m.net.lo.as_ref().unwrap().iface.ip_addrs();
        let home = [Some([127, 0, 0, 1]), on_card].into_iter().flatten();
        assert!(lo
            .iter()
            .map(|c| c.address())
            .eq(home.map(|a| IpAddress::Ipv4(a.into()))));
        ifc.up.then_some((ifc.addr, ifc.gw))
    }
}

/// What an honest server answers.
fn honest(f: &[u8]) -> Option<Vec<u8>> {
    Some(dhcp_answer(f, SERVER, [MINE, SERVER], [None; 2]))
}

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
        let (n, d) = s.m.socket("udp").unwrap();
        s.m.verb("udp", n, "connect 192.0.2.1!9").unwrap();
        assert_eq!(s.m.write(d, 0, b"x"), Err(p9::E_NETUNREACH));
        let (n, d) = s.m.socket("tcp").unwrap();
        let _ = s.m.verb("tcp", n, "connect 192.0.2.1!9");
        s.m.turn();
        s.m.close(d);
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
                let nic = card_of(&mut m);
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
                let nic = card_of(&mut m);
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
        let (begun, nic) = (m.net.now_ms(), card_of(&mut m));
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
        let (begun, nic) = (m.net.now_ms(), card_of(&mut m));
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

/// The loopback is made after the first lease, and answers for its address like for a later
/// one: what this machine says to itself does not go out on the wire.
#[test]
fn the_loopback_knows_the_first_lease() {
    on_our_own();
    let (near, far) = crate::cable();
    let mut m = begun(1, near, Instant::now(), true);
    let nic = card_of(&mut m);
    let mut f = Answers {
        nic,
        far,
        said: 0,
        lost: None,
        takes: 0,
        late: VecDeque::new(),
    };
    assert!(m.net.first_lease(&mut f, |_| ()));
    m.net.enable_loopback();
    f.far.lose();
    let (ln, _) = listen(&mut m, "*!80");
    let own = format!("{}!80", MINE.map(|b| b.to_string()).join("."));
    dial(&mut m, &own, &mut []).unwrap();
    accept(&mut m, ln, &mut []).unwrap();
    assert_eq!(f.far.lose(), 0);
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
            if m.net.dns_poll(queries[k]).is_none() {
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
