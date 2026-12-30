# 075: keyboard layouts (to Astra)

From aux, 2026-12-30. For your return; nothing here needs an answer.

- The operator voted keyboard layouts (2026-12-29): the Mac's own by default, others by
  name, the right Option key for a layout's third level, and shortcuts by the printed
  letter. TAPESTRY.md 18.4 has the contract.
- The layout belongs to the keys' state, so it is in Lictor's `keymap.rs` for both owners:
  `Mods::press` (in place of `rune`), `Mods::chord`, `Mods::set_layout`. New beside it:
  `layout.rs` (the text and its parser), `choice.rs` (which one is in force) and
  `follow.rs` (the boot image's files, and a thread that waits for the Mac's).
- Lictor reads its layout itself. From the compositor comes a word (`Request::Keymap`,
  number 79), ordinary work that waits while an episode is on. So no program of a session
  can have the trusted screen type other letters than the printed ones.
- The files are `usr/lib/keymap/`, made of xkeyboard-config's tables by
  `tools/keymap-from-xkb.py`, and lie in the boot image: your process and the compositor
  have it for their root, and no right to the disk's server. `thylacine.keymap=<name>` on
  the kernel's command line is the machine's own (`THYLACINE_KEYMAP` of `tools/run-vm.sh`).
  `/srv/mac` is asked only where that line has `thylacine.keymap=mac`: on another machine the
  name is free, and whoever posted it could choose what the trusted screen's keys type.
- While a question is up a new layout types nothing before the card has been painted with its
  name (`Seat::next_layout`, `layout_is_shown`), and an accent goes with the question it was
  typed at (`Mods::at`).
- The trusted screen shows the layout's short name at the right of the label `Imperium key`
  (`Keyboard  CZ`), while a key is typed there and at no other time (`render.rs`).
- Witnesses: the unit tests of the four files, and `ls-halcyon-keymap` (a Czech guest: a
  command in a pane, and the key at the trusted screen).
