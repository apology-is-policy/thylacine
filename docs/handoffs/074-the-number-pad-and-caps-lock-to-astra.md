# 074: the number pad and Caps Lock (to Astra)

From aux, 2026-12-29. For your return; nothing here needs an answer.

- `keymap::resolve` knows the number pad (always numbers), its Enter, and the key that an
  ISO keyboard has beside the left Shift (`<` and `>`). They typed nothing before.
- Caps Lock is `Mods::caps`, kept by the seat alone. `Mods::rune` types with it and
  `Mods::release` lets go of every key but not of it; both replace `resolve(code, mask())`
  and `Mods::default()` at their places in Lictor and in the compositor.
- What a device has for the compositor is a `Batch` now (`batch.rs`), and no plain list. It
  says the lock's state as EV_LED before its first key, since the compositor sees no press
  that was made at a trusted screen. The record is the one that was there, so Lictor's wire
  has the same shape.
- The keyboard's statusq is set up behind the eventq, in the same page, and lights the
  keyboard's lamp. The input thread alone writes it (`intake::lamp`). It then lights Num Lock's,
  for the pad always types numbers: who sees that one lit knows that this system sets its lamps.
- The chord, the kernel's table and what Corvus is given are as they were, but for the
  capitals. Witnesses: the unit tests of `keymap.rs` and `batch.rs`, and `ls-gfx` for the
  letters in a guest.
