# 073: a held key is a repeat (to Astra)

From aux, 2026-12-27. For your return; nothing here needs an answer.

- QEMU's virtio keyboard sends the value 1 for each repeat of a held key and never 2, so
  every rule of ours that is for a press alone acted again and again: a held Super+Shift+Q
  closed one tile after another to the end of the session, and a held Enter closed the
  trusted screen's next panel.
- `Seat::deliver` now asks `keymap::key_value` with what `Input::held` says, for a keyboard:
  a press of a key that is down goes on as the value 2, to the kernel and to the
  compositor. `held` itself is kept as before.
- At the trusted screen a held key gives one letter, and a held Backspace takes one back.
- Lictor's wire and the kernel are unchanged. Witnesses: the unit test in `keymap.rs`,
  `ls-graphical-sak` (Enter held at the key prompt: the panel after it stays),
  `cons.graphical_seat_gate` (a value 2 with text types nothing) and
  `ls-halcyon-login-close` (the chord held). `ls-gfx` guards the letters of a held key.
