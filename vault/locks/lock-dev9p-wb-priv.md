---
id: lock-dev9p-wb-priv
type: lock
title: "dev9p_priv.wb_lock — the write-behind run leaf"
kind: spin
orders-before: [lock-poll-list]
guards: "the per-open-file append-run state (wb_buf/off/len/cap/base/known/eligible/flushers/run/since/aging/ended/err)"
created: 2026-07-31
updated: 2026-12-29
---
Nearly a leaf: only byte copies and state reads happen under it — wire I/O
NEVER (blocking 9P under a spinlock is the #360 violation). What is
acquired below it: the buddy zone lock via kmalloc/kfree
(the established Larder-leaf → buddy order; both non-blocking), and, since
vote M30a (2026-11-17), the session's lost-run table lock
(`p9_client.wb_loss.lock`), a leaf under which nothing is taken, by
`wb_flush_try_locked` recording a refused run before the latch can be seen;
and, since 2026-12-28, [[lock-poll-list]], by a waiter for a flight's end
hooking itself to `wb_waiters`. The walk of that list is never under it:
`wb_unlock` lets the lock go first. Since vote
M23 (2026-11-15) one lock may be held when it is taken: a bucket lock of the
holder registry ([[lock-dev9p-wb-reg]]), by a leg reading another open's run
and by `wb_close_swap`; never the reverse. The
flush drops it across the wire Twrites and re-takes it to retire —
sound because `wb_flushers != 0` FREEZES the run (no stage, no growth
realloc), so the out-of-lock reads of the captured buffer cannot race a
free. The single-flight wait (`wb_flight_wait_locked`) hooks itself, lets the
lock go and sleeps; whoever ends a flight unlocks by `wb_unlock`, which wakes
the list (I-9).
Sleep-illegal under it.
