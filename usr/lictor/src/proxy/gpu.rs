//! Normal compositor GPU facade. Every device operation crosses the bounded
//! broker; this module cannot claim PCI functions, touch BARs or submit queues.
use alloc::vec::Vec;
use core::cell::RefCell;
use libdriver::Error;
use libthyla_rs::{t_weft_share, t_weft_unshare};
use super::hostmem::Rings;
use crate::{rpc_client::Client, gpu_api::{Info, First, Stats, Frees, TextureUse, Request, BufferRef, RingInfo}, wire::Wire};
pub use crate::gpu_api::{FenceTag, FenceVindication, FencedErr, Engine, FailureCause, failure_cause, Unmade, unmade};
pub use super::hostmem::{HostMap, HostObject};
pub const PAGE_SIZE: u64 = 4096;
pub const RING_DMA_SIZE: usize = 8192;
pub const FENCED_SLOTS: usize = 16;
pub const COMP_FSLOT: usize = FENCED_SLOTS - 1;
pub const FLANE_DMA_SIZE: usize = FENCED_SLOTS * 0x9000 + 4096;
pub const BLOB_FLAG_MAPPABLE: u32 = 1;
pub const BLOB_FLAG_SHAREABLE: u32 = 2;
pub const VIRTIO_GPU_FORMAT_B8G8R8A8_UNORM: u32 = 1;
pub const VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM: u32 = 2;
pub fn dsb_sy() { unsafe { core::arch::asm!("dsb sy", options(nostack, preserves_flags)); } }
pub fn prewarm(va: u64, size: usize) {
    for off in (0..size).step_by(4096) { unsafe { core::ptr::write_volatile((va + off as u64) as *mut u8, 0); } }
}
pub struct Gpu {
    client: RefCell<Client>,
    /// Connected at the first host object: a device without them has no use for it.
    rings: Option<Rings>,
    pub width: u32,
    pub height: u32,
    pub virgl: bool,
    pub edid: bool,
    pub edid_mm: Option<(u32, u32)>,
    pub ctxinit: bool,
    pub blob: bool,
    pub cmd_seq: u64,
    pub last_scanout_seq: u64,
    pub last_unref_seq: u64,
    pub condemned_lost: u32,
    pub engine: Engine,
    pub stalls: u32,
    /// The last reply's count as its request began (`Stats::stalls_begun`).
    pub stalls_begun: u32,
    /// The last reply's count of restores that ended blank (`Stats::restores_blank`).
    pub restores_blank: u32,
    /// A restore left the output blank and no scanout command has been accepted
    /// since: the compositor's next bind is a rebind, not a late one.
    pub restore_blanked: bool,
    /// What the device scans is not known from when a scanout command was
    /// sent and not answered -- it may still be executed (GPU-DESIGN 4.5.15)
    /// -- until one is accepted: the device takes its commands in order, so
    /// an accepted one is the last word. Kept here, where every scanout
    /// command passes, by the test the broker parks a resource by.
    pub scanout_unsettled: bool,
    /// The last command to turn the display off was not accepted, and no scanout command
    /// has been since: what it was to end may still be shown
    /// (`gpu_api::scanout_off_owed_after`).
    pub scanout_off_owed: bool,
    pub num_capsets: u32,
    pub capset_blob: alloc::vec::Vec<u8>,
    pub capset_id: u32,
    pub capset_ver: u32,
    pub venus_capset_blob: alloc::vec::Vec<u8>,
    /// Where this compositor starts its ids (`First`).
    pub first: First,
    #[cfg(feature = "test-mode")]
    test_shot_at_unref: bool,
}
impl Gpu {
    pub fn probe(_bar: u64, _ring: u64, _flane: u64, _blob_probe: u64) -> Result<Self, Error> {
        let mut client = Client::connect()?;
        let info: Info = client.call(Request::Info).map_err(|e| { let _ = libthyla_rs::t_putstr(&alloc::format!("lictor client: Info {:?}\n", e)); e })?;
        let stats = client.stats();
        Ok(Self { client: RefCell::new(client), rings: None,
            width: info.width,
            height: info.height,
            virgl: info.virgl,
            edid: info.edid,
            edid_mm: info.edid_mm,
            ctxinit: info.ctxinit,
            blob: info.blob,
            cmd_seq: info.cmd_seq,
            last_scanout_seq: info.last_scanout_seq,
            last_unref_seq: info.last_unref_seq,
            condemned_lost: info.condemned_lost,
            engine: stats.engine,
            stalls: stats.stalls,
            stalls_begun: stats.stalls_begun,
            restores_blank: stats.restores_blank,
            restore_blanked: false,
            scanout_unsettled: false,
            scanout_off_owed: false,
            num_capsets: info.num_capsets,
            capset_blob: info.capset_blob,
            capset_id: info.capset_id,
            capset_ver: info.capset_ver,
            venus_capset_blob: info.venus_capset_blob,
            first: info.first,
            #[cfg(feature = "test-mode")]
            test_shot_at_unref: false,
        })
    }
    /// Adopts the reply's Stats on an error too: a failed step is read
    /// against the engine state it left (`gpu_api::failure_cause`).
    fn invoke<R: Wire>(&mut self, request: Request) -> Result<R, Error> {
        let result = self.client.borrow_mut().call(request);
        let stats = self.client.borrow().stats();
        self.adopt(stats); result
    }
    fn query<R: Wire>(&self, request: Request) -> Result<R, Error> {
        self.client.borrow_mut().call(request)
    }
    /// The broker's Stats as they stand: an invocation read for its reply's
    /// Stats alone. A client that asks only on news can hold a reply from
    /// before a stall the news has not yet told it of.
    pub fn refresh(&mut self) -> Result<(), Error> { self.invoke::<Info>(Request::Info).map(|_| ()) }
    fn adopt(&mut self, s: Stats) {
        self.cmd_seq = s.cmd_seq; self.last_scanout_seq = s.last_scanout_seq;
        self.last_unref_seq = s.last_unref_seq; self.condemned_lost = s.condemned_lost;
        self.engine = s.engine; self.stalls = s.stalls; self.stalls_begun = s.stalls_begun;
        self.restore_blanked |= s.restores_blank != self.restores_blank;
        self.scanout_unsettled = crate::gpu_api::scanout_unsettled_by_restore(
            self.scanout_unsettled, self.restores_blank, s.restores_blank);
        self.restores_blank = s.restores_blank;
    }
    /// A scanout command's verdict, read against its own request's span
    /// (`gpu_api::scanout_unsettled_after`): a stall the broker met between
    /// two requests (its owed-free pass's, its own screen's) staged none of it.
    fn scanout_answered(&mut self, resource_id: u32, accepted: bool) {
        self.scanout_unsettled = crate::gpu_api::scanout_unsettled_after(
            self.scanout_unsettled, accepted, self.stalls_begun, self.stalls);
        self.scanout_off_owed = crate::gpu_api::scanout_off_owed_after(
            self.scanout_off_owed, accepted, resource_id == 0);
        if accepted { self.restore_blanked = false; }
    }
    /// The broker's count of display events as of its last reply of any kind:
    /// a query's reply carries the count as an invocation's does, and no copy
    /// of it is kept here to go stale between invocations.
    pub fn display_events(&self) -> u32 { self.client.borrow().stats().display_events }
    pub fn sync_stream_max() -> usize { 0x500 - 32 }
    pub fn seat_state(&self) -> Result<(u64, u32), Error> { self.query(Request::SeatState) }
    /// The client has latched failed: every later call answers Err(Hardware) at
    /// once, without reaching the broker.
    pub fn client_failed(&self) -> bool { self.client.borrow().failed() }
    /// Share a whole kernel object and select its logical subrange. No caller
    /// physical addresses are transmitted, including for scattered backings.
    pub fn attach_backing(&mut self, resource_id: u32, va: u64, size: u64,
                          offset: u64, length: u64) -> Result<(), Error> {
        let share = unsafe { t_weft_share(va, size) };
        if share <= 0 { return Err(Error::Hardware); }
        let result = self.invoke(Request::AttachBacking { resource_id,
            backing: BufferRef { share: share as u64, offset, length } });
        unsafe { t_weft_unshare(share as u64); }
        result?
    }
    pub fn create_ring_blob(&mut self, resource_id: u32, va: u64, len: u32) -> Result<(), Error> {
        let share = unsafe { t_weft_share(va, len as u64) };
        if share <= 0 { return Err(Error::Hardware); }
        let result = self.invoke(Request::CreateRingBlob { resource_id, len,
            backing: BufferRef { share: share as u64, offset: 0, length: len as u64 } });
        unsafe { t_weft_unshare(share as u64); }
        result?
    }
    /// A host object, cleared. `len` is rounded up to whole pages. `Later`: nothing was
    /// sent, because the device has yet to let go of what the context gave back, or a
    /// chain of the context's is parked that a create naming `blob_id` must not pass.
    pub fn mint_host3d_ring(&mut self, res_id: u32, ctx_id: u32, len: u32, blob_id: u64) -> Result<HostObject, Error> {
        let info: Result<RingInfo, Error> = self.invoke(Request::MintHost3dRing { res_id, ctx_id, len, blob_id })?;
        let info = info?;
        let object = HostObject { res_id: info.res_id, size: info.size, soiled: info.soiled };
        match self.map_host3d_ring(&object) {
            Ok(mut map) => { map.clear(); Ok(object) }
            // Not cleared, so not given out.
            Err(e) => { self.retire_host3d_ring(object); Err(e) }
        }
    }
    /// The object's memory, for as long as the answer lives.
    pub fn map_host3d_ring(&mut self, object: &HostObject) -> Result<HostMap, Error> {
        if self.rings.is_none() { self.rings = Some(Rings::connect()?); }
        self.rings.as_ref().ok_or(Error::Hardware)?.map(object)
    }
    /// A share of the object for the Rweft of the one client that maps it. The
    /// broker takes an unclaimed one back at the retire.
    pub fn share_host3d_ring(&mut self, object: &HostObject) -> Result<u64, Error> {
        self.invoke(Request::ShareHost3dRing { resource_id: object.res_id })?
    }
    /// Gives the object back: at once, or once no chain can reach it and the last
    /// program has let go of it. The broker keeps the debt; it is not asked again.
    pub fn retire_host3d_ring(&mut self, object: HostObject) {
        let retired: Result<Result<(), Error>, Error> =
            self.invoke(Request::RetireHost3dRing { resource_id: object.res_id });
        if retired.and_then(|r| r).is_err() {
            let _ = libthyla_rs::t_putstr(&alloc::format!(
                "lictor client: host object {} not given back\n", object.res_id));
        }
    }
    #[cfg(feature = "test-mode")]
    pub fn pair_protocol_selftest(&mut self) -> () {
        self.invoke(Request::PairProtocolSelftest).unwrap_or(())
    }
    pub fn query_edid(&mut self) -> Result<Option<(u32, u32)>, Error> {
        self.invoke(Request::QueryEdid).unwrap_or(Err(Error::Hardware))
    }
    pub fn query_display_info(&mut self) -> Result<Option<(u32, u32)>, Error> {
        self.invoke(Request::QueryDisplayInfo).unwrap_or(Err(Error::Hardware))
    }
    pub fn resource_create_2d(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        self.invoke(Request::ResourceCreate2d { resource_id, w, h }).unwrap_or(Err(Error::Hardware))
    }
    pub fn detach_backing(&mut self, resource_id: u32) -> Result<(), Error> {
        self.invoke(Request::DetachBacking { resource_id }).unwrap_or(Err(Error::Hardware))
    }
    pub fn resource_unref(&mut self, resource_id: u32) -> Result<(), Error> {
        #[cfg(feature = "test-mode")]
        if core::mem::take(&mut self.test_shot_at_unref) && !self.test_stall_shot() {
            let _ = libthyla_rs::t_putstr("lictor client: stall shot at a free REFUSED by the broker\n");
        }
        self.invoke(Request::ResourceUnref { resource_id }).unwrap_or(Err(Error::Hardware))
    }
    pub fn condemn(&mut self, res_id: u32) -> () {
        self.invoke(Request::Condemn { res_id }).unwrap_or(())
    }
    pub fn arm_scanout_disable_refusal(&mut self) -> () {
        self.invoke(Request::ArmScanoutDisableRefusal).unwrap_or(())
    }
    pub fn take_injected_refusal(&mut self) -> bool {
        self.invoke(Request::TakeInjectedRefusal).unwrap_or(false)
    }
    pub fn condemned_count(&self) -> usize {
        self.query(Request::CondemnedCount).unwrap_or(usize::MAX)
    }
    pub fn create_host3d_blob(&mut self, resource_id: u32, ctx_id: u32, blob_flags: u32, len: u32, blob_id: u64) -> Result<(), Error> {
        self.invoke(Request::CreateHost3dBlob { resource_id, ctx_id, blob_flags, len, blob_id }).unwrap_or(Err(Error::Hardware))
    }
    pub fn hostmem_park_count(&self) -> u64 {
        self.query(Request::HostmemParkCount).unwrap_or(u64::MAX)
    }
    pub fn hostmem_reap_count(&self) -> u64 {
        self.query(Request::HostmemReapCount).unwrap_or(u64::MAX)
    }
    pub fn ctx_create(&mut self, ctx_id: u32, debug_name: &[u8]) -> Result<(), Error> {
        self.invoke(Request::CtxCreate { ctx_id, debug_name: debug_name.to_vec() }).unwrap_or(Err(Error::Hardware))
    }
    pub fn ctx_create_venus(&mut self, ctx_id: u32, payer: u64) -> Result<(), Error> {
        self.invoke(Request::CtxCreateVenus { ctx_id, payer }).unwrap_or(Err(Error::Hardware))
    }
    pub fn ctx_create_capset(&mut self, ctx_id: u32, capset_id: u32, debug_name: &[u8]) -> Result<(), Error> {
        self.invoke(Request::CtxCreateCapset { ctx_id, capset_id, debug_name: debug_name.to_vec() }).unwrap_or(Err(Error::Hardware))
    }
    pub fn ctx_destroy(&mut self, ctx_id: u32) -> Result<(), Error> {
        self.invoke(Request::CtxDestroy { ctx_id }).unwrap_or(Err(Error::Hardware))
    }
    pub fn ctx_attach_resource(&mut self, ctx_id: u32, resource_id: u32) -> Result<(), Error> {
        self.invoke(Request::CtxAttachResource { ctx_id, resource_id }).unwrap_or(Err(Error::Hardware))
    }
    pub fn ctx_detach_resource(&mut self, ctx_id: u32, resource_id: u32) -> Result<(), Error> {
        self.invoke(Request::CtxDetachResource { ctx_id, resource_id }).unwrap_or(Err(Error::Hardware))
    }
    /// `payer`: who answers for the host memory (`texture::payer`), 0 for the
    /// compositor's own. `TooManyResources`: that program, or all, has its share;
    /// `Later`: it has, with what it gave back and the device still keeps. Nothing was made.
    #[allow(clippy::too_many_arguments)]
    pub fn resource_create_3d(&mut self, payer: u64, resource_id: u32, target: u32, format: u32, bind: u32, width: u32, height: u32, depth: u32, array_size: u32, last_level: u32, nr_samples: u32, flags: u32) -> Result<(), Error> {
        self.invoke(Request::ResourceCreate3d { resource_id, target, format, bind, width, height, depth, array_size, last_level, nr_samples, flags, payer }).unwrap_or_else(Err)
    }
    /// What `resource_create_3d` would say of the room for this shape, asked before a
    /// backing is made for it.
    #[allow(clippy::too_many_arguments)]
    pub fn texture_room(&self, payer: u64, target: u32, format: u32, width: u32, height: u32, depth: u32, array_size: u32, last_level: u32, nr_samples: u32) -> Result<(), Error> {
        self.query(Request::TextureRoom { target, format, width, height, depth, array_size, last_level, nr_samples, payer }).unwrap_or_else(Err)
    }
    pub fn set_scanout(&mut self, resource_id: u32, w: u32, h: u32) -> Result<(), Error> {
        let r: Result<(), Error> = self.invoke(Request::SetScanout { resource_id, w, h }).unwrap_or(Err(Error::Hardware));
        self.scanout_answered(resource_id, r.is_ok());
        r
    }
    /// The trusted screen types by the layout of this word from here on, once it has read it.
    pub fn keymap(&mut self, word: &str) -> Result<(), Error> {
        self.invoke(Request::Keymap { word: word.into() })
    }
    pub fn cursor(&mut self, shape: u8, scale: u16, x: u32, y: u32, visible: bool) -> Result<(), Error> {
        self.invoke(Request::Cursor { shape, scale, x, y, visible }).unwrap_or(Err(Error::Hardware))
    }
    pub fn set_scanout_blob(&mut self, resource_id: u32, w: u32, h: u32, format: u32, stride: u32) -> Result<(), Error> {
        let r: Result<(), Error> = self.invoke(Request::SetScanoutBlob { resource_id, w, h, format, stride }).unwrap_or(Err(Error::Hardware));
        self.scanout_answered(resource_id, r.is_ok());
        r
    }
    pub fn set_scanout_blob_then_flush(&mut self, resource_id: u32, w: u32, h: u32, format: u32, stride: u32) -> Result<(), Error> {
        let r: Result<(), Error> = self.invoke(Request::SetScanoutBlobThenFlush { resource_id, w, h, format, stride }).unwrap_or(Err(Error::Hardware));
        self.scanout_answered(resource_id, r.is_ok());
        r
    }
    /// Refused as `mint_host3d_ring` is.
    pub fn create_presentable(&mut self, res_id: u32, ctx_id: u32, len: u32, blob_id: u64) -> Result<(), Error> {
        self.invoke(Request::CreatePresentable { res_id, ctx_id, len, blob_id }).unwrap_or_else(Err)
    }
    pub fn transfer(&mut self, resource_id: u32, offset: u64, x: u32, y: u32, w: u32, h: u32) -> Result<(), Error> {
        self.invoke(Request::Transfer { resource_id, offset, x, y, w, h }).unwrap_or(Err(Error::Hardware))
    }
    pub fn flush(&mut self, resource_id: u32, x: u32, y: u32, w: u32, h: u32) -> Result<(), Error> {
        self.invoke(Request::Flush { resource_id, x, y, w, h }).unwrap_or(Err(Error::Hardware))
    }
    pub fn transfer_then_flush(&mut self, resource_id: u32, offset: u64, x: u32, y: u32, w: u32, h: u32) -> Result<(), Error> {
        self.invoke(Request::TransferThenFlush { resource_id, offset, x, y, w, h }).unwrap_or(Err(Error::Hardware))
    }
    pub fn submit_3d(&mut self, ctx_id: u32, ctx_pub: u32, stream: &[u8], ring_idx: u8) -> Result<u64, FencedErr> {
        self.invoke(Request::Submit3d { ctx_id, ctx_pub, stream: stream.to_vec(), ring_idx }).unwrap_or(Err(FencedErr::Dead))
    }
    pub fn submit_3d_sync(&mut self, ctx_id: u32, stream: &[u8]) -> Result<(), Error> {
        self.invoke(Request::Submit3dSync { ctx_id, stream: stream.to_vec() }).unwrap_or(Err(Error::Hardware))
    }
    pub fn transfer_to_3d_sync(&mut self, ctx_id: u32, res_id: u32, w: u32, h: u32, stride: u32) -> Result<(), Error> {
        self.invoke(Request::TransferTo3dSync { ctx_id, res_id, w, h, stride }).unwrap_or(Err(Error::Hardware))
    }
    pub fn transfer_to_3d_box_sync(&mut self, ctx_id: u32, res_id: u32, x: u32, y: u32, w: u32, h: u32, offset: u64, stride: u32) -> Result<(), Error> {
        self.invoke(Request::TransferTo3dBoxSync { ctx_id, res_id, x, y, w, h, offset, stride }).unwrap_or(Err(Error::Hardware))
    }
    pub fn transfer_3d(&mut self, to_host: bool, ctx_id: u32, ctx_pub: u32, res_id: u32, level: u32, x: u32, y: u32, z: u32, w: u32, h: u32, d: u32, offset: u64, stride: u32, layer_stride: u32) -> Result<u64, FencedErr> {
        self.invoke(Request::Transfer3d { to_host, ctx_id, ctx_pub, res_id, level, x, y, z, w, h, d, offset, stride, layer_stride }).unwrap_or(Err(FencedErr::Dead))
    }
    pub fn transfer_from_3d_comp(&mut self, ctx_id: u32, ctx_pub: u32, res_id: u32, w: u32, h: u32, stride: u32) -> Result<u64, FencedErr> {
        self.invoke(Request::TransferFrom3dComp { ctx_id, ctx_pub, res_id, w, h, stride }).unwrap_or(Err(FencedErr::Dead))
    }
    pub fn transfer_from_3d_sync(&mut self, ctx_id: u32, res_id: u32, w: u32, h: u32, stride: u32) -> Result<(), Error> {
        self.invoke(Request::TransferFrom3dSync { ctx_id, res_id, w, h, stride }).unwrap_or(Err(Error::Hardware))
    }
    pub fn transfer_from_3d_box_sync(&mut self, ctx_id: u32, res_id: u32, x: u32, y: u32, w: u32, h: u32, offset: u64, stride: u32) -> Result<(), Error> {
        self.invoke(Request::TransferFrom3dBoxSync { ctx_id, res_id, x, y, w, h, offset, stride }).unwrap_or(Err(Error::Hardware))
    }
    pub fn take_completions(&mut self) -> Vec<FenceTag> {
        self.invoke(Request::TakeCompletions).unwrap_or(Vec::new())
    }
    pub fn take_vindications(&mut self) -> Vec<FenceVindication> {
        self.invoke(Request::TakeVindications).unwrap_or(Vec::new())
    }
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx(&mut self, ctx_pub: Option<u32>) -> () {
        self.invoke(Request::TestHoldCtx { ctx_pub }).unwrap_or(())
    }
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx_current(&self) -> Option<u32> {
        self.query(Request::TestHoldCtxCurrent).unwrap_or(None)
    }
    #[cfg(feature = "test-mode")]
    pub fn test_abandon_ctx(&mut self, ctx_pub: u32) -> () {
        self.invoke(Request::TestAbandonCtx { ctx_pub }).unwrap_or(())
    }
    #[cfg(feature = "test-mode")]
    pub fn test_hold_ctx_died(&mut self, ctx_pub: u32) -> () {
        self.invoke(Request::TestHoldCtxDied { ctx_pub }).unwrap_or(())
    }
    #[cfg(feature = "test-mode")]
    pub fn test_arm_latch(&mut self) -> bool {
        self.invoke::<()>(Request::TestArmLatch).is_ok()
    }
    #[cfg(feature = "test-mode")]
    pub fn test_arm_chained(&mut self) -> bool {
        self.invoke::<()>(Request::TestArmChained).is_ok()
    }
    #[cfg(feature = "test-mode")]
    pub fn test_arm_restore(&mut self) -> bool {
        self.invoke::<()>(Request::TestArmRestore).is_ok()
    }
    /// The engine stalls now, for `ms`.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_for(&mut self, ms: u32) -> bool {
        self.invoke::<()>(Request::TestStallFor { ms }).is_ok()
    }
    /// Lose the transport, then make one call over it, so the client latches
    /// through its own transport-error path. True once it has.
    #[cfg(feature = "test-mode")]
    pub fn test_sever(&mut self) -> bool {
        self.client.borrow_mut().test_sever();
        self.refresh().is_err() && self.client_failed()
    }
    /// The shot rides this connection's next request, whatever it is.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_shot(&mut self) -> bool {
        self.invoke::<()>(Request::TestStallShot).is_ok()
    }
    /// For a bounded time the broker's owed-free pass passes over the frees
    /// a stream on device context `ctx_id` can reach (`on`), or no longer.
    #[cfg(feature = "test-mode")]
    pub fn test_owed_defer(&mut self, ctx_id: u32, on: bool) -> bool {
        self.invoke(Request::TestOwedDefer { ctx_id, on }).unwrap_or(false)
    }
    /// One stall shot on the broker's owed-free pass: its next command for
    /// `resource_id`'s free, if the free is owed and repeated soon enough.
    #[cfg(feature = "test-mode")]
    pub fn test_owed_stall(&mut self, resource_id: u32) -> bool {
        self.invoke(Request::TestOwedStall { resource_id }).unwrap_or(false)
    }
    /// Aim a stall shot at the next resource free this client sends.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_at_next_unref(&mut self) { self.test_shot_at_unref = true; }
    /// Disarm an aim no free took; true when one was left.
    #[cfg(feature = "test-mode")]
    pub fn test_stall_unref_unspent(&mut self) -> bool { core::mem::take(&mut self.test_shot_at_unref) }
    #[cfg(feature = "test-mode")]
    pub fn test_abandoned_total(&self) -> u32 {
        self.query(Request::TestAbandonedTotal).unwrap_or(u32::MAX)
    }
    #[cfg(feature = "test-mode")]
    pub fn fenced_held(&self) -> Vec<crate::gpu_api::HeldRow> {
        self.query(Request::FencedHeld).unwrap_or(Vec::new())
    }
    #[cfg(feature = "test-mode")]
    pub fn test_fenced_free(&self) -> u32 {
        self.query(Request::TestFencedFree).unwrap_or(u32::MAX)
    }
    pub fn comp_slot_state(&self) -> u32 {
        self.query(Request::CompSlotState).unwrap_or(2)
    }
    pub fn ctx_fences_in_flight(&self, ctx_pub: u32) -> u32 {
        self.query(Request::CtxFencesInFlight { ctx_pub }).unwrap_or(u32::MAX)
    }
    pub fn ctx_has_poisoned_slot(&self, ctx_pub: u32) -> bool {
        self.query(Request::CtxHasPoisonedSlot { ctx_pub }).unwrap_or(true)
    }
    /// The host memory of textures; an unanswered query reads `all` u64::MAX.
    pub fn texture_use(&self) -> TextureUse {
        self.query(Request::TextureUse).unwrap_or(TextureUse { all: u64::MAX, ..TextureUse::default() })
    }
    /// The broker's owed frees; an unanswered query reads `owed` u32::MAX.
    pub fn frees_owed(&self) -> Frees {
        self.query(Request::FreesOwed).unwrap_or(Frees { owed: u32::MAX, ..Frees::default() })
    }
}
