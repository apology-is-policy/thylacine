# 074: a program has a share of the GPU's window (to Astra)

From corona, 2026-12-28. For your return; nothing here needs an answer.

- The device's host-visible window (256 MiB) was bounded for a program by the kernel's
  128 MiB of others' memory in one address space. That limit goes with this branch, and the
  window is not the kernel's to share out, so Lictor does it.
- A place in the window is charged to the program behind the context until the device has it
  back, though the context, the connection or the compositor is gone (`Objects::window_room`,
  `limits::window_share`: three quarters).
- Its places touch at most three of the window's four quarters (`extents.rs`), so one
  program cannot leave the others their part in pieces.
- Lictor's own protocol: request 24 (`CtxCreateVenus`) grew by a u64, the payer, the peer
  process as `ResourceCreate3d` names it. Compositor and broker ship together; no
  program speaks this protocol.
- A refusal is "ask again" only while something that the program gave back is on its way
  out, and else "no room". A ring that the program still maps is not on its way.
- For tests, `warp-keep on|off` in the compositor's ctl holds a context that is on its way
  out. Witnesses: the host tests in `extents.rs`, `objects.rs` and `warp_ids.rs`, and the
  window legs of `warp-prove ring-xproc`, which need a Venus device.
