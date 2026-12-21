---
id: spec-9p-client
type: spec
title: "9p_client.tla"
models: [sub-kernel-ninep-client, sub-kernel-ninep-session]
pins: [inv-i10, inv-i11]
cfgs:
  - "9p_client.cfg -- clean (TagAndOpAccounting + FidStability + BoundedOutstanding + BoundAtServer + NumberExclusive; 29210 distinct states)"
  - "9p_client_buggy_tag_collision.cfg -- buggy: counterexample of TagAndOpAccounting (alloc_tag returns an in-use tag)"
  - "9p_client_buggy_fid_after_clunk.cfg -- buggy: counterexample of FidStability / I-11 (IO on a fid after Tclunk)"
  - "9p_client_buggy_ooo_match.cfg -- buggy: counterexample of TagAndOpAccounting (Rmsg paired with the wrong outstanding op)"
  - "9p_client_buggy_unbounded.cfg -- buggy: counterexample of BoundedOutstanding (send past MaxWindow, no back-pressure)"
  - "9p_client_buggy_async_clunk_tag_leak.cfg -- buggy: counterexample of TagAndOpAccounting (ownerless Rclunk consumed without freeing the tag -- a permanently burned outstanding slot)"
  - "9p_client_buggy_free_at_tclunk.cfg -- buggy: counterexample of NumberExclusive / I-11 (a number free once its Tclunk is sent)"
  - "9p_client_buggy_free_at_abandon.cfg -- buggy: counterexample of NumberExclusive / I-11 (an abandoned walk's number free at once)"
  - "9p_client_buggy_bind_any_answer.cfg -- buggy: counterexample of BoundAtServer (a walk's fid bound whatever the answer was)"
gate: "Run specs/check-9p-client.sh (each cfg's verdict by name, the counts pinned). Pre-commit buggy-cfg re-run for ANY change to tag/fid/outstanding semantics on the 9P surfaces (the standing spec-suspension terms keep existing-spec buggy cfgs as gates)."
created: 2026-07-31
updated: 2026-12-21
---
## Abstraction

One 9P session; op kinds collapsed to `{walk, clunk, io}` (the invariants do
not depend on per-op semantics — the whole 9P2000.L family plus Stratum
extensions ride the `io` kind). Deliberately beneath the model:

- **Flow control** (#349): back-pressure appears only as `BoundedOutstanding`
  send-precondition refusal; the EAGAIN/spill/self-pump/park machinery is not
  modeled (prose + audit + [[gate-smp]]).
- **The reader election** (#841): who drains the wire is below the
  abstraction — `ReceiveOp(t)` IS the ownerless drain, whoever performs it.
- **Cross-session isolation**: the server's responsibility (Stratum's own
  specs).
- **How a slot is found or grown, and who waits for one**: [[spec-fid-table]].

Fid numbers are recycled (ARCH 21.12 part 4), and since 2026-12-21 the model
has the server's side of that: `srv[t]` is what the server did with the request
under tag t (it executes in any order, may refuse a walk, and answers a Tflush
by never executing what it had not started) and `server_fids` what it has bound.
`NumberExclusive`: no walk the server has yet to execute names a number it has
bound, or one another such walk names. The client keeps a number until the
answer of the request that holds it is read: a Tclunk's Rclunk, a walk's Rwalk
or refusal, an abandoned walk's Rwalk or Rflush. Before this the clean model
accepted a walk that reused a number whose Tclunk was still out.

## Action-site map

Condensed from `specs/SPEC-TO-CODE.md::9p_client.tla` (authoritative until
absorbed; its per-row line numbers pre-date the #841 restructure):

| Spec action | Impl |
|---|---|
| `OpenSession` | `p9_session_send_version` + `p9_session_send_attach` + `p9_session_dispatch_rmsg` (Rversion → VERSIONED; Rattach → OPEN + bind root_fid) |
| `SendWalk(t, src, new)` | `p9_session_send_walk` (preconditions: src bound, new not bound, no in-flight op on new) |
| `SendClunk(t, fid)` | `p9_session_send_clunk` — send-time unbind BEFORE storing the outstanding entry (I-11). The async clunk (`p9_client_clunk_async`) left the clean model UNCHANGED: SendClunk already unbinds at send + holds the tag until `ReceiveOp(t)`; the ownerless drain is who-agnostic |
| `SendIO(t, fid)` | the `p9_session_send_*` op family (lopen/lcreate/read/write/getattr/setattr/readdir/statfs/fsync/mutations/weft) |
| `ReceiveOp(t)` | `p9_session_dispatch_rmsg` — tag-indexed pairing; Rlerror generic; type-mismatch rejected |
| `CloseSession` | `p9_session_close` (refuses while in-flight ≠ {}) |

Invariant → enforcement: `TagAndOpAccounting` → alloc_tag/clear_outstanding +
the `awaiting_flush`/`abandoned` retirement discipline ([[inv-i10]]);
`FidStability` → send-time unbind ([[inv-i11]]); `NumberExclusive` → the held
slot (`walk_slot` / `slot_release`, [[sub-kernel-ninep-session]]);
`BoundedOutstanding` → the 64-wide outstanding table as the window.
