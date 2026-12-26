//! ptyhold -- the shared PTY master-hold core.
//!
//! The mechanism every pts host performs: mint a pts (the fd IS the master),
//! optionally seed the slave's winsize, and spawn a program on the slave as
//! its fd 0/1/2. Extracted verbatim from `/bin/ptyhost` (PTY-4) so the
//! kaua-term (the Halcyon per-tile terminal, KT-1) reuses the identical
//! master-hold rather than duplicating it. What differs between hosts is the
//! RELAY policy over the master (ptyhost pumps raw bytes to an outer terminal;
//! the kaua-term parses master bytes into a cell stream) -- that stays in each
//! host. This crate holds the shared mint/seed/spawn (`hold`) and what is typed until the
//! pts takes it (`typed`).
//!
//! Thematic name `den` is a HELD proposal (PTY-DESIGN section 10); `ptyhold`
//! is the working name until it is surfaced for signoff.

#![cfg_attr(not(test), no_std)]

extern crate alloc;

#[cfg(feature = "hold")]
mod hold;
#[cfg(feature = "hold")]
pub use hold::*;
pub mod typed;
