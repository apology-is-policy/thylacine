//! Shared compositor/broker bounds. These are protocol limits, not authority.
pub const SRV_MSIZE: u32 = 32768;
pub const MAX_WARP_CTXS: usize = 8;
pub const SCREEN_RES: u32 = 0x40;
pub const COMPOSITOR_CTX: u32 = 0x100;
/// The most host-visible memory and presentable images one rendering context
/// may hold, in bytes. The compositor charges a client by it; the broker takes
/// no single host object larger.
pub const CTX_HOSTMEM_MAX: u64 = 192 * 1024 * 1024;
/// How much of the device's host-visible window one program may take, in all its contexts
/// and with what it still maps of those that are gone: as much as one context, and of a small
/// window three quarters at most, so that a quarter of the bytes is there for the others. Its
/// command rings count too, so a program that fills one context's `CTX_HOSTMEM_MAX` is refused by
/// as much earlier as its rings take. Where the bytes lie is `window`'s.
pub const fn window_share(window: u64) -> u64 {
    let most = window / 4 * 3;
    if most < CTX_HOSTMEM_MAX { most } else { CTX_HOSTMEM_MAX }
}
const _: () = assert!(window_share(256 * 1024 * 1024) == CTX_HOSTMEM_MAX);
const _: () = assert!(window_share(4 << 30) == CTX_HOSTMEM_MAX && window_share(64 << 20) == 48 << 20);
/// The most host objects one rendering context may name at once: 256 of device
/// memory, 64 rings, 16 images (the compositor asserts the sum).
pub const CTX_HOST_OBJECTS: usize = 336;
/// The most textures and buffers one rendering context may have at once. The
/// compositor refuses a client's next one, and counts what a wedged context keeps.
pub const CTX_BUFFERS: usize = 1024;
/// The places in the broker's ledger for what programs ask for: every context at
/// both of its bounds.
pub const PROGRAM_OBJECTS: usize = MAX_WARP_CTXS * (CTX_BUFFERS + CTX_HOST_OBJECTS);
/// The places that no program can take. They are for the compositor's own objects: every
/// slot of every surface, its screens and probes, the contexts, and the clients' rings in
/// guest memory (the compositor asserts the sum).
pub const COMPOSITOR_OBJECTS: usize = 2048;
/// The most host GPU memory that the textures and buffers of one program may take, and
/// that those of every program may take beside the compositor's own (vote M117).
pub const PROGRAM_TEXTURE_MAX: u64 = 1 << 30;
pub const TEXTURE_MAX: u64 = 3 << 30;
const _: () = assert!(PROGRAM_TEXTURE_MAX < TEXTURE_MAX);

#[cfg(test)]
mod tests {
    use super::*;
    /// The broker holds a handle for the memory behind each object that has some, and the
    /// compositor holds one too.
    #[test]
    fn a_service_may_hold_a_handle_for_every_object_in_the_ledger() {
        let header = include_str!("../../../kernel/include/thylacine/handle.h");
        let limit: usize = header.lines()
            .find_map(|l| l.strip_prefix("#define PROC_HANDLE_LIMIT_EXEMPT"))
            .and_then(|v| v.trim().parse().ok()).expect("the kernel names the limit");
        const SPARE: usize = 1024;
        assert!(PROGRAM_OBJECTS + COMPOSITOR_OBJECTS + SPARE <= limit, "{} handles", limit);
    }
}
