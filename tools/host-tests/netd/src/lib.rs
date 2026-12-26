//! netd's server on a development machine: see Cargo.toml.
#![allow(dead_code)]

extern crate alloc;

#[path = "../../../../usr/netd/src/ndb.rs"]
mod ndb;
#[path = "../../../../usr/netd/src/server.rs"]
mod server;

use smoltcp::phy::{self, Device, DeviceCapabilities, Medium};
use smoltcp::time::Instant;
use std::alloc::{GlobalAlloc, Layout, System};
use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;
use std::sync::atomic::{AtomicUsize, Ordering::Relaxed};

/// What all tests of one run may hold together. A planted fault that asks for memory
/// without end is to end its test and not the machine: 6.6 GB and the swap file's disk
/// went to one that reads for ever.
const MOST: usize = 1 << 30;
struct Capped;
static HELD: AtomicUsize = AtomicUsize::new(0);

fn taken(n: usize) -> bool {
    let fits = HELD.fetch_add(n, Relaxed) + n <= MOST;
    if !fits {
        HELD.fetch_sub(n, Relaxed);
    }
    fits
}

unsafe impl GlobalAlloc for Capped {
    unsafe fn alloc(&self, l: Layout) -> *mut u8 {
        if taken(l.size()) { System.alloc(l) } else { std::ptr::null_mut() }
    }
    unsafe fn dealloc(&self, p: *mut u8, l: Layout) {
        HELD.fetch_sub(l.size(), Relaxed);
        System.dealloc(p, l)
    }
    unsafe fn realloc(&self, p: *mut u8, l: Layout, n: usize) -> *mut u8 {
        if !taken(n) {
            return std::ptr::null_mut();
        }
        let q = System.realloc(p, l, n);
        HELD.fetch_sub(if q.is_null() { n } else { l.size() }, Relaxed);
        q
    }
}

#[global_allocator]
static CAPPED: Capped = Capped;

type Wire = Rc<RefCell<VecDeque<Vec<u8>>>>;

/// A network card on a cable: what one end sends the other receives.
pub struct NicDevice {
    rx: Wire,
    tx: Wire,
    /// How many frames may wait for the other end.
    pub room: usize,
}

/// Both ends of one cable.
pub fn cable() -> (NicDevice, NicDevice) {
    let (a, b) = (Wire::default(), Wire::default());
    let far = NicDevice {
        rx: b.clone(),
        tx: a.clone(),
        room: usize::MAX,
    };
    let room = usize::MAX;
    (NicDevice { rx: a, tx: b, room }, far)
}

impl NicDevice {
    /// The frames that wait to be received here.
    pub fn waiting(&self) -> usize {
        self.rx.borrow().len()
    }

    /// Whose address the ARP requests among them ask for.
    pub fn asked(&self) -> Vec<[u8; 4]> {
        let rx = self.rx.borrow();
        let arp = rx
            .iter()
            .filter(|f| f[12..14] == [8, 6] && f[20..22] == [0, 1]);
        arp.map(|f| f[38..42].try_into().unwrap()).collect()
    }

    /// Bring one more.
    pub fn bring(&self, frame: Vec<u8>) {
        self.rx.borrow_mut().push_back(frame);
    }

    /// Bring each of them twice.
    pub fn repeat(&self) {
        let mut rx = self.rx.borrow_mut();
        let twice = rx.iter().flat_map(|f| [f.clone(), f.clone()]).collect();
        *rx = twice;
    }

    /// Lose them.
    pub fn lose(&self) -> usize {
        let n = self.waiting();
        self.rx.borrow_mut().clear();
        n
    }
}

pub struct Rx(Vec<u8>);
pub struct Tx(Wire);

impl Device for NicDevice {
    type RxToken<'a> = Rx;
    type TxToken<'a> = Tx;

    fn receive(&mut self, _: Instant) -> Option<(Rx, Tx)> {
        let frame = self.rx.borrow_mut().pop_front()?;
        Some((Rx(frame), Tx(self.tx.clone())))
    }

    fn transmit(&mut self, _: Instant) -> Option<Tx> {
        let room = self.tx.borrow().len() < self.room;
        room.then(|| Tx(self.tx.clone()))
    }

    fn capabilities(&self) -> DeviceCapabilities {
        let mut c = DeviceCapabilities::default();
        c.medium = Medium::Ethernet;
        c.max_transmission_unit = 1514;
        c
    }
}

impl phy::RxToken for Rx {
    fn consume<R, F: FnOnce(&[u8]) -> R>(self, f: F) -> R {
        f(&self.0)
    }
}

impl phy::TxToken for Tx {
    fn consume<R, F: FnOnce(&mut [u8]) -> R>(self, len: usize, f: F) -> R {
        let mut b = vec![0u8; len];
        let r = f(&mut b);
        self.0.borrow_mut().push_back(b);
        r
    }
}

#[cfg(test)]
mod capped {
    use super::{HELD, MOST};
    use std::sync::atomic::Ordering::Relaxed;

    #[test]
    fn memory_without_end_is_refused() {
        let mut v: Vec<u8> = Vec::new();
        assert!(v.try_reserve_exact(MOST + 1).is_err());
        assert!(v.try_reserve_exact(1 << 20).is_ok());
        assert!(HELD.load(Relaxed) >= 1 << 20);
    }
}
