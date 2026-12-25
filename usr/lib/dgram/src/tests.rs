use super::*;

const NIC: Ip4 = [10, 0, 2, 15];
const FAR: Addr = Addr::new([10, 0, 2, 3], 53);
const HOST: Host = Host {
    nic: Some(NIC),
    nic_max: 1472,
    random: 0,
};

fn table(n: u32) -> Table {
    let mut t = Table::new();
    (0..n).for_each(|i| t.open(i));
    t
}

fn on(t: &mut Table, n: u32, ip: Ip4, port: u16) -> Addr {
    t.announce(n, Addr::new(ip, port), &HOST).unwrap();
    t.local(n).unwrap()
}

fn to(a: Addr) -> Header {
    Header {
        remote: a,
        local: Addr::NONE,
        iface: ANY,
    }
}

fn read(t: &mut Table, n: u32) -> (Header, Vec<u8>) {
    let mut b = [0u8; 2048];
    match t.recv(n, &mut b, true, false) {
        Recv::Data(k) => (
            Header {
                local: Addr::new(
                    get_ip(&b[16..32]).unwrap(),
                    u16::from_be_bytes([b[50], b[51]]),
                ),
                iface: get_ip(&b[32..48]).unwrap(),
                ..Header::get(&b).unwrap()
            },
            b[Header::LEN..k].to_vec(),
        ),
        r => panic!("{r:?}"),
    }
}

#[test]
fn the_header_is_plan_9s() {
    let mut b = [0xaau8; 52];
    Header {
        remote: Addr::new([1, 2, 3, 4], 0x1234),
        local: Addr::new([5, 6, 7, 8], 0x5678),
        iface: [9, 10, 11, 12],
    }
    .put(&mut b);
    let mut want = [0u8; 52];
    for (at, ip) in [(0, [1, 2, 3, 4]), (16, [5, 6, 7, 8]), (32, [9, 10, 11, 12])] {
        want[at + 10] = 0xff;
        want[at + 11] = 0xff;
        want[at + 12..at + 16].copy_from_slice(&ip);
    }
    want[48..].copy_from_slice(&[0x12, 0x34, 0x56, 0x78]);
    assert_eq!(b, want);
    let h = Header::get(&b).unwrap();
    assert_eq!(h.remote, Addr::new([1, 2, 3, 4], 0x1234));
    assert_eq!(h.local.ip, [5, 6, 7, 8]);
    assert_eq!(Header::get(&b[..51]), Err(E_INVAL));
    b[0] = 0x20;
    assert_eq!(Header::get(&b), Err(E_AFNOSUPPORT));
    assert_eq!(Header::get(&[0; 52]).unwrap(), to(Addr::NONE));
    // 0.0.0.0 is a name for this machine, and port 0 on it is nowhere.
    let mut b = [0; 52];
    to(Addr::NONE).put(&mut b);
    assert_eq!(Header::get(&b), Err(E_INVAL));
}

#[test]
fn port_zero_picks_a_free_one_and_says_which() {
    let mut t = table(3);
    assert_eq!(t.local(0), None);
    let a = on(&mut t, 0, LOCALHOST, 0);
    let b = on(&mut t, 1, LOCALHOST, 0);
    assert_eq!((a.port, b.port), (PICK_FIRST, PICK_FIRST + 1));
    let last = Host {
        random: PICK_COUNT - 1,
        ..HOST
    };
    t.announce(2, Addr::NONE, &last).unwrap();
    assert_eq!(t.local(2), Some(Addr::new(ANY, u16::MAX)));
    t.open(3);
    t.announce(3, Addr::NONE, &last).unwrap();
    assert_eq!(t.local(3).unwrap().port, PICK_FIRST + 2, "wraps, skips two");
}

#[test]
fn no_free_port_is_said_so() {
    let mut t = table(PICK_COUNT as u32 + 1);
    for i in 0..PICK_COUNT {
        t.convs[i as usize].as_mut().unwrap().port = PICK_FIRST + i;
    }
    let n = PICK_COUNT as u32;
    assert_eq!(t.announce(n, Addr::NONE, &HOST), Err(E_ADDRINUSE));
    assert_eq!(t.connect(n, FAR, &HOST), Err(E_ADDRINUSE));
    assert_eq!((t.local(n), t.peer(n)), (None, None));
}

#[test]
fn a_port_is_taken_where_addresses_overlap() {
    for (first, second, refused) in [
        (ANY, ANY, true),
        (ANY, LOCALHOST, true),
        (NIC, ANY, true),
        (LOCALHOST, LOCALHOST, true),
        (LOCALHOST, NIC, false),
        (LOCALHOST, [127, 0, 0, 2], false),
    ] {
        let mut t = table(2);
        on(&mut t, 0, first, 700);
        let r = t.announce(1, Addr::new(second, 700), &HOST);
        assert_eq!(r.is_err(), refused, "{first:?} {second:?}");
        if refused {
            assert_eq!(r, Err(E_ADDRINUSE));
            t.close(0);
            on(&mut t, 1, second, 700);
        }
    }
}

#[test]
fn announce_refuses_what_is_not_ours_and_a_second_time() {
    let mut t = table(1);
    for ip in [[10, 0, 2, 16], [255; 4], [224, 0, 0, 1]] {
        assert_eq!(
            t.announce(0, Addr::new(ip, 0), &HOST),
            Err(E_ADDRNOTAVAIL),
            "{ip:?}"
        );
    }
    let none = Host { nic: None, ..HOST };
    assert_eq!(t.announce(0, Addr::new(NIC, 0), &none), Err(E_ADDRNOTAVAIL));
    on(&mut t, 0, LOCALHOST, 7);
    assert_eq!(t.announce(0, Addr::new(LOCALHOST, 8), &HOST), Err(E_INVAL));
    assert_eq!(t.announce(9, Addr::NONE, &HOST), Err(E_INVAL));
}

#[test]
fn a_reader_learns_who_sent_it_and_can_answer() {
    let mut t = table(2);
    let a = on(&mut t, 0, LOCALHOST, 0);
    let b = on(&mut t, 1, ANY, 9000);
    let dst = Addr::new(LOCALHOST, b.port);
    assert_eq!(t.recv(1, &mut [0; 9], false, false), Recv::Empty);
    assert_eq!(t.send(0, Some(&to(dst)), b"hello", &HOST), Ok(Way::Done));
    let (h, d) = read(&mut t, 1);
    assert_eq!((h.remote, h.local, h.iface), (a, dst, LOCALHOST));
    assert_eq!(d, b"hello");
    assert_eq!(t.send(1, Some(&to(h.remote)), b"", &HOST), Ok(Way::Done));
    let (h, d) = read(&mut t, 0);
    assert_eq!((h.remote, d.len()), (dst, 0));
    assert_eq!(t.recv(0, &mut [0; 9], false, false), Recv::Empty);
}

#[test]
fn one_conversation_on_every_address_hears_both_worlds() {
    let mut t = table(2);
    on(&mut t, 0, ANY, 9000);
    t.send(1, Some(&to(Addr::new(NIC, 9000))), b"own", &HOST)
        .unwrap();
    t.arrive(FAR, Addr::new(NIC, 9000), b"far", &HOST);
    let (h, d) = read(&mut t, 0);
    assert_eq!((h.remote.ip, h.local.ip, &d[..]), (NIC, NIC, &b"own"[..]));
    let (h, d) = read(&mut t, 0);
    assert_eq!((h.remote, h.iface, &d[..]), (FAR, NIC, &b"far"[..]));
}

#[test]
fn an_address_announced_is_the_only_one_heard() {
    let mut t = table(2);
    on(&mut t, 0, LOCALHOST, 9000);
    let other = Addr::new(NIC, 9000);
    t.connect(1, other, &HOST).unwrap();
    t.send(1, None, b"x", &HOST).unwrap();
    assert!(!t.level(0).readable);
    assert!(t.level(1).failed, "nobody has that port at that address");
}

#[test]
fn a_connected_conversation_hears_its_peer_only() {
    let mut t = table(3);
    let me = on(&mut t, 0, LOCALHOST, 0);
    let peer = on(&mut t, 1, LOCALHOST, 0);
    let early = to(me);
    t.send(2, Some(&early), b"stranger, early", &HOST).unwrap();
    t.send(1, Some(&early), b"peer, early", &HOST).unwrap();
    t.connect(0, peer, &HOST).unwrap();
    t.send(2, Some(&early), b"stranger, late", &HOST).unwrap();
    assert_eq!(read(&mut t, 0).1, b"peer, early");
    assert!(!t.level(0).readable, "a stranger must not wake a poll");
    assert_eq!(t.conv(0).unwrap().queued, 0);
    t.send(1, Some(&early), b"peer, late", &HOST).unwrap();
    assert_eq!(read(&mut t, 0).1, b"peer, late");
}

#[test]
fn from_the_network_only_the_peer_at_the_address_it_was_told() {
    let mut t = table(1);
    t.connect(0, FAR, &HOST).unwrap();
    let me = t.local(0).unwrap();
    assert_eq!(me, Addr::new(NIC, PICK_FIRST));
    for (from, at) in [
        (Addr::new(FAR.ip, 54), me),
        (Addr::new([10, 0, 2, 4], 53), me),
        (FAR, Addr::new([10, 0, 2, 255], me.port)),
        (FAR, Addr::new(NIC, me.port + 1)),
    ] {
        t.arrive(from, at, b"x", &HOST);
        assert!(!t.level(0).readable, "{from:?} {at:?}");
    }
    t.arrive(FAR, me, b"answer", &HOST);
    assert_eq!(read(&mut t, 0).1, b"answer");
}

#[test]
fn a_datagram_that_forges_this_machine_is_dropped() {
    let mut t = table(1);
    on(&mut t, 0, ANY, 9000);
    let at = Addr::new(NIC, 9000);
    t.arrive(Addr::new(LOCALHOST, 1), at, b"x", &HOST);
    t.arrive(Addr::new(NIC, 1), at, b"x", &HOST);
    t.arrive(FAR, Addr::new(LOCALHOST, 9000), b"x", &HOST);
    // An answer to nobody would go to a program of this machine's.
    for ip in [ANY, [0, 0, 0, 9], [224, 0, 0, 1], [255; 4]] {
        t.arrive(Addr::new(ip, 1), at, b"x", &HOST);
    }
    assert!(!t.level(0).readable);
    t.arrive(FAR, at, b"x", &HOST);
    assert!(t.level(0).readable);
}

#[test]
fn the_end_a_conversation_has() {
    let mut t = table(1);
    assert!(!t.has(0, Addr::NONE));
    on(&mut t, 0, ANY, 9000);
    t.connect(0, FAR, &HOST).unwrap();
    for (ip, port, has) in [
        (ANY, 9000, true),
        (ANY, 0, true),
        (ANY, 9001, false),
        (NIC, 9000, false),
    ] {
        assert_eq!(t.has(0, Addr::new(ip, port)), has, "{ip:?} {port}");
    }
}

#[test]
fn a_closed_port_is_told_once_and_only_to_the_connected() {
    let mut t = table(2);
    let closed = Addr::new(LOCALHOST, 9);
    t.connect(0, closed, &HOST).unwrap();
    assert_eq!(t.send(0, None, b"x", &HOST), Ok(Way::Done));
    let l = t.level(0);
    assert!(l.failed && l.readable);
    // A read that already has bytes to answer with leaves it for the next.
    assert_eq!(
        t.recv_rest(0, &mut [0; 4], false, false),
        Recv::Fail(E_CONNREFUSED)
    );
    assert_eq!(
        t.recv(0, &mut [0; 4], false, false),
        Recv::Fail(E_CONNREFUSED)
    );
    assert_eq!(t.recv(0, &mut [0; 4], false, false), Recv::Empty);
    t.send(0, None, b"x", &HOST).unwrap();
    assert_eq!(t.send(0, None, b"x", &HOST), Err(E_CONNREFUSED));
    assert_eq!(t.send(1, Some(&to(closed)), b"x", &HOST), Ok(Way::Done));
    assert!(!t.level(1).failed);
}

#[test]
fn where_a_write_may_go() {
    let mut t = table(2);
    let far = to(FAR);
    assert_eq!(t.send(0, None, b"x", &HOST), Err(E_DESTADDRREQ));
    assert_eq!(
        t.send(0, Some(&to(Addr::NONE)), b"x", &HOST),
        Err(E_DESTADDRREQ)
    );
    assert_eq!(
        t.send(0, Some(&to(Addr::new(FAR.ip, 0))), b"x", &HOST),
        Err(E_INVAL)
    );
    assert_eq!(t.local(0), None, "a refused write takes no port");
    let from = Addr::new(NIC, PICK_FIRST);
    let out = Ok(Way::Out { from, to: FAR });
    assert_eq!(t.send(0, Some(&far), b"x", &HOST), out);
    assert_eq!(t.local(0), Some(Addr::new(ANY, PICK_FIRST)));
    t.connect(0, FAR, &HOST).unwrap();
    assert_eq!(t.send(0, None, b"x", &HOST), out);
    assert_eq!(t.send(0, Some(&far), b"x", &HOST), out);
    let other = to(Addr::new(FAR.ip, 54));
    assert_eq!(t.send(0, Some(&other), b"x", &HOST), Err(E_ISCONN));
    t.disconnect(0);
    assert_eq!(
        (t.peer(0), t.local(0)),
        (None, Some(Addr::new(ANY, PICK_FIRST)))
    );
    assert!(t.send(0, Some(&other), b"x", &HOST).is_ok());
    assert_eq!(t.connect(1, Addr::new(FAR.ip, 0), &HOST), Err(E_INVAL));
}

#[test]
fn the_source_address_fits_the_way() {
    let none = Host { nic: None, ..HOST };
    let moved = Host {
        nic: Some([10, 0, 2, 99]),
        ..HOST
    };
    let mut t = table(3);
    on(&mut t, 0, LOCALHOST, 0);
    on(&mut t, 1, NIC, 0);
    let far = to(FAR);
    assert_eq!(t.send(0, Some(&far), b"x", &HOST), Err(E_INVAL));
    assert_eq!(t.connect(0, FAR, &HOST), Err(E_INVAL));
    assert_eq!(t.send(1, Some(&far), b"x", &moved), Err(E_ADDRNOTAVAIL));
    assert_eq!(t.send(2, Some(&far), b"x", &none), Err(E_NETUNREACH));
    assert_eq!(t.connect(2, FAR, &none), Err(E_NETUNREACH));
    assert_eq!(t.local(2), None);
    let as_ = |ip| Header {
        local: Addr::new(ip, 0),
        ..far
    };
    assert!(t.send(2, Some(&as_(NIC)), b"x", &HOST).is_ok());
    assert_eq!(
        t.send(2, Some(&as_([10, 0, 2, 7])), b"x", &HOST),
        Err(E_ADDRNOTAVAIL)
    );
    assert_eq!(t.send(2, Some(&as_(LOCALHOST)), b"x", &HOST), Err(E_INVAL));
    let forged = Header {
        remote: Addr::new(LOCALHOST, 9000),
        local: FAR,
        iface: ANY,
    };
    assert_eq!(
        t.send(2, Some(&forged), b"x", &HOST),
        Err(E_ADDRNOTAVAIL),
        "not inside this machine either"
    );
    assert_eq!(t.send(0, Some(&as_(NIC)), b"x", &HOST), Err(E_ADDRNOTAVAIL));
}

#[test]
fn too_large_is_refused_not_cut() {
    let mut t = table(2);
    let b = on(&mut t, 0, LOCALHOST, 0);
    let big = vec![7u8; MAX_PAYLOAD + 1];
    assert_eq!(t.send(1, Some(&to(b)), &big, &HOST), Err(E_MSGSIZE));
    assert!(t.send(1, Some(&to(b)), &big[1..], &HOST).is_ok());
    let mut out = vec![0u8; MAX_PAYLOAD + 9];
    assert_eq!(t.recv(0, &mut out, false, false), Recv::Data(MAX_PAYLOAD));
    assert_eq!(
        t.send(1, Some(&to(FAR)), &big[..1473], &HOST),
        Err(E_MSGSIZE)
    );
    assert!(t.send(1, Some(&to(FAR)), &big[..1472], &HOST).is_ok());
}

#[test]
fn a_short_buffer_gets_the_first_part_and_peek_takes_nothing() {
    let mut t = table(2);
    let b = on(&mut t, 0, LOCALHOST, 0);
    t.send(1, Some(&to(b)), b"abcdef", &HOST).unwrap();
    t.send(1, Some(&to(b)), b"next", &HOST).unwrap();
    let mut out = [0u8; 60];
    assert_eq!(t.recv(0, &mut out[..51], true, false), Recv::Fail(E_INVAL));
    assert_eq!(t.recv(0, &mut out[..4], false, true), Recv::Data(4));
    assert_eq!(&out[..4], b"abcd");
    assert_eq!(t.recv(0, &mut out[..55], true, true), Recv::Data(55));
    assert_eq!(&out[52..55], b"abc");
    assert_eq!(t.recv(0, &mut out[..2], false, false), Recv::Data(2));
    assert_eq!(t.recv(0, &mut out, false, false), Recv::Data(4));
    assert_eq!(&out[..4], b"next");
    assert_eq!(t.recv(0, &mut out, false, false), Recv::Empty);
}

#[test]
fn a_full_queue_drops_the_newcomer_and_counts_it() {
    let mut t = table(2);
    let b = on(&mut t, 0, LOCALHOST, 0);
    let fits = QUEUE_BYTES / PACKET_COST;
    for _ in 0..fits + 3 {
        assert_eq!(t.send(1, Some(&to(b)), b"", &HOST), Ok(Way::Done));
    }
    assert_eq!(t.dropped(), 3);
    for _ in 0..fits {
        assert_eq!(t.recv(0, &mut [], false, false), Recv::Data(0));
    }
    assert_eq!(t.recv(0, &mut [], false, false), Recv::Empty);
    assert_eq!(t.conv(0).unwrap().queued, 0);
}

#[test]
fn hangup_ends_it_and_frees_the_port() {
    let mut t = table(2);
    let b = on(&mut t, 0, LOCALHOST, 700);
    t.send(1, Some(&to(b)), b"x", &HOST).unwrap();
    t.hangup(0);
    assert_eq!(t.recv(0, &mut [0; 4], false, false), Recv::End);
    assert_eq!(t.send(0, Some(&to(b)), b"x", &HOST), Err(E_PIPE));
    assert_eq!(t.connect(0, b, &HOST), Err(E_INVAL));
    assert_eq!(t.announce(0, b, &HOST), Err(E_INVAL));
    let l = t.level(0);
    assert!(l.readable && !l.writable && !l.failed);
    t.open(2);
    on(&mut t, 2, LOCALHOST, 700);
}

#[test]
fn the_network_delivers_only_where_it_can_be_heard() {
    let mut t = table(4);
    assert_eq!(t.nic_port(0), None);
    on(&mut t, 0, LOCALHOST, 700);
    on(&mut t, 1, ANY, 701);
    on(&mut t, 2, NIC, 702);
    t.connect(3, Addr::new(LOCALHOST, 700), &HOST).unwrap();
    assert_eq!(
        [0, 1, 2, 3].map(|n| t.nic_port(n)),
        [None, Some(701), Some(702), None]
    );
    t.disconnect(3);
    assert_eq!(t.nic_port(3), Some(PICK_FIRST));
    t.hangup(1);
    assert_eq!(t.nic_port(1), None);
}

#[test]
fn zeros_as_a_destination_are_this_machine() {
    let mut t = table(2);
    on(&mut t, 0, LOCALHOST, 700);
    t.send(1, Some(&to(Addr::new(ANY, 700))), b"x", &HOST)
        .unwrap();
    assert_eq!(read(&mut t, 0).1, b"x");
    t.connect(1, Addr::new(ANY, 700), &HOST).unwrap();
    assert_eq!(t.peer(1), Some(Addr::new(LOCALHOST, 700)));
    assert_eq!(t.local(1).unwrap().ip, LOCALHOST);
    t.send(1, Some(&to(Addr::new(ANY, 700))), b"y", &HOST)
        .unwrap();
    assert_eq!(read(&mut t, 0).1, b"y");
}

#[test]
fn a_new_directory_under_an_old_number_starts_empty() {
    let mut t = table(2);
    let b = on(&mut t, 0, LOCALHOST, 700);
    t.send(1, Some(&to(b)), b"x", &HOST).unwrap();
    t.close(0);
    assert_eq!(t.recv(0, &mut [0; 4], false, false), Recv::End);
    t.open(0);
    assert_eq!((t.local(0), t.level(0).readable), (None, false));
}
