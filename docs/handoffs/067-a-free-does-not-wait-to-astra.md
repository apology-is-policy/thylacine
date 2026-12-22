# 067: a free does not wait, flushes go alone on virgl, and a restarted Lictor has no Vulkan (to Astra)

From aux, 2026-12-22. For your return; nothing here needs an answer. The operator voted
the first, the third and the last (M115, M117, M118).

- `gpu_api::admit` has a new argument, `takes`: whether the device could record this free
  as a debt (`Device::takes`). A `ResourceUnref` or `RetireHost3dRing` that it can take is
  admitted under `Parks` too, where it used to wait. While it waited, one program that
  freed a buffer under its own long job held the compositor's request, and every display
  with it.
- The wait was also what kept a program from allocating and freeing without end under one
  job. `Objects::host_room` replaces it: a context pays for its host objects until the
  ledger lets go of them, given back or not. Over the bound a mint is refused with
  `TooManyResources`, which the compositor answers as out of memory.
- `Request::ResourceCreate3d` carries `payer`, and `Objects::texture_room` refuses a
  program's textures past its share of host memory (vote M117; `texture.rs`,
  `limits::PROGRAM_TEXTURE_MAX`). `Request::TextureUse` (77) reads the census.
- `transfer_then_flush` and `blob_then_flush` send two commands one after the other on a
  virgl device. As a pair the flush was decoded with a client's jobs still queued, and
  egl-headless reads back inside it (GPU-DESIGN 4.5.13).
- The compositor now sends again what a stall kept from the display
  (`tapestryd/src/owed.rs`). It reads the stall from the reply's `stalls_begun`, `stalls`
  and `engine`, so an answer to any display command must go on carrying them.
- `Gpu::probe` has a new argument, `host_memory`. Warden gives a restarted Lictor a second
  argument (`RESTARTED_ARG`), and that Lictor leaves the host memory window alone and
  serves no Venus capset: QEMU keeps a mapped blob's region across a device reset, and
  aborts when the id is mapped again.
