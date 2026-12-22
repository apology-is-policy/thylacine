---
id: dec-2026-12-15-compositor-supervision
type: dec
title: "Warden stays resident and restarts the compositor; Lictor retires the dead incarnation; clients re-attach"
date: 2026-12-15
status: standing
decided-by: user-vote
affects: [sub-warden, sub-lictor, sub-tapestryd, sub-halcyond, sub-aurora, sub-libtapestry, sub-stratum-boot, sub-libdriver-discovery]
created: 2026-12-15
---
## Fork

A tapestryd crash leaves the screen dark until the next boot, logs the user out and kills every
program in the session: warden starts the compositor once and exits after binding, Lictor refuses
every incarnation after the first, and every client exits on "compositor gone". Vote M86
(2026-12-14) chose the direction -- warden supervises tapestryd under the driver restart policy,
the kernel's seat designation binds the new incarnation, Lictor re-attaches, halcyond reconnects
and re-creates its tiles, applications reconnect -- and asked for a design first. Drafting it
showed two points M86 did not settle: the restart budget's window, and warden's residency (joey
waits for warden's exit, so a supervising warden changes the boot's shape).

## Research

- Plan 9's rio takes its windows' files with it; clients read end-of-file and exit, and
  reconnection is the client's (`aan(8)`).
- Windows restarts Desktop Window Manager and ends the session if it keeps crashing.
- KDE Plasma 6's `kwin_wayland_wrapper` keeps the socket and restarts the compositor; Qt 6.6
  clients re-create their windows, others die. Arcan clients renegotiate on RESET and can resume
  on a fallback connection point.
- macOS's WindowServer and GNOME Shell under Wayland end the session on a crash.
- systemd's `StartLimitIntervalSec` counts restarts within a window, not for the life of the boot.
- In the tree: only the seat manager or a console-attached Proc may confer `SEAT_CLIENT`, and joey
  makes warden the seat manager; the no-child rule for narrowed drivers rules Lictor out as the
  parent; Lictor's `Pin` keeps a dead owner's DMA alive, so a retire is safe; a `/srv` name whose
  poster exited can be posted again.

## Options

- The restart budget: reset the count after an incarnation has served 60 s; or three restarts for
  the life of the boot, as the driver policy is written.
- The keeper: warden stays resident and tells joey READY on a pipe; or a separate keeper program,
  which could not confer `SEAT_CLIENT` without a kernel change.
- The design as drafted, or changes first.

## The call

The operator, 2026-12-15 (answered by 06:20:32Z), each as recommended: M92, "Reset after 60 s up";
M93, "Warden stays resident"; M94, "Ratify" -- `docs/COMPOSITOR-SUPERVISION.md`, including Lictor
retiring the dead owner's GPU objects and then resetting its owner, Lictor's neutral field on the
glass in the gap, the console renderer re-attaching, and halcyond keeping every program and
transcript while disconnected. Implementation follows in five sub-chunks.

## Rationale

It is the KDE and Arcan shape -- a supervisor that outlives the server, clients that reconnect --
with one difference that matters here: halcyond holds the user's programs and terminal contents
itself, so a compositor crash costs pixels, not work. Warden is the only process that can confer
the role and holds the grant the compositor's allowance is cut from, so it is the keeper; the
windowed count keeps a crash loop short without letting rare crashes spend the boot's budget.
No kernel ABI changes, and each incarnation is designated afresh by the kernel, so I-27, I-34 and
I-5 are unchanged.
