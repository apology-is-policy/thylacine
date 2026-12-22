---
id: dec-2026-12-15-compositor-restart-session
type: dec
title: "After a compositor restart, halcyond rebuilds its last-seen layout and re-joins its seat lane"
date: 2026-12-15
status: standing
decided-by: user-vote
affects: [sub-halcyond, sub-libhalcyon]
created: 2026-12-15
---
## Fork

COMPOSITOR-SUPERVISION section 6 (vote M94) says halcyond keeps its layout as its own state and
re-applies it after a compositor restart. Two things it did not foresee:

- The pane tree is the compositor's. halcyond reads tapestryd's `layout` file, which shows only
  the workspace on screen; the trees of the other workspaces cannot be read at all. A restarted
  compositor starts with no tree.
- halcyond's seat control lane (reservation and join), its admission channel for clipboard and
  terminal-binding requests, and the inline-media service `/srv/halcyon-<user>` posted beside
  them are tied to the old compositor connection. Any failure there ended the session ("media
  readiness failed; ending session"), so the session would still log out on a restart.

## Research

- Plan 9's rio does not survive its own death: its windows die with it.
- KDE Plasma 6 lets Qt applications reconnect after a KWin crash, but window placement is lost.
- Wayland's session-restore protocol (xdg-session-management, still in testing) keeps placement in
  the compositor under an identifier the client holds.
- The pieces already exist here: `halcyon layout save` folds the live tree into a
  libhalcyon layout, and the libhalcyon skeleton plan turns one back into `split` and `mode` verbs
  on the caller's own connection (`halcyon layout restore`).
- The clipboard/async arc's owner (corona) confirmed no work in flight in these files and asked
  that completions from the old coordinator never match a request made after the re-join, and
  that the reservation precede the first present.

## Options

Layout: keep each workspace's tree as last seen on screen and rebuild every workspace; have
tapestryd publish every workspace's tree in a new read-only file (exact, a protocol addition);
rebuild only the workspace on screen.

Seat lane: re-join on the new connection, keeping the service posted and every pane's token;
retire the lane and continue without inline media or clipboard; post a fresh service (running
programs keep dead tokens).

## The call

The operator, 2026-12-15 (asked with no lease held or queued; answered by 21:00:29Z), as
recommended on both: M99, "Last-seen copy"; M100, "Re-join". COMPOSITOR-SUPERVISION sections 6
and 10 say so.

## Rationale

The last-seen copy needs no protocol change and reuses the save and restore machinery; what it can
miss is a workspace changed while off screen, and that comes back as last seen less the tiles that
are gone. Re-joining keeps the session whole: inline media and clipboard bindings keep working in
programs that were already running, and the strict cancellation contract holds because the old
lane's requests fail at the gap and the new lane admits nothing before it has joined.
