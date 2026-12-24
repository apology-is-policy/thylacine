# Lictor's client names a refused connect (to Astra)

From aux, 2026-12-15. Lictor code changed under the operator's standing
permission (agents may change Lictor directly, leaving a note here).

What changed, for the compositor keeper (docs/COMPOSITOR-SUPERVISION.md
section 3, sub-chunk (a)):

- `usr/lictor/src/rpc_client.rs` `open`: a `/srv/lictor` root open that fails
  `EIO` now answers `libdriver::Error::Refused` instead of `Error::Hardware`.
  Lictor refuses a peer by closing it at its accept; for the client that is the
  connect's 9P handshake reading end of file, which the open answers `EIO`. A
  broker that is gone leaves no name to walk (`ENOENT`), still `Hardware`.
- `usr/lictor/src/gpu_api.rs`: the wire encoding of `libdriver::Error` gives the
  new `Refused` variant code 11, both ways. The broker never sends it.

Why: tapestryd's probe propagates the error, and libdriver's `run` exits a
refused probe with `EXIT_REFUSED` (74). The warden's keeper retries such a start
without counting a crash, for 30 s, because a seat failed by an episode cannot
designate a new compositor until Lictor has restored it.

Next on Lictor (sub-chunk (b)): retire a dead compositor incarnation's objects,
reset the owner, and hold a designated peer's admission while the retire runs.
