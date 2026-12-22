//! Host objects as the compositor holds them: a name and a size. The broker
//! keeps the one lasting mapping; the compositor maps an object only while it
//! writes or reads it, so an object costs it no handle and no fid.
use libdriver::Error;
use libthyla_rs::{t_close, t_open, t_weft_map, T_OREAD};
/// A host3d ring or device-memory blob. Its retire consumes it. `soiled`: it came
/// with a test broker's pattern in it (`gpu_api::RingInfo`).
pub struct HostObject { pub res_id: u32, pub size: u64, pub soiled: bool }
/// The broker's `rings/`, on one connection for the compositor's life.
pub struct Rings { root: i64 }
impl Rings {
    pub fn connect() -> Result<Self, Error> { crate::rpc_client::root().map(|root| Self { root }) }
    pub fn map(&self, object: &HostObject) -> Result<HostMap, Error> {
        let name = alloc::format!("rings/{}", object.res_id);
        let fd = unsafe { t_open(self.root, name.as_ptr(), name.len(), T_OREAD) };
        if fd < 0 { return Err(Error::Hardware); }
        // Owned from here: a refused map closes the file.
        let mut map = HostMap { fd, va: 0, size: object.size };
        let va = unsafe { t_weft_map(fd as u64, 0) };
        if va <= 0 { return Err(Error::Hardware); }
        map.va = va as u64;
        Ok(map)
    }
}
impl Drop for Rings { fn drop(&mut self) { unsafe { t_close(self.root); } } }
/// A host object mapped here. The mapping lasts as long as its file is open:
/// the kernel unmaps a map-only share when the program that mapped it closes
/// the file (weft.h), so the two end together, at the drop.
pub struct HostMap { fd: i64, va: u64, size: u64 }
impl HostMap {
    pub fn va(&self) -> u64 { self.va }
    pub fn size(&self) -> u64 { self.size }
    /// Nothing says the host cleared the memory it put behind the object.
    pub fn clear(&mut self) {
        unsafe { core::ptr::write_bytes(self.va as *mut u8, 0, self.size as usize) };
    }
}
impl Drop for HostMap { fn drop(&mut self) { unsafe { t_close(self.fd); } } }
