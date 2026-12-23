// /netd -- the Thylacine network daemon (NET-DESIGN.md, the #68 charter).
//
// netd owns the NIC and runs the TCP/IP stack. The Menagerie warden binds it
// NARROWED to the virtio-pci:1 function's allowance (PCI bdf + INTID + a DMA
// pool, nothing else -- I-34); the NIC handles are non-transferable (I-5), so
// the Proc that CLAIMS the device is the Proc that RUNS the stack. This is the
// reconciliation of the charter's "joey spawns netd" with the Menagerie
// warden-binds-narrowed model: netd is just the netdev-pci-driver evolved from
// the ARP-proof demo into the real daemon, conferred exactly the NIC.
//
// netd brings the link up by acquiring a DHCP lease from QEMU's slirp
// (10.0.2.15) -- exercising the whole lower stack (Ethernet TX/RX over the
// BAR-mapped virtqueues, ARP, UDP, and the DHCP client state machine) end-to-end
// through smoltcp (net-2a). net-2b-1 made it a PERSISTENT service (the warden
// leaves it running on READY, via `lifecycle = persistent`). net-2b-2 stood the
// /net 9P server up: after the lease, netd posts /srv/net (9P-mode), then runs a
// combined event loop that multiplexes the 9P server with the smoltcp stack;
// joey mounts /srv/net at /net so the namespace inherits it. net-2c-1 grew the
// static skeleton into the live TCP fid state machine (section 3.4):
// /net/tcp/clone mints a refcounted connection N, the /net/tcp/N/ directory +
// its files appear, Treaddir lists them, and the last clunk frees N. net-2c-2
// (this sub-chunk) makes it LIVE: clone reserves a real smoltcp TCP socket, the
// Net table owns the interface + socket set, writing `ctl` "connect a!p"
// active-opens, status/local/remote report the live socket, and data read/write
// is recv/send. Last clunk frees N; TCP retires privately.
//
// Diagnostics go to the console (`t_putstr`): a warden-spawned driver's stderr
// is /dev/null. A long-lived service signals readiness by writing exactly one
// "READY" line to stdout (the warden's readiness pipe) AFTER all console output
// and AFTER posting its service -- so READY also means "/srv/net is up".

#![no_std]
#![no_main]

extern crate alloc;

use alloc::vec::Vec;

#[global_allocator]
static GLOBAL_ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;

use libdriver::driver::{run, Driver};
use libdriver::resource::BoundResources;
use libdriver::{DeviceId, Error};
use libthyla_rs::io::Write;
use libthyla_rs::time::{sleep, Duration, Instant};
use libthyla_rs::{
    t_close, t_poll, t_set_nonblock, t_srv_accept, TPollFd, T_POLLERR, T_POLLHUP, T_POLLIN,
    T_POLLNVAL, T_POLLOUT,
};
use netdev::{VirtioNetPci, MAX_FRAME};

mod ndb;
mod server;

use smoltcp::iface::{Config, Interface, SocketSet};
use smoltcp::phy::{self, Device, DeviceCapabilities, Medium};
use smoltcp::socket::dhcpv4;
use smoltcp::time::Instant as SmolInstant;
use smoltcp::wire::{EthernetAddress, HardwareAddress, IpCidr};

/// Console-direct diagnostics (T_SYS_PUTS) -- visible regardless of fd wiring.
macro_rules! say {
    ($($a:tt)*) => {{
        let mut s = alloc::format!($($a)*);
        s.push('\n');
        let _ = libthyla_rs::t_putstr(&s);
    }};
}

/// The virtio device-id this driver drives: 1 = net (VIRTIO 1.2 section 5.1).
const VIRTIO_ID_NET: u16 = 1;

/// The Ethernet L2 header length (smoltcp builds the full frame incl. header).
const ETHERNET_HEADER: usize = 14;

/// DHCP poll cadence + bound. A sleep-poll loop (not an IRQ-blocking wait): it
/// cannot hang and is self-bounding, the right shape for a one-shot boot proof.
/// slirp answers DISCOVER/REQUEST immediately and losslessly, so the exchange
/// converges in a few polls; the bound (~5s) is the fail-closed backstop.
const POLL_MS: u64 = 10;
const MAX_POLLS: u32 = 500;

/// The resident loop's idle poll bounds (ms). netd honors smoltcp's poll-delay
/// hint clamped to [MIN, MAX]: the MIN floor forecloses a 0ms spin if the stack
/// ever asks for an immediate re-poll (no busy-spin, #108); the MAX ceiling keeps
/// netd responsive and bounds the idle-wakeup rate. Post-lease with no active
/// sockets the hint is the DHCP renew deadline (minutes), so idle netd wakes
/// ~once/sec. net-2b-2 replaces this loop with the IRQ + 9P-accept event loop.
const IDLE_POLL_MIN_MS: u64 = 50;
/// #291: the re-poll cap while a connection has a pending probe (a deferred read /
/// readiness / accept / connect). On loopback the TCP window-update / delayed-ACK
/// that unblocks a parked bulk sender is driven by `net.poll` with NO 9P frame to
/// wake on, and smoltcp does not expose a prompt-enough timer for it via
/// `poll_delay` (honoring the hint alone only lifted bulk loopback throughput
/// ~1.6x; this cap lifts it ~6x, to ~14 MiB/s). We still honor a SOONER `poll_delay`
/// hint, so this is a ceiling, not a fixed spin. TRADEOFF: while a probe is pending
/// netd re-polls at up to ~500 Hz, so a long-lived idle blocked-reader connection
/// polls faster than the old 50 ms -- bounded by MAX_CONNS and benign at v1.0
/// (transient /net clients; no idle-blocked-reader server in the workload). The
/// v1.x refinement is a loopback-vs-NIC-aware cap (only the lo stack needs the
/// fast re-poll; a NIC read is RX-latency-bounded at IDLE_POLL_MIN_MS as before).
const ACTIVE_POLL_MAX_MS: u64 = 2;
const IDLE_POLL_MAX_MS: u64 = 1000;

// =============================================================================
// smoltcp phy::Device over the virtio-net-pci NIC.
//
// The classic no-alias pattern: the RxToken OWNS its received bytes (a Vec, no
// device borrow), and the TxToken holds the single `&mut nic` borrow. `receive`
// thus hands back both from one `&mut self` without aliasing -- the RX poll
// completes (filling an owned buffer) before the `&mut nic` for the TxToken.
// =============================================================================

struct NicDevice {
    nic: VirtioNetPci,
}

struct NicRxToken {
    frame: Vec<u8>,
}

struct NicTxToken<'a> {
    nic: &'a mut VirtioNetPci,
}

impl Device for NicDevice {
    type RxToken<'a>
        = NicRxToken
    where
        Self: 'a;
    type TxToken<'a>
        = NicTxToken<'a>
    where
        Self: 'a;

    fn receive(&mut self, _t: SmolInstant) -> Option<(Self::RxToken<'_>, Self::TxToken<'_>)> {
        let mut buf = [0u8; MAX_FRAME];
        match self.nic.poll_rx(&mut buf) {
            Some(n) => Some((
                NicRxToken {
                    frame: buf[..n].to_vec(),
                },
                NicTxToken { nic: &mut self.nic },
            )),
            None => None,
        }
    }

    fn transmit(&mut self, _t: SmolInstant) -> Option<Self::TxToken<'_>> {
        Some(NicTxToken { nic: &mut self.nic })
    }

    fn capabilities(&self) -> DeviceCapabilities {
        let mut c = DeviceCapabilities::default();
        c.medium = Medium::Ethernet;
        // The maximum L2 frame `nic.send` accepts -- so smoltcp never builds a
        // frame the NIC would drop, and the derived IP MTU (MAX_FRAME - 14) is
        // exact. The device does its own checksums in software (smoltcp default).
        c.max_transmission_unit = MAX_FRAME;
        c
    }
}

impl phy::RxToken for NicRxToken {
    fn consume<R, F>(self, f: F) -> R
    where
        F: FnOnce(&[u8]) -> R,
    {
        f(&self.frame)
    }
}

impl phy::TxToken for NicTxToken<'_> {
    fn consume<R, F>(self, len: usize, f: F) -> R
    where
        F: FnOnce(&mut [u8]) -> R,
    {
        let n = len.min(MAX_FRAME);
        let mut buf = [0u8; MAX_FRAME];
        let r = f(&mut buf[..n]);
        // Back-pressure-tolerant: `send` self-drains the TX ring and drops the
        // frame only if still full -- acceptable, since smoltcp retransmits.
        let _ = self.nic.send(&buf[..n]);
        r
    }
}

// =============================================================================
// The driver.
// =============================================================================

struct NetD {
    nic: VirtioNetPci,
}

impl Driver for NetD {
    fn probe(res: &BoundResources) -> Result<Self, Error> {
        // The warden must have bound us to the device class we drive: a grant
        // carrying any other identity is a manifest mis-bind -- fail closed
        // before touching hardware (the netdev-pci-driver discipline).
        match DeviceId::parse(&res.compatible) {
            DeviceId::VirtioPci(VIRTIO_ID_NET) => {}
            other => {
                say!(
                    "netd: bound to {} (expected virtio-pci:{}) -- refusing",
                    other.as_string(),
                    VIRTIO_ID_NET
                );
                return Err(Error::NoMatch);
            }
        }
        say!(
            "netd: grant compat={} pci={:?} irq={} dma={:#x}",
            res.compatible,
            res.pci,
            res.irq.len(),
            res.dma_max
        );
        let nic = VirtioNetPci::open().map_err(|e| {
            say!("netd: NIC open failed {:?}", e);
            Error::Hardware
        })?;
        Ok(NetD { nic })
    }

    fn serve(self, _res: &BoundResources) -> Result<(), Error> {
        let mac = self.nic.mac();
        say!(
            "netd: up mac={:02x?} link={} mtu={} -- bringing the link up (DHCP)",
            mac,
            self.nic.link_up(),
            self.nic.mtu()
        );

        let mut device = NicDevice { nic: self.nic };

        // The interface: Ethernet medium, the NIC's MAC, a random transaction
        // seed (the DHCP xid + TCP ISN source; from the kernel CSPRNG).
        let mut config = Config::new(HardwareAddress::Ethernet(EthernetAddress(mac)));
        // Without it whoever guesses them forges an answer, so netd does not run.
        let mut seed = [0u8; 8];
        libthyla_rs::rand::fill_bytes(&mut seed).map_err(|e| {
            say!(
                "netd: no random numbers ({:?}; needs caps = [\"csprng\"]) -- refusing",
                e
            );
            Error::Hardware
        })?;
        config.random_seed = u64::from_le_bytes(seed);

        // smoltcp's clock: a monotonic millisecond count off a base Instant.
        let base = Instant::now();
        let now = |base: &Instant| SmolInstant::from_millis(base.elapsed().as_millis() as i64);

        let mut iface = Interface::new(config, &mut device, now(&base));
        let mut sockets = SocketSet::new(Vec::new());
        let dhcp = dhcpv4::Socket::new();
        let dhcp_handle = sockets.add(dhcp);

        // Bring-up: poll the stack until the DHCP client leases an address. A
        // bounded sleep-poll loop (not an IRQ wait) -- it cannot hang, the right
        // shape for a boot bring-up. slirp answers immediately, so it converges in
        // a few polls; the bound (~5s) is the fail-closed backstop.
        let mut leased = false;
        // The live interface-config snapshot (net-4c): mac + mtu are fixed NIC
        // facts known now; the address / gateway / resolver are filled from the
        // lease below. It seeds the /net/dns socket (ifc.dns, net-4b) and backs
        // the read-only /net/ipifc/0 + /net/ndb views.
        let mut ifc = server::IfConfig::empty();
        ifc.mac = mac;
        ifc.mtu = MAX_FRAME - ETHERNET_HEADER;
        for _ in 0..MAX_POLLS {
            let ts = now(&base);
            iface.poll(ts, &mut device, &mut sockets);

            let event = sockets.get_mut::<dhcpv4::Socket>(dhcp_handle).poll();
            if let Some(dhcpv4::Event::Configured(cfg)) = event
                .filter(|e| matches!(e, dhcpv4::Event::Configured(c) if server::is_ours(c.address)))
            {
                iface.update_ip_addrs(|addrs| {
                    addrs.clear();
                    let _ = addrs.push(IpCidr::Ipv4(cfg.address));
                });
                let router = cfg.router.filter(|r| server::is_host(r.octets()));
                if let Some(router) = router {
                    let _ = iface.routes_mut().add_default_ipv4_route(router);
                }
                // Fold the lease into the ipifc/ndb snapshot (the dynamic path):
                // address/mask/gateway + the primary resolver, read live, never
                // stale (NET-DESIGN section 6, the DHCP-into-config path).
                ifc.addr = cfg.address.address().octets();
                ifc.prefix = cfg.address.prefix_len();
                ifc.gw = router.map(|r| r.octets());
                ifc.dns = cfg.dns_servers.first().map(|d| d.octets());
                ifc.up = true;
                ifc.dynamic = true;
                // The IP MTU is the L2 frame minus the Ethernet header.
                say!(
                    "netd: DHCP lease addr={} router={:?} dns={} ip-mtu={}",
                    cfg.address,
                    cfg.router,
                    cfg.dns_servers.len(),
                    MAX_FRAME - ETHERNET_HEADER
                );
                leased = true;
                break;
            }

            let _ = sleep(Duration::from_millis(POLL_MS));
        }

        if !leased {
            say!(
                "netd: FAIL -- no DHCP lease after {} polls (~{}s)",
                MAX_POLLS,
                MAX_POLLS as u64 * POLL_MS / 1000
            );
            return Err(Error::Hardware);
        }

        say!("netd: PASS -- smoltcp brought the link up via the PCI NIC (DHCP)");

        // Build the connection table around the now-configured stack (it takes
        // ownership of iface + sockets). The DHCP socket stays in the set and
        // keeps its lease alive at L3, but the resident loop does NOT re-drain
        // the dhcp Configured event, so the iface address AND the `ifc` snapshot
        // are both pinned at THIS bring-up lease -- they stay coherent (a DHCP
        // renewal re-application is a v1.x seam). `ifc` carries the lease into
        // the ipifc/ndb views and seeds the resolver socket.
        let mut net = server::Net::new(iface, sockets, base, ifc, Some(dhcp_handle));
        // net-8a: stand up the resident loopback interface (127.0.0.1/8 on its own
        // Loopback device + socket set), so an in-guest client dialing 127.x reaches
        // an in-guest server over the REAL /net path. Serviced by net.poll alongside
        // the NIC; a dial/announce to 127.x routes the connection's socket to it.
        net.enable_loopback();

        // net-3b: a best-effort UDP round-trip through the live /net/udp data
        // path (a DNS query to slirp's resolver), bounded + logged, NEVER a boot
        // gate -- slirp forwards DNS to the host resolver, so a response is
        // environment-dependent. The deterministic /net/udp machinery proof is
        // joey's probe; the deterministic UDP-via-9P round-trip E2E is owed to
        // net-3d (the loopback interface).
        match net.udp_dns_probe(&mut device) {
            server::DnsProbe::Ok { resp_len, ancount } => say!(
                "netd: net-3b UDP round-trip OK (DNS resp {} bytes, ancount={})",
                resp_len,
                ancount
            ),
            server::DnsProbe::NoResponse => say!(
                "netd: net-3b UDP round-trip best-effort: no DNS response (host resolver?) -- /net/udp machinery proven via joey"
            ),
            server::DnsProbe::MintFailed => say!("netd: net-3b UDP probe: udp_clone failed"),
        }

        // net-3c: a best-effort ICMP ping through the live /net/icmp data path
        // (an echo request to slirp's gateway), bounded + logged, NEVER a boot
        // gate -- whether slirp answers a guest echo internally is host-
        // dependent. The deterministic /net/icmp machinery proof is joey's
        // probe; the deterministic in-guest round-trip E2E is owed to net-3d
        // (the loopback interface).
        match net.icmp_ping_probe(&mut device) {
            server::PingProbe::Ok { reply_len } => say!(
                "netd: net-3c ICMP round-trip OK (echo reply {} bytes from gateway)",
                reply_len
            ),
            server::PingProbe::NoResponse => say!(
                "netd: net-3c ICMP round-trip best-effort: no echo reply (slirp host-ping?) -- /net/icmp machinery proven via joey"
            ),
            server::PingProbe::MintFailed => say!("netd: net-3c ICMP probe: icmp_clone failed"),
        }

        // net-4b: a best-effort live A-record query through the shared resolver
        // (the same dns socket /net/dns + cs->dns drive), bounded + logged, NEVER
        // a boot gate -- slirp forwards DNS to the host resolver, so a response is
        // environment-dependent (the net-3b/3c lesson). The deterministic proof of
        // the /net/dns machinery is joey's numeric + ndb probe; the deterministic
        // in-guest deferred-resolution E2E is owed to net-4d (a loopback resolver).
        match net.dns_live_probe(&mut device) {
            server::DnsProbeResult::Ok(ip) => say!(
                "netd: net-4b DNS live query OK ({} -> {}.{}.{}.{})",
                "example.com",
                ip[0],
                ip[1],
                ip[2],
                ip[3]
            ),
            server::DnsProbeResult::NoResponse => say!(
                "netd: net-4b DNS live query best-effort: no answer (host resolver?) -- /net/dns machinery proven via joey"
            ),
            server::DnsProbeResult::NoServer => {
                say!("netd: net-4b DNS live query: no resolver in the lease")
            }
        }

        // net-3d: the DETERMINISTIC in-guest loopback E2E -- three round-trips
        // (TCP inbound-accept, UDP datagram, ICMP echo) over an isolated 127.0.0.1
        // stack. Unlike the host-coupled gateway/DNS probes above, this has NO host
        // coupling, so it is ASSERTED: the PASS line is the boot proof that the
        // net-3a deferred-accept path + the net-3b/c data paths round-trip in-guest.
        let lo = server::loopback_e2e(base);
        if lo.all_ok() {
            say!("netd: net-3d loopback E2E PASS (tcp-accept + udp + icmp, in-guest 127.0.0.1)");
        } else {
            say!(
                "netd: net-3d loopback E2E FAIL (tcp={} udp={} icmp={})",
                lo.tcp,
                lo.udp,
                lo.icmp
            );
        }

        // net-8a: the RESIDENT loopback interface proof -- the dual-stack the live
        // netd runs (NOT the isolated single-stack lo of net-3d). The primary
        // "NIC" is 10.0.0.1 (no 127 route), so the 127.x announce/connect MUST
        // migrate to the resident lo stack to round-trip -- proving ensure_lo_stack
        // + the dual-poll + clean teardown. No host coupling -> ASSERTED.
        let rlo = server::resident_lo_selftest(base);
        if rlo == "PASS" {
            say!("netd: net-8a resident lo E2E PASS (127.x migrate + accept + close-drain + slot reuse + Weft detach + no-leak)");
        } else {
            say!("netd: net-8a resident lo E2E FAIL ({})", rlo);
            return Err(Error::Hardware);
        }

        let close = server::close_retirement_selftest(base);
        if close == "PASS" {
            say!("netd: TCP retirement PASS (admission bound, queued data retained, deadline, handshake close, TIME-WAIT yields and nothing else does)");
        } else {
            say!("netd: TCP retirement FAIL ({})", close);
            return Err(Error::Hardware);
        }

        // net-6a: the DETERMINISTIC in-guest blocking-read self-test -- a TCP
        // connection over the isolated loopback stack, then the three
        // data_recv_outcome states (empty -> WouldBlock [h_read parks], sent ->
        // Data [exact bytes], peer-close -> Eof [recv returns 0]). Proves the
        // EOF-vs-no-data-yet distinction that makes recv() block (net-5 F2). No
        // host coupling -> ASSERTED.
        let rb = server::recv_blocking_e2e(base);
        if rb == "ok" {
            say!("netd: net-6a recv-blocking E2E PASS (WouldBlock/Data/Eof, in-guest 127.0.0.1)");
        } else {
            say!("netd: net-6a recv-blocking E2E FAIL ({})", rb);
        }

        // net-6a-3: the DETERMINISTIC in-guest >=2-concurrent echo SERVER-LOGIC
        // self-test -- announce one listener, accept TWO concurrent clients (the
        // real poll_accepts/accept_swap), echo each client's payload, and verify
        // each client reads back its OWN bytes. The server-side half of what the
        // native net::TcpListener echo server drives. No host coupling -> ASSERTED.
        if server::echo_e2e(base) {
            say!(
                "netd: net-6a-3 echo E2E PASS (2 concurrent accept + bidirectional echo, in-guest)"
            );
        } else {
            say!("netd: net-6a-3 echo E2E FAIL");
        }

        // net-6b: the DETERMINISTIC in-guest readiness self-test -- the netd half
        // of the dev9p.poll bridge (check_ready). Over an established loopback
        // connection: established -> POLLOUT set / POLLIN clear (a poll(POLLIN)
        // would defer, not busy-loop); peer sends -> POLLIN set; peer closes +
        // drains -> POLLIN set (EOF reads as readable, so a poller wakes on a
        // disconnect). No host coupling -> ASSERTED.
        let rd = server::ready_e2e(base);
        if rd == "ok" {
            say!("netd: net-6b ready E2E PASS (POLLOUT/POLLIN/EOF-readable, in-guest 127.0.0.1)");
        } else {
            say!("netd: net-6b ready E2E FAIL ({})", rd);
        }

        // net-4c: the DETERMINISTIC in-guest ipifc self-test -- exercises the
        // /net/ipifc/0/ctl add/remove verbs + the status/local/ndb renders on a
        // throwaway Net (never the live config). No host coupling -> ASSERTED.
        if server::ipifc_e2e(base) {
            say!("netd: net-4c ipifc E2E PASS (add/remove static + status + ndb, in-guest)");
        } else {
            say!("netd: net-4c ipifc E2E FAIL");
        }

        // #293: the connect-sweep disposal self-test -- a stuck connecting socket
        // is REMOVED (not abort()ed), so an abandoned dial to an unreachable host
        // cannot re-ARP forever and starve DNS. Deterministic, no host coupling.
        if server::connect_sweep_selftest(base) {
            say!("netd: #293 connect-sweep selftest PASS (stuck dial socket removed)");
        } else {
            say!("netd: #293 connect-sweep selftest FAIL");
        }
        let dv = server::dial_verdict_selftest(base);
        if dv.is_empty() {
            say!("netd: dial-verdict selftest PASS (refused before the open + swept timeout + never-dialed + established)");
        } else {
            say!("netd: dial-verdict selftest FAIL ({:?})", dv);
        }

        // net-4d: deterministic in-guest proofs of the net-4 surface (no host
        // coupling -> ASSERTED PASS lines, like the loopback/ipifc selftests).
        // (1) the cs/dns/ndb/mask parser battery; (2) the F1 deferred-read guard
        // regression (a second concurrent read never strands the held tag); (3)
        // the net-4b DNS resolution path round-tripping in-guest via a loopback
        // responder (closes the owed deferred-read E2E).
        if server::proto_selftest() {
            say!("netd: net-4d proto selftest PASS (cs/dns/ndb/mask parsers)");
        } else {
            say!("netd: net-4d proto selftest FAIL");
        }
        if server::dns_defer_guard_selftest(base) {
            say!("netd: net-4d dns defer-guard PASS (no lost held-Rread on a 2nd read)");
        } else {
            say!("netd: net-4d dns defer-guard FAIL");
        }
        if server::dns_loopback_e2e(base) {
            say!("netd: net-4d dns loopback E2E PASS (deferred resolve in-guest 127.0.0.1)");
        } else {
            say!("netd: net-4d dns loopback E2E FAIL");
        }

        // Post the /net 9P service (9P-mode) into the boot namespace's /srv
        // BEFORE signaling READY: the warden's READY -> "left running" then also
        // means "/srv/net is posted", so joey (after its warden wait) is
        // guaranteed to find it for the mount. A post failure (most likely a
        // missing MAY_POST_SERVICE -- conferred warden->netd via the persistent
        // lifecycle) is fail-closed: netd does NOT signal READY, the warden logs
        // it as gave-up, and the box still boots (just no /net).
        let listener = match server::post_srv_net() {
            Ok(l) => l,
            Err(()) => {
                say!("netd: FAIL -- could not post /srv/net (MAY_POST_SERVICE?)");
                return Err(Error::Hardware);
            }
        };

        // A persistent service, not a one-shot. Signal readiness LAST: the READY
        // line is what the warden's readiness pipe waits on, so all console
        // output precedes it (the netdev-driver ordering discipline). The
        // manifest's `lifecycle = persistent` then has the warden LEAVE netd
        // running.
        say!("netd: serving /net (9P over /srv/net)");
        let mut out = libthyla_rs::io::stdout();
        let _ = out.write_all(b"READY\n");

        // The resident event loop multiplexes the stack with the /net 9P server.
        // `t_poll` over [listener] + connections wakes on a 9P request; its
        // timeout is smoltcp's poll-delay hint (clamped), so on an idle tick the
        // stack is still serviced (DHCP renew, ARP) at least that often. With an
        // active TCP socket smoltcp's hint is short, so the clamp floor governs
        // (<=50ms RX latency under load). A pollable NIC-IRQ fd for RX-driven
        // wakeups would need a kernel ABI surface (SYS_IRQ_WAIT blocks; it is not
        // pollable) -- deferred; the timeout poll is correct, just not minimal.
        let mut conns: Vec<server::Conn> = Vec::new();
        // `net` (the section-3.4 fid state machine, owning the smoltcp interface
        // + socket set) was built above, after DHCP, so the net-3b UDP probe
        // could run through it; `device` stays local (only `net.poll` borrows it).
        let mut pollfds = [TPollFd::default(); 1 + server::MAX_CONNS];
        loop {
            net.poll(&mut device);

            // Drain + re-apply the DHCP lease event each tick. smoltcp drives the
            // renew/rebind exchange inside net.poll, but the resulting
            // Configured/Deconfigured EVENTS are delivered only via this poll(), and
            // the bring-up apply ran once -- so a real DHCP server's lease expiry
            // (vs slirp's silent auto-renew) would otherwise never reach the live
            // iface address/route/resolver. A delta is rare; log it.
            match net.poll_dhcp() {
                server::DhcpDelta::Renewed {
                    addr,
                    prefix,
                    dns_changed,
                } => say!(
                    "netd: DHCP lease re-applied t={}s addr={}.{}.{}.{}/{} dns_changed={}",
                    base.elapsed().as_secs(),
                    addr[0],
                    addr[1],
                    addr[2],
                    addr[3],
                    prefix,
                    dns_changed
                ),
                server::DhcpDelta::Lost => say!(
                    "netd: DHCP lease LOST t={}s -- link down until re-lease",
                    base.elapsed().as_secs()
                ),
                server::DhcpDelta::None => {}
            }

            // Deliver any deferred accepts whose inbound call has landed: rebind
            // the blocked listen fid onto the accepted connection's ctl and send
            // the held Rlopen (NET-DESIGN 3.4 server side). A reply that cannot be
            // built tears that connection down.
            for d in net.poll_accepts() {
                match conns.iter().position(|c| c.handle() == d.conn_id()) {
                    Some(idx) => {
                        if !conns[idx].complete_accept(&mut net, d) {
                            conns[idx].teardown(&mut net);
                            let _ = unsafe { t_close(conns[idx].handle()) };
                            conns.remove(idx);
                        }
                    }
                    // The issuing connection already closed: free the minted
                    // connection (it has no owner).
                    None => net.discard_accept(d),
                }
            }

            // Deliver any deferred cs/dns reads whose DNS query resolved (net-4b)
            // + any blocking `data` reads whose bytes arrived (net-6a): send the
            // held Rread. A reply that cannot be built tears that connection
            // down. Iterate backward so a remove() does not shift an unvisited
            // lower index. The `||` short-circuits, so poll_data never runs on a
            // conn poll_dns already condemned.
            {
                let mut i = conns.len();
                while i > 0 {
                    i -= 1;
                    if !conns[i].poll_dns(&mut net)
                        || !conns[i].poll_data(&mut net)
                        || !conns[i].poll_writes(&mut net)
                        || !conns[i].poll_weftio(&mut net)
                        || !conns[i].poll_ready(&mut net)
                        || !conns[i].poll_connects(&mut net)
                    {
                        conns[i].teardown(&mut net);
                        let _ = unsafe { t_close(conns[i].handle()) };
                        conns.remove(i);
                    }
                }
            }

            // With a pending accept OR a deferred DNS read OR a blocking data
            // read OR a deferred connect, the event that unblocks it (an inbound
            // SYN / a DNS reply / RX data / a connect SYN-ACK) arrives on the
            // NIC, not a pollable fd -- only a timeout-driven net.poll catches it.
            //
            // #291: while a probe is pending, re-poll at up to ACTIVE_POLL_MAX_MS
            // (honoring a SOONER poll_delay hint), not the flat 50ms the old code
            // forced. On loopback the TCP window-update that unblocks a parked bulk
            // sender is net.poll-driven with no 9P frame to wake on, and smoltcp
            // exposes no prompt timer for it -- so only frequent re-polling catches
            // it. This lifts bulk loopback ~6x (~2.4 -> ~14 MiB/s). See the
            // ACTIVE_POLL_MAX_MS doc for the idle-wakeup tradeoff + the v1.x
            // loopback-vs-NIC-aware refinement.
            let pending = net.has_pending_accepts()
                || conns.iter().any(|c| {
                    c.has_pending_dns()
                        || c.has_pending_reads()
                        || c.has_pending_writes()
                        || c.has_pending_weftio()
                        || c.has_pending_ready()
                        || c.has_pending_connects()
                });
            let delay = if net.behind() {
                0 // frames wait: only see who else wants something
            } else if pending {
                // clamp(1, ..): floor at 1ms so a poll_delay of Some(0) (work due
                // now, which net.poll already drained) cannot become a 0ms t_poll
                // busy-spin -- the same anti-spin intent as the idle branch's floor.
                net.poll_delay_ms()
                    .unwrap_or(ACTIVE_POLL_MAX_MS)
                    .clamp(1, ACTIVE_POLL_MAX_MS)
            } else {
                net.poll_delay_ms()
                    .unwrap_or(IDLE_POLL_MAX_MS)
                    .clamp(IDLE_POLL_MIN_MS, IDLE_POLL_MAX_MS)
            };

            // The listener is asked about only while there is room to accept:
            // at a full pool a waiting connect would keep it readable with the
            // accept skipped, and every poll would return at once.
            let room = conns.len() < server::MAX_CONNS;
            pollfds[0] = TPollFd {
                fd: listener as i32,
                events: if room { T_POLLIN } else { 0 },
                revents: 0,
            };
            let nc = conns.len().min(server::MAX_CONNS);
            for i in 0..nc {
                pollfds[1 + i] = TPollFd {
                    fd: conns[i].handle() as i32,
                    events: if conns[i].held_up() {
                        T_POLLOUT
                    } else {
                        T_POLLIN
                    },
                    revents: 0,
                };
            }
            let nfds = 1 + nc;
            let rc = unsafe { t_poll(pollfds.as_mut_ptr(), nfds, delay as i32) };
            if rc < 0 {
                // Unexpected poll error on otherwise-valid fds: back off so a
                // persistent error cannot become a busy-spin (#108 discipline).
                let _ = sleep(Duration::from_millis(IDLE_POLL_MAX_MS));
                continue;
            }
            if rc == 0 {
                continue; // timeout: re-service the stack
            }

            // Accept a new connection (one per tick is enough; the listener
            // re-fires next iteration if more are pending).
            if room && pollfds[0].revents & T_POLLIN != 0 {
                let h = unsafe { t_srv_accept(listener) };
                if h >= 0 && unsafe { t_set_nonblock(h, true) } == 0 {
                    conns.push(server::Conn::new(h));
                } else if h >= 0 {
                    let _ = unsafe { t_close(h) };
                }
            }

            // Service ready connections backward, so a remove() of a closed
            // connection does not shift an unvisited lower index (the accept
            // above only appended, leaving [0, nc) stable for this pass).
            let mut i = nc;
            while i > 0 {
                i -= 1;
                let pf = pollfds[1 + i];
                // A peer that hung up still has every request it sent run, read to its end
                // (the read finds 0 after its bytes), but no listen open of its waits for a
                // call; only a bad handle goes at once.
                if pf.revents & (T_POLLHUP | T_POLLERR) != 0 {
                    conns[i].hung_up(&mut net);
                }
                let close = pf.revents & T_POLLNVAL != 0
                    || (pf.revents & (T_POLLIN | T_POLLOUT | T_POLLHUP | T_POLLERR) != 0
                        && !conns[i].service(&mut net));
                if close {
                    // Drop this session's connection refs before the Conn dies,
                    // so any /net/tcp/N/ it alone held open is freed (the only
                    // free path besides an explicit clunk).
                    conns[i].teardown(&mut net);
                    let _ = unsafe { t_close(conns[i].handle()) };
                    conns.remove(i);
                }
            }

            // Flush any connect/send the dispatch just enqueued before sleeping,
            // so a SYN/data egresses this tick rather than waiting for the next
            // poll timeout.
            net.poll(&mut device);
        }
    }
}

#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    run::<NetD>()
}
