---
id: chg-2026-12-28-a-held-key-is-a-repeat
type: chg
title: "A press of a key that is down goes on as a repeat, so a held chord acts once"
date: 2026-12-28
arc: arc-mac-runner
commits: ["63285f832"]
touched:
  - sub-lictor
  - sub-tapestryd
established: []
closed: []
opened: []
depth: skeletal
created: 2026-12-28
---
A review of the Mac app (MMM) followed a held Shift-Command-Q through to the guest. QEMU's virtio keyboard sends the value 1 for each repeat of the host's and never 2. The compositor's chord layer took 2 alone for a repeat, so with Super held each repeat ran the chord, and Super+Shift+Q closed tile after tile to the end of the session. The other chords had this on every display of QEMU's from the first day, unnoticed, for a person's press is mostly shorter than a repeat's delay.

The first cure was in the compositor. It is in Lictor now, which hands on every key and kept a table of those that are down already: the trusted screen has the same fault. The kernel takes the text of a press alone there, on purpose, and got presses. An Enter that was held gave the panel after the passphrase its Enter too.

A chord held over a session of two tiles closes one of them; the Lictor from before closes tile after tile and ends the session after two. Enter held at the key prompt declines, and the panel that says so stays until a second Enter; the Lictor from before closed it unread. Review NNN had asked for that second witness, and for the kernel's own: a value 2 that has text types nothing.
