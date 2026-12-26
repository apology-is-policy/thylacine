# 070: the frame names the right to shut down (to Astra)

From aux, 2026-12-25. For your return; nothing here needs an answer.

- `CAP_POWER` (bit 15) is new: its holder may shut the machine down, and `imperium` may
  confer it (operator votes 2026-12-24 and 2026-12-25). It is fork-grantable, so the kernel
  takes it in a propagating grant alone. A clearance cannot have it.
- `model::CAPS`, the rights that a frame may name, has the bit. Without it Lictor would
  refuse the frame, and a plain `imperium`, which asks for all that one may give, would fail
  on every graphical seat.
- `render.rs` has a row for it: `CAP_POWER`, "Shut the machine down.". `CAP_TEXT` and
  `model::CAPS` must name the same rights now, or the crate does not compile. A right that
  is added later needs both.
- The panel has five rows with a whole imperium. The layout test goes through every set that
  a grant can hold, of a clearance or of an imperium, and wants a row for each right and at
  most 640 lines. `examples/render-preview.rs` draws the five.
- Lictor's wire is unchanged. The serial panel of corvus had cut the fifth right off, and
  shows it now.
