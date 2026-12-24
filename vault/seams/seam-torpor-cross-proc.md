---
id: seam-torpor-cross-proc
type: seam
title: "No futex through a Weft ring or a seat share"
status: open
surface: [sub-kernel-torpor]
opened-by: chg-2026-05-23-torpor
tracker: "POUCH-DESIGN section 7, Tier-2 burrows"
created: 2026-08-01
updated: 2026-12-22
---
## Owed

A futex word in a waterhole, or in shared anonymous memory across a fork, is keyed by the memory and
the offset in it, so spaces that map it wake each other wherever they map it (B-4 stage 4). A page
mapped in by `burrow_share_into` (a Weft ring, a weave or seat share) still has the private key,
`(AddrSpace *, VA)`: a WAIT in one Proc is invisible to a WAKE in the other, on the same word.

## The lift

Give those Burrows a `futex_id` (`burrow_futex_id_set`) before anything maps them: a mapping's
descriptor is chosen by it (`struct KeyedVma`) and joins its space's list of such mappings. Weft's rings are waited on through their readiness, not through a word in them, so
nothing wants this yet.
