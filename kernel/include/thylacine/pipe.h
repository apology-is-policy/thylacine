// Kernel pipe — connected pair of Spoors sharing a ring buffer (P5-pipe).
//
// Per ARCHITECTURE.md §10.3. Plan 9 `pipe(fd[2])` returns a Spoor pair
// connected by a kernel-internal byte FIFO. It backs SYS_PIPE (shell
// pipelines, musl's pipe(2)) and the 9P spoor-transport adapter's byte-pipe
// pair.
//
// Semantics (specs/pipe.tla for the wait/wake, I-9):
//   - read drains 1..n bytes, blocks while the ring is empty and the write
//     end open, and returns 0 at EOF.
//   - write of n <= PIPE_BUF_SIZE proceeds only when all n fit (POSIX
//     PIPE_BUF atomicity); a larger write fills what room there is. It
//     blocks while it cannot proceed and the read end is open, and returns
//     -T_E_PIPE, posting the `pipe` note, once the read end is closed or
//     the write end hung up -- except on a mounted queue (the CNBFRAME
//     arm), which posts no note (ARCH 10.3).
//   - Any number of readers and writers may block on either end.
//   - A CNONBLOCK end returns -T_E_AGAIN where it would block; a CNBFRAME
//     end (the 9P transport's tx) writes whole frames or nothing.
//   - A blocked wait returns -1 when the Proc is dying, and -T_E_INTR when
//     a caught note ends a Linux caller's wait (ARCH 8.8.3), having moved
//     nothing.
//
// Lifecycle:
//   - pipe_create_charged allocates one shared ring + two Spoors. The ring has
//     refcount = 2 (one per Spoor).
//   - Each Spoor's close hook decrements the ring's refcount. The ring
//     is freed when both endpoints have been clunked.
//   - The Spoors are independently refcounted — clunking one does NOT
//     close the other, but does drop the ring's per-endpoint ref.
//
// Dev character: '|' (matches Plan 9 9front devpipe + shell pipe glyph).

#ifndef THYLACINE_PIPE_H
#define THYLACINE_PIPE_H

#include <thylacine/types.h>

struct Dev;
struct Spoor;

extern struct Dev devpipe;

#define DEVPIPE_DC          '|'
#define PIPE_BUF_SIZE       4096u           // POSIX PIPE_BUF guarantee
#define PIPE_RING_MAGIC     0x50495045u     // "PIPE" little-endian
#define PIPE_ENDPOINT_MAGIC 0x50494550u     // "PIEP" little-endian

// Bring up the pipe subsystem. Registers devpipe in the bestiary +
// allocates the SLUB caches for the ring + endpoint structs. Called
// from kernel/main.c after dev_init() (which has already run
// spoor_init).
void pipe_init(void);

// Create a connected Spoor pair. Returns 0 on success; -1 on OOM.
//   *out_read_end:  drains the ring (dev->read returns bytes; dev->write returns -1).
//   *out_write_end: fills the ring (dev->write returns bytes; dev->read returns -1).
//
// On failure, *out_read_end and *out_write_end are NULL; no partial
// state remains (all-or-nothing). On success, caller owns both Spoors
// (ref=1 each); spoor_clunk on each releases the per-endpoint ring ref.
//
// The two Spoors share the same ring; the ring's storage outlives
// EITHER endpoint and is freed only when BOTH are clunked. It is user memory: out of
// the pool, and refused when that is full unless `exempt` (alloc_user_pages).
int pipe_create_charged(bool exempt, struct Spoor **out_read_end,
                        struct Spoor **out_write_end);

// Hang up a write end without closing it (ARCH 10.3; the 9P client's death
// hangup, ARCH 21.10): the reader drains what was written and then reads
// EOF, every later write to the end is refused, and the end polls POLLERR.
// The endpoint and its ring ref stay with their holder, whose close still
// frees once. Spinlock and wake only, so it is legal under the 9P client's
// c->lock. False -- and nothing done -- for anything but a pipe's write end.
bool pipe_hangup_write(struct Spoor *write_end);

// Whether a whole frame of `need` bytes fits the ring a pipe's write end feeds
// (a CNBFRAME write commits whole frames only), or the next write fails at once
// (an end hung up or closed, not a pipe's write end, or a frame no ring could hold,
// for which a wait would not end). With `pw` non-NULL the hook goes on the ring's room list
// under the ring lock, which every read that drains bytes walks, and every
// close and hang-up; no write does. Spinlock only, so it is legal under the 9P
// client's c->lock.
bool pipe_frame_fits(struct Spoor *write_end, long need, struct poll_waiter *pw);

// Read a pipe's read end without sleeping, whatever its O_NONBLOCK: what it
// holds, 0 at EOF, -T_E_AGAIN when it is empty. For the kernel's own reads of
// an end it shares with EL0 (the 9P transport), where the shared flag is not
// the kernel's to set. -T_E_BADF for anything but a pipe's read end.
long pipe_read_now(struct Spoor *read_end, void *buf, long n);

#ifdef KERNEL_TESTS
// Diagnostic counters (ring-level; one ring per pipe pair).
u64 pipe_total_allocated(void);
u64 pipe_total_freed(void);
#endif // KERNEL_TESTS

#ifdef KERNEL_TESTS
// Tests only: the hooks on the ring's wait-list, `end` either end of the pipe.
u32 pipe_poll_hooks_for_test(struct Spoor *end);
// Tests only: the hooks on the ring's room list (pipe_frame_fits).
u32 pipe_room_hooks_for_test(struct Spoor *end);
// Tests only: the ring's references (one per open end, one per owed walk).
int pipe_ring_refs_for_test(struct Spoor *end);
// Tests only: the bytes the ring holds, under its lock.
u32 pipe_bytes_for_test(struct Spoor *end);
// Tests only: refuse the next `n` creations as a failed allocation would; returns the
// count it replaces.
u32 pipe_fail_creates_for_test(u32 n);
// Tests only: a pipe of the system's own.
int pipe_create(struct Spoor **out_read_end, struct Spoor **out_write_end);
#endif

#endif  // THYLACINE_PIPE_H
