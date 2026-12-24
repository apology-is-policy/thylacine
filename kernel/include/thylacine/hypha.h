// The hypha: a two-way channel between two open files that keeps message
// boundaries (ARCH 18.6; docs/BROWSER-IPC-DESIGN.md section 4).
//
// Plan 9's pipe(2) with a bound: what one end writes, the other end reads, one
// message at a time. It backs SYS_HYPHA. It has no name and carries no peer
// identity, because an end can be handed on.
//
// Semantics (specs/hypha.tla for the queue and its wakes, I-9):
//   - a write sends the whole message or nothing. It blocks while the message
//     does not fit, returns -T_E_MSGSIZE for one that never could, and
//     -T_E_PIPE, posting the `pipe` note, once the other end is closed.
//   - a read returns bytes of the first message only; a short one leaves the
//     rest for the next. 0 means the other end is closed and all was read.
//   - an empty message is not sent: the write returns 0.
//   - a call through a handle that does not wait returns -T_E_AGAIN where it would
//     block. That is the handle's and not the end's (Dev.read_now): an end can have
//     several holders, and none of them decides how another's calls behave.
//   - a blocked call returns -1 when the Proc is dying, and -T_E_INTR when a
//     caught note ends a Linux caller's wait (ARCH 8.8.3), nothing moved.
//   - closing an end takes effect at once: a call another thread has in it
//     returns -T_E_BADF, a poll POLLNVAL.
//
// Lifecycle: hypha_create makes one hypha and its two Spoors. An end closes with
// its last descriptor (Dev.fd_close), or with its Spoor if it never had one, and
// frees the queue it reads from. The hypha itself goes with the second Spoor.

#ifndef THYLACINE_HYPHA_H
#define THYLACINE_HYPHA_H

#include <thylacine/types.h>

struct Dev;
struct Spoor;

extern struct Dev devhypha;

#define DEVHYPHA_DC          'y'
#define HYPHA_MAGIC          0x48504859u     // "YHPH" little-endian
#define HYPHA_END_MAGIC      0x444E4548u     // "HEND" little-endian

#define HYPHA_QUEUE_MIN      (4u * 1024u)
#define HYPHA_QUEUE_MAX      (256u * 1024u)
#define HYPHA_QUEUE_DEFAULT  (64u * 1024u)
#define HYPHA_MSG_MAX        (32u * 1024u)

// Registers devhypha. Called from kernel/main.c beside pipe_init.
void hypha_init(void);

// The pages of one direction's queue when `queue_bytes` are asked for (0 = the
// default; rounded up to a power of two), or -T_E_INVAL for a size out of range.
// A hypha has two, and its maker counts both before they are allocated
// (handle_held_reserve).
int hypha_queue_pages(u64 queue_bytes, u32 *pages);

// Makes a hypha with such queues. Their pages are charged to the user pool, which
// refuses them unless `exempt` (proc_resource_exempt). All its memory exists on
// return. 0 on success, with the caller owning both Spoors; -T_E_INVAL for a size
// out of range or -T_E_NOMEM, with both NULL and nothing held.
int hypha_create(u64 queue_bytes, bool exempt, struct Spoor **out_a, struct Spoor **out_b);

#ifdef KERNEL_TESTS
u64 hypha_total_allocated(void);
u64 hypha_total_freed(void);
// The hooks of threads waiting through this end.
u32 hypha_hooks_for_test(struct Spoor *end);
// Refuse hypha_create's `nth` allocation from now (it makes HYPHA_ALLOCS); 0
// refuses none. Returns what was left of the count it replaces.
#define HYPHA_ALLOCS 7u
u32 hypha_fail_alloc_for_test(u32 nth);
#endif

#endif  // THYLACINE_HYPHA_H
