---
id: chg-2026-12-30-the-keys-type-in-the-persons-layout
type: chg
title: "The keys type in the layout of the person"
date: 2026-12-30
arc: arc-mac-runner
commits: ["b58e0b6d8"]
touched:
  - gate-macrunner-headless
  - sub-corvus
  - sub-halcyond
  - sub-kernel-cons
  - sub-libtapestry
  - sub-libthyla-rs
  - sub-lictor
  - sub-mac-app-line
  - sub-mac-app-machine
  - sub-macrunner-app
  - sub-ptyfs
  - sub-tapestryd
established: []
closed: []
opened: []
mirrors-checked: []
depth: skeletal
created: 2026-12-30
---
A place on the keyboard and what it types are two things, and the seam between them is where the two owners of the keys take a key event: the compositor for a session, Lictor for its own screen. Neither asks the other. A layout that one of them refused would else let a passphrase that the session takes fail on the trusted screen, or the other way round; both read the same file by the same code (`lictor::layout`).

A file is data from a person or from the Mac: it is bounded, a line that begins with no known word refuses the file, and a refused choice changes nothing.

Review EEEE: an erase took one byte of a letter of two, so a passphrase could not be corrected; a guest without a line to a Mac asked for one; the card's keys went by a new layout before it had said its name.

Known: a layout for another script comes from the Mac alone. A key that types several characters types none. Vietnamese is typed without its tones.
