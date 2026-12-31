// /ctl — kernel admin Dev (P4-D).
//
// Per ARCHITECTURE.md §9.4 + ROADMAP §6.1. Plan 9 idiom: synthetic Dev
// exposing kernel state as text-format files. Reads return current
// values; writes (commands) are deferred to Phase 5+.
//
// v1.0 P4-D files (flat single-level layout; nested /ctl/kernel/ etc.
// per ARCH §9.4 deferred to a follow-up sub-chunk that adds nested
// directory walk):
//
//   /ctl/procs          — every process: pid, ppid, name, state, threads,
//                         pages, tables, children, CPU time (a none reader:
//                         its own row only)
//   /ctl/memory         — physical memory stats (total/free/reserved)
//   /ctl/devices        — bestiary listing (dc + name per Dev)
//   /ctl/kernel-base    — KASLR kernel high VA base + offset + seed source
//   /ctl/sched          — scheduler stats (runnable, cpus, created, work
//                         conservation)
//   /ctl/cpu            — per-CPU idle time, capacity, ctxt, intr, cache line,
//                         MIDR
//   /ctl/cons           — console byte-loss counters, RX + TX (#95)
//   /ctl/9p-sessions    — live 9P sessions + srvconn ring counters (#210)
//   /ctl/kstack         — the kernel-stack watermark (ARCH 8.12)
//   /ctl/power          — how the machine is ended (kernel/power.c)
//
// dc='C' (uppercase to leave 'c' for cons + 'r' for random).
//
// Pattern mirrors devproc.c: qid-encoded directory, multi-step walk,
// per-leaf format generator, offset-aware read. The format generators
// are static per-leaf functions producing into a DEVCTL_READ_BUF stack buffer.

#include <thylacine/9p_attach.h>  // #210: p9_attached_ctl_iterate (/ctl/9p-sessions)
#include <thylacine/9p_client.h>  // #210: struct p9_client_ctl
#include <thylacine/addrspace.h>  // B-1a': the user pool figures (/ctl/memory)
#include <thylacine/caps.h>
#include <thylacine/cons.h>      // #95: cons_rx_drops + cons_tx_drops (/ctl/cons)
#include <thylacine/memaccount.h>  // MM-1: the ledger lines of /ctl/memory
#include <thylacine/dev.h>
#include <thylacine/errno.h>
#include <thylacine/extinction.h>
#include <thylacine/poll.h>
#include <thylacine/power.h>
#include <thylacine/proc.h>
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/spoor.h>
#include <thylacine/srvconn.h>
#include <thylacine/devsrv.h>   // #210: srvconn_ctl_iterate (/ctl/9p-sessions)
#include <thylacine/syscall.h>   // V-4b-5: struct t_stat + T_S_IF* (devctl_stat_native)
#include <thylacine/thread.h>   // ARCH 8.12: THREAD_KSTACK_* (/ctl/kstack)
#include <thylacine/types.h>

#include "../arch/arm64/gic.h"      // V-4c-2b: gic_cpu_irq_count (/proc/stat intr)
#include "../arch/arm64/hwfeat.h"   // V-4c-2b: hw_cpu_ident + linux_hwcap (/proc/cpuinfo)
#include "../arch/arm64/kaslr.h"
#include "../mm/devmem.h"
#include "../mm/phys.h"
#include "../mm/slub.h"        // kmalloc: /ctl/procs's per-open snapshot
#include <thylacine/devctl.h>
#include <thylacine/devproc.h>
#include <thylacine/visibility.h>

// =============================================================================
// Qid encoding.
// =============================================================================
//
// path = 0                 => root /ctl directory (QTDIR)
// path = leaf_kind         => leaf file (QTFILE), kind != 0

enum {
    CTL_KIND_RESERVED   = 0,
    CTL_KIND_PROCS      = 1,
    CTL_KIND_MEMORY     = 2,
    CTL_KIND_DEVICES    = 3,
    CTL_KIND_KERNEL_BASE = 4,
    CTL_KIND_SCHED      = 5,
    CTL_KIND_CPU        = 6,
    CTL_KIND_CONS       = 7,   // #95: console byte-loss counters (RX + TX)
    CTL_KIND_9P         = 8,   // #210: live 9P sessions + srvconn ring counters
    CTL_KIND_KSTACK     = 9,   // ARCH 8.12: the kernel-stack watermark
    CTL_KIND_POWER      = 10,  // docs/POWER-DESIGN.md: the one leaf that is written
};

#define CTL_QID_ROOT_PATH  0ULL

// =============================================================================
// Tiny formatters (mirrors devproc.c; could be shared via a future
// header — duplicated at v1.0 for chunk independence).
// =============================================================================

static size_t fmt_udec(char *buf, size_t cap, size_t off, unsigned long v) {
    char tmp[24];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            tmp[n++] = (char)('0' + (v % 10));
            v /= 10;
        }
    }
    if (off + (size_t)n > cap) return 0;
    for (int i = 0; i < n; i++) buf[off + i] = tmp[n - 1 - i];
    return (size_t)n;
}

static size_t fmt_sdec(char *buf, size_t cap, size_t off, long v) {
    if (v < 0) {
        if (off + 1 > cap) return 0;
        buf[off] = '-';
        size_t r = fmt_udec(buf, cap, off + 1, (unsigned long)(-v));
        return r ? 1 + r : 0;
    }
    return fmt_udec(buf, cap, off, (unsigned long)v);
}

// 0x-prefixed lower-case hex of a u64.
static size_t fmt_uhex(char *buf, size_t cap, size_t off, u64 v) {
    char tmp[16];
    int n = 0;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        while (v > 0 && n < (int)sizeof(tmp)) {
            int d = (int)(v & 0xF);
            tmp[n++] = (char)((d < 10) ? ('0' + d) : ('a' + d - 10));
            v >>= 4;
        }
    }
    if (off + 2 + (size_t)n > cap) return 0;
    buf[off + 0] = '0';
    buf[off + 1] = 'x';
    for (int i = 0; i < n; i++) buf[off + 2 + i] = tmp[n - 1 - i];
    return (size_t)(2 + n);
}

static size_t fmt_str(char *buf, size_t cap, size_t off, const char *s) {
    size_t n = 0;
    while (s[n]) {
        if (off + n >= cap) return 0;
        buf[off + n] = s[n];
        n++;
    }
    return n;
}

// A counter the reader may not see renders "-", never a plausible number.
static size_t fmt_gated_udec(char *buf, size_t cap, size_t off, bool shown, u64 v) {
    return shown ? fmt_udec(buf, cap, off, (unsigned long)v) : fmt_str(buf, cap, off, "-");
}

// IMPERIUM-DESIGN 11.3 item 10: a counter that moves whenever any Proc runs --
// per-CPU idle time, context switches and interrupts, the runnable count, the
// park counts -- changes once per key the trusted episode's authority handles on
// a quiet machine, so it would publish the secret's length and cadence. These
// counters are the system principal's: shown exactly to PRINCIPAL_SYSTEM (the
// TCB, and the boot benchmarks) and to a CAP_HOSTOWNER holder. Both fields are
// cross-thread writable (proc_apply_identity, proc_become_legate), hence the
// atomic loads.
VISIBLE_IF_KERNEL_TESTS
bool devctl_system_counters_readable(const struct Proc *reader) {
    if (!reader) return false;
    if (__atomic_load_n(&reader->principal_id, __ATOMIC_ACQUIRE) == PRINCIPAL_SYSTEM)
        return true;
    return (__atomic_load_n(&reader->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER) != 0;
}

// =============================================================================
// Per-leaf content generators.
// =============================================================================

// procs: column-aligned PID/state/threads listing.
//
// The table holds the rows that fit one snapshot (PROCS_SNAP_CAP, 4092 bytes),
// not every Proc: the walk stops at the first row that does not fit
// (format_procs), and the table then ends with PROCS_CUT_LINE, whose room is
// kept free for it. It is rendered once per open file (procs_snap). A reader that
// needs every Proc lists /proc -- a directory, with no such bound -- and reads
// each status.
#define PROCS_HEADER   "PID    PPID    NAME    STATE    THREADS    PAGES    TABLES    CHILDREN    CPU_NS\n"
#define PROCS_CUT_LINE "(cut: more processes than the table holds; /proc lists them all)\n"
#define PROCS_CUT_LEN  (sizeof(PROCS_CUT_LINE) - 1u)

struct procs_fmt_state {
    char              *buf;
    size_t             cap;
    size_t             off;
    size_t             last;        // where the newest row starts
    bool               in_reserve;  // that row ends inside the cut line's room
    bool               overflow;
    const struct Proc *reader;
};

static int format_procs_cb(struct Proc *p, void *arg) {
    struct procs_fmt_state *s = (struct procs_fmt_state *)arg;
    if (devproc_none_walled(s->reader, p)) return 0;   // a none reader: its own row only
    // Only the table's LAST row may take the cut line's room. Another row
    // follows the one that did, so that one goes and the table is cut there.
    if (s->in_reserve) {
        s->off = s->last;
        s->overflow = true;
        return 1;
    }
    size_t row = s->off;   // a row is committed whole or not at all
    size_t n;

    n = fmt_sdec(s->buf, s->cap, s->off, p->pid);
    if (!n) goto full;
    s->off += n;

    // prowl-4 (the tree view): the parent pid as the second column. p->parent is
    // stable under g_proc_table_lock (reparent + reap both hold it); NULL for
    // kproc / a reparented orphan-root -> 0, exactly like /proc/<pid>/status.
    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;
    {
        int ppid = p->parent ? p->parent->pid : 0;
        n = fmt_sdec(s->buf, s->cap, s->off, ppid);
        if (!n) goto full;
        s->off += n;
    }

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;

    // prowl-1: the process name ("?" if unstamped) as the third column.
    n = fmt_str(s->buf, s->cap, s->off, p->name[0] ? p->name : "?");
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, proc_state_word(p));
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;

    int tc = __atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE);  // #65 F6
    n = fmt_sdec(s->buf, s->cap, s->off, tc);
    if (!n) goto full;
    s->off += n;

    // #65 (I-32): the resource-floor counters as three trailing columns (the SEAM
    // counters). Atomic loads -- a cross-Proc reader holds no per-Proc lock.
    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;
    {
        u32 pages = p->as ? __atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE) : 0u;
        n = fmt_sdec(s->buf, s->cap, s->off, (int)pages);
        if (!n) goto full;
        s->off += n;
    }

    // prowl-6: the page-table share of PAGES (B-1a' F1 charges the tables to
    // the space), so a reader takes the data view without /proc/<pid>/status.
    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;
    {
        u32 tables = p->as ? __atomic_load_n(&p->as->pgtable_pages, __ATOMIC_ACQUIRE) : 0u;
        n = fmt_sdec(s->buf, s->cap, s->off, (int)tables);
        if (!n) goto full;
        s->off += n;
    }

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;
    {
        u32 kids = __atomic_load_n(&p->child_count, __ATOMIC_ACQUIRE);
        n = fmt_sdec(s->buf, s->cap, s->off, (int)kids);
        if (!n) goto full;
        s->off += n;
    }

    // prowl-1: cumulative on-CPU time (ns) as the trailing column -- the reader
    // diffs it across polls for %CPU. proc_cpu_ns walks p->threads under
    // p->threads_lock; format_procs pins p (proc_for_each). Shown
    // only to the row's owner or a hostowner (IMPERIUM-DESIGN 11.3 item 10): the
    // trusted episode's authority accrues it per key.
    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;
    {
        bool shown = devproc_owner_or_hostowner(s->reader, p);
        n = fmt_gated_udec(s->buf, s->cap, s->off, shown, shown ? proc_cpu_ns(p) : 0);
        if (!n) goto full;
        s->off += n;
    }

    n = fmt_str(s->buf, s->cap, s->off, "\n");
    if (!n) goto full;
    s->off += n;

    s->last = row;
    s->in_reserve = s->off > s->cap - PROCS_CUT_LEN;
    return 0;        // continue iteration

full:
    // A row cut mid-field would hand a parser a plausible smaller number; the
    // reader gets the rows that fit, each one whole.
    s->off = row;
    s->overflow = true;
    return 1;
}

static size_t format_procs(const struct Proc *reader, char *buf, size_t cap) {
    size_t off = fmt_str(buf, cap, 0, PROCS_HEADER);
    // A buffer without room for the header and the cut line renders nothing:
    // a table is never short without saying so.
    if (!off || cap - off < PROCS_CUT_LEN) return 0;

    // The callback stops the walk at the first row that does not fit, so a
    // reader that is shown every row holds g_proc_table_lock, IRQs off, for
    // the rows that fit rather than for every Proc; a row whose CPU_NS the
    // reader may see also walks that Proc's threads (proc_cpu_ns). A reader
    // behind the none wall is shown one row and never fills the buffer: its
    // walk visits every Proc, which is the cost of any /proc/<pid>/status
    // read. Each of these walks under this lock belongs to the #62 backlog
    // (per-Proc locks / RCU).
    struct procs_fmt_state s = {
        .buf = buf, .cap = cap, .off = off, .last = off,
        .in_reserve = false, .overflow = false, .reader = reader,
    };
    proc_for_each(format_procs_cb, &s);
    // Every row began at or below cap - PROCS_CUT_LEN (the header's check, then
    // in_reserve), and s.off is where one began: the line fits.
    if (s.overflow) s.off += fmt_str(buf, cap, s.off, PROCS_CUT_LINE);
    return s.off;
}

#ifdef KERNEL_TESTS
// Test hook: /ctl/procs formatted into a buffer of the caller's size, so a
// test can make any row the one that does not fit.
size_t devctl_format_procs_for_test(const struct Proc *reader, char *buf, size_t cap) {
    return format_procs(reader, buf, cap);
}
#endif

// ARCH 8.12's kernel-stack watermark, per Proc and as a whole-system peak.
//
// This file exists because until it did, NOTHING in the tree could report
// kernel stack depth -- the only figure anyone had was a static
// `-fstack-usage` bound with 797 unfollowed indirect edges under it. The 8.1
// chunk puts an IRQ frame on a syscall stack that never carried one, so the
// static bound needed a witness rather than trust.
//
// Read it as a FLOOR in both directions: each number is the deepest that
// thread has ever reached (not its depth now), and a running thread can only
// push its own frontier lower while we look.
// ARCH 8.12 audit F2: the whole walk runs under g_proc_table_lock WITH IRQS
// MASKED, and each thread's scan costs MORE the SHALLOWER the thread is (it
// stops at the first touched word). A Proc's thread budget is 4096 by default
// (ARCH 7.3.5), so an unbounded walk lets any Proc -- it needs no privilege to
// spawn threads, only the READER is gated -- inflate that masked window without
// limit. Bound the total at 1 MiB of loads: a normal system (tens of threads,
// ~1750 words each) never reaches it, and a hostile one truncates VISIBLY
// rather than silently reporting a shallower peak than the truth.
enum { KSTACK_SCAN_BUDGET_WORDS = 131072u };

// What one Proc's visit costs that budget, in words: its threads lock taken
// and dropped and its reaped peak read, priced at about the scan of 1 KiB of
// stack. A Proc that has reaped every thread costs no scan, so without a
// price on the visit a farm of zombies -- which any program may leave behind
// -- rides the walk for free, and the walk is as long as the farm.
enum { KSTACK_VISIT_WORDS = 128u };

// The table's end, whose room no row may take: the cut line when a row did not
// fit, the budget line when the scan ran out, then the whole-system peak with
// each of its numbers at its widest. A table short of a row with no sign
// reads as "no other thread", and one without its peak has lost the figure
// the file is for.
#define KSTACK_HEAD_MAX    (sizeof("usable:    4294967295\nguard:     4294967295\n\n" \
                                   "PID    NAME    PEAK    TID\n") - 1u)
#define KSTACK_CUT_LINE    "(cut: more processes than the table holds)\n"
#define KSTACK_BUDGET_LINE "\n(scan budget exhausted -- rows above are partial and " \
                           "peak is a LOWER BOUND)\n"
#define KSTACK_PEAK_MAX    (sizeof("\npeak:      4294967295    pid -2147483648" \
                                   "    tid -2147483648\n") - 1u)
#define KSTACK_TAIL_MAX    (sizeof(KSTACK_CUT_LINE) - 1u + \
                            sizeof(KSTACK_BUDGET_LINE) - 1u + KSTACK_PEAK_MAX)

struct kstack_fmt_state {
    char  *buf;
    size_t cap;
    size_t off;
    bool   overflow;
    u32    peak;
    int    peak_pid;
    int    peak_tid;
    u32    budget;
    bool   truncated;
};

static int format_kstack_cb(struct Proc *p, void *arg) {
    struct kstack_fmt_state *s = (struct kstack_fmt_state *)arg;
    size_t n;
    int    tid  = 0;

    // Every Proc pays for its visit before it is looked at, so the budget
    // bounds the walk's length as well as its scans.
    if (s->budget <= KSTACK_VISIT_WORDS) {
        s->budget = 0u;
        s->truncated = true;
        return 1;
    }
    s->budget -= KSTACK_VISIT_WORDS;
    u32 used = proc_kstack_peak(p, &tid, &s->budget);

    if (s->budget == 0u) {
        // The scan ran out inside this Proc. A scan cut short stopped below
        // the true frontier, so its number reads DEEPER than the truth: drop
        // it, stop, and let the caller SAY the peak is a lower bound over the
        // Procs scanned whole -- a silently-truncated watermark is worse than
        // no watermark.
        s->truncated = true;
        return 1;
    }

    if (used > s->peak) {
        s->peak     = used;
        s->peak_pid = p->pid;
        s->peak_tid = tid;
    }
    if (used == 0)
        return 0;                       // no kstack of its own; nothing to say
    // Past the first row that did not fit the walk goes on for the peak alone,
    // so the peak covers every Proc and the rows shown stay the walk's first.
    // The budget bounds that walk: every Proc pays for its visit.
    if (s->overflow)
        return 0;

    size_t row = s->off;
    n = fmt_sdec(s->buf, s->cap, s->off, p->pid);
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, p->name[0] ? p->name : "?");
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "    ");
    if (!n) goto full;
    s->off += n;

    n = fmt_udec(s->buf, s->cap, s->off, (unsigned long)used);
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "    tid ");
    if (!n) goto full;
    s->off += n;

    n = fmt_sdec(s->buf, s->cap, s->off, tid);
    if (!n) goto full;
    s->off += n;

    n = fmt_str(s->buf, s->cap, s->off, "\n");
    if (!n) goto full;
    s->off += n;
    return 0;

full:
    s->off = row;   // the rows that fit, each one whole
    s->overflow = true;
    return 0;
}

static size_t format_kstack_budget(char *buf, size_t cap, u32 budget_words) {
    size_t off = 0, n;

    n = fmt_str(buf, cap, off, "usable:    ");   if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)THREAD_KSTACK_SIZE);
    if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\nguard:     "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)THREAD_KSTACK_GUARD_SIZE);
    if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n\nPID    NAME    PEAK    TID\n");
    if (!n) return 0; off += n;
    if (cap - off < KSTACK_TAIL_MAX) return 0;

    // Rows end where the table's end begins, so the end always fits.
    struct kstack_fmt_state s = { buf, cap - KSTACK_TAIL_MAX, off, false, 0, 0, 0,
                                  budget_words, false };
    proc_for_each(format_kstack_cb, &s);
    off = s.off;

    // What is missing, then the whole-system peak: over every Proc the walk
    // reached, its row shown or not.
    if (s.overflow)  off += fmt_str(buf, cap, off, KSTACK_CUT_LINE);
    if (s.truncated) off += fmt_str(buf, cap, off, KSTACK_BUDGET_LINE);
    n = fmt_str(buf, cap, off, "\npeak:      "); if (!n) return off; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)s.peak);
    if (!n) return off; off += n;
    n = fmt_str(buf, cap, off, "    pid ");      if (!n) return off; off += n;
    n = fmt_sdec(buf, cap, off, s.peak_pid);
    if (!n && s.peak_pid != 0) return off; off += n;
    n = fmt_str(buf, cap, off, "    tid ");      if (!n) return off; off += n;
    n = fmt_sdec(buf, cap, off, s.peak_tid);
    if (!n && s.peak_tid != 0) return off; off += n;
    n = fmt_str(buf, cap, off, "\n");            if (!n) return off; off += n;
    return off;
}

static size_t format_kstack(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    return format_kstack_budget(buf, cap, KSTACK_SCAN_BUDGET_WORDS);
}

#ifdef KERNEL_TESTS
// Test hooks: /ctl/kstack formatted into a buffer of the caller's size, so a
// test can make any row the one that does not fit, and with a scan budget of
// the caller's, so it can make any Proc the one the budget ends at.
size_t devctl_format_kstack_for_test(const struct Proc *reader, char *buf, size_t cap) {
    return format_kstack(reader, buf, cap);
}
size_t devctl_format_kstack_budget_for_test(char *buf, size_t cap, u32 budget_words) {
    return format_kstack_budget(buf, cap, budget_words);
}
u32 devctl_kstack_budget_words_for_test(void) { return KSTACK_SCAN_BUDGET_WORDS; }
u32 devctl_kstack_visit_words_for_test(void)  { return KSTACK_VISIT_WORDS; }
#endif

static size_t format_memory(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    size_t off = 0;
    size_t n;

    n = fmt_str(buf, cap, off, "total:    "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, phys_total_pages()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "free:     "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, phys_free_pages()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "reserved: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, phys_reserved_pages()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    // B-1a' (ARCH 6.5 "Capacity"): the user pool -- the TCB reserve, the pool
    // that is every Proc's default budget and hard maximum, and what every
    // address space together holds of it.
    n = fmt_str(buf, cap, off, "reserve:  "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, capacity_reserve_pages()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "pool:     "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, capacity_pool_pages()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    u32 charged, spare;
    capacity_pool_counts(&charged, &spare);
    n = fmt_str(buf, cap, off, "charged:  "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, charged); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    // Of those, what a cache gives back when a program asks for memory.
    n = fmt_str(buf, cap, off, "spare:    "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, spare); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    // MM-1: the accounts' count of the same pages, and the pairings they caught broken.
    n = fmt_str(buf, cap, off, "ledger:   "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, account_pool_share()); off += n;
    n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "unpaired: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, account_unpaired()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "overrefund: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, addrspace_overrefunds()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // The devices' own memory (mm/devmem.h): all, what of it was ever given out, and what lies
    // where a device may still go though its driver is gone. Only where there is any.
    const struct devmem_count d = devmem_counts();
    const struct { const char *name; u64 bytes; } of[] = { { "devices:  ", d.all }, { "given:    ", d.given }, { "left:     ", d.left } };
    for (u32 i = 0; i < 3 && (d.all || d.given); i++) {
        n = fmt_str(buf, cap, off, of[i].name); if (!n) return 0; off += n;
        n = fmt_udec(buf, cap, off, of[i].bytes / PAGE_SIZE); off += n;
        n = fmt_str(buf, cap, off, " pages\n"); if (!n) return 0; off += n;
    }
    return off;
}

static size_t format_devices(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    size_t off = 0;
    size_t n;

    n = fmt_str(buf, cap, off, "DC  NAME\n"); if (!n) return 0; off += n;

    for (int i = 0; bestiary[i] != NULL; i++) {
        if (off + 5 > cap) break;
        buf[off++] = (char)bestiary[i]->dc;
        n = fmt_str(buf, cap, off, "   "); if (!n) break; off += n;
        n = fmt_str(buf, cap, off, bestiary[i]->name); if (!n) break; off += n;
        n = fmt_str(buf, cap, off, "\n"); if (!n) break; off += n;
    }
    return off;
}

static size_t format_kernel_base(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    size_t off = 0;
    size_t n;

    n = fmt_str(buf, cap, off, "kernel_base:  "); if (!n) return 0; off += n;
    n = fmt_uhex(buf, cap, off, kaslr_kernel_high_base()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "kaslr_offset: "); if (!n) return 0; off += n;
    n = fmt_uhex(buf, cap, off, kaslr_get_offset()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "seed_source:  "); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off,
                kaslr_seed_source_str(kaslr_get_seed_source())); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    return off;
}

static size_t format_sched(const struct Proc *reader, char *buf, size_t cap) {
    size_t off = 0;
    size_t n;
    bool sys = devctl_system_counters_readable(reader);   // runnable, wc, wc-tickless

    n = fmt_str(buf, cap, off, "runnable: "); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, sys ? sched_runnable_count() : 0); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // cpus: the online CPU count -- the ncpus a userspace bench (cpubench) reads
    // to size its scaling sweep without a dedicated syscall (Plan 9 /dev/sysstat
    // shape). smp_cpu_count() is the dtb_cpu_count mirror.
    n = fmt_str(buf, cap, off, "cpus: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)smp_cpu_count()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // V-4c-2b (docs/VIVARIUM.md section 6.17): Procs created since boot -- the
    // source for the diorama's /proc/stat `processes` (Linux: forks since boot,
    // its own kernel threads included, which is what proc_total_created counts
    // too). The one field in section 6.17's set with no per-CPU form, so it joins
    // the global block here rather than becoming a /ctl/cpu column. The accessor
    // already existed (R5-H F79) -- the exposure is this line.
    n = fmt_str(buf, cap, off, "created: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)proc_total_created()); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // work-conservation (TI-4d): how much idle time was spent parked while work
    // was queued elsewhere (a steal/handoff gap). A high starved fraction =
    // queued-but-unstolen work; ~0 = a genuinely sequential workload. ns -> ms.
    struct sched_wc_stats wc = { 0 };
    if (sys) sched_wc_stats(&wc);
    n = fmt_str(buf, cap, off, "wc: parks="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.park_events); off += n;
    n = fmt_str(buf, cap, off, " idle_ms="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.idle_ns / 1000000ul); off += n;
    n = fmt_str(buf, cap, off, " starved="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.starved_events); off += n;
    n = fmt_str(buf, cap, off, " starved_ms="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.starved_ns / 1000000ul); off += n;
    n = fmt_str(buf, cap, off, " max_starved_ms="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.max_starved_ns / 1000000ul); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // The tickless subset (production parks) -- the regression signal in
    // isolation from the periodic test-phase re-poll. Reported with ns
    // precision (not /1e6) so a sub-ms-but-nonzero tickless starvation rate is
    // visible to a bench reading deltas around a short controlled workload.
    n = fmt_str(buf, cap, off, "wc-tickless: parks="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.tickless_parks); off += n;
    n = fmt_str(buf, cap, off, " starved="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.tickless_starved_events); off += n;
    n = fmt_str(buf, cap, off, " starved_ns="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.tickless_starved_ns); off += n;
    n = fmt_str(buf, cap, off, " max_starved_ns="); if (!n) return 0; off += n;
    n = fmt_gated_udec(buf, cap, off, sys, wc.tickless_max_starved_ns); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    return off;
}

// prowl-3b (PROWL-DESIGN.md section 3.4): per-CPU stats -- one row per online CPU
// with cumulative idle-park ns (the meter denominator: utilization = 1 -
// d(idle_ns)/d(wall) diffed across polls) and the normalized capacity class.
// The rows are all-visible; idle_ns, ctxt and intr are "-" to a reader that is
// neither the system principal nor a hostowner (devctl_system_counters_readable),
// the capacity class and the hardware description are not. One-shot,
// bounded by smp_cpu_count() (<= DTB_MAX_CPUS = 8 rows); the accessors self-guard
// an out-of-range index. Reads no per-CPU lock: sched_cpu_idle_ns is a coherent
// __atomic snapshot of the sole (per-CPU idle) writer, capacity is boot-static.
static size_t format_cpu(const struct Proc *reader, char *buf, size_t cap) {
    size_t off = 0;
    size_t n;
    bool sys = devctl_system_counters_readable(reader);   // idle_ns, ctxt, intr

    n = fmt_str(buf, cap, off, "cpus: "); if (!n) return 0; off += n;
    unsigned ncpus = smp_cpu_count();
    n = fmt_udec(buf, cap, off, (unsigned long)ncpus); off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;

    // V-4c-2b (docs/VIVARIUM.md section 6.17): the CPU-feature word, in the same
    // arm64-uapi numbering exec_fill_auxv publishes as AT_HWCAP -- the source for
    // the diorama's /proc/cpuinfo `Features` line, which is the field
    // capability-detecting consumers actually parse. Boot-CPU-derived like the
    // auxv word itself (the AT_HWCAP row's recorded heterogeneity seam), so it is
    // a header line rather than a per-CPU column: reporting it per-row would
    // claim a per-CPU truth the value does not carry. Two tokens, so prowl's
    // three-token row parse skips it exactly as it skips "cpus:".
    n = fmt_str(buf, cap, off, "hwcap: "); if (!n) return 0; off += n;
    n = fmt_uhex(buf, cap, off, g_hw_features.linux_hwcap); off += n;

    // The row columns, appended-only: prowl (usr/prowl/src/sample.rs) matches
    // three tokens positionally and ignores the rest, so widening the row is
    // compatible. An `offline` row stays TWO tokens and is still skipped -- which
    // is also right for the diorama, since Linux lists only online CPUs as cpuN.
    n = fmt_str(buf, cap, off, "\ncpu idle_ns capacity ctxt intr cacheline midr\n");
    if (!n) return 0; off += n;

    for (unsigned i = 0; i < ncpus; i++) {
        size_t row = off;
        n = fmt_udec(buf, cap, row, (unsigned long)i); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        // prowl-5 F2: a DTB-declared CPU that never came online (a PSCI bring-up
        // failure -- smp_init tolerates it and keeps counting the CPU) has
        // idle_ns == 0 forever, which is INDISTINGUISHABLE from a pegged-100%-busy
        // CPU via idle_ns alone -- so a naive util = 1 - idle/wall would render a
        // DEAD core as a permanent full meter. Gate on the online flag: an offline
        // CPU renders "offline" (a 2-column line the reader's 3-column parse skips
        // -> no bar), never a spurious 100%. Unreachable on QEMU-virt (never fails
        // PSCI); a real heterogeneous/failable board reaches it.
        if (!g_cpu_online[i]) {
            n = fmt_str(buf, cap, row, "offline"); if (!n) break; row += n;
        } else {
            n = fmt_gated_udec(buf, cap, row, sys, sys ? sched_cpu_idle_ns(i) : 0); if (!n) break; row += n;
            n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
            n = fmt_udec(buf, cap, row, (unsigned long)sched_cpu_capacity(i)); if (!n) break; row += n;

            // V-4c-2b: the /proc/stat + /proc/cpuinfo sources. ctxt and intr are
            // monotonic per-CPU event counts the reader sums (or diffs); cacheline
            // and midr are boot-static hardware description. A CPU that never
            // recorded an identity (PSCI bring-up failure -- the same case the
            // `offline` marker above covers, but hw_cpu_ident is independently
            // guarded) reports 0 rather than a neighbour's values.
            const struct hw_cpu_ident *id = hw_cpu_ident(i);
            n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
            n = fmt_gated_udec(buf, cap, row, sys, sys ? sched_cpu_ctxt(i) : 0); if (!n) break; row += n;
            n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
            n = fmt_gated_udec(buf, cap, row, sys, sys ? gic_cpu_irq_count(i) : 0); if (!n) break; row += n;
            n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
            n = fmt_udec(buf, cap, row, (unsigned long)(id ? id->dcache_line : 0u));
            if (!n) break; row += n;
            n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
            n = fmt_uhex(buf, cap, row, id ? id->midr : 0ull); if (!n) break; row += n;
        }
        n = fmt_str(buf, cap, row, "\n"); if (!n) break; row += n;
        off = row;
    }
    return off;
}

// #95: console byte-loss counters, both directions, in one place.
//
// The console's loss + back-pressure accounting: input the user typed that no
// reader ever saw, output a writer emitted that no terminal ever showed, and the
// two places the console pushes back instead. The *_drop_* / tx_dropped lines
// are the evidence #95 had no way to collect (a dropped input byte truncates a
// command, which then runs anyway, leaving nothing behind); console_mgr emits
// one loud line on the first input DROP of a boot, and this file is the running
// total after that.
//
// Do not read these as five of a kind -- #129 split them into two classes:
//
//   rx_bp_raw     -- ring full in raw/cbreak mode: the byte was REFUSED, and the
//   rx_bp_flush      producer (the serial side queue, or cons_feed_write's short
//                    count) still holds it. NOT loss. Non-zero means the console
//                    was pushed harder than the reader drained -- a load signal,
//                    normal on a busy or briefly-stalled console.
//   rx_drop_line  -- a real drop: a byte past CONS_LINE_MAX in cooked line
//                    assembly. Bounded and deliberate (back-pressuring here
//                    would wedge on a user who never presses Enter), but the
//                    byte is gone and un-echoed.
//   rx_drop_ring  -- MUST BE ZERO. A ring push failed after the under-lock room
//                    check authorized it: #129's arithmetic disagrees with the
//                    ring. This is an invariant witness, not a diagnostic.
//   rx_drop_modeflush -- a real drop: bytes of a half-assembled line that a
//                    consctl write clearing ICANON delivered to the ring but the
//                    ring could not take (a mode write cannot back-pressure).
//                    Reachable by ordinary type-ahead volume: the shell re-arms
//                    PROMPT_MODE before it drains, so a ring's worth of pasted
//                    complete lines into a non-reading job plus a trailing
//                    partial line meets a full ring at the re-arm.
//   rx_drop_side  -- a real drop: a serial byte that met a FULL side queue
//                    (vote 73). The serial drain reads every byte so a BREAK
//                    or a Ctrl-C is never stuck behind it; past the queue's
//                    4096 entries, the newest is dropped.
//   tx_*          -- the output side (#75/#126), unchanged.
static size_t format_cons(const struct Proc *reader, char *buf, size_t cap) {
    (void)reader;
    u32 rx_bp_raw = 0, rx_bp_flush = 0, rx_drop_line = 0, rx_drop_ring = 0;
    u32 tx_dropped = 0, tx_room_waits = 0;
    cons_rx_counters(&rx_bp_raw, &rx_bp_flush, &rx_drop_line, &rx_drop_ring);
    u32 rx_drop_modeflush = cons_rx_drop_modeflush();
    u32 rx_drop_side = cons_rx_drop_side();
    cons_tx_drops(&tx_dropped, &tx_room_waits);

    static const char *const labels[8] = {
        "rx_bp_raw:     ", "rx_bp_flush:   ",
        "rx_drop_line:  ", "rx_drop_ring:  ",
        "rx_drop_modeflush: ", "rx_drop_side:  ",
        "tx_dropped:    ", "tx_room_waits: ",
    };
    u32 vals[8] = { rx_bp_raw, rx_bp_flush, rx_drop_line, rx_drop_ring,
                    rx_drop_modeflush, rx_drop_side, tx_dropped, tx_room_waits };

    size_t off = 0, n;
    for (int i = 0; i < 8; i++) {
        n = fmt_str(buf, cap, off, labels[i]);              if (!n) return off; off += n;
        n = fmt_udec(buf, cap, off, (unsigned long)vals[i]); if (!n) return off; off += n;
        n = fmt_str(buf, cap, off, "\n");                   if (!n) return off; off += n;
    }
    return off;
}

// #210: /ctl/9p-sessions — the reply-loss discriminator. One `conn` row
// per live SrvConn (ring byte conservation + the server's whole-frame
// send count) and one `sess` row per live attached 9P session (the demux
// counters + the in-flight tag table). Read AT WEDGE TIME by a sibling
// proc, the three arms separate:
//   s2c prod > cons (bytes parked in the ring)      -> reply undrained
//   sess orphan bumped while the submitter is parked -> misdemux / tag
//   sess owned advanced + inflight tag done=1 parked -> lost wake (I-9)
// No addresses, no payload bytes. The rows are readable to every reader but one
// running as none (below); every counter,
// the reader flag, the send waiters and the in-flight tags move once per
// message, and a pty carries a message per key, so they belong to the row's
// ends (IMPERIUM-DESIGN 11.3 item 10): a reader whose principal is one of
// them, the system principal or a hostowner. Anyone else reads "-". An end
// already sees every message, so showing it the counts discloses nothing.
struct ctl_9p_fmt {
    char  *buf;
    size_t cap;
    size_t off;
    bool   full;
    bool   sys;      // devctl_system_counters_readable(reader): every row
    u32    who;      // the reader's principal
};

// PRINCIPAL_INVALID marks an end the kernel does not know and matches no reader.
// PRINCIPAL_NONE is nobody: Procs that run as none are unrelated (a pre-auth
// server runs as none, one per remote client), so a none reader is no end.
static bool ctl_9p_shown(const struct ctl_9p_fmt *f, u32 end_a, u32 end_b) {
    if (f->sys) return true;
    if (f->who == PRINCIPAL_INVALID || f->who == PRINCIPAL_NONE) return false;
    return f->who == end_a || f->who == end_b;
}

// A reader running as none is no end, so it has no row of its own, and every
// line names or counts other Procs' connections (peer pid, label, mode,
// liveness): Plan 9's nonone() keeps them from none (IDENTITY-DESIGN's reserved
// ids). A hostowner reader is `sys`, as the wall exempts it. Asked once, by
// format_9p_sessions, so no emitter can stand outside it.
static bool ctl_9p_row_hidden(const struct ctl_9p_fmt *f) {
    return !f->sys && f->who == PRINCIPAL_NONE;
}

// A row that does not fit is rolled back to its start (`line`), as /ctl/procs's
// are: the reader gets the rows that fit, each one whole.
static bool format_9p_conn_cb(const struct srvconn_ctl_row *row, void *arg) {
    struct ctl_9p_fmt *f = (struct ctl_9p_fmt *)arg;
    bool shown = ctl_9p_shown(f, row->peer_principal, row->server_principal);
    size_t line = f->off;
    size_t n;
#define EMIT_STR(s) do { n = fmt_str(f->buf, f->cap, f->off, (s)); \
        if (!n) { f->off = line; f->full = true; return false; } f->off += n; } while (0)
#define EMIT_DEC(v) do { n = fmt_udec(f->buf, f->cap, f->off, (unsigned long)(v)); \
        if (!n) { f->off = line; f->full = true; return false; } f->off += n; } while (0)
#define EMIT_GDEC(v) do { if (shown) EMIT_DEC(v); else EMIT_STR("-"); } while (0)
    EMIT_STR("conn peer=");   EMIT_DEC(row->peer_pid);
    EMIT_STR(" msize=");      EMIT_DEC(row->msize);
    // Its own domain's figures only: the summary line carries the global ones
    // once, and a row that repeated them crowded the session rows out of the read.
    EMIT_STR(row->session_domain ? " session=" : " boot="); EMIT_DEC(row->domain_used);
    EMIT_STR(" credits="); EMIT_DEC(row->domain_credits);
    EMIT_STR("/"); EMIT_DEC(row->session_domain ? SRV_CREDITS_DOMAIN : SRV_CREDITS_GLOBAL);
    EMIT_STR(row->byte_mode ? " byte" : " 9p");
    EMIT_STR(row->kernel_attached ? " ka" : " -");
    EMIT_STR(row->state == 1 ? " live" : " torn");
    EMIT_STR(" c2s=");
    if (shown) {
        EMIT_DEC(row->c2s_produced);
        EMIT_STR("/");        EMIT_DEC(row->c2s_consumed);
        EMIT_STR("+");        EMIT_DEC(row->c2s_buffered);
    } else {
        EMIT_STR("-");
    }
    // NEVER route "" through EMIT_STR: fmt_str returns bytes written, so
    // an empty string returns 0 == the overflow sentinel and would abort
    // the whole format at the first non-EOF chan (the wedge run 1 lesson:
    // every read truncated deterministically right here).
    if (row->c2s_eof) EMIT_STR("E");
    EMIT_STR(" s2c=");
    if (shown) {
        EMIT_DEC(row->s2c_produced);
        EMIT_STR("/");        EMIT_DEC(row->s2c_consumed);
        EMIT_STR("+");        EMIT_DEC(row->s2c_buffered);
    } else {
        EMIT_STR("-");
    }
    if (row->s2c_eof) EMIT_STR("E");
    EMIT_STR(" sframes=");    EMIT_GDEC(row->s2c_frames);
    EMIT_STR("\n");
    return true;
}

static bool format_9p_sess_cb(const char *label, int id, u32 msize,
                              u32 owner, u32 server,
                              const struct p9_client_ctl *snap, void *arg) {
    struct ctl_9p_fmt *f = (struct ctl_9p_fmt *)arg;
    bool shown = ctl_9p_shown(f, owner, server);
    size_t line = f->off;
    size_t n;
    // Belt to the F6 setter guard: a computed-empty label would read as
    // the overflow sentinel and abort the remaining listing.
    EMIT_STR("sess ");
    if (label[0]) EMIT_STR(label); else EMIT_STR("-");
    EMIT_STR(" id=");
    if (id < 0) EMIT_STR("-"); else EMIT_DEC(id);
    EMIT_STR(" msize=");      EMIT_DEC(msize);
    EMIT_STR(" rx=");         EMIT_GDEC(snap->frames_rx);
    EMIT_STR(" own=");        EMIT_GDEC(snap->demux_owned);
    EMIT_STR(" orph=");       EMIT_GDEC(snap->demux_orphan);
    EMIT_STR(" orphc=");      EMIT_GDEC(snap->demux_orphan_clunk);
    EMIT_STR(" orphf=");      EMIT_GDEC(snap->demux_orphan_flush);
    EMIT_STR(" orphl=");      EMIT_GDEC(snap->demux_orphan_late);
    EMIT_STR(" wake=");       EMIT_GDEC(snap->demux_wakes);
    EMIT_STR(" ops=");        EMIT_GDEC(snap->total_ops);
    EMIT_STR(" err=");        EMIT_GDEC(snap->total_errors);
    EMIT_STR(shown && snap->reader_active ? " rd" : " -");
    EMIT_STR(snap->dead ? " dead" : " live");
    EMIT_STR(" sw=");         EMIT_GDEC(snap->send_waiters);
    EMIT_STR(" infl=");       EMIT_GDEC(snap->n_inflight);
    for (u32 i = 0; shown && i < snap->n_inflight && i < P9_CTL_INFLIGHT_MAX; i++) {
        EMIT_STR(" t");       EMIT_DEC(snap->tags[i].tag);
        EMIT_STR(snap->tags[i].done ? "d" : "w");
        if (snap->tags[i].async) EMIT_STR("a");   // "" == overflow sentinel
        EMIT_STR(":");        EMIT_DEC(snap->tags[i].kind);
        EMIT_STR(":");        EMIT_DEC(snap->tags[i].fid);
    }
    EMIT_STR("\n");
    return true;
}

// Emit the bounded global summary first; detail may fill the 4 KiB read buffer.
// Snapshot takes only admission lock, before the diagnostic-list walk begins.
static bool format_9p_admission(struct ctl_9p_fmt *f) {
    struct srv_admission_snapshot s;
    srv_domain_snapshot(NULL, &s);
    size_t line = f->off;
    size_t n;
    EMIT_STR("admission count="); EMIT_DEC(s.global_count);
    EMIT_STR(" guests="); EMIT_DEC(s.session_count);
    EMIT_STR(" boot="); EMIT_DEC(s.local_count);
    EMIT_STR(" credits="); EMIT_DEC(s.global_credits);
    EMIT_STR("/"); EMIT_DEC(SRV_CREDITS_GLOBAL);
    EMIT_STR(" guestcredits="); EMIT_DEC(s.session_credits);
    EMIT_STR("/"); EMIT_DEC(SRV_CREDITS_SESSIONS);
    EMIT_STR(" bootcredits="); EMIT_DEC(s.local_credits);
    EMIT_STR(" domainlimit="); EMIT_DEC(SRV_CREDITS_DOMAIN);
    EMIT_STR(" domains="); EMIT_DEC(s.domains);
    EMIT_STR("/"); EMIT_DEC(SRV_MAX_DOMAINS);
    EMIT_STR(" creditbytes="); EMIT_DEC(SRV_CREDIT_BYTES);
    EMIT_STR("\n");
    return true;
#undef EMIT_STR
#undef EMIT_DEC
#undef EMIT_GDEC
}

// One read is all of this file a reader gets, and the session rows come last.
// A render that left a row out says so on its last line, whose room no row may
// take: rows that are missing are then never mistaken for rows that do not exist.
#define P9S_CUT_LINE "(cut: more rows than the table holds)\n"
#define P9S_CUT_LEN  (sizeof(P9S_CUT_LINE) - 1u)

static size_t format_9p_sessions(const struct Proc *reader, char *buf, size_t cap) {
    struct ctl_9p_fmt f = { buf, cap, 0, false, devctl_system_counters_readable(reader),
        reader ? __atomic_load_n(&reader->principal_id, __ATOMIC_ACQUIRE) : PRINCIPAL_INVALID };
    if (ctl_9p_row_hidden(&f) || cap < P9S_CUT_LEN) return 0;
    f.cap = cap - P9S_CUT_LEN;
    if (format_9p_admission(&f)) srvconn_ctl_iterate(format_9p_conn_cb, &f);
    if (!f.full) p9_attached_ctl_iterate(format_9p_sess_cb, &f);
    if (f.full) f.off += fmt_str(buf, cap, f.off, P9S_CUT_LINE);
    return f.off;
}

#ifdef KERNEL_TESTS
// Test hook: /ctl/9p-sessions as `reader` sees it.
size_t devctl_format_9p_sessions_for_test(const struct Proc *reader, char *buf, size_t cap) {
    return format_9p_sessions(reader, buf, cap);
}
#endif

// =============================================================================
// Per-leaf table.
// =============================================================================

struct ctl_leaf {
    const char *name;
    u32         kind;
    size_t    (*fmt)(const struct Proc *reader, char *buf, size_t cap);
};

static const struct ctl_leaf g_ctl_leaves[] = {
    { "procs",       CTL_KIND_PROCS,       format_procs       },
    { "memory",      CTL_KIND_MEMORY,      format_memory      },
    { "devices",     CTL_KIND_DEVICES,     format_devices     },
    { "kernel-base", CTL_KIND_KERNEL_BASE, format_kernel_base },
    { "sched",       CTL_KIND_SCHED,       format_sched       },
    { "cpu",         CTL_KIND_CPU,         format_cpu         },
    { "cons",        CTL_KIND_CONS,        format_cons        },
    { "9p-sessions", CTL_KIND_9P,          format_9p_sessions },
    { "kstack",      CTL_KIND_KSTACK,      format_kstack      },
    { "power",       CTL_KIND_POWER,       power_format       },
};

#define CTL_LEAF_COUNT  (sizeof(g_ctl_leaves) / sizeof(g_ctl_leaves[0]))

// Lookup leaf by kind. Returns NULL if no match.
static const struct ctl_leaf *leaf_for_kind(u32 kind) {
    for (size_t i = 0; i < CTL_LEAF_COUNT; i++) {
        if (g_ctl_leaves[i].kind == kind) return &g_ctl_leaves[i];
    }
    return NULL;
}

// #57a F1: /ctl/kernel-base is read-gated (as /ctl/kstack is) -- it discloses
// the live KASLR slide (kernel_base + kaslr_offset), an I-16 secret. Now that
// /ctl is world-reachable in the boot namespace, gate THAT leaf on
// CAP_HOSTOWNER (the unified admin authority; a logged-in user is stripped of
// the elevation-only caps at rfork, so it cannot read the slide and defeat
// KASLR). The other leaves stay world-readable (Plan 9 introspection); procs,
// cpu, sched and 9p-sessions render the fields IMPERIUM-DESIGN 11.3 item 10
// withholds as "-" per reader.
// Visible to the tests so the deny/allow regression can drive it with synthetic
// callers (devctl.perm_enforced is false -- the gate is at the read site, the
// devproc kill-gate idiom). `caller` is the reading Proc; NULL -> deny.
VISIBLE_IF_KERNEL_TESTS
bool devctl_kernel_base_readable(const struct Proc *caller) {
    if (!caller) return false;
    return (__atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER) != 0;
}

// =============================================================================
// Walk.
// =============================================================================

static bool name_eq(const char *a, const char *b) {
    int j = 0;
    while (a[j] && b[j] && a[j] == b[j]) j++;
    return a[j] == 0 && b[j] == 0;
}

// Single-step walk dispatch. cur_path is the current Spoor's qid.path.
// Fills *out_qid + returns true on success; returns false on miss.
static bool walk_one(u64 cur_path, const char *name, struct Qid *out_qid) {
    out_qid->path = 0;
    out_qid->vers = 0;
    out_qid->type = 0;
    out_qid->pad[0] = out_qid->pad[1] = out_qid->pad[2] = 0;

    // ".." goes up. /ctl is single-level — root and any leaf both have
    // the dev's apex as their parent.
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        out_qid->path = CTL_QID_ROOT_PATH;
        out_qid->type = QTDIR;
        return true;
    }

    if (cur_path == CTL_QID_ROOT_PATH) {
        for (size_t i = 0; i < CTL_LEAF_COUNT; i++) {
            if (name_eq(g_ctl_leaves[i].name, name)) {
                out_qid->path = (u64)g_ctl_leaves[i].kind;
                out_qid->type = QTFILE;
                return true;
            }
        }
        return false;
    }

    // From a leaf qid: walk has no meaning at v1.0.
    return false;
}

// =============================================================================
// Vtable.
// =============================================================================

static void devctl_reset(void)    { /* no-op */ }
static void devctl_init(void)     { /* no-op */ }
static void devctl_shutdown(void) { /* no-op */ }

static struct Spoor *devctl_attach(const char *spec) {
    (void)spec;
    return dev_simple_attach(&devctl, QTDIR);
}

static struct Walkqid *devctl_walk(struct Spoor *c, struct Spoor *nc,
                                    const char **name, int nname) {
    if (!c) return NULL;
    if (nname < 0) return NULL;

    struct Walkqid *wq = walkqid_alloc(nname);
    if (!wq) return NULL;

    // Reuse-nc contract (stalk / sys_walk_open_handler + clone_walk_zero's
    // mount-cross): a non-NULL nc is the caller's pre-clone and MUST be the
    // returned wq->spoor -- a 0-element walk then returns nc unchanged with
    // nqid == 0, the shape clone_walk_zero needs to cross the /ctl mount (#57).
    // nc == NULL is the legacy direct-call shape (the kernel-internal devctl
    // tests). Same dual mode devramfs_walk adopted at 16b-gamma; without it a
    // mounted devctl is unreachable through stalk (wq->spoor != nc -> reject).
    struct Spoor *cur;
    if (nc) {
        cur = nc;
        cur->qid = c->qid;
    } else {
        cur = spoor_clone(c);
        if (!cur) {
            walkqid_free(wq);
            return NULL;
        }
    }
    // spoor_clone copied c's aux: a /ctl/procs snapshot belongs to the open file
    // that read it, and two closes must never free one.
    cur->aux = NULL;

    int n = 0;
    for (int i = 0; i < nname; i++) {
        struct Qid next;
        if (!walk_one(cur->qid.path, name[i], &next)) break;
        cur->qid = next;
        wq->qid[n++] = next;
    }

    wq->spoor = cur;
    wq->nqid  = n;
    return wq;
}

static int devctl_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

// SYS_FSTAT / SYS_STAT surface (VIVARIUM V-4b-5). /ctl had no stat_native at
// all, so spoor_stat_native returned -1 -> EIO for stat("/ctl") AND for fstat
// on every open /ctl fd -- and, because musl's realpath() walks each path
// prefix and treats any errno but EINVAL as fatal, EIO on the directory broke
// realpath() for every path underneath it too. The apex is a real directory and
// the leaves are real files; say so.
//
// SIZE IS DELIBERATELY 0 for the leaves, and that is not laziness. Every /ctl
// file is generated at read time from live state -- the process table, the
// buddy free lists, the per-CPU meters -- so any length measured here is
// already stale when the read runs, and a caller that trusted it (fstat, then
// malloc, then one read of exactly that many bytes) would silently truncate a
// growing table. Linux reports 0 for /proc/meminfo and friends for exactly this
// reason, and the world's readers loop to EOF. devhw and devpci DO report real
// sizes, and correctly: their content is a static DTB property or a PCI config
// register, which does not move between the stat and the read.
//
// Not an authority: devctl.perm_enforced is false, so no gate consults this
// mode. It DOCUMENTS the gates that live at the read sites -- kernel-base is
// 0400 because devctl_kernel_base_readable requires CAP_HOSTOWNER (#57a F1: it
// discloses the live KASLR slide, an I-16 secret), and kstack is 0400 for the
// same gate on a different ground (ARCH 8.12 audit F2: its formatter's masked,
// proc-table-locked scan is an I-32 cost lever, not a disclosure) -- so
// advertising either 0444 would have the mode lie about a file the caller
// cannot in fact read.
static int devctl_stat_native(struct Spoor *c, struct t_stat *out) {
    if (!c || !out) return -1;
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;

    out->qid_path = c->qid.path;
    out->nlink    = 1;
    out->blksize  = 4096;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;

    if (c->qid.path == CTL_QID_ROOT_PATH) {
        out->mode     = T_S_IFDIR | 0555u;
        out->qid_type = QTDIR;
        return 0;
    }

    u32 kind = (u32)c->qid.path;
    if (!leaf_for_kind(kind)) return -1;        // a qid this Dev does not serve

    out->mode     = T_S_IFREG |
                    ((kind == CTL_KIND_KERNEL_BASE ||
                      kind == CTL_KIND_KSTACK) ? 0400u :
                      kind == CTL_KIND_POWER   ? 0644u : 0444u);
    out->qid_type = QTFILE;
    return 0;
}

// The aux of an open /ctl/power that power_keeper_open counted. Never read.
static const u8 g_power_keeper_tag;

s64 devctl_open_errno(const struct Spoor *c) {
    return c->qid.path == CTL_KIND_POWER ? -T_E_ACCES : -1;
}

// /ctl/power is refused here to a writer without the right, so that the open says
// it; the write asks again, of the process that writes. No other leaf refuses an open.
static struct Spoor *devctl_open(struct Spoor *c, int omode) {
    if (c && c->qid.path == CTL_KIND_POWER) {
        struct Thread *t = current_thread();
        struct Proc *p = t ? t->proc : NULL;
        const bool writes = (omode & 3) != 0;
        if (writes && !power_may_write(p)) return NULL;
        if (writes && power_keeper_open(p)) c->aux = (void *)&g_power_keeper_tag;
    }
    return dev_simple_open(c, omode);
}

static struct Spoor *devctl_create(struct Spoor *c, const char *name, int omode, u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    return NULL;
}

// prowl-1 bumped 512 -> 2048: /ctl/procs rendered into this stack buffer (it
// now renders into its snapshot page, PROCS_SNAP_CAP below), and
// the NAME + CPU_NS columns widen each
// proc line ~2x, so 512 would truncate (via the format_procs_cb overflow
// early-return) at ~9 procs -- fewer than a booted system runs. 2048 fits ~30
// proc lines; a 2 KiB frame on the 16 KiB kstack is safe on the shallow Dev-read
// path. Every /ctl leaf shares this cap (all fit comfortably).
//
// #210 bumped 2048 -> 4096: /ctl/9p-sessions emits a 133-byte summary, 80 to
// 110 bytes per live conn and 105 to 115 per session; the gate image's boot
// (15 conns, 10 sessions) is about 2.5 KiB and 2048 would cut it under exactly
// the multi-session load the file exists to diagnose. Past 4096 the render
// ends with its cut line (P9S_CUT_LINE). The
// caveat stands for every leaf but /ctl/procs: the fmt re-runs per read() at
// each offset, so counters may advance between pages — read the whole file in
// one call (any read with n >= the content size) for a consistent snapshot.
#define DEVCTL_READ_BUF 4096
_Static_assert(DEVCTL_READ_BUF >= sizeof(PROCS_HEADER) - 1u + PROCS_CUT_LEN,
               "/ctl/procs: the read buffer holds the header and the cut line");
_Static_assert(DEVCTL_READ_BUF >= KSTACK_HEAD_MAX + KSTACK_TAIL_MAX,
               "/ctl/kstack: the read buffer holds the header and the table's end");

// /ctl/procs is rendered once per open file, into a procs_snap: the first read
// at offset 0 renders it and publishes it in Spoor.aux by compare-and-swap, and
// every read of that open file, at any offset, is served from it (vote 108, the
// shape of Linux's seq_file single_open). Immutable once published; freed by
// devctl_close at the last reference; a walk clone never inherits it
// (devctl_walk). Exactly one page: kmalloc serves a request past
// SLUB_MAX_OBJECT_SIZE from alloc_pages, and a page is the most it costs.
#define PROCS_SNAP_CAP (DEVCTL_READ_BUF - sizeof(u32))
struct procs_snap {
    u32  len;
    char text[PROCS_SNAP_CAP];
};
_Static_assert(sizeof(struct procs_snap) == DEVCTL_READ_BUF,
               "/ctl/procs: a snapshot is exactly one page");
_Static_assert(PROCS_SNAP_CAP >= sizeof(PROCS_HEADER) - 1u + PROCS_CUT_LEN,
               "/ctl/procs: a snapshot holds the header and the cut line");

#ifdef KERNEL_TESTS
static u64 g_procs_snaps_held;                    // allocated, not yet freed
static void (*g_procs_snap_race)(void *);
static void *g_procs_snap_race_arg;
u64 devctl_procs_snaps_held_for_test(void) {
    return __atomic_load_n(&g_procs_snaps_held, __ATOMIC_ACQUIRE);
}
// Runs once, inside the next /ctl/procs render, after it rendered and before
// it publishes: a read there plays a second thread arriving at offset 0.
void devctl_procs_snap_race_for_test(void (*fn)(void *), void *arg) {
    g_procs_snap_race_arg = arg;
    g_procs_snap_race = fn;
}
#endif

static void procs_snap_free(struct procs_snap *s) {
    kfree(s);
#ifdef KERNEL_TESTS
    __atomic_sub_fetch(&g_procs_snaps_held, 1, __ATOMIC_ACQ_REL);
#endif
}

// The open file's snapshot: rendered and published now, or, when another read
// of the same open file published first, that one. NULL when no page is free.
static const struct procs_snap *procs_snap_take(struct Spoor *c, const struct ctl_leaf *leaf,
                                                const struct Proc *reader) {
    struct procs_snap *s = kmalloc(sizeof(*s), 0);
    if (!s) return NULL;
#ifdef KERNEL_TESTS
    __atomic_add_fetch(&g_procs_snaps_held, 1, __ATOMIC_ACQ_REL);
#endif
    s->len = (u32)leaf->fmt(reader, s->text, PROCS_SNAP_CAP);
#ifdef KERNEL_TESTS
    void (*race)(void *) = g_procs_snap_race;
    if (race) {
        g_procs_snap_race = NULL;
        race(g_procs_snap_race_arg);
    }
#endif
    void *first = NULL;
    if (__atomic_compare_exchange_n(&c->aux, &first, s, false,
                                    __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return s;
    procs_snap_free(s);
    return first;
}

static long procs_snap_serve(const struct procs_snap *s, u8 *out, long n, s64 off) {
    if ((u64)off >= s->len) return 0;
    size_t copy = s->len - (size_t)off;
    if (copy > (size_t)n) copy = (size_t)n;
    for (size_t i = 0; i < copy; i++) out[i] = (u8)s->text[(size_t)off + i];
    return (long)copy;
}

static int devctl_close(struct Spoor *c) {
    if (c->aux) {   // the last reference is ours
        if (c->aux == (const void *)&g_power_keeper_tag) power_keeper_close();
        else procs_snap_free(c->aux);   // a /ctl/procs snapshot
        c->aux = NULL;
    }
    dev_simple_close(c);
    return 0;
}

// Every leaf but /ctl/procs renders afresh into a stack buffer. noinline is
// load-bearing: inlined, content[] would sit in devctl_read's frame on the
// /ctl/procs path too, which renders into its snapshot page instead.
__attribute__((noinline))
static long devctl_read_rendered(const struct ctl_leaf *leaf, const struct Proc *reader,
                                 void *buf, long n, s64 off) {
    char content[DEVCTL_READ_BUF];
    size_t total = leaf->fmt(reader, content, DEVCTL_READ_BUF);

    if ((size_t)off >= total) return 0;
    size_t avail = total - (size_t)off;
    size_t copy = avail > (size_t)n ? (size_t)n : avail;

    u8 *out = (u8 *)buf;
    for (size_t i = 0; i < copy; i++) out[i] = (u8)content[(size_t)off + i];
    return (long)copy;
}

static long devctl_read(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf) return -1;
    if (n < 0) return -1;
    if (n == 0) return 0;
    if (off < 0) return -1;

    // Reads on the root directory return -1 (readdir held — same
    // reasoning as devproc).
    if (c->qid.path == CTL_QID_ROOT_PATH) return -1;

    u32 kind = (u32)c->qid.path;
    const struct ctl_leaf *leaf = leaf_for_kind(kind);
    if (!leaf) return -1;

    // #57a F1: gate /ctl/kernel-base (the KASLR slide, an I-16 secret) on
    // CAP_HOSTOWNER now that /ctl is world-reachable (see devctl_kernel_base_-
    // readable). The other leaves stay world-readable Plan 9 introspection, with
    // the per-reader gates inside their formatters (format_procs, format_sched,
    // format_cpu, format_9p_sessions).
    //
    // ARCH 8.12 audit F2: /ctl/kstack joins it, for a DIFFERENT reason. It
    // discloses no address, so I-16 is not the issue here -- the cost is. Its
    // formatter walks every live Proc under g_proc_table_lock with IRQs MASKED
    // and scans each thread's 16 KiB stack for the poison boundary, recomputed
    // on EVERY read() at every offset (only /ctl/procs keeps a rendering). Left
    // world-readable, a `while(1) pread(...)` loop would hold a CPU masked and
    // block every fork/exit/wait behind the proc-table lock -- defeating, on
    // that CPU, the very interrupt-latency property ARCH 8.12 exists to
    // establish. I-32. The scan is separately budgeted (see format_kstack);
    // the gate and the bound close different halves and both are wanted.
    struct Thread *t = current_thread();
    const struct Proc *reader = t ? t->proc : NULL;
    if (kind == CTL_KIND_KERNEL_BASE || kind == CTL_KIND_KSTACK) {
        if (!devctl_kernel_base_readable(reader)) return -T_E_ACCES;   // a refusal: ERRORS.md
    }

    // /ctl/procs: one rendering per open file, so no read joins a second
    // rendering's tail to the first one's head. Every open starts its cursor at
    // 0 (dev_simple_open), so a read past 0 with nothing kept is a positioned
    // read with no first read; it answers end of file.
    if (kind == CTL_KIND_PROCS) {
        const struct procs_snap *s = __atomic_load_n(&c->aux, __ATOMIC_ACQUIRE);
        if (!s) {
            if (off > 0) return 0;
            s = procs_snap_take(c, leaf, reader);
            if (!s) return -T_E_NOMEM;
        }
        return procs_snap_serve(s, (u8 *)buf, n, off);
    }
    return devctl_read_rendered(leaf, reader, buf, n, off);
}

static struct Block *devctl_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}

// Only /ctl/power is written. A word is a whole write wherever the cursor is.
static long devctl_write(struct Spoor *c, const void *buf, long n, s64 off) {
    (void)off;
    if (!c || !buf || n < 0 || c->qid.path != CTL_KIND_POWER) return -1;
    struct Thread *t = current_thread();
    return power_write(t ? t->proc : NULL, buf, n);
}

// Every leaf but /ctl/power is a plain file: a read or a write never waits.
static short devctl_poll(struct Spoor *c, short events, struct poll_waiter *pw) {
    if (c && c->qid.path == CTL_KIND_POWER) return power_poll(events, pw);
    return (short)(events & POLL_REQUESTABLE);
}

static long devctl_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static void devctl_remove(struct Spoor *c) {
    (void)c;
}

static int devctl_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

static struct Spoor *devctl_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

struct Dev devctl = {
    .dc       = 'C',
    .name     = "ctl",

    .reset    = devctl_reset,
    .init     = devctl_init,
    .shutdown = devctl_shutdown,

    .attach   = devctl_attach,
    .walk     = devctl_walk,
    .stat     = devctl_stat,
    .stat_native = devctl_stat_native,   // V-4b-5: stat("/ctl") + fstat on a /ctl fd

    .open     = devctl_open,
    .create   = devctl_create,
    .close    = devctl_close,

    .read     = devctl_read,
    .bread    = devctl_bread,
    .write    = devctl_write,
    .bwrite   = devctl_bwrite,

    .remove   = devctl_remove,
    .wstat    = devctl_wstat,
    .power    = devctl_power,
    .poll     = devctl_poll,
};
