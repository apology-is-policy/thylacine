//! The part of Corvus a host can test: the AUTH record table and the bounds it holds, how a founding
//! and a recovery are asked for, whom a clearance for a child goes to, and what the serial
//! console shows before a key is typed.
#![no_std]

extern crate alloc;
#[cfg(test)]
extern crate std;

pub use corvus_crypto::KEYPAIR_LEN;

pub const TOKEN_LEN: usize = 33;
pub const MAX_USER_LEN: usize = 32;
pub const MAX_PASS_LEN: usize = 256;
pub const MAX_CONNS: usize = 8;

pub mod child;
pub mod founding;
pub mod limit;
pub mod provincia;
pub mod recover;
pub mod secret;
pub mod sessions;
pub mod store;
