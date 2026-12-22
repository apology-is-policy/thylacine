//! netd's server on a development machine: see Cargo.toml.
#![allow(dead_code)]

extern crate alloc;

#[path = "../../../../usr/netd/src/ndb.rs"]
mod ndb;
#[path = "../../../../usr/netd/src/server.rs"]
mod server;

use smoltcp::phy::{self, Device, DeviceCapabilities, Medium};
use smoltcp::time::Instant;
use std::cell::RefCell;
use std::collections::VecDeque;
use std::rc::Rc;

type Wire = Rc<RefCell<VecDeque<Vec<u8>>>>;

/// A network card on a cable: what one end sends the other receives.
pub struct NicDevice {
    rx: Wire,
    tx: Wire,
}

/// Both ends of one cable.
pub fn cable() -> (NicDevice, NicDevice) {
    let (a, b) = (Wire::default(), Wire::default());
    let far = NicDevice {
        rx: b.clone(),
        tx: a.clone(),
    };
    (NicDevice { rx: a, tx: b }, far)
}

impl NicDevice {
    /// The frames that wait to be received here.
    pub fn waiting(&self) -> usize {
        self.rx.borrow().len()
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
        Some(Tx(self.tx.clone()))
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
