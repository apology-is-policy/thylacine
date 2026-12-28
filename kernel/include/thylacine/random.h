// Kernel CSPRNG public API (P5-corvus-syscalls).
//
// Per CORVUS-DESIGN.md §4.1.1 + C-15. SYS_GETRANDOM consumes this
// surface. The implementation lives in kernel/random.c: a ChaCha20
// forward-secure CSPRNG (the arc4random construction) seeded from a
// mixed entropy pool (DTB boot seed + CNTPCT jitter + RNDR-when-present
// + a pull from a virtio-rng or from the BCM2711's generator). The
// Plan 9 /dev/random Dev surface is a thin wrapper over this API.
// Lazarus W3 (PORTABILITY.md §6) replaced the RNDR-only baseline so the same path runs on RNDR-less targets.
//
// Invariants:
//   - kern_random_seeded() is the readiness signal: false until an
//     unobserved strong source has ever contributed (RNDR, or a pull
//     from a device), monotonic true thereafter. The DTB boot seed and
//     CNTPCT are mixed in but never flip it (KASLR consumes and partly
//     discloses the DTB seed). While false, kern_random_bytes returns -1
//     (fail closed) and SYS_GETRANDOM refuses -- the same contract the
//     RNDR-only baseline held.
//   - The CSPRNG re-keys on every keystream-buffer drain (fast key
//     erasure -> backtracking resistance) and pulls fresh entropy every
//     ~1 MiB served (state-compromise recovery).

#ifndef THYLACINE_RANDOM_H
#define THYLACINE_RANDOM_H

#include <thylacine/types.h>

// Read `len` random bytes from the kernel CSPRNG into `out`.
//
// Returns:
//   len on full success (every requested byte produced).
//   0   if len == 0 (no-op).
//   -1  if the CSPRNG is unavailable OR retries exhausted mid-stream
//       (caller may retry the partial-tail case; v1.0 returns -1 for
//       both since the user-visible distinction would require returning
//       partial counts and the syscall layer prefers atomic results).
//
// Pre-condition: `out` must reference at least `len` bytes of kernel-
// addressable memory. Callers from syscall context use a bounce
// buffer + uaccess_store_u8 per byte for user-VA targets.
long kern_random_bytes(void *out, long len);

// Is the kernel CSPRNG ready to deliver bytes? Returns true iff an
// unobserved strong source has ever seeded the pool (RNDR, or a pull from a
// device); monotonic. kern_random_bytes returns -1 while false.
bool kern_random_seeded(void);

#ifdef KERNEL_TESTS
// Does this CPU implement RNDR (FEAT_RNG)? Fixed at devrandom_init.
bool kern_random_rndr_available(void);
#endif // KERNEL_TESTS

// Pull strong entropy from the devices that this machine has and re-key the
// CSPRNG. Called once at boot (after virtio_init, from kernel/main.c) and
// on the reseed cadence. Says how many bytes each gave: 0 from one that is
// not there or gave nothing (without any, the CSPRNG keeps its prior seed), and whether any
// strong source did, RNDR included.
struct random_pulls { size_t virtio, rng200; bool strong; };
struct random_pulls random_seed_from_devices(void);

#ifdef KERNEL_TESTS
// Words of the BCM2711's generator, as a reseed of a running system pulls them.
bool kern_random_rng200_words(u32 *out, u32 words);
// The strong sources of a reseed give nothing while this is on; the next read reseeds; how
// often the kernel has said that a reseed failed.
void kern_random_strong_off(bool off);
void kern_random_reseed_due(void);
u32 kern_random_reseed_lines(void);
// True iff a virtio-rng pull has ever contributed entropy to the pool.
bool kern_random_virtio_contributed(void);
#endif // KERNEL_TESTS

// Diagnostic: the outcome of the most recent virtio-rng pull. Returns a
// short reason string ("ok" / "no-device" / "negotiate-failed" /
// "vq-create-failed" / "alloc-failed" / "poll-timeout" /
// "all-zero-coherency-miss") and, via *spin_out, the used-ring poll
// iteration count reached. Lets the boot path report WHICH site a failed
// pull hit instead of the historically-misleading "no RNG device" (the
// device is usually present; a transient async-completion miss is the
// real failure mode -- #188).
const char *kern_random_pull_diag(u64 *spin_out);

#ifdef KERNEL_TESTS
// Convert the wall-clock virtio-rng poll budget to CNTPCT ticks for the
// given counter frequency. freq == 0 (CNTFRQ unprogrammed) returns 0 -- the
// poll then has no deadline and the unconditional RNG_VIRTIO_POLL_MAX
// iteration backstop bounds it. Exposed for the unit test (#188); the live
// pull never observes freq == 0 because timer_init() extincts on CNTFRQ == 0.
u64 kern_random_virtio_deadline_ticks(u64 freq);
#endif // KERNEL_TESTS

#endif // THYLACINE_RANDOM_H
