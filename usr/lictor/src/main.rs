//! Boot-trusted seat owner. Tapestry receives only a DMA allowance and the
//! normal broker connection; display/input hardware never leaves this process.
#![no_std]
#![no_main]
extern crate alloc;
use alloc::{vec::Vec, vec};
use libdriver::{driver::{run, Driver}, resource::BoundResources, Error};
use libthyla_rs::{io::Write, *};
use lictor::{backend::{gpu::Gpu, input::InputDev, intake, screen::Screen, device::{Device, Presentation, Retire},
    server::Conn, seat::{Seat, Input}}, choice::Choice, endpoint as ep, follow, gap::{self, Gap, Glass, Next}, gpu_api::{admit, met, Met, Request, Stats}, news, rest::Left, wire::Wire};
#[global_allocator]
static ALLOCATOR: libthyla_rs::alloc::ThylaAlloc = libthyla_rs::alloc::ThylaAlloc;
const MAX_CONNS: usize = 16;
/// The peer on a broker connection, and whom the kernel designates.
struct Peer { info: TSrvPeerInfo, designated: ep::Message, known: bool, seen: bool }
impl Peer {
    fn of(fd: i64) -> Self {
        let mut designated = ep::Message::default();
        let known = ep::call(ep::CLIENT, &mut designated).is_ok();
        let mut info = TSrvPeerInfo::default();
        let seen = unsafe { t_srv_peer(fd, &mut info) } == 0;
        Self { info, designated, known, seen }
    }
    /// Alive, and the compositor the kernel designates now.
    fn designated(&self) -> bool {
        self.seen && self.info.alive != 0 && self.known
            && self.info.pid == self.designated.code && self.info.stripes == self.designated.sequence
    }
    fn refused(&self) {
        lictor::backend::diagnostic(&alloc::format!("lictor: peer refused pid={} designated={} known={} alive={}\n",
            self.info.pid, self.designated.code, self.known, self.info.alive));
    }
}
/// The gap's hands on the device and the screen (`gap::Gap::pass`).
struct Hands<'a> {
    device: &'a mut Device,
    screen: &'a mut Screen,
    generation: u64,
    /// The pointer on the glass can only be the gone compositor's.
    pointer: bool,
}
impl Glass for Hands<'_> {
    fn seen(&self) -> gap::Seen {
        let gpu = &self.device.gpu;
        gap::Seen { dead: gpu.engine_dead(), takes_commands: gpu.takes_commands(),
            field_ready: self.screen.field_ready(), field_shown: self.screen.field_shown(),
            off_frame: matches!(self.device.presentation, Presentation::None),
            pointer: self.pointer && gpu.cursor_hideable(), generation: self.generation }
    }
    fn stalls(&self) -> u32 { self.device.gpu.stalls() }
    fn late_answer(&mut self, stall: u32) -> Option<bool> { self.device.gpu.late_answer(stall) }
    fn ask(&mut self, next: Next) -> Result<(), Met> {
        #[cfg(feature = "test-mode")]
        self.device.test_gap_late_next();
        let gpu = &mut self.device.gpu;
        let stalls = gpu.stalls();
        let asked = match next {
            Next::Upload => self.screen.upload_field(gpu),
            Next::Bind => self.screen.bind_field(gpu),
            Next::Flush => self.screen.flush_field(gpu),
            Next::Off => gpu.set_scanout(0, 0, 0),
            Next::Pointer => gpu.cursor_hide_output(0),
            Next::Wait | Next::Retire => return Ok(()),
        };
        let asked = asked.map_err(|_| if next == Next::Pointer && gpu.cursor_stalled() { Met::Stalled }
            else { met(gpu.engine_dead(), stalls, gpu.stalls()) });
        #[cfg(feature = "test-mode")]
        self.device.test_gap_late_over();
        asked
    }
    fn answered(&mut self, asked: Next, failed: Option<Met>, late: bool) {
        #[cfg(feature = "test-mode")]
        if late { self.device.test_gap_late_said(asked, failed.is_none()); }
        match (asked, failed) {
            (Next::Upload, None) => self.screen.field_uploaded(true),
            (Next::Upload, Some(Met::Refused)) => self.screen.field_uploaded(false),
            (Next::Bind, Some(Met::Refused)) => self.screen.field_down(),
            (Next::Bind | Next::Off, None) => {
                self.device.presentation = Presentation::None;
                if late { self.device.gpu.scanout_taken(); }
                if asked == Next::Off {
                    lictor::backend::diagnostic(
                        "lictor: the neutral field was refused; scanout 0 is disabled until a compositor presents\n");
                }
            }
            (Next::Pointer, None) if late => self.device.gpu.cursor_upload_taken(),
            (Next::Pointer, None) => lictor::backend::diagnostic("lictor: the gone compositor's pointer is off the screen\n"),
            _ => {}
        }
    }
}
struct Lictor {
    // Preserve this order: the device reset precedes all private DMA release.
    device: Device,
    screen: Screen,
    inputs: Vec<Input>,
    seat: Seat,
    /// Readable once the input thread has queued something since the last drain.
    wake: i64,
    /// `/dev/seat`: readable while the kernel has news of the seat or of the
    /// compositor it designates that STATUS or CLIENT has not told.
    news: i64,
    /// Readable while there is news of the keyboard's layout (follow.rs).
    keymap: i64,
    /// Present only on the two-disk card profile, until EOF or fault.
    card_reader: bool,
    #[cfg(feature = "test-mode")]
    loss_after_ms: Option<u64>,
}
impl Driver for Lictor {
    fn probe(resources: &BoundResources) -> Result<Self, Error> {
        let mut status = ep::Message::default();
        ep::call(ep::STATUS, &mut status).map_err(|_| Error::Hardware)?;
        let (restarted, card_reader) = lictor::notice::launch(env::args().skip(2)).ok_or(Error::BadField)?;
        if card_reader {
            // Validate before opening a single device. Never accept an
            // unrelated handle which happened to reuse a missing fd.
            let mut stat = core::mem::MaybeUninit::<fs::Metadata>::uninit();
            // SAFETY: fstat fills a complete repr(C) object on success.
            if unsafe { t_fstat(3, stat.as_mut_ptr().cast()) } < 0 { return Err(Error::BadField); }
            let stat = unsafe { stat.assume_init() };
            if stat.mode() & T_S_IFMT != 0o010000 || stat.qid_path() == 0 { return Err(Error::BadField); }
        }
        let mut gpu = Gpu::probe(0x0080_0000, 0x0150_0000, 0x0220_0000, 0x0151_0000, !restarted)?;
        let windows = [(0x00e0_0000, 0x0152_0000), (0x0160_0000, 0x0153_0000), (0x01c0_0000, 0x0154_0000)];
        // This QEMU backend qualifies one GPU and at most three input
        // functions. Never silently ignore a granted input device.
        let count = resources.pci_extra.len();
        if resources.pci.is_none() || count == 0 || count > windows.len() { return Err(Error::Hardware); }
        let mut inputs = Vec::new();
        let mut devices = Vec::new();
        for (index, &(bar, dma)) in windows[..count].iter().enumerate() {
            let device = InputDev::probe(index as u32, bar, dma)?;
            inputs.push(Input::new(&device));
            devices.push(device);
        }
        if inputs.iter().filter(|i| i.keyboard).count() != 1 { return Err(Error::Hardware); }
        let screen = Screen::new(&mut gpu, lictor::backend::screen::declared_scale())?;
        #[cfg_attr(not(feature = "test-mode"), allow(unused_mut))]
        let mut device = Device::new(gpu, 0)?;
        #[cfg(feature = "test-mode")]
        let loss_after_ms = {
            let mut buf = [0u8; 1024];
            let line = lictor::backend::bootargs(&mut buf);
            device.test_declare(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_LEVERS_WORD));
            device.test_declare_chained(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_CHAINED_WORD));
            device.test_declare_restore(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_RESTORE_WORD));
            device.test_declare_set_aside(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_SET_ASIDE_WORD));
            device.test_declare_gap_late(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_GAP_LATE_WORD));
            device.test_declare_stall_for(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_STALL_FOR_WORD));
            intake::test::declare_deaf(lictor::gpu_api::bootarg_declared(line, lictor::gpu_api::TEST_DEAF_WORD));
            lictor::notice::test_delay(line, card_reader)
        };
        // SAFETY: a path literal and its length.
        let news = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/dev/seat".as_ptr(), 9, T_OREAD) };
        if news < 0 {
            lictor::backend::diagnostic(&alloc::format!("lictor: /dev/seat did not open ({})\n", news));
            return Err(Error::Hardware);
        }
        let keymap = follow::start(follow::bootargs(&mut [0; 1024])).map_err(|_| Error::Hardware)?;
        // The input devices go to their own thread, so a GPU wait here never leaves a
        // ring undrained. Last: nothing after it can fail the probe.
        let wake = intake::start(devices)?;
        Ok(Self { device, screen, inputs, seat: Seat::default(), wake, news, keymap, card_reader,
            #[cfg(feature = "test-mode")] loss_after_ms })
    }
    fn serve(mut self, _resources: &BoundResources) -> Result<(), Error> {
        let srv = unsafe { t_open(T_WALK_OPEN_FROM_ROOT, b"/srv".as_ptr(), 4, T_OPATH) };
        if srv < 0 { return Err(Error::Hardware); }
        let listener = unsafe { t_walk_create(srv, b"lictor".as_ptr(), 6, T_OREAD, 0) };
        unsafe { t_close(srv); }
        if listener < 0 { lictor::backend::diagnostic("lictor: listener post refused\n"); return Err(Error::Hardware); }
        lictor::backend::diagnostic("lictor: broker posted\n");
        // build.sh's TEST_LEVERS verdict greps the built binary for this
        // line's text: present here, absent from a production build.
        #[cfg(feature = "test-mode")]
        lictor::backend::diagnostic("lictor: test levers compiled in (the test-mode feature; never in a production build)\n");
        let mut reader = self.card_reader.then_some(3i64);
        #[cfg(feature = "test-mode")]
        let writer = if let Some(delay) = self.loss_after_ms {
            // SAFETY: this test process owns both ends. No session
            // command can arm it and the pipe carries no bytes.
            let (r, w) = unsafe { t_pipe() };
            if r < 0 { return Err(Error::Hardware); }
            reader = Some(r);
            Some((w, delay))
        } else { None };
        // Narrowed hardware drivers are leaves. Warden starts the DMA-only
        // compositor after this readiness signal and stamps its kernel role.
        libthyla_rs::io::stdout().write_all(b"READY\n").map_err(|_| Error::Hardware)?;
        #[cfg(feature = "test-mode")]
        let mut shot = writer.map(|(w, delay)| (w, now_ms().saturating_add(delay)));
        let mut conns: Vec<Conn> = Vec::new();
        #[cfg(feature = "test-mode")]
        let mut witnessed_park = 0;
        // Takes served per news queue (news.rs): counted only when one ran.
        let mut takes = [0u64; news::QUEUES];
        // A compositor's death to its successor's first frame, and the designated
        // peers held early in it.
        let mut gap: Option<Gap> = None;
        let mut held: Vec<i64> = Vec::new();
        #[cfg(feature = "test-mode")]
        let mut rested = false;
        loop {
            self.seat.input(&mut self.inputs);
            #[cfg(feature = "test-mode")]
            if core::mem::take(&mut self.seat.test_blind) { self.device.test_blind_loop(); }
            self.device.reap();
            self.seat.step(&mut self.device, &mut self.screen, &mut self.inputs);
            let open = conns.len() + held.len();
            if open == 0 && self.seat.awaits_cancellation() {
                let mut client = ep::Message::default();
                let named = ep::call(ep::CLIENT, &mut client).is_ok().then_some(client.sequence);
                if self.seat.acknowledge_absent(named, open) {
                    lictor::backend::diagnostic(&alloc::format!(
                        "lictor: no compositor lives to acknowledge the cancellation generation={}\n", self.seat.generation));
                }
            }
            // After the seat's look at the chord, so a pass's device time
            // never stands before it; outside any request, so a stall met
            // here is no request's.
            if self.seat.phase == 0 { self.device.pay_owed_frees(); }
            // After the owed frees' reap; before the screen follows its display,
            // which it does not while the field may be shown.
            if self.seat.phase == 0 {
                if let Some(mut g) = gap.take() {
                    if self.gap_pass(&mut g) {
                        for fd in held.drain(..) {
                            let peer = Peer::of(fd);
                            if peer.designated() && self.device.bind_owner(peer.info.stripes) && conns.len() < MAX_CONNS {
                                lictor::backend::diagnostic("lictor: accepted compositor peer\n");
                                conns.push(Conn::new(fd));
                            } else {
                                peer.refused();
                                unsafe { t_close(fd); }
                            }
                        }
                    }
                    gap = Some(g);
                }
                // What earlier compositors left ends on its own time, and never
                // beside a retire that keeps the next one waiting.
                if gap.as_ref().is_none_or(|g| g.retired) { self.device.retire_leftover(); }
            }
            // Only while no trusted episode is up, beginning or owed its
            // restoration: entering one must find the screen whole.
            if self.seat.phase == 0 { self.screen.follow(&mut self.device.gpu); }
            for conn in &mut conns {
                conn.advance(&self.device);
                #[cfg(feature = "test-mode")]
                if self.seat.phase == 0 {
                    if let Some((_, req)) = conn.pending.as_ref() { self.device.test_latch_consider(req); }
                }
                let runnable = conn.pending.as_ref().is_some_and(|(_, req)| {
                    // A failed seat parks normal work exactly like a live
                    // episode: it recovers to NORMAL, and an error reply here
                    // would make the compositor give up on a display that is
                    // about to come back.
                    admit(req, self.seat.phase, self.device.retirement_hold(req), self.device.takes(req), conn.parked_ms())
                });
                if !runnable {
                    #[cfg(feature = "test-mode")]
                    if conn.pending.is_some() && self.seat.phase == 1
                        && witnessed_park != self.seat.generation {
                        // This thread alone can ACK the hardware seat. Logging
                        // before that ACK cannot race entry to EXCLUSIVE.
                        lictor::backend::diagnostic("lictor: ordinary GPU RPC parked before cancellation ACK\n");
                        witnessed_park = self.seat.generation;
                    }
                    continue;
                }
                let (sequence, request) = conn.pending.take().unwrap();
                let stalls_begun = self.device.gpu.stalls();
                #[cfg(feature = "test-mode")]
                let shot = self.device.test_stall_ride(conn.fd);
                let result = match request {
                    Request::InputInfo { index } => {
                        let info = self.inputs.get(index as usize).map(|i| i.info);
                        let mut bytes = Vec::new(); info.put(&mut bytes); Ok(bytes)
                    }
                    Request::InputDrain { index } => {
                        let mut bytes = Vec::new();
                        if let Some(input) = self.inputs.get_mut(index as usize) {
                            // The seat and the events in one reply: a client
                            // that asks the seat and then drains can have a
                            // whole episode between its two requests.
                            let events = input.events.take();
                            if let Some(t) = takes.get_mut(index as usize) { *t += 1; }
                            let reply: lictor::gpu_api::Drained = (self.seat.generation, self.seat.phase, events);
                            reply.put(&mut bytes); Ok(bytes)
                        } else { Err(Error::BadField) }
                    }
                    Request::SeatState => {
                        let mut bytes = Vec::new(); (self.seat.generation, self.seat.phase).put(&mut bytes); Ok(bytes)
                    }
                    Request::SeatQuiesced { generation } => {
                        // Recheck designation at use, not just connection accept.
                        let mut peer = TSrvPeerInfo::default();
                        let mut designated = ep::Message::default();
                        let known = ep::call(ep::CLIENT, &mut designated).is_ok();
                        if !known || unsafe { t_srv_peer(conn.fd, &mut peer) } != 0
                            || peer.alive == 0 || peer.pid != designated.code || peer.stripes != designated.sequence {
                            Err(Error::Hardware)
                        } else {
                            let accepted = self.seat.acknowledge_cancellation(generation);
                            let mut bytes = Vec::new(); accepted.put(&mut bytes); Ok(bytes)
                        }
                    }
                    Request::Keymap { word } if self.seat.phase == 0 => {
                        match core::str::from_utf8(&word).ok().and_then(Choice::parse) {
                            Some(choice) => follow::choose(&choice).map(|()| Vec::new()).map_err(|_| Error::BadField),
                            None => Err(Error::BadField),
                        }
                    }
                    request if self.seat.phase == 0 => {
                        let taken = match request {
                            Request::TakeCompletions => Some(news::COMPLETIONS),
                            Request::TakeVindications => Some(news::VINDICATIONS),
                            _ => None,
                        };
                        let result = self.device.execute(conn.fd, request);
                        if let (Some(q), true) = (taken, result.is_ok()) { takes[q] += 1; }
                        result
                    }
                    _ => Err(Error::Hardware),
                };
                #[cfg(feature = "test-mode")]
                if shot { self.device.test_stall_settle(); }
                conn.finish(sequence, Stats { stalls_begun, ..Stats::from(&self.device.gpu) }, result);
            }
            #[cfg(feature = "test-mode")]
            for conn in conns.iter().filter(|c| !c.alive()) { self.device.test_stall_forget(conn.fd); }
            conns.retain(Conn::alive);
            // Any client bind takes scanout 0 from the field; the successor's
            // first one ends the gap.
            if self.device.take_bound() {
                self.screen.field_down();
                if gap.as_ref().is_some_and(|g| g.retired) { gap = None; }
            }
            // Whom the kernel designates now, asked in every pass and last in it: an
            // answer anything got is one `/dev/seat` no longer reports.
            let mut designated = ep::Message::default();
            let named = ep::call(ep::CLIENT, &mut designated).is_ok();
            // The owner's last connection gone: is the compositor? The kernel
            // stops naming it at its death, and names no other before. The last
            // hang-up can be seen first: then the file reports the death.
            if conns.is_empty() && self.device.owner() != 0 && gap.as_ref().is_none_or(|g| g.retired)
                && named && designated.sequence != self.device.owner() {
                gap = Some(self.gap_begins());
            }
            // Not past `HOLD_MS`: refused, a start ends and is tried again.
            let holds = gap.as_ref().is_some_and(|g| g.holds(now_ms()));
            held.retain(|&fd| {
                let mut info = TSrvPeerInfo::default();
                let alive = unsafe { t_srv_peer(fd, &mut info) } == 0 && info.alive != 0;
                if alive && holds { return true; }
                if alive { Peer::of(fd).refused(); }
                unsafe { t_close(fd); }
                false
            });
            // After every request of the pass, so news reads the state those
            // requests were answered from.
            let stats = Stats::from(&self.device.gpu);
            let mut facts = news::Facts { seat: (self.seat.generation, self.seat.phase),
                engine: (stats.engine, stats.stalls), display: (stats.display_events, stats.restores_blank),
                card_lost: self.screen.card_lost(), takes, ..news::Facts::default() };
            for (ready, input) in facts.ready.iter_mut().zip(self.inputs.iter()) { *ready = !input.events.is_empty(); }
            (facts.ready[news::COMPLETIONS], facts.ready[news::VINDICATIONS]) = self.device.gpu.fence_news();
            for conn in &mut conns { conn.notify(&facts); }
            let mut poll = vec![TPollFd { fd: listener as i32, events: T_POLLIN, revents: 0 }];
            let base = poll.len();
            for conn in &conns { poll.push(TPollFd { fd: conn.fd as i32, events: conn.events(), revents: 0 }); }
            let wake_at = poll.len();
            poll.push(TPollFd { fd: self.wake as i32, events: T_POLLIN, revents: 0 });
            let news_at = poll.len();
            poll.push(TPollFd { fd: self.news as i32, events: T_POLLIN, revents: 0 });
            let keymap_at = poll.len();
            poll.push(TPollFd { fd: self.keymap as i32, events: T_POLLIN, revents: 0 });
            let card_at = poll.len();
            if let Some(fd) = reader {
                poll.push(TPollFd { fd: fd as i32, events: T_POLLIN | T_POLLOUT, revents: 0 });
            }
            // The next pass's pump takes the ticket, or finds the endpoint failed
            // and the engine with it.
            if let Some(fd) = self.device.gpu.irq_fd() { poll.push(TPollFd { fd, events: T_POLLIN, revents: 0 }); }
            let normal = self.seat.phase == 0;
            let gpu = &self.device.gpu;
            let left = Left {
                // Last of the pass, for the same reason as CLIENT above.
                ready: conns.iter().any(Conn::ready) || self.seat.moved_unseen(),
                // Not in an episode: parked chains stay held, and no retire goes on.
                stepping: normal && (gpu.chains_parked() || gap.as_ref().is_some_and(Gap::retiring)),
                episode: !normal,
                gap: gap.is_some() || !held.is_empty(),
                parked: conns.iter().any(|c| c.pending.is_some()),
                display: !self.screen.rests(gpu),
                debts: self.device.owes(),
                stalled: gpu.lane_stalled(),
                chains: gpu.fenced_in_flight() > 0,
                look_ms: self.device.leftover_look(normal && gap.as_ref().is_none_or(|g| g.retired)),
                levers: self.device.levers(),
            };
            let sleep_ms = left.sleep_ms();
            #[cfg(feature = "test-mode")]
            let sleep_ms = if let Some((w, deadline)) = shot {
                let now = now_ms();
                if now >= deadline {
                    shot = None;
                    lictor::backend::diagnostic("lictor: the card is lost (INJECTED by test-card-loss-after)\n");
                    // SAFETY: this is the only owner of the test writer.
                    // Only the ordinary poll and EOF check may set loss.
                    if unsafe { t_close(w) } < 0 { return Err(Error::Hardware); }
                    0
                } else {
                    lictor::notice::test_wait(sleep_ms, now, deadline)
                }
            } else { sleep_ms };
            // Said once, with a compositor served: a scenario's proof that the loop
            // does come to rest, where a reason that never ends would keep it at a pace.
            #[cfg(feature = "test-mode")]
            if sleep_ms < 0 && !conns.is_empty() && !core::mem::replace(&mut rested, true) {
                lictor::backend::diagnostic("lictor: the serve loop is at rest\n");
                // The line asked for the status.
                continue;
            }
            let result = unsafe { t_poll(poll.as_mut_ptr(), poll.len(), sleep_ms) };
            if result < 0 { lictor::backend::diagnostic(&alloc::format!("lictor: poll failed {}\n", result)); return Err(Error::Hardware); }
            if let Some(fd) = reader.filter(|_| poll[card_at].revents != 0) {
                // Only cardfs keeps a writer after startup. Once all copies
                // are gone the pipe stays closed across Lictor restarts.
                let event = lictor::notice::sample(poll[card_at].revents, T_POLLHUP, || {
                    // SAFETY: one writable byte, only on clean hang-up.
                    unsafe { t_read(fd, [0u8].as_mut_ptr(), 1) }
                });
                reader = None;
                // SAFETY: the reader is removed from future polls.
                unsafe { t_close(fd); }
                if event == card_notice::Seen::Over {
                    self.screen.lose_card();
                } else {
                    lictor::backend::diagnostic("lictor: broken card notice pipe\n");
                }
            }
            if poll[wake_at].revents & T_POLLIN != 0 { intake::drain_wake(self.wake); }
            // Also while a question is up: whoever answers it may just have changed the layout
            // on the Mac, and types by what they see there.
            if poll[keymap_at].revents & T_POLLIN != 0 { self.seat.keymap(follow::news(self.keymap)); }
            if poll[news_at].revents & !T_POLLIN != 0 {
                lictor::backend::diagnostic("lictor: the kernel took the seat's news away\n");
                return Err(Error::Hardware);
            }
            for (i, conn) in conns.iter_mut().enumerate() { conn.io(poll[base + i].revents); }
            if poll[0].revents & T_POLLIN != 0 {
                let fd = unsafe { t_srv_accept(listener) };
                if fd >= 0 {
                    let nonblocking = unsafe { t_set_nonblock(fd, true) } == 0;
                    let peer = Peer::of(fd);
                    let designated = nonblocking && peer.designated();
                    let owner = self.device.owner();
                    if designated && owner != 0 && peer.info.stripes != owner && gap.as_ref().is_none_or(|g| g.retired) {
                        // The kernel designates another compositor only once the
                        // owner is dead: these connections are a dead peer's.
                        #[cfg(feature = "test-mode")]
                        for conn in &conns { self.device.test_stall_forget(conn.fd); }
                        conns.clear();
                        gap = Some(self.gap_begins());
                    }
                    if designated && gap.as_ref().is_some_and(|g| g.holds(now_ms())) && held.len() < MAX_CONNS {
                        lictor::backend::diagnostic("lictor: compositor peer held until the gone one's objects are retired\n");
                        held.push(fd);
                    } else if designated && gap.as_ref().is_none_or(|g| g.retired)
                        && self.device.bind_owner(peer.info.stripes) && conns.len() < MAX_CONNS {
                        lictor::backend::diagnostic("lictor: accepted compositor peer\n");
                        conns.push(Conn::new(fd));
                    } else {
                        peer.refused();
                        unsafe { t_close(fd); }
                    }
                }
            }
        }
    }
}
fn now_ms() -> u64 { libthyla_rs::time::monotonic_ns() / 1_000_000 }
impl Lictor {
    fn gap_begins(&mut self) -> Gap {
        self.device.gpu.release_parked_chains();
        let objects = self.device.owner_objects();
        lictor::backend::diagnostic(&alloc::format!(
            "lictor: the compositor is gone (the kernel no longer names it): retiring its {} objects before another is admitted\n",
            objects));
        Gap::new(objects, now_ms())
    }
    /// One pass of the gap, at seat phase 0 and outside any request: scanout 0
    /// off the gone compositor's frame and onto the neutral field, then the
    /// retire, one step a pass. True on the pass the retire ends.
    fn gap_pass(&mut self, gap: &mut Gap) -> bool {
        // A successor's pointer is its own.
        let pointer = !gap.retired || self.device.owner() == 0;
        let mut hands = Hands { device: &mut self.device, screen: &mut self.screen, generation: self.seat.generation, pointer };
        gap.pass(&mut hands) == Next::Retire && self.gap_retire(gap)
    }
    fn gap_retire(&mut self, gap: &mut Gap) -> bool {
        match self.device.retire_step() {
            Retire::Going => false,
            Retire::Stuck => {
                if !core::mem::replace(&mut gap.stuck_said, true) {
                    lictor::backend::diagnostic(&alloc::format!(
                        "lictor: {} objects of the gone compositor's cannot be retired now (pins kept): no compositor is admitted until they are\n",
                        self.device.owner_objects()));
                }
                false
            }
            Retire::Done(left) => {
                gap.retired = true;
                lictor::backend::diagnostic(&if left == 0 {
                    alloc::format!("lictor: retired the gone compositor's {} objects; the ledger holds none of them\n", gap.objects)
                } else {
                    alloc::format!("lictor: set aside {} of the gone compositor's {} objects (ids and pins kept until each ends)\n",
                        left, gap.objects)
                });
                true
            }
        }
    }
}
#[no_mangle]
pub extern "C" fn rs_main() -> i64 {
    libthyla_rs::last_words::withhold();
    run::<Lictor>()
}
