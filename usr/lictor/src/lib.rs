//! Trusted display/input broker core. Hardware-specific code must discharge the
//! kernel-bound acknowledgement: a submitted flip alone never proves exclusive
//! display ownership. The backend must retire and verify the device operation.
#![no_std]
extern crate alloc;

pub mod objects;
pub mod endpoint;
pub mod wire;
pub mod model;
pub mod render;
mod typography;

pub mod skein;
pub mod keymap;
pub mod layout;
pub mod choice;
#[cfg(feature = "guest")]
pub mod follow;
pub mod batch;
pub mod limits;
pub mod texture;
pub mod window;
pub mod quiescence;
pub mod fence;
pub mod cursor_queue;
pub mod eventq;
#[cfg(feature = "backend")]
pub mod backend;
pub mod gpu_api;
pub mod framing;
pub mod news;
pub mod notice;
pub mod rest;
pub mod gap;
#[cfg(feature = "guest")]
pub mod rpc_client;
#[cfg(feature = "guest")]
pub mod proxy;
