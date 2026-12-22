//! Shared compositor/broker bounds. These are protocol limits, not authority.
pub const SRV_MSIZE: u32 = 32768;
pub const MAX_WARP_CTXS: usize = 8;
pub const SCREEN_RES: u32 = 0x40;
pub const COMPOSITOR_CTX: u32 = 0x100;
/// The most host-visible memory and presentable images one rendering context
/// may hold, in bytes. The compositor charges a client by it; the broker takes
/// no single host object larger.
pub const CTX_HOSTMEM_MAX: u64 = 192 * 1024 * 1024;
