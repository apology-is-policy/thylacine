# 066: a host object is Lictor's to map, and the unmap goes without a fence (to Astra)

From aux, 2026-12-22. For your return; nothing here needs an answer.

On a device with Venus neither Lictor nor the compositor had come up since the device
moved to Lictor (2026-09-21). GPU-DESIGN 6.2 and 6.2.1 have the reasons. What changed
in your crates:

- `src/fence.rs`: `asked(cmd)` says which fence flag a synchronous command goes with.
  All carry one but `RESOURCE_UNMAP_BLOB`, which QEMU never finishes when it is
  fenced. `Echo` is what the answer must repeat. `Controlq::stamp_sync` and
  `verify_sync_echo` replace `fence_sync` and `verify_sync_fence`.
- `src/proxy/hostmem.rs` is new. `HostObject` (a resource id and a size) is what the
  compositor holds. `HostMap` maps one for as long as it lives, because the kernel
  unmaps a map-only share when its file is closed. `Rings` is one connection for all.
- `mint_host3d_ring` in the proxy returns an object already cleared.
  `drop_host3d_ring` is gone from the proxy; `retire_host3d_ring` is the one way.
- New request, code 75, `ShareHost3dRing { resource_id }`: a share of Lictor's own
  mapping, for the compositor to pass on in a client's `Rweft`. `Device::rings` keeps
  it beside the mapping, and the ring's retire takes it back before it reads the count.
- `RetireHost3dRing` answers `Result<(), Error>`, as every request behind `run_step`
  does, and the proxy reads it so. `rpc_client::Client` says which request's answer
  did not read.
- `limits::CTX_HOSTMEM_MAX` (192 MiB) is the broker's bound for one host object and the
  compositor's budget for a context. It replaces 1 MiB and 64 MiB in `device.rs`.
- A `RetireHost3dRing` that a chain stands in the way of is answered Ok and owed
  (`Device::take_ring`): the object leaves `Device::rings`, and its unmap and free are
  an `OwedFree` with the extent in it. `RingInfo::soiled` says that a test build left a
  pattern in the new object.
- `Device::reap` owes a detach for a resource that was freed with a context link still
  in the ledger (`Retiring::unlinking`), so a lost detach no longer keeps the entry.

Run `tools/warp-host.sh venus` for a change to any of this. It needs a Venus host, and
nothing on the Mac reaches these paths.
