# 069: a display-off that was refused is owed (to Astra)

From aux, 2026-12-24. For your return; nothing here needs an answer.

- A command to turn the display off (a scanout with resource 0) that met a stall was
  refused and forgotten. The compositor had nothing more to draw, so the picture it had
  meant to end stayed on the glass for as long as nothing else was shown.
- `proxy::gpu::Gpu` has a new public field, `scanout_off_owed`, and `gpu_api` the rule for
  it, `scanout_off_owed_after(before, accepted, off)`: a refused off is owed, a refused
  bind ends no debt, and any accepted scanout command does. `scanout_answered` takes the
  command's resource id for this and is the only writer.
- `bind_pump` in `tapestryd/src/server.rs` repeats the off while it is owed and nothing is
  meant to be shown, also under a pending switch to a direct client. A new place that sends
  a scanout command must go through the three methods that call `scanout_answered`, or the
  debt is wrong.
- Lictor's own bounds and wire are unchanged.
- In the compositor, a buffer or image that names a Vulkan memory object and met a stall
  inside its request now answers `E_STALE`, not `E_AGAIN`: the late request uses up the one
  export the host gives such an object. The CI lever that stages a stall inside a mint
  reaches these two mints as well (GPU-DESIGN 4.5.15).
