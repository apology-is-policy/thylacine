//! The programs' side of the serve loop (NET-DESIGN 3.6): who is answered, in which order, and
//! how long netd may sleep. main.rs runs it on the device and the host tests on a cable.

use super::*;
use libthyla_rs::time::{sleep, Duration};
use libthyla_rs::{
    t_close, t_poll, t_set_nonblock, t_srv_accept, TPollFd, T_POLLERR, T_POLLHUP, T_POLLIN,
    T_POLLNVAL, T_POLLOUT,
};

/// How long netd sleeps, by smoltcp's own hint within these bounds. While a request is held it
/// looks again after ACTIVE_POLL_MAX_MS at the latest: what answers it comes from the network,
/// or on loopback from a pass over the stack, and neither wakes a poll.
const IDLE_POLL_MIN_MS: u64 = 50;
const IDLE_POLL_MAX_MS: u64 = 1000;
const ACTIVE_POLL_MAX_MS: u64 = 2;

/// Everybody netd answers: in practice one connection, the kernel's, for the whole machine.
pub struct Clients {
    listener: i64,
    pub(super) conns: Vec<Conn>,
}

impl Clients {
    pub fn new(listener: i64) -> Clients {
        Clients {
            listener,
            conns: Vec::new(),
        }
    }

    /// One more, by our end of its connection.
    pub fn take(&mut self, handle: i64) {
        if unsafe { t_set_nonblock(handle, true) } == 0 {
            self.conns.push(Conn::new(handle));
        } else {
            let _ = unsafe { t_close(handle) };
        }
    }

    /// After a pass over the network: hand out the calls that came, and answer the requests
    /// that waited for what it brought. New requests come after them, in [`Clients::wait`]:
    /// one program's, however many, do not keep another's from its answer.
    pub fn answer(&mut self, net: &mut Net) {
        for d in net.poll_accepts() {
            match self.conns.iter().position(|c| c.handle() == d.conn_id()) {
                Some(i) => {
                    if !self.conns[i].complete_accept(net, d) {
                        self.end(net, i);
                    }
                }
                // Who asked is gone, and the call has no owner.
                None => net.discard_accept(d),
            }
        }
        for i in (0..self.conns.len()).rev() {
            if !self.conns[i].answer_held(net) {
                self.end(net, i);
            }
        }
    }

    /// Sleep until a program wants something or the time has come to look at the network, and
    /// serve who does. False when nobody did.
    pub fn wait(&mut self, net: &mut Net) -> bool {
        // With no room for one more the listener is not asked about: a connect that waits
        // there would end every sleep at once.
        let room = self.conns.len() < MAX_CONNS;
        let ask = |fd: i64, events| TPollFd {
            fd: fd as i32,
            events,
            revents: 0,
        };
        let mut fds = [TPollFd::default(); 1 + MAX_CONNS];
        fds[0] = ask(self.listener, if room { T_POLLIN } else { 0 });
        for (f, c) in fds[1..].iter_mut().zip(&self.conns) {
            *f = ask(c.handle(), if c.held_up() { T_POLLOUT } else { T_POLLIN });
        }
        let n = self.conns.len();
        let ms = self.delay_ms(net);
        if unsafe { t_poll(fds.as_mut_ptr(), 1 + n, ms as i32) } < 0 {
            // An error that stays must not become a spin.
            let _ = sleep(Duration::from_millis(IDLE_POLL_MAX_MS));
            return false;
        }
        if room && fds[0].revents & T_POLLIN != 0 {
            let h = unsafe { t_srv_accept(self.listener) };
            if h >= 0 {
                self.take(h);
            }
        }
        let mut served = false;
        for i in (0..n).rev() {
            let came = fds[1 + i].revents;
            let c = &mut self.conns[i];
            if came == 0 && !c.has_request() {
                continue;
            }
            served = true;
            // A peer that hung up still has every request it sent run, but no listen open of
            // its waits for a call; only a bad handle goes at once.
            if came & (T_POLLHUP | T_POLLERR) != 0 {
                c.hung_up(net);
            }
            if came & T_POLLNVAL != 0 || !c.service(net) {
                self.end(net, i);
            }
        }
        served
    }

    fn delay_ms(&self, net: &mut Net) -> u64 {
        if net.behind() || self.conns.iter().any(Conn::has_request) {
            return 0; // only see who else wants something
        }
        // Due now, after a pass: a frame the card had no room for. It soon has, but not at once.
        let hint = net.poll_delay_ms();
        let full = hint == Some(0);
        if full || net.has_pending_accepts() || self.conns.iter().any(Conn::holds) {
            hint.unwrap_or(ACTIVE_POLL_MAX_MS)
                .clamp(1, ACTIVE_POLL_MAX_MS)
        } else {
            hint.unwrap_or(IDLE_POLL_MAX_MS)
                .clamp(IDLE_POLL_MIN_MS, IDLE_POLL_MAX_MS)
        }
    }

    /// Let go of one, and of the conversations only it held.
    fn end(&mut self, net: &mut Net, i: usize) {
        let mut c = self.conns.remove(i);
        c.teardown(net);
        let _ = unsafe { t_close(c.handle()) };
    }
}
