// Userspace syscall dispatch implementation (P3-Ec).
//
// At v1.0 P3-Ec the syscall surface is intentionally tiny — exits +
// puts. Just enough for an EL0 thread to signal "I ran, and here's the
// result" to the kernel test harness. Phase 5+ adds the full syscall
// surface; each syscall lands in its own TU.

#include <thylacine/syscall.h>
#include <thylacine/9p_attach.h>
#include <thylacine/9p_client.h>          // p9_client_weft (SYS_WEFT_MAP; Weft-6a-2)
#include <thylacine/9p_spoor_transport.h>
#include <thylacine/9p_srvconn_transport.h>
#include <thylacine/9p_wire.h>            // struct p9_weft_geom (Weft-6a-2)
#include <thylacine/burrow.h>
#include <thylacine/caps.h>
#include <thylacine/cons.h>               // cons_output_write (SYS_PUTS; #76)
#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/devramfs.h>
#include <thylacine/devcap.h>
#include <thylacine/devsrv.h>
#include <thylacine/dma_handle.h>
#include <thylacine/elf.h>
#include <thylacine/errno.h>
#include <thylacine/allowance.h>
#include <thylacine/env.h>
#include <thylacine/exec.h>
#include <thylacine/extinction.h>
#include <thylacine/filelock.h>
#include <thylacine/handle.h>
#include <thylacine/image.h>           // D-3: the FILE mmap arm shares exec's Image cache
#include <thylacine/irqfwd.h>
#include <thylacine/pci_irq.h>
#include <thylacine/loom.h>
#include <thylacine/loom_service_syscall.h>
#include <thylacine/memaccount.h>
#include <thylacine/mmio_handle.h>
#include <thylacine/mycelium.h>
#include <thylacine/notes.h>
#include <thylacine/page.h>
#include <thylacine/path.h>    // struct Path (SYS_FD2PATH reads ->s/->len; #66)
#include <thylacine/pts.h>     // the pts registry (SYS_PTY_REGISTER; PTY-1c)
#include <thylacine/pci_handle.h>   // KObj_PCI (SYS_PCI_CLAIM/MAP_BAR/INFO; pci-1c)
#include "../arch/arm64/mmu.h"      // V-2: MAIR_IDX_* for SYS_BURROW_FROM_HOSTMEM
#include <thylacine/hypha.h>
#include <thylacine/waterhole.h>
#include <thylacine/pipe.h>
#include <thylacine/poll.h>
#include <thylacine/perm.h>
#include <thylacine/joey.h>     // boot_mark_complete (SYS_BOOT_COMPLETE)
#include <thylacine/proc.h>
#include <thylacine/random.h>
#include <thylacine/cow.h>          // B-2b: cow_page_set_sole for a sealed region's pages
#include <thylacine/sched.h>
#include <thylacine/spinlock.h>
#include <thylacine/spoor.h>
#include <thylacine/stalk.h>
#include <thylacine/srvconn.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/torpor.h>
#include <thylacine/types.h>
#include <thylacine/vivarium.h>         // the Linux translation table (V-1b branch)
#include <thylacine/vma.h>
#include <thylacine/voucher.h>
#include <thylacine/seat.h>
#include <thylacine/weft.h>             // share_id registry + binding (SYS_WEFT_*; Weft-6a-2)

#include "../arch/arm64/exception.h"
#include "../arch/arm64/timer.h"
#include "../arch/arm64/uaccess.h"
#include "../mm/phys.h"             // B-2b: alloc_user_pages / free_pages for a sealed region
#include "../arch/arm64/uart.h"
#include "../mm/slub.h"
#include <thylacine/visibility.h>

// =============================================================================
// Argument width (ERRORS.md principle 6): every argument arrives as a whole
// register, and one that does not fit the type a handler reads is refused, never
// cast down. tools/check-arg-width.py fails the build on a narrowing cast of a
// raw argument that none of these, or a full-width compare, has checked first.
// =============================================================================

// A descriptor wider than an index names nothing, so the lookup refuses it after
// any check that precedes the lookup. A negative descriptor is refused the same
// way, however its binding extended it.
static hidx_t sys_hidx_arg(u64 raw) {
    return raw > 0x7fffffffull ? (hidx_t)-1 : (hidx_t)raw;
}

// A signed 32-bit argument (a pid, a timeout): its binding sign-extends it, so a
// negative value arrives with its high bits set and fits only as that extension.
static bool sys_s32_arg(u64 raw, s32 *out) {
    if ((s64)raw < -0x80000000ll || (s64)raw > 0x7fffffffll) return false;
    *out = (s32)(s64)raw;
    return true;
}

// A 32-bit word compared bit for bit (torpor's expected value): a binding that
// declares it int sign-extends it and one that declares it unsigned
// zero-extends it, and both name the same word.
static bool sys_word32_arg(u64 raw, u32 *out) {
    u64 hi = raw >> 32;
    if (hi != 0 && !(hi == 0xffffffffull && (raw & 0x80000000ull))) return false;
    *out = (u32)raw;
    return true;
}

// =============================================================================
// SYS_EXITS — terminate calling process.
// =============================================================================
//
// AArch64 ABI: x0 = exit status. Since #91 the low byte (x0 & 0xff)
// becomes p->exit_status VERBATIM, so a native t_exits(N) reaches the
// parent's wait as WEXITSTATUS == N -- matching Linux's (status & 0xff)
// exit semantics. The display exit_msg still tracks the CODE via the
// Plan 9 string convention (0 -> "ok", non-zero -> "fail"), kept for
// /proc and the await string:
//
//   x0 & 0xff == 0  → exits_code(0, "ok")    → p->exit_status = 0
//   x0 & 0xff == N  → exits_code(N, "fail")  → p->exit_status = N
//
// exits_code carries the byte; exits(msg) is the string-only wrapper the
// ~dozen in-kernel exits("...") callers use (msg=="ok" -> 0, else 1).
//
// exits() is __attribute__((noreturn)); this helper inherits the
// no-return semantics. The user thread context is abandoned (its
// kernel stack with the exception_context on it stays around until
// the thread is freed).
__attribute__((noreturn))
static void sys_exits_handler(u64 status) {
    // #91: carry the real low byte (0..255) so a native t_exits(N) -- and a
    // phenotype exit(N) that routes here -- reaches the parent's wait as
    // WEXITSTATUS == N, instead of the pre-#91 collapse to exit_status 0/1. The
    // display msg tracks the CODE, not the raw arg: a status whose low byte is 0
    // is a success even with high bits set, matching Linux (status & 0xff).
    int code = (int)(status & 0xff); // width: the low byte is the status
    exits_code(code, code ? "fail" : "ok");
    // Unreachable -- exits_code() is noreturn.
    extinction("sys_exits returned");
}

// SYS_EXIT_GROUP / POSIX exit_group(2) (ARCH §7.9.1, invariant I-24).
// Terminate the WHOLE Proc -- cascade peer-Thread termination -- not just the
// calling Thread. proc_group_terminate flags the Proc + wakes torpor sleepers
// + IPI-kicks running peers so each self-exits at its EL0-return die-check;
// then this Thread exits via thread_exit_self, which honors the recorded
// group_exit_msg for the last-Thread-out ZOMBIE status. A single-thread Proc
// is equivalent to exits(status). Replaces the v1.0 path where _Exit /
// exit_group routed to SYS_EXITS and extincted the kernel on live peers.
__attribute__((noreturn))
static void sys_exit_group_handler(u64 status) {
    struct Thread *t = current_thread();
    struct Proc   *p = (t && t->magic == THREAD_MAGIC) ? t->proc : NULL;
    // #91: the real low byte reaches the parent's wait as WEXITSTATUS == N (the
    // load-bearing path -- busybox / musl exit via exit_group). The display msg
    // tracks the code, not the raw arg (see sys_exits_handler).
    int code = (int)(status & 0xff); // width: the low byte is the status
    const char *msg = code ? "fail" : "ok";
    if (p && p->magic == PROC_MAGIC) {
        // proc_group_terminate's contract is g_proc_table_lock, which
        // serializes group terminations (its walk takes p->threads_lock
        // itself, ARCH 7.3.1). Acquire it around the call and RELEASE before
        // thread_exit_self -- thread_exit_self re-acquires it for the last-out
        // ZOMBIE transition (spinlocks are not recursive).
        //
        // An exec by another thread holds the Proc (ARCH 7.3.3): this thread is
        // doomed and leaves alone, as Linux's do_group_exit does. A claim made
        // after this read is abandoned by the group death below, as a kill
        // during a claim abandons it: the order of an exit_group that came first.
        irq_state_t s = proc_table_lock_acquire();
        if (!proc_exec_dooms(p, t))
            proc_group_terminate_code(p, code, msg);
        proc_table_lock_release(s);
    }
    // Exit the caller (a Thread of p). thread_exit_self validates current /
    // proc state + extincts on kproc / corruption, mirroring sys_exits_handler.
    thread_exit_self();
    // Unreachable -- thread_exit_self is noreturn.
    extinction("sys_exit_group returned");
}

#ifdef KERNEL_TESTS
// Test hook: exit_group from a kernel-entry thread of the Proc under test.
void sys_exit_group_for_test(u64 status) {
    sys_exit_group_handler(status);
}
#endif

// =============================================================================
// SYS_PUTS — write `len` bytes to UART.
// =============================================================================
//
// AArch64 ABI: x0 = pointer to bytes; x1 = length.
//
// v1.0 sanity bounds:
//   - len <= 4096 (one page; reject larger as obvious garbage / reserved
//     for Phase 5+ where userspace uses iovec for larger writes).
//   - buf NULL rejected.
//   - buf + len must lie entirely within the user-VA half (TTBR0 range,
//     low VAs) — see SYS_PUTS_USER_VA_TOP. Closes R7 F127: without this,
//     EL0 can pass a kernel-half VA (TTBR1 range) and the kernel's
//     dereference walks via TTBR1 → reads kernel memory → leaks bytes
//     out the UART. PAN/SPAN are not configured at v1.0; the bound
//     check is the privilege boundary on this surface.
//
// R12-uaccess: bytes are read one at a time via uaccess_load_u8, the
// kernel-side fault-recoverable primitive (arch/arm64/uaccess.S). The
// asm primitive's ldrb fires a translation fault if the user page is
// in a VMA but not yet PTE-installed; exception_sync_curr_el catches
// the fault, calls userland_demand_page to install the PTE, and
// resumes the load. If no VMA covers the page (or any other
// unrecoverable condition), the fault dispatcher transfers control
// to the primitive's fixup label which returns -1, and SYS_PUTS
// propagates that as its overall -1 return. Pre-R12, userspace
// crates carried pretouch_rodata_pages() to read each .rodata page
// from EL0 before calling SYS_PUTS — that workaround is now retired.

// R12-uaccess F210 close: SYS_PUTS now uses the canonical
// UACCESS_USER_VA_TOP (= USER_VA_TOP = 1ull << 47) as the syscall-layer
// bound, matching the dispatcher's user-VA recovery range. Pre-fix,
// SYS_PUTS_USER_VA_TOP was 0x0001000000000000ull (= 1ull << 48): EL0
// could pass buf_va in [2^47, 2^48), pass the syscall-level check,
// fault inside uaccess_load_u8's ldrb, and the dispatcher's
// `fi.vaddr < UACCESS_USER_VA_TOP` check would FAIL (since the FAR
// was ≥ 2^47), routing to arch_fault_handle's "unhandled kernel
// translation fault" extinction. EL0 thus extincted the kernel
// without any capability. Closes also R7 F127 with the tighter
// bound. ARM IHI 0487 D5.2.4: with 48-bit VAs and no TBI, valid
// TTBR0 addresses occupy bits [46:0]; bit 47 is the TTBR selector.

// #76: SYS_PUTS routes through the console's writer -- the ONE console-output
// implementation (#57b) -- instead of its own byte-by-byte uart_putc loop.
//
// The loop was the pre-P1-F shape #75 exists to eliminate, left behind in this
// caller when P1-F converted cons_output_write. SYS_PUTS is the native
// diagnostic channel (83 binaries reach it via libthyla_rs::t_putstr /
// libt::t_puts), so the defect was not niche -- it carried TWO:
//
//   1. NO WRITER ROLE. uart_putc is lock-free, so a SYS_PUTS interleaved at
//      BYTE granularity with a concurrent /dev/cons writer -- which does hold
//      the role -- and with peer SYS_PUTS callers. Observed live: an LS-CI
//      login prompt came out as `patapestrssyd: mworodd:e`, i.e. "password: "
//      (login, via fd 1 -> cons_output_write) shredded byte-for-byte against
//      "tapestryd: mode " (tapestryd, via t_putstr). A role that only some
//      writers take excludes nobody.
//
//   2. NO DRAIN TAP. cons_drain_tap fires from cons_emit / cons_emit_wait
//      only, so nothing written via SYS_PUTS ever reached the G-4 renderer:
//      the whole native diagnostic stream was INVISIBLE on the graphical
//      console while appearing normally on serial.
//
// Routing here fixes both at once, and the ONLCR that comes with it is
// required rather than incidental: (2) newly exposes this output to aurora,
// whose VT does not synthesize CR on LF (#36), so bare-LF writes would
// staircase the moment they became visible.
//
// The copy-in happens BEFORE the role is claimed, deliberately. Faulting a
// user page can sleep, and holding the console role across an unbounded
// page-in would stall every other console writer behind it; staging first
// bounds the role to the emit. This is the CF-3 A byte-I/O staging shape
// (`u8 scratch[SYS_RW_STACK]` + one bulk uaccess), and SYS_PUTS's existing
// 4096 cap already equals SYS_RW_STACK -- naming the constant makes the
// buffer and the cap the same fact instead of two that agree today.
static s64 sys_puts_handler(u64 buf_va, u64 len) {
    // It needs no name, so nothing else stands between a confined Proc and the terminal
    // that a password is typed at.
    struct Thread *t = current_thread();
    if (!t || proc_confined(t->proc)) return -(s64)T_E_ACCES;
    if (len == 0)            return 0;
    if (len > SYS_RW_STACK)  return -1;
    if (buf_va == 0)         return -1;

    // R7 F127 close + R12-uaccess F210 close: reject any VA outside
    // the user half. Overflow-safe: if buf_va + len wraps past
    // UINT64_MAX, that's also a reject. The bound is identical to
    // burrow_map's USER_VA_TOP and the uaccess dispatcher's
    // UACCESS_USER_VA_TOP; if any of the three drift, the
    // _Static_assert in arch/arm64/uaccess.c trips at build time.
    if (buf_va >= UACCESS_USER_VA_TOP)               return -1;
    if (buf_va + len < buf_va)                        return -1;
    if (buf_va + len > UACCESS_USER_VA_TOP)           return -1;

    // Stage the whole buffer into kernel memory first. uaccess_copy_in
    // returns 0, or -1 if the fault dispatcher couldn't demand-page the
    // user VA (no VMA / perm denied / OOM during sub-table alloc); on -1
    // the buffer's tail is unspecified, so -1 is a whole-op EFAULT here
    // and nothing is emitted. Emitting nothing on a partial fault is a
    // deliberate improvement on the old loop, which pushed the readable
    // prefix to the console before failing.
    u8 scratch[SYS_RW_STACK];
    if (uaccess_copy_in(scratch, buf_va, len) != 0) return -1;

    // Role-held, ring-buffered, ONLCR-cooked, and drain-tapped unless the
    // renderer has asked for the log to stay off its screen (cons_log_write):
    // one console, one writer discipline.
    //
    // The return may now be SHORT (< len) where it was previously len-or-
    // -1: cons_output_write cuts a write off on the #67 stalled-consumer
    // deadline or a #811 death, and reporting that honestly is strictly
    // better than claiming bytes we dropped. No caller inspects the count
    // (every t_puts/t_putstr use in usr/ is for side effect), so this
    // widens the contract without breaking a consumer. A negative return
    // stays -1 so the "any negative is failure" reading is unchanged.
    long w = cons_log_write(scratch, (long)len);
    return (w < 0) ? -1 : (s64)w;
}

// =============================================================================
// SYS_MMIO_CREATE — allocate a KObj_MMIO handle for a PA range (P4-Ib).
// =============================================================================
//
// AArch64 ABI: x0 = pa, x1 = size, x2 = rights.
//
// Capability-gated per specs/handles.tla::HwHandleImpliesCap:
//   `caller->caps & CAP_HW_CREATE` must be non-zero. v1.0 only kproc
//   has this cap; rfork'd children inherit CAP_NONE.
//
// PA-range exclusivity per specs/handles.tla::HwResourceExclusive:
//   kobj_mmio_create rejects overlap with an existing claim.
//
// Returns: hidx_t (>=0) on success; -T_E_ACCES with no CAP_HW_CREATE, for a
// range outside a narrowed allowance, or when a revoke wins the race to the
// commit; -T_E_MFILE on a full handle table; -T_E_INVAL for bad rights or a
// bad, out-of-IPS or RAM range; -T_E_BUSY for an overlap (a kernel
// reservation included); -T_E_NOSPC for a full claim table; -T_E_NOMEM for
// OOM.
static s64 sys_mmio_create_handler(u64 pa, u64 size, u64 rights) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    // P4-Ib HwHandleImpliesCap: require CAP_HW_CREATE. The bug class
    // BuggyHwCreateNoCap is rejected here.
    // R9 F146 / RW-5 R3-F4: atomic load of p->caps. There IS a cross-thread
    // writer now -- proc_become_legate (the A-4a clearance redeem) does an
    // __atomic_fetch_or on a sibling thread's caps -- so the ACQUIRE load is
    // load-bearing, not just future-proofing. ldar is one instruction on aarch64.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;

    // Validate rights early so a buggy caller doesn't allocate a KObj
    // we'll have to immediately free.
    if (rights == 0 || (rights & ~(u64)RIGHT_ALL))   return -T_E_INVAL;
    // A range that is none is EINVAL whatever the caller's allowance.
    if (size == 0 || pa + size < pa)                 return -T_E_INVAL;

    // I-34 CreateBegin (specs/allowance.tla): if the caller carries a NARROWED
    // hardware allowance, [pa, pa+size) must lie within it. A broad (NULL)
    // allowance -- the warden + the existing trusted servers -- passes here;
    // the kobj_mmio_create I-5 reservation below still bounds it.
    if (!allowance_permits(p, HW_RES_MMIO, pa, size))  return -T_E_ACCES;

    // P4-Ib HwResourceExclusive enforced by kobj_mmio_create: returns
    // NULL on overlap, bad alignment, size 0, OOM, or table-full.
    int err = 0;
    struct KObj_MMIO *k = kobj_mmio_create(pa, (size_t)size, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install under the allowance re-check, so a concurrent
    // proc_revoke_allowance (DeviceRemoved) aborts this create instead of
    // leaking a handle through a being-revoked allowance.
    hidx_t h = allowance_handle_alloc(p, KOBJ_MMIO, (rights_t)rights, k);
    if (h < 0) {
        // Rollback the kobj_mmio_create. The PA-range claim is held
        // until kobj_mmio_unref drops the refcount; we MUST release
        // it so the caller's retry (or another driver's create) can
        // succeed.
        kobj_mmio_unref(k);
        return h;
    }
    return (s64)h;
}

// =============================================================================
// SYS_IRQ_CREATE — allocate a KObj_IRQ handle for an INTID (P4-Ib).
// =============================================================================
//
// AArch64 ABI: x0 = intid, x1 = rights.
//
// Same cap-gating + exclusivity semantics as SYS_MMIO_CREATE, and the same
// answers: -T_E_ACCES for no capability, an INTID outside a narrowed allowance
// or a revoke at the commit, -T_E_MFILE for a full table; -T_E_INVAL for bad
// rights, an SGI or PPI, or an INTID past the GIC; -T_E_BUSY for a line already
// claimed or held by a PCI function's routing, the MSI pool or the kernel;
// -T_E_NOMEM for OOM.
static s64 sys_irq_create_handler(u64 intid, u64 rights) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    // R9 F146 / RW-5 R3-F4: atomic load of p->caps. There IS a cross-thread
    // writer now -- proc_become_legate (the A-4a clearance redeem) does an
    // __atomic_fetch_or on a sibling thread's caps -- so the ACQUIRE load is
    // load-bearing, not just future-proofing. ldar is one instruction on aarch64.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;
    if (rights == 0 || (rights & ~(u64)RIGHT_ALL))   return -T_E_INVAL;
    if (intid > (u64)0xFFFFFFFFu)                    return -T_E_INVAL;

    // R9 F145 (P1) close: SGI/PPI (intid < 32) are kernel-only at
    // v1.0. SGI 0..15 carry IPIs (resched, future shootdown). PPI
    // 16..31 host per-CPU peripherals (timer at 30, virt timer).
    // SGI disable is per-CPU at the redistributor; the global claim
    // table can't represent the per-CPU semantics correctly, and the
    // kernel needs exclusive control over these for scheduler /
    // timer correctness. Drivers register for SPIs (intid >= 32) only.
    // R9 F142 (P0) reinforcement: even with the irqfwd_init kernel
    // reservation (above), this syscall-layer check makes the
    // restriction explicit at the API boundary.
    if (intid < 32)                                  return -T_E_INVAL;

    // I-34 CreateBegin (specs/allowance.tla): a NARROWED allowance must list
    // this INTID. A broad (NULL) allowance -- the warden + the trusted servers
    // -- passes; the kobj_irq_create reservation below still bounds it.
    if (!allowance_permits(p, HW_RES_IRQ, intid, 0))   return -T_E_ACCES;

    // INTID exclusivity enforced by kobj_irq_create's intid_try_claim
    // (P4-Ib addition); returns NULL on already-claimed / OOM /
    // gic_attach failure.
    int err = 0;
    struct KObj_IRQ *k = kobj_irq_create((u32)intid, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install under the allowance re-check (revoke race).
    hidx_t h = allowance_handle_alloc(p, KOBJ_IRQ, (rights_t)rights, k);
    if (h < 0) {
        kobj_irq_unref(k);
        return h;
    }
    return (s64)h;
}

// =============================================================================
// SYS_IRQ_WAIT — block until at least one IRQ has fired since last wait.
// =============================================================================
//
// AArch64 ABI: x0 = handle index, x1 = timeout in nanoseconds (0 = wait
// forever). F-A1 (C): a nonzero timeout bounds a lost completion -- the wait
// then returns count 0 (indistinguishable from death at the ABI, which is
// intended: both mean "no IRQ to service; re-check the device or unwind").
//
// Returns: count of collapsed IRQs that fired (always >= 1), 0 on timeout,
// or (u64)-1 on bad handle / wrong kind / missing right.
static s64 sys_irq_wait_handler(u64 hraw, u64 timeout_ns) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // handle_get bounds the number. A cast to hidx_t would not saturate but
    // drop the high word, so 2^32 + h would name handle h; sys_hidx_arg turns
    // a value wider than an index into -1, which handle_get refuses.
    // #844: handle_get takes a snapshot + HOLDS a ref on the obj (k) under the
    // handle-table lock, so the ref is live across the blocking kobj_irq_wait
    // even if a sibling thread closes this slot concurrently. This subsumes
    // the old explicit kobj_irq_ref/unref borrow (R9 F143): the snapshot's ref
    // IS the borrow now. handle_put on every exit drops it.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(hraw), &hh) < 0)  return -1;
    if (hh.kind != KOBJ_IRQ)               { handle_put(&hh); return -1; }

    // RIGHT_SIGNAL gates waits on KObj_IRQ — a holder without SIGNAL can pass
    // the handle around (future Phase 5+ transfer) but not consume IRQs.
    if ((hh.rights & RIGHT_SIGNAL) == 0)   { handle_put(&hh); return -1; }

    struct KObj_IRQ *k = (struct KObj_IRQ *)hh.obj;
    if (!k)                                { handle_put(&hh); return -1; }

    u32 count = kobj_irq_wait_timed(k, timeout_ns);
    handle_put(&hh);
    // RW-7 R1-F1: a 2nd concurrent waiter on the single-waiter KObj_IRQ is
    // refused (would otherwise extinct the kernel at sleep's single-waiter
    // assert). Surface it as the same -1 error a bad handle returns.
    if (count == KOBJ_IRQ_WAIT_BUSY) return -1;
    return (s64)count;
}

// =============================================================================
// SYS_MMIO_MAP — install a user-VA mapping for a KObj_MMIO handle (P4-Ic2).
// =============================================================================
//
// AArch64 ABI: x0 = handle index, x1 = vaddr, x2 = prot.
//
// Validates the handle (KOBJ_MMIO + RIGHT_MAP), bounds the requested
// prot by the handle's rights (a holder without RIGHT_WRITE can't map
// RW), creates a BURROW_TYPE_MMIO Burrow wrapping the KObj_MMIO,
// installs a VMA via burrow_map, and drops the construction reference
// (transferring ownership to the VMA's mapping ref). The actual PTE
// installation happens lazily via userland_demand_page on first access.
//
// Returns 0 on success, -1 on:
//   - NULL Proc / corrupted Proc (handler entry guard)
//   - cap-missing CAP_HW_CREATE (defense-in-depth — spec invariant
//     HwHandleImpliesCap already requires the cap to hold the handle)
//   - bad handle (out of range, wrong kind, missing RIGHT_MAP)
//   - prot exceeds handle rights (e.g., WRITE without RIGHT_WRITE)
//   - prot has EXEC set (MMIO is not executable; ARM ARM B2.7.2)
//   - prot == 0 (must have at least READ)
//   - burrow_create_mmio OOM
//   - burrow_map failure (overlap with existing VMA, vaddr misalign,
//     overflow, SLUB OOM for the Vma struct)
static s64 sys_mmio_map_handler(u64 hraw, u64 vaddr, u64 prot_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // Defense-in-depth: hw-handle ownership implies CAP_HW_CREATE per
    // spec invariant HwHandleImpliesCap. If a future path violates the
    // invariant (handle held without cap), the syscall layer catches
    // it before the mapping is installed.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;

    // #844: handle_get snapshots the slot + HOLDS a ref on the obj (km) under
    // the handle-table lock, so km cannot be freed by a sibling handle_close
    // between the read and burrow_create_mmio (which takes its OWN kobj_mmio
    // ref). The ref is held until handle_put below so km->size stays valid
    // across burrow_map. handle_put on EVERY exit path.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(hraw), &hh) < 0)  return -1;
    if (hh.kind != KOBJ_MMIO)              { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_MAP) == 0)      { handle_put(&hh); return -1; }

    // Bound requested prot by the handle's rights. R+W → handle must have
    // RIGHT_WRITE; R → handle must have RIGHT_READ. EXEC is rejected entirely
    // for MMIO mappings (device-memory PTEs aren't usefully executable).
    if (prot_raw > 0xffffffffull)                    { handle_put(&hh); return -T_E_INVAL; }
    u32 prot = (u32)prot_raw;
    if (prot == 0)                                   { handle_put(&hh); return -1; }
    if (prot & ~(u32)(VMA_PROT_READ | VMA_PROT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_WRITE) && !(hh.rights & RIGHT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_READ)  && !(hh.rights & RIGHT_READ))  { handle_put(&hh); return -1; }

    // R10 F155 (P2) close: AArch64 has no write-only AP encoding
    // (AP[2:1] = {00=RW EL1, 01=RW any, 10=RO EL1, 11=RO any} — no
    // W-only state per ARM ARM D5.4.1). A `prot=VMA_PROT_WRITE` only
    // request would result in a fully-RW PTE, breaking the rights
    // claim ("caller can write but not read this device"). Reject the
    // construct so the rights model and the actual PTE always agree.
    if ((prot & VMA_PROT_WRITE) && !(prot & VMA_PROT_READ)) { handle_put(&hh); return -1; }

    struct KObj_MMIO *km = (struct KObj_MMIO *)hh.obj;
    if (!km)                               { handle_put(&hh); return -1; }
    if (km->magic != KOBJ_MMIO_MAGIC)      { handle_put(&hh); return -1; }

    // Create the Burrow. handle_count=1 is the construction reference.
    struct Burrow *b = burrow_create_mmio(km);
    if (!b)                                { handle_put(&hh); return -1; }

    // Install the VMA via burrow_map. On success, mapping_count is
    // incremented (matches anon flow); we then drop the construction
    // reference, transferring ownership to the VMA. On failure, drop
    // the construction reference which (since mapping_count is still
    // 0) triggers burrow_free_internal and releases the kobj_mmio ref.
    //
    // P6 #713 vma_lock audit F1: burrow_map walks + splices p->as->vmas
    // (vma_insert), so it MUST hold p->as->lock -- same discipline as
    // SYS_BURROW_ATTACH. Without it a sibling thread's fault-path
    // vma_lookup (or another mapper) races this vma_insert. Lock order
    // as->lock -> buddy zone->lock holds (burrow_unref-on-failure ->
    // free_pages). burrow_create_mmio stays outside (no VMA touch).
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, vaddr, km->size, prot);
    if (rc < 0) {
        burrow_unref(b);
        spin_unlock(&p->as->lock);
        handle_put(&hh);
        return -1;
    }
    burrow_unref(b);
    spin_unlock(&p->as->lock);
    handle_put(&hh);
    return 0;
}

// =============================================================================
// SYS_DMA_CREATE — allocate a KObj_DMA handle for a contiguous DMA buffer (P4-Ic5b1b).
// =============================================================================
//
// AArch64 ABI: x0 = size, x1 = rights.
//
// Capability-gated per specs/handles.tla::HwHandleImpliesCap:
//   `caller->caps & CAP_HW_CREATE` must be non-zero (mirrors MMIO/IRQ).
//
// Size constraints: > 0, page-aligned at create-time (kobj_dma_create
// page-aligns up), <= KOBJ_DMA_MAX_SIZE (1 MiB at v1.0). The kernel
// chooses the PA via alloc_pages — distinct from MMIO where the caller
// specifies the PA.
//
// Returns: hidx_t (>=0) on success; -T_E_ACCES with no CAP_HW_CREATE, for a
// size over a narrowed allowance's dma_max, or when a revoke wins the race to
// the commit; -T_E_MFILE on a full handle table; -T_E_INVAL for bad rights or a
// size of 0 or over the envelope; -T_E_NOMEM for OOM. The weave and GPU-BO
// mints answer the same.
static s64 sys_dma_create_handler(u64 size, u64 rights) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    // HwHandleImpliesCap: require CAP_HW_CREATE. Acquire-fence load
    // matches the R9 F146 discipline used in sys_mmio_create /
    // sys_irq_create — future-proofs against Phase 5+ paths where a
    // peer thread may mutate caps.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;

    // Validate rights early. Reject empty + reject bits outside
    // RIGHT_ALL. RIGHT_DMA is the natural marker for DMA-capable
    // handles but isn't structurally required at create time — the
    // userspace driver decides what it needs at map time.
    if (rights == 0 || (rights & ~(u64)RIGHT_ALL))   return -T_E_INVAL;

    // Bound size against u64 → size_t conversion. size_t is 64-bit on
    // aarch64; the comparison is safe.
    if (size == 0)                                   return -T_E_INVAL;

    // I-34 CreateBegin (specs/allowance.tla): a NARROWED allowance bounds the
    // per-buffer DMA size (dma_max; 0 = no DMA permitted). A broad (NULL)
    // allowance -- the warden + the trusted servers -- passes (bounded by
    // KOBJ_DMA_MAX_SIZE below). The cumulative per-driver DMA-pool budget is a
    // documented v1.x refinement composing with the #65 resource floor: it is
    // the resource-DoS axis, not the I-34 cross-device-authority axis (DMA
    // buffers are the driver's OWN kernel memory, never another device's regs).
    if (!allowance_permits(p, HW_RES_DMA, size, 0))  return -T_E_ACCES;

    int err = 0;
    struct KObj_DMA *k = kobj_dma_create((size_t)size, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install under the allowance re-check (revoke race).
    hidx_t h = allowance_handle_alloc(p, KOBJ_DMA, (rights_t)rights, k);
    if (h < 0) {
        // Rollback: release the page chunk back to buddy. Mirrors the
        // sys_mmio_create rollback for the same reason — the proc never
        // received a handle, so the construction reference must be
        // dropped here.
        kobj_dma_unref(k);
        return h;
    }
    return (s64)h;
}

// =============================================================================
// SYS_DMA_CREATE_WEAVE — mint a share-admissible device-passive DMA weave (G-2).
// =============================================================================
//
// AArch64 ABI: x0 = size, x1 = rights. The TAPESTRY.md §18.1 weave-backing
// mint (ABI user-signed-off 2026-07-19): byte-for-byte the SYS_DMA_CREATE
// contract — the SAME CAP_HW_CREATE gate, the SAME I-34 allowance
// CreateBegin/CreateCommit pair (a narrowed driver's dma_max bounds weave
// creates identically) — differing only in the size envelope
// (KOBJ_DMA_WEAVE_MAX_SIZE) and the kernel-minted `weave` subtype bit on the
// returned KObj_DMA. See the syscall.h doc block for why this is a separate
// number rather than a flags widening of SYS_DMA_CREATE.
static s64 sys_dma_create_weave_handler(u64 size, u64 rights) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;
    if (rights == 0 || (rights & ~(u64)RIGHT_ALL))   return -T_E_INVAL;
    if (size == 0)                                   return -T_E_INVAL;

    // I-34 CreateBegin (the sys_dma_create_handler discipline): the allowance
    // dma_max axis sees the FULL weave size — a narrowed driver cannot mint a
    // weave larger than its conferred per-buffer bound.
    if (!allowance_permits(p, HW_RES_DMA, size, 0))  return -T_E_ACCES;

    int err = 0;
    struct KObj_DMA *k = kobj_dma_create_weave((size_t)size, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install under the allowance re-check (revoke race).
    hidx_t h = allowance_handle_alloc(p, KOBJ_DMA, (rights_t)rights, k);
    if (h < 0) {
        kobj_dma_unref(k);
        return h;
    }
    return (s64)h;
}

// =============================================================================
// SYS_DMA_CREATE_GPU_BO — mint a share-admissible GPU buffer (Warp-2, §6.1).
// =============================================================================
//
// AArch64 ABI: x0 = size, x1 = rights. Byte-for-byte the weave handler above
// -- the SAME CAP_HW_CREATE gate + I-34 CreateBegin/CreateCommit pair --
// differing only in the envelope and the minted subtype bit. See the
// syscall.h doc block for the separate-number rationale and the GPU BO's
// distinct device-WRITTEN safety argument.
static s64 sys_dma_create_gpu_bo_handler(u64 size, u64 rights) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;
    if (rights == 0 || (rights & ~(u64)RIGHT_ALL))   return -T_E_INVAL;
    if (size == 0)                                   return -T_E_INVAL;

    // I-34 CreateBegin: the allowance dma_max axis sees the FULL BO size -- a
    // narrowed driver cannot mint a BO larger than its conferred bound.
    if (!allowance_permits(p, HW_RES_DMA, size, 0))  return -T_E_ACCES;

    int err = 0;
    struct KObj_DMA *k = kobj_dma_create_gpu_bo((size_t)size, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install under the allowance re-check (revoke race).
    hidx_t h = allowance_handle_alloc(p, KOBJ_DMA, (rights_t)rights, k);
    if (h < 0) {
        kobj_dma_unref(k);
        return h;
    }
    return (s64)h;
}

// V-2 (audit F2): resolve + bounds-check a hostmem BAR subrange. Pure (no Proc /
// handle state) so the security-load-bearing shm-scan + OOB rejects + base_pa
// arithmetic are unit-testable directly (test_weft_hostmem_resolve). Returns 0 +
// *base_pa_out on success; -1 on a bad shmid, a zero/unaligned length, a miss, or
// an OOB subrange. Non-wrapping bounds: offset <= shm.length and length <=
// shm.length - offset, and discovery pins shm.offset + shm.length <= bar.size,
// so base_pa + length never escapes the BAR (I-45).
VISIBLE_IF_KERNEL_TESTS
int hostmem_resolve_subrange(const struct KObj_PCI *k, u64 shmid, u64 offset,
                             u64 length, u64 *base_pa_out) {
    if (!k || !base_pa_out)                          return -1;
    if (length == 0)                                 return -1;
    if (shmid > 0xffu)                               return -1;   // shmid is a u8
    if ((offset & (PAGE_SIZE - 1)) || (length & (PAGE_SIZE - 1))) return -1;
    for (u32 s = 0; s < PCI_SHM_COUNT; s++) {
        if (!k->shm[s].present || k->shm[s].shmid != (u8)shmid) continue;
        u8 bar = k->shm[s].bar;
        if (bar >= PCI_BAR_COUNT || !k->bars[bar].present)      return -1;  // malformed
        if (offset > k->shm[s].length)                          return -1;  // OOB start
        if (length > k->shm[s].length - offset)                 return -1;  // OOB extent
        u64 bar_offset = k->shm[s].offset + offset;
        if (bar_offset < offset || !kobj_pci_user_range(k, bar, bar_offset, length)) return -1;
        *base_pa_out = k->bars[bar].pa + bar_offset;
        return 0;
    }
    return -1;   // no window with this shmid
}

// =============================================================================
// SYS_BURROW_FROM_HOSTMEM — mint a Burrow over a PCI hostmem BAR subrange and
// map it into the caller (Warp-6 V-2; GPU-DESIGN §6.2.1).
// =============================================================================
//
// Authority is owning the pci_handle claim: KOBJ_PCI is in KOBJ_KIND_HW_MASK
// (I-5 non-transferable), so a KOBJ_PCI handle in p's table IS proof p owns the
// claim -- no CAP_HW_CREATE (unlike the *_CREATE mints, which forge a NEW hw
// object; this only re-exposes memory the claim already owns). I-45: the map
// reaches only the named BAR subrange of the caller's own claim, at a
// cacheable/NC attribute conveying zero hardware authority. I-32: the caller's
// page-budget is NOT charged (BAR pages, not RAM); a CLIENT that later maps this
// via burrow_share_into is charged its own shared_map_pages.
static s64 sys_burrow_from_hostmem_handler(u64 pci_hraw, u64 shmid, u64 offset,
                                           u64 length, u64 cache_policy) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // ABI cache policy -> kernel MAIR index (the boundary translation).
    u8 mair_idx;
    switch (cache_policy) {
    case T_CACHE_CACHED:                mair_idx = MAIR_IDX_NORMAL_WB; break;
    case T_CACHE_WC:
    case T_CACHE_UNCACHED:              mair_idx = MAIR_IDX_NORMAL_NC; break;
    default:                            return -1;
    }

    // Resolve + validate ownership of the PCI claim (the sys_pci_map_bar_handler
    // block). The held handle keeps k alive across burrow_create_hostmem (which
    // takes its OWN kobj_pci ref); handle_put balances every exit.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(pci_hraw), &hh) < 0) return -1;
    if (hh.kind != KOBJ_PCI)            { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_MAP) == 0)   { handle_put(&hh); return -1; }
    struct KObj_PCI *k = (struct KObj_PCI *)hh.obj;
    if (!k)                             { handle_put(&hh); return -1; }
    if (k->magic != KOBJ_PCI_MAGIC)     { handle_put(&hh); return -1; }

    // Resolve + bounds-check the subrange (F2: the pure, unit-tested core --
    // shmid select, page-align + OOB rejects, base_pa = bar.pa + window offset +
    // caller offset, bounded within the BAR).
    u64 base_pa;
    if (hostmem_resolve_subrange(k, shmid, offset, length, &base_pa) != 0) {
        handle_put(&hh);
        return -1;
    }

    // Mint the hostmem Burrow (handle_count=1 construction ref). base_pa must be
    // page-aligned (bars[].pa is; offset is; a non-page-aligned window offset is
    // rejected inside create).
    struct Burrow *b = burrow_create_hostmem(k, base_pa, (size_t)length, mair_idx);
    if (!b)                             { handle_put(&hh); return -1; }

    // Place + map into the caller's burrow-attach window (auto VA, the weft-map
    // shape). burrow_map takes the mapping ref; drop the construction ref so the
    // VMA owns the Burrow (mapping_count=1 keeps it alive). The whole
    // find-gap -> map runs under p->as->lock (the #713 vmas-mutator rule).
    spin_lock(&p->as->lock);
    u64 va;
    if (vma_find_gap(p, (size_t)length, EXEC_USER_BURROW_BASE,
                     EXEC_USER_BURROW_TOP, &va) != 0) {
        spin_unlock(&p->as->lock);
        burrow_unref(b);
        handle_put(&hh);
        return -1;
    }
    if (burrow_map(p, b, va, (size_t)length, VMA_PROT_RW) != 0) {
        spin_unlock(&p->as->lock);
        burrow_unref(b);
        handle_put(&hh);
        return -1;
    }
    burrow_unref(b);                    // drop construction ref; VMA owns it
    spin_unlock(&p->as->lock);
    handle_put(&hh);
    return (s64)va;
}

// =============================================================================
// SYS_HOSTMEM_REFCOUNT — read a hostmem Burrow's TOTAL #847 reference count
// (handle_count + mapping_count) (Warp-6 V-3b-1c-2b F2; WARP-V3-DESIGN.md 0.11.3).
// =============================================================================
//
// Read-only. Resolves [va, va+len) to a SINGLE BURROW_TYPE_HOSTMEM VMA the
// CALLER owns (vma_lookup searches only p's own AddrSpace, so ownership is
// structural -- a caller can only count a hostmem burrow it maps) and returns
// handle_count + mapping_count: EVERY live reference on the host-visible ring
// backing -- the caller's own mapping PLUS any weft-shared client's mapping AND
// its transferred registration pin (a handle_count ref). Because the caller maps
// the burrow, the sum is always >= 1, and == 1 iff the ONLY reference is the
// caller's single mapping. This is image.c's kernel-side eviction predicate
// (handle_count==1 && mapping_count==0) folded to one value for the tapestryd
// side, where the caller holds the mapping instead of the handle.
//
// Why the SUM, not mapping_count alone (the audit F1 correction): a client's map
// is COMMITTED at the claim (weft_share_claim_from), which consumes the share and
// TRANSFERS the registration pin to the client -- a handle_count ref -- and
// returns BEFORE burrow_share_into bumps mapping_count later in the same
// SYS_WEFT_MAP. In that window a client is irrevocably going to map GPA(off) yet
// mapping_count still reads 1. A reclaim keyed on mapping_count==1 would free the
// offset under that pending map (a cross-client alias). The transferred pin makes
// the sum >= 2, so the SUM excludes the in-flight claimant exactly as image.c's
// handle_count half does.
//
// It leaks nothing but the number: no kernel address, no other Proc, no per-kind
// breakdown. Refuses (-T_E_INVAL) a va that does not resolve, a VMA not fully
// covering [va, va+len), or a non-HOSTMEM burrow.
//
// Still a racy snapshot: coherent at the instant it is read (both counts under
// v->lock, round-2 F1), but a later claim could bump it. It is a SAFE reclaim
// basis ONLY under tapestryd's ref-discipline: disarm the weft share FIRST (so no
// NEW claim can consume it), then at sum==1 the only reference is the caller's
// map, which cannot grow -- no share to claim, no existing client ref (map OR
// pin) to fork. as->lock here pins the VMA->Burrow link against a concurrent
// same-Proc detach mid-read; the count PAIR itself snapshots under v->lock.
//
// The core is separated from the current_thread() wrapper so the resolve +
// type-gate + range logic is unit-testable with a synthetic Proc (the
// hostmem_resolve_subrange precedent).
VISIBLE_IF_KERNEL_TESTS
s64 hostmem_refcount_query(struct Proc *p, u64 va, u64 len) {
    if (!p || !p->as)       return -T_E_INVAL;
    if (len == 0)           return -T_E_INVAL;
    if (va + len < va)      return -T_E_INVAL;   // range wrap

    spin_lock(&p->as->lock);
    struct Vma *vma = vma_lookup(p, va);
    if (!vma || va < vma->vaddr_start || va + len > vma->vaddr_end) {
        spin_unlock(&p->as->lock);
        return -T_E_INVAL;
    }
    struct Burrow *b = vma->burrow;
    if (!b || b->type != BURROW_TYPE_HOSTMEM) {
        spin_unlock(&p->as->lock);
        return -T_E_INVAL;
    }
    // burrow_total_refs sums handle_count + mapping_count UNDER v->lock, so the
    // pair is a coherent snapshot (round-2 F1): two separately-ACQUIRE'd loads
    // would sum values from two instants, and a mapping-first read could reclaim
    // under a client mapping the intervening claim installed. Holding as->lock
    // here, the as->lock -> v->lock nesting is the established order.
    s64 refs = (s64)burrow_total_refs(b);
    spin_unlock(&p->as->lock);
    return refs;
}

static s64 sys_hostmem_refcount_handler(u64 va, u64 len) {
    struct Thread *t = current_thread();
    if (!t) return -T_E_INVAL;
    return hostmem_refcount_query(t->proc, va, len);
}

// =============================================================================
// SYS_DMA_MAP — install a user-VA mapping for a KObj_DMA handle (P4-Ic5b1b).
// =============================================================================
//
// AArch64 ABI: x0 = handle index, x1 = vaddr, x2 = prot.
//
// Validates the handle (KOBJ_DMA + RIGHT_MAP), bounds the requested
// prot by the handle's rights, creates a BURROW_TYPE_DMA Burrow wrapping
// the KObj_DMA, installs a VMA via burrow_map, drops the construction
// reference (transferring ownership to the VMA's mapping ref), and
// returns the underlying PA so the driver can embed it in device-visible
// descriptors.
//
// Returns: non-negative PA on success; SYS_DMA_MAP_PA_SCATTERED (-2) when the
// mapping SUCCEEDED but the object is a skein and has no single PA; -1 on
// failure. PA fits in 40 bits (TCR.IPS bound at v1.0); the s64 cast is safe —
// no valid PA has the sign bit set.
//
// THE -2 AND -1 UNWINDS ARE DIFFERENT and a caller must not conflate them:
// -1 leaves nothing installed, -2 leaves a LIVE MAPPING at `vaddr` that the
// caller owns and must burrow_detach if it gives up. A caller that treats -2
// as -1 leaks a VMA; one that also rewinds a VA allocator hands the same
// address out twice.
//
// Failure cases:
//   - NULL Proc / corrupted Proc.
//   - cap-missing CAP_HW_CREATE (defense-in-depth — HwHandleImpliesCap
//     already requires the cap to hold the handle).
//   - bad handle (out of range, wrong kind, missing RIGHT_MAP).
//   - prot exceeds handle rights (e.g., WRITE without RIGHT_WRITE).
//   - prot has EXEC set (DMA buffers are not executable; W^X invariant
//     I-12 — device data lives in these pages, never code).
//   - prot == 0 (must have at least READ).
//   - prot has WRITE without READ (AArch64 has no W-only PTE encoding;
//     mirrors the SYS_MMIO_MAP R10 F155 close).
//   - burrow_create_dma OOM.
//   - burrow_map failure (overlap with existing VMA, vaddr misalign,
//     overflow, SLUB OOM for the Vma struct).
//
// NOT a failure case, listed here because it is the one non-obvious return:
//   - the object is a skein (nblk > 1) -> SYS_DMA_MAP_PA_SCATTERED. The map
//     happened; only the PA is unrepresentable. Use SYS_DMA_SEGMENTS.
VISIBLE_IF_KERNEL_TESTS
s64 sys_dma_map_for_proc(struct Proc *p, u64 hraw, u64 vaddr, u64 prot_raw) {
    if (!p)                                          return -1;

    // Defense-in-depth — hw-handle ownership implies CAP_HW_CREATE per
    // HwHandleImpliesCap. Mirror of the SYS_MMIO_MAP guard.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;

    // #844: handle_get snapshots the slot + HOLDS a ref on the obj (kd) under
    // the handle-table lock; the ref bridges the read -> burrow_create_dma
    // (which takes its own kobj_dma ref) and keeps kd->size / kd->pa valid
    // across burrow_map. handle_put on EVERY exit path.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(hraw), &hh) < 0)  return -1;
    if (hh.kind != KOBJ_DMA)               { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_MAP) == 0)      { handle_put(&hh); return -1; }

    // Bound requested prot by the handle's rights. EXEC is rejected
    // unconditionally — DMA buffers carry data, never code (W^X invariant
    // I-12 + structural defense against ELF-loaded code executing from DMA).
    if (prot_raw > 0xffffffffull)                    { handle_put(&hh); return -T_E_INVAL; }
    u32 prot = (u32)prot_raw;
    if (prot == 0)                                   { handle_put(&hh); return -1; }
    if (prot & ~(u32)(VMA_PROT_READ | VMA_PROT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_WRITE) && !(hh.rights & RIGHT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_READ)  && !(hh.rights & RIGHT_READ))  { handle_put(&hh); return -1; }

    // AArch64 has no write-only PTE encoding (mirrors SYS_MMIO_MAP R10
    // F155): a `prot = WRITE` only request would map fully-RW, breaking
    // the rights claim. Reject so rights model and PTE always agree.
    if ((prot & VMA_PROT_WRITE) && !(prot & VMA_PROT_READ)) { handle_put(&hh); return -1; }

    struct KObj_DMA *kd = (struct KObj_DMA *)hh.obj;
    if (!kd)                               { handle_put(&hh); return -1; }
    if (kd->magic != KOBJ_DMA_MAGIC)       { handle_put(&hh); return -1; }

    // The mapping can outlive the handle, so it has a claim of its own (retain.h).
    struct retain_hold *hold;
    if (!retain_hold_new(kobj_dma_retainee(kd), p->account, &hold)) {
        handle_put(&hh);
        return -T_E_NOMEM;
    }

    // Create the Burrow. handle_count=1 is the construction reference.
    struct Burrow *b = burrow_create_dma(kd);
    if (!b) {
        handle_put(&hh);
        retain_hold_put(hold);
        return -1;
    }

    // Install the VMA via burrow_map. On success, mapping_count++. We
    // then drop the construction reference, transferring ownership to
    // the VMA. On failure, dropping the construction reference (with
    // mapping_count still 0) triggers burrow_free_internal → releases
    // the held kobj_dma ref → if it was the last ref, free_pages.
    //
    // P6 #713 vma_lock audit F1: burrow_map mutates p->as->vmas (vma_insert),
    // so it MUST hold p->as->lock -- same discipline as SYS_BURROW_ATTACH /
    // SYS_MMIO_MAP. stratumd (multi-thread, CAP_HW_CREATE) maps its
    // virtio-blk DMA buffer here concurrently with sibling-thread faults.
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, vaddr, kd->size, prot);
    if (rc < 0) {
        burrow_unref(b);
        spin_unlock(&p->as->lock);
        handle_put(&hh);
        retain_hold_put(hold);
        return -1;
    }
    vma_retain_in(p->as, vaddr, b, hold);
    burrow_unref(b);
    spin_unlock(&p->as->lock);

    // WEAVE-SKEIN: FAIL CLOSED on a scattered object rather than approximate.
    // The mapping SUCCEEDED and is live at `vaddr` (it is the point of the
    // call); what cannot be answered is "the PA", because a skein has N. We
    // return the distinguished SYS_DMA_MAP_PA_SCATTERED rather than blk[0].pa
    // because a caller that embeds a base in a device descriptor and assumes
    // the rest of the buffer follows it would then program the device to walk
    // off the end of the first block into whatever the buddy handed out next
    // -- silent corruption, where this is a visible refusal. A caller that
    // does not know the value sees a negative and fails, which is the correct
    // outcome for code that assumed contiguity; one that does calls
    // SYS_DMA_SEGMENTS for the list.
    //
    // WHO REACHES THIS ARM, stated correctly because this is the one place a
    // reader looks it up. Plain SYS_DMA_CREATE is always nblk == 1, so NO
    // virtio driver (net, blk, input, gpu, every ring) can reach it -- their
    // contract is untouched. tapestryd's weaves AND its GPU BOs both DO reach
    // it, since both subtypes scatter above SKEIN_BLOCK; every one of its map
    // sites routes through map_dma, which is the sole place that knows this
    // value. (Note "every ring" was listed as unreachable for one commit --
    // wring_mint mints via t_dma_create_gpu_bo, not plain DMA.)
    if (kd->nblk != 1) {
        handle_put(&hh);
        return SYS_DMA_MAP_PA_SCATTERED;
    }

    // PA fits in 40 bits at v1.0 (TCR.IPS bound; mmu.c:668). The s64 cast is
    // safe — no valid PA has the sign bit set. Read the block before handle_put
    // (kd is also kept alive by burrow_create_dma's ref, but read it while we
    // still demonstrably hold a ref).
    s64 pa = (s64)kd->blk[0].pa;
    handle_put(&hh);
    return pa;
}

static s64 sys_dma_map_handler(u64 hraw, u64 vaddr, u64 prot_raw) {
    struct Thread *t = current_thread();
    return t ? sys_dma_map_for_proc(t->proc, hraw, vaddr, prot_raw) : -1;
}

// Forward decl: the common user-VA range check (defined below) -- both
// SYS_DMA_SEGMENTS and SYS_PCI_INFO copy structs out, so they need the bound
// check before its definition site.
static bool sys_validate_user_buf(u64 buf_va, u64 len);

// =============================================================================
// SYS_DMA_SEGMENTS — read a KObj_DMA's backing segment list (WEAVE-SKEIN).
// =============================================================================
//
// AArch64 ABI: x0 = handle index, x1 = user buffer, x2 = max entries.
// Fills `struct t_dma_seg { u64 pa; u64 len; }` entries in ascending buffer
// order and returns the count; -1 on failure.
//
// This is the companion to SYS_DMA_MAP's fail-closed PA: where the object is a
// skein, this call is the ONLY way to learn where it lives, and a driver needs
// the list to hand a device a scatter-gather backing (virtio-gpu's
// RESOURCE_ATTACH_BACKING takes exactly this array).
//
// REFUSES rather than truncates when the caller's buffer is too small. A
// truncated list is the dangerous shape: the caller would attach a partial
// backing, believe it whole, and the device would read a prefix and garbage
// past it. Failing makes the caller size its buffer correctly.
//
// It exposes no authority the caller does not already hold: the same PA is
// what SYS_DMA_MAP returns for a contiguous object, and the caller must own a
// RIGHT_MAP handle to the object either way. It is gated identically to
// SYS_DMA_MAP (CAP_HW_CREATE + RIGHT_MAP) so the two cannot drift.
//
// Failure cases: no/corrupt Proc; missing CAP_HW_CREATE; bad handle (range,
// kind, missing RIGHT_MAP); corrupted object; count > max_entries; the user
// buffer failing the range check or the copy-out faulting.
// Visible to the tests so they can drive the REFUSAL legs directly.
// The guest exercises only the success path (tapestryd reads a weave's list
// on every mint), so refuse-vs-truncate, the rights gate and the buffer
// bound would otherwise be reachable from no test at all -- and
// refuse-vs-truncate is the leg whose failure is SILENT (a partial backing
// attached as a whole one).
VISIBLE_IF_KERNEL_TESTS
s64 sys_dma_segments_handler(u64 hraw, u64 buf_va, u64 max_entries) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;

    // #844: handle_get holds a ref on the obj across the whole read, so the
    // blk[] snapshot cannot be freed under us by a sibling thread's close.
    // handle_put on EVERY exit path.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(hraw), &hh) < 0)  return -1;
    if (hh.kind != KOBJ_DMA)               { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_MAP) == 0)      { handle_put(&hh); return -1; }

    struct KObj_DMA *kd = (struct KObj_DMA *)hh.obj;
    if (!kd)                               { handle_put(&hh); return -1; }
    if (kd->magic != KOBJ_DMA_MAGIC)       { handle_put(&hh); return -1; }

    u32 n = kd->nblk;
    if (n == 0 || n > KOBJ_DMA_MAX_BLOCKS) { handle_put(&hh); return -1; }
    if ((u64)n > max_entries)              { handle_put(&hh); return -1; }

    // Validate EXACTLY the bytes about to be written, after n is known. n is
    // bounded by KOBJ_DMA_MAX_BLOCKS (32) above, so the multiply cannot
    // overflow -- deriving the length from the object rather than from the
    // caller's max_entries is what keeps that true regardless of what
    // max_entries holds.
    u64 bytes = (u64)n * (u64)sizeof(struct t_dma_seg);
    if (!sys_validate_user_buf(buf_va, bytes)) { handle_put(&hh); return -1; }

    for (u32 i = 0; i < n; i++) {
        struct t_dma_seg seg = {0};        // zeroes any padding -> no leak
        seg.pa  = kd->blk[i].pa;
        seg.len = kobj_dma_block_len(kd, i);
        if (seg.len == 0)                  { handle_put(&hh); return -1; }

        const u8 *src = (const u8 *)&seg;
        u64 base = buf_va + (u64)i * (u64)sizeof(struct t_dma_seg);
        for (u64 b = 0; b < sizeof(struct t_dma_seg); b++) {
            if (uaccess_store_u8(base + b, src[b]) != 0) {
                handle_put(&hh);
                return -1;
            }
        }
    }

    handle_put(&hh);
    return (s64)n;
}

// =============================================================================
// SYS_PCI_CLAIM — claim a VirtIO-PCI function as a KObj_PCI handle (pci-1c).
// =============================================================================
//
// AArch64 ABI: x0 = virtio_device_id.
//
// Cap-gated (CAP_HW_CREATE) + (bus,dev,fn)-exclusive, exactly like
// SYS_MMIO_CREATE. Mints a KOBJ_PCI handle with FIXED rights R|W|MAP -- a
// device owner always needs read + write + map, and KObj_PCI is
// non-transferable (I-5; KOBJ_KIND_HW_MASK), so the claimer IS the driver and
// there is no partial-rights / transfer use case. (This is the deliberate
// asymmetry vs SYS_MMIO_CREATE, whose rights are caller-supplied because a
// future 9P transfer path could narrow them.) Returns hidx_t (>= 0) on
// success; -T_E_ACCES with no CAP_HW_CREATE, for a function outside a narrowed
// allowance, or when a revoke wins the race to the commit; -T_E_MFILE on a full
// handle table; -T_E_INVAL for a device id past 16 bits; -T_E_NODEV for no such
// function (an over-large nth included); -T_E_BUSY for a claimed one;
// -T_E_NOSPC for a full claim table or a used-up BAR window; -T_E_IO for a
// function that fails its setup; -T_E_NOMEM for OOM.
VISIBLE_IF_KERNEL_TESTS
s64 sys_pci_claim_handler(u64 virtio_device_id, u64 a1) {
    (void)a1;
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;

    // CAP_HW_CREATE, ACQUIRE-load (proc_become_legate is a cross-thread caps
    // writer; mirrors sys_mmio_create_handler).
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -T_E_ACCES;

    // The arg packs two fields (G-7c): low 32 = the virtio device id (a u16
    // on the wire; the id half must fit), high 32 = the 0-based INSTANCE
    // ordinal selecting the nth same-id function in enumeration order.
    // Every pre-G-7c caller passes a bare id (typed u64 wrappers zero the
    // high word by construction) -> nth 0 -> the historical first-match
    // behavior, byte-identical. An over-large nth resolves no device (-1).
    u32 id  = (u32)(virtio_device_id & 0xFFFFFFFFu); // width: the low word is the id
    u32 nth = (u32)(virtio_device_id >> 32); // width: the high word is the ordinal
    if (id > 0xFFFFu)                                return -T_E_INVAL;

    // I-34 CreateBegin (specs/allowance.tla; build-arc step 6): SYS_PCI_CLAIM is
    // the fourth hw-handle-minting path. Resolve (id, nth) -> (bus,dev,fn)
    // read-only (the SAME nth match kobj_pci_claim will pick -- the device
    // table is boot-built + immutable, so the pair is stable across the
    // resolve->claim window), then gate it against the calling Proc's
    // per-(bus,dev,fn) PCI allowance axis. A broad Proc (the warden + the
    // trusted servers, allowance == NULL) passes; a NARROWED driver may claim
    // only a function the warden conferred -- closing the bypass where a
    // driver narrowed to one device could claim another's PCI function ("a
    // PCI device's allowance IS its claimed BARs", MENAGERIE.md §4). Gating
    // on the resolved bdf BEFORE the claim means a not-permitted device is
    // never enabled (MEM-decode + bus-master) only to be rolled back.
    u8 bus, dev, fn;
    if (kobj_pci_resolve_bdf(id, nth, &bus, &dev, &fn) != 0)
        return -T_E_NODEV;
    if (!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(bus, dev, fn), 0))
        return -T_E_ACCES;

    int err = 0;
    struct KObj_PCI *k = kobj_pci_claim(id, nth, &err);
    if (!k)                                          return err;

    // I-34 CreateCommit: install through the allowance gate, re-checking the
    // `revoked` flag UNDER the allowance lock proc_revoke_allowance takes -- so a
    // DeviceRemoved racing the claim aborts here (the in-flight create loses the
    // race) rather than leaving a live KObj_PCI handle over a revoked allowance
    // (allowance.tla revoke_race / BUGGY_COMMIT_NO_RECHECK). A broad Proc's
    // allowance_handle_alloc is plain handle_alloc. Fixed R|W|MAP, NO TRANSFER:
    // KOBJ_PCI is in KOBJ_KIND_HW_MASK, so handle_dup + the 9P path reject it (I-5).
    hidx_t h = allowance_handle_alloc(p, KOBJ_PCI,
                            (rights_t)(RIGHT_READ | RIGHT_WRITE | RIGHT_MAP), k);
    if (h < 0) {
        // Roll back the claim so the (bus,dev,fn) slot + BAR PA claims free for
        // a retry / another driver (mirrors the SYS_MMIO_CREATE rollback).
        kobj_pci_unref(k);
        return h;
    }
    return (s64)h;
}

// =============================================================================
// SYS_PCI_MAP_BAR — map a KObj_PCI handle's BAR into user VA (pci-1c).
// =============================================================================
//
// AArch64 ABI: x0 = handle, x1 = vaddr, x2 = bar_index, x3 = prot.
//
// Mirrors SYS_MMIO_MAP: validates the handle (KOBJ_PCI + RIGHT_MAP), bounds
// prot by the handle rights (R+W needs RIGHT_WRITE; EXEC rejected; W-without-R
// rejected -- AArch64 has no W-only AP), resolves bar_index -> the BAR's
// KObj_MMIO, wraps it in a BURROW_TYPE_MMIO Burrow, installs the VMA under
// p->as->lock, and drops the construction ref. Returns 0 / -1.
static s64 pci_map_range(u64 hraw, u64 vaddr, u64 bar_index, u64 prot_raw,
                         u64 offset, u64 length, bool whole_bar) {
    if (hraw >= HANDLE_NUMBER_MAX) return -1;
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;

    // #844: handle_get snapshots the slot + HOLDS a ref on the KObj_PCI (k) under
    // the handle-table lock, so a sibling handle_close cannot free k between the
    // read and burrow_create_mmio. The held k keeps its bars[].mmio alive (k owns
    // that kobj_mmio ref); burrow_create_mmio takes its OWN ref (#847 dual
    // lifetime), so the mapping survives even after handle_put drops k's snapshot.
    struct Handle hh;
    if (handle_get(p, (hidx_t)hraw, &hh) < 0)        return -1;
    if (hh.kind != KOBJ_PCI)              { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_MAP) == 0)     { handle_put(&hh); return -1; }

    // Bound prot by the handle rights; reject EXEC and the W-without-R construct
    // (identical to sys_mmio_map -- device memory, no W-only AP encoding).
    if (prot_raw > 0xffffffffull) { handle_put(&hh); return -1; }
    u32 prot = (u32)prot_raw;
    if (prot == 0)                                   { handle_put(&hh); return -1; }
    if (prot & ~(u32)(VMA_PROT_READ | VMA_PROT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_WRITE) && !(hh.rights & RIGHT_WRITE)) { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_READ)  && !(hh.rights & RIGHT_READ))  { handle_put(&hh); return -1; }
    if ((prot & VMA_PROT_WRITE) && !(prot & VMA_PROT_READ)) { handle_put(&hh); return -1; }

    struct KObj_PCI *k = (struct KObj_PCI *)hh.obj;
    if (!k)                               { handle_put(&hh); return -1; }
    if (k->magic != KOBJ_PCI_MAGIC)       { handle_put(&hh); return -1; }

    // Bound bar_index in u64 width BEFORE the u32 narrowing: a bar_index >= 2^32
    // whose low dword is a valid index would otherwise alias a real BAR. >= 6 is
    // rejected here; kobj_pci_bar_mmio re-checks (defense in depth) + rejects an
    // absent BAR.
    if (bar_index >= PCI_BAR_COUNT)       { handle_put(&hh); return -1; }
    struct KObj_MMIO *km = kobj_pci_bar_mmio(k, (u32)bar_index);
    if (!km)                              { handle_put(&hh); return -1; }
    if (km->magic != KOBJ_MMIO_MAGIC)     { handle_put(&hh); return -1; }

    if (whole_bar) length = km->size;
    if (!kobj_pci_user_range(k, (u32)bar_index, offset, length)) {
        handle_put(&hh); return -1;
    }
    struct Burrow *b = burrow_create_pci_mmio(k, (u32)bar_index, offset, length);
    if (!b)                               { handle_put(&hh); return -1; }

    // burrow_map walks + splices p->as->vmas, so it holds p->as->lock (the #713
    // discipline). Lock order as->lock -> buddy zone->lock holds. km->size is the
    // full decoded BAR size; the user maps the whole BAR and indexes the
    // VIRTIO_PCI_CAP regions within it.
    spin_lock(&p->as->lock);
    int rc = burrow_map(p, b, vaddr, length, prot);
    if (rc < 0) {
        burrow_unref(b);
        spin_unlock(&p->as->lock);
        handle_put(&hh);
        return -1;
    }
    burrow_unref(b);
    spin_unlock(&p->as->lock);
    handle_put(&hh);
    return 0;
}

// The original four-argument syscall retains its ABI; a protected BAR now
// fails closed. Do not read unused argument registers from old callers.
VISIBLE_IF_KERNEL_TESTS
s64 sys_pci_map_bar_handler(u64 hraw, u64 vaddr, u64 bar_index, u64 prot_raw) {
    return pci_map_range(hraw, vaddr, bar_index, prot_raw, 0, 0, true);
}

static s64 sys_pci_map_window_handler(u64 hraw, u64 vaddr, u64 bar, u64 prot,
                                     u64 offset, u64 length) {
    return pci_map_range(hraw, vaddr, bar, prot, offset, length, false);
}

static s64 sys_pci_windows_handler(u64 hraw, u64 out_va, u64 capacity) {
    if (hraw >= HANDLE_NUMBER_MAX) return -1;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;
    struct Handle hh;
    if (handle_get(t->proc, (hidx_t)hraw, &hh) < 0) return -1;
    if (hh.kind != KOBJ_PCI || !(hh.rights & RIGHT_READ)) {
        handle_put(&hh); return -1;
    }
    // Every emitted record explicitly initializes its padding. The unused
    // tail is neither read nor copied. Never truncate a list silently.
    struct pci_map_window windows[PCI_MAP_WINDOW_MAX];
    u32 n = kobj_pci_map_windows((const struct KObj_PCI *)hh.obj, windows);
    handle_put(&hh);
    if (capacity < n) return -1;
    u64 bytes = n * sizeof(windows[0]);
    if (bytes && !sys_validate_user_buf(out_va, bytes)) return -1;
    const u8 *src = (const u8 *)windows;
    for (u64 i = 0; i < bytes; i++)
        if (uaccess_store_u8(out_va + i, src[i]) != 0) return -1;
    return n;
}

// =============================================================================
// SYS_PCI_INFO — copy a KObj_PCI handle's resolved topology to user (pci-1c).
// =============================================================================
//
// AArch64 ABI: x0 = handle, x1 = info_va.
//
// Validates the handle (KOBJ_PCI + RIGHT_READ), builds a zero-initialized
// struct t_pci_info (no uninitialized padding leaked -- the RW-8 R2-F1 class),
// and copies it out byte-by-byte (the fd2path / getcwd idiom; uaccess has no
// bulk copy + no alignment requirement on uaccess_store_u8). Returns 0 / -1.
VISIBLE_IF_KERNEL_TESTS
s64 sys_pci_info_handler(u64 hraw, u64 info_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (!sys_validate_user_buf(info_va, sizeof(struct t_pci_info))) return -1;

    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(hraw), &hh) < 0)  return -1;
    if (hh.kind != KOBJ_PCI)              { handle_put(&hh); return -1; }
    if ((hh.rights & RIGHT_READ) == 0)    { handle_put(&hh); return -1; }

    struct KObj_PCI *k = (struct KObj_PCI *)hh.obj;
    if (!k)                               { handle_put(&hh); return -1; }
    if (k->magic != KOBJ_PCI_MAGIC)       { handle_put(&hh); return -1; }

    struct t_pci_info info = {0};   // zeroes every field incl. pad -> no leak
    for (u32 i = 0; i < PCI_BAR_COUNT; i++) {
        info.bars[i].pa      = k->bars[i].pa;
        info.bars[i].size    = k->bars[i].size;
        info.bars[i].present = k->bars[i].present ? 1u : 0u;
        info.bars[i].is_64   = k->bars[i].is_64   ? 1u : 0u;
    }
    for (u32 i = 0; i < VIRTIO_PCI_CAP_REGION_COUNT; i++) {
        info.regions[i].offset  = k->regions[i].offset;
        info.regions[i].length  = k->regions[i].length;
        info.regions[i].bar     = k->regions[i].bar;
        info.regions[i].present = k->regions[i].present ? 1u : 0u;
    }
    for (u32 i = 0; i < PCI_SHM_COUNT; i++) {
        info.shm[i].offset  = k->shm[i].offset;
        info.shm[i].length  = k->shm[i].length;
        info.shm[i].bar     = k->shm[i].bar;
        info.shm[i].present = k->shm[i].present ? 1u : 0u;
        info.shm[i].shmid   = k->shm[i].shmid;
    }
    info.notify_off_multiplier = k->notify_off_multiplier;
    info.intid                 = k->intid;
    info.intid_valid           = k->intid_valid ? 1u : 0u;
    info.bus                   = k->bus;
    info.dev                   = k->dev;
    info.fn                    = k->fn;
    info.virtio_device_id      = k->virtio_device_id;

    const u8 *src = (const u8 *)&info;
    for (u64 i = 0; i < sizeof(struct t_pci_info); i++) {
        if (uaccess_store_u8(info_va + i, src[i]) != 0) { handle_put(&hh); return -1; }
    }
    handle_put(&hh);
    return 0;
}

// PCI IRQ authority comes from an owned writable PCI handle, never a raw
// INTID allowance. Pin the parent across construction and recheck revocation
// at handle publication through the existing allowance commit primitive.
static s64 sys_pci_irq_create_handler(u64 hraw, u64 mode, u64 ordinal) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || hraw >= HANDLE_NUMBER_MAX || mode > 0xffffffffull || ordinal > 0xffffffffull)
        return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!(__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE)) return -T_E_ACCES;
    struct Handle hh;
    if (handle_get(p, (hidx_t)hraw, &hh) < 0) return -T_E_BADF;
    if (hh.kind != KOBJ_PCI || !(hh.rights & RIGHT_WRITE)) {
        handle_put(&hh); return -T_E_ACCES;
    }
    struct KObj_PCI *pci = hh.obj;
    if (!allowance_permits(p, HW_RES_PCI, PCI_BDF_PACK(pci->bus, pci->dev, pci->fn), 0)) {
        handle_put(&hh); return -T_E_ACCES;
    }
    int error;
    struct KObj_IRQ *irq = pci_irq_create(pci, (u32)mode, (u32)ordinal, &error);
    handle_put(&hh);
    if (!irq) return error;
    hidx_t h = allowance_handle_alloc(p, KOBJ_IRQ, RIGHT_READ | RIGHT_WRITE | RIGHT_SIGNAL, irq);
    // The commit answers EACCES for a revoke that won the race, as the gate above
    // does for the same revoked allowance, and EMFILE for a full table.
    if (h < 0) { kobj_irq_unref(irq); return h; }
    return h;
}

static s64 sys_pci_irq_op(u64 op, u64 hraw, u64 a1, u64 a2) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || hraw >= HANDLE_NUMBER_MAX) return -T_E_INVAL;
    struct Handle hh;
    if (handle_get(t->proc, (hidx_t)hraw, &hh) < 0) return -T_E_BADF;
    rights_t needed = op == SYS_PCI_IRQ_WAIT ? RIGHT_SIGNAL :
                      op == SYS_PCI_IRQ_INFO ? RIGHT_READ : RIGHT_WRITE;
    if (hh.kind != KOBJ_IRQ || !(hh.rights & needed) || !((struct KObj_IRQ *)hh.obj)->pci) {
        handle_put(&hh); return -T_E_ACCES;
    }
    struct KObj_IRQ *irq = hh.obj;
    s64 rc;
    switch (op) {
    case SYS_PCI_IRQ_ARM: rc = pci_irq_arm(irq); break;
    case SYS_PCI_IRQ_COMPLETE: rc = pci_irq_complete(irq, a1, a2); break;
    case SYS_PCI_IRQ_DISABLE: rc = pci_irq_disable(irq); break;
    case SYS_PCI_IRQ_WAIT: {
        struct pci_irq_event event;
        if (!sys_validate_user_buf(a2, sizeof(event))) { rc = -T_E_FAULT; break; }
        rc = pci_irq_wait(irq, a1, &event);
        if (rc == 1) {
            const u8 *src = (const u8 *)&event;
            for (u64 i = 0; i < sizeof(event); i++)
                if (uaccess_store_u8(a2 + i, src[i]) != 0) { rc = -T_E_FAULT; break; }
            // No event was consumed. WAIT can replay it after a copy fault;
            // only COMPLETE spends the generation/sequence ticket.
        }
        break;
    }
    case SYS_PCI_IRQ_INFO: {
        struct pci_irq_info info;
        if (!sys_validate_user_buf(a1, sizeof(info))) { rc = -T_E_FAULT; break; }
        rc = pci_irq_get_info(irq, &info);
        if (!rc) {
            const u8 *src = (const u8 *)&info;
            for (u64 i = 0; i < sizeof(info); i++)
                if (uaccess_store_u8(a1 + i, src[i]) != 0) { rc = -T_E_FAULT; break; }
        }
        break;
    }
    default: rc = -T_E_INVAL; break;
    }
    handle_put(&hh);
    return rc;
}

// =============================================================================
// SYS_PIPE — create a connected Spoor pair, install both as KOBJ_SPOOR
// handles in the caller's HandleTable (P5-fd-pipe).
// =============================================================================
//
// No userspace arguments. Returns the read-end fd in x0 and the
// write-end fd in x1. On failure returns x0 = -1 (and x1 unmodified;
// callers check x0 only).
//
// Discipline:
//   1. pipe_create_charged() allocates the ring + two Spoors with ref=1 each.
//   2. handle_alloc takes ownership of each Spoor's ref. On success
//      the handle holds the ref; on Proc-exit / handle_close, the
//      handle-release path runs spoor_clunk (P5-fd-pipe wired
//      KOBJ_SPOOR into handle_release_obj).
//   3. Both numbers are RESERVED before either end is installed, so a
//      full table refuses before anything is published, and pipe2 can
//      copy the numbers out before the install (a fault returns the
//      reservations, which no other thread can have touched).
//
// Rights: RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER. v1.0 grants
// the union so the caller can read, write, and pass the fds across
// 9P sessions when the transfer-via-9P path lands. Future
// implementations may pre-narrow rights per end (read-only for the
// read end; write-only for the write end) — at v1.0 the dev9p_read /
// dev9p_write checks (which look at is_read_end) provide the actual
// gating; handle rights are an additional gate, not the primary one.

// Reserve two numbers (lowest first) and create the pipe; nothing is
// installed. On failure nothing is held: handle_reserve's -T_E_MFILE or
// -T_E_NOMEM, and -T_E_NOMEM with `*no_pipe` set when there is no memory for the
// pipe itself, which Linux's pipe2 reports as another errno.
static int sys_pipe_reserve(struct Proc *p, hidx_t *rd_h, hidx_t *wr_h,
                            struct Spoor **rd_out, struct Spoor **wr_out,
                            bool *no_pipe) {
    *no_pipe = false;
    hidx_t a = handle_reserve(p, 0);
    if (a < 0)                                       return a;
    hidx_t b = handle_reserve(p, 0);
    if (b < 0) {
        handle_unreserve(p, a);
        return b;
    }

    struct Spoor *rd = NULL;
    struct Spoor *wr = NULL;
    if (pipe_create_charged(proc_resource_exempt(p), &rd, &wr) < 0) {
        handle_unreserve(p, b);
        handle_unreserve(p, a);
        *no_pipe = true;
        return -T_E_NOMEM;
    }

    // Pipe endpoints never traverse open(), so `mode` (the F_GETFL access mode)
    // stays 0 unless set here. Stamp each end's access mode (Plan 9 OREAD=0 /
    // OWRITE=1, which share Linux's O_RDONLY/O_WRONLY encoding) so F_GETFL
    // reports the write end as O_WRONLY rather than a misleading O_RDONLY.
    rd->mode = 0;   // OREAD
    wr->mode = 1;   // OWRITE

    *rd_h = a;
    *wr_h = b;
    *rd_out = rd;
    *wr_out = wr;
    return 0;
}

static void sys_pipe_install(struct Proc *p, hidx_t rd_h, hidx_t wr_h,
                             struct Spoor *rd, struct Spoor *wr, bool cloexec) {
    rights_t r = RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER;
    handle_install_reserved(p, rd_h, KOBJ_SPOOR, r, rd, cloexec);
    handle_install_reserved(p, wr_h, KOBJ_SPOOR, r, wr, cloexec);
}

static void sys_pipe_abandon(struct Proc *p, hidx_t rd_h, hidx_t wr_h,
                             struct Spoor *rd, struct Spoor *wr) {
    handle_unreserve(p, wr_h);
    handle_unreserve(p, rd_h);
    spoor_clunk(rd);
    spoor_clunk(wr);
}

// The kernel-side body. Returns 0 on success with *out_rd / *out_wr populated;
// on failure sys_pipe_reserve's answer, with nothing held.
VISIBLE_IF_KERNEL_TESTS
int sys_pipe_for_proc(struct Proc *p, hidx_t *out_rd, hidx_t *out_wr) {
    if (!p || !out_rd || !out_wr)                    return -1;

    struct Spoor *rd, *wr;
    hidx_t        fd_rd, fd_wr;
    bool          no_pipe;
    int rc = sys_pipe_reserve(p, &fd_rd, &fd_wr, &rd, &wr, &no_pipe);
    if (rc < 0)                                      return rc;
    sys_pipe_install(p, fd_rd, fd_wr, rd, wr, /*cloexec=*/false);
    *out_rd = fd_rd;
    *out_wr = fd_wr;
    return 0;
}

static s64 sys_pipe_handler(u64 *out_rd, u64 *out_wr) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    hidx_t rd, wr;
    int rc = sys_pipe_for_proc(p, &rd, &wr);
    if (rc < 0)                                      return rc;
    *out_rd = (u64)rd;
    *out_wr = (u64)wr;
    return 0;
}

// =============================================================================
// SYS_HYPHA — a message channel between two open files (ARCH 18.6).
// =============================================================================
//
// sys_pipe_reserve's discipline: both numbers and both queues are reserved before
// the hypha is made and before either end is installed, so every failure publishes
// nothing and a refused call allocates nothing.
VISIBLE_IF_KERNEL_TESTS
s64 sys_hypha_for_proc(struct Proc *p, u64 flags, u64 queue_bytes, hidx_t out[2]) {
    if (!p || !out)                                  return -1;
    if (flags & ~(u64)SYS_HANDLE_CLOSE_ON_EXEC)      return -T_E_INVAL;
    u32 pages;
    int rc = hypha_queue_pages(queue_bytes, &pages);
    if (rc < 0)                                      return rc;

    hidx_t a = handle_reserve(p, 0);
    if (a < 0)                                       return a;
    hidx_t b = handle_reserve(p, 0);
    if (b < 0) {
        handle_unreserve(p, a);
        return b;
    }
    // Refused when the Proc may not hold both queues (proc_held_limit).
    rc = handle_held_reserve(p, 2 * pages);
    if (rc == 0) {
        struct Spoor *end[2];
        rc = hypha_create(queue_bytes, proc_resource_exempt(p), &end[0], &end[1]);
        if (rc == 0) {
            rights_t r = RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER;
            const struct handle_file f[2] = { { a, r, end[0] }, { b, r, end[1] } };
            rc = handle_install_reserved_files(
                p, f, 2, (flags & SYS_HANDLE_CLOSE_ON_EXEC) != 0, 2 * pages);
            if (rc == 0) {
                out[0] = a;
                out[1] = b;
                return 0;
            }
            spoor_clunk(end[0]);
            spoor_clunk(end[1]);
        }
        handle_held_unreserve(p, 2 * pages);
    }
    handle_unreserve(p, b);
    handle_unreserve(p, a);
    return rc;
}

// =============================================================================
// SYS_WATERHOLE — a block of memory that is an open file (ARCH 18.6).
// =============================================================================
//
// Counted, then allocated, then installed; a failure publishes nothing.
VISIBLE_IF_KERNEL_TESTS
s64 sys_waterhole_for_proc(struct Proc *p, u64 size, u64 flags) {
    if (!p)                                          return -1;
    if (flags & ~(u64)SYS_HANDLE_CLOSE_ON_EXEC)      return -T_E_INVAL;
    u32 pages;
    int rc = waterhole_pages(size, &pages);
    if (rc < 0)                                      return rc;

    hidx_t h = handle_reserve(p, 0);
    if (h < 0)                                       return h;
    rc = handle_held_reserve(p, pages);
    if (rc < 0) {
        handle_unreserve(p, h);
        return rc;
    }
    struct Spoor *c;
    rc = waterhole_create(size, proc_resource_exempt(p), &c);
    if (rc == 0) {
        const struct handle_file f = { h, RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER, c };
        rc = handle_install_reserved_files(p, &f, 1,
                                           (flags & SYS_HANDLE_CLOSE_ON_EXEC) != 0, pages);
        if (rc == 0)                                 return h;
        spoor_clunk(c);
    }
    handle_held_unreserve(p, pages);
    handle_unreserve(p, h);
    return rc;
}

// =============================================================================
// SYS_OFFER, SYS_CLAIM — how an open file crosses between processes (I-4).
// =============================================================================

// The records of a call that names at most this many files stay on its stack. More are call
// pages: a copy from or to user memory may sleep on a page's server with them in hand.
#define SYS_OFFER_FEW 8u

VISIBLE_IF_KERNEL_TESTS
s64 sys_offer_for_proc(struct Proc *p, hidx_t end, const struct t_offer_file *files,
                       u64 count, u64 flags) {
    if (!p)                                                  return -1;
    if (flags || count == 0 || count > SYS_OFFER_FILES_MAX)  return -T_E_INVAL;
    struct handle_file few[SYS_OFFER_FEW], *f = few;
    if (count > SYS_OFFER_FEW) f = proc_call_alloc(p, (size_t)count * sizeof(*f));
    if (!f)                                                  return -T_E_NOMEM;
    s64 rc = 0;
    for (u32 i = 0; i < count; i++) {
        if (!files[i].rights || (files[i].rights & ~RIGHT_ALL)) rc = -T_E_INVAL;
        f[i] = (struct handle_file){ .h = sys_hidx_arg(files[i].fd),
                                     .rights = files[i].rights };
    }
    if (rc == 0) rc = mycelium_offer(p, end, f, (u32)count);
    if (f != few) proc_call_free(p, f, (size_t)count * sizeof(*f));
    return rc;
}

static s64 sys_offer_handler(u64 end, u64 files_va, u64 count, u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                      return -1;
    if (flags || count == 0 || count > SYS_OFFER_FILES_MAX)  return -T_E_INVAL;
    size_t bytes = (size_t)count * sizeof(struct t_offer_file);
    struct t_offer_file few[SYS_OFFER_FEW], *files = few;
    if (count > SYS_OFFER_FEW) files = proc_call_alloc(t->proc, bytes);
    if (!files)                                              return -T_E_NOMEM;
    s64 rc = uaccess_copy_in(files, files_va, bytes) != 0
           ? -T_E_FAULT
           : sys_offer_for_proc(t->proc, sys_hidx_arg(end), files, count, flags);
    if (files != few) proc_call_free(t->proc, files, bytes);
    return rc;
}

// Everything of a claim but the copies. On 0 each got[i] has a reference that the
// caller drops; `files` is worth copying out then, and when *told.
VISIBLE_IF_KERNEL_TESTS
s64 sys_claim_for_proc(struct Proc *p, hidx_t end, u64 number, struct t_claim_file *files,
                       u64 count, u64 flags, struct Spoor **got, bool *told) {
    *told = false;
    if (!p)                                                  return -1;
    if (flags == SYS_CLAIM_DROP)
        return count ? -T_E_INVAL : mycelium_drop(p, end, number);
    if (flags & ~(u64)SYS_HANDLE_CLOSE_ON_EXEC)              return -T_E_INVAL;
    if (count == 0 || count > SYS_OFFER_FILES_MAX)           return -T_E_INVAL;
    for (u32 i = 0; i < count; i++) {
        const struct t_claim_file *w = &files[i];
        if (!w->kinds || (w->kinds & ~SYS_OFFER_KINDS_ALL) ||
            !w->rights || (w->rights & ~RIGHT_ALL) || w->fd || w->_reserved)
            return -T_E_INVAL;
    }
    return mycelium_claim(p, end, number, files, (u32)count, flags != 0, got, told);
}

static s64 sys_claim_handler(u64 end, u64 number, u64 files_va, u64 count, u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                      return -1;
    struct Proc *p = t->proc;
    bool told;
    if (flags == SYS_CLAIM_DROP)
        return files_va ? -T_E_INVAL
             : sys_claim_for_proc(p, sys_hidx_arg(end), number, NULL, count, flags, NULL,
                                  &told);
    if (count == 0 || count > SYS_OFFER_FILES_MAX)           return -T_E_INVAL;

    size_t bytes = (size_t)count * sizeof(struct t_claim_file);
    struct t_claim_file few[SYS_OFFER_FEW], *files = few;
    struct Spoor       *few_got[SYS_OFFER_FEW], **got = few_got;
    if (count > SYS_OFFER_FEW) {
        files = proc_call_alloc(p, bytes);
        got   = proc_call_alloc(p, (size_t)count * sizeof(*got));
    }
    s64 rc = -T_E_NOMEM;
    if (files && got) {
        rc = -T_E_FAULT;
        if (uaccess_copy_in(files, files_va, bytes) == 0) {
            rc = sys_claim_for_proc(p, sys_hidx_arg(end), number, files, count, flags, got,
                                    &told);
            bool have = rc == 0;
            if ((have || told) && uaccess_copy_out(files_va, files, bytes) != 0) {
                rc = -T_E_FAULT;
                // Only what is still the claim's own: a peer thread may have closed one
                // and put another file at its number.
                for (u32 i = 0; have && i < count; i++)
                    (void)handle_close_obj(p, files[i].fd, KOBJ_SPOOR, got[i]);
            }
            for (u32 i = 0; have && i < count; i++) spoor_clunk(got[i]);
        }
    }
    if (count > SYS_OFFER_FEW) {
        proc_call_free(p, got, (size_t)count * sizeof(*got));
        proc_call_free(p, files, bytes);
    }
    return rc;
}

// SYS_WSTAT of a waterhole's size, `old` now. The memory comes before the size is
// given, so that a refusal leaves the file as it was.
static s64 waterhole_resize_for_proc(struct Proc *p, struct Spoor *c, u64 old, u64 size) {
    if (size == old)                                 return 0;
    if (old != 0)                                    return -(s64)T_E_INVAL;
    struct waterhole_gift gift = { .size = size };
    u32 pages;
    int rc = waterhole_pages(size, &pages);
    if (rc < 0)                                      return rc;
    rc = handle_held_reserve(p, pages);
    if (rc < 0)                                      return rc;
    gift.memory = burrow_create_waterhole((size_t)size, proc_resource_exempt(p));
    struct retainee own = gift.memory ? burrow_retainee(gift.memory) : (struct retainee){ 0 };
    bool paid = gift.memory && retain(own, p->account);
    rc = paid ? handle_held_give(p, c, pages, waterhole_give, &gift) : -T_E_NOMEM;
    if (rc < 0) {
        struct retain_claim none = { 0 };
        if (paid) none = retain_name(own, p->account);
        if (gift.memory) burrow_unref(gift.memory);
        handle_held_unreserve(p, pages);
        retain_settle(&none);
    }
    return rc;
}

// =============================================================================
// SYS_READ / SYS_WRITE — byte I/O through a KOBJ_SPOOR fd (P5-fd-rw).
// =============================================================================
//
// AArch64 ABI: x0 = fd (hidx_t), x1 = buf_va (user-VA pointer),
//              x2 = len (bytes).
//
// SYS_READ:  routes through dev->read; copies kernel-scratch bytes
//            back to user-VA via uaccess_store_u8. Returns bytes read
//            (>=0; 0 on EOF), -1 on error.
// SYS_WRITE: copies user-VA bytes into kernel scratch via uaccess_load_u8;
//            routes through dev->write. Returns bytes written (>=0),
//            -1 on error.
//
// A call goes in steps of SYS_RW_MAX at most (spoor_rw_user; 128 KiB since CF-3 A;
// steps above SYS_RW_STACK take a transient heap bounce, struct sys_stage; smaller
// ones stay on the 4 KiB stack scratch).
//
// Rights gate: SYS_READ requires RIGHT_READ on the handle; SYS_WRITE
// requires RIGHT_WRITE.

// Where the bytes of one transfer stand in the kernel while the call sleeps in a
// Dev: in the call's own frame up to SYS_RW_STACK, above it in one block of the
// heap, which the Proc pays for (proc_stage_alloc).
struct sys_stage {
    void *heap;
    u64   size;      // as it was asked for
};

// Room for `len` bytes. NULL, with nothing held, when neither has any or the
// buddy has no such block. `frame` is the caller's SYS_RW_STACK bytes, or NULL.
// `shortens`: the call can move less instead, so a heap without such a block says so
// at once. One bulk call is many short ones then, and each asks again.
static u8 *sys_stage_take(struct Proc *p, struct sys_stage *st, u8 *frame, u64 len,
                          bool shortens) {
    *st = (struct sys_stage){ .heap = NULL };
    if (frame && len <= SYS_RW_STACK) return frame;
    st->size = len;
    st->heap = shortens ? proc_stage_try(p, len) : proc_stage_alloc(p, len);
    return st->heap;
}

static void sys_stage_drop(struct Proc *p, struct sys_stage *st) {
    proc_stage_free(p, st->heap, st->size);
}

// Bytes of its caller's that a call keeps while it sleeps past them, as a spawn or an
// exec does while it looks its program up: call pages of the Proc. `size` is what was
// taken, whatever of it is used.
struct call_copy {
    char  *at;
    size_t size;
};

static void call_copy_drop(struct Proc *p, struct call_copy *c) {
    proc_call_free(p, c->at, c->size);
    c->at = NULL;
}

// `len` bytes from the caller's `va`, and room for `more` after them. 0, or -errno with
// nothing held.
static s64 call_copy_in(struct Proc *p, struct call_copy *c, u64 va, u64 len, size_t more) {
    c->size = (size_t)len + more;
    c->at   = proc_call_alloc(p, c->size);
    if (!c->at)                                      return -(s64)T_E_NOMEM;
    if (uaccess_copy_in(c->at, va, len) == 0)        return 0;
    call_copy_drop(p, c);
    return -(s64)T_E_FAULT;
}

// The caller's side of a staged transfer: the buffer at `va`, or, with iovcnt set,
// the entries of the vector whose array is there; from `skip` bytes into it on.
struct sys_user {
    u64 va;
    u64 skip;
    u32 iovcnt;
};

// Move `len` bytes between the stage and the caller's memory, and say how many went:
// fewer after a fault, by whole entries. A vector was judged before the call, but a
// peer thread may have rewritten it since, so each entry is read once here and what it
// says is checked again. One that no longer has room for `len` bytes is a fault too:
// what a gather leaves of the stage is the heap's old content.
static u64 sys_user_move(const struct sys_user *u, u8 *stage, u64 len, bool in) {
    if (u->iovcnt == 0)
        return (in ? uaccess_copy_in(stage, u->va + u->skip, len)
                   : uaccess_copy_out(u->va + u->skip, stage, len)) == 0 ? len : 0;
    u64 skip = u->skip, done = 0;
    for (u32 i = 0; i < u->iovcnt && done < len; i++) {
        struct t_vec e;
        if (uaccess_copy_in(&e, u->va + (u64)i * sizeof(e), sizeof(e)) != 0) break;
        if (skip >= e.len) { skip -= e.len; continue; }
        u64 at = e.base + skip, n = e.len - skip;
        if (n > len - done) n = len - done;
        if (!sys_validate_user_buf(at, n))           break;
        if ((in ? uaccess_copy_in(stage + done, at, n)
                : uaccess_copy_out(at, stage + done, n)) != 0) break;
        done += n;
        skip  = 0;
    }
    return done;
}

// Helper: look up an open KOBJ_SPOOR handle, validate rights. Returns a
// REF-HELD Spoor on success (NULL on bad fd / wrong kind / missing rights).
//
// #844: handle_get bumps the Spoor's refcount under the handle-table lock; that
// ref is TRANSFERRED to the caller, who MUST spoor_clunk() the returned Spoor
// when done. The borrow keeps the Spoor alive for the duration of the caller's
// use even if a sibling thread closes the fd concurrently (the old contract
// returned a bare borrowed pointer into the live table -- a TOCTOU UAF in a
// multi-threaded Proc). The obj is always a Spoor here (kind-gated), so
// handle_get's acquire was spoor_ref and the caller balances with spoor_clunk.
static struct Spoor *sys_lookup_spoor(struct Proc *p, hidx_t h, rights_t required) {
    struct Handle hh;
    if (handle_get(p, h, &hh) < 0)                   return NULL;
    if (hh.kind != KOBJ_SPOOR ||
        (hh.rights & required) != required) {
        handle_put(&hh);                             // drop the ref handle_get took
        return NULL;
    }
    return (struct Spoor *)hh.obj;                   // ref TRANSFERRED to caller
}

// sys_lookup_spoor where any one of the rights in `any` suffices. Same
// ref-transfer contract.
static struct Spoor *sys_lookup_spoor_any(struct Proc *p, hidx_t h, rights_t any) {
    struct Handle hh;
    if (handle_get(p, h, &hh) < 0)                   return NULL;
    if (hh.kind != KOBJ_SPOOR || (hh.rights & any) == 0) {
        handle_put(&hh);                             // drop the ref handle_get took
        return NULL;
    }
    return (struct Spoor *)hh.obj;                   // ref TRANSFERRED to caller
}

// A file as the handle that named it uses it: the Spoor, ref-held, and whether the
// handle's calls do not wait (handle_get_nowait).
struct rw_file {
    struct Spoor *c;
    bool          nowait;
};

// Helper: look up an open r/w-capable handle (KOBJ_SPOOR only) + validate
// rights. Fills *f and answers true, or false. Post-stalk-3c the only
// readable/writable handle kind is KOBJ_SPOOR -- a /srv connection endpoint
// is itself a KOBJ_SPOOR conn Spoor (the server side, and the CSRVCLIENT
// client side), driven through the devsrv read/write vtable. The client-side
// KObj_Srv conn handle that once bridged raw bytes here was retired with
// SYS_SRV_CONNECT; a KObj_Srv handle is now only a service listener, never a
// transport. The kind check (below) precedes any obj dereference.
// #844: f->c is a REF-HELD Spoor (false on bad fd / missing rights / wrong
// kind). Same ref-transfer contract as sys_lookup_spoor -- the caller MUST
// spoor_clunk() it. Only KOBJ_SPOOR is read/write-able (a KOBJ_SRV
// handle is a /srv listener, not a byte stream; the client + accepted conn
// endpoints are KOBJ_SPOOR conn Spoors driven by devsrv read/write). Returning
// the ref-held Spoor (not the live slot pointer) closes the TOCTOU where the
// slot dangled across the blocking dev->read / dev->write that callers run.
static bool sys_lookup_rw_file(struct Proc *p, hidx_t h, rights_t required,
                               struct rw_file *f) {
    struct Handle hh;
    if (handle_get_nowait(p, h, &hh, &f->nowait) < 0) return false;
    if ((hh.rights & required) != required ||
        hh.kind != KOBJ_SPOOR) {
        handle_put(&hh);
        return false;
    }
    f->c = (struct Spoor *)hh.obj;                   // ref TRANSFERRED to caller
    return true;
}

// The same for a call that does not wait on the file's content.
static struct Spoor *sys_lookup_rw_handle(struct Proc *p, hidx_t h,
                                          rights_t required) {
    struct rw_file f;
    return sys_lookup_rw_file(p, h, required, &f) ? f.c : NULL;
}

// Common user-VA range check (NULL / overflow / past UACCESS bound).
static bool sys_validate_user_buf(u64 buf_va, u64 len) {
    return uaccess_user_range_ok(buf_va, len);
}

// Is `off` a request to a conversation (9p_wire.h P9_DATA_*) on a file that is
// none? A server that reads such marks says so on the file's qid. For any other
// file the number is a position, and a write there would extend it.
static bool off_asks_a_stranger(const struct Spoor *c, s64 off) {
    return (u64)off >= P9_DATA_ASK && !(c->qid.type & QTPOLL);
}

// Is one call on `c` one message, which may be refused but never cut? The files of a
// Dev that keeps whole messages, and a conversation's (QTPOLL), whose bytes can be one
// datagram: what is cut off it is lost while the caller reads success. A terminal's
// server marks its file too, and its bytes are a row that may be cut anywhere.
static bool spoor_keeps_messages(struct Spoor *c) {
    if (c->qid.type & QTPOLL) return pts_resolve_spoor(c, NULL) <= 0;
    return c->dev && c->dev->whole_messages;
}

// Every gate a write passes once the Spoor is in hand, on a Spoor the caller holds
// (borrowed; the caller releases it), behind SYS_WRITE (the cursor) and SYS_PWRITE
// (`positioned`) alike (#37). At the cursor it reads the per-Spoor offset and
// advances it by the accepted count. At `off` (>= 0, the caller's check) it NEVER
// reads or advances the cursor -- the POSIX pwrite contract: concurrent positioned
// ops on one fd share no mutable state -- and gates on no s64 overflow at off + len
// and on dev->seekable (the SYS_LSEEK gate, RW-4 R2-F2), so positioned I/O on a
// pipe/cons/srv stream fails up front (the POSIX ESPIPE shape) instead of silently
// acting as a cursor-free write.
//
// The write routes through the Dev `.write` vtable, whose offset parameter has
// always been explicit (the Plan 9 shape) -- the cursor is syscall-layer sugar. A
// byte-mode /srv connection endpoint is itself a KOBJ_SPOOR conn Spoor, so its
// bytes ride this path too -- devsrv_write picks the server arm
// (srvconn_server_send_blocking, #348) or the CSRVCLIENT client arm
// (srvconn_client_send_blocking, CF-3 B) by the conn direction.
static s64 rw_file_write(struct rw_file f, const u8 *kbuf, u64 len,
                         bool positioned, s64 off) {
    struct Spoor *c = f.c;
    // #81: a T_OPATH navigation handle is NOT a byte-I/O channel (it is born R|W
    // for create/walk-target use but perm_check-exempt at open). Reject every
    // write, including len 0, so it cannot serve content (IDENTITY-DESIGN 9.4 #81).
    // Linux answers EBADF for read/write on an O_PATH descriptor; so do we.
    if (c->flag & CWALKONLY)                         return -T_E_BADF;
    // ESPIPE is the POSIX answer here, but T_E_SPIPE (29) is not in the errno
    // registry and appending one is signoff-bearing (CLAUDE.md: ERRORS.md is
    // ABI-bearing). Left at the flat -1 rather than answering a plausible-but-
    // wrong EINVAL -- status quo, not a new wrongness. See #100's residual note.
    if (positioned && len > (u64)INT64_MAX - (u64)off) return -T_E_INVAL;
    if (positioned && off_asks_a_stranger(c, off))   return -T_E_NOTSOCK;
    if (positioned && (!c->dev || !c->dev->seekable)) return -1;
    if (len == 0)                                    return 0;
    if (!c->dev)                                     return -T_E_INVAL;
    long (*write)(struct Spoor *, const void *, long, s64) =
        f.nowait ? c->dev->write_now : c->dev->write;
    if (!write)                                      return -T_E_INVAL;
    long n = write(c, kbuf, (long)len, positioned ? off : c->offset);
    // #3 (Area F errno-rollout): propagate a Dev's real -errno (dev9p now
    // returns -T_E_* for an ecode in 2..4095) instead of collapsing to -1.
    // The legacy -1 sentinel is unchanged -- the pouch/native boundary decodes
    // it to EIO, NOT EPERM (errno.h forbids a handler returning -T_E_PERM=1);
    // an ecode==1/EPERM server error still collides with the -1 sentinel ->
    // EIO (a wider channel is the ER-rollout's job). Clamp an out-of-window
    // negative so a future Dev cannot punch a fake-huge "success" through
    // pouch's [-4095,-1] error window (symmetric with the native saturation).
    if (n < 0) return (n < -4095) ? (s64)(-T_E_IO) : (s64)n;
    if (!positioned) c->offset += n;
    return (s64)n;
}

// The same on a Spoor no descriptor names: the vivarium's private /net Spoors (NP-5),
// which so still meet the gates an fd write would.
static s64 spoor_write_on(struct Spoor *c, const u8 *kbuf, u64 len,
                          bool positioned, s64 off) {
    return rw_file_write((struct rw_file){ .c = c, .nowait = false }, kbuf, len,
                         positioned, off);
}

#ifdef KERNEL_TESTS
// SYS_WRITE and SYS_PWRITE on a kernel buffer: the handle's lookup and the gates,
// without the stage. The lookup folds three rejects into one -- no such handle,
// wrong kobj kind, missing RIGHT_WRITE. All three are EBADF in POSIX terms (a write
// to a fd not open for writing is EBADF, not EACCES).
static s64 spoor_write_common(struct Proc *p, hidx_t h, const u8 *kbuf,
                              u64 len, bool positioned, s64 off) {
    if (!p || (!kbuf && len > 0))                    return -1;
    if (positioned && off < 0)                       return -T_E_INVAL;
    struct rw_file f;
    if (!sys_lookup_rw_file(p, h, RIGHT_WRITE, &f))  return -T_E_BADF;
    s64 r = rw_file_write(f, kbuf, len, positioned, off);
    spoor_clunk(f.c);
    return r;
}

s64 sys_write_for_proc(struct Proc *p, hidx_t h, const u8 *kbuf, u64 len) {
    return spoor_write_common(p, h, kbuf, len, /*positioned=*/false, 0);
}

s64 sys_pwrite_for_proc(struct Proc *p, hidx_t h, const u8 *kbuf, u64 len,
                        s64 off) {
    return spoor_write_common(p, h, kbuf, len, /*positioned=*/true, off);
}
#endif

// rw_file_write's twin, same contract: the gates a read passes once the Spoor is
// in hand, on a borrowed Spoor. devsrv_read picks the server arm
// (srvconn_server_recv*) or the CSRVCLIENT client arm (srvconn_client_recv). It leaves
// the cursor where it is; what was delivered goes to spoor_read_done.
static s64 rw_file_read_at(struct rw_file f, u8 *kbuf, u64 len, bool positioned,
                           s64 off) {
    struct Spoor *c = f.c;
    // #81: a T_OPATH navigation handle is NOT a byte-I/O channel -- reject every
    // read (the perm_check-exempt O_PATH open would otherwise be a read-bypass,
    // e.g. the 0400 /system.key via /bin/system.key). IDENTITY-DESIGN 9.4 #81.
    if (c->flag & CWALKONLY)                         return -T_E_BADF;
    if (positioned && len > (u64)INT64_MAX - (u64)off) return -T_E_INVAL;
    if (positioned && off_asks_a_stranger(c, off))   return -T_E_NOTSOCK;
    if (positioned && (!c->dev || !c->dev->seekable)) return -1;
    // With a mark, a read of no bytes is a question (dev9p_read).
    if (len == 0 && !(positioned && (u64)off >= P9_DATA_ASK)) return 0;
    if (!c->dev)                                     return -T_E_INVAL;
    long (*read)(struct Spoor *, void *, long, s64) =
        f.nowait ? c->dev->read_now : c->dev->read;
    if (!read)                                       return -T_E_INVAL;
    // The cursor is read with acquire and advanced with release, so what a Dev
    // published beside it before returning (devctl's /ctl/procs snapshot in
    // Spoor.aux) is seen by the next read at the advanced cursor on any CPU.
    long n = read(c, kbuf, (long)len,
                  positioned ? off : __atomic_load_n(&c->offset, __ATOMIC_ACQUIRE));
    // #3 (Area F errno-rollout): propagate a Dev's real -errno (dev9p now
    // returns -T_E_*) instead of collapsing to -1; clamp an out-of-window
    // negative to keep pouch's [-4095,-1] error window safe (see the write twin).
    return (n < -4095) ? (s64)(-T_E_IO) : (s64)n;
}

static s64 spoor_read_done(struct Spoor *c, s64 n, bool positioned) {
    if (n > 0 && !positioned) __atomic_add_fetch(&c->offset, n, __ATOMIC_RELEASE);
    return n;
}

// spoor_write_on's twin.
static s64 spoor_read_on(struct Spoor *c, u8 *kbuf, u64 len, bool positioned, s64 off) {
    return spoor_read_done(c, rw_file_read_at((struct rw_file){ .c = c, .nowait = false },
                                              kbuf, len, positioned, off), positioned);
}

// Dev.stored of a Spoor's file.
static bool spoor_is_stored(struct Spoor *c) {
    return c->dev && c->dev->stored && c->dev->stored(c);
}

#ifdef KERNEL_TESTS
// SYS_READ and SYS_PREAD on a kernel buffer; see the write twins.
static s64 spoor_read_common(struct Proc *p, hidx_t h, u8 *kbuf, u64 len,
                             bool positioned, s64 off) {
    if (!p || (!kbuf && len > 0))                    return -1;
    if (positioned && off < 0)                       return -T_E_INVAL;
    struct rw_file f;
    if (!sys_lookup_rw_file(p, h, RIGHT_READ, &f))   return -T_E_BADF;
    s64 r = spoor_read_done(f.c, rw_file_read_at(f, kbuf, len, positioned, off), positioned);
    spoor_clunk(f.c);
    return r;
}

s64 sys_read_for_proc(struct Proc *p, hidx_t h, u8 *kbuf, u64 len) {
    return spoor_read_common(p, h, kbuf, len, /*positioned=*/false, 0);
}

s64 sys_pread_for_proc(struct Proc *p, hidx_t h, u8 *kbuf, u64 len, s64 off) {
    return spoor_read_common(p, h, kbuf, len, /*positioned=*/true, off);
}
#endif

// Weft-6b-2 data drive: the zero-copy write fast-path. A large write whose user
// buffer points INTO a weft-bound /net data fd's shared ring moves through the
// ring (Tweftio) with NO copy-in -- so it is NOT capped at SYS_RW_MAX (the
// byte-copy scratch bound); the ring's payload region is the bound. Resolves the
// handle once; on a non-weft write it releases the ref and returns
// *handled = false so the caller takes the byte-copy path. Gated by the caller
// on len >= WEFT_HYBRID_THRESHOLD, so small writes never pay this lookup.
static s64 sys_write_weft_fastpath(struct Proc *p, hidx_t h, u64 buf_va,
                                   u64 len, bool *handled) {
    *handled = false;
    if (len > 0xFFFFFFFFull) return 0;              // beyond the u32 descriptor domain
    struct Spoor *c = sys_lookup_rw_handle(p, h, RIGHT_WRITE);
    if (!c) return 0;                               // bad fd -> the byte-copy path -EBADFs
    if (c->flag & CWALKONLY) { spoor_clunk(c); return 0; }   // O_PATH -> byte-copy rejects
    u32 accepted = 0;
    int v = dev9p_weft_try_write(c, buf_va, (u32)len, &accepted);
    if (v == 0) { spoor_clunk(c); return 0; }       // not a weft write -> byte-copy
    // v == 1 (handled OK) or a negative errno: the server refused, or the session
    // is dead, and the byte-copy path would fail identically; or the server's
    // count was past the request, which is no answer to trust. Surface it.
    s64 r;
    if (v == 1) { c->offset += accepted; r = (s64)accepted; }
    else        { r = v; }
    spoor_clunk(c);
    *handled = true;
    return r;
}

// One step of a user write: stage the user bytes in kernel memory and write them to
// the file, which the caller holds, at its cursor or at `off`: one write, however many
// pieces they are in. The caller judged the range or the vector.
//
// With no room for a stage the transfer goes on with what the frame holds, as a
// file's may end early. A message's may not (spoor_keeps_messages), so that one is
// refused.
static s64 spoor_write_staged(struct Proc *p, struct rw_file f, const struct sys_user *u,
                              u64 len, bool positioned, s64 off) {
    u8 frame[SYS_RW_STACK];
    struct sys_stage st;
    const bool whole = spoor_keeps_messages(f.c);
    u8 *scratch = sys_stage_take(p, &st, frame, len, /*shortens=*/!whole);
    if (!scratch) {
        if (whole)                                   return -T_E_NOMEM;
        scratch = frame;
        len     = SYS_RW_STACK;
    }
    // #100 (ER-3): a copy-in fault is EFAULT. This is the arm that actually
    // fires on a genuinely unmapped page -- the caller's sys_validate_user_buf is
    // only a range check.
    s64 wr = sys_user_move(u, scratch, len, /*in=*/true) == len
                 ? rw_file_write(f, scratch, len, positioned, off) : -T_E_FAULT;
    sys_stage_drop(p, &st);
    return wr;
}

// The read twin: read into kernel memory and copy out. A fault on the way out is
// EFAULT. A stored file has its bytes still, so those the caller did get are the
// answer; any other's are LOST. The cursor goes by the answer, in one step: one that
// went by what was read and came back would meet a peer thread's lseek in between.
//
// The stage is the caller's budget for as long as the read waits: of a file of messages
// it is no larger than one of them can be.
static s64 spoor_read_staged(struct Proc *p, struct rw_file f, const struct sys_user *u,
                             u64 len, bool positioned, s64 off) {
    struct Spoor *c = f.c;
    u32 message = c->dev ? c->dev->whole_messages : 0;
    if (message && len > message) len = message;
    u8 frame[SYS_RW_STACK];
    struct sys_stage st;
    const bool whole = spoor_keeps_messages(c);
    u8 *scratch = sys_stage_take(p, &st, frame, len, /*shortens=*/!whole);
    if (!scratch) {
        if (whole)                                   return -T_E_NOMEM;
        scratch = frame;
        len     = SYS_RW_STACK;
    }
    s64 got = rw_file_read_at(f, scratch, len, positioned, off);
    if (got > 0) {
        s64 moved = (s64)sys_user_move(u, scratch, (u64)got, /*in=*/false);
        if (moved < got)                                  // #100 (ER-3): as the copy-in twin
            got = (moved > 0 && spoor_is_stored(c)) ? moved : -T_E_FAULT;
    }
    sys_stage_drop(p, &st);
    return spoor_read_done(c, got, positioned);
}

// The most a step moves to or from a conversation: its largest datagram behind its
// header, and a byte more, for a longer one is the server's to refuse. A stream's
// frame carries no more either.
#define SYS_RW_CONV  ((u64)P9_DATA_ADDR_LEN + P9_DATAGRAM_MAX + 1u)

// The most one call moves, Linux's MAX_RW_COUNT.
#define SYS_RW_CALL  0x7ffff000ull

// One call's transfer on a file the caller holds, in steps each staged by itself. A
// message a Dev keeps whole is smaller than a step (dev.h), so none is split.
//
// A write goes on until everything is taken, as write(2) has it: a Dev that took some
// is asked again, and waits, or says why it takes no more. A read goes on only where
// the bytes are stored, for such a file is short of what it was asked for at a page's or
// a message's end too, and never makes the caller wait. Every other read is one
// question: the next one could sleep with bytes in hand. Bytes that moved win over
// what stopped the rest, POSIX's rule: they cannot be undone.
//
// With O_NONBLOCK a short write is the answer, but for a file's: a server that does
// not know the flag (ptyfs, for a terminal's master) takes what fits and would hold
// the next one.
static s64 spoor_rw_user(struct Proc *p, struct rw_file f, struct sys_user u, u64 total,
                         bool write, bool positioned, s64 off) {
    struct Spoor *c = f.c;
    const bool conv = (c->qid.type & QTPOLL) != 0;
    const u64  most = conv ? SYS_RW_CONV : SYS_RW_MAX;
    const bool file = spoor_is_stored(c);
    u64 done = 0;
    s64 n;
    if (total > SYS_RW_CALL) total = SYS_RW_CALL;
    do {
        u64 step = (total - done < most) ? total - done : most;
        n = write ? spoor_write_staged(p, f, &u, step, positioned, off)
                  : spoor_read_staged(p, f, &u, step, positioned, off);
        if (n <= 0) break;
        done   += (u64)n;
        u.skip += (u64)n;
        if (conv) {
            // What stops the rest is not this caller's to hear (9p_wire.h).
            if (!positioned || (u64)off < P9_DATA_ASK) off = 0;
            off       |= (s64)(P9_DATA_ASK | P9_DATA_REST);
            positioned = true;
        } else if (positioned) {
            off += n;
        }
        // Whether to wait is the handle's to say on some Devs, the open file's on the
        // rest (Dev.read_now).
        if (!file && (!write || ((u64)n < step &&
                                 (f.nowait || (spoor_flag_get(c) & CNONBLOCK))))) break;
        // Nothing here has to sleep, and the entries may all name the same memory, so
        // a call can go on for 2 GiB on no more than its own CPU.
        sched_yield_if_asked();
    } while (done < total && !thread_die_pending(current_thread()));
    return done > 0 ? (s64)done : n;
}

// Both through handle `h`: the lookup's three rejects are EBADF, and #844's
// reference keeps the Spoor alive across the blocking call.
VISIBLE_IF_KERNEL_TESTS
s64 sys_write_staged(struct Proc *p, hidx_t h, u64 buf_va, u64 len, bool positioned,
                     s64 off) {
    if (positioned && off < 0)                       return -T_E_INVAL;
    struct rw_file f;
    if (!sys_lookup_rw_file(p, h, RIGHT_WRITE, &f))  return -T_E_BADF;
    s64 wr = spoor_rw_user(p, f, (struct sys_user){ .va = buf_va }, len, true, positioned, off);
    spoor_clunk(f.c);
    return wr;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_read_staged(struct Proc *p, hidx_t h, u64 buf_va, u64 len, bool positioned,
                    s64 off) {
    if (positioned && off < 0)                       return -T_E_INVAL;
    struct rw_file f;
    if (!sys_lookup_rw_file(p, h, RIGHT_READ, &f))   return -T_E_BADF;
    s64 got = spoor_rw_user(p, f, (struct sys_user){ .va = buf_va }, len, false, positioned, off);
    spoor_clunk(f.c);
    return got;
}

static s64 sys_write_handler(u64 hraw, u64 buf_va, u64 len) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (!sys_validate_user_buf(buf_va, len))         return -T_E_FAULT;   // #100

    // Weft zero-copy fast-path: a large write whose buffer points into a
    // weft-bound /net data fd's shared ring goes through the ring (no copy-in,
    // NOT SYS_RW_MAX-capped). Gated on the hybrid threshold so small writes are
    // unaffected (they fall straight through to the byte-copy path).
    if (len >= WEFT_HYBRID_THRESHOLD) {
        bool weft_handled = false;
        s64 wr = sys_write_weft_fastpath(p, sys_hidx_arg(hraw), buf_va, len, &weft_handled);
        if (weft_handled) return wr;
    }

    if (len == 0) {
        // Validate the handle even for zero-length writes (POSIX
        // discipline: bad fd should return -EBADF regardless of len).
        // #100 (ER-3): it now DOES -- this comment stated the intent while the
        // code below returned the flat -1 that reads as EPERM to a Linux guest.
        // #844: the lookup transfers a Spoor ref; release it immediately
        // (validation only -- no I/O on a zero-length write).
        struct Spoor *c0 = sys_lookup_rw_handle(p, sys_hidx_arg(hraw), RIGHT_WRITE);
        if (!c0)                                     return -T_E_BADF;
        // #81 F1: the gate must cover the len==0 fast-path too (it short-circuits
        // before spoor_write_on) -- an O_PATH handle does NO byte I/O, incl. 0.
        if (c0->flag & CWALKONLY)                  { spoor_clunk(c0); return -T_E_BADF; }
        spoor_clunk(c0);
        return 0;
    }

    return sys_write_staged(p, sys_hidx_arg(hraw), buf_va, len, /*positioned=*/false, 0);
}

// Weft-6b-3 data drive (RX): the zero-copy read fast-path. A large read whose
// user buffer points INTO a weft-bound /net data fd's shared ring recvs through
// the ring (Tweftio READ) with NO copy-out -- netd writes the bytes directly into
// the guest's shared mapping, so the read is NOT capped at SYS_RW_MAX (the
// byte-copy scratch bound) and the handler does NO uaccess_store on this path.
// Resolves the handle once; on a non-weft read it releases the ref and returns
// *handled = false so the caller takes the byte-copy path. Gated by the caller on
// len >= WEFT_HYBRID_THRESHOLD, so small reads never pay this lookup. Mirrors
// sys_write_weft_fastpath.
static s64 sys_read_weft_fastpath(struct Proc *p, hidx_t h, u64 buf_va,
                                  u64 len, bool *handled) {
    *handled = false;
    if (len > 0xFFFFFFFFull) return 0;              // beyond the u32 descriptor domain
    struct Spoor *c = sys_lookup_rw_handle(p, h, RIGHT_READ);
    if (!c) return 0;                               // bad fd -> the byte-copy path -EBADFs
    if (c->flag & CWALKONLY) { spoor_clunk(c); return 0; }   // O_PATH -> byte-copy rejects
    u32 got = 0;
    int v = dev9p_weft_try_read(c, buf_va, (u32)len, &got);
    if (v == 0) { spoor_clunk(c); return 0; }       // not a weft read -> byte-copy
    // v == 1 (handled OK; netd wrote the bytes into the guest's ring) or a negative
    // errno (as the write's): surface it.
    s64 r;
    if (v == 1) { c->offset += got; r = (s64)got; }
    else        { r = v; }
    spoor_clunk(c);
    *handled = true;
    return r;
}

static s64 sys_read_handler(u64 hraw, u64 buf_va, u64 len) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (!sys_validate_user_buf(buf_va, len))         return -T_E_FAULT;   // #100

    // Weft zero-copy fast-path (RX): a large read whose buffer points into a
    // weft-bound /net data fd's shared ring recvs through the ring (no copy-out,
    // NOT SYS_RW_MAX-capped). Gated on the hybrid threshold so small reads are
    // unaffected (they fall straight through to the byte-copy path).
    if (len >= WEFT_HYBRID_THRESHOLD) {
        bool weft_handled = false;
        s64 rd = sys_read_weft_fastpath(p, sys_hidx_arg(hraw), buf_va, len, &weft_handled);
        if (weft_handled) return rd;
    }

    if (len == 0) {
        struct Spoor *c0 = sys_lookup_rw_handle(p, sys_hidx_arg(hraw), RIGHT_READ);
        if (!c0)                              return -T_E_BADF;   // #844: validate + release
        // #81 F1: the gate must cover the len==0 fast-path too (it short-circuits
        // before spoor_read_on) -- an O_PATH handle does NO byte I/O, incl. 0.
        if (c0->flag & CWALKONLY)                  { spoor_clunk(c0); return -T_E_BADF; }
        spoor_clunk(c0);
        return 0;
    }

    return sys_read_staged(p, sys_hidx_arg(hraw), buf_va, len, /*positioned=*/false, 0);
}

// =============================================================================
// SYS_PREAD / SYS_PWRITE — positioned byte I/O (#37).
// =============================================================================
//
// Thin twins of sys_read_handler / sys_write_handler: the same user-buffer
// validation and staged steps, routed to the positioned inners. Deliberately NO weft fast-path -- a weft flow is a
// stream, so positioned I/O on it has no meaning; the byte path's
// dev->seekable gate rejects nothing there (dev9p is seekable) but netd's
// data files are the only weft-bound fids and no consumer preads them, while
// wiring the fast-path would put the cursor-free contract inside the
// weft accounting for zero benefit. len==0 rides the inner's
// validate-then-0 path (the POSIX EBADF discipline incl. the #81 O_PATH
// gate and the positioned off/seekable gates).

static s64 sys_pread_in(struct Proc *p, u64 hraw, u64 buf_va, u64 len,
                          u64 off_raw) {
    // A range check only (the copy below catches an unmapped page), but a bad
    // buffer is EFAULT here exactly as in SYS_READ (#100).
    if (!sys_validate_user_buf(buf_va, len))         return -T_E_FAULT;
    return sys_read_staged(p, sys_hidx_arg(hraw), buf_va, len, /*positioned=*/true, (s64)off_raw);
}

static s64 sys_pwrite_in(struct Proc *p, u64 hraw, u64 buf_va, u64 len,
                          u64 off_raw) {
    // A range check only (the copy below catches an unmapped page), but a bad
    // buffer is EFAULT here exactly as in SYS_WRITE (#100).
    if (!sys_validate_user_buf(buf_va, len))         return -T_E_FAULT;
    return sys_write_staged(p, sys_hidx_arg(hraw), buf_va, len, /*positioned=*/true, (s64)off_raw);
}

static s64 sys_pread_handler(u64 hraw, u64 buf_va, u64 len, u64 off_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    return sys_pread_in(p, hraw, buf_va, len, off_raw);
}

static s64 sys_pwrite_handler(u64 hraw, u64 buf_va, u64 len, u64 off_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    return sys_pwrite_in(p, hraw, buf_va, len, off_raw);
}

#ifdef KERNEL_TESTS
s64 sys_pread_for_test(struct Proc *p, u64 h, u64 buf_va, u64 len, u64 off) {
    return sys_pread_in(p, h, buf_va, len, off);
}
#endif // KERNEL_TESTS
#ifdef KERNEL_TESTS
s64 sys_pwrite_for_test(struct Proc *p, u64 h, u64 buf_va, u64 len, u64 off) {
    return sys_pwrite_in(p, h, buf_va, len, off);
}
#endif // KERNEL_TESTS

// =============================================================================
// SYS_CLOSE / SYS_DUP — handle table operations (P5-fd-syscalls).
// =============================================================================
//
// SYS_CLOSE(fd) → 0; -T_E_BADF on an invalid fd; -T_E_IO when the last
//                 close's Dev hook failed, or -T_E_NOSPC / -T_E_DQUOT when
//                 its server refused for space (the fd is closed either way).
//                 For KOBJ_SPOOR handles the release routes to
//                 spoor_clunk_rc.
//
// SYS_DUP(oldfd, new_rights) → new fd (>=0) on success, -T_E_MFILE on a
//                              full table, -1 on bad oldfd / rights
//                              elevation. handle_dup's RightsCeiling check
//                              rejects new_rights that aren't a
//                              subset of oldfd's rights. For
//                              KOBJ_SPOOR the acquire path calls
//                              spoor_ref so each handle independently
//                              holds a reference.

// #100 (ER-3): handle_close's own -1 means "no such slot / not a live handle"
// -- EBADF. Mapped HERE rather than inside handle_close so the internal
// contract (and its ~20 kernel callers, which test == 0 or ignore the result)
// stays byte-unchanged. ARCH 21.11: a last close whose Dev hook failed (dev9p's
// write-behind flush, now or latched earlier) is EIO, or the space errno a
// server refused for (vote M28: ENOSPC, EDQUOT), and the fd is closed all the
// same -- POSIX leaves the descriptor's state unspecified after an EIO close,
// and Linux, like us, never leaves it open.
static s64 sys_close_in(struct Proc *p, u64 hraw) {
    int crc;
    if (handle_close_report(p, sys_hidx_arg(hraw), &crc) != 0)
        return (s64)(-T_E_BADF);
    if (crc == -T_E_NOSPC || crc == -T_E_DQUOT) return (s64)crc;
    return crc < 0 ? (s64)(-T_E_IO) : 0;
}

static s64 sys_close_handler(u64 hraw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    return sys_close_in(p, hraw);
}

#ifdef KERNEL_TESTS
s64 sys_close_for_test(struct Proc *p, u64 h) { return sys_close_in(p, h); }
#endif

// =============================================================================
// SYS_FSTAT / SYS_LSEEK — POSIX-shaped file-metadata + seek surfaces.
// =============================================================================
//
// P6-pouch-stratumd-boot sub-chunk 16b-gamma. Closes the boot mount path:
// stratumd's `stm_keyfile_load` opens /system.key, calls fstat() to learn
// the size (size-check gate), reads 8 bytes to identify the keyfile format,
// lseek(SEEK_SET, 0) to rewind, then reads the rest. Without these two
// syscalls, stratumd's keyfile_load fails at the first fstat / lseek and
// the system-pool mount never starts.
//
// SYS_FSTAT routes through dev->stat_native. Every Dev a namespace fd can carry
// implements it except devcap (the /cap elevation leaves); the other slotless
// Devs (devnull, devzero, devfull, devrandom, devnone) are reached only by a
// direct attach, since /dev/* fds carry devdev. A slotless Dev answers
// -T_E_IO. A /srv listener, which is no Spoor, is a socket (vote 222); a handle of any
// other kind answers -T_E_BADF. A devsrv conn SPOOR (dc='s') serves fstat via
// devsrv_stat_native since #957.
//
// SYS_LSEEK manipulates the per-Spoor `s64 offset` cursor that SYS_READ /
// SYS_WRITE advance per call. SEEK_END queries dev->stat_native for size;
// Devs without stat_native cannot service SEEK_END (-T_E_IO). At v1.0
// no per-Spoor cursor lock — concurrent lseek/read/write on the same fd
// from different threads is unspecified (POSIX user serializes).

// Inner — kernel-side helper exposing the t_stat fill for a Spoor.
// Returns 0 on success (out populated), -1 for a NULL Spoor or a Dev with no
// stat_native slot, or the Dev's own failure verbatim (dev9p's is the server's
// -errno; other Devs answer -1).
// Non-static (declared in <thylacine/spoor.h>): the stalk resolver shares this
// stat-fetch for its per-component X-search.
int spoor_stat_native(struct Spoor *c, struct t_stat *out) {
    if (!c || !out)                                  return -1;
    if (!c->dev || !c->dev->stat_native)             return -1;
    int rc = c->dev->stat_native(c, out);
    // #100: the device identity is the Spoor's (Plan 9 Chan.dev), not the Dev's.
    // Stamp it after a clean fill so (devno, qid.path) uniquely names a file across
    // mount sessions -- fstat and the stat leaf-Spoor fallback both land here; the
    // pounce fused-query path stamps its own leaf in stalk_core. A single-
    // instance Dev has one number for all its Spoors, a dev9p session one of its own.
    if (rc == 0) out->devno = c->devno;
    return rc;
}

// #194: sample the backing file's size for the Image-cache file_limit stamp.
// BURROW_FILE_LIMIT_UNKNOWN when the Dev cannot answer -- the CALLER owns the
// failure policy (exec admits unknown for the immutable baked ramfs; the
// guest-facing phenotype mmap arm refuses it).
u64 spoor_file_size_vers(struct Spoor *c, u32 *vers_out) {
    struct t_stat st;
    if (spoor_stat_native(c, &st) != 0)
        return BURROW_FILE_LIMIT_UNKNOWN;
    if (vers_out) *vers_out = st.qid_vers;
    return st.size;
}

u64 spoor_file_size(struct Spoor *c) {
    return spoor_file_size_vers(c, NULL);
}

// The /srv listener that handle h of p names, or NULL. *hh is the snapshot: it holds the
// registry the service is an entry of, so handle_put waits until the service is done
// with, over a sleep too.
static struct SrvService *listener_of_handle(struct Proc *p, hidx_t h, struct Handle *hh) {
    if (handle_get(p, h, hh) < 0) return NULL;
    if (hh->kind == KOBJ_SRV && hh->obj && *(const u64 *)hh->obj == SRV_SERVICE_MAGIC)
        return (struct SrvService *)hh->obj;
    handle_put(hh);
    return NULL;
}

// Inner — kernel-side core (the #37 *_for_proc testable shape): resolve `hraw`
// in `p`'s handle table and fill a KERNEL `struct t_stat`. Extracted at V-1b so
// the native handler and the VIVARIUM `fstat` translator share ONE body: the
// kind gate, the ref discipline and the Dev call are literally the same code
// for a phenotyped and a native caller, which is how I-43 ("shape, never
// authority") holds by construction rather than by review.
//
// Returns 0, -T_E_BADF for a handle that names neither a Spoor nor a /srv listener
// (empty, closed, out of range, or another kind), or the Dev's refusal mapped as
// stalk's err_code maps
// it, so fstat and stat answer one object's failure alike: a real -errno in
// [-4095,-2] crosses as itself, and the generic -1 (no stat_native slot, or a
// Dev's flat failure -- the value a server EPERM also arrives as) reads -T_E_IO.
// The one exception is a Dev's -T_E_BADF: the handle is live here, so it reads
// -T_E_IO, and EBADF from fstat always means the number names nothing. (A 9P
// server's EBADF already arrives as -T_E_IO: the client folds it at map_error.)
// The phenotype returns this verbatim, so a Linux guest sees the same errno.
VISIBLE_IF_KERNEL_TESTS
s64 sys_fstat_for_proc(struct Proc *p, u64 hraw, struct t_stat *out_k) {
    if (!p || !out_k)                                return -1;

    // No rights mask (#46): fstat observes metadata, not content -- POSIX
    // fstat(2) works on ANY valid fd (Linux: O_WRONLY, O_PATH, anything;
    // Plan 9 Tstat / 9P2000.L Tgetattr have no open/read requirement). The
    // original RIGHT_READ tightening ("every v1.0 caller that fstats also
    // reads") was falsified by the standard POSIX write-then-stat pattern:
    // an O_WRONLY create mints a WRITE-only handle (omode-derived rights,
    // A-3 F1), and cmd/go's putIndexEntry fstats exactly such an fd for its
    // truncate no-op gate -- the -1 made it self-delete every fresh go-cache
    // index entry. The tightening also guarded nothing for any Proc that
    // can WALK the path: the same file's metadata is already reachable by
    // re-walking it O_PATH (#81 keeps fstat allowed on O_PATH, the Linux
    // semantics). The one real residual (#46 audit F1) -- a spawn-endowed
    // rights-stripped handle in a child whose Territory cannot walk the
    // file now reveals its metadata -- is ACCEPTED by the POSIX/Plan 9
    // fd-passing precedent (a passed fd conveys fstat; the endower chose to
    // pass it; rights-stripping bounds read/write/transfer, never metadata
    // secrecy). Kind-gate only (KOBJ_SPOOR, or a /srv listener below) -- the
    // SYS_LSEEK rights-0 precedent. #844: c is REF-HELD; spoor_clunk on
    // every exit -- the ref keeps c alive across the (possibly blocking)
    // dev->stat_native.
    struct Spoor *c = sys_lookup_rw_handle(p, sys_hidx_arg(hraw), 0);
    if (!c) {
        struct Handle hh;
        struct SrvService *svc = listener_of_handle(p, sys_hidx_arg(hraw), &hh);
        if (!svc)                                     return -(s64)T_E_BADF;
        srv_listener_stat(svc, proc_stripes(p), out_k);
        handle_put(&hh);
        return 0;
    }

    int sr = spoor_stat_native(c, out_k);
    spoor_clunk(c);
    if (sr == 0)                                     return 0;
    if (sr == -(int)T_E_BADF)                        return -(s64)T_E_IO;
    return (sr <= -2 && sr >= -4095) ? (s64)sr : -(s64)T_E_IO;
}

static s64 sys_fstat_handler(u64 hraw, u64 stat_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // user-VA range validation. The full struct must lie within the
    // user-VA bound; sys_validate_user_buf rejects an out-of-range
    // base or end. Alignment is not required — the per-byte store
    // loop tolerates any alignment.
    if (!sys_validate_user_buf(stat_va, sizeof(struct t_stat)))
        return -(s64)T_E_FAULT;

    struct t_stat ks;
    s64 rc = sys_fstat_for_proc(p, hraw, &ks);
    if (rc != 0)                                     return rc;

    // Copy out to user-VA. Per-byte uaccess_store_u8; on fault the user-VA may
    // have partially-written bytes (consistent with SYS_READ).
    const u8 *src = (const u8 *)&ks;
    for (u64 i = 0; i < sizeof(struct t_stat); i++) {
        if (uaccess_store_u8(stat_va + i, src[i]) != 0) return -(s64)T_E_FAULT;
    }
    return 0;
}

static s64 sys_lseek_handler(u64 hraw, u64 offset_raw, u64 whence_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // Whence range check before any handle work — cheap reject of
    // structurally invalid calls. #100 (ER-3): EINVAL, POSIX's answer for an
    // unrecognized whence.
    //
    // A whence that does not fit 32 bits is refused like one that names no
    // seek (ERRORS.md principle 6; this narrowed it from #102 F6 until the
    // operator's 2026-10-13 vote). A Linux guest may leave junk in x2[63:32],
    // because Linux's SYSCALL_DEFINE narrows `unsigned int whence`; the
    // vivarium's lseek row narrows that word before this handler runs, so the
    // truncation stays Linux's and never becomes the native ABI.
    if (whence_raw > 0xffffffffull)                  return -T_E_INVAL;
    u32 whence = (u32)whence_raw;
    if (whence != T_SEEK_SET &&
        whence != T_SEEK_CUR &&
        whence != T_SEEK_END)                        return -T_E_INVAL;

    // No rights mask: lseek manipulates the per-Spoor cursor, not content.
    // #844: c is REF-HELD (sys_lookup_rw_handle kind-gates to KOBJ_SPOOR +
    // RIGHT 0); the ref keeps c alive across the SEEK_END dev->stat_native
    // (which may block). spoor_clunk on EVERY exit below.
    struct Spoor *c = sys_lookup_rw_handle(p, sys_hidx_arg(hraw), 0);
    if (!c)                                           return -T_E_BADF;   // #100

    // Reject lseek on a non-seekable Dev (POSIX lseek(2) on a pipe -> ESPIPE).
    // RW-4 R2-F2: the old `dev->stat_native == NULL` heuristic broke when #957
    // (devsrv) + A-4b (devproc) gave non-seekable Devs a .stat_native for fstat,
    // regressing lseek to succeed on an offset their read/write ignore. The
    // explicit dev->seekable flag (devramfs + dev9p only) decouples fstat-ability
    // from seekability.
    //
    // #100 (ER-3) RESIDUAL: ESPIPE is what POSIX names, and it is precisely
    // what this arm means -- but T_E_SPIPE (29) is not in the registry, and
    // appending an errno is signoff-bearing (CLAUDE.md: ERRORS.md is ABI-bearing,
    // updates require user signoff). Answering EINVAL instead would be the
    // "differently wrong" trap #100's own analysis warns about, so this stays
    // at the flat -1 until the append is approved. The three sibling sites are
    // the positioned arms of spoor_{read,write}_common.
    if (!c->dev->seekable)                          { spoor_clunk(c); return -1; }

    s64 offset = (s64)offset_raw;
    s64 new_off;

    // #100 (ER-3): every arm below rejects because the RESULTING OFFSET is
    // unrepresentable or negative, which is exactly what POSIX lseek(2) names
    // EINVAL for -- so unlike the ESPIPE arm above, there is a correct code
    // available and no guessing involved. (EOVERFLOW would be the finer answer
    // for the two pure-overflow guards, but T_E_OVERFLOW is not in the registry
    // and the outcome is the same class: no valid offset exists.) The two
    // stat-failure arms are EIO -- the size could not be determined.
    switch (whence) {
    case T_SEEK_SET:
        if (offset < 0)                             { spoor_clunk(c); return -T_E_INVAL; }
        new_off = offset;
        break;
    case T_SEEK_CUR: {
        s64 cur = c->offset;
        if (offset > 0 && cur > INT64_MAX - offset) { spoor_clunk(c); return -T_E_INVAL; }
        if (offset < 0 && cur < INT64_MIN - offset) { spoor_clunk(c); return -T_E_INVAL; }
        new_off = cur + offset;
        if (new_off < 0)                            { spoor_clunk(c); return -T_E_INVAL; }
        // A question: storing the answer would rewind a peer's read that moved
        // the cursor meanwhile. ftell asks this, and so does a lock call's
        // SEEK_CUR.
        if (offset == 0)                            { spoor_clunk(c); return cur; }
        break;
    }
    case T_SEEK_END: {
        struct t_stat ks;
        if (spoor_stat_native(c, &ks) != 0)         { spoor_clunk(c); return -T_E_IO; }
        s64 size = (s64)ks.size;
        if (size < 0)                               { spoor_clunk(c); return -T_E_IO; }
        if (offset > 0 && size > INT64_MAX - offset){ spoor_clunk(c); return -T_E_INVAL; }
        if (offset < 0 && size < INT64_MIN - offset){ spoor_clunk(c); return -T_E_INVAL; }
        new_off = size + offset;
        if (new_off < 0)                            { spoor_clunk(c); return -T_E_INVAL; }
        break;
    }
    default:
        // Unreachable: whence was range-checked above. Kept as a fail-closed
        // backstop, and EINVAL for the same reason the range check is.
        spoor_clunk(c);
        return -T_E_INVAL;
    }

    c->offset = new_off;
    spoor_clunk(c);
    return new_off;
}

// =============================================================================
// SYS_STAT — path-stat in one syscall (POUNCE; docs/POUNCE-DESIGN.md §7).
// =============================================================================
//
// Replaces the O_PATH walk-open + SYS_FSTAT + close emulation (3 syscalls,
// 13 RPCs on a 4-deep dev9p path) with one syscall whose resolution is the
// stalk walk-QUERY: on a walk_attrs Dev the leaf's attrs arrive fused with
// the walk — 1 RPC, no handle, no Spoor, no server fid. The path X-search is
// byte-identical to the emulation's (STALK_STAT == STALK_WALK's checks;
// POSIX stat authority is the path X-search only, which is exactly what
// O_PATH granted: it skips the R/W perm_check, and SYS_FSTAT is kind-gated
// only, #46).

// Inner — kernel-side core (the #37 *_for_proc testable shape): `path` is
// kernel memory, NUL-terminated at path[path_len], already NUL-free within;
// *out_k is kernel scratch. Returns 0 / -1 (structural) / -errno (resolution).
// D-1: `stalk_flags` is 0 (follow a final symlink -- POSIX stat) or
// STALK_NOFOLLOW (the lstat shape -- the final link's OWN record); the
// vivarium newfstatat shell passes it for AT_SYMLINK_NOFOLLOW. Native SYS_STAT
// passes 0 and native SYS_LSTAT STALK_NOFOLLOW (operator vote 2026-10-20).
VISIBLE_IF_KERNEL_TESTS
s64 sys_stat_for_proc(struct Proc *p, const char *path, u64 path_len,
                      u32 stalk_flags, struct t_stat *out_k) {
    if (!p || !path || !out_k)                       return -1;
    if (path_len == 0 || path_len > SYS_OPEN_PATH_MAX) return -1;
    if (!p->territory)                               return -1;

    // RW-4 SA-F1: atomic root read+ref under ns_lock (races a concurrent
    // pivot_root otherwise).
    struct Spoor *start = territory_root_ref(p->territory);
    if (!start)                                      return -(s64)T_E_NOENT;

    // LS-4: a relative path resolves against the Territory cwd — the same
    // join SYS_OPEN's FROM_ROOT arm performs (stalk re-clamps '..' at
    // root_spoor, so the join cannot escape containment; I-28). #83: the join
    // is verbatim, so stalk applies its own '.'/'..'/trailing-slash gates.
    char joined[SYS_OPEN_PATH_MAX + 1];
    const char *rpath = path;
    u64 rlen = path_len;
    if (path[0] != '/') {
        int jl = territory_join_cwd(p->territory, path, path_len,
                                    joined, sizeof(joined));
        if (jl < 0) { spoor_clunk(start); return -1; }
        rpath = joined;
        rlen  = (u64)jl;
    }

    int serr = T_E_NOENT;
    int rc = stalk_stat(p, start, rpath, rlen, stalk_flags, out_k, &serr);
    spoor_clunk(start);
    if (rc != 0)                                     return -(s64)serr;
    return 0;
}

// readlink core (the git chunk; VIVARIUM.md section 6.26). Resolves `path` (the
// SYS_STAT resolution: cwd-join for a relative path, containment at root_spoor)
// with STALK_WALK|STALK_NOFOLLOW so the LINK ITSELF is the quarry, then reads
// its target via the Dev's .readlink slot into `tgt` (kernel memory, at least
// SYS_OPEN_PATH_MAX bytes; no NUL is written). The #37 *_for_proc shape, as
// sys_stat_for_proc: `path` is kernel memory, already NUL-free. Returns the
// target's length (1..SYS_OPEN_PATH_MAX), -1 (structural), or -errno.
VISIBLE_IF_KERNEL_TESTS
s64 sys_readlink_target_for_proc(struct Proc *p, const char *path, u64 path_len,
                                 char *tgt) {
    if (!p || !path || !tgt)                         return -1;
    if (path_len == 0 || path_len > SYS_OPEN_PATH_MAX) return -1;
    if (!p->territory)                               return -1;

    struct Spoor *start = territory_root_ref(p->territory);
    if (!start)                                      return -(s64)T_E_NOENT;
    char joined[SYS_OPEN_PATH_MAX + 1];
    const char *rpath = path;
    u64 rlen = path_len;
    if (path[0] != '/') {
        int jl = territory_join_cwd(p->territory, path, path_len,
                                    joined, sizeof(joined));
        if (jl < 0) { spoor_clunk(start); return -1; }
        rpath = joined;
        rlen  = (u64)jl;
    }

    // WALK|NOFOLLOW: stalk.h:70 -- the final symlink is NOT followed, so the
    // returned Spoor IS the link (its qid carries QTSYMLINK). stalk_err (not
    // stalk) so a walk failure keeps its CAUSE -- EACCES on a no-X-search
    // component, ELOOP on an intermediate-link cycle -- rather than flattening
    // to a bare ENOENT (the F3 note; the sibling faccessat/fchmodat resolvers
    // already use the errno-aware form via sys_stat_for_proc / stalk_err).
    int serr = T_E_NOENT;
    struct Spoor *q = stalk_err(p, start, rpath, rlen,
                                STALK_WALK | STALK_NOFOLLOW, 0, &serr);
    spoor_clunk(start);
    if (!q)                                          return -(s64)serr;

    // EINVAL when the final component is not a symlink -- the POSIX contour git
    // relies on to treat a path as a plain file. An opaque leaf (a Dev with no
    // .readlink) is, from the caller's view, likewise not a readable link.
    if (!(q->qid.type & QTSYMLINK) || !q->dev || !q->dev->readlink) {
        spoor_clunk(q);
        return -(s64)T_E_INVAL;
    }

    long tlen = q->dev->readlink(q, tgt, SYS_OPEN_PATH_MAX);
    spoor_clunk(q);
    // A NEGATIVE return is the Dev's REAL errno (dev9p_wire_errno bounds it:
    // -T_E_INTR on a caught-note unwind, -T_E_IO on a transport drop, -T_E_NOENT
    // on a degenerate empty target) -- preserve it. Flattening it to EINVAL (the
    // F2 defect) would tell git's real_path "this component is NOT a symlink,
    // treat it as a plain file" -- a silent wrong resolution on a merely
    // interrupted RPC, since EINVAL is precisely readlink(2)'s not-a-symlink
    // signal. The stalk.c:355 vtable-defense (a Dev must return 1..max) applies
    // only to a NON-negative out-of-range length: 0 or > max is a malformed
    // target, which IS EINVAL.
    if (tlen < 0)                                    return (s64)tlen;
    if (tlen == 0 || tlen > SYS_OPEN_PATH_MAX)       return -(s64)T_E_INVAL;
    return (s64)tlen;
}

// The readlink shell both entries share -- the phenotype's readlinkat and the
// native SYS_READLINK: resolve and read the target, then copy min(target,
// bufsiz) bytes out. readlink(2) does NOT NUL-terminate and returns the byte
// count. buf_va/bufsiz are the still-user destination, validated HERE, before
// the copy-out.
VISIBLE_IF_KERNEL_TESTS
s64 sys_readlink_for_proc(struct Proc *p, const char *path, u64 path_len,
                          u64 buf_va, u64 bufsiz) {
    // POSIX readlink(2): a zero-size buffer is EINVAL.
    if (bufsiz == 0)                                 return -(s64)T_E_INVAL;

    // Not on the stack: the caller's path and the joined one are there already, with a
    // resolution under them.
    char *tgt = proc_stage_alloc(p, SYS_OPEN_PATH_MAX + 1u);
    if (!tgt)                                        return -(s64)T_E_NOMEM;
    s64 n = sys_readlink_target_for_proc(p, path, path_len, tgt);

    // THE COPY-OUT (the getdents64 P0 class): the destination is a raw user
    // pointer, so validate the exact span before writing. uaccess_copy_out's
    // fault fixup engages only for user-half VAs -- an unvalidated kernel-half
    // buf would extinct or corrupt kernel memory.
    if (n > 0 && (u64)n > bufsiz) n = (s64)bufsiz;
    if (n >= 0 && (!sys_validate_user_buf(buf_va, (u64)n) ||
                   uaccess_copy_out(buf_va, tgt, (u64)n) != 0)) n = -(s64)T_E_FAULT;
    proc_stage_free(p, tgt, SYS_OPEN_PATH_MAX + 1u);
    return n;
}

static s64 sys_stat_handler(u64 path_va, u64 path_len_raw, u64 stat_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (path_len_raw == 0)                           return -1;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -1;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -1;
    if (!sys_validate_user_buf(stat_va, sizeof(struct t_stat))) return -1;

    // Copy the path into kernel scratch + reject embedded NUL (the SYS_OPEN
    // prologue shape; '/' is allowed — stalk tokenizes it).
    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -1;
        if (b == '\0')                               return -1;
        path_scratch[i] = (char)b;
    }
    path_scratch[path_len_raw] = '\0';

    struct t_stat ks;
    s64 rc = sys_stat_for_proc(p, path_scratch, path_len_raw, 0, &ks);
    if (rc != 0)                                     return rc;

    // Copy out to user-VA (per-byte, the SYS_FSTAT shape; a fault may leave
    // partially-written bytes, consistent with SYS_READ).
    const u8 *src = (const u8 *)&ks;
    for (u64 i = 0; i < sizeof(struct t_stat); i++) {
        if (uaccess_store_u8(stat_va + i, src[i]) != 0) return -1;
    }
    return 0;
}

// SYS_LSTAT and SYS_READLINK (operator vote 2026-10-20,
// dec-2026-10-20-native-lstat-readlink): the native entries over the cores the
// phenotype's newfstatat and readlinkat call. Each copies its path in as
// SYS_STAT does, but answers SYS_OPEN_CREATE's errnos where SYS_STAT answers a
// bare -1: -T_E_INVAL for an empty or over-long path or an embedded NUL,
// -T_E_FAULT for one the kernel cannot read.
VISIBLE_IF_KERNEL_TESTS
s64 sys_lstat_handler(u64 path_va, u64 path_len_raw, u64 stat_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (path_len_raw == 0)                           return -(s64)T_E_INVAL;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -(s64)T_E_FAULT;
    if (!sys_validate_user_buf(stat_va, sizeof(struct t_stat)))
        return -(s64)T_E_FAULT;

    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0')                               return -(s64)T_E_INVAL;
        path_scratch[i] = (char)b;
    }
    path_scratch[path_len_raw] = '\0';

    struct t_stat ks;
    s64 rc = sys_stat_for_proc(p, path_scratch, path_len_raw, STALK_NOFOLLOW, &ks);
    if (rc != 0)                                     return rc;

    const u8 *src = (const u8 *)&ks;
    for (u64 i = 0; i < sizeof(struct t_stat); i++) {
        if (uaccess_store_u8(stat_va + i, src[i]) != 0) return -(s64)T_E_FAULT;
    }
    return 0;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_readlink_handler(u64 path_va, u64 path_len_raw, u64 buf_va, u64 bufsiz) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (path_len_raw == 0)                           return -(s64)T_E_INVAL;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -(s64)T_E_FAULT;

    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0')                               return -(s64)T_E_INVAL;
        path_scratch[i] = (char)b;
    }
    path_scratch[path_len_raw] = '\0';

    return sys_readlink_for_proc(p, path_scratch, path_len_raw, buf_va, bufsiz);
}

// =============================================================================
// SYS_ATTACH_9P — wrap a Spoor pair in a 9P client + return root fd
// (P5-attach-syscall).
// =============================================================================
//
// User-visible body of `attach_9p(tx_fd, rx_fd, aname, n_uname)` per
// ARCH §9.6.1. Composes:
//   - SYS_PIPE-style KOBJ_SPOOR fd inputs (tx + rx — caller picks
//     whether they're the same Spoor for duplex byte pipes, or two
//     distinct Spoors for half-duplex like the pipe(fd[2]) primitive).
//   - p9_spoor_transport adapter (binds the Spoor pair to the
//     transport_ops vtable).
//   - p9_attached_create (drives Tversion + Tattach handshake;
//     allocates the p9_client + recv_buf).
//   - p9_attached_root_spoor (constructs the dev9p root Spoor).
//   - dev9p_priv extension: stash the attached_owner + adapter so
//     spoor_clunk on the returned fd tears down the entire session.
//   - handle_alloc as KOBJ_SPOOR with RIGHT_READ|WRITE|TRANSFER.
//
// On any failure, ALL partial state is cleaned up (rollback).
//
// Rights gate: tx_fd needs RIGHT_WRITE; rx_fd needs RIGHT_READ.
//
// Aname validation: aname_va is a user-VA buffer of aname_len bytes
// (max SYS_ATTACH_ANAME_MAX = 256). Copied into kernel scratch via
// per-byte uaccess_load_u8. NULL with len=0 is allowed (empty aname).

// Default 9P handshake parameters for SYS_ATTACH_9P at v1.0. msize
// must match what dev9p / sys_read_handler scratch buffers can hold.
// 4 KiB matches PIPE_BUF_SIZE + SYS_RW_STACK; aligns with the design.
#define SYS_ATTACH_DEFAULT_MSIZE     4096u
_Static_assert(SYS_ATTACH_DEFAULT_MSIZE <= PIPE_BUF_SIZE,
               "an empty pipe takes the longest frame, or its sender waits for ever");
#define SYS_ATTACH_DEFAULT_ROOT_FID  1u

// Map a p9_attached_create out-err to a syscall return (A-3c / M6). Surface a
// valid passthrough errno -- the [-4095, -2] range the pouch boundary-line
// translates to a userspace errno, e.g. -T_E_ACCES from a per-user-stratumd
// Tattach dataset-scope refusal -- otherwise the generic -1. Both SYS_ATTACH_9P
// and SYS_ATTACH_9P_SRV route their create-failure return through here so an
// out-of-scope attach is observably EACCES, not an undistinguished failure.
static inline s64 attach_err_to_ret(int aerr) {
    return (aerr <= -2 && aerr >= -4095) ? (s64)aerr : -1;
}

// The follow-up round's F1: SYS_ATTACH_9P's spoor transport is sound only over a
// NON-BLOCKING tx (CNBFRAME is honored by devpipe alone; a /srv byte-conn or a
// dev9p file BLOCKS under the 9P client's held c->lock -> the #360 extinction).
// EL0's only sound tx is a real pipe, so the handler admits pipe pairs ONLY.
// Visible to the tests, so the regression exercises the ACTUAL predicate the
// handler gates on, not a re-derivation.
VISIBLE_IF_KERNEL_TESTS
bool sys_attach_9p_ends_are_pipes(const struct Spoor *tx, const struct Spoor *rx) {
    return tx && rx && tx->dev == &devpipe && rx->dev == &devpipe;
}

// The per-attach LOOSE opt-in (B1) was voted for the /srv attach alone. The
// identity cape and the remote declaration are the pipe attach's: the mounter
// holds both pipes, so the mounter decides. Over /srv both are the poster's
// decision (DMSRVCAPE, DMSRVREMOTE) and never the attacher's, so those bits
// are refused there like any unknown one.
bool sys_attach_9p_flags_ok(u64 flags, bool srv) {
    u64 ok = srv ? (u64)SYS_ATTACH_9P_LOOSE
                 : (u64)(SYS_ATTACH_9P_CAPE | SYS_ATTACH_9P_REMOTE);
    return (flags & ~ok) == 0;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_attach_9p_for_proc(struct Proc *p, u64 tx_fd_raw, u64 rx_fd_raw,
                           const u8 *aname, u64 aname_len, u64 n_uname,
                           u64 flags);

static s64 sys_attach_9p_handler(u64 tx_fd_raw, u64 rx_fd_raw,
                                 u64 aname_va, u64 aname_len, u64 n_uname,
                                 u64 flags) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // Validate aname length cap.
    if (aname_len > SYS_ATTACH_ANAME_MAX)             return -1;
    // Validate user-VA range when aname_len > 0; zero-length aname
    // is permitted (a zero-length attach name is legal per 9P2000.L).
    if (aname_len > 0 && !sys_validate_user_buf(aname_va, aname_len))
                                                     return -1;
    // Copy aname into kernel scratch. SYS_ATTACH_ANAME_MAX byte stack
    // buffer; per-byte uaccess_load_u8 (same shape as SYS_WRITE).
    u8 aname_scratch[SYS_ATTACH_ANAME_MAX];
    for (u64 i = 0; i < aname_len; i++) {
        if (uaccess_load_u8(aname_va + i, &aname_scratch[i]) != 0)
                                                     return -1;
    }
    return sys_attach_9p_for_proc(p, tx_fd_raw, rx_fd_raw, aname_scratch,
                                  aname_len, n_uname, flags);
}

// Inner -- testable without a live EL0 thread (a kernel aname, no user buffer),
// like SYS_ATTACH_9P_SRV's. Every refusal before the attach is the bare -1, so
// moving the copy ahead of them changes no answer.
VISIBLE_IF_KERNEL_TESTS
s64 sys_attach_9p_for_proc(struct Proc *p, u64 tx_fd_raw, u64 rx_fd_raw,
                           const u8 *aname, u64 aname_len, u64 n_uname,
                           u64 flags) {
    if (!p)                                          return -1;
    // The session and what its client keeps of the files is on the pool and on no budget of
    // the Proc's own, and the server's word decides how much (BROWSER-IPC-DESIGN 10.2).
    if (proc_confined(p))                            return -(s64)T_E_ACCES;
    if (aname_len > SYS_ATTACH_ANAME_MAX)             return -1;
    if (aname_len > 0 && !aname)                      return -1;
    // F239: n_uname is 9P2000.L's u32 numeric uid field; reject values
    // that would silently truncate to u32. Pre-fix the syscall did
    // `(u32)n_uname` blindly, masking high bits.
    if (n_uname > (u64)0xFFFFFFFFu)                   return -1;
    // x5 flags (the #112 ABI discipline: every caller passes it): the identity
    // cape (SYS_ATTACH_9P_CAPE, IDENTITY-DESIGN 3.2) and the remote declaration
    // (SYS_ATTACH_9P_REMOTE, HAUL-DESIGN 4.8); the per-attach LOOSE opt-in
    // belongs to SYS_ATTACH_9P_SRV alone and is refused here like any unknown bit.
    if (!sys_attach_9p_flags_ok(flags, /*srv=*/false)) return -1;
    bool cape   = (flags & SYS_ATTACH_9P_CAPE) != 0;
    bool remote = (flags & SYS_ATTACH_9P_REMOTE) != 0;

    // Look up the transport handles. Take INDEPENDENT references so
    // userspace closing the original fds doesn't free Spoors out from
    // under the attach. The original fds keep their own ref via the
    // handle table; we add ours on top.
    struct Spoor *tx = sys_lookup_spoor(p, sys_hidx_arg(tx_fd_raw), RIGHT_WRITE);
    if (!tx)                                         return -1;
    struct Spoor *rx = sys_lookup_spoor(p, sys_hidx_arg(rx_fd_raw), RIGHT_READ);
    if (!rx)                                       { spoor_clunk(tx); return -1; }
    // The follow-up round's F1 (the round-B CNBFRAME fix left a hole). The spoor
    // transport is sound only over a NON-BLOCKING tx -- CNBFRAME is honored by
    // devpipe alone. EL0's only sound tx is a real pipe; a /srv byte-conn
    // (devsrv_write -> srvconn_client_send_blocking tsleep) or a dev9p file
    // (nested blocking RPC) driven under the 9P client's held c->lock is the #360
    // lock-across-sleep extinction. Enforce pipe-only for BOTH ends at THIS EL0
    // boundary (p9_spoor_transport_init stays Dev-generic -- kernel-internal
    // callers, incl. the transport tests' non-blocking mock, are trusted). Both
    // lookup refs are released on reject (each lookup ref'd, per #844).
    if (!sys_attach_9p_ends_are_pipes(tx, rx)) {
        spoor_clunk(tx);
        spoor_clunk(rx);
        return -1;
    }
    // #844: tx + rx are REF-HELD (sys_lookup_spoor transferred a ref each). The
    // adapter takes its OWN independent ref below; we then release the two
    // lookup borrows here (UNCONDITIONAL -- each lookup ref'd, even when
    // rx==tx). Every rollback below drops the adapter ref with spoor_clunk,
    // never spoor_unref: a sibling thread may close the fd meanwhile, making
    // the rollback's drop the LAST, and the pipe's close hook (its peer's EOF)
    // must run then (shed audit r4 F1, the H6 class).
    spoor_ref(tx);
    if (rx != tx) spoor_ref(rx);
    spoor_clunk(tx);
    spoor_clunk(rx);

    struct p9_session_charge charge;
    if (!p9_session_charge(p, SYS_ATTACH_DEFAULT_MSIZE, SYS_ATTACH_DEFAULT_MSIZE, &charge)) {
        spoor_clunk(tx);
        if (rx != tx) spoor_clunk(rx);
        return -(s64)T_E_NOMEM;
    }

    // Allocate the adapter on the heap. Transport ownership transfers
    // into the p9_attached via p9_attached_install_transport below, so
    // the LAST p9_attached_unref (after every walked Spoor closes — F2)
    // is what kfree's the adapter and spoor_clunks the transport Spoors.
    struct p9_spoor_transport *adapter = kmalloc(sizeof(*adapter), KP_ZERO);
    if (!adapter) {
        p9_session_refund(&charge);
        spoor_clunk(tx);
        if (rx != tx) spoor_clunk(rx);
        return -1;
    }
    // owns_spoors=false: dev9p (not the adapter) is the holder. The
    // attached's last unref releases tx/rx via spoor_clunk and kfree's
    // the adapter; the adapter's own close hook stays a no-op.
    if (p9_spoor_transport_init(adapter, tx, rx, false) != 0) {
        p9_session_refund(&charge);
        spoor_clunk(tx);
        if (rx != tx) spoor_clunk(rx);
        kfree(adapter);
        return -1;
    }

    struct p9_transport_ops ops = p9_spoor_transport_ops(adapter);
    int aerr = 0;
    struct p9_attached *att = p9_attached_create(
        ops,
        SYS_ATTACH_DEFAULT_MSIZE,            // recv_cap (= msize at v1.0)
        SYS_ATTACH_DEFAULT_ROOT_FID,         // root_fid
        SYS_ATTACH_DEFAULT_MSIZE,            // msize (client proposal)
        NULL, 0,                             // uname (empty at v1.0; no-auth)
        aname_len > 0 ? aname : NULL, aname_len,
        // A-3 M4: assert the caller's kernel-stamped principal as n_uname.
        // The userspace-supplied n_uname is vestigial (validated above for
        // ABI hygiene, then superseded). Against Stratum this is a no-op
        // (it reconciles via SO_PEERCRED, ignoring n_uname); it is forward-
        // compat for a foreign 9P server with no SO_PEERCRED. SO_PEERCRED is
        // the live local channel (IDENTITY-DESIGN.md section 9.7 M1/M4). A
        // caped attach names no user (IDENTITY-DESIGN 3.2): that server's ids
        // are foreign, and nothing identity-bearing crosses to it.
        cape ? PRINCIPAL_NONE : p->principal_id, &aerr);
    if (!att) {
        // p9_attached_create's failure leaves the adapter untouched
        // (the create's transport_ops.close runs on rollback, which is
        // a no-op for owns=false). We must still kfree the adapter +
        // release transport refs since they never transferred.
        p9_session_refund(&charge);
        spoor_clunk(tx);
        if (rx != tx) spoor_clunk(rx);
        kfree(adapter);
        return attach_err_to_ret(aerr);
    }
    p9_attached_take_charge(att, &charge);

    // F2: transfer adapter + transport Spoor refs into the attached.
    // From now on the attached owns them; failure-path rollbacks use
    // p9_attached_unref (which is the path that kfree's the adapter +
    // spoor_clunks the transports).
    if (p9_attached_install_transport(att, adapter, tx, rx) != 0) {
        // Shouldn't happen — first install on a fresh attached. If it
        // does, the attached doesn't own the adapter; rollback manually.
        p9_attached_unref(att);
        spoor_clunk(tx);
        if (rx != tx) spoor_clunk(rx);
        kfree(adapter);
        return -1;
    }
    // From here on, FAILURE paths just unref `att`. The attached's
    // last-ref destroy handles adapter + transport cleanup.

    // The server behind a caller-supplied transport is not known to the kernel:
    // the attacher is the session's one recorded end (/ctl/9p-sessions), and the
    // one principal its creates are admitted to (M7). No serving Proc is stamped
    // either, so nothing the far side answers claims a Weft share: it may be the
    // attacher itself, naming another program's.
    u32 attacher = __atomic_load_n(&p->principal_id, __ATOMIC_ACQUIRE);
    p9_attached_set_ctl_owners(att, attacher, PRINCIPAL_INVALID);
    p9_client_set_ends(att->client, attacher, PRINCIPAL_INVALID);
    // The system answers for the server it attaches here, unless it says that it is foreign.
    if (!proc_resource_exempt(p) || cape || remote) p9_client_use_pool(att->client, att->charge.sponsor);

    // The identity cape and the remote declaration: stamped on the still-private
    // client before the root Spoor exists (the handle publication below orders
    // them, as for `loose`).
    if (cape)
        p9_client_set_cape(att->client, p->principal_id, p->primary_gid);
    if (remote)
        p9_client_set_remote(att->client);

    struct Spoor *root = p9_attached_root_spoor(att);
    if (!root) {
        p9_attached_unref(att);
        return -1;
    }

    // Patch the root Spoor's dev9p_priv with the attach-session
    // ownership pointer (F2: attached_owner is the refcounted holder;
    // adapter_to_free is gone — adapter is inside attached now). The
    // root contributes one p9_attached_ref; we own the construction
    // ref from p9_attached_create + transfer it here, so the bump+drop
    // sequence becomes: bump for root's hold, drop the construction ref.
    struct dev9p_priv *root_priv = (struct dev9p_priv *)root->aux;
    if (!root_priv || root_priv->magic != DEV9P_PRIV_MAGIC) {
        // Shouldn't happen — p9_attached_root_spoor's dev9p Spoor
        // always has a valid priv. Defensive rollback.
        spoor_clunk(root);
        p9_attached_unref(att);
        return -1;
    }
    root_priv->attached_owner = att;
    // The root holds its own ref now.
    p9_attached_ref(att);
    // Named, on /proc/<pid>/ns, by the file its session came over: the transmit
    // fd (a pipe reads `#|`). Still thread-local, so set-before-publish (I-33).
    dev9p_stamp_origin(root, tx);

    // Install root Spoor as a KOBJ_SPOOR handle. handle_alloc takes
    // ownership of root's ref (the one from spoor_alloc inside
    // p9_attached_root_spoor).
    rights_t r = RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, r, root);
    if (fd < 0) {
        // Roll back: clunking root triggers dev9p_close, which unrefs
        // root's hold. Then we drop the construction ref. Last unref
        // tears down the session (adapter + transports + client).
        spoor_clunk(root);
        p9_attached_unref(att);
        return fd;
    }
    // Drop the construction ref — root's hold + walked privs' future
    // holds are what keep the attached alive going forward.
    p9_attached_unref(att);
    return (s64)fd;
}

// =============================================================================
// SYS_ATTACH_9P_SRV — wrap a byte-mode SrvConn in a 9P client + return
// the root fd (P6-pouch-stratumd-boot 16c).
// =============================================================================
//
// Parallel to SYS_ATTACH_9P but the transport is a byte-mode KObj_Srv
// connection (the SrvConn from a SYS_SRV_CONNECT against a stratumd-style
// pouch-byte-mode service) instead of a Spoor pair. Composes:
//   - SrvConn handle lookup (KObj_Srv, rights R|W)
//   - byte-mode gate (the embedded kernel-owned p9_client of a 9P-mode
//     SrvConn owns the rings; a second p9_client would race / produce
//     wire corruption)
//   - kmalloc the p9_srvconn_transport adapter (takes 1 srvconn_ref)
//   - p9_attached_create (drives Tversion + Tattach; allocates the
//     p9_client + recv_buf)
//   - p9_attached_root_spoor (constructs the dev9p root Spoor)
//   - dev9p_priv extension: stash the attached_owner so spoor_clunk
//     on the returned fd tears down the entire attach session
//   - handle_alloc KOBJ_SPOOR with RIGHT_READ|WRITE|TRANSFER
//
// On any failure, ALL partial state is cleaned up (rollback). Mirrors
// SYS_ATTACH_9P's rollback discipline.
//
// Rights gate on the SrvConn: RIGHT_READ + RIGHT_WRITE. The kernel 9P
// client both writes Twalk/Tread/Twrite (RIGHT_WRITE) and reads
// Rwalk/Rread/Rwrite (RIGHT_READ).
//
// Aname validation: aname_va is a user-VA buffer of aname_len bytes
// (max SYS_ATTACH_ANAME_MAX = 256). Copied into kernel scratch via
// per-byte uaccess_load_u8. NULL with len=0 is allowed (empty aname).

VISIBLE_IF_KERNEL_TESTS
s64 sys_attach_9p_srv_for_proc(struct Proc *p, u64 srv_fd_raw,
                               const u8 *aname, u64 aname_len,
                               u64 n_uname, u64 flags);

VISIBLE_IF_KERNEL_TESTS
s64 sys_srv_registry_new_for_proc(struct Proc *p, u64 source_fd,
    const struct srv_route *routes, u64 count, u64 flags) {
    if (!proc_may_create_srv_registry(p)) return -T_E_ACCES;
    if (flags || count > SRV_MAX_ROUTES) return -T_E_INVAL;
    if (source_fd > 0x7fffffffUL) return -T_E_BADF;
    struct Handle hh;
    if (handle_get(p, (hidx_t)source_fd, &hh) < 0) return -T_E_BADF;
    if (hh.kind != KOBJ_SPOOR || !hh.obj) { handle_put(&hh); return -T_E_INVAL; }
    if (!(hh.rights & RIGHT_READ)) { handle_put(&hh); return -T_E_ACCES; }
    int err;
    struct Spoor *root = devsrv_session_root(p, hh.obj, routes, (u32)count, &err);
    handle_put(&hh);
    if (!root) return err;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, root);
    if (fd < 0) { spoor_clunk(root); return fd; }
    return fd;
}

static s64 sys_srv_registry_new_handler(u64 fd, u64 va, u64 count, u64 flags) {
    struct Thread *t = current_thread();
    struct Proc *p = t ? t->proc : NULL;
    if (!proc_may_create_srv_registry(p)) return -T_E_ACCES;
    if (flags || count > SRV_MAX_ROUTES) return -T_E_INVAL;
    u64 len = count * sizeof(struct srv_route);
    if (len && !sys_validate_user_buf(va, len)) return -T_E_FAULT;
    struct srv_route scratch[SRV_MAX_ROUTES];
    for (u64 i = 0; i < len; i++)
        if (uaccess_load_u8(va + i, ((u8 *)scratch) + i)) return -T_E_FAULT;
    return sys_srv_registry_new_for_proc(p, fd, scratch, count, flags);
}

static s64 sys_attach_9p_srv_handler(u64 srv_fd_raw, u64 aname_va,
                                       u64 aname_len, u64 n_uname,
                                       u64 flags) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // Validate aname length cap.
    if (aname_len > SYS_ATTACH_ANAME_MAX)             return -1;
    // Validate user-VA range when aname_len > 0; zero-length aname is
    // legal per 9P2000.L.
    if (aname_len > 0 && !sys_validate_user_buf(aname_va, aname_len))
                                                     return -1;
    // Copy aname into kernel scratch. Same shape as SYS_ATTACH_9P.
    u8 aname_scratch[SYS_ATTACH_ANAME_MAX];
    for (u64 i = 0; i < aname_len; i++) {
        if (uaccess_load_u8(aname_va + i, &aname_scratch[i]) != 0)
                                                     return -1;
    }
    return sys_attach_9p_srv_for_proc(p, srv_fd_raw, aname_scratch, aname_len,
                                      n_uname, flags);
}

// Inner -- testable without a live EL0 thread (a kernel aname, no user buffer);
// the handler thins to the aname copy + this. Every refusal before the attach
// is the bare -1, so moving the copy ahead of them changes no answer.
VISIBLE_IF_KERNEL_TESTS
s64 sys_attach_9p_srv_for_proc(struct Proc *p, u64 srv_fd_raw,
                               const u8 *aname, u64 aname_len,
                               u64 n_uname, u64 flags) {
    if (!p)                                          return -1;
    if (proc_confined(p))                            return -(s64)T_E_ACCES;   // see SYS_ATTACH_9P's
    if (aname_len > SYS_ATTACH_ANAME_MAX)             return -1;
    if (aname_len > 0 && !aname)                      return -1;
    // n_uname is 9P2000.L's u32 numeric uid field; reject values that
    // would silently truncate to u32. Mirrors SYS_ATTACH_9P F239 fix.
    if (n_uname > (u64)0xFFFFFFFFu)                   return -1;
    // Reject unknown flag bits (forward-compat guard). SYS_ATTACH_9P_LOOSE
    // is the B1 per-attach I-38 opt-in (docs/chase/B1-VOTE.md + the ARCH
    // I-38 row): the mounter asserts the single-writer premise for this
    // attach; the minted client's cached-opens then serve full hint hits
    // without the per-open wire revalidation. SYS_ATTACH_9P_CAPE and
    // SYS_ATTACH_9P_REMOTE are refused here like any unknown bit: over /srv the
    // identity cape and the remote declaration are the poster's (DMSRVCAPE,
    // IDENTITY-DESIGN 3.2; DMSRVREMOTE, HAUL-DESIGN 4.8). The #112 ABI discipline:
    // this is arg x4 -- EVERY caller sets it (the lib wrappers take it
    // explicitly, so a stale caller cannot pass garbage silently).
    if (!sys_attach_9p_flags_ok(flags, /*srv=*/true)) return -1;

    // Look up the connection endpoint. stalk-3b-β retargeted this from a
    // KObj_Srv connection handle to a KOBJ_SPOOR devsrv byte-conn Spoor (the
    // product of devsrv_open's byte-mode connect, dc='s' + SRV_CONN_MAGIC aux,
    // resolved via devsrv_conn_of). Rights: READ + WRITE (the kernel 9P client
    // both reads and writes through the byte rings). The CSRVCLIENT flag gates
    // it to a CLIENT endpoint -- attaching a SERVER endpoint (from
    // SYS_SRV_ACCEPT) would drive the rings the wrong way.
    // #844: snapshot + HOLD the Spoor ref across srvconn_attach_dev9p_root,
    // which takes its OWN srvconn_ref on the embedded SrvConn. handle_put on
    // EVERY exit below.
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(srv_fd_raw), &hh) < 0) return -1;
    if (hh.kind != KOBJ_SPOOR)             { handle_put(&hh); return -1; }
    if (!hh.obj)                           { handle_put(&hh); return -1; }
    if ((hh.rights & (RIGHT_READ | RIGHT_WRITE))
        != (RIGHT_READ | RIGHT_WRITE))     { handle_put(&hh); return -1; }
    struct Spoor *conn_spoor = (struct Spoor *)hh.obj;
    if (!(conn_spoor->flag & CSRVCLIENT))  { handle_put(&hh); return -1; }   // client endpoint only
    struct SrvConn *cn = devsrv_conn_of(conn_spoor);
    if (!cn)                               { handle_put(&hh); return -1; }   // not a devsrv conn Spoor

    // Byte-mode gate. A byte-conn Spoor's SrvConn is byte_mode (devsrv_open set
    // it from the service mode). A non-byte SrvConn cannot reach here (only a
    // byte-mode service yields a conn Spoor; 9p-mode yields a dev9p root that
    // never carries SRV_CONN_MAGIC), but re-check defensively -- a second
    // p9_client over a 9p-mode SrvConn's rings would interleave frames + corrupt
    // the wire. Atomic acquire pairs srvconn_set_byte_mode's RELEASE.
    if (!__atomic_load_n(&cn->byte_mode, __ATOMIC_ACQUIRE))
                                         { handle_put(&hh); return -1; }

    // Wrap the SrvConn's CLIENT side into a dev9p root via the shared helper
    // (srvconn_attach_dev9p_root, stalk-3b-β): the audited transport-init +
    // kernel_attached(early, R1 F4) + handshake-deadline(R1 F1) + Tversion/
    // Tattach + install + attached_owner-stamp + rollback. The helper drops the
    // p9_attached construction ref before returning, so the returned root owns
    // the session via its dev9p_priv->attached_owner. devsrv_open's 9p-mode
    // connect shares the SAME helper -- the 9P-unification.
    // A conn from a DMSRVCAPE service is caped, and one from a DMSRVREMOTE
    // service marked remote, whatever `flags` says: the helper reads both marks
    // off the conn itself.
    int aerr = 0;
    // width: flags_ok refused every bit outside a u32 set
    u32 attach_flags = (u32)flags;
    struct Spoor *root = srvconn_attach_dev9p_root(
        cn, aname_len > 0 ? aname : NULL, aname_len, p, attach_flags, &aerr);
    if (!root) {
        // A-3c/M6: surface the Tattach Rlerror ecode (e.g. -T_E_ACCES on a
        // per-user stratumd dataset-scope refusal) rather than a bare -1.
        handle_put(&hh);
        return attach_err_to_ret(aerr);
    }

    // Named, on /proc/<pid>/ns, by the connection it came over: its namespace
    // name (/srv/<name>, given by the adoption arm at the open). Still
    // thread-local, so set-before-publish (I-33); conn_spoor is held by hh.
    dev9p_stamp_origin(root, conn_spoor);

    // Install the dev9p root as a KOBJ_SPOOR handle. On failure, spoor_clunk
    // (root) runs dev9p_close -> the last attached_owner unref -> session
    // teardown (the construction ref was already dropped inside the helper).
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR,
                             RIGHT_READ | RIGHT_WRITE | RIGHT_TRANSFER, root);
    if (fd < 0) {
        spoor_clunk(root);
        handle_put(&hh);
        return fd;
    }
    // #844: borrow done -- the attach session now owns conn_spoor's SrvConn
    // (its own srvconn_ref); drop the syscall's borrow on conn_spoor.
    handle_put(&hh);
    return (s64)fd;
}

// =============================================================================
// SYS_PIVOT_ROOT — long-running-Proc root_spoor swap (P6-pouch-stratumd-
// boot 16c).
// =============================================================================
//
// Thin SVC wrapper over territory_pivot_root. Unlike SYS_CHROOT (the
// initial-chroot primitive joey + kproc use at boot), SYS_PIVOT_ROOT
// REQUIRES the caller's Territory to have a current root_spoor. Joey
// calls this LAST in its bringup, swapping its devramfs root for
// stratumd's mounted FS root.
//
// Audit-trigger: touches `kernel/territory.c` (CLAUDE.md §25.4 — Territory)
// via territory_pivot_root. Adds no mount-table edge; since ARCH 9.6.10 it
// REMOVES the entries unreachable from the new root (the shed), each releasing
// what unmount releases.

// The new root of SYS_CHROOT / SYS_PIVOT_ROOT: ref-held, RIGHT_READ, and a
// DIRECTORY. One home for the gate because the two handlers are the two places
// a handle becomes root_spoor, and pivot lacked it until audit r1 F3 of the
// shed: a non-directory root wedges every later resolution at its first
// component, and since the shed it also strips the mount table for good (the
// closure from a pipe or /dev/null reaches almost nothing), so pivoting back to
// a held directory fd no longer restores the namespace.
static struct Spoor *sys_lookup_root_source(struct Proc *p, u64 fd_raw) {
    struct Spoor *source = sys_lookup_spoor(p, sys_hidx_arg(fd_raw), RIGHT_READ);
    if (!source)                                     return NULL;
    if (!(source->qid.type & QTDIR))                 { spoor_clunk(source); return NULL; }
    return source;
}

static s64 sys_pivot_root_handler(u64 new_root_fd_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (!p->territory)                               return -1;

    // RIGHT_READ on the new root: same rationale as SYS_CHROOT -- pivot
    // serves as a walk source post-pivot. RIGHT_WRITE not required:
    // pivot binds a name to a Spoor without inheriting per-handle
    // rights; subsequent SYS_WALK_OPEN(FROM_ROOT) re-establishes rights
    // from the freshly-cloned Spoor's Dev. Mount-style operations that
    // create new edges in the namespace need W; pivot only swaps an
    // existing R-rights name binding (R1 F10 close).
    struct Spoor *source = sys_lookup_root_source(p, new_root_fd_raw);
    if (!source)                                     return -1;

    // territory_pivot_root handles: NULL-source rejection, no-current-root
    // rejection (the pivot pre-condition), idempotent same-pointer, prior-root
    // displacement via spoor_clunk, spoor_ref of the new.
    // #844: source is REF-HELD (a borrow); territory_pivot_root takes its OWN
    // ref for the root_spoor, so release the borrow after.
    int rc = territory_pivot_root(p->territory, source);
    spoor_clunk(source);
    return rc == 0 ? 0 : -1;
}

// =============================================================================
// SYS_WALK_OPEN — single-component walk-and-open through a Spoor's Dev
// vtable (P5-stratumd-stub-bringup-e1). Plan-9 namec() in miniature:
// spoor_clone + dev->walk + dev->open + handle_alloc, composed atomically.
//
// The v1.0 minimum primitive to reach a file under an attached / mounted
// 9P root before the full open(name, mode) namec walker lands. Single
// component only (no '/' splitting, no '.' / '..') — keeps the path-
// validation surface tiny + the audit envelope narrow. Multi-component
// + path-traversal handling defer to the production open() chunk.
//
// Dev-agnostic: any Dev that implements both .walk and .open works. v1.0
// callers exercise dev9p (the attach_9p root) + transitively any walked
// dev9p subtree. devramfs Spoors are mostly directory-walked from the
// kernel side at v1.0, but the syscall does not gatekeep on `dc`.
// =============================================================================

static s64 sys_walk_open_handler(u64 spoor_fd_raw, u64 name_va,
                                  u64 name_len_raw, u64 omode_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    // #80 (errno-rollout, ER-1): every failure below answers a SPECIFIC -T_E_*
    // rather than the flat -1. The flat sentinel is rendered EIO by the pouch
    // boundary-line and mapped to Error::Io by libthyla-rs, so before this a
    // permission denial, a bad fd, and a malformed argument were one
    // indistinguishable "I/O error" to every caller. The walk-miss arms were
    // already upgraded (they are the Go-build keystone); this finishes the
    // handler. The `!t` / `!p` preamble guards above stay -1 -- they are
    // structurally unreachable from EL0 (no current thread) and share that shape
    // with every other handler in this file.
    //
    // Blast radius: SYS_WALK_OPEN's consumers are libthyla-rs (fs::, via
    // file::with_parent_dir) and libt. pouch reached it until PTY-3, when patch
    // 0021 repointed openat onto SYS_OPEN -- so no pouch program observes these
    // returns today.

    // Validate name length cap. name_len_raw == 0 is rejected: a zero-
    // length name is a clone-walk (nname=0 in the 9P sense), which has
    // no userspace use case for an opened fd at v1.0 — the attach root
    // is already opened.
    if (name_len_raw == 0)                            return -T_E_INVAL;
    if (name_len_raw > SYS_WALK_OPEN_NAME_MAX)        return -T_E_INVAL;
    // A user buffer that does not validate is EFAULT, not EINVAL: the caller's
    // pointer is bad, its length is fine.
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -T_E_FAULT;

    // Validate omode bit set. Rejecting unknown bits lets future bits be
    // added without ambiguity (an old kernel rejects a new bit; a new
    // kernel accepts both old + new bits).
    if (omode_raw & ~(u64)SYS_WALK_OPEN_OMODE_VALID)  return -T_E_INVAL;

    // Resolve the source Spoor. Two source paths share the rest of the
    // handler:
    //
    //   (1) handle-based (the default): spoor_fd_raw names a KOBJ_SPOOR
    //       handle the caller holds; RIGHT_READ is the gate for that
    //       handle. This is the e1 path used by /stub-walk-probe with
    //       its attach_fd, by /stub-fs-probe, etc.
    //
    //   (2) FROM_ROOT sentinel (the e2 extension): spoor_fd_raw ==
    //       SYS_WALK_OPEN_FROM_ROOT means "walk from my territory's
    //       pivoted root_spoor". No handle lookup; the territory's
    //       own ref keeps the Spoor alive across the syscall. Failure
    //       mode: the caller has no root, so there is no such name:
    //       -T_E_NOENT, as for every lookup by path without one.
    //
    // Both paths return a REF-HELD src: the handle arm via sys_lookup_spoor's
    // #844 by-value snapshot, the FROM_ROOT arm via RW-4 SA-F1's
    // territory_root_ref (atomic read+ref under ns_lock). Every exit path below
    // spoor_clunks src exactly once. spoor_clone(src) mints the new Spoor for
    // the result fd.
    struct Spoor *src;
    if (spoor_fd_raw == SYS_WALK_OPEN_FROM_ROOT) {
        if (!p->territory)                            return -T_E_INVAL;
        // RW-4 SA-F1: atomic read+ref under the Territory ns_lock. The prior
        // read-then-spoor_ref left a UAF window: a concurrent pivot_root could
        // swap root_spoor + clunk the old one to zero between the read and the
        // ref. territory_root_ref closes it.
        src = territory_root_ref(p->territory);
        if (!src)                                     return -T_E_NOENT;
    } else {
        // #80: covers both "no such handle" and "the handle lacks RIGHT_READ" --
        // EBADF either way, which is what POSIX says about an fd that cannot
        // serve the requested operation.
        src = sys_lookup_spoor(p, sys_hidx_arg(spoor_fd_raw), RIGHT_READ);   // ref-held
        if (!src)                                     return -T_E_BADF;
    }

    // #957: cross the SOURCE if it is a mount point (Plan 9 domount on the
    // directory we walk THROUGH) -- walk INTO + X-check the mounted root, not
    // the shadowed mount point. Mirrors stalk's base cross so a single-hop
    // SYS_WALK_OPEN behaves exactly like a one-component stalk. The crossed
    // clone is OWNED (its own fid); clunk the original src and adopt it. In
    // practice every fd reaching here is already post-cross (the result cross
    // below crosses every walk/open output) and the Territory root is never a
    // mount-table entry -- so this is a no-op for current callers -- but it is
    // correct if a mount-point fd ever exists. stalk_cross_mounts uses only
    // src's identity (dc/devno/qid), not src->dev, so it precedes the dev-check.
    {
        struct Spoor *crossed = NULL;
        int cw = T_E_IO;
        if (stalk_cross_mounts(p, src, &crossed, NULL, &cw) < 0) { spoor_clunk(src); return -cw; }
        if (crossed) { spoor_clunk(src); src = crossed; }
    }
    // #80: split what was one flat reject, so a caller learns which end was at
    // fault -- no walk slot means not a searchable directory (ENOTDIR, the #79
    // vocabulary); walkable but no open slot means the operation is simply
    // absent (OPNOTSUPP). Both arms are DEFENSIVE at v1.0: all 18 Devs fill
    // .walk, and a Spoor reaching here always carries a dev. The reachable
    // not-a-directory case is a walk slot that RETURNS NULL, which lands on the
    // walk-fail arm below.
    if (!src->dev || !src->dev->walk)                 { spoor_clunk(src); return -T_E_NOTDIR; }
    if (!src->dev->open)                              { spoor_clunk(src); return -T_E_OPNOTSUPP; }
    // #81: the single-hop twin of stalk's #79 gate -- the thing being searched
    // must BE a directory. The check above only proves the DEV has a walk slot;
    // a walkable Dev's FILE Spoor passes it.
    //
    // MEASURED pre-gate behaviour (not inferred): walking a name out of a 0644
    // file answered -T_E_ACCES, because the X-search below reached the file
    // first and denied on its missing x bit. A 0755 file would instead have
    // sailed past the X-search and reported the walk-miss as ENOENT. That is
    // exactly the #79 mode-dependence -- the same situation answering two
    // different errnos depending on a bit with no bearing on the question --
    // so the gate goes BEFORE the X-search, not after it.
    //
    // Placed after the mount cross above, so a mount point is judged by the
    // tree it actually resolves to.
    if (!(src->qid.type & QTDIR))                     { spoor_clunk(src); return -T_E_NOTDIR; }

    // A-2d (IDENTITY-DESIGN.md 3.7.1): search (X) permission on the source
    // directory before walking into it. Gated on the Dev's perm_enforced flag
    // (dev9p deferred to A-3; devramfs live). devramfs dirs are 0555, so the
    // PRINCIPAL_SYSTEM owner traverses while a non-system principal needs
    // other-x. fail-closed if the Dev cannot vouch for the metadata. This is
    // additive to the handle-RIGHT gate above (capability axis); both must hold.
    if (src->dev->perm_enforced) {
        struct t_stat src_st;
        if (spoor_stat_native(src, &src_st) != 0)        { spoor_clunk(src); return -T_E_IO; }
        // #80: a denied X-search is EACCES. errno.h forbids returning
        // -T_E_PERM (it collides with the flat sentinel), so ACCES is the
        // registry's permission-denied code -- the same one stalk_err writes.
        if (perm_check(p, &src_st, PERM_X) != 0)         { spoor_clunk(src); return -T_E_ACCES; }
    }

    // Copy the name into kernel scratch + validate component shape.
    // Reject '/' (multi-component path — defer to production open()),
    // '\0' (truncation attack), and the special entries "." (no-op) +
    // ".." (parent traversal — only meaningful with a multi-component
    // path resolver). The component-shape check is intentionally strict
    // at v1.0; if a caller needs '.' it can pass a clone-walk later.
    //
    // F1 close (P5-stratumd-stub-bringup-e1+e2 audit): the scratch is
    // SYS_WALK_OPEN_NAME_MAX + 1 bytes so the NUL terminator below can
    // ALWAYS be written, even when name_len_raw == SYS_WALK_OPEN_NAME_MAX.
    // The Dev `walk` vtable (`<thylacine/dev.h>`) signature is
    // `(*walk)(c, nc, names, nname)` — there is NO length array; the
    // dev9p_walk impl scans for '\0' to discover each name's length
    // (kernel/dev9p.c, the `while (s[l] != '\0') l++;` loop). NUL
    // termination is REQUIRED, not "defense-in-depth": without it,
    // a max-length name causes dev9p_walk to walk past the scratch's
    // end into adjacent kernel-stack bytes and ship them on the wire,
    // leaking saved registers / return addresses / KASLR slide.
    char name_scratch[SYS_WALK_OPEN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b;
        // #80: the load failed on the caller's page -> EFAULT; a byte the
        // component grammar forbids -> EINVAL.
        if (uaccess_load_u8(name_va + i, &b) != 0)    { spoor_clunk(src); return -T_E_FAULT; }
        if (b == '/' || b == '\0')                    { spoor_clunk(src); return -T_E_INVAL; }
        name_scratch[i] = (char)b;
    }
    if (name_len_raw == 1 && name_scratch[0] == '.')  { spoor_clunk(src); return -T_E_INVAL; }
    if (name_len_raw == 2 && name_scratch[0] == '.' &&
                              name_scratch[1] == '.') { spoor_clunk(src); return -T_E_INVAL; }
    // Unconditional NUL terminator — REQUIRED for dev9p_walk's strlen scan.
    name_scratch[name_len_raw] = '\0';

    // Clone the source Spoor — gives us an independent cursor whose aux
    // dev->walk will replace with a freshly-allocated priv (carrying the
    // new fid). The clone starts at ref=1; spoor_clunk on failure runs
    // dev->close (clunks the fid if walk had progressed) + drops the ref.
    struct Spoor *nc = spoor_clone(src);
    if (!nc)                                          { spoor_clunk(src); return -T_E_NOMEM; }

    // Issue the walk. Pack the single name + length into one-element
    // arrays for the dev vtable's nname-style signature. dev9p_walk
    // allocates a fresh fid + drives p9_client_walk + replaces nc->aux
    // with new_priv (fid_owned=true); on failure it clunks the fid + frees
    // the Walkqid carrier itself.
    const char *names[1] = { name_scratch };
    int why = 0;
    struct Walkqid *w = dev_walk(src, nc, names, 1, &why);
    // #844: src's last use is the walk above; release the borrow now. nc
    // carries the walk result (its own ref) through the rest of the handler,
    // so the post-walk exits clunk nc (unchanged), not src.
    spoor_clunk(src);
    if (!w) {
        // Walk failed — nc->aux is still the shallow copy of src->aux
        // (dev9p_walk replaces aux only on success). Calling dev->close
        // on nc would clunk src's fid through the shared aux — wrong.
        // Bypass close: detach aux + spoor_unref. The walkqid_free is
        // dev9p_walk's responsibility on its own failure path (it frees
        // the Walkqid before returning NULL).
        nc->aux = NULL;
        spoor_unref(nc);
        return -(s64)(why ? why : T_E_NOENT);   // ER-1, ER-2: only a miss reads NotFound
    }
    // F4 close (P5-stratumd-stub-bringup audit): the Dev `walk` vtable
    // is documented as permissive ("Either reuses nc OR ignores it and
    // returns a fresh Spoor"; <thylacine/dev.h>). This handler depends
    // on the reuse-nc shape — it calls `nc->dev->open(nc, ...)` and
    // `handle_alloc(p, KOBJ_SPOOR, r, nc)`. A Dev whose walk allocates
    // its own Spoor (e.g., devramfs_walk's `cur = spoor_clone(c)` shape)
    // would cause the handler to: (a) open the unwalked nc (wrong qid);
    // (b) leak w->spoor with no caller knowing to free it. Reject any
    // Dev whose walk violates the reuse-nc convention. At v1.0 only
    // dev9p is user-reachable here, so this check is defense-in-depth
    // against a future Dev that exposes user-walkable Spoors with a
    // self-cloning walk impl.
    if (w->spoor != nc) {
        walkqid_free(w);
        nc->aux = NULL;
        spoor_unref(nc);
        // #80: a Dev violating the reuse-nc convention is a kernel-internal
        // contract breach, not anything the caller did -> EIO.
        return -T_E_IO;
    }
    // F-16b-gamma close: reject partial walks. A Dev whose walk reports
    // nqid < nname (here always 1 for the single-component v1.0
    // contract) means the requested name did not resolve. dev9p_walk
    // returns NULL outright on Rerror; devramfs_walk (P6-pouch-stratumd-
    // boot 16b-gamma) returns a wq with nqid=0 on miss. Both paths must
    // produce -1 here. Without this check, a walk-miss returned a fd
    // bound to the SOURCE Spoor's qid (still the source's pre-walk
    // value, which for FROM_ROOT is the directory root) — open() would
    // open root as if the named file existed.
    if (w->nqid != 1) {
        walkqid_free(w);
        spoor_clunk(nc);
        return -T_E_NOENT;   // errno-rollout (ER-1): walk-miss -> NotFound
    }
    // dev9p's walkqid carrier has nc as its spoor; we own + free it
    // now that we've consumed the walk result (we don't need the qids
    // returned in w->qid[] — the next open() will refresh nc->qid).
    walkqid_free(w);

    // #66: append the walked component to nc's namespace name. nc SHARES src's
    // Path (from spoor_clone); spoor_path_extend reads that shared Path as the
    // base and installs the extended one. src was released above, but nc holds
    // the shared Path ref, so it is alive. Non-load-bearing (I-33) -- an OOM
    // leaves nc->path NULL. (`.`/`..` are rejected as components above, so this
    // is always a real name.) Done before the result-cross so a mount-point nc
    // carries the walked name, which stalk_cross_mounts then transplants onto
    // the mounted root.
    spoor_path_extend(nc, name_scratch, name_len_raw);

    // #957: cross the walked RESULT. If nc is a mount point, yield the MOUNTED
    // ROOT (Plan 9 domount on the resolved node), so a single-hop SYS_WALK_OPEN
    // onto a mount point opens/returns the mounted tree -- identical to stalk's
    // final-element cross (kernel/stalk.c) + SYS_OPEN. THE FIX: libthyla-rs fs::
    // navigates parent dirs component-by-component via SYS_WALK_OPEN
    // (file::with_parent_dir), so without this a create/rename/unlink into a
    // per-user /home/<user> 9P mount resolved the shadowed SYSTEM-owned
    // placeholder and denied the write (the owner -- the logged-in user -- saw
    // `other` on the placeholder's 0755). The crossed clone is OWNED (own fid);
    // the perm_check + Dev.open below then run on the mounted root, and the
    // installed handle's rights are derived from it.
    {
        struct Spoor *crossed = NULL;
        int cw = T_E_IO;
        if (stalk_cross_mounts(p, nc, &crossed, NULL, &cw) < 0) { spoor_clunk(nc); return -cw; }
        if (crossed) { spoor_clunk(nc); nc = crossed; }
    }

    // FS-delta (IDENTITY-DESIGN.md §9.4): SYS_WALK_OPEN_OPATH skips the
    // open. nc is walked (dev9p_walk set its fid + qid) but NOT Tlopen'd,
    // yielding a non-opened, walkable handle -- the valid base for
    // creating/walking children + a valid chroot target. 9P forbids Twalk
    // from an opened fid, so a normally-opened handle cannot serve that
    // role. The access bits are irrelevant for an O_PATH handle.
    // DISTRO D-1: the single-hop twin does not EXPAND a symlink (it is a walk
    // primitive, not a resolution -- one hop cannot follow a multi-component
    // target), but it must not hand one to Dev.open either. Two reasons, and
    // the second is why this is a gate and not a nicety:
    //
    //   1. The DAC check below would read the LINK's mode, and a symlink is
    //      minted 0777 by POSIX convention -- so `other` is rwx and the check
    //      passes for every principal regardless of who owns the link or its
    //      directory. The gate is vacuous on exactly this shape.
    //   2. What Dev.open then does is a SERVER property. Stratum's h_lopen
    //      rejects a symlink only under O_TRUNC, so a plain OREAD/OWRITE Tlopen
    //      on a link fid SUCCEEDS; the resulting writes land in the link's own
    //      inode (silent data loss, not a redirect). Against a path-based 9P
    //      server that implements Tlopen as open(path, flags), the same call
    //      opens the TARGET with only the link's 0777 checked -- a complete DAC
    //      bypass. I-14 forbids resting a kernel gate on server behaviour.
    //
    // So: with O_PATH the handle IS the link (the v1.0 lstat spelling, and the
    // base a caller needs to unlink or rename it); without it, T_E_LOOP --
    // matching stalk's quarry gate exactly, and giving SYS_WALK_OPEN_NOFOLLOW
    // its meaning here instead of admitting it as a silent no-op.
    if ((nc->qid.type & QTSYMLINK) && !(omode_raw & SYS_WALK_OPEN_OPATH)) {
        spoor_clunk(nc);
        return -T_E_LOOP;
    }

    hidx_t fd = -1;
    if (!(omode_raw & SYS_WALK_OPEN_OPATH)) {
        // A-2d: R and/or W permission on the walked target per the open mode
        // (OREAD->R, OWRITE->W, ORDWR->R|W, OEXEC->X; OTRUNC adds W). O_PATH is
        // exempt from this gate (a walk-only handle has no access semantics --
        // FS-delta 9.4) but NOT from the src X-search above. #957-audit F3:
        // after the result-cross `nc` may be a crossed MOUNTED ROOT with a
        // DIFFERENT Dev than src (a per-user dev9p session, or the devsrv->dev9p
        // boundary), so read `perm_enforced` + stat off `nc` itself -- the node
        // actually opened -- not off src.
        if (nc->dev->perm_enforced) {
            struct t_stat nc_st;
            if (spoor_stat_native(nc, &nc_st) != 0)  { spoor_clunk(nc); return -T_E_IO; }
            if (perm_check(p, &nc_st, perm_want_for_omode((u32)omode_raw)) != 0) {
                spoor_clunk(nc);
                return -T_E_ACCES;   // #80: the target denies this access mode
            }
        }
        // The number first: a refused open truncates nothing (sys_open_number).
        fd = handle_reserve(p, 0);
        if (fd < 0)                                  { spoor_clunk(nc); return fd; }
        // Issue the open. Dev.open returns EITHER nc opened in place (dev9p /
        // devramfs: state mutated -- COPEN, mode/offset reset, qid refreshed)
        // OR a DIFFERENT owned Spoor that REPLACES nc (devsrv open=connect on a
        // /srv/<name> leaf: the service-ref is consumed + the connection
        // endpoint returned). #957-audit F1: the single-hop walk now crosses
        // into /srv, so File::open("/srv/<name>") (non-O_PATH) reaches a service
        // leaf here -- this handler MUST adopt the returned Spoor like stalk
        // (kernel/stalk.c) does, else it installs the spent service-ref + leaks
        // the connection endpoint + its SrvConn + a poster backlog slot. On
        // failure nc still has its own walk-allocated fid; spoor_clunk runs
        // dev->close -> p9_client_clunk on that fid + frees the priv.
        // D-1: strip the resolution flag -- it is consumed by the gate above
        // and means nothing to a Dev (dev9p masks it off the wire anyway, but
        // it would still be STORED in Spoor.mode). SYS_OPEN strips it at its
        // own call site; the twins must not be the asymmetric ones.
        u32 omode_dev = (u32)(omode_raw & ~(u64)SYS_WALK_OPEN_NOFOLLOW);
        struct Spoor *opened = nc->dev->open(nc, (int)omode_dev);
        if (!opened) {
            handle_unreserve(p, fd);
            // Read before clunk frees the private error. dev9p carries the
            // server's ecode, devsrv a refused connect (T_E_ACCES), devctl a
            // refused /ctl/power; every other Dev has no channel and retains EIO.
            s64 open_err = spoor_open_errno(nc);
            spoor_clunk(nc);
            return open_err == -1 ? -T_E_IO : open_err;
        }
        if (opened != nc) {
            // #66 (audit F2): transplant the walked name onto the connection
            // endpoint (mirrors the stalk adoption arm) so fd2path reports the
            // path the caller opened, not the conn root's "/". `opened` is
            // thread-local pre-install (I-33 set-before-publish). Non-load-bearing.
            spoor_path_transplant(opened, nc);
            spoor_clunk(nc);   // the old nc (service-ref) is spent; open did not consume it
            nc = opened;       // adopt the connection endpoint (one owned ref)
        }
    }

    // Install the now-opened nc in the caller's handle table. The
    // handle_alloc takes ownership of the ref from spoor_clone; on full-table
    // failure we spoor_clunk (running dev->close to clunk the fid).
    //
    // A-3b (closes A-2d audit F1): the handle rights are DERIVED FROM omode
    // (rights_for_omode) so the capability axis cannot exceed the access
    // perm_check validated above. Before A-3b a hardcoded R|W|TRANSFER was
    // installed (the "9P-server-mediated" v1.0 policy, valid only while
    // dev9p.perm_enforced was false); once dev9p enforces, that envelope
    // outran the checked omode -- an OREAD/OEXEC open of an r-- / --x file
    // would yield a writable/readable handle perm_check never validated
    // (SYS_READ / SYS_WRITE re-check only the RIGHT, by the open-time-snapshot
    // design). A future walkable Dev inherits this derivation for free.
    //
    // F5 (A-1.7 audit): a T_OPATH (non-opened) handle is a directory
    // navigation / capability base, not a byte-I/O channel -- born R|W (it
    // must be a valid create/walk target for a confined storage-root cap) with
    // NO RIGHT_TRANSFER (it cannot be 9P-transferred once that surface lands).
    // This is the one case NOT derived from omode & 3. #81: "not a byte-I/O
    // channel" is now ENFORCED -- the CWALKONLY flag (set below) makes
    // sys_read/write/readdir reject it, so the perm_check-exempt O_PATH open
    // cannot be a read-bypass (it once leaked the 0400 /system.key).
    rights_t r;
    if (omode_raw & SYS_WALK_OPEN_OPATH) {
        r = RIGHT_READ | RIGHT_WRITE;
        nc->flag |= CWALKONLY;   // #81: a navigation handle -- sys_read/write/readdir reject it
    } else {
        r = rights_for_omode((u32)omode_raw) | RIGHT_TRANSFER;
    }
    if (fd >= 0) {
        handle_install_reserved(p, fd, KOBJ_SPOOR, r, nc, false);
        return (s64)fd;
    }
    fd = handle_alloc(p, KOBJ_SPOOR, r, nc);
    if (fd < 0) {
        spoor_clunk(nc);
        return fd;
    }
    return (s64)fd;
}

// =============================================================================
// SYS_OPEN — the multi-component pathname open (stalk-1; A-5b-0;
// docs/STALK-DESIGN.md). Generalizes SYS_WALK_OPEN: rather than a single
// component, it resolves a full '/'-separated path through the `stalk` resolver
// (per-component X-search, '.'/'..' contained at the base, one Dev at v1.0 --
// mount-crossing is stalk-2). The arg validation + rights derivation mirror
// sys_walk_open_handler; the resolution itself is stalk().
// =============================================================================
// The directory `path` names, as SYS_CHDIR and a spawn's cwd tail resolve it
// (STALK-DESIGN 4.3). Writes the name of where the walk landed ("/" for the
// root) to `name` and returns 0, or a negative errno: T_E_NOENT, T_E_NOTDIR,
// T_E_ACCES, T_E_INVAL (a malformed or over-long path, or a name the walk cannot
// name back), or a failing stat's or re-walk's own errno (T_E_IO when it carries
// none). `joined` is scratch; `name` may alias `path`, which only the join
// reads. Visible to the tests (stalk.dir_landed_name).
//
// #83: the two cwd jobs, in this order. (1) JOIN verbatim, for the physical
// check: "."/".."/a trailing separator survive so stalk gates them -- so
// `cd f/..` where f is a FILE, or `cd nonexistent/..`, fail rather than being
// lexically massaged into the parent that happens to exist. (2) Resolve the
// joined path from the Territory root, check it is a directory p can search
// (X), and take the name of where the walk LANDED (the operator's vote of
// 2026-10-06: the physical name). That name has no "." or ".." component and no
// link component: a followed link contributes its target, and a ".." climbs out
// of where the walk stands, as stalk's own trail pop does -- so `cd link/..`
// lands where `ls link/..` reads. stalk_landed walks the name once more and
// refuses one that lands elsewhere, so what is stored is what was validated.
// It is relative to the root stalk started from, as dot_path is. stalk borrows
// root (never refs/clunks it); RW-4 SA-F1: territory_root_ref takes the ref
// ATOMICALLY under ns_lock (a plain read-then-ref raced a concurrent
// pivot_root's swap+clunk-to-zero).
VISIBLE_IF_KERNEL_TESTS
s64 sys_dir_landed_name(struct Proc *p, const char *path, u64 len,
                        char *joined, u32 joined_cap,
                        char *name, u32 name_cap) {
    if (len == 0 || len > SYS_OPEN_PATH_MAX)         return -(s64)T_E_INVAL;
    for (u64 i = 0; i < len; i++) {
        if (path[i] == '\0')                         return -(s64)T_E_INVAL;   // no embedded NUL
    }
    int jl = territory_join_cwd(p->territory, path, len, joined, joined_cap);
    if (jl < 0)                                      return -(s64)T_E_INVAL;

    struct Spoor *root = territory_root_ref(p->territory);
    if (!root)                                       return -(s64)T_E_NOENT;
    int err = 0;
    u32 nl = 0;
    struct Spoor *q = stalk_landed(p, root, joined, (u64)jl, &err,
                                   name, name_cap, &nl);
    spoor_clunk(root);
    if (!q)                                          return -(s64)(err > 0 ? err : (int)T_E_INVAL);
    if (nl == 0) { name[0] = '/'; name[1] = '\0'; }   // the root

    s64 rc = 0;
    if (!(q->qid.type & QTDIR)) {
        rc = -(s64)T_E_NOTDIR;
    } else if (q->dev && q->dev->perm_enforced) {
        // Mirror stalk's gating: a perm_enforced Dev gates the search on X for
        // the caller's principal; a non-enforced Dev has no rwx to check.
        struct t_stat st;
        int sr = spoor_stat_native(q, &st);
        if (sr != 0)                                 rc = -(s64)stalk_err_code(sr);
        else if (perm_check(p, &st, PERM_X) != 0)    rc = -(s64)T_E_ACCES;
    }
    spoor_clunk(q);
    return rc;
}

// SYS_CHDIR(path, len) -- set the per-Proc cwd (LS-4; LIFE-SUPPORT.md LS-4).
// Resolves `path` against the current cwd (relative) or the Territory root
// (absolute), requires the target to be a directory the caller can SEARCH (X),
// then swaps the Territory dot_path. dot is shared by a Proc's threads and
// inherited by children at spawn. A failure answers its errno (ERRORS.md):
// never the bare -1 that pouch and Go read as EPERM.
static s64 sys_chdir_handler(u64 path_va, u64 path_len_raw, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p || !p->territory) return -1;
    if (path_len_raw == 0)                           return -(s64)T_E_INVAL;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -(s64)T_E_FAULT;

    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        path_scratch[i] = (char)b;
    }
    path_scratch[path_len_raw] = '\0';

    // The landed name REUSES path_scratch, whose last read is the join, so the
    // store adds no stack (the handler already carries two SYS_OPEN_PATH_MAX
    // buffers, above a stalk() that nests its own trail).
    char joined[SYS_OPEN_PATH_MAX + 1];
    s64 rc = sys_dir_landed_name(p, path_scratch, path_len_raw,
                                 joined, sizeof(joined),
                                 path_scratch, sizeof(path_scratch));
    if (rc < 0)                                      return rc;
    if (territory_setdot(p->territory, path_scratch) != 0) return -(s64)T_E_NOMEM;
    return 0;
}

// SYS_GETCWD(buf, len) -- copy the per-Proc cwd into the user buffer (LS-4),
// NUL-terminated. Returns the path length (excluding NUL), or -1 if the path +
// NUL does not fit `len`.
static s64 sys_getcwd_handler(u64 buf_va, u64 buf_len_raw, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p || !p->territory) return -1;
    if (buf_len_raw == 0)                            return -1;

    // POSIX getcwd(buf, size) accepts ANY buffer large enough for the cwd -- do
    // NOT reject an oversized one. The pre-fix `buf_len_raw > SYS_OPEN_PATH_MAX+1
    // -> -1` broke every caller passing a PATH_MAX (4096) buffer -- GNU make,
    // clang, git, configure scripts, the near-universal `getcwd(buf, PATH_MAX)`
    // idiom (surfaced by the CL-1c make oracle; `make: getcwd: I/O error`). The
    // cwd is bounded by SYS_OPEN_PATH_MAX, so compute it FIRST, then validate +
    // copy EXACTLY len+1 bytes -- never the whole caller buffer. That both keeps
    // a huge buf_len_raw from overflowing the range check and matches POSIX
    // ("getcwd writes at most the pathname + NUL into the buffer").
    char scratch[SYS_OPEN_PATH_MAX + 1];
    int len = territory_getdot(p->territory, scratch, sizeof(scratch));
    if (len < 0)                                      return -1;
    if ((u64)len + 1 > buf_len_raw)                   return -1;   // path + NUL must fit the caller's buffer
    if (!sys_validate_user_buf(buf_va, (u64)len + 1)) return -1;

    for (int i = 0; i <= len; i++) {                 // include the trailing NUL
        if (uaccess_store_u8(buf_va + (u64)i, (u8)scratch[i]) != 0) return -1;
    }
    return (s64)len;
}

// =============================================================================
// SYS_FD2PATH — return the namespace name a fd was reached by (#66; the Plan 9
// fd2path(2)). Copies the fd's Spoor's Path string (+ trailing NUL) into the
// user buffer and returns the length (excluding NUL). The fd must be a
// KOBJ_SPOOR handle the caller holds (rights == 0: NO specific access right --
// the name is of something the caller already opened, not new authority). A
// Spoor with no known name (NULL Path -- a nameless attach root, or a walk from
// a nameless fd) yields a 0-length result ("unknown"), NEVER an error: a valid
// path always begins with '/' (len >= 1), so len == 0 unambiguously means
// unknown. The Path is non-load-bearing (I-33) and immutable while the Spoor is
// ref-held (set-before-publish), so it is read locklessly with no path_ref.
// =============================================================================

static s64 sys_fd2path_handler(u64 fd_raw, u64 buf_va, u64 buf_len_raw, u64 a3) {
    (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    if (buf_len_raw == 0)                            return -1;
    if (buf_len_raw > SYS_OPEN_PATH_MAX + 1)         return -1;
    if (!sys_validate_user_buf(buf_va, buf_len_raw)) return -1;

    // #844: sys_lookup_spoor TRANSFERS the ref -- spoor_clunk on every exit.
    // rights == 0 -> any KOBJ_SPOOR handle (no access right required).
    struct Spoor *c = sys_lookup_spoor(p, sys_hidx_arg(fd_raw), 0);
    if (!c)                                          return -1;

    // c is ref-held, so c->path (if non-NULL) is alive + immutable (I-33). Read
    // its length + bytes directly. NULL Path -> 0 ("unknown"), still a success.
    struct Path *pp = c->path;
    u32 len = pp ? pp->len : 0u;
    if ((u64)len + 1 > buf_len_raw)                 { spoor_clunk(c); return -1; }   // path + NUL must fit

    for (u32 i = 0; i < len; i++) {
        if (uaccess_store_u8(buf_va + (u64)i, (u8)pp->s[i]) != 0) { spoor_clunk(c); return -1; }
    }
    if (uaccess_store_u8(buf_va + (u64)len, 0) != 0)             { spoor_clunk(c); return -1; }   // trailing NUL

    spoor_clunk(c);
    return (s64)len;
}

// H-1 (docs/SYS-FD-DEVCLASS-SPEC.md): the fd -> Dev-class query. The dc is the
// kernel's own Dev field cached on the Spoor at spoor_alloc -- never a
// server-supplied stat/qid bit, so a 9P server cannot forge "I am the console"
// (the C-2 forgeable-qid lesson: authority keys on the kernel Dev, not a
// pass-through field). rights == 0 mirrors fd2path: read-only introspection on
// any KOBJ_SPOOR handle, no authority conferred. Two normalizations over the
// Dev's own char (spoor_devclass): a /dev/cons leaf walked through devdev
// answers 'c' like a SYS_CONSOLE_OPEN fd (devdev_fd_devclass), and a
// registered pts SLAVE answers 't' (H-4d) -- a terminal its pts host renders
// (a Halcyon tile), distinct from the console 'c' (the I-27 trusted path,
// spoor_is_console is untouched) and from a plain dev9p file '9'. The master
// side stays '9': writing a master is typing INTO a terminal, not printing
// onto one. The pts arm keys on the kernel's own registry (a ref-held
// (conn, qid) binding, kernel/pts.c -- the same resolve the tty seam uses),
// so a 9P server cannot dress a file as a terminal either. is-a-terminal is
// (dc == 'c' || dc == 't'); the Beacon gate (BEACON.md 12.4) reads both.
VISIBLE_IF_KERNEL_TESTS
int spoor_devclass(struct Spoor *c) {
    if (!c) return '-';
    if (c->dc == devdev.dc) return devdev_fd_devclass(c);
    if (c->dc == DEV9P_DC) {
        bool is_master = false;
        if (pts_resolve_spoor(c, &is_master) >= 0 && !is_master) return 't';
    }
    return c->dc;
}

static s64 sys_fd_devclass_handler(u64 fd_raw) {
    struct Thread *t = current_thread();             if (!t) return -T_E_BADF;
    struct Proc *p = t->proc;                        if (!p) return -T_E_BADF;

    // #844: sys_lookup_spoor TRANSFERS the ref -- spoor_clunk on every exit.
    struct Spoor *c = sys_lookup_spoor(p, sys_hidx_arg(fd_raw), 0);
    if (!c)                                          return -T_E_BADF;

    int dc = spoor_devclass(c);
    spoor_clunk(c);
    return (s64)(u8)dc;
}

// =============================================================================
// LS-K (ARCH §22.6): identity reads + clock_gettime. The three identity calls
// return the calling Proc's durable fields (no args, no memory write, no
// capability); the field values are < 2^32 so the s64 return is never negative
// (no error-aliasing). SYS_CLOCK_GETTIME fills a t_timespec for MONOTONIC
// (CNTVCT) or the boot-anchored REALTIME wall clock. All four are visible to
// the tests, which call them directly. current_thread() is always valid in a
// syscall frame -- the !t / !p guards are defense-in-depth.
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
s64 sys_getpid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return (s64)p->pid;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_getuid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return (s64)(u64)p->principal_id;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_getgid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return (s64)(u64)p->primary_gid;
}

// The parent link is rewritten when a parent exits (proc_reparent_children),
// so it is read under g_proc_table_lock, which proc_parent_pid takes.
static s64 getppid_of(struct Proc *p) {
    return (s64)proc_parent_pid(p);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_getppid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return getppid_of(p);
}

// M8: the full register is checked, so a stray high bit is refused rather than
// dropped, as sys_wstat refuses stray mode bits.
static s64 umask_of(struct Proc *p, u64 mask) {
    if (mask & ~(u64)0777u) return -T_E_INVAL;
    return (s64)proc_umask_exchange(p, (u32)mask);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_umask_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return umask_of(p, a0);
}

#ifdef KERNEL_TESTS
s64 sys_umask_for_test(struct Proc *p, u64 mask) {
    return umask_of(p, mask);
}
#endif // KERNEL_TESTS

// Test support, as sys_postnote_cross_for_test: the handler's own arm for a
// Proc the test names. The test thread runs as kproc, whose pid and parent pid
// are both 0, so only a named child can tell the parent from the Proc itself.
#ifdef KERNEL_TESTS
s64 sys_getppid_for_test(struct Proc *p) {
    return getppid_of(p);
}
#endif // KERNEL_TESTS

// =============================================================================
// PTY-1a (PTY-DESIGN.md section 4): POSIX sessions + process groups. Thin
// fronts over the proc.c cores (which hold g_proc_table_lock across find +
// validate + mutate). pid args arrive as u64 registers; the
// (int)(s64) cast preserves a negative pid, which the cores answer -T_E_SRCH
// (self-or-child lookup misses) rather than mis-treating as huge-positive.
// =============================================================================

static s64 sys_setsid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return (s64)proc_setsid(p);
}

static s64 sys_setpgid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    s32 pid = 0, pgid = 0;
    if (!sys_s32_arg(a0, &pid) || !sys_s32_arg(a1, &pgid)) return -T_E_INVAL;
    return (s64)proc_setpgid(p, pid, pgid);
}

static s64 sys_getpgid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    s32 pid = 0;
    if (!sys_s32_arg(a0, &pid)) return -T_E_INVAL;
    return (s64)proc_getpgid(p, pid);
}

static s64 sys_getsid_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    s32 pid = 0;
    if (!sys_s32_arg(a0, &pid)) return -T_E_INVAL;
    return (s64)proc_getsid(p, pid);
}

// =============================================================================
// PTY-1c (PTY-DESIGN.md section 3): SYS_PTY_REGISTER -- the server-mediated
// (connection, qid) -> pts correlation. The registry cores (kernel/pts.c)
// gate on the minting server + the gen; this front resolves + gates the conn
// fd: it must be a SERVER-endpoint devsrv connection Spoor -- the SYS_SRV_
// ACCEPT product (aux = SrvConn, no CSRVCLIENT). The CLIENT-endpoint reject
// matters: a byte-mode client holds a CSRVCLIENT conn Spoor on the SAME
// SrvConn, and letting it register would let a CLIENT of a service claim
// (conn, qid) bindings the server never made. MINT additionally requires
// PROC_FLAG_MAY_POST_SERVICE (the service tier -- the Weft-7 F1 registry-
// squat lesson; only a flag holder can post a service and so be a server at
// all, making this defense-in-depth).
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
s64 sys_pty_register_for_proc(struct Proc *p, u64 op, u64 a1, u64 a2, u64 a3) {
    if (!p) return -T_E_INVAL;

    switch (op) {
    case PTY_INTERACTION_BIND: {
        if (a3 || a1 > 0x7fffffffu || a2 > 0x7fffffffu) return -T_E_INVAL;
        struct Spoor *master = sys_lookup_spoor(p, (hidx_t)a1, RIGHT_READ);
        if (!master) return -T_E_BADF;
        struct Spoor *peer = sys_lookup_spoor(p, (hidx_t)a2, RIGHT_READ);
        if (!peer) { spoor_clunk(master); return -T_E_BADF; }
        bool is_master = false;
        s64 id = pts_resolve_spoor(master, &is_master);
        struct SrvConn *cn = devsrv_conn_of(peer);
        if (cn && !(peer->flag & CSRVCLIENT)) cn = NULL;
        if (!cn && peer->qid.path == 0) {
            u64 ignored;
            (void)pts_spoor_conn_qid(peer, &cn, &ignored);
        }
        s64 ret = id < 0 ? id : !is_master ? -T_E_ACCES : !cn ? -T_E_INVAL : 0;
        if (ret == 0) {
            struct pts_interaction_call c = {
                .pts_id = (u64)id, .observer_stripes = srvconn_server_stripes(cn),
            };
            ret = proc_pts_interaction(p, op, &c);
        }
        spoor_clunk(peer);
        spoor_clunk(master);
        return ret;
    }
    case PTY_INTERACTION_UNBIND:
    case PTY_INTERACTION_WATCH: {
        if (a2 || a3 || !a1 || a1 > PTY_INTERACTION_ID_MAX) return -T_E_INVAL;
        if (op == PTY_INTERACTION_UNBIND) {
            struct pts_interaction_call c = { .binding_id = a1 };
            return proc_pts_interaction(p, op, &c);
        }
        s64 err;
        struct Spoor *sp = pts_interaction_watch(p, a1, &err);
        if (!sp) return err;
        hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ, sp);
        if (fd < 0) { spoor_clunk(sp); return fd; }
        return fd;
    }
    case PTY_REG_MINT:
    case PTY_REG_SLAVE: {
        if (op == PTY_REG_MINT && a3 != 0)        return -T_E_INVAL;
        if (op == PTY_REG_MINT && !proc_may_post_service(p))
            return -T_E_ACCES;
        // RIGHT_READ mirrors sys_srv_peer_for_proc: the accept installs
        // READ|WRITE on the endpoint; the register performs no I/O on it --
        // the endpoint + minting-server axes are the real authority.
        struct Spoor *sp = sys_lookup_spoor(p, (hidx_t)a1, RIGHT_READ);
        if (!sp)                                  return -T_E_INVAL;
        struct SrvConn *cn = devsrv_conn_of(sp);
        s64 r;
        if (!cn || (sp->flag & CSRVCLIENT)) {
            r = -T_E_INVAL;                       // not a server-endpoint conn
        } else if (op == PTY_REG_MINT) {
            r = pts_mint(p, cn, a2);
        } else {
            r = (s64)pts_bind_slave(p, cn, a2, a3);
        }
        // sp's ref held cn alive across the registry op (which took its own
        // binding ref); drop it last (#844 ref-transfer contract).
        spoor_clunk(sp);
        return r;
    }
    case PTY_REG_FREE:
        if (a2 != 0 || a3 != 0)                   return -T_E_INVAL;
        return (s64)pts_free(p, a1);
    default:
        return -T_E_INVAL;
    }
}

static s64 sys_pty_register_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    if (a0 == PTY_INTERACTION_STATE || a0 == PTY_INTERACTION_ACK ||
        a0 == PTY_INTERACTION_CHECK) {
        if (!a1 || a1 > PTY_INTERACTION_ID_MAX) return -T_E_INVAL;
        struct pts_interaction_call c = { .binding_id = a1 };
        u64 size = a0 == PTY_INTERACTION_STATE ? sizeof(c.state) : sizeof(c.request);
        if (a3 != size) return -T_E_INVAL;
        if (!sys_validate_user_buf(a2, size)) return -T_E_FAULT;
        if (a0 != PTY_INTERACTION_STATE && uaccess_copy_in(&c.request, a2, size) != 0)
            return -T_E_FAULT;
        s64 ret = proc_pts_interaction(p, a0, &c);
        if (ret == 0 && a0 == PTY_INTERACTION_STATE &&
            uaccess_copy_out(a2, &c.state, size) != 0) return -T_E_FAULT;
        return ret;
    }
    return sys_pty_register_for_proc(p, a0, a1, a2, a3);
}

#ifdef KERNEL_TESTS
// Reach the actual marshalling front with the test thread's current Proc and
// TTBR0. No production symbol or user-facing diagnostic operation is added.
s64 sys_pty_register_test_native(u64 op, u64 a1, u64 a2, u64 a3) {
    return sys_pty_register_handler(op, a1, a2, a3);
}
#endif

// =============================================================================
// PTY-1d: the tty seam + controlling-terminal fronts. SYS_TTY_SIGNAL takes a
// pts_id directly (the server holds it from MINT -- no fd). The fd-keyed
// three resolve the caller's own Spoor to its (SrvConn, qid) -- the pts.c
// cores gate on the registry entry (binding side, controlling session, gen).
// RIGHT_READ suffices on the fd: an O_RDONLY slave is still one's
// controlling terminal (POSIX), and no I/O runs here; the registry axes are
// the authority. The Spoor ref is held across the core (the extracted cn is
// only pointer-compared, but the hold keeps the chain trivially sound) and
// clunked on every path (#844).
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
s64 sys_tty_signal_for_proc(struct Proc *p, u64 pts_id, u64 sig_class) {
    if (!p) return -T_E_INVAL;
    if (sig_class > 0xffffffffull) return -T_E_INVAL;
    return pts_tty_signal(p, pts_id, (u32)sig_class);
}

// SYS_TTY_SET_FG's second word: the group to seat, and above it the one that must be in
// front for that, or 0.
VISIBLE_IF_KERNEL_TESTS
bool sys_tty_groups_word(u64 word, u32 *pgid, u32 *expected) {
    s32 to = 0, from = 0;
    if (!sys_s32_arg(word & 0xffffffffull, &to) || !sys_s32_arg(word >> 32, &from) || to == 0) return false;
    *pgid     = (u32)to;
    *expected = (u32)from;
    return true;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_tty_fd_op_for_proc(struct Proc *p, u64 fd_raw, u64 op_num, u64 arg) {
    if (!p) return -T_E_INVAL;
    // It is in its parent's session, whose terminal and jobs these would control.
    if (op_num != SYS_TTY_GET_FG && proc_confined(p)) return -T_E_ACCES;
    struct Spoor *sp = sys_lookup_spoor(p, sys_hidx_arg(fd_raw), RIGHT_READ);
    if (!sp) return -T_E_INVAL;
    struct SrvConn *cn = NULL;
    u64 qid = 0;
    s64 r = (s64)pts_spoor_conn_qid(sp, &cn, &qid);
    if (r == 0) {
        switch (op_num) {
        case SYS_TTY_ACQUIRE: r = pts_tty_acquire(p, cn, qid);            break;
        case SYS_TTY_SET_FG: {
            u32 pgid, expected;
            r = sys_tty_groups_word(arg, &pgid, &expected)
              ? pts_tty_set_fg_if(p, cn, qid, pgid, expected) : -T_E_INVAL;
            break;
        }
        case SYS_TTY_CONT: {
            s32 pgid = 0;
            r = sys_s32_arg(arg, &pgid) ? pts_tty_cont(p, cn, qid, (u32)pgid) : -T_E_INVAL;
            break;
        }
        default:              r = pts_tty_get_fg(p, cn, qid);             break;
        }
    }
    spoor_clunk(sp);
    return r;
}

static s64 sys_tty_signal_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return sys_tty_signal_for_proc(p, a0, a1);
}

static s64 sys_tty_acquire_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return sys_tty_fd_op_for_proc(p, a0, SYS_TTY_ACQUIRE, 0);
}

static s64 sys_tty_set_fg_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return sys_tty_fd_op_for_proc(p, a0, SYS_TTY_SET_FG, a1);
}

static s64 sys_tty_get_fg_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a1; (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return sys_tty_fd_op_for_proc(p, a0, SYS_TTY_GET_FG, 0);
}

static s64 sys_tty_cont_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    struct Thread *t = current_thread();             if (!t) return -1;
    struct Proc *p = t->proc;                        if (!p) return -1;
    return sys_tty_fd_op_for_proc(p, a0, SYS_TTY_CONT, a1);
}

// SYS_YIELD (#33): the thin syscall front for sched_yield_hint (sched.c) --
// the whole contract lives there. Always 0 (POSIX sched_yield(2)); whether a
// dispatch happened is deliberately not surfaced (a hint has no observable
// success/failure, and callers loop regardless). Static: the kernel tests
// exercise sched_yield_hint directly; the in-guest consumers prove dispatch.
static s64 sys_yield_handler(u64 a0, u64 a1, u64 a2, u64 a3) {
    (void)a0; (void)a1; (void)a2; (void)a3;
    (void)sched_yield_hint();
    return 0;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_clock_gettime_handler(u64 clk_id, u64 ts_va, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    // Validate the clock id FIRST -- a bad id never touches the buffer.
    u64 ns;
    switch (clk_id) {
    case T_CLOCK_REALTIME:  ns = timer_realtime_ns(); break;
    case T_CLOCK_MONOTONIC: ns = timer_now_ns();      break;
    default:                return -T_E_INVAL;
    }
    if (!sys_validate_user_buf(ts_va, sizeof(struct t_timespec)))
        return -T_E_FAULT;
    // uaccess_store_u32 requires a 4-byte-aligned target (an unaligned STR
    // alignment-faults, which the uaccess fixup table does NOT catch -> kernel
    // extinction the moment SCTLR_EL1.A is set). All four stores sit at
    // ts_va + {0,4,8,12}, so a 4-byte-aligned ts_va aligns every store. Reject
    // a misaligned ts_va up front (a conformant struct t_timespec is 8-aligned).
    if (ts_va & 0x3u)
        return -T_E_FAULT;

    u64 sec  = ns / 1000000000ull;
    u32 nsec = (u32)(ns % 1000000000ull);
    // struct t_timespec { s64 tv_sec @0; s64 tv_nsec @8 }. aarch64 is
    // little-endian, so each i64 is [low u32, high u32]. tv_sec's high word is 0
    // until year 2106 (sec < 2^32), computed dynamically so the value is exact
    // past then; tv_nsec < 1e9 fits a u32 (high word 0). Stored via the audited uaccess_store_u32 (no
    // uaccess_store_u64 exists); any store fault -> -EFAULT, nothing else
    // touched.
    if (uaccess_store_u32(ts_va + 0,  (u32)(sec & 0xFFFFFFFFu)) != 0) return -T_E_FAULT;
    if (uaccess_store_u32(ts_va + 4,  (u32)(sec >> 32))         != 0) return -T_E_FAULT;
    if (uaccess_store_u32(ts_va + 8,  nsec)                     != 0) return -T_E_FAULT;
    if (uaccess_store_u32(ts_va + 12, 0u)                       != 0) return -T_E_FAULT;
    return 0;
}

// SYS_CLOCK_SETTIME(clk_id, timespec_va) -- step CLOCK_REALTIME (net-7a). The
// SNTP client's clock-step path. Re-anchors the single wall-clock offset;
// MONOTONIC is untouched. CAP_HOSTOWNER-gated (a clock step is system-global, so
// it is the host owner's authority, never an identity's -- I-22). The clk_id +
// the cap are validated BEFORE any buffer read.
VISIBLE_IF_KERNEL_TESTS
s64 sys_clock_settime_handler(u64 clk_id, u64 ts_va, u64 a2, u64 a3) {
    (void)a2; (void)a3;
    // Only CLOCK_REALTIME is settable. MONOTONIC is the boot-counter timebase and
    // cannot be stepped (the Linux/POSIX rule); an unknown id is also EINVAL.
    if (clk_id != T_CLOCK_REALTIME)
        return -T_E_INVAL;

    struct Thread *t = current_thread();
    if (!t) return -1;
    struct Proc *p = t->proc;
    if (!p) return -1;
    // p->caps has a cross-thread writer since A-4a -> an atomic acquire load.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER) == 0)
        return -T_E_ACCES;

    if (!sys_validate_user_buf(ts_va, sizeof(struct t_timespec)))
        return -T_E_FAULT;
    // uaccess_load_u32 reads sit at ts_va + {0,4,8,12}; require 4-byte alignment
    // so each LDR is aligned (an unaligned LDR alignment-faults once SCTLR_EL1.A
    // is set, which the uaccess fixup table does NOT catch -> extinction). A
    // conformant struct t_timespec is 8-aligned. Mirrors SYS_CLOCK_GETTIME.
    if (ts_va & 0x3u)
        return -T_E_FAULT;

    // struct t_timespec { s64 tv_sec @0; s64 tv_nsec @8 }. aarch64 is
    // little-endian: each i64 is [low u32, high u32]. No uaccess_load_u64 exists.
    u32 sec_lo, sec_hi, nsec_lo, nsec_hi;
    if (uaccess_load_u32(ts_va + 0,  &sec_lo)  != 0) return -T_E_FAULT;
    if (uaccess_load_u32(ts_va + 4,  &sec_hi)  != 0) return -T_E_FAULT;
    if (uaccess_load_u32(ts_va + 8,  &nsec_lo) != 0) return -T_E_FAULT;
    if (uaccess_load_u32(ts_va + 12, &nsec_hi) != 0) return -T_E_FAULT;
    s64 tv_sec  = (s64)(((u64)sec_hi  << 32) | sec_lo);
    s64 tv_nsec = (s64)(((u64)nsec_hi << 32) | nsec_lo);

    // POSIX clock_settime(CLOCK_REALTIME): reject a negative time and an
    // out-of-range nanosecond. Bound tv_sec so tv_sec*1e9 + tv_nsec cannot
    // overflow u64 (CLOCK_SETTIME_SEC_MAX*1e9 ~= 1e19 < 1.8e19; year ~2286, far
    // past any realistic step). A small-but-valid epoch is accepted -- the timer
    // publish fail-soft-floors a degenerate epoch_ns < mono to offset 0.
    if (tv_sec < 0 || tv_nsec < 0 || tv_nsec >= 1000000000)
        return -T_E_INVAL;
    if ((u64)tv_sec > 10000000000ull)   // ~year 2286; guards the multiply below
        return -T_E_INVAL;

    u64 epoch_ns = (u64)tv_sec * 1000000000ull + (u64)tv_nsec;
    timer_reset_wallclock_anchor_ns(epoch_ns);
    return 0;
}

// VIVARIUM V-5: the resolution + install core, taking the path in KERNEL
// memory. sys_open_handler is this with a user-buffer copy in front; the
// phenotype's socket translators call it directly with paths they built
// themselves ("/net/tcp/clone", "/net/tcp/7/data").
//
// EXTRACTED RATHER THAN DUPLICATED, which the I-43 row requires of every T2
// shell: there is exactly ONE implementation of "resolve a path in this Proc's
// Territory and install the result as an fd", so a socket open passes through
// the same stalk, the same per-component perm_check, and the same
// omode-derived rights as any other open. A second copy would be a second
// place for a gate to go missing.
// LS-4 cwd join, shared VERBATIM by SYS_OPEN's core and the #50
// SYS_OPEN_CREATE core so the FROM_ROOT-sentinel parity is structural, not
// copied (VIVARIUM.md 6.20 blocker 3: two identical-looking sentinels
// resolving differently -- SYS_WALK_CREATE's at the root, SYS_OPEN's through
// the cwd -- is the silent wrong-directory hazard; one join helper makes the
// divergence impossible to reintroduce in one caller only). A RELATIVE path
// with the FROM_ROOT sentinel joins the Territory cwd; an absolute path or an
// explicit start-fd passes through unchanged. #83: the join is VERBATIM --
// "."/".."/trailing separators survive into the joined buffer so stalk gates
// them exactly as it gates the absolute spelling. `joined` is caller-owned
// scratch (SYS_OPEN_PATH_MAX + 1); on success *out_path/*out_len alias either
// `path` or `joined`. Returns 0 on success, -1 on an overlong join.
static int sys_join_cwd_if_relative(struct Proc *p, u64 start_fd_raw,
                                    const char *path, u64 len,
                                    char *joined, size_t joined_sz,
                                    const char **out_path, u64 *out_len) {
    *out_path = path;
    *out_len  = len;
    if (start_fd_raw == SYS_WALK_OPEN_FROM_ROOT && path[0] != '/') {
        int jl = territory_join_cwd(p->territory, path, len, joined, joined_sz);
        if (jl < 0) return -1;
        *out_path = joined;
        *out_len  = (u64)jl;
    }
    return 0;
}

static s64 sys_resolve_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                                      const char *kpath, u64 klen, u64 omode_raw,
                                      struct Spoor **out, rights_t *rights_out);

// A RELATIVE path with the FROM_ROOT sentinel, against the Territory cwd (dot): POSIX
// openat(AT_FDCWD, ...). In a frame of its own, because the joined path takes a KiB of the
// kernel stack and a resolution is what comes below it: an absolute path, and the open leg of a
// create, which has joined already, go without. The joined path is absolute, so this is
// entered once.
static __attribute__((noinline))
s64 sys_resolve_in_cwd(struct Proc *p, const char *kpath, u64 klen, u64 omode_raw,
                       struct Spoor **out, rights_t *rights_out) {
    char joined[SYS_OPEN_PATH_MAX + 1];
    const char *rpath;
    u64 rlen;
    if (sys_join_cwd_if_relative(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen,
                                 joined, sizeof(joined), &rpath, &rlen) != 0)
        return -1;
    return sys_resolve_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, rpath, rlen, omode_raw,
                                      out, rights_out);
}

// The resolution half of the open core: everything an open does short of
// installing the result as an fd. Returns 0 with *out the opened Spoor (the
// caller owns its reference) and *rights_out the rights an fd for it would
// carry; else -1 for a malformed request or -T_E_* from the walk.
static s64 sys_resolve_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                                      const char *kpath, u64 klen, u64 omode_raw,
                                      struct Spoor **out, rights_t *rights_out) {
    *out = NULL;
    if (!p || !kpath)                                return -1;
    if (klen == 0)                                   return -1;
    if (klen > SYS_OPEN_PATH_MAX)                    return -1;
    if (omode_raw & ~(u64)SYS_WALK_OPEN_OMODE_VALID) return -1;

    // Resolve the base Spoor (BORROWED — stalk never refs/clunks it). FROM_ROOT
    // uses the Territory's pivoted root_spoor; otherwise a KOBJ_SPOOR handle
    // gated on RIGHT_READ (the capability axis; stalk's per-component perm_check
    // is the orthogonal identity axis).
    struct Spoor *start;
    if (start_fd_raw == SYS_WALK_OPEN_FROM_ROOT) {
        if (!p->territory)                           return -1;
        // LS-4: stalk still re-clamps ".." at root_spoor, so the join cannot
        // escape containment (I-28 preserved).
        if (kpath[0] != '/')
            return sys_resolve_in_cwd(p, kpath, klen, omode_raw, out, rights_out);
        // RW-4 SA-F1: atomic read+ref under ns_lock (the prior read-then-ref
        // raced a concurrent pivot_root that frees the old root mid-window).
        start = territory_root_ref(p->territory);
        if (!start)                                  return -(s64)T_E_NOENT;
    } else {
        start = sys_lookup_spoor(p, sys_hidx_arg(start_fd_raw), RIGHT_READ);   // ref-held
        if (!start)                                  return -1;
        // Only a directory is a base. "/" from a file would name the file, and open it with
        // rights that its handle does not have.
        if (!(start->qid.type & QTDIR)) { spoor_clunk(start); return -(s64)T_E_NOTDIR; }
    }

    int amode = (omode_raw & SYS_WALK_OPEN_OPATH) ? STALK_WALK : STALK_OPEN;
    // D-1: thread the no-follow-final flag into the resolver, and STRIP it
    // from the omode passed onward -- Dev.open / the Tlopen mode must never
    // see it (a resolution directive, not an open mode). Composes with OPATH:
    // STALK_WALK|STALK_NOFOLLOW returns the LINK itself as the navigation
    // handle (the Linux O_PATH|O_NOFOLLOW lstat-fd idiom -- SYS_FSTAT on it
    // reports the link's own metadata).
    if (omode_raw & SYS_WALK_OPEN_NOFOLLOW) amode |= STALK_NOFOLLOW;
    u32 omode_eff = (u32)(omode_raw & ~(u64)SYS_WALK_OPEN_NOFOLLOW);
    // errno-rollout (ER-1): stalk writes the cause (T_E_NOENT walk-miss,
    // T_E_ACCES perm denial, ...) so SYS_OPEN returns the real -errno. This is
    // the Go-build keystone: a missing path -> -T_E_NOENT (Go os.IsNotExist
    // true -> the O_CREATE create-or-open fallback fires; the cache existence
    // checks work) instead of the bare -1 (Go renders that EPERM).
    int serr = T_E_NOENT;
    struct Spoor *quarry = stalk_err(p, start, kpath, klen,
                                     amode, omode_eff, &serr);
    // #844: start (BORROWED by stalk -- it never refs/clunks it) is done now;
    // release the borrow. quarry owns its own ref from stalk.
    spoor_clunk(start);
    if (!quarry)                                     return -serr;

    // Handle rights, identical policy to sys_walk_open_handler: an O_PATH
    // (walk-only) handle is born R|W with NO RIGHT_TRANSFER (a navigation /
    // capability base, A-1.7/F5); a normally-opened handle derives its rights
    // from omode (A-3b) so the capability axis cannot exceed the access stalk's
    // final perm_check validated, plus RIGHT_TRANSFER.
    if (omode_raw & SYS_WALK_OPEN_OPATH) {
        *rights_out = RIGHT_READ | RIGHT_WRITE;
        quarry->flag |= CWALKONLY;   // #81: a navigation handle -- sys_read/write/readdir reject it
    } else {
        *rights_out = rights_for_omode((u32)omode_raw) | RIGHT_TRANSFER;
    }
    *out = quarry;
    return 0;
}

// How an open or create core finishes. By default it installs the Spoor as a
// descriptor; `cloexec` sets close-on-exec in the same hold, `dir_required`
// refuses a non-directory before anything is installed (O_DIRECTORY), and
// `keep` hands the Spoor to the caller instead, so a call that needs no
// descriptor (mkdirat, fchmodat) never publishes one for a sibling to reuse.
struct sys_open_finish {
    bool           cloexec;
    bool           dir_required;
    struct Spoor **keep;
    bool           reserved;     // `fd` holds the number to install at
    hidx_t         fd;
};

// The number the call will answer, taken before any server is asked: a refused open
// makes and truncates nothing (POSIX), and a full table is a refusal. `mine` becomes
// `how` with the number in it. 1 when the caller owns the number now and ends with
// sys_open_number_end, 0 when there is none of its own (kept Spoor, or an outer core
// took it), else -T_E_MFILE.
static s64 sys_open_number(struct Proc *p, const struct sys_open_finish *how,
                           struct sys_open_finish *mine) {
    *mine = how ? *how : (struct sys_open_finish){ .fd = -1 };
    if (mine->keep || mine->reserved)                return 0;
    hidx_t fd = handle_reserve(p, 0);
    if (fd < 0)                                      return fd;
    mine->reserved = true;
    mine->fd       = fd;
    return 1;
}

static s64 sys_open_number_end(struct Proc *p, const struct sys_open_finish *mine,
                               s64 own, s64 rc) {
    if (own > 0 && rc < 0) handle_unreserve(p, mine->fd);
    return rc;
}

// Consumes `sp`. Returns the descriptor, 0 when kept, else the refusal.
static s64 sys_open_finish(struct Proc *p, struct Spoor *sp, rights_t r,
                           const struct sys_open_finish *how) {
    if (how && how->dir_required && !(sp->qid.type & QTDIR)) {
        spoor_clunk(sp);
        return -(s64)T_E_NOTDIR;
    }
    if (how && how->keep) {
        *how->keep = sp;
        return 0;
    }
    if (how && how->reserved) {
        int rc = handle_install_reserved_file(p, how->fd, r, sp, how->cloexec);
        if (rc != 0) spoor_clunk(sp);
        return rc != 0 ? (s64)rc : (s64)how->fd;
    }
    hidx_t fd = handle_alloc_cloexec(p, KOBJ_SPOOR, r, sp, how && how->cloexec);
    if (fd < 0) {
        spoor_clunk(sp);
        return fd;
    }
    return (s64)fd;
}

// The same for the kernel's own use, from the root or the cwd: the vivarium's /net socket
// arms (NP-5), its chmod and utimes. The Spoor passes the same stalk and the same gates, but
// no table names it: nobody lists through it, and nobody would pay for the members of a
// union (I-32), so it has none.
VISIBLE_IF_KERNEL_TESTS
s64 sys_open_private(struct Proc *p, const char *kpath, u64 klen, u64 omode_raw,
                     struct Spoor **out, rights_t *rights_out) {
    s64 rc = sys_resolve_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen, omode_raw,
                                        out, rights_out);
    if (rc == 0) spoor_union_forget(*out);
    return rc;
}

static s64 sys_open_kpath_how(struct Proc *p, u64 start_fd_raw,
                              const char *kpath, u64 klen, u64 omode_raw,
                              const struct sys_open_finish *how) {
    struct sys_open_finish mine;
    s64 own = sys_open_number(p, how, &mine);
    if (own < 0) return own;
    struct Spoor *quarry;
    rights_t r;
    s64 rc = sys_resolve_kpath_for_proc(p, start_fd_raw, kpath, klen, omode_raw,
                                        &quarry, &r);
    if (rc >= 0) rc = sys_open_finish(p, quarry, r, &mine);
    return sys_open_number_end(p, &mine, own, rc);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_open_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                                   const char *kpath, u64 klen, u64 omode_raw) {
    return sys_open_kpath_how(p, start_fd_raw, kpath, klen, omode_raw, NULL);
}

// SYS_OPEN: the user-buffer front half of sys_open_kpath_for_proc. Everything
// below the copy -- base resolution, the cwd join, stalk, rights, install --
// lives in the core so the phenotype's kernel-path callers share it exactly.
// SYS_OPEN's path copy into `scratch` (SYS_OPEN_PATH_MAX + 1 bytes): -1 for an
// empty, overlong, unreadable or NUL-bearing path, else 0.
static s64 sys_copy_open_path(u64 path_va, u64 path_len_raw, char *scratch) {
    if (path_len_raw == 0)                           return -1;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -1;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -1;

    // Copy the path into kernel scratch + reject embedded NUL (truncation /
    // wire-leak vector). '/' is ALLOWED here (multi-component) — stalk
    // tokenizes it. The scratch is one byte over so the NUL terminator below
    // is always writable even at the max length.
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -1;
        if (b == '\0')                               return -1;
        scratch[i] = (char)b;
    }
    scratch[path_len_raw] = '\0';
    return 0;
}

// The same copy for the calls that answer an errno: 0 with `kpath` (SYS_OPEN_PATH_MAX
// + 1 bytes) filled and terminated.
static s64 sys_copy_kpath(u64 path_va, u64 path_len_raw, char *kpath) {
    if (path_len_raw == 0)                           return -(s64)T_E_NOENT;
    if (path_len_raw > SYS_OPEN_PATH_MAX)            return -(s64)T_E_NAMETOOLONG;
    if (!sys_validate_user_buf(path_va, path_len_raw)) return -(s64)T_E_FAULT;
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0')                               return -(s64)T_E_INVAL;
        kpath[i] = (char)b;
    }
    kpath[path_len_raw] = '\0';
    return 0;
}

static s64 sys_open_handler(u64 start_fd_raw, u64 path_va,
                            u64 path_len_raw, u64 omode_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    if (sys_copy_open_path(path_va, path_len_raw, path_scratch) != 0) return -1;
    // SYS_WALK_OPEN_OINTR did its work in native_note_class: no server, no Dev and
    // no other open sees the bit.
    return sys_open_kpath_for_proc(p, start_fd_raw, path_scratch, path_len_raw,
                                   omode_raw & ~(u64)SYS_WALK_OPEN_OINTR);
}

// =============================================================================
// SYS_WALK_CREATE — the create-then-open sibling of SYS_WALK_OPEN
// (convergence-detour FS-mutation foundation; IDENTITY-DESIGN.md §9.2).
//
// Creates the single component `name` inside the directory `parent_fd` and
// returns a NEW opened KOBJ_SPOOR fd referring to the created object (file or,
// when perm carries DMDIR, a directory). The mechanism:
//   1. resolve the parent dir Spoor (RIGHT_WRITE — create mutates the dir).
//   2. spoor_clone(parent) -> nc (shallow aux = parent's fid).
//   3. CLONE-walk nc (dev->walk with nname=0) so nc holds its OWN fid still
//      pointing at the parent dir (so create doesn't mutate the parent's fid).
//   4. nc->dev->create(nc, name, omode, perm, parent's gid) — does Tlcreate
//      (file) or Tmkdir+walk+lopen (dir) on nc's fid, leaving nc opened on the
//      new object. Returns nc on success, NULL on failure.
//   5. install nc in the handle table (R|W|TRANSFER, matching SYS_WALK_OPEN).
//
// The created object's group is the parent directory's (IDENTITY-DESIGN 3.5
// F-5), carried into the 9P gid field; its mode is the asked mode less the
// caller's umask, bounded by the parent's (9.7 M8).
// =============================================================================

// #50 (VIVARIUM.md section 6.24): the create MECHANICS, extracted from
// sys_walk_create_handler so the path-based SYS_OPEN_CREATE core and the
// phenotype shells run the SAME dev-slot checks, the SAME A-2d parent W|X
// gate, and the SAME clone-walk + dev->create + rights + install sequence as
// the fd-based syscall -- extraction, not duplication (the I-43 rule).
//
// `src` is a REF-HELD parent-directory Spoor and is CONSUMED: exactly one
// spoor_clunk runs on every path through here (mirroring the pre-extraction
// handler body, where src's borrow ended at the clone-walk). `name_scratch`
// is a validated kernel-space component (NUL-terminated, no '/', not "." /
// ".."), name_len_raw <= SYS_WALK_OPEN_NAME_MAX. `srv_post_ok`: only the
// fd-based SYS_WALK_CREATE admits the /srv service-post branch (it mints a
// KObj_Srv listener, a different handle kind); the path-based callers answer
// -T_E_OPNOTSUPP there -- a service post remains the fd-based shape.
static s64 spoor_create_install(struct Proc *p, struct Spoor *src,
                                const char *name_scratch, u64 name_len_raw,
                                u64 omode_raw, u32 perm, bool srv_post_ok,
                                const struct sys_open_finish *how);
VISIBLE_IF_KERNEL_TESTS
s64 sys_walk_create_kname_for_proc(struct Proc *p, u64 parent_fd_raw,
                                   const char *kname, u64 klen,
                                   u64 omode_raw, u64 perm_raw);

static s64 sys_mkdir_path(struct Proc *p, u64 path_va, u64 path_len_raw,
                          u64 omode_raw, u64 perm_raw);

static s64 sys_walk_create_handler(u64 parent_fd_raw, u64 name_va,
                                     u64 name_len_raw, u64 omode_raw,
                                     u64 perm_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (parent_fd_raw == SYS_NAME_IS_PATH)
        return sys_mkdir_path(p, name_va, name_len_raw, omode_raw, perm_raw);

    // Name length cap (same shape as SYS_WALK_OPEN; single-component only).
    if (name_len_raw == 0)                            return -T_E_INVAL;
    if (name_len_raw > SYS_WALK_OPEN_NAME_MAX)        return -T_E_INVAL;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -T_E_FAULT;

    // omode bit validation (reject unknown bits; forward-compat).
    if (omode_raw & ~(u64)SYS_WALK_OPEN_OMODE_VALID)  return -T_E_INVAL;

    // perm bit validation: only the low-9 mode bits + DMDIR are permitted at
    // v1.0. Any other DM* bit (DMAPPEND / DMEXCL / DMTMP / ...) -> -1, so a
    // future bit cannot be silently dropped. Also reject the full 64-bit raw
    // having bits above 32 (perm is a u32 ABI field).
    if (perm_raw & ~(u64)SYS_WALK_CREATE_PERM_VALID)  return -T_E_INVAL;

    // Copy + validate the component name (same strict shape as SYS_WALK_OPEN:
    // reject '/' '\0' "." ".."; NUL-terminate for dev9p's strlen scan).
    // #50 note: the copy moved AHEAD of the parent dev-slot checks when the
    // mechanics were extracted (they now live in spoor_create_install), so a
    // doubly-bad call (bad name AND uncreatable parent) reports the name
    // error first -- the conventional POSIX precedence.
    char name_scratch[SYS_WALK_OPEN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b;
        // #80: bad caller page -> EFAULT; forbidden component byte -> EINVAL.
        if (uaccess_load_u8(name_va + i, &b) != 0)    return -T_E_FAULT;
        if (b == '/' || b == '\0')                    return -T_E_INVAL;
        name_scratch[i] = (char)b;
    }
    if (name_len_raw == 1 && name_scratch[0] == '.')  return -T_E_INVAL;
    if (name_len_raw == 2 && name_scratch[0] == '.' &&
                              name_scratch[1] == '.') return -T_E_INVAL;
    name_scratch[name_len_raw] = '\0';

    return sys_walk_create_kname_for_proc(p, parent_fd_raw, name_scratch,
                                          name_len_raw, omode_raw, perm_raw);
}

static bool spoor_is_srv_registry(const struct Spoor *c) {
    return c->dc == 's' && c->aux && *(const u64 *)c->aux == SRV_REGISTRY_MAGIC;
}

// Inner -- testable without a live EL0 thread (a kernel name, no user buffer);
// the handler thins to the name copy + this, as sys_open_create_kpath_for_proc.
// `kname` is NUL-terminated at klen (dev9p's create scans for the NUL). The
// handler's checks repeat here so a kernel caller meets the same refusals; for
// a syscall they already passed, so the handler's precedence is unchanged.
VISIBLE_IF_KERNEL_TESTS
s64 sys_walk_create_kname_for_proc(struct Proc *p, u64 parent_fd_raw,
                                   const char *kname, u64 klen,
                                   u64 omode_raw, u64 perm_raw) {
    if (!p || !kname)                                 return -T_E_INVAL;
    if (klen == 0 || klen > SYS_WALK_OPEN_NAME_MAX)   return -T_E_INVAL;
    if (kname[klen] != '\0')                          return -T_E_INVAL;
    for (u64 i = 0; i < klen; i++)
        if (kname[i] == '/' || kname[i] == '\0')      return -T_E_INVAL;
    if (klen == 1 && kname[0] == '.')                 return -T_E_INVAL;
    if (klen == 2 && kname[0] == '.' && kname[1] == '.')
                                                      return -T_E_INVAL;
    if (omode_raw & ~(u64)SYS_WALK_OPEN_OMODE_VALID)  return -T_E_INVAL;
    if (perm_raw & ~(u64)SYS_WALK_CREATE_PERM_VALID)  return -T_E_INVAL;
    u32 perm = (u32)perm_raw;

    // Resolve the parent directory Spoor. RIGHT_WRITE is the gate: create
    // mutates the directory's contents. (SYS_WALK_OPEN uses RIGHT_READ; create
    // is the write-side op.) The FROM_ROOT sentinel walks from the caller's
    // pivoted Territory root, same as SYS_WALK_OPEN.
    struct Spoor *src;
    if (parent_fd_raw == SYS_WALK_OPEN_FROM_ROOT) {
        if (!p->territory)                            return -T_E_INVAL;
        // RW-4 SA-F1: atomic read+ref under ns_lock (closes the read-then-ref
        // UAF window vs a concurrent pivot_root).
        src = territory_root_ref(p->territory);
        if (!src)                                     return -T_E_NOENT;
    } else {
        src = sys_lookup_spoor(p, sys_hidx_arg(parent_fd_raw), RIGHT_WRITE);   // ref-held
        if (!src)                                     return -T_E_BADF;
    }

    // UM-8c F5: a union dirfd holds member[0]; a create must land in the union's
    // first MCREATE member, not member[0]. spoor_create_install CONSUMES the
    // parent ref, so swap in the MCREATE member (clunking member[0]) first.
    // A DISSOLVED union makes the handle a plain handle on member[0] (ARCH
    // 9.6.10): create there, in a fresh unopened clone.
    if (src->union_snap && src->union_snap->point) {
        int e = 0;
        struct Spoor *m0 = NULL;
        bool dissolved = stalk_union_dissolved(p, src, &m0, &e);
        struct Spoor *cm = dissolved
            ? m0
            : stalk_union_create_member(p, src->union_snap->point, &e);
        spoor_clunk(src);
        if (!cm) return e ? -(s64)e : -(s64)T_E_ACCES;
        src = cm;
    }

    // A service post answers a listener, whose number devsrv takes.
    struct sys_open_finish mine = { .fd = -1 };
    s64 own = 0;
    if (!spoor_is_srv_registry(src)) {
        own = sys_open_number(p, NULL, &mine);
        if (own < 0)                                { spoor_clunk(src); return own; }
    }
    s64 rc = spoor_create_install(p, src, kname, klen,
                                  omode_raw, perm, /*srv_post_ok=*/true, &mine);
    return sys_open_number_end(p, &mine, own, rc);
}

// DMSRVCAPE only beside DMSRVBYTE: a byte-mode attacher holds the raw
// transport, which is why the cape grants it nothing (IDENTITY-DESIGN 3.2); a
// 9P-mode opener never does. DMSRVREMOTE is a label and grants nothing, so
// either mode admits it (HAUL-DESIGN 4.8).
VISIBLE_IF_KERNEL_TESTS
bool sys_srv_post_perm_ok(u32 perm) {
    if (perm & ~(u32)SYS_WALK_CREATE_DMSRV_BITS) return false;
    return !(perm & SYS_WALK_CREATE_DMSRVCAPE) || (perm & SYS_WALK_CREATE_DMSRVBYTE);
}

static s64 spoor_create_install(struct Proc *p, struct Spoor *src,
                                const char *name_scratch, u64 name_len_raw,
                                u64 omode_raw, u32 perm, bool srv_post_ok,
                                const struct sys_open_finish *how) {
    // #80: split the flat reject, as on the open side. The .walk arm is
    // DEFENSIVE (all 18 Devs fill the slot); the .create arm is LIVE -- a Dev
    // with no create slot genuinely cannot create, and OPNOTSUPP says so.
    if (!src->dev || !src->dev->walk)   { spoor_clunk(src); return -T_E_NOTDIR; }
    if (!src->dev->create)              { spoor_clunk(src); return -T_E_OPNOTSUPP; }
    // #81: creating INTO a non-directory -- the gate #80 recorded as owed here.
    // #80 framed it as disambiguating the clone-walk NULL below; MEASURING it
    // showed that is not the reachable case. Creating into a 0644 file answered
    // -T_E_ACCES, because the W|X check below denied on the file's mode long
    // before any clone-walk was attempted. So the gate's real job is the same
    // as #79's: make the answer mode-INDEPENDENT by testing type first.
    // (Disambiguating the clone-walk NULL remains true and is now moot for the
    // common case, since a non-directory no longer reaches it.)
    if (!(src->qid.type & QTDIR))       { spoor_clunk(src); return -T_E_NOTDIR; }

    // A-2d: write + search (W|X) permission on the parent directory before
    // creating in it. Gated on perm_enforced -- LIVE for dev9p since the A-3b
    // flip (Stratum-backed trees enforce rwx); devramfs is read-only (its
    // .create stub returns NULL) so this is effectively dead there, but correct:
    // a non-system principal lacks other-w on a 0755 dir and is denied here
    // before the create attempt. fail-closed on no stat.
    //
    // A name that already exists answers EEXIST even when the caller may not
    // write the directory, as Linux's lookup-then-may_create order gives, so
    // ported code's `mkdir(p) < 0 && errno != EEXIST` sees what it tests for.
    // POSIX permits either answer; the lookup discloses only what the caller's
    // search (X) right already does, so it runs only when X is granted. The
    // probe neither follows a final symlink nor checks the child's own bits:
    // any entry by that name is "exists", as for Linux's exclusive lookup.
    //
    // M7 (IDENTITY-DESIGN 9.7): the server stamps a create with its session's
    // credential, never the caller's, so a create through a 9P session is
    // admitted only to a principal at one of the session's two ends. The
    // refusal joins the W|X one -- an existing name keeps its EEXIST answer --
    // and is decided even where the Dev does not enforce rwx, and whatever the
    // caller's DAC override: perm_check answers for the mode bits, not for whom
    // the server will name as the creator.
    bool admitted = dev9p_create_admits(src, __atomic_load_n(&p->principal_id,
                                                             __ATOMIC_ACQUIRE));
    // The parent's stat also bounds the new mode below (M8), wherever the Dev
    // enforces rwx, and names the new object's group (F-5) on every Dev.
    struct t_stat parent_st;
    bool have_parent_st = false;
    const struct t_stat *bound_by = NULL;
    if (src->dev->perm_enforced || !admitted) {
        if (spoor_stat_native(src, &parent_st) != 0)          { spoor_clunk(src); return -T_E_IO; }
        have_parent_st = true;
        if (src->dev->perm_enforced) bound_by = &parent_st;
        if (!admitted || perm_check(p, &parent_st, PERM_W | PERM_X) != 0) {
            s64 deny = -T_E_ACCES;
            if (perm_check(p, &parent_st, PERM_X) == 0) {
                // width: both callers refused a name past SYS_WALK_OPEN_NAME_MAX
                int hc = stalk_union_has_child(p, src, name_scratch, (u32)name_len_raw);
                if (hc > 0)      deny = -T_E_EXIST;
                else if (hc < 0) deny = hc;     // the probe was ended, or not made
            }
            spoor_clunk(src);
            return deny;
        }
    }

    // stalk-3b (STALK-DESIGN.md §5.3 / D2): a CREATE against a /srv directory
    // (a devsrv root Spoor: dc='s', aux = a SrvRegistry) is a service POST, not
    // a file create. It mints a KObj_Srv LISTENER -- a different handle kind
    // than the KOBJ_SPOOR the generic create path installs over the returned
    // Spoor -- so it cannot ride that path; branch here and return the listener
    // hidx directly. perm selects the transport: DMSRVBYTE -> byte-mode, else
    // 9P-mode; DMSRVBULK selects the ring class, DMSRVCAPE the identity cape and
    // DMSRVREMOTE the remote declaration. No other perm bit is meaningful for a
    // service post.
    if (spoor_is_srv_registry(src)) {
        // #50: only the fd-based SYS_WALK_CREATE may post a service. A
        // path-based create whose parent resolved to a /srv registry answers
        // OPNOTSUPP loudly -- the KObj_Srv listener is a different handle
        // kind than the KOBJ_SPOOR contract the path callers install over.
        if (!srv_post_ok)                               { spoor_clunk(src); return -T_E_OPNOTSUPP; }
        if (!sys_srv_post_perm_ok(perm))                { spoor_clunk(src); return -T_E_INVAL; }
        enum srv_mode mode = (perm & SYS_WALK_CREATE_DMSRVBYTE)
                                 ? SRV_MODE_BYTE : SRV_MODE_9P;
        bool bulk = (perm & SYS_WALK_CREATE_DMSRVBULK) != 0;   // CF-3 B ring class
        bool cape = (perm & SYS_WALK_CREATE_DMSRVCAPE) != 0;
        bool remote = (perm & SYS_WALK_CREATE_DMSRVREMOTE) != 0;
        // #844: devsrv_post_listener mints a registry-lifetime KObj_Srv (not
        // tied to src); release the src borrow after it returns.
        s64 lh = (s64)devsrv_post_listener(p, src, name_scratch,
                                           (size_t)name_len_raw, mode, bulk, cape,
                                           remote);
        spoor_clunk(src);
        return lh;
    }

    // DMSRVBYTE / DMSRVBULK / DMSRVCAPE / DMSRVREMOTE are meaningful ONLY for
    // the /srv service post above. On a regular create they must not reach a Dev's
    // create perm (e.g. a dev9p Tlcreate), where the high bits would corrupt
    // the wire perm -- reject them.
    if (perm & SYS_WALK_CREATE_DMSRV_BITS)              { spoor_clunk(src); return -T_E_INVAL; }

    // F-5 (IDENTITY-DESIGN 3.5): the new object's group is the parent
    // directory's, as Plan 9's open(5) and BSD stamp it, never the creator's
    // primary group. The server stamps the gid it is sent, so the kernel sends
    // the parent's -- here and in Loom's create ops (loom_dir_mutation_gate).
    // A Dev that does not enforce rwx took no stat above, so it is taken here,
    // and a create whose parent cannot be stat'd is refused, as on the Devs
    // that do. A parent whose stat names no group (GID_INVALID: the server left
    // it out) passes none on. On a caped session dev9p_create sends P9_NOGID
    // whatever this names.
    if (!have_parent_st && spoor_stat_native(src, &parent_st) != 0) {
        spoor_clunk(src);
        return -T_E_IO;
    }

    // M8 (IDENTITY-DESIGN 9.7): the creator's umask, then the parent
    // directory's bound (Plan 9 open(5)). The server applies neither --
    // Stratum stamps mode & 07777, the 9P2000.L convention in which the client
    // masks -- so the kernel must: here, and in Loom's MKDIR and MKNOD
    // (loom_dir_mutation_gate), the one other door to a create. Without bound_by
    // (a Dev that does not enforce rwx, where a mode carries no authority)
    // only the umask applies.
    perm = (perm & ~0777u) |
           perm_create_mode(perm, (perm & SYS_WALK_CREATE_DMDIR) != 0,
                            proc_umask(p), bound_by);

    // Clone the parent, then CLONE-walk so nc carries its own fid at the
    // parent dir (a 0-component walk). create then mutates nc's fid into the
    // new object without touching the parent's fid.
    //
    // Cross-Dev clone-walk safety (this is the first userspace path to call a
    // Dev walk with nname==0; SYS_WALK_OPEN always passes nname>=1). Three
    // safe shapes (F1 audit -- devramfs is in the SECOND bucket, not the
    // reject bucket):
    //   (a) leaf Devs (cons/null/zero/full/random/pipe/notes/none) return NULL
    //       -> the walk-fail path below.
    //   (b) Devs that REUSE nc on a clone (devcap/devsrv/devramfs/devproc/
    //       devctl return w->spoor == nc, nqid==0) -> the create call proceeds
    //       but their create stub returns NULL, and their clone carries
    //       aux==NULL (or a no-op close), so the eventual spoor_clunk(nc) is
    //       harmless.
    //   (c) a Dev that ignores nc and clones internally returns w->spoor != nc
    //       -> the reject path below (which clunks the leaked clone, F2).
    // Only dev9p replaces nc->aux with a real fresh fid -- the only Dev whose
    // create actually creates at v1.0.
    struct Spoor *nc = spoor_clone(src);
    if (!nc)                                          { spoor_clunk(src); return -T_E_NOMEM; }

    int why = 0;
    struct Walkqid *w = dev_walk(src, nc, NULL, 0, &why);
    // #844: src's last use is the clone-walk above; release the borrow now.
    // nc carries its own ref through create + the rest of the handler.
    spoor_clunk(src);
    if (!w) {
        // Clone-walk failed; nc->aux is still the shallow copy of src->aux
        // (dev9p_walk replaces aux only on success). Detach + unref without
        // running close (close would clunk src's fid through the shared aux).
        nc->aux = NULL;
        spoor_unref(nc);
        // #80: this arm is genuinely ambiguous -- a leaf Dev (cons/null/zero,
        // per shape (a) above) answers NULL because it is not a directory,
        // while dev9p can answer NULL on fid-pool exhaustion. EIO is the honest
        // choice; reporting ENOTDIR would be a lie in the second case. Making
        // the not-a-directory half precise wants a qid.type gate on the parent
        // -- the single-hop twin of the #79 stalk gate -- which is a resolution
        // change, not an errno one, and is tracked with #81 rather than
        // smuggled into this rollout. A Dev that knows why says so (ER-2).
        return -(s64)(why ? why : T_E_IO);
    }
    // Defense-in-depth: the reuse-nc contract (same rationale as
    // SYS_WALK_OPEN's F4 close). A clone-walk returns nqid==0, so we do NOT
    // apply the nqid==1 partial-walk check here.
    if (w->spoor != nc) {
        // F2 audit: a Dev that returned its OWN fresh Spoor (ref=1) instead of
        // reusing nc -- clunk it so it doesn't leak. (Unreachable today: every
        // Dev reuses nc, devproc and devctl included; correct for one that
        // does not.)
        if (w->spoor) spoor_clunk(w->spoor);
        walkqid_free(w);
        nc->aux = NULL;
        spoor_unref(nc);
        return -T_E_IO;      // #80: Dev broke the reuse-nc contract
    }
    walkqid_free(w);

    // Create + open the new object. dev->create returns nc (opened) on
    // success or NULL on failure; on NULL nc still owns its walked fid, so
    // spoor_clunk runs dev->close -> clunks it.
    // D-1: strip the resolution flag (vacuous for create -- a created child is
    // never a symlink -- but it must not reach a Dev or be stored in Spoor.mode).
    // width: both callers refused omode bits outside the valid set
    u32 omode_dev = (u32)(omode_raw & ~(u64)SYS_WALK_OPEN_NOFOLLOW);
    struct Spoor *opened = nc->dev->create(nc, name_scratch, (int)omode_dev,
                                            perm, parent_st.gid);
    if (!opened) {
        // #99 (#102 errno-loss): propagate the real create errno the Dev
        // recorded (dev9p maps its Tlcreate/Tmkdir Rlerror -- e.g. -EEXIST on a
        // racing/duplicate create -- into a passthrough-range errno). Without
        // this the bare -1 reaches EL0 as a blanket EPERM (go's native seam) or
        // EIO (pouch), so os.OpenFile(O_CREATE) could not distinguish
        // "already exists" from a real failure and fall back to opening it.
        // Self-gating: dev9p_create_errno returns -1 for a non-dev9p Spoor or an
        // unrecorded/out-of-range value, preserving the prior behavior there.
        s64 cerr = dev9p_create_errno(nc);
        spoor_clunk(nc);
        return cerr;
    }
    // #66 audit F5: the generic create path installs `nc` (handle_alloc below), so
    // it relies on create returning nc opened in place. dev9p does; devramfs's
    // create stub returns NULL (handled above); the /srv post branched earlier.
    // A FUTURE Dev whose create returns a DIFFERENT Spoor (the devsrv-open
    // precedent shows the shape exists) would leak `opened` + install the wrong
    // node -- the exact open-side asymmetry that produced #957-F1. Reject it (the
    // generic path cannot correctly adopt a non-nc create result). Unreachable at
    // v1.0; defensive symmetry with the open arm.
    if (opened != nc) {
        spoor_clunk(opened);
        spoor_clunk(nc);
        return -T_E_IO;      // #80: Dev broke the reuse-nc contract
    }

    // #66: append the created name to nc's namespace name. nc SHARES src's Path
    // (the clone-walk does not extend it -- nname==0); spoor_path_extend reads
    // that shared (parent) Path and installs the extended one. Non-load-bearing
    // (I-33). create returns nc opened in place (opened == nc), the Spoor
    // installed below.
    spoor_path_extend(nc, name_scratch, name_len_raw);

    // A-3 audit F1 (the create leg, closed in lockstep with the SYS_WALK_OPEN
    // leg): derive the handle rights from omode (rights_for_omode) so the
    // capability axis cannot exceed the access. A freshly-created file is
    // normally OWRITE/ORDWR -> RIGHT_WRITE; readers re-open OREAD. The mkdir
    // path (mkdir_or_open) creates with OREAD then CLOSES the handle and walks
    // T_OPATH for the navigation base, so the OREAD->RIGHT_READ create handle
    // is never used as a create base. Normally-opened -> RIGHT_TRANSFER.
    // width: both callers refused omode bits outside the valid set
    rights_t r = rights_for_omode((u32)omode_raw) | RIGHT_TRANSFER;
    return sys_open_finish(p, nc, r, how);
}

// =============================================================================
// SYS_OPEN_CREATE — the path-based open-or-create (#50; VIVARIUM.md section
// 6.24; scripture b417b307). Plan 9's create(2) restored on the stalk
// resolver: the parent PREFIX resolves through stalk (I-28 containment,
// symlink expansion, mount-cross — inherited whole), the LEAF is classified
// lexically (the split classifies, never resolves — the libthyla #87 rows),
// and the create mechanics are spoor_create_install — byte-for-byte the code
// the fd-based SYS_WALK_CREATE runs.
// =============================================================================

// The lexical last-component split (#50; the libthyla #87 rows brought
// kernel-side: the split CLASSIFIES, it never resolves). Strips the trailing
// separator run (*trailing_out reports it -- POSIX 4.13, the path asserts a
// directory), locates the final component, classifies the dot/root shapes so
// each caller applies its OWN POSIX row (EISDIR / EEXIST / EINVAL differ per
// operation). Pure: no resolution, no allocation, no Proc.
enum kpath_leaf_class {
    KPATH_LEAF_NAME,     // an ordinary final component [leaf_start, leaf_len)
    KPATH_LEAF_DOT,      // "."
    KPATH_LEAF_DOTDOT,   // ".."
    KPATH_LEAF_ROOT,     // all separators (or empty): the path names the root
};
static enum kpath_leaf_class kpath_split_leaf(const char *rpath, u64 rlen,
                                              u64 *leaf_start_out,
                                              u64 *leaf_len_out,
                                              bool *trailing_out) {
    u64 body = rlen;
    while (body > 0 && rpath[body - 1] == '/') body--;
    *trailing_out = (body != rlen);
    if (body == 0) { *leaf_start_out = 0; *leaf_len_out = 0; return KPATH_LEAF_ROOT; }

    u64 leaf_start = body;
    while (leaf_start > 0 && rpath[leaf_start - 1] != '/') leaf_start--;
    u64 leaf_len = body - leaf_start;
    *leaf_start_out = leaf_start;
    *leaf_len_out   = leaf_len;
    if (leaf_len == 1 && rpath[leaf_start] == '.')      return KPATH_LEAF_DOT;
    if (leaf_len == 2 && rpath[leaf_start] == '.' &&
                          rpath[leaf_start + 1] == '.') return KPATH_LEAF_DOTDOT;
    return KPATH_LEAF_NAME;
}

// Resolve the PARENT of a split path: stalk the prefix walk-only from
// `start` (BORROWED -- stalk never refs/clunks it). Per-component X-search,
// I-28 containment, symlink expansion, and the #82 ENOTDIR gate for
// non-directory prefix components are all stalk's -- no new resolution
// mechanism exists here. A bare leaf (empty prefix -- an explicit start fd
// with "f") resolves its parent as ".", which runs stalk's #81 dot gate: the
// base must BE a directory, so a file base answers ENOTDIR instead of
// skipping the check via a special case. Returns a REF-HELD parent Spoor or
// NULL with *err_out set.
static struct Spoor *sys_stalk_parent(struct Proc *p, struct Spoor *start,
                                      const char *rpath, u64 prefix_len,
                                      int amode, int *err_out) {
    const char *pp = (prefix_len == 0) ? "." : rpath;
    u64 pl         = (prefix_len == 0) ? 1   : prefix_len;
    int serr = T_E_NOENT;
    // `amode` selects the union final-quarry rule: STALK_CREATE (a create parent
    // -- a union crosses to its first MCREATE member, ARCH 9.5) or STALK_REMOVE
    // (an unlink / rmdir / rename-source parent -- a union stays UNCROSSED so the
    // caller selects the member that HOLDS the leaf, UM-7 F3). A non-union parent
    // resolves identically to a walk under either.
    struct Spoor *parent = stalk_err(p, start, pp, pl, amode, 0, &serr);
    if (!parent) { *err_out = serr; return NULL; }
    return parent;
}

// One create attempt: resolve the parent (sys_stalk_parent), then run the
// shared mechanics on it. `start` is BORROWED; the parent ref is CONSUMED by
// spoor_create_install.
//
// Authority envelope (the audit question, answered up front): an explicit
// `start` handle is gated RIGHT_READ — a NAVIGATION base — and the resolved
// parent has no handle to gate. That matches SYS_OPEN's established
// envelope, where an R-only base already walks arbitrarily deep and OPENS
// FOR WRITING below itself (rights_for_omode mints the W handle); the
// write-side creation gates are the per-component X-search plus
// spoor_create_install's A-2d W|X identity check on the parent — the same
// two gates the two-step SYS_OPEN(OPATH) + SYS_WALK_CREATE composition ends
// at. The fd-based SYS_WALK_CREATE's RIGHT_WRITE gate is the stricter
// direct-use rule for handles PRESENTED as the parent; it is not part of the
// walk envelope.
static s64 open_create_try_create(struct Proc *p, struct Spoor *start,
                                  const char *rpath, u64 prefix_len,
                                  const char *leaf, u64 leaf_len,
                                  u64 omode_raw, u32 perm,
                                  const struct sys_open_finish *how) {
    int serr = 0;
    struct Spoor *parent = sys_stalk_parent(p, start, rpath, prefix_len,
                                            STALK_CREATE, &serr);
    if (!parent) return -(s64)serr;

    return spoor_create_install(p, parent, leaf, leaf_len, omode_raw, perm,
                                /*srv_post_ok=*/false, how);
}

// Inner — testable without a live EL0 thread (kernel path, no user buffer);
// the handler thins to the path copy + this (the sys_wstat_for_proc pattern).
static s64 sys_open_create_kpath_how(struct Proc *p, u64 start_fd_raw,
                                     const char *kpath, u64 klen,
                                     u64 omode_raw, u64 perm_raw,
                                     const struct sys_open_finish *how);

VISIBLE_IF_KERNEL_TESTS
s64 sys_open_create_kpath_for_proc(struct Proc *p, u64 start_fd_raw,
                                   const char *kpath, u64 klen,
                                   u64 omode_raw, u64 perm_raw) {
    return sys_open_create_kpath_how(p, start_fd_raw, kpath, klen, omode_raw,
                                     perm_raw, NULL);
}

static s64 sys_open_create_from(struct Proc *p, struct Spoor *start, u64 start_fd_raw,
                                const char *kpath, u64 klen, u64 omode_raw, u64 perm_raw,
                                const struct sys_open_finish *how);

static s64 sys_open_create_kpath_how(struct Proc *p, u64 start_fd_raw,
                                     const char *kpath, u64 klen,
                                     u64 omode_raw, u64 perm_raw,
                                     const struct sys_open_finish *how) {
    if (!p || !kpath)                                   return -T_E_INVAL;
    if (klen == 0)                                      return -(s64)T_E_NOENT;
    if (klen > SYS_OPEN_PATH_MAX)                       return -(s64)T_E_NAMETOOLONG;
    if (omode_raw & ~(u64)SYS_OPEN_CREATE_OMODE_VALID)  return -T_E_INVAL;
    if (perm_raw & ~(u64)SYS_WALK_CREATE_PERM_VALID)    return -T_E_INVAL;
    // The DMSRV* service-post bits are the fd-based SYS_WALK_CREATE's shape
    // only (spoor_create_install re-refuses the /srv-registry parent too;
    // this is the cheap loud reject before any resolution).
    if (perm_raw & SYS_WALK_CREATE_DMSRV_BITS)          return -T_E_INVAL;

    // Resolve the navigation base exactly as SYS_OPEN's core does (FROM_ROOT
    // -> pivoted-root ref under ns_lock; else a KOBJ_SPOOR RIGHT_READ base --
    // see open_create_try_create's envelope note for why READ is the gate).
    // It comes before the path is looked at: a base that is no directory is
    // ENOTDIR whatever the path says.
    struct Spoor *start;
    if (start_fd_raw == SYS_WALK_OPEN_FROM_ROOT) {
        if (!p->territory)                          return -T_E_INVAL;
        start = territory_root_ref(p->territory);
        if (!start)                                 return -T_E_NOENT;
    } else {
        start = sys_lookup_spoor(p, sys_hidx_arg(start_fd_raw), RIGHT_READ);
        if (!start)                                 return -T_E_BADF;
        if (!(start->qid.type & QTDIR)) { spoor_clunk(start); return -T_E_NOTDIR; }
    }
    s64 rc = sys_open_create_from(p, start, start_fd_raw, kpath, klen, omode_raw, perm_raw, how);
    spoor_clunk(start);
    return rc;
}

// What a create makes of its path. Not on the stack: the caller's own copy lies there
// already, with a resolution under both.
struct create_path {
    char joined[SYS_OPEN_PATH_MAX + 1];
    char leaf[SYS_WALK_OPEN_NAME_MAX + 1];
};

static s64 sys_open_create_names(struct Proc *p, struct Spoor *start, u64 start_fd_raw,
                                 const char *kpath, u64 klen, u64 omode_raw, u64 perm_raw,
                                 const struct sys_open_finish *how, struct create_path *own_path);

// The rest, from a base the caller holds.
static s64 sys_open_create_from(struct Proc *p, struct Spoor *start, u64 start_fd_raw,
                                const char *kpath, u64 klen, u64 omode_raw, u64 perm_raw,
                                const struct sys_open_finish *how) {
    struct create_path *own_path = proc_stage_alloc(p, sizeof(*own_path));
    if (!own_path)                                  return -(s64)T_E_NOMEM;
    s64 rc = sys_open_create_names(p, start, start_fd_raw, kpath, klen, omode_raw, perm_raw,
                                   how, own_path);
    proc_stage_free(p, own_path, sizeof(*own_path));
    return rc;
}

static s64 sys_open_create_names(struct Proc *p, struct Spoor *start, u64 start_fd_raw,
                                 const char *kpath, u64 klen, u64 omode_raw, u64 perm_raw,
                                 const struct sys_open_finish *how, struct create_path *own_path) {
    // width: sys_open_create_kpath_how refused every bit outside the valid set
    u32  perm  = (u32)perm_raw;
    bool excl  = (omode_raw & SYS_WALK_OPEN_OEXCL) != 0;
    bool isdir = (perm & SYS_WALK_CREATE_DMDIR) != 0;

    // ONE cwd read for both legs: join here, so every open attempt and the
    // parent resolve see the same base. The joined path is absolute, so the
    // open leg's own join no-ops — a concurrent chdir between the bounded
    // retries CANNOT re-aim them (the cwd is pinned at this first join).
    const char *rpath;
    u64 rlen;
    if (sys_join_cwd_if_relative(p, start_fd_raw, kpath, klen, own_path->joined,
                                 sizeof(own_path->joined), &rpath, &rlen) != 0)
        return -(s64)T_E_NAMETOOLONG;

    // Classify the leaf LEXICALLY (kpath_split_leaf). The create rows:
    // - root / "." / ".." leaves name an existing directory by definition —
    //   mkdir answers EEXIST (the Linux row), a FILE create answers EISDIR
    //   (Linux open_last_lookups: O_CREAT with a non-NORM last component).
    // - a trailing separator run asserts a directory (POSIX 4.13): EISDIR
    //   for a FILE create existing-or-not; for DMDIR it is consistent and
    //   simply strips — mkdir("d/") is legal everywhere.
    // The parent answers first, as on Linux: mkdir("nosuch/.") is ENOENT.
    u64 leaf_start, leaf_len;
    bool trailing;
    enum kpath_leaf_class lc = kpath_split_leaf(rpath, rlen,
                                                &leaf_start, &leaf_len,
                                                &trailing);
    s64 leaf_err = 0;
    if (lc != KPATH_LEAF_NAME || (trailing && !isdir))
        leaf_err = isdir ? -T_E_EXIST : -T_E_ISDIR;
    else if (leaf_len > SYS_WALK_OPEN_NAME_MAX)
        leaf_err = -(s64)T_E_NAMETOOLONG;

    // NUL-terminated leaf copy (dev->create scans by strlen).
    char *leaf_scratch = own_path->leaf;
    if (leaf_err != 0) leaf_len = 0;
    for (u64 i = 0; i < leaf_len; i++) leaf_scratch[i] = rpath[leaf_start + i];
    leaf_scratch[leaf_len] = '\0';

    if (leaf_err != 0) {
        int serr = 0;
        struct Spoor *parent = sys_stalk_parent(p, start, rpath, leaf_start,
                                                STALK_WALK, &serr);
        if (!parent)                                return -(s64)serr;
        spoor_clunk(parent);
        return leaf_err;
    }

    struct sys_open_finish mine;
    s64 own = sys_open_number(p, how, &mine);
    if (own < 0)                                    return own;

    if (excl || isdir) {
        // Exclusive create (and mkdir, which IS the exclusive arm with
        // DMDIR): ONE create attempt, atomic at the server. EEXIST is the
        // honest answer — the lockfile primitive. OTRUNC is meaningless on a
        // fresh object and OEXCL is not a Plan 9 dev bit; both stripped.
        s64 made = open_create_try_create(p, start, rpath, leaf_start,
                                          leaf_scratch, leaf_len,
                                          omode_raw & ~(u64)(SYS_WALK_OPEN_OEXCL |
                                                             SYS_WALK_OPEN_OTRUNC),
                                          perm, &mine);
        return sys_open_number_end(p, &mine, own, made);
    }

    // Plain create: open-first (the common existing-file case pays one RPC;
    // OTRUNC applies on THIS leg), create on NOENT, retry the open when the
    // create loses an exists-race. Bounded at 2 rounds, then the last real
    // error — the Plan 9 namec(Acreate) / Linux v9fs idiom.
    s64 rc;
    for (int attempt = 0; ; attempt++) {
        rc = sys_open_kpath_how(p, start_fd_raw, rpath, rlen,
                                omode_raw & ~(u64)SYS_WALK_OPEN_OEXCL, &mine);
        if (rc >= 0 || rc != -(s64)T_E_NOENT) break;

        rc = open_create_try_create(p, start, rpath, leaf_start,
                                    leaf_scratch, leaf_len,
                                    omode_raw & ~(u64)(SYS_WALK_OPEN_OEXCL |
                                                       SYS_WALK_OPEN_OTRUNC),
                                    perm, &mine);
        if (rc >= 0 || rc != -(s64)T_E_EXIST) break;
        // Twice "not there" from the open and "exists" from the create: the
        // name is a link to nothing (a create never follows one). A plain
        // O_CREAT never answers EEXIST, so the answer is the open's.
        if (attempt >= 1) { rc = -(s64)T_E_NOENT; break; }
    }
    return sys_open_number_end(p, &mine, own, rc);
}

static s64 sys_open_create_handler(u64 start_fd_raw, u64 path_va,
                                   u64 path_len_raw, u64 omode_raw,
                                   u64 perm_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    s64 c = sys_copy_kpath(path_va, path_len_raw, path_scratch);
    if (c != 0)                                      return c;

    return sys_open_create_kpath_for_proc(p, start_fd_raw, path_scratch,
                                          path_len_raw, omode_raw, perm_raw);
}

// mkdir by a whole path: SYS_WALK_CREATE's SYS_NAME_IS_PATH form and the
// phenotype's mkdirat (IDENTITY-DESIGN 9.3.1). The create keeps its Spoor instead
// of installing one, so a caller with no free handle can still make a directory,
// and no number is published that a peer thread could reuse before it is closed.
VISIBLE_IF_KERNEL_TESTS
s64 sys_mkdir_kpath_for_proc(struct Proc *p, const char *kpath, u64 klen,
                             u64 perm_raw) {
    if (!(perm_raw & SYS_WALK_CREATE_DMDIR))         return -T_E_INVAL;
    struct Spoor *made = NULL;
    const struct sys_open_finish how = { .keep = &made };
    s64 rc = sys_open_create_kpath_how(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen,
                                       0 /*OREAD*/, perm_raw, &how);
    if (rc < 0)                                      return rc;
    spoor_clunk(made);
    return 0;
}

// Out of line, as every whole-path front here: its buffer must not join the frame
// of a dispatcher that calls it.
__attribute__((noinline))
static s64 sys_mkdir_path(struct Proc *p, u64 path_va, u64 path_len_raw,
                          u64 omode_raw, u64 perm_raw) {
    if (omode_raw != 0)                              return -T_E_INVAL;
    char kpath[SYS_OPEN_PATH_MAX + 1];
    s64 c = sys_copy_kpath(path_va, path_len_raw, kpath);
    if (c != 0)                                      return c;
    return sys_mkdir_kpath_for_proc(p, kpath, path_len_raw, perm_raw);
}

// =============================================================================
// SYS_FSYNC — durability barrier (FS-mutation foundation; IDENTITY-DESIGN.md
// §9.2). Either right, as POSIX fsync works on a descriptor opened only for
// reading -- a directory's included, which is how a rename becomes durable
// (vote M22); neither -> -T_E_BADF. A navigation (T_OPATH) handle syncs too,
// where Linux's O_PATH answers EBADF (vote M22a): corvus's rename-swap barrier
// syncs its directories through one, and a sync moves no bytes across the
// handle, the only thing #81's CWALKONLY gate refuses it. A Dev with a NULL
// .fsync slot -> -T_E_OPNOTSUPP.
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
s64 sys_fsync_for_proc(struct Proc *p, hidx_t h, u64 datasync_raw) {
    // #844: c is REF-HELD (borrow); spoor_clunk on every exit (fsync may block).
    // Errno rollout (the getdents64/fsync chunk): the two rejects flattened to
    // -1 until the phenotype rows arrived, and a bare -1 crossing the viv
    // boundary reads as Linux EPERM -- the wrong claim twice over. BADF for a
    // missing/underqualified handle; OPNOTSUPP for a Dev with no .fsync slot.
    struct Spoor *c = sys_lookup_spoor_any(p, h, RIGHT_READ | RIGHT_WRITE);
    if (!c)                                          return -T_E_BADF;
    if (!c->dev || !c->dev->fsync)                 { spoor_clunk(c); return -T_E_OPNOTSUPP; }

    // Normalize datasync to 0/1 (any non-zero is "data only").
    u32 datasync = (datasync_raw != 0) ? 1u : 0u;
    int rc = c->dev->fsync(c, datasync);
    spoor_clunk(c);
    // Area-F errno rollout: propagate the Dev's real -errno (dev9p returns
    // -(T_E_*)); a legacy Dev's bare -1 stays the generic sentinel.
    return (s64)rc;
}

static s64 sys_fsync_handler(u64 fd_raw, u64 datasync_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    return sys_fsync_for_proc(p, sys_hidx_arg(fd_raw), datasync_raw);
}

// =============================================================================
// SYS_READDIR — directory enumeration (FS-mutation foundation; §9.2).
// RIGHT_READ on a directory Spoor. Returns the next run of 9P2000.L dirents
// into the user buffer, advancing the Spoor's offset to the last entry's
// Treaddir cookie. 0 bytes == end-of-directory. NULL .readdir slot -> -1.
//
// 9P2000.L dirent layout (per entry): qid(13) + offset(8 LE) + type(1) +
// name_len(2 LE) + name(name_len). The Treaddir "offset" is a RESUME COOKIE
// (the offset field of the last returned entry), NOT a byte position -- so the
// handler parses the returned run for the last entry's cookie and stores THAT
// in c->offset for the next call (mirrors Linux v9fs).
// =============================================================================

// union_readdir_run (UM) -- readdir of a UNION directory (c->union_snap set):
// merge every grafted member's entries into a single stream, DEDUPED by name
// first-member-wins (matching the walk's first-hit; specs/territory.tla
// ReaddirDedupFirstWins). The output is well-formed 9P2000.L dirents whose
// 8-byte offset field is a 1-based ORDINAL into the merged-dedup sequence, so
// the caller's cursor-parse + #955 bound + both copy-out paths treat it
// identically to a single-Dev batch.
//
// CURSOR (load-bearing): `in_ordinal` is c->offset -- the count of merged
// entries already delivered. The sequence is DETERMINISTIC (member declared
// order, then each member's stable readdir order, then deterministic relookup
// dedup), so the run re-drives from the start each call, SKIPS the first
// `in_ordinal` kept entries, and emits the next batch (each with cookie
// idx+1). This composes with the F3 property: the cursor advances only when a
// handler commits the last EMITTED entry's ordinal AFTER its copy-out, so a
// partial fit / faulted copy re-fetches, never skips. O(dir) per page; unions
// are small. Cross-page snapshot-inconsistency under concurrent modification is
// the standard POSIX readdir posture.
//
// A member that fails to cross (a HOLE), is not a directory, or lacks a
// .readdir slot is SKIPPED (Plan 9 union skip semantics), never a hard failure
// of the whole listing. A shortage of the caller's (stalk_shortage) is no hole: the
// listing ends there, since a dedup probe that is not made moves every later ordinal by
// one and the next page would pass over a name. `out` is filled with whole dirents up to
// `want`; the return is the byte count (> 0), 0 at end-of-directory, or the reason it
// ended with nothing.
enum { UNION_RD_TMP = 2048 };   // per-member read batch (off-stack)

// `p` is the resolving Proc (its Territory holds the union's mount table);
// spoor_readdir_run passes current_thread()->proc. Visible to the tests so the merge /
// dedup / ordinal-pagination logic is unit-testable with a Proc + a mounted
// union of readdir-capable Devs (kernel/test/test_stalk.c).
VISIBLE_IF_KERNEL_TESTS
s64 union_readdir_run(struct Proc *p, struct Spoor *c, u8 *out, long want,
                      u64 in_ordinal) {
    if (!p || !c->union_snap)                        return -T_E_IO;
    // The members are the OPENED list captured at STALK_OPEN (UM-8 F1/F4/F7): each is
    // already OREAD -- dev9p readdir issues Treaddir on the fid, which Stratum's
    // h_readdir accepts only for an opened fid -- and the set is immutable (a stable
    // listing). So this runs no re-cross and no per-member ref work. It holds the list
    // itself, for a peer thread may close the last descriptor meanwhile; when that came
    // first, there is no descriptor to list.
    struct union_list *list = union_list_ref(c);
    if (!list)                                       return -T_E_BADF;
    const struct union_member *members = list->m;
    int                  nmembers = list->n;

    // It holds them for its own time, asleep on a member's server, and no table pays once
    // the last descriptor has closed: its call does (I-32).
    const u32 pages = c->union_snap->pages;
    const bool counted = proc_call_charge(p, pages);
    u8 *tmp = counted ? proc_stage_alloc(p, UNION_RD_TMP) : NULL;
    if (!tmp) {
        union_list_unref(list);
        if (counted) proc_call_uncharge(p, pages);
        return -T_E_NOMEM;
    }

    u64  idx    = 0;      // 0-based index into the merged-dedup sequence
    long outlen = 0;      // bytes written to `out`
    bool full   = false;
    // A caught note, a death or a shortage ended a member's read or a dedup probe: no
    // later member is read (ARCH 8.8.3), and what was emitted is the merged sequence's
    // own prefix.
    s64  ended  = 0;

    for (int k = 0; k < nmembers && !full && !ended; k++) {
        struct Spoor *m = members[k].opened;   // the OREAD fid -- readdir
        if (!m)                               continue;   // (snapshot stores no NULLs; defensive)
        if (!(m->qid.type & QTDIR))           continue;   // non-directory member
        if (!m->dev || !m->dev->readdir)      continue;   // no readdir slot

        s64 moff = 0;
        for (;;) {
            long got = m->dev->readdir(m, tmp, UNION_RD_TMP, moff);
            if (got <= 0) {                                // member EOD / error
                if (got < 0 && stalk_call_ended())                 ended = -T_E_INTR;
                else if (stalk_shortage(stalk_err_code((int)got))) ended = got;
                break;
            }
            long pos = 0;
            bool advanced = false;
            while (pos + 24 <= got && !full) {
                u64 cookie = 0;
                for (int i = 0; i < 8; i++)
                    cookie |= (u64)tmp[pos + 13 + i] << (8 * i);
                u32  nlen  = (u32)tmp[pos + 22] | ((u32)tmp[pos + 23] << 8);
                long entry = 24 + (long)nlen;
                if (pos + entry > got)         break;       // truncated trailing entry
                const char *nm = (const char *)&tmp[pos + 24];

                // DEDUP first-member-wins: drop a member[k>0] entry whose name an
                // earlier member already provides. Relookup (no seen-set state):
                // deterministic, so re-drive resumes at the same idx.
                int dup = 0;
                for (int j = 0; j < k && dup == 0; j++) {
                    // R2-F1: dedup Twalks the UNOPENED clone -- a 9P server
                    // rejects a Twalk from the opened readdir fid.
                    struct Spoor *mj = members[j].walkable;
                    if (mj && (mj->qid.type & QTDIR))
                        dup = stalk_union_has_child(p, mj, nm, nlen);
                }
                if (dup < 0) { ended = dup; break; }

                if (!dup) {
                    if (idx >= in_ordinal) {
                        if (outlen + entry > want) {
                            full = true;                    // re-fetched next call
                        } else {
                            for (long b = 0; b < entry; b++)
                                out[outlen + b] = tmp[pos + b];
                            u64 ord = idx + 1;              // 1-based ordinal cookie
                            for (int i = 0; i < 8; i++)
                                out[outlen + 13 + i] = (u8)(ord >> (8 * i));
                            outlen += entry;
                        }
                    }
                    idx++;
                }
                moff = (s64)cookie;      // advance THIS member's own cursor
                advanced = true;
                pos += entry;
            }
            if (full || ended || !advanced)   break;
        }
    }

    proc_stage_free(p, tmp, UNION_RD_TMP);
    union_list_unref(list);
    proc_call_uncharge(p, pages);
    // `full` with nothing emitted means the FIRST eligible entry did not fit in
    // `want` -- report EINVAL ("buffer can't hold one record", the getdents64
    // stance) rather than 0, which a paginating reader would read as EOD and
    // silently truncate the listing. Unreachable at want >= 2048 (a dirent is
    // <= 24 + 255); the guard bounds a pathological tiny buffer.
    if (full && outlen == 0)                         return -T_E_INVAL;
    if (ended && outlen == 0)                        return ended;
    return (s64)outlen;   // 0 => nothing at/after in_ordinal => end-of-directory
}

// The readdir RUN, extracted from the handler so the phenotype getdents64
// shell runs the SAME dev-op, malformed-stream guard and #955
// non-advancing-cursor bound as the native SYS_READDIR -- extraction, not
// duplication (the I-43 rule). `c` is BORROWED (the caller clunks) and its
// offset is NOT advanced here: each caller commits
// `c->offset = (s64)*last_cookie_out` only after ITS OWN copy-out succeeded
// (the F3 property -- a faulted copy leaves the cursor unchanged so a retry
// re-fetches, never skips). Returns the byte count of whole 9P dirents
// written to `scratch` (> 0), 0 on end-of-directory (including the #955
// stale-cursor bound), or a real -T_E_* (errno-rollout: the pre-extraction
// handler flattened these to -1 -- BADF for the #81 O_PATH reject [Linux's
// getdents answer for an fd that is not a data channel], OPNOTSUPP for a Dev
// with no .readdir slot, IO for a malformed stream, and the Dev's own
// negative propagated verbatim).
VISIBLE_IF_KERNEL_TESTS
s64 spoor_readdir_run(struct Spoor *c, u8 *scratch, long want,
                      u64 *last_cookie_out) {
    // #81: a T_OPATH navigation handle is NOT a byte-I/O channel -- reject
    // readdir too (listing a dir's entries is content the perm_check-exempt
    // O_PATH open would otherwise leak for a non-readable dir). An O_PATH open
    // resolves STALK_WALK, which SINCE R2-F2 DOES carry a point-only union_snap
    // (so a maintainer must not assume CWALKONLY implies union_snap==NULL) -- but
    // every O_PATH fd is stamped CWALKONLY, so this reject still precedes the
    // union branch below.
    if (c->flag & CWALKONLY)                        return -T_E_BADF;

    u64 in_cookie = (u64)c->offset;   // the opaque resume cookie we resume FROM
    long got;
    if (c->union_snap) {
        // UM: union directory -- merge every member's entries (dedup first-
        // wins), presented as 9P2000.L dirents with 1-based ordinal cookies.
        // The parse + #955 bound + copy-out below are byte-identical to a
        // single-Dev batch, so native SYS_READDIR and the getdents64 shell both
        // resume correctly off the ordinal.
        struct Thread *rt = current_thread();
        got = union_readdir_run(rt ? rt->proc : NULL, c, scratch, want, in_cookie);
    } else {
        if (!c->dev || !c->dev->readdir)            return -T_E_OPNOTSUPP;
        got = c->dev->readdir(c, scratch, want, c->offset);
    }
    if (got < 0)                                    return (s64)got;
    if (got == 0)                                   return 0;      // EOD

    // The returned dirents (bounded by `got`): every complete entry's name one
    // path component, or the run is malformed -- a server that sent another
    // would steer a walker joining it to the path it lists (rm -r, cp -r, mv
    // across devices) out of that tree (I-28, I-14) -- and the last one's offset
    // cookie. A run with no complete entry is malformed too (it also prevents a
    // userspace re-read spin on a non-advancing offset).
    u64 last_cookie = 0;
    long whole = p9_dirent_run_check(scratch, got, &last_cookie);
    if (whole < 0)                                  return (s64)whole;
    if (whole == 0)                                 return -T_E_IO;   // malformed run

    // Defense-in-depth (#955): a non-empty run whose last cookie == the cookie
    // we resumed from means the cursor did not advance -- a paginating reader
    // would re-fetch this same batch forever. Those entries were already
    // delivered by the call that produced this cursor, so report EOD instead of
    // re-delivering + spinning. The primary #955 fix (opaque-u64 cookie
    // round-trip in dev9p_readdir) keeps a correct server from reaching here;
    // this bounds a buggy/hostile one (the v1.x untrusted-server posture).
    //
    // CONTRACT (load-bearing): this never truncates a real listing ONLY because
    // a correct server's per-entry cookie is STRICTLY MONOTONIC across a resumed
    // enumeration -- the first entry of any non-empty resume batch has a cookie
    // > in_cookie. Stratum satisfies this (unique per-entry cookies, sorted
    // ascending, strict-`<` resume filter); devramfs satisfies it (1-based
    // ordinals). The `in_cookie != 0` carve-out keeps the FIRST call (offset 0,
    // never-yet-advanced) always delivering -- no on-wire cookie is ever 0
    // (Stratum + devramfs both start at 1). A server that re-emits the resume
    // entry with an EQUAL cookie would have its listing truncated here -- that
    // is the untrusted-server seam, not a correct-server case.
    if (last_cookie == in_cookie && in_cookie != 0)  return 0;

    *last_cookie_out = last_cookie;
    return (s64)got;
}

static s64 sys_readdir_handler(u64 fd_raw, u64 buf_va, u64 buf_len_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    if (buf_len_raw == 0 || buf_len_raw > SYS_RW_STACK) return -1;
    if (!sys_validate_user_buf(buf_va, buf_len_raw))  return -1;

    // #844: c is REF-HELD (borrow); spoor_clunk on every exit (readdir blocks).
    struct Spoor *c = sys_lookup_spoor(p, sys_hidx_arg(fd_raw), RIGHT_READ);
    if (!c)                                          return -1;

    u8 scratch[SYS_RW_STACK];
    u64 last_cookie = 0;
    s64 got = spoor_readdir_run(c, scratch, (long)buf_len_raw, &last_cookie);
    if (got <= 0)                                   { spoor_clunk(c); return got; }

    // Copy the dirent bytes to user-VA FIRST, THEN advance the Spoor offset
    // (F3 audit). If a uaccess store faults, we return -1 with the offset
    // UNCHANGED, so the caller's retry re-fetches the same run rather than
    // silently skipping the entries it never received.
    for (s64 i = 0; i < got; i++) {
        if (uaccess_store_u8(buf_va + (u64)i, scratch[i]) != 0) { spoor_clunk(c); return -1; }
    }
    c->offset = (s64)last_cookie;
    spoor_clunk(c);
    return got;
}

// =============================================================================
// SYS_RENAME + SYS_UNLINK — rename/move + remove (FS-mutation foundation
// FS-gamma; IDENTITY-DESIGN.md §9.3). Unlike SYS_WALK_CREATE, the 9P Trenameat
// / Tunlinkat verbs operate on the dirfid(s) BY NAME without transitioning
// them, so these handlers run the Dev op DIRECTLY on the looked-up dir Spoor(s)
// -- no clone-walk (mirrors SYS_FSYNC / SYS_READDIR). They are the atomic-swap
// substrate for A-1b's corvus identity-DB persistence + the A-2 coreutils.
// =============================================================================

// Resolve a directory fd argument for a mutation op: the FROM_ROOT sentinel ->
// the caller's Territory root_spoor (NULL without one: sys_no_dir); otherwise
// a KOBJ_SPOOR handle gated on RIGHT_WRITE (the directory is mutated).
// #844: returns a REF-HELD dir Spoor (caller MUST spoor_clunk). The handle
// branch gets sys_lookup_spoor's transferred ref; the FROM_ROOT branch takes an
// explicit spoor_ref on the Territory root so the caller's clunk is uniform
// (and the root survives a concurrent pivot_root). NULL on failure (no ref).
static struct Spoor *sys_resolve_dir_wr(struct Proc *p, u64 fd_raw) {
    if (fd_raw == SYS_WALK_OPEN_FROM_ROOT) {
        // RW-4 SA-F1: atomic read+ref under ns_lock (territory_root_ref handles a
        // NULL Territory) -- the prior read-then-ref raced a concurrent pivot_root.
        return territory_root_ref(p->territory);
    }
    return sys_lookup_spoor(p, sys_hidx_arg(fd_raw), RIGHT_WRITE);
}
static s64 sys_no_dir(u64 fd_raw) {
    return fd_raw == SYS_WALK_OPEN_FROM_ROOT ? -(s64)T_E_NOENT : -(s64)T_E_BADF;
}

// Copy + validate a single-component name from user-VA into `scratch` (NUL-
// terminated), with the same strict shape SYS_WALK_CREATE uses: reject empty /
// over-length / '/' / '\0' / "." / "..". `scratch` must be at least
// SYS_WALK_OPEN_NAME_MAX + 1 bytes. Returns 0 on success, -1 on any violation.
static int sys_copy_component(u64 name_va, u64 name_len, char *scratch) {
    if (name_len == 0)                                return -1;
    if (name_len > SYS_WALK_OPEN_NAME_MAX)            return -1;
    if (!sys_validate_user_buf(name_va, name_len))    return -1;
    for (u64 i = 0; i < name_len; i++) {
        u8 b;
        if (uaccess_load_u8(name_va + i, &b) != 0)    return -1;
        if (b == '/' || b == '\0')                    return -1;
        scratch[i] = (char)b;
    }
    if (name_len == 1 && scratch[0] == '.')           return -1;
    if (name_len == 2 && scratch[0] == '.' &&
                          scratch[1] == '.')           return -1;
    scratch[name_len] = '\0';
    return 0;
}

// #50: the rename MECHANICS, extracted so the fd-based SYS_RENAME and the
// phenotype renameat shell run the SAME dev-slot check, the SAME same-Dev
// invariant, and the SAME A-2d W|X gates. `od`/`nd` are BORROWED (the caller
// clunks); the names are validated kernel-space components.
VISIBLE_IF_KERNEL_TESTS
s64 spoor_rename_in_dirs(struct Proc *p, struct Spoor *od, struct Spoor *nd,
                         const char *old_name, const char *new_name) {
    // Two-cursor + cross-device invariant: a 9P renameat is within ONE server,
    // so both directories MUST be on one device -- the same Dev, and the same
    // instance of it (devno, the st_dev a stat reports; dev9p mints one per
    // attach session, so two sessions are two servers). Rejected here before
    // any Dev op, and before the slot and permission checks below: two devices
    // answer EXDEV whatever either can do or the caller may, as Linux refuses a
    // cross-mount rename before it asks the file system, and a caller like `mv`
    // reads it as "copy, then remove" (vote M15). dev9p_rename keeps its own
    // same-session guard for any other caller of its slot.
    if (od->dev != nd->dev || od->devno != nd->devno) return -T_E_XDEV;
    // #80: a Dev with no .rename slot cannot perform the operation at all --
    // OPNOTSUPP, distinguishable from every verdict the slot itself can return
    // (devramfs leaves it NULL, so `mv` inside the boot ramfs says so plainly
    // instead of reporting a generic I/O error).
    if (!od->dev || !od->dev->rename)                 return -T_E_OPNOTSUPP;

    // A-3b (closes A-2d audit F2): rwx enforcement on dir mutation. POSIX
    // rename needs write + search (W|X) on BOTH parent dirs. Gated on the
    // Dev's perm_enforced (devramfs leaves .rename NULL; dev9p enforces from
    // A-3b). od->dev == nd->dev here, so one flag governs both.
    if (od->dev->perm_enforced) {
        struct t_stat ost, nst;
        if (spoor_stat_native(od, &ost) != 0)             return -T_E_IO;
        if (perm_check(p, &ost, PERM_W | PERM_X) != 0)    return -T_E_ACCES;
        if (spoor_stat_native(nd, &nst) != 0)             return -T_E_IO;
        if (perm_check(p, &nst, PERM_W | PERM_X) != 0)    return -T_E_ACCES;
    }

    // #80: the Dev now returns a specific -T_E_* (see the .rename contract in
    // <thylacine/dev.h>); forward it verbatim rather than flattening to -1.
    return od->dev->rename(od, old_name, nd, new_name);
}

// Two Spoors name the SAME mount-point identity (Plan 9 type+dev+qid == dc / devno /
// qid.path): how a rename sees that both its sides stand in one union.
static bool spoor_same_mount_identity(const struct Spoor *a,
                                      const struct Spoor *b) {
    return a && b && a->dc == b->dc && a->devno == b->devno &&
           a->qid.path == b->qid.path;
}

// UM-8c F5: if `c` is a union dirfd (its union_snap carries the point), return
// the member the mutation should act on -- the holder of `leaf` (remove) or the
// first MCREATE member (create) -- ref-held (caller clunks). Returns NULL when
// `c` is not a union (caller acts on `c` directly, *err untouched) OR when a
// union has no holder / MCREATE member (*err set to a negative -T_E_*). A union
// that has DISSOLVED makes `c` a plain handle on member[0] (ARCH 9.6.10), which
// is what the resolver already says for `openat(c, ...)`: act on member[0], in a
// fresh unopened clone (the handle itself may be opened, and a Dev may refuse to
// walk or create from an opened Spoor). `*dissolved`, when non-NULL, reports
// which of the two it was.
static struct Spoor *sys_union_dirfd_member(struct Proc *p, struct Spoor *c,
                                            const char *leaf, bool want_create,
                                            s64 *err, bool *dissolved) {
    if (dissolved) *dissolved = false;
    if (!c->union_snap || !c->union_snap->point) return NULL;
    struct Spoor *m0 = NULL;
    int e = 0;
    if (stalk_union_dissolved(p, c, &m0, &e)) {
        if (dissolved) *dissolved = true;
        if (!m0) *err = -(s64)e;
        return m0;
    }
    struct Spoor *m = want_create
        ? stalk_union_create_member(p, c->union_snap->point, &e)
        : stalk_union_member_holding(p, c->union_snap->point, leaf, &e);
    if (!m) *err = e ? -(s64)e : -(s64)(want_create ? T_E_ACCES : T_E_NOENT);
    return m;
}

// The entry a removal or a rename names: a directory, and a name in it. Filled by
// dir_entry_at; `dir` is ref-held and the caller clunks it.
struct dir_entry {
    struct Spoor         *dir;
    bool                  point;  // `dir` is a union's mount point, uncrossed: entry_dir picks the member
    bool                  slash;  // the path ended in '/', which says the entry is a directory
    enum kpath_leaf_class leaf;   // KPATH_LEAF_NAME unless a path ended in the root, "." or ".."
    u32                   name_len;
    char                  name[SYS_WALK_OPEN_NAME_MAX + 1];
};

// A whole path as an entry (IDENTITY-DESIGN 9.3.1): the path form of SYS_UNLINK and
// SYS_RENAME, and the phenotype's unlinkat and renameat. The parent is stalk's, so
// containment, X-search, mounts and links in the prefix are an open's. The last
// component is only classified, and only once the parent resolved: what is wrong
// with the parent is reported first, as Linux does.
//
// A union parent stays UNCROSSED and `point` says so (stalk_remove_parent), so that
// entry_dir picks the member that HOLDS the name, not member 0 or the MCREATE one.
// The resolver says it itself: a probe of the mount table afterwards could be
// answered wrongly by a peer's unmount, in both directions (shed audit round 3, F3).
// A union that dissolves later has no member left to find: ENOENT, never the point.
// `joined` is room for SYS_OPEN_PATH_MAX + 1 bytes, the caller's.
static s64 dir_entry_joined(struct Proc *p, const char *kpath, u64 klen, char *joined,
                            struct dir_entry *e) {
    if (!p || !kpath || !p->territory)               return -(s64)T_E_INVAL;
    if (klen == 0)                                   return -(s64)T_E_NOENT;
    if (klen > SYS_OPEN_PATH_MAX)                    return -(s64)T_E_NAMETOOLONG;

    const char *rpath;
    u64 rlen;
    if (sys_join_cwd_if_relative(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen,
                                 joined, SYS_OPEN_PATH_MAX + 1u, &rpath, &rlen) != 0)
        return -(s64)T_E_NAMETOOLONG;

    u64 leaf_start, leaf_len;
    e->leaf = kpath_split_leaf(rpath, rlen, &leaf_start, &leaf_len, &e->slash);

    struct Spoor *root = territory_root_ref(p->territory);
    if (!root)                                       return -(s64)T_E_NOENT;
    int serr = T_E_NOENT;
    e->point = false;
    e->dir = stalk_remove_parent(p, root, leaf_start ? rpath : ".",
                                 leaf_start ? leaf_start : 1, &serr, &e->point);
    spoor_clunk(root);
    if (!e->dir)                                     return -(s64)serr;

    if (e->leaf != KPATH_LEAF_NAME) leaf_len = 0;
    if (leaf_len > SYS_WALK_OPEN_NAME_MAX) {
        spoor_clunk(e->dir);
        return -(s64)T_E_NAMETOOLONG;
    }
    for (u64 i = 0; i < leaf_len; i++) e->name[i] = rpath[leaf_start + i];
    e->name[leaf_len] = '\0';
    e->name_len = (u32)leaf_len;
    return 0;
}

// The joined path is not on the stack, where the caller's own copy lies already, with a
// resolution under both.
static s64 dir_entry_of_kpath(struct Proc *p, const char *kpath, u64 klen,
                              struct dir_entry *e) {
    char *joined = p ? proc_stage_alloc(p, SYS_OPEN_PATH_MAX + 1u) : NULL;
    if (!joined)                                     return p ? -(s64)T_E_NOMEM : -(s64)T_E_INVAL;
    s64 rc = dir_entry_joined(p, kpath, klen, joined, e);
    proc_stage_free(p, joined, SYS_OPEN_PATH_MAX + 1u);
    return rc;
}

// Out of line: a rename resolves two paths, and neither buffer may still be on the
// stack while the other is resolved.
__attribute__((noinline))
static s64 dir_entry_of_path(struct Proc *p, u64 path_va, u64 path_len_raw,
                             struct dir_entry *e) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    s64 c = sys_copy_kpath(path_va, path_len_raw, kpath);
    if (c != 0)                                      return c;
    return dir_entry_of_kpath(p, kpath, path_len_raw, e);
}

// The entry two or three argument registers name: (SYS_NAME_IS_PATH, path), or a
// directory handle and one component. The name is checked before the handle.
static s64 dir_entry_at(struct Proc *p, u64 dir_raw, u64 name_va, u64 name_len_raw,
                        struct dir_entry *e) {
    if (dir_raw == SYS_NAME_IS_PATH)
        return dir_entry_of_path(p, name_va, name_len_raw, e);
    if (sys_copy_component(name_va, name_len_raw, e->name) != 0)
        return -(s64)T_E_INVAL;
    // width: sys_copy_component refused a name past SYS_WALK_OPEN_NAME_MAX
    e->name_len = (u32)name_len_raw;
    e->leaf  = KPATH_LEAF_NAME;
    e->slash = false;
    e->point = false;
    e->dir   = sys_resolve_dir_wr(p, dir_raw);
    return e->dir ? 0 : sys_no_dir(dir_raw);
}

// The union a side stands in, or NULL: a path's own mount point, or the one a
// directory handle was opened on.
static const struct Spoor *entry_union(const struct dir_entry *e) {
    if (e->point)                                    return e->dir;
    return e->dir->union_snap ? e->dir->union_snap->point : NULL;
}

// The directory an operation on `e` acts on, ref-held (the caller clunks), or NULL
// with *err a negative -T_E_*. In a union it is the member that HOLDS the name or,
// with want_create, the first MCREATE member. `*dissolved`: `e` is a handle whose
// union has dissolved, so it means its own member[0] (sys_union_dirfd_member).
static struct Spoor *entry_dir(struct Proc *p, const struct dir_entry *e,
                               bool want_create, s64 *err, bool *dissolved) {
    *dissolved = false;
    *err = 0;
    if (e->point) {
        int why = 0;
        struct Spoor *m = want_create
            ? stalk_union_create_member(p, e->dir, &why)
            : stalk_union_member_holding(p, e->dir, e->name, &why);
        if (!m) *err = why ? -(s64)why : -(s64)(want_create ? T_E_ACCES : T_E_NOENT);
        return m;
    }
    struct Spoor *m = sys_union_dirfd_member(p, e->dir, e->name, want_create, err,
                                             dissolved);
    if (m || *err != 0)                              return m;
    spoor_ref(e->dir);
    return e->dir;
}

// 0 when `dir` holds a directory by `e`'s name; else -T_E_NOTDIR, -T_E_NOENT, or
// what the lookup met. The entry itself is asked, not what it points at: a link to
// a directory is no directory here, as for Linux's rename and unlink.
static s64 entry_is_dir(struct Proc *p, struct Spoor *dir, const struct dir_entry *e) {
    struct t_stat st;
    int why = T_E_NOENT;
    if (stalk_stat(p, dir, e->name, e->name_len, STALK_NOFOLLOW, &st, &why) != 0)
        return -(s64)why;
    return (st.mode & T_S_IFMT) == T_S_IFDIR ? 0 : -(s64)T_E_NOTDIR;
}

static s64 rename_entry(struct Proc *p, const struct dir_entry *from,
                        const struct dir_entry *to) {
    if (from->leaf != KPATH_LEAF_NAME || to->leaf != KPATH_LEAF_NAME)
        return -(s64)T_E_BUSY;

    // UM-8c F5 / UM-7 F3: a rename reaches the member that HOLDS the source and
    // lands the destination in the SAME member when both sides name one LIVE union
    // (Plan 9's within-member rename), else in the destination's own create member.
    // A cross-member move then falls to spoor_rename_in_dirs's one-device guard
    // (EXDEV). Once a handle's union has DISSOLVED it means its own member[0] --
    // two handles on one point may hold different ones (shed r4 F2: taken while
    // dissolved, the shortcut renamed into the source's member[0] a directory the
    // caller never named for the destination).
    bool same_union = spoor_same_mount_identity(entry_union(from), entry_union(to));
    s64 err = 0;
    bool from_dissolved = false, to_dissolved = false;
    struct Spoor *od = entry_dir(p, from, false, &err, &from_dissolved);
    if (!od)                                         return err;
    struct Spoor *nd = od;
    if (same_union && !from_dissolved) {
        spoor_ref(nd);
    } else {
        nd = entry_dir(p, to, true, &err, &to_dissolved);
        if (!nd)                                   { spoor_clunk(od); return err; }
    }

    // An ending '/' on either path says the source is a directory. Two devices
    // answer EXDEV first (spoor_rename_in_dirs), so it is not asked there.
    s64 rc = 0;
    if ((from->slash || to->slash) && od->dev == nd->dev && od->devno == nd->devno)
        rc = entry_is_dir(p, od, from);
    if (rc == 0) rc = spoor_rename_in_dirs(p, od, nd, from->name, to->name);
    spoor_clunk(od);
    spoor_clunk(nd);
    return rc;
}

// The directories are held (#844) across the 9P ops, which may block.
static s64 sys_rename_in(struct Proc *p, u64 olddir_raw, u64 old_va, u64 old_len,
                         u64 newdir_raw, u64 new_va, u64 new_len) {
    struct dir_entry from, to;
    s64 rc = dir_entry_at(p, olddir_raw, old_va, old_len, &from);
    if (rc != 0)                                     return rc;
    rc = dir_entry_at(p, newdir_raw, new_va, new_len, &to);
    if (rc == 0) {
        rc = rename_entry(p, &from, &to);
        spoor_clunk(to.dir);
    }
    spoor_clunk(from.dir);
    return rc;
}

#ifdef KERNEL_TESTS
// SYS_RENAME with both sides whole paths, testable without a live EL0 thread.
s64 sys_rename_kpath_for_proc(struct Proc *p, const char *old, u64 old_len,
                              const char *new, u64 new_len) {
    struct dir_entry from, to;
    s64 rc = dir_entry_of_kpath(p, old, old_len, &from);
    if (rc != 0)                                     return rc;
    rc = dir_entry_of_kpath(p, new, new_len, &to);
    if (rc == 0) {
        rc = rename_entry(p, &from, &to);
        spoor_clunk(to.dir);
    }
    spoor_clunk(from.dir);
    return rc;
}
#endif

static s64 sys_rename_handler(u64 olddir_fd_raw, u64 oldname_va, u64 oldname_len_raw,
                               u64 newdir_fd_raw, u64 newname_va, u64 newname_len_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;
    return sys_rename_in(t->proc, olddir_fd_raw, oldname_va, oldname_len_raw,
                         newdir_fd_raw, newname_va, newname_len_raw);
}

// #50: the unlink MECHANICS, extracted so the fd-based SYS_UNLINK and the
// phenotype unlinkat shell run the SAME dev-slot check and the SAME A-2d W|X
// gate. `c` is BORROWED (the caller clunks); `name` is a validated
// kernel-space component; `flags` is pre-validated (0 or REMOVEDIR).
static s64 spoor_unlink_in_dir(struct Proc *p, struct Spoor *c,
                               const char *name, u32 flags) {
    // #80: no .unlink slot => this Dev cannot remove at all (devramfs) --
    // OPNOTSUPP, distinct from any verdict the slot itself returns.
    if (!c->dev || !c->dev->unlink)                   return -T_E_OPNOTSUPP;

    // A-3b (closes A-2d audit F2): W|X on the parent dir to remove an entry
    // (POSIX). Gated on perm_enforced (dev9p enforces from A-3b; devramfs
    // leaves .unlink NULL).
    if (c->dev->perm_enforced) {
        struct t_stat cst;
        if (spoor_stat_native(c, &cst) != 0)              return -T_E_IO;
        if (perm_check(p, &cst, PERM_W | PERM_X) != 0)    return -T_E_ACCES;
    }

    // #80: the Dev now returns a specific -T_E_* (see the .unlink contract in
    // <thylacine/dev.h>); forward it verbatim. This is what lets a caller
    // distinguish "that is a directory" from "that directory is not empty" from
    // "you may not write here" -- all three were one flat -1 before.
    return c->dev->unlink(c, name, flags);
}

static s64 unlink_entry(struct Proc *p, const struct dir_entry *e, u32 flags) {
    bool rmdir = (flags & SYS_UNLINK_REMOVEDIR) != 0;
    switch (e->leaf) {
    case KPATH_LEAF_NAME:   break;
    case KPATH_LEAF_ROOT:   return rmdir ? -(s64)T_E_BUSY  : -(s64)T_E_ISDIR;
    case KPATH_LEAF_DOT:    return rmdir ? -(s64)T_E_INVAL : -(s64)T_E_ISDIR;
    case KPATH_LEAF_DOTDOT: return rmdir ? -(s64)T_E_NOTEMPTY : -(s64)T_E_ISDIR;
    }

    s64 err = 0;
    bool dissolved = false;
    struct Spoor *dir = entry_dir(p, e, false, &err, &dissolved);
    if (!dir)                                        return err;
    s64 rc;
    if (e->slash && !rmdir) {
        // unlink("x/") removes nothing: the slash says x is a directory, and a
        // directory is not unlink's. Without the slash the server would remove a file.
        rc = entry_is_dir(p, dir, e);
        if (rc == 0) rc = -(s64)T_E_ISDIR;
    } else {
        rc = spoor_unlink_in_dir(p, dir, e->name, flags);
    }
    spoor_clunk(dir);
    return rc;
}

static s64 sys_unlink_in(struct Proc *p, u64 dir_raw, u64 name_va, u64 name_len,
                         u32 flags) {
    struct dir_entry e;
    s64 rc = dir_entry_at(p, dir_raw, name_va, name_len, &e);
    if (rc != 0)                                     return rc;
    rc = unlink_entry(p, &e, flags);
    spoor_clunk(e.dir);
    return rc;
}

#ifdef KERNEL_TESTS
// SYS_UNLINK with a whole path, testable without a live EL0 thread.
s64 sys_unlink_kpath_for_proc(struct Proc *p, const char *kpath, u64 klen, u32 flags) {
    struct dir_entry e;
    s64 rc = dir_entry_of_kpath(p, kpath, klen, &e);
    if (rc != 0)                                     return rc;
    rc = unlink_entry(p, &e, flags);
    spoor_clunk(e.dir);
    return rc;
}
#endif

static s64 sys_unlink_handler(u64 parent_fd_raw, u64 name_va, u64 name_len_raw,
                               u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;

    // Only 0 or SYS_UNLINK_REMOVEDIR; any other bit -> EINVAL, so that a future
    // flag cannot be silently dropped (SYS_WALK_CREATE's rule for perm).
    if (flags_raw & ~(u64)SYS_UNLINK_REMOVEDIR)      return -T_E_INVAL;
    return sys_unlink_in(t->proc, parent_fd_raw, name_va, name_len_raw, (u32)flags_raw);
}

// =============================================================================
// SYS_WSTAT — chmod/chown/ftruncate/utimens (A-2a + Go Stage 5 + G12;
// IDENTITY-DESIGN.md §9.5). Apply the (mode, uid, gid, size, times) subset
// selected by the `valid` mask to an open Spoor via dev->wstat_native (dev9p
// -> Tsetattr). The value checks here are structural (mask sanity, mode in
// 0777 with setuid rejected per §S5, uid/gid != INVALID, size in the s64
// domain, times in range); the authority is perm_wstat_check for the metadata
// axes (perm-enforced Devs, A-2d) and the fd's RIGHT_WRITE for SIZE. Every
// refusal answers its errno (the SYS_WSTAT ABI comment lists them).
// =============================================================================

static int spoor_wstat_native(struct Spoor *c, u32 valid, u32 mode,
                              u32 uid, u32 gid, u64 size,
                              const struct t_timespec *times) {
    if (!c->dev || !c->dev->wstat_native)            return -(int)T_E_OPNOTSUPP;
    return c->dev->wstat_native(c, valid, mode, uid, gid, size, times);
}

// A stat's or a Dev's answer on its way out of SYS_WSTAT, by SYS_FSTAT's rule:
// a -errno in [-4095,-2] crosses as itself, except EBADF, which would blame an
// fd that is fine (EIO, as fstat answers it); anything else is EIO.
static s64 wstat_dev_errno(int rc) {
    if (rc == -(int)T_E_BADF)                        return -(s64)T_E_IO;
    return (rc <= -2 && rc >= -4095) ? (s64)rc : -(s64)T_E_IO;
}

// A SYS_WSTAT time from the caller: POSIX's range for a stored time, and no
// time before the epoch (the 9P wire carries an unsigned second).
static bool wstat_time_ok(const struct t_timespec *ts) {
    return ts->tv_sec >= 0 && ts->tv_nsec >= 0 && ts->tv_nsec <= 999999999;
}

// Mask sanity: at least one known bit, no reserved bit (so a future
// T_WSTAT_* extension cannot be silently dropped -- same discipline as
// SYS_UNLINK's flags / SYS_WALK_CREATE's perm). A _SET bit modifies its time
// bit and means nothing alone. 0, or -T_E_INVAL.
static s64 wstat_mask_check(u32 valid) {
    if (valid == 0)                                  return -(s64)T_E_INVAL;
    if (valid & ~(u32)T_WSTAT_VALID)                 return -(s64)T_E_INVAL;
    if ((valid & T_WSTAT_ATIME_SET) && !(valid & T_WSTAT_ATIME))
        return -(s64)T_E_INVAL;
    if ((valid & T_WSTAT_MTIME_SET) && !(valid & T_WSTAT_MTIME))
        return -(s64)T_E_INVAL;
    return 0;
}

// The value checks every SYS_WSTAT runs before it names a file. A field whose
// bit is clear is zeroed; `tv` receives only the times whose _SET bit is set,
// and *tvp is NULL when none is. 0, or -T_E_INVAL.
static s64 wstat_prepare(u32 valid, u32 *mode, u32 *uid, u32 *gid, u64 *size,
                         const struct t_timespec *times,
                         struct t_timespec tv[2],
                         const struct t_timespec **tvp) {
    s64 me = wstat_mask_check(valid);
    if (me != 0)                                     return me;

    // Per-field structural bounds. A field whose valid bit is clear is forced
    // to 0 before the Dev call (the server ignores it -- its valid bit is
    // clear -- but a defined 0 avoids passing a caller-controlled stale value).
    if (valid & T_WSTAT_MODE) {
        if (*mode & ~(u32)T_WSTAT_MODE_MASK)         return -(s64)T_E_INVAL;  // setuid/sgid/sticky + stray bits
    } else {
        *mode = 0;
    }
    if (valid & T_WSTAT_UID) {
        if (*uid == PRINCIPAL_INVALID)               return -(s64)T_E_INVAL;
    } else {
        *uid = 0;
    }
    if (valid & T_WSTAT_GID) {
        if (*gid == GID_INVALID)                     return -(s64)T_E_INVAL;
    } else {
        *gid = 0;
    }
    if (valid & T_WSTAT_SIZE) {
        // The s64 offset domain (the SYS_LSEEK/SYS_PREAD bound): a length
        // whose sign bit is set cannot be represented by the size_t/off_t
        // plumbing below and is rejected up front.
        if (*size > 0x7FFFFFFFFFFFFFFFull)           return -(s64)T_E_INVAL;
    } else {
        *size = 0;
    }
    // The times reach the Dev through a local copy holding only the entries
    // whose _SET bit is set (the rest stay 0), so nothing the caller left in
    // the other slot travels.
    for (size_t i = 0; i < 2 * sizeof(tv[0]); i++) ((u8 *)tv)[i] = 0;
    *tvp = NULL;
    if (valid & (T_WSTAT_ATIME_SET | T_WSTAT_MTIME_SET)) {
        if (!times)                                  return -(s64)T_E_INVAL;
        if (valid & T_WSTAT_ATIME_SET) {
            if (!wstat_time_ok(&times[0]))           return -(s64)T_E_INVAL;
            tv[0] = times[0];
        }
        if (valid & T_WSTAT_MTIME_SET) {
            if (!wstat_time_ok(&times[1]))           return -(s64)T_E_INVAL;
            tv[1] = times[1];
        }
        *tvp = tv;
    }
    return 0;
}

// The rest of SYS_WSTAT, on a REF-HELD Spoor already admitted by kind: the
// O_PATH size refusal, the A-2d policy, the Dev. The caller clunks `c`.
static s64 wstat_apply(struct Proc *p, struct Spoor *c, u32 valid, u32 mode,
                       u32 uid, u32 gid, u64 size,
                       const struct t_timespec *tvp) {
    // #81 class, extended to the size axis: an O_PATH (CWALKONLY) handle is
    // born RIGHT_WRITE but is perm_check-EXEMPT at open (it needs only path
    // X-search, not W) -- so its RIGHT_WRITE is hollow. The metadata axes are
    // safe (perm_wstat_check below is their real authority, applied regardless
    // of the handle rights), but T_WSTAT_SIZE deliberately relies on
    // RIGHT_WRITE as its sole gate, so a truncate through an O_PATH fd would
    // mutate a file the caller has no W permission on. Reject it -- a
    // navigation handle is not a byte-I/O channel, and truncate IS byte I/O.
    if ((valid & T_WSTAT_SIZE) && (c->flag & CWALKONLY))
        return -(s64)T_E_BADF;

    // A-2d: the metadata policy (IDENTITY-DESIGN.md 3.7.1 + perm.c). Gated on
    // perm_enforced (dev9p live since A-3; devramfs .wstat_native is NULL so
    // SYS_WSTAT on it answers EOPNOTSUPP below regardless). Reads the file's
    // CURRENT stat, then applies the policy -- for the METADATA axes and the
    // times: since #47 this identity check is the ONLY write-authority gate on
    // the mode/uid/gid/times path -- do not weaken it. A size-only call skips
    // it (its identity check was the open-time perm_check, above). Its denial
    // is EACCES, never EPERM (-EPERM is the -1 the pouch seam reads as EIO).
    if ((valid & (T_WSTAT_MODE | T_WSTAT_UID | T_WSTAT_GID | T_WSTAT_TIMES)) &&
        c->dev && c->dev->perm_enforced) {
        if (c->dev->wstat_bind) {
            int br = c->dev->wstat_bind(c);
            if (br != 0)                             return wstat_dev_errno(br);
        }
        struct t_stat cur;
        int sr = spoor_stat_native(c, &cur);
        if (sr != 0)                                 return wstat_dev_errno(sr);
        if (perm_wstat_check(p, &cur, valid, gid) != 0)
            return -(s64)T_E_ACCES;
    }
    int rc = spoor_wstat_native(c, valid, mode, uid, gid, size, tvp);
    return rc == 0 ? 0 : wstat_dev_errno(rc);
}

// Inner — testable without a live EL0 thread. `times` is a KERNEL copy of
// {atime, mtime}, read only for a _SET bit (NULL when none is set). The
// handler thins to current_thread() + the x6 copy-in + this.
VISIBLE_IF_KERNEL_TESTS
s64 sys_wstat_for_proc(struct Proc *p, hidx_t h, u32 valid, u32 mode,
                       u32 uid, u32 gid, u64 size,
                       const struct t_timespec *times) {
    if (!p)                                          return -1;
    struct t_timespec tv[2];
    const struct t_timespec *tvp;
    s64 e = wstat_prepare(valid, &mode, &uid, &gid, &size, times, tv, &tvp);
    if (e != 0)                                      return e;

    // #47 (the #46 sibling): kind-gate only -- KOBJ_SPOOR, ANY rights (rights
    // mask 0, the SYS_FSTAT/#46 + SYS_LSEEK posture); rejects KOBJ_SRV. POSIX
    // fchmod(2)/fchown(2) work on an fd opened O_RDONLY: the authority to
    // change metadata is the IDENTITY axis (owner-or-CAP, perm_wstat_check
    // below), never the handle's byte-I/O envelope. An O_RDONLY open mints a
    // RIGHT_READ-only handle (A-3 F1 omode-derived rights), so the old
    // RIGHT_WRITE gate made fchmod on it fail -1 while guarding nothing --
    // the caller can re-walk the path and wstat that handle; the fd is just a
    // name for the file. The endowed-fd exception documented at #46 (a
    // rights-stripped handle passed cross-Proc still wstats IF the receiver
    // passes perm_wstat_check) carries over: rights bound byte I/O + transfer,
    // never the identity axis, and POSIX fd-passing behaves identically.
    // #844: c is REF-HELD; spoor_clunk on every exit -- the ref keeps c alive
    // across the (possibly blocking) stat/setattr.
    // T_WSTAT_SIZE is a CONTENT mutation (POSIX ftruncate(2)): unlike the
    // #47 kind-gate-only metadata axes it requires the fd's byte-I/O WRITE
    // envelope -- an O_RDONLY fd must not truncate. Under the A-3 F1
    // omode-derived rights RIGHT_WRITE == "opened for writing", and the
    // A-2d open-time perm_check already enforced the identity W axis for
    // that open, so no perm_wstat_check applies to the size axis below.
    // A confined Proc cannot re-walk the path, so to it the fd is not just a name:
    // a file given to it for reading is not its to change in any axis
    // (docs/BROWSER-IPC-DESIGN.md section 10).
    u32 want_rights = (valid & T_WSTAT_SIZE) || proc_confined(p) ? RIGHT_WRITE : 0;
    struct Spoor *c = sys_lookup_rw_handle(p, h, want_rights);
    if (!c)                                          return -(s64)T_E_BADF;
    u64 now;
    s64 rc = valid == T_WSTAT_SIZE && waterhole_is(c, &now)
           ? waterhole_resize_for_proc(p, c, now, size)
           : wstat_apply(p, c, valid, mode, uid, gid, size, tvp);
    spoor_clunk(c);
    return rc;
}

// SYS_WSTAT's checks and policy on a Spoor the kernel resolved for itself, with
// no descriptor behind it (the phenotype's path forms: a descriptor installed
// for the call would be visible to the caller's peer threads, which could close
// it and reuse its index). `c` stays the caller's reference. SIZE is refused:
// it is byte I/O, and a resolved Spoor carries no write envelope to gate it.
VISIBLE_IF_KERNEL_TESTS
s64 sys_wstat_spoor_for_proc(struct Proc *p, struct Spoor *c,
                             u32 valid, u32 mode, u32 uid, u32 gid,
                             const struct t_timespec *times) {
    if (!p || !c)                                    return -1;
    if (valid & T_WSTAT_SIZE)                        return -(s64)T_E_INVAL;
    u64 size = 0;
    struct t_timespec tv[2];
    const struct t_timespec *tvp;
    s64 e = wstat_prepare(valid, &mode, &uid, &gid, &size, times, tv, &tvp);
    if (e != 0)                                      return e;
    return wstat_apply(p, c, valid, mode, uid, gid, size, tvp);
}

static s64 sys_wstat_handler(u64 hraw, u64 valid_raw, u64 mode_raw,
                             u64 uid_raw, u64 gid_raw, u64 size_raw,
                             u64 times_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if ((valid_raw | mode_raw | uid_raw | gid_raw) > 0xffffffffull) return -T_E_INVAL;
    // x6 is read only when a well-formed mask has a _SET bit: a caller setting
    // mode, or "now", leaves x6 as register residue, and that is never
    // touched. A malformed mask is refused first, so its EINVAL cannot turn
    // into EFAULT on whatever x6 happens to hold.
    u32 valid = (u32)valid_raw;
    s64 me = wstat_mask_check(valid);
    if (me != 0)                                     return me;
    struct t_timespec tv[2];
    const struct t_timespec *tvp = NULL;
    if (valid & (T_WSTAT_ATIME_SET | T_WSTAT_MTIME_SET)) {
        if (!sys_validate_user_buf(times_va, sizeof(tv)) ||
            uaccess_copy_in(tv, times_va, sizeof(tv)) != 0)
            return -(s64)T_E_FAULT;
        tvp = tv;
    }
    return sys_wstat_for_proc(p, sys_hidx_arg(hraw), valid, (u32)mode_raw,
                              (u32)uid_raw, (u32)gid_raw, size_raw, tvp);
}

// =============================================================================
// SYS_CHROOT — stamp the caller's territory root_spoor (P5-stratumd-stub-
// bringup-e2). Per CORVUS-DESIGN.md §10.1 ("chroot at v1.0; full pivot at
// v1.x") + ARCH §11.2.
//
// Thin SVC wrapper over territory_chroot. The kernel-internal C-API does
// the source_is_valid check, the idempotent same-pointer short-circuit,
// the spoor_ref-before-swap + spoor_clunk-after-swap ordering, and the
// MountRefcountConsistency invariant maintenance (specs/territory.tla::
// Chroot).
//
// Audit-trigger: touches `kernel/territory.c` (CLAUDE.md §25.4 — Territory).
// Adds no mount-table edge (no I-3 / I-1 implications); since ARCH 9.6.10 it
// REMOVES the entries unreachable from the new root (the shed). The root half
// keeps MountRefcountConsistency, extended in the spec for that chunk to
// include the root_spoor contribution.
// =============================================================================

static s64 sys_chroot_handler(u64 spoor_fd_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (!p->territory)                               return -1;

    // RIGHT_READ on the source: a chroot target's only purpose is to
    // serve as a walk source for SYS_WALK_OPEN(FROM_ROOT, ...). Without
    // READ the pivot is structurally inert (you cannot walk from it).
    // Mirrors SYS_MOUNT's source-rights gate exactly.
    //
    // The root must be a DIRECTORY -- the #81 single-hop gate, applied where a
    // Spoor becomes a resolution base (here and SYS_PIVOT_ROOT, through the one
    // sys_lookup_root_source). Installing a non-dir
    // wedges the Territory: every later resolution answers T_E_NOTDIR at its
    // first component, exec-from-namespace fails, and territory_root_ref hands
    // the same node to D-1's absolute-target re-anchor. Contained (the Proc only
    // wedges itself, I-1) but it is an unprivileged self-wedge with no use.
    // Pre-existing -- t_chroot of an O_PATH handle on a FILE did this before
    // D-1 too -- but D-1 shipped File::open_link, a documented API whose whole
    // job is to hand back a non-directory, so the shape is now easy to reach.
    struct Spoor *source = sys_lookup_root_source(p, spoor_fd_raw);
    if (!source)                                     return -1;

    // territory_chroot handles: idempotent same-pointer (returns 0 without ref
    // bump), prior-root displacement (spoor_clunk the old), spoor_ref of the
    // new source. #844: source is REF-HELD (a borrow); territory_chroot takes
    // its own ref, so release the borrow after (also covers the idempotent
    // same-pointer path, where chroot took no new ref).
    int rc = territory_chroot(p->territory, source);
    spoor_clunk(source);
    return rc == 0 ? 0 : -1;
}

// SYS_SET_TID_ADDRESS — record the clear-child-tid address on the calling
// thread + return its tid (P6-pouch-kernel-auxv; storage wired by P6-pouch-
// threads sub-chunk 9). musl's __pthread_setup calls this once per thread
// at startup; the kernel stores tidptr on the Thread and, on thread exit
// (SYS_THREAD_EXIT / SYS_EXITS), atomically clears *tidptr + torpor-wakes
// on it so a joiner observes the exit.
//
// `tidptr_raw == 0` is the "unset" sentinel — clears the field. Any other
// value passes a user-VA bound + alignment check at storage time; an
// invalid tidptr causes the syscall to return -1 (caller likely buggy)
// rather than silently accepting it and faulting at exit time.
//
// Returns the calling Thread's tid, the value pthread_self / pthread_join
// compare against. Procs and threads share one id space and a Proc's first
// thread takes the pid, so the MAIN thread's tid is the pid, as Linux programs
// assume; an exec from another thread moves the pid to it (ARCH 7.3.4).
static s64 sys_set_tid_address_handler(u64 tidptr_raw) {
    struct Thread *t = current_thread();
    if (!t)         return -1;
    struct Proc *p = t->proc;
    if (!p)         return -1;

    if (tidptr_raw != 0) {
        // Must be 4-byte aligned + within user VA bound. The kernel
        // exit-time store uses uaccess_store_u32, which requires the
        // alignment.
        if ((tidptr_raw & 0x3u) != 0)                    return -1;
        if (tidptr_raw >= UACCESS_USER_VA_TOP)            return -1;
    }
    t->clear_child_tid = tidptr_raw;
    return (s64)t->tid;
}

// P6-pouch-threads (sub-chunk 9): SYS_THREAD_SPAWN handler.
//
// Validates the four user-VA args, creates a new Thread in the caller's
// Proc via thread_create_user, makes it RUNNABLE via sched_ready, returns
// its tid. -EINVAL on argument validation failure / kproc caller;
// -ENOMEM on alloc failure. Linux/musl-numeric errnos so pouch's
// syscall_ret.c decodes them as -errno.
//
// Caller's Proc must have pgtable_root != 0 (i.e. a userspace Proc with
// an installed address space). Calls FROM kproc are rejected upstream by
// the very fact that kproc threads never execute SVC instructions; the
// pgtable_root == 0 check is a defense-in-depth catch.
static s64 sys_thread_spawn_handler(u64 entry_va, u64 sp_va,
                                    u64 arg_va, u64 tls_va, u64 ptid_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p)                                          return -T_E_INVAL;
    if (p->magic != PROC_MAGIC)                      return -T_E_INVAL;
    if (p == kproc())                                return -T_E_INVAL;
    if (!p->as)                                      return -T_E_INVAL;

    // entry_va: must be non-NULL + 4-byte aligned + within user VA.
    //
    // The 4-byte alignment is LOAD-BEARING (F2 audit close): aarch64 has
    // a CPU-mandatory PC alignment check (always-on, no SCTLR bit
    // disables it) — a misaligned PC at the eret target instantly raises
    // an EC_PC_ALIGN synchronous exception, which the EL1 dispatcher
    // routes to extinction_with_addr("EL0 PC alignment fault"). Without
    // this syscall-layer check, ANY userspace caller could trivially ELE
    // the kernel by passing a 1- or 2-byte-aligned entry_va — the SVC
    // returns success, the eret fires, the CPU alignment check trips, the
    // kernel extincts. Convert to -EINVAL at the gate so misalignment
    // becomes a clean userspace error instead of a kernel-killing payload.
    if (entry_va == 0)                               return -T_E_INVAL;
    if (entry_va & 0x3u)                              return -T_E_INVAL;
    if (entry_va >= UACCESS_USER_VA_TOP)              return -T_E_INVAL;

    // sp_va: AAPCS64 requires 16-byte stack alignment at function entry.
    // The pouch pthread layer is responsible for picking an aligned top
    // (the stack base + size; typical pthread stacks are page-aligned so
    // the top is too). Non-zero check + alignment + bound.
    //
    // F8 audit close: tighten the bound to `>=` (was `>`). Accepting
    // sp_va == UACCESS_USER_VA_TOP was marginally legal (the first push
    // writes BELOW the SP, so downward writes stay in user VA) but
    // created a fragile boundary: any compiler-emitted prologue using
    // `[sp, #+N]` (rare but ABI-permitted for register-save slots) would
    // dereference at a TTBR1 address. Matches entry_va's strict `>=`.
    if (sp_va == 0)                                   return -T_E_INVAL;
    if ((sp_va & 0xFu) != 0)                          return -T_E_INVAL;
    if (sp_va >= UACCESS_USER_VA_TOP)                 return -T_E_INVAL;

    // tls_va: 0 is permitted (no TLS yet — the entry can set it
    // afterward via msr tpidr_el0). Non-zero must be in user VA. No
    // alignment requirement — TLS layout is libc-defined.
    if (tls_va != 0 && tls_va >= UACCESS_USER_VA_TOP) return -T_E_INVAL;

    // ptid_va (#112, CLONE_PARENT_SETTID): 0 opts out of the publish.
    // Non-zero must be 4-byte aligned + within user VA — the same gate as
    // SYS_SET_TID_ADDRESS's tidptr, because the publish below uses
    // uaccess_store_u32 and a misaligned STR faults. A bad ptid is a clean
    // -EINVAL at the gate, before any Thread is created.
    if (ptid_va != 0) {
        if ((ptid_va & 0x3u) != 0)                   return -T_E_INVAL;
        if (ptid_va >= UACCESS_USER_VA_TOP)          return -T_E_INVAL;
    }

    // A dying Proc, or one an exec holds, admits no new thread: one made now
    // would only die at its first entry's die-check, after a kstack
    // allocation, and the spawner itself dies at this call's own return. These
    // reads and the cap pre-check below are lockless early refusals, so a
    // refused spawn usually allocates nothing; proc_thread_admit decides each
    // exactly.
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE)) return -T_E_AGAIN;
    if (__atomic_load_n(&p->exec_task, __ATOMIC_ACQUIRE))      return -T_E_AGAIN;

    // #65 (I-32): the per-Proc thread cap. A non-TCB Proc at its thread budget is
    // refused -EAGAIN (the POSIX RLIMIT_NPROC convention) -- bounding a thread
    // bomb (each thread pins unswappable kernel kstack). kproc is already
    // rejected above; the SYSTEM boot/service chain is exempt. The cap counts
    // live threads: one that has committed its exit no longer counts, though
    // the resume path of its last switch-out has yet to free it (ARCH 7.3.2).
    if (!proc_thread_cap_ok(p))                      return -T_E_AGAIN;

    struct Thread *nt = thread_alloc_user(p, entry_va, sp_va, arg_va, tls_va);
    if (!nt) return proc_id_space_spent(proc_resource_exempt(p)) ? -T_E_AGAIN : -T_E_NOMEM;
    // A new thread starts with its creator's note mask (POSIX pthread_create;
    // ARCH 7.6.2), as a clone does. A note every thread masks stays queued, and
    // the first entry's tail delivers notes before the entry's first
    // instruction, so a thread born unmasked would take it before it could mask
    // itself. Written before the admit links the thread; owner-written after.
    nt->note_mask = t->note_mask;
    // The gate (ARCH 7.3.1): the claim and the cap again, and the link, in one
    // threads_lock hold -- so the cap is exact and no thread joins a group
    // whose claim is set (specs/thread_reap.tla Admit).
    if (!proc_thread_admit(p, nt)) {
        thread_free_unlinked(nt);
        return -T_E_AGAIN;
    }

    // CLONE_PARENT_SETTID (#112): publish the new tid into the parent-
    // supplied user word BEFORE the child is made runnable. Parent and
    // child share the address space (one pgtable_root), so this single
    // store serves both; ready()'s run-queue lock release is the
    // happens-before edge that carries it to whichever CPU first picks up
    // the child, so the child can never observe a 0 tid -- closing the
    // #111 window at its ROOT (the child no longer depends on a racing
    // parent-side store), not merely from the child side. nt->tid is read
    // HERE, before ready(), so the load cannot race the child's first
    // dispatch + eventual thread_free.
    //
    // Best-effort BY CONTRACT (not merely "in practice"): ptid_va is a
    // NATIVE surface (t_thread_spawn / spawn_raw) any EL0 program can call
    // with an arbitrary align+bound-legal address. The alignment gate above
    // is load-bearing -- an UNaligned STR would extinct, since the EL1 fixup
    // table catches only translation/permission/access-flag faults, not
    // alignment -- but a mapped-RO or unmapped in-bound aligned target
    // routes through the demand-page write path, returns -1, and is
    // SWALLOWED: NOT a spawn failure and NOT an extinction, because (a) the
    // tid is returned authoritatively in x0 regardless, and (b) it matches
    // the exit-time clear_child_tid store's best-effort discipline
    // (kernel/proc.c::thread_clear_child_tid_handoff). Tolerating it also
    // keeps the new Thread off any rollback path (no thread_free of a
    // never-readied Thread on a transient uaccess fault). The pouch consumer
    // passes &new->tid -- always writable -- so the swallow is never taken
    // there; it exists only so a buggy/hostile native ptid is neither a
    // spawn failure nor an extinction.
    if (ptid_va != 0)
        (void)uaccess_store_u32(ptid_va, (u32)nt->tid);

    // ready() inserts the new RUNNABLE Thread into the run-tree. From
    // here it can be picked by any CPU on the next sched() tick.
    // The tid is read before ready(): once runnable, the thread can exit and be
    // freed by a sibling's reap before this thread loads from it.
    int tid = nt->tid;
    ready(nt);
    return (s64)tid;
}

#ifdef KERNEL_TESTS
// Test hook: the native
// spawn arm, called from a kernel-entry thread of the Proc under test.
s64 sys_thread_spawn_for_test(u64 entry_va, u64 sp_va, u64 arg_va, u64 tls_va, u64 ptid_va) {
    return sys_thread_spawn_handler(entry_va, sp_va, arg_va, tls_va, ptid_va);
}
#endif

// P6-pouch-threads (sub-chunk 9): SYS_THREAD_EXIT handler. Wraps
// thread_exit_self (in kernel/proc.c) which never returns.
__attribute__((noreturn))
static void sys_thread_exit_handler(void) {
    thread_exit_self();
    // thread_exit_self is __noreturn. Match the EXITS/EXIT_GROUP siblings'
    // extinction backstop (RW-3 R2-F2): if the "noreturn" ever returns, fail
    // loud here rather than UB-falling-through into the next dispatch case.
    extinction("sys_thread_exit returned");
}

// VIVARIUM N-3: clone(CLONE_THREAD) -- a Thread in the CALLER's OWN Proc. The
// crux of Linux-phenotype threading, and a TRANSLATOR onto machinery that
// already works, not a new engine.
//
// The Linux thread contract, mapped:
//   - the child resumes at the parent's trap frame with x0=0 on child_sp
//     (fork_frame_init, inside thread_create_forked) -- a clone hands the kernel
//     NO entry function, so this forked-frame shape is correct where
//     SYS_THREAD_SPAWN's entry-va shape is wrong;
//   - it shares the caller's AddrSpace / HandleTable / Territory / sigtab BY
//     CONSTRUCTION, because thread_create_forked links it into the CALLER's Proc
//     (cur->proc, NOT a fresh one). The fresh-Proc path is rfork's, and a new
//     Proc means a new pid -- wrong: CLONE_THREAD peers share one pid;
//   - it gets its own tid (the return value), publishes it into *ptid, and arms
//     the CLONE_CHILD_CLEARTID exit-clear+wake so a joiner observes its death.
//
// The argument gates MIRROR sys_thread_spawn_handler (the native twin) exactly:
// a misaligned child_sp/ptid extincts at the eret or the STR (the EL1 fixup
// table catches translation faults, not alignment), so they become clean
// -EINVAL here. The thread cap (I-32) is checked BEFORE the kstack alloc,
// bounding a pthread_create storm to -EAGAIN.
static s64 viv_clone_thread(struct exception_context *ctx, const u64 *args) {
    u64 flags     = args[0];
    u64 child_sp  = args[1];
    u64 ptid_va   = args[2];
    u64 child_tls = args[3];
    u64 ctid_va   = args[4];

    struct Thread *cur = current_thread();
    if (!cur)                                        return -(s64)T_E_INVAL;
    struct Proc *p = cur->proc;
    if (!p)                                          return -(s64)T_E_INVAL;
    if (p->magic != PROC_MAGIC)                      return -(s64)T_E_INVAL;
    if (p == kproc())                                return -(s64)T_E_INVAL;
    if (!p->as)                                      return -(s64)T_E_INVAL;

    // child_sp: mandatory + 16-aligned + within user VA (AAPCS64 + the SP_EL0
    // install at eret). The decide already refused a zero stack; re-gated here
    // because the pure decide cannot see UACCESS_USER_VA_TOP.
    if (child_sp == 0)                               return -(s64)T_E_INVAL;
    if ((child_sp & 0xFu) != 0)                      return -(s64)T_E_INVAL;
    if (child_sp >= UACCESS_USER_VA_TOP)             return -(s64)T_E_INVAL;

    // child_tls: 0 permitted (no TLS); non-zero must be within user VA -- it is
    // written to TPIDR_EL0 at the eret, so a TTBR1 value would fault the child's
    // first thread-local access far from here.
    if (child_tls != 0 && child_tls >= UACCESS_USER_VA_TOP)
                                                     return -(s64)T_E_INVAL;

    // ptid / ctid: 0 opts out; non-zero must be 4-aligned + user-VA, the
    // SYS_SET_TID_ADDRESS gate, because each is consumed by uaccess_store_u32
    // (an unaligned STR alignment-faults past the fixup table). Gated only when
    // the corresponding CLONE_* flag is set -- musl's word sets both.
    if ((flags & (u64)VIV_CLONE_PARENT_SETTID) && ptid_va != 0) {
        if ((ptid_va & 0x3u) != 0)                   return -(s64)T_E_INVAL;
        if (ptid_va >= UACCESS_USER_VA_TOP)          return -(s64)T_E_INVAL;
    }
    if ((flags & (u64)VIV_CLONE_CHILD_CLEARTID) && ctid_va != 0) {
        if ((ctid_va & 0x3u) != 0)                   return -(s64)T_E_INVAL;
        if (ctid_va >= UACCESS_USER_VA_TOP)          return -(s64)T_E_INVAL;
    }

    // A dying Proc, or one an exec holds, admits no new thread: one made now
    // would only die at its first entry's die-check, after a kstack
    // allocation, and the spawner itself dies at this call's own return.
    // Lockless early refusals, as in sys_thread_spawn_handler;
    // proc_thread_admit decides exactly.
    if (__atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE)) return -(s64)T_E_AGAIN;
    if (__atomic_load_n(&p->exec_task, __ATOMIC_ACQUIRE))      return -(s64)T_E_AGAIN;

    // I-32: the per-Proc thread cap, BEFORE the kstack alloc (mirrors
    // sys_thread_spawn_handler). A pthread_create storm fails clean -EAGAIN.
    if (!proc_thread_cap_ok(p))                      return -(s64)T_E_AGAIN;

    // The crux. thread_alloc_forked copies `ctx` (the parent's trap frame) with
    // x0=0 + sp=child_sp, sets tpidr_el0=child_tls, copies the parent's LIVE FP,
    // and the admit links the Thread into `p` -- the CALLER's Proc. Passing
    // cur->proc (not a fresh Proc) is the single line that makes this a
    // CLONE_THREAD rather than a fork: shared address space, one pid, one ASID
    // (I-31).
    struct Thread *nt = thread_alloc_forked(p, ctx, child_sp, child_tls);
    if (!nt) return proc_id_space_spent(proc_resource_exempt(p)) ? -(s64)T_E_AGAIN : -(s64)T_E_NOMEM;
    // POSIX: a new thread starts with its creator's signal mask. musl blocks
    // every signal across the clone and the child restores its own mask as its
    // first act; a mask that did not cross here would let a note every thread
    // blocks reach the child at its first entry, whose tail delivers notes
    // before that restore runs. Only the mask crosses: the child runs on a stack
    // of its own, not inside a handler, so the handler snapshot a fork copies
    // stays behind. Written before the admit links the thread, so no reader
    // races the plain store; owner-written thereafter.
    nt->note_mask = cur->note_mask;
    if (!proc_thread_admit(p, nt)) {
        thread_free_unlinked(nt);
        return -(s64)T_E_AGAIN;
    }

    // CLONE_PARENT_SETTID: publish the tid into the parent word BEFORE ready(),
    // so the child can never observe a 0 tid, and read nt->tid HERE (pre-ready)
    // so the load cannot race the child's first dispatch + eventual thread_free.
    // Best-effort by contract (the sys_thread_spawn_handler rule): an
    // align/bound-legal but unmapped ptid routes through the demand-page write,
    // returns -1, and is SWALLOWED -- the tid is authoritative in x0, and a
    // never-readied Thread must not be torn down on a transient uaccess fault.
    if ((flags & (u64)VIV_CLONE_PARENT_SETTID) && ptid_va != 0)
        (void)uaccess_store_u32(ptid_va, (u32)nt->tid);

    // CLONE_CHILD_CLEARTID: arm the exit-time clear+wake. thread_clear_child_tid_
    // handoff (fired from thread_exit_self at retirement) zeroes *ctid and
    // torpor_wakes it -- musl points ctid at &__thread_list_lock, whose __tl_sync
    // barrier a joiner blocks on. Armed AFTER create (nt exists) and BEFORE
    // ready() (before the child can exit).
    if ((flags & (u64)VIV_CLONE_CHILD_CLEARTID) && ctid_va != 0)
        nt->clear_child_tid = ctid_va;

    // ready() inserts the RUNNABLE Thread into the run tree. The link
    // (proc_thread_admit, under p->threads_lock) already happened, so a
    // proc_group_terminate racing this either saw the
    // linked Thread (and marked it -- its EL0-return die-check fires before it
    // reaches EL0) or has not run yet (and marks it when it does): the I-24
    // shootdown covers every Thread linked into p, exactly as for a
    // sys_thread_spawn_handler thread created the same way.
    int tid = nt->tid;   // before ready(), as in sys_thread_spawn_handler
    ready(nt);
    return (s64)tid;
}

#ifdef KERNEL_TESTS
s64 viv_clone_thread_for_test(struct exception_context *ctx, const u64 *args) {
    return viv_clone_thread(ctx, args);
}
#endif

// N-3: the futex shell -- FUTEX_WAIT/WAKE/REQUEUE onto torpor. `p` is the
// caller's Proc (== current_thread()->proc, which torpor's user-VA load
// requires -- viv_tier2 passes exactly that). vivarium_futex_decide classifies
// the op; torpor validates uaddr (aligned, bound, load) so there is no pre-check
// here -- one implementation of that gate, torpor's.
//
// futex(uaddr, op, val, timeout/val2, uaddr2, val3):
//   x0 uaddr, x1 op, x2 val, x3 timeout-PTR (WAIT) or val2 (REQUEUE), x4 uaddr2.
static s64 viv_futex(struct Proc *p, u64 uaddr, u64 op_raw, u64 val,
                     u64 timeout_or_val2, u64 uaddr2) {
    (void)uaddr2;   // REQUEUE's target -- see the wake-emulation note below

    enum viv_futex_op op;
    if (vivarium_futex_decide((u32)op_raw, &op) != VIV_TRANSLATED)
        return -(s64)T_E_NOSYS;   // PI / WAKE_OP / WAIT_BITSET: not the musl path

    switch (op) {
    case VIV_FUTEX_OP_WAIT: {
        // Block while *uaddr == val. x3 is a POINTER to a RELATIVE timespec, or 0
        // = block indefinitely.
        s64 timeout_us = -1;   // torpor: < 0 blocks with no deadline
        bool cut = false;      // longer than torpor waits in one go
        if (timeout_or_val2 != 0) {
            struct { s64 tv_sec; s64 tv_nsec; } ts;
            // VALIDATE THE POINTER before uaccess_copy_in reads it -- that is the
            // caller's half of uaccess_copy_in's contract (uaccess.S), and the
            // ONLY reason it is safe: a raw copy_in of a kernel/non-canonical
            // timeout VA faults with from_user=false + vaddr >= UACCESS_USER_VA_
            // TOP, which the EL1 fixup DELIBERATELY does not rescue -> the kernel
            // extincts on unprivileged EL0 input (the getdents64 copy-out P0
            // class). timeout_or_val2 is x3, wholly guest-controlled. Mirrors the
            // native timespec readers (sys_torpor's callers + the ppoll tmo).
            if (!sys_validate_user_buf(timeout_or_val2, sizeof(ts)))
                return -(s64)T_E_FAULT;
            if (uaccess_copy_in(&ts, timeout_or_val2, sizeof(ts)) != 0)
                return -(s64)T_E_FAULT;
            if (!vivarium_futex_wait_us(ts.tv_sec, ts.tv_nsec, &timeout_us, &cut))
                return -(s64)T_E_INVAL;
        }
        // torpor returns Linux-numbered errnos (torpor.h): OK(0) on wake OR on a
        // value-mismatch at entry (Linux's EAGAIN collapsed onto 0 -- musl
        // re-checks the predicate either way), else ETIMEDOUT/EFAULT/EINVAL: the
        // values a Linux caller expects, but for the end of a wait that was cut.
        return vivarium_futex_wait_answer(
            sys_torpor_wait_for_proc(p, uaddr, (u32)val, timeout_us), cut);
    }

    case VIV_FUTEX_OP_WAKE:
        // Wake up to `val` waiters on uaddr (musl: 1, or INT_MAX for broadcast).
        return sys_torpor_wake_for_proc(p, uaddr, (u32)val);

    case VIV_FUTEX_OP_REQUEUE: {
        // FUTEX_REQUEUE(uaddr, val, val2, uaddr2): Linux wakes `val` on uaddr and
        // REQUEUES up to `val2` from uaddr to uaddr2. torpor has no requeue, so
        // this WAKES up to (val + val2) on uaddr -- a CORRECT implementation, not
        // an approximation: FUTEX_WAIT is spurious-wake-tolerant by contract, so
        // a woken-not-requeued waiter re-checks its userspace word and proceeds
        // to contend on the real lock, exactly as it would after being requeued
        // to that lock and then woken. musl's cond wake-chain calls this val=0,
        // val2=1 (unlock_requeue hands off ONE waiter at a time), so the
        // emulation wakes precisely the one waiter the requeue would have moved.
        // The only cost is a bounded herd on pthread_cond_broadcast (O(waiters)
        // wakes, not a chain-requeue); no wakeup is lost (pure wait/wake under
        // I-9). uaddr2 is intentionally ignored; a v1.x torpor_requeue closes the
        // perf gap. Without REQUEUE at all, a >=2-waiter broadcast on a DEFAULT
        // mutex deadlocks -- so this arm is load-bearing, not a nicety.
        u64 total = (u64)(u32)val + (u64)(u32)timeout_or_val2;
        if (total > 0xFFFFFFFFull) total = 0xFFFFFFFFull;   // saturate the count
        return sys_torpor_wake_for_proc(p, uaddr, (u32)total);
    }
    }
    return -(s64)T_E_NOSYS;   // unreachable: the decide gated the op set
}

// =============================================================================
// P6-pouch-signals-impl (sub-chunk 13a): note delivery syscalls.
// =============================================================================
//
// Five thin handlers over kernel/notes.c + kernel/devnotes.c. Design in
// ARCH §7.6.1-§7.6.8.

// SYS_NOTE_OPEN — mint a fd to the calling Proc's note queue.
//   (no args)
//
// Mints a fresh Spoor (via devnotes->attach), opens it, installs in the
// caller's handle table. Idempotent across calls — each open mints a
// separate Spoor, but reads/polls all access the same per-Proc queue
// (devnotes is stateless; the queue is in current_thread()->proc->notes).
static s64 sys_note_open_handler(void) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;
    struct Proc *p = t->proc;

    struct Spoor *c = devnotes.attach(NULL);
    if (!c) return -1;
    struct Spoor *opened = devnotes.open(c, 0 /* OREAD */);
    if (!opened) {
        spoor_unref(c);
        return -1;
    }

    rights_t rights = RIGHT_READ;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, rights, opened);
    if (fd < 0) {
        // handle_alloc failed; release the Spoor we just opened. The
        // close runs the dev->close path (devnotes_close → dev_simple_close).
        spoor_clunk(opened);
        return fd;
    }
    // LS-5 (P2 default disposition, ARCH 8.8.2): this Proc has declared it
    // consumes its own notes via the fd-read path -- mark it self-managing so
    // the EL0-return-tail uncaught-`interrupt` default-terminate EXEMPTS it
    // (a self-managing Proc reads + acts on its interrupt; only a non-self-
    // managing handler-less Proc auto-terminates). One-way; set only after the
    // fd exists (the declaration is "I successfully obtained a notes fd").
    // LS-5c: routed through notes_mark_self_managing, which also clears the
    // terminate latch under q->lock (the disposition just changed to consume).
    notes_mark_self_managing(p);
    return (s64)fd;
}

// SYS_NOTIFY(handler_va) — register/clear the async note handler.
// F9 audit close: release-store so a multi-thread Proc's other Thread
// observing handler_va in notes_deliver_at_el0_return sees a coherent
// value (paired with the acquire-load in notes.c). LS-5c: the store runs
// inside notes_set_handler under q->lock so it serializes against
// notes_post's check-handler-then-arm of the terminate latch (registering
// a handler un-arms it).
static s64 sys_notify_handler(u64 handler_va) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;
    struct Proc *p = t->proc;

    if (handler_va != 0) {
        if (handler_va >= UACCESS_USER_VA_TOP) return -1;
        if (handler_va & 0x3) return -1;     // aarch64 instructions are 4-aligned
    }
    notes_set_handler(p, handler_va);
    return 0;
}

// SYS_NOTED(ctx, arg) — return from a handler.
//   arg = 0 (NCONT) — restore ctx from t->note_saved_*
//   arg = 1 (NDFLT) — exits with the note name
//   arg = 2 (NINTR) — NCONT, and the next system call does not wait
// On invalid arg / not-in-handler, sets ctx->regs[0] = -1 + returns.
static void sys_noted_handler(struct exception_context *ctx, u64 arg) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) {
        ctx->regs[0] = (u64)(s64)-1;
        return;
    }
    if (!t->in_handler) {
        ctx->regs[0] = (u64)(s64)-1;
        return;
    }
    if (arg == 0) {
        // NCONT — restore. Returns 0 on success (ctx rewritten with the
        // pre-handler user state; regs[0] is now the saved value).
        if (notes_noted_restore(ctx, t) != 0) {
            ctx->regs[0] = (u64)(s64)-1;
        }
        return;
    }
    if (arg == 1) {
        // NDFLT -- the note's TRUE default action, per-note since #15
        // (notes_default_action + the g_known_notes `dfl` column). Three
        // outcomes: TERMINATE never returns; STOP and IGNORE restore the
        // pre-handler context (rewriting ctx, so regs[0] below is NOT what
        // EL0 sees) and return 0, but a STOP that a fatal note goes before
        // dies of that one. A STOP additionally arms job_stop_req; the
        // thread parks at the EL0-return tail after the die-check, so a
        // racing group-terminate still wins.
        //
        // The terminating arm's history, which the per-note table did not
        // change: post-#811 (ARCH 8.8.1) exits() on a Proc with live peers
        // CASCADES via proc_group_terminate rather than extincting, so a
        // multi-thread Proc's uncaught default-terminate takes down the whole
        // Proc -- the POSIX default action. RW-8 R5-F1 removed the prior
        // live-peers refusal (-1), which predated #809/#811 and, with pouch's
        // always-installed handler bypassing the LS-5 kernel default-
        // terminate, silently swallowed SIGINT/SIGTERM in multi-thread pouch
        // daemons (NDFLT refused -> bootstrap NCONT-resumes -> the signal
        // evaporates).
        if (notes_noted_default(ctx, t) != 0) {
            ctx->regs[0] = (u64)(s64)-1;
        }
        return;
    }
    if (arg == 2) {
        if (notes_noted_break(ctx, t) != 0) ctx->regs[0] = (u64)(s64)-1;
        return;
    }
    // Anything else — -EINVAL via -1.
    ctx->regs[0] = (u64)(s64)-1;
}

// SYS_POSTNOTE(pid, name_va, name_len) — post a note to another Proc.
// Permission gate at v1.0: caller must be the target's parent OR
// pid == self_pid (self-post is always allowed). Every refusal is an errno
// (operator vote 2026-10-14): -T_E_SRCH no such Proc, -T_E_ACCES not the
// caller's child, -T_E_AGAIN the target's queue is full, -T_E_INVAL a name no
// program may post, -T_E_FAULT an unreadable name.
#define NOTES_POSTNOTE_NAME_MAX  (NOTE_NAME_MAX - 1)

struct postnote_walk_ctx {
    int           target_pid;
    int           target_tid;    // > 0: the target is the Proc holding this
                                  // thread (the phenotype's tkill/tgkill), and a
                                  // target_pid > 0 must then be that Proc's pid
    struct Proc  *caller;
    const char   *name;          // NULL: signal 0 -- the gate alone, no post
    int           result;        // 0 = not yet found (continue walk);
                                  // +1 = accepted (stop walk);
                                  // -1 = refused (stop walk).
    s64           err;           // with result -1: why, as SYS_POSTNOTE answers
                                  // it (ESRCH a mismatched tgid, ACCES the gate,
                                  // notes_post's own EINVAL or EAGAIN)
};

// Does `p` hold the thread `tid`? Walked under p->threads_lock (ARCH 7.3.1);
// the caller pins p and holds no threads_lock.
static bool proc_holds_tid(struct Proc *p, int tid) {
    bool held = false;
    irq_state_t s = proc_threads_lock(p);
    for (const struct Thread *x = p->threads; x; x = x->next_in_proc)
        if (x->tid == tid) { held = true; break; }
    proc_threads_unlock(p, s);
    return held;
}

// N-4 in ONE place: `kill` terminates its target, whatever the target's thread
// count and whatever state its note ring is in. Returns true iff `name` was
// `kill` and the cascade ran, so a caller's remaining work is the not-a-kill
// path only.
//
// It exists because the two SYS_POSTNOTE arms (self and cross) each carried
// their own spelling of this rule and DRIFTED: aux#241 removed the cross arm's
// `live_threads > 1` gate and left the self arm's, and round-2 F4 then found
// the self arm failing a kill on a full ring. Two arms agreeing by inspection
// is what produced both defects; sharing the decision is the fix that outlives
// either one. A third spelling already exists in devproc.c's `/proc/<pid>/ctl`
// kill verb -- fold it in here if that file is ever touched for this reason.
//
// CALLER MUST HOLD g_proc_table_lock, proc_group_terminate's contract (it
// serializes group terminations; the death-wake walk takes p->threads_lock
// itself, ARCH 7.3.1). The cross arm holds it via proc_for_each; the self arm
// takes it around this call.
static bool postnote_kill_cascade_locked(struct Proc *target, const char *name) {
    if (!notes_name_is_kill(name)) return false;
    proc_group_kill(target);
    return true;
}

static int postnote_walk_cb(struct Proc *target, void *arg) {
    struct postnote_walk_ctx *w = (struct postnote_walk_ctx *)arg;
    if (w->target_tid > 0) {
        if (!proc_holds_tid(target, w->target_tid)) return 0;
        // A tid names one thread, so the Proc holding it is the only candidate:
        // a tgkill whose tgid is some other Proc names no thread at all.
        if (w->target_pid > 0 && target->pid != w->target_pid) {
            w->result = -1;
            w->err    = -(s64)T_E_SRCH;
            return 1;
        }
    } else if (target->pid != w->target_pid) {
        return 0;     // keep walking
    }

    // Found the target. Permission gate: caller must be the parent. ACCES,
    // never PERM: -T_E_PERM is -1, the flat sentinel Pouch reads as EIO
    // (errno.h). The phenotype's shell turns it back into Linux's EPERM.
    if (target->parent != w->caller) {
        w->result = -1;
        w->err    = -(s64)T_E_ACCES;
        return 1;     // stop walk (non-zero return)
    }

    // A target past ALIVE has no thread that will reach an EL0-return again,
    // so nothing is posted (R2-F9). It is still a process until its parent
    // reaps it, and POSIX and Linux both accept a signal to one, so the call
    // succeeds: a caller asking "is my child still there?" learns that from
    // wait, never from a refused post. The gate was asked first, so only the
    // caller's own children reach here.
    if (target->state != PROC_STATE_ALIVE) {
        w->result = 1;
        return 1;
    }

    // Signal 0: the gate admitted the caller, and there is nothing to post.
    if (!w->name) {
        w->result = 1;
        return 1;
    }

    // `kill` cascade-terminates the whole Proc, whatever its thread count
    // (ARCH §7.9.1, I-24). proc_group_terminate flags it + wakes/kicks its
    // Threads so each self-exits at its EL0-return die-check; the last Thread
    // out reaps the Proc. Safe under g_proc_table_lock (held by proc_for_each
    // here): proc_group_terminate acquires only torpor / rendez / cs locks,
    // all below proc_table_lock in the order, and the target is alive under
    // this lock so there is no reap-UAF.
    //
    // #241: this used to be gated on `live_threads > 1`, letting a SINGLE-
    // thread target fall through to the note post below "-- the existing
    // non-catchable-kill EL0-return delivery, left unchanged". That sentence
    // was true about the delivery and blind to the fact that a thread can be
    // somewhere OTHER than on its way to EL0. `kill` arms no terminate latch
    // (notes_name_terminate_latch returns 0 for NOTE_BIT_KILL), so the queued
    // note woke NOTHING -- and a job-stopped target parked in
    // el0_return_stop_check has exactly three exits (group_exit_msg,
    // !proc_stop_requested, thread_die_pending), none of which a latchless
    // queued kill satisfies. SYS_POSTNOTE returned SUCCESS and the Proc lived
    // forever: the job stop had caught the uncatchable note, violating N-4.
    //
    // Routing through proc_group_terminate closes it at the root rather than
    // per-park: group_exit_msg is the ONE signal every park and sleep
    // predicate already honours, so this also covers a target merely blocked
    // (where the latchless kill previously waited for some unrelated wake).
    // Not a semantics change -- a kill routes through the proc_group_terminate
    // STRING wrapper, which records group_exit_code 1 (msg "killed" != "ok")
    // beside group_exit_msg; thread_exit_self's become_zombie arm reads that
    // code (#91), so the observable outcome is exit_msg "killed" / status 1
    // either way. It also makes SYS_POSTNOTE agree with the /proc/
    // <pid>/ctl `kill` verb, which has always dispatched via
    // proc_group_terminate uniformly (devproc.c).
    //
    // Round-2 F4 (aux#253): the SELF arm used to keep its thread-count gate,
    // and the paragraph here used to argue that was deliberate. It named a real
    // property (a self-kill cannot be SWALLOWED by a stop) and mistook it for the
    // whole obligation -- a full note ring made the self-kill fail for want of
    // space. Both arms now route through the ONE predicate below, and the
    // property rests on it: it terminates the group, and every stop park ends a
    // dying thread.
    if (postnote_kill_cascade_locked(target, w->name)) {
        w->result = 1;
        return 1;
    }

    // A tid names one thread, so the note goes on its word. Its threads_lock
    // nests under the proc_table_lock this walk holds.
    if (w->target_tid > 0) {
        int trc = proc_note_thread(target, w->target_tid, w->name, w->caller);
        w->result = (trc == 0) ? 1 : -1;
        if (trc != 0) w->err = (s64)trc;
        return 1;
    }

    // Post. notes_post is safe under proc_table_lock -- see the lock-order
    // discussion in sys_postnote_handler.
    int rc = notes_post(target, w->name, 0u, w->caller, false);
    // LS-5c (P3-terminate): if the post armed the terminate latch (an
    // `interrupt` to a handler-less non-self-managing target -- the shell's
    // Ctrl-C forward to a blocked foreground child is the canonical case),
    // wake the target's blocked threads so the LS-5b terminate fires at
    // their EL0-return tails. Internally gated on the latch; the walk takes
    // the target's threads_lock, and proc_for_each's lock pins the target.
    if (rc == 0) {
        proc_interrupt_terminate_wake(target);
        proc_caught_note_wake(target);   // item 11: caught-note twin
    }
    w->result = (rc == 0) ? 1 : -1;
    if (rc != 0) w->err = (s64)rc;
    return 1;
}

// The CROSS arm: the syscall's own answer for a post to some other Proc.
//
// Cross-Proc post: walk the proc tree via proc_for_each, which runs its
// callback under g_proc_table_lock. The find + permission check + post happen
// inside the callback so the target Proc cannot be reaped + freed
// mid-operation. Lock order: proc_table_lock -> q->lock -> poll_list.lock ->
// (drop q->lock, still hold proc_table_lock) -> rendez.lock. None of those
// reverse-takes proc_table_lock so the chain is acyclic.
static s64 postnote_cross(struct Proc *caller, int target_pid, const char *name) {
    // The name is judged before the target is looked for, as the phenotype's
    // kill judges its signal before its walk: the walk answers a dead child 0
    // without reaching notes_post's gates, so a name they refuse is refused
    // here, whatever the target's state. A NULL name is the probe, which the
    // walk answers after the gate without posting.
    if (name && !notes_name_user_postable(name)) return -(s64)T_E_INVAL;

    struct postnote_walk_ctx wctx = {
        .target_pid = target_pid,
        .caller     = caller,
        .name       = name,
        .result     = 0,
        .err        = 0,
    };
    (void)proc_for_each(postnote_walk_cb, &wctx);
    if (wctx.result == 1) return 0;
    if (wctx.result == 0) return -(s64)T_E_SRCH;   // no Proc has that pid
    // Every refusing arm of the walk sets err; a refusal without one must
    // still read as a refusal, never as the 0 of success.
    return wctx.err ? wctx.err : -(s64)T_E_INVAL;
}

#ifdef KERNEL_TESTS
// Test support: drives the REAL cross arm, the function the syscall
// calls, rather than a reimplementation the test could quietly drift from.
// Returns the syscall's own answer: 0, or a negative errno.
s64 sys_postnote_cross_for_test(struct Proc *caller, int target_pid,
                                const char *name) {
    return postnote_cross(caller, target_pid, name);
}
#endif

// The probe: kill(pid, 0), an empty name (operator vote 2026-10-14 #6). Self
// needs no gate; another pid gets the cross arm's walk with no name, which
// answers the gate's verdict and posts nothing. It discloses no more than a
// post does: a post names ESRCH and EACCES the same way.
static s64 postnote_probe(struct Proc *p, u64 pid_raw) {
    s32 target_pid = 0;
    if (!sys_s32_arg(pid_raw, &target_pid))          return -(s64)T_E_INVAL;
    if (target_pid == p->pid || target_pid == 0)     return 0;
    return postnote_cross(p, target_pid, NULL);
}

// Test support, as sys_postnote_cross_for_test.
#ifdef KERNEL_TESTS
s64 sys_postnote_probe_for_test(struct Proc *caller, u64 pid_raw) {
    return postnote_probe(caller, pid_raw);
}
#endif // KERNEL_TESTS

// The SELF arm, extracted from sys_postnote_handler so it has a name a test can
// call (aux#253). The handler resolves `p` from current_thread(); everything
// after that resolution uses only `p` and the validated name, so the arm splits
// cleanly here and the syscall keeps driving THIS function rather than a copy.
//
// Returns the syscall's own value: 0 posted-or-killed, else notes_post's errno.
// A self-chosen snare death never reaches here: it needs the caller's exception
// frame, which the syscall entry holds and the phenotype's shell holds.
static s64 postnote_self(struct Proc *p, const char *name) {
    // Unlike the cross arm we are not already under g_proc_table_lock, so take
    // it around the cascade. `p` is self and cannot be reaped while running it.
    irq_state_t s = proc_table_lock_acquire();
    bool killed = postnote_kill_cascade_locked(p, name);
    proc_table_lock_release(s);
    if (killed) return 0;

    int rc = notes_post(p, name, 0u, p, false);
    // LS-5c (P3-terminate): a self-post of `interrupt` in a multi-thread Proc
    // may arm the terminate latch while a PEER thread is blocked in a rendez
    // sleep -- wake the peers so they unwind to their tails (the posting thread
    // itself is running and reaches its own tail at this syscall's return). The
    // wakes walk p->threads under p->threads_lock, which they take themselves;
    // `p` is self, so nothing reaps it here. Only when a latch armed (a benign
    // pre-check -- each wake re-validates under its own internal gate).
    if (rc == 0 && (proc_intr_terminate_pending(p) || proc_caught_note_pending(p))) {
        proc_interrupt_terminate_wake(p);
        proc_caught_note_wake(p);   // item 11: caught-note twin
    }
    return (s64)rc;
}

#ifdef KERNEL_TESTS
// Test support, the sys_postnote_cross_for_test twin: drives the REAL self arm
// with an explicit caller, because the production entry takes its target from
// current_thread() and a kernel unit test's current thread is the harness's.
s64 sys_postnote_self_for_test(struct Proc *caller, const char *name) {
    return postnote_self(caller, name);
}
#endif

// A post's name, from the caller's memory into buf: 0, or the syscall's errno.
static s64 postnote_copy_name(u64 name_va, u64 name_len_raw, char buf[NOTE_NAME_MAX]) {
    if (name_len_raw == 0) return -(s64)T_E_INVAL;
    if (name_len_raw > NOTES_POSTNOTE_NAME_MAX) return -(s64)T_E_INVAL;
    if (name_va == 0) return -(s64)T_E_FAULT;
    if (name_va >= UACCESS_USER_VA_TOP) return -(s64)T_E_FAULT;
    if (name_va + name_len_raw > UACCESS_USER_VA_TOP) return -(s64)T_E_FAULT;

    for (u32 i = 0; i < NOTE_NAME_MAX; i++) buf[i] = 0;
    for (u32 i = 0; i < (u32)name_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(name_va + i, &b) != 0) return -(s64)T_E_FAULT;
        // Reject embedded NUL and non-printable bytes. notes_post checks
        // the name against g_known_notes and refuses the kernel-only
        // ones; this only turns obvious garbage away at the boundary.
        if (b == 0) return -(s64)T_E_INVAL;
        if (b < 0x20 || b > 0x7e) return -(s64)T_E_INVAL;
        buf[i] = (char)b;
    }
    buf[(u32)name_len_raw] = 0;
    return 0;
}

static s64 sys_postnote_handler(struct exception_context *ctx, u64 pid_raw,
                                 u64 name_va, u64 name_len_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    struct Proc *p = t->proc;

    if (name_len_raw == 0) return postnote_probe(p, pid_raw);

    char buf[NOTE_NAME_MAX];
    s64 name_err = postnote_copy_name(name_va, name_len_raw, buf);
    if (name_err) return name_err;

    s32 target_pid = 0;
    if (!sys_s32_arg(pid_raw, &target_pid))          return -T_E_INVAL;

    // Fast-path self-post: we ARE the target. No lookup needed; the Proc
    // can't be freed while we're running it. pid_raw == 0 is the
    // self-post sentinel (P6-pouch-signals sub-chunk 13b): pouch's
    // raise() has no userspace getpid path at v1.0, so it passes 0 and
    // relies on this kernel-side mapping. POSIX semantics: kill(0, sig)
    // means "send to every process in the calling process's group". The
    // gate admits one Proc at a time (a group post is the tty path's
    // notes_post_pgrp, never this call), so the sentinel reaches only the
    // caller: a divergence for a caller whose group has other members. The
    // sentinel is documented as ABI in
    // kernel/include/thylacine/syscall.h (SYS_POSTNOTE docblock).
    //
    // SYS_EXIT_GROUP / kill cross-thread shootdown (ARCH §7.9.1, I-24): a
    // self-kill cascades the whole Proc instead of being refused (the prior
    // `kill -> -EIO`, 13b R1-F9). The caller returns success + self-exits at
    // its own EL0-return die-check before userspace resumes. The arm's body and
    // its lock discipline live on postnote_self; WHY the kill decision is
    // shared with the cross arm (round-2 F4, aux#253) lives on
    // postnote_kill_cascade_locked.
    if (target_pid == p->pid || pid_raw == 0) {
        // A snare death the caller names for itself ends it here, through the
        // fault path, as Pouch's raise(SIGSEGV) must and as the phenotype's
        // kill already does (operator vote 2026-10-14). Posted to anyone else
        // the name is notes_post's to refuse: a fault is never another Proc's
        // to cause.
        const char *snare = notes_self_death_snare(buf);
        if (snare) proc_fault_terminate(snare, ctx->elr);
        return postnote_self(p, buf);
    }

    return postnote_cross(p, target_pid, buf);
}

// SYS_POSTNOTE_TID past its copy. The name is judged before the tid is looked
// for, and the tid before any death, so a pthread_kill naming a thread that has
// gone is ESRCH even for a signal that would end the group. A NULL ctx is the
// test entry, whose current thread is the harness's: a snare death answers 1.
static s64 postnote_tid(struct exception_context *ctx, struct Proc *p, int tid,
                        const char *name) {
    const char *snare = notes_self_death_snare(name);
    bool        kill  = notes_name_is_kill(name);
    if (!snare && !kill && notes_direct_bit(name) < 0) return -(s64)T_E_INVAL;
    if (!proc_holds_tid(p, tid)) return -(s64)T_E_SRCH;
    if (snare) {
        if (!ctx) return 1;
        proc_fault_terminate(snare, ctx->elr);
    }
    if (kill) return postnote_self(p, name);
    return (s64)proc_note_thread(p, tid, name, p);
}

#ifdef KERNEL_TESTS
s64 sys_postnote_tid_for_test(struct Proc *caller, int tid, const char *name) {
    return postnote_tid(NULL, caller, tid, name);
}
#endif

static s64 sys_postnote_tid_handler(struct exception_context *ctx, u64 tid_raw,
                                    u64 name_va, u64 name_len_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;

    char buf[NOTE_NAME_MAX];
    s64 name_err = postnote_copy_name(name_va, name_len_raw, buf);
    if (name_err) return name_err;

    s32 tid = 0;
    if (!sys_s32_arg(tid_raw, &tid)) return -(s64)T_E_INVAL;
    return postnote_tid(ctx, t->proc, tid ? tid : t->tid, buf);
}

// SYS_NOTE_MASK(new_mask, old_mask_out_va) — swap-and-return mask.
static s64 sys_note_mask_handler(u64 new_mask, u64 old_mask_out_va) {
    struct Thread *t = current_thread();
    if (!t) return -1;

    u64 old = t->note_mask;
    t->note_mask = new_mask;

    if (old_mask_out_va != 0) {
        // F7 audit close: bound the END of the 8-byte writeback. The
        // prior code checked only the START, letting the high bytes
        // straddle the user/kernel boundary and (with PAN unconfigured
        // at v1.0) write attacker-controlled bytes (the old mask) into
        // kernel memory. Both bounds + overflow-check now.
        if (old_mask_out_va >= UACCESS_USER_VA_TOP ||
            old_mask_out_va + sizeof(u64) > UACCESS_USER_VA_TOP ||
            old_mask_out_va + sizeof(u64) < old_mask_out_va) {
            // Restore the prior mask on bound failure so the syscall is
            // observably atomic (no half-swap).
            t->note_mask = old;
            return -1;
        }
        // Byte-by-byte uaccess (no u64 primitive at v1.0 — uaccess.h
        // exposes u8 / u32 only).
        const u8 *src = (const u8 *)&old;
        for (u32 i = 0; i < sizeof(u64); i++) {
            if (uaccess_store_u8(old_mask_out_va + i, src[i]) != 0) {
                t->note_mask = old;
                return -1;
            }
        }
    }

    // A mask CLEAR re-pumps delivery — a note that was previously
    // deferred for this Thread may now be deliverable. The actual
    // delivery fires at the next EL0-return tail (which is the syscall
    // return we're about to ret from), so the EL0-return-tail check
    // will see the new mask state. No explicit wake needed here.
    return 0;
}

// =============================================================================
// SYS_BURROW_ATTACH / SYS_BURROW_DETACH — the anonymous-memory syscalls
// (P6-pouch-mem). The v1.0 native memory-growth primitive — ARCHITECTURE.md
// §6.5 Tier 1. SYS_BURROW_ATTACH picks a free VA in the burrow-attach window
// and installs an anonymous RW Burrow; SYS_BURROW_DETACH tears one down.
// =============================================================================
//
// Both run their VMA-list work under p->as->lock, so that the find-gap +
// vma_insert sequence (attach) and the lookup + vma_remove_in sequence (detach)
// are atomic against a sibling thread's. Plain spin_lock (not irqsave): no IRQ
// handler touches a Proc's VMA list, and the critical section never sleeps
// (vma_alloc answers NULL on OOM, never waits). The attach's own allocation is
// outside it: up to BURROW_ATTACH_MAX of zeroing, while every page fault of the
// process would spin.
//
// The _for_proc inners carry the logic with an explicit Proc so the
// kernel test harness can drive them on a fresh proc_alloc'd Proc; the
// SVC handlers are the thin current_thread() wrappers (the
// sys_pipe_for_proc pattern).

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_attach_for_proc(struct Proc *p, u64 length_raw) {
    if (!p)                                          return -1;

    // Bound the request before rounding so length + PAGE_SIZE - 1 below
    // cannot overflow. BURROW_ATTACH_MAX is page-aligned, so the rounded
    // length never exceeds it either.
    if (length_raw == 0)                             return -1;
    if (length_raw > BURROW_ATTACH_MAX)              return -1;

    // Round up to a whole number of pages — the VMA and the Burrow both
    // work in page units.
    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);

    // #65 (I-32): charge this Proc's anon-page floor BEFORE committing the
    // eager allocation. Under as->lock, so the check+charge is atomic against a
    // sibling attach (the cap is exact). A non-TCB Proc over its budget is
    // refused with -ENOMEM here -- it never reaches the allocator. Uncharged on
    // every failure path below + on SYS_BURROW_DETACH.
    //
    // #106: charge what the buddy actually TAKES, not what was asked for. The
    // comment on burrow_create_anon below has always said "power-of-2 rounded"
    // -- the charge just never acted on it, so a Proc attaching 2049-page
    // regions occupied 4096 pages each while being billed 2049. Bounded at 2x,
    // but a floor a Proc can silently stand twice as high as is not the floor
    // I-32 claims. burrow_backing_pages IS the allocator's own answer; the
    // uncharge at detach recomputes it from the same length.
    //
    // Fits u32: length is bounded by BURROW_ATTACH_MAX (256 MiB) above, whose
    // rounded page count is 65536.
    u32 npages = (u32)burrow_backing_pages(length);
    spin_lock(&p->as->lock);
    bool charged = proc_page_charge(p, npages);
    spin_unlock(&p->as->lock);
    if (!charged)                                    return -T_E_NOMEM;

    // burrow_create_anon: handle_count = 1 (the construction reference),
    // mapping_count = 0; pages allocated eagerly (power-of-2 rounded).
    struct Burrow *b = burrow_create_anon(length, proc_resource_exempt(p));

    spin_lock(&p->as->lock);
    if (!b) {
        proc_page_uncharge(p, npages);
        spin_unlock(&p->as->lock);
        return -T_E_NOMEM;              // the pool refused: the cap's verdict (audit F10)
    }

    // Pick a free VA — first-fit in the burrow-attach window. The gap is
    // chosen and the VMA installed under one lock hold, so a sibling
    // thread's concurrent attach cannot claim the same gap.
    u64 vaddr;
    if (vma_find_gap(p, length, EXEC_USER_BURROW_BASE,
                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {
        burrow_unref(b);
        proc_page_uncharge(p, npages);
        spin_unlock(&p->as->lock);
        return -1;
    }

    // burrow_map installs the VMA (vma_alloc → burrow_acquire_mapping,
    // mapping_count → 1). Then drop the construction handle: handle_count
    // → 0, mapping_count = 1 keeps the Burrow alive — the exec.c
    // discipline (Tier 1: no handle, the VMA owns the Burrow). On
    // burrow_map failure the construction handle is the only reference;
    // burrow_unref frees the Burrow (mapping_count still 0).
    if (burrow_map(p, b, vaddr, length, VMA_PROT_RW) != 0) {
        burrow_unref(b);
        proc_page_uncharge(p, npages);
        spin_unlock(&p->as->lock);
        return -1;
    }
    // #131/#132: stamp the payer BEFORE dropping the construction handle, so
    // the record exists for every path that can later settle this region --
    // including one in another Proc, after this one has walked away. Recorded
    // only on success: the failure paths above uncharge directly and free the
    // Burrow, so there is nothing left to attribute. The handle goes under this
    // hold: after it a sibling's detach could drop the mapping first, and this
    // drop, which settles nothing, would be the last.
    burrow_charge_record(b, p, npages);
    burrow_unref(b);

    spin_unlock(&p->as->lock);

    // vaddr is in [EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP) — far
    // below the s64 sign bit, so a valid base is never mistaken for -1.
    return (s64)vaddr;
}

static s64 sys_burrow_attach_handler(u64 length_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    return sys_burrow_attach_for_proc(t->proc, length_raw);
}

// The detach admission, in three halves (#199 factored the gate so both detach
// entries share ONE set of shape rules; ARCH 6.5 split the address rule from the
// identity rule). Each writes *length_out only on success (0).
//
// The shape half both detach syscalls share: a non-zero length, a page-aligned
// base, and a span inside the user address space. The length is page-rounded
// the way SYS_BURROW_ATTACH rounds it, so a caller may pass either its original
// request or the rounded span and still match the installed VMA. Overflow-safe:
// vaddr_raw < USER_VA_TOP bounds the subtraction, and a length_raw that passes is
// below 2^47, so the round-up cannot wrap.
static s64 detach_shape_check(struct Proc *p, u64 vaddr_raw, u64 length_raw,
                              u64 *length_out) {
    if (!p)                                          return -1;
    if (length_raw == 0)                             return -1;
    if (vaddr_raw & (PAGE_SIZE - 1))                 return -1;
    if (vaddr_raw >= USER_VA_TOP)                    return -1;
    if (length_raw > USER_VA_TOP - vaddr_raw)        return -1;
    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    if (length > USER_VA_TOP - vaddr_raw)            return -1;
    *length_out = length;
    return 0;
}

// B-1a': every lazy-reservation, decommit, fixed-window and detach length is
// bounded by the window itself; syscall.h spells the bound in the window's own
// numbers (it cannot include exec.h), so the two are pinned equal here.
_Static_assert(BURROW_RESERVE_MAX == EXEC_USER_BURROW_TOP - EXEC_USER_BURROW_BASE,
               "BURROW_RESERVE_MAX must be the burrow window (syscall.h spells it numerically)");

// The address half: the burrow-attach window (F1, P6-pouch-mem-a audit). A
// detach removes by geometry alone, so without a bound a caller could pass the
// coordinates of its own ELF segment, stack, or stack-guard VMA and have them
// dismantled (removing the stack guard silently retires a security page).
// Every kernel-placed region lives in the window and every ELF / stack / guard
// / vDSO VMA sits below it. B-1a': the length is bounded by the window, not by
// BURROW_ATTACH_MAX -- a 4 GiB reservation detaches in one call (the >256 MiB
// refusal that stranded every large lazy region); the window bound is what
// keeps TOP - length from underflowing.
static bool detach_in_window(u64 vaddr, u64 length) {
    if (length > BURROW_RESERVE_MAX)                 return false;
    if (vaddr < EXEC_USER_BURROW_BASE)               return false;
    if (vaddr > EXEC_USER_BURROW_TOP - length)       return false;
    return true;
}

// The identity half (ARCH 6.5, "Detach is decided by identity"): a VMA backed by
// a DMA or MMIO Burrow is detachable wherever it sits. Those two types reach an
// address space only through SYS_DMA_MAP / SYS_MMIO_MAP / SYS_PCI_MAP_BAR -- a
// driver's own placement -- or the weft share of a weave or GPU buffer, which
// the kernel places inside the window anyway; addrspace_clone refuses to fork
// either. No ELF, stack, guard, vDSO or CODE VMA is ever one, so this admits
// nothing the window protected. A window-only rule refused every hardware map a
// driver placed below 4 GiB, and tapestryd's weaves and GPU buffers leaked there
// for the life of the process. Caller holds as->lock -- the same hold the
// removal runs under -- so the type decided here is the type removed; the
// geometry must match exactly, as burrow_unmap will require.
static bool detach_is_hw_map_locked(struct Proc *p, u64 vaddr, u64 length) {
    struct Vma *v = vma_lookup(p, vaddr);
    if (!v || v->vaddr_start != vaddr || v->vaddr_end - vaddr != length)
        return false;
    struct Burrow *b = v->burrow;
    if (!b || b->magic != VMO_MAGIC)                 return false;
    return b->type == BURROW_TYPE_DMA || b->type == BURROW_TYPE_MMIO;
}

// The native detach (SYS_BURROW_DETACH; ARCH 6.5 "Range detach"). B-1a': the
// RANGE form over vma_detach_range_in -- [vaddr, vaddr+length) is removed
// whatever it cuts (a mapping wholly inside goes, one cut at an end is trimmed,
// one the range lies strictly inside is split), holes are fine, and an empty
// range answers 0 (Linux munmap's rule; the exact-match detach this replaced
// answered -1 to a second detach of the same range). The I-32 settlement -- the
// lazy overlap released before the geometry changes, the eager record claimed
// and refunded iff the drop freed the pages or the region lives on only in
// another Proc (#130/#131), a CODE alias refused (I-42) -- lives in the core,
// once, for every caller. The admission is unchanged: a span inside the burrow
// window, or the exact geometry of a DMA / MMIO map wherever it sits (the
// identity rule). The ABI stays 0 / -1; the phenotype row carries the errno.
VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_detach_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw) {
    u64 length;
    if (detach_shape_check(p, vaddr_raw, length_raw, &length) != 0)
        return -1;
    if (detach_in_window(vaddr_raw, length))
        return burrow_detach_range(p, vaddr_raw, length) == 0 ? 0 : -1;
    struct vma_dead gone = { 0 };
    int rc = -1;
    spin_lock(&p->as->lock);
    if (detach_is_hw_map_locked(p, vaddr_raw, length))
        rc = vma_detach_range_in(p->as, proc_resource_exempt(p), p,
                                 vaddr_raw, length, 0, &gone);
    spin_unlock(&p->as->lock);
    // D-3c F1: the possibly-sleeping frees (a FILE Burrow's spoor_clunk) run
    // with no lock held.
    vma_dead_finish(&gone);
    return rc == 0 ? 0 : -1;
}

// #199 / B-1a': the phenotype munmap (VIV_LINUX_MUNMAP). Linux semantics inside
// the burrow window -- the same range core, with the errno passed through: the
// detach's INVAL (shape), ACCES (a CODE region) or NOMEM (no headroom to
// split). Outside the window the row is not served: every ELF, stack, guard and
// vDSO mapping lives below it, and a munmap there is declined (NOSYS) rather
// than faked, exactly as before.
VISIBLE_IF_KERNEL_TESTS
s64 sys_munmap_range_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw) {
    u64 length;
    if (detach_shape_check(p, vaddr_raw, length_raw, &length) != 0)
        return -(s64)T_E_INVAL;
    if (!detach_in_window(vaddr_raw, length))
        return -(s64)T_E_NOSYS;
    return burrow_detach_range(p, vaddr_raw, length);
}

static s64 sys_burrow_detach_handler(u64 vaddr_raw, u64 length_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    return sys_burrow_detach_for_proc(t->proc, vaddr_raw, length_raw);
}

// =============================================================================
// Overcommit / I-32 (ARCH §6.5 "The overcommit model"): the demand-zero lazy attach
// + decommit. The eager SYS_BURROW_ATTACH / SYS_BURROW_DETACH above are byte-
// unchanged; these are additive (SYS_BURROW_ATTACH_LAZY = 83 / SYS_BURROW_DECOMMIT =
// 84). The contract reaches every program through the two malloc substrates
// (libthyla-rs sysAlloc + the pouch boundary-line mmap) + the Go runtime's
// sysReserve/sysUnused (#321).
// =============================================================================

// The lazy anonymous reservation SYS_BURROW_ATTACH_LAZY and SYS_BURROW_RESERVE
// (and the phenotype anon mmap, through the latter) all make: placed first-fit
// in the burrow window, then served by extending an adjacent lazy mapping over
// it (ARCH 6.5, adjacent anonymous mappings merge) or, when none qualifies, by
// a fresh Burrow and VMA. The placement is the same either way; only the
// representation differs. No page charge here -- a reservation commits and
// charges per page at fault, so page_count tracks true RSS -- and the mapping's
// ceiling is `ceiling` whatever `prot` it starts at: RW for every reservation
// (ARCH 6.5: the reserve-then-commit idiom; an extended neighbour has that
// ceiling already, as part of what qualified it), READ for a shared /dev/zero
// map through a descriptor not open for writing (VIVARIUM 6.21). `shared` mints
// the anonymous memory a fork shares (votes 117 + 119), paid by this space; it
// never extends a neighbour, and neither does a ceiling below RW (an extension
// would take the neighbour's). Returns the address, or -T_E_NOMEM.
static s64 lazy_reserve_core(struct Proc *p, u64 length, u64 align, u32 prot,
                             u32 ceiling, bool shared) {
    spin_lock(&p->as->lock);
    u64 vaddr;
    if (vma_find_gap_aligned(p, length, align, EXEC_USER_BURROW_BASE,
                             EXEC_USER_BURROW_TOP, &vaddr) != 0) {
        spin_unlock(&p->as->lock);
        return -(s64)T_E_NOMEM;
    }
    // An extension adds no VMA; it may grow the neighbour's pagemap, whose
    // nodes are charged like a fault's.
    if (!shared && ceiling == VMA_PROT_RW &&
        vma_extend_anon_in(p->as, proc_resource_exempt(p), vaddr, length, prot,
                           EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP) == 0) {
        spin_unlock(&p->as->lock);
        return (s64)vaddr;
    }
    // A fresh mapping: the VMA-count cap inside burrow_map bounds the free
    // reservation. A shared one carries its payer record from birth, so the
    // map below marks this space's mapping the payer's.
    struct Burrow *b = shared
        ? burrow_create_anon_shared(length, p->as, proc_resource_exempt(p))
        : burrow_create_anon_lazy(length);
    if (!b) {
        spin_unlock(&p->as->lock);
        return -(s64)T_E_NOMEM;
    }
    // burrow_map installs the VMA (mapping_count -> 1, the VMA charged); the
    // construction handle is dropped after. On a refusal (overlap / VMA cap /
    // OOM) that handle is the only ref, and freeing an EMPTY lazy Burrow never
    // sleeps (no Spoor, no pages; a shared one's empty record refunds nothing
    // under a spinlock), so that drop may stay under the lock.
    if (burrow_map(p, b, vaddr, length, prot) != 0) {
        burrow_unref(b);
        spin_unlock(&p->as->lock);
        return -(s64)T_E_NOMEM;
    }
    // vma_alloc set the ceiling to the mint prot (the safe default for every
    // OTHER mint); set it under the same lock hold, before anything can
    // observe the mapping.
    struct Vma *nv = vma_lookup(p, vaddr);
    if (nv) vma_set_prot_max(nv, ceiling);
    // The construction handle goes in the same hold, so a reservation a sibling
    // thread places beside this one never finds the Burrow named by a handle and
    // mints where it would extend (ARCH 6.5): the mapping shape does not depend
    // on scheduling. The mapping holds the Burrow, so this drop cannot free it.
    burrow_unref(b);
    spin_unlock(&p->as->lock);
    return (s64)vaddr;
}

// SYS_BURROW_ATTACH_LAZY: the demand-zero twin of sys_burrow_attach_for_proc --
// the lazy reservation at RW, every refusal answered -1 as this call always
// has.
VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_attach_lazy_for_proc(struct Proc *p, u64 length_raw) {
    if (!p)                                          return -1;
    if (length_raw == 0)                             return -1;
    // BURROW_RESERVE_MAX is the whole burrow window (B-1a'), NOT the eager
    // BURROW_ATTACH_MAX: a lazy reservation commits no data pages and, with the
    // pagemap, no metadata until a slot is touched. page_count (at fault: pages
    // and nodes) + PROC_VMA_MAX bound the real resource use, never the
    // reservation's byte size.
    if (length_raw > BURROW_RESERVE_MAX)             return -1;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    s64 r = lazy_reserve_core(p, length, 0, VMA_PROT_RW, VMA_PROT_RW, false);
    return r < 0 ? -1 : r;
}

// DISTRO D-3: the FILE mmap arm. A read-only / executable file-backed
// MAP_PRIVATE mapping, demand-paged through the SAME BURROW_TYPE_FILE machinery
// exec has used since REVENANT -- and through the same qid-keyed Image cache, so
// one copy of a library's text serves every container that maps it. This is the
// arc's headline composition: nothing new pages the file in, only a new door to
// the machinery that already did.
//
// The I-36 conditions are re-satisfied here rather than inherited, because this
// is a NEW entry to the fault arm and I-36's premise ("kernel-internal") is what
// D-3 relaxes. Taking them in order: (1) install-once is the pagemap's, unchanged;
// (2) the page-in is death-interruptible by inheritance from dev9p's read, and
// reachable from mmap now rather than only from exec -- the same unwind either
// way, since the fault arm does not know which entry created the Burrow;
// (3) fail-close on I/O error is file_demand_page_single's FAULT_USER_BUS;
// (4) W^X holds because PROT_WRITE cannot reach here (vivarium_mmap_file_decide
// refuses it) and vma_alloc rejects W+X independently; (5) I-cache sync is the
// fault arm's, keyed on the Burrow's exec class (the Image key's `exec`), which
// vma_args_ok requires of any executable mapping; (6) Image-cache eviction safety is
// unchanged; (7) pin-at-map replaces pin-at-exec -- the Burrow adopts a Spoor ref
// for its whole life, so the guest closing the fd cannot pull the backing file
// out from under a resident mapping.
//
// I-32: the demand-paged FILE pages keep the R-5 uncharged-at-v1.0 posture (a
// cached image's are shared, so charging them per-mapper would count one physical
// page N times; a private image's (vote 114) are shared with nobody, and ride the
// same posture bounded by the mapping that holds them -- whether to charge those
// per page is enqueued); each leaf a fault installs IS charged, and the VMA-count
// axis is charged inside vma_insert. The per-page slot table is
// the pagemap (B-1a'): a FILE Burrow's nodes are uncharged like its pages, but
// they exist only as slots fill -- at most one per 512 resident pages plus a
// root -- so the kernel memory a mapping costs follows what was paged in, never
// `length` (task #191's uncharged array proportional to `length` went with the
// array). The cap below stays BURROW_ATTACH_MAX (256 MiB): a file mapping's span
// is the file's, and measured, the largest library in a stock Alpine rootfs is
// libcrypto.so.3 at ~4.2 MiB of map span, so the cap is ~60x real need.
//
// exec_map_vouched (#217) -- may this file's bytes become EXECUTABLE pages?
//
// The one place the MNOEXEC rule is spelled, called by every site that turns a
// file into executable pages: both phenotype mmap arms and exec's own name
// resolution. It deliberately does NOT live inside image_lookup_or_create, the
// shared chokepoint both mmap arms funnel through -- that cache is keyed on
// (spoor identity, offset, length, exec) and NOT on the Territory, so a hit
// seeded by a Proc that may exec-map would hand the same executable Burrow to a
// Proc whose namespace forbids it. The verdict is per-namespace; the cache is
// global; so the check belongs strictly before the cache, in the caller.
static bool exec_map_vouched(struct Proc *p, const struct Spoor *sp) {
    if (!p || !sp || !sp->dev) return false;
    // THE FLOOR (#217 F1). Only a Dev that serves real file content may back
    // executable pages at all. This is NOT redundant with the mount check below
    // -- it is what catches the class the mount check structurally cannot:
    // devenv stamps, at walk time, the env devno of the Proc whose walk resolved
    // the name, so a container's
    // /env files never share (dc, devno) with the /env mount source viv
    // installed, and no MNOEXEC flag can ever cover them. An environment
    // variable is not code; nor is a /proc field, a /srv endpoint or a console.
    if (!sp->dev->may_back_exec) return false;
    if (sp->qid.type & QTPOLL)   return false;        // see spoor_backs_mapping
    // A confined Proc runs the program it was given and no other code. What vouches for
    // a file is a mount, and it has none but those it makes for itself.
    if (proc_confined(p)) return false;
    // THE REFINEMENT. Among Devs that may, a specific mount can still be marked
    // MNOEXEC by whoever composed the namespace.
    return !mount_noexec_covers_file(p->territory, sp);
}

// A file mapping's descriptor, Linux's fget half: one naming nothing, or opened
// O_PATH (#81: a navigation handle carries no byte-I/O authority, and a mapping
// is byte I/O by another name), is NULL -- the caller's EBADF. Whether it is
// open for reading, and for writing, is reported, not judged: Linux asks that
// later (do_mmap's FMODE_READ and, for a shared map, FMODE_WRITE, after the
// length and window checks), so the phenotype judges it where Linux does.
// Returns a REF-HELD Spoor the caller spoor_clunks.
static struct Spoor *sys_get_mapping_spoor(struct Proc *p, u64 fd_raw, bool *readable,
                                           bool *writable) {
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(fd_raw), &hh) < 0)  return NULL;
    struct Spoor *sp = (struct Spoor *)hh.obj;
    if (hh.kind != KOBJ_SPOOR || (sp->flag & CWALKONLY)) {
        handle_put(&hh);
        return NULL;
    }
    *readable = (hh.rights & RIGHT_READ) != 0;
    *writable = (hh.rights & RIGHT_WRITE) != 0;
    return sp;                                       // ref TRANSFERRED to the caller
}

// Both halves at once, for the native door: EBADF as above; one not open for
// reading is EACCES (ERRORS.md: a missing right is ACCES; vote 116). Returns a
// REF-HELD Spoor the caller spoor_clunks, or NULL with *err set.
static struct Spoor *sys_lookup_mapping_spoor(struct Proc *p, u64 fd_raw, s64 *err) {
    bool readable = false, writable = false;
    struct Spoor *sp = sys_get_mapping_spoor(p, fd_raw, &readable, &writable);
    if (!sp) {
        *err = -(s64)T_E_BADF;
        return NULL;
    }
    if (!readable) {
        spoor_clunk(sp);
        *err = -(s64)T_E_ACCES;
        return NULL;
    }
    return sp;
}

// The non-fixed file window: the length and the file range it names. Shared by
// the native door (which asks it before the descriptor) and the phenotype
// (which asks it after, in Linux's order). `*length_out` is written on success.
static s64 mmap_file_window(u64 length_raw, u64 offset, u64 *length_out) {
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    if (length_raw > BURROW_ATTACH_MAX)              return -(s64)T_E_NOMEM;
    if (offset & (u64)(PAGE_SIZE - 1))               return -(s64)T_E_INVAL;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    // A mapping whose file window would wrap past the end of the address space
    // cannot be described; refuse before it reaches the Burrow's own guards.
    if (offset + length < offset)                    return -(s64)T_E_INVAL;
    *length_out = length;
    return 0;
}

static s64 mmap_file_body(struct Proc *p, struct Spoor *sp, u64 length,
                          bool exec, u64 offset);

// Whether a page can be filled from this open at all. A conversation (QTPOLL: a
// terminal, a socket's data, a readiness file) has no bytes at an offset: a read of it
// takes a message, or waits for the keyboard, and the fault that made the read would
// wait with it. Linux has no mmap for these either, and says ENODEV.
static bool spoor_backs_mapping(const struct Spoor *sp) {
    return sp->dev->may_back_mapping && !(sp->qid.type & QTPOLL);
}

// Returns the mapped VA, or a negated T_E_* the caller passes straight out.
VISIBLE_IF_KERNEL_TESTS
s64 sys_mmap_file_for_proc(struct Proc *p, u64 fd_raw, u64 length_raw,
                           bool exec, u64 offset) {
    if (!p)                                          return -(s64)T_E_INVAL;
    u64 length = 0;
    s64 werr = mmap_file_window(length_raw, offset, &length);
    if (werr != 0)                                   return werr;

    // T_RIGHT_READ, not T_RIGHT_EXEC, and deliberately: there is no per-handle
    // execute right on a Spoor to demand, so requiring one would fail every
    // mapping. READ is the right authority for the BYTES.
    //
    // What READ alone does not authorize is turning those bytes into CODE, and
    // this comment used to claim otherwise -- "exactly the authority whose
    // result the guest can already obtain with pread(2), so the mapping grants
    // nothing new". That is false in the case that matters: pread yields the
    // bytes as DATA, this yields them as an executable page, and exec (the
    // other way to run them) walks OEXEC and REFUSES a file carrying no X bit.
    // The mapping grants authority exec withholds. What closes the gap is the
    // MNOEXEC vouching below (#217, ARCH 6.5); the wording is corrected here
    // rather than left standing as the in-code twin of a premise the D-close
    // arc round already falsified in scripture.
    // #844: the ref is TRANSFERRED to us, and the body consumes it.
    // An O_PATH handle (#81) is refused here too, as EBADF.
    s64 derr;
    struct Spoor *sp = sys_lookup_mapping_spoor(p, fd_raw, &derr);
    if (!sp)                                         return derr;
    return mmap_file_body(p, sp, length, exec, offset);
}

// The non-fixed arm past its descriptor and window: CONSUMES `sp` (spoor_clunk
// on every path). Its callers have judged the window and the descriptor, each
// in its own order.
static s64 mmap_file_body(struct Proc *p, struct Spoor *sp, u64 length,
                          bool exec, u64 offset) {
    // A PLAIN FILE only. A directory has no byte stream to page from; a symlink
    // must be followed, not mapped (the #184 discipline, where the twin's
    // "a symlink fid is not byte-I/O-able" safety argument turned out FALSE
    // against Stratum's h_lopen -- so this gate is explicit rather than assumed);
    // an append-only file's byte positions are not stable under a concurrent
    // writer, which is precisely what a demand-paged mapping assumes.
    if (sp->qid.type & (QTDIR | QTSYMLINK | QTAPPEND)) {
        spoor_clunk(sp);
        return -(s64)T_E_INVAL;
    }
    // #217: the MNOEXEC vouching. Only the EXEC request is gated -- a read-only
    // file mapping off a noexec mount stays legal, exactly as on Linux, because
    // noexec restricts what may become code and not what may be read. T_E_PERM
    // matches what Linux answers for the same refusal (path_noexec + VM_EXEC).
    if (exec && !exec_map_vouched(p, sp)) {
        spoor_clunk(sp);
        return -(s64)T_E_PERM;
    }
    // Positional reads are the whole mechanism: every page-in is a read at an
    // explicit offset. A Dev with no read slot cannot serve one, and the fault
    // arm's answer would be a snare:bus at first touch -- report it now, where
    // the guest gets an errno instead of a fault.
    if (!sp->dev || !sp->dev->read) {
        spoor_clunk(sp);
        return -(s64)T_E_INVAL;
    }
    // After the exec floor, as Linux checks noexec before a missing mmap.
    if (!spoor_backs_mapping(sp)) {
        spoor_clunk(sp);
        return -(s64)T_E_NODEV;
    }

    // #194 (I-32): the backing size is REQUIRED on this guest-facing arm -- it
    // is what lets the fault arm refuse pages wholly past EOF (Linux SIGBUS
    // semantics) instead of minting uncharged demand-zero memory bounded only
    // by BURROW_ATTACH_MAX x PROC_VMA_MAX. A Dev that cannot answer -- or a
    // hostile near-2^64 size, which the predicate also excludes -- is refused
    // outright; only exec (kernel-driven, over the immutable baked ramfs) may
    // admit an unknown size, and that policy lives at ITS call site.
    // The probe's version keys the Image (LARDER-DESIGN 12.6): the descriptor's
    // own is from its open, older than a write on this client since.
    u32 vers = sp->qid.vers;
    u64 file_limit = spoor_file_size_vers(sp, &vers);
    if (!burrow_file_limit_known(file_limit)) {
        spoor_clunk(sp);
        return -(s64)T_E_IO;
    }

    // image_lookup_or_create CONSUMES one Spoor ref on every success path
    // (adopted into the new Burrow on a miss, clunk'd as redundant on a hit) and
    // consumes NOTHING on a NULL return. Hand it a FRESH ref so our own stays
    // ours to drop, exactly as map_file_backed does.
    spoor_ref(sp);
    struct Burrow *b = image_lookup_or_create_at(sp, offset, (size_t)length, exec,
                                                 file_limit, p->as,
                                                 proc_resource_exempt(p), vers);
    if (!b) {
        spoor_clunk(sp);                 // the fresh ref it did not consume
        spoor_clunk(sp);                 // ours
        return -(s64)T_E_NOMEM;
    }
    spoor_clunk(sp);                     // ours; the Burrow holds the pin now

    // R for rodata, R+X for text. Never writable -- the decide arm refused
    // PROT_WRITE, and vma_alloc would reject W+X anyway (I-12, two independent
    // gates).
    u32 prot = exec ? (u32)(VMA_PROT_READ | VMA_PROT_EXEC) : (u32)VMA_PROT_READ;

    spin_lock(&p->as->lock);
    u64 vaddr;
    if (vma_find_gap(p, length, EXEC_USER_BURROW_BASE,
                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {
        spin_unlock(&p->as->lock);
        // After the unlock: a private or bypass image's last ref frees it, and
        // that may sleep in spoor_clunk (a cached one stays cached, idle).
        burrow_unref(b);
        return -(s64)T_E_NOMEM;
    }
    if (burrow_map(p, b, vaddr, length, prot) != 0) {
        spin_unlock(&p->as->lock);
        burrow_unref(b);
        return -(s64)T_E_NOMEM;
    }
    spin_unlock(&p->as->lock);
    // Drop the construction handle OUTSIDE as->lock (#193): the new mapping
    // keeps the image alive (I-7 dual count), with the cache's own ref for a
    // cached image. For a private or bypass image this unref leaves the
    // mapping as the only holder, and on any path where it is the last ref
    // burrow_free_internal -> spoor_clunk may sleep, the same leaf-lock rule
    // file_demand_page_slow states; dropping after the unlock keeps that safe
    // without a non-local argument, as the failure paths above do.
    burrow_unref(b);

    // A user VA is below 2^47, so this can never be mistaken for the [-4095,-1]
    // errno band a Linux caller checks.
    return (s64)vaddr;
}

// DISTRO D-3b: the shared front half of both MAP_FIXED arms -- validate the
// window and convert the Linux prot word to VMA_PROT_*. Split out because the
// two arms differ only in where the backing comes from, and duplicating the
// bounds would be exactly the "the fix that exists on site N stops you asking
// about site N+1" trap. `*prot_out` is written only on success.
static s64 mmap_fixed_window(u64 addr, u64 length_raw, u32 pr,
                             u64 *length_out, u32 *prot_out) {
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    if (length_raw > BURROW_RESERVE_MAX)             return -(s64)T_E_NOMEM;
    if (addr == 0 || (addr & (u64)(PAGE_SIZE - 1)))  return -(s64)T_E_INVAL;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    if (addr + length < addr)                        return -(s64)T_E_INVAL;
    // B-1a': the burrow window, both ends. A fixed mapping below
    // EXEC_USER_BURROW_BASE could never be unmapped (the munmap row is
    // window-confined), so the vivarium declines such a request up front
    // (fixed_addr_ok); this is the kernel half of the same rule, plus the end
    // bound the 256 MiB length cap used to imply.
    if (addr < EXEC_USER_BURROW_BASE)                return -(s64)T_E_NOMEM;
    if (addr > EXEC_USER_BURROW_TOP - length)        return -(s64)T_E_NOMEM;

    u32 prot = 0;
    if (pr & VIV_PROT_READ)  prot |= (u32)VMA_PROT_READ;
    // PROT_WRITE alone maps RW, as Linux/AArch64 does (no write-only AP) and
    // as the non-fixed anon arm and the mprotect arm already do; without the
    // promotion vma_alloc's W-without-R refusal surfaced as ENOMEM for a legal
    // request once B-1a admitted the word (audit F4).
    if (pr & VIV_PROT_WRITE) prot |= (u32)(VMA_PROT_READ | VMA_PROT_WRITE);
    if (pr & VIV_PROT_EXEC)  prot |= (u32)VMA_PROT_EXEC;

    *length_out = length;
    *prot_out   = prot;
    return 0;
}

// DISTRO D-3b: the EAGER PRIVATE COPY -- a writable MAP_FIXED file window served
// as anonymous memory pre-filled from the file. The alternative (copy-on-write
// over the shared Image-cache pages) is rejected in the header: it would make
// one container's writes a correctness question about another container's view
// of the same library.
//
// Charged, unlike the demand-paged read-only arm (task #194): burrow_lazy_populate
// takes the I-32 page charge for the whole run up front, so an over-cap request
// is refused whole rather than half-populated, and a guest cannot mint free
// pages here by naming a huge length.
//
// A SHORT READ IS NOT AN ERROR. The window legitimately extends past the file's
// data -- arm 2's length comes from p_memsz, not p_filesz -- and those pages must
// read as zero, which is exactly what the untouched KP_ZERO slots already are.
// Only a NEGATIVE read (I/O error, or a death-interruptible unwind) fails.
//
// Give back what a populate charged and drop the Burrow: its footprint, which is the pages
// and the pagemap nodes that index them, and which nothing but the populate has added to while
// the Burrow is unmapped. The exec twin is lazy_populate_unwind (kernel/exec.c), whose address
// space goes with the failure; the pairing lives beside the populate rather than in each caller
// for the same #106/#130 reason it does there.
// `exempt` is deliberately absent: addrspace_charge_pages COUNTS regardless of
// exemption (exemption bypasses the CAP, not the accounting), so the uncharge
// must be unconditional to stay paired.
static void mmap_eager_unwind(struct AddrSpace *as, struct Burrow *b) {
    u32 paid = burrow_lazy_footprint(b);
    spin_lock(&as->lock);                // the stated precondition of the counter ops
    addrspace_uncharge_pages(as, paid);
    spin_unlock(&as->lock);
    burrow_unref(b);
}

// THE CHARGE IS THE CALLER'S THE MOMENT POPULATE SUCCEEDS (#197, the L-7 F4
// contract at a new call site). burrow_lazy_populate charges the whole run
// against `as` on success and NOTHING gives it back later: the pages go with the
// Burrow's last unref, but the counter does not -- there is no uncharge anywhere
// in the Burrow free path (grep addrspace_uncharge_pages: only populate's own
// failure arm and burrow_decommit). So every failure PAST the populate has to
// unwind the counter by hand, exactly as exec's lazy_populate_unwind does, or
// `as->page_count` stops meaning true RSS (ARCH section 6.5).
//
// Returns the Burrow with ONE handle ref for the caller, or NULL. Does not
// consume `sp`. On NULL, the charge has been fully returned.
static struct Burrow *mmap_eager_copy(struct AddrSpace *as, bool exempt,
                                      struct Spoor *sp, u64 offset, u64 length) {
    struct Burrow *b = burrow_create_anon_lazy((size_t)length);
    if (!b) return NULL;

    size_t npages = (size_t)(length / PAGE_SIZE);
    if (burrow_lazy_populate(as, exempt, b, 0, npages) != 0) {
        burrow_unref(b);                 // populate self-unwinds its own charge
        return NULL;
    }

    // burrow_lazy_slot_kva's precondition holds: this Burrow is not mapped into
    // any address space and is unreachable from a second thread until the caller
    // maps it, so the raw slot pointer cannot be freed under us.
    for (size_t slot = 0; slot < npages; slot++) {
        // The reads need not sleep: the pages may all be cached.
        if (slot > 0 && sched_loop_pause(slot - 1)) { mmap_eager_unwind(as, b); return NULL; }
        u8 *kva = (u8 *)burrow_lazy_slot_kva(b, slot);
        if (!kva) { mmap_eager_unwind(as, b); return NULL; }
        size_t got = 0;
        while (got < (size_t)PAGE_SIZE) {
            long n = sp->dev->read(sp, kva + got, (long)(PAGE_SIZE - got),
                                   (s64)(offset + slot * PAGE_SIZE + got));
            // The reachable failure: a 9P I/O error, or a death-interruptible
            // unwind partway through a multi-page copy.
            if (n < 0) { mmap_eager_unwind(as, b); return NULL; }
            if (n == 0) goto eof;                          // past the data
            got += (size_t)n;
        }
    }
eof:
    return b;
}

#ifdef KERNEL_TESTS
// #197's regression drives this directly: the leak lives entirely inside it,
// and reaching it through the syscall shell would need a handle-table fixture
// that tests the lookup rather than the charge pairing.
struct Burrow *mmap_eager_copy_for_test(struct AddrSpace *as, bool exempt,
                                        struct Spoor *sp, u64 offset, u64 length) {
    return mmap_eager_copy(as, exempt, sp, offset, length);
}
#endif

// DISTRO D-3b arm 2 (dynlink.c:842): a fd-backed MAP_FIXED overlay. Non-writable
// windows ride the shared Image cache exactly as D-3a does; a writable one gets
// the eager private copy above. Returns `addr` on success (MAP_FIXED's contract:
// the requested address or nothing).
// The fixed arm's window and file range, shared like mmap_file_window. Both
// outputs are written only on success.
static s64 mmap_fixed_file_window(u64 addr, u64 length_raw, u32 pr, u64 offset,
                                  u64 *length_out, u32 *prot_out) {
    if (offset & (u64)(PAGE_SIZE - 1))               return -(s64)T_E_INVAL;
    u64 length; u32 prot;
    s64 werr = mmap_fixed_window(addr, length_raw, pr, &length, &prot);
    if (werr != 0)                                   return werr;
    if (offset + length < offset)                    return -(s64)T_E_INVAL;
    *length_out = length;
    *prot_out   = prot;
    return 0;
}

static s64 mmap_fixed_file_body(struct Proc *p, struct Spoor *sp, u64 addr,
                                u64 length, u32 prot, u64 offset);

VISIBLE_IF_KERNEL_TESTS
s64 sys_mmap_fixed_file_for_proc(struct Proc *p, u64 addr, u64 fd_raw,
                                 u64 length_raw, u32 pr, u64 offset) {
    if (!p)                                          return -(s64)T_E_INVAL;
    u64 length = 0; u32 prot = 0;
    s64 werr = mmap_fixed_file_window(addr, length_raw, pr, offset, &length, &prot);
    if (werr != 0)                                   return werr;

    // The same gates as the D-3a arm, and for the same reasons: READ is the
    // authority a mapping consumes; a directory has no byte stream; a symlink
    // must be followed (#184); an append-only file has no stable byte positions;
    // an O_PATH handle carries no byte-I/O authority (#81, EBADF in the lookup);
    // a Dev with no read slot cannot serve a page-in.
    s64 derr;
    struct Spoor *sp = sys_lookup_mapping_spoor(p, fd_raw, &derr);
    if (!sp)                                         return derr;
    return mmap_fixed_file_body(p, sp, addr, length, prot, offset);
}

// The fixed arm past its descriptor and window: CONSUMES `sp`, as
// mmap_file_body does.
static s64 mmap_fixed_file_body(struct Proc *p, struct Spoor *sp, u64 addr,
                                u64 length, u32 prot, u64 offset) {
    if ((sp->qid.type & (QTDIR | QTSYMLINK | QTAPPEND)) ||
        !sp->dev || !sp->dev->read) {
        spoor_clunk(sp);
        return -(s64)T_E_INVAL;
    }
    // #217: the same MNOEXEC vouching as the non-fixed arm, and placed BEFORE
    // the writable/demand-paged split rather than inside the demand-paged
    // branch that is its only exec-capable producer today. Sited by prot alone,
    // it cannot be walked past by a future branch: an arm added below inherits
    // the gate instead of needing to remember it. (W+X cannot arrive here --
    // vma_alloc refuses it -- so testing EXEC before the split loses nothing.)
    if ((prot & (u32)VMA_PROT_EXEC) && !exec_map_vouched(p, sp)) {
        spoor_clunk(sp);
        return -(s64)T_E_PERM;
    }
    // After the exec floor, as in the non-fixed arm.
    if (!spoor_backs_mapping(sp)) {
        spoor_clunk(sp);
        return -(s64)T_E_NODEV;
    }

    bool writable = (prot & (u32)VMA_PROT_WRITE) != 0;
    struct Burrow *b;
    if (writable) {
        b = mmap_eager_copy(p->as, proc_resource_exempt(p), sp, offset, length);
        spoor_clunk(sp);                 // the copy is done; nothing pins the file
        if (!b)                                      return -(s64)T_E_NOMEM;
    } else {
        // #194: same guest-facing fail-closed rule as the non-fixed FILE arm --
        // a demand-paged mapping needs the backing size or it can mint
        // uncharged demand-zero pages past EOF. (The writable branch above
        // needs none: its eager copy is CHARGED whole by populate, and a short
        // read legitimately zero-fills.) NOTE this branch has no producer on
        // the measured rootfs (#195: every arm-2 request is RW), so only unit
        // tests and a future -z separate-code toolchain reach it.
        u32 fx_vers = sp->qid.vers;  // the probe's, as the arm above keys it
        u64 fx_limit = spoor_file_size_vers(sp, &fx_vers);
        if (!burrow_file_limit_known(fx_limit)) {
            spoor_clunk(sp);
            return -(s64)T_E_IO;
        }
        // image_lookup_or_create CONSUMES a Spoor ref on success and none on
        // NULL, so hand it a fresh one and keep ours to drop.
        spoor_ref(sp);
        b = image_lookup_or_create_at(sp, offset, (size_t)length,
                                      (prot & (u32)VMA_PROT_EXEC) != 0, fx_limit,
                                      p->as, proc_resource_exempt(p), fx_vers);
        if (!b) {
            spoor_clunk(sp);             // the fresh ref it did not consume
            spoor_clunk(sp);             // ours
            return -(s64)T_E_NOMEM;
        }
        spoor_clunk(sp);                 // ours; the Burrow holds the pin now
    }

    // D-3c re-audit F5 [P1]: a MAP_FIXED exact-cover REPLACES an existing VMA,
    // whose Burrow may be a FILE image held only by that mapping, {h:0,m:1} (a
    // private image, vote 114 -- every unlatched 9P file -- or a cache bypass)
    // whose free reaches a possibly-sleeping spoor_clunk. burrow_map_fixed hands
    // that dead Burrow back via `gone` instead of freeing it under as->lock;
    // we free it here, past the unlock (the F1 deferred-free pattern).
    struct vma_gone gone = { 0 };
    int rc = burrow_unmap_ahead(p, addr, length);
    if (rc == 0) {                                   // and as->lock is held
        rc = burrow_map_fixed(p, b, addr, (size_t)length, prot, /*offset=*/0, &gone);
        spin_unlock(&p->as->lock);
        burrow_gone_end(p->as, &gone);
    }
    // OUTSIDE the lock, unlike the D-3a arm (task #193): the mapping holds the
    // Burrow alive on success, and on failure this is the last ref and dropping
    // it can reach the allocator.
    //
    // #197: the eager arm's populate charge is OURS until the mapping takes it
    // over. On a map failure the pages go with the unref but the counter would
    // not, so the writable arm unwinds it here; the Image-cache arm populated
    // nothing and owes nothing.
    if (rc != 0 && writable) {
        mmap_eager_unwind(p->as, b);
        return (s64)rc;                              // the surgery's -T_E_* (B-1a')
    }
    burrow_unref(b);
    if (rc != 0)                                     return (s64)rc;
    return (s64)addr;
}

// DISTRO D-3b arm 3 (dynlink.c:851): the anonymous MAP_FIXED bss tail. Demand-
// zero, so it charges per page at fault time exactly like every other lazy anon
// mapping. The phenotype also mints shared anonymous memory here (votes 117 +
// 119) and a read-ceilinged private map for a shared /dev/zero descriptor not
// open for writing (VIVARIUM 6.21); the native door mints private RW only.
VISIBLE_IF_KERNEL_TESTS
s64 sys_mmap_fixed_anon_core(struct Proc *p, u64 addr, u64 length_raw, u32 pr,
                             u32 ceiling, bool shared) {
    if (!p)                                          return -(s64)T_E_INVAL;

    u64 length; u32 prot;
    s64 werr = mmap_fixed_window(addr, length_raw, pr, &length, &prot);
    if (werr != 0)                                   return werr;
    if (prot & ~ceiling)                             return -(s64)T_E_ACCES;

    struct Burrow *b = shared
        ? burrow_create_anon_shared((size_t)length, p->as, proc_resource_exempt(p))
        : burrow_create_anon_lazy((size_t)length);
    if (!b)                                          return -(s64)T_E_NOMEM;

    // D-3c re-audit F5: even the anon arm can replace an existing FILE mapping
    // (the old VMA at `addr` need not be anon), so the replaced Burrows are
    // deferred and freed past the unlock exactly as the file arm does.
    struct vma_gone gone = { 0 };
    int rc = burrow_unmap_ahead(p, addr, length);
    if (rc == 0) {                                   // and as->lock is held
        rc = burrow_map_fixed(p, b, addr, (size_t)length, prot, /*offset=*/0, &gone);
        if (rc == 0) {
            // B-1a: an anonymous mint's ceiling is RW whatever prot it starts at --
            // a FIXED PROT_NONE window (a guard, or a reservation ldso will raise)
            // is admitted now that the raise exists, and it must be raisable --
            // unless the caller lowered it (the read-only /dev/zero rule).
            struct Vma *nv = vma_lookup(p, addr);
            if (nv) vma_set_prot_max(nv, ceiling);
            // In the same hold, as lazy_reserve_core drops its own: the mapping
            // holds the Burrow, so this drop cannot free it.
            burrow_unref(b);
            b = NULL;
        }
        spin_unlock(&p->as->lock);
        burrow_gone_end(p->as, &gone);
    }
    if (b) burrow_unref(b);                          // refused: the last ref
    if (rc != 0)                                     return (s64)rc;   // the surgery's -T_E_* (B-1a')
    return (s64)addr;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_mmap_fixed_anon_for_proc(struct Proc *p, u64 addr, u64 length_raw,
                                 u32 pr) {
    return sys_mmap_fixed_anon_core(p, addr, length_raw, pr, VMA_PROT_RW, false);
}

// CL-4: pick the length out of SYS_BURROW_ATTACH_LAZY's two accepted calling
// conventions. Pure + exported so the shape gate is unit-testable without a
// live Proc; the full rationale lives at the dispatch site. Returns 0 -- which
// sys_burrow_attach_lazy_for_proc rejects -- for anything that is neither the
// native 1-arg form nor an anonymous-private Linux mmap, so a file-backed or
// MAP_FIXED request keeps the pre-CL-4 fail-closed -1 instead of silently
// receiving anonymous zero pages (ARCH 6.5: there is no file-backed mmap).
VISIBLE_IF_KERNEL_TESTS
u64 burrow_lazy_len_from_args(u64 x0, u64 x1, u64 flags, u64 fd_raw) {
    if (x0 != 0) return x0;                  // native: length in x0
    // Linux/aarch64 mmap flag encoding -- inherent to a shim whose whole job is
    // to accept the Linux anon-mmap shape.
    enum { LX_MAP_FIXED = 0x10, LX_MAP_ANONYMOUS = 0x20 };
    if (!(flags & LX_MAP_ANONYMOUS)) return 0;   // file-backed -> fail closed
    if (flags & LX_MAP_FIXED)        return 0;   // caller-chosen VA -> refused
    if ((s64)fd_raw >= 0)            return 0;   // anon must carry fd == -1
    return x1;                                   // Linux 6-arg: length in x1
}

static s64 sys_burrow_attach_lazy_handler(u64 length_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    return sys_burrow_attach_lazy_for_proc(t->proc, length_raw);
}

// SYS_BURROW_DECOMMIT: release the resident pages of BURROW_TYPE_ANON_LAZY
// mappings WITHOUT removing them (the madvise(MADV_DONTNEED) analog). Confined
// to the burrow-attach window (the SYS_BURROW_DETACH discipline -- a decommit
// only makes sense on a lazy region, all of which live in the window). B-1a':
// the range may span the pieces a protect cut (burrow_decommit walks it as a
// range); it still refuses, changing nothing, any mapping in it that is not a
// plain ANON_LAZY one, and any hole.
// B-1b: the decommit core with its errno, the sys_munmap_range_for_proc shape,
// for the phenotype madvise row: INVAL for the shape, NOSYS below the window
// (every ELF, stack, guard and vDSO mapping lives there -- not the phenotype's
// to release), else burrow_decommit's own answer (NOMEM for a hole, INVAL
// for a mapping that is not plain lazy anonymous memory of this Proc).
// `shared_ok` is MADV_DONTNEED's (burrow_dontneed): a shared anonymous range
// is admitted too and only unmapped (votes 117 + 119; VIVARIUM 6.21).
static s64 advise_release_core(struct Proc *p, u64 vaddr_raw, u64 length_raw,
                               bool shared_ok) {
    if (!p)                                          return -(s64)T_E_INVAL;
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    // BURROW_RESERVE_MAX is the window (B-1a'): a decommit range may span any
    // lazy region, and a lazy region may be the whole window.
    if (length_raw > BURROW_RESERVE_MAX)             return -(s64)T_E_INVAL;
    if (vaddr_raw & (PAGE_SIZE - 1))                 return -(s64)T_E_INVAL;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);

    // Window confinement (matches SYS_BURROW_DETACH): overflow-safe since
    // length <= BURROW_RESERVE_MAX = TOP - BASE, so TOP - length >= BASE.
    if (vaddr_raw < EXEC_USER_BURROW_BASE)           return -(s64)T_E_NOSYS;
    if (vaddr_raw > EXEC_USER_BURROW_TOP - length)   return -(s64)T_E_NOSYS;

    // The release does the range's PTE clear (+ TLBI before any free),
    // the per-slot page + node free and the page_count uncharge for both.
    return shared_ok ? burrow_dontneed(p, vaddr_raw, length)
                     : burrow_decommit(p, vaddr_raw, length);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_decommit_core(struct Proc *p, u64 vaddr_raw, u64 length_raw) {
    return advise_release_core(p, vaddr_raw, length_raw, false);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_dontneed_core(struct Proc *p, u64 vaddr_raw, u64 length_raw) {
    return advise_release_core(p, vaddr_raw, length_raw, true);
}

// The native SYS_BURROW_DECOMMIT (84) keeps its 0 / -1 ABI over the core.
VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_decommit_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw) {
    return sys_burrow_decommit_core(p, vaddr_raw, length_raw) == 0 ? 0 : -1;
}

static s64 sys_burrow_decommit_handler(u64 vaddr_raw, u64 length_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    return sys_burrow_decommit_for_proc(t->proc, vaddr_raw, length_raw);
}

// =============================================================================
// B-1a -- the permission ceiling (ARCH 6.5; scripture 96f24314). The lazy
// reservation with mint-time attributes, and the one permission mutation.
// =============================================================================

// The native prot word IS the VMA prot word (syscall.h states it; this pins it),
// and both are Linux's PROT_* values -- which is what lets the phenotype
// mprotect row hand its word straight through.
_Static_assert(BURROW_PROT_READ == VMA_PROT_READ && BURROW_PROT_WRITE == VMA_PROT_WRITE &&
               BURROW_PROT_EXEC == VMA_PROT_EXEC && BURROW_PROT_READ == VIV_PROT_READ &&
               BURROW_PROT_WRITE == VIV_PROT_WRITE && BURROW_PROT_EXEC == VIV_PROT_EXEC,
               "BURROW_PROT_* must equal VMA_PROT_* and Linux PROT_*");

// The prot both syscalls accept: {none, R, RW}. X first and separately, because
// "X is never a target" is a stated refusal with its own errno (EACCES), not a
// malformed word (EINVAL) -- and because the ORDER is observable: protect(X)
// over an unmapped range answers EACCES, never ENOMEM, which is how a test
// proves the refusal precedes the lookup.
static s64 burrow_prot_word_check(u64 prot_raw) {
    if (prot_raw & BURROW_PROT_EXEC)                            return -(s64)T_E_ACCES;
    if (prot_raw & ~(u64)(BURROW_PROT_READ | BURROW_PROT_WRITE)) return -(s64)T_E_INVAL;
    if ((prot_raw & BURROW_PROT_WRITE) && !(prot_raw & BURROW_PROT_READ))
        return -(s64)T_E_INVAL;                       // no write-only AP (RW-1 C-F3)
    return 0;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_reserve_for_proc(struct Proc *p, u64 length_raw, u64 prot_raw,
                                u64 align_log2) {
    if (!p)                                          return -(s64)T_E_INVAL;
    s64 perr = burrow_prot_word_check(prot_raw);
    if (perr != 0)                                   return perr;
    if (align_log2 != 0 &&
        (align_log2 < BURROW_RESERVE_ALIGN_MIN_LOG2 ||
         align_log2 > BURROW_RESERVE_ALIGN_MAX_LOG2))  return -(s64)T_E_INVAL;
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    if (length_raw > BURROW_RESERVE_MAX)             return -(s64)T_E_NOMEM;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    u64 align  = align_log2 ? (1ull << align_log2) : 0;
    // The commit is a later SYS_BURROW_PROTECT (the reserve-then-commit idiom).
    // width: burrow_prot_word_check refused every high bit
    return lazy_reserve_core(p, length, align, (u32)prot_raw, VMA_PROT_RW, false);
}

// The phenotype's anonymous mmap without MAP_FIXED: the reservation at the
// Linux prot under `ceiling`, shared or private (VIVARIUM 6.21). The length
// rules are the reserve's: 0 is EINVAL, past the window ENOMEM.
VISIBLE_IF_KERNEL_TESTS
s64 sys_mmap_anon_core(struct Proc *p, u64 length_raw, u32 prot, u32 ceiling,
                       bool shared) {
    if (!p)                                          return -(s64)T_E_INVAL;
    if (prot & ~ceiling)                             return -(s64)T_E_ACCES;
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    if (length_raw > BURROW_RESERVE_MAX)             return -(s64)T_E_NOMEM;
    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    return lazy_reserve_core(p, length, 0, prot, ceiling, shared);
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_protect_for_proc(struct Proc *p, u64 vaddr_raw, u64 length_raw,
                                u64 prot_raw, u64 flags_raw) {
    if (!p)                                          return -(s64)T_E_INVAL;
    // X is refused BEFORE any lookup -- the boundary half of "X is never a
    // target" (the mechanism refuses it again in vma_reprotect_precheck_in).
    s64 perr = burrow_prot_word_check(prot_raw);
    if (perr != 0)                                   return perr;
    if (flags_raw & ~(u64)BURROW_PROTECT_SEAL)       return -(s64)T_E_INVAL;
    if (length_raw == 0)                             return -(s64)T_E_INVAL;
    if (vaddr_raw & (PAGE_SIZE - 1))                 return -(s64)T_E_INVAL;

    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    if (length < length_raw)                         return -(s64)T_E_INVAL;   // wrapped in the round-up
    if (vaddr_raw + length < vaddr_raw)              return -(s64)T_E_INVAL;
    if (vaddr_raw + length > USER_VA_TOP)            return -(s64)T_E_NOMEM;   // never mapped

    // No window confinement, deliberately: RELRO is in the image region, a
    // thread stack in the burrow window, a library's data wherever ldso placed
    // it. What may be protected is decided by the mapping (its type, flags and
    // ceiling), not by its address -- burrow_protect's precheck.
    // width: burrow_prot_word_check refused every high bit
    return (s64)burrow_protect(p, vaddr_raw, (size_t)length, (u32)prot_raw,
                               (flags_raw & BURROW_PROTECT_SEAL) != 0);
}

// SYS_BURROW_MAP_FILE: the native form of D-3's three arms (ARCH 6.5 "Dynamic
// loading"). The phenotype's mmap rows decide Linux's word and call the same
// three cores; this entry decides the native word and calls them, so the
// vouching, the eager copy and the Image cache are each spelled once. The word
// passes straight through because the two encodings are one.
_Static_assert(BURROW_PROT_READ  == (u64)VIV_PROT_READ &&
               BURROW_PROT_WRITE == (u64)VIV_PROT_WRITE &&
               BURROW_PROT_EXEC  == (u64)VIV_PROT_EXEC,
               "SYS_BURROW_MAP_FILE hands its prot word to the phenotype's "
               "fixed-window cores unconverted");

// SYS_BURROW_MAP_FILE under BURROW_MAP_SHARED, past the checks of its words.
static s64 map_shared_for_proc(struct Proc *p, u64 fd_raw, u64 offset, u64 length_raw,
                               u32 prot) {
    if (length_raw == 0 || (offset & (PAGE_SIZE - 1))) return -(s64)T_E_INVAL;
    bool readable = false, writable = false;
    struct Spoor *c = sys_get_mapping_spoor(p, fd_raw, &readable, &writable);
    if (!c)                                          return -(s64)T_E_BADF;
    u64 size;
    s64 rc = !readable || ((prot & VMA_PROT_WRITE) && !writable) ? -(s64)T_E_ACCES
           : !waterhole_is(c, &size)                             ? -(s64)T_E_NODEV
           : 0;
    struct Burrow *v = rc == 0 ? waterhole_memory(c) : NULL;
    spoor_clunk(c);
    if (rc != 0)                                     return rc;
    if (!v)                                          return -(s64)T_E_INVAL;   // no size yet

    // Checked against the memory before the round-up, so it cannot wrap.
    u64 vaddr = 0;
    struct retain_hold *hold = NULL;
    if (length_raw > burrow_get_size(v)) {
        rc = -(s64)T_E_INVAL;
    } else if (!retain_hold_new(burrow_retainee(v), p->account, &hold)) {
        rc = -(s64)T_E_NOMEM;
    } else {
        u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
        spin_lock(&p->as->lock);
        rc = vma_find_gap(p, length, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &vaddr) != 0
           ? -(s64)T_E_NOMEM
           : burrow_map_waterhole(p, v, vaddr, (size_t)length, prot, offset);
        if (rc == 0) {
            vma_retain_in(p->as, vaddr, v, hold);
            hold = NULL;
        }
        spin_unlock(&p->as->lock);
    }
    burrow_unref(v);                                 // the mapping holds its own
    retain_hold_put(hold);
    return rc < 0 ? rc : (s64)vaddr;
}

VISIBLE_IF_KERNEL_TESTS
s64 sys_burrow_map_file_for_proc(struct Proc *p, u64 fd_raw, u64 offset,
                                 u64 length_raw, u64 prot_raw, u64 flags_raw,
                                 u64 addr_raw) {
    if (!p)                                          return -(s64)T_E_INVAL;
    const u64 rwx = BURROW_PROT_READ | BURROW_PROT_WRITE | BURROW_PROT_EXEC;
    if (prot_raw & ~rwx)                             return -(s64)T_E_INVAL;
    if (flags_raw & ~(u64)(BURROW_MAP_FIXED | BURROW_MAP_SHARED)) return -(s64)T_E_INVAL;
    // W|X is unspeakable (I-12), and refused before any lookup.
    if ((prot_raw & BURROW_PROT_WRITE) && (prot_raw & BURROW_PROT_EXEC))
        return -(s64)T_E_ACCES;
    if ((prot_raw & BURROW_PROT_WRITE) && !(prot_raw & BURROW_PROT_READ))
        return -(s64)T_E_INVAL;                       // no write-only AP (RW-1 C-F3)

    if (flags_raw & BURROW_MAP_SHARED) {
        if (prot_raw & BURROW_PROT_EXEC)             return -(s64)T_E_ACCES;
        if (!(prot_raw & BURROW_PROT_READ))          return -(s64)T_E_INVAL;
        if (addr_raw != 0 || (flags_raw & BURROW_MAP_FIXED)) return -(s64)T_E_INVAL;
        return map_shared_for_proc(p, fd_raw, offset, length_raw, (u32)prot_raw);
    }

    const bool anon = (s64)fd_raw == -1;
    s64 rc;
    if (!(flags_raw & BURROW_MAP_FIXED)) {
        // The whole-span map. `addr` is not a hint here -- Linux's quiet
        // ignoring of one is what lets musl ask for an ET_EXEC's fixed address
        // and fail later with EBUSY -- so a nonzero one is refused outright.
        if (addr_raw != 0)                           return -(s64)T_E_INVAL;
        if (anon)                                    return -(s64)T_E_BADF;
        // A writable span would be a writable file mapping, which does not
        // exist (I-36); the writable segment is a FIXED eager copy below.
        if (prot_raw & BURROW_PROT_WRITE)            return -(s64)T_E_ACCES;
        if (!(prot_raw & BURROW_PROT_READ))          return -(s64)T_E_INVAL;
        rc = sys_mmap_file_for_proc(p, fd_raw, length_raw,
                                    (prot_raw & BURROW_PROT_EXEC) != 0, offset);
    } else if (anon) {
        // The bss tail. Anonymous bytes become code only through the JIT
        // syscalls (I-42), never here.
        if (prot_raw & BURROW_PROT_EXEC)             return -(s64)T_E_ACCES;
        if (offset != 0)                             return -(s64)T_E_INVAL;
        rc = sys_mmap_fixed_anon_for_proc(p, addr_raw, length_raw, (u32)prot_raw);
    } else {
        if (!(prot_raw & BURROW_PROT_READ))          return -(s64)T_E_INVAL;
        rc = sys_mmap_fixed_file_for_proc(p, addr_raw, fd_raw, length_raw,
                                          (u32)prot_raw, offset);
    }
    // The cores refuse an exec map off an MNOEXEC mount with the Linux
    // phenotype's EPERM. Returned natively, -T_E_PERM is Pouch's flat -1, which
    // decodes as EIO (errno.h); the registry's permission-denied code is ACCES.
    return rc == -(s64)T_E_PERM ? -(s64)T_E_ACCES : rc;
}

static s64 sys_burrow_reserve_handler(u64 length_raw, u64 prot_raw, u64 align_log2) {
    struct Thread *t = current_thread();
    if (!t)                                          return -(s64)T_E_INVAL;
    return sys_burrow_reserve_for_proc(t->proc, length_raw, prot_raw, align_log2);
}

static s64 sys_burrow_protect_handler(u64 vaddr_raw, u64 length_raw,
                                      u64 prot_raw, u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -(s64)T_E_INVAL;
    return sys_burrow_protect_for_proc(t->proc, vaddr_raw, length_raw,
                                       prot_raw, flags_raw);
}

static s64 sys_burrow_map_file_handler(u64 fd_raw, u64 offset, u64 length_raw,
                                       u64 prot_raw, u64 flags_raw, u64 addr_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -(s64)T_E_INVAL;
    return sys_burrow_map_file_for_proc(t->proc, fd_raw, offset, length_raw,
                                        prot_raw, flags_raw, addr_raw);
}

// =============================================================================
// I-42 / CL-7k -- the JIT capability (docs/JIT-ON-WX-DESIGN.md; LLVM-DESIGN.md
// section 8). SYS_JIT_CREATE / SYS_JIT_DESTROY / SYS_ICACHE_SYNC: the only path
// by which bytes a Proc wrote become bytes it can execute.
//
// The mechanism is two aliases of one physical region in ONE Proc -- RW at
// VA_w, RX at VA_x -- so no PTE is ever W AND X and I-12 holds at page
// granularity. Nothing here relaxes the W^X check: each alias is an ordinary
// VMA whose prot make_user_pte_l3 encodes exactly as it does for any other
// mapping. What is new is only that a CODE Burrow is ADMITTED to carry an RX
// alias at all, and that admission is minted by the kernel at create under
// CAP_JIT -- never asserted by the caller at map time (the G-2 WEAVE
// discipline).
//
// This is the kernel's own Lazarus W1.5 alternatives-patcher turned outward:
// that code already writes .text through a transient RW-not-X scratch alias
// while the canonical mapping stays RO+X, and already performs the
// dc cvau / ic ivau / dsb / isb publish sequence. CL-7k exposes the same
// already-trusted mechanism to userspace behind a capability.
// =============================================================================

// The EXEC alias paired with `writer` -- the other VMA of this Proc backed by
// the same CODE Burrow. Unambiguous by construction: a CODE Burrow is created
// with exactly two mappings and is never cross-Proc shareable
// (burrow_share_into admits ANON only), so at most one peer can exist.
//
VISIBLE_IF_KERNEL_TESTS
s64 sys_jit_destroy_for_proc(struct Proc *p, u64 writer_va);

// PRECONDITION: caller holds p->as->lock (walks p->as->vmas).
static struct Vma *jit_find_peer_locked(struct Proc *p, const struct Vma *writer) {
    for (struct Vma *v = p->as->vmas; v; v = v->next) {
        if (v != writer && v->burrow == writer->burrow)
            return v;
    }
    return NULL;
}

// Is `v` the WRITER alias of a live code region? The writer is the RW alias;
// the exec alias is RX. Both are required to be CODE-backed -- a caller must
// not be able to name an ordinary RW anon mapping and have the JIT paths act
// on it.
static bool jit_vma_is_writer(const struct Vma *v) {
    return v && v->burrow &&
           v->burrow->magic == VMO_MAGIC &&
           v->burrow->type == BURROW_TYPE_CODE &&
           (v->prot & VMA_PROT_WRITE) != 0 &&
           (v->prot & VMA_PROT_EXEC) == 0;
}

// Is `v` a SEALED code region's one alias? It is execute-only: EXEC without
// READ exists only over a code Burrow (vma_alloc promotes it elsewhere), and
// only SYS_JIT_CREATE_SEALED maps one.
static bool jit_vma_is_sealed(const struct Vma *v) {
    return v && v->burrow &&
           v->burrow->magic == VMO_MAGIC &&
           v->burrow->type == BURROW_TYPE_CODE &&
           v->prot == VMA_PROT_EXEC;
}

// B-2b: where a code alias goes. Every alias of a code region -- writer, exec,
// sealed -- gets its own random address, so no alias's VA tells an attacker
// another's: the writer is the one mapping an exploit wants, and first-fit
// put it directly below the exec alias that every return address names. A
// random page of the window is the starting point and the first gap at or
// above it wins, wrapping to the window's base when nothing above fits. The
// window spans about 2^34 pages, so the start cannot be guessed even though
// the choice is not uniform over gaps. `rnd` is drawn by the caller BEFORE
// as->lock: the CSPRNG may pull fresh entropy, which is no work for under a
// spinlock.
//
// PRECONDITION: caller holds p->as->lock.
static int jit_place_locked(struct Proc *p, u64 length, u64 rnd, u64 *out) {
    const u64 lo = EXEC_USER_BURROW_BASE, hi = EXEC_USER_BURROW_TOP;
    if (length == 0 || length > hi - lo)             return -1;
    u64 starts = (hi - lo - length) / PAGE_SIZE + 1;
    u64 start  = lo + (rnd % starts) * PAGE_SIZE;
    if (vma_find_gap(p, length, start, hi, out) == 0) return 0;
    return vma_find_gap(p, length, lo, hi, out);
}

// Draw `n` placement words. Fails while the CSPRNG is unseeded: placement
// fails closed rather than fall back to a predictable address.
static int jit_draw(u64 *rnd, long n) {
    long want = n * (long)sizeof(u64);
    return kern_random_bytes(rnd, want) == want ? 0 : -1;
}

// The MECHANISM behind SYS_JIT_CREATE: mint a code region and install BOTH of
// its aliases, returning the pair through kernel pointers.
//
// Split out from the syscall body so the copy-out to userspace is the only
// thing sys_jit_create_for_proc adds. That separation is not cosmetic: it is
// what lets the kernel tests drive the real create path at all. A test runs in
// kproc context, so any out_va it could pass is a KERNEL address, which
// sys_validate_user_buf correctly refuses -- without this split every
// mechanism test would fail on the ABI plumbing and prove nothing about the
// mechanism. (The copy-out arm itself is exercised by the in-guest prover,
// which is a real EL0 Proc with a real user buffer.)
VISIBLE_IF_KERNEL_TESTS
s64 sys_jit_create_region(struct Proc *p, u64 length_raw,
                          u64 *out_writer, u64 *out_exec) {
    if (!p || !out_writer || !out_exec)              return -T_E_INVAL;

    // CAP_JIT is THE gate on this whole surface: it is the authority to make
    // writable bytes executable at all. ACQUIRE load -- proc_become_legate
    // writes caps cross-thread (the A-4a clearance redeem), so a Proc can
    // acquire the cap while another of its threads is running.
    //
    // Checked FIRST, before any argument validation, so that a Proc without
    // the capability learns nothing about which lengths or addresses would
    // have been acceptable (the SYS_CLOCK_SETTIME cap-before-buffer ordering).
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_JIT) == 0)
        return -T_E_ACCES;

    if (length_raw == 0)                             return -T_E_INVAL;
    if (length_raw > JIT_REGION_MAX)                 return -T_E_INVAL;

    // JIT_REGION_MAX is page-aligned, so the rounded length cannot exceed it
    // and the addition cannot overflow.
    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);

    // One independent draw per alias (B-2b), before the lock.
    u64 rnd[2];
    if (jit_draw(rnd, 2) != 0)                       return -T_E_AGAIN;

    spin_lock(&p->as->lock);

    // B-2a: a code region is a RESERVATION. Nothing is allocated or charged
    // here; each page is committed, zeroed, I-cache-invalidated and charged
    // ONCE by the fault that first touches it through either alias (the CODE
    // arm of userland_demand_page), so the I-32 count is what the JIT has
    // touched, never what it reserved, and no physically contiguous block is
    // needed.
    struct Burrow *b = burrow_create_code(length);
    if (!b) {
        spin_unlock(&p->as->lock);
        return -T_E_NOMEM;
    }

    // Both gaps are found and both VMAs installed under ONE lock hold, so a
    // sibling thread cannot claim either gap between them and no observer ever
    // sees a half-installed region. The writer alias is inserted BEFORE the
    // second gap search, so the search cannot hand back the range we just
    // took -- the two aliases are necessarily disjoint. Each is placed at its
    // own random address (jit_place_locked).
    u64 wva = 0, xva = 0;
    if (jit_place_locked(p, length, rnd[0], &wva) != 0)
        goto fail_unref;
    if (burrow_map(p, b, wva, length, VMA_PROT_RW) != 0)
        goto fail_unref;

    if (jit_place_locked(p, length, rnd[1], &xva) != 0)
        goto fail_unmap_writer;
    // VMA_PROT_RX: readable + executable, NOT writable. vma_alloc rejects W|X
    // outright, so this prot could never carry a write bit even by mistake --
    // the W^X guarantee for the exec alias is the same one every other mapping
    // in the system gets, not a special case.
    if (burrow_map(p, b, xva, length, VMA_PROT_RX) != 0)
        goto fail_unmap_writer;

    // Drop the construction handle: the two mappings now own the Burrow
    // (handle_count 0, mapping_count 2). The #847 dual count frees the pages
    // only when BOTH aliases are gone -- which is exactly the lifetime a
    // dual-mapped region needs, with no new refcount to get wrong.
    burrow_unref(b);
    spin_unlock(&p->as->lock);

    *out_writer = wva;
    *out_exec   = xva;
    return 0;

fail_unmap_writer:
    (void)burrow_unmap(p, wva, length);
    // burrow_unmap dropped the writer's mapping ref; the construction handle
    // below is then the last reference and frees the Burrow. Nothing was
    // touched, so nothing was charged.
fail_unref:
    burrow_unref(b);
    spin_unlock(&p->as->lock);
    return -T_E_NOMEM;
}

// SYS_JIT_CREATE: the mechanism above, plus the copy-out of the alias pair.
VISIBLE_IF_KERNEL_TESTS
s64 sys_jit_create_for_proc(struct Proc *p, u64 length_raw, u64 out_va) {
    if (!p)                                          return -T_E_INVAL;

    // The out-buffer check comes AFTER the cap check inside the core would
    // run, so validate it there-and-back: check the cap first (so a capless
    // caller learns nothing from the buffer check), then the buffer, then act.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_JIT) == 0)
        return -T_E_ACCES;
    if (!sys_validate_user_buf(out_va, sizeof(struct t_jit_region)))
        return -T_E_FAULT;

    u64 wva = 0, xva = 0;
    s64 rc = sys_jit_create_region(p, length_raw, &wva, &xva);
    if (rc != 0) return rc;

    // Copy out with NO lock held. uaccess can fault -> demand-page -> which
    // takes as->lock, so doing this under the lock would self-deadlock. This is
    // the REVENANT R-5-F1 rule (no faulting uaccess under a lock the fault path
    // needs) obeyed at the point where it costs nothing.
    // uaccess_copy_out returns 0 on success / -1 on fault -- NOT a byte count
    // (arch/arm64/uaccess.h). Comparing against sizeof(reg) would treat every
    // successful copy as a fault.
    struct t_jit_region reg = { .writer_va = wva, .exec_va = xva };
    if (uaccess_copy_out(out_va, &reg, sizeof(reg)) != 0) {
        // The caller never learns where the region landed, so it could never
        // destroy it -- tear it down here rather than leak a region with no
        // reachable name. sys_jit_destroy_for_proc is the same teardown the
        // caller would have performed, so this cannot diverge from it.
        (void)sys_jit_destroy_for_proc(p, wva);
        return -T_E_FAULT;
    }
    return 0;
}

static s64 sys_jit_create_handler(u64 length_raw, u64 out_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    return sys_jit_create_for_proc(t->proc, length_raw, out_va);
}

// The MECHANISM behind SYS_JIT_CREATE_SEALED (B-2b;
// dec-2026-10-07-jit-sealed-thunk): a code region born sealed. Exactly one of
// `ksrc` (a kernel buffer, for the kernel tests) and `usrc` (the caller's VA,
// read with the unprivileged user copy) names the bytes.
//
// Every page is committed, filled, I-cache-invalidated and installed in the
// slot table BEFORE any mapping of the region exists, and without as->lock:
// the copy-in can fault, and the fault path takes as->lock. Nothing else can
// reach the Burrow meanwhile (no handle, no mapping), and the charges are
// CAS-safe without the lock (proc_page_charge). Only then is the one alias
// mapped, execute-only, under as->lock -- so no state of the region ever has
// a writer, or a readable view of its bytes in EL0. Its pages are already
// resident, so the first fetch maps a leaf and needs no sync (the CODE fault
// arm's resident hit).
VISIBLE_IF_KERNEL_TESTS
s64 sys_jit_create_sealed_region(struct Proc *p, const u8 *ksrc, u64 usrc,
                                 u64 length_raw, u64 *out_exec) {
    if (!p || !out_exec)                             return -T_E_INVAL;
    // CAP_JIT first, before any argument is judged (the SYS_JIT_CREATE order).
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_JIT) == 0)
        return -T_E_ACCES;
    if (length_raw == 0 || length_raw > JIT_SEALED_MAX) return -T_E_INVAL;
    if ((ksrc != NULL) == (usrc != 0))               return -T_E_INVAL;

    // JIT_SEALED_MAX is page-aligned, so the rounding cannot overflow.
    u64 length = (length_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
    u64 rnd;
    if (jit_draw(&rnd, 1) != 0)                      return -T_E_AGAIN;

    struct Burrow *b = burrow_create_code(length);
    if (!b)                                          return -T_E_NOMEM;

    bool exempt = proc_resource_exempt(p);
    s64 rc = -T_E_NOMEM;
    for (u64 off = 0; off < length; off += PAGE_SIZE) {
        if (!proc_page_charge(p, 1))                 goto fail;
        struct page *pg = alloc_user_pages(0, KP_ZERO, exempt);
        if (!pg) {
            proc_page_uncharge(p, 1);
            goto fail;
        }
        // The same entry as the fault path's demand-zero commit: a page fresh
        // from the buddy carries its previous owner's count.
        cow_page_set_sole(pg);
        u8 *kva = (u8 *)pa_to_kva(page_to_pa(pg));
        if (off < length_raw) {
            u64 n = length_raw - off;
            if (n > PAGE_SIZE) n = PAGE_SIZE;
            if (ksrc) {
                for (u64 i = 0; i < n; i++) kva[i] = ksrc[off + i];
            } else if (uaccess_copy_in(kva, usrc + off, (size_t)n) != 0) {
                free_pages(pg, 0);
                proc_page_uncharge(p, 1);
                rc = -T_E_FAULT;
                goto fail;
            }
        }
        // Publish the bytes and drop any line a previous owner left (CL-7k-3
        // F1): no leaf names this page yet, so this is the only sync it needs.
        arch_icache_sync_range(kva, PAGE_SIZE);
        struct page *winner = NULL;
        if (pagemap_install(&b->pm, &b->lock, (size_t)(off / PAGE_SIZE), pg,
                            p->as, exempt, &winner) != 0) {
            // A node OOM or a cap hit (the Burrow is private, so no slot is
            // ever lost to a sibling: the install returns 0 or < 0 here).
            free_pages(pg, 0);
            proc_page_uncharge(p, 1);
            goto fail;
        }
    }

    spin_lock(&p->as->lock);
    u64 xva = 0;
    if (jit_place_locked(p, length, rnd, &xva) != 0 ||
        burrow_map(p, b, xva, length, VMA_PROT_EXEC) != 0) {
        spin_unlock(&p->as->lock);
        goto fail;
    }
    // The mapping owns the Burrow now (handle_count 0, mapping_count 1).
    burrow_unref(b);
    spin_unlock(&p->as->lock);

    *out_exec = xva;
    return 0;

fail:
    // What the fill charged is the footprint -- its committed pages plus the
    // slot table's nodes -- and burrow_free_internal cannot refund, so it is
    // read here and returned after the free.
    {
        u32 paid = burrow_lazy_footprint(b);
        burrow_unref(b);
        if (paid) proc_page_uncharge(p, paid);
    }
    return rc;
}

// SYS_JIT_CREATE_SEALED: the mechanism above, plus the copy-out of the VA.
static s64 sys_jit_create_sealed_for_proc(struct Proc *p, u64 src_va, u64 length_raw,
                                          u64 out_va) {
    if (!p)                                          return -T_E_INVAL;
    // The cap before either buffer check, as SYS_JIT_CREATE does.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_JIT) == 0)
        return -T_E_ACCES;
    if (length_raw == 0 || length_raw > JIT_SEALED_MAX) return -T_E_INVAL;
    if (src_va == 0 || !sys_validate_user_buf(src_va, length_raw))
        return -T_E_FAULT;
    if (!sys_validate_user_buf(out_va, sizeof(u64))) return -T_E_FAULT;

    u64 xva = 0;
    s64 rc = sys_jit_create_sealed_region(p, NULL, src_va, length_raw, &xva);
    if (rc != 0) return rc;

    // With no lock held (the R-5-F1 rule, as for SYS_JIT_CREATE).
    if (uaccess_copy_out(out_va, &xva, sizeof(xva)) != 0) {
        (void)sys_jit_destroy_for_proc(p, xva);
        return -T_E_FAULT;
    }
    return 0;
}

static s64 sys_jit_create_sealed_handler(u64 src_va, u64 length_raw, u64 out_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    return sys_jit_create_sealed_for_proc(t->proc, src_va, length_raw, out_va);
}

// The region that SYS_JIT_DESTROY's one name means: the base of a writer alias, with its
// peer in *x, or of a sealed region's only alias, with *x NULL.
//
// PRECONDITION: caller holds p->as->lock.
static bool jit_region_at_locked(struct Proc *p, u64 va, struct Vma **w, struct Vma **x) {
    *x = NULL;
    *w = vma_lookup(p, va);
    // The BASE of the alias, not merely a VA inside it -- a partial teardown has no
    // meaning for a code region.
    if (!*w || (*w)->vaddr_start != va)              return false;
    // B-2b: a sealed region has ONE alias, execute-only, and is named by it.
    if (jit_vma_is_sealed(*w))                       return true;
    if (!jit_vma_is_writer(*w))                      return false;
    // A writer with no peer, or with one of another length, is a kernel invariant
    // violation, not a user error: SYS_JIT_CREATE installs both alike or neither, and the
    // range detach refuses CODE. Refused before either mapping is touched (CL-7k-3 audit
    // F3): if one unmap could fail where the other succeeded, an exec alias with no writer
    // would be left, which no call could name.
    *x = jit_find_peer_locked(p, *w);
    return *x && (*x)->vaddr_end - (*x)->vaddr_start == (*w)->vaddr_end - (*w)->vaddr_start;
}

// SYS_JIT_DESTROY: tear down BOTH aliases of the region whose writer alias
// starts at writer_va, and free the backing pages.
//
// Identified by the WRITER VA alone rather than by a (writer, exec) pair: the
// kernel already knows the pairing (they share a Burrow), so taking one name
// makes it structurally impossible to destroy half a region or to pass two VAs
// belonging to different regions. Not CAP_JIT-gated -- see the syscall.h note;
// releasing memory you already own is not an exercise of the emit authority,
// and gating it would turn a capability expiry into a leak.
//
// A region can be JIT_REGION_MAX, so its leaves go a stride of pages at a time with the
// lock free in between, and its pages with no lock held. A leaf that is gone is not a
// page that is gone: until the last hold, a sibling that touches the region has the leaf
// put back, and what that hold then finds goes with the mappings.
VISIBLE_IF_KERNEL_TESTS
s64 sys_jit_destroy_for_proc(struct Proc *p, u64 writer_va) {
    if (!p)                                          return -T_E_INVAL;
    if (writer_va & (PAGE_SIZE - 1))                 return -T_E_INVAL;

    const u64 step = (u64)SCHED_LOOP_STRIDE * PAGE_SIZE;
    _Static_assert(JIT_SEALED_MAX <= (u64)SCHED_LOOP_STRIDE * PAGE_SIZE,
                   "a sealed region is one step: more than one has a peer");
    struct Vma *w, *x;
    u64 length;
    spin_lock(&p->as->lock);
    for (u64 at = 0; ; at += step) {
        // Asked anew in each hold: a sibling can destroy the region in between.
        if (!jit_region_at_locked(p, writer_va, &w, &x)) {
            spin_unlock(&p->as->lock);
            return -T_E_INVAL;
        }
        length = w->vaddr_end - w->vaddr_start;
        if (at + step >= length) break;
        (void)vma_uninstall_range_in(p->as, x->vaddr_start + at, x->vaddr_start + at + step);
        (void)vma_uninstall_range_in(p->as, writer_va + at, writer_va + at + step);
        if (burrow_piece_pause(p->as, writer_va + at + step)) return -T_E_IO;
    }

    // B-2a: what this space paid for the region is its FOOTPRINT -- each page
    // it touched (charged once, by the fault that committed it) plus the
    // pagemap nodes those commits allocated. It is exact: every fault that could
    // add to it runs under as->lock, which we hold, and nothing removes a CODE
    // page while the region lives (decommit and the range detach refuse CODE).
    // burrow_free_internal is Proc-agnostic and cannot refund, so this is the
    // one place the region's charge returns; exit needs none, since the count
    // dies with the address space.
    struct Burrow *b = w->burrow;
    u32 paid = burrow_lazy_footprint(b);
    burrow_ref(b);                                   // so its last drop is after the unlock

    // The EXEC alias first: at no instant does an executable view of the region
    // outlive its writable partner, which keeps "code is reachable only as a
    // complete region" true even mid-teardown.
    int rc_x = x ? burrow_unmap(p, x->vaddr_start, length) : 0;
    int rc_w = burrow_unmap(p, writer_va, length);
    spin_unlock(&p->as->lock);
    // Refunded when the pages are back and not before: the free gives the CPU away.
    burrow_unref(b);
    // Both unmaps or nothing: a surviving alias still maps the region, and the
    // charge stays with it for the retry or for exit to settle.
    if (rc_x == 0 && rc_w == 0 && paid)
        proc_page_uncharge(p, paid);

    return (rc_x == 0 && rc_w == 0) ? 0 : -T_E_INVAL;
}

static s64 sys_jit_destroy_handler(u64 writer_va) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    return sys_jit_destroy_for_proc(t->proc, writer_va);
}

// SYS_ICACHE_SYNC: publish emitted bytes over [vaddr, vaddr+length).
//
// The cache maintenance runs on the KERNEL DIRECT-MAP alias of the backing
// pages, never on the user VA. That is a safety property, not an
// implementation detail: `dc cvau` / `ic ivau` are memory operations that can
// take translation faults, and a user VA is exactly the address a hostile or
// merely unlucky caller can arrange to be unmapped. The direct map is
// guaranteed present for all RAM, so no cache op here can fault.
//
// It is also architecturally exact. ARMv8 requires data caches to behave as
// PIPT, so cleaning ANY VA that maps the PA cleans the same line the user's
// write through the RW alias dirtied. The I-side is exact by policy: an
// invalidate by the direct-map VA reaches the exec alias's lines only on a PIPT
// I-cache, so on any other arch_icache_sync_range invalidates the whole I-cache
// (Linux's sync_icache_aliases, which publishes user text the same way).
VISIBLE_IF_KERNEL_TESTS
s64 sys_icache_sync_for_proc(struct Proc *p, u64 vaddr, u64 length) {
    if (!p)                                          return -T_E_INVAL;
    if (length == 0)                                 return -T_E_INVAL;
    if (vaddr + length < vaddr)                      return -T_E_INVAL;  // wrap
    if (length > JIT_REGION_MAX)                     return -T_E_INVAL;

    spin_lock(&p->as->lock);

    // The range must be contained in ONE alias of ONE live code region. Either
    // alias names the range legitimately (both map the same physical pages), so
    // a JIT may sync through whichever pointer it happens to hold.
    struct Vma *v = vma_lookup(p, vaddr);
    if (!v || !v->burrow || v->burrow->magic != VMO_MAGIC ||
        v->burrow->type != BURROW_TYPE_CODE ||
        vaddr + length > v->vaddr_end) {
        spin_unlock(&p->as->lock);
        return -T_E_INVAL;
    }

    struct Burrow *b = v->burrow;
    // Byte offset of the range within the Burrow, and a handle ref so the
    // pages survive a sibling thread's concurrent SYS_JIT_DESTROY while we
    // sync outside the lock.
    u64 off = (vaddr - v->vaddr_start) + v->burrow_offset;
    u64 bsize = (u64)b->size;
    burrow_ref(b);

    spin_unlock(&p->as->lock);

    // Defensive: the VMA span was validated against vaddr_end above, and
    // burrow_map installs a VMA no larger than its Burrow, so this cannot
    // trip -- but the arithmetic below indexes physical memory, so it is
    // checked rather than assumed.
    if (off + length > bsize) {
        burrow_unref(b);
        return -T_E_INVAL;
    }

    // Walk page by page through the pagemap (B-2a: the region's pages are
    // committed one at a time and are not contiguous). A slot not yet committed
    // holds nothing the caller wrote -- a write commits its page under
    // as->lock before the store lands -- and its own commit will invalidate it,
    // so it is skipped. A page read here stays valid after v->lock drops: no
    // CODE slot is ever emptied or swapped while the Burrow lives (decommit,
    // the range detach and the copy-on-write swap all refuse CODE), and our
    // ref keeps the Burrow alive. Bounded by JIT_REGION_MAX / PAGE_SIZE
    // iterations, paid for by the caller's own length.
    u64 done = 0;
    size_t pages = 0;
    s64 rc = 0;
    while (done < length) {
        u64 cur      = off + done;
        u64 page_off = cur & (PAGE_SIZE - 1);
        u64 chunk    = PAGE_SIZE - page_off;
        if (chunk > length - done) chunk = length - done;
        spin_lock(&b->lock);
        struct page *pg = pagemap_get(&b->pm, (size_t)(cur / PAGE_SIZE));
        spin_unlock(&b->lock);
        if (pg) {
            u8 *kva = (u8 *)pa_to_kva(page_to_pa(pg));
            arch_icache_sync_range(kva + page_off, (size_t)chunk);
        }
        done += chunk;
        if (sched_loop_pause(pages++)) { rc = -T_E_IO; break; }   // the thread is to die
    }

    // Dropped outside as->lock. If a sibling destroyed the region while we
    // synced, this is the last reference and frees it here -- correct, and the
    // reason the ref was taken at all.
    burrow_unref(b);
    return rc;
}

static s64 sys_icache_sync_handler(u64 vaddr, u64 length) {
    struct Thread *t = current_thread();
    if (!t)                                          return -T_E_INVAL;
    return sys_icache_sync_for_proc(t->proc, vaddr, length);
}

// SYS_ICACHE_SYNC_SPACE: the context-synchronization event SYS_ICACHE_SYNC
// gives the calling CPU, for every other CPU running a thread of the same
// address space (sched_sync_space; JIT-ON-WX-DESIGN B-2 item 4).
static s64 sys_icache_sync_space_handler(void) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || !t->proc->as)              return -T_E_INVAL;
    (void)sched_sync_space(t->proc->as);
    return 0;
}

// =============================================================================
// Weft -- the per-flow capability network dataplane EL0 delivery (Weft-6a-2;
// NET-THROUGHPUT.md section 6). kernel/weft.c owns the share_id registry + the
// binding lifecycle; these two syscalls wire a /net flow's shared ring into a
// guest. grant-is-the-share: holding the flow's data fd is the capability. The
// share_id is a join key, not a secret: any program can answer a Tweft on a session
// it serves itself, so the claim asks who serves the session and takes only what
// that Proc made (weft_share_claim_offered).
// =============================================================================

// SYS_WEFT_SHARE: register the caller's ANON ring Burrow (mapped whole at
// ring_va, RW / no-exec) as a per-flow ring + mint a share_id. The netd side.
VISIBLE_IF_KERNEL_TESTS
s64 sys_weft_share_for_proc(struct Proc *p, u64 ring_va, u64 ring_size_raw) {
    if (!p)                                          return -1;
    // Weft-7 F1: gate the share to the NIC-owning driver tier (CAP_HW_CREATE).
    // the registry is small and global, and only the services that offer shares
    // have a use for it. Ungated, any EL0 Proc could loop SYS_BURROW_ATTACH
    // + SYS_WEFT_SHARE to squat the fixed WEFT_MAX_SHARES registry (each entry held
    // until the squatter exits), starving the trusted netd's weft_ensure -> every
    // flow system-wide silently falls back to byte-copy (a cross-Proc availability
    // DoS on a shared global resource). CAP_HW_CREATE is the same driver-tier gate
    // SYS_MMIO/IRQ/DMA/PCI_CREATE use; netd holds it (the warden confers it), an
    // ordinary user Proc does not. ACQUIRE load: proc_become_legate writes caps
    // cross-thread (the A-4a clearance redeem).
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;
    if (ring_size_raw == 0)                          return -1;
    if (ring_size_raw > BURROW_ATTACH_MAX)           return -1;

    // The ring is whole-Burrow + page-granular (netd allocated it via
    // SYS_BURROW_ATTACH, which page-rounds), so round the request the same way
    // and require it to equal the backing Burrow's size below (the whole-ring
    // contract -- a partial share is rejected).
    u64 ring_size = (ring_size_raw + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);

    // Resolve ring_va -> the caller's ANON ring Burrow, validate, and take a
    // TEMPORARY ref so v survives the gap between dropping as->lock and
    // weft_share_register taking its own (registration) ref -- a multi-thread
    // netd could SYS_BURROW_DETACH the ring concurrently in that window.
    spin_lock(&p->as->lock);
    struct Vma *vma = vma_lookup(p, ring_va);
    if (!vma || vma->burrow == NULL || vma->vaddr_start != ring_va) {
        spin_unlock(&p->as->lock);
        return -1;
    }
    // A private Loom ring's pages submit operations as its creator, so no other
    // Proc may ever map them -- the reason fork omits them, too. Its Burrow is
    // plain ANON, so the type gate below would admit it.
    if (vma->flags & VMA_FLAG_PRIVATE_RING) {
        spin_unlock(&p->as->lock);
        return -1;
    }
    struct Burrow *v = vma->burrow;
    // Admission (G-2 + Warp-2): ANON (a netd flow ring), or a KERNEL-MINTED
    // share-admissible DMA subtype -- the device-passive weave (tapestryd's
    // framebuffer backing; TAPESTRY.md §18.1) or the GPU BO (GPU-DESIGN.md
    // §6.1; the device-WRITTEN argument on KObj_DMA.gpu_bo). Plain DMA
    // (virtqueue / descriptor class) + MMIO fail closed -- the same
    // structural gate burrow_share_into enforces at claim time; the
    // register-side copy keeps an inadmissible region out of the registry
    // entirely, and the two MUST widen together (the Warp-2b test failed
    // exactly here when only the claim side was widened).
    bool share_admissible = (v->type == BURROW_TYPE_DMA &&
                             v->kobj_dma != NULL &&
                             (v->kobj_dma->weave || v->kobj_dma->gpu_bo)) ||
                            (v->type == BURROW_TYPE_HOSTMEM &&
                             v->kobj_pci != NULL);
    // V-2: BURROW_TYPE_HOSTMEM joins the register-side gate IN LOCKSTEP with the
    // claim side (burrow_share_into). The two MUST widen together -- a hostmem
    // Burrow admitted at claim but rejected here is the Warp-2b half-widen bug.
    if (v->type != BURROW_TYPE_ANON && !share_admissible) {
        spin_unlock(&p->as->lock);
        return -1;
    }
    // The claim maps the whole region read-write, so the caller must have all of it so,
    // which W^X makes no-exec too. One that may only read a region cannot give it away for
    // writing: the kernel's clock page is mapped into every space, and a block sealed
    // against writing may be shared by a fork (I-12, I-44). A piece of a mapping that was
    // cut says nothing of the rest.
    if ((vma->prot & VMA_PROT_WRITE) == 0 ||
        vma->vaddr_end - vma->vaddr_start != ring_size ||
        (u64)burrow_get_size(v) != ring_size) {
        spin_unlock(&p->as->lock);
        return -1;
    }
    burrow_note_written_past(v);         // in this hold: no fork may come between
    burrow_ref(v);                       // temp ref: keep v alive across the gap
    spin_unlock(&p->as->lock);

    u64 share_id = weft_share_register(p, v);   // takes its OWN registration pin
    burrow_unref(v);                            // drop the temp ref
    if (share_id == 0) return -1;               // full registry -> the flow stays byte-copy

    // share_id is a u64 monotonic from 1; it stays well below the s64 sign bit
    // (a positive return) until 2^63 zero-copy flows -- unreachable. Cast.
    return (s64)share_id;
}

// Undo a mapping of `b` this call made at [va, va + len), only while that is
// still exactly what sits there. The caller dropped as->lock since the map,
// and a sibling thread may have detached it and placed its own mapping at
// the same VA: the weft clunk's identity guard (G-2 audit F1). Caller holds
// as->lock, and finishes `gone` after it.
static void unmap_if_still_ours(struct Proc *p, struct Burrow *b, u64 va, size_t len,
                                struct vma_dead *gone) {
    struct Vma *v = vma_lookup(p, va);
    if (v && v->burrow == b && v->vaddr_start == va && v->vaddr_end - va == len)
        (void)burrow_unmap_dead_in(p->as, va, len, gone);
}

// The claim-and-map half of SYS_WEFT_MAP (after Tweft returned a share_id).
// Claims the share (consume-once -> the registration pin transfers to us), maps
// the ring whole into the guest, records the binding. Returns the guest ring VA,
// dropping every ref it took on any failure.
VISIBLE_IF_KERNEL_TESTS
s64 weft_map_claimed(struct Proc *p, struct dev9p_priv *priv,
                            u64 share_id, u32 ring_entries, u64 hint_va) {
    (void)hint_va;   // v1.0: the kernel picks the VA (hint reserved for v1.x)

    struct retain_claim sharer;
    struct Burrow *v = weft_share_claim_offered(share_id, priv->client->server_stripes, &sharer);
    if (!v) {
        // The id was already consumed, or is not this session's server's to
        // offer. If a concurrent SYS_WEFT_MAP on this SAME
        // data fd won the race (netd returned the same share_id idempotently for
        // the two Tweft(F)), return its cached VA; else it is a genuinely bad /
        // replayed / forged / UNREGISTERED id (SYS_WEFT_UNSHARE disarmed it --
        // the retire-vs-claim NoStaleMap gate: removal-before-free + this
        // live-registry lookup, tapestry_present.tla Map's wstate guard).
        struct weft_binding *winner = __atomic_load_n(&priv->weft, __ATOMIC_ACQUIRE);
        if (winner) return (s64)winner->guest_va;
        return -1;
    }

    // G-2 kind decision: the kernel-minted Burrow type is the authority; the
    // server's declared geometry must agree (ring: entries != 0; weave:
    // entries == 0), else fail closed dropping the claimed pin -- a mismatch
    // means the server's declaration contradicts its own registered region.
    int kind = weft_claimed_kind(v, ring_entries);
    // The mapping and the binding's pin are two ways to keep the memory, and neither ends
    // with the other: a claim for each. The sharer's ends when these stand.
    struct retain_hold *mapped = NULL, *pinned = NULL;
    bool paid = kind >= 0 && retain_hold_new(burrow_retainee(v), p->account, &mapped) &&
                retain_hold_new(burrow_retainee(v), p->account, &pinned);
    if (!paid) {
        burrow_unref(v);                 // the sharer's pin, and only then its claim
        retain_settle(&sharer);
        retain_hold_put(mapped);
        return kind < 0 ? -1 : -T_E_NOMEM;
    }
    retain_settle(&sharer);

    size_t bsize = burrow_get_size(v);

    // Place + share the whole region into the guest's burrow-attach window (so
    // the returned VA is detach-able by the native client, the SYS_BURROW_ATTACH
    // shape). burrow_share_into takes the guest mapping ref (mapping_count) AND
    // charges the guest's shared-in budget (Proc.shared_map_pages, the I-32
    // fifth axis -- R2-F3): the pages are the SHARER's commit, so page_count is
    // untouched, but the cross-Proc pin is bounded + accounted.
    spin_lock(&p->as->lock);
    u64 va;
    if (vma_find_gap(p, bsize, EXEC_USER_BURROW_BASE, EXEC_USER_BURROW_TOP, &va) != 0) {
        spin_unlock(&p->as->lock);
        burrow_unref(v);                 // drop the claimed registration pin
        retain_hold_put(mapped);
        retain_hold_put(pinned);
        return -1;
    }
    if (burrow_share_into(p, v, va, VMA_PROT_RW) != 0) {
        spin_unlock(&p->as->lock);
        burrow_unref(v);
        retain_hold_put(mapped);
        retain_hold_put(pinned);
        return -1;
    }
    vma_retain_in(p->as, va, v, mapped);
    spin_unlock(&p->as->lock);

    // Build the binding -- it will OWN the registration pin (transferred from
    // the claim). RING: compute the kernel-private ring view (geometry) from
    // the Burrow's KVA + the netd-reported ring_entries. WEAVE: no view (the
    // §18.11 F10 framebuffer branch -- the map IS the deliverable; the kind
    // gate keeps every Tweftio consumer off it); record the mapping pid for
    // the clunk-unmap. On OOM / invalid geometry / a non-weave Burrow, drop
    // BOTH the guest mapping AND the pin.
    struct weft_binding *b = weft_kind_maponly(kind)
        ? weft_binding_alloc_maponly(v, va, (u32)bsize, p->pid)
        : weft_binding_alloc(v, va, (u32)bsize, ring_entries);
    struct vma_dead gone = { 0 };
    if (!b) {
        spin_lock(&p->as->lock);
        unmap_if_still_ours(p, v, va, bsize, &gone);
        spin_unlock(&p->as->lock);
        vma_dead_finish(&gone);
        burrow_unref(v);
        retain_hold_put(pinned);
        return -1;
    }
    b->hold = pinned;

    // Install atomically. A concurrent SYS_WEFT_MAP on this SAME fd (a
    // multi-thread guest) that ALSO built a binding (its own ring, a DISTINCT
    // share_id) races us: exactly one CAS wins. The loser tears its ring down
    // (guest mapping + the pin via weft_binding_release) and returns the
    // winner's cached VA -- no leak, no double-owned priv->weft.
    struct weft_binding *expected = NULL;
    if (!__atomic_compare_exchange_n(&priv->weft, &expected, b, false,
                                     __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        spin_lock(&p->as->lock);
        unmap_if_still_ours(p, v, va, bsize, &gone);
        spin_unlock(&p->as->lock);
        vma_dead_finish(&gone);
        weft_binding_release(b);         // unrefs b->burrow (the pin) + frees b
        return (s64)expected->guest_va;  // expected == the winner's live binding
    }
    // G-3 (R2-F3): a WEAVE binding enters the orphan reaper's registry so a
    // dead compositor's stale client mapping is force-reclaimed after the
    // grace. Registered only by the CAS WINNER (the loser's binding was just
    // torn down), with no locks held, while the caller's #844 Spoor ref
    // still pins priv (a sibling-thread close cannot run until the syscall's
    // handle_put) -- so the register-vs-close order is structural. The
    // session pointers are borrowed via priv (see weft.h).
    if (weft_kind_maponly(kind))
        weft_reap_register(b, priv->attached_owner, priv->client);
    return (s64)va;
}

// SYS_WEFT_MAP: lazily map a /net data fd's per-flow ring into the caller. The
// guest side.
VISIBLE_IF_KERNEL_TESTS
s64 sys_weft_map_for_proc(struct Proc *p, hidx_t data_fd, u64 hint_va) {
    if (!p) return -1;

    struct Handle dh;
    if (handle_get(p, data_fd, &dh) != 0)  return -1;
    if (dh.kind != KOBJ_SPOOR)             { handle_put(&dh); return -1; }
    struct Spoor *spoor = (struct Spoor *)dh.obj;

    struct dev9p_priv *priv = dev9p_priv_of(spoor);
    if (!priv) { handle_put(&dh); return -1; }   // not a dev9p file

    // The mapping is read and written whatever the file was opened for, and the clients of the
    // compositor and the GPU open it for reading. To a confined Proc a file is no more
    // than its rights (docs/BROWSER-IPC-DESIGN.md section 10).
    const rights_t both = RIGHT_READ | RIGHT_WRITE;
    if (proc_confined(p) && (dh.rights & both) != both) { handle_put(&dh); return -T_E_ACCES; }

    // Idempotent fast path: already mapped -> return the cached VA (no Tweft).
    struct weft_binding *existing = __atomic_load_n(&priv->weft, __ATOMIC_ACQUIRE);
    if (existing) {
        u64 va = existing->guest_va;
        handle_put(&dh);
        return (s64)va;
    }

    // Resolve (client, fid F) + issue Tweft(F) -> Rweft(share_id) on the shared
    // /net client. The blocking round-trip is the #841 elected reader +
    // #811-death-interruptible; the handle_get ref keeps the Spoor (hence the
    // client -- dev9p's lifecycle invariant) alive across it.
    struct p9_client *client = NULL;
    u32 fid = 0;
    if (dev9p_client_fid(spoor, &client, &fid) != 0) { handle_put(&dh); return -1; }

    struct p9_weft_geom geom;
    int e = p9_client_weft(client, fid, &geom);
    if (e != 0) { handle_put(&dh); return -1; }   // e.g. a server with no Tweft handler (pre-6b)

    s64 r = weft_map_claimed(p, priv, geom.share_id, geom.ring_entries, hint_va);
    handle_put(&dh);
    return r;
}

// SYS_WEFT_UNSHARE: disarm one of the caller's own un-claimed shares (G-2 --
// the retire/reweave NoStaleMap disarm + the #289 minted-but-unclaimed GC).
static s64 sys_weft_unshare_for_proc(struct Proc *p, u64 share_id) {
    if (!p) return -1;
    // The same driver-tier gate as SYS_WEFT_SHARE (Weft-7 F1); the owner check
    // inside weft_share_unregister is the real authority -- only the
    // registrant's own entry is removable.
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return -1;
    return (s64)weft_share_unregister(p, share_id);
}

static s64 sys_weft_share_handler(u64 ring_va, u64 ring_size_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;
    return sys_weft_share_for_proc(t->proc, ring_va, ring_size_raw);
}

static s64 sys_weft_unshare_handler(u64 share_id) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;
    return sys_weft_unshare_for_proc(t->proc, share_id);
}

static s64 sys_weft_map_handler(u64 data_fd_raw, u64 hint_va) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;
    return sys_weft_map_for_proc(t->proc, sys_hidx_arg(data_fd_raw), hint_va);
}

// =============================================================================
// Loom -- the io_uring-inverted 9P ring transport (Loom-2a). kernel/loom.c owns
// the KObj_Loom + the ring substrate; these inners wire a ring into a Proc's
// address space + handle table (the sys_burrow_attach_for_proc factoring). The
// SQE dispatch + the submit-time pin + the CQE post (SYS_LOOM_ENTER) are Loom-3.
// =============================================================================

VISIBLE_IF_KERNEL_TESTS
int sys_loom_setup_held_for_proc(struct Proc *p, u32 entries, u32 flags,
                                 struct loom_params *out, hidx_t *out_fd,
                                 struct Loom **out_l) {
    if (!p || !out || !out_fd || !out_l)             return -T_E_INVAL;
    // Loom-4c accepts LOOM_SETUP_SQPOLL; LOOM_SETUP_CQSIZE (caller-chosen cq)
    // is still reserved until its sub-chunk lands, so reject it + any unknown bit.
    if (flags & ~LOOM_SETUP_SQPOLL)                  return -T_E_INVAL;
    if (entries == 0 || entries > LOOM_MAX_ENTRIES)  return -T_E_INVAL;
    if ((entries & (entries - 1u)) != 0)             return -T_E_INVAL;  // power of two

    // io_uring default: CQ twice the SQ. `entries` is a power of two <=
    // LOOM_MAX_ENTRIES, so cq_entries is a power of two <= 2*LOOM_MAX_ENTRIES.
    u32 cq_entries = entries * 2u;

    struct Loom *l = loom_create(entries, cq_entries, proc_resource_exempt(p));
    if (!l)                                          return -T_E_NOMEM;   // the pool or the cap refused (audit F10)
    // LOOM.md 8.5.1: the directory-mutation identity, bound before anything
    // below can publish the ring (the handle, or an SQPOLL kthread).
    l->ident     = p;
    l->ident_pid = p->pid;

    // #65 (I-32 / audit F1): the ring is anonymous pages mapped into the Proc's
    // address space -- the SAME memory-bomb class SYS_BURROW_ATTACH is capped
    // for. SYS_LOOM_SETUP is EL0-reachable + repeatable (close reuses the handle
    // slot while mapping_count keeps the ring VMA alive), so WITHOUT this charge
    // a non-TCB Proc accumulates uncharged anon up to the physical cliff,
    // defeating the per-Proc page cap. Charge ring_size's pages here (under the
    // same as->lock as the map -> exact); relief comes from SYS_BURROW_DETACH on
    // the ring VA (the ring is a normal VMA in the burrow window, so the existing
    // detach uncharge fires) or vma_drain at exit. The close-without-detach
    // accumulation therefore hits the budget (or the pool) instead of RAM.
    // #106: the buddy-rounded occupancy. loom_create's ring Burrow is an
    // ordinary burrow_create_anon, and ring_size is page-rounded but NOT
    // power-of-two rounded (it is the sum of four 64-aligned regions), so a
    // 3-page ring occupies 4. That occupancy is what the ring's charge record
    // carries, and the record -- never a size recomputed at a detach -- is what
    // the drop that frees the ring claims back: loom_free's, or the detach of a
    // mapping that outlived the Loom.
    // The entries for its held ops and its ops are charged in the same record, and freed
    // no later.
    u32 ring_pages = (u32)burrow_backing_pages((size_t)l->ring_size) +
                     loom_chain_pages(l) + loom_op_pages(l);
    u32 ring_size  = l->ring_size;

    // Map the ring RW into the burrow-attach window. burrow_map takes its OWN
    // mapping_count ref (vma_alloc -> burrow_acquire_mapping); the Loom keeps
    // its handle_count ref, so the ring stays alive while EITHER side holds it
    // (the #847 dual-refcount). vma_find_gap + burrow_map under one as->lock so
    // a sibling thread cannot claim the same gap.
    spin_lock(&p->as->lock);
    u64 vaddr;
    if (vma_find_gap(p, (size_t)l->ring_size, EXEC_USER_BURROW_BASE,
                     EXEC_USER_BURROW_TOP, &vaddr) != 0) {
        spin_unlock(&p->as->lock);
        loom_unref(l);
        return -T_E_NOMEM;
    }
    if (!proc_page_charge(p, ring_pages)) {
        spin_unlock(&p->as->lock);
        loom_unref(l);
        return -T_E_NOMEM;                           // over the per-Proc page cap
    }
    if (burrow_map(p, l->ring, vaddr, (size_t)l->ring_size, VMA_PROT_RW) != 0) {
        proc_page_uncharge(p, ring_pages);
        spin_unlock(&p->as->lock);
        loom_unref(l);
        return -T_E_NOMEM;
    }
    // #130/#131: bind the I-32 charge ledger in the SAME hold as the charge and
    // the map, so the charge follows the ring Burrow from the instant a sibling
    // thread can reach the mapping (the lock drops just below). Every later
    // failure path then settles by CLAIM: whichever drop frees the ring --
    // loom_free's, or a detach of a mapping that outlived the Loom -- refunds
    // it, exactly once. Refunding explicitly there instead was wrong whenever
    // the mapping survived the rollback (a sibling that trims or splits it
    // defeats an exact-geometry unmap): the pages stayed resident, refunded,
    // with no record left for their final drop to settle.
    l->owner      = p;
    l->owner_pid  = p->pid;
    l->ring_pages = ring_pages;
    burrow_charge_record(l->ring, p, ring_pages);
    spin_unlock(&p->as->lock);
#ifdef KERNEL_TESTS
    loom_setup_mapped_for_test(p, vaddr);
#endif

    // Loom-4c: spawn the SQPOLL poll-thread BEFORE installing the handle, so
    // every failure path below reclaims it through loom_unref -> loom_free's
    // join (loom_free sees l->sqpoll set and stops + reaps the kthread). The
    // earlier failure paths (above) ran with l->sqpoll == NULL, so loom_free
    // skipped the join there. The kthread immediately parks (no SQEs yet).
    if (flags & LOOM_SETUP_SQPOLL) {
        // The F1 thread-budget charge FIRST: the kthread counts against
        // this Proc's thread budget (its worker, whoever runs it). A
        // refusal here is the I-32 floor working, same as the page charge
        // above. loom_unref -> loom_free settles the charge via
        // sqpoll_charged on every later path, including a start failure.
        if (!proc_sqpoll_charge(p)) {
            (void)sys_loom_ring_detach(p, l, vaddr, ring_size);
            loom_unref(l);
            return -T_E_AGAIN;                       // as a thread create over the cap
        }
        l->sqpoll_charged = true;
        int src = loom_start_sqpoll(l, p);
        if (src != 0) {
            (void)sys_loom_ring_detach(p, l, vaddr, ring_size);
            loom_unref(l);
            return src;
        }
    }

    // Install the handle. It ADOPTS the Loom's creation refcount (=1): a later
    // handle_close -> handle_release_obj(KOBJ_LOOM) -> loom_unref drops it. On
    // alloc failure, the ring detach + loom_unref fully reclaim (handle_count to
    // 0 via loom_free's settled drop -- which first JOINS any spawned SQPOLL
    // kthread -- mapping_count to 0 via the detach).
    //
    // The instant the handle is installed a sibling thread can close it, and that
    // close drops the only reference and frees the Loom synchronously. So the
    // caller gets a reference of its own, taken before the install: everything
    // below, and the caller's rollback, still touch l.
    loom_ref(l);
    hidx_t fd = handle_alloc(p, KOBJ_LOOM, RIGHT_READ | RIGHT_WRITE, l);
    if (fd < 0) {
        (void)sys_loom_ring_detach(p, l, vaddr, ring_size);
        loom_unref(l);
        loom_unref(l);
        return fd;
    }
#ifdef KERNEL_TESTS
    loom_setup_installed_for_test(p, fd);
#endif

    out->flags         = flags;   // echo the granted setup flags (LOOM_SETUP_SQPOLL)
    out->sq_entries    = l->sq_entries;
    out->cq_entries    = l->cq_entries;
    out->ring_size     = l->ring_size;
    out->ring_va       = vaddr;
    out->hdr_off       = l->hdr_off;
    out->sq_array_off  = l->sq_array_off;
    out->sqe_off       = l->sqe_off;
    out->cqe_off       = l->cqe_off;
    out->sq_array_size = l->sq_array_size;
    out->sqe_size      = l->sqe_size;
    out->cqe_size      = l->cqe_size;
    out->_resv0        = 0;
    out->_resv1[0] = out->_resv1[1] = out->_resv1[2] = out->_resv1[3] = 0;
    *out_fd = fd;
    *out_l  = l;
    return 0;
}

#ifdef KERNEL_TESTS
int sys_loom_setup_for_proc(struct Proc *p, u32 entries, u32 flags,
                            struct loom_params *out, hidx_t *out_fd) {
    struct Loom *l = NULL;
    int rc = sys_loom_setup_held_for_proc(p, entries, flags, out, out_fd, &l);
    if (rc == 0) loom_unref(l);   // may free it, if the fd is already closed
    return rc;
}
#endif // KERNEL_TESTS

VISIBLE_IF_KERNEL_TESTS
int sys_loom_register_for_proc(struct Proc *p, hidx_t loom_fd, u32 op,
                               const hidx_t *fds, u32 n) {
    if (!p)                            return -T_E_INVAL;
    if (op != LOOM_REGISTER_HANDLES)   return -T_E_INVAL;   // BUFFERS has its own entry
    if (n > LOOM_MAX_REG_HANDLES)      return -T_E_INVAL;
    if (n > 0 && !fds)                 return -T_E_INVAL;

    // A dead or foreign descriptor is -EBADF, as on the private route: a client
    // tells a ring closed under it from its own error by this answer.
    struct Handle lh;
    if (handle_get(p, loom_fd, &lh) != 0)  return -T_E_BADF;
    if (lh.kind != KOBJ_LOOM)              { handle_put(&lh); return -T_E_BADF; }
    struct Loom *l = (struct Loom *)lh.obj;
    // A private ring names its services through registered targets instead.
    if (loom_is_private(l))                { handle_put(&lh); return -T_E_OPNOTSUPP; }

    // Resolve each fd -> KOBJ_SPOOR, taking the table's OWN ref + snapshotting
    // rights. handle_get holds a ref under the table lock; we spoor_ref a
    // SECOND, independent ref for the ring then handle_put the get's ref -- so
    // the ring's ref is decoupled from the caller's fd (the caller may close
    // it; the ring keeps the Spoor alive -- the I-30 submit-time-pin substrate).
    struct Spoor *spoors[LOOM_MAX_REG_HANDLES];
    rights_t      rights[LOOM_MAX_REG_HANDLES];
    u32 got = 0;
    int rc = -T_E_BADF;   // a listed descriptor names nothing, or not a Spoor
    for (u32 i = 0; i < n; i++) {
        struct Handle sh;
        if (handle_get(p, fds[i], &sh) != 0)   goto rollback;
        if (sh.kind != KOBJ_SPOOR)             { handle_put(&sh); goto rollback; }
        spoor_ref((struct Spoor *)sh.obj);
        spoors[got] = (struct Spoor *)sh.obj;
        rights[got] = sh.rights;
        got++;
        handle_put(&sh);
    }

    // loom_register_handles ADOPTS the `got` refs on success. It fails when a
    // dev9p Spoor's write-behind flush fails (a death, a caught note, or the
    // server) or had latched an error, and then installs nothing, so the refs
    // are still ours to drop; its errno is the caller's.
    rc = loom_register_handles(l, spoors, rights, got);
    if (rc != 0) goto rollback;
    handle_put(&lh);
    return 0;

rollback:
    for (u32 i = 0; i < got; i++) spoor_clunk(spoors[i]);
    handle_put(&lh);
    return rc;
}

VISIBLE_IF_KERNEL_TESTS
int sys_loom_register_buffers_for_proc(struct Proc *p, hidx_t loom_fd,
                                       const struct loom_buf_reg *bufs, u32 n) {
    if (!p)                            return -T_E_INVAL;
    if (n > LOOM_MAX_REG_BUFFERS)      return -T_E_INVAL;
    if (n > 0 && !bufs)               return -T_E_INVAL;

    struct Handle lh;
    if (handle_get(p, loom_fd, &lh) != 0)  return -T_E_BADF;
    if (lh.kind != KOBJ_LOOM)              { handle_put(&lh); return -T_E_BADF; }
    struct Loom *l = (struct Loom *)lh.obj;

    // handle_get holds a ref on the Loom across the call (the #844 by-value
    // snapshot with the obj ref held, table lock released), so loom_free cannot
    // run while loom_register_buffers walks p->as->lock -- no lock nesting between
    // the handle-table lock and p->as->lock.
    int rc = loom_is_private(l) ? loom_private_register_buffers_routed(l, p, bufs, n)
                                : loom_register_buffers(l, p, bufs, n);
    handle_put(&lh);
    return rc;
}

bool sys_loom_ring_detach(struct Proc *p, struct Loom *l, u64 ring_va, u32 ring_size) {
    struct vma_dead gone = { 0 };
    bool detached = false;
    spin_lock(&p->as->lock);
    // The exact mapping setup made, decided in the hold that removes it: a range
    // detach would remove whatever a sibling thread mapped there since. Not
    // burrow_unmap either: that drops the mapping with no payer, so when it is
    // the final drop the ring's charge record dies unrefunded.
    struct Vma *v = vma_lookup_in(p->as, ring_va);
    if (v && v->burrow == l->ring && v->vaddr_start == ring_va &&
        v->vaddr_end == ring_va + (u64)ring_size)
        detached = vma_detach_range_in(p->as, proc_resource_exempt(p), p,
                                       ring_va, ring_size, 0, &gone) == 0;
    spin_unlock(&p->as->lock);
    vma_dead_finish(&gone);
    return detached;
}

VISIBLE_IF_KERNEL_TESTS
void sys_loom_setup_rollback(struct Proc *p, hidx_t fd, struct Loom *l,
                             u64 ring_va, u32 ring_size) {
    (void)handle_close_obj(p, fd, KOBJ_LOOM, l);
    (void)sys_loom_ring_detach(p, l, ring_va, ring_size);
    loom_unref(l);
}

static s64 sys_loom_setup_handler(u64 entries_raw, u64 params_va) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (entries_raw > 0xffffffffull)                 return -T_E_INVAL;
    if (!sys_validate_user_buf(params_va, sizeof(struct loom_params))) return -T_E_FAULT;

    // Read the one IN field (params.flags, u32 at offset 0); the rest is OUT.
    u8 fb[4];
    for (int i = 0; i < 4; i++)
        if (uaccess_load_u8(params_va + (u64)i, &fb[i]) != 0) return -T_E_FAULT;
    u32 flags = (u32)fb[0] | ((u32)fb[1] << 8) | ((u32)fb[2] << 16) | ((u32)fb[3] << 24);

    struct loom_params kp;
    hidx_t fd;
    struct Loom *l = NULL;
    // The private service bits route to their own inner, which reports an errno
    // (-EOPNOTSUPP in every image built without the qualification lever).
    bool private_ring = (flags & (LOOM_SETUP_PRIVATE_SERVICE | LOOM_SETUP_SERVICE_BUFFERS)) != 0;
    int rc = private_ring
        ? loom_private_setup_held_for_proc(p, (u32)entries_raw, flags, &kp, &fd, &l)
        : sys_loom_setup_held_for_proc(p, (u32)entries_raw, flags, &kp, &fd, &l);
    if (rc != 0) return rc;

    // Copy the geometry back. A fault mid-writeback fully rolls back the setup,
    // so a faulting caller never leaks a ring -- or its charge -- it cannot see.
    // The descriptor is already published, so a sibling thread may have closed
    // and reused its number, or remapped the ring's VA: the reference held here
    // is what lets the rollback undo only what is still this ring.
    const u8 *src = (const u8 *)&kp;
    for (u64 i = 0; i < sizeof(struct loom_params); i++) {
        if (uaccess_store_u8(params_va + i, src[i]) != 0) {
            sys_loom_setup_rollback(p, fd, l, kp.ring_va, kp.ring_size);
            return -T_E_FAULT;
        }
    }
    loom_unref(l);
    return (s64)fd;
}

// The caller's record, for a private register op's result copyout.
struct loom_record_user { u64 va; };
static int loom_record_copyout_user(void *ctx, u32 offset, const void *src, u32 len) {
    u64 base = ((const struct loom_record_user *)ctx)->va;
    const u8 *b = (const u8 *)src;
    for (u32 i = 0; i < len; i++)
        if (uaccess_store_u8(base + offset + i, b[i]) != 0) return -T_E_FAULT;
    return 0;
}

// Register ops 2..9: one versioned record, copied into kernel memory exactly
// once at the size its op fixes, then never read from the user again.
static s64 sys_loom_register_private(struct Proc *p, hidx_t loom_fd, u32 op,
                                     u64 arg_va, u64 nargs_raw) {
    if (!loom_private_routed())                      return -T_E_OPNOTSUPP;
    u32 size = loom_private_record_size(op);
    if (nargs_raw != 1 || !arg_va || !size)          return -T_E_INVAL;
    if (!sys_validate_user_buf(arg_va, size))        return -T_E_FAULT;
    struct Handle lh;
    if (handle_get(p, loom_fd, &lh) != 0)            return -T_E_BADF;
    if (lh.kind != KOBJ_LOOM)                        { handle_put(&lh); return -T_E_BADF; }
    // REAP, ABORT, QUERY and RETURN fit here, so memory cannot refuse what lets go of it.
    u64 small[8];
    u8 *record = size <= sizeof(small) ? (u8 *)small : kmalloc(size, KP_ZERO);
    if (!record)                                     { handle_put(&lh); return -T_E_NOMEM; }
    int rc = 0;
    for (u32 i = 0; i < size && !rc; i++)
        if (uaccess_load_u8(arg_va + i, &record[i]) != 0) rc = -T_E_FAULT;
    if (!rc) {
        struct loom_record_user ctx = { .va = arg_va };
        rc = loom_private_register_record((struct Loom *)lh.obj, p, op, record,
                                          loom_record_copyout_user, &ctx);
    }
    if (record != (u8 *)small) kfree(record);
    handle_put(&lh);
    return rc;
}

// Every refusal is a negative errno (LOOM.md 8.1): -EBADF for a loom_fd or
// fds[i] that is not open, -EFAULT for an argument array the kernel cannot
// read, a failed write-behind flush's own errno, -EINVAL for the rest.
static s64 sys_loom_register_handler(u64 loom_fd_raw, u64 op_raw,
                                     u64 arg_va, u64 nargs_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -T_E_INVAL;
    struct Proc *p = t->proc;
    if (op_raw > 0xffffffffull)                      return -T_E_INVAL;
    u32 op = (u32)op_raw;
    hidx_t loom_fd = sys_hidx_arg(loom_fd_raw);

    // nargs is checked at full width on both routes: != 1 here, against the cap
    // below.
    if (loom_private_register_op(op))
        return sys_loom_register_private(p, loom_fd, op, arg_va, nargs_raw);

    if (op == LOOM_REGISTER_HANDLES) {
        if (nargs_raw > LOOM_MAX_REG_HANDLES)        return -T_E_INVAL;
        u32 n = (u32)nargs_raw;
        hidx_t fds[LOOM_MAX_REG_HANDLES];
        if (n > 0) {
            if (!sys_validate_user_buf(arg_va, (u64)n * sizeof(u32))) return -T_E_FAULT;
            for (u32 i = 0; i < n; i++) {
                u8 fb[4];
                for (int b = 0; b < 4; b++)
                    if (uaccess_load_u8(arg_va + (u64)i * 4u + (u64)b, &fb[b]) != 0)
                        return -T_E_FAULT;
                u32 v = (u32)fb[0] | ((u32)fb[1] << 8) | ((u32)fb[2] << 16) | ((u32)fb[3] << 24);
                fds[i] = (hidx_t)v;
            }
        }
        return (s64)sys_loom_register_for_proc(p, loom_fd, op, n > 0 ? fds : NULL, n);
    }

    if (op == LOOM_REGISTER_BUFFERS) {
        if (nargs_raw > LOOM_MAX_REG_BUFFERS)        return -T_E_INVAL;
        u32 n = (u32)nargs_raw;
        struct loom_buf_reg bufs[LOOM_MAX_REG_BUFFERS];
        if (n > 0) {
            if (!sys_validate_user_buf(arg_va, (u64)n * sizeof(struct loom_buf_reg)))
                return -T_E_FAULT;
            // Copy each {u64 va; u64 len} byte-by-byte (TOCTOU-safe; never re-read
            // after the kernel snapshot) and assemble little-endian.
            for (u32 i = 0; i < n; i++) {
                u64 base = arg_va + (u64)i * (u64)sizeof(struct loom_buf_reg);
                u8 raw[16];
                for (int b = 0; b < 16; b++)
                    if (uaccess_load_u8(base + (u64)b, &raw[b]) != 0) return -T_E_FAULT;
                u64 va = 0, len = 0;
                for (int b = 0; b < 8; b++) {
                    va  |= (u64)raw[b]      << (8 * b);
                    len |= (u64)raw[8 + b]  << (8 * b);
                }
                bufs[i].va  = va;
                bufs[i].len = len;
            }
        }
        return (s64)sys_loom_register_buffers_for_proc(p, loom_fd, n > 0 ? bufs : NULL, n);
    }

    return -T_E_INVAL;   // unknown register op
}

VISIBLE_IF_KERNEL_TESTS
int sys_loom_enter_for_proc(struct Proc *p, hidx_t loom_fd, u32 to_submit,
                            u32 min_complete, u32 flags) {
    if (!p) return -T_E_INVAL;
    // handle_get holds a loom ref (loom_ref via handle_acquire_obj) for the whole
    // call, so loom_free cannot run concurrently with loom_enter -- the reap +
    // any submit run against a live ring; the abandon-before-free quiesce only
    // happens once this ref (and the table's) drop. handle_put drops it after.
    struct Handle lh;
    if (handle_get(p, loom_fd, &lh) != 0)  return -T_E_BADF;
    if (lh.kind != KOBJ_LOOM)              { handle_put(&lh); return -T_E_BADF; }
    struct Loom *l = (struct Loom *)lh.obj;
    int rc = loom_is_private(l) ? loom_private_enter(l, p, to_submit, min_complete, flags)
                                : loom_enter(l, to_submit, min_complete, flags);
    handle_put(&lh);
    return rc;
}

static s64 sys_loom_enter_handler(u64 loom_fd_raw, u64 to_submit_raw,
                                  u64 min_complete_raw, u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -T_E_INVAL;
    if ((to_submit_raw | min_complete_raw | flags_raw) > 0xffffffffull)
        return -T_E_INVAL;
    return (s64)sys_loom_enter_for_proc(t->proc, sys_hidx_arg(loom_fd_raw),
                                        (u32)to_submit_raw, (u32)min_complete_raw,
                                        (u32)flags_raw);
}

// P6-pouch-wait-addr (sub-chunk 8): SYS_TORPOR_WAIT / SYS_TORPOR_WAKE
// SVC handlers — thin `current_thread()` wrappers over the testable
// `_for_proc` inners in `kernel/torpor.c`. timeout_us is signed s64
// (negative = block indefinitely); the syscall arg is delivered as u64
// so we round-trip through (s64) at the wrapper.
static s64 sys_torpor_wait_handler(u64 addr_va, u64 expected_raw,
                                   u64 timeout_us_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return TORPOR_ERR_EINVAL;
    u32 expected = 0;
    if (!sys_word32_arg(expected_raw, &expected))    return TORPOR_ERR_EINVAL;
    return sys_torpor_wait_for_proc(t->proc, addr_va, expected,
                                    (s64)timeout_us_raw);
}

static s64 sys_torpor_wake_handler(u64 addr_va, u64 count_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return TORPOR_ERR_EINVAL;
    if (count_raw > 0xffffffffull)                   return TORPOR_ERR_EINVAL;
    return sys_torpor_wake_for_proc(t->proc, addr_va, (u32)count_raw);
}

// Read only slot metadata under the existing handle-table lock. No capability or
// rights are acquired, no object reference outlives the call, and allocation pressure
// cannot turn a live descriptor into an invalid one. Range-check before narrowing.
static s64 sys_handle_flags_get_in(struct Proc *p, u64 hraw) {
    if (hraw >= (u64)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;
    struct handle_status st;
    if (handle_get_status(p, (hidx_t)hraw, &st) != 0) return -(s64)T_E_BADF;
    u64 word = st.cloexec ? (u64)SYS_HANDLE_CLOSE_ON_EXEC : 0;
    word |= (u64)(st.omode & 3u) << SYS_HANDLE_STATUS_OMODE_SHIFT;
    if (st.nonblock)                       word |= SYS_HANDLE_STATUS_NONBLOCK;
    if (st.omode & SYS_WALK_OPEN_OAPPEND)  word |= SYS_HANDLE_STATUS_APPEND;
    return (s64)word;
}

// The descriptor flag and target replacement share existing table ownership.
// Range checks precede narrowing; a failed mutation never re-queries a slot.
static s64 sys_handle_flags_set_in(struct Proc *p, u64 hraw, u64 flags) {
    if (flags & ~(u64)SYS_HANDLE_CLOSE_ON_EXEC) return -(s64)T_E_INVAL;
    if (hraw >= (u64)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;
    return handle_set_cloexec(p, (hidx_t)hraw, flags != 0) < 0
        ? -(s64)T_E_BADF : 0;
}

// SYS_HANDLE_DUP_LOWEST makes `target` a floor: POSIX F_DUPFD answers EINVAL
// for a floor out of range (an argument error) where dup2 answers EBADF for a
// target out of range, and a source may equal its floor -- the result never
// can, since the source's own slot is occupied. A floor too wide to be a number
// is clamped to HANDLE_NUMBER_MAX rather than refused here, so the checked core
// decides it AFTER the source (a closed source is EBADF whatever the floor).
static s64 sys_handle_dup_to_in(struct Proc *p, u64 old, u64 target, u64 flags,
                                u64 devno, u64 qid_path) {
    if (flags & ~(u64)(SYS_HANDLE_CLOSE_ON_EXEC | SYS_HANDLE_DUP_LOWEST | SYS_HANDLE_MOVE |
                       SYS_HANDLE_EXPECT))
        return -(s64)T_E_INVAL;
    if ((flags & SYS_HANDLE_DUP_LOWEST) && (flags & (SYS_HANDLE_MOVE | SYS_HANDLE_EXPECT)))
        return -(s64)T_E_INVAL;
    bool cloexec = (flags & SYS_HANDLE_CLOSE_ON_EXEC) != 0;
    if (old >= (u64)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;
    if (flags & SYS_HANDLE_DUP_LOWEST) {
        // width: the arm that narrows runs only below HANDLE_NUMBER_MAX
        hidx_t floor = target >= (u64)HANDLE_NUMBER_MAX ? HANDLE_NUMBER_MAX : (hidx_t)target;
        return handle_dup_posix_checked(p, (hidx_t)old, floor, cloexec);
    }
    if (target >= (u64)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;
    if (old == target) return -(s64)T_E_INVAL;
    if (flags & SYS_HANDLE_EXPECT) {
        const struct file_ident want = { devno, qid_path };
        return handle_replace_expected(p, (hidx_t)old, (hidx_t)target, cloexec,
                                       (flags & SYS_HANDLE_MOVE) != 0, &want);
    }
    if (flags & SYS_HANDLE_MOVE)
        return handle_move_to(p, (hidx_t)old, (hidx_t)target, cloexec);
    return handle_dup_to_checked(p, (hidx_t)old, (hidx_t)target, cloexec);
}

static s64 sys_handle_flags_get_handler(u64 hraw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    return sys_handle_flags_get_in(t->proc, hraw);
}

static s64 sys_handle_flags_set_handler(u64 hraw, u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    return sys_handle_flags_set_in(t->proc, hraw, flags);
}

static s64 sys_handle_dup_to_handler(u64 old, u64 target, u64 flags, u64 devno, u64 qid_path) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    return sys_handle_dup_to_in(t->proc, old, target, flags, devno, qid_path);
}

#ifdef KERNEL_TESTS
s64 sys_handle_flags_get_for_test(struct Proc *p, u64 h) {
    return sys_handle_flags_get_in(p, h);
}
#endif // KERNEL_TESTS
#ifdef KERNEL_TESTS
s64 sys_handle_flags_set_for_test(struct Proc *p, u64 h, u64 flags) {
    return sys_handle_flags_set_in(p, h, flags);
}
#endif // KERNEL_TESTS
#ifdef KERNEL_TESTS
s64 sys_handle_dup_to_for_test(struct Proc *p, u64 old, u64 target, u64 flags) {
    return sys_handle_dup_to_in(p, old, target, flags, 0, 0);
}
s64 sys_handle_dup_to_expect_for_test(struct Proc *p, u64 old, u64 target, u64 flags,
                                      u64 devno, u64 qid_path) {
    return sys_handle_dup_to_in(p, old, target, flags, devno, qid_path);
}
#endif // KERNEL_TESTS

static s64 sys_dup_handler(u64 hraw, u64 new_rights_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    // handle_dup validates rights subset internally; the static_assert
    // on RIGHT_ALL bounds the legal bit-set range.
    if (new_rights_raw & ~(u64)RIGHT_ALL)             return -1;
    hidx_t nh = handle_dup(p, sys_hidx_arg(hraw), (rights_t)new_rights_raw);
    return (s64)nh;
}

// =============================================================================
// SYS_MOUNT / SYS_UNMOUNT — graft / remove a Spoor in the caller's Territory
// mount table (P5-mount-syscall).
// =============================================================================
//
// User-visible body of `mount(source_spoor_fd, target_path, flags) → 0`
// and `unmount(target_path)` per ARCH §9.6.1 + §11.2. Thin SVC wrappers
// over `kernel/territory.c::mount` and `::unmount`.
//
// The mount-table primitive does the per-entry spoor_ref / spoor_unref
// + the MountRefcountConsistency invariant (specs/territory.tla). The
// SVC handlers' job is the user-facing checks: look up the KOBJ_SPOOR
// fd, validate flags + rights, and route into the C-API.
//
// Composition with SYS_ATTACH_9P: a dev9p-backed root Spoor from
// SYS_ATTACH_9P has its dev9p_priv.attached_owner populated; closing
// its last fd tears down the 9P session. SYS_MOUNT bumps the Spoor's
// refcount, so even if the caller closes their attach_9p fd after
// mounting, the mount-table entry's ref keeps the session alive. The
// session is torn down only when unmount() (or Territory destruction)
// drops the LAST reference.

// MREPL / MBEFORE / MAFTER / MCREATE are 0x0001 / 0x0002 / 0x0004 /
// 0x0008 per territory.h; MNOEXEC (#217) is 0x0010; MPHENO_LINUX (section 13)
// is 0x0020. Mask out everything else — userspace supplying junk bits is rejected
// at the syscall layer (mount() in territory.c is silent on extra bits, but we
// want a tight contract at the boundary).
//
// Adding a flag REQUIRES adding it here: this allowlist is why a new bit is
// safe to introduce (an old caller's junk still fails) and equally why a new
// bit that is not listed is silently unusable -- the mount would just fail
// -1 with nothing naming the cause.
//
// MPHENO_LINUX is UNGATED here (like MNOEXEC): setting it is a namespace edit that
// confers ABI shape, never authority (I-43; section 13.4) -- a user marking a mount
// in their OWN namespace grants their own procs nothing `viv run` could not. The
// phenotype it declares is bounded to binaries resolved THROUGH the mount.
#define SYS_MOUNT_VALID_FLAGS  ((u32)(MREPL | MBEFORE | MAFTER | MCREATE | MNOEXEC | MPHENO_LINUX))

// Inner — testable kernel-internally with a Proc handle + a RESOLVED
// mount-point Spoor (stalk-2: the SVC wrapper stalk's the path; this inner
// does the source rights gate + flags check + Plan 9's Emount + the
// mount-table op). Each refusal answers its errno (ERRORS.md "Mount and
// unmount"); only the NULL guards, which EL0 cannot reach, stay -1. The mount
// table keys on the mount point's (dc, devno, qid.path) identity, extracted
// inside territory.c::mount, which retains the mountpoint Spoor (its own ref)
// only as the covered member of a union the mount starts.
VISIBLE_IF_KERNEL_TESTS
int sys_mount_for_proc(struct Proc *p, hidx_t source_fd,
                       struct Spoor *mountpoint, u32 flags) {
    if (!p)                                          return -1;
    if (!p->territory)                               return -1;
    if (!mountpoint)                                 return -1;
    if (flags & ~SYS_MOUNT_VALID_FLAGS)               return -T_E_INVAL;
    // UM-8 F10: MREPL / MBEFORE / MAFTER are mutually-exclusive placement modes
    // (Plan 9; territory.tla models one `mb` boolean + a repl action). More than
    // one set is a caller error -- mount()'s dispatch would silently take MREPL
    // then MBEFORE -- so reject loudly rather than act on an ambiguous request.
    // (place & (place-1)) != 0 iff more than one placement bit is set.
    u32 place = flags & (u32)(MREPL | MBEFORE | MAFTER);
    if (place & (place - 1))                          return -T_E_INVAL;

    // RIGHT_READ on the source: a mount holder consumes the source's
    // tree (walks it, reads files through it). A handle without READ
    // is structurally useless as a mount source. RIGHT_TRANSFER is
    // separately required for cross-Proc transfer surfaces (Phase 5+),
    // not for the mount installation itself.
    struct Spoor *source = sys_lookup_spoor(p, source_fd, RIGHT_READ);
    if (!source)                                     return -T_E_BADF;

    // Plan 9 cmount's Emount (ARCH 9.6.1): a source whose type differs from the
    // point's would leave a name walked as one kind of file resolving as the
    // other, whatever the flags; and only a replacement may stand at a file,
    // because every other placement keeps the members already there and stalk
    // searches two or more members as a directory. Plan 9 refuses
    // `order != MREPL` at a file, where its flag 0 is MREPL; here a flagless
    // mount appends, so it is refused with MBEFORE and MAFTER.
    bool source_dir = (source->qid.type & QTDIR) != 0;
    bool point_dir  = (mountpoint->qid.type & QTDIR) != 0;
    if (source_dir != point_dir || (!point_dir && !(flags & (u32)MREPL))) {
        spoor_clunk(source);
        return -T_E_NOTDIR;
    }
    // Mounted, a file has a name, and a name opens with the user's authority and not with
    // the rights of the handle it was given (BROWSER-IPC-DESIGN 10).
    if (!source_dir && proc_confined(p)) {
        spoor_clunk(source);
        return -T_E_ACCES;
    }

    // territory.c::mount handles: idempotency (no-op on duplicate), MREPL
    // (replace existing entry), the cycle, full-table and allocation refusals,
    // and the per-entry spoor_ref. It answers -3 for a cycle, -2 for a full
    // table and -4 when its entries cannot be allocated; its -1 (a NULL or
    // corrupt Spoor) cannot arise here.
    // #844: source is REF-HELD (a borrow); mount() takes its own per-entry
    // ref, so release the borrow after.
    int rc = mount(p->territory, source, mountpoint, flags);
    spoor_clunk(source);
    if (rc == -3)                                    return -T_E_LOOP;
    if (rc == -2)                                    return -T_E_NOSPC;
    if (rc == -4)                                    return -T_E_NOMEM;
    return rc == 0 ? 0 : -1;
}

// Inner — testable kernel-internally. Returns 0 on success, -T_E_INVAL if no
// entry matches the mount point's identity (nothing is mounted there; Linux's
// umount2 answer).
VISIBLE_IF_KERNEL_TESTS
int sys_unmount_for_proc(struct Proc *p, struct Spoor *mountpoint) {
    if (!p)                                          return -1;
    if (!p->territory)                               return -1;
    if (!mountpoint)                                 return -1;
    if (unmount(p->territory, mountpoint) != 0)       return -T_E_INVAL;
    return 0;
}

// Resolve an absolute mount-point path from the caller's Territory root to its
// own Spoor identity (STALK_MOUNT: resolve, do NOT cross the final mount, do
// NOT open -- so a re-mount onto an already-mounted point keys on the SAME
// underlying identity and MREPL replaces it). Shared by SYS_MOUNT + UNMOUNT.
// Returns the owned mount-point Spoor (ref==1; the caller clunks it after the
// table op), or NULL with *rc_out set to the refusal: SYS_OPEN_CREATE's path
// checks (-T_E_INVAL, -T_E_FAULT), then the resolver's errno. v1.0 resolves
// from root only (absolute paths); a relative-mount start_fd is a v1.x add.
static struct Spoor *sys_resolve_mountpoint(struct Proc *p,
                                            u64 path_va, u64 path_len_raw,
                                            s64 *rc_out) {
    *rc_out = -1;
    if (!p || !p->territory)                          return NULL;
    if (path_len_raw == 0 || path_len_raw > SYS_OPEN_PATH_MAX) {
        *rc_out = -(s64)T_E_INVAL;
        return NULL;
    }
    if (!sys_validate_user_buf(path_va, path_len_raw)) {
        *rc_out = -(s64)T_E_FAULT;
        return NULL;
    }

    // RW-4 SA-F1: REF-HELD root (was a bare borrow -- a concurrent pivot_root
    // could free `start` while stalk walks it -> UAF). Clunked after stalk below
    // (and on every early-return path that follows).
    struct Spoor *start = territory_root_ref(p->territory);
    if (!start)                                     { *rc_out = -(s64)T_E_NOENT; return NULL; }

    // Copy + validate the path (reject embedded NUL -- truncation / wire-leak
    // vector). '/' is allowed (multi-component); stalk tokenizes it. One byte
    // over so the NUL terminator is always writable at the max length.
    char path_scratch[SYS_OPEN_PATH_MAX + 1];
    for (u64 i = 0; i < path_len_raw; i++) {
        u8 b;
        if (uaccess_load_u8(path_va + i, &b) != 0) {
            spoor_clunk(start);
            *rc_out = -(s64)T_E_FAULT;
            return NULL;
        }
        if (b == '\0') {
            spoor_clunk(start);
            *rc_out = -(s64)T_E_INVAL;
            return NULL;
        }
        path_scratch[i] = (char)b;
    }
    path_scratch[path_len_raw] = '\0';

    int err = 0;
    struct Spoor *mp = stalk_err(p, start, path_scratch, path_len_raw,
                                 STALK_MOUNT, 0, &err);
    spoor_clunk(start);   // SA-F1: release the root ref (stalk only borrowed it)
    // stalk_err names a positive cause with every NULL; a 0 must never read as
    // success.
    if (!mp) *rc_out = err > 0 ? -(s64)err : -1;
    return mp;
}

static s64 sys_mount_handler(u64 path_va, u64 path_len_raw,
                             u64 source_fd_raw, u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (flags_raw > (u64)0xFFFFFFFFu)                 return -(s64)T_E_INVAL;
    // At full width, before the narrowing cast: (1 << 32) + 3 must not name
    // handle 3.
    if (source_fd_raw >= (u64)HANDLE_NUMBER_MAX)        return -(s64)T_E_BADF;

    s64 rc = -1;
    struct Spoor *mp = sys_resolve_mountpoint(p, path_va, path_len_raw, &rc);
    if (!mp)                                          return rc;

    rc = (s64)sys_mount_for_proc(p, sys_hidx_arg(source_fd_raw), mp, (u32)flags_raw);
    // territory.c::mount copied mp's identity (and took its own ref where it
    // keeps mp as a union's covered member) -- release ours.
    spoor_clunk(mp);
    return rc;
}

static s64 sys_unmount_handler(u64 path_va, u64 path_len_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;

    s64 rc = -1;
    struct Spoor *mp = sys_resolve_mountpoint(p, path_va, path_len_raw, &rc);
    if (!mp)                                          return rc;

    rc = (s64)sys_unmount_for_proc(p, mp);
    spoor_clunk(mp);
    return rc;
}

// =============================================================================
// P5-corvus-syscalls: v1.0 hardening syscalls (CORVUS-DESIGN.md §4.1.1).
// =============================================================================
//
// Each syscall sets a one-way per-Proc flag (PROC_FLAG_*) or performs
// a one-shot action. Consumed by corvus at startup to satisfy CORVUS-DESIGN
// invariants C-2 (mlock + dumpable) and the CSPRNG-seeded discipline C-15;
// login calls SET_DUMPABLE(0) + SET_TRACEABLE(0) on itself. Per-user stratumd
// calls none of them (it wipes secrets with its libc's explicit_bzero).

// SYS_MLOCKALL — pin pages. CAP_LOCK_PAGES required. Sets PROC_FLAG_MLOCKED.
// v1.0 has no swap; the flag is forward-compat scaffolding.
VISIBLE_IF_KERNEL_TESTS
int sys_mlockall_for_proc(struct Proc *p, u32 flags) {
    if (!p)                                          return -1;
    (void)flags;       // unused at v1.0; reserved for MCL_CURRENT/MCL_FUTURE
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_LOCK_PAGES) == 0)
        return -1;
    // Atomic OR: A-4c-2 made PROC_FLAG_CONSOLE_ATTACHED (same word) multi-writer
    // (the SAK kthread clears it on the console owner). If `p` is the console
    // owner, a non-atomic RMW here could race the SAK's atomic clear and lose it
    // (I-27). So every proc_flags RMW is atomic.
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_MLOCKED, __ATOMIC_RELAXED);
    return 0;
}

static s64 sys_mlockall_handler(u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (flags_raw > (u64)0xFFFFFFFFu)                 return -1;
    return (s64)sys_mlockall_for_proc(p, (u32)flags_raw);
}

// SYS_SET_DUMPABLE — the EXTRACTION seal (PROC_FLAG_NODUMP; DEBUG-FS-DESIGN 3.2).
// One-way to 0. Setting to 1 from a Proc that already has PROC_FLAG_NODUMP is REFUSED.
VISIBLE_IF_KERNEL_TESTS
int sys_set_dumpable_for_proc(struct Proc *p, u32 dumpable) {
    if (!p)                                          return -1;
    if (dumpable == 0) {
        proc_seal(p, PROC_FLAG_NODUMP);              // under the /proc readers' lock
        return 0;
    }
    if (dumpable == 1) {
        // Refuse re-enable: corvus's no-coredump posture is one-way.
        if (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED) & PROC_FLAG_NODUMP)
            return -1;
        return 0;                                     // already dumpable
    }
    return -1;                                       // bad arg
}

static s64 sys_set_dumpable_handler(u64 dumpable_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (dumpable_raw > (u64)0xFFFFFFFFu)              return -1;
    return (s64)sys_set_dumpable_for_proc(p, (u32)dumpable_raw);
}

// SYS_SET_TRACEABLE — the CONTROL seal (PROC_FLAG_NOTRACE; DEBUG-FS-DESIGN 3.2).
// One-way to 0.
VISIBLE_IF_KERNEL_TESTS
int sys_set_traceable_for_proc(struct Proc *p, u32 traceable) {
    if (!p)                                          return -1;
    if (traceable == 0) {
        proc_seal(p, PROC_FLAG_NOTRACE);             // under the /proc readers' lock
        return 0;
    }
    if (traceable == 1) {
        if (__atomic_load_n(&p->proc_flags, __ATOMIC_RELAXED) & PROC_FLAG_NOTRACE)
            return -1;
        return 0;
    }
    return -1;
}

static s64 sys_set_traceable_handler(u64 traceable_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (traceable_raw > (u64)0xFFFFFFFFu)              return -1;
    return (s64)sys_set_traceable_for_proc(p, (u32)traceable_raw);
}

// SYS_EXPLICIT_BZERO — compiler-barrier'd memset of a user-VA buffer.
// Bounce through a kernel-stack scratch + uaccess_store_u8 per byte.
// The "compiler barrier" property is delivered by the per-byte
// uaccess_store_u8 path — the compiler cannot prove the writes are
// dead because they cross the kernel/user boundary.
static s64 sys_explicit_bzero_handler(u64 buf_va, u64 len) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if (!sys_validate_user_buf(buf_va, len))         return -1;
    // RW-3 R2-F1: reject len > SYS_RW_STACK -- do NOT silently cap. For a
    // secret-scrub primitive, capping + returning success would silently
    // retain the tail of the buffer; the libthyla-rs wrapper documents -1 on
    // oversize, and SYS_PUTS/SYS_READDIR reject oversize the same way.
    // (CF-3 A kept this arm at the historical 4 KiB bound when SYS_RW_MAX
    // lifted to 128 KiB -- widening a REJECT bound is an ABI change this
    // chunk does not need.)
    if (len > SYS_RW_STACK)                           return -1;
    if (len == 0)                                    return 0;

    for (u64 i = 0; i < len; i++) {
        if (uaccess_store_u8(buf_va + i, 0) != 0)    return -1;
    }
    return 0;
}

// SYS_GETRANDOM — read kernel CSPRNG bytes into a user-VA buffer.
// CAP_CSPRNG_READ required. Caller's user-VA buffer is filled via
// 4 KiB kernel-stack scratch + uaccess_store_u8 per byte (the pre-CF-3
// SYS_READ bounce shape, kept here: the F237 partial-fault scrub wants
// the per-byte loop, and 4 KiB of entropy per call needs no bulk path).
//
// CSPRNG-seeded check (C-15): if kern_random_seeded() is false, returns
// -1 immediately. No caller can see it: the boot refuses userspace on an
// unseeded pool (PORTABILITY.md section 6), so no blocking primitive is owed.
static s64 sys_getrandom_handler(u64 buf_va, u64 len, u64 flags_raw) {
    struct Thread *t = current_thread();
    if (!t)                                          return -1;
    struct Proc *p = t->proc;
    if (!p)                                          return -1;
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_CSPRNG_READ) == 0)
        return -1;
    if (flags_raw > (u64)0xFFFFFFFFu)                 return -1;
    if (!sys_validate_user_buf(buf_va, len))         return -1;
    if (len > SYS_RW_STACK) len = SYS_RW_STACK;
    if (len == 0)                                    return 0;
    if (!kern_random_seeded())                       return -1;

    u8 scratch[SYS_RW_STACK];
    long got = kern_random_bytes(scratch, (long)len);
    if (got != (long)len)                            return -1;

    for (u64 i = 0; i < len; i++) {
        if (uaccess_store_u8(buf_va + i, scratch[i]) != 0) {
            // F237: partial-fault scrubbing. Entropy was already written
            // for bytes [0..i); a caller observing -1 must not be able
            // to read those bytes as valid CSPRNG output. Zero the
            // partial range (best-effort — same uaccess path could fail
            // again; the kernel's discipline is best-effort, not atomic).
            // Also zero the scratch to drop kernel-side state.
            for (u64 j = 0; j < i; j++) {
                (void)uaccess_store_u8(buf_va + j, 0);
            }
            for (u64 j = 0; j < len; j++) scratch[j] = 0;
            return -1;
        }
    }
    return (s64)len;
}

// =============================================================================
// SYS_SPAWN — combined rfork(RFPROC) + exec on a devramfs binary (P5-spawn-wait).
// =============================================================================
//
// ABI: x0 = name_va, x1 = name_len → child_pid (>0) / -1.
//
// The kernel-internal rfork(RFPROC, entry, arg) takes a C entry function;
// the child runs entry(arg) on a kthread kstack and (for userspace
// children) is expected to call exec_setup + userland_enter before
// returning. SYS_SPAWN is the smallest user-facing primitive that fits
// that mold: name-by-devramfs + child runs the named binary. v1.0 has
// no SYS_RFORK (which would require COW + child-context restoration);
// adding it later is a separate chunk.
//
// Lifetime of the executable Spoor (REVENANT R-4): PINNED by the SYS_SPAWN
// handler (exec_resolve_from_namespace transfers the ref) and clunked by the
// child's spawn_thunk after exec_setup_from_spoor reads the header + maps the
// segments. The args struct is also kmalloc'd + freed (lives across the rfork
// boundary, so it can't be on the caller's kernel stack — the caller may return
// to userspace before the child's thunk runs).

// The one place both spellings of the argv bounds are visible at once. exec.c
// cannot include syscall.h (the include cycle), so it carries its own names;
// this is where they are PROVEN equal rather than asserted to be by a comment.
// #178's whole complaint is mirrors nothing checks -- these two now are.
_Static_assert(EXEC_ARGV_MAX == SYS_SPAWN_ARGV_MAX,
               "exec.h argv-count mirror drifted from the syscall ABI");
_Static_assert(EXEC_ARGV_DATA_MAX == SYS_SPAWN_ARGV_DATA_MAX,
               "exec.h argv-bytes mirror drifted from the syscall ABI");

struct spawn_args {
    struct Spoor *exe;      // REVENANT R-4: the pinned executable; thunk clunks it
    size_t        exe_size; // stat'd file size (bounds the ELF segment-extent check)
    bool          exe_pheno_linux; // Design D: the resolution decided Linux (13.10.6)
};

__attribute__((noreturn))
static void sys_spawn_thunk(void *arg) {
    struct spawn_args *sa = (struct spawn_args *)arg;
    struct Spoor *exe = sa->exe;
    size_t exe_size   = sa->exe_size;
    bool exe_pheno_linux = sa->exe_pheno_linux;   // Design D: copy before kfree
    kfree(sa);

    struct Thread *t = current_thread();
    if (!t) extinction("sys_spawn_thunk: no current_thread");
    struct Proc *p = t->proc;
    if (!p) extinction("sys_spawn_thunk: no proc");

    // Design D (VIVARIUM 13.10.1): the image-load decision, before exec and
    // before EL0. This child's Territory is the parent's clone (root_pheno
    // inherited); the register variant has no manifest bit to add.
    p->phenotype = phenotype_decide(exe_pheno_linux, territory_root_pheno(p->territory));

    u64 entry = 0, sp = 0;
    // #359/#360: this thunk runs IRQ-ENABLED on a fresh thread (preemptible,
    // like a kthread). Its shared-lock holds (the REVENANT eager read + the
    // spoor_clunk on the dev9p pool client's c->lock) are safe because a plain
    // spin_lock hold now disables preemption per-THREAD (spinlock.h #360) --
    // the general rule that replaced the interim whole-thunk IRQ mask.
    int rc = exec_setup_from_spoor(p, exe, exe_size,
                                   /*prog_name=*/NULL, 0,   // D-4/13.10.6: nameless entry
                                   NULL, 0, 0, &entry, &sp);
    spoor_clunk(exe);
    if (rc != 0) {
        // Surfaces as exit_status=1 in the parent's SYS_WAIT_PID.
        exits("fail-exec");
    }

    userland_enter(entry, sp);
}

// The files that spawner p gives a child of that identity and page budget. They go into
// the child's table in rfork, before anybody can reach the child (handle_table_endow), so
// every refusal is this call's answer: past the rfork it would be a pid and an exit
// status. The program is looked up first, because that can wait on a server of the
// caller's own: from the first look at a file to its slot in the child, nothing waits.
static struct handle_endowment spawn_files(struct Proc *p, const u32 *fds, u32 fd_count,
                                           u32 child_principal, u32 child_budget) {
    return (struct handle_endowment){
        .from = p, .fds = fds, .n = fd_count,
        .limit = proc_held_limit_for(child_principal, child_budget),
    };
}

// exec_resolve_from_namespace (#58 / REVENANT R-4) -- resolve the program `name`
// in the CALLER's namespace + PIN the resulting executable Spoor, replacing the
// flat boot-cpio `devramfs_lookup`. Realizes I-28 + I-1 for the exec path: a
// binary in a mounted FS (a container root, the disk-backed Stratum FS) is
// executable, and a confined Proc can exec ONLY what its namespace names (the
// reverse-visibility leak closes -- a `stalk` miss is NULL, never a flat
// fallback). Resolution mirrors SYS_OPEN exactly: an absolute path from the
// Territory `root_spoor`, a relative name via the LS-4 cwd-join; OEXEC gates a
// per-component X-search on every directory hop and PERM_R|PERM_X on the final
// file (RW-3 R3-F1), and the A-3 OEXEC->RIGHT_READ open yields a readable Spoor.
//
// REVENANT R-4 retires the whole-binary slurp: the Spoor is PINNED (the ref is
// transferred to the caller) and the bytes are read LATER -- the header+phdrs
// + data segments by exec_setup_from_spoor in the CHILD's context, the text
// pages demand-paged by the R-2 fault arm -- so a binary of any size execs (the
// old SYS_SPAWN_BLOB_MAX 1-MiB cap is gone; only EXEC_FILE_MAX sanity-bounds the
// stat'd size). Runs in the parent's context (its Territory), like Unix exec.
// Returns the pinned Spoor (caller spoor_clunks) + *size_out, or NULL on any
// failure.
// *errp (OPTIONAL) is why, as a T_E_* code: the walk's own reason (ENOENT only for a
// miss, ERRORS.md ER-2), EACCES for a file the mount or the Dev will not execute, a
// failing stat's errno, and ENOEXEC for an empty or oversized image. It means nothing on
// a success, where it holds whatever was last written.
// _ex variant (VIVARIUM section 13): reports, via *pheno_out (OPTIONAL), whether
// the binary's resolution crossed an MPHENO_LINUX mount -- the /viv/bin subtree
// phenotype channel. The plain exec_resolve_from_namespace wrapper below passes
// NULL, so its six non-declaring callers are untouched; only the
// SYS_SPAWN_FULL_ARGV path (the sole fresh-phenotype declarer, ARCH I-43) reads it.
static struct Spoor *exec_resolve_from_namespace_ex(struct Proc *p, const char *name,
                                                    size_t name_len, size_t *size_out,
                                                    bool *pheno_out, int *errp) {
    int unasked;
    if (!errp) errp = &unasked;
    *errp = T_E_INVAL;
    if (pheno_out) *pheno_out = false;
    if (!p || !name || !size_out)                  return NULL;
    *size_out = 0;
    if (name_len == 0 || name_len > SYS_OPEN_PATH_MAX) return NULL;

    // start = the Territory root (atomic ref under ns_lock, RW-4 SA-F1). An
    // absolute name resolves from it directly; a relative name is cwd-joined
    // (territory_join_cwd) into an absolute path first -- exactly SYS_OPEN.
    struct Spoor *start = territory_root_ref(p->territory);
    if (!start)                                    { *errp = T_E_NOENT; return NULL; }

    // The joined path is not on the stack: the resolution comes below it, below an exec's
    // own frames.
    char *joined = NULL;
    const char *rpath = name;
    u64 rlen = (u64)name_len;
    if (name[0] != '/') {
        joined = proc_stage_alloc(p, SYS_OPEN_PATH_MAX + 1u);
        if (!joined)          { *errp = T_E_NOMEM; spoor_clunk(start); return NULL; }
        int jl = territory_join_cwd(p->territory, name, (u64)name_len,
                                    joined, SYS_OPEN_PATH_MAX + 1u);
        if (jl < 0) {
            proc_stage_free(p, joined, SYS_OPEN_PATH_MAX + 1u);
            spoor_clunk(start);
            return NULL;
        }
        rpath = joined;
        rlen  = (u64)jl;
    }

    // section 13: stalk_exec reports whether resolving the binary crossed an
    // MPHENO_LINUX mount (the /viv/bin subtree). Written to *pheno_out only on the
    // successful return below, so a failed walk leaves the caller's init (native).
    bool crossed_pheno = false;
    *errp = T_E_NOENT;
    struct Spoor *quarry = stalk_exec(p, start, rpath, rlen, STALK_OPEN,
                                      3u /* OEXEC */, errp, &crossed_pheno);
    proc_stage_free(p, joined, SYS_OPEN_PATH_MAX + 1u);
    spoor_clunk(start);   // borrowed by stalk; release the ref we took
    if (!quarry)                                   return NULL;
    spoor_union_forget(quarry);                    // no table names it (sys_open_private)
    *errp = T_E_ACCES;
    if (!quarry->dev || !quarry->dev->read)        { spoor_clunk(quarry); return NULL; }

    // #217: MNOEXEC refuses exec as well as the R+X map, because a mount that
    // still permits exec is not noexec -- and a half-enforced flag is worse
    // than none, since it reads as a guarantee it does not make. Tested on the
    // RESOLVED quarry, i.e. after every mount cross, so the verdict follows the
    // device instance the bytes actually live on rather than the path spelling
    // used to reach them.
    if (!exec_map_vouched(p, quarry))              { spoor_clunk(quarry); return NULL; }

    // Size from stat -- bounds exec_setup_from_spoor's ELF segment-extent
    // validation + an EXEC_FILE_MAX sanity ceiling (the binary is NOT read here
    // anymore; only its identity is pinned). A truncated file surfaces later as
    // a short read in exec_setup_from_spoor -> clean exec failure, no partial map.
    struct t_stat st;
    int sr = spoor_stat_native(quarry, &st);
    if (sr != 0) { *errp = stalk_err_code(sr); spoor_clunk(quarry); return NULL; }
    if (st.size == 0 || (u64)st.size > EXEC_FILE_MAX) {
        *errp = T_E_NOEXEC;
        spoor_clunk(quarry);
        return NULL;
    }

    *size_out = (size_t)st.size;
    if (pheno_out) *pheno_out = crossed_pheno;   // section 13: reported on success only
    return quarry;        // ref transferred to the caller (the spawn thunk clunks it)
}

// The plain resolver: identical, phenotype-agnostic. The six exec paths that do
// not declare a fresh phenotype (they inherit it via rfork) call this.
struct Spoor *exec_resolve_from_namespace(struct Proc *p, const char *name,
                                          size_t name_len, size_t *size_out) {
    return exec_resolve_from_namespace_ex(p, name, name_len, size_out, NULL, NULL);
}

struct Spoor *exec_resolve_interp(struct Proc *p, const char *name, size_t name_len,
                                  size_t *size_out, int *errp) {
    return exec_resolve_from_namespace_ex(p, name, name_len, size_out, NULL, errp);
}

// Kernel-side body: takes a kernel-resident NUL-terminated name and the
// caller's Proc (used for context; the rfork creates a fresh child Proc
// regardless of the caller).
VISIBLE_IF_KERNEL_TESTS
int sys_spawn_for_proc(struct Proc *p, const char *name, size_t name_len) {
    if (!p)                                            return -1;
    if (!name)                                         return -1;
    if (name_len == 0 || name_len > SYS_SPAWN_NAME_MAX) return -1;
    // Reject embedded NUL in the in-band range: name_len bytes must all
    // be non-NUL; name[name_len] must be NUL (caller's contract).
    for (size_t i = 0; i < name_len; i++) {
        if (name[i] == '\0')                            return -1;
    }
    if (name[name_len] != '\0')                         return -1;

    // #58 / REVENANT R-4: resolve + PIN the executable from the caller's
    // namespace (was the flat devramfs_lookup + whole-binary slurp). The bytes
    // are read later (header in the child, text demand-paged) -- no size cap.
    size_t exe_size = 0;
    // Design D (VIVARIUM 13.10.6): every spawn variant resolves through the
    // pheno-aware wrapper and decides by the same rule in its thunk. A register
    // variant cannot DECLARE (no pheno_flags) but must not leave a hole: a
    // /viv/bin binary spawned through one is Linux by location, and a child
    // inside a declared Territory is Linux by the clone it inherits.
    bool exe_pheno_linux = false;
    struct Spoor *exe = exec_resolve_from_namespace_ex(p, name, name_len, &exe_size,
                                                       &exe_pheno_linux, NULL);
    if (!exe)                                          return -1;

    struct spawn_args *sa = kmalloc(sizeof(*sa), KP_ZERO);
    if (!sa) {
        spoor_clunk(exe);
        return -1;
    }
    sa->exe      = exe;
    sa->exe_size = exe_size;
    sa->exe_pheno_linux = exe_pheno_linux;

    int pid = rfork(RFPROC, sys_spawn_thunk, sa);
    if (pid < 0) {
        kfree(sa);
        spoor_clunk(exe);
        return -1;
    }
    return pid;
}

static s64 sys_spawn_handler(u64 name_va, u64 name_len_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    if (name_len_raw == 0 || name_len_raw > SYS_SPAWN_NAME_MAX) return -1;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -1;

    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b = 0;
        if (uaccess_load_u8(name_va + i, &b) != 0)     return -1;
        if (b == 0)                                    return -1;  // embedded NUL
        name[i] = (char)b;
    }
    name[name_len_raw] = '\0';

    return (s64)sys_spawn_for_proc(p, name, (size_t)name_len_raw);
}

// =============================================================================
// SYS_SPAWN_WITH_FDS — spawn with inherited Spoor fds (P5-stratumd-stub-b).
// =============================================================================
//
// Extends SYS_SPAWN with explicit fd inheritance: the named fds (each
// must be KOBJ_SPOOR at v1.0) are installed in the child's handle table
// at slots 0..fd_count-1 BEFORE exec_setup. The parent retains its own
// holds; this is "give the child its own ref," not "transfer."
//
// The child's slots exist before the child runs (spawn_files). Their rights are the
// parent's, never more, so I-6 holds across the spawn.

struct spawn_with_fds_args {
    struct Spoor  *exe;        // REVENANT R-4: pinned executable; thunk clunks it
    size_t         exe_size;
    // P5-corvus-srv-impl-b3a: SPAWN_PERM_* bits the spawn thunk applies
    // to the child Proc BEFORE exec_setup, atomically inside the new
    // Proc's first thread context. 0 for SYS_SPAWN_WITH_FDS / SYS_SPAWN_FULL;
    // SYS_SPAWN_WITH_PERMS carries the parent's vetted permission flags
    // here. See SPAWN_PERM_* in <thylacine/syscall.h>.
    u32            perm_flags;
    bool           exe_pheno_linux; // Design D: the resolution decided Linux (13.10.6)
};

// Both spawn thunks call apply_spawn_perms (defined below, next to the grant
// gate); forward-declared here for the first caller.
VISIBLE_IF_KERNEL_TESTS
bool apply_spawn_perms(struct Proc *p, u32 perm_flags);

__attribute__((noreturn))
static void sys_spawn_with_fds_thunk(void *arg) {
    struct spawn_with_fds_args *sa = (struct spawn_with_fds_args *)arg;
    struct Spoor *exe  = sa->exe;
    size_t  exe_size   = sa->exe_size;
    u32     perm_flags = sa->perm_flags;
    bool    exe_pheno_linux = sa->exe_pheno_linux;   // Design D: copy before kfree
    kfree(sa);

    struct Thread *t = current_thread();
    if (!t) extinction("sys_spawn_with_fds_thunk: no current_thread");
    struct Proc *p = t->proc;
    if (!p) extinction("sys_spawn_with_fds_thunk: no proc");

    // P5-corvus-srv-impl-b3a: apply parent-vetted SPAWN_PERM_* bits BEFORE
    // anything user-observable. Done here (in the child thread's context,
    // before exec_setup) rather than in the parent path so the child never
    // sees an un-stamped intermediate state — its very first user-mode
    // instruction observes the final state. The parent already gate-checked
    // every bit (sys_spawn_with_perms_for_proc); apply_spawn_perms maps each
    // surviving bit to its one-way kernel mark.
    if (!apply_spawn_perms(p, perm_flags)) {
        spoor_clunk(exe);
        exits("fail-session");
    }

    // Design D (VIVARIUM 13.10.1): the image-load decision, before anything
    // user-observable. Register variant: no manifest bit; the Territory is the
    // parent's clone.
    p->phenotype = phenotype_decide(exe_pheno_linux, territory_root_pheno(p->territory));

    u64 entry = 0, sp = 0;
    // #359/#360: preemptible fresh-thread exec; the c->lock holds are covered
    // by the spinlock preempt count (spinlock.h). See sys_spawn_thunk.
    int rc = exec_setup_from_spoor(p, exe, exe_size,
                                   /*prog_name=*/NULL, 0,   // D-4/13.10.6: nameless entry
                                   NULL, 0, 0, &entry, &sp);
    spoor_clunk(exe);
    if (rc != 0) {
        exits("fail-exec");
    }

    userland_enter(entry, sp);
}

// Kernel-side body.
// fds is a kernel-resident array of fd_count entries; each must refer
// to an open KOBJ_SPOOR handle in `p`.
VISIBLE_IF_KERNEL_TESTS
int sys_spawn_with_fds_for_proc(struct Proc *p, const char *name, size_t name_len,
                                const u32 *fds, u32 fd_count) {
    if (!p)                                            return -1;
    if (!name)                                         return -1;
    if (name_len == 0 || name_len > SYS_SPAWN_NAME_MAX) return -1;
    for (size_t i = 0; i < name_len; i++) {
        if (name[i] == '\0')                            return -1;
    }
    if (name[name_len] != '\0')                         return -1;
    if (fd_count > SYS_SPAWN_MAX_FDS)                   return -1;
    if (fd_count > 0 && !fds)                           return -1;

    // #58 / REVENANT R-4: resolve + PIN the executable (was the whole-binary slurp).
    size_t exe_size = 0;
    // Design D (VIVARIUM 13.10.6): every spawn variant resolves through the
    // pheno-aware wrapper and decides by the same rule in its thunk. A register
    // variant cannot DECLARE (no pheno_flags) but must not leave a hole: a
    // /viv/bin binary spawned through one is Linux by location, and a child
    // inside a declared Territory is Linux by the clone it inherits.
    bool exe_pheno_linux = false;
    struct Spoor *exe = exec_resolve_from_namespace_ex(p, name, name_len, &exe_size,
                                                       &exe_pheno_linux, NULL);
    if (!exe)                                          return -1;

    struct spawn_with_fds_args *sa = kmalloc(sizeof(*sa), KP_ZERO);
    if (!sa) {
        spoor_clunk(exe);
        return -1;
    }
    sa->exe      = exe;
    sa->exe_size = exe_size;
    sa->exe_pheno_linux = exe_pheno_linux;

    const struct handle_endowment files =
        spawn_files(p, fds, fd_count, p->principal_id, p->page_budget);
    const struct proc_birth birth = { .files = &files };
    int pid = rfork_spawn_under(RFPROC, sys_spawn_with_fds_thunk, sa, CAP_NONE, &birth);
    if (pid < 0) {
        kfree(sa);
        spoor_clunk(exe);
    }
    return pid;
}

// =============================================================================
// SYS_SPAWN_WITH_CAPS — spawn with explicit cap_mask (P5-spawn-caps).
// =============================================================================
//
// Like SYS_SPAWN, but uses rfork_with_caps instead of rfork: the child's
// caps are `parent->caps & cap_mask`. ARCH I-2 / I-6 monotonicity is
// preserved structurally (the AND can only reduce, never elevate).
//
// Reuses the existing sys_spawn_thunk + spawn_args from SYS_SPAWN —
// the only difference is whether rfork or rfork_with_caps is used.

VISIBLE_IF_KERNEL_TESTS
int sys_spawn_with_caps_for_proc(struct Proc *p, const char *name, size_t name_len,
                                 caps_t cap_mask) {
    if (!p)                                            return -1;
    if (!name)                                         return -1;
    if (name_len == 0 || name_len > SYS_SPAWN_NAME_MAX) return -1;
    for (size_t i = 0; i < name_len; i++) {
        if (name[i] == '\0')                            return -1;
    }
    if (name[name_len] != '\0')                         return -1;

    // #58 / REVENANT R-4: resolve + PIN the executable (was the whole-binary slurp).
    size_t exe_size = 0;
    // Design D (VIVARIUM 13.10.6): every spawn variant resolves through the
    // pheno-aware wrapper and decides by the same rule in its thunk. A register
    // variant cannot DECLARE (no pheno_flags) but must not leave a hole: a
    // /viv/bin binary spawned through one is Linux by location, and a child
    // inside a declared Territory is Linux by the clone it inherits.
    bool exe_pheno_linux = false;
    struct Spoor *exe = exec_resolve_from_namespace_ex(p, name, name_len, &exe_size,
                                                       &exe_pheno_linux, NULL);
    if (!exe)                                          return -1;

    struct spawn_args *sa = kmalloc(sizeof(*sa), KP_ZERO);
    if (!sa) {
        spoor_clunk(exe);
        return -1;
    }
    sa->exe      = exe;
    sa->exe_size = exe_size;
    sa->exe_pheno_linux = exe_pheno_linux;

    int pid = rfork_with_caps(RFPROC, sys_spawn_thunk, sa, cap_mask);
    if (pid < 0) {
        kfree(sa);
        spoor_clunk(exe);
        return -1;
    }
    return pid;
}

static s64 sys_spawn_with_caps_handler(u64 name_va, u64 name_len_raw, u64 cap_mask_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    if (name_len_raw == 0 || name_len_raw > SYS_SPAWN_NAME_MAX) return -1;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -1;

    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b = 0;
        if (uaccess_load_u8(name_va + i, &b) != 0)     return -1;
        if (b == 0)                                    return -1;
        name[i] = (char)b;
    }
    name[name_len_raw] = '\0';

    return (s64)sys_spawn_with_caps_for_proc(p, name, (size_t)name_len_raw,
                                              (caps_t)cap_mask_raw);
}

// =============================================================================
// SYS_SPAWN_FULL — combined fds + caps (P5-spawn-full).
// =============================================================================
//
// Unions SYS_SPAWN_WITH_FDS (fd inheritance, KOBJ_SPOOR-only at v1.0) with
// SYS_SPAWN_WITH_CAPS (cap-subset via rfork_with_caps). Reuses the existing
// sys_spawn_with_fds_thunk + spawn_with_fds_args; only difference vs
// SYS_SPAWN_WITH_FDS is rfork_with_caps instead of rfork.
//
// Needed at P5-corvus-bringup where joey spawns /sbin/corvus with a
// pipe pair (login communication) AND CAP_LOCK_PAGES + CAP_CSPRNG_READ.
//
// SYS_SPAWN_WITH_PERMS (P5-corvus-srv-impl-b3a) extends this with a
// `perm_flags` parameter that the child's spawn thunk applies as one-way
// PROC_FLAG_* stamps BEFORE exec_setup. The shared implementation lives in
// `sys_spawn_full_with_perms_for_proc`; sys_spawn_full_for_proc + sys_spawn
// _with_perms_for_proc are thin wrappers that fix perm_flags to 0 or the
// caller's vetted bitmask respectively. Keeping one implementation avoids
// the per-variant drift the earlier copy-paste pattern accumulated.

// Internal: the unified spawn body. perm_flags MUST be vetted (callers
// gate-check console-attachment before passing nonzero bits).
static int sys_spawn_full_with_perms_for_proc(struct Proc *p,
                                              const char *name, size_t name_len,
                                              const u32 *fds, u32 fd_count,
                                              caps_t cap_mask, u32 perm_flags) {
    if (!p)                                            return -1;
    if (!name)                                         return -1;
    if (name_len == 0 || name_len > SYS_SPAWN_NAME_MAX) return -1;
    for (size_t i = 0; i < name_len; i++) {
        if (name[i] == '\0')                            return -1;
    }
    if (name[name_len] != '\0')                         return -1;
    if (fd_count > SYS_SPAWN_MAX_FDS)                   return -1;
    if (fd_count > 0 && !fds)                           return -1;
    // perm_flags arrives already gate-checked by the public wrappers; the
    // bit-mask validation here is a defense-in-depth guard so a future
    // caller that bypasses the wrappers still fails closed on garbage bits.
    if (perm_flags & ~SPAWN_PERM_ALL)                   return -1;

    // #58 / REVENANT R-4: resolve + PIN the executable (was the whole-binary slurp).
    size_t exe_size = 0;
    // Design D (VIVARIUM 13.10.6): every spawn variant resolves through the
    // pheno-aware wrapper and decides by the same rule in its thunk. A register
    // variant cannot DECLARE (no pheno_flags) but must not leave a hole: a
    // /viv/bin binary spawned through one is Linux by location, and a child
    // inside a declared Territory is Linux by the clone it inherits.
    bool exe_pheno_linux = false;
    struct Spoor *exe = exec_resolve_from_namespace_ex(p, name, name_len, &exe_size,
                                                       &exe_pheno_linux, NULL);
    if (!exe)                                          return -1;

    struct spawn_with_fds_args *sa = kmalloc(sizeof(*sa), KP_ZERO);
    if (!sa) {
        spoor_clunk(exe);
        return -1;
    }
    sa->exe        = exe;
    sa->exe_size   = exe_size;
    sa->exe_pheno_linux = exe_pheno_linux;
    sa->perm_flags = perm_flags;

    const struct handle_endowment files =
        spawn_files(p, fds, fd_count, p->principal_id, p->page_budget);
    const struct proc_birth birth = { .files = &files };
    int pid = rfork_spawn_under(RFPROC, sys_spawn_with_fds_thunk, sa, cap_mask, &birth);
    if (pid < 0) {
        kfree(sa);
        spoor_clunk(exe);
    }
    return pid;
}

VISIBLE_IF_KERNEL_TESTS
int sys_spawn_full_for_proc(struct Proc *p, const char *name, size_t name_len,
                            const u32 *fds, u32 fd_count, caps_t cap_mask) {
    return sys_spawn_full_with_perms_for_proc(p, name, name_len, fds, fd_count,
                                              cap_mask, /*perm_flags=*/0u);
}

// spawn_perm_grant_check — the authoritative SPAWN_PERM_* grant gate, per-bit.
// SPAWN_PERM_CONSOLE_TRUSTED is the SAK trust anchor: console-attach-only, never
// delegable (so a service-poster can never confer the console-trust used for
// elevation -- I-27). SPAWN_PERM_MAY_POST_SERVICE (A-5b #827b) may be conferred by
// a console-attached granter OR by a Proc that ALREADY holds the bit -- the
// one-hop delegation (joey, console-attached, spawns /sbin/login WITH the bit;
// login confers it on a per-user --role client proxy that posts /srv/home-<user>
// in the session's private per-territory /srv). SPAWN_PERM_CONSOLE_OWNER (LS-5)
// takes a console-attached granter OR the session factory
// (PROC_FLAG_SESSION_REGISTRY), so trusted /sbin/login confers console ownership on
// the session shell and no other service poster can;
// it is strictly distinct from CONSOLE_TRUSTED (the owner bit never confers attach,
// so I-27 is untouched -- see the SPAWN_PERM_CONSOLE_OWNER comment in syscall.h).
// Every bit is rfork-non-propagating: a perm_flags spawn-time decision, not a
// cap_mask bit, so I-2 (the fork-grantable cap set only reduces) is unaffected.
// Returns 0 iff every requested bit may be granted by p; -1 otherwise. Both spawn
// entry points (SYS_SPAWN_WITH_PERMS and SYS_SPAWN_FULL_ARGV) route through here so
// the grant authority lives in exactly one place. Visible to the tests so they
// can drive the per-bit decision directly on synthetic Procs.
VISIBLE_IF_KERNEL_TESTS
int spawn_perm_grant_check(struct Proc *p, u32 perm_flags) {
    if (perm_flags & ~SPAWN_PERM_ALL)                              return -1;
    // The designated compositor is untrusted and confers nothing, whatever it holds.
    if (perm_flags &&
        (__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_SEAT_CLIENT))
        return -1;
    if ((perm_flags & SPAWN_PERM_SESSION_REGISTRY) &&
        !proc_may_create_srv_registry(p)) return -1;
    if ((perm_flags & SPAWN_PERM_SEAT_MANAGER) && !proc_is_console_attached(p)) return -1;
    if ((perm_flags & (SPAWN_PERM_SEAT_SERVICE | SPAWN_PERM_SEAT_CLIENT))
            && !proc_is_console_attached(p) && !proc_is_seat_manager(p)) return -1;
    if ((perm_flags & SPAWN_PERM_CONSOLE_TRUSTED)
            && !proc_is_console_attached(p))                       return -1;
    if ((perm_flags & SPAWN_PERM_MAY_POST_SERVICE)
            && !proc_is_console_attached(p)
            && !proc_may_post_service(p))                          return -1;
    // A console owner's every thread reads /dev/cons into INTERACTIVE with no ration, and
    // MAY_POST_SERVICE is held by OS servers and a session's own compositor.
    if ((perm_flags & SPAWN_PERM_CONSOLE_OWNER)
            && !proc_is_console_attached(p)
            && !proc_may_create_srv_registry(p))                   return -1;
    // G-4: CONSOLE_RENDERER is gated NARROW (console-attach-only, the
    // CONSOLE_TRUSTED shape -- the pair reads all console output + injects
    // input, so only the boot trust anchor designates it) AND single-holder
    // (refused while a live renderer holds the role; the residual
    // two-concurrent-grants race is closed by proc_set_console_renderer's
    // claim-under-lock in the child thunk).
    if (perm_flags & SPAWN_PERM_CONSOLE_RENDERER) {
        if (!proc_is_console_attached(p))                          return -1;
        if (proc_console_renderer_held())                          return -1;
    }
    // CL-5: MAY_RAISE_PAGE_BUDGET takes the MAY_POST_SERVICE one-hop shape
    // (console-attached OR an existing holder), so joey -> login -> shell ->
    // build-driver can carry it without any of them being console-attached.
    // Note this gates conferring the AUTHORITY; the raise it authorizes is
    // still bounded by proc_page_budget_hard_max() in proc_spawn_budget_resolve.
    if ((perm_flags & SPAWN_PERM_MAY_RAISE_PAGE_BUDGET)
            && !proc_is_console_attached(p)
            && !proc_may_raise_page_budget(p))                     return -1;
    // Thread-model C6: the thread budget's raise authority, the same shape.
    if ((perm_flags & SPAWN_PERM_MAY_RAISE_THREAD_BUDGET)
            && !proc_is_console_attached(p)
            && !proc_may_raise_thread_budget(p))                   return -1;
    // arm-6: SESSION_HANGUP takes the MAY_POST_SERVICE one-hop shape (a
    // console-attached granter OR a holder of the post-service bit) -- login's
    // session-management authority. The
    // hangup terminates only what the leader's session started (a Proc's own
    // descendants), so it confers no cross-authority reach; the gate just scopes WHO may set
    // up a self-reclaiming session to the login-shaped callers that need it.
    if ((perm_flags & SPAWN_PERM_SESSION_HANGUP)
            && !proc_is_console_attached(p)
            && !proc_may_post_service(p))                          return -1;
    return 0;
}

// apply_spawn_perms — translate the parent-vetted SPAWN_PERM_* bits into their
// one-way kernel marks on the freshly-spawned child `p`. Called from both spawn
// thunks (sys_spawn_with_fds_thunk + sys_spawn_full_argv_thunk) in the CHILD
// thread's context, BEFORE exec_setup, so the child's first user-mode instruction
// observes the final state and never an un-stamped intermediate. The parent
// already gate-checked every bit (spawn_perm_grant_check); a bit outside
// SPAWN_PERM_ALL surviving to here is a kernel invariant violation. proc_set_*
// take g_proc_table_lock -- safe in the thunk (no lock held at this point).
// False: the child was to start a session and cannot. The thunk ends it
// ("fail-session"), since its spawner has the pid and would take it for one.
// Visible to the tests so they can drive the bit->action mapping directly
// (a real spawn races the child's exit clearing g_console_owner, so the owner-set
// wiring is unobservable through a full spawn).
VISIBLE_IF_KERNEL_TESTS
bool apply_spawn_perms(struct Proc *p, u32 perm_flags) {
    if (perm_flags & SPAWN_PERM_SESSION_REGISTRY) proc_mark_session_registry(p);
    if (perm_flags & SPAWN_PERM_SEAT_MANAGER) proc_mark_seat_manager(p);
    // A refused seat designation (the role is taken, or the seat cannot take
    // it now) leaves the child roleless, as a lost renderer race does below:
    // every seat op refuses a Proc holding no role, lictor's probe begins
    // with SEAT_STATUS, and lictor admits a compositor only by the designated
    // pid and stripes, so a roleless child serves nothing.
    if (perm_flags & SPAWN_PERM_SEAT_SERVICE) (void)proc_set_seat_service(p);
    // The thunks run this on the child's first thread, which existed before the role
    // did. thread_link_into_proc_locked rations the band among the later ones.
    if ((perm_flags & SPAWN_PERM_SEAT_CLIENT) && proc_set_seat_client(p) == 0)
        sched_mark_interactive(current_thread());

    if (perm_flags & SPAWN_PERM_MAY_POST_SERVICE) {
        proc_mark_may_post_service(p);
    }
    if (perm_flags & SPAWN_PERM_CONSOLE_TRUSTED) {
        proc_set_console_trusted(p);   // A-4c-2: the SAK re-grant target
    }
    if (perm_flags & SPAWN_PERM_CONSOLE_OWNER) {
        proc_set_console_owner(p);     // LS-5: the session shell receives Ctrl-C
    }
    if (perm_flags & SPAWN_PERM_CONSOLE_RENDERER) {
        // G-4: single-holder CAS-under-lock. A -1 here means a concurrent
        // grant won the race (both passed the parent-side check before either
        // child stamped); the loser proceeds WITHOUT the flag and the
        // drain/feed open gate refuses it -- fail-closed, never an extinction
        // (the child is otherwise a valid Proc).
        (void)proc_set_console_renderer(p);
    }
    if (perm_flags & SPAWN_PERM_MAY_RAISE_PAGE_BUDGET) {
        proc_mark_may_raise_page_budget(p);   // CL-5: the raise authority
    }
    if (perm_flags & SPAWN_PERM_MAY_RAISE_THREAD_BUDGET) {
        proc_mark_may_raise_thread_budget(p); // C6: the thread budget's
    }
    if (perm_flags & SPAWN_PERM_SESSION_HANGUP) {
        // arm-6 (IDENTITY-DESIGN §9.9.1): become a NEW session leader, then arm
        // the hangup. proc_setsid's leader-guard passes here -- post-rfork the
        // child still carries the parent's pgid (!= its own pid), so it is not
        // yet a group leader (a job at birth is refused beside this bit). A thread
        // of the spawner can still make it one with setpgid before it gets here;
        // then it has no session, its jobs would outlive it, and it does not run.
        if (proc_setsid(p) <= 0) return false;
        // Refused once the machine is closing: no session begins then.
        if (!proc_arm_session_hangup(p)) return false;
    }
    if (perm_flags & SPAWN_PERM_SEAL) {
        // (U) F1/F5: through proc_seal, the one writer SYS_SET_DUMPABLE(0) and
        // SYS_SET_TRACEABLE(0) also use -- OR-only, so one-way however the seal
        // arrives -- and BOTH bits in one call, so no /proc reader sees half a
        // seal. Reached pre-exec_setup, which is the whole point: a child that
        // sealed itself would be attachable until it ran.
        proc_seal(p, PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE);
    }
    if (perm_flags & ~SPAWN_PERM_ALL) {
        extinction("apply_spawn_perms: unknown SPAWN_PERM_* bit");
    }
    return true;
}

// SYS_SPAWN_WITH_PERMS — P5-corvus-srv-impl-b3a kernel body. The grant gate
// (spawn_perm_grant_check) is per-bit. Setting perm_flags=0 is identical to
// SYS_SPAWN_FULL — kept as a single entry point so callers that grant no
// permissions do not need a separate code path.
VISIBLE_IF_KERNEL_TESTS
int sys_spawn_with_perms_for_proc(struct Proc *p,
                                  const char *name, size_t name_len,
                                  const u32 *fds, u32 fd_count,
                                  caps_t cap_mask, u32 perm_flags) {
    if (!p)                                             return -1;
    if (spawn_perm_grant_check(p, perm_flags) != 0)     return -1;
    return sys_spawn_full_with_perms_for_proc(p, name, name_len, fds, fd_count,
                                              cap_mask, perm_flags);
}

static s64 sys_spawn_full_handler(u64 name_va, u64 name_len_raw,
                                  u64 fd_list_va, u64 fd_count_raw,
                                  u64 cap_mask_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    if (name_len_raw == 0 || name_len_raw > SYS_SPAWN_NAME_MAX) return -1;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -1;
    if (fd_count_raw > SYS_SPAWN_MAX_FDS)               return -1;

    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b = 0;
        if (uaccess_load_u8(name_va + i, &b) != 0)     return -1;
        if (b == 0)                                    return -1;
        name[i] = (char)b;
    }
    name[name_len_raw] = '\0';

    u32 fds_kbuf[SYS_SPAWN_MAX_FDS] = { 0 };
    if (fd_count_raw > 0) {
        u64 list_bytes = fd_count_raw * sizeof(u32);
        if (!sys_validate_user_buf(fd_list_va, list_bytes)) return -1;
        for (u64 i = 0; i < fd_count_raw; i++) {
            u32 v = 0;
            for (u64 b = 0; b < sizeof(u32); b++) {
                u8 byte = 0;
                if (uaccess_load_u8(fd_list_va + i * sizeof(u32) + b, &byte) != 0)
                    return -1;
                v |= (u32)byte << (b * 8);
            }
            fds_kbuf[i] = v;
        }
    }

    return (s64)sys_spawn_full_for_proc(p, name, (size_t)name_len_raw,
                                        fds_kbuf, (u32)fd_count_raw,
                                        (caps_t)cap_mask_raw);
}

// SYS_SPAWN_WITH_PERMS handler — same shape as sys_spawn_full_handler but
// reads a sixth argument (perm_flags) and routes to the perms-bearing core.
// Sharing the parser body via copy-and-extend rather than an internal
// helper keeps the user-VA validation visibly local to each entry point
// (every syscall handler reads its own args under the same audit lens).
static s64 sys_spawn_with_perms_handler(u64 name_va, u64 name_len_raw,
                                        u64 fd_list_va, u64 fd_count_raw,
                                        u64 cap_mask_raw, u64 perm_flags_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    // perm_flags is a u32 over the wire; reject any bits past the
    // documented SPAWN_PERM_* set BEFORE any user-VA copy so a hostile
    // caller cannot probe for fault behavior with high bits set.
    if (perm_flags_raw & ~(u64)SPAWN_PERM_ALL)         return -1;

    if (name_len_raw == 0 || name_len_raw > SYS_SPAWN_NAME_MAX) return -1;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -1;
    if (fd_count_raw > SYS_SPAWN_MAX_FDS)               return -1;

    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b = 0;
        if (uaccess_load_u8(name_va + i, &b) != 0)     return -1;
        if (b == 0)                                    return -1;
        name[i] = (char)b;
    }
    name[name_len_raw] = '\0';

    u32 fds_kbuf[SYS_SPAWN_MAX_FDS] = { 0 };
    if (fd_count_raw > 0) {
        u64 list_bytes = fd_count_raw * sizeof(u32);
        if (!sys_validate_user_buf(fd_list_va, list_bytes)) return -1;
        for (u64 i = 0; i < fd_count_raw; i++) {
            u32 v = 0;
            for (u64 b = 0; b < sizeof(u32); b++) {
                u8 byte = 0;
                if (uaccess_load_u8(fd_list_va + i * sizeof(u32) + b, &byte) != 0)
                    return -1;
                v |= (u32)byte << (b * 8);
            }
            fds_kbuf[i] = v;
        }
    }

    return (s64)sys_spawn_with_perms_for_proc(p, name, (size_t)name_len_raw,
                                              fds_kbuf, (u32)fd_count_raw,
                                              (caps_t)cap_mask_raw,
                                              (u32)perm_flags_raw);
}

// =============================================================================
// SYS_SPAWN_FULL_ARGV — argv pass-through spawn (P6-pouch-stratumd-boot 16b-a).
// =============================================================================
//
// Combined spawn primitive that extends SYS_SPAWN_WITH_PERMS with argv
// pass-through. Stratumd in sub-chunk 16b-beta needs a real argv (pool
// path + --keyfile + --listen + ...); the legacy SYS_SPAWN_* family
// inherits only argv=[name]. Rather than adding yet another register-
// based permutation (the WITH_PERMS handler is already at the 6-arg
// register-ABI ceiling), the new entry takes a single user pointer to a
// struct sys_spawn_args carrying every existing spawn feature plus the
// new argv fields.
//
// Lifetime: the argv buffer is uaccess-copied into a kernel kmalloc'd
// region BEFORE rfork. The spawn_full_argv_args struct OWNS the argv copy
// until the thunk consumes it via exec_setup_with_argv. The user-side
// buffer is never observed post-syscall. argv strings carry no handles
// (I-4 + I-5 structurally upheld).
//
// Validation invariants (all -1 on violation):
//   - sys_validate_user_buf on req_va for sizeof(struct sys_spawn_args).
//   - name_len in [1, SYS_SPAWN_NAME_MAX]; name bytes non-NUL.
//   - argv_data_len in [0, SYS_SPAWN_ARGV_DATA_MAX]; if argc == 0 then
//     argv_data_len == 0; if argc > 0 then argv_data_len > 0 AND the
//     last byte is NUL AND the NUL count == argc.
//   - argc in [0, SYS_SPAWN_ARGV_MAX].
//   - fd_count in [0, SYS_SPAWN_MAX_FDS]; each fd a live KOBJ_SPOOR.
//   - perm_flags subset of SPAWN_PERM_ALL; nonzero only if console-attached.
//   - ext_flags subset of SPAWN_EXT_FLAGS_ALL. SPAWN_EXT_CWD's tail names a
//     directory the spawner can search (cwd_flags 0, cwd_len in
//     [1, SYS_OPEN_PATH_MAX]). SPAWN_EXT_ENV's tail names the child's whole
//     environment (env_flags 0, env_len <= SYS_SPAWN_ENV_DATA_MAX, every record
//     NAME=VALUE with a name /env accepts). SPAWN_EXT_ACCOUNT's names the child's
//     account by a KOBJ_ACCOUNT handle of the caller's and that account's incarnation
//     (account_flags 0).

// A-1a: identity bundle threaded from the spawn handler/entry into the
// child via spawn_full_argv_args. `set` mirrors SPAWN_IDENTITY_SET; when
// false the child INHERITS (proc_apply_identity is not called and rfork's
// inherit stands). docs/IDENTITY-DESIGN.md §9.1.
struct spawn_identity {
    bool set;
    u32  principal_id;
    u32  primary_gid;
    u32  supp_gids[PROC_SUPP_GIDS_MAX];
    u8   supp_gid_count;
};

// A settable id is legitimate iff it is a real corvus-assignable value
// ([1, 0xFFFFFFFD]) OR the NONE sentinel. INVALID(0) and the SYSTEM
// sentinel are rejected — you cannot stamp the never-valid 0 nor forge the
// system identity via the spawn path (I-22). The gid reserved scheme
// shares values with the principal scheme (INVALID/SYSTEM/NONE), so one
// predicate serves both. corvus is the authority for WHICH real ids a
// login may request; the kernel sanity-bounds only.
static bool spawn_identity_id_ok(u32 id) {
    return id == PRINCIPAL_NONE ||
           (id != PRINCIPAL_INVALID && id != PRINCIPAL_SYSTEM);
}

static bool spawn_identity_value_ok(const struct spawn_identity *id) {
    if (!id)                                      return false;
    if (!spawn_identity_id_ok(id->principal_id))  return false;
    if (!spawn_identity_id_ok(id->primary_gid))   return false;
    if (id->supp_gid_count > PROC_SUPP_GIDS_MAX)  return false;
    // A-1a R1 F1: reject INVALID *and* SYSTEM on supplementary gids too — the
    // same predicate as the primary id/gid. An asymmetry (primary rejects
    // SYSTEM, supp only rejected 0) would let a capped login smuggle the
    // system group into a user's supplementary set, which becomes authority
    // once A-2d enforces group rwx (I-22).
    for (u8 i = 0; i < id->supp_gid_count; i++) {
        if (!spawn_identity_id_ok(id->supp_gids[i])) return false;
    }
    return true;
}

// Menagerie build-arc step 5: the parent-vetted hardware allowance carried
// from the SYS_SPAWN_FULL_ARGV handler into the child thunk (mirrors struct
// spawn_identity). When `set`, the thunk confers it via proc_confer_allowance
// before EL0; the arrays mirror struct Allowance's conferred set. The handler
// builds it (copy-in + count bound); the identity entry gates it as a narrowing
// vs the parent's allowance (allowance_confer_within_parent) before the body
// carries it here.
struct spawn_allowance {
    bool             set;
    struct hw_window mmio[ALLOWANCE_MMIO_MAX];
    u32              mmio_count;
    u32              irq[ALLOWANCE_IRQ_MAX];
    u32              irq_count;
    u64              dma_max;
    u32              pci[ALLOWANCE_PCI_MAX];
    u32              pci_count;
};

// The user-ABI struct t_allowance_desc uses fixed [8] arrays; pin them equal to
// the kernel allowance caps so the handler's copy-in cannot overflow the bundle
// (a future cap bump must bump the ABI struct + its asserts in lockstep).
_Static_assert(ALLOWANCE_MMIO_MAX == 8,
               "t_allowance_desc.mmio[8] mirrors ALLOWANCE_MMIO_MAX");
_Static_assert(ALLOWANCE_IRQ_MAX == 8,
               "t_allowance_desc.irq[8] mirrors ALLOWANCE_IRQ_MAX");
_Static_assert(ALLOWANCE_PCI_MAX == 8,
               "t_allowance_desc.pci[8] mirrors ALLOWANCE_PCI_MAX");

// Field-by-field copy of the allowance bundle. The kernel has no memcpy, so a
// whole-struct assignment would emit an undefined memcpy -- copy only the live
// entries [0..count) explicitly (each hw_window is a 16-byte copy clang
// inlines). Leaves dst's tail [count..MAX) untouched (never read).
static void spawn_allowance_copy(struct spawn_allowance *dst,
                                 const struct spawn_allowance *src) {
    dst->set        = src->set;
    dst->mmio_count = src->mmio_count;
    for (u32 i = 0; i < src->mmio_count && i < ALLOWANCE_MMIO_MAX; i++)
        dst->mmio[i] = src->mmio[i];
    dst->irq_count  = src->irq_count;
    for (u32 i = 0; i < src->irq_count && i < ALLOWANCE_IRQ_MAX; i++)
        dst->irq[i] = src->irq[i];
    dst->dma_max    = src->dma_max;
    dst->pci_count  = src->pci_count;
    for (u32 i = 0; i < src->pci_count && i < ALLOWANCE_PCI_MAX; i++)
        dst->pci[i] = src->pci[i];
}

// Kernel-side spawn args for SYS_SPAWN_FULL_ARGV. Mirrors
// spawn_with_fds_args but adds argv_data ownership.
struct spawn_full_argv_args {
    struct Spoor  *exe;        // REVENANT R-4: pinned executable; thunk clunks it
    size_t         exe_size;
    u32            perm_flags;
    // argv ownership — kmalloc'd kernel buffer; the thunk passes it to
    // exec_setup_with_argv, then kfree's at the END (only after the
    // user-frame copy completes). Lifetime ends at the thunk; never
    // crosses any Proc boundary.
    char          *argv_data;
    u32            argv_data_len;
    u32            argc;
    // A-1a: optional identity override (applied in the thunk before exec
    // when identity.set; else the child keeps rfork's inherited identity).
    struct spawn_identity identity;
    // Menagerie step 5: optional narrowed hardware allowance (conferred in the
    // thunk before exec when allowance.set; else the child keeps rfork's
    // inherited allowance -- NULL for a broad parent's child).
    struct spawn_allowance allowance;
    // CL-5: the RESOLVED anon page budget. The parent computed it (it needs the
    // parent's own budget + raise authority, neither reachable from the child),
    // so the thunk only stamps. Always non-zero: proc_spawn_budget_resolve
    // returns the inherited budget when the caller asked for none, and a 0 from
    // it means REFUSE, which fails the spawn before we ever get here.
    u32            page_budget;
    // The RESOLVED thread budget (ARCH 7.3.5), as page_budget: the parent
    // decided it, the thunk stamps it. Never 0.
    u32            thread_budget;
    // VIVARIUM V-1b + Design D (section 13.10.3): the manifest declaration
    // (SPAWN_PHENO_LINUX) -- the thunk sets it on the CHILD's Territory
    // (territory_declare_linux) before EL0, and the child's image is then
    // decided by the same rule as every image load.
    bool pheno_manifest;
    // The resolution's own verdict (an MPHENO_LINUX crossing, seeded by the
    // PARENT Territory's declaration): the mount channel, section 13.
    bool exe_pheno_linux;
    // DISTRO D-4: the name the caller spawned, carried into the child because
    // the PT_INTERP rewrite has to put it on the interpreter's command line and
    // the resolution that consumed it happened in the PARENT. Inline rather
    // than a second heap block: it is bounded by SYS_SPAWN_NAME_MAX, and a
    // pointer here would add a free path to five error interleavings that
    // currently have exactly one heap object to worry about.
    //
    // NOT reconstructed from exe->path on the child side: I-33 makes the
    // Spoor's Path cosmetic, so an exec whose success turned on it would be the
    // invariant's own counterexample.
    u32            name_len;
    char           name[SYS_SPAWN_NAME_MAX + 1];
    // The birth hold (DEBUG-FS-DESIGN 5f): the spawn asked for SPAWN_DEBUG_HELD,
    // so the thunk enters EL0 through userland_enter_held. The REQUEST picks the
    // path; the child's live mark (Proc.debug_birth_hold) decides at the birth
    // park whether it still waits, so a hold released early simply falls through.
    bool           debug_held;
    // The cwd tail's landed name (STALK-DESIGN 4.3), resolved in the PARENT; the
    // thunk installs it as the child's dot before anything else runs. Inline,
    // for the reason `name` is.
    bool           cwd_set;
    char           cwd[SYS_OPEN_PATH_MAX + 1];
    // The SPAWN_EXT_ENV tail's environment, built by the spawner (env_from_block)
    // and owned by the child once rfork succeeds: the thunk installs it before
    // anything else. NULL: the child keeps rfork's copy of the spawner's.
    struct Env    *env;
};

// The tail admits only environments exec can project onto a new image's stack.
_Static_assert(SYS_SPAWN_ENV_DATA_MAX == EXEC_ENV_DATA_MAX,
               "SYS_SPAWN_ENV_DATA_MAX must equal exec's EXEC_ENV_DATA_MAX");
// The handler finds the env tail past the cwd and thread tails; a tail on
// another lower bit moves it, and a merge that brings one must add its size
// there.
_Static_assert((SPAWN_EXT_FLAGS_ALL & (SPAWN_EXT_ENV - 1u)) ==
                   (SPAWN_EXT_CWD | SPAWN_EXT_THREADS),
               "a tail below SPAWN_EXT_ENV: add its size to the env tail's offset "
               "in sys_spawn_full_argv_handler");
_Static_assert((SPAWN_EXT_FLAGS_ALL & (SPAWN_EXT_ACCOUNT - 1u)) ==
                   (SPAWN_EXT_CWD | SPAWN_EXT_THREADS | SPAWN_EXT_ENV),
               "a tail below SPAWN_EXT_ACCOUNT: add its size to the account tail's offset "
               "in sys_spawn_full_argv_handler");
_Static_assert((SPAWN_EXT_FLAGS_ALL & (SPAWN_EXT_ROOT - 1u)) ==
                   (SPAWN_EXT_CWD | SPAWN_EXT_THREADS | SPAWN_EXT_ENV | SPAWN_EXT_ACCOUNT),
               "a tail below SPAWN_EXT_ROOT: add its size to the root tail's offset "
               "in sys_spawn_full_argv_handler");
_Static_assert((SPAWN_EXT_FLAGS_ALL & (SPAWN_EXT_JOB - 1u)) ==
                   (SPAWN_EXT_CWD | SPAWN_EXT_THREADS | SPAWN_EXT_ENV | SPAWN_EXT_ACCOUNT |
                    SPAWN_EXT_ROOT),
               "a tail below SPAWN_EXT_JOB: add its size to the job tail's offset "
               "in sys_spawn_full_argv_handler");

__attribute__((noreturn))
static void sys_spawn_full_argv_thunk(void *arg) {
    struct spawn_full_argv_args *sa = (struct spawn_full_argv_args *)arg;
    struct Spoor *exe     = sa->exe;
    size_t  exe_size      = sa->exe_size;
    u32     perm_flags    = sa->perm_flags;
    char   *argv_data     = sa->argv_data;
    u32     argv_data_len = sa->argv_data_len;
    u32     argc          = sa->argc;
    struct spawn_identity identity = sa->identity;   // A-1a: copy before kfree
    u32     page_budget   = sa->page_budget;         // CL-5: copy before kfree
    u32     thread_budget = sa->thread_budget;       // C6: copy before kfree
    struct spawn_allowance allowance;                // step 5: copy before kfree
    spawn_allowance_copy(&allowance, &sa->allowance);
    bool    pheno_manifest  = sa->pheno_manifest;    // V-1b/D: copy before kfree
    bool    exe_pheno_linux = sa->exe_pheno_linux;   // section 13: copy before kfree
    u32     name_len      = sa->name_len;            // D-4: copy before kfree
    bool    debug_held    = sa->debug_held;          // 5f: copy before kfree
    if (name_len > SYS_SPAWN_NAME_MAX) name_len = SYS_SPAWN_NAME_MAX;
    char    name[SYS_SPAWN_NAME_MAX + 1];
    for (u32 i = 0; i < name_len; i++) name[i] = sa->name[i];
    name[name_len] = '\0';

    struct Thread *t = current_thread();
    if (!t) extinction("sys_spawn_full_argv_thunk: no current_thread");
    struct Proc *p = t->proc;
    if (!p) extinction("sys_spawn_full_argv_thunk: no proc");

    // The environment tail first: env_install cannot fail, and once it has run
    // the group is this Proc's, freed with it on every exit below. It must
    // precede exec_setup_from_spoor, which projects /env onto the new stack.
    if (sa->env) env_install(p, sa->env);

    // The cwd tail next, read from `sa` before it is freed: the child's
    // Territory is its own clone (rfork), so the spawner's dot does not move.
    // Only an allocation can fail here, and it is handled below, with the
    // thunk's other pre-EL0 failures.
    bool cwd_ok = !sa->cwd_set || territory_setdot(p->territory, sa->cwd) == 0;
    kfree(sa);
    if (!cwd_ok) {
        spoor_clunk(exe);
        kfree(argv_data);
        exits("fail-cwd");
    }

    // Apply parent-vetted SPAWN_PERM_* bits BEFORE anything user-observable;
    // the parent gate-checked them in sys_spawn_full_argv_for_proc. Same
    // one-way mapping as sys_spawn_with_fds_thunk (apply_spawn_perms).
    if (!apply_spawn_perms(p, perm_flags)) {
        spoor_clunk(exe);
        kfree(argv_data);
        exits("fail-session");
    }

    // CL-5: stamp the parent-resolved anon budget before the child can charge
    // anything. Between rfork and here the child has run only apply_spawn_perms
    // (flag RMWs; no charge, no mapping), so nothing observes the inherited
    // value except a /proc reader.
    //
    // Before exec, which is the first to charge: the image's segments, its stack and
    // the buffers of the load are paid from this budget.
    // Atomic store -- devproc reads this lockless cross-Proc (the page_count /
    // page_peak / vma_count discipline).
    __atomic_store_n(&p->page_budget, page_budget, __ATOMIC_RELEASE);
    // I-32 (A): the AUTHORIZATION above is not the cap anything enforces --
    // addrspace_charge_pages reads the ADDRESS SPACE's. rfork seeded that space
    // from the PARENT's budget, which is right for the inherit case and wrong
    // for the whole point of CL-5: a caller that passes an explicit budget gets
    // a RESOLVED value (proc_spawn_budget_resolve) that may be a reduction or an
    // authorized raise, and without this store the child would run under the
    // parent's cap while /proc reported the resolved one.
    //
    // Guarded on SOLE OWNERSHIP rather than on "every spawn is RFPROC today":
    // that is true of all five call sites, but it is a property a later commit
    // could quietly void, and the failure would be silent and severe -- stamping
    // a SHARED space rewrites the cap out from under the Proc that owns it. The
    // refcount asks the question the safety actually depends on. A shared space
    // keeps its own cap (the RFMEM argument in addrspace.h); the authorization
    // stamped above still records what this Proc was granted.
    //
    // Safe here for the same reason the store above is: pre-EL0, no peer thread
    // yet, and ahead of all four chargers enumerated above -- so no charge has
    // been decided against the value being replaced.
    if (p->as && addrspace_owner_count(p->as) == 1)
        __atomic_store_n(&p->as->page_budget, page_budget, __ATOMIC_RELEASE);
    // The thread budget (ARCH 7.3.5): this thunk is the Proc's only thread
    // until it reaches EL0, so no admission has yet read the value replaced.
    __atomic_store_n(&p->thread_budget, thread_budget, __ATOMIC_RELEASE);
    // VIVARIUM V-1b + Design D (section 13.10.3): the declaration, then the
    // decision -- BEFORE exec_setup and before EL0, where a plain store is
    // race-free (no peer thread yet; the identity/allowance set-once-before-
    // EL0 contract), and where exec_setup can already read the field for the
    // PT_INTERP dispatch + the rule-4 diagnostic.
    //
    // The manifest bit declares the CHILD'S TERRITORY a Linux world (the
    // container's namespace-level declaration, 13.10.3): from here every image
    // load resolved from this Territory -- this entrypoint, its execve'd
    // helpers, its rfork descendants (territory_clone copies the flag) --
    // decides Linux. Set on the child's own clone, never on the parent's
    // Territory (review F4): viv does not become a Linux world for having
    // launched one. Then THE decision, by the rule every image load shares:
    // the resolution's verdict (crossed a pheno-mount, seeded by the parent's
    // declaration) OR this child's Territory declaration. No gate: a phenotype
    // confers ABI shape, never authority (I-43).
    if (pheno_manifest) territory_declare_linux(p->territory);
    p->phenotype = phenotype_decide(exe_pheno_linux, territory_root_pheno(p->territory));

    // A-1a: apply the parent-vetted identity override BEFORE any user-
    // observable state (fd install / exec / userland_enter). The parent
    // verified CAP_SET_IDENTITY + value bounds in
    // sys_spawn_full_argv_identity_for_proc; here we just stamp. When
    // identity.set is false the child keeps the identity rfork inherited.
    // This is what makes "set at creation" hold: the child never runs EL0
    // under the wrong identity. docs/IDENTITY-DESIGN.md §9.1.
    // A machine that is closing starts nobody's program any more.
    if (identity.set &&
        !proc_spawn_identity(p, identity.principal_id, identity.primary_gid,
                             identity.supp_gids, identity.supp_gid_count)) {
        spoor_clunk(exe);
        kfree(argv_data);
        exits("fail-closing");
    }

    // Menagerie step 5: confer the parent-vetted narrowed hardware allowance
    // BEFORE any hw-handle create and before EL0 -- the proc_confer_allowance
    // set-once-before-EL0 contract holds (the child has no peer thread yet, so
    // no concurrent reader). The parent already gated it as a narrowing vs its
    // own allowance (allowance_confer_within_parent), so this only installs.
    // proc_confer_allowance frees any rfork-inherited clone. Fail-closed on OOM
    // (mirror the fd-install failure path: clunk the still-pinned exe + free argv).
    if (allowance.set) {
        if (proc_confer_allowance(p, allowance.mmio, allowance.mmio_count,
                                  allowance.irq, allowance.irq_count,
                                  allowance.dma_max,
                                  allowance.pci, allowance.pci_count) != 0) {
            spoor_clunk(exe);
            kfree(argv_data);
            exits("fail-allowance");
        }
    }

    u64 entry = 0, sp = 0;
    // #359/#360: preemptible fresh-thread exec; the c->lock holds are covered
    // by the spinlock preempt count (spinlock.h). See sys_spawn_thunk.
    int rc = exec_setup_from_spoor(p, exe, exe_size,
                                   name, name_len,
                                   argv_data, argv_data_len, argc,
                                   &entry, &sp);
    spoor_clunk(exe);
    kfree(argv_data);
    if (rc != 0) {
        exits("fail-exec");
    }

    // DEBUG-FS-DESIGN 5f: a held child builds its EL0 frame and parks at the
    // birth tail before its first instruction; every other spawn is unchanged.
    if (debug_held)
        userland_enter_held(entry, sp);
    userland_enter(entry, sp);
}

// Internal: the unified spawn-with-argv body. Mirrors sys_spawn_full_with_
// perms_for_proc but threads argv through; perm_flags MUST be vetted by
// the caller (gate-checks console-attachment before passing nonzero).
// With `env_set` the child's environment is built from env_block's env_len bytes, once
// the lookup of the program is over: that may sleep for as long as a file server likes,
// and an Env is counted on nobody.
static int sys_spawn_full_argv_with_perms_for_proc(
        struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        caps_t cap_mask, u32 perm_flags,
        const u32 *fds, u32 fd_count,
        u32 eff_budget, u32 eff_threads,
        const struct spawn_identity *id,
        const struct spawn_allowance *want_allowance,
        u32 pheno_flags, u32 debug_flags, const char *cwd,
        bool env_set, const char *env_block, u32 env_len,
        struct MemoryAccount *account, bool root_set, struct Spoor *root,
        const struct proc_birth_job *job) {
    if (!p)                                            return -1;
    if (!name)                                         return -1;
    if (name_len == 0 || name_len > SYS_SPAWN_NAME_MAX) return -1;
    for (size_t i = 0; i < name_len; i++) {
        if (name[i] == '\0')                            return -1;
    }
    if (name[name_len] != '\0')                         return -1;
    if (fd_count > SYS_SPAWN_MAX_FDS)                   return -1;
    if (fd_count > 0 && !fds)                           return -1;
    if (perm_flags & ~SPAWN_PERM_ALL)                   return -1;
    if (pheno_flags & ~SPAWN_PHENO_FLAGS_ALL)           return -1;
    if (debug_flags & ~SPAWN_DEBUG_FLAGS_ALL)           return -1;

    // argv validation. Both shapes accepted: (argc=0, argv_data_len=0,
    // argv_data=NULL) is the "no argv" case (equivalent to legacy
    // SYS_SPAWN_WITH_PERMS); (argc>0) requires a NUL-terminated buffer
    // with exactly argc NULs.
    if (argc > SYS_SPAWN_ARGV_MAX)                     return -1;
    if (argv_data_len > SYS_SPAWN_ARGV_DATA_MAX)       return -1;
    if (argc == 0) {
        if (argv_data_len != 0)                        return -1;
    } else {
        if (argv_data_len == 0)                        return -1;
        if (!argv_data)                                return -1;
        if (argv_data[argv_data_len - 1] != '\0')      return -1;
        u32 nuls = 0;
        for (u32 i = 0; i < argv_data_len; i++) {
            if (argv_data[i] == '\0') nuls++;
        }
        if (nuls != argc)                              return -1;
    }

    // #58 / REVENANT R-4: resolve + PIN the executable (was the whole-binary slurp).
    // section 13: also learn whether resolving `name` crossed an MPHENO_LINUX
    // mount -- the /viv/bin subtree phenotype channel (seeded, since Design D,
    // by THIS Territory's own declaration), carried to the thunk as
    // sa->exe_pheno_linux beside the manifest bit (sa->pheno_manifest).
    //
    // With a cwd tail a relative name is joined to the CHILD's cwd, as a child
    // that chdirs before it execs would resolve it (posix_spawn's addchdir, Go's
    // Cmd.Dir).
    size_t exe_size = 0;
    bool exe_pheno_linux = false;
    struct Spoor *exe = NULL;
    int exe_err = 0;
    if (cwd && name[0] != '/') {
        char *jbuf = proc_stage_alloc(p, SYS_OPEN_PATH_MAX + 1u);
        int jl = jbuf ? cwd_join(cwd, name, (u64)name_len, jbuf, SYS_OPEN_PATH_MAX + 1u) : -1;
        if (jl > 0)
            exe = exec_resolve_from_namespace_ex(p, jbuf, (size_t)jl,
                                                 &exe_size, &exe_pheno_linux, &exe_err);
        else
            exe_err = jbuf ? T_E_INVAL : T_E_NOMEM;
        proc_stage_free(p, jbuf, SYS_OPEN_PATH_MAX + 1u);
    } else {
        exe = exec_resolve_from_namespace_ex(p, name, name_len,
                                             &exe_size, &exe_pheno_linux, &exe_err);
    }
    if (!exe)                                          return -exe_err;

    // Past the rfork a load's failure is a pid and an exit status, and this call has no
    // way left to say what the file is.
    int image_rc = exec_image_check(exe, exe_size);
    if (image_rc != 0) {
        spoor_clunk(exe);
        return image_rc;
    }

    struct Env *env = NULL;
    if (env_set) {
        int eerr = 0;
        env = env_from_block(env_block, env_len, &eerr);
        if (!env) {
            spoor_clunk(exe);
            return eerr;
        }
    }

    // Kernel-side argv copy. Lifetime: owned by the spawn_args struct
    // until the thunk's exec_setup_from_spoor consumes it. Free-on-error
    // paths handle every interleaving below. The user pool's, one a child: it
    // outlives this call, so it is none of the call's pages.
    char *argv_data_copy = NULL;
    if (argv_data_len > 0) {
        argv_data_copy = kmalloc_user(argv_data_len, 0, proc_resource_exempt(p));
        if (!argv_data_copy) {
            env_discard(env);
            spoor_clunk(exe);
            return -1;
        }
        for (u32 i = 0; i < argv_data_len; i++) argv_data_copy[i] = argv_data[i];
    }

    struct spawn_full_argv_args *sa = kmalloc(sizeof(*sa), KP_ZERO);
    if (!sa) {
        env_discard(env);
        if (argv_data_copy) kfree(argv_data_copy);
        spoor_clunk(exe);
        return -1;
    }
    sa->exe           = exe;
    sa->exe_size      = exe_size;
    sa->perm_flags    = perm_flags;
    sa->argv_data     = argv_data_copy;
    sa->argv_data_len = argv_data_len;
    sa->argc          = argc;
    // A-1a: carry the identity override (KP_ZERO already left identity.set
    // false, so a NULL `id` means inherit). The parent already gated +
    // validated it; the thunk stamps it before exec.
    if (id) sa->identity = *id;
    // Menagerie step 5: carry the parent-vetted allowance bundle (NULL ->
    // KP_ZERO left allowance.set false -> the child inherits via rfork).
    if (want_allowance) spawn_allowance_copy(&sa->allowance, want_allowance);
    sa->page_budget   = eff_budget;   // CL-5: parent-resolved; the thunk stamps it
    sa->thread_budget = eff_threads;  // C6: likewise
    // V-1b + Design D: carry the two channels SEPARATELY (13.10.3). The manifest
    // bit becomes the child Territory's declaration in the thunk; the mount
    // channel's verdict (exe_pheno_linux, seeded by THIS parent's Territory
    // declaration at the resolve) feeds the child's phenotype_decide. KP_ZERO
    // left both false -> a plain child decides native unless the clone it
    // inherits already declares Linux.
    sa->pheno_manifest  = (pheno_flags & SPAWN_PHENO_LINUX) != 0;
    sa->exe_pheno_linux = exe_pheno_linux;
    // D-4: carry the caller's own name for the program. Bounded + NUL-checked
    // by this function's entry gate above, so the copy is a straight one.
    sa->name_len = (u32)name_len;
    for (size_t i = 0; i < name_len; i++) sa->name[i] = name[i];
    sa->name[name_len] = '\0';
    // 5f: read into a local -- `sa` belongs to the child once rfork returns.
    const bool held = (debug_flags & SPAWN_DEBUG_HELD) != 0;
    sa->debug_held = held;
    if (cwd) {
        u32 cl = 0;
        while (cwd[cl] != '\0' && cl < SYS_OPEN_PATH_MAX) { sa->cwd[cl] = cwd[cl]; cl++; }
        sa->cwd[cl] = '\0';
        sa->cwd_set = true;
    }
    sa->env = env;

    // A named environment: the child is born with none (RFCENVG), never with a
    // copy of the spawner's, and the thunk adopts `env` as its group.
    unsigned rf = RFPROC | (env ? (unsigned)RFCENVG : 0u);
    const struct handle_endowment files = spawn_files(
        p, fds, fd_count, id && id->set ? id->principal_id : p->principal_id, eff_budget);
    const struct proc_birth birth = {
        .files = &files, .account = account, .held = held, .root_set = root_set, .root = root,
        .job = job,
    };
    int pid = rfork_spawn_under(rf, sys_spawn_full_argv_thunk, sa, cap_mask, &birth);
    if (pid < 0) {
        env_discard(env);  // a refused spawn never reached the child
        kfree(sa);
        if (argv_data_copy) kfree(argv_data_copy);
        spoor_clunk(exe);
        return pid;
    }
    // 5f: the held spawn's synchronous return -- back only once the child has
    // loaded its image and parked before its first instruction (or died, or
    // been released), so the caller's attach + stop finds a real EL0 frame. A
    // child that was stopped without its caller, by the key or by its pid, comes
    // back stopped and unborn (spawn_birth_released). The child's parent is the CALLING Proc (rfork forks the current
    // one), which is not necessarily `p` for a kernel-test caller. A caller
    // killed while waiting unwinds (#811); the orphan rule then kills the child.
    if (held)
        spawn_await_birth(current_thread()->proc, pid);
    return pid;
}

// A-1a: identity-aware entry — the real gate site. Does the per-bit SPAWN_PERM
// grant gate (spawn_perm_grant_check) AND the CAP_SET_IDENTITY gate (FAIL-CLOSED)
// + reserved-value reject, then delegates to the body. The identity is passed
// as scalars (not the internal struct
// spawn_identity) so the test file needs no kernel-internal type. set_identity ==
// false (the back-compat path) means the child inherits the parent's identity.
//
// `cwd` (kernel memory, `cwd_len` bytes; NULL == inherit) is the SPAWN_EXT_CWD
// tail's path. It is resolved here, in the spawner, after the gates and before
// any child exists, as the image is: a bad cwd answers chdir's errno
// (sys_dir_landed_name) and leaves nothing to reap.
//
// `env_block` (kernel memory, `env_len` bytes) is the SPAWN_EXT_ENV tail's
// records when `env_set`; the child's environment is built from it after the cwd
// and the program, and a malformed or oversized block answers env_from_block's errno
// and leaves nothing to reap. `env_set` false: the child keeps rfork's copy. `account`
// is what the SPAWN_EXT_ACCOUNT tail named, held by the caller across this call;
// NULL: the spawner's. `root_set` is the SPAWN_EXT_ROOT tail: the child's root is
// `root`, a directory the caller holds across this call, or NULL for none. `job` is the
// SPAWN_EXT_JOB tail, NULL for the spawner's group; its terminal is judged here, by
// SYS_TTY_SET_FG's rule, and its group when the child is linked. Every other refusal is -1.
VISIBLE_IF_KERNEL_TESTS
int sys_spawn_full_argv_env_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags,
        const char *cwd, u32 cwd_len, u32 req_threads,
        bool env_set, const char *env_block, u32 env_len,
        struct MemoryAccount *account, bool root_set, struct Spoor *root,
        const struct proc_birth_job *job) {
    if (!p)                                             return -1;
    // A child that starts a session is alone in it. Born to lead a group it could not start
    // one, and the hangup would not be armed.
    if (job && (perm_flags & SPAWN_PERM_SESSION_HANGUP)) return -(int)T_E_INVAL;
    if (job && job->tty) {
        s64 may = pts_tty_may_set_fg(p, job->tty, job->tty_qid);
        if (may != 0)                                   return (int)may;
    }
    // A cwd is resolved in the spawner's namespace, so it says nothing about the child's.
    if (root_set && cwd)                                return -(int)T_E_INVAL;
    if (spawn_perm_grant_check(p, perm_flags) != 0)     return -1;
    // V-1b: unknown pheno bits reject (forward-compat); the known bit needs
    // NO grant gate -- a phenotype confers ABI shape, never authority (I-43),
    // so any Proc may declare its child's decode mode. See SPAWN_PHENO_LINUX.
    if (pheno_flags & ~SPAWN_PHENO_FLAGS_ALL)           return -1;

    // CL-5: resolve the requested anon budget against the caller's own budget +
    // raise authority. 0 back means REFUSE (over the hard cap, or a raise
    // without SPAWN_PERM_MAY_RAISE_PAGE_BUDGET) -- fail the spawn rather than
    // silently clamping, so a misconfigured build fails loudly instead of
    // dying later with an opaque OOM. Resolved in the PARENT's context because
    // only the parent's budget + flags decide it.
    u32 eff_budget = proc_spawn_budget_resolve(p, req_budget);
    if (eff_budget == 0)                                return -1;
    // Thread-model C6: the thread budget, the same decision (0 == inherit).
    u32 eff_threads = proc_spawn_thread_budget_resolve(p, req_threads);
    if (eff_threads == 0)                               return -1;

    // Menagerie step 5: gate a conferred allowance as a NARROWING vs the
    // caller's OWN allowance (I-2's hardware-axis analog; allowance.tla). A
    // broad caller (the warden) may confer anything; a narrowed caller only a
    // subset of its own. No capability is needed to narrow. The thunk then
    // installs it (proc_confer_allowance) in the child before EL0. Runs in the
    // PARENT context, so `p` is the spawning Proc whose allowance bounds it.
    if (want_allowance && want_allowance->set) {
        if (!allowance_confer_within_parent(p, want_allowance->mmio,
                                            want_allowance->mmio_count,
                                            want_allowance->irq,
                                            want_allowance->irq_count,
                                            want_allowance->dma_max,
                                            want_allowance->pci,
                                            want_allowance->pci_count))
            return -1;
    }

    struct spawn_identity id = {0};
    const struct spawn_identity *eff_id = NULL;
    if (set_identity) {
        // FAIL-CLOSED cap gate (caps read under acquire, matching
        // rfork_with_caps): a SET request without CAP_SET_IDENTITY is
        // rejected with -1, never silently downgraded to inherit. I-22:
        // this gate touches only the IDENTITY axis; cap_mask still governs
        // the child's caps independently.
        caps_t my_caps = __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE);
        if (!(my_caps & CAP_SET_IDENTITY))             return -1;
        // Bound the count BEFORE copying into the fixed-size bundle.
        if (supp_gid_count > PROC_SUPP_GIDS_MAX)       return -1;
        id.set            = true;
        id.principal_id   = principal_id;
        id.primary_gid    = primary_gid;
        id.supp_gid_count = (u8)supp_gid_count;
        for (u32 i = 0; i < supp_gid_count; i++)
            id.supp_gids[i] = supp_gids ? supp_gids[i] : 0u;
        // Reserved-value reject (INVALID/SYSTEM ids; INVALID supp gids).
        if (!spawn_identity_value_ok(&id))             return -1;
        eff_id = &id;
    }

    if (env_set && env_len > SYS_SPAWN_ENV_DATA_MAX)   return -(int)T_E_2BIG;

    // One block holds the join scratch and the landed name.
    const size_t cwd_room = 2u * (SYS_OPEN_PATH_MAX + 1u);
    char *cwd_buf = NULL;
    const char *landed = NULL;
    if (cwd) {
        cwd_buf = proc_stage_alloc(p, cwd_room);
        if (!cwd_buf)                                  return -(int)T_E_NOMEM;
        char *name_out = cwd_buf + SYS_OPEN_PATH_MAX + 1u;
        s64 crc = sys_dir_landed_name(p, cwd, (u64)cwd_len,
                                      cwd_buf, SYS_OPEN_PATH_MAX + 1u,
                                      name_out, SYS_OPEN_PATH_MAX + 1u);
        if (crc < 0) {
            proc_stage_free(p, cwd_buf, cwd_room);
            return (int)crc;
        }
        landed = name_out;
    }

    int pid = sys_spawn_full_argv_with_perms_for_proc(p, name, name_len,
                                                      argv_data, argv_data_len,
                                                      argc, cap_mask, perm_flags,
                                                      fds, fd_count, eff_budget,
                                                      eff_threads,
                                                      eff_id, want_allowance,
                                                      pheno_flags, debug_flags,
                                                      landed,
                                                      env_set, env_block, env_len,
                                                      account,
                                                      root_set, root, job);
    proc_stage_free(p, cwd_buf, cwd_room);
    return pid;
}

// The kernel test suite's spawn entries; nothing in production calls them.
// Each fixes the arguments a newer core added at their inherit values, so a
// test names only what it varies.
#ifdef KERNEL_TESTS
// No environment tail (the child keeps rfork's copy of the spawner's).
int sys_spawn_full_argv_cwd_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags,
        const char *cwd, u32 cwd_len, u32 req_threads) {
    return sys_spawn_full_argv_env_for_proc(p, name, name_len, argv_data,
                                            argv_data_len, argc, fds, fd_count,
                                            cap_mask, perm_flags, set_identity,
                                            principal_id, primary_gid, supp_gids,
                                            supp_gid_count, want_allowance,
                                            req_budget, pheno_flags, debug_flags,
                                            cwd, cwd_len, req_threads,
                                            /*env_set=*/false, NULL, 0u, NULL,
                                            /*root_set=*/false, NULL, NULL);
}

// No cwd tail (the child inherits the spawner's cwd).
int sys_spawn_full_argv_debug_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags, u32 debug_flags) {
    return sys_spawn_full_argv_cwd_for_proc(p, name, name_len, argv_data,
                                            argv_data_len, argc, fds, fd_count,
                                            cap_mask, perm_flags, set_identity,
                                            principal_id, primary_gid, supp_gids,
                                            supp_gid_count, want_allowance,
                                            req_budget, pheno_flags, debug_flags,
                                            /*cwd=*/NULL, 0u, /*req_threads=*/0u);
}

// Not held (debug_flags 0): the CL-5 / V-1b signature.
static int sys_spawn_full_argv_budget_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance,
        u32 req_budget, u32 pheno_flags) {
    return sys_spawn_full_argv_debug_for_proc(p, name, name_len, argv_data,
                                              argv_data_len, argc, fds,
                                              fd_count, cap_mask, perm_flags,
                                              set_identity, principal_id,
                                              primary_gid, supp_gids,
                                              supp_gid_count, want_allowance,
                                              req_budget, pheno_flags,
                                              /*debug_flags=*/0u);
}

// No budget request and no phenotype declaration (0 == inherit, for both):
// the pre-CL-5 / pre-V-1b signature.
int sys_spawn_full_argv_identity_for_proc(struct Proc *p,
        const char *name, size_t name_len,
        const char *argv_data, u32 argv_data_len, u32 argc,
        const u32 *fds, u32 fd_count,
        caps_t cap_mask, u32 perm_flags,
        bool set_identity, u32 principal_id, u32 primary_gid,
        const u32 *supp_gids, u32 supp_gid_count,
        const struct spawn_allowance *want_allowance) {
    return sys_spawn_full_argv_budget_for_proc(p, name, name_len, argv_data,
                                               argv_data_len, argc, fds,
                                               fd_count, cap_mask, perm_flags,
                                               set_identity, principal_id,
                                               primary_gid, supp_gids,
                                               supp_gid_count, want_allowance,
                                               /*req_budget=*/0u,
                                               /*pheno_flags=*/0u);
}

// SYS_SPAWN_WITH_PERMS-shaped: inherit identity (no SET). The perm_flags
// console-attachment gate is enforced by the cores the entries above reach.
int sys_spawn_full_argv_for_proc(struct Proc *p,
                                 const char *name, size_t name_len,
                                 const char *argv_data, u32 argv_data_len,
                                 u32 argc,
                                 const u32 *fds, u32 fd_count,
                                 caps_t cap_mask, u32 perm_flags) {
    return sys_spawn_full_argv_identity_for_proc(p, name, name_len,
                                                 argv_data, argv_data_len, argc,
                                                 fds, fd_count, cap_mask,
                                                 perm_flags,
                                                 /*set_identity=*/false,
                                                 PRINCIPAL_INVALID, GID_INVALID,
                                                 NULL, 0u,
                                                 /*want_allowance=*/NULL);
}
#endif

// uaccess-loader helper: copy the struct sys_spawn_args from user memory
// in a single pass. The struct is 80 bytes (pinned by _Static_assert in
// the ABI header); we read it byte-by-byte to avoid pointer-cast
// strict-aliasing pitfalls and to keep every load on the uaccess fixup
// path. Returns 0 on success, -1 on any uaccess fault.
static int sys_load_spawn_args(u64 req_va, struct sys_spawn_args *out) {
    u8 *dst = (u8 *)out;
    for (u64 i = 0; i < sizeof(*out); i++) {
        u8 b = 0;
        if (uaccess_load_u8(req_va + i, &b) != 0) return -1;
        dst[i] = b;
    }
    return 0;
}

// R1 F1 fix: handler-side field-bound validation extracted as a
// kernel-internal helper so kernel tests can exercise the handler's
// distinctive checks (unknown ext_flags bits, perm_flags & ~ALL, oversize fields)
// without needing an SVC instruction or a user-VA fixture. Returns 0 on
// "all fields pass static bounds", -1 on any violation.
//
// This helper deliberately does NOT do any uaccess work: callers (the
// handler) do uaccess BEFORE calling this so a fault returns -1 distinct
// from a field-bounds violation. The argc/argv_data_len symmetry check
// (argc == 0 ⟺ argv_data_len == 0) is also enforced here; the body
// re-checks defense-in-depth on the same invariant.
VISIBLE_IF_KERNEL_TESTS
int sys_spawn_full_argv_validate_req(const struct sys_spawn_args *req) {
    if (!req)                                          return -1;
    if (req->name_len == 0 || req->name_len > SYS_SPAWN_NAME_MAX) return -1;
    if (req->argv_data_len > SYS_SPAWN_ARGV_DATA_MAX)  return -1;
    if (req->argc > SYS_SPAWN_ARGV_MAX)                return -1;
    if (req->fd_count > SYS_SPAWN_MAX_FDS)              return -1;
    if (req->perm_flags & ~(u32)SPAWN_PERM_ALL)         return -1;
    if (req->ext_flags & ~(u32)SPAWN_EXT_FLAGS_ALL)    return -1;
    // R1 F4 fix: reject (argc > 0, argv_data_len == 0) at the handler's
    // field-bound stage rather than waiting for the body's NUL-walk to
    // reject it. Symmetric to the existing (argc == 0, argv_data_len > 0)
    // check and saves the uaccess sub-buffer copies on a guaranteed-fail
    // input.
    if (req->argc > 0 && req->argv_data_len == 0)      return -1;
    if (req->argc == 0 && req->argv_data_len != 0)     return -1;
    // A-1a: identity_flags must carry no unknown bits (forward-compat — a
    // future flag cannot silently land on a v1.0 kernel; the unknown-bits
    // rule). When SPAWN_IDENTITY_SET is set, bound supp_gid_count here
    // (the handler's supp-gid copy loop indexes a PROC_SUPP_GIDS_MAX buffer;
    // the identity entry re-checks defense-in-depth). The id VALUE checks
    // (reserved-reject) live in the identity entry AFTER the cap gate, so an
    // uncapped caller learns only "rejected", never which value was bad.
    if (req->identity_flags & ~(u32)SPAWN_IDENTITY_FLAGS_ALL) return -1;
    if ((req->identity_flags & SPAWN_IDENTITY_SET) &&
        req->supp_gid_count > PROC_SUPP_GIDS_MAX)      return -1;
    // Menagerie step 5: allowance_flags must carry no unknown bits (forward-
    // compat, the unknown-bits rule); a SET request requires a non-NULL
    // descriptor VA (the handler then copies + count-bounds it). The mmio/irq
    // count bounds + the narrowing gate are checked after the copy-in / in the
    // identity entry (so an over-count or a too-wide ask is a clean -1, never
    // a buffer overrun).
    if (req->allowance_flags & ~(u32)SPAWN_ALLOWANCE_FLAGS_ALL) return -1;
    // CL-5: page_budget claims the former _pad_allow slot at 92, so the old
    // "must be 0" reject is REPLACED by a range check. 0 still means inherit.
    // The authority decision (raise vs reduce) is NOT made here -- it needs the
    // caller's Proc, so it lives in proc_spawn_budget_resolve at the entry.
    // B-1a': the hard maximum is the user pool -- free RAM minus the TCB reserve
    // (proc_page_budget_hard_max), no longer a constant.
    if (req->page_budget > proc_page_budget_hard_max()) return -1;
    // VIVARIUM V-1b: pheno_flags. Both this and page_budget were authored
    // against _pad_allow on separate branches -- the collision the aux-2 merge
    // had to arbitrate, and the reason the struct grew to 104 rather than one
    // field quietly taking the other's bytes. pheno_flags now lives at 96.
    // The reject set narrows from "any nonzero" to "any UNKNOWN bit" -- a
    // pre-V-1b caller (zero-fill) is byte-identical, and a future flag still
    // cannot silently land on this kernel (the unknown-bits rule).
    if (req->pheno_flags & ~(u32)SPAWN_PHENO_FLAGS_ALL) return -1;
    // ...which left 100 as the reserved slot, poison-checked so that the next
    // claimant would not inherit callers' stale stack garbage. The birth hold
    // (DEBUG-FS-DESIGN 5f) is that claimant: debug_flags narrows the reject from
    // "any nonzero" to "any UNKNOWN bit", which every pre-5f caller (zero-fill)
    // passes byte-identically, and a future flag still cannot land silently.
    if (req->debug_flags & ~(u32)SPAWN_DEBUG_FLAGS_ALL) return -1;
    if ((req->allowance_flags & SPAWN_ALLOWANCE_SET) &&
        req->allowance_va == 0)                        return -1;
    return 0;
}

static s64 sys_spawn_full_argv_handler(u64 req_va) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    // Validate + load the struct.
    if (!sys_validate_user_buf(req_va, sizeof(struct sys_spawn_args)))
        return -1;
    struct sys_spawn_args req;
    if (sys_load_spawn_args(req_va, &req) != 0)        return -1;

    // Field bounds (refuse oversized inputs BEFORE allocating any kernel
    // memory or copying any buffer). Extracted as a helper for kernel-
    // test coverage; see sys_spawn_full_argv_validate_req above.
    if (sys_spawn_full_argv_validate_req(&req) != 0)   return -1;

    // Sub-buffer validity (each pointer + its length).
    if (!sys_validate_user_buf(req.name_va, req.name_len)) return -1;
    if (req.argv_data_len > 0 &&
        !sys_validate_user_buf(req.argv_data_va, req.argv_data_len))
        return -1;
    if (req.fd_count > 0) {
        u64 fd_bytes = (u64)req.fd_count * sizeof(u32);
        if (!sys_validate_user_buf(req.fd_list_va, fd_bytes)) return -1;
    }

    // Copy name (NUL-rejection inline, matches existing handlers).
    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u32 i = 0; i < req.name_len; i++) {
        u8 b = 0;
        if (uaccess_load_u8(req.name_va + i, &b) != 0) return -1;
        if (b == 0)                                    return -1;
        name[i] = (char)b;
    }
    name[req.name_len] = '\0';

    // Copy fd list (matches existing handlers' byte-by-byte pattern).
    u32 fds_kbuf[SYS_SPAWN_MAX_FDS] = { 0 };
    for (u32 i = 0; i < req.fd_count; i++) {
        u32 v = 0;
        for (u32 b = 0; b < sizeof(u32); b++) {
            u8 byte = 0;
            if (uaccess_load_u8(req.fd_list_va + i * sizeof(u32) + b, &byte) != 0)
                return -1;
            v |= (u32)byte << (b * 8);
        }
        fds_kbuf[i] = v;
    }

    // argv_data is copied just before the synchronous body call below into the
    // call's own pages -- NOT a kernel-stack array. SYS_SPAWN_ARGV_DATA_MAX is
    // 64 KiB (the Go toolchain's compile/link command lines), far over the
    // 16 KiB kstack. validate_req already bounded argv_data_len <= the cap.

    // A-1a: copy supplementary gids only when a SET identity is requested.
    // validate_req already bounded supp_gid_count <= PROC_SUPP_GIDS_MAX for
    // a SET request; the explicit re-check here guards the supp_kbuf write
    // loop against a future reordering of the validation. The CAP_SET_IDENTITY
    // gate + reserved-value reject run later in the identity entry.
    u32  supp_kbuf[PROC_SUPP_GIDS_MAX] = { 0 };
    bool set_identity = (req.identity_flags & SPAWN_IDENTITY_SET) != 0;
    u32  supp_count   = 0;
    if (set_identity) {
        supp_count = req.supp_gid_count;
        if (supp_count > PROC_SUPP_GIDS_MAX)              return -1;
        if (supp_count > 0) {
            u64 supp_bytes = (u64)supp_count * sizeof(u32);
            if (!sys_validate_user_buf(req.supp_gids_va, supp_bytes)) return -1;
            for (u32 i = 0; i < supp_count; i++) {
                u32 v = 0;
                for (u32 b = 0; b < sizeof(u32); b++) {
                    u8 byte = 0;
                    if (uaccess_load_u8(req.supp_gids_va + i * sizeof(u32) + b,
                                        &byte) != 0)
                        return -1;
                    v |= (u32)byte << (b * 8);
                }
                supp_kbuf[i] = v;
            }
        }
    }

    // Menagerie step 5: copy + count-bound the allowance descriptor when a SET
    // is requested (validate_req already checked allowance_va != 0). Bound the
    // counts BEFORE the copy loops so an over-count is a clean -1, never a
    // bundle overrun. The narrowing gate (vs the parent's allowance) runs in
    // the identity entry; here we only marshal the bytes.
    // Declared without a large {0} initializer (no memset in the kernel); the
    // SET path fills every field read downstream, the non-SET path passes NULL.
    struct spawn_allowance allow_kbuf;
    allow_kbuf.set = false;
    bool set_allowance = (req.allowance_flags & SPAWN_ALLOWANCE_SET) != 0;
    if (set_allowance) {
        if (!sys_validate_user_buf(req.allowance_va,
                                   sizeof(struct t_allowance_desc)))
            return -1;
        struct t_allowance_desc desc;
        u8 *ddst = (u8 *)&desc;
        for (u64 i = 0; i < sizeof(desc); i++) {
            u8 b = 0;
            if (uaccess_load_u8(req.allowance_va + i, &b) != 0) return -1;
            ddst[i] = b;
        }
        if (desc.mmio_count > ALLOWANCE_MMIO_MAX)      return -1;
        if (desc.irq_count > ALLOWANCE_IRQ_MAX)        return -1;
        if (desc.pci_count > ALLOWANCE_PCI_MAX)        return -1;
        allow_kbuf.set        = true;
        allow_kbuf.mmio_count = desc.mmio_count;
        for (u32 i = 0; i < desc.mmio_count; i++) {
            allow_kbuf.mmio[i].base = desc.mmio[i].base;
            allow_kbuf.mmio[i].size = desc.mmio[i].size;
        }
        allow_kbuf.irq_count = desc.irq_count;
        for (u32 i = 0; i < desc.irq_count; i++)
            allow_kbuf.irq[i] = desc.irq[i];
        allow_kbuf.dma_max = desc.dma_max;
        allow_kbuf.pci_count = desc.pci_count;
        for (u32 i = 0; i < desc.pci_count; i++)
            allow_kbuf.pci[i] = desc.pci[i];
    }

    // SPAWN_EXT_THREADS: after the cwd tail when that bit is set too, else
    // directly after the record. Read first, as it allocates nothing.
    u32 req_threads = 0;                  // 0 == inherit
    if (req.ext_flags & SPAWN_EXT_THREADS) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args) +
            ((req.ext_flags & SPAWN_EXT_CWD) ? sizeof(struct sys_spawn_ext_cwd) : 0u);
        if (!sys_validate_user_buf(tail_va, sizeof(struct sys_spawn_ext_threads)))
            return -(s64)T_E_FAULT;
        struct sys_spawn_ext_threads ext;
        u8 *edst = (u8 *)&ext;
        for (u64 i = 0; i < sizeof(ext); i++) {
            u8 b = 0;
            if (uaccess_load_u8(tail_va + i, &b) != 0) return -(s64)T_E_FAULT;
            edst[i] = b;
        }
        if (ext.threads_flags != 0)                    return -1;   // the unknown-bits rule
        if (ext.thread_budget == 0)                    return -(s64)T_E_INVAL;
        req_threads = ext.thread_budget;
    }

    // SPAWN_EXT_ENV: after the cwd and thread tails whose bits are set. Its
    // fields are checked here, before anything is allocated; its records are
    // copied below, once, and the entry parses only that copy.
    struct sys_spawn_ext_env env_ext = { 0 };
    bool env_set = (req.ext_flags & SPAWN_EXT_ENV) != 0;
    if (env_set) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args) +
            ((req.ext_flags & SPAWN_EXT_CWD) ? sizeof(struct sys_spawn_ext_cwd) : 0u) +
            ((req.ext_flags & SPAWN_EXT_THREADS) ? sizeof(struct sys_spawn_ext_threads) : 0u);
        if (!sys_validate_user_buf(tail_va, sizeof(struct sys_spawn_ext_env)))
            return -(s64)T_E_FAULT;
        u8 *edst = (u8 *)&env_ext;
        for (u64 i = 0; i < sizeof(env_ext); i++) {
            u8 b = 0;
            if (uaccess_load_u8(tail_va + i, &b) != 0) return -(s64)T_E_FAULT;
            edst[i] = b;
        }
        if (env_ext.env_flags != 0)                    return -1;   // the unknown-bits rule
        if (env_ext.env_len > SYS_SPAWN_ENV_DATA_MAX)  return -(s64)T_E_2BIG;
        if (env_ext.env_len > 0 &&
            !sys_validate_user_buf(env_ext.env_va, env_ext.env_len))
            return -(s64)T_E_FAULT;
    }

    // SPAWN_EXT_ACCOUNT: after every lower tail whose bit is set. The handle is
    // resolved last, just before the entry, so no path above has to drop it.
    struct sys_spawn_ext_account acct_ext = { 0 };
    const bool acct_set = (req.ext_flags & SPAWN_EXT_ACCOUNT) != 0;
    if (acct_set) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args) +
            ((req.ext_flags & SPAWN_EXT_CWD) ? sizeof(struct sys_spawn_ext_cwd) : 0u) +
            ((req.ext_flags & SPAWN_EXT_THREADS) ? sizeof(struct sys_spawn_ext_threads) : 0u) +
            ((req.ext_flags & SPAWN_EXT_ENV) ? sizeof(struct sys_spawn_ext_env) : 0u);
        if (!sys_validate_user_buf(tail_va, sizeof(acct_ext)))
            return -(s64)T_E_FAULT;
        if (uaccess_copy_in(&acct_ext, tail_va, sizeof(acct_ext)) != 0)
            return -(s64)T_E_FAULT;
        if (acct_ext.account_flags != 0)               return -1;   // the unknown-bits rule
    }

    // SPAWN_EXT_ROOT: likewise.
    struct sys_spawn_ext_root root_ext = { 0 };
    const bool root_set = (req.ext_flags & SPAWN_EXT_ROOT) != 0;
    if (root_set) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args) +
            ((req.ext_flags & SPAWN_EXT_CWD) ? sizeof(struct sys_spawn_ext_cwd) : 0u) +
            ((req.ext_flags & SPAWN_EXT_THREADS) ? sizeof(struct sys_spawn_ext_threads) : 0u) +
            ((req.ext_flags & SPAWN_EXT_ENV) ? sizeof(struct sys_spawn_ext_env) : 0u) +
            (acct_set ? sizeof(struct sys_spawn_ext_account) : 0u);
        if (!sys_validate_user_buf(tail_va, sizeof(root_ext)))
            return -(s64)T_E_FAULT;
        if (uaccess_copy_in(&root_ext, tail_va, sizeof(root_ext)) != 0)
            return -(s64)T_E_FAULT;
        if (root_ext.root_flags & ~SPAWN_ROOT_FLAGS_ALL) return -1; // the unknown-bits rule
        if ((root_ext.root_flags & SPAWN_ROOT_NONE) && root_ext.root_fd != 0)
            return -(s64)T_E_INVAL;
    }

    // SPAWN_EXT_JOB: likewise.
    struct sys_spawn_ext_job job_ext = { 0 };
    const bool job_set = (req.ext_flags & SPAWN_EXT_JOB) != 0;
    if (job_set) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args) +
            ((req.ext_flags & SPAWN_EXT_CWD) ? sizeof(struct sys_spawn_ext_cwd) : 0u) +
            ((req.ext_flags & SPAWN_EXT_THREADS) ? sizeof(struct sys_spawn_ext_threads) : 0u) +
            ((req.ext_flags & SPAWN_EXT_ENV) ? sizeof(struct sys_spawn_ext_env) : 0u) +
            (acct_set ? sizeof(struct sys_spawn_ext_account) : 0u) +
            (root_set ? sizeof(struct sys_spawn_ext_root) : 0u);
        if (!sys_validate_user_buf(tail_va, sizeof(job_ext)))
            return -(s64)T_E_FAULT;
        if (uaccess_copy_in(&job_ext, tail_va, sizeof(job_ext)) != 0)
            return -(s64)T_E_FAULT;
        if (job_ext.job_flags & ~SPAWN_JOB_FLAGS_ALL) return -1;    // the unknown-bits rule
        if (job_ext.job_reserved != 0)                 return -1;
        if ((s32)job_ext.pgid < 0)                     return -(s64)T_E_INVAL;
        if (!(job_ext.job_flags & SPAWN_JOB_FOREGROUND) && job_ext.tty_fd != 0)
            return -(s64)T_E_INVAL;
    }

    // SPAWN_EXT_CWD: the tail directly after the record, read only when the
    // record announces it -- a caller that does not set the bit is never read
    // past its 104 bytes. Copied off the frame, which already carries the
    // allowance bundle; the path is resolved in the entry.
    struct call_copy cwd = { 0 }, env = { 0 }, argv = { 0 };
    u32 cwd_len = 0;
    s64 rc = 0;
    if (req.ext_flags & SPAWN_EXT_CWD) {
        u64 tail_va = req_va + sizeof(struct sys_spawn_args);
        if (!sys_validate_user_buf(tail_va, sizeof(struct sys_spawn_ext_cwd)))
            return -(s64)T_E_FAULT;
        struct sys_spawn_ext_cwd ext;
        u8 *edst = (u8 *)&ext;
        for (u64 i = 0; i < sizeof(ext); i++) {
            u8 b = 0;
            if (uaccess_load_u8(tail_va + i, &b) != 0) return -(s64)T_E_FAULT;
            edst[i] = b;
        }
        if (ext.cwd_flags != 0)                        return -1;   // the unknown-bits rule
        if (ext.cwd_len == 0 || ext.cwd_len > SYS_OPEN_PATH_MAX) return -(s64)T_E_INVAL;
        if (!sys_validate_user_buf(ext.cwd_va, ext.cwd_len)) return -(s64)T_E_FAULT;
        rc = call_copy_in(p, &cwd, ext.cwd_va, ext.cwd_len, 1u);
        if (rc != 0)                                   return rc;
        cwd.at[ext.cwd_len] = '\0';
        cwd_len = ext.cwd_len;
    }

    // The environment records, copied once into kernel memory (bounded above by
    // SYS_SPAWN_ENV_DATA_MAX).
    if (env_set && env_ext.env_len > 0)
        rc = call_copy_in(p, &env, env_ext.env_va, env_ext.env_len, 0u);

    // validate_req bounded argv_data_len. The body copies it again for the child,
    // before it returns.
    if (rc == 0 && req.argv_data_len > 0 &&
        call_copy_in(p, &argv, req.argv_data_va, req.argv_data_len, 0u) != 0)
        rc = -1;
    struct Handle acct_hh;
    struct MemoryAccount *account = NULL;
    if (rc == 0 && acct_set) {
        if (handle_get(p, sys_hidx_arg(acct_ext.account_h), &acct_hh) != 0) {
            rc = -(s64)T_E_BADF;
        } else if (acct_hh.kind != KOBJ_ACCOUNT) {
            handle_put(&acct_hh);
            rc = -(s64)T_E_BADF;
        } else if (acct_ext.incarnation == 0u) {
            // 0 is the self selector's word, and a tail names a handle.
            handle_put(&acct_hh);
            rc = -(s64)T_E_INVAL;
        } else if (((struct MemoryAccount *)acct_hh.obj)->incarnation != acct_ext.incarnation) {
            // Section 4's rule as sys_account_op applies it: a number closed and reused
            // cannot steer a child at an account the caller did not mean (vote 76: ESTALE).
            handle_put(&acct_hh);
            rc = -(s64)T_E_STALE;
        } else {
            account = (struct MemoryAccount *)acct_hh.obj;
        }
    }
    struct Spoor *root = NULL;
    if (rc == 0 && root_set && !(root_ext.root_flags & SPAWN_ROOT_NONE)) {
        struct Spoor *dir = sys_lookup_spoor(p, sys_hidx_arg(root_ext.root_fd), RIGHT_READ);
        if (!dir)                              rc = -(s64)T_E_BADF;
        else if (!(dir->qid.type & QTDIR)) {   // asked first: a pipe has no walk to fail with it
            rc = -(s64)T_E_NOTDIR;
            spoor_clunk(dir);
        } else {
            // The child walks from its root, and a 9P server lets nobody walk from an
            // open file: the root is the same directory, not opened. No lookup: that
            // would ask the spawner for search permission, and cross a mount on it.
            int why = 0;
            root = stalk_unopened(dir, &why);
            if (!root)                             rc = -(s64)why;
            spoor_clunk(dir);
        }
    }
    // The terminal, as sys_tty_fd_op_for_proc finds it. The Spoor is held across the spawn,
    // so the transport it names stays the one that is compared.
    struct proc_birth_job job = {
        .pgid = job_ext.pgid, .mint_if_gone = (job_ext.job_flags & SPAWN_JOB_MINT_IF_GONE) != 0,
    };
    struct Spoor *tty = NULL;
    if (rc == 0 && (job_ext.job_flags & SPAWN_JOB_FOREGROUND)) {
        tty = sys_lookup_spoor(p, sys_hidx_arg(job_ext.tty_fd), RIGHT_READ);
        struct SrvConn *cn = NULL;
        rc = tty ? (s64)pts_spoor_conn_qid(tty, &cn, &job.tty_qid) : -(s64)T_E_INVAL;
        job.tty = cn;
    }
    if (rc == 0) rc = (s64)sys_spawn_full_argv_env_for_proc(
        p, name, (size_t)req.name_len,
        argv.at, req.argv_data_len, req.argc,
        fds_kbuf, req.fd_count,
        (caps_t)req.cap_mask, req.perm_flags,
        set_identity, req.principal_id, req.primary_gid,
        supp_kbuf, supp_count,
        set_allowance ? &allow_kbuf : NULL,
        req.page_budget,                  // CL-5: 0 == inherit
        req.pheno_flags,                  // V-1b: 0 == inherit
        req.debug_flags,                  // 5f: 0 == not held
        cwd.at, cwd_len,                  // SPAWN_EXT_CWD: NULL == inherit
        req_threads,                      // SPAWN_EXT_THREADS: 0 == inherit
        env_set, env.at, env_ext.env_len, // SPAWN_EXT_ENV: false == inherit
        account,                          // SPAWN_EXT_ACCOUNT: NULL == the spawner's
        root_set, root,                   // SPAWN_EXT_ROOT: false == inherit
        job_set ? &job : NULL);           // SPAWN_EXT_JOB: NULL == inherit
    if (tty) spoor_clunk(tty);
    if (root) spoor_clunk(root);
    if (account) handle_put(&acct_hh);
    call_copy_drop(p, &argv);
    call_copy_drop(p, &env);
    call_copy_drop(p, &cwd);
    return rc;
}

static s64 sys_spawn_with_fds_handler(u64 name_va, u64 name_len_raw,
                                      u64 fd_list_va, u64 fd_count_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    if (name_len_raw == 0 || name_len_raw > SYS_SPAWN_NAME_MAX) return -1;
    if (!sys_validate_user_buf(name_va, name_len_raw)) return -1;
    if (fd_count_raw > SYS_SPAWN_MAX_FDS)               return -1;

    char name[SYS_SPAWN_NAME_MAX + 1];
    for (u64 i = 0; i < name_len_raw; i++) {
        u8 b = 0;
        if (uaccess_load_u8(name_va + i, &b) != 0)     return -1;
        if (b == 0)                                    return -1;
        name[i] = (char)b;
    }
    name[name_len_raw] = '\0';

    u32 fds_kbuf[SYS_SPAWN_MAX_FDS] = { 0 };
    if (fd_count_raw > 0) {
        u64 list_bytes = fd_count_raw * sizeof(u32);
        if (!sys_validate_user_buf(fd_list_va, list_bytes)) return -1;
        for (u64 i = 0; i < fd_count_raw; i++) {
            u32 v = 0;
            for (u64 b = 0; b < sizeof(u32); b++) {
                u8 byte = 0;
                if (uaccess_load_u8(fd_list_va + i * sizeof(u32) + b, &byte) != 0)
                    return -1;
                v |= (u32)byte << (b * 8);
            }
            fds_kbuf[i] = v;
        }
    }

    return (s64)sys_spawn_with_fds_for_proc(p, name, (size_t)name_len_raw,
                                            fds_kbuf, (u32)fd_count_raw);
}

// =============================================================================
// SYS_EXECVE — replace this Proc's program image in place (LINEAGE L-2,
// docs/LINEAGE.md section 5.2, invariant I-44).
// =============================================================================
//
// THE ORDERING IS THE DESIGN. Everything that can fail happens BEFORE anything
// the caller can observe changes:
//
//   1. copy the arguments in            -- from the OLD address space, which is
//                                          still the live one
//   2. resolve the program              -- I-28, in the caller's Territory
//   3. build a DETACHED address space   -- ELF parse, segment maps, stack, auxv
//   4. [commit]  swap + activate        -- infallible
//   5. rewrite the trapframe            -- the syscall's own eret starts it
//
// Step 3 is why exec_load_into exists. Building into a detached target rather
// than into the caller's own address space means a malformed ELF or an OOM
// leaves NOTHING to undo: the caller returns -errno with its image intact,
// which is what POSIX requires and what makes a failed exec debuggable. Linux
// reaches the same place from the other side (bprm->mm), having learned it the
// hard way -- its point of no return sits mid-exec and a failure past it kills
// the process.
//
// The multi-thread refusal at step 0 is documented at SYS_EXECVE in syscall.h.
//
// SPLIT AT THE ARGUMENT SHAPE (LINEAGE L-6a). Everything from step 2 down is
// the exec ITSELF and lives in sys_execve_core, which takes its arguments
// already in KERNEL memory. Two front ends produce that memory from two
// different user-side shapes:
//
//   sys_execve_handler  the native ABI -- (path_va, path_len, blob_va, ...),
//                       already concatenated, copied out of user memory here.
//   viv_execve          the Linux ABI -- a `char *const argv[]`, which must be
//                       WALKED and repacked into the blob. It has no user VA to
//                       hand over, which is precisely why the core cannot keep
//                       doing its own uaccess.
//
// This is the V-8 `sys_fstat_for_proc` discipline: one implementation of the
// decision, two front ends for the argument shape. The alternative -- a second
// execve body in the phenotype -- would be two implementations of the most
// consequential ordering in the file.
//
// The blob's PACKING CONTRACT is validated in the core rather than in the
// front ends, and that placement is load-bearing: exec_build_init_stack
// EXTINCTS on a NUL count that disagrees with argc, so a mis-built blob from a
// front end must be caught as -EINVAL before it reaches the loader. Validating
// it once, below both builders, means a bug in either is a clean error rather
// than a dead kernel.

// Exec's claim, or the drop of the new image it built (`nas` and the opened
// `exe`, both the caller's own references) when the claim is refused or
// abandoned. 0 holds the claim; -EAGAIN has dropped both.
static s64 exec_claim_or_drop(struct Proc *p, struct AddrSpace *nas, struct Spoor *exe) {
    if (proc_exec_claim(p) == 0) return 0;
    addrspace_unref(nas);
    spoor_clunk(exe);
    return -(s64)T_E_AGAIN;
}

#ifdef KERNEL_TESTS
// Test hook: the claim and its drop, called from a kernel-entry thread of the
// Proc under test.
s64 exec_claim_or_drop_for_test(struct Proc *p, struct AddrSpace *nas, struct Spoor *exe) {
    return exec_claim_or_drop(p, nas, exe);
}

int (*volatile g_exec_build_for_test)(struct Proc *p);
#endif

static s64 sys_execve_core(struct exception_context *ctx,
                           const char *path, u64 path_len,
                           const char *argv_kbuf, u64 argv_data_len, u64 argc,
                           const char *env_kbuf, u64 env_data_len, u64 envc) {
    struct Thread *t = current_thread();
    if (!t)                                            return -(s64)T_E_INVAL;
    struct Proc *p = t->proc;
    if (!p || !p->as)                                  return -(s64)T_E_INVAL;

    if (path_len == 0 || path_len > SYS_OPEN_PATH_MAX) return -(s64)T_E_INVAL;
    if (argv_data_len > SYS_SPAWN_ARGV_DATA_MAX)       return -(s64)T_E_INVAL;
    if (argc > SYS_SPAWN_ARGV_MAX)                     return -(s64)T_E_INVAL;
    // The environment's own bounds answer T_E_2BIG, not T_E_INVAL, because a
    // caller acts on the difference: E2BIG says the request was well-formed and
    // too large, so splitting it will work. The argv bounds directly above
    // still answer EINVAL -- that is a LANDED native ABI (L-2a) whose error
    // code is its own deliberate decision, reserved to the #142 errno rollout
    // rather than changed as a side effect of adding envp. The asymmetry is
    // tracked, not accidental (docs/ERRORS.md says so at the T_E_2BIG row).
    if (env_data_len > EXEC_ENV_DATA_MAX)              return -(s64)T_E_2BIG;
    if (envc > EXEC_ENV_MAX)                           return -(s64)T_E_2BIG;
    // argc and argv_data_len are zero together or non-zero together: a count
    // with no bytes has nothing to point at, and bytes with no count would be
    // silently dropped rather than rejected. Same for the environment.
    if ((argc == 0) != (argv_data_len == 0))           return -(s64)T_E_INVAL;
    if ((envc == 0) != (env_data_len == 0))            return -(s64)T_E_INVAL;

    // The packing contract exec_build_init_stack relies on: exactly `argc`
    // NUL-terminated strings, the last byte a NUL. Validated for BOTH vectors
    // here, below every front end, because the builder EXTINCTS on a count that
    // disagrees -- so a mis-packed block from a front end must become a clean
    // -EINVAL before it reaches the loader, not a dead kernel.
    if (argv_data_len) {
        if (!argv_kbuf)                                return -(s64)T_E_INVAL;
        if (argv_kbuf[argv_data_len - 1] != '\0')      return -(s64)T_E_INVAL;
        u64 nuls = 0;
        for (u64 i = 0; i < argv_data_len; i++)
            if (argv_kbuf[i] == '\0') nuls++;
        if (nuls != argc)                              return -(s64)T_E_INVAL;
    }
    if (env_data_len) {
        if (!env_kbuf)                                 return -(s64)T_E_INVAL;
        if (env_kbuf[env_data_len - 1] != '\0')        return -(s64)T_E_INVAL;
        u64 nuls = 0;
        for (u64 i = 0; i < env_data_len; i++)
            if (env_kbuf[i] == '\0') nuls++;
        if (nuls != envc)                              return -(s64)T_E_INVAL;
    }

    // 2. Resolve in the CALLER's namespace (I-28: contained at root_spoor,
    //    per-component X-search, OEXEC on the leaf) -- the same helper every
    //    SYS_SPAWN_* uses, so exec and spawn cannot diverge on what is
    //    executable. Pins the Spoor; we clunk it below on every path.
    size_t exe_size = 0;
    // Design D (VIVARIUM 13.10.4): execve RE-DECIDES the phenotype -- a new
    // image is a new ABI -- through the pheno-aware resolver, into a LOCAL.
    // p->phenotype is not touched here, nor by the load below: it is stored
    // exactly once, in proc_exec_replace's infallible commit region, so a
    // failed resolve or load returns the caller to its old image with its old
    // ABI intact (review F1 Leg B). The loader and the signal reset both take
    // the decided value as a parameter (Legs C and A).
    bool crossed_pheno = false;
    int exe_err = 0;
    struct Spoor *exe = exec_resolve_from_namespace_ex(p, path, (size_t)path_len,
                                                       &exe_size, &crossed_pheno, &exe_err);
    if (!exe) {
        // NOTE: argv_kbuf and env_kbuf are the CALLER's -- every front end frees
        // its own blobs on every path. The pre-L-6a body freed it here, when the
        // blob and the exec were the same function's; carrying those frees
        // across the split made it a double free, which is not a leak but a heap
        // corruption that surfaces in an unrelated allocation later. Do not
        // re-add them.
        return -(s64)exe_err;
    }

    // 3. Build the new image in a DETACHED address space. Nothing below this
    //    point until the commit touches `p`.
    // I-32 (A): exec builds a DETACHED space for the new image; cap it from
    // this Proc's authorization, the same source proc_alloc used. exec does
    // not change what the Proc is allowed, only what it is running. The cap is
    // each space's own and the load asks the file's server with the pages in
    // hand, so the Proc's threads build one at a time (proc_exec_turn_take).
    int turn = proc_exec_turn_take(p);
    if (turn != 0) {
        spoor_clunk(exe);
        return (s64)turn;
    }
    struct AddrSpace *nas = addrspace_alloc(p->page_budget);
    if (!nas) {
        proc_exec_turn_give(p);
        spoor_clunk(exe);
        return -(s64)T_E_NOMEM;
    }

    const u32 new_pheno = phenotype_decide(crossed_pheno,
                                           territory_root_pheno(p->territory));

    u64 entry = 0, sp = 0;
    int rc;
#ifdef KERNEL_TESTS
    if (g_exec_build_for_test) rc = g_exec_build_for_test(p);
    else
#endif
    rc = exec_load_into(nas, proc_resource_exempt(p), p, exe, exe_size,
                        path, (u32)path_len,
                        argv_kbuf, (u32)argv_data_len, (u32)argc,
                        env_kbuf, (u32)env_data_len, (u32)envc,
                        &entry, &sp);
    if (rc != 0) {
        // The target may be partially populated; we own its teardown, and are
        // its only reference (nothing has been published), so this unref is the
        // last one and drains whatever got mapped. The caller's own address
        // space was never touched, which is the whole point of building
        // detached. Its pages go before the turn does.
        addrspace_unref(nas);
        proc_exec_turn_give(p);
        spoor_clunk(exe);
        // The loader says why. A shell reads ENOEXEC as "run it as a script", so
        // the loader answers it for the file alone, and a refused allocation or a
        // failed read travels as itself. -1 is an argument the checks above should
        // have refused, or a frame that would not build.
        return rc == -1 ? -(s64)T_E_INVAL : (s64)rc;
    }

    // 3b. Take the Proc (ARCH 7.3.3, LINEAGE L-2b): every other thread dies, and
    //    this returns once the caller is the only live one. Only now -- after
    //    the last thing that can fail -- because a refused or abandoned claim
    //    means this thread is dying too: the error never reaches EL0, and
    //    nothing of the old image has been touched.
    s64 cr = exec_claim_or_drop(p, nas, exe);
    if (cr != 0) {
        proc_exec_turn_give(p);
        return cr;
    }

    // 4. COMMIT. Infallible from here -- there is no path back to the caller's
    //    old image, and none is needed.
    proc_exec_replace(p, nas, new_pheno);
    proc_exec_turn_give(p);      // nobody waits for it: the claim left one thread

    // The Proc-side stamps the spawn path applies inside exec_setup_from_spoor.
    // They land HERE instead, after the commit, for the reason exec_load_into's
    // header gives: a name or /proc/<pid>/exe stamped before a load that then
    // failed would leave a live Proc advertising a program it is not running.
    if (exe->path)
        proc_set_name(p, exe->path->s, (size_t)exe->path->len);
    proc_set_exe_path(p, exe->path);

    spoor_clunk(exe);

    // 6b: drop the socktab entry of every close-on-exec socket BEFORE
    // handle_close_on_exec frees its fd. Otherwise the freed number carries a
    // stale (proto, n) row into the new image, whose first fd-creating call is
    // handed that number and then misroutes through the stale connection
    // (connect dials the right ctl but opens a dead /net/<proto>/<n>/data; poll
    // opens a stale ready file). Runs in execve's sole-live-thread window
    // (proc_exec_claim, re-checked in proc_exec_replace), so it needs no lock,
    // exactly like the handle_close_on_exec below. NULL-safe (native = no tab).
    viv_socktab_drop_cloexec(p);

    // #151: consume the close-on-exec flags. AFTER the commit, for two reasons
    // pulling the same way: a failed exec must leave the process unchanged, so
    // nothing that closes the caller's fds may run before the last thing that
    // can fail; and these closes SLEEP (a Spoor's Dev close hook sends a 9P
    // Tclunk), which the spoor_clunk directly above already establishes as legal
    // at this point. Linux places do_close_on_exec() after its own point of no
    // return for the first reason.
    //
    // BEFORE the trapframe rewrite below, so no instruction of the new image can
    // observe an fd that was supposed to be gone.
    (void)handle_close_on_exec(p);

    // 5. Rewrite the trapframe so this syscall's own eret enters the new image.
    //    KERNEL_EXIT (vectors.S) restores elr_el1 / sp_el0 / spsr_el1 from these
    //    fields, so setting them here IS the transition -- no separate
    //    userland_enter, and no window where the new address space is live but
    //    the PC still points into the old one.
    //
    //    Every GPR is zeroed to match userland_enter's contract (a fresh image
    //    must not inherit register contents, and x0 in particular would
    //    otherwise be read as this syscall's return value). SPSR 0 == EL0t with
    //    DAIF clear, identical to what userland_enter installs.
    for (int i = 0; i < 31; i++) ctx->regs[i] = 0;
    ctx->sp   = sp;
    ctx->elr  = entry;
    ctx->spsr = 0;
    return 0;   // ignored -- regs[0] was just zeroed on purpose
}

// The NATIVE front end: (path_va, path_len, argv_data_va, argv_data_len, argc),
// where the blob is already concatenated in user memory. Its whole job is
// step 1 of the ordering above -- get both arguments into kernel memory before
// the swap, because after it those user VAs mean something else entirely.
//
// IT PRESERVES THE ENVIRONMENT (#140), and that is what its ABI means rather
// than a shortcut: SYS_EXECVE takes no envp argument, so the request is
// execv/execvp's -- "run this program, keep my environment" -- which POSIX
// spells as passing the caller's own `environ`. The projection is staged HERE,
// before the commit, so a failure past this point cannot have disturbed the
// caller's /env; the frame gets a snapshot and the Env itself is untouched.
//
// A caller that wants to REPLACE the environment writes /env first (its own,
// or the child's after a fork) and then execs. There is no envp argument to
// add without changing a landed ABI, and none is needed: /env is the channel.
static s64 sys_execve_handler(struct exception_context *ctx) {
    u64 path_va       = ctx->regs[0];
    u64 path_len      = ctx->regs[1];
    u64 argv_data_va  = ctx->regs[2];
    u64 argv_data_len = ctx->regs[3];
    u64 argc          = ctx->regs[4];

    // Bounds the COPY depends on. The core re-checks these against its own
    // contract; here they gate how much user memory we are about to touch.
    if (path_len == 0 || path_len > SYS_OPEN_PATH_MAX) return -(s64)T_E_INVAL;
    if (argv_data_len > SYS_SPAWN_ARGV_DATA_MAX)       return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(path_va, path_len))     return -(s64)T_E_FAULT;
    if (argv_data_len &&
        !sys_validate_user_buf(argv_data_va, argv_data_len))
        return -(s64)T_E_FAULT;

    // Neither goes on the stack: argv can be 64 KiB, and below the path lies the deepest
    // chain of the kernel, two resolutions with a 9P client under them.
    struct Thread *t = current_thread();
    struct Proc *p   = t ? t->proc : NULL;
    struct call_copy path = { 0 }, argv = { 0 };
    s64 cr = call_copy_in(p, &path, path_va, path_len, 1u);
    if (cr != 0)                                       return cr;
    path.at[path_len] = '\0';
    for (u64 i = 0; cr == 0 && i < path_len; i++) if (path.at[i] == '\0') cr = -(s64)T_E_INVAL;
    if (cr == 0 && argv_data_len) cr = call_copy_in(p, &argv, argv_data_va, argv_data_len, 0u);
    if (cr != 0)                      { call_copy_drop(p, &path); return cr; }

    // Stage the caller's own environment for the new image's frame, before the
    // core's commit: the core takes its arguments already in kernel memory.
    char *env_kbuf = NULL;
    u32 env_len = 0, envc = 0;
    int es = exec_stage_env(p, &env_kbuf, &env_len, &envc);
    if (es != 0) {
        call_copy_drop(p, &argv);
        call_copy_drop(p, &path);
        return (s64)es;                 // already a negative errno (-E2BIG/-ENOMEM)
    }

    s64 r = sys_execve_core(ctx, path.at, path_len, argv.at, argv_data_len, argc,
                            env_kbuf, env_len, envc);
    call_copy_drop(p, &path);
    call_copy_drop(p, &argv);               // on SUCCESS the strings are already copied
    proc_call_free(p, env_kbuf, env_len);   // into the new image's stack by exec_load_into
    return r;
}

// =============================================================================
// SYS_RFORK -- LINEAGE L-3b (docs/LINEAGE.md section 5.4, invariant I-44).
//
// The EL0 surface for rfork -- both shapes since L-5 (RFPROC|RFMEM is vfork,
// RFPROC alone is fork) -- and the tree's first syscall that returns twice. The
// ABI is documented at SYS_RFORK in syscall.h; what follows is why this handler
// is shaped the way it is.
//
// It takes `ctx` for the same reason sys_execve_handler does, but inverted:
// execve REWRITES the frame so its own eret starts a new image; this one COPIES
// the frame so a second Thread can eret onto it. Either way the frame is the
// subject of the call, not a means of returning from it -- so the dispatch must
// not blindly store a result into regs[0] (see syscall_dispatch).
//
// All argument validation happens HERE, before rfork_forked, so that a kernel
// test can reach every rejection with a synthetic ctx and no address space.
// =============================================================================

// The core, taking its three arguments EXPLICITLY rather than reading them out
// of the frame -- because the frame is not the only place they come from.
//
// LINEAGE L-3d: a Linux `clone` arrives with a DIFFERENT register layout (x0
// flags, x1 stack, x2 parent_tid, x3 tls, x4 child_tid -- CONFIG_CLONE_BACKWARDS)
// and, on the call that matters, with x2/x3/x4 holding GARBAGE that musl's
// `__clone` moved there from registers `posix_spawn` never set. So the phenotype
// shell must supply translated values, not hand this function the raw frame.
// Splitting the read from the work is what lets both callers share ONE
// implementation of the gate below -- the V-8 `sys_fstat_for_proc` discipline.
//
// `ctx` is still required: it is the frame the CHILD's copy is made from.
static s64 sys_rfork_core(struct exception_context *ctx, unsigned flags,
                          u64 child_sp, u64 child_tls) {
    if (!ctx) return -(s64)T_E_INVAL;

    struct Thread *t = current_thread();
    if (!t)      return -(s64)T_E_INVAL;

    // LINEAGE L-5: both shapes now. RFPROC alone used to be refused here because
    // it would have handed the child a fresh EMPTY address space and then resumed
    // it at its parent's PC -- an instruction fetch fault on the first cycle. COW
    // exists (L-4b), rfork_internal clones for this shape, and the refusal has
    // become the thing standing between the tree and fork().
    if (flags != (unsigned)RFPROC && flags != (unsigned)(RFPROC | RFMEM))
        return -(s64)T_E_INVAL;

    // The SP rules are RFMEM's, not the fork's, and separating them is the whole
    // of this hunk. Under RFMEM the two Procs write the same physical stack, so a
    // shared SP corrupts both frames on the first push -- child_sp is mandatory
    // and may not be the caller's own.
    if (flags & RFMEM) {
        if (child_sp == 0)                   return -(s64)T_E_INVAL;

        // The one overlap case worth catching: handing the child the caller's OWN
        // live SP. This is a footgun-catcher, not a safety property -- an SP that
        // overlaps the parent's stack WITHOUT being equal to it is equally fatal
        // and is not detectable here (the parent's stack has no recorded extent).
        // The caller owns non-overlap, exactly as it does for a pthread stack;
        // this check just refuses the mistake that is free to see.
        if (child_sp == ctx->sp)             return -(s64)T_E_INVAL;
    }

    // Well-formedness binds any SP actually supplied, under either shape: an
    // unaligned or kernel-range SP is a bad value however the child got it.
    if (child_sp != 0) {
        if ((child_sp & 15u) != 0)           return -(s64)T_E_INVAL;
        if (child_sp >= UACCESS_USER_VA_TOP) return -(s64)T_E_INVAL;
    }

    // "0 means inherit", for the SP now as well as the TLS below -- and for a
    // fork it is not a convenience but the definition. A plain fork() has no
    // second stack to name: the child runs on its OWN COW copy at the SAME VA,
    // which is exactly `ctx->sp`. Resolving it HERE, in the layer that has the
    // caller in scope, is what keeps fork_frame_init at two unconditional edits
    // instead of teaching that primitive a "0 means keep" case.
    //
    // Under RFMEM this line is unreachable (child_sp == 0 was refused above), so
    // it cannot quietly hand a vfork child its parent's live SP.
    if (child_sp == 0)
        child_sp = ctx->sp;

    // "0 means inherit" is resolved here because this is the layer that has the
    // caller in scope. The LIVE register is the only correct source: the
    // caller's saved Context holds its last switch-OUT value, which is stale
    // while it is running.
    if (child_tls == 0)
        __asm__ __volatile__("mrs %0, tpidr_el0" : "=r"(child_tls));

    struct fork_context fc = {
        .frame     = ctx,
        .child_sp  = child_sp,
        .child_tls = child_tls,
    };

    // I-43 (VIVARIUM.md): a Linux fork INHERITS the parent's capabilities, so
    // the PHENO_LINUX clone path forks with the FULL inheritable mask -- which
    // rfork_internal intersects with the parent's actually-held caps and then
    // strips the elevation-only bits, CARVED by the parent's legate scope
    // (IM-2): the child gets parent_caps minus elevation, plus exactly the
    // caps a PROPAGATING scope flows (I-2: <= parent, never grown; elevation
    // propagates only by that carve). The mask names CAP_ELEVATION_ONLY too
    // because the carve, not the mask, is what bounds the flow: with CAP_ALL
    // alone a Linux child of an imperium sub-shell would be LESS elevated than
    // a native child spawned with a full mask -- a phenotype conferring less
    // authority is as much an I-43 breach as one conferring more. Pre-IM-2 the
    // two masks were bit-identical after the unconditional strip. Without the
    // inheritance a shell-forked phenotype program (git, anything) loses every
    // cap the container was granted -- getrandom(2), for one, would fail in a
    // forked child that the entrypoint could call fine.
    // NATIVE fork keeps CAP_NONE (Thylacine's stronger fork-zeros-caps default):
    // a native program confers caps explicitly at spawn, never by inheritance.
    struct Proc *p = t->proc;
    int pid = (p && p->phenotype == PHENO_LINUX)
                  ? rfork_forked_with_caps(flags, &fc, CAP_ALL | CAP_ELEVATION_ONLY)
                  : rfork_forked(flags, &fc);
    if (pid < 0) return pid == -1 ? -(s64)T_E_AGAIN : (s64)pid;

    // Only the PARENT reaches here. The child never returns from this call at
    // all: it is a separate Thread whose first switch-in lands in
    // thread_user_trampoline and erets onto its own copy of `ctx` with
    // regs[0] == 0.
    return (s64)pid;
}

// The NATIVE reader: the SYS_RFORK ABI's register layout, and nothing else.
//
// Visible to the tests so the argument gate is reachable with a synthetic
// frame. Every rejection in the core lands ahead of rfork_forked,
// which is what makes that coverage possible from kproc.
VISIBLE_IF_KERNEL_TESTS
s64 sys_rfork_handler(struct exception_context *ctx) {
    if (!ctx) return -(s64)T_E_INVAL;
    // A flags word that does not fit is refused like an unknown flag.
    if (ctx->regs[0] > 0xffffffffull) return -(s64)T_E_INVAL;
    return sys_rfork_core(ctx, (unsigned)ctx->regs[0], ctx->regs[1],
                          ctx->regs[2]);
}

// Store an `int` to a user VA, per-byte with fault fixup, scrubbing what was
// already written if a byte faults mid-store. Returns 0, or -1 with the
// partial range zeroed.
//
// THE SCRUB IS THE POINT, and it is why this is a helper rather than two loops.
// A wait that reaps and THEN faults on the status write has destroyed the only
// record of the child's exit code -- the caller sees a failure and must not
// also be able to read a torn half-status and believe it. The zeroing is
// best-effort (a store of 0 can fault too); the contract is only that the
// caller was told the write failed, so the buffer is not to be trusted either
// way. F240 established this; L-6b gave it a second caller, which is when a
// hand-copied loop would have started to drift.
static int sys_store_user_int(u64 va, int value) {
    const u8 *bytes = (const u8 *)&value;       // AArch64 is LE; `int` is 4 B
    for (u64 i = 0; i < sizeof(int); i++) {
        if (uaccess_store_u8(va + i, bytes[i]) != 0) {
            for (u64 j = 0; j < i; j++)
                (void)uaccess_store_u8(va + j, 0);
            return -1;
        }
    }
    return 0;
}

// =============================================================================
// SYS_WAIT_PID — reap one ZOMBIE child (P5-spawn-wait).
// =============================================================================
//
// ABI: x0 = status_out_va (0 to skip) → reaped_pid / -1.
//
// Thin wrapper over kernel/proc.c::wait_pid. The kernel side blocks if
// the caller has live but not-yet-zombie children, returns -1 if no
// children at all, and reaps + returns the PID on a successful wait.
//
// On success, writes the child's exit_status (sizeof(int) = 4 bytes)
// via per-byte uaccess_store_u8 if status_out_va is non-zero.

static s64 sys_wait_pid_handler(u64 want_pid_u, u64 flags_u, u64 status_out_va) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    s32 want_pid = 0;                       // -1 (any), a pid, 0/-N (pgrp)
    if (!sys_s32_arg(want_pid_u, &want_pid))           return -T_E_INVAL;
    // Reject unknown/garbage flag bits (the full x1, before narrowing) so the
    // flag space stays clean for future additions and a fat-fingered flags
    // value fails loudly rather than silently behaving as blocking. Matches
    // the unknown-bit-reject discipline of the spawn / wstat surfaces.
    // PTY-1e added WAIT_UNTRACED/WAIT_CONTINUED to the wait_pid_for core + the
    // pgrp selectors on want_pid; the accepted-flag mask MUST admit them or the
    // job-control stop/continue reports are unreachable from EL0 (PTY-4: the
    // shell's WAIT_UNTRACED fg wait returned a spurious -1 -- the whole
    // ^Z-detects-a-stop path was closed at this gate). gcpark-b's WAIT_PACKED
    // is admitted the same way.
    if (flags_u & ~(u64)(WAIT_WNOHANG | WAIT_UNTRACED | WAIT_CONTINUED |
                         WAIT_PACKED))
                                                       return -1;
    int flags    = (int)flags_u;

    // Validate the destination buffer up-front (skipping if NULL) so a
    // bad user-VA doesn't cause a reap-then-fault hazard.
    if (status_out_va != 0) {
        if (!sys_validate_user_buf(status_out_va, sizeof(int))) return -1;
    }

    int status = 0;
    int reaped = wait_pid_for(want_pid, flags, &status);
    if (reaped == WAIT_PID_NOTEINTR)                   return -(s64)T_E_INTR;
    if (reaped < 0)                                    return -1;
    if (reaped == 0)                                   return 0;  // WAIT_WNOHANG: no zombie ready

    // F240: a status write that faults AFTER the reap leaves the child gone
    // with no record of its exit code, so the partial range is scrubbed --
    // see sys_store_user_int.
    if (status_out_va != 0 && sys_store_user_int(status_out_va, status) != 0)
        return -1;

    return (s64)reaped;
}

// =============================================================================
// SYS_SRV_ACCEPT — accept a kernel-minted /srv connection (P5-corvus-srv).
// =============================================================================
//
// The poster of a /srv service blocks here until a client opens the
// service, then receives the server endpoint of one fresh kernel-minted
// connection as a KObj_Spoor handle (CORVUS-DESIGN.md §6.2; spec contract
// specs/corvus.tla::SrvAccept — corvus accepts only a connection the
// kernel already bound). The connection transport is kernel-created and
// kernel-owned throughout (invariant C-23).
//
// Returns the connection handle (hidx ≥ 0) on success, -T_E_INTR when a caught note
// ended the wait, -T_E_AGAIN when the listener does not wait (SYS_SET_NONBLOCK) and no
// client stands there, -1 on any other failure.
VISIBLE_IF_KERNEL_TESTS
int sys_srv_accept_for_proc(struct Proc *p, hidx_t service_h) {
    if (!p) return -1;

    // Resolve the service handle: a KObj_Srv handle the caller holds whose
    // obj is a service registry entry. The first u64 discriminates a
    // service object (SRV_SERVICE_MAGIC) from a connection object
    // (SRV_CONN_MAGIC) — accept requires a service.
    // The service is an entry of its registry, and the snapshot holds the registry: it
    // goes back only when the wait below is over, as poll's does. (The poster's own
    // membership holds it as well, up to its last thread's exit.)
    struct Handle hh;
    struct SrvService *svc = listener_of_handle(p, service_h, &hh);
    if (!svc)                                           return -1;
    if ((hh.rights & RIGHT_READ) != RIGHT_READ) {
        handle_put(&hh);
        return -1;
    }

    // Poster gate: only the Proc currently posting this service may accept
    // its connections. Holding the service handle is already evidence; the
    // stripes match additionally rejects a stale handle into a service
    // that was tombstoned and rebound by a different poster.
    // (A caller without stripes is nobody's poster, and is refused there.)
    //
    // Block until a connection is on the backlog. NULL means the service
    // stopped being LIVE while we blocked (the poster exited / a test
    // reset the registry) — fail closed. Or a caught note ended the wait with
    // nothing taken (ARCH 8.8.3), or the listener does not wait.
    bool noted = false, empty = false;
    struct SrvConn *cn = srv_accept_interruptible(svc, proc_stripes(p), &noted, &empty);
    handle_put(&hh);
    if (noted) return -(int)T_E_INTR;
    if (empty) return -(int)T_E_AGAIN;
    if (!cn) return -1;

    // Wrap the accepted SrvConn in a devsrv connection Spoor — corvus's
    // server endpoint. The SrvConn reference held by the backlog passes
    // to the Spoor.
    struct Spoor *conn_spoor = devsrv_make_conn_spoor(cn);
    if (!conn_spoor) {
        // Could not build the endpoint: tear the connection down so the
        // client wakes with EOF rather than waiting on a server it will
        // never reach, then drop the (now sole) backlog reference.
        srvconn_teardown(cn);
        srvconn_unref(cn);
        return -1;
    }

    // Install the server endpoint as a KObj_Spoor handle. handle_alloc
    // takes ownership of conn_spoor's reference (from spoor_alloc inside
    // devsrv_make_conn_spoor); close runs spoor_clunk → devsrv_close →
    // srvconn_unref.
    hidx_t ch = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE,
                             conn_spoor);
    if (ch < 0) {
        spoor_clunk(conn_spoor);   // → devsrv_close → srvconn_unref
        return (int)ch;
    }
    return (int)ch;
}

static s64 sys_srv_accept_handler(u64 service_h_raw) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;
    return (s64)sys_srv_accept_for_proc(p, sys_hidx_arg(service_h_raw));
}

// =============================================================================
// SYS_SRV_PEER — read a /srv connection's kernel-stamped peer identity.
// =============================================================================
//
// corvus calls SYS_SRV_PEER per request to learn who is on the other end
// of a connection (CORVUS-DESIGN.md §6.3; invariant C-22). The peer
// identity is stamped by the kernel — never supplied by the client,
// never cached on corvus's fid state. Spec contract specs/corvus.tla:
// SrvPeerOp resolves the peer FRESH every op; ConnOpPeerWasLive — a dead
// peer fail-closes.
//
// Returns 0 on success (*out filled), -1 on failure.
VISIBLE_IF_KERNEL_TESTS
int sys_srv_peer_for_proc(struct Proc *p, hidx_t conn_h,
                          struct srv_peer_info *out) {
    if (!p || !out) return -1;

    // Resolve the connection handle: a KObj_Spoor endpoint the caller
    // holds (SYS_SRV_ACCEPT minted it). RIGHT_READ is defense-in-depth —
    // the accept installs READ|WRITE on the endpoint.
    // #844: sp is REF-HELD (borrow); its last use is the CSRVCLIENT flag check
    // below, after which cn (kernel-owned, value-captured identity) carries the
    // rest. spoor_clunk on every exit through there, then once after.
    struct Spoor *sp = sys_lookup_spoor(p, conn_h, RIGHT_READ);
    if (!sp) return -1;

    // The Spoor must be a devsrv connection Spoor; devsrv_conn_of returns
    // NULL for a pipe / dev9p / devsrv-root / devsrv-service Spoor.
    struct SrvConn *cn = devsrv_conn_of(sp);
    if (!cn) { spoor_clunk(sp); return -1; }

    // SO_PEERCRED is an ACCEPT-side (server) query -- "who connected to me?".
    // stalk-3c open=connect made the CLIENT endpoint a devsrv conn Spoor too
    // (CSRVCLIENT), so devsrv_conn_of now resolves it; but the SrvConn stamps
    // the CONNECTOR as the peer, so a client-side query would mis-report the
    // caller's OWN identity (and in a same-Proc client+server the poster gate
    // below cannot tell them apart). Reject the client endpoint: SYS_SRV_PEER
    // is server-side only at v1.0 (pouch getsockopt(SO_PEERCRED) -> ENOTSOCK).
    if (sp->flag & CSRVCLIENT) { spoor_clunk(sp); return -1; }

    // #844 audit F2: capture EVERY cn-derived value while the borrow (sp) still
    // pins cn (cn = sp->aux is raw, NOT independently refcounted), THEN drop the
    // borrow. Reading cn after spoor_clunk(sp) would be a UAF if a sibling
    // closed the server fd in between (sp's table ref -> devsrv_close ->
    // srvconn_unref -> cn freed). All three are value-captured-at-mint fields,
    // so this is a pure hoist -- no semantic change.
    u64  server_stripes = srvconn_server_stripes(cn);
    u64  peer_stripes   = srvconn_peer_stripes(cn);
    bool peer_console   = srvconn_peer_console(cn);
    spoor_clunk(sp);

    // Poster gate (CORVUS-DESIGN §6.3): only the service's poster may query a
    // connection's peer. The SrvConn captured the poster's stripes by value at
    // mint; the caller's stripes must match.
    u64 caller = proc_stripes(p);
    if (caller == 0)                            return -1;
    if (server_stripes != caller)               return -1;

    // Live caps + identity + the dead-Proc guard: re-find the peer by
    // stripes under the process-table lock. A peer that exited / is a
    // zombie / was reaped has no ALIVE Proc carrying its stripes — `caps`
    // + `alive` + identity all fail-close (never a stale snapshot).
    // A-1a: one walk snapshots caps + principal_id + primary_gid.
    caps_t peer_caps      = 0;
    u32    peer_principal = PRINCIPAL_NONE;
    u32    peer_gid       = GID_NONE;
    bool   peer_renderer  = false;
    int    peer_pid       = 0;
    bool   peer_owner     = false;
    bool   peer_alive = proc_peer_snapshot_by_stripes(peer_stripes, &peer_caps,
                                                      &peer_principal, &peer_gid,
                                                      &peer_renderer, &peer_pid,
                                                      &peer_owner);

    out->stripes      = peer_stripes;
    out->caps         = peer_alive ? (u64)peer_caps : 0u;
    out->console      = peer_console ? 1u : 0u;
    out->alive        = peer_alive ? 1u : 0u;
    // A-1a: identity resolved fresh per query; a dead peer fail-closes to
    // NONE (the SrvConn captures only stripes + console immutably).
    out->principal_id = peer_alive ? peer_principal : PRINCIPAL_NONE;
    out->primary_gid  = peer_alive ? peer_gid       : GID_NONE;
    // cfg-3 + N-3a-3: the renderer-role and console-owner stamps ride the same
    // alive-gated walk as caps — a dead/reaped peer fail-closes the whole flags
    // word to 0 (never a stale grant). NOCTURNE.md 6.8 reads CONSOLE_OWNER for
    // the sink-authority "person at the keyboard" axis.
    out->flags        = (peer_alive && peer_renderer
                             ? SRV_PEER_FLAG_CONSOLE_RENDERER : 0u)
                      | (peer_alive && peer_owner
                             ? SRV_PEER_FLAG_CONSOLE_OWNER : 0u);
    // V-4a-0b: the peer's pid, same alive gate as caps/identity -- a dead peer
    // reports 0, never a pid a REUSED table entry now owns.
    out->pid          = peer_alive ? (u32)peer_pid : 0u;
    return 0;
}

// The native twin of the phenotype's fcntl(F_SETFL, O_NONBLOCK): one helper
// owns whose flag it is and the flag word's lock-domain rules, so both front doors
// share them.
static s64 sys_set_nonblock_handler(u64 fd, u64 on) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || fd >= HANDLE_NUMBER_MAX || on > 1) return -T_E_INVAL;
    return handle_set_nonblock(t->proc, (hidx_t)fd, on != 0) == 0 ? 0 : -T_E_BADF;
}

// Visible to the tests so they drive every gate with a synthetic Proc (the
// sys_weft_share_for_proc shape). Both identity gates run BEFORE the claim:
// the claim consumes the share, so a stranger must never reach it. No
// capability, a buffer over the DMA allowance and a revoke that wins the race
// to the commit answer -T_E_ACCES, as does a caller that is not the seat
// service; a handle that is not the service's connection answers -T_E_BADF;
// a share that is unregistered, dead or another peer's answers -T_E_NOENT and
// never says which; a share of an inadmissible kind answers -T_E_INVAL.
VISIBLE_IF_KERNEL_TESTS
s64 sys_seat_import_for_proc(struct Proc *p, u64 conn, u64 share_id) {
    if (!p) return -T_E_INVAL;
    if (!proc_is_seat_service(p)) return -T_E_ACCES;
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0) return -T_E_ACCES;
    if (conn >= HANDLE_NUMBER_MAX) return -T_E_BADF;
    struct srv_peer_info peer;
    if (sys_srv_peer_for_proc(p, (hidx_t)conn, &peer) != 0) return -T_E_BADF;
    // A dead peer's share answers as an unregistered one would.
    if (!peer.alive) return -T_E_NOENT;
    struct retain_claim sharer;
    struct Burrow *v = weft_share_claim_from(share_id, peer.stripes, &sharer);
    if (!v) return -T_E_NOENT;
    // Never import device MMIO, queues, ANON, hostmem or trusted private DMA.
    // Only the kernel's two explicitly share-admissible pixel/BO kinds qualify.
    struct KObj_DMA *dma = v->type == BURROW_TYPE_DMA ? v->kobj_dma : NULL;
    s64 fd;
    if (!dma || (!dma->weave && !dma->gpu_bo)) {
        fd = -T_E_INVAL;
    } else if (!allowance_permits(p, HW_RES_DMA, dma->size, 0)) {
        fd = -T_E_ACCES;
    } else {
        kobj_dma_ref(dma);
        fd = allowance_handle_alloc(p, KOBJ_DMA, RIGHT_READ | RIGHT_WRITE | RIGHT_MAP, dma);
        if (fd < 0) kobj_dma_unref(dma);
    }
    // The handle has its claim, or there is none: either way the sharer's ends here, after
    // the reference that it stood for.
    burrow_unref(v);
    retain_settle(&sharer);
    return fd;
}

static s64 sys_seat_import_handler(u64 conn, u64 share_id) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -T_E_INVAL;
    return sys_seat_import_for_proc(t->proc, conn, share_id);
}

static s64 sys_srv_peer_handler(u64 conn_h_raw, u64 out_va) {
    struct Thread *t = current_thread();
    if (!t)                                            return -1;
    struct Proc *p = t->proc;
    if (!p)                                            return -1;

    // The result crosses to a user-VA buffer; validate the range before
    // the per-byte store (uaccess_store_u8 does not range-check).
    if (!sys_validate_user_buf(out_va, sizeof(struct srv_peer_info)))
        return -1;

    struct srv_peer_info info = {0};
    if (sys_srv_peer_for_proc(p, sys_hidx_arg(conn_h_raw), &info) != 0)
        return -1;

    // Store the struct per-byte with fault fixup (the sys_wait_pid_handler
    // pattern). On a partial-write fault, scrub the bytes already written
    // so userspace can never read a torn peer identity, then fail.
    const u8 *bytes = (const u8 *)&info;
    for (u64 i = 0; i < sizeof(info); i++) {
        if (uaccess_store_u8(out_va + i, bytes[i]) != 0) {
            for (u64 j = 0; j < i; j++)
                (void)uaccess_store_u8(out_va + j, 0);
            return -1;
        }
    }
    return 0;
}

// The connection behind the caller's descriptor, with a reference, when the descriptor is that
// end of it. The client's is a byte connection it opened or any file of a 9P session over the
// connection; the server's is an accepted one, in the hands of the Proc that posted the
// service (SYS_SRV_PEER's gate). NULL and *err otherwise.
static struct SrvConn *conn_end_get(struct Proc *p, hidx_t h, bool server, s64 *err) {
    struct Handle hh;
    *err = -(s64)T_E_BADF;
    if (handle_get(p, h, &hh) != 0) return NULL;
    struct SrvConn *cn = NULL;
    if (hh.kind == KOBJ_SPOOR) {
        struct Spoor *sp = (struct Spoor *)hh.obj;
        struct p9_client *client = NULL;
        cn = devsrv_conn_of(sp);
        if (cn) {
            if (server == ((sp->flag & CSRVCLIENT) != 0)) cn = NULL;
        } else if (!server && dev9p_client_fid(sp, &client, NULL) == 0) {
            cn = p9_srvconn_transport_conn(client);
        }
    }
    u64 self = proc_stripes(p);
    if (cn && server && (self == 0u || srvconn_server_stripes(cn) != self)) {
        *err = -(s64)T_E_ACCES;
        cn = NULL;
    }
    if (cn) srvconn_ref(cn);
    handle_put(&hh);
    return cn;
}

// The caller's count of what it has set aside, made by its first voucher. A sibling's first
// may come at the same moment; both then count on the one that p names. It stays while any
// thread of p runs: p's last thread lets it go, at its exit or in an exec.
static struct voucher_maker *voucher_maker_of(struct Proc *p) {
    struct voucher_maker *m = __atomic_load_n(&p->voucher_maker, __ATOMIC_ACQUIRE);
    if (m) return m;
    struct voucher_maker *fresh = voucher_maker_new();
    if (!fresh) return NULL;
    if (__atomic_compare_exchange_n(&p->voucher_maker, &m, fresh, false, __ATOMIC_ACQ_REL,
                                    __ATOMIC_ACQUIRE))
        return fresh;
    voucher_maker_unref(fresh);
    return m;
}

// `id_va` is where the number goes in the caller's record, 0 for none. One that cannot be told
// ends its voucher, on the connection it was made on: the descriptor may name another by then.
static s64 voucher_create(struct Proc *p, struct MemoryAccount *a, hidx_t conn, u32 cls, u64 bytes,
                          u64 *id, u64 id_va) {
    // The one class a server can allocate from.
    if (cls != CLASS_ALLOC || bytes == 0u)             return -(s64)T_E_INVAL;
    s64 rc;
    struct SrvConn *cn = conn_end_get(p, conn, /*server=*/false, &rc);
    if (!cn) return rc;
    struct voucher_maker *m = voucher_maker_of(p);
    // What a program sets aside is kept from the others as what it holds is, so a program
    // that was confined is confined here too.
    u64 most = proc_resource_exempt(p) ? VOUCHER_EXEMPT
                                       : __atomic_load_n(&p->page_budget, __ATOMIC_RELAXED);
    rc = m ? voucher_make(&cn->vouchers, a, m, most, cls, kobj_dma_plan_pages(bytes), id)
           : -(s64)T_E_NOMEM;
    if (rc == 0 && id_va && uaccess_copy_out(id_va, id, sizeof(*id)) != 0) {
        (void)voucher_close(&cn->vouchers, *id, a);
        rc = -(s64)T_E_FAULT;
    }
    srvconn_unref(cn);
    return rc;
}

#ifdef KERNEL_TESTS
s64 sys_voucher_create_for_proc(struct Proc *p, struct MemoryAccount *a, hidx_t conn, u32 cls,
                                u64 bytes, u64 *id) {
    return voucher_create(p, a, conn, cls, bytes, id, 0);
}
#endif

VISIBLE_IF_KERNEL_TESTS
s64 sys_voucher_close_for_proc(struct Proc *p, struct MemoryAccount *a, hidx_t conn, u64 id) {
    s64 rc;
    struct SrvConn *cn = conn_end_get(p, conn, /*server=*/false, &rc);
    if (!cn) return rc;
    rc = voucher_close(&cn->vouchers, id, a);
    srvconn_unref(cn);
    return rc;
}

static s64 sys_voucher_op(struct Proc *p, struct MemoryAccount *a, u64 op, u64 rec_va) {
    struct account_voucher_rec r;
    const u64 body = __builtin_offsetof(struct account_voucher_rec, conn);
    if (uaccess_copy_in(&r.conn, rec_va + body, sizeof(r) - body) != 0) return -(s64)T_E_FAULT;
    if (op == VOUCHER_CLOSE) {
        if (r.cls != 0u || r.bytes != 0u)              return -(s64)T_E_INVAL;
        return sys_voucher_close_for_proc(p, a, r.conn, r.id);
    }
    return voucher_create(p, a, r.conn, r.cls, r.bytes, &r.id,
                          rec_va + __builtin_offsetof(struct account_voucher_rec, id));
}

static s64 fund_refuse(struct account_fund_rec *r, u32 reason, s64 rc) {
    r->out.reason = reason;
    return rc;
}

#ifdef KERNEL_TESTS
// The Proc whose next funded handle a sibling closes as soon as it stands, which no test can time.
static struct Proc *g_fund_close;
struct Proc *fund_closed_at_once_for_test(struct Proc *p) {
    return __atomic_exchange_n(&g_fund_close, p, __ATOMIC_RELAXED);
}
#endif

// Why `pages` of a buffer could not be had while `free` are: it is made of contiguous blocks, so
// there can be memory enough and no block. A reading of that moment, for whoever reports it.
VISIBLE_IF_KERNEL_TESTS
u32 fund_shortage(u64 pages, u64 free) {
    return free >= pages ? REASON_CONTIGUOUS_UNAVAILABLE : REASON_PHYSICAL_PRESSURE;
}

// The gates of SYS_DMA_CREATE_WEAVE and SYS_DMA_CREATE_GPU_BO, then the voucher's: who asked
// for the memory pays for it, and who may make such an object is decided as before.
VISIBLE_IF_KERNEL_TESTS
s64 sys_allocate_funded_for_proc(struct Proc *p, struct account_fund_rec *r) {
    r->out = (struct account_outcome){ .request_id = r->id, .cls = CLASS_ALLOC, .requested = r->size };
    if ((__atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & CAP_HW_CREATE) == 0)
        return fund_refuse(r, REASON_PERMISSION_DENIED, -(s64)T_E_ACCES);
    if (r->pad != 0u || r->rights == 0u || (r->rights & ~(u32)RIGHT_ALL) != 0u)
        return -(s64)T_E_INVAL;
    if (r->kind != FUND_WEAVE && r->kind != FUND_GPU_BO)
        return fund_refuse(r, REASON_UNSUPPORTED_LAYOUT, -(s64)T_E_INVAL);
    bool gpu_bo = r->kind == FUND_GPU_BO;
    if (r->size == 0u || r->size > (gpu_bo ? KOBJ_DMA_GPU_BO_MAX_SIZE : KOBJ_DMA_WEAVE_MAX_SIZE))
        return fund_refuse(r, REASON_UNSUPPORTED_LAYOUT, -(s64)T_E_INVAL);
    if (!allowance_permits(p, HW_RES_DMA, r->size, 0))
        return fund_refuse(r, REASON_PERMISSION_DENIED, -(s64)T_E_ACCES);

    s64 rc;
    struct SrvConn *cn = conn_end_get(p, r->conn, /*server=*/true, &rc);
    if (!cn) return rc == -(s64)T_E_ACCES ? fund_refuse(r, REASON_PERMISSION_DENIED, rc) : rc;

    u64 pages = kobj_dma_plan_pages(r->size), left;
    r->out.requested = pages << PAGE_SHIFT;
    struct funding f;
    rc = voucher_draw(&cn->vouchers, r->id, CLASS_ALLOC, pages, &f, &left);
    if (rc != 0) {
        r->out.available = left << PAGE_SHIFT;
        srvconn_unref(cn);
        return fund_refuse(r, rc == -(s64)T_E_STALE ? REASON_STALE_GRANT : REASON_ACCOUNT_LIMIT, rc);
    }
    int err = 0;
    struct KObj_DMA *k = kobj_dma_create_funded((size_t)r->size, gpu_bo, &err);
    if (!k) {
        rc = fund_refuse(r, fund_shortage(pages, phys_free_pages()), err);
        account_refused(f.account);
    } else {
        // The pages stay set aside until the handle stands, so that a refusal there gives the
        // voucher back all of them. A reference of the call's, because a sibling may close the
        // handle before they are spent.
        kobj_dma_ref(k);
        rc = allowance_handle_alloc(p, KOBJ_DMA, (rights_t)r->rights, k);
        if (rc >= 0) {
#ifdef KERNEL_TESTS
            struct Proc *armed = p;
            if (__atomic_compare_exchange_n(&g_fund_close, &armed, NULL, false, __ATOMIC_RELAXED,
                                            __ATOMIC_RELAXED))
                (void)handle_close(p, (hidx_t)rc);
#endif
            kobj_dma_spend(k, &f);
        } else {
            // The server keeps what it makes: its own account may have no room for that.
            (void)fund_refuse(r, rc == -(s64)T_E_ACCES ? REASON_PERMISSION_DENIED
                                 : !retain_fits(kobj_dma_retainee(k), p->account)
                                       ? REASON_RETENTION_LIMIT : REASON_METADATA_LIMIT, rc);
            kobj_dma_unref(k);
        }
        kobj_dma_unref(k);
    }
    funding_end(&f, &cn->vouchers);
    srvconn_unref(cn);
    return rc;
}

static s64 sys_allocate_funded(struct Proc *p, u64 rec_va) {
    struct account_fund_rec r;
    const u64 body = __builtin_offsetof(struct account_fund_rec, conn);
    const u64 out = __builtin_offsetof(struct account_fund_rec, out);
    if (uaccess_copy_in(&r.conn, rec_va + body, out - body) != 0) return -(s64)T_E_FAULT;
    s64 rc = sys_allocate_funded_for_proc(p, &r);
    // The refusal stands whether or not its reason can be written.
    if (rc < 0) (void)uaccess_copy_out(rec_va + out, &r.out, sizeof(r.out));
    return rc;
}

// A handle to a new child of `a`, whose incarnation *created is read before the handle exists:
// from then on a peer thread can close it, and the account with it. *out is for comparison only.
//
// The caller can no longer be debugged, from before the handle stands. A limit binds only while
// whoever it is set on cannot reach the control of it, and a program born under the child has the
// caller's principal and can have its capabilities, which is all that a debugger is asked for
// (I-39): it would attach here and have the limit lifted.
VISIBLE_IF_KERNEL_TESTS
s64 sys_account_child_for_proc(struct Proc *p, struct MemoryAccount *a, struct MemoryAccount **out,
                               u64 *created) {
    struct MemoryAccount *c = account_child(a);
    if (!c) return a->depth + 1u >= ACCOUNT_MAX_DEPTH ? -(s64)T_E_NOSPC : -(s64)T_E_NOMEM;
    *out = c;
    *created = c->incarnation;
    proc_seal(p, PROC_FLAG_NOTRACE);
    // Fixed rights, as KOBJ_PCI's: the kind has no dup, so they never narrow. Close-on-exec,
    // because control of a budget should not pass to an image that does not know it has it.
    hidx_t nh = handle_alloc_cloexec(p, KOBJ_ACCOUNT, RIGHT_READ | RIGHT_WRITE, c, true);
    if (nh < 0) account_unref(c);
    return nh;
}

// A handle that reads the caller's own account and does nothing else (section 18). Its holder is
// not sealed: a watch lifts no limit.
static s64 sys_account_watch(struct Proc *p, struct MemoryAccount *a, u64 rec_va) {
    struct account_watch *w = account_watch_new(a);
    if (!w) return -(s64)T_E_NOMEM;
    hidx_t nh = handle_alloc_cloexec(p, KOBJ_ACCOUNT_WATCH, RIGHT_READ, w, true);
    if (nh < 0) {
        account_watch_unref(w);
        return nh;
    }
    const struct account_watch_rec out = {
        .h = { .version = ACCOUNT_VERSION, .size = (u32)sizeof(out), .incarnation = a->incarnation },
    };
    if (uaccess_copy_out(rec_va, &out, sizeof(out)) != 0) {
        (void)handle_close_obj(p, nh, KOBJ_ACCOUNT_WATCH, w);
        return -(s64)T_E_FAULT;
    }
    return nh;
}

// One operation on the account `a`, which the caller keeps alive. `r` is the handle it came
// through, or NULL for the self selector. The header is read once
// and the record then replaced, so a peer thread rewriting it during the call can change
// only what its own thread reads back. Section 4's expected incarnation: 0 means "whatever
// I am" and only the self selector may say that, so a handle number that was closed and
// reused cannot steer a request at an account the caller did not mean. Any other
// incarnation that is not the account's is stale (vote 76).
static s64 sys_account_op(struct Proc *p, struct MemoryAccount *a, struct account_reader *r, u64 op,
                          u64 rec_va, u64 rec_size) {
    if (!sys_validate_user_buf(rec_va, rec_size))      return -(s64)T_E_FAULT;

    struct account_rec_hdr h;
    if (uaccess_copy_in(&h, rec_va, sizeof(h)) != 0)   return -(s64)T_E_FAULT;
    if (!account_rec_hdr_ok(op, rec_size, &h))         return -(s64)T_E_INVAL;
    if (h.incarnation == 0u && r)                      return -(s64)T_E_INVAL;
    if (h.incarnation != 0u && h.incarnation != a->incarnation)
        return -(s64)T_E_STALE;

    if (op == ACCOUNT_QUERY) {
        // Each version is the start of the next, and only the one asked for is filled.
        struct account_query3 q;
        if (h.version == ACCOUNT_VERSION)              account_query_fill(a, &q.q.q);
        else if (h.version == ACCOUNT_QUERY_VERSION2)  account_query2_fill(a, &q.q);
        else                                           account_query3_fill(a, &q);
        if (uaccess_copy_out(rec_va, &q, rec_size) != 0) return -(s64)T_E_FAULT;
        if (r) account_seen(r, q.q.q.generation);
        return 0;
    }

    if (op == ACCOUNT_SET_LIMITS) {
        u64 limit[ACCOUNT_CLASSES];
        if (uaccess_copy_in(limit, rec_va + __builtin_offsetof(struct account_limits_rec, limit),
                            sizeof(limit)) != 0)
            return -(s64)T_E_FAULT;
        return account_set_limits(a, limit) == 0 ? 0 : -(s64)T_E_ACCES;
    }

    if (op == VOUCHER_CREATE || op == VOUCHER_CLOSE)   return sys_voucher_op(p, a, op, rec_va);
    if (op == ALLOCATE_FUNDED)                         return sys_allocate_funded(p, rec_va);
    if (op == ACCOUNT_WATCH)                           return sys_account_watch(p, a, rec_va);

    // ACCOUNT_CHILD.
    struct MemoryAccount *c;
    struct account_child_rec out;
    s64 nh = sys_account_child_for_proc(p, a, &c, &out.created);
    if (nh < 0) return nh;
    out.h.version = ACCOUNT_VERSION;
    out.h.size = (u32)sizeof(out);
    out.h.flags = 0u;
    out.h.pad = 0u;
    out.h.incarnation = a->incarnation;
    if (uaccess_copy_out(rec_va, &out, sizeof(out)) != 0) {
        (void)handle_close_obj(p, (hidx_t)nh, KOBJ_ACCOUNT, c);
        return -(s64)T_E_FAULT;
    }
    return nh;
}

static s64 sys_account_handler(u64 handle_raw, u64 op, u64 rec_va, u64 rec_size) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                return -(s64)T_E_INVAL;
    struct Proc *p = t->proc;
    if (op < ACCOUNT_QUERY || op > ACCOUNT_WATCH)      return -(s64)T_E_INVAL;
    if (account_record_version(op, rec_size) == 0u)    return -(s64)T_E_INVAL;

    // A Proc's own account never changes while it runs, so its reference is held for this
    // call. The handle is the authority on any other, and no Proc holds the control of its own:
    // nobody adjusts their own account (section 13).
    if ((s64)handle_raw == ACCOUNT_SELF) {
        if (op == ACCOUNT_SET_LIMITS)                  return -(s64)T_E_ACCES;
        return sys_account_op(p, p->account, NULL, op, rec_va, rec_size);
    }
    // The voucher names who pays, so the server speaks only for itself; and a watch is on the
    // account of whoever asks for it.
    if (op == ALLOCATE_FUNDED || op == ACCOUNT_WATCH)  return -(s64)T_E_INVAL;
    struct Handle hh;
    if (handle_get(p, sys_hidx_arg(handle_raw), &hh) != 0) return -(s64)T_E_BADF;
    s64 rc = -(s64)T_E_BADF;
    if (hh.kind == KOBJ_ACCOUNT) {
        struct MemoryAccount *a = (struct MemoryAccount *)hh.obj;
        rc = sys_account_op(p, a, &a->control, op, rec_va, rec_size);
    } else if (hh.kind == KOBJ_ACCOUNT_WATCH) {
        struct account_watch *w = (struct account_watch *)hh.obj;
        rc = op == ACCOUNT_QUERY ? sys_account_op(p, w->account, &w->read, op, rec_va, rec_size)
                                 : -(s64)T_E_ACCES;
    }
    handle_put(&hh);
    return rc;
}

// =============================================================================
// SYS_CAP_GRANT / SYS_CAP_USE — userspace bridges to the `cap` device
// (P5-hostowner-b-b; CORVUS-DESIGN.md §5.5.1).
//
// The cap device exposes /cap/grant + /cap/use through the Dev write op
// (devcap_write), the eventual production path through a future
// namespace-aware open syscall. At v1.0 there is no t_open in userspace,
// so the two writers (corvus → grant; the console-attached redeemer →
// use) reach the cores directly via these syscalls. Same gate semantics
// as the Dev op — the cores (cap_register_grant_for_writer /
// cap_redeem_grant_for_writer) enforce both.
//
// Both syscalls return 0 on success (a synthetic "wrote frame" ack; we
// don't echo the byte count since this is a syscall, not an fd write)
// and -1 on any gate fail / bad args / table full / no pending grant.
// =============================================================================

static s64 sys_cap_grant_handler(u64 cap_mask, u64 target_stripes) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                    return -1;
    long rc = cap_register_grant_for_writer(t->proc, (caps_t)cap_mask,
                                             target_stripes);
    return (rc >= 0) ? 0 : -1;
}

static s64 sys_cap_use_handler(u64 cap_mask) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                    return -1;
    long rc = cap_redeem_grant_for_writer(t->proc, (caps_t)cap_mask);
    return (rc >= 0) ? 0 : -1;
}

// SYS_CAP_GRANT_CLEARANCE — the A-4a clearance grant-side bridge (corvus is
// chrooted; it reaches the cap device by syscall, like the hostowner grant).
// Forwards to cap_register_clearance_grant_for_writer, which enforces the
// CAP_GRANT_CLEARANCE gate + all bounds. The redeem rides SYS_CAP_USE.
static s64 sys_cap_grant_clearance_handler(u64 cap_mask, u64 target_stripes,
                                           u64 valid_for_ns, u64 session_id) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                    return -1;
    long rc = cap_register_clearance_grant_for_writer(
        t->proc, (caps_t)cap_mask, target_stripes, valid_for_ns, session_id);
    return (rc >= 0) ? 0 : -1;
}

// SYS_CAP_GRANT_IMPERIUM (IM-2; IMPERIUM-DESIGN.md 11.4) -- the clearance
// grant with a flags word (the 40-byte /cap/grant form), same chrooted-corvus
// bridge reasoning as SYS_CAP_GRANT_CLEARANCE. Forwards to
// cap_register_imperium_grant_for_writer, which enforces the CAP_GRANT_-
// CLEARANCE gate, every clearance bound, the flag set and the PROPAGATING
// cap bound (CAP_GRANTABLE_IMPERIUM). The redeem rides SYS_CAP_USE.
static s64 sys_cap_grant_imperium_handler(u64 cap_mask, u64 target_stripes,
                                          u64 valid_for_ns, u64 session_id,
                                          u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                                    return -1;
    long rc = cap_register_imperium_grant_for_writer(
        t->proc, (caps_t)cap_mask, target_stripes, valid_for_ns, session_id,
        flags);
    return (rc >= 0) ? 0 : -1;
}

// =============================================================================
// SYS_POLL — the multi-fd wait/wake primitive (P5-poll-a).
//
// Per ARCH §23.3 + specs/poll.tla + <thylacine/poll.h>. The user
// passes a `struct pollfd[nfds]` array via user-VA; the handler copies
// the array in (so `fd` + `events` are read once before any sleep),
// hands it to `sys_poll_for_proc`, and writes back the `revents`
// field of each pollfd. The unchanged `fd`/`events` bytes are not
// rewritten — only `revents` (the kernel's output) crosses back to
// user-VA. On a partial-write fault, already-written revents bytes
// are scrubbed to 0 so userspace can never observe a torn revents
// state.
// =============================================================================

// The kernel's copy of a caller's pollfd array: in the call's own frame up to
// POLL_FEW_NFDS entries, above that in one or two of its Proc's call pages, for the
// call may sleep for ever.
struct pollfds {
    struct pollfd *fds;
    size_t         bytes;    // of the block fds is then; 0 with none
    struct pollfd  few[POLL_FEW_NFDS];
};

// Room for nfds entries, 0 .. POLL_MAX_NFDS. False without memory.
static bool pollfds_room(struct Proc *p, struct pollfds *a, u64 nfds) {
    a->fds   = a->few;
    a->bytes = 0;
    if (nfds <= POLL_FEW_NFDS) return true;
    a->fds = proc_call_alloc(p, nfds * sizeof(struct pollfd));
    if (a->fds) a->bytes = nfds * sizeof(struct pollfd);
    return a->fds != NULL;
}

static void pollfds_drop(struct Proc *p, struct pollfds *a) {
    if (a->bytes) proc_call_free(p, a->fds, a->bytes);
}

// Room, and the caller's entries in it, read once: they cannot change while the
// call sleeps. 0, -T_E_FAULT or -T_E_NOMEM; after a refusal there is nothing to free.
static s64 pollfds_in(struct Proc *p, struct pollfds *a, u64 fds_va, u64 nfds) {
    u64 bytes = nfds * sizeof(struct pollfd);
    if (!sys_validate_user_buf(fds_va, bytes)) return -(s64)T_E_FAULT;
    if (!pollfds_room(p, a, nfds)) return -(s64)T_E_NOMEM;
    if (uaccess_copy_in(a->fds, fds_va, bytes) == 0) return 0;
    pollfds_drop(p, a);
    return -(s64)T_E_FAULT;
}

// Write back the `revents` field (2 bytes at offset 6) of each pollfd, and
// NOTHING else -- `fd` and `events` are the caller's, and V-5c's ppoll depends
// on that: it polls a TRANSLATED fd, so rewriting the fd field would hand the
// guest a readiness-file handle where it wrote a socket.
//
// Per-byte uaccess_store_u8 with fault fixup; on a partial fault, scrub the
// bytes already written back to zero so userspace can never observe a torn
// revents (the sys_srv_peer_handler pattern). Returns 0, or -1 on that fault.
static int poll_writeback_revents(u64 fds_va, const struct pollfd *kfds, u64 nfds) {
    for (u64 i = 0; i < nfds; i++) {
        u64 rev_va  = fds_va + i * sizeof(struct pollfd)
                              + __builtin_offsetof(struct pollfd, revents);
        const u8 *rb = (const u8 *)&kfds[i].revents;
        for (u64 j = 0; j < sizeof(kfds[i].revents); j++) {
            if (uaccess_store_u8(rev_va + j, rb[j]) != 0) {
                // Scrub everything written so far -- this pollfd plus every
                // earlier one.
                for (u64 ii = 0; ii <= i; ii++) {
                    u64 sva = fds_va + ii * sizeof(struct pollfd)
                                       + __builtin_offsetof(struct pollfd, revents);
                    u64 lim = (ii == i) ? j : sizeof(kfds[ii].revents);
                    for (u64 jj = 0; jj < lim; jj++) {
                        (void)uaccess_store_u8(sva + jj, 0);
                    }
                }
                return -1;
            }
        }
    }
    return 0;
}

static s64 sys_poll_handler(u64 fds_va, u64 nfds_raw, u64 timeout_ms_raw) {
    struct Thread *t = current_thread();
    if (!t)                                                  return -1;
    struct Proc *p = t->proc;
    if (!p)                                                  return -1;

    // No fds is a sleep, as the phenotype's ppoll has it: Pouch's pause() and the
    // poll(NULL, 0, ms) idiom reach it, and a caught note ends it.
    if (nfds_raw == 0) {
        s32 sleep_ms = 0;
        if (!sys_s32_arg(timeout_ms_raw, &sleep_ms))         return -T_E_INVAL;
        return sys_poll_sleep_for(sleep_ms);
    }

    // nfds bound — the testable core's, and what keeps the copy bounded.
    // Reject before touching user-VA.
    if (nfds_raw > POLL_MAX_NFDS)                            return -1;
    u64 nfds = nfds_raw;

    struct pollfds a;
    s64 result = pollfds_in(p, &a, fds_va, nfds);
    if (result != 0) return result == -(s64)T_E_NOMEM ? result : -1;

    // timeout is an int, Linux semantics: negative = block forever,
    // 0 = non-blocking, positive = ms. Its binding sign-extends it, so a
    // negative timeout fits; anything wider than an int is refused.
    s32 timeout_ms = 0;
    if (!sys_s32_arg(timeout_ms_raw, &timeout_ms))
        result = -T_E_INVAL;
    else
        result = sys_poll_for_proc(p, a.fds, nfds, timeout_ms);
    if (result >= 0 && poll_writeback_revents(fds_va, a.fds, nfds) != 0) result = -1;
    pollfds_drop(p, &a);
    return result;
}

// =============================================================================
// A-5a: boot -> session transition syscalls (login + session lifecycle).
// IDENTITY-DESIGN.md section 9.9 + the ARCH section 25.4 "A-5" audit-trigger row.
// =============================================================================

// SYS_BOOT_COMPLETE -- init (joey) signals its boot-test asserts passed. Prints
// the "Thylacine boot OK" banner exactly once (boot_mark_complete is one-shot).
// GATE: the caller must be console-attached -- only the boot console-trust
// anchor (joey, pre-relinquish) can emit the banner, so a spawned child cannot
// fake a premature banner (-> a false test PASS). joey persists after this
// (getty-loops login), so the banner can no longer ride joey's reap.
static s64 sys_boot_complete_handler(void) {
    struct Thread *t = current_thread();
    if (!t)                            return -1;
    struct Proc *p = t->proc;
    if (!p)                            return -1;
    if (!proc_is_console_attached(p))  return -1;
    (void)boot_mark_complete();
    return 0;
}

// SYS_CONSOLE_RELINQUISH -- the caller drops its OWN console-attach (I-27). joey
// calls this at the bringup->session boundary so corvus becomes the SOLE
// console-attached Proc during a user session. Self-only (passes the caller's
// Proc -- it cannot revoke another Proc); gated on the caller currently being
// console-attached (can only relinquish what you hold).
static s64 sys_console_relinquish_handler(void) {
    struct Thread *t = current_thread();
    if (!t)                            return -1;
    struct Proc *p = t->proc;
    if (!p)                            return -1;
    if (!proc_is_console_attached(p))  return -1;
    proc_console_relinquish(p);
    return 0;
}

// SYS_CONSOLE_EPISODE -- the trusted EPISODE's control ops (IM-1, I-27). The
// gate (the caller IS the trusted login authority) and the act share one
// g_proc_table_lock hold in proc_console_episode; this handler only resolves
// the caller. Returns 0 / -1 (a non-trusted caller, a bad op, END with no
// open episode).
static s64 sys_trusted_seat_handler(u64 op, u64 va) {
    struct Thread *t = current_thread();
    if (!t || !t->proc || op > SEAT_RENEW || !va ||
            va >= UACCESS_USER_VA_TOP || sizeof(struct seat_message) > UACCESS_USER_VA_TOP - va)
        return -1;
    struct seat_message message;
    seat_zero(&message, sizeof(message));
    u8 *bytes = (u8 *)&message;
    for (u64 i = 0; i < sizeof(message); i++)
        if (uaccess_load_u8(va + i, &bytes[i]) != 0) { seat_zero(&message, sizeof(message)); return -1; }
    int rc = proc_seat_op(t->proc, (u32)op, &message);
    if (rc < 0) { seat_zero(&message, sizeof(message)); return -1; }
    for (u64 i = 0; i < sizeof(message); i++) {
        if (uaccess_store_u8(va + i, bytes[i]) != 0) {
            for (u64 j = 0; j < i; j++) (void)uaccess_store_u8(va + j, 0);
            seat_zero(&message, sizeof(message));
            return -1;
        }
    }
    seat_zero(&message, sizeof(message));
    return rc;
}

static s64 sys_console_episode_handler(u64 op) {
    struct Thread *t = current_thread();
    if (!t)                            return -1;
    struct Proc *p = t->proc;
    if (!p)                            return -1;
    if (op > 0xffffffffull)            return -1;
    return (s64)proc_console_episode(p, (u32)op);
}

// SYS_CONSOLE_OPEN core -- attach /dev/cons + install a KOBJ_SPOOR R|W handle.
// The getty (joey) hands this to /sbin/login as its tty (fd 0/1/2; the Unix
// login-reads-the-tty model). devcons_read ignores the Spoor and drains the
// global RX ring, so any opened handle is a valid console reader. Returns the
// fd, -T_E_MFILE for a full handle table (the attach's Spoor ref released),
// or -1.
VISIBLE_IF_KERNEL_TESTS
hidx_t sys_console_open_for_proc(struct Proc *p) {
    if (!p)                            return -1;
    struct Spoor *cs = devcons.attach(NULL);   // dev_simple_attach -> ref=1
    if (!cs)                           return -1;
    // The handle is R|W, so the descriptor's open-file status says so: F_GETFL
    // reads Spoor.mode, which an attach that never runs Dev.open leaves 0
    // (OREAD). 2 is ORDWR. handle.c's status readers report it and
    // spoor_clone copies it; no Dev or write path consults it, so it carries
    // no authority (the handle's rights do).
    cs->mode = 2;
    hidx_t fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, cs);
    if (fd < 0) {
        spoor_clunk(cs);
        return fd;
    }
    return fd;
}

static s64 sys_console_open_handler(void) {
    struct Thread *t = current_thread();
    if (!t)                            return -1;
    struct Proc *p = t->proc;
    if (!p)                            return -1;
    // A-5a audit F2: gate on console-attach. /dev/cons is a single-reader global
    // (devcons_read drains one ring; first reader wins), so an UNGATED open lets
    // any EL0 Proc (a user shell's child) steal the getty's console input or deny
    // it a reader slot. Only the console-trust anchor may open it: joey opens it
    // while still attached (BEFORE SYS_CONSOLE_RELINQUISH) and hands it to login;
    // post-SAK corvus is the attached Proc. login + the user shell are never
    // console-attached, so they cannot open /dev/cons.
    if (!proc_is_console_attached(p))  return -1;
    return (s64)sys_console_open_for_proc(p);
}

// =============================================================================
// Dispatch entry.
// =============================================================================

// =============================================================================
// VIVARIUM V-1b — the syscall-entry phenotype branch (docs/VIVARIUM.md §4/§5).
// =============================================================================
//
// This is the piece V-2 built its tables for and deliberately left uncalled:
// "nothing here is wired into syscall_dispatch ... the dispatch branch would
// today be branching on a field that is provably always 0" (vivarium.h). V-7
// landed the container object that can now declare the field, so the branch
// becomes reachable and provable in the same chunk that gives it a producer.
//
// I-43 -- A PHENOTYPE CONFERS ABI SHAPE, NEVER AUTHORITY -- is what this code
// has to uphold, and the shape below is chosen so it holds BY CONSTRUCTION
// rather than by review:
//
//   * A TIER-1 row is a RENUMBER PERFORMED IN PLACE. We rewrite ctx->regs and
//     then FALL THROUGH into the native switch, so the call lands on the very
//     same `sys_*_handler` -- with the same capability gate, the same stalk
//     resolution, the same perm_check, the same resource charge -- that a
//     native caller reaches. There is no parallel implementation to keep in
//     sync, and therefore no way for a gate to be present on one path and
//     absent on the other.
//   * A TIER-2 row calls the SAME `sys_*_for_proc` core the native handler
//     calls (that is why sys_fstat_for_proc was extracted above). The only
//     phenotype-specific code is argument reshaping and struct conversion --
//     both PURE, both in kernel/vivarium.c, both unit-tested.
//
// WHY A MIS-DECLARED PHENOTYPE IS NOT A PRIVILEGE BUG, stated plainly because
// the declaration is deliberately ungated: every Linux number this table
// translates ALSO exists as a live native number (56 openat vs SYS_READDIR,
// 64 write vs SYS_CONSOLE_OPEN, 94 exit_group vs SYS_TTY_SIGNAL, ...). So a
// native Proc wrongly branded Linux does mis-decode its own numbers -- and
// that is exactly as far as it goes: the mis-decoded call still passes every
// gate the native caller would have faced, on the mis-brander's own Proc,
// with its own authority. It breaks itself and reaches nothing new. (The
// collision list is also why §12.1 rule 3 -- outside a vivarium the phenotype
// is ALWAYS native -- is load-bearing, and why the ELF byte may never decide.)
//
// FORWARD AT V-1b. §4's Option C sends a non-translatable call to a userspace
// supervisor, which is V-3. Until it exists, FORWARD and ENOSYS necessarily
// collapse to the same wire answer: -ENOSYS, the honest "this kernel cannot
// serve it" that §9's ladder promises ("ENOSYS is a supported outcome; a lie
// is not"). They are kept as SEPARATE case arms below so V-3's diff is the
// FORWARD arm alone.

// Measure a Linux NUL-terminated path in user memory. Linux hands a pointer;
// SYS_OPEN/SYS_STAT want an explicit length, and that measurement is the one
// impure part of the `openat`/`newfstatat` translations -- deliberately kept
// HERE rather than in vivarium.c, so the pure translators stay unit-testable
// with no kernel plumbing (vivarium.h "why the decide/build split").
//
// Bounded by SYS_OPEN_PATH_MAX: an unterminated path is a reject, never a
// runaway scan. Validates each byte's VA before loading it -- the length is
// unknown up front, so the usual validate-then-copy prologue cannot be used.
// Returns 0 with *len_out set (>= 1), or a negative -errno.
static s64 viv_measure_user_path(u64 path_va, u32 *len_out) {
    if (!len_out)                                    return -(s64)T_E_INVAL;
    for (u64 i = 0; i <= SYS_OPEN_PATH_MAX; i++) {
        if (!sys_validate_user_buf(path_va + i, 1))  return -(s64)T_E_FAULT;
        u8 b = 0;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0') {
            if (i == 0)                              return -(s64)T_E_NOENT;
            *len_out = (u32)i;
            return 0;
        }
    }
    return -(s64)T_E_NAMETOOLONG;
}

// A guest path into kernel memory: measured, then read once more under fault
// fixup. A NUL inside the measured span means a peer thread rewrote it
// between the two reads: EINVAL.
static s64 viv_copy_user_path(u64 path_va, char *buf, u32 *len_out) {
    u32 n = 0;
    s64 m = viv_measure_user_path(path_va, &n);
    if (m != 0)                                      return m;
    for (u32 i = 0; i < n; i++) {
        u8 b = 0;
        if (uaccess_load_u8(path_va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0')                               return -(s64)T_E_INVAL;
        buf[i] = (char)b;
    }
    buf[n] = '\0';
    *len_out = n;
    return 0;
}

// Convert a kernel `t_stat` into the 128-byte Linux layout and copy it out.
// The conversion itself is vivarium_stat_to_linux (pure, I-13-zeroed); this
// shell only moves bytes. Per-byte store, the sys_fstat_handler shape.
static s64 viv_stat_copy_out(u64 stat_va, const struct t_stat *ks) {
    if (!sys_validate_user_buf(stat_va, sizeof(struct viv_linux_stat)))
        return -(s64)T_E_FAULT;
    struct viv_linux_stat ls;
    vivarium_stat_to_linux(ks, &ls);
    const u8 *src = (const u8 *)&ls;
    for (u64 i = 0; i < sizeof(ls); i++) {
        if (uaccess_store_u8(stat_va + i, src[i]) != 0) return -(s64)T_E_FAULT;
    }
    return 0;
}

// uaccess.h exposes u8 and u32 primitives only (sys_note_mask_handler says the
// same where it hand-rolls its own 8-byte writeback), so the signal shells --
// which move u64 sigsets and handler pointers -- get byte-wise pairs here.
// Little-endian by construction, matching every other multi-byte marshalling in
// this file. Caller has already bounds-checked the whole span.
static int viv_load_u64(u64 va, u64 *out) {
    u64 v = 0;
    for (u32 i = 0; i < 8; i++) {
        u8 b = 0;
        if (uaccess_load_u8(va + i, &b) != 0) return -1;
        v |= (u64)b << (8u * i);
    }
    *out = v;
    return 0;
}

static int viv_store_u64(u64 va, u64 v) {
    for (u32 i = 0; i < 8; i++) {
        if (uaccess_store_u8(va + i, (u8)(v >> (8u * i))) != 0) return -1;
    }
    return 0;
}

// The 4-byte twins, for the socket-option shells (optval/optlen are C ints).
// Same byte-wise little-endian idiom; no alignment assumption on the VA.
static int viv_load_u32(u64 va, u32 *out) {
    u32 v = 0;
    for (u32 i = 0; i < 4; i++) {
        u8 b = 0;
        if (uaccess_load_u8(va + i, &b) != 0) return -1;
        v |= (u32)b << (8u * i);
    }
    *out = v;
    return 0;
}

static int viv_store_u32(u64 va, u32 v) {
    for (u32 i = 0; i < 4; i++) {
        if (uaccess_store_u8(va + i, (u8)(v >> (8u * i))) != 0) return -1;
    }
    return 0;
}

// The NOTE_BIT_* numbering lives in `g_viv_notebits` (vivarium.c) -- V-6c moved
// it there when delivery became a SECOND consumer. Two files each carrying a
// `static` copy is the mirror-drift trap: each one's asserts would verify only
// itself.

// Get (or lazily create) this Proc's Linux disposition table.
//
// The allocation happens OUTSIDE every lock and is published with a
// compare-exchange, the 8a-2b debug_hw shape: peer threads racing their first
// rt_sigaction each bring a candidate, exactly one wins, the losers free theirs.
// Returns NULL only on OOM, which the caller reports rather than papering over.
static struct viv_sigtab *viv_sigtab_of(struct Proc *p) {
    struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    if (tab) return tab;

    struct viv_sigtab *cand =
        (struct viv_sigtab *)kzalloc(sizeof(struct viv_sigtab), 0);
    if (!cand) return NULL;

    struct viv_sigtab *expected = NULL;
    if (__atomic_compare_exchange_n(&p->sigtab, &expected, cand, false,
                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        return cand;

    kfree(cand);            // lost the race; `expected` is the winner
    return expected;
}

// =============================================================================
// SOCKETS (V-5) -- the impure half. docs/VIVARIUM.md section 5.5.
//
// Every /net operation here resolves through sys_resolve_kpath_for_proc, the
// SAME resolution core SYS_OPEN uses (sys_open_kpath_for_proc is it plus the
// install): the caller's Territory, the caller's per-component perm_check, the
// caller's omode-derived rights. That is what makes I-43 structural for
// sockets -- a translated socket call reaches exactly what the guest could
// reach by opening /net by hand, and a container whose territory has no /net
// gets a walk failure rather than a bypass.
// =============================================================================

// The socket table's lazy allocator -- viv_sigtab_of's twin, same CAS shape.
static struct viv_socktab *viv_socktab_of(struct Proc *p) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    if (tab) return tab;

    struct viv_socktab *cand =
        (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    if (!cand) return NULL;

    // A KP_ZERO table has every entry state == VIV_SOCK_FREE, which is right,
    // but fd == 0 -- and 0 is a VALID fd. Stamp the free marker so a lookup for
    // fd 0 cannot match an unused entry. (find() also tests state, so this is
    // belt-and-braces; it costs one pass at first socket() and removes the need
    // for every future reader to remember the ordering.)
    for (u32 i = 0; i < VIV_SOCK_MAX; i++) cand->s[i].fd = -1;

    struct viv_socktab *expected = NULL;
    if (__atomic_compare_exchange_n(&p->socktab, &expected, cand, false,
                                    __ATOMIC_RELEASE, __ATOMIC_ACQUIRE))
        return cand;

    kfree(cand);            // lost the race; `expected` is the winner
    return expected;
}

// Build "/net/<proto>/<tail>" or "/net/<proto>/<n>/<tail>" into `buf`.
// Returns the length, or 0 on overflow (which every caller treats as a
// refusal). Kernel-side only -- these paths are constructed, never echoed
// from the guest, so there is no injection surface: `proto` comes from a
// two-value enum and `n` is a u32 rendered as decimal.
static u32 viv_net_path(char *buf, u32 buflen, enum viv_net_proto proto,
                        bool have_n, u32 n, const char *tail) {
    const char *pd  = vivarium_net_proto_dir(proto);
    u32         off = 0;

    #define VIV_PUT(s) do {                                   \
        for (u32 i_ = 0; (s)[i_] != '\0'; i_++) {             \
            if (off >= buflen) return 0;                      \
            buf[off++] = (s)[i_];                             \
        }                                                     \
    } while (0)

    VIV_PUT("/net/");
    VIV_PUT(pd);
    if (off >= buflen) return 0;
    buf[off++] = '/';
    if (have_n) {
        char dec[11];
        u32  dn = 0;
        u32  v  = n;
        if (v == 0) dec[dn++] = '0';
        while (v > 0 && dn < sizeof(dec) - 1) { dec[dn++] = (char)('0' + (v % 10)); v /= 10; }
        for (u32 i = 0; i < dn; i++) {
            if (off >= buflen) return 0;
            buf[off++] = dec[dn - 1 - i];
        }
        if (off >= buflen) return 0;
        buf[off++] = '/';
    }
    VIV_PUT(tail);
    #undef VIV_PUT

    if (off >= buflen) return 0;   // room for the NUL the core does not need
    buf[off] = '\0';               //   but a mis-sized caller would
    return off;
}

// ARCH 8.8.3: the call's interruptible wait is over and its effect is taken
// (accept has dequeued a connection), so the steps left must complete. From
// here the call rides a caught note out, as Linux's does once past its wait.
static void viv_wait_is_over(void) {
    current_thread()->note_interruptible = false;
}

// A step outside the call's interruptible wait -- one whose effect can be taken
// even when its reply is abandoned -- rides a caught note out. viv_note_hold
// returns the flag the dispatcher set, for viv_note_resume at the wait.
static bool viv_note_hold(void) {
    struct Thread *t   = current_thread();
    bool           was = t->note_interruptible;
    t->note_interruptible = false;
    return was;
}
static void viv_note_resume(bool was) { current_thread()->note_interruptible = was; }

// Resolve /net/<proto>/<n>/<file> as a PRIVATE Spoor the caller releases
// (NP-5). It never takes a number in the guest's fd table, where a peer thread
// (N-3) could be handed that number or swap a stranger into it while the RPCs
// that follow sleep. PER-CALL, not cached: netd keeps a connection's state --
// its rx/tx buffers, its read mode -- on the slot N (server.rs), not on the fid,
// so a fresh fid reaches the same connection, and a held one would pin a netd
// fid (a table the whole box shares) for the socket's life. A ctl open and a UDP
// data open are immediate; netd defers only a TCP data open, until ESTABLISHED.
static s64 viv_sock_resolve(struct Proc *p, enum viv_net_proto proto, u32 n,
                            const char *file, struct Spoor **out) {
    *out = NULL;
    char path[64];
    u32  plen = viv_net_path(path, sizeof(path), proto, true, n, file);
    if (plen == 0) return -(s64)T_E_INVAL;
    rights_t r;
    return sys_open_private(p, path, plen, 2u /* ORDWR */, out, &r);
}

// Put connection N in the read mode the socket's O_NONBLOCK names (NP-5c).
//
// The mode has two homes. The socket's Spoor carries CNONBLOCK, which F_GETFL
// reports and dev9p says in each request on `data` (P9_DATA_NOWAIT). A guest's
// socket is not always the Spoor that is read or written, though: it is `ctl`
// until it is connected. netd keeps the mode per connection too, by its `nonblock`
// ctl verb (#52), and answers EAGAIN where either says so. So the verb follows every change
// to the Spoor's bit, carrying the bit as READ BACK from the Spoor rather than
// the caller's argument, and the bit is read once more after the write lands:
// if a peer thread moved it meanwhile, the verb goes again. Every pass re-reads
// after its own write has landed, so the last setter's pass writes last and the
// two homes agree once the setters stop, with no lock held across an RPC. (A
// guest toggling the bit forever keeps this loop writing for as long; a death
// fails the RPC and ends it.) A read never polls first: pouch's
// poll-before-read cut abandoned a readiness tag per read and exhausted the
// shared session's tag pool (patch 0028).
static s64 viv_sock_sync_nonblock(struct Proc *p, struct Spoor *sock,
                                  enum viv_net_proto proto, u32 n) {
    static const char verb[2][11] = { "nonblock 0", "nonblock 1" };
    const u64 vlen = sizeof(verb[0]) - 1;

    struct Spoor *ctl;
    s64 rc = viv_sock_resolve(p, proto, n, "ctl", &ctl);
    if (rc < 0) return rc;
    bool want = (spoor_flag_get(sock) & CNONBLOCK) != 0;
    for (;;) {
        s64 w = spoor_write_on(ctl, (const u8 *)verb[want ? 1 : 0], vlen, false, 0);
        if (w != (s64)vlen) {
            rc = (w < 0) ? w : -(s64)T_E_IO;
            break;
        }
        bool now = (spoor_flag_get(sock) & CNONBLOCK) != 0;
        if (now == want) {
            rc = 0;
            break;
        }
        want = now;
    }
    spoor_clunk(ctl);
    return rc;
}

// The errno a socket call reports when its netd verb fails: a shortage is
// ENOMEM, which socket(2) and fcntl(2) both document; anything else is the
// device failing (EIO) -- never the ENOENT of a ctl walk the guest did not ask
// for.
static s64 viv_sock_verb_errno(s64 rc) {
    return (rc == -(s64)T_E_NOMEM) ? rc : -(s64)T_E_IO;
}

// F_SETFL's O_NONBLOCK on a /net socket (NP-5c): the Spoor's bit, then netd's
// copy. A verb that fails puts the bit back, so F_GETFL never reports a mode
// the reads do not have.
static s64 viv_sock_set_nonblock(struct Proc *p, hidx_t fd,
                                 const struct viv_sock *e, bool on) {
    struct Spoor *s = sys_lookup_rw_handle(p, fd, 0);
    if (!s) return -(s64)T_E_BADF;
    bool was = (spoor_flag_get(s) & CNONBLOCK) != 0;
    if (on) spoor_flag_set(s, CNONBLOCK);
    else    spoor_flag_clear(s, CNONBLOCK);
    s64 rc = viv_sock_sync_nonblock(p, s, (enum viv_net_proto)e->proto, e->n);
    if (rc < 0) {
        if (was) spoor_flag_set(s, CNONBLOCK);
        else     spoor_flag_clear(s, CNONBLOCK);
    }
    spoor_clunk(s);
    return (rc < 0) ? viv_sock_verb_errno(rc) : 0;
}

// socket(domain, type, protocol) -> fd.
//
// Opens /net/<proto>/clone ORDWR. netd's clone idiom rebinds that fid onto the
// new connection's `ctl`, and that fid holds the connection's ONLY reference
// (slot_ref 0->1) -- so this fd must survive until connect() binds `data`, and
// dropping it early frees the connection. Reading it yields N.
static s64 viv_sock_socket(struct Proc *p, u64 domain, u64 type, u64 protocol) {
    enum viv_net_proto proto;
    s32                derr = 0;
    if (!vivarium_socket_decide(domain, type, protocol, &proto, &derr))
        return -(s64)derr;

    struct viv_socktab *tab = viv_socktab_of(p);
    if (!tab) return -(s64)T_E_NOMEM;

    char path[64];
    u32  plen = viv_net_path(path, sizeof(path), proto, false, 0, "clone");
    if (plen == 0) return -(s64)T_E_INVAL;

    // The number is RESERVED first, as Linux's socket() takes it before it
    // installs: the open, reading N, the row and the mode all run before the
    // descriptor is published, so a failure installs nothing and its unwind
    // touches only a number no other thread could see or close.
    hidx_t fd = handle_reserve(p, 0);
    if (fd < 0) return fd;

    struct Spoor *ctl;
    rights_t      cr;
    s64 orc = sys_open_private(p, path, plen, 2u /* ORDWR */, &ctl, &cr);
    if (orc < 0) {
        // No /net in this territory, or netd refused the mint. ENETDOWN would
        // be a guess about which; the walk's own errno is the honest answer,
        // and a Linux caller handles ENOENT/EACCES from socket() poorly enough
        // that translating to ENETDOWN would hide a namespace mistake.
        handle_unreserve(p, fd);
        return orc;
    }

    // The caller's namespace says what this name is. A directory is no connection.
    if (ctl->qid.type & QTDIR) {
        handle_unreserve(p, fd);
        spoor_clunk(ctl);
        return -(s64)T_E_IO;
    }

    // Read N off the ctl fid -- the documented Plan 9 idiom, and netd serves it
    // (file_content: FK_CTL => push_dec(n)). The ctl Spoor holds the
    // connection's only reference, so every failure below clunks it and netd
    // frees the connection.
    u8  nbuf[16];
    s64 got = spoor_read_on(ctl, nbuf, sizeof(nbuf), false, 0);
    u32 n   = 0;
    if (got <= 0 || !vivarium_parse_conn_n((const char *)nbuf, (u32)got, &n)) {
        handle_unreserve(p, fd);
        spoor_clunk(ctl);
        return -(s64)T_E_IO;       // a /net that does not speak the idiom
    }

    // The row takes its own reference on ctl, the identity the verb-writing arms
    // check the fd against; this call's reference is the one the install hands
    // the fd.
    if (!viv_socktab_claim(tab, (s32)fd, proto, n, VIV_SOCK_FRESH, ctl)) {
        handle_unreserve(p, fd);
        spoor_clunk(ctl);
        return -(s64)T_E_MFILE;
    }

    // N-1a: apply the SOCK_NONBLOCK/SOCK_CLOEXEC the decide admitted. NONBLOCK
    // becomes the ctl open-file's CNONBLOCK -- the guest-visible O_NONBLOCK state
    // that fcntl(F_GETFL/F_SETFL) reads/writes -- and, since NP-5c, netd's
    // nonblocking mode for connection N, which is what makes an empty read
    // answer EAGAIN (viv_sock_sync_nonblock). CLOEXEC is the descriptor's bit,
    // set in the install's own hold and honoured by handle_close_on_exec + the
    // socktab's own execve sweep. The verb can fail (a shortage at netd); then
    // the call unwinds rather than hand back a socket whose mode silently
    // disagrees with what the guest asked for.
    bool nonblock = (type & (u64)VIV_SOCK_NONBLOCK) != 0;
    bool cloexec  = (type & (u64)VIV_SOCK_CLOEXEC)  != 0;
    if (nonblock) {
        spoor_flag_set(ctl, CNONBLOCK);
        s64 frc = viv_sock_sync_nonblock(p, ctl, proto, n);
        if (frc < 0) {
            viv_socktab_drop(tab, (s32)fd);   // the reserved number's own row
            handle_unreserve(p, fd);
            spoor_clunk(ctl);
            return viv_sock_verb_errno(frc);
        }
    }
    int irc = handle_install_reserved_file(p, fd, cr, ctl, cloexec);
    if (irc != 0) {
        viv_socktab_drop(tab, (s32)fd);
        handle_unreserve(p, fd);
        spoor_clunk(ctl);
        return irc;
    }
    return (s64)fd;
}

// connect(fd, addr, addrlen).
//
// Writes the dial verb to `ctl` (which the fd currently IS), opens `data`, and
// SWAPS the fd onto data. Ordering is load-bearing in both directions:
//   * data cannot be opened before the verb -- netd DEFERS the Rlopen until
//     ESTABLISHED (#257), so an early open would block on a socket that is not
//     going anywhere;
//   * ctl cannot be released before data is open -- it holds the connection's
//     only reference, and netd frees the connection at zero.
// handle_replace does both correctly by construction: it installs the new
// object first and releases the old one after.
// The socket arms' fd -> row lookup, with Linux's two "no socket here" errnos
// split the way sockfd_lookup_light splits them: a CLOSED fd is EBADF (the fd
// lookup fails before any socket check), a live fd with no row is ENOTSOCK.
// Every row-less fd used to answer ENOTSOCK, which is what the probe's L198
// pinned as the meaning of "closed" until the socktab holotype (F5) caught it.
// The slot is asked first: socket() and accept() claim their row while the
// number is still RESERVED, and until they install it the number is no socket
// to anyone else (Linux's fd lookup fails before it reaches the socket).
// 0 with *out filled, or the negative errno.
static s64 viv_sock_row(struct Proc *p, struct viv_socktab *tab, u64 fd_raw,
                        struct viv_sock *out) {
    if ((u32)fd_raw >= (u32)HANDLE_NUMBER_MAX || handle_get_cloexec(p, (hidx_t)(u32)fd_raw) < 0)
        return -(s64)T_E_BADF;
    if (viv_socktab_get(tab, (s32)(s64)fd_raw, out)) return 0;
    return -(s64)T_E_NOTSOCK;
}

// connect()'s row checks, made before it reads the address: a closed fd is
// EBADF, a live non-socket ENOTSOCK, a connected or listening socket EISCONN.
static s64 viv_sock_connect_row(struct Proc *p, struct viv_socktab *tab,
                                u64 fd_raw, struct viv_sock *e) {
    { s64 lr = viv_sock_row(p, tab, fd_raw, e); if (lr < 0) return lr; }
    if (e->state == VIV_SOCK_CONNECTED) return -(s64)T_E_ISCONN;
    if (e->state == VIV_SOCK_LISTENING) return -(s64)T_E_ISCONN;

    // A CONSTRAINED bind cannot be honoured: netd's dial verb takes only the
    // REMOTE endpoint (its `!local` suffix is parsed and ignored), so a client
    // that bound a specific source port would silently get an ephemeral one --
    // exactly the mistranslation the argument domain forbids. Decline instead.
    //
    // An UNCONSTRAINED bind (0.0.0.0:0) asks for nothing netd is not already
    // doing, so it proceeds -- which is also why the table needs no `bound`
    // flag: "bound to anything" and "not bound" are the same request here.
    if (e->bound_port != 0 || e->bound_addr != 0) return -(s64)T_E_OPNOTSUPP;
    return 0;
}

#ifdef KERNEL_TESTS
// Runs where a peer thread's dup3 or connect lands in the race: after the arm
// read the row, before it pins the fd.
static void (*viv_sock_pin_hook)(struct Proc *, u64);
void viv_sock_pin_hook_for_test(void (*hook)(struct Proc *, u64)) {
    __atomic_store_n(&viv_sock_pin_hook, hook, __ATOMIC_RELEASE);
}
#endif

// The ctl Spoor a verb-writing arm writes to: pinned from the fd, then proved
// to be the ctl the row `e` snapshotted was claimed with, before anything is
// written. The row was found by number and the slot is read by number here,
// and a peer thread's dup3 can fall between the two -- it installs before it
// drops the old row -- leaving the socket's row over a slot that holds a file.
// On a refusal *err is what the number earns now: EBADF closed, ENOTSOCK
// anything but this socket's ctl -- unless the row is still this socket and
// went CONNECTED meanwhile (a peer thread's connect swapped the fd onto data),
// which sets *connected for the caller to answer as the socket now is. `want`
// stays the right the write needs: spoor_write_on sits below the handle layer,
// so a weaker pin would write through an fd that may not.
static struct Spoor *viv_sock_pin_ctl(struct Proc *p, struct viv_socktab *tab,
                                      u64 fd_raw, const struct viv_sock *e,
                                      rights_t want, bool *connected, s64 *err) {
    *connected = false;
    *err       = 0;
#ifdef KERNEL_TESTS
    void (*hook)(struct Proc *, u64) = __atomic_load_n(&viv_sock_pin_hook, __ATOMIC_ACQUIRE);
    if (hook) hook(p, fd_raw);
#endif
    struct Spoor *s = sys_lookup_rw_handle(p, (hidx_t)fd_raw, want);
    if (s && viv_socktab_ctl_is(tab, (s32)(s64)fd_raw, e->epoch, s)) return s;
    if (s) spoor_clunk(s);
    struct viv_sock now;
    if (viv_socktab_get(tab, (s32)(s64)fd_raw, &now) && now.epoch == e->epoch &&
        now.state == VIV_SOCK_CONNECTED) {
        *connected = true;
        return NULL;
    }
    *err = (handle_get_cloexec(p, (hidx_t)(u32)fd_raw) < 0) ? -(s64)T_E_BADF
                                                            : -(s64)T_E_NOTSOCK;
    return NULL;
}

// connect()'s dial and its wait, given the peer as a kernel address. A
// CONNECTING row ignores `ip4`/`port` and resumes the wait on the peer it
// dialed, as Linux ignores a retry's address in SS_CONNECTING. `ctl` is the
// socket's own ctl Spoor, ref-held by the caller for the whole call.
static s64 viv_sock_connect_dial_on(struct Proc *p, struct viv_socktab *tab,
                                    u64 fd_raw, struct Spoor *ctl,
                                    const struct viv_sock *e,
                                    const u8 ip4[4], u16 port) {
    char path[64];
    u32  plen = viv_net_path(path, sizeof(path),
                             (enum viv_net_proto)e->proto, true, e->n, "data");
    if (plen == 0)                return -(s64)T_E_INVAL;

    // signal(7)'s list names connect for its handshake wait alone: Linux sleeps
    // in inet_wait_for_connect and nowhere else in the call. The dial verb is
    // the SYN -- a Twrite abandoned for a note may already have dialed -- so it
    // rides a caught note out, and so does all of a UDP connect, which never
    // waits.
    bool intr  = viv_note_hold();
    u32  raddr = e->remote_addr;
    u16  rport = e->remote_port;
    if (e->state != VIV_SOCK_CONNECTING) {
        char cmd[48];
        u32  clen = vivarium_net_cmd_ipport(cmd, sizeof(cmd), "connect", ip4, port);
        if (clen == 0)            return -(s64)T_E_INVAL;

        // A ctl verb is all-or-nothing: netd parses the whole buffer or rejects
        // it, so a SHORT write means a truncated command was accepted, not a
        // slow one. Unreachable today (clen <= 48, far under any negotiated
        // msize) and checked anyway, because "wrote some of a command" must
        // never read as success.
        // A refusal carries netd's reason (NET-DESIGN 3.6).
        s64 w = spoor_write_on(ctl, (const u8 *)cmd, clen, false, 0);
        if (w < -1)               return w;
        if (w != (s64)clen)       return -(s64)T_E_CONNREFUSED;
        raddr = ((u32)ip4[0] << 24) | ((u32)ip4[1] << 16)
              | ((u32)ip4[2] << 8)  |  (u32)ip4[3];
        rport = port;
        // The dial is in flight. A retry after a signal must wait on it, not
        // dial again -- netd refuses a second dial on a slot that has one.
        (void)viv_socktab_begin_connect(tab, (s32)(s64)fd_raw, e->epoch, raddr, rport);
    }

    // BLOCKS for TCP until ESTABLISHED (netd's deferred Rlopen) -- the correct
    // POSIX shape for a blocking connect(), and the wait a signal may
    // interrupt. netd has no nonblocking dial, so it blocks a SOCK_NONBLOCK
    // socket too, where Linux answers EINPROGRESS (VIVARIUM.md's ceilings
    // table).
    //
    // Resolved as a PRIVATE Spoor, never a guest fd (NP-5): the data Spoor goes
    // straight into the socket's own fd below, so no number of the guest's ever
    // names it in between -- a peer thread (N-3) can neither be handed a
    // temporary number nor swap a stranger into it. The resolve's reference is
    // the one handle_replace installs.
    if (e->proto == VIV_NET_TCP) viv_note_resume(intr);
    struct Spoor *dsp;
    rights_t      dr;
    s64 rc = sys_open_private(p, path, plen, 2u /* ORDWR */, &dsp, &dr);
    viv_wait_is_over();
    if (rc == -(s64)T_E_INTR)     return rc;    // a caught signal: still CONNECTING
    if (rc < 0) {
        // The dial failed, so a retry dials again (Linux resets a failed connect
        // to unconnected). netd tells a timed-out dial from a refused one.
        (void)viv_socktab_abort_connect(tab, (s32)(s64)fd_raw, e->epoch);
        return (rc == -(s64)T_E_TIMEDOUT) ? rc : -(s64)T_E_CONNREFUSED;
    }
    if (dsp->qid.type & QTDIR) {      // as for socket()'s ctl
        (void)viv_socktab_abort_connect(tab, (s32)(s64)fd_raw, e->epoch);
        spoor_clunk(dsp);
        return -(s64)T_E_IO;
    }

    // Since N-1a admits SOCK_NONBLOCK, a socket(NONBLOCK)+connect() must stay
    // nonblocking -- but CNONBLOCK is a per-Spoor flag and the data Spoor is
    // fresh, so ctl's bit is copied onto data while data is still private (set
    // after the swap, by number, it could flag whatever a peer thread had put
    // at that number by then). netd's copy of the mode is per connection, so
    // the swap keeps it.
    if (spoor_flag_get(ctl) & CNONBLOCK) spoor_flag_set(dsp, CNONBLOCK);

    // Keyed on ctl: a peer thread that closed this number while the call slept
    // and put its own file there is refused, not swapped out and released.
    //
    // The commit rides INSIDE the swap's hold: the peer is recorded (a recvmsg
    // on the connected socket synthesizes msg_name from it, as from the datagram
    // sendto's), the row goes CONNECTED and gives up its ctl identity -- so no
    // arm can see the fd on data while the row still reads CONNECTING. It is
    // keyed on the socket we snapshotted (e->epoch) or, for a row a peer re-made
    // meanwhile (a dup of this socket dup3'd back onto the number), on the ctl
    // identity the swap took out: that row is the same socket, and the number
    // now holds its connection.
    struct viv_socktab_connected commit = {
        .tab = tab, .fd = (s32)(s64)fd_raw, .expect_epoch = e->epoch, .ctl = ctl,
        .addr = raddr, .port = rport, .ok = false, .detached = NULL,
    };
    if (handle_replace_hooked(p, (hidx_t)fd_raw, ctl, KOBJ_SPOOR, dr, dsp,
                              viv_socktab_connected_locked, &commit) < 0) {
        spoor_clunk(dsp);
        // A peer thread finishing this same connect (a read on the CONNECTING
        // fd, say) swapped first: the connection is made and the number names
        // it, so the surplus data fid goes and the call succeeds.
        struct viv_sock now;
        if (viv_socktab_get(tab, (s32)(s64)fd_raw, &now) && now.epoch == e->epoch &&
            now.state == VIV_SOCK_CONNECTED)
            return 0;
        return -(s64)T_E_IO;
    }
    // The row's ctl reference; the fd's went with the swap, and the caller's
    // own keeps ctl open until data is in place -- which it already is.
    spoor_clunk(commit.detached);
    return 0;
}

// The socket's ctl Spoor is taken once and proved to be the row's own
// (viv_sock_pin_ctl), so the dial is written to it, its mode is read off it and
// the swap is keyed on it: a peer thread that reuses the number -- before the
// pin or while the call sleeps -- gets none of the three.
static s64 viv_sock_connect_dial(struct Proc *p, struct viv_socktab *tab,
                                 u64 fd_raw, const struct viv_sock *e,
                                 const u8 ip4[4], u16 port) {
    rights_t want = (e->state == VIV_SOCK_CONNECTING) ? 0 : RIGHT_WRITE;
    bool connected;
    s64  err;
    struct Spoor *ctl = viv_sock_pin_ctl(p, tab, fd_raw, e, want, &connected, &err);
    if (!ctl) {
        // Connected meanwhile by a peer thread: a CONNECTING row's wait is over
        // (Linux's blocking retry returns once the handshake completes), and a
        // FRESH one's connect() meets a connected socket.
        if (connected) return (e->state == VIV_SOCK_CONNECTING) ? 0 : -(s64)T_E_ISCONN;
        return err;
    }
    s64 rc = viv_sock_connect_dial_on(p, tab, fd_raw, ctl, e, ip4, port);
    spoor_clunk(ctl);
    return rc;
}

// A CONNECTING row is a connect() a caught signal interrupted, and POSIX has
// that connection "established asynchronously": a guest may poll for it and
// then use the socket without calling connect() again (CPython does). Linux's
// send and recv wait for the handshake before they move data
// (sk_stream_wait_connect), so every call that uses the socket finishes the
// connect first -- the wait on the dial already made, then the swap onto data.
// The wait is interruptible exactly when the calling call is, and the flag is
// the call's again afterwards, for the call's own wait. On success `e` is
// re-read; any row but CONNECTING is left alone.
static s64 viv_sock_finish_connect(struct Proc *p, struct viv_socktab *tab,
                                   u64 fd_raw, struct viv_sock *e) {
    static const u8 unused_peer[4] = { 0, 0, 0, 0 };   // the row carries its own
    if (e->state != VIV_SOCK_CONNECTING) return 0;
    bool intr = current_thread()->note_interruptible;
    s64  r    = viv_sock_connect_dial(p, tab, fd_raw, e, unused_peer, 0);
    current_thread()->note_interruptible = intr;
    if (r < 0) return r;
    return viv_sock_row(p, tab, fd_raw, e);
}

// read(), write(), their vector and positioned forms on a socket fd reach the
// file the fd names, and a CONNECTING socket's fd still names ctl -- so they
// finish the connect first, as the send and recv shells do. Every other fd is
// untouched.
static s64 viv_sock_finish_before_io(struct Proc *p, u64 fd_raw) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    if (!tab || !viv_socktab_get(tab, (s32)(s64)fd_raw, &e)) return 0;
    return viv_sock_finish_connect(p, tab, fd_raw, &e);
}

// A small read of a /net file that installs no guest descriptor: one borrowed
// for it could fail for want of a slot, and a peer thread could see it. The file
// is a private Spoor from the resolution core every open uses, read through the
// gates a read of an fd passes. Bytes read, or a negative errno.
static s64 viv_kpath_read(struct Proc *p, const char *path, u32 plen, u8 *buf, u64 len) {
    struct Spoor *s;
    rights_t      r;
    s64 rc = sys_open_private(p, path, plen, 0u /* OREAD */, &s, &r);
    if (rc < 0) return rc;
    s64 n = spoor_read_on(s, buf, len, false, 0);
    spoor_clunk(s);
    return n;
}

// SO_ERROR on a CONNECTING socket: whether the interrupted connect has failed
// since. netd's status file says whether the handshake is still in flight; if
// it is, the answer is 0, as Linux's is while a connect is in progress, and
// nothing waits. Once it has resolved, the data open answers at once, and
// finishing the connect turns a failed dial into the error this reports -- the
// ECONNREFUSED or ETIMEDOUT a poll-then-SO_ERROR caller must see. A status file
// that cannot be read counts as in flight, since getsockopt must never block.
static s32 viv_sock_pending_error(struct Proc *p, struct viv_socktab *tab, u64 fd_raw) {
    struct viv_sock e;
    if (!viv_socktab_get(tab, (s32)(s64)fd_raw, &e) || e.state != VIV_SOCK_CONNECTING)
        return 0;
    char path[64];
    u32  plen = viv_net_path(path, sizeof(path), (enum viv_net_proto)e.proto, true,
                             e.n, "status");
    if (plen == 0) return 0;
    char st[16] = { 0 };
    s64  got = viv_kpath_read(p, path, plen, (u8 *)st, sizeof(st));
    bool in_flight = got < 4 ||    // Syn-Sent, Syn-Received
                     (st[0] == 'S' && st[1] == 'y' && st[2] == 'n' && st[3] == '-');
    if (in_flight) return 0;
    s64 r = viv_sock_finish_connect(p, tab, fd_raw, &e);
    return (r < 0) ? (s32)(-r) : 0;
}

static s64 viv_sock_connect(struct Proc *p, u64 fd_raw, u64 addr_va, u64 addrlen) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;   // snapshot: proto/n are immutable, the rest read-once
    { s64 rr = viv_sock_connect_row(p, tab, fd_raw, &e); if (rr < 0) return rr; }

    // Copy the sockaddr into kernel memory before looking at it -- the parse is
    // pure and must never read user memory twice (a peer thread rewriting it
    // between the family check and the address read is the classic TOCTOU).
    if (addrlen == 0 || addrlen > 128)                  return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(addr_va, addrlen))       return -(s64)T_E_FAULT;
    u8 sa[128];
    for (u64 i = 0; i < addrlen; i++) {
        if (uaccess_load_u8(addr_va + i, &sa[i]) != 0)  return -(s64)T_E_FAULT;
    }

    u8  ip4[4] = { 0, 0, 0, 0 };
    u16 port   = 0;
    if (e.state != VIV_SOCK_CONNECTING &&
        !vivarium_sockaddr_in_parse(sa, addrlen, ip4, &port)) {
        // Wrong family is EAFNOSUPPORT; a short/degenerate address is EINVAL.
        // Telling them apart matters: a guest that gets EINVAL for an AF_INET6
        // address retries it. F6a: read sa[1] only when it was copied -- a 1-byte
        // addr has no family word (viv_copy_sockaddr fills only sa[0..addrlen)).
        if (addrlen < 2) return -(s64)T_E_INVAL;
        u16 fam = (u16)((u16)sa[0] | ((u16)sa[1] << 8));
        return (fam != 2) ? -(s64)T_E_AFNOSUPPORT : -(s64)T_E_INVAL;
    }
    return viv_sock_connect_dial(p, tab, fd_raw, &e, ip4, port);
}

// Copy a guest sockaddr into kernel memory. Shared by connect/bind, and for the
// same reason both need it: the parse must never read user memory twice, or a
// peer thread could rewrite the family between the check and the address read.
static s64 viv_copy_sockaddr(u64 addr_va, u64 addrlen, u8 *out /* [128] */) {
    if (addrlen == 0 || addrlen > 128)            return -(s64)T_E_INVAL;
    if (!sys_validate_user_buf(addr_va, addrlen)) return -(s64)T_E_FAULT;
    for (u64 i = 0; i < addrlen; i++)
        if (uaccess_load_u8(addr_va + i, &out[i]) != 0) return -(s64)T_E_FAULT;
    return 0;
}

// bind(fd, addr, addrlen).
//
// REMEMBERED, NOT WRITTEN. netd has no `bind` ctl verb at all -- a local
// endpoint reaches it only as the argument of `announce` (a server) and is
// simply unavailable to a client. So bind records the request, and listen()
// spends it. That is the same shape the pouch boundary-line arrived at.
//
// The visible consequence is that a bind to a port already in use SUCCEEDS
// here and fails later at listen(), where netd's announce is refused. Linux
// reports EADDRINUSE from bind. That is a DEGRADED answer -- the error moves,
// it does not vanish -- and it is recorded as one in VIVARIUM.md section 9.
static s64 viv_sock_bind(struct Proc *p, u64 fd_raw, u64 addr_va, u64 addrlen) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd_raw, &e); if (lr < 0) return lr; }
    if (e.state != VIV_SOCK_FRESH)     return -(s64)T_E_INVAL;

    u8  sa[128];
    s64 rc = viv_copy_sockaddr(addr_va, addrlen, sa);
    if (rc < 0) return rc;

    // The PERMISSIVE parse: bind(0.0.0.0:0) is an ordinary request, not the
    // malformed address connect() would refuse.
    u8  ip4[4];
    u16 port = 0;
    if (!vivarium_sockaddr_in_parse_any(sa, addrlen, ip4, &port)) {
        if (addrlen < 2) return -(s64)T_E_INVAL;   // F6a: no family word to read
        u16 fam = (u16)((u16)sa[0] | ((u16)sa[1] << 8));
        return (fam != 2) ? -(s64)T_E_AFNOSUPPORT : -(s64)T_E_INVAL;
    }

    u32 baddr = ((u32)ip4[0] << 24) | ((u32)ip4[1] << 16)
              | ((u32)ip4[2] << 8)  |  (u32)ip4[3];
    // Keyed on the snapshot (e.n): a bind that raced a peer close+reuse of this
    // fd writes nowhere, and reports the fd is no longer the socket it named.
    if (!viv_socktab_set_bound(tab, (s32)(s64)fd_raw, e.epoch, baddr, port))
        return -(s64)T_E_NOTSOCK;
    return 0;
}

// listen(fd, backlog).
//
// Writes `announce` to ctl -- which the fd still IS, and stays: unlike connect,
// listen performs NO swap. The listening fd must remain ctl because that is
// what accept() re-walks from and what holds the listener's reference.
//
// `backlog` is dropped. netd owns its accept queue (depth 1 today) and offers
// no way to ask for another, so honouring the number is not possible; Linux
// itself treats the value as a hint and silently clamps it to a system
// maximum, so a caller cannot distinguish this from an ordinary clamp.
// getsockopt(fd, level, optname, optval, optlen) -- the (SOL_SOCKET, SO_ERROR)
// point only; the decide declines everything else back to the T2-ENOSYS path
// so those options behave exactly as they did under the blanket refusal.
//
// The answer is 0 for every socket but a CONNECTING one: a connect() that ran
// to its end returned its own failure, which is exactly the connect-verification
// purpose the row exists for. A CONNECTING socket's interrupted connect reports
// its outcome here once netd has one (viv_sock_pending_error). The ONE gap
// (holotype F2, shipped narrowed per the header): an
// error netd latches ASYNCHRONOUSLY (a connected-UDP/ICMP local send failure)
// is not consulted, so a guest that sees POLLERR on such a socket then reads
// SO_ERROR gets 0 -- latent at v1.0, filed as the netd-errno arc. The full
// boundary + the NONBLOCK revisit: vivarium_getsockopt_decide's header.
//
// optlen is value-result (int): read it, require room for the int, write the
// value + the 4 back. A caller passing less than 4 gets EINVAL rather than a
// truncated write.
static s64 viv_sock_getsockopt(struct Proc *p, u64 fd_raw, u64 level,
                               u64 optname, u64 optval_va, u64 optlen_va) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    { s64 lr = viv_sock_row(p, tab, fd_raw, NULL); if (lr < 0) return lr; }

    s32 err = 0;
    if (!vivarium_getsockopt_decide(level, optname, &err))
        return -(s64)err;

    // The byte-wise uaccess helpers assume a validated user VA (uaccess.S:
    // "the caller is responsible for VA-range validation") -- and the fault
    // fixup only engages BELOW UACCESS_USER_VA_TOP, so an unchecked kernel VA
    // here would silently write kernel memory (mapped) or extinct the box
    // (unmapped), reachable by any phenotype Proc. Validate both spans first,
    // exactly as every sibling shell does before its own load/store. This also
    // rejects the top-of-address-space `va + 4` wrap.
    if (!sys_validate_user_buf(optlen_va, 4)) return -(s64)T_E_FAULT;
    if (!sys_validate_user_buf(optval_va, 4)) return -(s64)T_E_FAULT;

    u32 olen = 0;
    if (viv_load_u32(optlen_va, &olen) != 0) return -(s64)T_E_FAULT;
    // optlen is a C `int`: Linux (sk_getsockopt) rejects a negative length
    // with EINVAL before anything else. Match it (R2-F5) -- otherwise
    // (socklen_t)-1 reads as 0xFFFFFFFF >= 4 and we would serve a length Linux
    // refuses. The olen < 4 gate below then covers 0..3 (stricter than Linux's
    // truncate-and-succeed there -- the deliberate delta named in the header).
    if ((s32)olen < 0)                       return -(s64)T_E_INVAL;
    if (olen < 4)                            return -(s64)T_E_INVAL;
    s32 soerr = viv_sock_pending_error(p, tab, fd_raw);
    if (viv_store_u32(optval_va, (u32)soerr) != 0) return -(s64)T_E_FAULT;
    if (viv_store_u32(optlen_va, 4) != 0)    return -(s64)T_E_FAULT;
    return 0;
}

// A caller's vector, judged whole before a byte moves, as Linux's import_iovec does:
// 0 with the entry count and the room of all entries together, else EINVAL (more than
// `most` entries, or lengths past SSIZE_MAX) or EFAULT. The lengths come first: no address
// is good for a length that no answer can say, so such an entry must not hide the sum. The
// array's own span is checked before it is read: the uaccess fixup recovers a fault in the
// user half only, so a kernel address there would end the kernel. An entry of no
// bytes names no memory, and its base is not looked at.
//
// Nothing is kept of the entries (1024 of them are a kernel stack's worth), so
// sys_user_move reads them again and trusts none.
static s64 sys_vector_check(u64 vec_va, u64 count_raw, u32 most, u32 *count, u64 *total) {
    *total = 0;
    if (count_raw > most)                            return -(s64)T_E_INVAL;
    *count = (u32)count_raw;                  // width: at most `most`, a u32
    bool away = false;
    if (!sys_validate_user_buf(vec_va, (u64)*count * sizeof(struct t_vec)))
        return -(s64)T_E_FAULT;
    for (u32 i = 0; i < *count; i++) {
        struct t_vec e;
        if (uaccess_copy_in(&e, vec_va + (u64)i * sizeof(e), sizeof(e)) != 0)
            return -(s64)T_E_FAULT;
        if (!vivarium_writev_accumulate(total, e.len)) return -(s64)T_E_INVAL;
        if (!sys_validate_user_buf(e.base, e.len))   away = true;
    }
    return away ? -(s64)T_E_FAULT : 0;
}

// The datagram send past the destination's parse, given it as a kernel address:
// one write of the header that names it and the payload behind (NET-DESIGN 3.5).
// The pin on the socket's own ctl -- the guest fd, still ctl for a FRESH socket,
// proved to be the one this row was claimed with -- is held through the send: it
// is a fid on connection N, so netd cannot hand N to another socket while the
// data file is opened by path below.
static s64 viv_sock_dgram_send(struct Proc *p, struct viv_socktab *tab,
                               const struct viv_sock *e, u64 fd_raw,
                               u64 buf_va, u64 len, const u8 ip4[4], u16 port) {
    // One byte over the limit is enough for netd to refuse it with EMSGSIZE.
    if (len > (u64)P9_DATAGRAM_MAX + 1) len = (u64)P9_DATAGRAM_MAX + 1;
    if (len != 0 && !sys_validate_user_buf(buf_va, len)) return -(s64)T_E_FAULT;

    bool connected;
    s64  rc;
    struct Spoor *ctl = viv_sock_pin_ctl(p, tab, fd_raw, e, RIGHT_WRITE, &connected, &rc);
    if (!ctl) {
        // A peer thread's connect() won the socket meanwhile: EISCONN, what
        // vivarium_sendto_decide answers a destination on a socket past FRESH.
        return connected ? -(s64)T_E_ISCONN : rc;
    }

    // Staged whole or not at all: a datagram is never cut to the memory at hand.
    u64 total = P9_DATA_ADDR_LEN + len;
    struct sys_stage st;
    u8 *msg = sys_stage_take(p, &st, NULL, total, /*shortens=*/false);
    struct Spoor *dsp = NULL;
    if (!msg) {
        rc = -(s64)T_E_NOMEM;
        goto out;
    }
    vivarium_dgram_header_put(msg, ip4, port);
    if (len != 0 && uaccess_copy_in(msg + P9_DATA_ADDR_LEN, buf_va, len) != 0) {
        rc = -(s64)T_E_FAULT;
        goto out;
    }
    rc = viv_sock_resolve(p, (enum viv_net_proto)e->proto, e->n, "data", &dsp);
    if (rc < 0) goto out;
    rc = spoor_write_on(dsp, msg, total, true, (s64)P9_DATA_ADDR);
    if (rc >= 0) rc = (rc == (s64)total) ? (s64)len : -(s64)T_E_IO;
out:
    spoor_clunk(dsp);
    sys_stage_drop(p, &st);
    spoor_clunk(ctl);
    if (rc < 0) return rc;

    // recvmsg reads an unconnected socket only once it has sent, for only then
    // has it a port. Keyed on the snapshot (e->epoch): a datagram that raced a
    // peer close+reuse of this fd records nowhere.
    u32 raddr = ((u32)ip4[0] << 24) | ((u32)ip4[1] << 16)
              | ((u32)ip4[2] << 8)  |  (u32)ip4[3];
    (void)viv_socktab_record_remote(tab, (s32)(s64)fd_raw, e->epoch, raddr, port);
    return rc;
}

// The connectionless UDP datagram send (N-2a). The guest fd stays `ctl` and the
// conversation has no peer, so res_msend can query several nameservers on one
// socket and hear every one of them.
static s64 viv_sock_dgram_sendto(struct Proc *p, struct viv_socktab *tab,
                                 const struct viv_sock *e, u64 fd_raw,
                                 u64 buf_va, u64 len, u64 addr_va, u64 addrlen) {
    // A CONSTRAINED bind is only recorded (viv_sock_bind), never announced, so a
    // socket bound to a specific source port would send from another one. Refuse
    // it, exactly as connect() does (the same OPNOTSUPP). An UNCONSTRAINED bind (0.0.0.0:0 --
    // what musl's resolver does) leaves both fields 0 and proceeds.
    if (e->bound_port != 0 || e->bound_addr != 0) return -(s64)T_E_OPNOTSUPP;

    // Copy the destination into kernel memory before parsing (viv_copy_sockaddr
    // is the connect/bind TOCTOU-safe copy: a peer thread cannot rewrite the
    // family between the check and the address read).
    u8  sa[128];
    s64 rc = viv_copy_sockaddr(addr_va, addrlen, sa);
    if (rc < 0) return rc;
    u8  ip4[4];
    u16 port = 0;
    if (!vivarium_sockaddr_in_parse(sa, addrlen, ip4, &port)) {
        if (addrlen < 2) return -(s64)T_E_INVAL;   // F6a: no family word to read
        u16 fam = (u16)((u16)sa[0] | ((u16)sa[1] << 8));
        return (fam != 2) ? -(s64)T_E_AFNOSUPPORT : -(s64)T_E_INVAL;
    }
    return viv_sock_dgram_send(p, tab, e, fd_raw, buf_va, len, ip4, port);
}

// sendto(fd, buf, len, flags, addr, addrlen) / recvfrom(fd, buf, len, flags,
// addr, addrlen). Two served shapes:
//   * NO addr -- the connected send()/recv() (musl's send/recv ARE these numbers
//     on aarch64). The data movement DELEGATES to the native write/read handlers
//     on the guest fd (for a CONNECTED socket that fd IS `data`) -- same staging,
//     weft fast-path, short-op semantics, and #844 lifecycle a T1-renumbered
//     write()/read() would get.
//   * WITH addr -- the UDP datagram sendto (N-2a), handled above.
// `p` is used for the socktab screen; the native handlers re-derive it from
// current_thread, the same Proc (this shell runs on the calling thread).
static s64 viv_sock_sendto(struct Proc *p, u64 fd_raw, u64 buf_va, u64 len,
                           u64 flags, u64 addr_va, u64 addrlen) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd_raw, &e); if (lr < 0) return lr; }
    { s64 fr = viv_sock_finish_connect(p, tab, fd_raw, &e); if (fr < 0) return fr; }

    s32 err = 0;
    if (!vivarium_sendto_decide((enum viv_net_proto)e.proto, e.state, flags,
                                addr_va, addrlen, &err))
        return -(s64)err;

    if (addr_va == 0 && addrlen == 0)
        return sys_write_handler(fd_raw, buf_va, len);

    return viv_sock_dgram_sendto(p, tab, &e, fd_raw, buf_va, len, addr_va, addrlen);
}

static s64 viv_sock_recvfrom(struct Proc *p, u64 fd_raw, u64 buf_va, u64 len,
                             u64 flags, u64 addr_va) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd_raw, &e); if (lr < 0) return lr; }
    { s64 fr = viv_sock_finish_connect(p, tab, fd_raw, &e); if (fr < 0) return fr; }

    s32 err = 0;
    if (!vivarium_recvfrom_decide(e.state, flags, addr_va, &err))
        return -(s64)err;

    return sys_read_handler(fd_raw, buf_va, len);
}

// recvmsg(fd, msghdr, flags) (N-2b): one read of the conversation, scattered over
// the guest's vector. A datagram names its sender in msg_name as a byte-exact
// sockaddr_in -- the recorded remote of a CONNECTED socket, the datagram's own
// header otherwise -- the shape musl's res_msend memcmp's against the nameserver
// it queried (res_msend.c:216), so any deviation makes DNS silently drop the
// reply. A stream has no sender to name, as on Linux. Every user access (the
// msghdr, each entry, the scatter, the fields written back) is bounded by
// sys_validate_user_buf before it runs: the getdents64 P0 class.
static s64 viv_sock_recvmsg(struct Proc *p, u64 fd_raw, u64 msg_va, u64 flags) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    struct Spoor *ctl = NULL, *dsp = NULL;
    struct sys_stage st = { .heap = NULL };
    s64 rc;
    // An unconnected socket's `data` is opened by its number below, and the number is
    // this socket's only while a file of it is open: its ctl, held to the end as the
    // send holds it. A peer thread's connect may win the socket first; it is read as
    // what it is then.
    for (;;) {
        rc = viv_sock_row(p, tab, fd_raw, &e);
        if (rc < 0) return rc;
        rc = viv_sock_finish_connect(p, tab, fd_raw, &e);
        if (rc < 0) return rc;
        s32 derr = 0;
        if (!vivarium_recvmsg_decide(e.state, flags, e.remote_port != 0, &derr))
            return -(s64)derr;
        if (e.state == (u8)VIV_SOCK_CONNECTED) break;
        bool connected;
        ctl = viv_sock_pin_ctl(p, tab, fd_raw, &e, RIGHT_READ, &connected, &rc);
        if (ctl) break;
        if (!connected) return rc;
    }

    // Copy the whole msghdr in (validated). No uaccess_load_u64 exists, and one
    // staged copy is easier to reason about than seven field loads; the fault
    // fixup makes a read of memory a peer thread unmapped a clean -EFAULT.
    struct viv_linux_msghdr mh;
    rc = -(s64)T_E_FAULT;
    if (!sys_validate_user_buf(msg_va, sizeof(mh)) ||
        uaccess_copy_in(&mh, msg_va, sizeof(mh)) != 0) goto out;

    // The socktab fields this path reads (e.state, e.remote_*) came from ONE
    // snapshot under the lock (viv_socktab_get above) -- N-3's socktab lock -- so
    // a peer thread's concurrent sendto/connect on this fd cannot tear them
    // between the decide here and the msg_name writeback below; both read the
    // same coherent copy. The data file an unconnected socket reads below is a
    // private Spoor (NP-5b), outside the guest's fd space, so a peer thread can
    // neither close it nor be handed its number.
    //
    // F3: validate msg_name UP FRONT, before a datagram is consumed. Linux checks
    // the address buffer before the receive, so a bad msg_name must fail EFAULT
    // without eating a datagram (which the netd read below cannot un-consume).
    if (mh.msg_name != 0 && mh.msg_namelen > 0) {
        u32 want = (mh.msg_namelen < 16u) ? mh.msg_namelen : 16u;
        if (!sys_validate_user_buf(mh.msg_name, want)) goto out;
    }

    struct sys_user u = { .va = mh.msg_iov };
    u64 total;
    // Too long a vector is EMSGSIZE here and EINVAL to readv, on Linux too.
    if (mh.msg_iovlen > (u64)VIV_UIO_MAXIOV) { rc = -(s64)T_E_MSGSIZE; goto out; }
    rc = sys_vector_check(mh.msg_iov, mh.msg_iovlen, VIV_UIO_MAXIOV, &u.iovcnt, &total);
    if (rc < 0) goto out;

    // What is read: as much as there is room for, and of a datagram one byte more,
    // which comes when it is longer than that. A datagram is taken even with no
    // room at all; a stream with no room is not asked. An unconnected socket hears
    // anybody, so its datagram brings its sender, in the header before it.
    const bool dgram = e.proto == (u8)VIV_NET_UDP;
    const bool heard = e.state != (u8)VIV_SOCK_CONNECTED;
    const u32  hdr   = heard ? P9_DATA_ADDR_LEN : 0;
    const u64  most  = dgram ? (u64)P9_DATAGRAM_MAX : SYS_RW_CONV;
    const u64  room  = (total < most) ? total : most;
    u64        ask   = hdr + room + (dgram ? 1u : 0u);

    // One netd read is one datagram, so it is staged whole or not at all. Of a stream
    // a page will do.
    const bool shortens = !dgram && ask > PAGE_SIZE;
    u8 *msg = sys_stage_take(p, &st, NULL, ask, shortens);
    if (!msg && shortens) {
        ask = PAGE_SIZE;
        msg = sys_stage_take(p, &st, NULL, ask, false);
    }
    s64 got = 0;
    if (!msg) {
        rc = -(s64)T_E_NOMEM;
        goto out;
    }
    // An unconnected socket's fd is still `ctl`: a private data Spoor for this read.
    if (heard)
        rc = viv_sock_resolve(p, (enum viv_net_proto)e.proto, e.n, "data", &dsp);
    else if (!(dsp = sys_lookup_rw_handle(p, sys_hidx_arg(fd_raw), RIGHT_READ)))
        rc = -(s64)T_E_BADF;
    if (rc < 0) goto out;
    if (ask != 0) got = spoor_read_on(dsp, msg, ask, heard, (s64)P9_DATA_ADDR);
    // A nonblocking socket's empty read is netd's own EAGAIN: its connection is in
    // netd's nonblocking mode (NP-5c). So 0 bytes is the end of a stream or an
    // empty datagram, whatever the socket's mode.
    if (got < 0) { rc = got; goto out; }

    u32 name_addr = e.remote_addr;
    u16 name_port = dgram ? e.remote_port : 0;       // 0: nobody to name
    if (heard && got == 0) {
        name_port = 0;                               // no header: no datagram
    } else if (heard) {
        u8 from[4];
        if (got < (s64)hdr || !vivarium_dgram_header_get(msg, from, &name_port)) {
            rc = -(s64)T_E_IO;                       // not netd's own form
            goto out;
        }
        name_addr = ((u32)from[0] << 24) | ((u32)from[1] << 16)
                  | ((u32)from[2] << 8)  |  (u32)from[3];
        got -= (s64)hdr;
    }
    s32 outflags = 0;
    if ((u64)got > room) {
        got      = (s64)room;
        outflags = VIV_MSG_TRUNC;
    }

    rc = -(s64)T_E_FAULT;
    if (sys_user_move(&u, msg + hdr, (u64)got, /*in=*/false) != (u64)got) goto out;

    // The value-result fields, on every success, as Linux writes them: the length
    // of the name is its own, however much of it the buffer took, and is written
    // only beside a buffer. No ancillary data is served.
    if (mh.msg_name != 0) {
        u8  sabuf[16];
        u32 salen = 0;
        if (name_port != 0) {
            const u8 ip4[4] = { (u8)(name_addr >> 24), (u8)(name_addr >> 16),
                                (u8)(name_addr >> 8),  (u8)(name_addr) };
            salen = vivarium_sockaddr_in_build(sabuf, sizeof(sabuf), ip4, name_port);
        }
        u32 copy = (mh.msg_namelen < salen) ? mh.msg_namelen : salen;
        if (!sys_validate_user_buf(mh.msg_name, copy) ||
            uaccess_copy_out(mh.msg_name, sabuf, copy) != 0 ||
            uaccess_copy_out(msg_va + offsetof(struct viv_linux_msghdr, msg_namelen),
                             &salen, sizeof(salen)) != 0) goto out;
    }
    const u64 no_control = 0;
    if (uaccess_copy_out(msg_va + offsetof(struct viv_linux_msghdr, msg_controllen),
                         &no_control, sizeof(no_control)) != 0 ||
        uaccess_copy_out(msg_va + offsetof(struct viv_linux_msghdr, msg_flags),
                         &outflags, sizeof(outflags)) != 0) goto out;
    rc = got;
out:
    spoor_clunk(dsp);
    sys_stage_drop(p, &st);
    spoor_clunk(ctl);
    return rc;
}

static s64 viv_sock_listen(struct Proc *p, u64 fd_raw, u64 backlog) {
    (void)backlog;
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd_raw, &e); if (lr < 0) return lr; }

    s32 err = 0;
    if (!vivarium_listen_decide((enum viv_net_proto)e.proto,
                                (enum viv_sock_state)e.state,
                                e.bound_port, &err))
        return -(s64)err;      // err == 0 is the already-LISTENING success

    u8 ip4[4] = { (u8)(e.bound_addr >> 24), (u8)(e.bound_addr >> 16),
                  (u8)(e.bound_addr >> 8),  (u8)(e.bound_addr) };

    char cmd[48];
    u32  clen = vivarium_net_cmd_announce(cmd, sizeof(cmd), ip4, e.bound_port);
    if (clen == 0) return -(s64)T_E_INVAL;

    // The announce goes to the socket's own ctl, proved to be the one this row
    // was claimed with (viv_sock_pin_ctl), as connect's dial does.
    bool connected;
    s64  perr;
    struct Spoor *ctl = viv_sock_pin_ctl(p, tab, fd_raw, &e, RIGHT_WRITE, &connected, &perr);
    if (!ctl) {
        // A peer thread's connect() won the socket meanwhile: EINVAL, what
        // vivarium_listen_decide answers a CONNECTED socket.
        return connected ? -(s64)T_E_INVAL : perr;
    }
    // All-or-nothing, exactly as connect's dial verb -- see the note there.
    s64 w = spoor_write_on(ctl, (const u8 *)cmd, clen, false, 0);
    spoor_clunk(ctl);
    if (w != (s64)clen) {
        // netd refuses an announce for a port already listening, a socket
        // already open, or a port it will not take. EADDRINUSE is the one a
        // server actually branches on, and it is the likely cause.
        return -(s64)T_E_ADDRINUSE;
    }

    // Keyed on the snapshot (e.epoch): a listen that raced a peer close+reuse of
    // this fd transitions nowhere -- the socket the guest announced is gone.
    if (!viv_socktab_set_state(tab, (s32)(s64)fd_raw, e.epoch, VIV_SOCK_LISTENING))
        return -(s64)T_E_NOTSOCK;
    return 0;
}

// accept(fd, addr, addrlen) / accept4(fd, addr, addrlen, flags).
//
// Unlike connect, this SWAPS NOTHING: it returns a NEW fd, and that fd is the
// `data` Spoor itself, installed. So the sequence is a straight walk, every
// file a private Spoor until the install --
//
//   resolve(/net/tcp/N/listen)  BLOCKS; netd holds the Rlopen until a call
//                               lands, then REBINDS this fid onto the accepted
//                               connection's ctl and replies (net-3a)
//   read(that Spoor)         -> M, the accepted connection's number
//   resolve(/net/tcp/M/data) -> installed as the fd accept() returns
//   clunk(the listen Spoor)     M's ctl; data holds M's reference now
//
// The listener N is untouched throughout: netd re-arms it with a fresh socket
// during the swap, so it stays ANNOUNCED and the next accept() blocks again.
static s64 viv_sock_accept(struct Proc *p, u64 fd_raw, u64 addr_va,
                           u64 addrlen_va, u64 flags) {
    // accept4's flags (SOCK_NONBLOCK/SOCK_CLOEXEC) are refused, not masked, so
    // a guest asking for a nonblocking accepted socket never silently gets a
    // blocking one. socket() admits the same flags (N-1a), and musl answers
    // this EINVAL with accept + fcntl, whose F_SETFL socket arm carries
    // O_NONBLOCK to netd (NP-5c).
    if (flags != 0) return -(s64)T_E_INVAL;

    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd_raw, &e); if (lr < 0) return lr; }
    if (e.state != VIV_SOCK_LISTENING)    return -(s64)T_E_INVAL;

    // Ask BEFORE blocking. Past this point a real peer is connected, and
    // discovering a full table then would mean hanging up on it.
    if (!viv_socktab_has_room(tab))        return -(s64)T_E_MFILE;

    enum viv_net_proto proto = (enum viv_net_proto)e.proto;

    char path[64];
    u32  plen = viv_net_path(path, sizeof(path), proto, true, e.n, "listen");
    if (plen == 0) return -(s64)T_E_INVAL;

    // The descriptor's number is RESERVED before the block too, as Linux's
    // accept4 takes it: a full fd table answers EMFILE before a peer is
    // connected, and every step that can fail after the block -- the reads, the
    // row, the address copy-out -- runs before the install, so a failure
    // publishes nothing and its unwind touches only this call's own number.
    hidx_t dh = handle_reserve(p, 0);
    if (dh < 0)                            return dh;

    // Every file below stays a PRIVATE Spoor until the last step (NP-5): the new
    // connection's ctl, its remote file and its data file are resolved outside
    // the guest's fd table, so while the RPCs below sleep no number of the
    // guest's names any of them -- a peer thread (N-3) is neither handed a
    // temporary number nor able to swap a stranger into one. Only the data
    // Spoor is ever installed, as the fd accept() returns.
    //
    // THE BLOCK. Propagate the open's own errno rather than flattening it:
    // netd answers ENOMEM when its deferred-accept table is full, and ENOMEM is
    // a documented accept(2) error that a server can act on.
    struct Spoor *lsp;
    rights_t      lr;
    s64 lrc = sys_open_private(p, path, plen, 2u /* ORDWR */, &lsp, &lr);
    if (lrc < 0) {
        handle_unreserve(p, dh);
        return lrc;
    }
    // netd held that open until a call arrived: the connection is ours now, and
    // an EINTR from the reads and the data open below would hang it up.
    viv_wait_is_over();

    // The fid is now the ACCEPTED connection's ctl, so reading it yields M.
    u8  nbuf[16];
    s64 got = spoor_read_on(lsp, nbuf, sizeof(nbuf), false, 0);
    u32 m   = 0;
    if (got <= 0 || !vivarium_parse_conn_n((const char *)nbuf, (u32)got, &m)) {
        handle_unreserve(p, dh);
        spoor_clunk(lsp);
        return -(s64)T_E_IO;
    }

    // Read the peer endpoint BEFORE the ctl fd goes away -- not because ctl is
    // needed for it (remote is walked from the root), but because a failure
    // here should leave the connection tidy, and ctl is the handle that tidies.
    u8  rip[4] = {0, 0, 0, 0};
    u16 rport  = 0;
    bool have_peer = false;
    if (addr_va != 0 && addrlen_va != 0) {
        char rpath[64];
        u32  rlen = viv_net_path(rpath, sizeof(rpath), proto, true, m, "remote");
        if (rlen != 0) {
            struct Spoor *rsp;
            rights_t      rr;
            if (sys_open_private(p, rpath, rlen, 0u /* OREAD */, &rsp, &rr) == 0) {
                u8  rbuf[32];
                s64 rgot = spoor_read_on(rsp, rbuf, sizeof(rbuf), false, 0);
                if (rgot > 0)
                    have_peer = vivarium_parse_ipport((const char *)rbuf,
                                                      (u32)rgot, rip, &rport);
                spoor_clunk(rsp);
            }
        }
    }

    char dpath[64];
    u32  dlen = viv_net_path(dpath, sizeof(dpath), proto, true, m, "data");
    if (dlen == 0) {
        handle_unreserve(p, dh);
        spoor_clunk(lsp);
        return -(s64)T_E_INVAL;
    }
    struct Spoor *dsp;
    rights_t      dr;
    if (sys_open_private(p, dpath, dlen, 2u /* ORDWR */, &dsp, &dr) < 0) {
        handle_unreserve(p, dh);
        spoor_clunk(lsp);
        return -(s64)T_E_CONNABORTED;
    }
    if (dsp->qid.type & QTDIR) {      // as for socket()'s ctl
        handle_unreserve(p, dh);
        spoor_clunk(dsp);
        spoor_clunk(lsp);
        return -(s64)T_E_IO;
    }

    // data now holds M's reference, so ctl is disposable -- the same ledger
    // connect() relies on, and the reason a Linux socket can be ONE fd when the
    // Plan 9 connection is two files.
    spoor_clunk(lsp);

    // The connection's guest number is the reservation; until the install at
    // the end, dsp alone holds M, so clunking it on a failure frees M.
    s64 dfd = (s64)dh;
    s64 why = -(s64)T_E_FAULT;

    // Born CONNECTED in one lock hold -- the accepted fd IS `data`, so the row
    // has no ctl identity. Doing it in claim (rather than claim-then-set_state)
    // leaves no moment at which the row reads FRESH.
    if (!viv_socktab_claim(tab, (s32)dfd, proto, m, VIV_SOCK_CONNECTED, NULL)) {
        handle_unreserve(p, dh);
        spoor_clunk(dsp);                  // frees M
        return -(s64)T_E_MFILE;
    }

    // The peer address is a value-result parameter: *addrlen in is the caller's
    // buffer size, out is the FULL size, and a short buffer truncates. Failing
    // to write it would be a silent mistranslation -- a Linux server reads the
    // struct unconditionally -- so a failure here is reported, not ignored.
    // V-5d F2: EVERY exit from here unwinds the accept.
    //
    // The copy-out runs between the reservation and the install, as Linux's
    // accept4 orders it (move_addr_to_user, then fd_install; a failure goes to
    // fput + put_unused_fd). Returning EFAULT after an install would leave the
    // guest a descriptor it was never told the number of, holding one handle,
    // one socktab entry and one netd slot (of MAX_SLOTS, shared by every /net
    // client on the box); closing an installed descriptor by number to undo it
    // would close whatever a peer thread had put there by then. Here the
    // unwind drops the row keyed on this call's own reserved number, returns
    // the number, and clunks the data Spoor, which frees M.
    if (addr_va != 0 && addrlen_va != 0) {
        u32 cap = 0;
        // Byte-wise: the guest's addrlen pointer need not be aligned.
        if (!sys_validate_user_buf(addrlen_va, 4) ||
            viv_load_u32(addrlen_va, &cap) != 0)
            goto fault_unwind;

        // If `remote` could not be read we still return the fd -- the peer is
        // genuinely connected, and failing the accept would be worse than a
        // degraded address -- but the struct is written as 0.0.0.0:0 rather
        // than left holding the caller's stale bytes.
        static const u8 zero_ip[4] = {0, 0, 0, 0};
        u8  sa[16];
        u32 salen = vivarium_sockaddr_in_build(sa, sizeof(sa),
                                               have_peer ? rip : zero_ip,
                                               have_peer ? rport : 0);
        u32 wr = (cap < salen) ? cap : salen;
        if (wr != 0) {
            if (!sys_validate_user_buf(addr_va, wr)) goto fault_unwind;
            for (u32 i = 0; i < wr; i++)
                if (uaccess_store_u8(addr_va + i, sa[i]) != 0)
                    goto fault_unwind;
        }
        if (viv_store_u32(addrlen_va, salen) != 0) goto fault_unwind;
    }

    int irc = handle_install_reserved_file(p, dh, dr, dsp, /*cloexec=*/false);
    if (irc == 0) return dfd;
    why = irc;

fault_unwind:
    viv_socktab_drop(tab, (s32)dfd);
    handle_unreserve(p, dh);
    spoor_clunk(dsp);                 // M's last ref -> netd frees it
    return why;
}

// ppoll(fds, nfds, tmo_p, sigmask, sigsetsize) -> ready count.
//
// The pollfd ARRAY needs no conversion: <thylacine/poll.h> is deliberately
// Linux-shaped -- 8 bytes, fd at 0, events at 4, revents at 6, and the same
// POLLIN/POLLOUT/POLLERR/POLLHUP values. So the only translation is the FD, and
// only for a socket.
//
// WHY A SOCKET FD CANNOT BE POLLED DIRECTLY. A /net socket's fd names
// `/net/<proto>/N/data`, an ORDINARY dev9p file -- and dev9p reports an ordinary
// file as POSIX always-ready, which is correct for a file and useless for a
// socket. netd publishes readiness on a SIBLING, `/net/<proto>/N/ready`, whose
// qid carries the reserved QTPOLL bit; dev9p.poll probes exactly that bit, and a
// poll on it becomes a non-consuming readiness Tread that netd answers or
// defers. So a poll on the socket's own fd would return "ready" instantly and
// defeat the wait -- the exact bug the pouch boundary-line hit at net-6b-3, and
// it is the same bug here for the same reason.
//
// THE READY FILE IS POLLED AS A SPOOR, NEVER AS A GUEST FD (NP-5). A socket's
// readiness Spoor is opened on its first poll and cached in its socktab row --
// held OUTSIDE the guest's fd table, where no thread of the guest can see it,
// close it or be handed its number -- and the poll core takes it pre-resolved
// (sys_poll_for_proc_spoors) while kfds[i].fd keeps naming the guest's own
// socket. One per connection: the rows of a socket's dups share it. The cache
// lives exactly as long as the rows: close, a dup onto the number, exec and
// exit release each row's reference (vivarium.h, the readiness cache). It
// replaced a readiness fd opened per socket per call, which cost a Twalk +
// Tlopen + Tclunk each time and, once N-3 admitted peer threads, put a number
// in the guest's fd space that a peer could take over mid-poll -- whereupon the
// close-by-number afterwards closed the PEER's fd.
//
// Poll a pollfd array on the guest's behalf: pair each /net socket entry with
// its readiness Spoor, run the native poll over the pairs, and return with
// kfds[] holding the caller's own fds -- load-bearing for pselect6, which uses
// kfds[i].fd as the BIT INDEX to set in the caller's fd_set.
VISIBLE_IF_KERNEL_TESTS
s64 viv_poll_translated(struct Proc *p, struct pollfd *kfds, u64 nfds, s64 timeout_ms) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct Spoor *few_ready[POLL_FEW_NFDS], **ready = few_ready;  // per entry: a reference we own, or NULL
    s32           few_orig[POLL_FEW_NFDS],   *orig  = few_orig;   // per entry: the caller's fd
    u64           dense  = 0;
    s64           result = 0;

    if (nfds > POLL_FEW_NFDS) {
        ready = proc_call_alloc(p, nfds * sizeof(*ready));
        orig  = proc_call_alloc(p, nfds * sizeof(*orig));
        if (!ready || !orig) {
            proc_call_free(p, ready, nfds * sizeof(*ready));
            proc_call_free(p, orig, nfds * sizeof(*orig));
            return -(s64)T_E_NOMEM;
        }
    }

    for (u64 i = 0; i < nfds; i++) {
        ready[i] = NULL;
        orig[i]  = kfds[i].fd;
    }

    if (tab) {
        for (u64 i = 0; i < nfds; i++) {
            if (kfds[i].fd < 0) continue;          // caller-disabled entry
            struct viv_sock e;
            struct Spoor   *sp;
            if (!viv_socktab_ready_get(tab, kfds[i].fd, &e, &sp)) continue;   // ordinary file: as-is
            if (!sp) {
                char path[64];
                u32  plen = viv_net_path(path, sizeof(path),
                                         (enum viv_net_proto)e.proto, true, e.n,
                                         "ready");
                rights_t r;
                s64 rc = (plen == 0)
                             ? -1
                             : sys_open_private(p, path, plen, 0u /* OREAD */, &sp, &r);
                if (rc < 0 && stalk_shortage((int)-rc)) rc = -(s64)T_E_NOMEM;
                if (rc >= 0 && (sp->qid.type & QTDIR)) {      // as for socket()'s ctl
                    spoor_clunk(sp);
                    rc = -(s64)T_E_IO;
                }
                if (rc == -(s64)T_E_NOMEM || rc == -(s64)T_E_INTR) {
                    // V-5d F6: a SHORTAGE fails the whole call, as Linux's poll
                    // and select do (ENOMEM, whatever ran short: neither names
                    // EMFILE or ENFILE), rather than posing as a broken fd.
                    // So does a caught note that ended the open's wait: nothing is
                    // wrong with the socket, and the caller is owed its EINTR. A
                    // POLLNVAL here tells an event loop to close a live connection.
                    result = rc;
                    goto out;
                }
                if (rc < 0) {
                    // The socket is in the table but its readiness file will not
                    // open -- a dead connection, or a /net that went away. POLLNVAL
                    // is the POSIX answer for an fd that cannot be polled, and it
                    // is per-pollfd: one broken socket must not fail the call for
                    // the fds beside it (pselect6 then turns it into a whole-call
                    // EBADF, select's own contract).
                    kfds[i].fd = -1;
                    continue;
                }
                // Offer it to the cache; the second reference is the table's if
                // the offer lands. A row a peer closed or recycled meanwhile, or
                // filled first, or whose connection a dup's row cached first,
                // refuses it -- then this Spoor serves this call only and is
                // released with the rest.
                spoor_ref(sp);
                if (!viv_socktab_ready_install(tab, orig[i], e.epoch, sp))
                    spoor_clunk(sp);
            }
            ready[i] = sp;
        }
    }

    // A zero timeout is passed through as it is. Readiness for a /net socket
    // lives in netd, one RPC away, and the poll core asks for it with a
    // snapshot netd answers at once, so even a timeout-0 scan reports netd's
    // real verdict (ARCH 23.3).

    // V-5d F1: COMPACT AWAY THE CALLER-DISABLED ENTRIES BEFORE POLLING.
    //
    // Linux and the native poll disagree about a negative fd, and the
    // disagreement is total. poll(2): "If fd is negative, then the
    // corresponding events field is ignored and the revents field returns
    // zero" -- the entry is INERT and contributes nothing to the count. That is
    // how every fixed-array event loop disables a slot without compacting.
    // Thylacine's poll says the opposite and documents it (poll.h: "negative =>
    // POLLNVAL"): poll_resolve_one answers such an entry so, which is a
    // perfectly good NATIVE ABI and is not Linux's.
    //
    // Passing them through is therefore not a pass-through at all. ANY
    // caller-disabled entry makes ready_count > 0 on the first scan, the native
    // poll takes its fast path, and a ppoll asked to block forever RETURNS AT
    // ONCE with POLLNVAL on exactly the slots the caller had switched off -- a
    // hard spin, plus a revents a robust event loop reads as "this fd died".
    //
    // Subtracting them from the result afterwards would fix the count and the
    // revents and NOT the blocking, so they must not reach the native poll at
    // all. `orig` is the discriminator that makes this exact: orig[i] < 0 is
    // the CALLER's disable, while orig[i] >= 0 with kfds[i].fd < 0 is OURS
    // (a readiness file that would not open), and that one is still owed its
    // POLLNVAL. Compaction only ever moves an entry DOWN, its reference with
    // it, so the scatter can run high-to-low in place without clobbering.
    for (u64 i = 0; i < nfds; i++) {
        if (orig[i] < 0) continue;              // inert, per POSIX: it has no reference
        if (dense != i) {
            kfds[dense]  = kfds[i];
            ready[dense] = ready[i];
            ready[i]     = NULL;
        }
        dense++;
    }

    if (dense == 0) {
        // Every entry disabled: there is nothing to wait ON, but there is still
        // a timeout to wait FOR -- the same shape as nfds == 0, so it routes to
        // the same primitive rather than returning early.
        result = sys_poll_sleep_for(timeout_ms);
    } else {
        result = sys_poll_for_proc_spoors(p, kfds, dense, timeout_ms, ready);

        // Scatter the answers back to the slots the caller used, high-to-low:
        // the last of them belongs to the last entry that was not inert, and
        // every write lands at or above the read.
        u64 j = dense;
        for (u64 i = nfds; i-- > 0; )
            if (orig[i] >= 0) kfds[i] = kfds[--j];
    }

    // The inert entries report zero, which is the whole of Linux's contract for
    // them. Their fd is restored by the loop below like any other.
    for (u64 i = 0; i < nfds; i++) {
        if (orig[i] < 0) kfds[i].revents = 0;
    }

out:
    // Release our references and restore what the caller wrote -- on EVERY
    // path, so the caller's array never carries anything of ours back out.
    for (u64 i = 0; i < nfds; i++) {
        spoor_clunk(ready[i]);
        kfds[i].fd = orig[i];
    }
    if (nfds > POLL_FEW_NFDS) {
        proc_call_free(p, ready, nfds * sizeof(*ready));
        proc_call_free(p, orig, nfds * sizeof(*orig));
    }
    return result;
}

// Read a Linux `struct timespec *` into a native millisecond timeout, with NULL
// meaning "block indefinitely" (the native negative timeout). Shared by ppoll
// and pselect6, which take the identical argument.
static bool viv_timeout_from_timespec(u64 tmo_va, s64 *out_ms, s32 *out_err) {
    if (tmo_va == 0) { *out_ms = -1; return true; }

    // Linux's struct timespec is two 8-byte fields; t_timespec matches it
    // field-for-field, so this is a copy rather than a conversion.
    struct t_timespec ts;
    if (!sys_validate_user_buf(tmo_va, sizeof(ts)) ||
        uaccess_copy_in(&ts, tmo_va, sizeof(ts)) != 0) {
        *out_err = (s32)T_E_FAULT;
        return false;
    }
    return vivarium_timespec_to_ms(ts.tv_sec, ts.tv_nsec, out_ms, out_err);
}

// A wait's own mask, read and put in place right before the wait, with everything that
// could still refuse the call behind it (ARCH 8.8.3). 0 to go on. notes_wait_mask_end
// follows the wait, and does nothing if no mask went in.
static s64 viv_wait_mask_begin(u64 set_va, s64 timeout_ms) {
    if (set_va == 0) return 0;
    u64 want = 0;
    if (!sys_validate_user_buf(set_va, sizeof(u64)) || viv_load_u64(set_va, &want) != 0)
        return -(s64)T_E_FAULT;
    return notes_wait_mask_begin(current_thread(), viv_sigset_to_notemask(want, &g_viv_notebits),
                                 timeout_ms < 0);
}

static s64 viv_ppoll(struct Proc *p, u64 fds_va, u64 nfds, u64 tmo_va,
                     u64 sigmask_va, u64 sigsetsize) {
    s32 err = 0;
    if (!vivarium_ppoll_decide(nfds, sigmask_va, sigsetsize, &err)) return -(s64)err;

    s64 timeout_ms = -1;
    if (!viv_timeout_from_timespec(tmo_va, &timeout_ms, &err)) return -(s64)err;

    // nfds == 0 is Linux's "sleep for the timeout". The native poll rejects it
    // (deliberately -- see sys_poll_sleep_for), so it routes to the sleep rather
    // than declining as it did before V-5c-2.
    if (nfds == 0) {
        s64 slept = viv_wait_mask_begin(sigmask_va, timeout_ms);
        if (slept != 0) return slept;
        slept = sys_poll_sleep_for(timeout_ms);
        notes_wait_mask_end(current_thread(), slept);
        return slept;
    }

    struct pollfds a;
    s64 result = pollfds_in(p, &a, fds_va, nfds);
    if (result != 0) return result;

    result = viv_wait_mask_begin(sigmask_va, timeout_ms);
    if (result == 0) {
        result = viv_poll_translated(p, a.fds, nfds, timeout_ms);
        notes_wait_mask_end(current_thread(), result);
        if (result >= 0 && poll_writeback_revents(fds_va, a.fds, nfds) != 0)
            result = -(s64)T_E_FAULT;
    }
    pollfds_drop(p, &a);
    return result;
}

// pselect6(nfds, readfds, writefds, exceptfds, tmo, sigmask_and_size)
//   -> count of ready BITS.
//
// The conversion is entirely in kernel/vivarium.c and unit-driven; this shell is
// uaccess plus the poll call. The only judgement here is the ORDER, which is
// chosen so that a call destined to fail does so before touching anything:
// decide, then timeout, then read the sets, then translate-and-poll, and only
// then write the sets back.
//
// THE SIXTH ARGUMENT IS A POINTER TO A PAIR, not a mask. aarch64 caps a syscall
// at six registers and pselect6 needs seven things, so Linux packs the last two
// into `struct { const sigset_t *ss; size_t ss_len; }` and passes its address.
// A NULL sixth argument and a pair holding a NULL ss both mean no mask, and only a
// mask has its size looked at (Linux's set_user_sigmask).
static s64 viv_pselect6_sets(struct Proc *p, u32 nfds, u32 set_bytes, u8 *rd,
                             u8 *wr, u8 *ex, u64 rd_va, u64 wr_va, u64 ex_va,
                             u64 set_va, s64 timeout_ms);

static s64 viv_pselect6(struct Proc *p, u64 nfds_arg, u64 rd_va, u64 wr_va,
                        u64 ex_va, u64 tmo_va, u64 sigmask_va) {
    s32 err   = 0;
    u32 nfds  = 0;
    if (!vivarium_pselect6_decide(nfds_arg, handle_table_span(p), &nfds, &err))
        return -(s64)err;

    u64 set_va = 0;
    if (sigmask_va != 0) {
        u64 ss_len = 0;
        if (!sys_validate_user_buf(sigmask_va, 2u * sizeof(u64)) ||
            viv_load_u64(sigmask_va, &set_va) != 0 ||
            viv_load_u64(sigmask_va + sizeof(u64), &ss_len) != 0)
            return -(s64)T_E_FAULT;
        if (set_va != 0 && ss_len != sizeof(u64)) return -(s64)T_E_INVAL;
    }

    s64 timeout_ms = -1;
    if (!viv_timeout_from_timespec(tmo_va, &timeout_ms, &err)) return -(s64)err;

    // Only the bytes covering [0, nfds) are copied, in and out -- see
    // vivarium_fdset_bytes. Three sets of an fd_set's own size fit the stack; a
    // table that has grown past that takes them from the heap, as Linux's
    // core_sys_select does, in call pages: the wait may be for ever.
    u32 set_bytes = vivarium_fdset_bytes(nfds);
    u8  small[3 * VIV_FD_SET_BYTES];
    u8 *buf = small;
    if (set_bytes > VIV_FD_SET_BYTES) {
        buf = proc_call_alloc(p, 3u * (size_t)set_bytes);
        if (!buf) return -(s64)T_E_NOMEM;
    }
    s64 rc = viv_pselect6_sets(p, nfds, set_bytes, buf, buf + set_bytes,
                               buf + 2u * set_bytes, rd_va, wr_va, ex_va, set_va,
                               timeout_ms);
    if (buf != small) proc_call_free(p, buf, 3u * (size_t)set_bytes);
    return rc;
}

// The wait. Linux's do_select waits for a BIT, and 0 is the timeout's answer and nothing
// else's: a descriptor that answers and sets none leaves the wait, which goes on for the
// others and for what is left of the time. Each round drops one at least.
VISIBLE_IF_KERNEL_TESTS
s64 viv_select_wait(struct Proc *p, struct pollfd *kfds, u32 count, u32 set_bytes,
                    u8 *rd, u8 *wr, u8 *ex, s64 timeout_ms, u32 *bits) {
    u64 deadline = poll_deadline_at(timer_now_ns(), timeout_ms);
    s64 wait_ms  = timeout_ms;
    for (;;) {
        s32 err = 0;
        s64 answered = viv_poll_translated(p, kfds, count, wait_ms);
        if (answered < 0) return answered;
        if (!vivarium_pollfds_to_fdset(kfds, count, set_bytes, rd, wr, ex, bits, &err))
            return -(s64)err;
        if (*bits != 0 || answered == 0) return 0;

        vivarium_select_drop_answered(kfds, count);
        if (timeout_ms > 0) {
            u64 now = timer_now_ns();
            u64 left = now < deadline ? deadline - now : 0;
            wait_ms = (s64)(left / 1000000ull + (left % 1000000ull != 0u));
        }
    }
}

// pselect6 between its copies: the sets, set_bytes long and NULL where the caller gave
// none, become entries in `kfds` (room for select_room(nfds)), are waited for, and hold
// the answer. 0 and the count of bits, or -errno with the sets to be dropped.
static u32 select_room(u32 nfds) {
    return nfds < POLL_MAX_NFDS ? nfds : POLL_MAX_NFDS;
}

static s64 viv_pselect6_wait(struct Proc *p, struct pollfd *kfds, u32 nfds, u32 set_bytes,
                             u8 *rd, u8 *wr, u8 *ex, u64 set_va, s64 timeout_ms, u32 *bits) {
    s32 err   = 0;
    u32 count = 0;
    if (!vivarium_fdset_to_pollfds(rd, wr, ex, nfds, kfds, select_room(nfds), &count, &err))
        return -(s64)err;

    s64 result = viv_wait_mask_begin(set_va, timeout_ms);
    if (result != 0) return result;

    // No fd contributes: `select(0, NULL, NULL, NULL, &tv)`, the classic portable
    // sleep, and equally `select(n, ...)` with every set empty. The sets go back
    // all the same, and cleared: Linux copies FDS_BYTES(n) bytes out of a buffer
    // it zeroed, so a bit the caller set ABOVE nfds -- in range of the COPY even
    // though out of range of the SCAN -- comes home clear. The conversion of no
    // entries does exactly that.
    result = count != 0 ? viv_select_wait(p, kfds, count, set_bytes, rd, wr, ex, timeout_ms, bits)
                        : sys_poll_sleep_for(timeout_ms);
    notes_wait_mask_end(current_thread(), result);
    if (result < 0 || count != 0) return result;
    return vivarium_pollfds_to_fdset(kfds, 0, set_bytes, rd, wr, ex, bits, &err) ? 0 : -(s64)err;
}

// The call past its arguments: read the sets, wait, write them back. rd, wr and
// ex are set_bytes each, and nfds is within them.
static s64 viv_pselect6_sets(struct Proc *p, u32 nfds, u32 set_bytes, u8 *rd,
                             u8 *wr, u8 *ex, u64 rd_va, u64 wr_va, u64 ex_va,
                             u64 set_va, s64 timeout_ms) {
    for (u32 i = 0; i < set_bytes; i++) { rd[i] = 0; wr[i] = 0; ex[i] = 0; }

    struct { u64 va; u8 *buf; } sets[3] = {
        { rd_va, rd }, { wr_va, wr }, { ex_va, ex },
    };
    if (set_bytes != 0) {
        for (u32 s = 0; s < 3; s++) {
            if (sets[s].va == 0) continue;
            if (!sys_validate_user_buf(sets[s].va, set_bytes) ||
                uaccess_copy_in(sets[s].buf, sets[s].va, set_bytes) != 0)
                return -(s64)T_E_FAULT;
        }
    }

    // At most one entry a number, and no more than a poll takes.
    struct pollfds a;
    if (!pollfds_room(p, &a, select_room(nfds))) return -(s64)T_E_NOMEM;
    u32 bits = 0;
    s64 result = viv_pselect6_wait(p, a.fds, nfds, set_bytes, rd_va ? rd : NULL,
                                   wr_va ? wr : NULL, ex_va ? ex : NULL, set_va,
                                   timeout_ms, &bits);
    pollfds_drop(p, &a);
    if (result < 0) return result;

    // Write back last. A fault here has already consumed the wait, but the
    // caller's sets are its only channel for the answer, so there is nothing to
    // report but EFAULT -- the same position every copy-out syscall is in.
    for (u32 s = 0; s < 3; s++) {
        if (sets[s].va == 0) continue;
        for (u32 i = 0; i < set_bytes; i++) {
            if (uaccess_store_u8(sets[s].va + i, sets[s].buf[i]) != 0)
                return -(s64)T_E_FAULT;
        }
    }

    return (s64)bits;
}

// Measure a NUL-terminated user string, bounded by `max` bytes not counting the
// NUL. Unlike viv_measure_user_path, an EMPTY string is LEGAL here: `argv[i]`
// may be "" and a shell produces them (`cmd ""`), so a zero length is a value
// rather than an error.
static s64 viv_measure_user_str(u64 va, u32 max, u32 *len_out) {
    if (!len_out) return -(s64)T_E_INVAL;
    for (u32 i = 0; i <= max; i++) {
        if (!sys_validate_user_buf(va + i, 1))  return -(s64)T_E_FAULT;
        u8 b = 0;
        if (uaccess_load_u8(va + i, &b) != 0)   return -(s64)T_E_FAULT;
        if (b == '\0') { *len_out = i; return 0; }
    }
    // Linux answers E2BIG, and since #140 so do we -- the registry carries the
    // value now (appended under the #142 signoff by the commit that wired its
    // first consumer). This helper's only caller is the vivarium execve, so the
    // change is confined to a Linux-ABI row, where POSIX alignment is the
    // stated goal; the NATIVE SYS_EXECVE bounds still answer EINVAL, which is
    // its own deliberate ABI decision reserved to the #142 rollout.
    return -(s64)T_E_2BIG;
}

// Walk a Linux NULL-terminated `char *const v[]` in the guest's memory and
// repack it into ONE kernel blob of concatenated NUL-terminated strings plus a
// count -- the shape sys_execve_core takes.
//
// ONE implementation for argv and envp. They are the same walk with different
// bounds, and #140 is a standing demonstration of what writing it twice costs:
// the envp half of the frame builder was a copy of the argv half, so the bug
// had two homes and fixing either alone would have left the other.
//
// On success *out holds the blob, which the CALLER drops -- empty when the
// vector is absent or empty, which is not an error but the honest answer to
// `execve(p, argv, NULL)`: Linux gives that image an EMPTY environment, not an
// inherited one.
static s64 viv_pack_strv(struct Proc *p, u64 vec_va, u32 max_count, u32 max_data,
                         struct call_copy *out, u64 *len_out, u64 *count_out) {
    *out       = (struct call_copy){ 0 };
    *len_out   = 0;
    *count_out = 0;
    if (!vec_va) return 0;

    // PASS 1 -- count the elements and total their lengths. Only a total is
    // kept, not a per-element array: 512 lengths would be 2 KiB of kernel
    // stack next to the 1 KiB path buffer, and pass 2 does not need them (see
    // its cap below).
    u64 count = 0, total = 0;
    for (;;) {
        if (count > (u64)max_count)             return -(s64)T_E_2BIG;
        u64 sv = vec_va + count * 8u;
        if (!sys_validate_user_buf(sv, 8))      return -(s64)T_E_FAULT;
        u64 sp_ptr = 0;
        if (viv_load_u64(sv, &sp_ptr) != 0)     return -(s64)T_E_FAULT;
        if (sp_ptr == 0) break;                 // the NULL terminator
        u32 sl = 0;
        s64 r = viv_measure_user_str(sp_ptr, max_data, &sl);
        if (r != 0) return r;
        total += sl;
        if (total + count + 1u > (u64)max_data) return -(s64)T_E_2BIG;
        count++;
    }
    if (count == 0) return 0;

    u64 blob_len = total + count;               // one NUL per string
    out->size    = (size_t)blob_len;
    char *blob   = out->at = proc_call_alloc(p, out->size);
    if (!blob)                                  return -(s64)T_E_NOMEM;

    // PASS 2 -- copy. Every write is bounded by pass 1's measurement, NOT by
    // re-finding a NUL, because the strings live in the guest's own memory and
    // nothing here holds it still. A peer that lengthens a string between the
    // passes must not be able to overrun the buffer pass 1 sized; the same
    // submit-time-snapshot discipline I-30 applies to a shared ring. (No such
    // peer exists today -- a vfork parent is suspended and CLONE_THREAD is not
    // a row -- but the bound costs nothing and removes the class rather than
    // resting on that.)
    //
    // `cap` reserves one byte for each NUL still owed, so the terminator write
    // below can never be the byte that overflows.
    u64 w = 0;
    for (u64 i = 0; i < count; i++) {
        u64 sv = vec_va + i * 8u;
        u64 sp_ptr = 0;
        if (!sys_validate_user_buf(sv, 8) || viv_load_u64(sv, &sp_ptr) != 0) {
            call_copy_drop(p, out);
            return -(s64)T_E_FAULT;
        }
        u64 cap = blob_len - (count - i);
        u64 n = 0;
        while (w < cap) {
            u8 b = 0;
            if (!sys_validate_user_buf(sp_ptr + n, 1) ||
                uaccess_load_u8(sp_ptr + n, &b) != 0) {
                call_copy_drop(p, out);
                return -(s64)T_E_FAULT;
            }
            if (b == '\0') break;               // shortened since pass 1
            blob[w++] = (char)b;
            n++;
        }
        blob[w++] = '\0';                       // exactly `count` NULs, always
    }

    *len_out   = w;                             // == total + count unless a
                                                // string shortened mid-walk
    *count_out = count;
    return 0;
}

// execve(path, argv, envp) -- LINEAGE L-6a.
//
// The translation is the ARGUMENT SHAPE: Linux passes a NULL-terminated array
// of pointers to NUL-terminated strings; SYS_EXECVE takes one concatenated
// blob plus a count. So this walks argv and repacks it, which is the whole
// reason sys_execve_core exists (there is no user VA here to hand over).
//
// ENVP IS HONOURED SINCE #140. It used to be DECLINED when non-empty, under
// the argument-domain rule (V-2b section 4): a T2 row admits only argument
// values whose effect the native mechanism reproduces EXACTLY, and Linux's
// envp means "the new image's environment is exactly this", which the kernel
// could not produce at any layer -- the frame builder wrote a lone NULL for
// envp in both of its shapes, so a new image's `environ` was empty however the
// kernel was asked.
//
// The decline was also a DETECTOR, and it detected: at #151 a busybox ash
// spawning an external command tripped it with envc=2 and env0='SHLVL=1'. ash
// SYNTHESIZES SHLVL and PWD itself, so its envp is non-empty even starting
// from an empty environment and no container configuration avoids the arm --
// which made this the L-6c gate's last blocker and #140 the answer. The fix
// went where the detector said it would: the frame, not a weakening here.
static s64 viv_execve(struct exception_context *ctx, u64 path_va, u64 argv_va,
                      u64 envp_va) {
    u32 path_len = 0;
    s64 m = viv_measure_user_path(path_va, &path_len);
    if (m != 0) return m;
    // Not on the stack, as sys_execve_handler's is not: the exec's own frames come below it.
    struct Proc *p = current_thread()->proc;
    struct call_copy path, argv, env = { 0 };
    m = call_copy_in(p, &path, path_va, path_len, 1u);
    if (m != 0) return m;
    path.at[path_len] = '\0';

    // Both vectors through the same packer, with their own bounds. argv is
    // packed first only because a failure there costs less work; neither order
    // is required.
    u64 argv_len = 0, argc = 0;
    s64 r = viv_pack_strv(p, argv_va, SYS_SPAWN_ARGV_MAX, SYS_SPAWN_ARGV_DATA_MAX,
                          &argv, &argv_len, &argc);

    u64 env_len = 0, envc = 0;
    if (r == 0)
        r = viv_pack_strv(p, envp_va, EXEC_ENV_MAX, EXEC_ENV_DATA_MAX,
                          &env, &env_len, &envc);
    if (r == 0)
        r = sys_execve_core(ctx, path.at, path_len, argv.at, argv_len, argc,
                            env.at, env_len, envc);
    call_copy_drop(p, &path);
    call_copy_drop(p, &argv);
    call_copy_drop(p, &env);
    return r;
}

// wait4(pid, wstatus, options, rusage): x0..x3. LINEAGE L-6b.
//
// The row that lets a guest REAP what L-6a let it create. `wait_pid_for` is
// already a POSIX waitpid, so this is a MAP -- and the map is the work, because
// the option words look interchangeable and are not (vivarium.h has the
// collision in full).
static s64 viv_wait4(u64 pid_u, u64 wstatus_va, u64 options, u64 rusage_va) {
    struct viv_wait_opts o;
    if (vivarium_wait4_decide(options, rusage_va, &o) != VIV_TRANSLATED)
        return -(s64)T_E_NOSYS;                 // out of domain -> V-3 forwards

    // THE ONLY PLACE THAT NAMES BOTH VOCABULARIES. The pure layer said what was
    // asked in Linux's terms; the translation to Thylacine's happens here, and
    // the third line is the one that matters -- Linux's WCONTINUED is bit 8 and
    // Thylacine's WAIT_CONTINUED is bit 4.
    //
    // Linux always wants the packed word, so WAIT_PACKED is always asked for
    // (gcpark-b). Before it existed this row repacked a raw status itself when
    // no PTY-1e flag was passed, which could only ever say "exited": a child
    // that died of a note has raw status 1, and its signal is not in that word.
    int flags = WAIT_PACKED;
    if (o.nohang)    flags |= WAIT_WNOHANG;
    if (o.untraced)  flags |= WAIT_UNTRACED;
    if (o.continued) flags |= WAIT_CONTINUED;

    // Validate up-front, as the native handler does: a wait that reaps and THEN
    // faults on the status write has destroyed the child's exit code with
    // nothing left to report it.
    if (wstatus_va != 0 && !sys_validate_user_buf(wstatus_va, sizeof(int)))
        return -(s64)T_E_FAULT;

    // `pid` passes straight through: wait_pid_for's selectors ARE Linux's
    // (-1 any / >0 that child / 0 the caller's group / <-1 the group -pid).
    // Narrowed through s32 so a caller that left x0 zero-extended rather than
    // sign-extended is read identically -- the VIV_AT_FDCWD hazard, which is a
    // property of every `int` parameter in this ABI and not special to dirfd.
    int status = 0;
    int reaped = wait_pid_for((int)(s32)(u32)pid_u, flags, &status);

    // A caught note ended the wait (ARCH 8.8.3): EINTR, and the handler runs at
    // this call's tail.
    if (reaped == WAIT_PID_NOTEINTR) return -(s64)T_E_INTR;

    // -1 covers BOTH of wait_pid_for's failure conditions: no matching child,
    // and a #811 death-interrupted sleep. ECHILD for both is exact rather than
    // lossy -- the death path returns through the sync-from-EL0 tail where
    // el0_return_die_check is NORETURN on the die branch (vectors.S), so a
    // group-terminating Thread never carries a value back to EL0. There is no
    // observer that could tell the two apart.
    if (reaped < 0)  return -(s64)T_E_CHILD;
    if (reaped == 0) return 0;                  // WNOHANG, nothing ready

    if (wstatus_va != 0 && sys_store_user_int(wstatus_va, status) != 0)
        return -(s64)T_E_FAULT;
    return (s64)reaped;
}

// SYS_VECTOR_IO, and a guest's writev (#150) and readv (65), which differ in `most`: one
// call each way over the transfer the plain write and read are (spoor_rw_user). What the
// entries hold together is ONE write, and what they have room for ONE read: a datagram
// goes out whole, a short vector on a pipe is as atomic as a write of its bytes, and a
// pipe that holds just the first entry's bytes answers with those instead of waiting for
// the second's.
//
// The file is looked up once, before the vector as on Linux, and held: a peer
// thread that closes the number and opens another file on it meets no later step.
_Static_assert(sizeof(struct viv_linux_iovec) == sizeof(struct t_vec) &&
               __builtin_offsetof(struct viv_linux_iovec, len) == __builtin_offsetof(struct t_vec, len),
               "a guest's array is read as a t_vec one");
static s64 sys_vector_io(struct Proc *p, u64 fd, u64 vec_va, u64 count, u32 most,
                         bool write, bool positioned, s64 off) {
    if (positioned && off < 0)                       return -(s64)T_E_INVAL;
    struct rw_file f;
    if (!sys_lookup_rw_file(p, sys_hidx_arg(fd), write ? RIGHT_WRITE : RIGHT_READ, &f))
        return -(s64)T_E_BADF;
    struct sys_user u = { .va = vec_va };
    u64 total = 0;
    // #81: an O_PATH handle does no byte I/O, also none of no bytes.
    s64 rc = (f.c->flag & CWALKONLY) ? -(s64)T_E_BADF
                                   : sys_vector_check(vec_va, count, most, &u.iovcnt, &total);
    if (rc == 0) rc = spoor_rw_user(p, f, u, total, write, positioned, off);
    spoor_clunk(f.c);
    return rc;
}

static s64 sys_vector_io_handler(u64 fd, u64 vec_va, u64 count, u64 off, u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc)                              return -1;
    const bool at = (flags & SYS_VECTOR_AT) != 0;
    if ((flags & ~(u64)(SYS_VECTOR_WRITE | SYS_VECTOR_AT)) != 0 || (!at && off != 0))
        return -(s64)T_E_INVAL;
    return sys_vector_io(t->proc, fd, vec_va, count, SYS_VECTOR_MAX,
                         (flags & SYS_VECTOR_WRITE) != 0, at, (s64)off);
}

// C2-k1b: emit one "+name "/"-name " token of the consctl grammar. Returns the
// bytes written. The TCSETS shell emits all five flags explicitly, so the
// resulting command fully DETERMINES the mode regardless of the current one.
static int viv_ioctl_emit_flag(char *out, const char *name, bool set) {
    int k = 0;
    out[k++] = set ? '+' : '-';
    for (const char *s = name; *s != '\0'; s++) out[k++] = *s;
    out[k++] = ' ';
    return k;
}

// C2-k1b PURE: map the cons 5-flag word to a Linux struct termios (the TCGETS
// content). No fd, no uaccess -- unit-testable with a plain struct, the
// getdents64-transform precedent. Only the five modeled flags survive; other
// bits are 0 (the pouch PTY-3 subset honesty), which round-trips a guest's
// tcgetattr/modify/tcsetattr for the flags we implement. c_cc carries the Linux
// INIT_C_CC baseline (asm-generic termbits indices) so a guest sees real
// control chars; the rest stay 0.
VISIBLE_IF_KERNEL_TESTS
void viv_cons_to_linux_termios(u32 cons_flags, struct viv_linux_termios *out) {
    if (!out) return;
    for (u64 i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;   // defined zeros
    out->c_iflag = (cons_flags & CONS_ICRNL) ? VIV_LINUX_ICRNL : 0u;
    out->c_oflag = (cons_flags & CONS_ONLCR) ? (VIV_LINUX_OPOST | VIV_LINUX_ONLCR) : 0u;
    out->c_lflag = ((cons_flags & CONS_ICANON) ? VIV_LINUX_ICANON : 0u)
                 | ((cons_flags & CONS_ECHO)   ? VIV_LINUX_ECHO   : 0u)
                 | ((cons_flags & CONS_ISIG)   ? VIV_LINUX_ISIG   : 0u);
    out->c_cflag = VIV_LINUX_B38400 | VIV_LINUX_CS8 | VIV_LINUX_CREAD;
    out->c_line  = 0;                                            // N_TTY
    out->c_cc[0]  = 0x03;   // VINTR    ^C
    out->c_cc[1]  = 0x1c;   // VQUIT    ^backslash
    out->c_cc[2]  = 0x7f;   // VERASE   DEL
    out->c_cc[3]  = 0x15;   // VKILL    ^U
    out->c_cc[4]  = 0x04;   // VEOF     ^D
    out->c_cc[5]  = 0x00;   // VTIME
    out->c_cc[6]  = 0x01;   // VMIN
    out->c_cc[8]  = 0x11;   // VSTART   ^Q
    out->c_cc[9]  = 0x13;   // VSTOP    ^S
    out->c_cc[10] = 0x1a;   // VSUSP    ^Z
    out->c_cc[12] = 0x12;   // VREPRINT ^R
    out->c_cc[13] = 0x0f;   // VDISCARD ^O
    out->c_cc[14] = 0x17;   // VWERASE  ^W
    out->c_cc[15] = 0x16;   // VLNEXT   ^V
}

// C2-k1b PURE: build the DETERMINISTIC 5-flag consctl grammar from a Linux
// termios (the TCSETS content). Every flag is emitted explicitly (+/-), so the
// result FULLY determines the mode regardless of the current one. Returns the
// byte count; g must hold >= 64 bytes (max 5*8=40). onlcr requires OPOST --
// Linux translates NL only under OPOST, so native ONLCR is on iff both.
VISIBLE_IF_KERNEL_TESTS
int viv_linux_termios_to_grammar(const struct viv_linux_termios *tio, char *g) {
    int n = 0;
    n += viv_ioctl_emit_flag(g + n, "icanon", (tio->c_lflag & VIV_LINUX_ICANON) != 0u);
    n += viv_ioctl_emit_flag(g + n, "echo",   (tio->c_lflag & VIV_LINUX_ECHO)   != 0u);
    n += viv_ioctl_emit_flag(g + n, "isig",   (tio->c_lflag & VIV_LINUX_ISIG)   != 0u);
    n += viv_ioctl_emit_flag(g + n, "icrnl",  (tio->c_iflag & VIV_LINUX_ICRNL)  != 0u);
    n += viv_ioctl_emit_flag(g + n, "onlcr",
             (tio->c_oflag & VIV_LINUX_OPOST) != 0u
          && (tio->c_oflag & VIV_LINUX_ONLCR) != 0u);
    return n;
}

// C2-k1b: serve a classified terminal ioctl on a CONSOLE fd. The cons line
// discipline (g_cons) is kernel-owned, so this maps it to/from the Linux
// termios/winsize ABI directly -- no ptyfs round-trip (that is the pts case,
// C2-k1c). The error-prone flag/grammar logic is the two PURE helpers above;
// this arm is the thin uaccess + setter glue.
static s64 viv_ioctl_cons(struct Proc *p, enum viv_ioctl_op op, u64 argp) {
    switch (op) {
    case VIV_IOCTL_TCGETS: {
        // A READ -- ungated (isatty/tcgetattr work for any cons-fd holder,
        // matching Linux; the ldisc flags are not sensitive).
        struct viv_linux_termios tio;
        viv_cons_to_linux_termios(cons_termios_get(), &tio);
        if (!sys_validate_user_buf(argp, sizeof(tio)))       return -(s64)T_E_FAULT;
        if (uaccess_copy_out(argp, &tio, sizeof(tio)) != 0)  return -(s64)T_E_FAULT;
        return 0;
    }
    case VIV_IOCTL_TCSETS: {
        // F2: flipping the GLOBAL console line discipline requires p's session to
        // OWN the console (the foreground session -- the Linux "only the fg pgrp
        // may tcsetattr" rule at session granularity). A background/other-session
        // proc, and every proc after a SAK (owner=NULL), is refused -- so a
        // lingering phenotype cannot flip ECHO on during corvus's trusted
        // passphrase prompt. Checked BEFORE any argp access (early, cheap reject).
        // A confined Proc is in its parent's session, and controls no terminal
        // (BROWSER-IPC-DESIGN 10.2).
        if (!proc_console_owner_in_session(p) || proc_confined(p))
            return -(s64)T_E_PERM;
        struct viv_linux_termios tio;
        if (!sys_validate_user_buf(argp, sizeof(tio)))       return -(s64)T_E_FAULT;
        if (uaccess_copy_in(&tio, argp, sizeof(tio)) != 0)   return -(s64)T_E_FAULT;
        char g[64];
        int n = viv_linux_termios_to_grammar(&tio, g);
        // allow_flags = true: this path is the fd holder setting line discipline,
        // not a renderer-minted consctl file; the allow_flags gate (#55 F2)
        // narrows only the latter. Reusing the ONE production setter gets the
        // atomic apply + ICANON-clear-delivers-line + poller wake for free. A
        // well-formed deterministic grammar cannot fail; map -1 to EINVAL.
        return (cons_set_mode_cmd(g, n, true) < 0) ? -(s64)T_E_INVAL : 0;
    }
    case VIV_IOCTL_TIOCGWINSZ: {
        u16 cols = 0, rows = 0;
        cons_winsize_get(&cols, &rows);                             // coherent pair
        struct viv_linux_winsize ws;
        ws.ws_row = rows; ws.ws_col = cols; ws.ws_xpixel = 0; ws.ws_ypixel = 0;
        if (!sys_validate_user_buf(argp, sizeof(ws)))       return -(s64)T_E_FAULT;
        if (uaccess_copy_out(argp, &ws, sizeof(ws)) != 0)   return -(s64)T_E_FAULT;
        return 0;
    }
    case VIV_IOCTL_TIOCSWINSZ:
        // The console geometry is physical -- owned by the renderer via the
        // consctl winsize verb, never an app's to set. pouch-0029 answers EPERM.
        return -(s64)T_E_PERM;
    default:
        return -(s64)T_E_NOTTY;
    }
}

// C2-k1b: the ioctl shell. Classify (pure), then serve terminal control on a
// cons fd off g_cons. EBADF beats ENOTTY (Linux checks the fd first), so an
// unserved request still validates the fd before answering ENOTTY.
//
// Rights: NONE required. Linux terminal ioctls do not check the fd's r/w mode,
// and isatty() probes fd 1/2 -- often write-only -- so demanding RIGHT_READ
// would make isatty() false on stdout/stderr and drop git to non-interactive.
// TCSETS mutates the (global, single-console) line discipline; that is faithful
// to Linux tty semantics (any tty fd may tcsetattr) and touches no security bit
// -- the SAK/trusted path is independent of the ldisc flags (I-27).
static s64 viv_ioctl(struct Proc *p, u64 fd, u64 request, u64 argp) {
    struct Spoor *sp = sys_lookup_spoor(p, (hidx_t)fd, 0);
    if (!sp) return -(s64)T_E_BADF;

    enum viv_ioctl_op op = VIV_IOCTL_UNSERVED;
    s64 r;
    if (vivarium_ioctl_decide(request, &op) != VIV_TRANSLATED) {
        r = -(s64)T_E_NOTTY;                        // not a served terminal request
    } else if (spoor_is_console(sp)) {
        // F1: the cons fd is identified by UNFORGEABLE device identity (devcons /
        // the devdev /dev/cons leaf), NOT the CONS_STAT_QID_FLAG bit -- a
        // dev9p-backed Spoor carries that bit verbatim from the server (e.g.
        // tapestryd's PANE_FLAG is the same bit 41), so a server-backed fd must
        // never impersonate the console and flip its global line discipline.
        r = viv_ioctl_cons(p, op, argp);
    } else {
        // Not the console. A pts fd IS a terminal, but its line discipline lives
        // in the ptyfs userspace server -- reaching it from the kernel (walk
        // /dev/pts/<N>ctl + 9P I/O) is C2-k1c. A server-backed fd (a tapestryd
        // pane, a Stratum file) and a plain file/pipe are not the console. All
        // answer ENOTTY today: no regression (ioctl was ENOSYS before).
        r = -(s64)T_E_NOTTY;
    }
    spoor_clunk(sp);
    return r;
}

// gettimeofday(tv, tz): write the wall clock as a struct timeval. There is no
// native syscall to dispatch to -- SYS_CLOCK_GETTIME writes a timespec, and a
// timeval carries MICROseconds -- so this shell does the read + convert + write
// itself, mirroring sys_clock_gettime_handler's uaccess discipline exactly
// (4-byte-aligned target, one uaccess_store_u32 per word, any fault -> EFAULT
// with nothing further touched).
//
// tv is mandatory. tz is the obsolete `struct timezone`, NULL in every modern
// libc; Linux STILL zero-fills a non-NULL tz (the system timezone has read
// {0,0} for decades), so a non-NULL tz is honoured rather than rejected.
static s64 viv_gettimeofday_write(u64 tv_va, u64 tz_va) {
    // Linux writes tv only when it is non-NULL and returns 0 either way (its
    // handler guards `if (likely(tv != NULL))`), so gettimeofday(NULL, tz) is a
    // rare-but-legal no-op for tv. Match that rather than answer EFAULT, since
    // the phenotype's contract is Linux's shape (I-43).
    if (tv_va != 0) {
        // struct viv_linux_timeval pins the 16-byte size (vivarium.h, with a
        // _Static_assert); the four stores below are its {tv_sec, tv_usec}
        // layout, each s64 written as two u32. It has no native `struct t_*`
        // twin because Thylacine has no gettimeofday syscall.
        if (!sys_validate_user_buf(tv_va, sizeof(struct viv_linux_timeval)))
            return -T_E_FAULT;
        // uaccess_store_u32 requires a 4-byte-aligned target (an unaligned STR
        // alignment-faults past the uaccess fixup table -> extinction once
        // SCTLR_EL1.A is set); a conformant struct timeval is 8-aligned.
        if (tv_va & 0x3u) return -T_E_FAULT;

        u64 ns   = timer_realtime_ns();
        u64 sec  = ns / 1000000000ull;
        u32 usec = (u32)((ns % 1000000000ull) / 1000ull);   // ns -> us, < 1e6

        // struct timeval { s64 tv_sec @0; s64 tv_usec @8 }. aarch64 little-endian,
        // so each i64 is [low u32, high u32]. tv_sec's high word is 0 until year
        // 2106 (sec < 2^32), but is computed dynamically so the 64-bit value is
        // exact past then; tv_usec < 1e6 fits a u32 (high word always 0).
        if (uaccess_store_u32(tv_va + 0,  (u32)(sec & 0xFFFFFFFFu)) != 0) return -T_E_FAULT;
        if (uaccess_store_u32(tv_va + 4,  (u32)(sec >> 32))         != 0) return -T_E_FAULT;
        if (uaccess_store_u32(tv_va + 8,  usec)                     != 0) return -T_E_FAULT;
        if (uaccess_store_u32(tv_va + 12, 0u)                       != 0) return -T_E_FAULT;
    }

    if (tz_va != 0) {
        // struct viv_linux_timezone { s32 tz_minuteswest; s32 tz_dsttime } -- both 0.
        if (!sys_validate_user_buf(tz_va, sizeof(struct viv_linux_timezone)))
            return -T_E_FAULT;
        if (tz_va & 0x3u) return -T_E_FAULT;
        if (uaccess_store_u32(tz_va + 0, 0u) != 0) return -T_E_FAULT;
        if (uaccess_store_u32(tz_va + 4, 0u) != 0) return -T_E_FAULT;
    }
    return 0;
}

// =============================================================================
// The sleep rows (VIVARIUM.md section 6.29): nanosleep (101), clock_nanosleep
// (115). The shells do the uaccess; the sleep is vivarium_clock_sleep.
// =============================================================================

// Copy a sleep's request in and judge it: EFAULT, then EINVAL, Linux's order.
// struct t_timespec is Linux's struct timespec field for field.
static s64 viv_sleep_req(u64 req_va, u64 *ns_out) {
    struct t_timespec ts;
    if (!sys_validate_user_buf(req_va, sizeof(ts)) ||
        uaccess_copy_in(&ts, req_va, sizeof(ts)) != 0)
        return -(s64)T_E_FAULT;
    if (!vivarium_sleep_req_ns(ts.tv_sec, ts.tv_nsec, ns_out))
        return -(s64)T_E_INVAL;
    return 0;
}

// Sleep, then write what was left of an interrupted relative sleep to `rem`.
// Linux writes `rem` for nothing else, and a write that faults turns the EINTR
// into EFAULT, as its copy-out does.
static s64 viv_sleep(bool wall, bool abstime, u64 req_ns, u64 rem_va) {
    u64 left = 0;
    s64 rc = vivarium_clock_sleep(wall, abstime, req_ns, &left);
    if (rc != -(s64)T_E_INTR || abstime || rem_va == 0) return rc;
    struct t_timespec rem = {
        .tv_sec  = (s64)(left / 1000000000ull),
        .tv_nsec = (s64)(left % 1000000000ull),
    };
    if (!sys_validate_user_buf(rem_va, sizeof(rem)) ||
        uaccess_copy_out(rem_va, &rem, sizeof(rem)) != 0)
        return -(s64)T_E_FAULT;
    return rc;
}

// nanosleep(req, rem): a relative sleep on CLOCK_MONOTONIC.
static s64 viv_nanosleep(u64 req_va, u64 rem_va) {
    u64 ns;
    s64 rc = viv_sleep_req(req_va, &ns);
    if (rc != 0) return rc;
    return viv_sleep(false, false, ns, rem_va);
}

// clock_nanosleep(clk, flags, req, rem): the clock is judged before the request
// is read, Linux's order.
static s64 viv_clock_nanosleep(u64 clk, u64 flags, u64 req_va, u64 rem_va) {
    u64  tclk;
    bool abstime;
    s32  err = vivarium_clock_nanosleep_decide(clk, flags, &tclk, &abstime);
    if (err != 0) return -(s64)err;
    u64 ns;
    s64 rc = viv_sleep_req(req_va, &ns);
    if (rc != 0) return rc;
    return viv_sleep(tclk == T_CLOCK_REALTIME, abstime, ns, rem_va);
}

// The 9P-dirent -> linux_dirent64 re-encode (the getdents64 chunk; VIVARIUM.md
// section 6.25). PURE kernel-buffer transform -- no uaccess, no Proc -- so the
// format row is unit-testable with byte arrays. Source: the spoor_readdir_run
// stream (per entry: qid[13] + offset[8 LE] + type[1] + name_len[2 LE] +
// name). Destination: linux_dirent64 records (d_ino u64 <- qid.path; d_off
// s64 <- the entry's own resume cookie, "seek here for the next entry" on
// both sides; d_reclen u16 = 8-aligned 19 + name_len + 1; d_type u8 <- the
// 9P2000.L type byte, which IS d_type encoding -- Linux v9fs forwards it the
// same way; d_name NUL-terminated).
//
// Emits WHOLE records only. Stops at the first record that does not fit
// dst_cap (or a truncated source tail) and reports the last EMITTED entry's
// cookie -- the caller commits the directory cursor to exactly that, so the
// next getdents64 resumes at the first unconsumed entry with no shell-side
// state (the cookie is the 9P resume token). Returns bytes emitted (0 when
// the first record does not fit -- the caller's EINVAL row).
// Visible to the tests: the format row is pinned by unit tests (the
// sys_open_create_kpath_for_proc pattern -- testable without an EL0 thread).
VISIBLE_IF_KERNEL_TESTS
u64 viv_dirent64_encode_run(const u8 *src, u64 src_len,
                            u8 *dst, u64 dst_cap,
                            u64 *last_cookie_out) {
    u64 spos = 0, dpos = 0;
    while (spos + 24 <= src_len) {
        u32 nlen = (u32)src[spos + 22] | ((u32)src[spos + 23] << 8);
        if (spos + 24 + nlen > src_len) break;          // truncated tail
        u64 reclen = (19 + (u64)nlen + 1 + 7) & ~7ull;
        // d_reclen is a u16 field; a reclen past 0xFFFF would store truncated
        // and mislead the guest's record walk. Unreachable from the getdents64
        // arm (VIV_GD_RAW=2048 bounds nlen), but this encoder is public + unit-
        // tested, so its contract must not silently depend on the caller's
        // buffer size. Defense-in-depth for any future caller.
        if (reclen > 0xFFFF) break;
        if (dpos + reclen > dst_cap) break;             // record does not fit

        u64 ino = 0, cookie = 0;
        for (int i = 0; i < 8; i++) {
            ino    |= (u64)src[spos + 5  + i] << (8 * i);   // qid.path
            cookie |= (u64)src[spos + 13 + i] << (8 * i);   // resume cookie
        }
        for (int i = 0; i < 8; i++) dst[dpos + i]     = (u8)(ino    >> (8 * i));
        for (int i = 0; i < 8; i++) dst[dpos + 8 + i] = (u8)(cookie >> (8 * i));
        dst[dpos + 16] = (u8)(reclen & 0xFF);
        dst[dpos + 17] = (u8)(reclen >> 8);
        dst[dpos + 18] = src[spos + 21];                    // d_type
        for (u32 i = 0; i < nlen; i++) dst[dpos + 19 + i] = src[spos + 24 + i];
        for (u64 i = 19 + nlen; i < reclen; i++) dst[dpos + i] = 0;  // NUL + pad

        *last_cookie_out = cookie;
        dpos += reclen;
        spos += 24 + nlen;
    }
    return dpos;
}

// The TIER-2 shells. Each pairs a PURE translator from kernel/vivarium.c with
// the uaccess + native-core work that translator deliberately refuses to do.
// `ctx` is used by exactly one case (clone, LINEAGE L-3d) and ignored by the
// rest. It is a parameter rather than a second dispatcher because clone IS a
// Tier-2 translation -- a flag map plus an argument reshape -- and splitting it
// out would make VIV_TIER2 mean two different things depending on the number.
//
// Contrast rt_sigreturn, which IS intercepted ahead of the table: that call
// rewrites the frame INSTEAD of returning a value, so the caller's
// `regs[0] = viv_tier2(...)` store would destroy the x0 it just restored.
// Clone is not in that class. It returns a value the normal way, into the
// PARENT's frame -- the child's regs[0] was set to 0 in its own COPY of the
// frame by fork_frame_init, before this function returns, and the child is a
// different Thread on a different stack that never comes back through here.
// getdents64's staging buffers are the reason this lives OUT OF LINE.
// `viv_tier2` is one switch, and the compiler unions every case's locals into
// ONE frame -- so raw[2048] + enc[2560] were allocated on EVERY Linux-phenotype
// syscall, openat and read included. Measured at 4720 bytes per call, which put
// the deepest phenotype chain at 86% of the 16 KiB kernel stack before this
// chunk adds an IRQ frame to it (ARCHITECTURE.md 8.12). noinline is load-bearing,
// not a hint: inlining this back into the switch restores the union.
__attribute__((noinline))
static s64 viv_getdents64_run(struct Proc *p, const u64 *args) {
    // getdents64(fd, dirp, count): x0 fd, x1 dirp, x2 count. One raw
    // fetch through the SAME spoor_readdir_run the native SYS_READDIR
    // runs (dev-op + malformed guard + the #955 stale-cursor bound --
    // extraction, not duplication), then the pure
    // viv_dirent64_encode_run re-encode, then the copy-out, then the
    // cursor commit. Order is load-bearing: the cursor advances to the
    // last EMITTED entry's cookie only after the user copy succeeded
    // (the F3 property both native and phenotype readers share), so a
    // partial fit or a faulted copy re-fetches, never skips. A raw
    // fetch the user buffer cannot hold ONE record of answers EINVAL
    // (the Linux row), cursor unchanged.
    //
    // Frame note: 2048 raw + 2560 encoded. The encode's worst growth is
    // align8(20+n)/(24+n), maximized at n==5 (32/29): 2048 * 32/29 =
    // 2260 < 2560, so the cap never truncates what the fit-check would
    // admit; the per-record fit-check enforces it regardless.
    enum { VIV_GD_RAW = 2048, VIV_GD_ENC = 2560 };
    u64 count = args[2];
    if (count == 0)                          return -(s64)T_E_INVAL;
    // Validate the user buffer BEFORE any access -- the getdents64 copy-out
    // below writes straight to args[1] via uaccess_store_u8, whose fault
    // fixup only engages for the USER half; a kernel-range dirp from an
    // unprivileged phenotype would otherwise extinct (or, at a writable
    // kernel VA, corrupt) rather than fault-gracefully. Mirror the native
    // sys_readdir_handler, which validates its buffer up front. The write
    // is bounded by dst_cap (<= VIV_GD_ENC), so validating that span covers
    // every store the loop can make.
    u64 dst_cap = (count < (u64)VIV_GD_ENC) ? count : (u64)VIV_GD_ENC;
    if (!sys_validate_user_buf(args[1], dst_cap)) return -(s64)T_E_FAULT;
    struct Spoor *c = sys_lookup_spoor(p, (hidx_t)args[0], RIGHT_READ);
    if (!c)                                  return -(s64)T_E_BADF;
    if (!(c->qid.type & QTDIR))            { spoor_clunk(c); return -(s64)T_E_NOTDIR; }

    u8  raw[VIV_GD_RAW];
    u64 run_cookie = 0;
    s64 got = spoor_readdir_run(c, raw, (long)VIV_GD_RAW, &run_cookie);
    if (got <= 0)                          { spoor_clunk(c); return got; }

    u8  enc[VIV_GD_ENC];
    u64 emit_cookie = 0;
    u64 emitted = viv_dirent64_encode_run(raw, (u64)got, enc, dst_cap,
                                          &emit_cookie);
    if (emitted == 0)                      { spoor_clunk(c); return -(s64)T_E_INVAL; }

    for (u64 i = 0; i < emitted; i++) {
        if (uaccess_store_u8(args[1] + i, enc[i]) != 0)
                                           { spoor_clunk(c); return -(s64)T_E_FAULT; }
    }
    c->offset = (s64)emit_cookie;
    spoor_clunk(c);
    return (s64)emitted;
}
// The phenotype's kill family (VIVARIUM 6.22; operator vote 2026-10-13): one body
// for kill(pid, sig), tkill(tid, sig) and tgkill(tgid, tid, sig), with `tid` 0
// for kill. Every post goes through SYS_POSTNOTE's own arms -- postnote_self for
// the caller, the parent-gated walk for anyone else -- so a guest reaches exactly
// the Procs a Pouch program's kill reaches, and no third gate exists.
static s64 viv_kill(struct exception_context *ctx, struct Proc *p, int pid, int tid,
                    u64 sig) {
    const char        *name = NULL;
    enum viv_kill_kind kind = vivarium_kill_decide(sig, &name);
    if (kind == VIV_KILL_REFUSE) return -(s64)T_E_INVAL;

    bool self;
    if (tid > 0) {
        // The caller's own thread list can change under it (a peer exits), so
        // it is read under the lock every thread-list walk holds.
        self = proc_holds_tid(p, tid);
        if (self && pid > 0 && pid != p->pid) return -(s64)T_E_SRCH;
    } else {
        // A negative pid is a process group, or every process: the gate admits
        // one Proc at a time, so a group target is refused rather than widened.
        if (pid < 0) return -(s64)T_E_PERM;
        // pid 0 is the caller, as SYS_POSTNOTE's sentinel makes it for Pouch.
        self = (pid == 0 || pid == p->pid);
    }

    if (self) {
        if (kind == VIV_KILL_PROBE) return 0;
        // Pouch's abort() ends in this same call: a snare:* death the kernel
        // records as its signal, not a post anything could catch or mask. A
        // NULL ctx is the test entry, whose current thread is the harness's: it
        // learns the verdict (1, never a syscall's own answer) instead.
        if (kind == VIV_KILL_SELF_DEATH) {
            if (!ctx) return 1;
            proc_fault_terminate(name, ctx->elr);
        }
        // tkill and tgkill name a thread; `kill` ends the group wherever it is
        // aimed, through the self arm's one cascade.
        if (tid > 0 && !notes_name_is_kill(name))
            return (s64)proc_note_thread(p, tid, name, p);
        return postnote_self(p, name);
    }
    // A snare:* death is the caller's own to choose, never another Proc's.
    if (kind == VIV_KILL_SELF_DEATH) return -(s64)T_E_INVAL;

    struct postnote_walk_ctx w = {
        .target_pid = pid,
        .target_tid = tid,
        .caller     = p,
        .name       = (kind == VIV_KILL_PROBE) ? NULL : name,
        .result     = 0,
        .err        = 0,
    };
    (void)proc_for_each(postnote_walk_cb, &w);
    if (w.result == 1) return 0;
    if (w.result == 0) return -(s64)T_E_SRCH;   // no Proc has that pid or tid
    // Linux's kill spells the gate's refusal EPERM, and in the Linux ABI -1 IS
    // EPERM: the native ban on -T_E_PERM stops at this boundary.
    if (w.err == -(s64)T_E_ACCES) return -(s64)T_E_PERM;
    return w.err ? w.err : -(s64)T_E_PERM;
}

#ifdef KERNEL_TESTS
// Test support: drives the REAL shell with an explicit caller.
s64 viv_kill_for_test(struct Proc *caller, int pid, int tid, u64 sig) {
    return viv_kill(NULL, caller, pid, tid, sig);
}
#endif

// What a disposition just stored in the table means for what is already pending.
//
// POSIX 2.4.3 / Linux do_sigaction: a disposition that IGNORES -- SIG_IGN, or
// SIG_DFL for a signal whose default is ignore -- discards every instance already
// pending, blocked or not. AFTER the store, so notes_post's under-lock disposition
// read and this discard are one step (see notes_discard_name): a poster that saw
// SIG_DFL enqueued in a lock hold this one follows, and is removed here; one that
// takes the lock after this sees the new value and drops. Without it the pending
// note waited for the EL0 tail's discard arm, and a guest that re-installed a
// HANDLER before unblocking had it delivered -- a signal POSIX says died at the
// SIG_IGN. Nothing to discard is the common case and costs one locked scan of an
// empty ring.
//
// Whatever the disposition, what stays pending is judged by it (ARCH 8.8.3): a row
// that TERMINATES ends a wait that rode the note out, one that CATCHES interrupts
// it, and a handler installed over an armed terminate latch disarms it.
static void viv_sigaction_settled(struct Proc *p, enum viv_signote note,
                                  const struct viv_ksigaction *act) {
    if (act->handler == VIV_SIG_IGN ||
        (act->handler == VIV_SIG_DFL && viv_signote_default_is_ignore(note) &&
         !proc_is_self_managing_notes(p))) {
        const char *nm = viv_signote_note_name(note);
        if (nm) (void)notes_discard_name(p, nm);
    }
    (void)notes_disposition_reread(p);
}

#ifdef KERNEL_TESTS
void viv_sigaction_settled_for_test(struct Proc *p, enum viv_signote note,
                                    const struct viv_ksigaction *act) {
    viv_sigaction_settled(p, note, act);
}
#endif

// umask(mask). Linux keeps mask & 0777 and never fails; the native SYS_UMASK
// refuses stray bits, so the shell masks first. It exchanges through the native
// handler's accessor, so the two share one mask.
static s64 viv_umask(struct Proc *p, u64 mask) {
    return (s64)proc_umask_exchange(p, (u32)mask & 0777u);
}

#ifdef KERNEL_TESTS
s64 viv_umask_for_test(struct Proc *p, u64 mask) {
    return viv_umask(p, mask);
}
#endif // KERNEL_TESTS

// The queue's lock, because a one-shot's reset holds it across the read and the store:
// without it the reset can land on a row a peer has written since, and that peer's
// sigaction has returned.
static void viv_sigtab_store(struct Proc *p, struct viv_sigtab *tab, enum viv_signote note,
                             const struct viv_ksigaction *act) {
    spin_lock(&p->notes->lock);
    (void)viv_sigtab_set(tab, note, act);
    spin_unlock(&p->notes->lock);
}

// SYS_NOTE_DISPOSE past its copy (ARCH 8.8.3). Row first, flag second, each with
// RELEASE, so a reader that sees the table govern reads the row. Default needs a
// table only when there is one to clear, as rt_sigaction's SIG_DFL does.
VISIBLE_IF_KERNEL_TESTS
s64 sys_note_dispose_for_proc(struct Proc *p, const char *name, u64 disposition,
                              u64 flags) {
    _Static_assert(NOTE_DISP_FLAGS < (1u << NOTE_DISP_MASK_SHIFT) &&
                   NOTE_MASK_SUPPORTED < (1u << NOTE_DISP_MASK_SHIFT),
                   "the flags word holds the flags below the mask, and every family");
    u64 row_mask = flags >> NOTE_DISP_MASK_SHIFT;
    if (disposition > NOTE_DISP_CAUGHT) return -(s64)T_E_INVAL;
    if ((flags & (NOTE_DISP_MASK(1u) - 1u)) & ~(u64)NOTE_DISP_FLAGS) return -(s64)T_E_INVAL;
    if (row_mask & ~(u64)NOTE_MASK_SUPPORTED) return -(s64)T_E_INVAL;
    if (flags && disposition != NOTE_DISP_CAUGHT) return -(s64)T_E_INVAL;
    enum viv_signote note = viv_signote_from_note_name(name);
    if (note == VIV_SIGNOTE_NONE || note == VIV_SIGNOTE_KILL) return -(s64)T_E_INVAL;
    // With nothing to enter and no fd to read it, a caught row would hold the note
    // forever.
    if (disposition == NOTE_DISP_CAUGHT &&
        __atomic_load_n(&p->handler_va, __ATOMIC_ACQUIRE) == 0 &&
        !proc_is_self_managing_notes(p))
        return -(s64)T_E_INVAL;

    struct viv_ksigaction act = { .handler = VIV_SIG_DFL, .flags = 0,
                                  .restorer = 0, .mask = 0 };
    if (disposition == NOTE_DISP_IGNORE) act.handler = VIV_SIG_IGN;
    if (disposition == NOTE_DISP_CAUGHT) {
        act.handler = VIV_NATIVE_CAUGHT;
        if (flags & NOTE_DISP_RESTART)   act.flags |= VIV_SA_RESTART;
        if (flags & NOTE_DISP_RESETHAND) act.flags |= VIV_SA_RESETHAND;
        if (flags & NOTE_DISP_NODEFER)   act.flags |= VIV_SA_NODEFER;
        // In note bits, where a guest's row holds its sigset: no reader asks one of
        // the other's, since the delivery arm goes by the Proc's phenotype.
        act.mask = row_mask;
    }
    struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
    if (disposition != NOTE_DISP_DEFAULT && !tab) {
        tab = viv_sigtab_of(p);
        if (!tab) return -(s64)T_E_NOMEM;
    }
    if (tab) viv_sigtab_store(p, tab, note, &act);
    __atomic_or_fetch(&p->proc_flags, PROC_FLAG_NOTE_TABLE, __ATOMIC_RELEASE);
    viv_sigaction_settled(p, note, &act);
    return 0;
}

static s64 sys_note_dispose_handler(u64 name_va, u64 name_len_raw, u64 disposition,
                                    u64 flags) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    char buf[NOTE_NAME_MAX];
    s64 name_err = postnote_copy_name(name_va, name_len_raw, buf);
    if (name_err) return name_err;
    return sys_note_dispose_for_proc(t->proc, buf, disposition, flags);
}

// poll's copies, around the mask's window. The array is read before the mask goes in, so
// a call that was going to fault has changed nothing.
static s64 sys_note_wait_poll(struct Thread *t, u64 mask, u64 fds_va, s64 timeout_ns,
                              u64 nfds) {
    if (nfds > POLL_MAX_NFDS) return -(s64)T_E_INVAL;
    struct pollfds a;
    (void)pollfds_room(t->proc, &a, 0);
    if (nfds != 0) {
        s64 in = pollfds_in(t->proc, &a, fds_va, nfds);
        if (in != 0) return in;
    }

    s64 timeout_ms = -1;
    if (timeout_ns >= 0)
        timeout_ms = timeout_ns / 1000000 + (timeout_ns % 1000000 != 0);

    t->note_interruptible = true;       // as native_note_class has SYS_POLL
    s64 result = notes_wait_mask_begin(t, mask, timeout_ns < 0);
    if (result == 0) {
        result = nfds != 0 ? sys_poll_for_proc(t->proc, a.fds, nfds, timeout_ms)
                           : sys_poll_sleep_for(timeout_ms);
        notes_wait_mask_end(t, result);
        if (result >= 0 && nfds != 0 && poll_writeback_revents(fds_va, a.fds, nfds) != 0)
            result = -(s64)T_E_FAULT;
    }
    pollfds_drop(t->proc, &a);
    return result;
}

// ARCH 8.8.3; the form's rules are on the number (syscall.h).
VISIBLE_IF_KERNEL_TESTS
s64 sys_note_wait_handler(u64 how, u64 set, u64 rec_va, u64 timeout_raw, u64 nfds_raw) {
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -(s64)T_E_INVAL;
    s64 timeout_ns = (s64)timeout_raw;

    if (how == NOTE_WAIT_POLL) return sys_note_wait_poll(t, set, rec_va, timeout_ns, nfds_raw);
    if (how == NOTE_WAIT_PENDING) {
        if (set != 0 || rec_va != 0 || timeout_raw != 0) return -(s64)T_E_INVAL;
        return (s64)notes_wait_pending(t);
    }
    if (how == NOTE_WAIT_SUSPEND) {
        if (rec_va != 0 || timeout_ns >= 0) return -(s64)T_E_INVAL;
        return notes_wait_suspend(t, set);
    }
    if (how != NOTE_WAIT_TAKE || !notes_take_word_valid(set)) return -(s64)T_E_INVAL;
    if (rec_va != 0 && !sys_validate_user_buf(rec_va, sizeof(struct note_record)))
        return -(s64)T_E_FAULT;

    struct Note note;
    int direct;
    s64 r = notes_wait_take(t, set, timeout_ns, &note, &direct);
    if (r != 0) return r;
    if (rec_va != 0 && uaccess_copy_out(rec_va, &note, sizeof(note)) != 0) {
        notes_wait_untake(t, direct, &note);
        return -(s64)T_E_FAULT;
    }
    return 0;
}

// rt_sigtimedwait past its sigset. The frame's reason for SI_KERNEL holds here too: the
// union has no source a guest should trust, so it stays zero (vivarium.h).
static s64 viv_rt_sigtimedwait(struct Thread *t, u64 set, u64 info_va, u64 ts_va) {
    s64 timeout_ns = -1;
    if (ts_va != 0) {
        struct t_timespec ts;
        if (!sys_validate_user_buf(ts_va, sizeof(ts)) ||
            uaccess_copy_in(&ts, ts_va, sizeof(ts)) != 0)
            return -(s64)T_E_FAULT;
        s32 err = 0;
        if (!vivarium_timespec_to_ns(ts.tv_sec, ts.tv_nsec, &timeout_ns, &err))
            return -(s64)err;
    }
    if (info_va != 0 && !sys_validate_user_buf(info_va, sizeof(struct viv_linux_siginfo)))
        return -(s64)T_E_FAULT;

    struct Note note;
    int direct;
    s64 r = notes_wait_take(t, notes_take_for_sigset(set), timeout_ns, &note, &direct);
    if (r != 0) return r;

    u64 signum = viv_signote_to_signal(viv_signote_from_note_name(note.name));
    if (info_va != 0) {
        struct viv_linux_siginfo si;
        u8 *raw = (u8 *)&si;
        for (u32 i = 0; i < (u32)sizeof(si); i++) raw[i] = 0;
        si.si_signo = (s32)signum;
        si.si_code  = VIV_SI_KERNEL;
        if (uaccess_copy_out(info_va, &si, sizeof(si)) != 0) {
            notes_wait_untake(t, direct, &note);
            return -(s64)T_E_FAULT;
        }
    }
    return (s64)signum;
}

// mmap(addr, len, prot, flags, fd, offset), x0..x5, judged in Linux's order
// (arm64 sys_mmap, ksys_mmap_pgoff, do_mmap): an unaligned offset is EINVAL
// before anything else; an anonymous call reads neither fd nor offset; any
// other call looks its descriptor up ONCE (fget: EBADF for nothing or O_PATH)
// and holds that Spoor through every arm, so whatever is decided about the file
// is decided about the file that gets mapped -- no peer's dup2 can swap it
// between a look and the map. A zero length is EINVAL next, then each arm's
// window, and only then the access mode (EACCES), where do_mmap asks FMODE_READ.
// Vote 115: a readable /dev/zero is anonymous memory -- the anonymous call,
// served and declined exactly where MAP_ANONYMOUS is (PROT_EXEC). Votes 117 +
// 119 (VIVARIUM 6.21): MAP_SHARED|MAP_ANONYMOUS, and a shared /dev/zero map
// through a descriptor open for writing, mint shared anonymous memory; a
// shared /dev/zero map through one that is not is a private map whose ceiling
// is READ (Linux clears VM_MAYWRITE and VM_SHARED), or EACCES if it asks for
// PROT_WRITE (do_mmap's FMODE_WRITE test, ahead of FMODE_READ).
static s64 viv_mmap(struct Proc *p, const u64 *args) {
    u64 a[6] = { args[0], args[1], args[2], args[3], args[4], args[5] };
    if (a[5] & (u64)(PAGE_SIZE - 1))                 return -(s64)T_E_INVAL;

    struct Spoor *sp = NULL;
    bool readable = false, writable = false;
    if ((u32)a[3] & (u32)VIV_MAP_ANONYMOUS) {
        a[4] = (u64)(u32)-1;
        a[5] = 0;
    } else {
        // Linux reads the fd through fget(unsigned int).
        sp = sys_get_mapping_spoor(p, (u64)(u32)a[4], &readable, &writable);
        if (!sp)                                     return -(s64)T_E_BADF;
        // ksys_mmap_pgoff, right after fget and before do_mmap asks anything:
        // MAP_HUGETLB through a file that is not hugetlbfs is EINVAL, and no
        // file here is (/dev/zero included).
        if ((u32)a[3] & (u32)VIV_MAP_HUGETLB) {
            spoor_clunk(sp);
            return -(s64)T_E_INVAL;
        }
    }
    if (a[1] == 0) {
        if (sp) spoor_clunk(sp);
        return -(s64)T_E_INVAL;
    }
    // The ceiling an anonymous mint gets: RW, unless the /dev/zero rule lowers it.
    u32 ceiling = VMA_PROT_RW;
    if (sp && sp->dev == &devzero) {
        spoor_clunk(sp);                             // an anonymous mapping holds no file
        sp = NULL;
        // get_unmapped_area's ENOMEM comes before do_mmap's file switch, as
        // on the anonymous side below. Then the switch: the type first (round
        // 34 F5's order), the shared types' FMODE_WRITE test, then FMODE_READ
        // for every type.
        if (a[1] > BURROW_RESERVE_MAX)               return -(s64)T_E_NOMEM;
        u32 mtype  = (u32)a[3] & (u32)VIV_MAP_TYPE;
        bool share = mtype == (u32)VIV_MAP_SHARED ||
                     mtype == (u32)VIV_MAP_SHARED_VALIDATE;
        if (!share && mtype != (u32)VIV_MAP_PRIVATE) return -(s64)T_E_INVAL;
        if (share && ((u32)a[2] & VIV_PROT_WRITE) && !writable)
            return -(s64)T_E_ACCES;
        if (!readable)                               return -(s64)T_E_ACCES;
        // A shared-validate call that got here carries only the flags the
        // anonymous arms then judge exactly, so it is the shared call.
        u32 fl = ((u32)a[3] & ~(u32)VIV_MAP_TYPE) | (u32)VIV_MAP_ANONYMOUS;
        if (share && !writable) {
            fl |= (u32)VIV_MAP_PRIVATE;
            ceiling = VMA_PROT_READ;
        } else {
            fl |= share ? (u32)VIV_MAP_SHARED : (u32)VIV_MAP_PRIVATE;
        }
        a[3] = (u64)fl;
        a[4] = (u64)(u32)-1;
        a[5] = 0;
    }

    if (sp) {
        // DISTRO D-3 and D-3b arm 2. The order of the two is free rather than
        // load-bearing: vivarium_mmap_arms_disjoint pins that no tuple is
        // admitted by both, so neither can shadow the other.
        u64 length = 0;
        u32 prot   = 0;
        s64 err;
        if (vivarium_mmap_file_decide(a[2], a[3], a[4], a[5]) == VIV_TRANSLATED) {
            err = mmap_file_window(a[1], a[5], &length);
            if (err == 0 && !readable) err = -(s64)T_E_ACCES;
            if (err != 0) {
                spoor_clunk(sp);
                return err;
            }
            return mmap_file_body(p, sp, length, ((u32)a[2] & VIV_PROT_EXEC) != 0, a[5]);
        }
        if (vivarium_mmap_fixed_file_decide(a[0], a[2], a[3],
                                            a[4], a[5]) == VIV_TRANSLATED) {
            err = mmap_fixed_file_window(a[0], a[1], (u32)a[2], a[5], &length, &prot);
            if (err == 0 && !readable) err = -(s64)T_E_ACCES;
            if (err != 0) {
                spoor_clunk(sp);
                return err;
            }
            return mmap_fixed_file_body(p, sp, a[0], length, prot, a[5]);
        }
        // A shape no arm serves (read-write private without MAP_FIXED, shared).
        // do_mmap finds the window (__get_unmapped_area: ENOMEM for a length no
        // window holds) before its file branch, as the anonymous side below
        // does. The file branch switches on the map type before it asks
        // FMODE_READ, and a type that is not shared, shared-validate or
        // private is EINVAL whatever the descriptor (round 34 F5). Past that,
        // an unreadable descriptor is EACCES in every served type, as Linux;
        // a readable one is declined.
        spoor_clunk(sp);
        if (a[1] > BURROW_RESERVE_MAX) return -(s64)T_E_NOMEM;
        u32 mtype = (u32)a[3] & (u32)VIV_MAP_TYPE;
        if (mtype != (u32)VIV_MAP_SHARED && mtype != (u32)VIV_MAP_PRIVATE &&
            mtype != (u32)VIV_MAP_SHARED_VALIDATE)
            return -(s64)T_E_INVAL;
        return readable ? -(s64)T_E_NOSYS : -(s64)T_E_ACCES;
    }

    // Linux's anonymous switch knows MAP_SHARED, MAP_DROPPABLE and MAP_PRIVATE
    // and answers EINVAL for every other type, MAP_SHARED_VALIDATE among them --
    // after the length (round 34 F5's order, on the anonymous side). The
    // window's ENOMEM comes first, as get_unmapped_area's does. MAP_DROPPABLE is
    // a type Linux serves and the phenotype does not: it falls to the arms
    // below, which decline it (round 35 F4).
    u32 atype = (u32)a[3] & (u32)VIV_MAP_TYPE;
    if (atype != (u32)VIV_MAP_SHARED && atype != (u32)VIV_MAP_PRIVATE &&
        atype != (u32)VIV_MAP_DROPPABLE)
        return a[1] > BURROW_RESERVE_MAX ? -(s64)T_E_NOMEM : -(s64)T_E_INVAL;

    // DISTRO D-3b arm 3: the anonymous MAP_FIXED overlay, private or shared.
    if (vivarium_mmap_fixed_anon_decide(a[0], a[2], a[3],
                                        a[4], a[5]) == VIV_TRANSLATED)
        return sys_mmap_fixed_anon_core(p, a[0], a[1], (u32)a[2], ceiling, false);
    if (vivarium_mmap_fixed_shared_anon_decide(a[0], a[2], a[3],
                                               a[4], a[5]) == VIV_TRANSLATED)
        return sys_mmap_fixed_anon_core(p, a[0], a[1], (u32)a[2], ceiling, true);

    bool shared;
    if (vivarium_mmap_decide(a[0], a[2], a[3], a[4], a[5]) == VIV_TRANSLATED)
        shared = false;
    else if (vivarium_mmap_shared_anon_decide(a[0], a[2], a[3],
                                              a[4], a[5]) == VIV_TRANSLATED)
        shared = true;
    else
        return -(s64)T_E_NOSYS;                      // out of domain

    // A length the reserve cannot satisfy is ENOMEM, precisely the set
    // sys_burrow_reserve_for_proc refuses (over the lazy cap / no free gap /
    // OOM). Translating its -1 rather than passing it through matters:
    // Thylacine signals failure with a bare -1, and a Linux libc reads -1 as
    // -EPERM.
    // B-1a: the mint carries the Linux prot EXACTLY -- PROT_NONE, PROT_READ
    // or PROT_READ|PROT_WRITE -- under an RW ceiling, through the same
    // reservation SYS_BURROW_RESERVE mints. VIVARIUM 6.21's degradation
    // ("PROT_NONE yields a writable mapping") ended with the ceiling: a guard
    // page is protective and a read-only anonymous mapping is read-only.
    // PROT_WRITE alone maps RW, as Linux/AArch64 does (no write-only AP).
    u32 lpr   = (u32)a[2];
    u32 nprot = 0;
    if (lpr & VIV_PROT_READ)  nprot |= BURROW_PROT_READ;
    if (lpr & VIV_PROT_WRITE) nprot |= BURROW_PROT_READ | BURROW_PROT_WRITE;
    s64 rc = sys_mmap_anon_core(p, a[1], nprot, ceiling, shared);
    if (rc < 0) return -(s64)T_E_NOMEM;

    // A user VA is below 2^47, so a successful return is never mistaken for
    // an errno -- the [-4095,-1] band a Linux caller checks is unreachable.
    return rc;
}

// The calls of viv_tier2 that take a path. Each keeps the kernel's copy of it in a frame of its
// own: a KiB in viv_tier2's would lie under every call of either ABI (ARCH 8.12). An embedded NUL
// (a peer thread rewrote the path between the two reads of it) is EINVAL.
static __attribute__((noinline))
s64 viv_open_create_path(struct Proc *p, u64 path_va, u32 omode, u32 perm,
                         const struct sys_open_finish *how) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    u32  len = 0;
    s64  rc  = viv_copy_user_path(path_va, kpath, &len);
    if (rc != 0)                                     return rc;
    return sys_open_create_kpath_how(p, SYS_WALK_OPEN_FROM_ROOT, kpath, len,
                                     (u64)omode, (u64)perm, how);
}

static __attribute__((noinline))
s64 viv_open_path(struct Proc *p, u64 start_fd, u64 path_va, u32 omode,
                  const struct sys_open_finish *how) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    u32  len = 0;
    s64  rc  = viv_copy_user_path(path_va, kpath, &len);
    if (rc != 0)                                     return rc;
    struct viv_call c;
    vivarium_openat_build(start_fd, path_va, len, omode, &c);
    return sys_open_kpath_how(p, c.args[0], kpath, c.args[2], c.args[3], how);
}

static __attribute__((noinline))
s64 viv_stat_path(struct Proc *p, u64 path_va, u32 sflags, struct t_stat *ks) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    u32  len = 0;
    s64  rc  = viv_copy_user_path(path_va, kpath, &len);
    return rc != 0 ? rc : sys_stat_for_proc(p, kpath, len, sflags, ks);
}

static __attribute__((noinline))
s64 viv_open_private_path(struct Proc *p, u64 path_va, u64 omode, struct Spoor **out,
                          rights_t *rights_out) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    u32  len = 0;
    s64  rc  = viv_copy_user_path(path_va, kpath, &len);
    return rc != 0 ? rc : sys_open_private(p, kpath, len, omode, out, rights_out);
}

static __attribute__((noinline))
s64 viv_readlink_path(struct Proc *p, u64 path_va, u64 buf_va, u64 bufsiz) {
    char kpath[SYS_OPEN_PATH_MAX + 1];
    u32  len = 0;
    s64  rc  = viv_copy_user_path(path_va, kpath, &len);
    return rc != 0 ? rc : sys_readlink_for_proc(p, kpath, len, buf_va, bufsiz);
}

static s64 viv_tier2(struct exception_context *ctx, struct Proc *p,
                     u64 linux_nr, const u64 *args) {
    switch (linux_nr) {
    // pid, tid and sig are each an int in Linux's prototype, so the high half
    // of the register is not part of the argument: Linux narrows it away, and
    // so does the shell. A negative sig stays negative, and out of range.
    case VIV_LINUX_KILL:
        // kill(pid, sig): x0 pid, x1 sig.
        return viv_kill(ctx, p, (int)(s32)args[0], 0, (u64)(s64)(s32)args[1]);

    case VIV_LINUX_TKILL:
        // tkill(tid, sig): Linux refuses a tid <= 0 with EINVAL.
        if ((s32)args[0] <= 0) return -(s64)T_E_INVAL;
        return viv_kill(ctx, p, 0, (int)(s32)args[0], (u64)(s64)(s32)args[1]);

    case VIV_LINUX_TGKILL:
        // tgkill(tgid, tid, sig): both ids must be positive (EINVAL).
        if ((s32)args[0] <= 0 || (s32)args[1] <= 0) return -(s64)T_E_INVAL;
        return viv_kill(ctx, p, (int)(s32)args[0], (int)(s32)args[1],
                        (u64)(s64)(s32)args[2]);

    case VIV_LINUX_OPENAT: {
        // openat(dirfd, path, flags, mode): x0 dirfd, x1 path, x2 flags,
        // x3 mode (read only by the O_CREAT arm).
        //
        // #50: O_CREAT WITHOUT O_PATH routes to the create arm (Linux's
        // O_PATH ignores O_CREAT -- open(2): every flag but CLOEXEC/
        // DIRECTORY/NOFOLLOW -- so that combination stays on the plain
        // decide, the exact Linux contour). The routing reads only register
        // bits; both decides stay pure and each owns its whole domain.
        if (((u32)args[2] & (u32)VIV_O_CREAT) &&
            !((u32)args[2] & (u32)VIV_O_PATH)) {
            u32  omode   = 0;
            u32  perm    = 0;
            bool cloexec = false;
            if (vivarium_openat_create_decide(args[0], args[2], args[3],
                                              &omode, &perm, &cloexec)
                    != VIV_TRANSLATED)
                return -(s64)T_E_NOSYS;         // out of domain -> V-3 forwards
            // DECIDE BEFORE MEASURE (vivarium.h): the measurement is a
            // faultable user read the supervisor-bound path must not take.
            // O_CLOEXEC lands with the descriptor, in the install's own
            // hold: set afterwards by number, it could flag whatever a peer
            // thread had put at that number by then.
            const struct sys_open_finish how = { .cloexec = cloexec };
            return viv_open_create_path(p, args[1], omode, perm, &how);
        }

        u64  start_fd = 0;
        u32  omode    = 0;
        bool cloexec  = false;
        bool dir_required = false;
        if (vivarium_openat_decide(args[0], args[2], &start_fd, &omode,
                                   &cloexec, &dir_required)
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;             // out of domain -> V-3 forwards
        // DECIDE BEFORE MEASURE: the measurement is a faultable user read, and
        // a call we were going to hand to the supervisor must not take that
        // fault in the kernel fast path (vivarium.h).
        // O_DIRECTORY (the getdents64 chunk) is checked on the resolved
        // Spoor's own qid -- no extra RPC, no TOCTOU -- BEFORE anything is
        // installed, so a non-directory answers ENOTDIR (the row musl's
        // opendir depends on) without a descriptor ever existing. #151:
        // O_CLOEXEC is a property of the DESCRIPTOR, so it is set in the
        // install's own hold; set afterwards by number, it could flag whatever
        // a peer thread had put at that number by then.
        const struct sys_open_finish how = { .cloexec = cloexec,
                                             .dir_required = dir_required };
        return viv_open_path(p, start_fd, args[1], omode, &how);
    }

    case VIV_LINUX_MKDIRAT: {
        // mkdirat(dirfd, path, mode): x0 dirfd, x1 path, x2 mode. The kernel
        // core's exclusive arm with DMDIR (perm carries the bit from the
        // decide); omode 0 == OREAD -- the SYS_WALK_CREATE contract opens a
        // DMDIR create OREAD regardless.
        u32 perm = 0;
        if (vivarium_mkdirat_decide(args[0], args[2], &perm) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        // Linux mkdirat returns 0, not a descriptor: the native whole-path mkdir.
        u32 path_len = 0;
        s64 m = viv_measure_user_path(args[1], &path_len);
        if (m != 0)                                  return m;
        return sys_mkdir_path(p, args[1], path_len, 0, (u64)perm);
    }

    case VIV_LINUX_UNLINKAT: {
        // unlinkat(dirfd, path, flags): x0 dirfd, x1 path, x2 flags. The
        // decide maps flags onto SYS_UNLINK's (0 <-> file, AT_REMOVEDIR <->
        // REMOVEDIR); the rest is SYS_UNLINK with a whole path.
        u32 tflags = 0;
        if (vivarium_unlinkat_decide(args[0], args[2], &tflags)
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        u32 path_len = 0;
        s64 m = viv_measure_user_path(args[1], &path_len);
        if (m != 0)                                  return m;
        return sys_unlink_in(p, SYS_NAME_IS_PATH, args[1], path_len, tflags);
    }

    case VIV_LINUX_RENAMEAT:
    case VIV_LINUX_RENAMEAT2: {
        // renameat(olddirfd, oldpath, newdirfd, newpath): x0..x3;
        // renameat2 adds flags in x4 (admitted: exactly 0). One decide, then
        // SYS_RENAME with two whole paths (Linux's replace-existing atomicity IS
        // its contract).
        u64 rflags = (linux_nr == VIV_LINUX_RENAMEAT2) ? args[4] : 0;
        if (vivarium_renameat_decide(args[0], args[2], rflags)
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        u32 old_len = 0, new_len = 0;
        s64 m = viv_measure_user_path(args[1], &old_len);
        if (m == 0) m = viv_measure_user_path(args[3], &new_len);
        if (m != 0)                                  return m;
        return sys_rename_in(p, SYS_NAME_IS_PATH, args[1], old_len,
                             SYS_NAME_IS_PATH, args[3], new_len);
    }

    case VIV_LINUX_GETDENTS64:
        return viv_getdents64_run(p, args);

    case VIV_LINUX_FSYNC:
    case VIV_LINUX_FDATASYNC: {
        // fsync(fd) / fdatasync(fd): the native durability core with an
        // EXPLICIT datasync word. These are T2 shells and not T1 renumbers
        // for one load-bearing reason: Linux passes ONE argument, so x1 is
        // whatever the caller left there -- and SYS_FSYNC reads x1 as
        // datasync, so a T1 verbatim copy would let register garbage flip a
        // full fsync into data-only, a silent wrong answer. The native core
        // takes either right (vote M22), so fsync on an O_RDONLY fd -- git
        // fsyncs directory fds when core.fsync is enabled -- works as on
        // Linux. An O_PATH fd syncs too, where Linux answers EBADF (vote
        // M22a: corvus syncs its directories through navigation handles).
        // fsync/fdatasync(unsigned int fd).
        return sys_fsync_handler((u64)(u32)args[0],
                                 (linux_nr == VIV_LINUX_FDATASYNC) ? 1 : 0);
    }

    case VIV_LINUX_FCNTL: {
        // fcntl(fd, cmd, arg): x0 fd, x1 cmd, x2 arg.
        enum viv_fcntl_op op = VIV_FCNTL_UNSERVED;
        bool cloexec = false;
        u64  min_fd  = 0;
        if (vivarium_fcntl_decide(args[1], args[2], &op, &cloexec, &min_fd)
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;             // an unserved cmd; see vivarium.h
        // Linux declares the fd an unsigned int: only the low 32 bits name it,
        // as for cmd and the F_DUPFD minimum. Bound BEFORE narrowing to hidx_t,
        // so a negative-as-int fd cannot wrap into a valid-looking index.
        u32 fd32 = (u32)args[0];
        if (fd32 >= (u32)HANDLE_NUMBER_MAX)            return -(s64)T_E_BADF;
        hidx_t fd = (hidx_t)fd32;

        switch (op) {
        case VIV_FCNTL_GETFD: {
            int on = handle_get_cloexec(p, fd);
            if (on < 0)                              return -(s64)T_E_BADF;
            return on ? (s64)VIV_FD_CLOEXEC : 0;
        }
        case VIV_FCNTL_SETFD:
            if (handle_set_cloexec(p, fd, cloexec) != 0) return -(s64)T_E_BADF;
            return 0;
        case VIV_FCNTL_DUPFD: {
            // Linux answers EINVAL when the minimum exceeds the fd limit -- an
            // ARGUMENT error, distinct from the EMFILE it gives when the limit
            // is merely reached -- but only for an OPEN fd: it looks the
            // descriptor up first. So the minimum is clamped (narrowing a huge
            // one could wrap into range) and the checked core, which tests
            // the source before the minimum, decides between the two.
            hidx_t floor = min_fd >= (u64)HANDLE_NUMBER_MAX ? HANDLE_NUMBER_MAX
                                                            : (hidx_t)min_fd;
            // The alias rule (VIVARIUM 5.5.2): a socket source's row is copied
            // onto the new number after the install; room checked first so a
            // refused fcntl leaves the table untouched. Before this, F_DUPFD of
            // a socket minted a second fd on the data Spoor with NO row -- the
            // silent "omit" half-service (reads fine, getpeername EBADF).
            struct viv_socktab *dstab =
                __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
            if (!viv_socktab_alias_fits(dstab, (s32)fd, -1))
                return -(s64)T_E_MFILE;
            // The number is RESERVED, the row is copied onto it, and only then
            // is the dup installed there: a refusal at any step returns a
            // number no other thread could see, where closing an installed
            // one would close whatever a peer had put at it by then.
            hidx_t nfd = handle_reserve(p, floor);
            // The two errnos are LOAD-BEARING to a shell and not
            // interchangeable: busybox ash's redirect() probes the TARGET fd of
            // every `N>&M` with fcntl(N, F_DUPFD, 10) precisely to learn whether
            // N is open -- EBADF means "not open, nothing to save", and ANY
            // other errno is "strange" and aborts the command
            // (`fcntl(3,F_DUPFD,10): No file descriptors available`, once per
            // `3>&1` in the L-6c gate). POSIX: closed fd -> EBADF; table full
            // -> EMFILE. A reservation knows nothing of the source, so that is
            // looked up first when one fails; then its own answer stands (EINVAL
            // for the minimum, EMFILE, ENOMEM). The dup's own refusal is
            // decided under the table lock that decided it (B-3b); a non-dup-able
            // kind stays EMFILE, as Linux has no "exists but cannot be
            // duplicated" answer.
            if (nfd < 0)
                return handle_get_cloexec(p, fd) < 0 ? -(s64)T_E_BADF : (s64)nfd;
            if (viv_socktab_alias(dstab, (s32)fd, (s32)nfd) < 0) {
                handle_unreserve(p, nfd);
                return -(s64)T_E_MFILE;
            }
            int dr = handle_dup_into_reserved(p, fd, nfd, cloexec);
            if (dr < 0) {
                viv_socktab_drop(dstab, (s32)nfd);   // the reserved number's own row
                handle_unreserve(p, nfd);
                return dr == -T_E_BADF ? -(s64)T_E_BADF : -(s64)T_E_MFILE;
            }
            return (s64)nfd;
        }
        case VIV_FCNTL_GETFL: {
            // The open-file status word: the access mode, O_NONBLOCK and
            // O_APPEND. Plan 9 OREAD/OWRITE/ORDWR (0/1/2) share their encoding
            // byte-for-byte with Linux O_RDONLY/WRONLY/RDWR, so `omode & 3` IS
            // the Linux access mode. git's `F_GETFL` -> `F_SETFL(flags |
            // O_NONBLOCK)` idiom round-trips the access mode through F_SETFL
            // (which ignores it), so this is exact for that path and faithful
            // for a reader of the mode.
            struct handle_status st;
            if (handle_get_status(p, fd, &st) != 0)  return -(s64)T_E_BADF;
            u64 fl = (u64)(st.omode & 3u);
            if (st.nonblock)                      fl |= (u64)VIV_O_NONBLOCK;
            if (st.omode & SYS_WALK_OPEN_OAPPEND) fl |= (u64)VIV_O_APPEND;
            return (s64)fl;
        }
        case VIV_FCNTL_SETFL: {
            // Linux's F_SETFL changes O_APPEND, O_ASYNC, O_DIRECT, O_NOATIME and
            // O_NONBLOCK, and drops every other bit. Only O_NONBLOCK has a
            // mechanism here: O_APPEND lives in the server's open of the file,
            // and the other three have none. So a request that restates
            // O_APPEND is served, and one that flips it, or asks for any of the
            // three, is EINVAL (Pouch's answer for the same request) rather
            // than silently dropped. Linux would serve each of them on a file
            // that takes it, so this is a refusal where Linux serves, chosen
            // over a silent drop (OPEN-BUGS O4, 2026-10-14).
            // The arg is args[2]. On a /net socket the mode lives at netd too
            // (NP-5c), so the socket arm carries it there.
            struct handle_status cur;
            if (handle_get_status(p, fd, &cur) != 0)  return -(s64)T_E_BADF;
            bool was_append = (cur.omode & SYS_WALK_OPEN_OAPPEND) != 0;
            bool want_append = (args[2] & (u64)VIV_O_APPEND) != 0;
            if (was_append != want_append ||
                (args[2] & (u64)(VIV_O_ASYNC | VIV_O_DIRECT | VIV_O_NOATIME)))
                return -(s64)T_E_INVAL;
            bool on = (args[2] & (u64)VIV_O_NONBLOCK) != 0;
            struct viv_socktab *ntab =
                __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
            struct viv_sock ne;
            if (ntab && viv_socktab_get(ntab, (s32)fd, &ne))
                return viv_sock_set_nonblock(p, fd, &ne, on);
            if (handle_set_nonblock(p, fd, on) != 0) return -(s64)T_E_BADF;
            return 0;
        }
        default:
            return -(s64)T_E_NOSYS;
        }
    }

    case VIV_LINUX_DUP: {
        // dup(oldfd): x0 oldfd. aarch64 HAS the plain dup (23); musl's dup() is
        // this number. git's transport-helper dup()s the helper's output fd to
        // wrap it in a FILE*, so the external-helper transports (git-remote-https)
        // need it -- FORWARD answered ENOSYS ("can't dup helper output fd:
        // Function not implemented"), which stops every https clone. Semantics:
        // lowest free fd, rights preserved VERBATIM (I-6-safe -- no widen),
        // cloexec clear -- exactly F_DUPFD with min 0 (reserve, alias, then
        // handle_dup_into_reserved). No flags word, so no decide function.
        u32 oldfd = (u32)args[0];
        if (oldfd >= (u32)HANDLE_NUMBER_MAX)  return -(s64)T_E_BADF;

        // THE ALIAS RULE (operator-voted with the fork copy, VIVARIUM 5.5.2):
        // a socket SOURCE is no longer declined -- the new number gets its OWN
        // copy of the source's row (fresh epoch; viv_socktab_alias). Room is
        // checked BEFORE the install so a refused dup never touches the table,
        // and the alias runs AFTER it so a refused install never mints a row.
        // The residual -- a peer thread claiming the last row between the two,
        // or turning oldfd into a socket after the check -- is a guest racing
        // its OWN table: the locked ops keep the kernel sound, and the guest's
        // view is what races (the pre-N-3 argument was that no peer existed;
        // the lock replaced it when the thread set was admitted).
        struct viv_socktab *stab =
            __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
        if (!viv_socktab_alias_fits(stab, (s32)oldfd, -1))
            return -(s64)T_E_MFILE;

        // Reserve, alias, then install, exactly as the F_DUPFD arm.
        hidx_t nfd = handle_reserve(p, 0);
        // Split EBADF (closed source) from EMFILE (no number free / a non-dup-able
        // kind), exactly as the F_DUPFD arm: the two errnos are load-bearing and
        // not interchangeable. A failed reservation knows nothing of the source, so
        // the liveness check (the same lookup GETFD uses) comes first; the dup's own
        // refusal is decided under the table lock that decided it.
        if (nfd < 0)
            return handle_get_cloexec(p, (hidx_t)oldfd) < 0 ? -(s64)T_E_BADF : (s64)nfd;
        if (viv_socktab_alias(stab, (s32)oldfd, (s32)nfd) < 0) {
            // Lost the room to a peer. Returning the reservation restores the
            // pre-call state exactly -- better than handing back a socket fd
            // the socket arms would not recognize.
            handle_unreserve(p, nfd);
            return -(s64)T_E_MFILE;
        }
        int dr = handle_dup_into_reserved(p, (hidx_t)oldfd, nfd, false);
        if (dr < 0) {
            viv_socktab_drop(stab, (s32)nfd);       // the reserved number's own row
            handle_unreserve(p, nfd);
            return dr == -T_E_BADF ? -(s64)T_E_BADF : -(s64)T_E_MFILE;
        }
        return (s64)nfd;
    }

    case VIV_LINUX_DUP3: {
        // dup3(old, new, flags): x0 old, x1 new, x2 flags. (#157 -- aarch64 has
        // no dup2 number, so musl compiles dup2() into this; a shell's
        // redirection plumbing cannot reach a pipeline without it.)
        bool cloexec = false;
        if (vivarium_dup3_decide(args[2], &cloexec) != VIV_TRANSLATED)
            return -(s64)T_E_INVAL;   // Linux's OWN answer -- see below

        // LINUX'S CHECK ORDER, REPRODUCED, because it is observable. ksys_dup3
        // does flags-EINVAL, then old==new-EINVAL, then newfd-range-EBADF, then
        // the oldfd lookup. In particular `old == new` is EINVAL *even when old
        // is closed*, because the equality precedes the lookup -- so the two
        // cannot be reordered without changing what a conformance test sees.
        //
        // The EINVAL above is NOT the ENOSYS decline every other T2 row gives
        // for an out-of-domain argument, and the difference is the point: this
        // row's served set is EQUAL to Linux's, not a subset of it, so a flags
        // word we refuse is one Linux refuses too. Answering ENOSYS would claim
        // the surface is absent, which would be false. (V-2d's munmap note made
        // the same distinction for len==0 and a misaligned addr.)
        //
        // Both fds narrow to 32 bits BEFORE the comparison: Linux declares them
        // `unsigned int`, so dup3(1<<32, 0, 0) compares 0 against 0 and is
        // EINVAL there. Comparing the raw registers would call it a valid dup.
        u32 oldfd = (u32)args[0];
        u32 newfd = (u32)args[1];
        if (oldfd == newfd)                return -(s64)T_E_INVAL;
        if (newfd >= (u32)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;
        if (oldfd >= (u32)HANDLE_NUMBER_MAX) return -(s64)T_E_BADF;

        // THE ALIAS RULE (operator-voted; VIVARIUM 5.5.2) replaces the socket
        // DECLINE this arm carried since #157: `dup2(sockfd, 0)`, the inetd
        // idiom, now works -- the target number gets its OWN copy of the
        // source's row. The room check precedes every mutation (a refused dup3
        // must leave the table untouched); when `new` already carries a row the
        // alias reuses that slot (replace-on-claim), so it cannot run out.
        struct viv_socktab *stab =
            __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
        if (!viv_socktab_alias_fits(stab, (s32)oldfd, (s32)newfd))
            return -(s64)T_E_MFILE;

        // The install. A -1 here is an empty `old` or a source the alias gate
        // refuses (hardware / Srv / Loom / a devsrv connection Spoor). EBADF is
        // the honest answer to both: Linux has no "this descriptor exists but
        // cannot be duplicated" state, and the second case is unreachable for a
        // phenotyped Proc anyway -- it cannot create such a handle (the create
        // syscalls are native numbers it does not decode) and rfork's copy
        // refuses to inherit one, leaving a hole.
        hidx_t dr = handle_dup_to(p, (hidx_t)oldfd, (hidx_t)newfd, cloexec);
        // `new` is another call's reserved number (an open, socket, accept or
        // dup in flight on a peer thread): Linux's own dup2/dup3 answer.
        if (dr == HANDLE_DUP_TO_BUSY)       return -(s64)T_E_BUSY;
        if (dr == -T_E_NOMEM)               return -(s64)T_E_NOMEM;
        if (dr < 0)                         return -(s64)T_E_BADF;

        // THE fd-FREEING OBLIGATION, paid for `new`. dup3 closed whatever was
        // there, so a (proto, N) entry keyed on that number must not outlive it.
        //
        // AFTER the install, deliberately. Dropping first would leave a window
        // with the number's old row gone while its old descriptor still lives;
        // here the number -- handle_dup_to overwrites the slot in one lock hold --
        // so no such window exists, and dropping first would instead mean a
        // REFUSED dup3 (the -1 above) had already destroyed the guest's live
        // socket state at `new`. Between the install and this point a peer
        // thread could observe `new` naming old's object while its socktab
        // entry is still the stale pre-dup3 one; that is a guest doing dup3
        // ONTO a number another of its threads is using -- a race on its own
        // fd, memory-safe and the guest's own bug.
        //
        // A socket source pays it INSIDE the alias (its replace-on-claim clears
        // the stale row in the same lock hold that claims the copy); any other
        // source pays it with the plain drop. An alias that lost its room to a
        // peer (-1, the guest's own race) falls back to the drop: the number is
        // already overwritten, so no unwind restores anything, and a dropped
        // row beats a stale one.
        if (viv_socktab_alias(stab, (s32)oldfd, (s32)newfd) != 1)
            viv_socktab_drop(stab, (s32)newfd);

        return (s64)newfd;
    }

    case VIV_LINUX_PIPE2: {
        // pipe2(fds, flags): x0 int[2], x1 flags. (#155 -- a shell cannot build
        // a pipeline without it, and aarch64 has no legacy `pipe` to fall back
        // on: musl's pipe() IS this number with flags 0.)
        bool cloexec = false;
        if (vivarium_pipe2_decide(args[1], &cloexec) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;             // out of domain -> V-3 forwards

        // DECIDE, then RANGE-CHECK, then create. Both refusals precede the
        // allocation on purpose: a call that was never going to land its result
        // should not cost a pipe ring and two descriptors first.
        if (!sys_validate_user_buf(args[0], sizeof(s32) * 2))
            return -(s64)T_E_FAULT;

        hidx_t        rd = -1, wr = -1;
        struct Spoor *rsp, *wsp;
        // A number that cannot be had says why (EMFILE, ENOMEM); a pipe that
        // cannot be made is ENFILE, Linux's own answer when it cannot allocate
        // one (create_pipe_files).
        bool no_pipe;
        int rrc = sys_pipe_reserve(p, &rd, &wr, &rsp, &wsp, &no_pipe);
        if (rrc < 0) return no_pipe ? -(s64)T_E_NFILE : (s64)rrc;

        // THE COPY-OUT IS STILL FALLIBLE despite the range check above, which
        // only proves the VA band -- the page can be absent, read-only, or
        // unmapped by a peer thread between the two. So it runs between the
        // reservation and the install, as Linux's do_pipe2 orders it: a fault
        // returns two numbers no other thread could see and costs the guest
        // nothing, where closing installed descriptors by number would close
        // whatever a peer thread had put there by then.
        s32 pair[2] = { (s32)rd, (s32)wr };
        if (uaccess_copy_out(args[0], pair, sizeof(pair)) != 0) {
            sys_pipe_abandon(p, rd, wr, rsp, wsp);
            return -(s64)T_E_FAULT;
        }

        // #151: close-on-exec is a property of the DESCRIPTOR; pipe2's flag is
        // not per-end, and it lands in each install's own hold.
        sys_pipe_install(p, rd, wr, rsp, wsp, cloexec);
        return 0;
    }

    case VIV_LINUX_FSTAT: {
        // fstat(unsigned int fd, statbuf): x0 fd, x1 statbuf.
        struct t_stat ks;
        s64 rc = sys_fstat_for_proc(p, (u64)(u32)args[0], &ks);
        if (rc != 0)                                 return rc;
        return viv_stat_copy_out(args[1], &ks);
    }

    case VIV_LINUX_NEWFSTATAT: {
        // newfstatat(dirfd, path, statbuf, flags): x0 dirfd, x1 path,
        // x2 statbuf, x3 flags. openat's front half joined to fstat's back
        // half -- which is exactly why vivarium.c has no _fstatat_build.
        // D-1: lstat (AT_SYMLINK_NOFOLLOW) is TRANSLATED now -- the decide's
        // out-param becomes the resolver's no-follow flag.
        u32 viv_sflags = 0;
        if (vivarium_fstatat_decide(args[0], args[3], &viv_sflags)
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        struct t_stat ks;
        s64 rc = viv_stat_path(p, args[1], viv_sflags ? (u32)STALK_NOFOLLOW : 0u, &ks);
        if (rc != 0)                                 return rc;
        return viv_stat_copy_out(args[2], &ks);
    }

    case VIV_LINUX_MMAP:
        return viv_mmap(p, args);

    case VIV_LINUX_MUNMAP: {
        // munmap(addr, len): x0 addr, x1 len.
        //
        // #199 widened this row from exact-match to whole VMAs inside a range
        // (musl's unmap_library munmaps a D-3b-split library in one call);
        // B-1a' made it the Linux range form outright: a mapping the range
        // cuts is trimmed or split, holes are fine, an empty range succeeds.
        // The errno passes through -- ACCES for a CODE region (I-42's pair
        // lifetime), NOMEM for no headroom to split -- and coordinates outside
        // the burrow window, where every ELF, stack, guard and vDSO mapping
        // lives and this row is not served, are declined (NOSYS): claiming
        // success would leave a mapping the guest believes is gone.
        //
        // The two argument errors are reproduced up front because Linux gives
        // them a specific errno that a decline would replace with ENOSYS.
        if (args[0] & (PAGE_SIZE - 1)) return -(s64)T_E_INVAL;
        if (args[1] == 0)              return -(s64)T_E_INVAL;
        return sys_munmap_range_for_proc(p, args[0], args[1]);
    }

    case VIV_LINUX_MPROTECT: {
        // mprotect(addr, len, prot): x0 addr, x1 len, x2 prot. B-1a: a
        // translated row over SYS_BURROW_PROTECT (ARCH 6.5), ending the ENOSYS
        // that musl tolerated and glibc would not have.
        //
        // The domain is the prot word (vivarium_mprotect_decide): R / W / X in
        // any combination translate; a bit we cannot honour (BTI, MTE, the
        // GROWS* pair) declines. The two argument answers Linux gives a specific
        // errno are reproduced here: a zero length succeeds having touched
        // nothing, and an unaligned address is EINVAL (the target's own
        // answer). PROT_WRITE alone maps RW (AArch64 has no write-only AP;
        // Linux does the same). Everything else -- X refused first with EACCES
        // (never a target), EACCES for a raise above the ceiling (Linux's own
        // "cannot be given the specified access"), ENOMEM for a hole -- is the
        // native syscall's answer, and its errno values are Linux's.
        if (vivarium_mprotect_decide(args[0], args[1], args[2]) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        // Linux tests the alignment BEFORE the zero length (do_mprotect_pkey):
        // mprotect(unaligned, 0, prot) is EINVAL, not a no-op (audit F6).
        if (args[0] & (PAGE_SIZE - 1)) return -(s64)T_E_INVAL;
        if (args[1] == 0) return 0;
        u32 mpr   = (u32)args[2];
        u64 nprot = 0;
        if (mpr & VIV_PROT_READ)  nprot |= BURROW_PROT_READ;
        if (mpr & VIV_PROT_WRITE) nprot |= BURROW_PROT_READ | BURROW_PROT_WRITE;
        if (mpr & VIV_PROT_EXEC)  nprot |= BURROW_PROT_EXEC;   // refused at the boundary
        return sys_burrow_protect_for_proc(p, args[0], args[1], nprot, 0);
    }

    case VIV_LINUX_MADVISE: {
        // madvise(addr, len, advice): x0 addr, x1 len, x2 advice. B-1b: the
        // release row over SYS_BURROW_DECOMMIT (ARCH 6.5 "Capacity"), so a
        // Linux allocator's MADV_DONTNEED / MADV_FREE returns pages the way
        // Pouch's and the native one's do.
        //
        // The domain is the advice word (vivarium_madvise_decide): the two
        // release advices translate to the decommit core, whose errnos are
        // Linux's (ENOMEM for a hole, EINVAL for a mapping the release cannot
        // apply to); the pure hints answer as Linux does -- 0 over a mapped
        // range, ENOMEM over a hole -- and change nothing; an advice we do not
        // model (the fork-semantic pair, KSM, the poison testers) declines.
        // Linux's argument order (do_madvise): the advice first, then the
        // alignment, then a zero length succeeds having touched nothing.
        //
        // The core is window-confined (like the range detach): text, data, the
        // stack and the vDSO lie below the burrow window and are never the
        // phenotype's to release, so it declines them. Linux answers ENOMEM for
        // a hole wherever the hole lies, so an UNMAPPED range outside the
        // window says so (pheno-probe L23m); a mapped one stays declined, its
        // bytes untouched (L23s / L23t) -- a false ENOMEM there would tell an
        // allocator its own .bss is unmapped.
        enum viv_madvise_kind kind;
        if (vivarium_madvise_decide(args[2], &kind) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        if (args[0] & (PAGE_SIZE - 1)) return -(s64)T_E_INVAL;
        if (args[1] == 0) return 0;
        u64 hlen = (args[1] + (PAGE_SIZE - 1)) & ~(u64)(PAGE_SIZE - 1);
        if (hlen < args[1] || args[0] + hlen < args[0]) return -(s64)T_E_INVAL;
        if (kind == VIV_MADVISE_RELEASE || kind == VIV_MADVISE_DONTNEED) {
            s64 rc = kind == VIV_MADVISE_DONTNEED
                   ? sys_burrow_dontneed_core(p, args[0], args[1])
                   : sys_burrow_decommit_core(p, args[0], args[1]);
            if (rc != -(s64)T_E_NOSYS) return rc;
            spin_lock(&p->as->lock);
            bool held = vma_range_is_mapped_in(p->as, args[0], args[0] + hlen);
            spin_unlock(&p->as->lock);
            return held ? -(s64)T_E_NOSYS : -(s64)T_E_NOMEM;
        }
        spin_lock(&p->as->lock);
        bool mapped = vma_range_is_mapped_in(p->as, args[0], args[0] + hlen);
        spin_unlock(&p->as->lock);
        return mapped ? 0 : -(s64)T_E_NOMEM;
    }

    case VIV_LINUX_RT_SIGACTION: {
        // rt_sigaction(sig, act, oldact, sigsetsize): x0 sig, x1 act,
        // x2 oldact, x3 sigsetsize.
        //
        // Two user structs, both the fixed 32-byte aarch64 shape (see
        // VIV_KSIGACTION_SIZE for why that is a constant and not a runtime
        // discrimination).
        struct viv_ksigaction act = { .handler = VIV_SIG_DFL, .flags = 0,
                                      .restorer = 0, .mask = 0 };
        if (args[1] != 0) {
            if (!sys_validate_user_buf(args[1], VIV_KSIGACTION_SIZE))
                return -(s64)T_E_FAULT;
            // The whole struct, not just the two fields the decision needs:
            // V-6c honours the handler AND the restorer (the guest's return
            // trampoline), so a partial read would install a handler with no
            // way back.
            if (viv_load_u64(args[1], &act.handler) != 0) return -(s64)T_E_FAULT;
            if (viv_load_u64(args[1] + VIV_KSIGACTION_OFF_FLAGS, &act.flags) != 0)
                return -(s64)T_E_FAULT;
            if (viv_load_u64(args[1] + VIV_KSIGACTION_OFF_RESTORER,
                             &act.restorer) != 0) return -(s64)T_E_FAULT;
            if (viv_load_u64(args[1] + VIV_KSIGACTION_OFF_MASK, &act.mask) != 0)
                return -(s64)T_E_FAULT;
        }

        // A pure QUERY (act == NULL) is decided as a SIG_DFL set: same signal
        // range, same sigsetsize, same "is this a signal we model at all" test.
        // Answering a query about a signal we do not track would mean inventing
        // a disposition for it.
        if (vivarium_sigaction_decide(args[0], act.handler, act.flags, args[3])
                != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;

        enum viv_signote note = viv_signal_note(args[0]);

        // Report the PREVIOUS disposition before installing the new one, so a
        // save/restore pair round-trips. Writing the FULL struct matters --
        // musl reads ksa_old.mask out of an UNINITIALISED stack local, so a
        // short write leaves it holding whatever was on the stack.
        if (args[2] != 0) {
            if (!sys_validate_user_buf(args[2], VIV_KSIGACTION_SIZE))
                return -(s64)T_E_FAULT;
            struct viv_sigtab *cur = __atomic_load_n(&p->sigtab,
                                                     __ATOMIC_ACQUIRE);
            struct viv_ksigaction prev = { .handler = VIV_SIG_DFL, .flags = 0,
                                           .restorer = 0, .mask = 0 };
            if (!viv_sigtab_note_handler(cur, note, &prev) &&
                viv_sigtab_note_ignored(cur, note))
                prev.handler = VIV_SIG_IGN;
            if (viv_store_u64(args[2], prev.handler) != 0)
                return -(s64)T_E_FAULT;
            if (viv_store_u64(args[2] + VIV_KSIGACTION_OFF_FLAGS, prev.flags) != 0)
                return -(s64)T_E_FAULT;
            if (viv_store_u64(args[2] + VIV_KSIGACTION_OFF_RESTORER,
                              prev.restorer) != 0) return -(s64)T_E_FAULT;
            if (viv_store_u64(args[2] + VIV_KSIGACTION_OFF_MASK, prev.mask) != 0)
                return -(s64)T_E_FAULT;
        }

        if (args[1] == 0) return 0;         // query only; nothing to install

        // SIG_DFL is the state a Proc with no table is already in, so it only
        // needs a table when there is one to clear. That keeps a guest which
        // merely RESETS dispositions (the common post-fork cleanup) from
        // allocating anything at all.
        struct viv_sigtab *tab = __atomic_load_n(&p->sigtab, __ATOMIC_ACQUIRE);
        if (!(act.handler == VIV_SIG_DFL && !tab)) {
            if (!tab) {
                tab = viv_sigtab_of(p);
                if (!tab) return -(s64)T_E_NOMEM;
            }
            viv_sigtab_store(p, tab, note, &act);
        }

        viv_sigaction_settled(p, note, &act);
        return 0;
    }

    case VIV_LINUX_RT_SIGPROCMASK: {
        // rt_sigprocmask(how, set, oldset, sigsetsize): x0 how, x1 set,
        // x2 oldset, x3 sigsetsize.
        //
        // The target is the per-THREAD note_mask, which is the right
        // granularity by construction: notes.h built it "so multi-thread Procs
        // can have different threads accept different signals -- POSIX
        // pthread_sigmask semantics".
        if (vivarium_sigprocmask_decide(args[0], args[3]) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;

        struct Thread *t = current_thread();
        if (!t) return -(s64)T_E_INVAL;

        u64 want = 0;
        if (args[1] != 0) {
            if (!sys_validate_user_buf(args[1], sizeof(u64)))
                return -(s64)T_E_FAULT;
            if (viv_load_u64(args[1], &want) != 0) return -(s64)T_E_FAULT;
        }

        // Read the old mask BEFORE mutating, and report it out FIRST, so a
        // faulting oldset pointer leaves the mask untouched -- the same
        // observable atomicity sys_note_mask_handler restores by hand on its
        // own writeback failure.
        u64 old_notes = t->note_mask;
        if (args[2] != 0) {
            if (!sys_validate_user_buf(args[2], sizeof(u64)))
                return -(s64)T_E_FAULT;
            if (viv_store_u64(args[2],
                              viv_notemask_to_sigset(old_notes,
                                                     &g_viv_notebits)) != 0)
                return -(s64)T_E_FAULT;
        }

        if (args[1] == 0) return 0;         // query only

        u64 bits = viv_sigset_to_notemask(want, &g_viv_notebits);
        switch (args[0]) {
        case VIV_SIG_BLOCK:   t->note_mask = old_notes | bits;   break;
        case VIV_SIG_UNBLOCK: t->note_mask = old_notes & ~bits;  break;
        // SETMASK replaces outright. Sound here because a Linux-phenotype Proc
        // reaches note_mask through this row only -- SYS_NOTE_MASK is a native
        // number a guest does not call.
        case VIV_SIG_SETMASK: t->note_mask = bits;               break;
        default:              return -(s64)T_E_INVAL;   // decide screened this
        }
        return 0;
    }

    case VIV_LINUX_RT_SIGSUSPEND: {
        // rt_sigsuspend(set, sigsetsize): x0 set, x1 sigsetsize. Through the mask row's
        // translation, so SIGKILL drops and a tty signal lets in or holds its family.
        if (args[1] != sizeof(u64)) return -(s64)T_E_INVAL;
        u64 want = 0;
        if (!sys_validate_user_buf(args[0], sizeof(u64)) || viv_load_u64(args[0], &want) != 0)
            return -(s64)T_E_FAULT;
        return notes_wait_suspend(current_thread(),
                                  viv_sigset_to_notemask(want, &g_viv_notebits));
    }

    case VIV_LINUX_RT_SIGPENDING: {
        // rt_sigpending(set, sigsetsize): x0, x1. Linux takes a smaller size and copies
        // that much. This row wants the whole word, as its neighbours do, and no libc
        // passes less.
        if (args[1] != sizeof(u64)) return -(s64)T_E_INVAL;
        if (!sys_validate_user_buf(args[0], sizeof(u64))) return -(s64)T_E_FAULT;
        u64 pending = notes_sigset_for_take(notes_wait_pending(current_thread()));
        return viv_store_u64(args[0], pending) != 0 ? -(s64)T_E_FAULT : 0;
    }

    case VIV_LINUX_RT_SIGTIMEDWAIT: {
        // rt_sigtimedwait(set, info, timeout, sigsetsize): x0..x3.
        if (args[3] != sizeof(u64)) return -(s64)T_E_INVAL;
        u64 want = 0;
        if (!sys_validate_user_buf(args[0], sizeof(u64)) || viv_load_u64(args[0], &want) != 0)
            return -(s64)T_E_FAULT;
        return viv_rt_sigtimedwait(current_thread(), want, args[1], args[2]);
    }

    case VIV_LINUX_SOCKET:
        // socket(domain, type, protocol): x0, x1, x2.
        return viv_sock_socket(p, args[0], args[1], args[2]);

    case VIV_LINUX_CONNECT:
        // connect(fd, addr, addrlen): x0 fd, x1 addr, x2 addrlen.
        return viv_sock_connect(p, args[0], args[1], args[2]);

    case VIV_LINUX_BIND:
        // bind(fd, addr, addrlen): x0 fd, x1 addr, x2 addrlen.
        return viv_sock_bind(p, args[0], args[1], args[2]);

    case VIV_LINUX_LISTEN:
        // listen(fd, backlog): x0 fd, x1 backlog.
        return viv_sock_listen(p, args[0], args[1]);

    case VIV_LINUX_ACCEPT:
        // accept(fd, addr, addrlen): x0 fd, x1 addr, x2 addrlen. Linux defines
        // accept as accept4 with no flags, and so does this -- one body, with
        // the flags word pinned to 0 rather than a second near-copy.
        return viv_sock_accept(p, args[0], args[1], args[2], 0);

    case VIV_LINUX_ACCEPT4:
        // accept4(fd, addr, addrlen, flags): x0..x3.
        return viv_sock_accept(p, args[0], args[1], args[2], args[3]);

    case VIV_LINUX_GETSOCKOPT:
        // getsockopt(fd, level, optname, optval, optlen): x0..x4.
        return viv_sock_getsockopt(p, args[0], args[1], args[2], args[3],
                                   args[4]);

    case VIV_LINUX_SENDTO:
        // sendto(fd, buf, len, flags, addr, addrlen): x0..x5.
        return viv_sock_sendto(p, (u64)(u32)args[0], args[1], args[2], args[3],   // int fd
                               args[4], args[5]);

    case VIV_LINUX_RECVFROM:
        // recvfrom(fd, buf, len, flags, addr, addrlen): x0..x5. The addrlen
        // out-pointer (x5) is deliberately unread: the decide refuses any
        // non-NULL addr (x4), and with no address written back there is no
        // length to report -- reading x5 would consult a register the served
        // shape leaves as garbage (the clone garbage-register rule).
        return viv_sock_recvfrom(p, (u64)(u32)args[0], args[1], args[2], args[3], // int fd
                                 args[4]);

    case VIV_LINUX_RECVMSG:
        // recvmsg(fd, msghdr, flags): x0 fd, x1 msghdr, x2 flags. The msghdr's
        // iovecs + msg_name are read/written by the shell (N-2b); this is the
        // receive half of the DNS datagram path.
        return viv_sock_recvmsg(p, (u64)(u32)args[0], args[1], args[2]);   // int fd

    case VIV_LINUX_PPOLL:
        // ppoll(fds, nfds, tmo_p, sigmask, sigsetsize): x0..x4. Linux skips the size
        // check when the mask is NULL, and so does the decide.
        return viv_ppoll(p, args[0], args[1], args[2], args[3], args[4]);

    case VIV_LINUX_PSELECT6:
        // pselect6(nfds, rd, wr, ex, tmo, sigmask_and_size): x0..x5 -- the one
        // row that uses all six argument registers, which is why the signal
        // mask arrives packed behind a pointer.
        return viv_pselect6(p, args[0], args[1], args[2], args[3], args[4],
                            args[5]);

    case VIV_LINUX_CLONE: {
        // clone(flags, stack, parent_tid, tls, child_tid): x0..x4, in arm64's
        // CONFIG_CLONE_BACKWARDS order (tls BEFORE child_tid).
        //
        // On the FORK/VFORK arms ONLY args[0] AND args[1] ARE READ, and that is
        // a correctness requirement rather than an economy. posix_spawn calls
        // `__clone(child, stack, flags, arg)` with four arguments, and musl's
        // clone.s then moves x4/x5/x6 into x2/x3/x4 -- three registers the
        // caller never initialised. Linux tolerates that because the
        // corresponding CLONE_* bits are clear; so do these arms, by refusing
        // every one of those bits in the fork/vfork words and passing a LITERAL 0
        // for child_tls. Reaching for args[3] on a FORK would hand the child a
        // garbage TPIDR_EL0 and fault it at its first thread-local access.
        //
        // The THREAD arm is the deliberate exception: its exact word CARRIES
        // SETTLS + PARENT_SETTID + CHILD_CLEARTID, so x2/x3/x4 are meaningful and
        // viv_clone_thread reads them. The decide keeps the arms as separate
        // exact words precisely so this "fork never reads the garbage registers"
        // claim stays literally true.
        enum viv_clone_mode mode;
        if (vivarium_clone_decide(args[0], args[1], &mode) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;             // out of domain -> V-3 forwards

        if (mode == VIV_CLONE_MODE_THREAD)
            return viv_clone_thread(ctx, args);  // N-3: a Thread in cur->proc

        // FORK / VFORK. child_tls=0 = INHERIT the caller's TPIDR_EL0: what a vfork
        // child needs (it runs the parent's C, thread-locals and all, until it
        // execs) and equally what a fork child needs (it continues the parent).
        return sys_rfork_core(ctx,
                              mode == VIV_CLONE_MODE_VFORK ? (unsigned)(RFPROC | RFMEM)
                                                          : (unsigned)RFPROC,
                              args[1], 0);
    }

    case VIV_LINUX_EXECVE:
        // execve(path, argv, envp): x0..x2. LINEAGE L-6a.
        //
        // Safe as a T2 row, unlike rt_sigreturn, and for a reason worth stating
        // rather than inheriting: sys_execve_core DOES rewrite the frame on
        // success -- but it returns exactly 0, and it has already zeroed every
        // GPR including regs[0]. So the caller's `regs[0] = viv_tier2(...)`
        // store writes 0 onto the 0 it just wrote, and the new image still
        // starts with a clean x0. A core that ever returned non-zero on success
        // would break that, which is why it returns a literal.
        return viv_execve(ctx, args[0], args[1], args[2]);

    case VIV_LINUX_WAIT4:
        // wait4(pid, wstatus, options, rusage): x0..x3. LINEAGE L-6b.
        return viv_wait4(args[0], args[1], args[2], args[3]);

    case VIV_LINUX_FUTEX:
        // futex(uaddr, op, val, timeout/val2, uaddr2, val3): x0..x5. N-3. The
        // WAIT/WAKE/REQUEUE subset musl's pthread mutex + cond + join use.
        return viv_futex(p, args[0], args[1], args[2], args[3], args[4]);

    // ---- the startup batch (#150, LINEAGE L-6c) --------------------------

    case VIV_LINUX_READV:
        // readv(fd, iov, iovcnt): x0..x2. N-5: writev's read twin.
        return sys_vector_io(p, (u64)(u32)args[0], args[1], args[2],   // fdget_pos(unsigned int)
                             VIV_UIO_MAXIOV, false, /*positioned=*/false, 0);

    case VIV_LINUX_WRITEV:
        // writev(fd, iov, iovcnt): x0..x2.
        return sys_vector_io(p, (u64)(u32)args[0], args[1], args[2],   // fdget_pos(unsigned int)
                             VIV_UIO_MAXIOV, true, /*positioned=*/false, 0);

    case VIV_LINUX_IOCTL:
        // ioctl(fd, request, argp): x0..x2. C2-k1b: terminal control on a cons
        // fd (isatty/termios/winsize); pts deferred (C2-k1c); else ENOTTY.
        return viv_ioctl(p, args[0], args[1], args[2]);

    case VIV_LINUX_GETCWD: {
        // getcwd(buf, size): x0 buf, x1 size.
        //
        // A shell rather than a renumber for TWO divergences, either of which
        // alone would disqualify it -- the arguments themselves line up exactly.
        //
        //   1. THE RETURN VALUE IS OFF BY ONE. Linux's raw getcwd returns the
        //      length INCLUDING the terminating NUL (fs/d_path.c); SYS_GETCWD
        //      returns it EXCLUDING. musl happens to survive the difference (it
        //      only tests `ret < 0` and `ret == 0`), but glibc uses the value,
        //      and a length that is quietly one short is precisely the kind of
        //      near-miss that surfaces somewhere unrelated.
        //   2. THE ERROR IS THE WRONG ONE. Linux answers ERANGE for a buffer too
        //      small -- the errno every caller's grow-and-retry loop keys on.
        //      SYS_GETCWD answers a flat -1, which a Linux guest reads as EPERM
        //      (the #100 shape) and no retry loop recognises.
        s64 rc = sys_getcwd_handler(args[0], args[1], 0, 0);
        if (rc < 0) {
            // The native handler folds several causes into -1: a zero size, a
            // buffer too small, an unreadable VA. ERANGE is the one that names
            // a caller ACTION (pass a bigger buffer) and is by far the most
            // likely; EINVAL for the size==0 case Linux distinguishes.
            if (args[1] == 0) return -(s64)T_E_INVAL;
            return -(s64)T_E_RANGE;
        }
        return rc + 1;                      // + the NUL Linux counts
    }

    case VIV_LINUX_GETPPID: {
        // getppid(void). Its native twin, SYS_GETPPID (132, operator vote
        // 2026-10-14 #6), came later; this shell reads the same accessor the
        // native handler does, so the two cannot answer differently.
        //
        // proc_parent_pid takes g_proc_table_lock, which is not optional and not
        // available here: `parent` is rewritten by proc_reparent_children when a
        // parent exits, so a lockless deref can read a pointer whose Proc is
        // reaped and freed before the field access. The two existing readers
        // (devproc.c, devctl.c) get the lock from proc_for_each; this one cannot,
        // which is why the accessor lives in proc.c beside the tree it walks.
        return (s64)proc_parent_pid(p);
    }

    case VIV_LINUX_UMASK:
        return viv_umask(p, args[0]);

    case VIV_LINUX_GETTID: {
        // gettid(void) -> the per-Thread tid. getpid stays per-Proc (Proc.pid,
        // shared by all CLONE_THREAD peers); the main thread's tid is the pid and
        // each peer's its own id (ARCH 7.3.4). No native twin exists and adding one would be
        // a syscall-interface change for a Linux-only need, so it reads the field
        // directly. current_thread() is never NULL on a phenotype dispatch (a
        // syscall is executing on this Thread), but guard it -- a defensive NULL
        // here is a clean -EINVAL, not a deref.
        struct Thread *ct = current_thread();
        return ct ? (s64)ct->tid : -(s64)T_E_INVAL;
    }

    case VIV_LINUX_SETSID:
        // setsid(void) -> new sid. A shell (not a renumber) ONLY to remap the
        // errno: the native core returns T_E_ACCES for "already a group leader",
        // which Linux setsid(2) reports as EPERM. Called with the explicit p (not
        // via current_thread) so the _for_test path drives the exact Proc.
        {
            s64 r = (s64)proc_setsid(p);
            return (r == -(s64)T_E_ACCES) ? -(s64)T_E_PERM : r;
        }

    case VIV_LINUX_SETPGID:
        // setpgid(pid, pgid): x0 pid, x1 pgid. Same errno remap -- the native
        // "EPERM contour" (cross-session / session-leader / no such group in the
        // session) is T_E_ACCES; Linux setpgid(2) reports these as EPERM. INVAL
        // (pgid < 0) and SRCH (no such target) already match Linux and pass through.
        {
            s64 r = (s64)proc_setpgid(p, (int)args[0], (int)args[1]);
            return (r == -(s64)T_E_ACCES) ? -(s64)T_E_PERM : r;
        }

    case VIV_LINUX_GETUID:
        // getuid(void). The native twin is exact, the arity matches, and it is
        // STILL a shell -- the sentinel mapping (vivarium.h) has to happen
        // somewhere, and a T1 renumber has no place to put it.
        return (s64)(u64)vivarium_map_uid(p->principal_id);

    case VIV_LINUX_GETGID:
        // getgid(void). Same shape, same reason.
        return (s64)(u64)vivarium_map_gid(p->primary_gid);

    case VIV_LINUX_GETEUID:
        // geteuid(void). Thylacine has ONE principal per Proc -- no real vs
        // effective split (I-22: authority is the capability set, not a uid),
        // so effective == real and this is getuid's exact twin.
        return (s64)(u64)vivarium_map_uid(p->principal_id);

    case VIV_LINUX_GETEGID:
        // getegid(void). Same, for the gid.
        return (s64)(u64)vivarium_map_gid(p->primary_gid);

    case VIV_LINUX_FACCESSAT: {
        // faccessat(dirfd, pathname, mode): x0 dirfd, x1 path, x2 mode. The
        // RAW 3-arg syscall -- args[3] is not part of this number's ABI and is
        // never read (see vivarium.h). It is fstatat's front half joined to a
        // perm_check: resolve the path exactly as newfstatat does, then answer
        // the mode question against the resolved file's stat.
        //
        // No copy-OUT: the only user memory touched is the path READ (measured
        // then re-read under fault fixup, identical to the newfstatat arm), so
        // there is no dst buffer to validate -- the getdents64 P0's hazard
        // (an unvalidated copy-out to a raw user ptr) does not exist here.
        if (vivarium_faccessat_decide(args[0]) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;

        // The mode's EINVAL contour, judged in the shell (the mmap-len
        // precedent): Linux answers EINVAL for any bit outside R_OK|W_OK|X_OK.
        // R_OK=4/W_OK=2/X_OK=1 map 1:1 onto PERM_R/PERM_W/PERM_X, and F_OK=0
        // asks only existence.
        u32 mode = (u32)args[2];
        if (mode & ~0x7u) return -(s64)T_E_INVAL;

        // access(2) follows symlinks (there is no AT_SYMLINK_NOFOLLOW on the
        // raw 3-arg number), so resolve with follow. A resolution failure IS
        // the answer -- ENOENT/ENOTDIR/EACCES from the walk's own per-component
        // gate flow straight back, exactly as git expects.
        struct t_stat ks;
        s64 rc = viv_stat_path(p, args[1], 0u, &ks);
        if (rc != 0)                                 return rc;

        // F_OK: the file exists (the stat succeeded) and that is the whole
        // answer. Otherwise the requested rwx bits are checked against the
        // resolved file under the caller's OWN principal -- the same
        // perm_check the open path runs, so access() and the subsequent open
        // agree.
        if (mode == 0)                               return 0;
        if (perm_check(p, &ks, mode) != 0)           return -(s64)T_E_ACCES;
        return 0;
    }

    case VIV_LINUX_CHDIR: {
        // chdir(path): x0 = a NUL-terminated path pointer. The native
        // SYS_CHDIR reads + validates the path itself (it takes path_va +
        // path_len and runs its own sys_validate_user_buf + uaccess loop), so
        // the only translation is measuring the length Linux leaves implicit.
        u32 path_len = 0;
        s64 m = viv_measure_user_path(args[0], &path_len);
        if (m != 0)                                  return m;
        return sys_chdir_handler(args[0], (u64)path_len, 0, 0);
    }

    case VIV_LINUX_FCHMODAT: {
        // fchmodat(dirfd, path, mode, flags): x0 dirfd, x1 path, x2 mode,
        // x3 flags. git's git_config_set copies the config file's permission
        // bits onto its lockfile via chmod before the rename and treats the
        // chmod failing as a config-write failure, so `git init` needs this to
        // write core.filemode.
        //
        // The AT_FDCWD gate is faccessat's exactly (dirfd == AT_FDCWD), which is
        // also the native-53 (SYS_PIVOT_ROOT) collision defense -- see the
        // header. A real dirfd forwards, as everywhere in this family.
        if (vivarium_faccessat_decide(args[0]) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;

        // The RAW 3-arg fchmodat(dirfd, path, mode) -- x0/x1/x2 only, exactly
        // as musl's chmod()/fchmodat(...,0) issue it (SYS_fchmodat is DEFINE3;
        // the flags-bearing variant is fchmodat2/452, a distinct number that
        // FORWARDs). So args[3] is UNDEFINED register residue, not a flags word:
        // reading it (the F1 defect) spuriously EINVAL'd a valid chmod whenever
        // the caller left x3 nonzero, killing `git init`'s config write for an
        // unlucky binary. Nothing to refuse -- the sibling faccessat row (48)
        // makes the identical "args[3] does not exist and is never read" point.

        // The 9 rwx bits only. Thylacine does not enforce setuid/setgid/sticky
        // at v1.0 and T_WSTAT rejects them outright, so they are dropped here --
        // a documented fidelity gap, not a silent one (git's config-file modes
        // never carry them).
        u32 mode = (u32)args[2] & T_WSTAT_MODE_MASK;

        // Resolve O_PATH: chmod requires OWNERSHIP, never read, so the
        // perm_check-EXEMPT navigation open is the correct base (an O_RDONLY
        // open would wrongly fail for an owner who lacks read). FROM_ROOT is
        // cwd-aware for a relative path (the openat AT_FDCWD correspondence).
        // The resolve returns the real errno (ER-1 rollout: ENOENT / ENOTDIR /
        // EACCES from the walk), which IS the fchmodat answer. The Spoor is
        // private: a descriptor installed for the call would be visible to the
        // caller's peer threads, which could close it and reuse its index
        // before the shell closed it (it would then close theirs).
        struct Spoor *quarry;
        rights_t      qr;
        s64 orc = viv_open_private_path(p, args[1], SYS_WALK_OPEN_OPATH, &quarry, &qr);
        if (orc < 0)                                 return orc;

        // The mode change runs through the audited wstat core, whose
        // perm_wstat_check is the POSIX owner-or-CAP authority (the #47 note:
        // the metadata axis is kind-gated, works on any-rights incl. O_PATH).
        // Its EACCES is chmod's EPERM: only ownership refuses a chmod, and a
        // Linux caller reads -EPERM as EPERM (only the pouch seam reserves
        // -1). Every other refusal crosses as it is.
        s64 rc = sys_wstat_spoor_for_proc(p, quarry, T_WSTAT_MODE, mode, 0, 0,
                                          NULL);
        spoor_clunk(quarry);
        if (rc == -(s64)T_E_ACCES)                   return -(s64)T_E_PERM;
        return rc;
    }

    case VIV_LINUX_READLINKAT: {
        // readlinkat(dirfd, path, buf, bufsiz): x0 dirfd, x1 path, x2 buf,
        // x3 bufsiz. The AT_FDCWD gate is faccessat's exactly (also the
        // native-78 SYS_PCI_INFO collision defense). The copy-OUT to buf is
        // validated inside sys_readlink_for_proc, against the exact span.
        if (vivarium_faccessat_decide(args[0]) != VIV_TRANSLATED)
            return -(s64)T_E_NOSYS;
        // bufsiz is an int: Linux refuses one that is not positive before it
        // reads the path, and never copies more than the low half asks for.
        s32 bufsiz = (s32)(u32)args[3];
        if (bufsiz <= 0)                               return -(s64)T_E_INVAL;
        return viv_readlink_path(p, args[1], args[2], (u64)bufsiz);
    }

    case VIV_LINUX_UTIMENSAT: {
        // utimensat(dirfd, path, times, flags): x0..x3. The native-88
        // (SYS_STAT) collision argument is beside the row in vivarium.h.
        //
        // The times first, as Linux reads them, in ONE copy: the mask and the
        // values the wstat applies are the same bytes, so a peer thread that
        // rewrites them mid-call cannot split the two.
        struct t_timespec tv[2];
        const struct t_timespec *tvp = NULL;
        if (args[2]) {
            if (!sys_validate_user_buf(args[2], sizeof(tv)) ||
                uaccess_copy_in(tv, args[2], sizeof(tv)) != 0)
                return -(s64)T_E_FAULT;
            tvp = tv;
        }
        u32 valid = 0;
        s64 mk = vivarium_utimens_mask(tvp, &valid);
        if (mk < 0)                                  return mk;
        if (mk > 0)                                  return 0;   // both UTIME_OMIT

        bool empty = false;
        if (args[1] && ((u32)args[3] & VIV_AT_EMPTY_PATH)) {
            u8 b = 0;
            if (!sys_validate_user_buf(args[1], 1) ||
                uaccess_load_u8(args[1], &b) != 0)   return -(s64)T_E_FAULT;
            empty = (b == '\0');
        }

        // A name resolves to a private Spoor, as fchmodat's does: no
        // descriptor a peer thread could close and reuse.
        struct Spoor *quarry = NULL;
        rights_t      qr;
        s64           rc;
        bool          wstat_rc = false;
        switch (vivarium_utimensat_decide(args[0], args[1], args[3], empty)) {
        case VIV_UTIMENS_FD:
            rc = sys_wstat_for_proc(p, (hidx_t)(s32)(u32)args[0], valid,
                                    0, 0, 0, 0, tvp);
            wstat_rc = true;
            break;
        case VIV_UTIMENS_CWD:
            rc = sys_open_private(p, ".", 1, SYS_WALK_OPEN_OPATH, &quarry, &qr);
            if (rc == 0) {
                rc = sys_wstat_spoor_for_proc(p, quarry, valid, 0, 0, 0, tvp);
                wstat_rc = true;
            }
            break;
        case VIV_UTIMENS_PATH: {
            u64 omode = SYS_WALK_OPEN_OPATH;
            if ((u32)args[3] & VIV_AT_SYMLINK_NOFOLLOW)
                omode |= SYS_WALK_OPEN_NOFOLLOW;
            rc = viv_open_private_path(p, args[1], omode, &quarry, &qr);
            if (rc == 0) {
                rc = sys_wstat_spoor_for_proc(p, quarry, valid, 0, 0, 0, tvp);
                wstat_rc = true;
            }
            break;
        }
        case VIV_UTIMENS_EINVAL:                     return -(s64)T_E_INVAL;
        case VIV_UTIMENS_EFAULT:                     return -(s64)T_E_FAULT;
        case VIV_UTIMENS_FORWARD:
        default:                                     return -(s64)T_E_NOSYS;
        }
        if (quarry) spoor_clunk(quarry);
        // EACCES is the wstat's one refusal. Write permission admits only the
        // touch (both times to now); every other request is ownership's, and
        // Linux answers that EPERM (only the pouch seam reserves -1). A walk's
        // EACCES (a component's search denied) asked nothing of ownership and
        // stays EACCES, as fchmodat's open does.
        if (wstat_rc && rc == -(s64)T_E_ACCES &&
            valid != (T_WSTAT_ATIME | T_WSTAT_MTIME))
            return -(s64)T_E_PERM;
        return rc;
    }

    case VIV_LINUX_GETRANDOM: {
        // getrandom(buf, buflen, flags): x0 buf, x1 buflen, x2 flags. The
        // native SYS_GETRANDOM is shape-identical and does its own buffer
        // validation + copy-out (the F237 partial-fault scrub included), and
        // gates on CAP_CSPRNG_READ -- kept under I-43 (shape, not authority).
        // flags is an unsigned int, so Linux drops the high half.
        s64 rc = sys_getrandom_handler(args[0], args[1], (u64)(u32)args[2]);
        // The native handler signals every failure (no cap / not seeded /
        // fault) with a bare -1. -1 would read as EPERM at the libc; map it to
        // EAGAIN, Linux getrandom's "entropy not available yet" errno and the
        // closest analog for a v1.0 backend that cannot distinguish the causes.
        // The success path returns the byte count verbatim (>= 0).
        return (rc < 0) ? -(s64)T_E_AGAIN : rc;
    }

    case VIV_LINUX_UNAME: {
        // uname(buf): x0 buf. A fabrication -- WHAT it claims is the decision,
        // and that argument lives beside the struct in vivarium.h.
        struct viv_linux_utsname uts;
        vivarium_uname_fill(&uts);
        if (!sys_validate_user_buf(args[0], sizeof(uts))) return -(s64)T_E_FAULT;
        if (uaccess_copy_out(args[0], &uts, sizeof(uts)) != 0)
            return -(s64)T_E_FAULT;
        return 0;
    }

    case VIV_LINUX_SET_TID_ADDRESS: {
        // set_tid_address(tidptr): x0. Arity and success semantics match the
        // native handler exactly -- both store the pointer and return the
        // caller's tid -- so this shell exists for ONE reason: the error.
        //
        // Linux's set_tid_address CANNOT fail; it stores whatever pointer it is
        // given. Thylacine validates (4-byte aligned, under the user VA top)
        // because its exit-time clear IS a uaccess_store_u32, which requires the
        // alignment -- so refusing is right and Linux's silent acceptance of a
        // pointer it will never successfully write through is the weaker
        // behaviour. What must not happen is the refusal arriving as a flat -1:
        // musl's __init_tp stores this return value AS THE THREAD'S TID
        // (`td->tid = __syscall(SYS_set_tid_address, ...)`) without checking it,
        // so -1 would silently become the tid. EINVAL is at least an errno the
        // guest can recognise.
        s64 rc = sys_set_tid_address_handler(args[0]);
        return (rc < 0) ? -(s64)T_E_INVAL : rc;
    }

    case VIV_LINUX_CLOCK_GETTIME: {
        // clock_gettime(clk_id, tp): x0 clk_id, x1 tp. The Linux timespec is
        // byte-identical to the native one, so the ONLY translation is the
        // clk_id map -- the native handler does the validated write. An unmapped
        // clk_id is a SERVED -EINVAL (Linux's own answer for a clk_id it cannot
        // serve), not a declined row: the number IS translated, this clock is
        // not one we have. Returning -ENOSYS here would wrongly report the whole
        // call as unserved to viv_report_unserved.
        u64 clk;
        if (!vivarium_clock_gettime_map(args[0], &clk))
            return -(s64)T_E_INVAL;
        return sys_clock_gettime_handler(clk, args[1], 0, 0);
    }

    case VIV_LINUX_GETTIMEOFDAY:
        // gettimeofday(tv, tz): x0 tv, x1 tz. No native counterpart and a
        // microsecond timeval, so the shell reads the clock and writes the
        // converted struct itself. See viv_gettimeofday_write.
        return viv_gettimeofday_write(args[0], args[1]);

    case VIV_LINUX_NANOSLEEP:
        // nanosleep(req, rem): x0 req, x1 rem.
        return viv_nanosleep(args[0], args[1]);

    case VIV_LINUX_CLOCK_NANOSLEEP:
        // clock_nanosleep(clk, flags, req, rem): x0..x3.
        return viv_clock_nanosleep(args[0], args[1], args[2], args[3]);

    case VIV_LINUX_SETUID:
        // setuid(uid): x0. Identity is set once at spawn and immutable on a
        // running Proc, so the only call that can be honoured is the no-op --
        // and it MUST be, because setuid(getuid()) is what every "drop to my own
        // uid" path issues and it asks for nothing. Everything else is EPERM,
        // which is both true here and what Linux tells an unprivileged process,
        // so a guest's existing fallback runs unchanged.
        if (args[0] > 0xFFFFFFFFull) return -(s64)T_E_INVAL;
        return vivarium_setid_is_noop((u32)args[0],
                                      vivarium_map_uid(p->principal_id))
                   ? 0 : -(s64)T_E_PERM;

    case VIV_LINUX_SETGID:
        if (args[0] > 0xFFFFFFFFull) return -(s64)T_E_INVAL;
        return vivarium_setid_is_noop((u32)args[0],
                                      vivarium_map_gid(p->primary_gid))
                   ? 0 : -(s64)T_E_PERM;

    default:
        // vivarium_translate said TIER2 for a number with no shell here. That
        // is a table/shell disagreement -- fail closed, never dispatch.
        return -(s64)T_E_NOSYS;
    }
}

// The branch. Returns true when the caller should CONTINUE into the native
// switch (a T1 row, ctx rewritten in place); false when the call is already
// complete and ctx->regs[0] holds its result.
// ---------------------------------------------------------------------------
// The "what does this guest actually need" instrument.
//
// A phenotyped Proc that issues an untranslated number gets -ENOSYS. That is
// the honest ANSWER, but on its own it tells the operator nothing: a stock
// Linux program which dies because it wanted `set_tid_address` and one which
// dies because it wanted `ioctl` are the same silent exit-1. The LINEAGE L-6c
// arc gate is a DETECTOR -- its whole job is to say what is missing -- and a
// detector that reports "the shell exited 1" has not detected anything.
//
// So: name each distinct declined number ONCE, and make the VIVARIUM work list
// mechanical rather than a guessing game (VIVARIUM.md section 4's "the T2
// entries are exactly the FORWARD rows a translator later promotes").
//
// Bounded TWICE, because a diagnostic that a guest can drive is a diagnostic a
// guest can use to flood the console:
//   1. a seen-bitmap makes it exactly-once per number PER PROC;
//   2. a hard report cap covers numbers past the bitmap and any conceivable
//      pathology in the dedupe.
//
// PER PROC, and that word is the whole correctness of this thing. The first
// version deduped SYSTEM-WIDE, which silently destroyed the instrument for
// every consumer after the first: on a boot that runs two containers, the
// second one's declines were all suppressed as "already reported" and its
// census came out EMPTY -- while the first container's census sat in the log
// looking exactly like it belonged to the second. That is worse than no
// diagnostic, because it reads as a measurement. (Found the hard way: an
// Alpine busybox's census turned out to be the viv-pheno-probe's, and the
// wrong reading survived into a written conclusion before the line numbers
// were checked against the surrounding log.)
//
// The bitmap is `fetch_or` and the cap `fetch_add`, so it is SMP-safe without
// a lock; two CPUs racing the same number can at worst both see the pre-set
// bit and print twice, which is a duplicate LOG LINE and nothing else. Two
// phenotyped Procs running CONCURRENTLY will thrash the owner and re-report --
// deliberately the safe direction, since a duplicate line is recoverable and a
// missing one is not, and the report cap still bounds the total.
#define VIV_UNSERVED_BITS         512u   // aarch64 Linux numbers live well under this
#define VIV_UNSERVED_MAX_REPORTS   96u
static u64 g_viv_unserved_seen[VIV_UNSERVED_BITS / 64];
static u32 g_viv_unserved_reports;
static u32 g_viv_unserved_owner;         // whose census the bitmap currently holds

static void viv_report_unserved(u64 nr, const char *why) {
    struct Thread *t   = current_thread();
    u32            pid = (u32)((t && t->proc) ? t->proc->pid : 0);

    // A new Proc starts a fresh census. pid 0 is never a real EL0 Proc, so it
    // cannot collide with a live owner.
    if (__atomic_load_n(&g_viv_unserved_owner, __ATOMIC_RELAXED) != pid) {
        __atomic_store_n(&g_viv_unserved_owner, pid, __ATOMIC_RELAXED);
        for (u32 i = 0; i < VIV_UNSERVED_BITS / 64; i++)
            __atomic_store_n(&g_viv_unserved_seen[i], 0ull, __ATOMIC_RELAXED);
    }

    // Dedupe BEFORE charging the cap: a number asked for in a loop must not
    // burn the budget that a never-yet-seen number needs. ROUND F1: this is a
    // read-only TEST here; the bit is SET below, after the line lands.
    u64 bit = 0ull;
    if (nr < VIV_UNSERVED_BITS) {
        bit = 1ull << (nr & 63u);
        if (__atomic_load_n(&g_viv_unserved_seen[nr >> 6], __ATOMIC_RELAXED) & bit)
            return;
    }
    // ROUND F5: LOAD-then-check, never an unconditional fetch_add. The add ran
    // on every call past the cap too, including the `nr >= VIV_UNSERVED_BITS`
    // arm that skips the dedupe entirely -- so a plain u32 wrapped at 2^32 and
    // re-armed the next 96 lines. Negligible as a channel; reported because
    // the commit body and the status row both assert the cap as a HARD bound
    // for the boot, and asserted bounds get inherited as premises. The
    // load-then-add race can over-print by at most the CPU count, which is
    // strictly better than wrapping.
    if (__atomic_load_n(&g_viv_unserved_reports, __ATOMIC_RELAXED)
        >= VIV_UNSERVED_MAX_REPORTS)
        return;
    // #243: ONE unit under the ring lock, not seven lock-free uart_* calls.
    // The raw loop is the pre-P1-F shape #75 exists to eliminate, and #76
    // removed it from SYS_PUTS one file above after it was observed LIVE
    // shredding a login prompt byte-for-byte against a peer writer. This
    // path arrived later and reached for it again -- and it is the worse
    // site of the two, because an unprivileged EL0 program CHOOSES when it
    // fires by issuing a syscall the phenotype does not serve. A direct
    // uart_puts also bypasses the extinction ring claim, whose hold stops
    // every ring producer and the drain but cannot stop a peer writing the
    // FIFO by another road -- so these bytes could land inside an
    // `EXTINCTION:` line, which costs the multi-boot classifier a real
    // corruption verdict and can invert a test-fault.sh result.
    // ROUND F1 [P1]: the budget is spent on a line that LANDED, never on one
    // that was attempted. `cons_diag_line_emit` is all-or-nothing, so a full
    // ring drops the whole 107-byte unit -- and under back-pressure from a
    // guest writing /dev/cons that drop is DETERMINISTIC, not racy. The first
    // shape of this fix consumed the dedupe bit and the report budget BEFORE
    // the emit, so a dropped line was marked seen forever and the census
    // silently under-reported: exactly the failure this function's own header
    // says the per-Proc rework existed to kill ("worse than no diagnostic,
    // because it reads as a measurement"). The old raw `uart_puts` could not
    // do this -- it span per byte and always emitted.
    //
    // So: emit, and only then take the dedupe bit and charge the cap. A
    // dropped line stays unreported and unspent, and is retried the next time
    // that number is declined.
    u8 bytes[CONS_DIAG_LINE_MAX];
    struct cons_diag_line l;
    cons_diag_line_init(&l, bytes, sizeof(bytes));
    cons_diag_line_puts(&l, "vivarium: unserved linux syscall nr=");
    cons_diag_line_putdec(&l, nr);
    cons_diag_line_puts(&l, " (");
    cons_diag_line_puts(&l, why);
    cons_diag_line_puts(&l, ") pid=");
    cons_diag_line_putdec(&l, (u64)pid);
    cons_diag_line_puts(&l, "\n");
    if (!cons_diag_line_emit(&l))
        return;   // dropped whole: spend nothing, so the next decline retries
    if (bit)
        __atomic_fetch_or(&g_viv_unserved_seen[nr >> 6], bit, __ATOMIC_RELAXED);
    __atomic_fetch_add(&g_viv_unserved_reports, 1u, __ATOMIC_RELAXED);
}

// VIV_TRACE: a bounded per-Proc trace of EVERY phenotyped syscall, not just
// the declined ones. Off by default -- this is a bring-up aid for teaching a
// new guest to run, where the question is "what did it do before it died"
// rather than "what did we refuse". The unserved census above is the shipped
// instrument; this one costs a line per syscall and is meant to be switched on
// deliberately, measured, and switched off.
#ifndef VIV_TRACE
#define VIV_TRACE 0
#endif
#if VIV_TRACE
#define VIV_TRACE_PER_PROC 48u
static u32 g_viv_trace_owner;
static u32 g_viv_trace_count;
static void viv_trace_call(u64 nr, struct Proc *p) {
    u32 pid = (u32)(p ? p->pid : 0);
    if (__atomic_load_n(&g_viv_trace_owner, __ATOMIC_RELAXED) != pid) {
        __atomic_store_n(&g_viv_trace_owner, pid, __ATOMIC_RELAXED);
        __atomic_store_n(&g_viv_trace_count, 0u, __ATOMIC_RELAXED);
    }
    if (__atomic_fetch_add(&g_viv_trace_count, 1u, __ATOMIC_RELAXED)
        >= VIV_TRACE_PER_PROC)
        return;
    uart_puts("viv-trace pid=");
    uart_putdec((u64)pid);
    uart_puts(" nr=");
    uart_putdec(nr);
    uart_puts("\n");
}
#endif

#ifdef KERNEL_TESTS
// Test support: drive the T2 fcntl arm on a caller-supplied Proc with no
// exception frame. Safe ONLY because the FCNTL case
// reads `p` and `args` and never touches ctx -- a hook that handed a NULL frame
// to the arms that measure user memory (openat, the stat family) would fault,
// so this is not a general T2 driver and must not grow into one.
s64 viv_fcntl_for_test(struct Proc *p, u64 fd, u64 cmd, u64 arg) {
    u64 args[VIV_NARGS] = { fd, cmd, arg, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_FCNTL, args);
}

// Drives connect()'s dial and wait with a KERNEL address -- everything past the
// sockaddr copy, which a test has no user pointer for.
s64 viv_sock_connect_for_test(struct Proc *p, u64 fd, const u8 ip4[4], u16 port) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 rr = viv_sock_connect_row(p, tab, fd, &e); if (rr < 0) return rr; }
    return viv_sock_connect_dial(p, tab, fd, &e, ip4, port);
}

// Drives the REAL listen arm through the T2 dispatcher (the LISTEN case reads
// no frame).
s64 viv_listen_for_test(struct Proc *p, u64 fd) {
    u64 args[VIV_NARGS] = { fd, 0, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_LISTEN, args);
}

// Drives the datagram sendto past its destination's copy and parse, with a
// KERNEL address and an empty payload, so no user memory is read.
s64 viv_sock_dgram_send_for_test(struct Proc *p, u64 fd, const u8 ip4[4], u16 port) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock     e;
    { s64 lr = viv_sock_row(p, tab, fd, &e); if (lr < 0) return lr; }
    return viv_sock_dgram_send(p, tab, &e, fd, 0, 0, ip4, port);
}

// Drives the REAL accept arm through the T2 dispatcher with no address out-
// pointer (the ACCEPT case never reads the frame, and addr 0 skips uaccess).
s64 viv_accept_for_test(struct Proc *p, u64 fd) {
    u64 args[VIV_NARGS] = { fd, 0, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_ACCEPT, args);
}

// Drive the REAL send and recv arms through the T2 dispatcher with an empty
// buffer, so what runs is the shell's own step before any transfer. The native
// write or read it ends in resolves the fd on the CALLING thread's Proc, which
// a kernel test does not share, so that half's result is not the test's.
s64 viv_sendto_empty_for_test(struct Proc *p, u64 fd) {
    u64 args[VIV_NARGS] = { fd, 0, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_SENDTO, args);
}
s64 viv_recvfrom_empty_for_test(struct Proc *p, u64 fd) {
    u64 args[VIV_NARGS] = { fd, 0, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_RECVFROM, args);
}
s64 viv_recvmsg_for_test(struct Proc *p, u64 fd, u64 msg_va) {
    u64 args[VIV_NARGS] = { fd, msg_va, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_RECVMSG, args);
}

// SO_ERROR's value, which getsockopt stores through a user pointer.
s32 viv_sock_pending_error_for_test(struct Proc *p, u64 fd) {
    return viv_sock_pending_error(p, __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE), fd);
}

// Drives the REAL dup arm through the T2 dispatcher (the DUP case never reads
// the exception frame, so NULL ctx is safe), so a test proves the arm is wired
// to the reserve-then-dup primitive -- not merely that the verdict is TIER2.
s64 viv_dup_for_test(struct Proc *p, u64 fd) {
    u64 args[VIV_NARGS] = { fd, 0, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_DUP, args);
}

// Drives the REAL dup3 arm (the DUP3 case reads `p` + `args` only, never the
// frame), so a test proves the alias rule AT THE ARM: a socket source's row is
// copied onto the target number, and a non-socket source onto a socket number
// drops that number's row.
s64 viv_dup3_for_test(struct Proc *p, u64 oldfd, u64 newfd, u64 flags) {
    u64 args[VIV_NARGS] = { oldfd, newfd, flags, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_DUP3, args);
}

// The open and create cores under a finish policy (sys_open_finish).
s64 sys_open_finish_for_test(struct Proc *p, const char *kpath, u64 klen,
                             u64 omode, bool create, u64 perm, bool cloexec,
                             bool dir_required, struct Spoor **keep) {
    const struct sys_open_finish how = { .cloexec = cloexec,
                                         .dir_required = dir_required,
                                         .keep = keep };
    if (create)
        return sys_open_create_kpath_how(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen,
                                         omode, perm, &how);
    return sys_open_kpath_how(p, SYS_WALK_OPEN_FROM_ROOT, kpath, klen, omode, &how);
}

s64 viv_socket_for_test(struct Proc *p, u64 domain, u64 type, u64 protocol) {
    u64 args[VIV_NARGS] = { domain, type, protocol, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_SOCKET, args);
}

s64 viv_pipe2_for_test(struct Proc *p, u64 fds_va, u64 flags) {
    u64 args[VIV_NARGS] = { fds_va, flags, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_PIPE2, args);
}

// Drives the REAL getsockopt shell through the T2 dispatcher, so a test can
// prove the F1 uaccess guard (the shell validates BOTH spans before any
// memory access, so a kernel-range VA is rejected -T_E_FAULT with no access).
s64 viv_getsockopt_for_test(struct Proc *p, u64 fd, u64 level, u64 optname,
                            u64 optval_va, u64 optlen_va) {
    u64 args[VIV_NARGS] = { fd, level, optname, optval_va, optlen_va, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_GETSOCKOPT, args);
}

// Drives the REAL getdents64 shell through the T2 dispatcher, so a test can
// prove the F1 uaccess guard: the shell validates the user buffer BEFORE the
// fd lookup, so a kernel-range dirp is rejected -T_E_FAULT with no store and no
// extinction (the getdents64 copy-out writes via uaccess_store_u8, whose fault
// fixup does not engage for a kernel-half VA). Same NULL-ctx safety as the
// fcntl/getsockopt hooks: getdents64 reads `p` + `args` and never touches ctx.
s64 viv_getdents64_for_test(struct Proc *p, u64 fd, u64 dirp, u64 count) {
    u64 args[VIV_NARGS] = { fd, dirp, count, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_GETDENTS64, args);
}

// Drives the REAL readv/writev shells through the T2 dispatcher, so a test can
// prove the iovec-ARRAY span guard: both shells validate [iov_va, iov_va +
// count*16) BEFORE any copy_in, so a kernel-range iov_va is rejected -T_E_FAULT
// with no copy_in and no extinction (uaccess_copy_in's fixup does not engage for
// a kernel-half VA -- the getdents64 P0 class, on the array read). Same NULL-ctx
// safety as the getdents64 hook: readv/writev read `p` + `args`, never ctx.
s64 viv_readv_for_test(struct Proc *p, u64 fd, u64 iov_va, u64 iovcnt) {
    u64 args[VIV_NARGS] = { fd, iov_va, iovcnt, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_READV, args);
}

s64 viv_writev_for_test(struct Proc *p, u64 fd, u64 iov_va, u64 iovcnt) {
    u64 args[VIV_NARGS] = { fd, iov_va, iovcnt, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_WRITEV, args);
}

// C2-k1b: drive the ioctl shell through the REAL viv_tier2 arm (declared in
// vivarium.h). args order matches the case: {fd, request, argp}.
s64 viv_ioctl_for_test(struct Proc *p, u64 fd, u64 request, u64 argp) {
    u64 args[VIV_NARGS] = { fd, request, argp, 0, 0, 0 };
    return viv_tier2(NULL, p, VIV_LINUX_IOCTL, args);
}

// C2-k2: drive a session/pgrp TIER2 shell through the REAL viv_tier2 arm.
s64 viv_session_for_test(struct Proc *p, u64 linux_num, u64 a0, u64 a1) {
    u64 args[VIV_NARGS] = { a0, a1, 0, 0, 0, 0 };
    return viv_tier2(NULL, p, linux_num, args);
}
#endif

// ARCH 8.8.3: is `fd` a signal(7)-"slow" file -- a socket, a pipe or FIFO, a
// character device? A socket is its socktab row (whatever Dev backs it). A file
// whose Dev says that its bytes are stored or made up never keeps a reader waiting,
// and costs no stat. Any other file is its Dev's stat type, learned on the first
// call that asks and cached on the Spoor, so a 9P file costs one Tgetattr per open
// file, not one per read. A failed stat answers "not slow" UNCACHED: a stat that a group exit
// cut short must not pin a pts that fork shares with a live Proc as
// uninterruptible. A peer thread may close and reuse the fd between this and
// the call. That misclassifies only that one call, for a guest racing its own
// close: a handler that runs late, or an EINTR from the file it replaced.
static bool file_is_slow(struct Proc *p, hidx_t fd) {
    struct viv_socktab *tab = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
    struct viv_sock row;
    if (tab && viv_socktab_get(tab, fd, &row)) return true;

    struct Spoor *c = sys_lookup_rw_handle(p, fd, 0);
    if (!c) return false;
    if (spoor_is_stored(c)) { spoor_clunk(c); return false; }
    u32 f = spoor_flag_get(c);
    if (!(f & CSLOWKNOWN)) {
        struct t_stat ks;
        if (spoor_stat_native(c, &ks) != 0) { spoor_clunk(c); return false; }
        u32 type = ks.mode & T_S_IFMT;
        f = (type == T_S_IFIFO || type == T_S_IFCHR || type == T_S_IFSOCK)
                ? (CSLOWKNOWN | CSLOW) : CSLOWKNOWN;
        spoor_flag_set(c, f);
    }
    spoor_clunk(c);
    return (f & CSLOW) != 0;
}

// ARCH 8.8.3 (signal(7)'s list): may a caught note interrupt this Linux call?
static bool viv_call_interruptible(struct Proc *p, u64 linux_nr, const u64 *args) {
    switch (vivarium_intr_class(linux_nr, args)) {
    case VIV_INTR_ALWAYS:  return true;
    case VIV_INTR_IF_SLOW: return file_is_slow(p, (hidx_t)args[0]);
    case VIV_INTR_NEVER:   break;
    }
    return false;
}

#ifdef KERNEL_TESTS
// Drives file_is_slow so a test can prove the classification and its
// per-Spoor cache (ARCH 8.8.3).
bool file_is_slow_for_test(struct Proc *p, u64 fd) {
    return file_is_slow(p, sys_hidx_arg(fd));
}
#endif

static __attribute__((noinline))   // else its frame lies under every native call too
bool viv_linux_dispatch(struct exception_context *ctx, struct Proc *p) {
    // Linux reads x8 as `int scno` (el0_svc_common), so a number with bits
    // above 31 runs the call its low half names; x8 itself stays as written.
    u64 nr = ctx->regs[8] & 0xffffffffull;
#if VIV_TRACE
    viv_trace_call(nr, p);
#endif
    // rt_sigreturn is the phenotyped spelling of SYS_NOTED(NCONT) (§6.22), and
    // it is handled HERE rather than by a table row or a viv_tier2 case because
    // it is the one signal call that REWRITES THE EXCEPTION FRAME instead of
    // returning a value. Both of the other shapes are wrong for it:
    //
    //   * a T1 renumber copies the six argument words verbatim, but Linux's
    //     rt_sigreturn takes NO arguments -- x0 holds whatever the handler
    //     returned -- so SYS_NOTED would read a garbage sub-command where it
    //     needs a literal 0.
    //   * viv_tier2 returns an s64 the caller stores into regs[0], which would
    //     immediately overwrite the x0 that notes_noted_restore just restored.
    //
    // It is also why the reject table has no row for 139: a VIV_TIER2 row whose
    // shell does not exist is the "table declares a capability the code lacks"
    // failure viv_tier2's default arm fails closed on. The interception IS the
    // implementation, and the in-guest handler round-trip is its regression --
    // delete this branch and every guest handler runs once and then dies.
    if (nr == VIV_LINUX_RT_SIGRETURN) {
        sys_noted_handler(ctx, 0);      // NCONT: restore from the Thread snapshot
        return false;                   // ctx is already final; write no result
    }

    // bug-2 (VIVARIUM.md §6.23): the PRIMARY handler-escape clear. A handler
    // that siglongjmp'd out of itself (no rt_sigreturn -- the branch above) left
    // in_handler stuck true, which the N-3 guard would read as "a handler is
    // still running" and refuse all future caught-note delivery. This is the
    // escaped main loop's FIRST syscall; ctx->sp is its (escaped, higher) SP_EL0,
    // so thread_note_handler_escaped trips and we clear in_handler HERE -- before
    // any blocking syscall below parks. That ordering is load-bearing, not an
    // optimisation: an EL0-return-only clear deadlocks deaf (the parked read
    // never returns to run it, and bug-1's sleep predicate won't wake it while
    // in_handler is stuck). EL0-return keeps a defense-in-depth copy. rt_sigreturn
    // is handled above and returns, so it never reaches this.
    {
        struct Thread *et = current_thread();
        if (thread_note_handler_escaped(et, ctx->sp)) et->in_handler = false;
    }

    u64 args[VIV_NARGS];
    for (u32 i = 0; i < VIV_NARGS; i++) args[i] = ctx->regs[i];

    // V-5: close() releases the socket table entry before the native close
    // runs. This is a HOOK rather than a T2 row on purpose -- close must stay a
    // T1 renumber that falls through to the native handler, so the fd teardown
    // itself keeps exactly one implementation.
    //
    // WITHOUT THIS the fd index is freed while its (proto, N) entry survives,
    // and the next fd-creating syscall gets that index back -- so a later
    // connect() on an unrelated file would find a stale entry and write a dial
    // verb to a STRANGER'S connection. It is the sharpest bug this chunk can
    // have, which is why the drop happens here, unconditionally, before the
    // close can possibly succeed.
    //
    // viv_socktab_drop is a no-op for an fd with no entry (every ordinary
    // file), and the table pointer is read without allocating, so a guest that
    // never made a socket pays one NULL test per close.
    if (nr == VIV_LINUX_CLOSE) {
        struct viv_socktab *st = __atomic_load_n(&p->socktab, __ATOMIC_ACQUIRE);
        if (st) viv_socktab_drop_closing(st, p, (s32)(s64)ctx->regs[0]);
    }

    // ARCH 8.8.3: whether a caught note may interrupt this call is Linux's
    // answer, taken once from the Linux number before it is renumbered.
    // syscall_dispatch clears it on the way out.
    {
        struct Thread *ct = current_thread();
        ct->note_interruptible = viv_call_interruptible(p, nr, args);
        ct->note_restartable   = ct->note_interruptible &&
                                 vivarium_call_restartable(nr, args);
    }

    // A CONNECTING socket's fd still names ctl, so read and write finish its
    // interrupted connect before they reach the file. A hook, as close's is,
    // so read and write stay T1 renumbers onto the native handlers. The
    // positioned pair is Linux's ESPIPE on any socket, which the errno registry
    // cannot say yet (ERRORS.md ER-3's residual); until it can, they reach the
    // file a connected socket's would.
    if (nr == VIV_LINUX_READ    || nr == VIV_LINUX_WRITE   ||
        nr == VIV_LINUX_READV   || nr == VIV_LINUX_WRITEV  ||
        nr == VIV_LINUX_PREAD64 || nr == VIV_LINUX_PWRITE64) {
        s64 fr = viv_sock_finish_before_io(p, args[0]);
        if (fr < 0) {
            ctx->regs[0] = (u64)fr;
            return false;
        }
    }

    struct viv_call call;
    switch (vivarium_translate(nr, args, &call)) {
    case VIV_TRANSLATED:
        ctx->regs[8] = call.nr;
        for (u32 i = 0; i < VIV_NARGS; i++) ctx->regs[i] = call.args[i];
        return true;                            // the NATIVE handler runs

    case VIV_TIER2: {
        s64 t2 = viv_tier2(ctx, p, nr, args);
        // A T2 row that declines is a DIFFERENT fact from a missing row: the
        // translator exists and this ARGUMENT combination fell outside its
        // domain (VIVARIUM.md section 4). Naming them apart is what turns a
        // failing guest into a work list -- "widen this domain" and "write
        // this translator" are different jobs.
        if (t2 == -(s64)T_E_NOSYS)
            viv_report_unserved(nr, "T2 row declined these arguments");
        ctx->regs[0] = (u64)t2;
        return false;
    }

    case VIV_FORWARD:
        // V-3 hands this to the userspace supervisor. Until then the honest
        // answer is the same one ENOSYS gives; this arm exists so that change
        // is one line.
        viv_report_unserved(nr, "no translator (FORWARD)");
        ctx->regs[0] = (u64)(s64)(-(s64)T_E_NOSYS);
        return false;

    case VIV_ENOSYS:
        // A DELIBERATE decline -- the number is in the reject table with a
        // recorded reason (mprotect and I-12, brk and "libc falls to mmap").
        // Still reported, because "we decided against it" is the answer a
        // guest-side failure most needs to hear, and hiding it would make the
        // considered case indistinguishable from the never-considered one.
        viv_report_unserved(nr, "declined by policy");
        ctx->regs[0] = (u64)(s64)(-(s64)T_E_NOSYS);
        return false;

    default:
        viv_report_unserved(nr, "not in the table at all");
        ctx->regs[0] = (u64)(s64)(-(s64)T_E_NOSYS);
        return false;
    }
}

#ifdef KERNEL_TESTS
// The dispatcher itself, for its entry hooks. `p` is the phenotyped Proc and
// `ctx` a frame holding a Linux number and its arguments; a true return means
// the native handler would run on ctx's renumbered frame.
bool viv_linux_dispatch_for_test(struct exception_context *ctx, struct Proc *p) {
    return viv_linux_dispatch(ctx, p);
}
#endif

static void syscall_dispatch_body(struct exception_context *ctx);
static void syscall_native_switch(struct exception_context *ctx);

// ARCH 8.12. THE SYSCALL BODY RUNS WITH INTERRUPTS ON, AND IS STILL
// NON-PREEMPTIBLE. This wrapper is the whole mechanism; the body below is
// unchanged.
//
// Phase 0 deferred kernel PREEMPTION to Phase 7. P3-Ec wired the SVC path
// under the mask exception entry sets and never lifted it, so the deferral of
// preemption was BUILT as "interrupts off" -- a strictly stronger and
// different property that nothing recorded (ARCH 8.1). The cost was that any
// syscall which LOOPS held its CPU's interrupts for as long as it looped, and
// making one loop takes no privilege.
//
// WHY A WRAPPER RATHER THAN EDITS IN vectors.S. The re-mask MUST precede
// KERNEL_EXIT, which installs ELR/SPSR and erets under an INHERITED mask --
// the one surviving #713-class window that does not mask locally. #713 was the
// year-long AEGIS corruption: 3-13% of boots, never at -smp 1. A single-exit
// wrapper makes "unmask leaks past the return tail" structurally impossible
// rather than merely intended, and confines the unmask to the SVC body, so
// kernel fault handling (the shared 0x400 slot) still runs masked, but for a file
// fault's last drop (sched_body_begin), and the #214 EL1-sync depth guard keeps its
// discriminator.
//
// ORDER IS LOAD-BEARING IN BOTH DIRECTIONS, and each order has a buggy cfg:
//   enter: marker THEN unmask. Unmasking first opens a window where an IRQ
//          sees no marker and preempts a thread already inside its syscall
//          (specs/syscall_irqs_buggy_unmask_before_mark.cfg).
//   leave: re-mask THEN clear. Clearing first leaves a window where we are
//          unmasked with no marker, so the switch could be taken somewhere
//          other than the boundary the design names.
//
// The deferred reschedule is not denied, only POSTPONED: with the marker
// cleared, .Lel0_return's preempt_check_irq takes it
// (specs/syscall_irqs_buggy_marker_never_cleared.cfg is this clear removed,
// and it violates TailTookItsPreempt).
//
// What this does NOT buy, so the claim reads no larger: a thread looping in a
// syscall body still holds its CPU against other runnable threads until it
// returns or sleeps. Interrupts are SERVED -- the SAK arrives, drivers run --
// but the scheduler does not switch. That is what non-preemptible means, and
// closing it is full kernel preemption (ROADMAP Phase 7).
void syscall_dispatch(struct exception_context *ctx) {
    ASSERT_IRQS_MASKED("the SVC vector masks at exception entry");

    // ASSERTED, not guarded (ARCH 8.12 audit F6). A NULL thread here would
    // run the body unmasked AND preemptible -- an involuntary switch inside a
    // syscall body, the one thing NoInvoluntarySwitchInBody forbids -- and an
    // `if (t)` would let it happen in silence. No live path reaches here
    // without a current thread (an EL0 SVC implies thread_init ran; the direct
    // test callers run on the boot kthread), which is exactly why the
    // impossible case should be loud rather than tolerated. Every other
    // precondition in this wrapper is an assert; this one was the odd branch.
    struct Thread *t = current_thread();
    ASSERT_OR_DIE(t, "syscall_dispatch with no current thread");
    t->in_syscall = 1u;
    irq_unmask_local();

    syscall_dispatch_body(ctx);
    // The one exit: a wait outside this syscall (a page-in at EL0, the next
    // syscall's) must not inherit its interruptibility (ARCH 8.8.3).
    t->note_interruptible = false;

    irq_mask_local();
    t->in_syscall = 0u;

    ASSERT_IRQS_MASKED("the re-mask must precede the KERNEL_EXIT eret window, "
                       "which inherits its mask (#713)");
}

// ARCH 8.8.3: signal(7)'s list for the native numbers, for a Proc whose table says
// which notes it expects. Taken before the call runs, as the Linux dispatcher's is.
// Unlisted calls ride a caught note out, so the failure of a call left off is a
// handler that runs late, never a spurious EINTR.
static void native_note_class(struct Thread *t, struct Proc *p,
                              const struct exception_context *ctx) {
    bool intr = false, restart = false;
    switch (ctx->regs[8]) {
    case SYS_READ:
    case SYS_WRITE:
    case SYS_PREAD:
    case SYS_PWRITE:
    case SYS_VECTOR_IO:
        intr = restart = file_is_slow(p, sys_hidx_arg(ctx->regs[0]));
        break;
    case SYS_WAIT_PID:
    case SYS_SRV_ACCEPT:
        intr = restart = true;
        break;
    case SYS_TORPOR_WAIT:
        // < 0 waits forever and re-issues as it stands. A timed wait would owe a
        // restart block with its remaining time, as a timed futex would.
        intr    = true;
        restart = (s64)ctx->regs[2] < 0;
        break;
    case SYS_POLL:
        intr = true;
        break;
    case SYS_OPEN:
        intr = restart = (ctx->regs[3] & SYS_WALK_OPEN_OINTR) != 0;
        break;
    case SYS_FILE_LOCK:
        // F_SETLKW: a take that waits for the holder (filelock.c). An unlock and a
        // test never wait. Each attempt is refused or never applied before it can
        // unwind, so a restart asks again from the start, as Linux's does.
        intr = restart = (ctx->regs[1] & SYS_FILE_LOCK_WAIT) != 0 &&
                         (ctx->regs[1] & SYS_FILE_LOCK_TEST) == 0 &&
                         (ctx->regs[1] & SYS_FILE_LOCK_TYPE_MASK) != SYS_FILE_LOCK_UN;
        break;
    default:
        break;
    }
    t->note_interruptible = intr;
    t->note_restartable   = restart;
}

#ifdef KERNEL_TESTS
void native_note_class_for_test(struct Thread *t, struct Proc *p,
                                const struct exception_context *ctx) {
    native_note_class(t, p, ctx);
}
#endif

static void syscall_dispatch_body(struct exception_context *ctx) {
    // ARCH 8.12's property, witnessed on EVERY syscall of every boot rather
    // than in one test. This is what replaced poll's preemption point: the
    // point unmasked for a window and had to prove it with a bespoke witness;
    // the body is simply unmasked throughout, and this assert says so
    // continuously, on every syscall the suite, the fleet and the SMP gate
    // make.
    ASSERT_IRQS_ENABLED("a syscall body runs interrupts-on (ARCH 8.12)");
    // VIVARIUM V-1b: a phenotyped Proc's numbers are decoded through the
    // translation table before anything else looks at them. A native Proc
    // (phenotype == PHENO_NATIVE, the default and every Proc outside a
    // declared-Linux vivarium) skips this entirely -- one predictable branch
    // on an already-hot cache line, and the native path is byte-unchanged.
    {
        struct Thread *vt = current_thread();
        struct Proc   *vp = vt ? vt->proc : NULL;
        if (vt) {
            vt->note_call_x0      = ctx->regs[0];
            vt->note_call_unwound = false;
            vt->note_restartable  = false;
            vt->note_break        = notes_break_enter(vt->note_break);
        }
        if (vp && vp->phenotype == PHENO_LINUX) {
            // Linux hands back every register but x0 as the guest left it, and a
            // compiler may keep x1-x5 or x8 live across the svc (musl declares
            // them asm inputs). A renumber rewrites them for the native switch,
            // so the guest's own words go back after it.
            u64 kept[VIV_NARGS];
            for (u32 i = 1; i < VIV_NARGS; i++) kept[i] = ctx->regs[i];
            u64 kept_x8 = ctx->regs[8];
            if (!viv_linux_dispatch(ctx, vp)) return;
            syscall_native_switch(ctx);
            for (u32 i = 1; i < VIV_NARGS; i++) ctx->regs[i] = kept[i];
            ctx->regs[8] = kept_x8;
            return;
        }
        // Whether or not a handler stands yet: a peer can install the first one while
        // this call waits, and the kind of a wait is settled when it begins.
        if (vp && notes_table_governs(vp))
            native_note_class(vt, vp, ctx);
    }
    syscall_native_switch(ctx);
}

// Every call the native switch had no case for. Its -1 cannot say that alone:
// many native handlers refuse with the same value.
static u64 g_syscall_unknown;

#ifdef KERNEL_TESTS
u64 syscall_unknown_count(void) {
    return __atomic_load_n(&g_syscall_unknown, __ATOMIC_RELAXED);
}
#endif // KERNEL_TESTS

static void syscall_native_switch(struct exception_context *ctx) {
    u64 nr = ctx->regs[8];

    switch (nr) {
    case SYS_EXITS:
        // Never returns. Kernel exits() → sched() picks another thread.
        // The exception_context stays on the EXITING thread's kstack
        // until the thread is freed.
        sys_exits_handler(ctx->regs[0]);

    case SYS_EXIT_GROUP:
        // Never returns. POSIX exit_group(2): terminate the WHOLE Proc
        // (cascade peer Threads via proc_group_terminate), not just the
        // calling Thread. The exception_context stays on the EXITING thread's
        // kstack until the thread is freed.
        sys_exit_group_handler(ctx->regs[0]);

    case SYS_PUTS:
        ctx->regs[0] = (u64)sys_puts_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_EXECVE: {
        // The one handler that must not write its result into regs[0]
        // unconditionally: on SUCCESS it has already zeroed every GPR and
        // repointed elr/sp at the new image, and storing a return value would
        // hand the fresh program a non-zero x0 it never asked for. On FAILURE
        // nothing was touched, so the -errno goes back the normal way.
        s64 r = sys_execve_handler(ctx);
        if (r != 0) ctx->regs[0] = (u64)r;
        return;
    }

    case SYS_RFORK: {
        // The second ctx-taking handler, for the mirror-image reason: execve
        // rewrites this frame so its own eret starts a new image; rfork COPIES
        // it so a second Thread can eret onto it. The child's regs[0] was set
        // to 0 in ITS copy by fork_frame_init and is untouched by this store,
        // which only ever runs on the parent -- the child is a different
        // Thread on a different stack and never returns through here.
        ctx->regs[0] = (u64)sys_rfork_handler(ctx);
        return;
    }

    case SYS_MMIO_CREATE:
        ctx->regs[0] = (u64)sys_mmio_create_handler(ctx->regs[0],
                                                    ctx->regs[1],
                                                    ctx->regs[2]);
        return;

    case SYS_IRQ_CREATE:
        ctx->regs[0] = (u64)sys_irq_create_handler(ctx->regs[0],
                                                   ctx->regs[1]);
        return;

    case SYS_IRQ_WAIT:
        ctx->regs[0] = (u64)sys_irq_wait_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_MMIO_MAP:
        ctx->regs[0] = (u64)sys_mmio_map_handler(ctx->regs[0],
                                                 ctx->regs[1],
                                                 ctx->regs[2]);
        return;

    case SYS_DMA_CREATE:
        ctx->regs[0] = (u64)sys_dma_create_handler(ctx->regs[0],
                                                   ctx->regs[1]);
        return;

    case SYS_DMA_MAP:
        ctx->regs[0] = (u64)sys_dma_map_handler(ctx->regs[0],
                                                ctx->regs[1],
                                                ctx->regs[2]);
        return;

    case SYS_DMA_SEGMENTS:
        ctx->regs[0] = (u64)sys_dma_segments_handler(ctx->regs[0],
                                                     ctx->regs[1],
                                                     ctx->regs[2]);
        return;

    case SYS_PCI_CLAIM:
        ctx->regs[0] = (u64)sys_pci_claim_handler(ctx->regs[0],
                                                  ctx->regs[1]);
        return;

    case SYS_PCI_MAP_BAR:
        ctx->regs[0] = (u64)sys_pci_map_bar_handler(ctx->regs[0],
                                                    ctx->regs[1],
                                                    ctx->regs[2],
                                                    ctx->regs[3]);
        return;

    case SYS_PCI_IRQ_CREATE:
        ctx->regs[0] = (u64)sys_pci_irq_create_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2]);
        return;
    case SYS_PCI_IRQ_ARM:
    case SYS_PCI_IRQ_WAIT:
    case SYS_PCI_IRQ_COMPLETE:
    case SYS_PCI_IRQ_DISABLE:
    case SYS_PCI_IRQ_INFO:
        ctx->regs[0] = (u64)sys_pci_irq_op(ctx->regs[8], ctx->regs[0], ctx->regs[1], ctx->regs[2]);
        return;
    case SYS_PCI_MAP_WINDOW:
        ctx->regs[0] = (u64)sys_pci_map_window_handler(ctx->regs[0], ctx->regs[1],
                            ctx->regs[2], ctx->regs[3], ctx->regs[4], ctx->regs[5]);
        return;
    case SYS_PCI_WINDOWS:
        ctx->regs[0] = (u64)sys_pci_windows_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2]);
        return;
    case SYS_PCI_INFO:
        ctx->regs[0] = (u64)sys_pci_info_handler(ctx->regs[0],
                                                 ctx->regs[1]);
        return;

    case SYS_PIPE: {
        // The read end in x0 and the write end in x1; on failure x0 is the errno
        // and x1 is unmodified.
        u64 rd_fd = 0, wr_fd = 0;
        s64 rc = sys_pipe_handler(&rd_fd, &wr_fd);
        if (rc < 0) {
            ctx->regs[0] = (u64)rc;
        } else {
            ctx->regs[0] = rd_fd;
            ctx->regs[1] = wr_fd;
        }
        return;
    }

    case SYS_READ:
        ctx->regs[0] = (u64)sys_read_handler(ctx->regs[0],
                                             ctx->regs[1],
                                             ctx->regs[2]);
        return;

    case SYS_WRITE:
        ctx->regs[0] = (u64)sys_write_handler(ctx->regs[0],
                                              ctx->regs[1],
                                              ctx->regs[2]);
        return;

    case SYS_PREAD:
        ctx->regs[0] = (u64)sys_pread_handler(ctx->regs[0],
                                              ctx->regs[1],
                                              ctx->regs[2],
                                              ctx->regs[3]);
        return;

    case SYS_PWRITE:
        ctx->regs[0] = (u64)sys_pwrite_handler(ctx->regs[0],
                                               ctx->regs[1],
                                               ctx->regs[2],
                                               ctx->regs[3]);
        return;

    case SYS_YIELD:
        ctx->regs[0] = (u64)sys_yield_handler(ctx->regs[0], ctx->regs[1],
                                              ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_STAT:
        ctx->regs[0] = (u64)sys_stat_handler(ctx->regs[0],   // path_va
                                             ctx->regs[1],   // path_len
                                             ctx->regs[2]);  // stat_va
        return;

    case SYS_CLOSE:
        ctx->regs[0] = (u64)sys_close_handler(ctx->regs[0]);
        return;

    case SYS_HANDLE_FLAGS_GET:
        ctx->regs[0] = (u64)sys_handle_flags_get_handler(ctx->regs[0]);
        return;

    case SYS_HANDLE_FLAGS_SET:
        ctx->regs[0] = (u64)sys_handle_flags_set_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_HANDLE_DUP_TO:
        ctx->regs[0] = (u64)sys_handle_dup_to_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2],
                                                      ctx->regs[3], ctx->regs[4]);
        return;

    case SYS_DUP:
        ctx->regs[0] = (u64)sys_dup_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_ATTACH_9P:
        ctx->regs[0] = (u64)sys_attach_9p_handler(ctx->regs[0],
                                                  ctx->regs[1],
                                                  ctx->regs[2],
                                                  ctx->regs[3],
                                                  ctx->regs[4],
                                                  ctx->regs[5]);
        return;

    case SYS_MOUNT:
        ctx->regs[0] = (u64)sys_mount_handler(ctx->regs[0],   // path_va
                                              ctx->regs[1],   // path_len
                                              ctx->regs[2],   // source_fd
                                              ctx->regs[3]);  // flags
        return;

    case SYS_UNMOUNT:
        ctx->regs[0] = (u64)sys_unmount_handler(ctx->regs[0],   // path_va
                                                ctx->regs[1]);  // path_len
        return;

    case SYS_MLOCKALL:
        ctx->regs[0] = (u64)sys_mlockall_handler(ctx->regs[0]);
        return;

    case SYS_SET_DUMPABLE:
        ctx->regs[0] = (u64)sys_set_dumpable_handler(ctx->regs[0]);
        return;

    case SYS_SET_TRACEABLE:
        ctx->regs[0] = (u64)sys_set_traceable_handler(ctx->regs[0]);
        return;

    case SYS_EXPLICIT_BZERO:
        ctx->regs[0] = (u64)sys_explicit_bzero_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_GETRANDOM:
        ctx->regs[0] = (u64)sys_getrandom_handler(ctx->regs[0],
                                                  ctx->regs[1],
                                                  ctx->regs[2]);
        return;

    case SYS_SPAWN:
        ctx->regs[0] = (u64)sys_spawn_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_WAIT_PID:
        ctx->regs[0] = (u64)sys_wait_pid_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2]);
        return;

    case SYS_SPAWN_WITH_FDS:
        ctx->regs[0] = (u64)sys_spawn_with_fds_handler(ctx->regs[0],
                                                       ctx->regs[1],
                                                       ctx->regs[2],
                                                       ctx->regs[3]);
        return;

    case SYS_SPAWN_WITH_CAPS:
        ctx->regs[0] = (u64)sys_spawn_with_caps_handler(ctx->regs[0],
                                                        ctx->regs[1],
                                                        ctx->regs[2]);
        return;

    case SYS_SPAWN_FULL:
        ctx->regs[0] = (u64)sys_spawn_full_handler(ctx->regs[0],
                                                   ctx->regs[1],
                                                   ctx->regs[2],
                                                   ctx->regs[3],
                                                   ctx->regs[4]);
        return;

    case SYS_SRV_ACCEPT:
        ctx->regs[0] = (u64)sys_srv_accept_handler(ctx->regs[0]);
        return;

    case SYS_SRV_PEER:
        ctx->regs[0] = (u64)sys_srv_peer_handler(ctx->regs[0],
                                                 ctx->regs[1]);
        return;

    case SYS_POLL:
        ctx->regs[0] = (u64)sys_poll_handler(ctx->regs[0],
                                             ctx->regs[1],
                                             ctx->regs[2]);
        return;

    case SYS_SPAWN_WITH_PERMS:
        ctx->regs[0] = (u64)sys_spawn_with_perms_handler(ctx->regs[0],
                                                          ctx->regs[1],
                                                          ctx->regs[2],
                                                          ctx->regs[3],
                                                          ctx->regs[4],
                                                          ctx->regs[5]);
        return;

    case SYS_SPAWN_FULL_ARGV:
        ctx->regs[0] = (u64)sys_spawn_full_argv_handler(ctx->regs[0]);
        return;

    case SYS_FSTAT:
        ctx->regs[0] = (u64)sys_fstat_handler(ctx->regs[0],
                                              ctx->regs[1]);
        return;

    case SYS_LSEEK:
        ctx->regs[0] = (u64)sys_lseek_handler(ctx->regs[0],
                                              ctx->regs[1],
                                              ctx->regs[2]);
        return;

    case SYS_ATTACH_9P_SRV:
        ctx->regs[0] = (u64)sys_attach_9p_srv_handler(ctx->regs[0],
                                                       ctx->regs[1],
                                                       ctx->regs[2],
                                                       ctx->regs[3],
                                                       ctx->regs[4]);
        return;

    case SYS_PIVOT_ROOT:
        ctx->regs[0] = (u64)sys_pivot_root_handler(ctx->regs[0]);
        return;

    case SYS_CAP_GRANT:
        ctx->regs[0] = (u64)sys_cap_grant_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_CAP_USE:
        ctx->regs[0] = (u64)sys_cap_use_handler(ctx->regs[0]);
        return;

    case SYS_CAP_GRANT_CLEARANCE:
        ctx->regs[0] = (u64)sys_cap_grant_clearance_handler(
            ctx->regs[0], ctx->regs[1], ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_CAP_GRANT_IMPERIUM:
        ctx->regs[0] = (u64)sys_cap_grant_imperium_handler(
            ctx->regs[0], ctx->regs[1], ctx->regs[2], ctx->regs[3],
            ctx->regs[4]);
        return;

    case SYS_BOOT_COMPLETE:
        ctx->regs[0] = (u64)sys_boot_complete_handler();
        return;

    case SYS_CONSOLE_RELINQUISH:
        ctx->regs[0] = (u64)sys_console_relinquish_handler();
        return;

    case SYS_CONSOLE_OPEN:
        ctx->regs[0] = (u64)sys_console_open_handler();
        return;

    case SYS_WALK_OPEN:
        ctx->regs[0] = (u64)sys_walk_open_handler(ctx->regs[0],
                                                  ctx->regs[1],
                                                  ctx->regs[2],
                                                  ctx->regs[3]);
        return;

    case SYS_OPEN:
        ctx->regs[0] = (u64)sys_open_handler(ctx->regs[0],
                                             ctx->regs[1],
                                             ctx->regs[2],
                                             ctx->regs[3]);
        return;

    case SYS_CHDIR:
        ctx->regs[0] = (u64)sys_chdir_handler(ctx->regs[0],
                                              ctx->regs[1],
                                              ctx->regs[2],
                                              ctx->regs[3]);
        return;

    case SYS_GETCWD:
        ctx->regs[0] = (u64)sys_getcwd_handler(ctx->regs[0],
                                               ctx->regs[1],
                                               ctx->regs[2],
                                               ctx->regs[3]);
        return;

    case SYS_FD2PATH:
        ctx->regs[0] = (u64)sys_fd2path_handler(ctx->regs[0],
                                                ctx->regs[1],
                                                ctx->regs[2],
                                                ctx->regs[3]);
        return;

    case SYS_GETPID:
        ctx->regs[0] = (u64)sys_getpid_handler(ctx->regs[0], ctx->regs[1],
                                               ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_GETPPID:
        ctx->regs[0] = (u64)sys_getppid_handler(ctx->regs[0], ctx->regs[1],
                                                ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_UMASK:
        ctx->regs[0] = (u64)sys_umask_handler(ctx->regs[0], ctx->regs[1],
                                              ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_READLINK:
        ctx->regs[0] = (u64)sys_readlink_handler(ctx->regs[0],   // path_va
                                                 ctx->regs[1],   // path_len
                                                 ctx->regs[2],   // buf_va
                                                 ctx->regs[3]);  // bufsiz
        return;

    case SYS_LSTAT:
        ctx->regs[0] = (u64)sys_lstat_handler(ctx->regs[0],   // path_va
                                              ctx->regs[1],   // path_len
                                              ctx->regs[2]);  // stat_va
        return;

    case SYS_FILE_LOCK:
        ctx->regs[0] = (u64)sys_file_lock_handler(ctx->regs[0],   // fd
                                                  ctx->regs[1],   // op
                                                  ctx->regs[2],   // start
                                                  ctx->regs[3],   // len
                                                  ctx->regs[4]);  // out_va
        return;

    case SYS_GETUID:
        ctx->regs[0] = (u64)sys_getuid_handler(ctx->regs[0], ctx->regs[1],
                                               ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_GETGID:
        ctx->regs[0] = (u64)sys_getgid_handler(ctx->regs[0], ctx->regs[1],
                                               ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_SETSID:
        ctx->regs[0] = (u64)sys_setsid_handler(ctx->regs[0], ctx->regs[1],
                                               ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_SETPGID:
        ctx->regs[0] = (u64)sys_setpgid_handler(ctx->regs[0], ctx->regs[1],
                                                ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_GETPGID:
        ctx->regs[0] = (u64)sys_getpgid_handler(ctx->regs[0], ctx->regs[1],
                                                ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_GETSID:
        ctx->regs[0] = (u64)sys_getsid_handler(ctx->regs[0], ctx->regs[1],
                                               ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_PTY_REGISTER:
        ctx->regs[0] = (u64)sys_pty_register_handler(ctx->regs[0], ctx->regs[1],
                                                     ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TTY_SIGNAL:
        ctx->regs[0] = (u64)sys_tty_signal_handler(ctx->regs[0], ctx->regs[1],
                                                   ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TTY_ACQUIRE:
        ctx->regs[0] = (u64)sys_tty_acquire_handler(ctx->regs[0], ctx->regs[1],
                                                    ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TTY_SET_FG:
        ctx->regs[0] = (u64)sys_tty_set_fg_handler(ctx->regs[0], ctx->regs[1],
                                                   ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TTY_GET_FG:
        ctx->regs[0] = (u64)sys_tty_get_fg_handler(ctx->regs[0], ctx->regs[1],
                                                   ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TTY_CONT:
        ctx->regs[0] = (u64)sys_tty_cont_handler(ctx->regs[0], ctx->regs[1],
                                                 ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_CLOCK_GETTIME:
        ctx->regs[0] = (u64)sys_clock_gettime_handler(ctx->regs[0], ctx->regs[1],
                                                      ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_CLOCK_SETTIME:
        ctx->regs[0] = (u64)sys_clock_settime_handler(ctx->regs[0], ctx->regs[1],
                                                      ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_FD_DEVCLASS:
        ctx->regs[0] = (u64)sys_fd_devclass_handler(ctx->regs[0]);
        return;

    case SYS_WEFT_SHARE:
        ctx->regs[0] = (u64)sys_weft_share_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_WEFT_MAP:
        ctx->regs[0] = (u64)sys_weft_map_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_DMA_CREATE_WEAVE:
        ctx->regs[0] = (u64)sys_dma_create_weave_handler(ctx->regs[0],
                                                         ctx->regs[1]);
        return;

    case SYS_WEFT_UNSHARE:
        ctx->regs[0] = (u64)sys_weft_unshare_handler(ctx->regs[0]);
        return;

    case SYS_DMA_CREATE_GPU_BO:
        ctx->regs[0] = (u64)sys_dma_create_gpu_bo_handler(ctx->regs[0],
                                                          ctx->regs[1]);
        return;

    case SYS_BURROW_FROM_HOSTMEM:
        ctx->regs[0] = (u64)sys_burrow_from_hostmem_handler(
            ctx->regs[0], ctx->regs[1], ctx->regs[2], ctx->regs[3],
            ctx->regs[4]);
        return;

    case SYS_HOSTMEM_REFCOUNT:
        ctx->regs[0] = (u64)sys_hostmem_refcount_handler(
            ctx->regs[0], ctx->regs[1]);
        return;

    // #50: the path-based open-or-create (VIVARIUM.md section 6.24).
    case SYS_OPEN_CREATE:
        ctx->regs[0] = (u64)sys_open_create_handler(
            ctx->regs[0], ctx->regs[1], ctx->regs[2], ctx->regs[3],
            ctx->regs[4]);
        return;

    case SYS_HYPHA: {
        // On failure x0 is the errno and x1 is unmodified, as SYS_PIPE's is.
        struct Thread *t = current_thread();
        hidx_t end[2];
        s64 rc = sys_hypha_for_proc(t ? t->proc : NULL, ctx->regs[0], ctx->regs[1], end);
        ctx->regs[0] = rc < 0 ? (u64)rc : (u64)end[0];
        if (rc == 0) ctx->regs[1] = (u64)end[1];
        return;
    }

    case SYS_WATERHOLE: {
        struct Thread *t = current_thread();
        ctx->regs[0] = (u64)sys_waterhole_for_proc(t ? t->proc : NULL, ctx->regs[0],
                                                   ctx->regs[1]);
        return;
    }

    case SYS_OFFER:
        ctx->regs[0] = (u64)sys_offer_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2],
                                              ctx->regs[3]);
        return;

    case SYS_CLAIM:
        ctx->regs[0] = (u64)sys_claim_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2],
                                              ctx->regs[3], ctx->regs[4]);
        return;

    case SYS_VECTOR_IO:
        ctx->regs[0] = (u64)sys_vector_io_handler(ctx->regs[0], ctx->regs[1], ctx->regs[2],
                                                  ctx->regs[3], ctx->regs[4]);
        return;

    case SYS_SET_NONBLOCK:
        ctx->regs[0] = (u64)sys_set_nonblock_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_SEAT_IMPORT:
        ctx->regs[0] = (u64)sys_seat_import_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_TRUSTED_SEAT:
        ctx->regs[0] = (u64)sys_trusted_seat_handler(ctx->regs[0], ctx->regs[1]);
        return;

    // IM-1: the trusted EPISODE (IMPERIUM-DESIGN.md 11.3; I-27).
    case SYS_CONSOLE_EPISODE:
        ctx->regs[0] = (u64)sys_console_episode_handler(ctx->regs[0]);
        return;

    // I-42 / CL-7k: the JIT capability.
    case SYS_JIT_CREATE:
        ctx->regs[0] = (u64)sys_jit_create_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_JIT_DESTROY:
        ctx->regs[0] = (u64)sys_jit_destroy_handler(ctx->regs[0]);
        return;

    case SYS_ICACHE_SYNC:
        ctx->regs[0] = (u64)sys_icache_sync_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_JIT_CREATE_SEALED:
        ctx->regs[0] = (u64)sys_jit_create_sealed_handler(ctx->regs[0],
                                                          ctx->regs[1],
                                                          ctx->regs[2]);
        return;

    case SYS_ICACHE_SYNC_SPACE:
        ctx->regs[0] = (u64)sys_icache_sync_space_handler();
        return;

    case SYS_WALK_CREATE:
        ctx->regs[0] = (u64)sys_walk_create_handler(ctx->regs[0],
                                                    ctx->regs[1],
                                                    ctx->regs[2],
                                                    ctx->regs[3],
                                                    ctx->regs[4]);
        return;

    case SYS_FSYNC:
        ctx->regs[0] = (u64)sys_fsync_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_READDIR:
        ctx->regs[0] = (u64)sys_readdir_handler(ctx->regs[0],
                                                ctx->regs[1],
                                                ctx->regs[2]);
        return;

    case SYS_RENAME:
        ctx->regs[0] = (u64)sys_rename_handler(ctx->regs[0],
                                               ctx->regs[1],
                                               ctx->regs[2],
                                               ctx->regs[3],
                                               ctx->regs[4],
                                               ctx->regs[5]);
        return;

    case SYS_UNLINK:
        ctx->regs[0] = (u64)sys_unlink_handler(ctx->regs[0],
                                               ctx->regs[1],
                                               ctx->regs[2],
                                               ctx->regs[3]);
        return;

    case SYS_WSTAT:
        ctx->regs[0] = (u64)sys_wstat_handler(ctx->regs[0],
                                              ctx->regs[1],
                                              ctx->regs[2],
                                              ctx->regs[3],
                                              ctx->regs[4],
                                              ctx->regs[5],
                                              ctx->regs[6]);
        return;

    case SYS_CHROOT:
        ctx->regs[0] = (u64)sys_chroot_handler(ctx->regs[0]);
        return;

    case SYS_SET_TID_ADDRESS:
        ctx->regs[0] = (u64)sys_set_tid_address_handler(ctx->regs[0]);
        return;

    case SYS_BURROW_ATTACH:
        ctx->regs[0] = (u64)sys_burrow_attach_handler(ctx->regs[0]);
        return;

    case SYS_BURROW_DETACH:
        ctx->regs[0] = (u64)sys_burrow_detach_handler(ctx->regs[0],
                                                      ctx->regs[1]);
        return;

    case SYS_BURROW_ATTACH_LAZY: {
        // CL-4: accept BOTH the native 1-arg ABI (length in x0) AND the Linux
        // 6-arg anon-mmap ABI (addr in x0, length in x1). musl's __init_tls
        // issued a RAW 6-arg mmap for a large-TLS binary such as clang++,
        // bypassing the patched 1-arg __mmap wrapper -- the ONLY raw SYS_mmap
        // site in musl's whole src/ tree (src/env/__init_tls.c). Since B-1b no
        // libc built from this tree sends it: pouch 0044 parks __NR_mmap at the
        // seam's sentinel and 0046 routes __init_tls through __mmap (which
        // mints over SYS_BURROW_RESERVE). A binary linked against an older libc
        // still does -- the Clade toolchain is cross-built and staged by its
        // own steps, never relinked by a sysroot rebuild -- so the arm stays
        // until no pool carries a pre-0046 binary; retiring it is an ABI-shape
        // change.
        //
        // The split is exact rather than heuristic, on three checked facts:
        // that site passes a LITERAL 0 addr under a `tls_size > builtin_tls`
        // guard (so x0==0 and x1>0 always); no wrapper call presents a non-zero
        // x0 that is really an address (0003's __mmap rejected len==0 and
        // MAP_FIXED; 0044's never calls 83); and the native ABI's length is
        // never legally 0 (sys_burrow_attach_lazy_for_proc rejects it).
        //
        // But selecting the 6-arg reading is NOT sufficient. The wrapper's
        // refusals (file-backed, MAP_FIXED) are LIBC-side only -- the kernel
        // sees just x0/x1 and would discard prot/flags/fd/off. A program that
        // calls syscall(SYS_mmap, NULL, len, prot, MAP_PRIVATE, fd, off)
        // directly (public in musl; the whole point of pouch is running ported
        // code that mmaps files) would then receive a valid ANONYMOUS
        // demand-zero mapping where it asked for a FILE -- reading zeros
        // instead of file bytes, with no error. Before CL-4 that same call
        // landed as handler(0) -> -1 -> MAP_FAILED: fail-closed and loud,
        // which is what ARCH 6.5 ("no file-backed mmap by design") requires.
        //
        // So re-check the SHAPE (burrow_lazy_len_from_args), and honour the
        // 6-arg reading only for the exact anonymous-private form the wrapper
        // itself would have allowed. Everything else keeps the pre-CL-4 answer.
        // This also makes a native caller's undefined x1 unreachable in
        // practice, and the native wrappers pin x1 = 0 so that case stays
        // deterministically -1.
        u64 lazy_len = burrow_lazy_len_from_args(ctx->regs[0], ctx->regs[1],
                                                 ctx->regs[3], ctx->regs[4]);
        ctx->regs[0] = (u64)sys_burrow_attach_lazy_handler(lazy_len);
        return;
    }

    case SYS_BURROW_DECOMMIT:
        ctx->regs[0] = (u64)sys_burrow_decommit_handler(ctx->regs[0],
                                                        ctx->regs[1]);
        return;

    case SYS_BURROW_RESERVE:
        ctx->regs[0] = (u64)sys_burrow_reserve_handler(ctx->regs[0], ctx->regs[1],
                                                       ctx->regs[2]);
        return;

    case SYS_BURROW_PROTECT:
        ctx->regs[0] = (u64)sys_burrow_protect_handler(ctx->regs[0], ctx->regs[1],
                                                       ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_SRV_REGISTRY_NEW:
        ctx->regs[0] = (u64)sys_srv_registry_new_handler(ctx->regs[0], ctx->regs[1],
                                                       ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_BURROW_MAP_FILE:
        ctx->regs[0] = (u64)sys_burrow_map_file_handler(ctx->regs[0], ctx->regs[1],
                                                        ctx->regs[2], ctx->regs[3],
                                                        ctx->regs[4], ctx->regs[5]);
        return;

    case SYS_LOOM_SETUP:
        ctx->regs[0] = (u64)sys_loom_setup_handler(ctx->regs[0], ctx->regs[1]);
        return;

    case SYS_LOOM_REGISTER:
        ctx->regs[0] = (u64)sys_loom_register_handler(ctx->regs[0], ctx->regs[1],
                                                      ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_LOOM_ENTER:
        ctx->regs[0] = (u64)sys_loom_enter_handler(ctx->regs[0], ctx->regs[1],
                                                   ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_TORPOR_WAIT:
        ctx->regs[0] = (u64)sys_torpor_wait_handler(ctx->regs[0],
                                                    ctx->regs[1],
                                                    ctx->regs[2]);
        return;

    case SYS_TORPOR_WAKE:
        ctx->regs[0] = (u64)sys_torpor_wake_handler(ctx->regs[0],
                                                    ctx->regs[1]);
        return;

    case SYS_THREAD_SPAWN:
        ctx->regs[0] = (u64)sys_thread_spawn_handler(ctx->regs[0],
                                                     ctx->regs[1],
                                                     ctx->regs[2],
                                                     ctx->regs[3],
                                                     ctx->regs[4]);
        return;

    case SYS_THREAD_EXIT:
        // Never returns. Kernel thread_exit_self() runs the
        // clear_child_tid handoff, marks self EXITING, and yields. The
        // exception_context stays on the EXITING thread's kstack until
        // the resume path of its last switch-out frees it.
        sys_thread_exit_handler();

    // P6-pouch-signals-impl (sub-chunk 13a): the 5 note syscalls.
    case SYS_NOTE_OPEN:
        ctx->regs[0] = (u64)sys_note_open_handler();
        return;

    case SYS_NOTIFY:
        ctx->regs[0] = (u64)sys_notify_handler(ctx->regs[0]);
        return;

    case SYS_NOTED:
        // sys_noted_handler manages ctx directly:
        //   - NCONT (arg=0): rewrites ctx with the saved pre-handler
        //     state; regs[0] becomes the saved value. NO post-write.
        //   - NDFLT (arg=1): exits, never returns.
        //   - NINTR (arg=2): as NCONT.
        //   - Invalid: sets ctx->regs[0] = -1 internally.
        sys_noted_handler(ctx, ctx->regs[0]);
        return;

    case SYS_POSTNOTE:
        ctx->regs[0] = (u64)sys_postnote_handler(ctx, ctx->regs[0],
                                                  ctx->regs[1],
                                                  ctx->regs[2]);
        return;

    case SYS_POSTNOTE_TID:
        ctx->regs[0] = (u64)sys_postnote_tid_handler(ctx, ctx->regs[0],
                                                      ctx->regs[1],
                                                      ctx->regs[2]);
        return;

    case SYS_NOTE_DISPOSE:
        ctx->regs[0] = (u64)sys_note_dispose_handler(ctx->regs[0], ctx->regs[1],
                                                     ctx->regs[2], ctx->regs[3]);
        return;

    case SYS_NOTE_WAIT:
        ctx->regs[0] = (u64)sys_note_wait_handler(ctx->regs[0], ctx->regs[1],
                                                  ctx->regs[2], ctx->regs[3],
                                                  ctx->regs[4]);
        return;

    case SYS_NOTE_MASK:
        ctx->regs[0] = (u64)sys_note_mask_handler(ctx->regs[0],
                                                    ctx->regs[1]);
        return;

    case SYS_ACCOUNT:
        ctx->regs[0] = (u64)sys_account_handler(ctx->regs[0], ctx->regs[1],
                                                ctx->regs[2], ctx->regs[3]);
        return;

    default:
        // An unknown syscall answers ENOSYS, as on Linux (operator vote
        // 2026-10-22). A bare -1 is -T_E_PERM, which reads as EPERM.
        __atomic_fetch_add(&g_syscall_unknown, 1u, __ATOMIC_RELAXED);
        ctx->regs[0] = (u64)-(s64)T_E_NOSYS;
        return;
    }
}
