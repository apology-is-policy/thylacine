//! Shared compositor/broker bounds. These are protocol limits, not authority.
pub const SRV_MSIZE: u32 = 32768;
pub const MAX_WARP_CTXS: usize = 8;
pub const SCREEN_RES: u32 = 0x40;
pub const COMPOSITOR_CTX: u32 = 0x100;
/// The most host-visible memory and presentable images one rendering context
/// may hold, in bytes. The compositor charges a client by it; the broker takes
/// no single host object larger.
pub const CTX_HOSTMEM_MAX: u64 = 192 * 1024 * 1024;
/// The most host objects one rendering context may name at once: 256 of device
/// memory, 64 rings, 16 images (the compositor asserts the sum).
pub const CTX_HOST_OBJECTS: usize = 336;
/// The most host GPU memory that the textures and buffers of one program may take, and
/// that those of every program may take beside the compositor's own (vote M117).
pub const PROGRAM_TEXTURE_MAX: u64 = 1 << 30;
pub const TEXTURE_MAX: u64 = 3 << 30;
const _: () = assert!(PROGRAM_TEXTURE_MAX < TEXTURE_MAX);
