---
id: inv-i11
type: inv
title: "I-11 — per-9P-session fid identity stable for the fid's open lifetime"
number: I-11
guards: [sub-kernel-ninep-client, sub-kernel-ninep-session]
validated-by: [spec-9p-client]
strength: spec
created: 2026-07-31
updated: 2026-12-21
---
## Statement

Within one 9P session, a fid names one server-side file identity for the
fid's whole open lifetime. The client unbinds a fid at `Tclunk` SEND time
(no further ops on it even while the Rclunk is in flight). A fid's number is
its slot in the client's table and is recycled (ARCH 21.12 part 4, FT-3a1),
but only once the request that holds it has its answer: a Tclunk's Rclunk, a
walk's refusal, a take-back that sent nothing, an abandoned walk's Rwalk or
Rflush. So the server never sees one number name two files, and a late reply
binds only the number its own walk still holds.

## Enforcement

`p9_session_send_clunk` (send-time unbind BEFORE storing the outstanding
entry) · `walk_slot` (the lowest FREE slot, taken at the walk's build) and
`slot_release` (the only way back to FREE) · walk send-time preconditions (src
bound).

## Validation

[[spec-9p-client]]: `FidStability` — the `fid_after_clunk` buggy cfg is the
executable counterexample; `NumberExclusive` — the `free_at_tclunk` and
`free_at_abandon` cfgs are (the model has the server's bound fids since
2026-12-21). `9p_fid_table.reuse_after_release` and `flushed_walk_holds_slot`
hold the code to it. **blind-to:** a server that keeps a fid past its Rclunk;
the abandoned-walk server-side fid leak is
the documented residual (a dead Proc can't clunk what its late Rwalk bound —
bounded per shared client, #845 F3).
