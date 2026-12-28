// IRQ forwarding to KObj_IRQ blocker (P4-G).
//
// Per ARCHITECTURE.md §9.3 + ROADMAP §6.1. The hardware-IRQ → driver
// rendezvous: a userspace driver process holds a KObj_IRQ handle for a
// specific GIC INTID; when the IRQ fires, the kernel's irqfwd dispatch
// wakes a Rendez attached to the KObj_IRQ; the driver thread (kernel-
// internal at v1.0; userspace at P4-I+) returns from kobj_irq_wait.
//
// Edge-triggered: each IRQ fire increments a pending counter; a wait
// returns the count and zeroes it. Multiple IRQs collapsed into one
// wait is the documented contract — drivers handle this by checking
// virtqueue used-ring state (which already encodes "how many entries
// completed") rather than relying on a 1:1 IRQ → wait mapping.
//
// At v1.0 P4-G:
//   - Kernel-internal API only. Userspace driver bindings (handle
//     table integration for KOBJ_IRQ release) land at P4-I+ alongside
//     the first userspace driver.
//   - Single-WAITER per KObj_IRQ (Rendez convention) -- but the handle
//     is shared across a multi-thread Proc's peer Threads, so the
//     `waiting` busy-guard (RW-7 R1-F1) refuses a 2nd concurrent
//     kobj_irq_wait rather than reaching sleep()'s single-waiter
//     extinction. A real multi-subscriber fan-out is Phase 5+ (poll).
//   - One KObj_IRQ owns its INTID exclusively. Sharing one IRQ across
//     multiple subscribers would require a wakeup fan-out; v1.0 each
//     driver gets its own GIC line.
//
// Per ARCH §25.4 the irqfwd path is an audit-trigger surface: the
// closing audit (P4-Z) prosecutes IRQ ordering, ARCH §28 I-19 (note
// delivery causal order) — though notes is its own subsystem (Phase 5+),
// the IRQ → wake atomicity is the same wait/wake protocol pinned by
// scheduler.tla's NoMissedWakeup invariant.

#ifndef THYLACINE_IRQFWD_H
#define THYLACINE_IRQFWD_H

#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/types.h>
struct PciIrq;

// KOBJ_IRQ_MAGIC — sentinel set at kobj_irq_create; checked at every
// public API entry. Sits at offset 0; SLUB freelist write on free
// clobbers it (use-after-free defense, mirrors burrow.c / spoor.c).
#define KOBJ_IRQ_MAGIC 0x4952510DBADC0DECULL

// RW-7 R1-F1: kobj_irq_wait returns this sentinel when a concurrent waiter
// already holds the (single-waiter) Rendez. SYS_IRQ_WAIT maps it to -1. A real
// collapsed-IRQ count can NEVER equal it: kobj_irq_dispatch saturates
// pending_count at 0xFFFFFFFE (RW-7 round-2 F3), so the sentinel value-space is
// disjoint from any real count.
#define KOBJ_IRQ_WAIT_BUSY 0xFFFFFFFFu

// Reserved test SGI for irqfwd. SGI 0 = IPI_RESCHED (P2-Cdc); SGI 1 =
// IPI_IRQFWD_TEST. SGI 14 = IPI_MSI_FAULT; SGI 15 = IPI_IRQ_BARRIER. SGIs 2..13 are available for future
// IPIs (e.g., a TLB shootdown IPI when SMP-aware ASID rollover lands).
#define IPI_IRQFWD_TEST  1u

struct KObj_IRQ {
    u64           magic;        // KOBJ_IRQ_MAGIC
    u32           intid;        // GIC INTID (SGI / PPI / SPI)
    int           ref;          // refcount (kobj_irq_create starts at 1)
    struct PciIrq *pci;          // NULL for raw IRQ, immutable PCI source kind
    bool          level;        // F-A1: DTB-derived trigger. true = level (mask
                                //   on dispatch, unmask by the next WAIT or poll
                                //   that finds nothing counted); false = edge
                                //   (the no-mask fast path). Immutable post-create,
                                //   published before gic_attach -> read lock-free.
    struct Rendez rendez;       // single-waiter; lock guards the fields below
    u32           pending_count; // collapsed-IRQ count since last wait
    bool          waiting;      // RW-7 R1-F1: a kobj_irq_wait holds the slot
    bool          dying;        // RW-7 R1-F2: teardown started; dispatch skips wake
    u32           in_dispatch;  // dispatch pins, under rendez.lock (SGIs may span CPUs)
    struct poll_waiter_list poll_list; // one poll call's hook (the walk is a handler's)
};

// One-time setup: pre-reserve INTIDs owned by kernel-internal callers
// (those that bypass kobj_irq_create and call gic_attach directly —
// virtual timer at INTID 27, IPI_RESCHED at SGI 0). Without this reservation,
// a userspace caller with CAP_HW_CREATE could call kobj_irq_create on
// the same INTID and clobber the kernel's handler slot (R9 F142, P0).
//
// Must be called AFTER gic_init + timer_init (we reserve known
// kernel-claimed INTIDs after they're attached) and BEFORE any
// kobj_irq_create caller can race. boot_main wires it after virtio_init.
void irqfwd_init(void);

// The same reservation for an INTID that the device tree names (the console's, the clock
// chip's alarm). False if it is taken, or not one of this GIC's; then the caller must not attach to
// it. Before gic_msi_init, for a frame whose lines have one that is taken is not used.
bool irqfwd_reserve(u32 intid);

// Allocate a KObj_IRQ + register the GIC handler + enable the IRQ.
// Returns NULL on:
//   - a line a PCI function's routing or the MSI pool holds, or one already
//     claimed (a kernel reservation included): -T_E_BUSY.
//   - an INTID past the GIC's implemented lines: -T_E_INVAL.
//   - a line of which the device tree says two things, or nothing though it has a list of
//     interrupts that cannot be read: -T_E_INVAL, and a line on the console.
//   - SLUB / kmalloc OOM: -T_E_NOMEM.
//   - gic_attach / gic_enable_irq failure: -T_E_INVAL.
// A non-NULL err receives that cause, and 0 on success.
// On success, the kernel will route every fire of `intid` to this
// KObj_IRQ. Caller owns the returned reference; balance with
// kobj_irq_unref / kobj_irq_destroy.
struct KObj_IRQ *kobj_irq_create(u32 intid, int *err);

// Refcount ops. Mirrors burrow_ref / burrow_unref.
void kobj_irq_ref(struct KObj_IRQ *k);

// Decrement ref. If zero: disable, unpublish the weak owner, drain dispatch
// pins, and free. The permanent callback retains no object pointer. After ref 0,
// `k` is INVALID.
void kobj_irq_unref(struct KObj_IRQ *k);

#ifdef KERNEL_TESTS
// Convenience: drop the caller's reference + ensure the IRQ stops
// firing. Equivalent to kobj_irq_unref when the caller holds the only
// reference.
void kobj_irq_destroy(struct KObj_IRQ *k);

// Block until at least one IRQ has fired since the last successful
// wait. Returns the count (always >= 1 on return). The pending counter
// is atomically zeroed before return.
//
// NULL-safe: returns 0 immediately on NULL k.
//
// Spurious wake from a non-IRQ source is ABSENT — sleep's cond loop
// guarantees we only return when pending_count > 0.
u32 kobj_irq_wait(struct KObj_IRQ *k);
#endif // KERNEL_TESTS

// Like kobj_irq_wait, bounded by `timeout_ns` (relative nanoseconds;
// 0 == wait forever, i.e. exactly kobj_irq_wait). On a timeout the return
// is a collapsed count of 0 -- a driver treats 0 the same on timeout as on
// death (re-check the device used-ring and continue / unwind), so the two
// need not be distinguished at the ABI. F-A1 (C): a level driver's timeout
// wake re-checks the device, catching a lost completion instead of hanging
// forever on a never-delivered interrupt. kobj_irq_wait is this with 0.
u32 kobj_irq_wait_timed(struct KObj_IRQ *k, u64 timeout_ns);

// Wake what waits on `k`: its one WAIT and its one poll call. Safe in the handler.
// Follows the change it is for, with no lock held that a wait takes first, and
// the caller holds a reference or a dispatch pin.
void kobj_irq_wake(struct KObj_IRQ *k);

// The KOBJ_IRQ arm of poll (ARCHITECTURE 23.3): POLLIN while a WAIT would return
// an interrupt at once. Takes no count and no ticket, and arms no PCI source; a
// level line of its own GIC interrupt it lets through when nothing is counted, as
// WAIT does. So the driver acknowledges the device before the next look that finds
// nothing counted, a WAIT or a poll: each look before it costs one more fire for the
// same cause, and a thread that goes on looking keeps the one that would acknowledge
// from its CPU. No fire is lost in any order. POLLERR for a faulted PCI endpoint,
// POLLHUP for a revoked one, and POLLERR as well when another poll call is on the
// handle.
short kobj_irq_poll(struct KObj_IRQ *k, short events, struct poll_waiter *pw);

#ifdef KERNEL_TESTS
// Diagnostic: cumulative IRQ counter (every fire ever observed) +
// live KObj_IRQ count.
u64 kobj_irq_total_fires(void);
u64 kobj_irq_live_count(void);
#endif // KERNEL_TESTS

// Diagnostic: is `intid` currently claimed (by a live KObj_IRQ OR by
// kernel-reserved pre-claim from irqfwd_init)? Used by
// driver-crash-recovery tests to verify the release path cleared the
// intid claim after a driver process exited. Returns false for
// out-of-range intid.
bool kobj_irq_intid_claimed(u32 intid);

#ifdef KERNEL_TESTS
// The in-kernel tests' reach into irqfwd.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
void irqfwd_test_dispatch(u32 intid, void *untrusted_arg);
u32  kobj_irq_test_release(void);           // the runner's, as kobj_mmio_test_release
#endif // KERNEL_TESTS

#endif  // THYLACINE_IRQFWD_H
