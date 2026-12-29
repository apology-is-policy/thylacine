pub use crate::gpu_api::{HostRing, FenceVindication, FenceTag, FencedErr};
use crate::gpu_api::{retirement_hold, unref_frees, Answer, ChainReach, FreeStep, Frees, Hold, Owed, OwedFree, Retired};
// The virtio-gpu backend shared during the Lictor migration (Tapestry G-3; TAPESTRY.md
// section 18). A port of the audited G-1 gpud device machinery (itself the
// P4-L probe's command layer over the netdev VirtioNetPci PCI transport),
// generalized from the one-baked-framebuffer shape to the compositor's
// needs: per-surface 2D resources, whole-weave ATTACH_BACKING, per-present
// offset TRANSFER_TO_HOST_2D, and the retire pair
// (DETACH_BACKING + RESOURCE_UNREF) the one-shot lineage never needed.
//
// Every 2D/ctx command is synchronous: submit the 2-descriptor chain, kick
// the doorbell, wait the INTx IRQ, drain the used ring until OUR entry
// retires, verify the response type. That synchrony is load-bearing for the
// stage-0 I-40 present half: a present's TRANSFER window opens and closes
// INSIDE one server dispatch, so the 2D in-flight set is empty at every
// retire decision point (the tapestry_present.tla quiesce obligation holds
// by construction).
//
// Warp-2d adds the FENCED lane beside that synchrony: fence-bearing 3D
// chains (SUBMIT_3D, TRANSFER_*_3D) publish without waiting and retire by
// used-ENTRY attribution -- the response, withheld by the device until the
// fence signals, IS the fence completion. Presents remain wait-for-mine, so
// the I-40 argument above is untouched; the pipelined PRESENT path stays
// the G-6+ lift.

use libdriver::Error;
use crate::skein::Seg;   // WEAVE-SKEIN: the scatter-gather backing entry
use libthyla_rs::handle::Rights;
use libthyla_rs::hardware::{
    mmio_read16, mmio_read32, mmio_read8, mmio_write16, mmio_write32, mmio_write64, mmio_write8,
    Dma, PciIrq, PciIrqMode, PciDev, PciRegion,
};
use libthyla_rs::poll::AsFd;
use libthyla_rs::time::Instant;
use libthyla_rs::virtio_rmb;
use libthyla_rs::{
    t_burrow_detach, t_hostmem_refcount, T_CACHE_CACHED, T_CACHE_UNCACHED, T_CACHE_WC, T_PROT_READ,
    T_PROT_WRITE,
};

pub const PAGE_SIZE: u64 = 0x1000;

/// The VirtIO device id for a GPU (VIRTIO 1.2 section 5.7).
pub const VIRTIO_DEVICE_ID_GPU: u32 = 16;

// device_status bits (a u8 in common cfg).
const STATUS_ACKNOWLEDGE: u8 = 1;
const STATUS_DRIVER: u8 = 2;
const STATUS_DRIVER_OK: u8 = 4;
const STATUS_FEATURES_OK: u8 = 8;
const STATUS_FAILED: u8 = 128;

// VIRTIO_F_VERSION_1 is feature bit 32 -- bit 0 of the HIGH feature dword.
const VIRTIO_F_VERSION_1_BIT_HI: u32 = 1 << 0;

// VIRTIO_GPU_F_VIRGL is feature bit 0 -- bit 0 of the LOW feature dword.
// Offered only by the -gl device models. Acking it selects the host's virgl
// command path; every 2D command this driver issues remains valid under it
// (VIRTIO 1.2 section 5.7.6.8), so the compositor path is unchanged either way.
const VIRTIO_GPU_F_VIRGL_BIT_LO: u32 = 1 << 0;
// The rest of the LOW dword, named so a boot log can be read without a spec
// beside it. Warp-6 needs two of them: CONTEXT_INIT carries a context's capset
// id (a Venus context is unreachable without it -- `context_init` bits 0-7),
// and RESOURCE_BLOB is what Venus's ring is built from.
const VIRTIO_GPU_F_EDID_BIT_LO: u32 = 1 << 1;
const VIRTIO_GPU_F_RESOURCE_UUID_BIT_LO: u32 = 1 << 2;
const VIRTIO_GPU_F_RESOURCE_BLOB_BIT_LO: u32 = 1 << 3;
const VIRTIO_GPU_F_CONTEXT_INIT_BIT_LO: u32 = 1 << 4;

// virtio_pci_common_cfg field offsets (section 4.1.4.3).
const CCFG_DEVICE_FEATURE_SELECT: u64 = 0x00;
const CCFG_DEVICE_FEATURE: u64 = 0x04;
const CCFG_DRIVER_FEATURE_SELECT: u64 = 0x08;
const CCFG_DRIVER_FEATURE: u64 = 0x0C;
const CCFG_DEVICE_STATUS: u64 = 0x14;
const CCFG_QUEUE_SELECT: u64 = 0x16;
const CCFG_QUEUE_SIZE: u64 = 0x18;
const CCFG_QUEUE_ENABLE: u64 = 0x1C;
const CCFG_QUEUE_NOTIFY_OFF: u64 = 0x1E;
const CCFG_QUEUE_DESC: u64 = 0x20;
const CCFG_QUEUE_DRIVER: u64 = 0x28;
const CCFG_QUEUE_DEVICE: u64 = 0x30;
const CCFG_MIN_LEN: u32 = 0x38;

// virtio-gpu protocol constants (VIRTIO 1.2 section 5.7).
const GPU_QUEUE_CONTROL: u16 = 0;
const GPU_QUEUE_CURSOR: u16 = 1;
pub const GPU_CTRL_HDR_LEN: u32 = 24;

const VIRTIO_GPU_CMD_GET_DISPLAY_INFO: u32 = 0x0100;
const VIRTIO_GPU_CMD_RESOURCE_CREATE_2D: u32 = 0x0101;
const VIRTIO_GPU_CMD_RESOURCE_UNREF: u32 = 0x0102;
const VIRTIO_GPU_CMD_SET_SCANOUT: u32 = 0x0103;
const VIRTIO_GPU_CMD_RESOURCE_FLUSH: u32 = 0x0104;
const VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D: u32 = 0x0105;
const VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING: u32 = 0x0106;
const VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING: u32 = 0x0107;
const VIRTIO_GPU_CMD_GET_CAPSET_INFO: u32 = 0x0108;
const VIRTIO_GPU_CMD_GET_CAPSET: u32 = 0x0109;
/// GET_EDID (HALCYON-SCALE 3: the display's physical size): `{ hdr; u32
/// scanout; u32 padding }`, legal only with VIRTIO_GPU_F_EDID negotiated.
const VIRTIO_GPU_CMD_GET_EDID: u32 = 0x010a;
// Still the 2D command group, not the 3D one: GET_EDID (0x010a, above) and
// RESOURCE_ASSIGN_UUID (0x010b) sit between GET_CAPSET and this, so the
// value is 0x010c and NOT contiguous with 0x0109 (VIRTIO 1.2 section
// 5.7.6.7). Venus's command ring is a guest blob (GPU-DESIGN section 2.4),
// so this is Warp-6's real prerequisite -- the V-2 host3d/hostmem mapping
// path (MAP_BLOB, 0x0208) is a later, separate rung.
const VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB: u32 = 0x010c;

// blob_mem (section 5.7.6.7): GUEST = the blob's storage IS the guest
// `mem_entry` pages, no host allocation and no hostmem BAR. That is the only
// type V-1 creates; HOST3D (host-allocated, needs MAP_BLOB into the hostmem
// window) is the V-2 delta.
const VIRTIO_GPU_BLOB_MEM_GUEST: u32 = 0x0001;

// V-3b (Model B): HOST3D = host-allocated storage, no guest mem_entry
// (nr_entries=0). USE_MAPPABLE asks the host to place the blob in the hostmem
// BAR so RESOURCE_MAP_BLOB (a 3D-group command, 0x0208) can expose it at a
// chosen offset -- the substrate for Venus's host-consumed command ring.
const VIRTIO_GPU_BLOB_MEM_HOST3D: u32 = 0x0002;
const VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE: u32 = 0x0001;
// W-3c: USE_SHAREABLE marks a blob the host may hand to consumers OTHER than
// the creating context -- the display's scanout engine, and (at W-3c-2) the
// compositor context's blit. A presentable takes this WITHOUT
// USE_MAPPABLE: it is named, never guest-mapped (WARP-WSI-DESIGN 4.1).
const VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE: u32 = 0x0002;
/// Re-exported for the W-3c-1 self-test's flag-capability measurement (which
/// combination this host actually accepts for a HOST3D blob). Aliases, never
/// fresh literals -- the #230 mirror-by-meaning rule.
pub const BLOB_FLAG_MAPPABLE: u32 = VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE;
pub const BLOB_FLAG_SHAREABLE: u32 = VIRTIO_GPU_BLOB_FLAG_USE_SHAREABLE;

/// How many display-condemned resources can be parked at once. A refused
/// unbind is a device-level anomaly, not a steady state, so this is sized to
/// absorb a burst and no more; overflow is counted and leaks, never frees.
const GPU_CONDEMNED_MAX: usize = 16;

/// Device commands one serve pass may spend on owed frees
/// (`Gpu::pay_owed_frees`), which also stops once the pass has spent
/// SUBMIT_DEADLINE_MS: the seat's next look at the chord waits on it.
const OWED_COMMANDS_PER_PASS: usize = 8;
/// Owed frees one pass looks at for a parked context's turn, and again in
/// rotation: a free still held by a chain costs a reach scan each time it is
/// looked at.
const OWED_FREES_EXAMINED: usize = 16;
const _: () = assert!(crate::gpu_api::OWED_QUIET_MS == SUBMIT_DEADLINE_MS);

/// How a teardown of a mapped HOST3D blob ended.
#[derive(Clone, Copy, PartialEq, Eq)]
enum Teardown {
    Done,
    /// Not acknowledged; repeated by the owed-free pass, the extent reserved.
    Owed,
    /// Not acknowledged and not owed (bring-up, a dead engine, the debt's
    /// bound): the extent is reserved until the service restarts.
    Leaked,
}

/// A retired HOST3D ring a program still maps. `clear`: no chain could reach it
/// when it retired, so its release frees it at once; else the release owes that.
struct ParkedRing {
    ring: HostRing,
    clear: bool,
}
impl ParkedRing {
    /// Whether lictor's own mapping is the last. An answer in doubt is a no.
    fn let_go(&self) -> bool {
        unsafe { t_hostmem_refcount(self.ring.va, self.ring.size) == 1 }
    }
}

/// One display-condemned resource. `unref_requested` is what keeps the drain
/// from ACCELERATING a free: an id parked at a pre-quiesce eviction whose
/// owner has not yet asked to free it is simply un-parked by the drain, and
/// its real unref still happens later at the owner's own quiesce-safe moment
/// (round-3 F3).
#[derive(Clone, Copy)]
struct Condemned {
    res: u32,
    unref_requested: bool,
}
const VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB: u32 = 0x0208;
const VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB: u32 = crate::fence::CMD_RESOURCE_UNMAP_BLOB;

// W-3a (WARP-WSI-DESIGN section 4.2): the 2D-group command that binds a
// scanout to a BLOB resource, carrying the shape a blob does not have
// (format + width/height + strides/offsets -- VIRTIO 1.2 section 5.7.6.7,
// struct virtio_gpu_set_scanout_blob). Contiguous after CREATE_BLOB.
const VIRTIO_GPU_CMD_SET_SCANOUT_BLOB: u32 = 0x010d;

// virtio-gpu capset ids: 1 = VIRGL, 2 = VIRGL2, 4 = VENUS. Named so the V-0b
// probe reads without a magic 4 in three places.
const VIRTIO_GPU_CAPSET_VIRGL2: u32 = 2;
const VIRTIO_GPU_CAPSET_VENUS: u32 = 4;

// Warp-6 V-0b: the ctx ids the reachability probe creates and destroys inside
// init, BEFORE the server admits any client or creates COMPOSITOR_CTX, and are
// destroyed before Gpu::probe returns. That TIMING is the collision-freedom
// guarantee -- not the numeric window: no client (`dev_ctx = slot + 1`, server
// side) or compositor context is live while the probe runs. The static_assert
// below is belt-and-suspenders for the (today large) numeric margin, and ties
// these magic ids to the real seam constants so a future lift of MAX_WARP_CTXS
// past the probe ids fails the BUILD rather than silently narrowing the margin
// (main audit F1 / [[bug-230-lifted-constant-voids-proofs]] -- the audit round
// AND the author's self-audit both caught the old comment claiming a "128-slot
// seam" when MAX_WARP_CTXS is 8, a conflation with the per-ctx BO cap).
const PROBE_CTX_ID_VIRGL: u32 = 200;
const PROBE_CTX_ID_VENUS: u32 = 201;
const _: () = assert!(
    PROBE_CTX_ID_VIRGL > crate::limits::MAX_WARP_CTXS as u32
        && PROBE_CTX_ID_VENUS < crate::limits::COMPOSITOR_CTX
        && PROBE_CTX_ID_VIRGL != PROBE_CTX_ID_VENUS,
    "probe ctx ids must sit above the client seam and below COMPOSITOR_CTX, and be distinct"
);

// Warp-6 V-1: the resource id the guest-blob probe creates and unrefs inside
// init, BEFORE the Server exists (Gpu::probe returns the device; the Server is
// built on it afterward), so no client resource is live when it runs -- the
// same timing guarantee the ctx-capset probe rests on. The guard is the numeric
// belt-and-suspenders: the server mints resource ids from SCREEN_RES+1 UPWARD
// and never down (server.rs `next_res_id` pre-increments a counter seeded at
// SCREEN_RES), so any id <= SCREEN_RES is unmintable forever; tying it to the
// seam constant re-checks it if that seed ever changes.
const BLOB_PROBE_RES_ID: u32 = 0x2b;
const _: () = assert!(
    BLOB_PROBE_RES_ID < crate::limits::SCREEN_RES,
    "blob probe resource id must sit below the server's first minted id"
);

// Warp-6 V-3b-1a: the HOST3D+MAP_BLOB reachability probe's ids, created and
// destroyed inside init alongside blob_probe (the same pre-Server timing
// guarantee -- no client resource or context is live). Two resource ids settle
// the open question of whether a HOST3D mappable blob needs a context: one is
// mapped under a real virgl context, one device-global (ctx_id 0). All below
// SCREEN_RES (unmintable by the server); the ctx above the client seam and
// below COMPOSITOR_CTX, distinct from the capset-probe ctxs.
const HOST3D_PROBE_RES_CTX: u32 = 0x2c;
const HOST3D_PROBE_RES_GLOBAL: u32 = 0x2d;
const HOST3D_PROBE_CTX_ID: u32 = 202;
const _: () = assert!(
    HOST3D_PROBE_RES_CTX < crate::limits::SCREEN_RES
        && HOST3D_PROBE_RES_GLOBAL < crate::limits::SCREEN_RES
        && HOST3D_PROBE_RES_CTX != HOST3D_PROBE_RES_GLOBAL
        && HOST3D_PROBE_RES_CTX != BLOB_PROBE_RES_ID
        && HOST3D_PROBE_RES_GLOBAL != BLOB_PROBE_RES_ID
        && HOST3D_PROBE_CTX_ID > crate::limits::MAX_WARP_CTXS as u32
        && HOST3D_PROBE_CTX_ID < crate::limits::COMPOSITOR_CTX
        && HOST3D_PROBE_CTX_ID != PROBE_CTX_ID_VIRGL
        && HOST3D_PROBE_CTX_ID != PROBE_CTX_ID_VENUS,
    "host3d probe ids must sit below SCREEN_RES / within the ctx window and be distinct"
);

// Warp-6 V-3b-1b: the hostmem guest-map probe's ids -- one HOST3D blob created
// under a venus ctx, mapped, then guest-mapped via SYS_BURROW_FROM_HOSTMEM and
// sentinel-round-tripped. Same pre-Server init timing as host3d_probe; distinct
// from every other fixed probe id.
const HOSTMEM_PROBE_RES: u32 = 0x2e;
// V-3b-1c: a second probe resource so hostmem_ring_probe can hold two live
// HOST3D rings at once and prove the allocator hands DISTINCT offsets.
const HOSTMEM_PROBE_RES_2: u32 = 0x2f;
const HOSTMEM_PROBE_CTX_ID: u32 = 203;
const _: () = assert!(
    HOSTMEM_PROBE_RES < crate::limits::SCREEN_RES
        && HOSTMEM_PROBE_RES_2 < crate::limits::SCREEN_RES
        && HOSTMEM_PROBE_RES != HOSTMEM_PROBE_RES_2
        && HOSTMEM_PROBE_RES != BLOB_PROBE_RES_ID
        && HOSTMEM_PROBE_RES_2 != BLOB_PROBE_RES_ID
        && HOSTMEM_PROBE_RES != HOST3D_PROBE_RES_CTX
        && HOSTMEM_PROBE_RES_2 != HOST3D_PROBE_RES_CTX
        && HOSTMEM_PROBE_RES != HOST3D_PROBE_RES_GLOBAL
        && HOSTMEM_PROBE_RES_2 != HOST3D_PROBE_RES_GLOBAL
        && HOSTMEM_PROBE_CTX_ID > crate::limits::MAX_WARP_CTXS as u32
        && HOSTMEM_PROBE_CTX_ID < crate::limits::COMPOSITOR_CTX
        && HOSTMEM_PROBE_CTX_ID != PROBE_CTX_ID_VIRGL
        && HOSTMEM_PROBE_CTX_ID != PROBE_CTX_ID_VENUS
        && HOSTMEM_PROBE_CTX_ID != HOST3D_PROBE_CTX_ID,
    "hostmem probe ids must sit below SCREEN_RES / within the ctx window and be distinct"
);

// V-3b-1b: virtio_gpu map_info cache types (VIRTIO_GPU_MAP_CACHE_*, section 5.7).
// map_blob returns one; the guest PTE must map at the MATCHING attribute
// (GPU-DESIGN 6.2 "honored exactly") or a mismatched host/guest alias loses
// coherency on ARM64. CACHED is the host-coherent pair on KVM.
const VIRTIO_GPU_MAP_CACHE_CACHED: u32 = 0x1;
const VIRTIO_GPU_MAP_CACHE_UNCACHED: u32 = 0x2;
const VIRTIO_GPU_MAP_CACHE_WC: u32 = 0x3;

/// Translate a `map_blob` `map_info` cache type into the `T_CACHE_*` the guest
/// PTE must use to MATCH the host's mapping. CACHED (0x1) and NONE/unknown map to
/// the host-coherent write-back default; never guess WC (the ARM64 mismatched-
/// alias hazard GPU-DESIGN 6.2 forbids). The `_CACHED` const names the 0x1 arm
/// the default already covers.
fn map_info_to_cache(map_info: u32) -> u64 {
    match map_info {
        VIRTIO_GPU_MAP_CACHE_CACHED => T_CACHE_CACHED,
        VIRTIO_GPU_MAP_CACHE_UNCACHED => T_CACHE_UNCACHED,
        VIRTIO_GPU_MAP_CACHE_WC => T_CACHE_WC,
        _ => T_CACHE_CACHED, // NONE / unknown -> host-coherent write-back
    }
}

/// A short name for a `T_CACHE_*` value, for the probe's log line.
fn cache_name(cache: u64) -> &'static str {
    match cache {
        T_CACHE_WC => "WC",
        T_CACHE_UNCACHED => "UNCACHED",
        _ => "CACHED",
    }
}

/// V-3b-1c: a minted HOST3D ring -- the engine handle the Model B ring path
/// (V-3b-1c-2) and the venus-stream forward (V-3b-2) will hold. Carries exactly
/// what `drop_host3d_ring` needs to retire it: the host resource, the hostmem
/// offset (to reclaim), tapestryd's guest VA + page-rounded size (to detach), and
/// the host-dictated cache attribute (logged; a guest/host mismatch is the
/// GPU-DESIGN 6.2 coherency hazard). Deliberately NOT `Copy` (holotype F1): a
/// ring handle is a single-use teardown token -- `drop_host3d_ring` consumes it
/// by value, so a double-drop (which would double-free the offset and alias two
/// live rings at one hostmem slot) and a use-after-drop are compile errors.


/// Write an offset-derived sentinel through a guest-mapped hostmem VA and return
/// the written word. Offset-derived (holotype F2) so two rings carry DISTINCT
/// sentinels: if a host/kernel defect aliased their backings onto one PA, one
/// write clobbers the other, and the caller's re-read (after BOTH writes) then
/// mismatches -- witnessing PHYSICAL distinctness, not merely distinct allocator
/// offsets. The same-address, same-core write-then-read is barrier-free (ARM
/// coherency); a re-read mismatch means the VA does not hold what THIS ring wrote.
fn hostmem_sentinel(va: u64, off: u64) -> u32 {
    let sentinel = 0x5657_3342u32 ^ (off as u32); // "WV3B" ^ offset
    unsafe { w32(va, sentinel) };
    sentinel
}

// 3D commands (VIRTIO 1.2 section 5.7.6.9; virgl-negotiated only). The seam's
// context lifecycle + resource plumbing (Warp-2c); SUBMIT_3D + the transfers
// ride the fenced lane (Warp-2d).
const VIRTIO_GPU_CMD_CTX_CREATE: u32 = 0x0200;
const VIRTIO_GPU_CMD_CTX_DESTROY: u32 = 0x0201;
const VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE: u32 = 0x0202;
const VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE: u32 = 0x0203;
const VIRTIO_GPU_CMD_RESOURCE_CREATE_3D: u32 = 0x0204;
const VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D: u32 = 0x0205;
const VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D: u32 = 0x0206;
const VIRTIO_GPU_CMD_SUBMIT_3D: u32 = 0x0207;

// hdr.flags bit 0 (section 5.7.6.7): the device withholds this command's
// response until its fence signals, echoing flags + fence_id back -- so the
// virtqueue used-buffer notification IS the fence completion (GPU-DESIGN
// section 4.3: "we are labelling what we have", not building fence machinery).
const VIRTIO_GPU_FLAG_FENCE: u32 = crate::fence::FLAG_FENCE;
// hdr.flags bit 1 (section 5.7.6.7): hdr.ring_idx (byte 20) is valid -- the
// fence rides that per-context timeline (virglrenderer: virgl_renderer_context_
// create_fence with ring_idx) instead of the device-global one. Venus binds a
// VkQueue to a timeline at vkGetDeviceQueue2 (.ringIdx), so a queue-attributed
// submission fences on the queue's own lane (the multi-queue F3 seam).
const VIRTIO_GPU_FLAG_INFO_RING_IDX: u32 = 1 << 1;

const VIRTIO_GPU_RESP_OK_NODATA: u32 = 0x1100;
const _: () = assert!(VIRTIO_GPU_RESP_OK_NODATA == crate::gpu_api::RESP_OK_NODATA);
const VIRTIO_GPU_RESP_OK_DISPLAY_INFO: u32 = 0x1101;
const VIRTIO_GPU_RESP_OK_CAPSET_INFO: u32 = 0x1102;
const VIRTIO_GPU_RESP_OK_CAPSET: u32 = 0x1103;
/// GET_EDID's reply (VIRTIO 1.2 section 5.7.6.7): `{ hdr; u32 size; u32
/// padding; u8 edid[1024] }`.
const VIRTIO_GPU_RESP_OK_EDID: u32 = 0x1104;
const GPU_RESP_EDID_LEN: u32 = GPU_CTRL_HDR_LEN + 8 + 1024;
/// The base EDID block: the only part the scale reads (extensions carry
/// no image size the base does not).
const EDID_BLOCK_LEN: usize = 128;
const VIRTIO_GPU_RESP_OK_MAP_INFO: u32 = 0x1106;
// The host knows the command and not the resource. (To a command it does not
// know, QEMU answers ERR_UNSPEC, 0x1200.)
pub const GPU_RESP_ERR_INVALID_RESOURCE_ID: u32 = 0x1203;
const _: () = assert!(GPU_RESP_ERR_INVALID_RESOURCE_ID == crate::gpu_api::RESP_ERR_INVALID_RESOURCE_ID);

// struct virtio_gpu_config field offsets in the Device region (section 5.7.4):
// events_read @0x00, events_clear @0x04, num_scanouts @0x08, num_capsets @0x0C.
const GPUCFG_EVENTS_READ: u64 = 0x00;
const GPUCFG_EVENTS_CLEAR: u64 = 0x04;
const GPUCFG_NUM_SCANOUTS: u64 = 0x08;
const GPUCFG_NUM_CAPSETS: u64 = 0x0C;
const GPUCFG_MIN_LEN: u32 = 0x10;
/// events_read's one bit (section 5.7.4.1): the host's preferred rect or its
/// EDID changed, and GET_DISPLAY_INFO / GET_EDID now answer differently.
const VIRTIO_GPU_EVENT_DISPLAY: u32 = 1;
/// The ISR byte's second bit (section 4.1.4.5): the device's configuration
/// changed. Reading the byte clears it.
const ISR_CONFIG: u8 = 2;

// Capset ids (section 5.7.6.8 + virglrenderer): 1 = VIRGL, 2 = VIRGL2 (what
// Mesa's virgl driver prefers when offered); higher ids (venus, cross-domain,
// drm) are future consumers. Enumeration is bounded, not trusted.
const GPU_CAPSET_ENUM_MAX: u32 = 8;

pub const VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM: u32 = 1;
/// The XRGB8 sibling (opaque alpha). W-3c-1: named because WARP-WSI-DESIGN
/// 4.1's stage-0 accept set is "BGRA8/XRGB8 -- the formats the console path
/// composes today", and the presentable registration must admit both.
pub const VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM: u32 = 2;

const GPU_MAX_SCANOUTS: u32 = 16;
const GPU_DISPLAY_ONE_LEN: u32 = 24;
const GPU_RESP_DISPLAY_INFO_LEN: u32 = GPU_CTRL_HDR_LEN + GPU_MAX_SCANOUTS * GPU_DISPLAY_ONE_LEN;

const VIRTQ_DESC_F_NEXT: u16 = 1;
const VIRTQ_DESC_F_WRITE: u16 = 2;

// Wall-clock bound on the STALE-WAKE regime before the engine is declared
// STALLED (the G-5 F1 close; GPU-DESIGN 4.5.15 made the verdict recoverable). Anchored LAZILY at the first stale wake -- so the
// deadline trips on EVENT-ful non-progress: >= this many ms of wakes (an
// interrupt-ish train from host window resizes / re-latched levels, OR the
// GPU_IRQ_WAIT_TIMEOUT_NS re-poll below) with used.idx never retiring our
// command. A healthy device retires a 2D command in microseconds, so 500 ms is
// 5+ orders of margin; the first-cut bound here was a wake COUNT (16), which a
// resize config-storm during one slow-but-healthy present could exhaust -- a
// false dead-latch whose consequence is exactly the permanent console loss #31
// exists to prevent. F-A1 (C): before the timed wait, a device that never
// interrupted blocked in irq.wait() FOREVER and this deadline was unreachable
// (stale_since was only set on a post-wake iteration) -- the silent no-wake
// hang. The timeout now converts a no-wake hang into periodic timeout wakes,
// so the loop iterates, drains (catching a lost completion), and reaches this
// deadline -- the F-A1 mask+ack cures the cause; this bounds the class.
const SUBMIT_DEADLINE_MS: u64 = 500;
// A synchronous command slower than this is reported (each new high), so a
// boot that met its deadline still shows how close it came.
const SLOW_SYNC_MS: u64 = 50;
// F-A1 (C): the per-wait timeout that paces the stale-wake re-poll. Short vs
// SUBMIT_DEADLINE_MS so several drains (each a chance to catch a lost
// completion) run before the engine is declared stalled. A healthy present
// returns on the real IRQ in microseconds -- this fires only when a completion
// is late or its interrupt was lost, so its cost is paid only off the normal path.
const GPU_IRQ_WAIT_TIMEOUT_NS: u64 = 100_000_000; // 100 ms
// Bounded used.idx re-poll between stale wakes. If the wake WAS our
// completion's notification but the used.idx store is still propagating
// (the #31 live-display window), no further interrupt is coming -- the
// spin is the net for that world; the re-wait is the net for the
// stale-latched-edge world. ~tens of us of (barrier + load).
const USED_SPIN_PER_WAKE: u32 = 65536;

// Wall-clock bound on a FENCED chain before its slot is abandoned (audit
// F6). Not a deadline in the submit_and_wait sense -- it never declares
// the engine dead (a fence legitimately takes as long as its GL work, and
// a false dead-latch costs the console: #31). It bounds only OUR
// bookkeeping: 30 s is orders above any real GL job, so reaching it means
// the host renderer hung (the GPU-DESIGN section 9.2 accepted risk). A
// synchronous chain stalled this long declares it, and so does one a trusted
// takeover still waits on TAKEOVER_BOUND_MS after its chord (vote 80).
const FENCE_ABANDON_MS: u64 = 30_000;
/// A readback that parked or ran this long is said (test-mode), so a boot log
/// shows the parking rule at work (vote 81) -- but only when its park or its run
/// at least doubles the last one said, so no client can flood the console.
#[cfg(feature = "test-mode")]
const READBACK_SAY_MS: u32 = 20;
fn elapsed_ms_u32(t: Instant) -> u32 {
    u32::try_from(t.elapsed().as_millis()).unwrap_or(u32::MAX)
}
// A retirement the broker parks gives up at the same bound (gpu_api::admit).
const _: () = assert!(crate::gpu_api::PARK_BOUND_MS == FENCE_ABANDON_MS);

/// The QEMU-virt virtio-gpu default scanout geometry, used when
/// GET_DISPLAY_INFO reports no enabled scanout (never observed on QEMU;
/// fail-soft rather than fail-closed -- the display size is policy, not
/// soundness).
pub(super) const DEFAULT_DISPLAY_W: u32 = 1024;
pub(super) const DEFAULT_DISPLAY_H: u32 = 768;
/// A sanity clamp on the device-reported geometry (an absurd size would
/// size every fullscreen weave allocation).
pub(super) const MAX_DISPLAY_DIM: u32 = 8192;

// Two-page DMA ring (the gpud/probe audited single-page layout, plus a
// dedicated RESP page): page 1 holds both queues + the request region;
// the response region has its own page because the GET_CAPSET blob
// (virgl_caps_v2, ~1.2 KiB and growing upstream) outgrew the 0x300-byte
// slice page 1 had left. The Warp-2/3 winsys get_caps slot reads the
// same blob, so the headroom is a direct next consumer, not slack.
//
// The two queues have DIFFERENT sizes (#204): the controlq is 64 -- the
// QEMU device maximum, and the fenced lane's descriptor-pair budget
// (2 + 2*FENCED_SLOTS) is carved from it, so the controlq size is what
// ultimately bounds the submit pipeline depth. The cursorq stays 16
// because 16 IS its QEMU device maximum -- writing 64 there would fail
// negotiation, and nothing here submits to it anyway.
const QUEUE_SIZE: u16 = 64;
const CURSORQ_SIZE: u16 = 16;
pub const RING_DMA_SIZE: usize = 2 * PAGE_SIZE as usize;

const CTRL_DESC_OFF: u64 = 0x000;
const CTRL_AVAIL_OFF: u64 = 0x400;
const CTRL_USED_OFF: u64 = 0x500;
const CURSOR_DESC_OFF: u64 = 0x800;
const CURSOR_AVAIL_OFF: u64 = 0x900;
const CURSOR_USED_OFF: u64 = 0xA00;
const REQ_OFF: u64 = 0xB00;
const RESP_OFF: u64 = 0x1000;

/// The sync slot's request buffer: everything between the cursorq's used
/// ring and the response page. 0x100 -> 0x500 at Warp-C C-3: the compositor's
/// composition stream rides this slot (`submit_3d_sync`), and one present can
/// carry several VIRGL_CCMD_BLITs (22 dwords each) -- 0x100 admitted two. The
/// layout assert below is what makes the width safe: the buffer still ends
/// where the device-writable response region begins.
const REQ_REGION_LEN: u32 = 0x500;
const RESP_REGION_LEN: u32 = 0xF00;

// The SECOND sync slot (the W-4 C mechanism): a batched pair -- bind then
// flush, or transfer then flush -- submits both chains before waiting
// either, so the pair completes in one pacing quantum instead of two.
// The second chain owns the first descriptor pair past the fenced lane
// and small fixed carves at the tails of the request/response regions;
// nothing else moves. RESP_REGION_LEN shrank 0x1000 -> 0xF00 to fund the
// response carve: `get_capset` clamps to the constant, so a giant future
// capset reads short and SAYS so rather than overlapping RESP2.
const SYNC2_HEAD: u16 = (2 + 2 * FENCED_SLOTS) as u16;
const REQ2_OFF: u64 = 0xF80;
const REQ2_LEN: u32 = 0x80;
const RESP2_OFF: u64 = RESP_OFF + RESP_REGION_LEN as u64;
const RESP2_LEN: u32 = 0x100;

const _: () = {
    assert!(CTRL_DESC_OFF + (QUEUE_SIZE as u64) * 16 <= CTRL_AVAIL_OFF);
    assert!(CTRL_AVAIL_OFF + 4 + (QUEUE_SIZE as u64) * 2 <= CTRL_USED_OFF);
    assert!(CTRL_USED_OFF + 4 + (QUEUE_SIZE as u64) * 8 <= CURSOR_DESC_OFF);
    assert!(CURSOR_DESC_OFF + (CURSORQ_SIZE as u64) * 16 <= CURSOR_AVAIL_OFF);
    assert!(CURSOR_AVAIL_OFF + 4 + (CURSORQ_SIZE as u64) * 2 <= CURSOR_USED_OFF);
    assert!(CURSOR_USED_OFF + 4 + (CURSORQ_SIZE as u64) * 8 <= REQ_OFF);
    assert!(REQ_OFF + (REQ_REGION_LEN as u64) <= RESP_OFF);
    assert!(RESP_OFF + (RESP_REGION_LEN as u64) <= RING_DMA_SIZE as u64);
    assert!(GPU_RESP_DISPLAY_INFO_LEN <= RESP_REGION_LEN);
    // The second sync slot's carves + descriptor pair.
    assert!((SYNC2_HEAD as usize) + 2 <= QUEUE_SIZE as usize);
    assert!(REQ2_OFF + (REQ2_LEN as u64) <= RESP_OFF);
    assert!(REQ_OFF + 0x100 <= REQ2_OFF); // batched req1 (<= 0x60 today) clears the carve
    assert!(RESP2_OFF + (RESP2_LEN as u64) <= RING_DMA_SIZE as u64);
    assert!(GPU_CTRL_HDR_LEN <= RESP2_LEN);
};

// The fenced lane (Warp-2d): a SECOND DMA region for fence-bearing 3D chains
// (SUBMIT_3D + TRANSFER_*_3D), so the audited two-page sync ring above stays
// byte-identical. Slot i owns the fixed descriptor pair (2+2i, 3+2i), a
// FREQ_LEN request buffer (SUBMIT_3D carries its command stream inline;
// 64 KiB covers Mesa's VIRGL_MAX_CMDBUF, though the per-Twrite bound --
// msize, ~32 KiB -- is the effective ceiling until the Loom-carried path),
// and a GPU_CTRL_HDR_LEN response header in the tail page. A full lane
// refuses with Again (the client retries); it never blocks the serve loop
// (#31/#125: the compositor IS the console).
//
// 4 -> 16 at #204: the per-ctx share (FENCED_SLOTS / 2) was 2, and that
// depth-2 throttle -- faithfully mirrored client-side -- serialized every
// GL frame against full guest->host->retire round trips (the #215 ~300x
// per-draw collapse). 16 is the ceiling this layout admits: exactly one
// response page at FRESP_STRIDE (16 * 0x100 = PAGE_SIZE), and 2 + 2*16
// descriptor pairs fit the 64-deep controlq with headroom.
//
// FREQ_LEN shrank 64 KiB -> 36 KiB in the same change: the whole lane is
// ONE plain SYS_DMA_CREATE, whose kernel per-buffer cap is 1 MiB
// (KOBJ_DMA_MAX_SIZE), and 16 x 64 KiB + the response page overshot it by
// one page -- the allocation failed and the warden restart-looped a
// console-less tapestryd (caught by the GL-host capset gate; a 2D boot
// never allocates the lane, so the default suite is structurally blind to
// this). 36 KiB still swallows anything the byte seam can DELIVER -- one
// Twrite is one submission and msize bounds its payload at ~32 KiB
// (fenced_begin refuses larger cleanly); Mesa's 256 KiB VIRGL_MAX_CMDBUF
// only matters to the Loom bulk path (GPU-DESIGN 4.1), which will carry
// its own sizing.
pub const FENCED_SLOTS: usize = 16;
/// How long the behind-a-readback lever stands: past the ordinary bound.
#[cfg(feature = "test-mode")]
const TEST_BEHIND_MS: u128 = 800;
/// The one slot reserved for compositor-owned chains (Warp-C C-6, GPU-DESIGN
/// 4.5.13): the composed-GL present's readback rides it, so it never
/// competes with -- and can never be starved by -- the client pool, which is
/// the other FENCED_SLOTS - 1. Clients see one fewer slot; the per-ctx share
/// is unchanged. A compositor readback abandoned here poisons only this
/// slot, never a client's.
pub const COMP_FSLOT: usize = FENCED_SLOTS - 1;
const FREQ_LEN: u64 = 0x9000;
const FRESP_STRIDE: u64 = 0x100;
const FRESP_OFF: u64 = (FENCED_SLOTS as u64) * FREQ_LEN;
pub const FLANE_DMA_SIZE: usize = (FRESP_OFF + PAGE_SIZE) as usize;

const _: () = {
    assert!(2 + 2 * FENCED_SLOTS <= QUEUE_SIZE as usize);
    assert!((FENCED_SLOTS as u64) * FRESP_STRIDE <= PAGE_SIZE);
    assert!(FRESP_STRIDE >= GPU_CTRL_HDR_LEN as u64);
    // The reserved slot must leave a client pool (C-6): a lane of one would
    // give clients nothing, and the share below is derived from the WHOLE
    // lane, so it must still fit the client pool with room for a second
    // client (the round-5 F4 property).
    assert!(COMP_FSLOT >= 2 && COMP_FSLOT < FENCED_SLOTS);
    assert!(FENCED_SLOTS / 2 < COMP_FSLOT);
    // The lane is one PLAIN dma_create: stay under the kernel's 1 MiB
    // per-buffer cap (KOBJ_DMA_MAX_SIZE -- a literal here because the
    // kernel header is not visible to this crate; the runtime witness is
    // the GL-host boot, which fails loudly when this drifts).
    assert!(FLANE_DMA_SIZE <= 1024 * 1024);
    // A max-msize Twrite (one submission) must fit a slot with its
    // header: submit_3d stages GPU_CTRL_HDR_LEN + 8 + payload, and the
    // payload maxes at one Twrite = SRV_MSIZE - 23 (the Twrite envelope).
    // Derived from the seam constant, not a literal mirror of it (#204
    // audit F2): an SRV_MSIZE lift moves this floor with it instead of
    // sleeping through the drift.
    assert!(FREQ_LEN >= (crate::limits::SRV_MSIZE as u64 - 23) + 8 + GPU_CTRL_HDR_LEN as u64);
};

#[inline(always)]
unsafe fn r32(addr: u64) -> u32 {
    mmio_read32(addr)
}
#[inline(always)]
unsafe fn w32(addr: u64, v: u32) {
    mmio_write32(addr, v)
}
#[inline(always)]
unsafe fn r16(addr: u64) -> u16 {
    mmio_read16(addr)
}
#[inline(always)]
unsafe fn w16(addr: u64, v: u16) {
    mmio_write16(addr, v)
}
#[inline(always)]
unsafe fn w64(addr: u64, v: u64) {
    mmio_write64(addr, v)
}
#[inline(always)]
unsafe fn r8(addr: u64) -> u8 {
    mmio_read8(addr)
}
#[inline(always)]
unsafe fn w8(addr: u64, v: u8) {
    mmio_write8(addr, v)
}
#[inline(always)]
pub fn dsb_sy() {
    unsafe { core::arch::asm!("dsb sy", options(nostack, preserves_flags)) }
}

pub fn prewarm(va: u64, size: usize) {
    let mut off = 0u64;
    while (off as usize) < size {
        unsafe { w8(va + off, 0) };
        off += PAGE_SIZE;
    }
}

fn setup_queue(
    common: u64,
    queue: u16,
    size: u16,
    desc_pa: u64,
    avail_pa: u64,
    used_pa: u64,
) -> Option<u16> {
    unsafe {
        w16(common + CCFG_QUEUE_SELECT, queue);
        if r16(common + CCFG_QUEUE_SIZE) < size {
            return None;
        }
        w16(common + CCFG_QUEUE_SIZE, size);
        w64(common + CCFG_QUEUE_DESC, desc_pa);
        w64(common + CCFG_QUEUE_DRIVER, avail_pa);
        w64(common + CCFG_QUEUE_DEVICE, used_pa);
        let notify_off = r16(common + CCFG_QUEUE_NOTIFY_OFF);
        w16(common + CCFG_QUEUE_ENABLE, 1);
        Some(notify_off)
    }
}

/// What `init_device` negotiated, named rather than positional: a growing
/// tuple of bools is the shape that let V-0b's `ctxinit` go unreturned until
/// a build error caught it, and V-2 adds more feature bits here.
struct DevInit {
    /// The controlq doorbell VA (`notify_base + ctrl_off * notify_mul`).
    notify_va: u64,
    cursor_notify_va: u64,
    /// VIRTIO_GPU_F_VIRGL: the 3D command path exists.
    virgl: bool,
    /// VIRTIO_GPU_F_EDID negotiated: GET_EDID is legal on the wire (the
    /// display scale's physical-size source, HALCYON-SCALE 3).
    edid: bool,
    /// VIRTIO_GPU_F_CONTEXT_INIT: `context_init` selects a ctx capset.
    ctxinit: bool,
    /// VIRTIO_GPU_F_RESOURCE_BLOB: RESOURCE_CREATE_BLOB is legal. Only then
    /// may a blob command go on the wire (the spec forbids it otherwise), so
    /// this both records the offer and gates the V-1 probe.
    blob: bool,
}

fn init_device(
    common: u64,
    notify_base: u64,
    notify_mul: u64,
    notify_len: u64,
    ring_pa: u64,
) -> Result<DevInit, Error> {
    unsafe {
        // PciIrq::for_virtio completed reset and selected queue vectors.
        w8(common + CCFG_DEVICE_STATUS, STATUS_ACKNOWLEDGE);
        w8(
            common + CCFG_DEVICE_STATUS,
            STATUS_ACKNOWLEDGE | STATUS_DRIVER,
        );

        w32(common + CCFG_DEVICE_FEATURE_SELECT, 0);
        let dev_feat_lo = r32(common + CCFG_DEVICE_FEATURE);
        w32(common + CCFG_DEVICE_FEATURE_SELECT, 1);
        let dev_feat_hi = r32(common + CCFG_DEVICE_FEATURE);
        if dev_feat_hi & VIRTIO_F_VERSION_1_BIT_HI == 0 {
            say!("tapestryd: gpu lacks VIRTIO_F_VERSION_1");
            w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
            return Err(Error::Hardware);
        }

        // The device's offer, reported rather than discarded: it was read here
        // and dropped, so "does this host offer CONTEXT_INIT?" -- the question
        // that decides whether a Venus context is reachable at all -- had no
        // answer short of a new build. One line makes it a per-boot fact.
        say!(
            "tapestryd: gpu features lo=0x{:08x} (virgl={} edid={} uuid={} blob={} ctxinit={}) hi=0x{:08x}",
            dev_feat_lo,
            u32::from(dev_feat_lo & VIRTIO_GPU_F_VIRGL_BIT_LO != 0),
            u32::from(dev_feat_lo & VIRTIO_GPU_F_EDID_BIT_LO != 0),
            u32::from(dev_feat_lo & VIRTIO_GPU_F_RESOURCE_UUID_BIT_LO != 0),
            u32::from(dev_feat_lo & VIRTIO_GPU_F_RESOURCE_BLOB_BIT_LO != 0),
            u32::from(dev_feat_lo & VIRTIO_GPU_F_CONTEXT_INIT_BIT_LO != 0),
            dev_feat_hi
        );

        let virgl = dev_feat_lo & VIRTIO_GPU_F_VIRGL_BIT_LO != 0;
        // Accepted on the same accept-if-offered footing as virgl, because it
        // is the only way a context's capset can be selected -- the device
        // ignores `context_init` entirely without it, so a capset written
        // there would be silently discarded and the context would come back
        // implicitly-virgl with an OK response.
        //
        // Deliberately NOT a second gate on "is 3D available": that stays
        // `virgl` alone. The two are orthogonal, and a host could in principle
        // offer either without the other.
        let ctxinit = dev_feat_lo & VIRTIO_GPU_F_CONTEXT_INIT_BIT_LO != 0;
        // Accepted on the same accept-if-offered footing: a blob command is
        // illegal on the wire unless the feature is negotiated, so V-1's
        // guest-blob create both needs this and self-skips without it. It is
        // orthogonal to virgl and ctxinit -- a host may offer any subset.
        let blob = dev_feat_lo & VIRTIO_GPU_F_RESOURCE_BLOB_BIT_LO != 0;
        // Accepted on the same accept-if-offered footing: GET_EDID is legal
        // only once the feature is negotiated (VIRTIO 1.2 section 5.7.3),
        // and it is the display scale's only physical-size source
        // (HALCYON-SCALE 3). Orthogonal to the three above.
        let edid = dev_feat_lo & VIRTIO_GPU_F_EDID_BIT_LO != 0;
        let mut want_lo = 0u32;
        if virgl {
            want_lo |= VIRTIO_GPU_F_VIRGL_BIT_LO;
        }
        if edid {
            want_lo |= VIRTIO_GPU_F_EDID_BIT_LO;
        }
        if ctxinit {
            want_lo |= VIRTIO_GPU_F_CONTEXT_INIT_BIT_LO;
        }
        if blob {
            want_lo |= VIRTIO_GPU_F_RESOURCE_BLOB_BIT_LO;
        }
        w32(common + CCFG_DRIVER_FEATURE_SELECT, 0);
        w32(common + CCFG_DRIVER_FEATURE, want_lo);
        w32(common + CCFG_DRIVER_FEATURE_SELECT, 1);
        w32(common + CCFG_DRIVER_FEATURE, VIRTIO_F_VERSION_1_BIT_HI);

        w8(
            common + CCFG_DEVICE_STATUS,
            STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK,
        );
        if r8(common + CCFG_DEVICE_STATUS) & STATUS_FEATURES_OK == 0 {
            say!("tapestryd: gpu FEATURES_OK rejected");
            w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
            return Err(Error::Hardware);
        }

        let ctrl_off = match setup_queue(
            common,
            GPU_QUEUE_CONTROL,
            QUEUE_SIZE,
            ring_pa + CTRL_DESC_OFF,
            ring_pa + CTRL_AVAIL_OFF,
            ring_pa + CTRL_USED_OFF,
        ) {
            Some(o) => o,
            None => {
                say!("tapestryd: gpu controlq size below QUEUE_SIZE");
                w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                return Err(Error::Hardware);
            }
        };
        let cursor_off = match setup_queue(
            common,
            GPU_QUEUE_CURSOR,
            CURSORQ_SIZE,
            ring_pa + CURSOR_DESC_OFF,
            ring_pa + CURSOR_AVAIL_OFF,
            ring_pa + CURSOR_USED_OFF,
        ) {
            Some(o) => o,
            None => {
                say!("tapestryd: gpu cursorq size below CURSORQ_SIZE");
                w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                return Err(Error::Hardware);
            }
        };

        // Bound each device-supplied doorbell offset within the notify region
        // (the pci-3 F2 guard).
        for off in [ctrl_off, cursor_off] {
            if u64::from(off) * notify_mul + 2 > notify_len {
                say!("tapestryd: gpu notify doorbell past the notify region");
                w8(common + CCFG_DEVICE_STATUS, STATUS_FAILED);
                return Err(Error::Hardware);
            }
        }

        w8(
            common + CCFG_DEVICE_STATUS,
            STATUS_ACKNOWLEDGE | STATUS_DRIVER | STATUS_FEATURES_OK | STATUS_DRIVER_OK,
        );
        Ok(DevInit {
            notify_va: notify_base + u64::from(ctrl_off) * notify_mul,
            cursor_notify_va: notify_base + u64::from(cursor_off) * notify_mul,
            virgl,
            edid,
            ctxinit,
            blob,
        })
    }
}

/// The owning ctx of an abandoned slot, kept so a LATE retire can tell the
/// seam its context is healthy again (round-3 F2: un-poisoning only the
/// descriptor pair left the ctx -- and its slot -- condemned forever).


/// A retired fenced chain: the fence id + the owning seam context (pub id),
/// delivered to the server's fence pump. Attribution came from the used
/// ENTRY (the head descriptor names the slot), so no cross-context
/// signal-order assumption is load-bearing driver-side.


/// Why a fenced submission was refused (mapped to a 9P errno at the seam).


/// A fenced chain staged in its slot but not yet published (operator vote 81,
/// GPU-DESIGN 4.5.13): a readback waiting for its context's earlier chains, or
/// one of that context's later chains waiting behind it.
struct Parked {
    slot: usize,
    req_len: u32,
    tag: FenceTag,
    reach: ChainReach,
    since: Instant,
}

struct Controlq {
    ring_va: u64,
    ring_pa: u64,
    notify_va: u64,
    isr_va: u64,
    /// The device's `events_read`, or 0 on a device with no such register.
    events_va: u64,
    /// Display events taken so far, wrapping: the compositor follows a
    /// CHANGE of this by asking the device again, so a count that stands for
    /// two events loses nothing.
    display_events: u32,
    irq: PciIrq,
    /// Count of avail entries published. Up to 1 + FENCED_SLOTS chains can
    /// be outstanding (Warp-2d), so completion is attributed by used-ENTRY
    /// id -- never inferred from this cursor (the single-in-flight `seq`
    /// check died with the fenced lane).
    avail_idx: u16,
    /// Count of used entries consumed.
    used_seen: u16,
    /// Latched on a ring failure, or on a stall that outlived
    /// FENCE_ABANDON_MS or a waiting takeover's bound from its chord: no ring
    /// cursor can then be trusted against the
    /// device's consumption, so every later submit would read a
    /// freshly-zeroed response buffer as resp_type=0x0 (the #31 cascade).
    /// Fail fast + honestly instead.
    dead: bool,
    /// The synchronous deadline's own measurement: the slowest synchronous
    /// command that still retired (said at each new high past
    /// SLOW_SYNC_MS), and, once a stall latched `dead`, when and against
    /// which used.idx -- so a chain that retires after it is said once,
    /// telling a late device from one that never completes.
    sync_slowest_ms: u64,
    latched: Option<(Instant, u16)>,
    /// A synchronous chain missed its deadline and has not retired
    /// (GPU-DESIGN 4.5.15): every submission is refused until it does, and
    /// one outstanding FENCE_ABANDON_MS, or TAKEOVER_BOUND_MS from the chord of
    /// a takeover waiting on it, latches `dead`.
    stalled: Option<Instant>,
    /// The chord of a takeover not yet up, set only across the seat's phase-1 reap:
    /// a stall still standing TAKEOVER_BOUND_MS after it latches `dead` (vote 80).
    takeover_from: Option<Instant>,
    /// Stalls begun, monotone: compared across one command, it says whether
    /// that command's outcome is unknown.
    stalls: u32,
    /// When the engine last revived from a stall (`gpu_api::owed_stands_down`).
    revived_at: Option<Instant>,
    /// What the synchronous command last sent must be answered with, for a single one's.
    sync_echo: Option<crate::fence::Echo>,
    /// What late chains answered, for whoever asked (`Gpu::late_answer`).
    late: crate::gpu_api::LateAnswers,
    /// The serve loop exists. Before it (bring-up) nothing needs to stay
    /// live, so a synchronous command waits out FENCE_ABANDON_MS instead of
    /// stalling at SUBMIT_DEADLINE_MS.
    serving: bool,
    /// The latch lever (`Device::test_latch_consider`): the next
    /// synchronous wait reports its deadline passed, and with
    /// `test_stall_hold` the stalled chain's retirement is withheld.
    #[cfg(feature = "test-mode")]
    test_latch_next: bool,
    #[cfg(feature = "test-mode")]
    test_stall_hold: bool,
    /// The hold consumed a stalled chain's entry: only the lever's release ends it.
    #[cfg(feature = "test-mode")]
    test_stall_withheld: bool,
    /// The behind-a-readback lever: until `TEST_BEHIND_MS` have passed, no
    /// synchronous wait is done and a readback reads as in flight.
    #[cfg(feature = "test-mode")]
    test_behind_since: Option<Instant>,
    /// The stall lever (`Gpu::test_stall_next`): the next synchronous wait
    /// sees its chain retire, then reports the deadline missed.
    #[cfg(feature = "test-mode")]
    test_stall_late: bool,
    /// The shot, moved onto the one submission that took it; any exit but
    /// the late check spends it (`Controlq::stall_shot_bound`).
    #[cfg(feature = "test-mode")]
    test_stall_riding: bool,
    /// The fenced lane (virgl only; 0 = absent): slot i owns descriptor
    /// pair (2+2i, 3+2i), its request buffer at flane_va + i*FREQ_LEN and
    /// its response header at flane_va + FRESP_OFF + i*FRESP_STRIDE.
    flane_va: u64,
    flane_pa: u64,
    fslots: [Option<FenceTag>; FENCED_SLOTS],
    /// When each occupied slot was published -- the abandonment clock
    /// (audit F6). Without it a fence that never signals (a hung host GL
    /// job, the GPU-DESIGN section 9.2 accepted risk) pins the slot
    /// forever, and with it the serve loop's 1 ms poll clamp: an
    /// unbounded ~1 kHz spin in the console renderer.
    fslot_since: [Option<Instant>; FENCED_SLOTS],
    /// An abandoned slot's descriptors may still be written by the device,
    /// so the pair is never re-used -- retired from the pool, not freed.
    fslot_poisoned: [bool; FENCED_SLOTS],
    /// The abandoned chain's venus timeline, retained per-slot like the ctx
    /// id below: a late retire mints its `FenceVindication` after the tag is
    /// gone, and the per-timeline count needs the lane (see
    /// `FenceVindication.ring_idx`).
    fslot_poison_ring: [u8; FENCED_SLOTS],
    /// Which ctx each poisoned slot belonged to, so its late retire can
    /// vindicate that ctx (round-3 F2).
    fslot_poison_ctx: [u32; FENCED_SLOTS],
    /// What each occupied or poisoned slot's chain can reach. Beside the tag,
    /// not in it: the tag crosses to the compositor and is taken at abandon,
    /// and this must survive that, because an abandoned chain still reaches.
    fslot_reach: [ChainReach; FENCED_SLOTS],
    /// Chains staged and held back, in submission order (vote 81). Each holds its
    /// slot; none is on the device, so no abandonment clock runs for it and
    /// `device_idle` does not see it.
    parked: alloc::vec::Vec<Parked>,
    /// The slots parked chains hold: not allocatable, not published.
    fslot_parked: [bool; FENCED_SLOTS],
    /// The seat is in an episode (`Gpu::hold_parked`): nothing parked goes.
    parked_held: bool,
    /// Contexts with a released client chain: everything later of theirs parks
    /// and is released too, until a destroy of that device context completes.
    released: crate::gpu_api::Released,
    /// The owed frees a chain may not go to the device past, and who can reach
    /// them (`OwedReach`): such a chain parks until they are paid. Set by the
    /// broker before every completion pump (`Gpu::set_owed_reach`).
    owed_reach: crate::gpu_api::OwedReach,
    /// Contexts whose abandoned chain the device later retired: proof the
    /// host is finished with them, so the seam may un-poison.
    vindicated: alloc::vec::Vec<FenceVindication>,
    /// A slot-0 (sync) chain is published and unretired. Only
    /// submit_and_wait sets it, and it never returns success with it set
    /// -- drain() treats an id-0 entry outside that window as corruption.
    sync_pending: bool,
    /// The id a fenced command's OWNER is told, and the identity its
    /// completion carries back: monotone for the life of the service, never
    /// reused. It is not what the device sees -- that is `wire_next`.
    fence_next: u64,
    /// The id the DEVICE echoes. A smaller space with its own rules, so it
    /// rewinds while the device is idle (`crate::fence`).
    wire_next: u64,
    sync2_pending: bool,
    #[cfg(feature = "test-mode")]
    pair_said: bool,
    /// Fence completions drained but not yet taken by the server pump.
    completed: alloc::vec::Vec<FenceTag>,
    /// #175: hold the completion drain so a submitted fence STAYS in
    /// flight. Without it a prover that submits and then abandons races
    /// the serve loop -- the completion normally lands first, so nothing
    /// is in flight, the abandon is a no-op, and every assertion after it
    /// runs against a HEALTHY ctx while the harness reports PASS. Held
    /// completions are not dropped: clearing the hold drains them and the
    /// real vindication follows, which is what makes that leg testable.
    ///
    /// #177: gating `poll_completions` alone was NOT enough, and the first
    /// red run proved it. `submit_and_wait` calls `drain()` directly, so
    /// every synchronous controlq command (and `create3d` issues four) is
    /// its own un-gated drain. The abandoned chain's late retire therefore
    /// landed on the churn loop's FIRST command, vindicated the ctx, and
    /// the assertions ran against a healed ctx -- a lever that held the
    /// window before the trigger and none of the window after it.
    ///
    /// #178: and it is scoped to ONE ctx, not global. `default =
    /// ["test-mode"]` with no build passing --no-default-features means
    /// this ships, and `/srv/warp` `ctl` is mode 0666 -- so a global hold
    /// let any client stop every other client's fences forever. Identity
    /// cannot separate the prover from an attacker (the in-guest battery
    /// is an ordinary uid-1000 client BY DESIGN -- the same reason SA-1
    /// leaves the determinism surface ungated), so the fix is to make the
    /// POWER proportionate rather than to gate the caller: a client may
    /// hold only its own ctx's fences, which it could already stall by
    /// simply not reading them.
    #[cfg(feature = "test-mode")]
    hold_ctx: Option<u32>,
    /// #177/#178: slots whose used-ring retire was swallowed while their
    /// ctx was held. DEFERRED, never dropped -- the healing leg asserts
    /// the vindication ARRIVES on release, so discarding here would trade
    /// a vacuous wedge for a vindication that could never come. One list
    /// covers both orders: at release the slot either still holds a live
    /// tag (retire seen before the abandon) or is poisoned with the tag
    /// taken (retire seen after it), which is the same two-way branch
    /// `drain` itself makes.
    #[cfg(feature = "test-mode")]
    held_retires: alloc::vec::Vec<usize>,
    /// #175: slots actually abandoned, so the prover can assert its
    /// trigger BIT before trusting anything downstream of it.
    #[cfg(feature = "test-mode")]
    abandoned_total: u32,
    /// The longest park and run a readback say has reported (the doubling
    /// throttle on that say).
    #[cfg(feature = "test-mode")]
    rb_said: (u32, u32),
}

impl Controlq {
    /// What an owed free's repeat waits on: `Gpu::retirement_hold` less the
    /// parked chains. None is on the device, and none publishes while the
    /// pass runs, so none can reach the resource while it is freed; one that
    /// can reach it parks until the free is paid (`OwedReach`), so counting it
    /// would hold the free on the chain that waits for it.
    fn owed_free_hold(&self, res: u32, holds: impl Fn(u32, u32) -> bool) -> Hold {
        self.hold(Retired::Resource(res), holds, false)
    }

    fn hold(&self, object: Retired, holds: impl Fn(u32, u32) -> bool, parked: bool) -> Hold {
        retirement_hold(
            object,
            self.dead,
            self.sync_pending || self.sync2_pending,
            (0..FENCED_SLOTS)
                .filter(|&i| self.fslots[i].is_some())
                .map(|i| self.fslot_reach[i])
                .chain(self.parked.iter().filter(|_| parked).map(|p| p.reach)),
            (0..FENCED_SLOTS).filter(|&i| self.fslot_poisoned[i]).map(|i| self.fslot_reach[i]),
            holds,
        )
    }

    /// W-4 stall observability: every HELD fenced slot as
    /// (slot, fence_id, ctx_pub, ring_idx, readback, comp, age_ms, parked) --
    /// the ctl prints one row per entry so a post-mortem read NAMES the op
    /// class a wedged chain belongs to (run 6's whole evidence was one
    /// anonymous missing count: fenced-free 15). A parked chain (vote 81)
    /// holds its slot too; its age is the time parked.
    fn fenced_held(&self) -> alloc::vec::Vec<crate::gpu_api::HeldRow> {
        let mut rows: alloc::vec::Vec<_> = self
            .fslots
            .iter()
            .enumerate()
            .filter_map(|(i, t)| {
                t.as_ref().map(|t| {
                    let age = self.fslot_since[i]
                        .map(|s| s.elapsed().as_millis() as u64)
                        .unwrap_or(0);
                    (
                        i, t.fence_id, t.ctx_pub, t.ring_idx, t.readback, t.comp, age, false,
                    )
                })
            })
            .collect();
        for p in &self.parked {
            let t = p.tag;
            let age = p.since.elapsed().as_millis() as u64;
            rows.push((p.slot, t.fence_id, t.ctx_pub, t.ring_idx, t.readback, t.comp, age, true));
        }
        rows
    }

    fn fenced_in_flight(&self) -> u32 {
        self.fslots.iter().flatten().count() as u32
    }

    /// The ids the NEXT fenced command will carry, as (wire, owner). A pure
    /// peek: the request is staged with the wire id first, and `fenced_commit`
    /// records both only once the chain is actually published.
    fn fenced_ids(&self) -> Option<(u64, u64)> {
        Some((
            crate::fence::next(self.wire_next, self.device_idle())?,
            self.fence_next.checked_add(1)?,
        ))
    }

    /// A CLIENT chain's slot: first-fit over the client pool, which is every
    /// slot but the reserved one (Warp-C C-6). Two clients at their share
    /// (`WARP_CTX_FENCE_MAX` = FENCED_SLOTS / 2) fill the whole lane, so the
    /// compositor's own readback must not compete here; the shares are
    /// unchanged and the second client's last chain simply refuses Again.
    fn alloc_fenced_slot(&self) -> Option<usize> {
        (0..COMP_FSLOT)
            .find(|&i| self.fslots[i].is_none() && !self.fslot_poisoned[i] && !self.fslot_parked[i])
    }

    /// The reserved slot for compositor-owned chains (C-6): free and not
    /// poisoned, or None. A poisoned reserved slot comes back through the
    /// same late-retire vindication as any other; until then the readback
    /// arm parks its surfaces on stale frames rather than borrowing a
    /// client slot (a compositor chain abandoned in the client pool would
    /// shrink the lane for every client).
    fn alloc_comp_slot(&self) -> Option<usize> {
        if self.fslots[COMP_FSLOT].is_none()
            && !self.fslot_poisoned[COMP_FSLOT]
            && !self.fslot_parked[COMP_FSLOT]
        {
            Some(COMP_FSLOT)
        } else {
            None
        }
    }

    /// Every CLIENT slot poisoned and none in flight: nothing will ever free
    /// one, so a client must be told to STOP retrying (round-2 F6). Over the
    /// client pool only -- a healthy reserved slot is not one a client can
    /// ever be handed, so counting it would keep clients retrying forever
    /// against a pool that is in fact exhausted.
    fn lane_exhausted(&self) -> bool {
        (0..COMP_FSLOT).all(|i| self.fslot_poisoned[i] && self.fslots[i].is_none())
    }

    /// Reclaim slots whose chains never retired (audit F6). Bounds the
    /// spin + the slot pool WITHOUT latching `dead` (a slow device is not
    /// a dead one -- the #31 rule) and WITHOUT freeing anything the device
    /// may still touch: the descriptor pair is poisoned, and the owning
    /// ctx is told, so its backings leak rather than free.
    fn reap_abandoned(&mut self) {
        for i in 0..FENCED_SLOTS {
            let stale = match (self.fslots[i], self.fslot_since[i]) {
                (Some(_), Some(t0)) => t0.elapsed().as_millis() as u64 >= FENCE_ABANDON_MS,
                _ => false,
            };
            if !stale {
                continue;
            }
            let mut tag = self.fslots[i].take().unwrap();
            self.fslot_since[i] = None;
            self.fslot_poisoned[i] = true;
            self.fslot_poison_ctx[i] = tag.ctx_pub;
            self.fslot_poison_ring[i] = tag.ring_idx;
            tag.abandoned = true;
            say!(
                "tapestryd: gpu fence {} never retired in {} ms -- slot {} retired, ctx {} poisoned",
                tag.fence_id, FENCE_ABANDON_MS, i, tag.ctx_pub
            );
            self.completed.push(tag);
        }
    }

    /// Publish one descriptor chain: avail entry + idx bump + doorbell
    /// (VIRTIO 1.2 2.7.13.1: descriptor + ring writes visible before the
    /// idx bump).
    fn publish(&mut self, head: u16) {
        let avail_va = self.ring_va + CTRL_AVAIL_OFF;
        let slot = (self.avail_idx % QUEUE_SIZE) as u64;
        unsafe {
            w16(avail_va + 0, 0);
            w16(avail_va + 4 + slot * 2, head);
        };
        dsb_sy();
        let next = self.avail_idx.wrapping_add(1);
        unsafe { w16(avail_va + 2, next) };
        dsb_sy();
        self.avail_idx = next;
        unsafe { w16(self.notify_va, GPU_QUEUE_CONTROL) };
    }

    /// Consume every used entry the device has published, attributing each
    /// by its ENTRY id -- the head descriptor of the retired chain (the
    /// Warp-2d replacement for the single-in-flight used.idx==seq
    /// inference). Fence completions accumulate on `completed` (the server
    /// pump takes them); returns true if the pending slot-0 sync chain
    /// retired. An entry naming nothing in flight latches `dead`: the
    /// device retired a chain we never published, so no cursor is
    /// trustworthy.
    fn drain(&mut self) -> bool {
        let used_va = self.ring_va + CTRL_USED_OFF;
        let mut sync_retired = false;
        loop {
            virtio_rmb();
            let used_idx = unsafe { r16(used_va + 2) };
            if used_idx == self.used_seen {
                return sync_retired;
            }
            let outstanding = self.avail_idx.wrapping_sub(self.used_seen);
            if used_idx.wrapping_sub(self.used_seen) > outstanding {
                say!(
                    "tapestryd: gpu used.idx {} past published {} (ring corrupt)",
                    used_idx,
                    self.avail_idx
                );
                self.dead = true;
                return sync_retired;
            }
            // VIRTIO 1.2 2.7.13.2: order the used.idx observation before
            // the entry read.
            virtio_rmb();
            let entry_va = used_va + 4 + ((self.used_seen % QUEUE_SIZE) as u64) * 8;
            let id = unsafe { r32(entry_va) };
            self.used_seen = self.used_seen.wrapping_add(1);
            if id == 0 {
                if !self.sync_pending {
                    say!("tapestryd: gpu used entry id 0 with no sync chain (ring corrupt)");
                    self.dead = true;
                    return sync_retired;
                }
                // The hold lever models a chain that never retires: the
                // entry is consumed, the chain stays outstanding.
                #[cfg(feature = "test-mode")]
                if self.stalled.is_some() && core::mem::take(&mut self.test_stall_hold) {
                    self.test_stall_withheld = true;
                    say!("lictor: gpu synchronous chain retirement WITHHELD (test-latch-dead hold)");
                    continue;
                }
                self.sync_pending = false;
                sync_retired = true;
                continue;
            }
            // The batched pair's second chain (W-4 C). Attributed BEFORE the
            // fenced mapping: SYNC2_HEAD is even and would otherwise alias
            // the first out-of-pool slot index.
            if id == SYNC2_HEAD as u32 {
                if !self.sync2_pending {
                    say!(
                        "tapestryd: gpu used entry id {} with no second sync chain (ring corrupt)",
                        id
                    );
                    self.dead = true;
                    return sync_retired;
                }
                self.sync2_pending = false;
                continue;
            }
            let slot = if id >= 2 && id % 2 == 0 {
                ((id - 2) / 2) as usize
            } else {
                FENCED_SLOTS // odd / resp-desc id: never a chain head
            };
            // #177/#178: while THIS slot's ctx is held, swallow the retire
            // -- that is exactly what models "the device has not proved it
            // finished". The used entry is still consumed above, so the
            // sync chain behind it retires normally and other clients are
            // untouched; the tag is deliberately NOT taken, so the fence
            // stays in flight and `abandon` can still find it.
            // ROUND F4 [P1]: the reserved compositor slot is EXEMPT from the
            // harness hold. The lever matches on the tag's ctx, and our
            // readback's tag carries the CLIENT's ctx (AS-BUILT 1) -- so a
            // client holding its OWN ctx used to pin `COMP_FSLOT` too, which
            // freezes readback composition for EVERY client, stalls every
            // synchronous command behind that readback and pins the fenced
            // pace (Lictor's serve loop at 1 ms). #178's bound -- "the worst a client can do is wedge
            // its own ctx" -- was written when "your ctx's fences" meant only
            // your own; C-6b made that false one resource over.
            #[cfg(feature = "test-mode")]
            if slot < FENCED_SLOTS && slot != COMP_FSLOT && self.hold_ctx.is_some() {
                let held = self.fslots[slot]
                    .as_ref()
                    .map(|t| t.ctx_pub)
                    .unwrap_or(self.fslot_poison_ctx[slot]);
                if self.hold_ctx == Some(held) {
                    self.held_retires.push(slot);
                    continue;
                }
            }
            // ROUND F4, the second half: clear the staleness anchor only AFTER
            // the hold branch. It used to be cleared one line above it, so a
            // held slot had `fslot_since == None` and `reap_abandoned`'s
            // `(Some(_), Some(t0))` test could never fire on it -- the pin was
            // INDEFINITE rather than bounded by the 30 s deadline. A swallowed
            // retire must leave the slot exactly as it was.
            let published = if slot < FENCED_SLOTS { self.fslot_since[slot].take() } else { None };
            let mut tag = match self.fslots.get_mut(slot).and_then(|s| s.take()) {
                Some(t) => t,
                None => {
                    // A poisoned slot retiring LATE is expected, not
                    // corruption: we abandoned its bookkeeping, the device
                    // finished anyway. Consume it silently -- the slot
                    // stays out of the pool (its response buffer is no
                    // longer trusted to belong to any live chain).
                    if slot < FENCED_SLOTS && self.fslot_poisoned[slot] {
                        // The device just PROVED it is finished with this
                        // descriptor pair and response buffer, so the slot
                        // is safe to reuse -- return it to the pool
                        // (round-2 F6: leaving it poisoned meant four
                        // slow fences permanently killed the lane for
                        // every client, reported as a retryable E_AGAIN).
                        self.fslot_poisoned[slot] = false;
                        // Tell the seam too (round-3 F2): the device has
                        // proved it is done with this chain, so the ctx's
                        // backings are no longer at risk and its slot need
                        // not stay condemned.
                        self.vindicated.push(FenceVindication {
                            ctx_pub: self.fslot_poison_ctx[slot],
                            comp: slot == COMP_FSLOT,
                            ring_idx: self.fslot_poison_ring[slot],
                        });
                        continue;
                    }
                    say!(
                        "tapestryd: gpu used entry id {} names no in-flight chain (ring corrupt)",
                        id
                    );
                    self.dead = true;
                    return sync_retired;
                }
            };
            // A FENCE-flagged response is withheld until the fence
            // signals, so retirement IS the completion. An ERROR response
            // still retires the fence -- nothing further will run, and a
            // client waiting on a fence that can never signal is the
            // wedge this avoids. Logged, not withheld.
            let resp_va = self.flane_va + FRESP_OFF + (slot as u64) * FRESP_STRIDE;
            let rt = unsafe { r32(resp_va) };
            // ROUND F2 [P1]: record the verdict, do not merely narrate it.
            // A compositor readback that the device REFUSED must not be
            // composed from (see `FenceTag.ok`); a client's own chain still
            // retires either way -- withholding the completion would wedge a
            // client waiting on a fence that can never signal.
            tag.ok = rt == VIRTIO_GPU_RESP_OK_NODATA;
            if !tag.ok {
                say!(
                    "tapestryd: gpu fenced cmd (fence {}) resp_type={:#x}",
                    tag.fence_id,
                    rt
                );
            }
            tag.exec_ms = published.map_or(0, elapsed_ms_u32);
            #[cfg(feature = "test-mode")]
            if tag.readback
                && ((tag.parked_ms >= READBACK_SAY_MS.max(self.rb_said.0.saturating_mul(2)))
                    || (tag.exec_ms >= READBACK_SAY_MS.max(self.rb_said.1.saturating_mul(2))))
            {
                self.rb_said = (self.rb_said.0.max(tag.parked_ms), self.rb_said.1.max(tag.exec_ms));
                say!(
                    "lictor: gpu readback (fence {}, ctx {}{}) parked {} ms, retired {} ms after publication",
                    tag.fence_id,
                    tag.ctx_pub,
                    if tag.comp { ", compositor" } else { "" },
                    tag.parked_ms,
                    tag.exec_ms
                );
            }
            self.completed.push(tag);
        }
    }

    /// Service one interrupt ticket and drain the authoritative used ring.
    /// A retry leaves the ticket in the kernel for the next pump; never spin
    /// on a shared-line cooldown in the compositor's non-blocking path.
    fn service_completions(&mut self, timeout_ns: u64) -> Result<(), ()> {
        let event = self.irq.wait_timeout(timeout_ns).map_err(|_| {
            say!("tapestryd: gpu PCI interrupt wait failed");
            self.dead = true;
        })?;
        // The device's configuration interrupt comes with the queues': on
        // the line, where the ISR byte tells the two apart, or on the one
        // vector both were given, where nothing does and every ticket may
        // be either.
        let config = if self.irq.mode() == PciIrqMode::Intx {
            let isr = unsafe { r8(self.isr_va) };
            isr & ISR_CONFIG != 0
        } else {
            event.is_some()
        };
        if config {
            self.take_events();
        }
        self.drain();
        dsb_sy();
        if let Some(event) = event {
            match self.irq.complete(event) {
                Ok(()) | Err(libthyla_rs::err::Error::WouldBlock) => {}
                Err(_) => { self.dead = true; return Err(()); }
            }
        }
        if self.dead { Err(()) } else { Ok(()) }
    }

    /// Take the device's pending events: each is cleared as it is read, so
    /// the next is news, and a display event is counted. An event raised
    /// between the read and the clear is cleared uncounted, and is covered
    /// by the count this call makes: whoever follows the count asks the
    /// device afterwards, and is answered with the state after both.
    fn take_events(&mut self) {
        if self.events_va == 0 {
            return;
        }
        let events = unsafe { r32(self.events_va + GPUCFG_EVENTS_READ) };
        if events == 0 {
            return;
        }
        unsafe { w32(self.events_va + GPUCFG_EVENTS_CLEAR, events) };
        dsb_sy();
        if events & VIRTIO_GPU_EVENT_DISPLAY != 0 {
            self.display_events = self.display_events.wrapping_add(1);
        }
    }

    /// The serve loop's bounded completion pump. Even an idle queue may own
    /// a notification for work already drained by a synchronous spin poll.
    /// It must complete that ticket to rearm subsequent asynchronous work.
    /// Per-client harness holds remain enforced in drain(), never globally.
    fn poll_completions(&mut self) {
        if self.dead {
            // A dead engine will never retire anything, so the slots it
            // still holds must be released as ABANDONED right now
            // (round-2 F5): otherwise every ctx that owned one keeps a
            // nonzero fence count forever and the deferred-retire pump
            // strands its handles, mappings and pages for the process
            // lifetime. Abandoned (not completed) is the honest tag --
            // the device may still be mid-DMA, so the backings leak.
            if let Some((at, seen)) = self.latched {
                // Nothing consumes the ring once dead, so every entry past
                // `seen` is new; only a synchronous head is the abandoned
                // chain (a fenced one retiring proves nothing about it).
                let used_va = self.ring_va + CTRL_USED_OFF;
                virtio_rmb();
                let now = unsafe { r16(used_va + 2) };
                virtio_rmb();
                let mut k = seen;
                while k != now {
                    let id = unsafe { r32(used_va + 4 + ((k % QUEUE_SIZE) as u64) * 8) };
                    if id == 0 || id == SYNC2_HEAD as u32 {
                        say!(
                            "lictor: gpu synchronous chain retired {} ms after its deadline latched the engine dead",
                            at.elapsed().as_millis()
                        );
                        self.latched = None;
                        break;
                    }
                    k = k.wrapping_add(1);
                }
            }
            self.abandon_all("engine dead");
            return;
        }
        if self.service_completions(1).is_err() {
            self.abandon_all("interrupt service failed");
            return;
        }
        self.settle_stall();
        if self.dead {
            self.abandon_all("engine dead");
            return;
        }
        self.reap_abandoned();
        self.unpark();
    }

    /// A stall ends one of two ways (GPU-DESIGN 4.5.15): the drain above
    /// retired the outstanding chain through the ordinary path (revival), or
    /// it has been outstanding FENCE_ABANDON_MS, or a takeover has waited on it
    /// TAKEOVER_BOUND_MS from the chord (death, permanent).
    fn settle_stall(&mut self) {
        let Some(t0) = self.stalled else { return };
        let ms = t0.elapsed().as_millis() as u64;
        let chord_ms = self.takeover_ms();
        match crate::gpu_api::stall_verdict(self.sync_pending || self.sync2_pending, ms, chord_ms) {
            crate::gpu_api::Stall::Revived => {
                self.stalled = None;
                // Nothing was sent since the stall, so the response is the chain's own.
                if let Some(echo) = self.sync_echo.take() {
                    virtio_rmb();
                    if self.verify_sync_echo(RESP_OFF, echo).is_err() {
                        return;
                    }
                    self.late.keep(self.stalls, unsafe { r32(self.ring_va + RESP_OFF) });
                }
                self.revived_at = Some(Instant::now());
                say!("lictor: gpu synchronous chain retired {} ms after its deadline -- engine revived", ms);
            }
            crate::gpu_api::Stall::Dead => {
                self.stalled = None;
                self.latched = Some((Instant::now(), self.used_seen));
                self.dead = true;
                if ms < FENCE_ABANDON_MS {
                    say!("lictor: gpu engine stalled {} ms without a retirement, the takeover {} ms from its chord -- engine dead at the takeover's bound",
                         ms, chord_ms.unwrap_or(0));
                } else {
                    say!("lictor: gpu engine stalled {} ms without a retirement -- engine dead", ms);
                }
            }
            crate::gpu_api::Stall::Holding => {}
        }
    }

    /// How long ago the chord was, while a takeover waits on the device.
    fn takeover_ms(&self) -> Option<u64> {
        self.takeover_from.map(|t| t.elapsed().as_millis() as u64)
    }

    fn stall(&mut self) {
        self.stalled = Some(Instant::now());
        self.stalls = self.stalls.wrapping_add(1);
    }

    /// Dead, or stalled behind a chain that has not retired: no submission.
    fn refusing(&self) -> bool {
        self.dead || self.stalled.is_some()
    }

    /// Release every occupied fenced slot as abandoned (poisoning both the
    /// slot and, via the tag, its owning ctx).
    fn abandon_all(&mut self, why: &str) {
        self.abandon_matching(why, None);
        self.release_parked(why);
    }

    /// A dead engine publishes nothing again, and a gone compositor's clients wait
    /// for nothing, so every parked chain is released (`released`), not abandoned:
    /// the device never saw it, so its slot is free and nothing it names is at
    /// risk. The seam ends its context's fence stream rather than count a fence
    /// that never signals (vote 81).
    fn release_parked(&mut self, why: &str) {
        for p in core::mem::take(&mut self.parked) {
            self.fslot_parked[p.slot] = false;
            let tag = crate::gpu_api::release_tag(p.tag, elapsed_ms_u32(p.since), p.reach.ctx, &mut self.released);
            say!(
                "tapestryd: gpu fence {} released unpublished ({}) -- slot {} free, ctx {}: the device never saw it",
                tag.fence_id, why, p.slot, tag.ctx_pub
            );
            self.completed.push(tag);
        }
    }

    /// The context has a chain the device may still run: in flight, or abandoned
    /// and not yet retired (the device may still be running it). A readback of
    /// that context waits for none of these to remain (vote 81).
    fn ctx_on_device(&self, ctx_pub: u32) -> bool {
        (0..FENCED_SLOTS).any(|i| match self.fslots[i] {
            Some(t) => t.ctx_pub == ctx_pub && !self.retire_withheld(i),
            None => self.fslot_poisoned[i] && self.fslot_poison_ctx[i] == ctx_pub,
        })
    }

    /// The context has a chain abandoned and not yet retired: poisoned.
    fn ctx_poisoned(&self, ctx_pub: u32) -> bool {
        (0..FENCED_SLOTS).any(|i| {
            self.fslots[i].is_none() && self.fslot_poisoned[i] && self.fslot_poison_ctx[i] == ctx_pub
        })
    }

    /// The device retired this slot's chain but the harness hold swallowed it
    /// (#177): finished on the device, so nothing parked waits for it. Without
    /// this a held client would park the compositor's readback on the shared
    /// reserved slot, the cross-client wedge ROUND F4 closed.
    fn retire_withheld(&self, slot: usize) -> bool {
        #[cfg(feature = "test-mode")]
        {
            self.held_retires.contains(&slot)
        }
        #[cfg(not(feature = "test-mode"))]
        {
            let _ = slot;
            false
        }
    }

    fn parked_view(&self) -> alloc::vec::Vec<(u32, bool)> {
        self.parked.iter().map(|p| (p.tag.ctx_pub, p.tag.readback)).collect()
    }

    /// Publish a chain staged in `slot`. The wire id is taken here, not at
    /// staging, so the device sees wire ids in publication order whether or not
    /// the chain was parked, and the sequence rewinds only on an idle device.
    fn publish_staged(&mut self, slot: usize, req_len: u32, tag: FenceTag, reach: ChainReach) -> Result<(), ()> {
        if self.refusing() || self.flane_va == 0 || self.fslots[slot].is_some() {
            return Err(());
        }
        let Some(wire) = self.wire_take(self.device_idle()) else {
            self.dead = true;
            return Err(());
        };
        unsafe { w64(self.flane_va + (slot as u64) * FREQ_LEN + 8, wire) };
        self.fslot_reach[slot] = reach;
        self.submit_fenced(slot, req_len, tag)
    }

    /// Publish what vote 81 lets go, in submission order: a parked readback once
    /// its context has nothing on the device, with the chains behind it, up to
    /// that context's next readback. Nothing goes while the engine refuses; a
    /// stall's revival publishes at the next pump. A context `released` records
    /// has its parked chains released, as a poisoned one's are.
    ///
    /// Nothing goes while the seat holds them either. A chain published inside an
    /// episode would be client work the takeover never waited out, and the restore's
    /// fenced commands retire behind it: a client could time its readback's release
    /// so that the restore waits past the kernel's deadline, and an authenticated
    /// episode would fail.
    ///
    /// A context with an abandoned chain not yet retired has its parked chains
    /// released as refused. The chain may never retire, a parked chain has no
    /// abandonment clock, and it counts in `fenced_outstanding`, so without this
    /// one hung job would hold the console's poll at 1 ms for good and keep its
    /// slots out of `lane_exhausted`. The context is poisoned: its fence stream
    /// is over and the seam refuses its fenced work, so nothing it could still
    /// do needs them. The compositor's readback is released the same way, which
    /// frees the reserved slot for every other surface.
    fn unpark(&mut self) {
        if self.parked.is_empty() || self.refusing() || self.parked_held {
            return;
        }
        let plan = crate::gpu_api::unpark_plan(
            &self.parked_view(),
            &|c| self.ctx_on_device(c),
            &|c| self.ctx_poisoned(c),
            &|i| self.owed_reach.reaches(self.parked[i].reach),
            &self.released,
        );
        let mut keep = alloc::vec::Vec::new();
        let mut failed = false;
        for (p, what) in core::mem::take(&mut self.parked).into_iter().zip(plan) {
            if what == crate::gpu_api::Unpark::Release {
                self.fslot_parked[p.slot] = false;
                let tag = crate::gpu_api::release_tag(p.tag, elapsed_ms_u32(p.since), p.reach.ctx, &mut self.released);
                say!(
                    "tapestryd: gpu fence {} released unpublished{} -- ctx {} has an abandoned or released chain, slot {} free",
                    tag.fence_id,
                    if tag.comp { " (compositor readback)" } else { "" },
                    tag.ctx_pub,
                    p.slot
                );
                self.completed.push(tag);
                continue;
            }
            if what == crate::gpu_api::Unpark::Keep || failed {
                keep.push(p);
                continue;
            }
            let mut tag = p.tag;
            tag.parked_ms = elapsed_ms_u32(p.since);
            self.fslot_parked[p.slot] = false;
            if self.publish_staged(p.slot, p.req_len, tag, p.reach).is_err() {
                // Only a latched engine refuses here (the checks above ran on
                // this pump); the next pump releases what is left.
                self.fslot_parked[p.slot] = true;
                failed = true;
                keep.push(p);
            }
        }
        self.parked = keep;
    }

    /// The same release, optionally restricted to ONE ctx (#178). The
    /// deadline and dead-engine callers pass `None` -- a wedge that real
    /// is genuinely global. The harness verb passes its own ctx, so a
    /// client can only abandon chains it owns.
    fn abandon_matching(&mut self, why: &str, only_ctx: Option<u32>) {
        for i in 0..FENCED_SLOTS {
            // ROUND F4 [P1]: a SCOPED abandon is a client-driven lever, and our
            // readback's tag carries the client's ctx -- so without this the
            // caller could poison the shared reserved slot on demand. The
            // UNSCOPED callers (the deadline, a dead engine) still reach it:
            // a wedge that real is genuinely global.
            if only_ctx.is_some() && i == COMP_FSLOT {
                continue;
            }
            if let Some(want) = only_ctx {
                if self.fslots[i].as_ref().map(|t| t.ctx_pub) != Some(want) {
                    continue;
                }
            }
            let mut tag = match self.fslots[i].take() {
                Some(t) => t,
                None => continue,
            };
            self.fslot_since[i] = None;
            self.fslot_poisoned[i] = true;
            self.fslot_poison_ctx[i] = tag.ctx_pub;
            self.fslot_poison_ring[i] = tag.ring_idx;
            tag.abandoned = true;
            #[cfg(feature = "test-mode")]
            {
                self.abandoned_total = self.abandoned_total.saturating_add(1);
            }
            say!(
                "tapestryd: gpu fence {} released ({}) -- slot {} retired, ctx {} poisoned",
                tag.fence_id,
                why,
                i,
                tag.ctx_pub
            );
            self.completed.push(tag);
        }
    }

    /// Publish a fenced chain on slot `slot` (request already staged in
    /// the slot's flane buffer) and return WITHOUT waiting: its retirement
    /// arrives via drain()'s entry attribution.
    fn submit_fenced(&mut self, slot: usize, req_len: u32, tag: FenceTag) -> Result<(), ()> {
        if self.refusing() || self.flane_va == 0 || self.fslots[slot].is_some() {
            return Err(());
        }
        let resp_off = FRESP_OFF + (slot as u64) * FRESP_STRIDE;
        for i in 0..(GPU_CTRL_HDR_LEN as u64) {
            unsafe { w8(self.flane_va + resp_off + i, 0) };
        }
        let d = (2 + 2 * slot) as u64;
        let desc_va = self.ring_va + CTRL_DESC_OFF + d * 16;
        unsafe {
            w64(desc_va + 0, self.flane_pa + (slot as u64) * FREQ_LEN);
            w32(desc_va + 8, req_len);
            w16(desc_va + 12, VIRTQ_DESC_F_NEXT);
            w16(desc_va + 14, (d + 1) as u16);

            w64(desc_va + 16, self.flane_pa + resp_off);
            w32(desc_va + 24, GPU_CTRL_HDR_LEN);
            w16(desc_va + 28, VIRTQ_DESC_F_WRITE);
            w16(desc_va + 30, 0);
        };
        self.fslots[slot] = Some(tag);
        self.fslot_since[slot] = Some(Instant::now());
        self.publish(d as u16);
        Ok(())
    }

    /// Submit the slot-0 (sync) chain and wait for ITS retirement, draining
    /// any fenced completions that arrive first. The G-5 wait discipline is
    /// unchanged -- the used ring is the only completion authority (a wake
    /// proves only that SOME notification-ish event reached us: irqfwd
    /// collapses INTx edges, a level re-fire or a config event can latch a
    /// stale pending event, and under a live display backend (#31) such a
    /// mis-timed wake is routine), the ISR read is level hygiene per wake,
    /// the spin-poll nets the used.idx store-propagation window, and the
    /// wall-clock deadline bounds EVENT-ful non-progress. The deadline
    /// applies to THIS chain only -- fenced chains have none (a fence
    /// legitimately takes as long as its GL work). It does not stand clear of
    /// a fence backlog: a synchronous chain is fenced too (`stamp_sync`), and
    /// its fence retires behind the GL work ahead of it, so this chain can miss
    /// the deadline behind a client's draws (on V3D, behind the C-6 gate's queue,
    /// such chains retired 241 to 311 ms after it). That is a stall, not a death.
    ///
    /// A pending fenced READBACK goes further (Warp-C C-6, GPU-DESIGN 4.5.13;
    /// F2b): QEMU processes the controlq inline on its main loop and
    /// virglrenderer executes a TRANSFER_FROM_HOST_3D synchronously at decode
    /// (`glMapBufferRange` / `glReadPixels` on the resource's context -- a GL
    /// wait for every job that writes the resource), so a sync step queued
    /// behind a readback of a BUSY resource inherits that wait, for as long as
    /// the resource's owner has queued ahead of it. That device is busy, not
    /// dead, and the wait still ends at SUBMIT_DEADLINE_MS: the stall is
    /// recoverable (vote 29), and a longer wait would stop the serve loop for
    /// as long as any client chose to queue, with chords unseen and keys lost
    /// (vote 72). A command refused meanwhile answers its client an error.
    /// True when every sync chain this wait covers has retired.
    fn sync_done(&self, both: bool) -> bool {
        #[cfg(feature = "test-mode")]
        if self.test_behind_readback() {
            return false;
        }
        !self.sync_pending && (!both || !self.sync2_pending)
    }

    /// The behind-a-readback lever (`Gpu::test_behind_readback`) stands.
    #[cfg(feature = "test-mode")]
    fn test_behind_readback(&self) -> bool {
        self.test_behind_since.is_some_and(|t| t.elapsed().as_millis() < TEST_BEHIND_MS)
    }

    /// The synchronous wait, extracted so the batched pair (W-4 C) shares
    /// it verbatim: IRQ-wait + drain + bounded spin until the pending sync
    /// chain(s) retire. The caller has already written descriptors, set the
    /// pending flag(s), and published.
    fn wait_sync_done(&mut self, both: bool) -> Result<(), ()> {
        let deadline_ms = if self.serving { SUBMIT_DEADLINE_MS } else { FENCE_ABANDON_MS };
        let used_va = self.ring_va + CTRL_USED_OFF;
        let mut wakes = 0u32;
        let mut stale_since: Option<Instant> = None;
        let began = Instant::now();
        #[cfg(feature = "test-mode")]
        if core::mem::take(&mut self.test_latch_next) {
            say!(
                "lictor: gpu synchronous command missed its deadline (INJECTED by test-latch-dead{}) -- engine stalled",
                if self.test_stall_hold { ", retirement withheld" } else { "" }
            );
            self.stall();
            return Err(());
        }
        'wait: loop {
            // A timeout still drains: used-ring progress is authoritative.
            // The same pump also completes tickets after asynchronous work.
            self.service_completions(GPU_IRQ_WAIT_TIMEOUT_NS)?;
            if self.sync_done(both) {
                break 'wait;
            }
            if self.dead {
                return Err(());
            }
            // Not ours yet. If this wake WAS our completion's notification
            // with the used.idx store still propagating, no further
            // interrupt is coming -- spin-poll briefly before re-waiting.
            // A fence retiring during the spin is progress but not ours:
            // drain it (bounded by the slot count) and keep spinning.
            let mut spins = 0u32;
            while spins < USED_SPIN_PER_WAKE {
                virtio_rmb();
                if unsafe { r16(used_va + 2) } != self.used_seen {
                    self.drain();
                    if self.sync_done(both) {
                        break 'wait;
                    }
                    if self.dead {
                        return Err(());
                    }
                    continue;
                }
                spins += 1;
            }
            wakes += 1;
            let t0 = *stale_since.get_or_insert_with(Instant::now);
            if t0.elapsed().as_millis() as u64 >= deadline_ms {
                // A deadline already at the abandonment bound has spent the
                // whole of it: that chain is dead, not stalled.
                if deadline_ms >= FENCE_ABANDON_MS {
                    say!(
                        "tapestryd: gpu command never retired ({} stale wakes over {} ms) -- engine dead",
                        wakes,
                        deadline_ms
                    );
                    self.latched = Some((Instant::now(), self.used_seen));
                    self.dead = true;
                } else {
                    say!(
                        "lictor: gpu synchronous command missed its {} ms deadline ({} stale wakes) -- engine stalled, submissions refused until it retires",
                        deadline_ms,
                        wakes
                    );
                    self.stall();
                }
                return Err(());
            }
        }
        let took = began.elapsed().as_millis() as u64;
        if took >= SLOW_SYNC_MS && took > self.sync_slowest_ms {
            self.sync_slowest_ms = took;
            say!(
                "lictor: gpu synchronous command retired in {} ms (slowest yet; deadline {} ms)",
                took,
                deadline_ms
            );
        }

        // A spin may retire the chain before consuming its notification.
        // Take one bounded pass; later serve-loop passes finish any cooldown.
        let drained = self.service_completions(1);
        // The chain has retired, so the next pump revives the engine before
        // the serve loop takes another request: a stall of known length.
        #[cfg(feature = "test-mode")]
        if drained.is_ok() && core::mem::take(&mut self.test_stall_riding) {
            say!("lictor: gpu synchronous command retired past its deadline (INJECTED stall shot of test-latch-dead) -- engine stalled");
            self.stall();
            return Err(());
        }
        drained
    }

    /// The device holds no chain at all: no tagged fence, no abandoned chain
    /// still to retire, no synchronous chain inside its window. The one state
    /// in which the wire sequence may rewind (`crate::fence`).
    fn device_idle(&self) -> bool {
        !self.sync_pending
            && !self.sync2_pending
            && self.fslots.iter().all(|t| t.is_none())
            && !self.fslot_poisoned.iter().any(|p| *p)
    }

    /// Take the next WIRE id. `idle` is the caller's, sampled ONCE per
    /// submission: a second id taken for the same submission must pass
    /// `false`, because the first is about to be in flight beside it and is
    /// not yet visible in any of the flags `device_idle` reads.
    fn wire_take(&mut self, idle: bool) -> Option<u64> {
        let id = crate::fence::next(self.wire_next, idle)?;
        #[cfg(feature = "test-mode")]
        if crate::fence::rewinds(self.wire_next, idle) {
            say!("lictor: gpu fence sequence rewound at {} (device idle)", self.wire_next);
        }
        self.wire_next = id;
        Some(id)
    }

    // One wire sequence covers synchronous and fenced commands. Legacy virgl
    // completion callbacks use 32-bit IDs; exhaustion fails closed rather
    // than wrap or create a high-bit namespace they cannot return.
    /// Stamp the staged synchronous command with the fence it asks for, and
    /// return what its answer must echo (`crate::fence::asked`).
    fn stamp_sync(&mut self, offset: u64, idle: bool) -> Result<crate::fence::Echo, ()> {
        if !crate::fence::asked(unsafe { r32(self.ring_va + offset) }) {
            return Ok(crate::fence::Echo::Plain);
        }
        let Some(id) = self.wire_take(idle) else {
            self.dead = true; return Err(());
        };
        unsafe {
            w32(self.ring_va + offset + 4, r32(self.ring_va + offset + 4) | VIRTIO_GPU_FLAG_FENCE);
            w64(self.ring_va + offset + 8, id);
        }
        Ok(crate::fence::Echo::Fence(id))
    }
    fn verify_sync_echo(&mut self, offset: u64, expected: crate::fence::Echo) -> Result<(), ()> {
        let at = self.ring_va + offset;
        let flags = unsafe { r32(at + 4) };
        let id = unsafe { r32(at + 8) as u64 | ((r32(at + 12) as u64) << 32) };
        if !expected.matches(flags, id) {
            self.dead = true;
            say!("lictor: GPU synchronous completion fence mismatch");
            return Err(());
        }
        Ok(())
    }

    /// The stall lever's shot rides the next synchronous submission and no
    /// other: refused, unfenced, or ended before its chain retired, it is
    /// spent and said, never left armed for whatever command comes next.
    fn stall_shot_bound<T>(
        &mut self,
        submit: impl FnOnce(&mut Self) -> Result<T, ()>,
    ) -> Result<T, ()> {
        #[cfg(feature = "test-mode")]
        {
            self.test_stall_riding = core::mem::take(&mut self.test_stall_late);
        }
        let result = submit(self);
        #[cfg(feature = "test-mode")]
        if core::mem::take(&mut self.test_stall_riding) {
            say!("lictor: stall shot LOST -- its command was refused or ended before its chain retired");
        }
        result
    }

    fn submit_and_wait(&mut self, req_len: u32, resp_len: u32) -> Result<u32, ()> {
        self.stall_shot_bound(|q| q.submit_one(req_len, resp_len))
    }

    fn submit_one(&mut self, req_len: u32, resp_len: u32) -> Result<u32, ()> {
        // An outstanding synchronous chain still owns the descriptors and the
        // response buffer this would reuse (#31; a stall leaves one).
        if self.refusing() || self.sync_pending || self.sync2_pending {
            return Err(());
        }
        // At the hazard, not in a comment: a resp overrun is the DEVICE
        // DMA-writing past the region (round-10 F2 class).
        assert!(req_len <= REQ_REGION_LEN && resp_len <= RESP_REGION_LEN);
        for i in 0..(GPU_CTRL_HDR_LEN as u64) {
            unsafe { w8(self.ring_va + RESP_OFF + i, 0) };
        }

        let desc_va = self.ring_va + CTRL_DESC_OFF;
        unsafe {
            w64(desc_va + 0, self.ring_pa + REQ_OFF);
            w32(desc_va + 8, req_len);
            w16(desc_va + 12, VIRTQ_DESC_F_NEXT);
            w16(desc_va + 14, 1);

            w64(desc_va + 16, self.ring_pa + RESP_OFF);
            w32(desc_va + 24, resp_len);
            w16(desc_va + 28, VIRTQ_DESC_F_WRITE);
            w16(desc_va + 30, 0);
        };
        let idle = self.device_idle();
        let echo = self.stamp_sync(REQ_OFF, idle)?;
        self.sync_echo = Some(echo);
        self.sync_pending = true;
        self.publish(0);
        self.wait_sync_done(false)?;

        // VIRTIO 1.2 2.7.13.2: order the used-entry consumption before the
        // response-buffer read.
        virtio_rmb();
        self.verify_sync_echo(RESP_OFF, echo)?;
        let resp_type = unsafe { r32(self.ring_va + RESP_OFF) };
        Ok(resp_type)
    }

    /// The W-4 C primitive: two small commands queued before either wait, so
    /// an order-dependent pair (bind then flush, transfer then flush) pays
    /// ONE pacing quantum instead of two. The device consumes the controlq
    /// in submission order, so the first chain's effect is visible to the
    /// second exactly as in the sequential form; both replies are read
    /// before returning, so nothing outlives the call.
    fn submit_pair_and_wait(
        &mut self,
        req1_len: u32,
        resp1_len: u32,
        req2_len: u32,
        resp2_len: u32,
    ) -> Result<(u32, u32), ()> {
        self.stall_shot_bound(|q| q.submit_pair(req1_len, resp1_len, req2_len, resp2_len))
    }

    fn submit_pair(
        &mut self,
        req1_len: u32,
        resp1_len: u32,
        req2_len: u32,
        resp2_len: u32,
    ) -> Result<(u32, u32), ()> {
        if self.refusing() || self.sync_pending || self.sync2_pending {
            return Err(());
        }
        // At the hazard (round-10 F2): req1 past the carve corrupts the
        // pair's own second request; resp2 past its carve is the DEVICE
        // DMA-writing past the two-page ring allocation.
        assert!(
            (req1_len as u64) <= REQ2_OFF - REQ_OFF
                && resp1_len <= RESP_REGION_LEN
                && req2_len <= REQ2_LEN
                && resp2_len <= RESP2_LEN
        );
        for i in 0..(GPU_CTRL_HDR_LEN as u64) {
            unsafe { w8(self.ring_va + RESP_OFF + i, 0) };
            unsafe { w8(self.ring_va + RESP2_OFF + i, 0) };
        }

        let desc_va = self.ring_va + CTRL_DESC_OFF;
        let desc2_va = self.ring_va + CTRL_DESC_OFF + (SYNC2_HEAD as u64) * 16;
        unsafe {
            w64(desc_va + 0, self.ring_pa + REQ_OFF);
            w32(desc_va + 8, req1_len);
            w16(desc_va + 12, VIRTQ_DESC_F_NEXT);
            w16(desc_va + 14, 1);

            w64(desc_va + 16, self.ring_pa + RESP_OFF);
            w32(desc_va + 24, resp1_len);
            w16(desc_va + 28, VIRTQ_DESC_F_WRITE);
            w16(desc_va + 30, 0);

            w64(desc2_va + 0, self.ring_pa + REQ2_OFF);
            w32(desc2_va + 8, req2_len);
            w16(desc2_va + 12, VIRTQ_DESC_F_NEXT);
            w16(desc2_va + 14, SYNC2_HEAD + 1);

            w64(desc2_va + 16, self.ring_pa + RESP2_OFF);
            w32(desc2_va + 24, resp2_len);
            w16(desc2_va + 28, VIRTQ_DESC_F_WRITE);
            w16(desc2_va + 30, 0);
        };
        let idle = self.device_idle();
        let echo1 = self.stamp_sync(REQ_OFF, idle)?;
        let echo2 = self.stamp_sync(REQ2_OFF, false)?;
        // Two answers, and no one asks for a pair's late.
        self.sync_echo = None;
        self.sync_pending = true;
        self.sync2_pending = true;
        // The engagement witness (once): the W-4 C measurement run could not
        // prove FROM ITS OWN LOG that the batched path executed -- success is
        // silent by design, so a stale-binary run reads identically. One say
        // at first use makes the mechanism's engagement log-discriminable.
        #[cfg(feature = "test-mode")]
        if !self.pair_said {
            self.pair_said = true;
            say!("tapestryd: gpu pair slot armed (batched sync chain live)");
        }
        self.publish(0);
        self.publish(SYNC2_HEAD);
        self.wait_sync_done(true)?;

        // VIRTIO 1.2 2.7.13.2: order the used-entry consumption before the
        // response-buffer reads.
        virtio_rmb();
        self.verify_sync_echo(RESP_OFF, echo1)?;
        self.verify_sync_echo(RESP2_OFF, echo2)?;
        let r1 = unsafe { r32(self.ring_va + RESP_OFF) };
        let r2 = unsafe { r32(self.ring_va + RESP2_OFF) };
        Ok((r1, r2))
    }

    fn step(
        &mut self,
        label: &str,
        req_len: u32,
        resp_len: u32,
        expected: u32,
    ) -> Result<(), Error> {
        match self.submit_and_wait(req_len, resp_len) {
            Ok(t) if t == expected => Ok(()),
            Ok(t) => {
                say!(
                    "tapestryd: gpu {} resp_type={:#x} (expected {:#x})",
                    label,
                    t,
                    expected
                );
                Err(Error::Hardware)
            }
            Err(()) => {
                say!("tapestryd: gpu {} submit error", label);
                Err(Error::Hardware)
            }
        }
    }
}

// Request builders (VIRTIO 1.2 section 5.7.6 layouts; probe-derived).

unsafe fn write_ctrl_hdr(req_va: u64, cmd_type: u32) {
    w32(req_va + 0, cmd_type);
    w32(req_va + 4, 0);
    w64(req_va + 8, 0);
    w32(req_va + 16, 0);
    w8(req_va + 20, 0);
    w8(req_va + 21, 0);
    w8(req_va + 22, 0);
    w8(req_va + 23, 0);
}

// The ctx-scoped header (ctx_id at offset 16): CTX_* + SUBMIT_3D address a
// specific rendering context; everything else leaves it 0.
unsafe fn write_ctrl_hdr_ctx(req_va: u64, cmd_type: u32, ctx_id: u32) {
    write_ctrl_hdr(req_va, cmd_type);
    w32(req_va + 16, ctx_id);
}

// The fenced ctx header (Warp-2d): FLAG_FENCE + the fence id the device
// echoes in the withheld response.
unsafe fn write_ctrl_hdr_fenced(req_va: u64, cmd_type: u32, ctx_id: u32, fence_id: u64) {
    write_ctrl_hdr_ctx(req_va, cmd_type, ctx_id);
    w32(req_va + 4, VIRTIO_GPU_FLAG_FENCE);
    w64(req_va + 8, fence_id);
}

/// Byte-copy a client stream into a flane request buffer (volatile stores;
/// 8-byte bulk + byte tail; both sides little-endian, so the unaligned
/// native read preserves byte order).
fn copy_stream(dst_va: u64, src: &[u8]) {
    let mut i = 0usize;
    while i + 8 <= src.len() {
        let v = unsafe { core::ptr::read_unaligned(src.as_ptr().add(i) as *const u64) };
        unsafe { w64(dst_va + i as u64, v) };
        i += 8;
    }
    while i < src.len() {
        unsafe { w8(dst_va + i as u64, src[i]) };
        i += 1;
    }
}

/// The full-request builders shared by the sequential and batched (W-4 C)
/// forms -- one wire implementation per layout, so the pair path can never
/// drift from the single-command path by a single-site edit (round-10 F1;
/// the #230 mirror-by-meaning rule).
unsafe fn write_scanout_blob_req(
    req_va: u64,
    resource_id: u32,
    w: u32,
    h: u32,
    format: u32,
    stride: u32,
) {
    write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_SET_SCANOUT_BLOB);
    write_rect(req_va + 24, 0, 0, w, h);
    w32(req_va + 40, 0); // scanout_id
    w32(req_va + 44, resource_id);
    w32(req_va + 48, w);
    w32(req_va + 52, h);
    w32(req_va + 56, format);
    w32(req_va + 60, 0); // padding
    w32(req_va + 64, stride); // strides[0]
    w32(req_va + 68, 0);
    w32(req_va + 72, 0);
    w32(req_va + 76, 0);
    w32(req_va + 80, 0); // offsets[0..4]
    w32(req_va + 84, 0);
    w32(req_va + 88, 0);
    w32(req_va + 92, 0);
}

unsafe fn write_transfer_req(
    req_va: u64,
    resource_id: u32,
    offset: u64,
    x: u32,
    y: u32,
    w: u32,
    h: u32,
) {
    write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D);
    write_rect(req_va + 24, x, y, w, h);
    w64(req_va + 40, offset);
    w32(req_va + 48, resource_id);
    w32(req_va + 52, 0);
}

unsafe fn write_flush_req(req_va: u64, resource_id: u32, x: u32, y: u32, w: u32, h: u32) {
    write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_FLUSH);
    write_rect(req_va + 24, x, y, w, h);
    w32(req_va + 40, resource_id);
    w32(req_va + 44, 0);
}

unsafe fn write_rect(va: u64, x: u32, y: u32, w: u32, h: u32) {
    w32(va + 0, x);
    w32(va + 4, y);
    w32(va + 8, w);
    w32(va + 12, h);
}

mod cursor;

/// The GPU device: the claimed PCI function, the command ring, and the
/// display geometry. Owns the RAII handles for the Proc's lifetime
/// (persistent driver; the RW-7 quiesce at reap is the teardown).
pub struct Gpu {
    ctrl: Controlq,
    cursor: cursor::Plane,
    ring_va: u64,
    pub width: u32,
    pub height: u32,
    /// VIRTIO_GPU_F_VIRGL negotiated (the -gl device models). Warp-1 keys
    /// the capset probe on it; Warp-2 keys the 3D context path.
    pub virgl: bool,
    /// FEATURES_OK'd `VIRTIO_GPU_F_EDID`: GET_EDID is legal (HALCYON-SCALE).
    pub edid: bool,
    /// The scanout's image size in millimetres from its EDID (`query_edid`),
    /// None when the feature is absent, the query refused, or the block is
    /// garbage -- the scale then falls to 100 (HALCYON-SCALE 3).
    pub edid_mm: Option<(u32, u32)>,
    /// FEATURES_OK'd `VIRTIO_GPU_F_CONTEXT_INIT`. Gates capset-selected
    /// context creation: without it the device ignores `context_init`, so
    /// attempting a capset there yields a success response over a context
    /// that is not the requested kind.
    pub ctxinit: bool,
    /// FEATURES_OK'd `VIRTIO_GPU_F_RESOURCE_BLOB`. Gates the V-1 guest-blob
    /// path -- a blob command is illegal on the wire without it.
    pub blob: bool,
    /// W-3c-1: a monotonic tick stamped by the two commands whose RELATIVE
    /// ORDER is the display-safe teardown's whole invariant -- `set_scanout`
    /// (the unbind) and `resource_unref`. It exists because the self-test's
    /// "ordering witness" could not, in fact, witness an ordering (audit F5):
    /// checking that nothing is `bound` after the destroy catches the unbind being
    /// OMITTED, but an INVERTED teardown (unref, then unbind) clears
    /// `bound` just the same and read as a pass -- and inversion is the
    /// display-fatal arrangement the ordering exists to forbid. A per-command
    /// tick makes the order itself observable, so the arm can assert what its
    /// name claims. Counts commands ISSUED (before the response), which is
    /// the order the device sees them in.
    ///
    /// SCOPE, because the sentence above invites over-reading (round-2 F15):
    /// only `set_scanout` and `resource_unref` tick this. It is NOT a global
    /// command counter -- notably `set_scanout_blob`, the OTHER command that
    /// changes what the display names, does not participate. Anyone building
    /// a new ordering witness must add the tick to the commands it means to
    /// order rather than assume this already counts them. And a tick proves
    /// ISSUE, never ACCEPTANCE: a refused command ticks exactly like an
    /// accepted one, which is precisely how round-2 F1 got its `unbind=ok`.
    pub cmd_seq: u64,
    /// The tick at which the last `set_scanout` / `resource_unref` was issued.
    pub last_scanout_seq: u64,
    pub last_unref_seq: u64,
    /// Resources the DEVICE still scans because it REFUSED to unbind them
    /// (W-3c-1 round-2 F3). `resource_unref` DEFERS on these rather than
    /// freeing memory the display is actively reading -- the I-40
    /// `punbind_skipped` state. The next ACCEPTED scanout means the display
    /// no longer names any of them, and drains the list for real.
    ///
    /// Centralised here, not at the call sites, deliberately: round-1 F8
    /// exposed the unbind verdict and round 2 found two of three callers
    /// still dropping it. A guard every unref path passes through cannot be
    /// forgotten by the next caller added.
    condemned: [Condemned; GPU_CONDEMNED_MAX],
    condemned_n: usize,
    collect_retirements: bool,
    retired_resources: alloc::vec::Vec<u32>,
    /// Sticky: the park list overflowed, so EVERY unref defers until the next
    /// drain. Over-deferral is the safe direction (round-3 F2).
    condemned_overflowed: bool,
    /// Frees owed the device -- not acknowledged, or taken while a chain
    /// could reach the resource -- repeated until it acknowledges one, in
    /// turn. Each id stays retiring in the broker's ledger meanwhile, so no
    /// create can take it and a repeat cannot free a newer resource.
    owed_frees: alloc::collections::VecDeque<OwedFree>,
    /// `FreesOwed`'s monotone counts: frees owed, paid by a repeat, given up.
    owed_incurred: u32,
    owed_paid: u32,
    owed_leaked: u32,
    /// The stall one of the owed-free pass's own commands met, by number
    /// (`gpu_api::owed_stands_down`).
    owed_stood_down: Option<u32>,
    /// `FreesOwed`'s count of the pass's stand-downs, monotone.
    owed_stood_downs: u32,
    /// The context the next parked context's turn starts after
    /// (`gpu_api::OwedPass`), and how many frees the turns have tried,
    /// monotone.
    owed_turn: Option<u32>,
    owed_parked_firsts: u32,
    /// Self-test lever: fail the next display disable without issuing it.
    fail_next_scanout_disable: bool,
    /// Set when the lever (not the device) produced the last refusal, so the
    /// report can SAY it was injected. The code path stays identical -- that
    /// is what makes the drill valid -- but the LOG must distinguish, because
    /// the gate keys on a real refusal being absent and the self-test now
    /// deliberately produces one every boot.
    injected_refusal: bool,
    /// Condemnations dropped because the list was full. These leak for the
    /// process's life -- the safe direction (a leaked resource id costs
    /// memory; a freed one the display still scans is a UAF).
    pub condemned_lost: u32,
    /// Restores that ended on a blank output (`Stats::restores_blank`).
    pub restores_blank: u32,
    pub num_capsets: u32,
    /// The fetched preferred capset (Warp-2c: served verbatim by the
    /// /dev/warp caps file; empty when no capset was fetchable). The id +
    /// version ride the warp ctl line so a client can decode the blob.
    pub capset_blob: alloc::vec::Vec<u8>,
    pub capset_id: u32,
    pub capset_ver: u32,
    /// V-3b-3 (Model B): the VENUS capset (id=4), fetched + retained
    /// SEPARATELY from the ranked virgl capset above -- the Mesa vn_renderer
    /// backend's instance gate reads the venus wire-format / vk-xml versions
    /// from it, and a virgl capset's bytes in those fields stub the instance
    /// (device-less). Served by the `caps-venus` file; empty on a non-venus
    /// host. The id is implicitly VIRTIO_GPU_CAPSET_VENUS; the version rides
    /// the blob itself (the backend reads it from the wire), so it is not
    /// separately retained -- V-3c adds a ver/id record if the authority half
    /// needs one.
    pub venus_capset_blob: alloc::vec::Vec<u8>,
    pci: PciDev,
    /// V-3b-1c: the persistent hostmem-BAR ring-offset allocator (None on a
    /// device with no hostmem shm region). Outlives any single ring so the
    /// Model B ring path can mint + retire across a client's session.
    hostmem: Option<crate::window::Window>,
    /// V-3b-1c-2b F2: HOST3D rings retired while a client still references the
    /// GPA. The host bytes (the QEMU subregion) live OUTSIDE the kernel #847
    /// count, so reclaiming the offset here while a client's weft map -- or a
    /// claimed-but-not-yet-mapped client's transferred pin -- is live would
    /// re-hand it under the client's PTEs (a cross-client alias). A ring whose
    /// total ref count is still > 1 (any client ref beyond lictor's own map)
    /// is parked here -- lictor KEEPS its own VA mapped so `t_hostmem_refcount`
    /// can re-query it -- and reaped by `reap_hostmem_parked` once the count drops
    /// to 1. A client that never unmaps pins no more than its program's share of the
    /// window (`Objects::window_room`), which counts what is parked.
    hostmem_parked: alloc::vec::Vec<ParkedRing>,
    /// V-3b-2 xproc-E2E: the host3d-ring reap ledger. `park` counts retires that
    /// PARKED (a client ref beyond lictor's own map kept the offset live);
    /// `reap` counts parked rings later let go of (the client released, so the
    /// total ref count dropped to 1): freed then, or owed (`ParkedRing::clear`). The cross-Proc lifecycle E2E reads both via
    /// the warp ctl to witness park-on-mapped-retire -> reclaim-on-release with a
    /// REAL client refcount. A real leak-shape ledger like `warp_probe_parked`
    /// (readable on production, not test-mode): a park that never reaps is the
    /// shape of a client that never released, bounded by its share of the window.
    hostmem_park_count: u64,
    hostmem_reap_count: u64,
    _ring: Dma,
    _flane: Option<Dma>,
}

impl Gpu {
    /// Claim + bring up the virtio-gpu PCI function: transport handshake,
    /// both queues, then GET_DISPLAY_INFO for the scanout geometry.
    /// `flane_va` is the fenced lane's mapping slot -- allocated only when
    /// VIRGL negotiates (a 2D device never sees a fence-bearing command;
    /// the seam answers E_OPNOTSUPP), so plain boots pay nothing (Warp-2d).
    /// `host_memory`: the device's host memory window may be used. Not after an
    /// earlier broker of this boot ended without unmapping what it had there: a
    /// device reset leaves those regions in QEMU's window, over memory it has
    /// freed, and QEMU aborts, and the VM with it, when a new one takes the
    /// same name. Vulkan needs the window, so it is not offered then either
    /// (vote M118).
    pub fn probe(
        bar_window_va: u64,
        ring_va: u64,
        flane_va: u64,
        blob_probe_va: u64,
        host_memory: bool,
    ) -> Result<Gpu, Error> {
        let pci = unsafe { PciDev::claim(VIRTIO_DEVICE_ID_GPU, bar_window_va) }.map_err(|e| {
            say!("tapestryd: gpu PCI claim/map failed {:?}", e);
            Error::Hardware
        })?;

        let (common_va, common_len) = pci.region(PciRegion::Common).ok_or_else(|| {
            say!("tapestryd: gpu no common-cfg region");
            Error::Hardware
        })?;
        if common_len < CCFG_MIN_LEN {
            say!(
                "tapestryd: gpu common-cfg region too small ({})",
                common_len
            );
            return Err(Error::Hardware);
        }
        let (notify_base, notify_len) = pci.region(PciRegion::Notify).ok_or_else(|| {
            say!("tapestryd: gpu no notify region");
            Error::Hardware
        })?;
        let isr_va = pci
            .region(PciRegion::Isr)
            .ok_or_else(|| {
                say!("tapestryd: gpu no ISR region");
                Error::Hardware
            })?
            .0;
        let notify_mul = u64::from(pci.notify_off_multiplier());
        let events_va = match pci.region(PciRegion::Device) {
            Some((va, len)) if len >= GPUCFG_NUM_SCANOUTS as u32 => va,
            _ => 0,
        };
        let irq = PciIrq::for_virtio(&pci, &[0, 1]).map_err(|_| {
            say!("tapestryd: gpu PCI interrupt endpoint creation failed");
            Error::Hardware
        })?;

        say!("tapestryd: gpu PCI IRQ mode={:?} vector={}", irq.mode(), irq.vector());
        let rw_map = Rights::READ | Rights::WRITE | Rights::MAP;
        let prot = T_PROT_READ | T_PROT_WRITE;
        let ring = unsafe { Dma::new(RING_DMA_SIZE, rw_map, ring_va, prot) }.map_err(|_| {
            say!("tapestryd: SYS_DMA_CREATE(gpu ring) failed");
            Error::Hardware
        })?;
        prewarm(ring.base_va() as u64, RING_DMA_SIZE);
        let ring_pa = ring.paddr();

        let DevInit {
            notify_va,
            cursor_notify_va,
            virgl,
            edid,
            ctxinit,
            blob,
        } = init_device(
            common_va,
            notify_base,
            notify_mul,
            u64::from(notify_len),
            ring_pa,
        )?;

        let flane = if virgl {
            let f = unsafe { Dma::new(FLANE_DMA_SIZE, rw_map, flane_va, prot) }.map_err(|_| {
                // init_device already set DRIVER_OK. Stop DMA before the
                // earlier ring local unwinds on this constructor failure.
                unsafe { w8(common_va + CCFG_DEVICE_STATUS, 0); }
                dsb_sy();
                say!("tapestryd: SYS_DMA_CREATE(gpu fenced lane) failed");
                Error::Hardware
            })?;
            prewarm(f.base_va() as u64, FLANE_DMA_SIZE);
            Some(f)
        } else {
            None
        };
        let flane_pa = flane.as_ref().map_or(0, |f| f.paddr());
        // V-3b-1c: the persistent hostmem ring-offset allocator, sized to the
        // hostmem BAR's shm region (shm id 1). None on a device without it, and
        // where it may not be used.
        let hostmem = pci
            .shm_region(1)
            .filter(|_| host_memory)
            .map(|(_, len)| crate::window::Window::new(len));
        if !host_memory && pci.shm_region(1).is_some() {
            say!("lictor: Vulkan is off until the machine restarts: an earlier lictor may have left host memory mapped");
        }

        if irq.mode() == PciIrqMode::Intx { unsafe { let _ = r8(isr_va); } }
        dsb_sy();
        if irq.arm().is_err() {
            unsafe { w8(common_va + CCFG_DEVICE_STATUS, 0); }
            dsb_sy();
            return Err(Error::Hardware);
        }
        let mut gpu = Gpu {
            cursor: cursor::Plane::new(cursor_notify_va),
            ctrl: Controlq {
                ring_va,
                ring_pa,
                notify_va,
                isr_va,
                events_va,
                display_events: 0,
                irq,
                avail_idx: 0,
                used_seen: 0,
                dead: false,
                sync_slowest_ms: 0,
                latched: None,
                stalled: None,
                takeover_from: None,
                stalls: 0,
                sync_echo: None,
                late: crate::gpu_api::LateAnswers::default(),
                revived_at: None,
                serving: false,
                #[cfg(feature = "test-mode")]
                test_latch_next: false,
                #[cfg(feature = "test-mode")]
                test_stall_hold: false,
                #[cfg(feature = "test-mode")]
                test_stall_withheld: false,
                #[cfg(feature = "test-mode")]
                test_behind_since: None,
                #[cfg(feature = "test-mode")]
                test_stall_late: false,
                #[cfg(feature = "test-mode")]
                test_stall_riding: false,
                flane_va: if flane.is_some() { flane_va } else { 0 },
                flane_pa,
                fslots: [None; FENCED_SLOTS],
                fslot_since: [None; FENCED_SLOTS],
                fslot_poisoned: [false; FENCED_SLOTS],
                fslot_reach: [ChainReach::default(); FENCED_SLOTS],
                parked: alloc::vec::Vec::new(),
                fslot_parked: [false; FENCED_SLOTS],
                parked_held: false,
                released: crate::gpu_api::Released::default(),
                owed_reach: crate::gpu_api::OwedReach::default(),
                fslot_poison_ring: [0; FENCED_SLOTS],
                fslot_poison_ctx: [0; FENCED_SLOTS],
                vindicated: alloc::vec::Vec::new(),
                sync_pending: false,
                fence_next: 0,
                wire_next: crate::fence::FENCE_START,
                sync2_pending: false,
                #[cfg(feature = "test-mode")]
                pair_said: false,
                completed: alloc::vec::Vec::new(),
                #[cfg(feature = "test-mode")]
                hold_ctx: None,
                #[cfg(feature = "test-mode")]
                held_retires: alloc::vec::Vec::new(),
                #[cfg(feature = "test-mode")]
                abandoned_total: 0,
                #[cfg(feature = "test-mode")]
                rb_said: (0, 0),
            },
            ring_va,
            width: DEFAULT_DISPLAY_W,
            height: DEFAULT_DISPLAY_H,
            virgl,
            edid,
            edid_mm: None,
            ctxinit,
            blob,
            cmd_seq: 0,
            last_scanout_seq: 0,
            last_unref_seq: 0,
            condemned: [Condemned {
                res: 0,
                unref_requested: false,
            }; GPU_CONDEMNED_MAX],
            condemned_n: 0,
            collect_retirements: false,
            retired_resources: alloc::vec::Vec::new(),
            condemned_overflowed: false,
            owed_frees: alloc::collections::VecDeque::new(),
            owed_incurred: 0,
            owed_paid: 0,
            owed_leaked: 0,
            owed_stood_down: None,
            owed_stood_downs: 0,
            owed_turn: None,
            owed_parked_firsts: 0,
            fail_next_scanout_disable: false,
            injected_refusal: false,
            condemned_lost: 0,
            restores_blank: 0,
            num_capsets: 0,
            capset_blob: alloc::vec::Vec::new(),
            capset_id: 0,
            capset_ver: 0,
            venus_capset_blob: alloc::vec::Vec::new(),
            pci,
            hostmem,
            hostmem_parked: alloc::vec::Vec::new(),
            hostmem_park_count: 0,
            hostmem_reap_count: 0,
            _ring: ring,
            _flane: flane,
        };

        // An event from before this driver existed says nothing the question
        // below does not ask afresh: it is taken, and not counted.
        gpu.ctrl.take_events();
        gpu.ctrl.display_events = 0;
        gpu.read_display_info()?;
        // HALCYON-SCALE 3: the physical size, once, beside the geometry
        // (re-queried by `mode auto`). A refusal or garbage is None -- the
        // scale then stands at 100 -- and either way the line says the
        // measurement, so the claim about this host's EDID is never a memory.
        gpu.edid_mm = gpu.query_edid().unwrap_or(None);
        match gpu.edid_mm {
            Some((w, h)) => say!("tapestryd: edid {}x{} mm for {}x{} px", w, h, gpu.width, gpu.height),
            None => say!("tapestryd: edid none (feature {}); scale 100", gpu.edid as u32),
        }
        if gpu.virgl {
            gpu.probe_capsets()?;
            gpu.blob_probe(blob_probe_va)?;
            gpu.host3d_probe()?;
            gpu.hostmem_map_probe()?;
        }
        say!(
            "tapestryd: gpu up -- {}x{}, pci intid={}, virgl={} capsets={}",
            gpu.width,
            gpu.height,
            gpu.pci.intid().unwrap_or(0),
            gpu.virgl as u32,
            gpu.num_capsets
        );
        Ok(gpu)
    }

    /// The Warp-1 capset probe (GPU-DESIGN.md section 12): enumerate the
    /// virgl capability sets and fetch the preferred blob, as boot-log
    /// evidence that the 3D command path round-trips. Only `num_capsets`
    /// is kept -- the object model lands at Warp-2. Runs only when VIRGL
    /// was negotiated, so a 2D-device boot never executes it (its two
    /// residual deltas -- the RESP page PA and this log line's format --
    /// are behavior-equivalent, not byte-identical).
    ///
    /// Failure disposition (audit W1 F1): a missing/short device-cfg
    /// region OR a capset command the device merely REFUSES (resp-type
    /// mismatch -- `submit_and_wait` returned Ok, so the engine is
    /// healthy and `Controlq.dead` is UNSET) degrades to 2D with a log
    /// line: the probe is evidence, and evidence must never cost the
    /// console (a probe-fatal tapestryd would warden-restart-loop with
    /// no renderer on a device whose 2D path works). Only a real engine
    /// death (`dead` latched: wait error / deadline / ring corruption)
    /// propagates -- there every later 2D command would fail anyway, and
    /// honest-fast beats a doomed limp.
    fn probe_capsets(&mut self) -> Result<(), Error> {
        let (dev_va, dev_len) = match self.pci.region(PciRegion::Device) {
            Some(r) => r,
            None => {
                say!("tapestryd: gpu virgl but no device-cfg region; capsets unknown");
                return Ok(());
            }
        };
        if dev_len < GPUCFG_MIN_LEN {
            say!(
                "tapestryd: gpu device-cfg region too small ({}); capsets unknown",
                dev_len
            );
            return Ok(());
        }
        let scanouts = unsafe { r32(dev_va + GPUCFG_NUM_SCANOUTS) };
        self.num_capsets = unsafe { r32(dev_va + GPUCFG_NUM_CAPSETS) };
        say!(
            "tapestryd: gpu virgl -- num_scanouts={} num_capsets={}",
            scanouts,
            self.num_capsets
        );

        // Rank: VIRGL2 (2) > VIRGL (1) > anything else; fetch one blob.
        let rank = |i: u32| -> u32 {
            match i {
                2 => 3,
                1 => 2,
                _ => 1,
            }
        };
        let mut best: Option<(u32, u32, u32)> = None;
        let mut saw_venus = false;
        // (ver, size) of the enumerated venus capset, for the separate
        // caps-venus fetch below (Model B).
        let mut venus_info: Option<(u32, u32)> = None;
        for idx in 0..self.num_capsets.min(GPU_CAPSET_ENUM_MAX) {
            let (id, ver, size) = match self.get_capset_info(idx) {
                Ok(t) => t,
                Err(e) => {
                    if self.ctrl.dead {
                        return Err(e);
                    }
                    say!(
                        "tapestryd: gpu capset[{}] refused (engine healthy); 2D only",
                        idx
                    );
                    return Ok(());
                }
            };
            say!(
                "tapestryd: gpu capset[{}] id={} max_version={} max_size={}",
                idx,
                id,
                ver,
                size
            );
            if id == VIRTIO_GPU_CAPSET_VENUS {
                saw_venus = true;
                venus_info = Some((ver, size));
            }
            // An enumerated-but-empty capset is not fetchable (audit W1
            // F1: a VMM may list an id its renderer lacks with size 0;
            // rank-by-id alone would prefer it over a populated one).
            if size == 0 {
                continue;
            }
            if best.map_or(true, |(bid, _, _)| rank(id) > rank(bid)) {
                best = Some((id, ver, size));
            }
        }
        if let Some((id, ver, size)) = best {
            match self.get_capset(id, ver, size) {
                Ok(blob) => {
                    self.capset_blob = blob;
                    self.capset_id = id;
                    self.capset_ver = ver;
                }
                Err(e) => {
                    if self.ctrl.dead {
                        return Err(e);
                    }
                    say!(
                        "tapestryd: gpu GET_CAPSET id={} refused (engine healthy); 2D only",
                        id
                    );
                }
            }
        }
        // V-3b-3 (Model B): retain the VENUS capset separately (served by the
        // caps-venus file) for the vn_renderer backend's instance gate -- the
        // ranked virgl blob above is the wrong shape for it. Fetch only a
        // populated enumerated venus capset (size 0 = a listed-but-absent id).
        // Not where the host memory window may not be used: a client that read it
        // would find every ring and every mapping refused.
        if let Some((vver, vsize)) = venus_info {
            if vsize > 0 && (self.hostmem.is_some() || self.pci.shm_region(1).is_none()) {
                match self.get_capset(VIRTIO_GPU_CAPSET_VENUS, vver, vsize) {
                    Ok(blob) => {
                        self.venus_capset_blob = blob;
                    }
                    Err(e) => {
                        if self.ctrl.dead {
                            return Err(e);
                        }
                        say!("tapestryd: gpu GET_CAPSET id=4 (venus) refused (engine healthy)");
                    }
                }
            }
        }

        // Warp-6 V-0b: is a capset-SELECTED context actually creatable, or is
        // the selection ignored? Those two questions share a success response,
        // so this is only meaningful with the controls the venus gate asserts
        // around it (a capset-2 positive control on both legs; a capset-4
        // create that must FAIL on a no-venus boot). Same failure disposition
        // as the rest of this function (audit W1 F1): a refusal with a healthy
        // engine is a log line, only a real engine death propagates.
        if !self.ctxinit {
            // Not a failure -- the host does not offer the feature. Said out
            // loud: silence here would read as "the probe passed", and a
            // create attempted anyway returns OK over an implicitly-virgl
            // context, the false pass this rung exists to avoid.
            say!("tapestryd: gpu ctx-capset skipped (F_CONTEXT_INIT not offered)");
        } else {
            // The POSITIVE control first and deliberately first: if a plain
            // virgl capset cannot be created either, a later id=4 refusal says
            // nothing about Venus and everything about the engine. Distinct ctx
            // ids per capset so a failed destroy cannot make the next create
            // collide on a duplicate id and read as a Venus refusal.
            for (want, label, ctx) in [
                (VIRTIO_GPU_CAPSET_VIRGL2, "id=2", PROBE_CTX_ID_VIRGL),
                (VIRTIO_GPU_CAPSET_VENUS, "id=4", PROBE_CTX_ID_VENUS),
            ] {
                if want == VIRTIO_GPU_CAPSET_VENUS && !saw_venus {
                    say!("tapestryd: gpu ctx-capset id=4 skipped (capset not enumerated)");
                    continue;
                }
                match self.ctx_create_capset(ctx, want, b"warp-v0b-probe") {
                    Ok(()) => {
                        say!("tapestryd: gpu ctx-capset {} CREATED", label);
                        // The probe is evidence, not a resource: destroy at
                        // once. A destroy refusal is logged and otherwise
                        // ignored -- the id is never reused, so a leak costs one
                        // host context and must not cost the console.
                        if self.ctx_destroy(ctx).is_err() && !self.ctrl.dead {
                            say!("tapestryd: gpu ctx-capset {} destroy refused", label);
                        }
                    }
                    Err(e) => {
                        if self.ctrl.dead {
                            return Err(e);
                        }
                        say!(
                            "tapestryd: gpu ctx-capset {} REFUSED (engine healthy)",
                            label
                        );
                    }
                }
            }
        }
        Ok(())
    }

    /// Warp-6 V-1: is a GUEST blob creatable on this host? The rung after
    /// V-0b, gated one feature further along. Like the ctx-capset probe it is
    /// meaningful ONLY with the controls the venus gate asserts -- the same
    /// discrimination shape: a blob CREATED on the venus (blob=on) leg and
    /// `skipped` on the no-blob control, since a blob command is illegal on
    /// the wire without F_RESOURCE_BLOB negotiated. Venus's command ring is a
    /// guest blob (GPU-DESIGN section 2.4), so this is Warp-6's real
    /// prerequisite -- but the object model, mapping and coherency are V-3.
    ///
    /// A dedicated one-page DMA backs the blob rather than borrowing the ring
    /// or the fenced lane: the probe never transfers to it, but its own buffer
    /// removes the question of whether creating a resource over a live
    /// transport region leaves host-side residue, and it prefigures V-3's real
    /// ring buffer. The buffer Drops (handle close + unmap) when this returns.
    ///
    /// Failure disposition matches probe_capsets exactly (audit W1 F1): a
    /// backing alloc that fails, or a create the device merely REFUSES with a
    /// healthy engine, is a log line; only a latched engine death propagates.
    fn blob_probe(&mut self, backing_va: u64) -> Result<(), Error> {
        if !self.blob {
            // Not a failure -- the host does not offer the feature. Said out
            // loud so the control leg's silence is a positive "skipped", not
            // an absent line a broken fixture could equally produce.
            say!("tapestryd: gpu blob-create skipped (F_RESOURCE_BLOB not offered)");
            return Ok(());
        }
        let rw_map = Rights::READ | Rights::WRITE | Rights::MAP;
        let prot = T_PROT_READ | T_PROT_WRITE;
        let backing = match unsafe { Dma::new(PAGE_SIZE as usize, rw_map, backing_va, prot) } {
            Ok(d) => d,
            Err(_) => {
                say!("tapestryd: gpu blob-create backing alloc failed; skipped");
                return Ok(());
            }
        };
        // A device-global guest blob over the single backing page. blob_flags
        // 0: the bare object, no USE_MAPPABLE -- V-1 proves creation, the ring
        // (V-3) exercises mapping.
        match self.resource_create_blob(
            BLOB_PROBE_RES_ID,
            VIRTIO_GPU_BLOB_MEM_GUEST,
            0,
            backing.paddr(),
            PAGE_SIZE as u32,
        ) {
            Ok(()) => {
                say!("tapestryd: gpu blob-create guest CREATED");
                // Evidence, not a resource: unref at once. On a CONFIRMED
                // unref the host has released the backing, so `backing` may
                // Drop (unmap + free) safely at scope end. On a FAILED unref
                // (engine alive) the host may still reference these pages, so
                // LEAK the buffer rather than unmap under a live reference -- a
                // theoretical UAF (the probe issues no transfer, so the host
                // never DMAs a bare blob), but one page leaked once at init is
                // the correct trade against unmapping referenced memory. The
                // id is never reused, so the host-side resource leak is bounded
                // to one context's worth.
                if self.resource_unref(BLOB_PROBE_RES_ID).is_err() {
                    if !self.ctrl.dead {
                        say!("tapestryd: gpu blob-create unref refused; backing leaked");
                    }
                    core::mem::forget(backing);
                }
            }
            Err(e) => {
                if self.ctrl.dead {
                    // The engine died with the create PUBLISHED but unretired
                    // (submit_and_wait rings the doorbell before it waits): the
                    // device MAY already have recorded the guest mem_entry PA
                    // into a live host resource. So leak the backing rather than
                    // unmap under a possibly-live reference -- SF1's principle,
                    // its create-Err sibling. Leaving the two branches to
                    // disagree is the trap that reuses the wrong disposition at
                    // V-3, where transfers exist (round F1).
                    core::mem::forget(backing);
                    return Err(e);
                }
                // A HEALTHY refusal means the device processed-and-rejected the
                // create, holding no backing reference, so `backing` Drops
                // (unmap) safely below.
                say!("tapestryd: gpu blob-create guest REFUSED (engine healthy)");
            }
        }
        Ok(())
    }

    /// Warp-6 V-3b-1a: prove the HOST3D + MAP_BLOB path against the real host.
    /// Model B's first risk retired -- does QEMU's virtio-gpu-gl answer
    /// RESOURCE_MAP_BLOB for a HOST3D blob, and does it need a rendering
    /// context? A HOST3D blob_id=0 mappable blob is the venus renderer's shm
    /// path (vkr: blob_id==0 && flags==USE_MAPPABLE), reached only via a
    /// capset-4 (venus) context -- a virgl ctx or device-global is refused
    /// RESP_ERR_UNSPEC. Arm A (venus ctx) is the POSITIVE (the Model B ring
    /// substrate); Arm B (device-global) is the NEGATIVE control whose refusal
    /// confirms the venus-ctx requirement. Each says its verdict + the map_info cache
    /// word out loud, so an absent line is a broken fixture, never a pass; a
    /// device without hostmem (plain virgl, or the 2D dev device) is a positive
    /// "skipped", not silence. Init-time, pre-Server, like blob_probe: each arm
    /// unmaps + unrefs its evidence before any client exists.
    ///
    /// Deliberate deviation from probe_capsets/blob_probe: those propagate a
    /// latched engine death (`self.ctrl.dead`) up to fail bringup fast; this
    /// probe swallows every outcome (always returns Ok). It runs LAST and
    /// venus/HOST3D is an optional path, so a REFUSAL here must not fail the
    /// whole bring-up: Lictor is the console, and a propagate would turn a
    /// venus-only fault into a warden restart loop with no console at all. A
    /// command the device never answers does fail it, whatever this returns:
    /// nothing may be sent past it, and its wait outlasts warden's for readiness.
    fn host3d_probe(&mut self) -> Result<(), Error> {
        if !self.blob {
            say!("tapestryd: gpu host3d-map skipped (F_RESOURCE_BLOB not offered)");
            return Ok(());
        }
        if self.hostmem.is_none() {
            say!("tapestryd: gpu host3d-map skipped (no hostmem shm region)");
            return Ok(());
        }
        if !self.ctxinit {
            say!("tapestryd: gpu host3d-map skipped (no CONTEXT_INIT -- venus ctx unavailable)");
            return Ok(());
        }
        // Arm A (POSITIVE): a HOST3D blob_id=0 mappable blob under a VENUS
        // (capset-4) context -- the vkr shm path, the Model B ring substrate.
        if self
            .ctx_create_capset(
                HOST3D_PROBE_CTX_ID,
                VIRTIO_GPU_CAPSET_VENUS,
                b"host3d-probe",
            )
            .is_err()
        {
            say!("tapestryd: gpu host3d-map venus ctx create failed; skipped");
            return Ok(());
        }
        self.host3d_probe_arm("venus-ctx", HOST3D_PROBE_RES_CTX, HOST3D_PROBE_CTX_ID, 0);
        let _ = self.ctx_destroy(HOST3D_PROBE_CTX_ID);

        // Arm B (NEGATIVE control): device-global (ctx_id 0). A HOST3D blob_id=0
        // create with no vkr context is EXPECTED to be refused; its refusal
        // confirms the venus-ctx requirement is real, not incidental to Arm A.
        // A distinct hostmem offset so it never aliases Arm A's subregion.
        self.host3d_probe_arm("global", HOST3D_PROBE_RES_GLOBAL, 0, PAGE_SIZE as u64);
        Ok(())
    }

    /// One arm of host3d_probe: create a HOST3D mappable blob under `ctx_id`,
    /// MAP_BLOB it at `offset`, say the verdict, then unmap + unref. A failed
    /// unref leaks the (never-reused) host resource id, per blob_probe.
    fn host3d_probe_arm(&mut self, tag: &str, res_id: u32, ctx_id: u32, offset: u64) {
        match self.create_host3d_blob(
            res_id,
            ctx_id,
            VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE,
            PAGE_SIZE as u32,
            0, // blob_id 0: a probe blob binds no VkDeviceMemory
        ) {
            Ok(()) => match self.map_blob(res_id, offset) {
                Ok(mi) => {
                    say!(
                        "tapestryd: gpu host3d-map {} MAPPED (map_info={:#x})",
                        tag,
                        mi
                    );
                    let _ = self.unmap_blob(res_id);
                }
                Err(_) => say!(
                    "tapestryd: gpu host3d-map {} create OK but MAP refused",
                    tag
                ),
            },
            Err(_) => say!("tapestryd: gpu host3d-map {} create refused", tag),
        }
        let _ = self.resource_unref(res_id);
    }

    /// Warp-6 V-3b-1c: prove the persistent hostmem RING ENGINE. V-3b-1b proved a
    /// single guest-mapped HOST3D blob; this exercises the reusable
    /// mint_host3d_ring / drop_host3d_ring lifecycle the Model B ring path
    /// (V-3b-1c-2) and the venus-stream forward (V-3b-2) build on. Init-time,
    /// pre-Server, like host3d_probe, and swallows every outcome (Ok) for the same
    /// last-probe / optional-venus reason -- a refusal here never fails the console.
    fn hostmem_map_probe(&mut self) -> Result<(), Error> {
        if !self.blob {
            say!("tapestryd: gpu hostmem-ring skipped (F_RESOURCE_BLOB not offered)");
            return Ok(());
        }
        if self.hostmem.is_none() {
            say!("tapestryd: gpu hostmem-ring skipped (no hostmem shm region)");
            return Ok(());
        }
        if !self.ctxinit {
            say!("tapestryd: gpu hostmem-ring skipped (no CONTEXT_INIT -- venus ctx unavailable)");
            return Ok(());
        }
        if self
            .ctx_create_capset(
                HOSTMEM_PROBE_CTX_ID,
                VIRTIO_GPU_CAPSET_VENUS,
                b"hostmem-probe",
            )
            .is_err()
        {
            say!("tapestryd: gpu hostmem-ring venus ctx create failed; skipped");
            return Ok(());
        }
        self.hostmem_ring_probe();
        let _ = self.ctx_destroy(HOSTMEM_PROBE_CTX_ID);
        Ok(())
    }

    /// The V-3b-1c engine proof: mint TWO HOST3D rings under one venus ctx (the
    /// allocator must hand DISTINCT offsets), round-trip a sentinel through each
    /// guest VA, tear both down, then RE-MINT (the free-list must reclaim a freed
    /// offset -- else a persistent daemon would exhaust the region). Every ring
    /// goes through the same mint_host3d_ring / drop_host3d_ring the Model B ring
    /// path uses. One summary line carries the verdict so a coherency or lifecycle
    /// regression is diagnosable from the boot log.
    fn hostmem_ring_probe(&mut self) {
        let len = PAGE_SIZE as u32;
        let a = match self.mint_host3d_ring(HOSTMEM_PROBE_RES, HOSTMEM_PROBE_CTX_ID, len, 0, 0) {
            Ok(r) => r,
            Err(_) => {
                say!("tapestryd: gpu hostmem-ring mint A refused");
                return;
            }
        };
        let b = match self.mint_host3d_ring(HOSTMEM_PROBE_RES_2, HOSTMEM_PROBE_CTX_ID, len, 0, 0) {
            Ok(r) => r,
            Err(_) => {
                say!("tapestryd: gpu hostmem-ring mint B refused");
                self.drop_host3d_ring(a);
                return;
            }
        };
        // Write BOTH offset-derived sentinels, THEN re-read each: if the two rings
        // aliased one PA, B's write clobbers A's word and A's re-read mismatches --
        // so a_ok/b_ok witness PHYSICAL distinctness, not just distinct allocator
        // offsets (holotype F2). `distinct` still checks the handed offsets.
        let a_want = hostmem_sentinel(a.va, a.offset);
        let b_want = hostmem_sentinel(b.va, b.offset);
        let a_ok = unsafe { r32(a.va) } == a_want;
        let b_ok = unsafe { r32(b.va) } == b_want;
        let distinct = b.offset != a.offset;
        // Save what the summary + reuse check need BEFORE the by-value drops.
        let (a_off, b_off, a_cache) = (a.offset, b.offset, a.cache);
        // Retire both; each drop reclaims its offset into the free-list.
        self.drop_host3d_ring(a);
        self.drop_host3d_ring(b);
        // Re-mint: the allocator must hand back a FREED offset (A's or B's), not a
        // fresh bump past both -- proof the free-list reclaimed on teardown.
        let reuse = match self.mint_host3d_ring(HOSTMEM_PROBE_RES, HOSTMEM_PROBE_CTX_ID, len, 0, 0) {
            Ok(c) => {
                let ok = c.offset == a_off || c.offset == b_off;
                self.drop_host3d_ring(c);
                ok
            }
            Err(_) => false,
        };
        if a_ok && b_ok && distinct && reuse {
            say!(
                "tapestryd: gpu hostmem-ring MAPPED+ROUNDTRIP x2 (off_a={:#x} off_b={:#x} cache={}) teardown+remint-reuse OK",
                a_off, b_off, cache_name(a_cache)
            );
        } else {
            say!(
                "tapestryd: gpu hostmem-ring FAIL (a_ok={} b_ok={} distinct={} reuse={})",
                a_ok,
                b_ok,
                distinct,
                reuse
            );
        }
    }

    /// GET_CAPSET_INFO for one index -> (capset_id, max_version, max_size).
    fn get_capset_info(&mut self, index: u32) -> Result<(u32, u32, u32), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_GET_CAPSET_INFO);
            w32(req_va + 24, index);
            w32(req_va + 28, 0);
            // Residue guard (audit W1 F2 -- the get_capset <16-byte rule,
            // applied here): the engine zeroes only the response HEADER,
            // and these three words are read with no used-len check, so a
            // short-writing device would hand back the PRIOR response's
            // bytes. Zeroed, a short write reads as size=0 -> skipped.
            let resp = self.ring_va + RESP_OFF;
            w32(resp + 24, 0);
            w32(resp + 28, 0);
            w32(resp + 32, 0);
        };
        self.ctrl.step(
            "GET_CAPSET_INFO",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN + 16,
            VIRTIO_GPU_RESP_OK_CAPSET_INFO,
        )?;
        let r = self.ring_va + RESP_OFF + GPU_CTRL_HDR_LEN as u64;
        Ok((unsafe { r32(r) }, unsafe { r32(r + 4) }, unsafe {
            r32(r + 8)
        }))
    }

    /// GET_CAPSET: fetch the capset blob into the RESP region and log its
    /// head -- the Warp-1 in-guest gate evidence. `size` (the device's own
    /// max_size) is clamped to the RESP region; the virgl v1/v2 blobs
    /// (308 / ~1.2K) fit whole, and a clamped fetch says so in the log.
    fn get_capset(
        &mut self,
        id: u32,
        version: u32,
        size: u32,
    ) -> Result<alloc::vec::Vec<u8>, Error> {
        let take = size.min(RESP_REGION_LEN - GPU_CTRL_HDR_LEN);
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_GET_CAPSET);
            w32(req_va + 24, id);
            w32(req_va + 28, version);
        };
        self.ctrl.step(
            "GET_CAPSET",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN + take,
            VIRTIO_GPU_RESP_OK_CAPSET,
        )?;
        // The log is the Warp-1 gate evidence, so it must only quote bytes
        // the device wrote THIS round: submit_and_wait zeroes just the
        // response header, and a blob shorter than 16 bytes would leave the
        // word reads on a prior response's residue.
        if take < 16 {
            say!(
                "tapestryd: gpu GET_CAPSET id={} ver={} -> {} bytes (short; head not quoted)",
                id,
                version,
                take
            );
            return Ok(alloc::vec::Vec::new());
        }
        let blob = self.ring_va + RESP_OFF + GPU_CTRL_HDR_LEN as u64;
        say!(
            "tapestryd: gpu GET_CAPSET id={} ver={} -> {} bytes{}; caps[0..16] = {:#010x} {:#010x} {:#010x} {:#010x}",
            id,
            version,
            take,
            if take < size { " (clamped)" } else { "" },
            unsafe { r32(blob) },
            unsafe { r32(blob + 4) },
            unsafe { r32(blob + 8) },
            unsafe { r32(blob + 12) }
        );
        // Byte copy out of the RESP region NOW -- the next command overwrites
        // it. The caller retains it (the ranked virgl capset -> capset_blob,
        // the venus capset -> venus_capset_blob).
        let mut kept = alloc::vec![0u8; take as usize];
        for (i, b) in kept.iter_mut().enumerate() {
            *b = unsafe { r8(blob + i as u64) };
        }
        Ok(kept)
    }

    /// GET_DISPLAY_INFO: adopt scanout 0's enabled rect as the display
    /// geometry (fail-soft to the default when absent or absurd).
    fn read_display_info(&mut self) -> Result<(), Error> {
        match self.query_display_info()? {
            Some((w, h)) => {
                self.width = w;
                self.height = h;
            }
            None => {
                say!(
                    "tapestryd: scanout0 absent/absurd; default {}x{}",
                    self.width,
                    self.height
                );
            }
        }
        #[cfg(feature = "test-mode")]
        self.pair_protocol_selftest();
        Ok(())
    }

    /// The two-in-flight protocol selftest (W-4 C, round-10 close): a
    /// batched pair of GET_DISPLAY_INFOs at boot -- side-effect-free,
    /// resource-free, and it exercises the WHOLE pair machinery (two
    /// chains in flight, head-34 drain attribution, both response reads)
    /// against the real device on every boot. This exists because the
    /// close measured that NO local boot otherwise reaches a batched op:
    /// the direct-mode console paints through the unconverted weave loop,
    /// so "the console path witnesses the pair" was false -- the witness
    /// say inside submit_pair_and_wait fires here instead, making the
    /// mechanism's engagement a positive, greppable boot fact. resp2 is
    /// deliberately header-truncated (the device bounds its write by the
    /// descriptor): the selftest checks resp TYPES, not payloads.
    #[cfg(feature = "test-mode")]
    pub fn pair_protocol_selftest(&mut self) {
        let (Ok(req_va), Ok(req2_va)) = (self.req(REQ_OFF), self.req(REQ2_OFF)) else {
            say!("tapestryd: gpu pair selftest skipped (a synchronous chain is outstanding)");
            return;
        };
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
            write_ctrl_hdr(req2_va, VIRTIO_GPU_CMD_GET_DISPLAY_INFO);
        };
        match self.ctrl.submit_pair_and_wait(
            GPU_CTRL_HDR_LEN,
            GPU_RESP_DISPLAY_INFO_LEN,
            GPU_CTRL_HDR_LEN,
            GPU_CTRL_HDR_LEN,
        ) {
            Ok((VIRTIO_GPU_RESP_OK_DISPLAY_INFO, VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) => {}
            Ok((a, b)) => {
                say!(
                    "tapestryd: gpu PAIR SELFTEST resp_types {:#x}/{:#x} (expected 0x1101 both)",
                    a,
                    b
                )
            }
            Err(()) => say!("tapestryd: gpu PAIR SELFTEST submit FAILED"),
        }
    }

    /// HALCYON-SCALE 3: scanout 0's image size in millimetres from its EDID
    /// -- Ok(None) when the feature was not negotiated, the device refuses
    /// the command, the reply is shorter than a base block, or the block is
    /// garbage (`libhalcyon::scale::parse_edid_mm`: the header, the
    /// checksum, the range). The caller falls soft to 100; the boot line
    /// says which it got. Err when the command was not answered (the engine
    /// takes no commands, or its deadline passed): that is not "no EDID",
    /// and a caller that asks while serving must not take it for one.
    /// Untrusted device input: the reply is read within its declared size
    /// and the ring's response region, never past.
    pub fn query_edid(&mut self) -> Result<Option<(u32, u32)>, Error> {
        if !self.edid {
            return Ok(None);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_GET_EDID);
            w32(req_va + 24, 0); // scanout 0
            w32(req_va + 28, 0); // padding
        };
        match self.ctrl.submit_and_wait(GPU_CTRL_HDR_LEN + 8, GPU_RESP_EDID_LEN) {
            Ok(VIRTIO_GPU_RESP_OK_EDID) => {}
            Ok(t) => {
                // Refused: an answer. The scale stands at 100, said by the caller.
                say!("tapestryd: gpu GET_EDID resp_type={:#x} (expected {:#x})", t, VIRTIO_GPU_RESP_OK_EDID);
                return Ok(None);
            }
            Err(()) => {
                say!("tapestryd: gpu GET_EDID submit error");
                return Err(Error::Hardware);
            }
        }
        let resp = self.ring_va + RESP_OFF;
        let size = unsafe { r32(resp + GPU_CTRL_HDR_LEN as u64) } as usize;
        if size < EDID_BLOCK_LEN || size > 1024 {
            return Ok(None);
        }
        let mut block = [0u8; EDID_BLOCK_LEN];
        let base = resp + GPU_CTRL_HDR_LEN as u64 + 8;
        for (i, b) in block.iter_mut().enumerate() {
            *b = unsafe { r8(base + i as u64) };
        }
        Ok(libhalcyon::scale::parse_edid_mm(&block))
    }

    /// cfg-3: probe GET_DISPLAY_INFO WITHOUT adopting -- the `mode auto`
    /// re-probe (the boot path adopts via read_display_info above).
    /// Ok(None) = scanout 0 absent or absurd (the caller fails soft).
    pub fn query_display_info(&mut self) -> Result<Option<(u32, u32)>, Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe { write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_GET_DISPLAY_INFO) };
        self.ctrl.step(
            "GET_DISPLAY_INFO",
            GPU_CTRL_HDR_LEN,
            GPU_RESP_DISPLAY_INFO_LEN,
            VIRTIO_GPU_RESP_OK_DISPLAY_INFO,
        )?;
        // struct virtio_gpu_display_one { rect r; u32 enabled; u32 flags; }
        // starting right after the response header; scanout 0 first.
        let d0 = self.ring_va + RESP_OFF + GPU_CTRL_HDR_LEN as u64;
        let w = unsafe { r32(d0 + 8) };
        let h = unsafe { r32(d0 + 12) };
        let enabled = unsafe { r32(d0 + 16) };
        if enabled != 0 && (1..=MAX_DISPLAY_DIM).contains(&w) && (1..=MAX_DISPLAY_DIM).contains(&h)
        {
            Ok(Some((w, h)))
        } else {
            Ok(None)
        }
    }

    pub fn resource_create_2d(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_CREATE_2D);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM);
            w32(req_va + 32, w);
            w32(req_va + 36, h);
        };
        self.ctrl.step(
            "RESOURCE_CREATE_2D",
            GPU_CTRL_HDR_LEN + 16,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// Attach `segs` as the resource's guest backing -- the physically-
    /// contiguous runs behind it, in ascending buffer order.
    ///
    /// WEAVE-SKEIN: this took a single `(pa, len)` pair and hardcoded
    /// `nr_entries = 1` until 2026-09-09, which is the ONLY reason a weave had
    /// to be one contiguous span. RESOURCE_ATTACH_BACKING has always taken an
    /// ARRAY of virtio_gpu_mem_entry; the device never asked for contiguity,
    /// we imposed it on ourselves, and the buddy could not serve a 64 MiB
    /// naturally-aligned block on a fragmented heap.
    ///
    /// The caller is responsible for the I-45 obligation this widens: EVERY
    /// entry must belong to this resource's own object, and the lengths must
    /// sum to the resource's size. skein::subrange is what produces a list
    /// with that property.
    pub fn attach_backing(&mut self, resource_id: u32, segs: &[Seg]) -> Result<(), Error> {
        // A zero-entry backing would leave the resource unbacked while the
        // device answers OK; refuse rather than emit it.
        if segs.is_empty() {
            return Err(Error::Hardware);
        }
        // The entry array shares the REQ region with the header. Overrunning
        // it walks into the DEVICE-WRITABLE response region (the same hazard
        // the capset/stream paths guard). 32 entries at 2 MiB covers the whole
        // 64 MiB weave envelope against the 78 the region holds.
        let req_len = GPU_CTRL_HDR_LEN as usize + 8 + segs.len() * 16;
        if req_len > REQ_REGION_LEN as usize {
            return Err(Error::Hardware);
        }

        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, segs.len() as u32); // nr_entries
            for (i, s) in segs.iter().enumerate() {
                let e = req_va + 32 + (i as u64) * 16;
                w64(e, s.pa);
                w32(e + 8, s.len as u32);
                w32(e + 12, 0); // padding
            }
        };
        self.ctrl.step(
            "ATTACH_BACKING",
            req_len as u32,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }


    pub fn detach_backing(&mut self, resource_id: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_DETACH_BACKING);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0);
        };
        self.ctrl.step(
            "DETACH_BACKING",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// Free a resource -- UNLESS the display still names it because a
    /// previous unbind was refused, in which case the free is DEFERRED to
    /// `drain_condemned` and this reports success. Callers must not treat
    /// `Ok(())` as "the host object is gone"; they may drop their record
    /// either way, which is exactly what makes the deferral safe.
    pub fn resource_unref(&mut self, resource_id: u32) -> Result<(), Error> {
        // Membership FIRST (round-4 F3): a PARKED entry's request must be
        // recorded even during an overflow window, or the drain un-parks it
        // without a free and its owner -- told Ok -- never retries. The
        // round-3 F2 shape (overflow-first) silently DROPPED such requests
        // while its say line claimed "defer until the next drain".
        if let Some(e) = self.condemned[..self.condemned_n]
            .iter_mut()
            .find(|e| e.res == resource_id)
        {
            // Record that a free was ASKED FOR. The drain issues only these
            // (round-3 F3): an id parked but never unref-requested belongs to
            // an object whose owner will free it at its own quiesce-safe
            // moment, and the drain must not accelerate that.
            e.unref_requested = true;
            return Ok(());
        }
        // OVERFLOWED is sticky (round-3 F2 [P1]): an overflowed `condemn`
        // records no id, so nothing knows WHICH ids the display still names
        // -- an unrecorded unref here is LEAKED, permanently and honestly
        // (nothing re-issues it later). Over-deferral is the safe direction.
        // Unreachable unless GPU_CONDEMNED_MAX entries pile up between
        // accepted binds: each accepted bind drains, and only a refused
        // unbind or a stalled bind (GPU-DESIGN 4.5.15) adds one.
        if self.condemned_overflowed {
            return Ok(());
        }
        self.unref_or_owe(resource_id)
    }

    /// Park `res_id` as still-scanned-by-the-device. Idempotent.
    ///
    /// THE ID-REUSE WINDOW, since a reviewer will ask: a parked id is matched
    /// by VALUE, so a `res_seq` wrap that reissued the same id before the
    /// drain would act on the NEW resource. How long the window can be:
    /// **unbounded on a persistently-refusing device** (round-3 F7 corrected
    /// an earlier claim of "a handful of commands" -- on the refused path
    /// `reconcile` frequently issues no scanout at all, and if none is ever
    /// accepted no drain runs). What actually bounds this is the OTHER end:
    /// `res_seq` is monotonic and skips zero, and a create that reissued a
    /// still-live device id FAILS AT THE DEVICE (the mint returns E_IO), so
    /// the wrap is fail-closed rather than silently aliasing.
    pub fn condemn(&mut self, res_id: u32) {
        if res_id == 0
            || self.condemned[..self.condemned_n]
                .iter()
                .any(|e| e.res == res_id)
        {
            return;
        }
        if self.condemned_n == GPU_CONDEMNED_MAX {
            // Cannot park it -- so switch the WHOLE unref path to deferring
            // (round-3 F2). Leaking every pending free until the next drain is
            // wasteful and safe; freeing one the display is scanning is a
            // host-side UAF. Say it rather than only counting it: a counter
            // whose flip is nobody's read is indistinguishable from one that
            // never flips.
            self.condemned_lost = self.condemned_lost.saturating_add(1);
            self.condemned_overflowed = true;
            say!(
                "tapestryd: gpu condemned list FULL ({} entries) -- res {} could not \
                 be parked, so PARKED entries still record their unref request; \
                 UNRECORDED unrefs in this window are LEAKED, fail-safe, until drain \
                 ({} lost); the device has refused that many unbinds without \
                 accepting one",
                GPU_CONDEMNED_MAX,
                res_id,
                self.condemned_lost
            );
            return;
        }
        self.condemned[self.condemned_n] = Condemned {
            res: res_id,
            unref_requested: false,
        };
        self.condemned_n += 1;
    }

    /// Test lever for the compositor's self-test: make the next display DISABLE
    /// a client asks for (`set_scanout_client(0, ..)`) report a device refusal
    /// without issuing it, so the condemn/defer/drain chain has a real driver.
    /// The compositor reaches it through the broker in every build, so it is
    /// scoped, not trusted: only a client's own disable spends it, never a bind
    /// the broker issues for itself. The seat's restore is such a bind, and a
    /// refusal there fails the episode and cancels its grant.
    pub fn arm_scanout_disable_refusal(&mut self) {
        self.fail_next_scanout_disable = true;
    }

    /// Consume the "that refusal was mine" marker. One-shot: a SECOND refusal
    /// in the same boot is by definition not the injected one and reports as
    /// a real device refusal, which is what the gate must catch.
    pub fn take_injected_refusal(&mut self) -> bool {
        core::mem::replace(&mut self.injected_refusal, false)
    }

    pub fn condemned_count(&self) -> usize {
        self.condemned_n
    }

    /// An accepted scanout means the display no longer names anything parked
    /// BEFORE it -- with one exception: the resource that scanout just BOUND
    /// (`keep`), which the display now names precisely because of it. Draining
    /// that one would free what was just put on screen, i.e. the mechanism
    /// producing the exact fault it exists to prevent.
    ///
    /// Only entries whose free was actually REQUESTED are unref'd (round-3
    /// F3). The rest are merely un-parked: their owner will free them at its
    /// own quiesce-safe moment, and issuing the unref here would be the first
    /// unref-before-quiesce path in tapestryd.
    ///
    /// Calls the RAW unref -- routing through the checking one would re-read a
    /// list this is in the middle of emptying.
    fn drain_condemned(&mut self, keep: u32) {
        let n = core::mem::replace(&mut self.condemned_n, 0);
        self.condemned_overflowed = false;
        let mut kept = 0usize;
        for i in 0..n {
            let e = self.condemned[i];
            if e.res != 0 && e.res == keep {
                self.condemned[kept] = e; // still on screen: stays parked
                kept += 1;
                continue;
            }
            // An owner told Ok never asks again, so a free the engine cannot
            // take now stays parked for the next accepted bind, and one the
            // device does not acknowledge is owed.
            if e.res != 0 && e.unref_requested {
                if self.takes_commands() {
                    let _ = self.unref_or_owe(e.res);
                } else {
                    self.condemned[kept] = e;
                    kept += 1;
                }
            }
        }
        self.condemned_n = kept;
    }

    fn resource_unref_raw(&mut self, resource_id: u32) -> Result<(), Error> {
        if self.collect_retirements && self.retired_resources.len() >= crate::objects::MAX_OBJECTS {
            return Err(Error::Hardware);
        }
        self.cmd_seq = self.cmd_seq.wrapping_add(1);
        self.last_unref_seq = self.cmd_seq;
        let result = self.unref_wire(resource_id);
        if result.is_ok() && self.collect_retirements {
            self.retired_resources.push(resource_id);
        }
        result
    }

    fn unref_wire(&mut self, resource_id: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_UNREF);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0);
        };
        match self.ctrl.submit_and_wait(GPU_CTRL_HDR_LEN + 8, GPU_CTRL_HDR_LEN) {
            Ok(t) if unref_frees(t) => Ok(()),
            Ok(t) => {
                say!("tapestryd: gpu RESOURCE_UNREF resp_type={:#x} (expected {:#x})", t, VIRTIO_GPU_RESP_OK_NODATA);
                Err(Error::Hardware)
            }
            Err(()) => {
                say!("tapestryd: gpu RESOURCE_UNREF submit error");
                Err(Error::Hardware)
            }
        }
    }

    /// Free one of the service's own resources (`objects::TRUSTED_ID_START`
    /// and up). Its only caller frees the screen's spare, which the display
    /// does not name while the seat is normal: an episode's return is an
    /// accepted restore bind (the client's resource or a disable) queued
    /// behind its trusted bind, or a dead engine; the screen remakes nothing
    /// while the neutral field between two compositors may name its image
    /// (`Screen::bind_field`); and a late trusted bind parks nothing
    /// (`objects::parks_on_late_bind`). So nothing is put off: the command is
    /// always sent, and Ok or a refusal is the device's own answer. It is no
    /// client's command, so it is in neither the ticks a reply carries nor
    /// the journal of the retirements clients wait for.
    pub fn unref_own(&mut self, resource_id: u32) -> Result<(), Error> {
        if resource_id < crate::objects::TRUSTED_ID_START {
            return Err(Error::BadField);
        }
        self.unref_wire(resource_id)
    }

    /// Free `resource_id`, owing the free when the device may still hold the
    /// resource: a stall leaves the outcome unknown, a refusal before staging
    /// asked nothing, and an answered refusal leaves the resource in place.
    fn unref_or_owe(&mut self, resource_id: u32) -> Result<(), Error> {
        let result = self.resource_unref_raw(resource_id);
        if result.is_err() {
            self.owe_free(OwedFree::new(resource_id, None, true));
        }
        result
    }

    /// Unmap and free a mapped HOST3D blob, then return its extent, owing
    /// whatever the device has not acknowledged: the extent is reused only
    /// after both are. A repeat of an unmap that ran is answered OK, and of a
    /// free that ran, as no such resource.
    fn free_mapped_or_owe(&mut self, resource_id: u32, offset: u64, size: u64) -> Teardown {
        let unmapped = self.unmap_blob(resource_id).is_ok();
        if unmapped && self.resource_unref_raw(resource_id).is_ok() {
            self.hostmem_free(offset, size);
            return Teardown::Done;
        }
        if self.owe_free(OwedFree::new(resource_id, Some((offset, size)), unmapped)) {
            Teardown::Owed
        } else {
            Teardown::Leaked
        }
    }

    /// Whether the free is owed now. Before serving, a caller says and leaks
    /// a refused free itself (its ids are bring-up probes'); after death
    /// nothing runs again.
    fn owe_free(&mut self, owed: OwedFree) -> bool {
        if !self.ctrl.serving || self.ctrl.dead {
            return false;
        }
        if self.owes_free(owed.res) {
            return true;
        }
        if self.owed_frees.len() >= crate::objects::MAX_OBJECTS || self.owed_frees.try_reserve(1).is_err() {
            self.owed_leaked = self.owed_leaked.wrapping_add(1);
            say!("lictor: resource {} free owed past the bound -- leaked (id, pins and extent kept)", owed.res);
            return false;
        }
        self.owed_frees.push_back(owed);
        self.owed_incurred = self.owed_incurred.wrapping_add(1);
        true
    }

    /// Owe the free of `resource_id` without asking the device now: a chain
    /// that may still reach it stands in the way, and the repeat waits until
    /// none can. Not for a resource the display may still scan: that free
    /// waits on the display (`resource_unref`), never on the debt.
    pub fn owe_unsent_free(&mut self, resource_id: u32) -> bool {
        if self.condemned_overflowed || self.condemned[..self.condemned_n].iter().any(|e| e.res == resource_id) {
            return false;
        }
        self.owe_free(OwedFree::new(resource_id, None, true))
    }

    /// Whether `owe_unsent_free` would take the free of `resource_id`.
    pub fn may_owe(&self, resource_id: u32) -> bool {
        !self.condemned_overflowed && !self.condemned[..self.condemned_n].iter().any(|e| e.res == resource_id)
            && self.owed_frees.len() < crate::objects::MAX_OBJECTS
    }

    /// A free of `resource_id` is owed: the resource may still be on the device.
    pub fn owes_free(&self, resource_id: u32) -> bool {
        self.owed_frees.iter().any(|o| o.res == resource_id)
    }

    /// The resources this service is still to free, or has freed since the last
    /// `take_retired_resources`: a debt, a ring that waits to be reaped, and one
    /// that waits for the display. A ring that a program still maps is not among
    /// them: the program itself is to let go of it, and would wait for that in
    /// vain. One given up is in none of them, and one
    /// that a poisoned chain bars is left out (`held_by` as `pay_owed_frees` has it).
    pub fn frees_coming(&self, held_by: impl Fn(u32) -> alloc::vec::Vec<u32>) -> alloc::vec::Vec<u32> {
        let c = &self.ctrl;
        let owed = self.owed_frees.iter().map(|o| o.res)
            .chain(self.hostmem_parked.iter().filter(|p| p.let_go()).map(|p| p.ring.res_id))
            .chain(self.condemned[..self.condemned_n].iter().filter(|e| e.unref_requested).map(|e| e.res));
        let poisoned = (0..FENCED_SLOTS).filter(|&i| c.fslot_poisoned[i]).map(|i| c.fslot_reach[i]);
        crate::gpu_api::frees_that_come(owed, c.dead, poisoned, held_by).into_iter()
            .chain(self.retired_resources.iter().copied())
            .collect()
    }

    /// The owed frees a new chain may not go to the device past, and the one
    /// standing down after a stall its own repeat met, whose holders' chains
    /// may (`gpu_api::owed_barrier`); neither once the engine is dead (nothing
    /// publishes again). Not the debt itself: `owes_free` and `frees_owed`
    /// answer that.
    pub fn owed_barrier(&self) -> (alloc::vec::Vec<u32>, alloc::vec::Vec<u32>) {
        if self.ctrl.dead {
            return (alloc::vec::Vec::new(), alloc::vec::Vec::new());
        }
        let since = self.ctrl.revived_at.map(|t| t.elapsed().as_millis() as u64);
        crate::gpu_api::owed_barrier(self.owed_frees.iter(), self.ctrl.stalls, self.ctrl.refusing(), since)
    }

    /// The pass stands down for one window after a stall any of its commands
    /// met (`gpu_api::owed_stands_down`); a free's barrier only after its own.
    fn owed_standing_down(&self) -> bool {
        crate::gpu_api::owed_stands_down(
            self.owed_stood_down,
            self.ctrl.stalls,
            self.ctrl.refusing(),
            self.ctrl.revived_at.map(|t| t.elapsed().as_millis() as u64),
        )
    }

    /// Repeat owed frees while the engine takes commands and the pass is not
    /// standing down (`owed_standing_down`), each once no chain on the device
    /// can reach it, as a first try waits (`holds` is the ledger's
    /// context-to-resource relation, `held_by` the same from a context). A
    /// free goes whole: every context link the ledger still records
    /// (`links`), the unmap a mapped blob needs, then the free
    /// (`OwedFree::next`). A pass looks at OWED_FREES_EXAMINED owed frees at
    /// most for a parked context's turn, only frees that hold chains back
    /// (`gpu_api::OwedPass`, `OwedReach::bars`), and as many in rotation, and stops at OWED_COMMANDS_PER_PASS commands or
    /// SUBMIT_DEADLINE_MS spent; a free cut short keeps what it reached.
    /// One the device keeps refusing with no stall is given up, its id left
    /// retiring and its pins and extent held: a leak, never a reuse of memory
    /// the device may still read. Returns the links the device detached, for
    /// the ledger to drop. A command that meets a stall stands the pass down
    /// (`owed_stood_down`), and that free's barrier (`OwedFree::stood_down`).
    /// `deferred` and `aim` are the test levers'
    /// (`TestOwedDefer`, `TestOwedStall`): `aim` answers yes once, for the
    /// free whose next command the stall shot rides.
    pub fn pay_owed_frees(
        &mut self,
        holds: impl Fn(u32, u32) -> bool,
        held_by: impl Fn(u32) -> alloc::vec::Vec<u32>,
        deferred: impl Fn(u32) -> bool,
        links: impl Fn(u32) -> alloc::vec::Vec<u32>,
        mut aim: impl FnMut(u32) -> bool,
    ) -> alloc::vec::Vec<(u32, u32)> {
        let mut unlinked = alloc::vec::Vec::new();
        let began = Instant::now();
        let mut commands = 0;
        let spent = |commands: usize| {
            commands >= OWED_COMMANDS_PER_PASS || began.elapsed().as_millis() >= u128::from(SUBMIT_DEADLINE_MS)
        };
        let mut pass: Option<crate::gpu_api::OwedPass> = None;
        loop {
            if self.owed_frees.is_empty()
                || self.owed_standing_down()
                || !self.takes_commands()
                || spent(commands)
                || (self.collect_retirements && self.retired_resources.len() >= crate::objects::MAX_OBJECTS)
            {
                break;
            }
            let pass = pass.get_or_insert_with(|| {
                crate::gpu_api::OwedPass::new(
                    self.ctrl.parked.iter().map(|p| p.reach),
                    &held_by,
                    |res| self.ctrl.owed_reach.bars(res),
                    OWED_FREES_EXAMINED,
                )
            });
            let c = &self.ctrl;
            let clear = |res| !deferred(res) && c.owed_free_hold(res, &holds) == Hold::Clear;
            let Some((mut o, turned)) = pass.next(&mut self.owed_frees, &mut self.owed_turn, clear) else { break };
            if turned {
                self.owed_parked_firsts = self.owed_parked_firsts.wrapping_add(1);
            }
            let mut linked = links(o.res);
            let outcome = loop {
                if spent(commands) || !self.takes_commands() {
                    break Owed::Kept;
                }
                commands += 1;
                let step = o.next(!linked.is_empty());
                let stalls = self.ctrl.stalls;
                let shot = aim(o.res);
                #[cfg(feature = "test-mode")]
                if shot {
                    self.test_stall_next();
                }
                let done = match step {
                    FreeStep::Detach => {
                        let ctx = linked[linked.len() - 1];
                        let done = self.ctx_detach_resource(ctx, o.res).is_ok();
                        if done {
                            linked.pop();
                            unlinked.push((ctx, o.res));
                        }
                        done
                    }
                    FreeStep::Unmap => self.unmap_blob(o.res).is_ok(),
                    FreeStep::Unref => self.resource_unref_raw(o.res).is_ok(),
                };
                #[cfg(feature = "test-mode")]
                if shot {
                    self.test_stall_unspent();
                }
                #[cfg(not(feature = "test-mode"))]
                let _ = shot;
                if self.ctrl.stalls != stalls {
                    self.owed_stood_down = Some(self.ctrl.stalls);
                    o.stood_down = Some(self.ctrl.stalls);
                    self.owed_stood_downs = self.owed_stood_downs.wrapping_add(1);
                }
                match o.after(step, Answer::of(done, self.ctrl.stalls != stalls, self.ctrl.dead)) {
                    Owed::Next => continue,
                    outcome => break outcome,
                }
            };
            match outcome {
                Owed::Paid(extent) => {
                    if let Some((offset, size)) = extent {
                        self.hostmem_free(offset, size);
                    }
                    self.owed_paid = self.owed_paid.wrapping_add(1);
                }
                Owed::GivenUp => {
                    self.owed_leaked = self.owed_leaked.wrapping_add(1);
                    say!("lictor: resource {} owed free refused {} times -- given up (id, pins and extent kept)", o.res, o.answered);
                }
                Owed::Kept | Owed::Next => self.owed_frees.push_back(o),
            }
        }
        unlinked
    }

    /// The owed-free counts; the caller adds `retiring`, which it keeps.
    pub fn frees_owed(&self) -> Frees {
        Frees {
            owed: self.owed_frees.len() as u32,
            incurred: self.owed_incurred,
            paid: self.owed_paid,
            leaked: self.owed_leaked,
            retiring: 0,
            stood_down: self.owed_stood_downs,
            parked_first: self.owed_parked_firsts,
        }
    }

    /// RESOURCE_CREATE_BLOB for a GUEST-memory blob (Warp-6 V-1): the blob's
    /// storage IS the single guest `mem_entry` at `pa`/`len` -- no host
    /// allocation, no `blob_id`, no hostmem BAR. This is the substrate Venus's
    /// command ring is built from (GPU-DESIGN section 2.4). The host3d path
    /// (host-allocated storage mapped through the hostmem window via MAP_BLOB)
    /// is the V-2 delta and is deliberately NOT here. `blob_flags` is the
    /// caller's (0 for the bare V-1 probe; the ring's USE_MAPPABLE arrives with
    /// the ring at V-3). device-global (ctx_id 0): the transport ring is not
    /// context-scoped.
    ///
    /// A blob command is illegal on the wire without `F_RESOURCE_BLOB`
    /// negotiated, and this REFUSES it at runtime rather than trusting the
    /// caller -- the V-0b F2 lesson (a caller-side-only guard is a no-op the
    /// moment a future caller forgets it; V-3 will reach here with a
    /// client-influenced request). `blob_probe` also checks `self.blob`, so the
    /// guard is redundant for the V-1 probe and load-bearing for V-3.
    pub fn resource_create_blob(
        &mut self,
        resource_id: u32,
        blob_mem: u32,
        blob_flags: u32,
        pa: u64,
        len: u32,
    ) -> Result<(), Error> {
        if !self.blob {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, blob_mem);
            w32(req_va + 32, blob_flags);
            w32(req_va + 36, 1); // nr_entries
            w64(req_va + 40, 0); // blob_id: 0 for a guest blob (host mints none)
            w64(req_va + 48, u64::from(len)); // size
                                              // mem_entry[0]: the single guest-page backing.
            w64(req_va + 56, pa);
            w32(req_va + 64, len);
            w32(req_va + 68, 0); // padding
        };
        // 24 (hdr) + 32 (fixed fields) + 16 (one mem_entry) = 72 = HDR + 48.
        self.ctrl.step(
            "RESOURCE_CREATE_BLOB",
            GPU_CTRL_HDR_LEN + 48,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// V-3a: register a coherent guest-blob ring backing (blob_mem=GUEST) as a
    /// single contiguous mem_entry. A thin wrapper so the server mints ring
    /// blobs without importing the wire constant. Err(Hardware) on a device
    /// without the blob feature -- the caller treats that as an unregistered
    /// pure-shmem ring (the ring transport does not depend on the device
    /// knowing the blob at V-3a; that is Venus's, V-3b).
    pub fn create_ring_blob(&mut self, resource_id: u32, pa: u64, len: u32) -> Result<(), Error> {
        self.resource_create_blob(resource_id, VIRTIO_GPU_BLOB_MEM_GUEST, 0, pa, len)
    }

    /// V-3b (Model B): create a HOST3D-backed mappable blob. Unlike a GUEST
    /// blob (`resource_create_blob`), the host allocates the storage: there is
    /// no guest `mem_entry` (nr_entries=0), so the request is HDR+32 with no
    /// trailing entry. The ctx_id rides the header -- QEMU passes
    /// `cblob.hdr.ctx_id` straight to virglrenderer, which scopes a HOST3D blob
    /// to a rendering context. `blob_flags` carries USE_MAPPABLE for a blob the
    /// caller will MAP_BLOB. Refuses on a device without F_RESOURCE_BLOB (the
    /// V-0b F2 runtime-guard rule, not a caller-side-only check).
    pub fn create_host3d_blob(
        &mut self,
        resource_id: u32,
        ctx_id: u32,
        blob_flags: u32,
        len: u32,
        blob_id: u64,
    ) -> Result<(), Error> {
        if !self.blob {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_RESOURCE_CREATE_BLOB, ctx_id);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, VIRTIO_GPU_BLOB_MEM_HOST3D);
            w32(req_va + 32, blob_flags);
            w32(req_va + 36, 0); // nr_entries: 0 -- host-allocated, no guest backing
                                 // blob_id names the host resource the blob binds. A command ring
                                 // uses 0 (Venus requires supports_blob_id_0, matching vtest's
                                 // shmem); a HOST_VISIBLE VkDeviceMemory bo passes the Venus
                                 // mem_id, so virglrenderer maps THAT allocation's host pages
                                 // (V-3b-3c-2). The kernel/QEMU treat it as an opaque u64.
            w64(req_va + 40, blob_id);
            w64(req_va + 48, u64::from(len)); // size
        };
        // 24 (hdr) + 32 (fixed fields) = 56 = HDR + 32. No mem_entry for HOST3D.
        self.ctrl.step(
            "RESOURCE_CREATE_BLOB(HOST3D)",
            GPU_CTRL_HDR_LEN + 32,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// V-3b (Model B): RESOURCE_MAP_BLOB -- ask the host to place a HOST3D blob
    /// at `offset` within the hostmem BAR, and read back its `map_info` (the
    /// VIRTIO_GPU_MAP_CACHE_* cache type). On the host this is
    /// `memory_region_add_subregion(&hostmem, offset, mr)`, so the blob's bytes
    /// become visible at `hostmem_base + offset` -- the PA the guest then maps
    /// via SYS_BURROW_FROM_HOSTMEM (V-2). Returns the map_info cache word.
    pub fn map_blob(&mut self, resource_id: u32, offset: u64) -> Result<u32, Error> {
        if !self.blob {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_MAP_BLOB);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0); // padding
            w64(req_va + 32, offset);
            // Residue guard (the get_capset_info rule): submit_and_wait zeroes
            // only the response HEADER, and map_info is read with no used-len
            // check, so pre-zero it -- a short-writing device reads as cache=0.
            let resp = self.ring_va + RESP_OFF;
            w32(resp + 24, 0);
        };
        // 24 (hdr) + 4 (resource_id) + 4 (padding) + 8 (offset) = 40 = HDR + 16.
        self.ctrl.step(
            "RESOURCE_MAP_BLOB",
            GPU_CTRL_HDR_LEN + 16,
            GPU_CTRL_HDR_LEN + 8,
            VIRTIO_GPU_RESP_OK_MAP_INFO,
        )?;
        let r = self.ring_va + RESP_OFF + GPU_CTRL_HDR_LEN as u64;
        Ok(unsafe { r32(r) })
    }

    /// V-3b (Model B): RESOURCE_UNMAP_BLOB -- release a HOST3D blob's hostmem
    /// subregion (`memory_region_del_subregion` on the host). The inverse of
    /// map_blob; a teardown unmaps before unref so no dangling subregion is
    /// left in the hostmem BAR.
    pub fn unmap_blob(&mut self, resource_id: u32) -> Result<(), Error> {
        if !self.blob {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_UNMAP_BLOB);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0); // padding
        };
        // 24 (hdr) + 8 (resource_id + padding) = 32 = HDR + 8.
        self.ctrl.step(
            "RESOURCE_UNMAP_BLOB",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// `gpu_api::create_waits` over the chains parked now.
    pub fn create_waits(&self, ctx_id: u32, blob_id: u64) -> bool {
        crate::gpu_api::create_waits(self.ctrl.parked.iter().map(|p| p.reach), ctx_id, blob_id)
    }

    /// V-3b-1c: mint a HOST3D ring -- the composed Model B ring lifecycle over
    /// create_host3d_blob + map_blob + burrow_from_hostmem. Reserves a page-
    /// aligned hostmem offset from the persistent allocator, creates the blob
    /// under `ctx_id` (which MUST be a venus ctx -- V-3b-1a proved a non-venus
    /// create is refused), maps it into the hostmem BAR, and guest-maps the
    /// subrange at the HOST-DICTATED cache attribute (map_info; never a guess --
    /// GPU-DESIGN 6.2). Returns the ring handle. Every early-error path unwinds
    /// exactly what it acquired (offset -> resource -> subregion) so no half-minted
    /// ring is left behind. `res_id` is the caller's, unique among LIVE rings (an
    /// id may be reused once its ring is retired -- the probe's re-mint does).
    /// `payer` is the program behind the context, whose place it is (`window`).
    /// Fails TooManyResources when the region has no room for it, with nothing made, and
    /// Hardware without a hostmem region or when `len` page-rounds past a u32 (holotype F3 -- the engine carries its own
    /// size bound rather than inheriting the region size as an accidental guard).
    pub fn mint_host3d_ring(
        &mut self,
        res_id: u32,
        ctx_id: u32,
        len: u32,
        blob_id: u64,
        payer: u64,
    ) -> Result<HostRing, Error> {
        // A stalled engine must not drive the reap below: it would tear down
        // parked rings it cannot finish.
        if !self.takes_commands() {
            return Err(Error::Hardware);
        }
        let size = (u64::from(len) + PAGE_SIZE - 1) & !(PAGE_SIZE - 1);
        // The blob size crosses the wire as a u32; a len that page-rounds to 1<<32
        // would truncate to a 0-size create over a full-size reservation. Guard
        // BEFORE the alloc so nothing is unwound (holotype F3). Create at the page-
        // rounded size so the host allocation covers the whole mapped page.
        let size32 = u32::try_from(size).map_err(|_| Error::Hardware)?;
        // V-3b-1c-2b F2: reclaim-before-alloc. A parked ring (retired while a
        // client still referenced it) is freed here once its client has released
        // it, so offset pressure drives reclaim exactly when a new mint needs the
        // space. Issuing the parked rings' controlq teardown here is safe -- mint
        // runs in the serve-loop context, where controlq commands are normal. Loop
        // reap+alloc while the (per-pass-capped) reap makes progress (round-2 F2):
        // a single capped pass may not free enough, but each pass that reclaims >0
        // may free the offset the alloc needs; fail only when a pass frees nothing
        // and the region is still full.
        let off = loop {
            let reclaimed = self.reap_hostmem_parked();
            match self.hostmem.as_mut().ok_or(Error::Hardware)?.alloc(size, payer, res_id) {
                Some(o) => break o,
                None if reclaimed > 0 => continue,
                None => return Err(Error::TooManyResources),
            }
        };
        if let Err(e) = self.create_host3d_blob(
            res_id,
            ctx_id,
            VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE,
            size32,
            blob_id,
        ) {
            self.hostmem_free(off, size);
            return Err(e);
        }
        let map_info = match self.map_blob(res_id, off) {
            Ok(mi) => mi,
            Err(e) => {
                // MAP may have reached the host before its reply was lost.
                // Reuse only after explicit unmap AND unref acknowledgements.
                let _ = self.free_mapped_or_owe(res_id, off, size);
                return Err(e);
            }
        };
        let cache = map_info_to_cache(map_info);
        let va = match self.pci.burrow_from_hostmem(1, off, size, cache) {
            Ok(v) => v,
            Err(_) => {
                let _ = self.free_mapped_or_owe(res_id, off, size);
                return Err(Error::Hardware);
            }
        };
        Ok(HostRing {
            res_id,
            offset: off,
            va,
            size,
            cache,
        })
    }

    /// V-3b-1c-2b F2: retire a HOST3D ring -- reap now if safe, else PARK. The
    /// CALLER disarms any weft share BEFORE this (so no NEW client can claim the
    /// backing). Then this reads the ring's hostmem burrow's TOTAL ref count
    /// (handle_count + mapping_count) via lictor's still-live VA: at count == 1
    /// the ONLY reference is lictor's own map -- no client map AND no client
    /// that has CLAIMED but not yet mapped -- so the offset is safe to reclaim NOW
    /// (`drop_host3d_ring`). At count > 1 (a client kept its map past its conn, OR
    /// a client claimed the share and holds the transferred registration pin
    /// pending its map) or on an unexpected query error, lictor KEEPS its VA
    /// mapped and parks the token for `reap_hostmem_parked`; freeing the QEMU
    /// subregion now would re-hand the offset under the client's live-or-pending
    /// PTEs (a cross-client alias).
    ///
    /// Why the TOTAL ref count, not mapping_count (audit F1): the kernel's claim
    /// consumes the share and TRANSFERS the registration pin (a handle_count ref)
    /// to the claiming client BEFORE burrow_share_into bumps mapping_count later
    /// in the same SYS_WEFT_MAP -- so a mapping_count==1 read would miss a client
    /// irrevocably about to map, and reclaim under it. The transferred pin makes
    /// the SUM >= 2, closing that window (the image.c handle_count half). At
    /// sum==1 the reference set is empty of clients AND cannot grow: the share is
    /// disarmed (no claim), and there is no client ref (map OR pin) to fork.
    /// Consumes the token by value (no double-drop).
    ///
    /// `clear`: no chain can reach the ring. Else the reclaim is owed, now or at the
    /// reap, and the owed-free pass sends it once none can (`owe_host3d_ring`).
    pub fn retire_host3d_ring(&mut self, ring: HostRing, clear: bool) {
        let refs = unsafe { t_hostmem_refcount(ring.va, ring.size) };
        if refs == 1 {
            self.release_host3d_ring(ring, clear);
        } else {
            if refs < 1 {
                // Impossible while tapestryd still maps it (its own map is >= 1):
                // a negative errno means the VA no longer resolves to this hostmem
                // burrow. Park conservatively -- never reclaim on an uncertain
                // count -- and log; the reaper frees it if/when the count reads 1,
                // and until then it counts in the client's share of the window.
                say!(
                    "tapestryd: hostmem ring res {} unexpected refcount {} at retire -- parking",
                    ring.res_id,
                    refs
                );
            }
            self.hostmem_parked.push(ParkedRing { ring, clear });
            self.hostmem_park_count = self.hostmem_park_count.saturating_add(1);
        }
    }

    /// Reclaim a ring only lictor maps: at once when no chain could reach it at its
    /// retire, else as a debt.
    fn release_host3d_ring(&mut self, ring: HostRing, clear: bool) {
        if clear {
            self.drop_host3d_ring(ring);
        } else {
            self.owe_host3d_ring(ring);
        }
    }

    /// Give up lictor's mapping of `ring` and owe the rest, asking the device
    /// nothing: the unmap, the free, and the extent once both are acknowledged.
    fn owe_host3d_ring(&mut self, ring: HostRing) {
        if self.detach_host3d_ring(&ring) && !self.owe_free(OwedFree::new(ring.res_id, Some((ring.offset, ring.size)), false)) {
            say!("lictor: host object {} not owed; extent reserved until restart", ring.res_id);
        }
    }

    /// Every step is a prerequisite of address reuse. A refused detach leaks this
    /// reserved extent until service restart/reset; logging an error is not
    /// permission to alias it.
    fn detach_host3d_ring(&mut self, ring: &HostRing) -> bool {
        let rc = unsafe { t_burrow_detach(ring.va, ring.size) };
        if rc < 0 {
            say!("lictor: hostmem detach refused {}; extent remains reserved", rc);
        }
        rc >= 0
    }

    /// V-3b-1c-2b F2: re-check parked HOST3D rings and reclaim those whose only
    /// remaining reference is lictor's own map (total ref count back to 1 --
    /// the claiming client released BOTH its mapping and its transferred pin).
    /// Runs before a mint's allocation, where offset pressure arises, and between
    /// requests: at a retire's end and once a second (`Device::retire_leftover`),
    /// or a ring let go of while no one mints would never come back. NOT from the
    /// completion pump: reclaim issues controlq teardown (`drop_host3d_ring`),
    /// and a synchronous wait runs the pump itself. A parked ring whose client
    /// never unmaps stays parked, in its program's share of the window; Proc
    /// death drops the mapping (address-space teardown). Bounded
    /// per PASS (`HOSTMEM_REAP_PER_PASS`) so no single pass issues an unbounded
    /// burst of controlq teardowns; a mint under offset pressure may run several
    /// passes (the reap+alloc loop in mint_host3d_ring), draining up to the whole
    /// parked list -- bounded by live clients' ring budgets, so a latency spike,
    /// never unbounded.
    /// Returns the number reclaimed THIS pass (0 = none eligible in the scanned
    /// prefix) so a caller under offset pressure (mint) can loop while progress is
    /// made rather than fail an alloc that a second pass would satisfy (round-2 F2).
    pub fn reap_hostmem_parked(&mut self) -> u32 {
        if self.hostmem_parked.is_empty() || !self.takes_commands() {
            return 0;
        }
        const HOSTMEM_REAP_PER_PASS: u32 = 8;
        let mut reclaimed: u32 = 0;
        let mut i = 0;
        while i < self.hostmem_parked.len() && reclaimed < HOSTMEM_REAP_PER_PASS {
            if self.hostmem_parked[i].let_go() {
                let ParkedRing { ring, clear } = self.hostmem_parked.swap_remove(i);
                self.release_host3d_ring(ring, clear);
                reclaimed += 1;
                self.hostmem_reap_count = self.hostmem_reap_count.saturating_add(1);
                // swap_remove moved a not-yet-checked element to i; do not advance.
            } else {
                i += 1;
            }
        }
        reclaimed
    }

    /// The most of the window that one program may take. A device without one refuses the
    /// mint itself.
    pub fn window_share(&self) -> u64 {
        self.hostmem.as_ref().map_or(u64::MAX, |w| crate::limits::window_share(w.len()))
    }

    pub fn window_worth_waiting(&self, len: u32, payer: u64, coming: impl Fn(u32) -> bool) -> bool {
        self.hostmem.as_ref().is_some_and(|w| w.worth_waiting(len.into(), payer, coming))
    }
    pub fn window_would_fit(&self, len: u32, payer: u64, coming: impl Fn(u32) -> bool) -> bool {
        self.hostmem.as_ref().is_some_and(|w| w.would_fit(len.into(), payer, coming))
    }

    /// Whether `res_id` is a ring a program still maps.
    pub fn ring_parked(&self, res_id: u32) -> bool { self.hostmem_parked.iter().any(|p| p.ring.res_id == res_id) }

    /// V-3b-2 xproc-E2E: the host3d-ring reap ledger, surfaced to the warp ctl
    /// so the cross-Proc lifecycle E2E can witness park-on-retire and
    /// reclaim-on-release with a real client refcount.
    pub fn hostmem_park_count(&self) -> u64 {
        self.hostmem_park_count
    }
    pub fn hostmem_reap_count(&self) -> u64 {
        self.hostmem_reap_count
    }

    /// V-3b-1c: the unconditional inverse of mint_host3d_ring (detach tapestryd's
    /// VA, release the hostmem subregion, drop the host resource, reclaim the
    /// offset). Callers reach it through `release_host3d_ring`, from a retire (reap
    /// if safe) or a reap (a parked ring now unmapped) -- NEVER directly on a
    /// client-shared ring, since it reclaims the offset without checking the
    /// mapping_count. Takes the handle by value: it cannot be retired twice.
    /// A refused step retains the reserved extent; only full acknowledged
    /// teardown returns it to the allocator.
    pub fn drop_host3d_ring(&mut self, ring: HostRing) {
        // An engine that cannot take the teardown keeps the token, parked, for
        // a later reap: nothing has been asked of the device yet.
        if !self.takes_commands() {
            self.hostmem_parked.push(ParkedRing { ring, clear: true });
            return;
        }
        if !self.detach_host3d_ring(&ring) {
            return;
        }
        // Unlike resource_unref(), this never defers for scanout retirement:
        // host rings are never scanout targets. A device step not
        // acknowledged is owed, the extent reserved until it is paid; at
        // bring-up nothing is owed, and the extent stays reserved.
        match self.free_mapped_or_owe(ring.res_id, ring.offset, ring.size) {
            Teardown::Done => {}
            Teardown::Owed => say!("lictor: hostmem teardown not acknowledged; owed, extent reserved until paid"),
            Teardown::Leaked => say!("lictor: hostmem teardown not acknowledged and not owed; extent reserved until restart"),
        }
    }

    /// Return a hostmem extent to the persistent allocator (no-op when there is no
    /// allocator -- only when the device had no hostmem region to allocate from).
    fn hostmem_free(&mut self, offset: u64, size: u64) {
        if self.hostmem.as_mut().is_some_and(|a| !a.free(offset, size)) {
            say!("lictor: hostmem free of {:#x}+{:#x} rejected -- free already, or outside the window", offset, size);
        }
    }

    /// CTX_CREATE: mint rendering context `ctx_id` host-side. context_init
    /// stays 0 (VIRTIO_GPU_F_CONTEXT_INIT is not negotiated), so the host
    /// creates the default virgl context -- which serves both VIRGL and
    /// VIRGL2 capset consumers; the seam records the client's declared
    /// capset for the day the feature is negotiated. Virgl-gated by the
    /// caller (the warp tree answers E_OPNOTSUPP on a 2D device).
    pub fn ctx_create(&mut self, ctx_id: u32, debug_name: &[u8]) -> Result<(), Error> {
        // capset 0 == the device's default, i.e. exactly what this call sent
        // before the capset parameter existed. Every existing caller keeps
        // byte-identical behaviour.
        self.ctx_create_capset(ctx_id, 0, debug_name)
    }

    /// Create a VENUS (capset-4) device context -- the Model B HOST3D-ring
    /// owner (V-3b-1c-2). A thin wrapper so the venus capset id stays
    /// gpu-internal; refuses (Error::Hardware) on a device that did not
    /// negotiate context-init / the venus capset, exactly as `ctx_create_capset`.
    pub fn ctx_create_venus(&mut self, ctx_id: u32) -> Result<(), Error> {
        self.ctx_create_capset(ctx_id, VIRTIO_GPU_CAPSET_VENUS, b"warp-venus")
    }

    /// `CTX_CREATE` selecting a capset via `context_init` (bits 0-7).
    ///
    /// The field is honoured ONLY when `VIRTIO_GPU_F_CONTEXT_INIT` was
    /// negotiated. A non-zero capset without `self.ctxinit` is REFUSED at
    /// runtime, not merely debug-asserted (main audit F2): the device would
    /// otherwise discard the selection and return OK over a wrong-kind context
    /// -- the exact false pass this whole path exists to prevent -- and a
    /// `debug_assert` is a no-op in the shipping release build, so it is not
    /// the guard the false-pass argument needs. This closes it in release for
    /// V-3, where a client-influenced `capset_id` will reach here.
    pub fn ctx_create_capset(
        &mut self,
        ctx_id: u32,
        capset_id: u32,
        debug_name: &[u8],
    ) -> Result<(), Error> {
        if capset_id != 0 && !self.ctxinit {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        let nlen = debug_name.len().min(63);
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_CTX_CREATE, ctx_id);
            w32(req_va + 24, nlen as u32);
            w32(req_va + 28, capset_id & 0xff);
            for i in 0..64u64 {
                w8(req_va + 32 + i, 0);
            }
            for (i, b) in debug_name.iter().take(nlen).enumerate() {
                w8(req_va + 32 + i as u64, *b);
            }
        };
        self.ctrl.step(
            "CTX_CREATE",
            GPU_CTRL_HDR_LEN + 72,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    pub fn ctx_destroy(&mut self, ctx_id: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe { write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_CTX_DESTROY, ctx_id) };
        self.ctrl.step(
            "CTX_DESTROY",
            GPU_CTRL_HDR_LEN,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )?;
        self.context_ended(ctx_id);
        Ok(())
    }

    /// The device destroyed `ctx_id`. Only a destroy that completed ends the
    /// device context the record names; one whose outcome is unknown keeps it,
    /// failing closed.
    pub fn context_ended(&mut self, ctx_id: u32) {
        self.ctrl.released.forget(ctx_id);
    }

    /// Whether the device accepted the command that began `stall`, once its chain
    /// has retired. For a command the broker asks for itself, one at a time, and
    /// answered with no data; what a timely acceptance also does is the caller's
    /// (`scanout_taken`, `cursor_upload_taken`, `context_ended`).
    pub fn late_answer(&mut self, stall: u32) -> Option<bool> {
        self.ctrl.late.take(stall)
    }

    /// The device accepted, late, a bind of the service's own or a disable: what
    /// waited for the display to let go is freed, as after a timely one.
    pub fn scanout_taken(&mut self) {
        self.drain_condemned(0);
    }

    /// Release every parked chain: the compositor whose clients made them is gone,
    /// so no one waits for one, and the device never saw it. Published run by run as
    /// they were queued, they would hold its retire for as long as their work takes.
    pub fn release_parked_chains(&mut self) {
        self.ctrl.release_parked("its compositor is gone");
    }

    /// Attach a device-global resource to a context: virgl scopes command
    /// streams to the resources attached to the submitting ctx -- the
    /// host-side half of the I-45 exposure bound.
    pub fn ctx_attach_resource(&mut self, ctx_id: u32, resource_id: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_CTX_ATTACH_RESOURCE, ctx_id);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0);
        };
        self.ctrl.step(
            "CTX_ATTACH_RESOURCE",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    pub fn ctx_detach_resource(&mut self, ctx_id: u32, resource_id: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_CTX_DETACH_RESOURCE, ctx_id);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, 0);
        };
        self.ctrl.step(
            "CTX_DETACH_RESOURCE",
            GPU_CTRL_HDR_LEN + 8,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// RESOURCE_CREATE_3D: mint a device-global 3D resource. The parameter
    /// tuple is the client's (the Mesa winsys drives these directly); the
    /// server validates only what IT must stay sound against (the backing
    /// size at ATTACH time) -- the host renderer owns 3D-parameter validity,
    /// per the no-command-validation posture (GPU-DESIGN section 2.1).
    #[allow(clippy::too_many_arguments)]
    pub fn resource_create_3d(
        &mut self,
        resource_id: u32,
        target: u32,
        format: u32,
        bind: u32,
        width: u32,
        height: u32,
        depth: u32,
        array_size: u32,
        last_level: u32,
        nr_samples: u32,
        flags: u32,
    ) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_RESOURCE_CREATE_3D);
            w32(req_va + 24, resource_id);
            w32(req_va + 28, target);
            w32(req_va + 32, format);
            w32(req_va + 36, bind);
            w32(req_va + 40, width);
            w32(req_va + 44, height);
            w32(req_va + 48, depth);
            w32(req_va + 52, array_size);
            w32(req_va + 56, last_level);
            w32(req_va + 60, nr_samples);
            w32(req_va + 64, flags);
            w32(req_va + 68, 0); // padding
        };
        self.ctrl.step(
            "RESOURCE_CREATE_3D",
            GPU_CTRL_HDR_LEN + 48,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// Bind scanout 0 to a resource (resource_id 0 = disable the scanout). The
    /// broker's own bind of the trusted image, which no lever reaches.
    pub fn set_scanout(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        self.set_scanout_as(resource_id, w, h, false, true)
    }
    /// A client's bind: the one the self-test lever reaches.
    pub fn set_scanout_client(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        self.set_scanout_as(resource_id, w, h, true, true)
    }
    /// The seat's restore: the broker's bind and nothing else, which no lever
    /// reaches. The frees an accepted bind lets go are a client's, so they wait
    /// for a later bind that drains: a client's accepted image or blob bind, or
    /// the next takeover's trusted one (a blob probe drains nothing). Draining
    /// here, one free the device is slow to take would stand between an
    /// authenticated episode and its return.
    pub fn set_scanout_restore(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        self.set_scanout_as(resource_id, w, h, false, false)
    }
    fn set_scanout_as(&mut self, resource_id: u32, w: u32, h: u32, client: bool, drain: bool) -> Result<(), Error> {
        self.cmd_seq = self.cmd_seq.wrapping_add(1);
        self.last_scanout_seq = self.cmd_seq;
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr(req_va, VIRTIO_GPU_CMD_SET_SCANOUT);
            write_rect(req_va + 24, 0, 0, w, h);
            w32(req_va + 40, 0); // scanout_id
            w32(req_va + 44, resource_id);
        };
        // The self-test lever, checked for a client's DISABLE only. It returns the
        // same Err the wire path returns, WITHOUT issuing the command, so
        // everything downstream is driven by a refusal indistinguishable from
        // a real one -- a lever that took a different path would prove
        // nothing about the path that matters.
        if client && resource_id == 0 && self.fail_next_scanout_disable {
            self.fail_next_scanout_disable = false;
            self.injected_refusal = true;
            return Err(Error::Hardware);
        }
        let stalls = self.ctrl.stalls;
        let r = self.ctrl.step(
            "SET_SCANOUT",
            GPU_CTRL_HDR_LEN + 24,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        );
        if r.is_ok() {
            if drain {
                self.drain_condemned(resource_id);
            }
        } else {
            self.condemn_if_stalled(resource_id, stalls);
        }
        r
    }

    /// A bind whose deadline passed may still execute: once the device
    /// catches up the display may name `resource_id`, so its free waits for
    /// a later accepted bind, as a refused unbind's does (GPU-DESIGN 4.5.15).
    /// Not the service's own (`objects::parks_on_late_bind`).
    fn condemn_if_stalled(&mut self, resource_id: u32, stalls: u32) {
        if self.ctrl.stalls != stalls && crate::objects::parks_on_late_bind(resource_id) {
            self.condemn(resource_id);
        }
    }

    /// SET_SCANOUT_BLOB, returning the RAW resp_type rather than stepping
    /// against an expectation. Layout per VIRTIO 1.2 section 5.7.6.7 struct
    /// virtio_gpu_set_scanout_blob: hdr(24) + rect(16) + scanout_id +
    /// resource_id + width + height + format + padding + strides[4] +
    /// offsets[4] = 96 bytes. Err(()) = the submission itself died (device
    /// wedged), distinct from any refusal code.
    fn scanout_blob_answer(
        &mut self,
        resource_id: u32,
        w: u32,
        h: u32,
        format: u32,
        stride: u32,
    ) -> Result<u32, ()> {
        let Ok(req_va) = self.req(REQ_OFF) else { return Err(()) };
        unsafe { write_scanout_blob_req(req_va, resource_id, w, h, format, stride) };
        let stalls = self.ctrl.stalls;
        let r = self
            .ctrl
            .submit_and_wait(GPU_CTRL_HDR_LEN + 72, GPU_CTRL_HDR_LEN);
        if r.is_err() {
            self.condemn_if_stalled(resource_id, stalls);
        }
        r
    }

    /// W-3c: the Direct arm's bind -- scanout 0 shows the presentable's blob
    /// resource at its DECLARED shape (WARP-WSI-DESIGN 4.2). `OK_NODATA` is
    /// the only acceptance (measured, section 7: QEMU answers
    /// `INVALID_RESOURCE_ID` for a resource it cannot fetch, so a refusal is
    /// legible). Acceptance is NOT a pixel
    /// claim -- what it establishes is that the display now REFERENCES this
    /// resource, which is precisely what makes the unbind-before-unref
    /// ordering load-bearing.
    pub fn set_scanout_blob(
        &mut self,
        resource_id: u32,
        w: u32,
        h: u32,
        format: u32,
        stride: u32,
    ) -> Result<(), Error> {
        match self.scanout_blob_answer(resource_id, w, h, format, stride) {
            Ok(VIRTIO_GPU_RESP_OK_NODATA) => {
                // Drain here too (round-3 F2). A blob bind changes what the
                // display names exactly as a plain bind does, and this was
                // the ONLY accepted bind that did not drain -- which is what
                // let the park list grow past one and made the overflow arm
                // reachable at W-3c-2, where `present-to <surface> img <n>`
                // makes blob binds client-driven and repeatable. Draining on
                // both keeps the list short: between accepted binds it grows
                // only by a refused unbind or a stalled bind.
                self.drain_condemned(resource_id);
                Ok(())
            }
            Ok(_) => Err(Error::Hardware),
            Err(()) => Err(Error::Hardware),
        }
    }

    /// W-4 C: the steady-state rotated-poke paint as one request -- the blob
    /// bind and its display flush, each waited for on a virgl device (the only
    /// one with a blob scanout). The bind's verdict is the
    /// return (a refusal latches exactly as `set_scanout_blob`'s does, and
    /// makes the already-queued flush a harmless no-op on a resource the
    /// display does not reference); the flush's verdict has no consumer at
    /// the call site but an anomaly is said, since a silent one would be
    /// invisible precisely where the paint contract lives.
    pub fn set_scanout_blob_then_flush(
        &mut self,
        resource_id: u32,
        w: u32,
        h: u32,
        format: u32,
        stride: u32,
    ) -> Result<(), Error> {
        self.blob_then_flush(resource_id, w, h, format, stride, true)
    }

    /// The seat's restore of a blob frame: as `set_scanout_restore`, the pair
    /// and no free.
    pub fn set_scanout_blob_restore(
        &mut self,
        resource_id: u32,
        w: u32,
        h: u32,
        format: u32,
        stride: u32,
    ) -> Result<(), Error> {
        self.blob_then_flush(resource_id, w, h, format, stride, false)
    }

    fn blob_then_flush(
        &mut self,
        resource_id: u32,
        w: u32,
        h: u32,
        format: u32,
        stride: u32,
        drain: bool,
    ) -> Result<(), Error> {
        // As `transfer_then_flush`: not a pair where the flush may read back
        // behind a client's queue.
        if self.virgl {
            if self.scanout_blob_answer(resource_id, w, h, format, stride) != Ok(VIRTIO_GPU_RESP_OK_NODATA) {
                return Err(Error::Hardware);
            }
            if drain {
                self.drain_condemned(resource_id);
            }
            let shown = self.flush(resource_id, 0, 0, w, h);
            // The client's answer is the bind's, and it reads a stall that met
            // the flush from the reply's Stats. The restore waits for both.
            return if drain { Ok(()) } else { shown };
        }
        let req_va = self.req(REQ_OFF)?;
        let req2_va = self.req(REQ2_OFF)?;
        unsafe {
            write_scanout_blob_req(req_va, resource_id, w, h, format, stride);
            write_flush_req(req2_va, resource_id, 0, 0, w, h);
        };
        let stalls = self.ctrl.stalls;
        match self.ctrl.submit_pair_and_wait(
            GPU_CTRL_HDR_LEN + 72,
            GPU_CTRL_HDR_LEN,
            GPU_CTRL_HDR_LEN + 24,
            GPU_CTRL_HDR_LEN,
        ) {
            Ok((VIRTIO_GPU_RESP_OK_NODATA, f)) => {
                if f != VIRTIO_GPU_RESP_OK_NODATA {
                    say!("tapestryd: gpu BIND+FLUSH flush resp_type={:#x}", f);
                }
                // Same drain obligation as set_scanout_blob (round-3 F2):
                // an accepted blob bind changes what the display names.
                if drain {
                    self.drain_condemned(resource_id);
                }
                Ok(())
            }
            Ok(_) => Err(Error::Hardware),
            Err(()) => {
                self.condemn_if_stalled(resource_id, stalls);
                Err(Error::Hardware)
            }
        }
    }

    /// W-3c: mint a PRESENTABLE -- a HOST3D blob bound by `blob_id` to a venus
    /// allocation, for a swapchain image that exists to be NAMED (scanned out,
    /// composed from) and never guest-mapped.
    ///
    /// THE FLAG IS NOT THE PROPERTY (WARP-WSI-DESIGN 4.1, AMENDED at W-3c-1
    /// after measurement; operator-ratified). The design originally specified
    /// `USE_SHAREABLE` *without* `USE_MAPPABLE`, on the reasoning that omitting
    /// the flag is what keeps the image out of the guest. The W-3c-1 self-test
    /// measured that on the real chain and this host REFUSES it -- cleanly
    /// isolated, same size, same ctx, blob_id 0, only the flag varying:
    /// `USE_SHAREABLE` alone refused, `USE_MAPPABLE|USE_SHAREABLE` refused,
    /// `USE_MAPPABLE` alone accepted. So virglrenderer 1.1.0 refuses
    /// USE_SHAREABLE on a HOST3D blob outright.
    ///
    /// The correction: `USE_MAPPABLE` only declares that the host MAY place the
    /// blob in the hostmem BAR. What actually exposes bytes to the guest is
    /// `RESOURCE_MAP_BLOB` + `SYS_BURROW_FROM_HOSTMEM` -- so guest-invisibility
    /// is secured by NEVER MAPPING IT, which is a property of this call's
    /// CALLERS, not of its flags. Hence: mint with the flag the host accepts,
    /// and let the presentable path call neither `map_blob` nor
    /// `burrow_from_hostmem`. Every consequence the original design claimed
    /// still holds -- no hostmem offset, no guest VA, no weft share, no reclaim
    /// park, no #847 dual count -- because none of them followed from the flag.
    ///
    /// That is the ONE difference from `mint_host3d_ring`, which takes the same
    /// flag and then goes on to map: this function stops here. Teardown is the
    /// lone `resource_unref`, ordered AFTER the display unbind by the caller
    /// (the `gl_evict_res` discipline).
    ///
    /// Class-scoped, per the W-3a rule: the measurement above used blob_id 0
    /// (virglrenderer's own plain-memory arm). Whether USE_SHAREABLE is
    /// accepted for a REAL venus allocation is unmeasured and needs a client
    /// (W-3d) -- but the mapped-never property does not depend on the answer.
    pub fn create_presentable(
        &mut self,
        res_id: u32,
        ctx_id: u32,
        len: u32,
        blob_id: u64,
    ) -> Result<(), Error> {
        self.create_host3d_blob(
            res_id,
            ctx_id,
            VIRTIO_GPU_BLOB_FLAG_USE_MAPPABLE,
            len,
            blob_id,
        )
    }

    /// TRANSFER_TO_HOST_2D: host-DMA-read the backing at `offset` into the
    /// resource rect. Rows advance by the RESOURCE stride (w*4), so `offset`
    /// = slot_base + (y*res_w + x)*4 selects both the slot and the rect
    /// origin within it.
    pub fn transfer(
        &mut self,
        resource_id: u32,
        offset: u64,
        x: u32,
        y: u32,
        w: u32,
        h: u32,
    ) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe { write_transfer_req(req_va, resource_id, offset, x, y, w, h) };
        self.ctrl.step(
            "TRANSFER",
            GPU_CTRL_HDR_LEN + 32,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    pub fn flush(&mut self, resource_id: u32, x: u32, y: u32, w: u32, h: u32) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe { write_flush_req(req_va, resource_id, x, y, w, h) };
        self.ctrl.step(
            "FLUSH",
            GPU_CTRL_HDR_LEN + 24,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// W-4 C: the 2D paint pair -- upload then display flush of the SAME
    /// rect, queued before waiting either (one pacing quantum, not two).
    /// The controlq is consumed in submission order, so the flush paints
    /// the bytes the transfer just landed, exactly as the sequential form.
    ///
    /// On a virgl device the two are sent one after the other. A display
    /// backend that reads the scanout back does so while the flush is
    /// decoded, behind every GPU job queued before it, and holds the whole
    /// VM meanwhile. A command's answer comes after the jobs queued before
    /// it, so a flush sent after the upload's answer finds them done; one
    /// queued beside the upload is decoded at once.
    pub fn transfer_then_flush(
        &mut self,
        resource_id: u32,
        offset: u64,
        x: u32,
        y: u32,
        w: u32,
        h: u32,
    ) -> Result<(), Error> {
        if self.virgl {
            self.transfer(resource_id, offset, x, y, w, h)?;
            return self.flush(resource_id, x, y, w, h);
        }
        let req_va = self.req(REQ_OFF)?;
        let req2_va = self.req(REQ2_OFF)?;
        unsafe {
            write_transfer_req(req_va, resource_id, offset, x, y, w, h);
            write_flush_req(req2_va, resource_id, x, y, w, h);
        };
        match self.ctrl.submit_pair_and_wait(
            GPU_CTRL_HDR_LEN + 32,
            GPU_CTRL_HDR_LEN,
            GPU_CTRL_HDR_LEN + 24,
            GPU_CTRL_HDR_LEN,
        ) {
            Ok((VIRTIO_GPU_RESP_OK_NODATA, VIRTIO_GPU_RESP_OK_NODATA)) => Ok(()),
            Ok((t, f)) => {
                say!("tapestryd: gpu XFER+FLUSH resp_type={:#x}/{:#x}", t, f);
                Err(Error::Hardware)
            }
            Err(()) => Err(Error::Hardware),
        }
    }

    // --- the fenced lane (Warp-2d) ---------------------------------------

    /// Common CLIENT fenced-lane admission: lane present + engine alive, the
    /// request (header + `extra` payload bytes) fits a slot, a client-pool
    /// slot free (the reserved compositor slot is not in this pool, C-6).
    fn fenced_begin(&mut self, extra: u64) -> Result<usize, FencedErr> {
        if self.ctrl.flane_va == 0 || self.ctrl.dead {
            return Err(FencedErr::Dead);
        }
        // Behind, not gone (GPU-DESIGN 4.5.15).
        if self.ctrl.stalled.is_some() {
            return Err(FencedErr::Again);
        }
        if (GPU_CTRL_HDR_LEN as u64) + extra > FREQ_LEN {
            return Err(FencedErr::TooBig);
        }
        if let Some(s) = self.ctrl.alloc_fenced_slot() {
            return Ok(s);
        }
        // Full-but-recoverable retries; permanently exhausted does not.
        if self.ctrl.lane_exhausted() {
            Err(FencedErr::Dead)
        } else {
            Err(FencedErr::Again)
        }
    }

    /// The compositor-owned admission (Warp-C C-6): lane present + engine
    /// alive, the reserved slot free. `Again` here means the reserved slot is
    /// occupied or poisoned -- the caller keeps the request and retries at
    /// the next completion / vindication -- never that the client pool is
    /// full, which this path does not touch.
    fn fenced_begin_comp(&mut self) -> Result<usize, FencedErr> {
        if self.ctrl.flane_va == 0 || self.ctrl.dead {
            return Err(FencedErr::Dead);
        }
        if self.ctrl.stalled.is_some() {
            return Err(FencedErr::Again);
        }
        self.ctrl.alloc_comp_slot().ok_or(FencedErr::Again)
    }

    /// Publish a staged chain, or park it (operator vote 81): a readback while
    /// its context has a chain the device may still run, anything of a context
    /// that already has a parked chain, and anything of a context with a
    /// released chain, which the pump then releases. The owner's fence id is minted
    /// here either way, since the owner is told it now; the wire id staged with
    /// the request is a placeholder that publication overwrites.
    #[allow(clippy::too_many_arguments)]
    fn fenced_commit(
        &mut self,
        slot: usize,
        req_len: u32,
        (_staged_wire, fence_id): (u64, u64),
        reach: ChainReach,
        ctx_pub: u32,
        readback: bool,
        comp: bool,
        ring_idx: u8,
    ) -> Result<u64, FencedErr> {
        let tag = FenceTag {
            fence_id,
            ctx_pub,
            readback,
            comp,
            abandoned: false,
            ok: false,
            released: false,
            ring_idx,
            parked_ms: 0,
            exec_ms: 0,
        };
        let on_device = readback && self.ctrl.ctx_on_device(ctx_pub);
        let owed = self.ctrl.owed_reach.reaches(reach);
        if crate::gpu_api::must_park(&self.ctrl.parked_view(), ctx_pub, readback, on_device, owed, &self.ctrl.released) {
            self.ctrl.fslot_parked[slot] = true;
            self.ctrl.parked.push(Parked { slot, req_len, tag, reach, since: Instant::now() });
        } else {
            self.ctrl
                .publish_staged(slot, req_len, tag, reach)
                .map_err(|_| FencedErr::Dead)?;
        }
        self.ctrl.fence_next = fence_id;
        Ok(fence_id)
    }

    /// SUBMIT_3D: queue `stream` (an opaque VIRGL_CCMD buffer -- the server
    /// does not parse it, GPU-DESIGN section 2.1) on the fenced lane for
    /// `ctx_id`, returning the fence id its completion will carry on the
    /// owning seam ctx (`ctx_pub`). A nonzero `ring_idx` fences on that
    /// venus TIMELINE (hdr byte 20 + INFO_RING_IDX -- the host signals it
    /// when the bound VkQueue's work completes, not when the global lane
    /// drains); 0 keeps today's device-global fence exactly (the flag is
    /// not set, so the header is byte-identical to the pre-multi-queue one).
    pub fn submit_3d(
        &mut self,
        ctx_id: u32,
        ctx_pub: u32,
        stream: &[u8],
        ring_idx: u8,
    ) -> Result<u64, FencedErr> {
        let slot = self.fenced_begin(8 + stream.len() as u64)?;
        let req = self.ctrl.flane_va + (slot as u64) * FREQ_LEN;
        let ids = self.ctrl.fenced_ids().ok_or(FencedErr::Dead)?;
        unsafe {
            write_ctrl_hdr_fenced(req, VIRTIO_GPU_CMD_SUBMIT_3D, ctx_id, ids.0);
            if ring_idx > 0 {
                w32(
                    req + 4,
                    VIRTIO_GPU_FLAG_FENCE | VIRTIO_GPU_FLAG_INFO_RING_IDX,
                );
                w8(req + 20, ring_idx);
            }
            w32(req + 24, stream.len() as u32);
            w32(req + 28, 0); // padding
        };
        copy_stream(req + 32, stream);
        self.fenced_commit(
            slot,
            GPU_CTRL_HDR_LEN + 8 + stream.len() as u32,
            ids,
            ChainReach { ctx: ctx_id, res: 0 },
            ctx_pub,
            false,
            false,
            ring_idx,
        )
    }

    /// SUBMIT_3D on the SYNCHRONOUS slot, under the server's own authority
    /// (#240 / GPU-DESIGN 4.5.4b). The health probe is an ordered
    /// upload-copy-readback triple, and riding the sync slot is what makes
    /// "ordered" a property of the code rather than an argument about
    /// controlq FIFO across two different publication paths. Never used for
    /// client streams -- those keep the fenced lane and its admission.
    pub fn submit_3d_sync(&mut self, ctx_id: u32, stream: &[u8]) -> Result<(), Error> {
        // Audit F6: the fenced twin bounds its payload against the slot
        // (`fenced_begin`); this lane had no bound at all. It was
        // unreachable when the sole caller passed a fixed 56 bytes; the
        // compositor's C-3 blit stream is the next caller (it chunks at
        // `sync_stream_max`), and the overrun is silent: past
        // REQ_REGION_LEN the copy walks into the DEVICE-WRITABLE response
        // region, so the failure would surface as a corrupted response
        // rather than as this request being too big.
        // `Hardware` because that is the single code this whole lane
        // returns and every caller treats any Err identically (the probe
        // folds it to UNKNOWN); a distinct variant would be a libdriver ABI
        // change buying nothing at the one call site that can see it.
        if (GPU_CTRL_HDR_LEN as usize) + 8 + stream.len() > REQ_REGION_LEN as usize {
            return Err(Error::Hardware);
        }
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_SUBMIT_3D, ctx_id);
            w32(req_va + 24, stream.len() as u32);
            w32(req_va + 28, 0); // padding
        };
        copy_stream(req_va + 32, stream);
        self.ctrl.step(
            "SUBMIT_3D_SYNC",
            GPU_CTRL_HDR_LEN + 8 + stream.len() as u32,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// The upload twin of `transfer_from_3d_sync`. A virtio-gpu command,
    /// NOT a command-buffer one, so it keeps working on a context whose
    /// command stream vrend has latched off (measured, GPU-DESIGN 4.5.4a)
    /// -- which is precisely what lets the health probe seed a token the
    /// dropped copy will fail to overwrite.
    pub fn transfer_to_3d_sync(
        &mut self,
        ctx_id: u32,
        res_id: u32,
        w: u32,
        h: u32,
        stride: u32,
    ) -> Result<(), Error> {
        self.transfer_to_3d_box_sync(ctx_id, res_id, 0, 0, w, h, 0, stride)
    }

    /// The RECT form (Warp-C C-3): box (x, y, w, h) at level 0, read from
    /// the attached backing at `offset` with row `stride` -- the 3D twin of
    /// `transfer` (TRANSFER_TO_HOST_2D), which is how the composed screen's
    /// CPU-painted chrome and its CPU-composed surfaces reach a 3D screen
    /// without re-uploading the whole frame. Same sync slot, same ordering.
    #[allow(clippy::too_many_arguments)]
    pub fn transfer_to_3d_box_sync(
        &mut self,
        ctx_id: u32,
        res_id: u32,
        x: u32,
        y: u32,
        w: u32,
        h: u32,
        offset: u64,
        stride: u32,
    ) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D, ctx_id);
            w32(req_va + 24, x); // box.x
            w32(req_va + 28, y); // box.y
            w32(req_va + 32, 0); // box.z
            w32(req_va + 36, w);
            w32(req_va + 40, h);
            w32(req_va + 44, 1); // box.d
            w64(req_va + 48, offset); // offset into the backing
            w32(req_va + 56, res_id);
            w32(req_va + 60, 0); // level
            w32(req_va + 64, stride);
            w32(req_va + 68, 0); // layer_stride
        }
        self.ctrl.step(
            "TRANSFER_TO_3D",
            GPU_CTRL_HDR_LEN + 48,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// TRANSFER_TO/FROM_HOST_3D: fence-bearing by design -- a readback's
    /// completion (the data landed in the BO backing) is exactly what the
    /// client waits the fence for. Box + level + strides are the client's
    /// (section 2.1); `offset` is into the attached backing.
    #[allow(clippy::too_many_arguments)]
    pub fn transfer_3d(
        &mut self,
        to_host: bool,
        ctx_id: u32,
        ctx_pub: u32,
        res_id: u32,
        level: u32,
        x: u32,
        y: u32,
        z: u32,
        w: u32,
        h: u32,
        d: u32,
        offset: u64,
        stride: u32,
        layer_stride: u32,
    ) -> Result<u64, FencedErr> {
        let slot = self.fenced_begin(48)?;
        let ids = self.stage_transfer_3d(
            slot,
            to_host,
            ctx_id,
            res_id,
            level,
            x,
            y,
            z,
            w,
            h,
            d,
            offset,
            stride,
            layer_stride,
        )?;
        // A readback marks the lane (the sync-slot deadline reads it, C-6):
        // the device executes it synchronously at processing time.
        self.fenced_commit(
            slot,
            GPU_CTRL_HDR_LEN + 48,
            ids,
            ChainReach { ctx: ctx_id, res: res_id },
            ctx_pub,
            !to_host,
            false,
            0,
        )
    }

    /// The COMPOSITOR-OWNED fenced readback (Warp-C C-6, GPU-DESIGN 4.5.13):
    /// a full-frame TRANSFER_FROM_HOST_3D of a client's BO into its own
    /// backing, issued under the CLIENT's device ctx (the resource is
    /// attached there), on the reserved slot, tagged `comp` + `readback`
    /// against the client's seam ctx (`ctx_pub`, for the poison/vindication
    /// bookkeeping -- see `FenceTag`). The caller never waits: the fence
    /// pump routes the retire to `comp_readback_retired`. Level 0, origin
    /// box, depth 1, tight stride -- the exact request the synchronous
    /// `transfer_from_3d_sync` used to make on the console's dispatch, moved
    /// to a lane the console does not wait on.
    pub fn transfer_from_3d_comp(
        &mut self,
        ctx_id: u32,
        ctx_pub: u32,
        res_id: u32,
        w: u32,
        h: u32,
        stride: u32,
    ) -> Result<u64, FencedErr> {
        let slot = self.fenced_begin_comp()?;
        let ids = self.stage_transfer_3d(
            slot, false, ctx_id, res_id, 0, 0, 0, 0, w, h, 1, 0, stride, 0,
        )?;
        self.fenced_commit(
            slot,
            GPU_CTRL_HDR_LEN + 48,
            ids,
            ChainReach { ctx: ctx_id, res: res_id },
            ctx_pub,
            true,
            true,
            0,
        )
    }

    /// Stage a TRANSFER_TO/FROM_HOST_3D request in fenced slot `slot`'s
    /// buffer, returning the ids it staged with so `fenced_commit` records
    /// exactly those rather than peeking a second time.
    #[allow(clippy::too_many_arguments)]
    fn stage_transfer_3d(
        &mut self,
        slot: usize,
        to_host: bool,
        ctx_id: u32,
        res_id: u32,
        level: u32,
        x: u32,
        y: u32,
        z: u32,
        w: u32,
        h: u32,
        d: u32,
        offset: u64,
        stride: u32,
        layer_stride: u32,
    ) -> Result<(u64, u64), FencedErr> {
        let req = self.ctrl.flane_va + (slot as u64) * FREQ_LEN;
        let ids = self.ctrl.fenced_ids().ok_or(FencedErr::Dead)?;
        let cmd = if to_host {
            VIRTIO_GPU_CMD_TRANSFER_TO_HOST_3D
        } else {
            VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D
        };
        unsafe {
            write_ctrl_hdr_fenced(req, cmd, ctx_id, ids.0);
            w32(req + 24, x);
            w32(req + 28, y);
            w32(req + 32, z);
            w32(req + 36, w);
            w32(req + 40, h);
            w32(req + 44, d);
            w64(req + 48, offset);
            w32(req + 56, res_id);
            w32(req + 60, level);
            w32(req + 64, stride);
            w32(req + 68, layer_stride);
        };
        Ok(ids)
    }

    /// Synchronous full-frame TRANSFER_FROM_HOST_3D under the COMPOSITOR's
    /// own authority (the Warp-4 composed-GL readback). Unlike the
    /// client-facing fenced `transfer_3d`, this rides the sync `.step`
    /// slot: the present dispatch that calls it must stay one synchronous
    /// unit (the I-40 premise), and the response IS the completion --
    /// virglrenderer copies the texture into the attached backing before
    /// answering. Level 0, origin box, depth 1, tight stride.
    pub fn transfer_from_3d_sync(
        &mut self,
        ctx_id: u32,
        res_id: u32,
        w: u32,
        h: u32,
        stride: u32,
    ) -> Result<(), Error> {
        self.transfer_from_3d_box_sync(ctx_id, res_id, 0, 0, w, h, 0, stride)
    }

    /// The RECT readback (Warp-C C-3): box (x, y, w, h) at level 0 into the
    /// attached backing at `offset` with row `stride`. The composed screen's
    /// pixel oracle (`probe-screen`) reads ONE texel this way, and the
    /// bring-up convention probe reads its few rows -- never a frame.
    #[allow(clippy::too_many_arguments)]
    pub fn transfer_from_3d_box_sync(
        &mut self,
        ctx_id: u32,
        res_id: u32,
        x: u32,
        y: u32,
        w: u32,
        h: u32,
        offset: u64,
        stride: u32,
    ) -> Result<(), Error> {
        let req_va = self.req(REQ_OFF)?;
        unsafe {
            write_ctrl_hdr_ctx(req_va, VIRTIO_GPU_CMD_TRANSFER_FROM_HOST_3D, ctx_id);
            w32(req_va + 24, x); // box.x
            w32(req_va + 28, y); // box.y
            w32(req_va + 32, 0); // box.z
            w32(req_va + 36, w);
            w32(req_va + 40, h);
            w32(req_va + 44, 1); // box.d
            w64(req_va + 48, offset); // offset into the backing
            w32(req_va + 56, res_id);
            w32(req_va + 60, 0); // level
            w32(req_va + 64, stride);
            w32(req_va + 68, 0); // layer_stride
        }
        self.ctrl.step(
            "TRANSFER_FROM_3D",
            GPU_CTRL_HDR_LEN + 48,
            GPU_CTRL_HDR_LEN,
            VIRTIO_GPU_RESP_OK_NODATA,
        )
    }

    /// The largest command stream `submit_3d_sync` admits (Warp-C C-3): the
    /// compositor chunks a present's blit stream at this bound.
    pub fn sync_stream_max() -> usize {
        REQ_REGION_LEN as usize - GPU_CTRL_HDR_LEN as usize - 8
    }

    /// The serve loop's non-blocking completion pump (Warp-2d).
    pub fn poll_completions(&mut self) {
        self.ctrl.poll_completions();
        self.cursor_settle();
    }

    /// The synchronous request region, to stage the next command in. Refused
    /// while a synchronous chain is outstanding: the device reads a chain's
    /// request only when it processes it, which a stall defers, so staging
    /// over it would have the device run the new bytes as the old command.
    fn req(&mut self, offset: u64) -> Result<u64, Error> {
        if !self.takes_commands() {
            // The stall lever's shot rode this command, which never reaches
            // a submission: spent here, never left for the next one.
            #[cfg(feature = "test-mode")]
            if core::mem::take(&mut self.ctrl.test_stall_late) {
                say!("lictor: stall shot LOST -- its command was refused before staging");
            }
            return Err(Error::Hardware);
        }
        Ok(self.ring_va + offset)
    }

    /// The engine can stage and publish a synchronous command now. A refusal
    /// made on this answer is a KNOWN outcome: nothing reached the device.
    pub fn takes_commands(&self) -> bool {
        !(self.ctrl.refusing() || self.ctrl.sync_pending || self.ctrl.sync2_pending)
    }

    /// Bring-up is over: from here a missed synchronous deadline stalls the
    /// engine instead of waiting out FENCE_ABANDON_MS (GPU-DESIGN 4.5.15).
    pub fn begin_serving(&mut self) {
        self.ctrl.serving = true;
    }

    /// A stall stands on a lane. It ends in a retirement, or for the engine at the
    /// abandonment bound or a waiting takeover's; an abandoned cursor lane waits for
    /// its chain. What a
    /// command met while this holds is no answer from the device.
    pub fn stall_pending(&self) -> bool {
        !self.ctrl.dead
            && !self.cursor.queue.poisoned()
            && (self.ctrl.stalled.is_some() || !self.cursor.queue.idle())
    }

    /// Take the drained fence completions (the server posts each on its
    /// owning seam ctx).
    pub fn take_completions(&mut self) -> alloc::vec::Vec<FenceTag> {
        core::mem::take(&mut self.ctrl.completed)
    }

    /// Take the contexts a late retire vindicated (round-3 F2).
    pub fn take_vindications(&mut self) -> alloc::vec::Vec<FenceVindication> {
        core::mem::take(&mut self.ctrl.vindicated)
    }

    /// The seam contexts a chain here, or a released stream, is known by.
    pub fn seams_named(&self) -> alloc::vec::Vec<u32> {
        let c = &self.ctrl;
        c.fslots.iter().flatten().map(|t| t.ctx_pub)
            .chain((0..FENCED_SLOTS).filter(|&i| c.fslot_poisoned[i]).map(|i| c.fslot_poison_ctx[i]))
            .chain(c.parked.iter().map(|p| p.tag.ctx_pub))
            .chain(c.released.seams())
            .collect()
    }

    /// Whether each take above would return something now (the broker's news).
    pub fn fence_news(&self) -> (bool, bool) {
        (!self.ctrl.completed.is_empty(), !self.ctrl.vindicated.is_empty())
    }

    /// #175, the harness levers -- both scoped to ONE ctx (#178), because
    /// they ship (`default = ["test-mode"]`) on a mode-0666 ctl and
    /// identity cannot separate the prover from an attacker: the in-guest
    /// battery is an ordinary uid-1000 client by design. Scoped, the worst
    /// a client can do is wedge its own ctx, which it could already do.
    ///
    /// `hold` keeps THIS ctx's submitted fences in flight so abandonment is
    /// reachable without racing the drain; `abandon` drives the production
    /// `abandon_matching` -- the same poison path the 30 s deadline drives,
    /// forced rather than shortened, so the test never races a real clock.
    /// `abandoned_total` lets a prover prove its own trigger fired instead
    /// of asserting against an untouched, healthy ctx.
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx(&mut self, ctx_pub: Option<u32>) {
        self.ctrl.hold_ctx = ctx_pub;
        if ctx_pub.is_some() {
            return;
        }
        // Release replays every swallowed retire through the SAME branch
        // `drain` would have taken, so the healing leg exercises the real
        // recovery rather than a test-only shortcut. Which branch depends
        // on whether an abandon intervened: a live tag completes normally,
        // a taken one leaves the slot poisoned and owes a vindication.
        for slot in core::mem::take(&mut self.ctrl.held_retires) {
            let published = self.ctrl.fslot_since[slot];
            match self.ctrl.fslots[slot].take() {
                Some(mut tag) => {
                    self.ctrl.fslot_since[slot] = None;
                    tag.exec_ms = published.map_or(0, elapsed_ms_u32);
                    let resp_va = self.ctrl.flane_va + FRESP_OFF + (slot as u64) * FRESP_STRIDE;
                    let rt = unsafe { r32(resp_va) };
                    // Mirror `drain`'s arm EXACTLY -- including the round-F2
                    // verdict. A replay that composed where the real path
                    // would not is a test lever that proves the wrong thing.
                    tag.ok = rt == VIRTIO_GPU_RESP_OK_NODATA;
                    if !tag.ok {
                        say!(
                            "tapestryd: gpu fenced cmd (fence {}) resp_type={:#x}",
                            tag.fence_id,
                            rt
                        );
                    }
                    self.ctrl.completed.push(tag);
                }
                None if self.ctrl.fslot_poisoned[slot] => {
                    self.ctrl.fslot_poisoned[slot] = false;
                    self.ctrl.vindicated.push(FenceVindication {
                        ctx_pub: self.ctrl.fslot_poison_ctx[slot],
                        comp: slot == COMP_FSLOT,
                        ring_idx: self.ctrl.fslot_poison_ring[slot],
                    });
                }
                None => {}
            }
        }
    }

    /// Which ctx currently holds, if any (round-8 F1). `hold_ctx` is ONE
    /// slot, so "scoped to the caller" bounded the hold's EFFECT without
    /// bounding its STORAGE: a second client's arm silently displaced the
    /// first's and orphaned its deferred retires. The caller uses this to
    /// refuse a displacing arm outright, which keeps at most one ctx held
    /// and makes the departing-holder release always sufficient.
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx_current(&self) -> Option<u32> {
        self.ctrl.hold_ctx
    }

    #[cfg(feature = "test-mode")]
    pub fn test_abandon_ctx(&mut self, ctx_pub: u32) {
        self.ctrl
            .abandon_matching("test-mode abandon", Some(ctx_pub));
    }

    /// Drop a hold whose ctx just died (#178). Without this the scope
    /// survives its subject: `hold_ctx` would keep naming a dead pub_id
    /// and, after a 2^32 `warp_ctx_seq` wrap, could re-attach to an
    /// unrelated ctx. Releasing here also replays whatever that ctx had
    /// deferred, so nothing is stranded.
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx_died(&mut self, ctx_pub: u32) {
        if self.ctrl.hold_ctx == Some(ctx_pub) {
            self.test_hold_ctx(None);
        }
    }

    #[cfg(feature = "test-mode")]
    pub fn test_abandoned_total(&self) -> u32 {
        self.ctrl.abandoned_total
    }

    /// W-4 stall observability (delegate; the slots live on Controlq).
    #[cfg(feature = "test-mode")]
    pub fn fenced_held(&self) -> alloc::vec::Vec<crate::gpu_api::HeldRow> {
        self.ctrl.fenced_held()
    }

    /// The stall lever's shot: the next synchronous command retires and then
    /// reports its deadline missed, whoever sends it -- a client's request, a
    /// seat takeover or the owed-free pass; only the trusted screen's own
    /// commands set it aside (`test_stall_set_aside`). Its outcome is unknown
    /// to its caller exactly as a late retirement leaves it; a command that
    /// never gets that far spends the shot and says so.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_next(&mut self) {
        self.ctrl.test_stall_late = true;
    }

    /// The shot is for a client's command. The trusted screen's own
    /// (`Screen::follow`) take it off the lever while they go and put it
    /// back after, so it rides the command it was armed for.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_set_aside(&mut self) -> bool {
        core::mem::take(&mut self.ctrl.test_stall_late)
    }
    #[cfg(feature = "test-mode")]
    pub fn test_stall_put_back(&mut self, armed: bool) {
        self.ctrl.test_stall_late |= armed;
    }

    /// Spend a shot no command took: its request staged no synchronous one.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_unspent(&mut self) {
        if core::mem::take(&mut self.ctrl.test_stall_late) {
            say!("lictor: stall shot LOST -- its request staged no synchronous command");
        }
    }

    /// The latch lever's shot: a harmless display query whose wait reports
    /// the deadline passed, so the engine stalls with that chain still in
    /// flight, exactly as a slow device leaves it. `hold` withholds the
    /// chain's retirement, so the stall runs on to death.
    #[cfg(feature = "test-mode")]
    pub fn test_latch_now(&mut self, hold: bool) -> bool {
        let stalls = self.ctrl.stalls;
        self.ctrl.test_latch_next = true;
        self.ctrl.test_stall_hold = hold;
        let _ = self.query_display_info();
        self.ctrl.test_latch_next = false;
        // A shot refused by a real stall injected nothing: arming the hold
        // then would withhold that real chain's retirement.
        let stalled = self.ctrl.stalls != stalls;
        if !stalled {
            self.ctrl.test_stall_hold = false;
        }
        stalled
    }

    /// A readback stands ahead of the next synchronous commands, for longer than
    /// their ordinary bound: what a wait does behind one, with no client or host.
    #[cfg(feature = "test-mode")]
    pub fn test_behind_readback(&mut self) {
        self.ctrl.test_behind_since = Some(Instant::now());
        say!("lictor: a readback stands ahead of the takeover (INJECTED by test-latch-dead)");
    }

    /// Let a withheld synchronous retirement through: the completion pump then
    /// revives the engine, the way a device that was only slow does.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_release(&mut self) {
        // Withheld means the hold consumed the entry and nothing else will end the
        // chain. Still armed means the entry has not come: it retires by the ordinary
        // path. Neither (the shot met a real stall and armed nothing) leaves a real
        // chain to its own retirement.
        self.ctrl.test_stall_hold = false;
        if core::mem::take(&mut self.ctrl.test_stall_withheld) {
            self.ctrl.sync_pending = false;
        }
        say!("lictor: gpu synchronous chain retirement released (test-latch-dead)");
    }

    /// Fenced slots currently allocatable. Read-only, and the ONLY thing that
    /// can tell a departed client's slots came back from a client that
    /// silently stranded them: `ctxs` deliberately excludes `retiring`
    /// contexts, so a ctx wedged forever and a ctx that finished cleanly read
    /// identically there -- round-5 F5's trap, one level down. (Round-7 F7:
    /// fenced_held's insertion had stolen this doc AND the cfg gate below,
    /// leaving this fn silently un-gated.)
    #[cfg(feature = "test-mode")]
    pub fn test_fenced_free(&self) -> u32 {
        // The CLIENT pool (C-6): the reserved slot is never a client's, so a
        // compositor readback in flight must not read as a client's slot
        // stranded -- the relative comparisons this feeds would go red on an
        // unrelated surface's present.
        (0..COMP_FSLOT)
            .filter(|&i| {
                self.ctrl.fslots[i].is_none() && !self.ctrl.fslot_poisoned[i] && !self.ctrl.fslot_parked[i]
            })
            .count() as u32
    }

    /// The reserved compositor slot's state (C-6 census): 0 free, 1 busy (a
    /// compositor readback in flight), 2 poisoned (one was abandoned and the
    /// device has not yet proved it finished).
    pub fn comp_slot_state(&self) -> u32 {
        if self.ctrl.fslots[COMP_FSLOT].is_some() || self.ctrl.fslot_parked[COMP_FSLOT] {
            1
        } else if self.ctrl.fslot_poisoned[COMP_FSLOT] {
            2
        } else {
            0
        }
    }

    /// Fenced chains this ctx still has in flight. Exposed because the only
    /// other way to watch a fence land is to READ the fence fd, and that read
    /// PARKS -- so a regression in the per-ctx scoping would hang the prover
    /// and time the boot out, rather than failing with a message. A bounded
    /// poll over this is the same shape as the existing vindication wait.
    /// Un-gated at Warp-3 alongside the ctl promotion: the winsys throttles
    /// on it, so it is production surface now.
    /// A parked chain counts: its owner holds its fence id and its slot (vote 81).
    pub fn ctx_fences_in_flight(&self, ctx_pub: u32) -> u32 {
        let on_device = self.ctrl.fslots.iter().flatten().filter(|t| t.ctx_pub == ctx_pub).count();
        let parked = self.ctrl.parked.iter().filter(|p| p.tag.ctx_pub == ctx_pub).count();
        (on_device + parked) as u32
    }

    /// Does this ctx still own a POISONED slot? A vindication is only
    /// honest once the answer is no (round-4 F1: one ctx may abandon
    /// several chains, and one late retire proves nothing about the rest).
    pub fn ctx_has_poisoned_slot(&self, ctx_pub: u32) -> bool {
        (0..FENCED_SLOTS)
            .any(|i| self.ctrl.fslot_poisoned[i] && self.ctrl.fslot_poison_ctx[i] == ctx_pub)
    }

    /// Chains on the device. The seat's takeover lines count these: a parked
    /// chain is not ahead of anything the seat submits.
    pub fn fenced_in_flight(&self) -> u32 {
        self.ctrl.fenced_in_flight()
    }

    /// Chains whose completion is still owed, parked ones included: what the
    /// compositor keeps pumping for, since only a pump publishes a parked chain.
    pub fn fenced_outstanding(&self) -> u32 {
        self.ctrl.fenced_in_flight() + self.ctrl.parked.len() as u32
    }

    /// The device holds a takeover up while its engine lives: the cursor lane stalled
    /// behind its chain (vote 79), or, with the lane idle, the control queue (stalled
    /// behind a chain, or a command not yet retired; vote 71). A takeover waiting on
    /// either is renewed. The control queue's stall ends in a retirement or, at
    /// FENCE_ABANDON_MS, a dead engine; the lane's in a retirement or, at the same
    /// bound, its abandonment, which ends the wait. An abandoned or failed lane holds
    /// the takeover past anything the control queue does, so nothing is renewed then.
    ///
    /// Two waits can run in series, the lane's and then the queue's or the other way
    /// round, each bounded from its own stall, so both are bounded from the chord too
    /// (`bound_takeover`, vote 80): every chord ends inside the kernel's limit.
    pub fn takeover_waiting(&self) -> bool {
        !self.ctrl.dead
            && (self.cursor_stalled()
                || (self.cursor.queue.idle()
                    && (self.ctrl.stalled.is_some() || self.ctrl.sync_pending || self.ctrl.sync2_pending)))
    }

    /// The broker enables this after boot probes, then releases imported DMA
    /// only for IDs returned here. A deferred unref never publishes retirement.
    pub fn enable_retirement_journal(&mut self) { self.collect_retirements = true; }
    pub fn take_retired_resources(&mut self) -> alloc::vec::Vec<u32> {
        core::mem::take(&mut self.retired_resources)
    }

    /// The chord of the takeover now waiting on the device, set by the seat around the one
    /// reap that follows a STATUS reading QUIESCING and cleared after it. A stall still
    /// standing TAKEOVER_BOUND_MS after it ends as its own bound would end it: the engine
    /// dies, or the cursor lane is abandoned.
    pub fn bound_takeover(&mut self, chord: Option<Instant>) {
        self.ctrl.takeover_from = chord;
    }

    /// Set by the seat from each STATUS it reads: held from the chord until the seat
    /// is NORMAL again, so the client chains parked meanwhile go only after the
    /// restore. The takeover's synchronous chains are fenced on the device's timeline
    /// (`stamp_sync`), so what a client put on that timeline before the chord has
    /// retired once the takeover is up; with this, nothing of a client's joins it until
    /// the seat returns.
    pub fn hold_parked(&mut self, hold: bool) {
        self.ctrl.parked_held = hold;
    }

    /// What trusted takeover asks of the device. A fenced chain need not have
    /// retired, in flight or poisoned: `Objects::valid_id` refuses a trusted id on
    /// every named route, the trusted image is never attached to a context, and only
    /// the broker binds scanouts (TRUSTED-PATH, vote 50). Waiting for it would let a
    /// client whose chain never retires deny the SAK. The cursor queue is another
    /// matter, since a late cursor chain could put a plane over the trusted scene.
    pub fn takeover_clear(&self) -> bool {
        self.cursor.queue.idle() && self.synchronous_clear()
    }

    /// What stands between a retirement of `object` and the device: only the
    /// chains that can reach it, plus the synchronous work every object waits
    /// for. `holds` is the ledger's context-to-resource relation. A cursor
    /// chain touches only a cursor plane, so it holds nothing here.
    pub fn retirement_hold(&self, object: Retired, holds: impl Fn(u32, u32) -> bool) -> Hold {
        // A parked chain reaches its objects the moment it publishes.
        self.ctrl.hold(object, holds, true)
    }

    /// What each poisoned chain can reach (`OwedReach::of`).
    pub fn poisoned_reach(&self) -> alloc::vec::Vec<ChainReach> {
        let c = &self.ctrl;
        (0..FENCED_SLOTS).filter(|&i| c.fslot_poisoned[i]).map(|i| c.fslot_reach[i]).collect()
    }

    /// Set what a new chain may not go to the device past. The broker sets it
    /// before every completion pump, the only place a parked chain publishes.
    pub fn set_owed_reach(&mut self, reach: crate::gpu_api::OwedReach) {
        self.ctrl.owed_reach = reach;
    }

    /// All that rebinding a normal scanout needs. A late cursor chain can touch
    /// only a cursor plane, and a busy cursor queue keeps every later takeover
    /// out. A fenced chain could equally have been running with that frame on the
    /// glass before the episode, so rebinding adds nothing for it to reach.
    pub fn synchronous_clear(&self) -> bool {
        !self.ctrl.dead && !self.ctrl.sync_pending && !self.ctrl.sync2_pending
    }

    /// Disable every advertised output before selecting trusted scanout 0.
    /// Not part of the normal broker's request vocabulary. Every cursor plane
    /// is hidden with proven queue retirement before any trusted pixels appear.
    /// A new backend must prove exclusion of its own overlays/writeback planes.
    pub fn exclude_all_outputs(&mut self) -> Result<(), Error> {
        if !self.takeover_clear() { return Err(Error::Hardware); }
        let (cfg, len) = self.pci.region(PciRegion::Device).ok_or(Error::Hardware)?;
        if len < 12 { return Err(Error::Hardware); }
        let outputs = unsafe { r32(cfg + 8) };
        if outputs == 0 || outputs > 16 { return Err(Error::Hardware); }
        for output in 0..outputs {
            self.cursor_hide_output(output)?;
            let req = self.req(REQ_OFF)?;
            unsafe {
                write_ctrl_hdr(req, VIRTIO_GPU_CMD_SET_SCANOUT);
                write_rect(req + 24, 0, 0, 0, 0);
                w32(req + 40, output);
                w32(req + 44, 0);
            }
            self.ctrl.step("TRUSTED_EXCLUDE_OUTPUT", GPU_CTRL_HDR_LEN + 24,
                GPU_CTRL_HDR_LEN, VIRTIO_GPU_RESP_OK_NODATA)?;
        }
        Ok(())
    }

    pub fn engine_dead(&self) -> bool {
        self.ctrl.dead
    }

    /// What the serve loop polls for the device's interrupt; the pump takes the ticket
    /// (`service_completions`). None once the engine is dead: nothing takes one then, and
    /// a ticket nobody takes would keep the poll from ever sleeping.
    pub fn irq_fd(&self) -> Option<i32> {
        (!self.ctrl.dead).then(|| self.ctrl.irq.as_raw_fd())
    }

    /// A lane stands behind a chain that missed its deadline, and a clock bounds it.
    pub fn lane_stalled(&self) -> bool {
        !self.ctrl.dead && (self.ctrl.stalled.is_some() || self.cursor_stalled())
    }

    /// A parked chain is published by a pump and by nothing else, and what it waited for
    /// may have been drained by a synchronous command's wait since the last one.
    pub fn chains_parked(&self) -> bool {
        !self.ctrl.parked.is_empty()
    }

    /// Frees owed to a device that can still take them, or freed and not yet handed
    /// back (`take_retired_resources`).
    pub fn owes_frees(&self) -> bool {
        (!self.ctrl.dead && !self.owed_frees.is_empty()) || !self.retired_resources.is_empty()
    }

    /// Host rings kept for a program that maps them. Nothing tells when it lets go.
    pub fn rings_parked(&self) -> bool {
        !self.hostmem_parked.is_empty()
    }

    pub fn engine(&self) -> crate::gpu_api::Engine {
        if self.ctrl.dead {
            crate::gpu_api::Engine::Dead
        } else if self.ctrl.stalled.is_some() {
            crate::gpu_api::Engine::Stalled
        } else {
            crate::gpu_api::Engine::Live
        }
    }

    /// Stalls begun so far: compared across one command, a change means that
    /// command's outcome is unknown (GPU-DESIGN 4.5.15).
    pub fn stalls(&self) -> u32 {
        self.ctrl.stalls
    }

    /// Display events taken so far (wrapping). A change means the host's
    /// preferred rect or its EDID may have changed since it was last asked.
    pub fn display_events(&self) -> u32 {
        self.ctrl.display_events
    }
}

impl Drop for Gpu {
    fn drop(&mut self) {
        // Run before Controlq's endpoint and DMA field destructors. A PCI
        // endpoint retains the function independently of the parent handle.
        if let Some((common, _)) = self.pci.region(PciRegion::Common) {
            unsafe { w8(common + CCFG_DEVICE_STATUS, 0); }
            dsb_sy();
        }
    }
}
