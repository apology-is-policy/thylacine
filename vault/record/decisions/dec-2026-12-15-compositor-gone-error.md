---
id: dec-2026-12-15-compositor-gone-error
type: dec
title: "A dead compositor reads TapError::Gone, distinct from a retired surface's Closed"
date: 2026-12-15
status: standing
decided-by: user-vote
affects: [sub-libtapestry, sub-halcyond, sub-aurora]
created: 2026-12-15
---
## Fork

COMPOSITOR-SUPERVISION section 6 (vote M94) said that a client re-attaches "on
`TapError::Closed`". In libtapestry `Closed` already means that the compositor retired one
surface: a dismissed menu ends its event stream with end-of-file. Read as written, a client would
end its whole session on every closed menu. TAPESTRY.md F4 asks for a distinguished "compositor
gone" error.

## Research

- The kernel already tells the two apart. When a session's server end vanishes (the reader's
  clean end-of-file), `client_mark_dead_locked` ends every async read in flight with the
  device-gone `-ENODEV` (MENAGERIE.md section 10); a retired surface's read ends with
  end-of-file. tapestryd never answers `ENODEV` itself.
- A dead session's synchronous calls answer `-EIO`, which tapestryd also answers on live paths,
  so only the ring's reads carry the distinction.
- No client outside libtapestry matched `Closed` by name; every one matched `Err(_)`.

## Options

- A new variant, `TapError::Gone`: the event path answers it once the ring has seen the
  device-gone completion, and a present, ctl verb or reweave that fails on such a ring answers it
  too.
- Keep `Closed`, and add `EventRing::gone()` for a client to ask after each `Closed`.

## The call

The operator, 2026-12-15 (asked after 18:41:14Z with no lease held or queued; answered by
19:36:29Z), as recommended: M98, "New TapError::Gone". COMPOSITOR-SUPERVISION sections 6 and 10
say so.

## Rationale

Two conditions that need different responses get two variants, so no client can mistake a
compositor's death for a dismissed menu by forgetting a query. It is F4's own wording.
