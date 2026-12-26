---
id: lock-9p-client-c-lock
type: lock
title: "c->lock (per-p9_client spinlock)"
kind: spin
guards: "The whole shared-client state: the session's tag table (each active tag's registered rpc, its chunks and counters, grown under this lock) + its fid table, out_buf staging, the reader election (reader_active, be_reader hand-off), the send-flow state (send_progress, send_waiters + list registration), and the c->dead latch."
orders-before: [lock-larder-l-lock]
created: 2026-07-31
updated: 2026-12-25
---
## Discipline

- **NEVER held across the blocking recv** — the #841 restoration's core
  rule; the serial regression it retired held this spinlock across the
  sleep. Every sleeper drops it first: the elected reader before
  `reader_recv_frame`, a waiter before sleeping on its own rpc rendez, one that lacks
  a tag, room or a fid slot before its park.
- **`out_buf` is UNDEFINED across any drop** (#375): a
  peer may legally rebuild it the moment the lock releases. So a frame is built and pushed in
  one hold, the one that saw a tag and room for it (ARCH 21.13), and no path reads the buffer
  after a drop but the NOTAG handshake, whose
  client is still private (`p9_attached_create`), and the private engine's cursor, which owns
  the buffer until its frame's last byte.
- **Order** (the poll object→list→rendez chain, acyclic):
  `c->lock` → `send_waiters_list.lock` → per-waiter rendez lock. Peer lock notes land at the registry pass; until then this
  prose is the order's home for the client surface.
- **The Larder's lock nests under it** at a forget: `c->lock` -> `l->lock` ->
  buddy, and nothing takes them the other way.
- **The transport's locks nest under it.** A send under `c->lock` takes the
  transport's own lock: the pipe's ring lock (the frame-atomic pipe send) or
  srvconn's `c2s.lock`. Since 2026-10-05 the death hangup (ARCH 21.10) runs
  under it as well. `pipe_hangup_write` takes the ring lock and wakes the
  ring's poll list after dropping it. `srvconn_teardown` takes `cn->lock`
  around one store (nothing outside srvconn.c takes it), then `c2s.lock` and
  `s2c.lock` nested in `srvconn_poll`'s order, and wakes outside the channel
  locks. Neither pipe.c nor srvconn.c calls into the client, so no lock ranks
  above `c->lock`.
- **The pool's reclaim runs under it** (2026-12-24): a user session's table that grows asks
  no account's limit, only counts there ([[sub-kernel-accounts]]), and then asks the user pool, which may strip idle images (`g_image_lock` -> `v->lock` -> buddy) and take
  cached pages (`g_pooled_lock` -> `l->lock` -> buddy), its own session's too. Nothing that
  holds one of those calls into a client, so all of them rank below `c->lock`. A submit under
  `g_dev9p_poll_lock`, which ranks above, does not reclaim ([[lock-dev9p-poll-glock]]).
- `kmalloc`/`kfree` under it are legal (non-blocking slub/alloc_pages path);
  the growth of the tag and fid tables relies on this.
- The reader writes a waiting op's memory under it (`rpc->out`, `rpc->into`), and
  a submitter drops its registration under it before it returns.
- Acquisition contexts: every public op, the demux, the completion seam
  (`on_complete` runs under it — no sleep, no re-entry), destroy.
