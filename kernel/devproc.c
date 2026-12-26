// /proc — synthetic Dev exposing process state (P4-C).
//
// Per ARCHITECTURE.md §9.4 + ROADMAP §6.1. Plan 9 idiom: walk to
// /proc/<pid>/<file> and read text-format process state. v1.0 P4-C
// lands these files:
//
//   /proc/<pid>/status   — pid, state, threads, exit_status text
//   /proc/<pid>/cmdline  — argv[0]; placeholder at v1.0 (no argv yet)
//   /proc/<pid>/ctl      — write commands: kill / killgrp (A-4b); suspend /
//                          resume (prowl-4: job-control stop/cont, I-26-gated)
//   /proc/<pid>/ns       — territory bind list
//
// A-4b (IDENTITY-DESIGN.md §9.8, invariant I-26): a write of "kill" /
// "killgrp" to ctl terminates the target Proc's thread-group via
// proc_group_terminate. Authority is the two-axis I-26 set, enforced at the
// WRITE site (devproc.perm_enforced stays false; the shared open chokepoint
// hard-rejects pre-devproc.open, so the CAP_KILL axis cannot live at open):
// the caller must be the target itself or its OWNER (same principal_id — ctl is
// 0600, so the owner always holds w; never two none Procs) OR hold CAP_HOSTOWNER
// OR CAP_KILL. Checked
// directly, NOT via perm_check, so CAP_DAC_OVERRIDE (the fs-rwx admin) is not
// a kill axis — fs-admin and process-kill stay orthogonal. Containment is
// namespace visibility (I-1). USER-REACHABILITY of /proc is a Utopia
// namespace seam (devproc is kernel-internal at v1.0); the mechanism +
// authority here are kernel-unit-tested.
//
// Single-file leaves like /proc/<pid>/mem (raw memory access) and
// /proc/<pid>/fd/ (handle table directory) are held to later sub-chunks
// when the syscall surface + 9P readdir lands.
//
// dc='p'; first directory-typed Dev. Walks dispatch by current qid
// kind + name; the qid encoding pins the pid in upper 32 bits and a
// 4-bit subkind in the low byte.
//
// At v1.0 the proc table is walked via proc_find_by_pid (added in
// proc.c for this chunk). Lookup is O(N) DFS through the kproc tree;
// acceptable while the live-Proc count is bounded.

#include <thylacine/burrow.h>   // V-4b-2: struct Burrow -- /proc/<pid>/maps backing type + file identity
#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/env.h>      // V-4b-6: env_render_environ -- /proc/<pid>/environ
#include <thylacine/errno.h>    // T_E_SRCH -- a step whose target died (DEBUG-FS-DESIGN 5.5)
#include <thylacine/exec.h>     // V-4b-2: EXEC_USER_STACK_BASE / EXEC_USER_VDSO_BASE -- maps role tags
#include <thylacine/memaccount.h>  // MM-1: /proc/<pid>/account
#include <thylacine/extinction.h>
#include <thylacine/joey.h>   // 8a-2c F2: boot_is_complete() -- gate hwverify to the boot window
#include <thylacine/notes.h>  // gcpark-b: NOTE_SIG_KILL -- EXITKILL records a kill
#include <thylacine/proc.h>
#include <thylacine/rendez.h>
#include <thylacine/path.h>     // V-4a-0: Proc.exe_path rendering
#include <thylacine/sched.h>  // prowl-3b: SCHED_BAND_* -- /proc/<pid>/sched band names
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>
#include <thylacine/territory.h>
#include <thylacine/thread.h>
#include <thylacine/types.h>
#include <thylacine/vma.h>      // V-4b-2: struct Vma -- the /proc/<pid>/maps walk

#include "../arch/arm64/timer.h"        // 8a-1b-beta: timer_now_ns -- the stop-wait poll deadline
#include "../arch/arm64/hwdebug.h"      // 8a-2a: the self-scoped EL0 hardware-breakpoint verify
#include "../arch/arm64/uaccess.h"      // 8a-2a: UACCESS_USER_VA_TOP -- the hwverify user-half VA bound
#include "../arch/arm64/mmu.h"          // 8a-1b-gamma: mmu_cross_proc_read/write -- /proc/<pid>/mem
#include "../arch/arm64/exception.h"    // 8a-1b-gamma-2: struct exception_context -- /proc/<pid>/regs
#include "../arch/arm64/halls.h"        // 8a-1b-gamma-3: halls_walk_kernel_frames/link_addr -- /proc/<pid>/kstack
#include "../arch/arm64/halls_symtab.h" // 8a-1b-gamma-3: halls_symbolize -- on-target kstack symbolization
#include "../arch/arm64/kaslr.h"        // 8a-1b-gamma-3: kaslr_get_offset -- kstack link-translation
#include "../mm/slub.h"                 // 8a-2b: kzalloc/kfree -- the lazy debug_hw table
#include <thylacine/devproc.h>
#include <thylacine/visibility.h>

// =============================================================================
// Qid path encoding.
// =============================================================================
//
// path = 0                         => root /proc directory (QTDIR).
// path = (pid << 32) | subkind     => per-pid object, subkind != 0.
// path = (tid << 32) | PQS_TID_FLAG | subkind, with qid.vers = pid
//                                  => per-thread object (DEBUG-FS-DESIGN 5h).
//
// Subkinds form a closed set; PROC_QSUB_RESERVED == 0 marks the root.

enum {
    PQS_RESERVED = 0,        // reserved (root path = 0; never appears as a subkind in a /pid/ qid)
    PQS_PID_DIR  = 1,        // /proc/<pid>/                 (QTDIR)
    PQS_STATUS   = 2,        // /proc/<pid>/status           (QTFILE)
    PQS_CMDLINE  = 3,        // /proc/<pid>/cmdline          (QTFILE)
    PQS_CTL      = 4,        // /proc/<pid>/ctl              (QTFILE)
    PQS_NS       = 5,        // /proc/<pid>/ns               (QTFILE)
    PQS_MEM      = 6,        // /proc/<pid>/mem              (QTFILE; 8a-1b-gamma-1, I-39)
    PQS_REGS     = 7,        // /proc/<pid>/regs             (QTFILE; 8a-1b-gamma-2, I-39)
    PQS_FPREGS   = 8,        // /proc/<pid>/fpregs           (QTFILE; 8a-1b-gamma-2, I-39)
    PQS_WAIT     = 9,        // /proc/<pid>/wait             (QTFILE; 8a-1b-gamma-3, I-39; RO, blocks until stopped)
    PQS_KREGS    = 10,       // /proc/<pid>/kregs            (QTFILE; 8a-1b-gamma-3, I-39; RO, kernel-side frame)
    PQS_KSTACK   = 11,       // /proc/<pid>/kstack           (QTFILE; 8a-1b-gamma-3, I-39; RO, symbolized kernel bt)
    PQS_SCHED    = 12,       // /proc/<pid>/sched            (QTFILE; prowl-3b; RO, OQ-4 owner-or-CAP_HOSTOWNER)
    // prowl-3b and VIVARIUM V-4a-0 were written on separate branches and both
    // took subkind 12; the merge kept SCHED at 12 (already landed in main) and
    // moved EXE to 13. Subkinds are kernel-internal qid encoding, not ABI.
    PQS_EXE      = 13,       // /proc/<pid>/exe              (QTFILE; VIVARIUM V-4a-0; RO, the executable's namespace name)
    PQS_CWD      = 14,       // /proc/<pid>/cwd              (QTFILE; VIVARIUM V-4b-1; RO, the Territory's cwd)
    PQS_MAPS     = 15,       // /proc/<pid>/maps             (QTFILE; VIVARIUM V-4b-2; RO, the VMA table)
    PQS_ENVIRON  = 16,       // /proc/<pid>/environ          (QTFILE; VIVARIUM V-4b-6; RO, owner-or-CAP_HOSTOWNER)
    PQS_IMPERIUM = 17,       // /proc/<pid>/imperium         (QTFILE; IM-2; RO, owner-or-CAP_HOSTOWNER: the legate scope + what flows)
    PQS_THREAD_DIR = 18,     // /proc/<pid>/thread/          (QTDIR; thread-model C7, DEBUG-FS-DESIGN 5h)
    PQS_TID_DIR  = 19,       // /proc/<pid>/thread/<tid>/    (QTDIR; per-thread, under PQS_TID_FLAG)
    PQS_ACCOUNT  = 20,       // /proc/<pid>/account          (QTFILE; MM-1; RO, owner-or-CAP_HOSTOWNER)
};

// Marks a per-thread path. Its qid.vers carries the pid, as Plan 9's devproc
// keeps it (PID(q) = q.vers): both ids run to 31 bits, so the path has no room
// for the pid beside the tid and the kind. A main thread's tid is its pid (one
// id space, ARCH 7.3.4), so without the flag /proc/<pid>/thread/<pid>/regs and
// /proc/<pid>/regs -- thread <pid>, and the focus -- would share a path.
#define PQS_TID_FLAG 0x80000000u

#define PROC_QID_ROOT_PATH  0ULL

static inline u64 proc_qid_make(int pid, u32 subkind) {
    return ((u64)(u32)pid << 32) | (u64)subkind;
}

static inline int proc_qid_pid(u64 path) {
    return (int)(u32)(path >> 32);
}

static inline u32 proc_qid_kind(u64 path) {
    return (u32)path & ~PQS_TID_FLAG;
}

static inline bool proc_qid_is_tid(u64 path) {
    return ((u32)path & PQS_TID_FLAG) != 0;
}

static inline u64 tid_qid_make(int tid, u32 subkind) {
    return ((u64)(u32)tid << 32) | PQS_TID_FLAG | (u64)subkind;
}

// The pid a qid names: the path's high half for a per-pid object, the version
// for a per-thread one.
static inline int devproc_qid_pid(const struct Qid *q) {
    return proc_qid_is_tid(q->path) ? (int)q->vers : proc_qid_pid(q->path);
}

// The tid a per-thread qid names, or -1 for a per-pid object, whose debug files
// report the focus, else main. Ids never go below 0, and 0 itself is kproc's.
static inline int devproc_qid_tid(const struct Qid *q) {
    return proc_qid_is_tid(q->path) ? (int)(u32)(q->path >> 32) : -1;
}

// =============================================================================
// Per-pid file table (used by walk + read dispatch).
// =============================================================================

struct proc_pid_file {
    const char *name;
    u32         kind;
};

static const struct proc_pid_file g_proc_pid_files[] = {
    { "status",  PQS_STATUS  },
    { "cmdline", PQS_CMDLINE },
    { "ctl",     PQS_CTL     },
    { "ns",      PQS_NS      },
    { "mem",     PQS_MEM     },
    { "regs",    PQS_REGS    },
    { "fpregs",  PQS_FPREGS  },
    { "wait",    PQS_WAIT    },
    { "kregs",   PQS_KREGS   },
    { "kstack",  PQS_KSTACK  },
    { "exe",     PQS_EXE     },
    { "cwd",     PQS_CWD     },
    { "maps",    PQS_MAPS    },
    { "sched",   PQS_SCHED   },
    { "environ", PQS_ENVIRON },
    { "imperium", PQS_IMPERIUM },
    { "account", PQS_ACCOUNT },
};

#define PROC_PID_FILE_COUNT \
    (sizeof(g_proc_pid_files) / sizeof(g_proc_pid_files[0]))

// The per-thread files (DEBUG-FS-DESIGN 5h): the Proc-level kinds of the same
// names, read for the named thread instead of the focus.
static const struct proc_pid_file g_proc_tid_files[] = {
    { "regs",   PQS_REGS   },
    { "fpregs", PQS_FPREGS },
    { "kregs",  PQS_KREGS  },
    { "kstack", PQS_KSTACK },
};

#define PROC_TID_FILE_COUNT \
    (sizeof(g_proc_tid_files) / sizeof(g_proc_tid_files[0]))

#define PROC_THREAD_DIR_NAME "thread"

// =============================================================================
// Tiny formatters (no libc; inline for the synthetic-text fields).
// =============================================================================

// Append unsigned decimal `v` to buf at offset *off; cap-checked. Returns
// the number of bytes appended (always positive on success; 0 if there's
// not enough room).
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

// Append signed decimal.
static size_t fmt_sdec(char *buf, size_t cap, size_t off, long v) {
    if (v < 0) {
        if (off + 1 > cap) return 0;
        buf[off] = '-';
        size_t r = fmt_udec(buf, cap, off + 1, (unsigned long)(-v));
        return r ? 1 + r : 0;
    }
    return fmt_udec(buf, cap, off, (unsigned long)v);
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

// Append "0x" + minimal-width lowercase hex (no leading zeros). Returns bytes
// appended, or 0 if there is no room (8a-1b-gamma-3: the /proc/<pid>/kstack
// symbolized backtrace).
static size_t fmt_hex(char *buf, size_t cap, size_t off, u64 v) {
    char tmp[18];   // "0x" + up to 16 hex digits
    tmp[0] = '0'; tmp[1] = 'x';
    int n = 2;
    if (v == 0) {
        tmp[n++] = '0';
    } else {
        char d[16];
        int m = 0;
        while (v && m < 16) { u64 x = v & 0xfu; d[m++] = (char)(x < 10u ? ('0' + x) : ('a' + (x - 10u))); v >>= 4; }
        while (m) tmp[n++] = d[--m];
    }
    if (off + (size_t)n > cap) return 0;
    for (int i = 0; i < n; i++) buf[off + i] = tmp[i];
    return (size_t)n;
}

// =============================================================================
// File-content generators. Each writes up to `cap` bytes; returns the
// number of bytes that would be produced for the WHOLE file (so the
// caller can compute the offset-aware copy).
// =============================================================================

// status: name + pid + state + threads + cpu_ns + ppid + principal/gid +
// pages/children + exit_status (if zombie). prowl-1 brought this to Plan 9
// parity (name + CPU time + parent + owner). PRECONDITION: called under
// g_proc_table_lock (via proc_for_each -> devproc_read_cb), which keeps p alive
// and p->parent stable; proc_cpu_ns takes p->threads_lock for its own walk.
// `caller` is the reading Proc (NULL is no one); cpu_ns is "-" unless it is
// p's owner or a hostowner.
static size_t format_status(const struct Proc *caller, struct Proc *p, char *buf, size_t cap) {
    size_t off = 0;
    size_t n;

    // prowl-1: name first (Plan 9 puts it first). "?" for an unstamped Proc.
    n = fmt_str(buf, cap, off, "name:    ");      if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, p->name[0] ? p->name : "?"); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "pid:     ");      if (!n && off < cap) return 0; off += n;
    n = fmt_sdec(buf, cap, off, p->pid);          if (!n && p->pid != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "state:   ");      if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, proc_state_word(p)); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    int tc = __atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE);  // #65 F6: lockless reader
    n = fmt_str(buf, cap, off, "threads: ");      if (!n) return 0; off += n;
    n = fmt_sdec(buf, cap, off, tc);              if (!n && tc != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;
    // The thread budget (ARCH 7.3.5). Not "tbudget:": readers match keys as
    // substrings, and "budget:" is the page budget's.
    u32 tbudget = __atomic_load_n(&p->thread_budget, __ATOMIC_ACQUIRE);
    n = fmt_str(buf, cap, off, "threadcap:");     if (!n) return 0; off += n;
    n = fmt_sdec(buf, cap, off, (int)tbudget);    if (!n && tbudget != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    // prowl-1: cumulative on-CPU time (ns; the reader diffs it for %CPU) + the
    // parent pid + the owning principal/gid. cpu_ns is the owner's or a
    // hostowner's (IMPERIUM-DESIGN 11.3 item 10: the trusted episode's authority
    // accrues it per key); anyone else reads "-".
    n = fmt_str(buf, cap, off, "cpu_ns:  ");      if (!n) return 0; off += n;
    if (devproc_owner_or_hostowner(caller, p)) {
        u64 cpu_ns = proc_cpu_ns(p);              // takes p->threads_lock
        n = fmt_udec(buf, cap, off, (unsigned long)cpu_ns); if (!n) return 0; off += n;
    } else {
        n = fmt_str(buf, cap, off, "-");          if (!n) return 0; off += n;
    }
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    int ppid = p->parent ? p->parent->pid : 0;
    n = fmt_str(buf, cap, off, "ppid:    ");      if (!n) return 0; off += n;
    n = fmt_sdec(buf, cap, off, ppid);            if (!n && ppid != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    n = fmt_str(buf, cap, off, "principal:"); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)p->principal_id); if (!n && p->principal_id != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, " gid:");          if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)p->primary_gid);  if (!n && p->primary_gid != 0) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");             if (!n) return 0; off += n;

    // #65 (I-32): the per-Proc resource-floor counters (the SEAM counters a
    // future aggregate quota reads). Atomic loads -- a cross-Proc reader holds
    // no per-Proc lock. page_count is the HOLDER count: the data pages this
    // address space maps (anon, and the Image cache's file pages), the pagemap
    // nodes and the page tables that map them; tables: and file: beside it let
    // a reader take the data view. child_count == live direct children.
    {
        u32 pages = p->as ? __atomic_load_n(&p->as->page_count, __ATOMIC_ACQUIRE) : 0u;
        u32 kids  = __atomic_load_n(&p->child_count, __ATOMIC_ACQUIRE);
        n = fmt_str(buf, cap, off, "pages:   ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)pages);   if (!n && pages != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        // B-1a' audit F1: how much of `pages` is page tables (charged since the
        // close, reclaimed as they empty), so a reader can tell the data view.
        u32 tables = p->as ? __atomic_load_n(&p->as->pgtable_pages, __ATOMIC_ACQUIRE) : 0u;
        n = fmt_str(buf, cap, off, "tables:  ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)tables);  if (!n && tables != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        // B-1a' audit F8: and how much is FILE pages (the Image cache's,
        // charged to this space per leaf it maps), the other non-data share.
        u32 files = p->as ? __atomic_load_n(&p->as->file_pages, __ATOMIC_ACQUIRE) : 0u;
        n = fmt_str(buf, cap, off, "file:    ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)files);   if (!n && files != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        n = fmt_str(buf, cap, off, "children:");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)kids);    if (!n && kids != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        // CL-5: the peak holder count (Linux VmHWM). Monotonic, so a read taken
        // any time after the peak reports it -- and a read of a ZOMBIE, whose
        // memory is gone, reports what its space came to, with no sampling race.
        // That is how a short-lived compiler's true footprint is measured.
        u32 peak  = p->as ? __atomic_load_n(&p->as->page_peak, __ATOMIC_ACQUIRE) : p->left_peak;
        n = fmt_str(buf, cap, off, "peak:    ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)peak);    if (!n && peak != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        // CL-5: the budget peak is measured AGAINST. Reported next to it because
        // "how close did this come to dying" is the question both answer, and
        // neither is interpretable alone.
        u32 budget = __atomic_load_n(&p->page_budget, __ATOMIC_ACQUIRE);
        n = fmt_str(buf, cap, off, "budget:  ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, (int)budget);  if (!n && budget != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
    }

    if (p->state == PROC_STATE_ZOMBIE) {
        n = fmt_str(buf, cap, off, "exit:    ");   if (!n) return 0; off += n;
        n = fmt_sdec(buf, cap, off, p->exit_status); if (!n && p->exit_status != 0) return 0; off += n;
        n = fmt_str(buf, cap, off, "\n");          if (!n) return 0; off += n;
        // A death by note: the signal the packed wait word reports. The exit
        // status alone (1) does not tell it from an exit(1).
        if (p->term_sig != 0) {
            n = fmt_str(buf, cap, off, "signal:  ");  if (!n) return 0; off += n;
            n = fmt_sdec(buf, cap, off, p->term_sig); if (!n) return 0; off += n;
            n = fmt_str(buf, cap, off, "\n");         if (!n) return 0; off += n;
        }
    }
    return off;
}

// prowl-3b: /proc/<pid>/sched -- the per-thread scheduler-introspection block
// (band / cpu / run_ns / nsched / parks / migrations / state). The OQ-4
// deep-internals view: the summary (%cpu / state / mem) stays all-visible via
// /ctl/procs + /proc/<pid>/status, but this per-thread internal detail is gated
// at the READ site to owner-or-CAP_HOSTOWNER (devproc_sched_authorized).
// PRECONDITION: called under g_proc_table_lock (via devproc_read_cb), which
// pins p; the p->threads walk holds p->threads_lock (every unlink from
// p->threads holds it, thread_free's and thread_reap_dead's -- ARCH 7.3.1).
static const char *sched_band_name(u32 band) {
    switch (band) {
    case SCHED_BAND_INTERACTIVE: return "INTR";
    case SCHED_BAND_NORMAL:      return "NORM";
    case SCHED_BAND_IDLE:        return "IDLE";
    default:                     return "?";
    }
}
static const char *thread_state_short(enum thread_state s) {
    switch (s) {
    case THREAD_RUNNING:  return "RUN";
    case THREAD_RUNNABLE: return "RDY";
    case THREAD_SLEEPING: return "SLP";
    case THREAD_EXITING:  return "EXIT";
    default:              return "?";
    }
}
static size_t format_sched(struct Proc *p, char *buf, size_t cap) {
    size_t off = 0, n;

    n = fmt_str(buf, cap, off, "name:    "); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, p->name[0] ? p->name : "?"); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\npid:     "); if (!n) return 0; off += n;
    n = fmt_sdec(buf, cap, off, p->pid); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\nthreads: "); if (!n) return 0; off += n;
    n = fmt_sdec(buf, cap, off,
                 __atomic_load_n(&p->thread_count, __ATOMIC_ACQUIRE)); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off,
                "\ntid band cpu run_ns nsched parks nmig state\n"); if (!n) return 0; off += n;

    // Per-thread rows, space-separated (the reader splits on whitespace). Bounded:
    // a row is written into a scratch offset `row` and only committed (off = row)
    // once the whole row + newline fit -- so a heavily-threaded Proc's tail is
    // cleanly truncated (like format_procs), never a partial row and never past
    // cap. EVERY per-thread field is read via a RELAXED __atomic load: the
    // counters against the switch-chokepoint writer (the run_ns pattern), and
    // state/band against the LOCK-FREE sched()-side writers (sched() /
    // sched_mark_interactive mutate a running peer's state/band without
    // g_proc_table_lock, so a plain read would be a C11 data race -- a benign
    // display-column read, but the atomic load documents it + is TSan-clean; the
    // sched_dump_runnable precedent; single-copy-atomic, never torn, a
    // mid-transition snapshot is acceptable for telemetry).
    irq_state_t ts = proc_threads_lock(p);
    for (struct Thread *t = p->threads; t; t = t->next_in_proc) {
        size_t row = off;
        u64 nsched = __atomic_load_n(&t->nsched, __ATOMIC_RELAXED);
        n = fmt_sdec(buf, cap, row, t->tid); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_str(buf, cap, row,
                    sched_band_name(__atomic_load_n(&t->band, __ATOMIC_RELAXED))); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        // cpu: "-" until dispatched (last_cpu is meaningful only once nsched > 0).
        if (nsched == 0) n = fmt_str(buf, cap, row, "-");
        else n = fmt_udec(buf, cap, row,
                          (unsigned long)__atomic_load_n(&t->last_cpu, __ATOMIC_RELAXED));
        if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_udec(buf, cap, row,
                     (unsigned long)__atomic_load_n(&t->run_ns, __ATOMIC_RELAXED)); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_udec(buf, cap, row, (unsigned long)nsched); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_udec(buf, cap, row,
                     (unsigned long)__atomic_load_n(&t->nsleeps, __ATOMIC_RELAXED)); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_udec(buf, cap, row,
                     (unsigned long)__atomic_load_n(&t->nmigrations, __ATOMIC_RELAXED)); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, " "); if (!n) break; row += n;
        n = fmt_str(buf, cap, row,
                    thread_state_short(__atomic_load_n(&t->state, __ATOMIC_RELAXED))); if (!n) break; row += n;
        n = fmt_str(buf, cap, row, "\n"); if (!n) break; row += n;
        off = row;   // commit the complete row
    }
    proc_threads_unlock(p, ts);
    return off;
}

// cmdline: argv[0]. v1.0 has no argv yet — emit the special-case names
// for kproc / joey / generic, mirroring the boot banner. Phase 5+ fills
// from p->argv when ELF loader populates it.
static size_t format_cmdline(struct Proc *p, char *buf, size_t cap) {
    const char *name;
    if (p == kproc())          name = "kproc";
    else                        name = "<unnamed>";
    size_t off = 0;
    size_t n = fmt_str(buf, cap, off, name); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");        if (!n) return 0; off += n;
    return off;
}

// cwd: the Territory's current working directory (VIVARIUM V-4b-1) -- the source
// the diorama re-presents as Linux's /proc/self/cwd. Like exe, BARE bytes: no NUL
// and no newline, because readlink("/proc/self/cwd") yields a bare path.
//
// A thin call into territory_getdot, which owns the dot_lock discipline (the
// lock stays in territory.c). The nested g_proc_table_lock -> dot_lock acquire
// is acyclic: dot_lock is a documented LEAF guarding only dot_path, and nothing
// held under it takes g_proc_table_lock. Unlike ns_lock, which the read renders
// outside the table lock, every dot_lock hold is bounded and never sleeps: a
// copy or a pointer swap, plus, in territory_clone, the SLUB allocation of the
// child's copy. Nesting it under the table lock costs a path's length and at
// most one slab allocation.
//
// NULL dot_path renders "/" (territory_getdot's own contract), so unlike exe this
// file is never empty for a live Proc. A NULL territory (a Proc torn down past
// its territory_unref) renders empty rather than faulting.
static size_t format_cwd(struct Proc *p, char *buf, size_t cap) {
    if (!p->territory) return 0;
    int n = territory_getdot(p->territory, buf, (u64)cap);
    if (n < 0) return 0;                 // buffer too small -> empty, never partial
    // territory_getdot NUL-terminates; the file is the bare path, so the total
    // EXCLUDES that terminator (it is already not counted in n).
    return (size_t)n;
}

// maps: the Proc's address-space table (VIVARIUM V-4b-2) -- the source the
// diorama re-presents as Linux's /proc/self/maps. Six fixed whitespace-separated
// columns, one line per VMA, after a header line:
//
//   start-end            perms off        type file      role
//   0x400000-0x452000    r-xp 0x0         file 0x3:0x412 -
//   0x7f800000-0x80000000 rw-p 0x0        anon -         stack
//
// Columns are FIXED (never omitted) -- an optional trailing column would make
// the line ambiguous to split. Absent values render "-".
//
//   perms  4 chars: r/w/x from vma->prot, then p|s. `s` iff VMA_FLAG_SHARED_IN
//          -- the backing Burrow is ANOTHER Proc's memory mapped cross-Proc
//          (a netd flow ring / a tapestryd weave) -- or the Burrow is
//          ANON_SHARED, the memory a fork shares: exactly Linux's MAP_SHARED
//          sense (writes propagate). A FILE Burrow is read-only and
//          shared by the Image cache, but writes cannot propagate through it,
//          so it is `p` -- matching Linux's MAP_PRIVATE file mapping.
//   type   the backing: anon | lazy | file | mmio | dma | code | hostmem |
//          shared | none. `none` is a
//          guard VMA (vma_alloc_guard is the only producer of a NULL burrow).
//   file   `<devno>:<qid.path>` for a FILE Burrow, else "-". These are the
//          cache-key SCALARS the Burrow sampled at create -- deliberately NOT
//          a chase through burrow->spoor->path: Spoor.path is mutable (a walk
//          calls spoor_path_extend / _transplant), and "nothing walks a pinned
//          exec Spoor today" is the latent-P1 trap, not a lifetime argument.
//          The scalars are immutable for the Burrow's whole life. This pair is
//          also Thylacine's own file identity -- the (dev, qid.path) that
//          t_stat exposes and sameFile compares (#100).
//   role   stack | vdso | guard | "-", derived from the exec.h layout
//          constants. Native-useful (a maps viewer wants it) and what the
//          diorama translates into Linux's [stack] / [vdso] tags -- so no
//          consumer has to hardcode the layout.
//
// Lock: the space's own lock (`as->lock`), taken by format_maps_in after the
// table walk -- devproc_read pins the space under g_proc_table_lock and renders
// under no other lock, interrupts on. The walk is bounded CPU under the leaf:
// no alloc, no block, no nested Burrow lock (every field read is a plain scalar
// on the Burrow, and the VMA's mapping ref keeps that Burrow alive for the
// whole walk).
//
// Truncation: the format_sched row-commit idiom -- a row is built at a scratch
// offset and committed only once it wholly fits, so an address space with more
// VMAs than the buffer holds truncates at a whole-line boundary rather than
// emitting a partial row. (Completeness for a very large address space is the
// same v1.x offset-aware multi-read that ns wants.)
//
// That truncation is ALSO what bounds the lock hold: the first field that does
// not fit breaks the loop, so the walk is bounded by the OUTPUT BUFFER (~30
// rows), not by the VMA count. A Proc sitting at PROC_VMA_MAX (65536 VMAs)
// therefore holds the space's lock for tens of rows, not 65536. Do not
// "fix" the truncation by continuing the walk past a full buffer without
// re-deriving that bound.
//
// Posture: 0444 and all-pids-visible for an UNSEALED Proc (devproc.perm_enforced
// == false, Plan 9), refused for a dump-SEALED one (devproc_kind_is_image). The
// ambient half is sound only while the layout is not a secret: every VA here is an
// exec.h constant, an ELF link address or a first-fit placement -- EXCEPT a code
// alias's. B-2b places every alias of a code region (writer, exec, sealed) at its
// own random address (jit_place_locked), so the writer's address is a secret, and
// a code row's addresses go only to a reader that may see them
// (devproc_maps_code_visible_locked: the target itself, or debug authority over it,
// I-39). Any other reader gets each code row with both addresses and the offset as
// 0x0 and the role "-" -- a function of its prot and share flag alone -- after every
// other row, ordered by that class and never by address: a zeroed row left in
// address order would still say which mappings its alias lies between, and which
// alias of a region is the lower. None of these are kernel VAs, so I-16 (the KASLR
// slide) is not engaged -- unlike /proc/<pid>/kstack, which had to gate its raw
// addresses for exactly that reason (8b-1d F1). A NEW source of randomness in a
// user layout must be weighed here in the same chunk: maps would leak it.
static const char *maps_type_name(const struct Vma *v) {
    if (!v->burrow) return "none";           // guard VMA -- no backing object
    switch (v->burrow->type) {
    case BURROW_TYPE_ANON:      return "anon";
    case BURROW_TYPE_ANON_LAZY: return "lazy";
    case BURROW_TYPE_FILE:      return "file";
    case BURROW_TYPE_MMIO:      return "mmio";
    case BURROW_TYPE_DMA:       return "dma";
    // CL-7k-audit F2: this is the fourth type switch the CODE type has to
    // reach, and the one place a human is TOLD what a mapping is. A code
    // region rendering as "?" reads as unknown-or-corrupt rather than as the
    // newest and most invariant-bearing type -- and /proc/<pid>/maps is
    // exactly where an operator would confirm "does this Proc hold a W/X
    // alias pair?". The perms column already distinguishes the two aliases
    // (rw-p vs r-xp).
    case BURROW_TYPE_CODE:      return "code";
    case BURROW_TYPE_HOSTMEM:   return "hostmem";
    case BURROW_TYPE_ANON_SHARED: return "shared";
    case BURROW_TYPE_WATERHOLE: return "waterhole";
    default:                    return "?";
    }
}

static const char *maps_role_name(const struct Vma *v) {
    if (!v->burrow)                                    return "guard";
    if (v->vaddr_start == EXEC_USER_STACK_BASE)        return "stack";
    if (v->vaddr_start == EXEC_USER_VDSO_BASE)         return "vdso";
    return "-";
}

// One row, committed to *off only once it wholly fits (the format_sched idiom).
// `file` is the FILE Burrow whose identity fills the file column, or NULL for "-".
static bool maps_put_row(char *buf, size_t cap, size_t *off, u64 start, u64 end,
                         const char *perms, u64 boff, const char *type,
                         const struct Burrow *file, const char *role) {
    size_t row = *off, n;
    n = fmt_hex(buf, cap, row, start);                    if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, "-");                      if (!n) return false; row += n;
    n = fmt_hex(buf, cap, row, end);                      if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, " ");                      if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, perms);                    if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, " ");                      if (!n) return false; row += n;
    n = fmt_hex(buf, cap, row, boff);                     if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, " ");                      if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, type);                     if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, " ");                      if (!n) return false; row += n;
    if (file) {
        n = fmt_hex(buf, cap, row, (u64)file->file_devno); if (!n) return false; row += n;
        n = fmt_str(buf, cap, row, ":");                   if (!n) return false; row += n;
        n = fmt_hex(buf, cap, row, file->file_qid_path);   if (!n) return false; row += n;
    } else {
        n = fmt_str(buf, cap, row, "-");                   if (!n) return false; row += n;
    }
    n = fmt_str(buf, cap, row, " ");                      if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, role);                     if (!n) return false; row += n;
    n = fmt_str(buf, cap, row, "\n");                     if (!n) return false; row += n;
    *off = row;
    return true;
}

static bool maps_is_code(const struct Vma *v) {
    return v->burrow && v->burrow->type == BURROW_TYPE_CODE;
}

// A row's permission class: r, w, x and the share flag as four bits, so the
// class names the perms column exactly and nothing else about the row. The
// share flag is Linux's 's': another space's memory mapped in here, a waterhole, or
// shared anonymous memory, which a fork's other side sees written.
enum { MAPS_CLASSES = 16 };
static u32 maps_class(const struct Vma *v) {
    bool shared = (v->flags & VMA_FLAG_SHARED_IN) ||
                  (v->burrow && v->burrow->type == BURROW_TYPE_ANON_SHARED);
    return ((v->prot & VMA_PROT_READ)  ? 1u : 0u) |
           ((v->prot & VMA_PROT_WRITE) ? 2u : 0u) |
           ((v->prot & VMA_PROT_EXEC)  ? 4u : 0u) |
           (shared ? 8u : 0u);
}

static void maps_class_perms(u32 cls, char perms[5]) {
    perms[0] = (cls & 1u) ? 'r' : '-';
    perms[1] = (cls & 2u) ? 'w' : '-';
    perms[2] = (cls & 4u) ? 'x' : '-';
    perms[3] = (cls & 8u) ? 's' : 'p';
    perms[4] = '\0';
}

static bool maps_put_vma(const struct Vma *v, char *buf, size_t cap, size_t *off) {
    char perms[5];
    maps_class_perms(maps_class(v), perms);
    const struct Burrow *file =
        (v->burrow && v->burrow->type == BURROW_TYPE_FILE) ? v->burrow : NULL;
    return maps_put_row(buf, cap, off, v->vaddr_start, v->vaddr_end, perms,
                        v->burrow_offset, maps_type_name(v), file, maps_role_name(v));
}

// A code row as a reader without the right to its addresses sees it.
static bool maps_put_redacted(u32 cls, char *buf, size_t cap, size_t *off) {
    char perms[5];
    maps_class_perms(cls, perms);
    return maps_put_row(buf, cap, off, 0, 0, perms, 0, "code", NULL, "-");
}

// `show_code` false withholds the code rows from the walk and prints them,
// redacted, after it (the posture note above). They are printed only when the
// walk reached the end of the list: a truncated listing stops at some address,
// and printing the code rows found below it would say which aliases lie below
// that address. A withheld row takes no buffer, so the walk counts it against a
// budget of as many redacted rows as the buffer holds, which keeps the lock hold
// bounded by the buffer (twice over) as above. Spending the budget stops the
// walk, and that stop is the one place the aliases' positions can still show:
// it takes more code aliases below the last row printed than the buffer holds
// rows, and an address space that holds that many prints no code rows at all.
static size_t format_maps_in(struct AddrSpace *as, bool show_code, char *buf, size_t cap) {
    size_t off = 0, n;
    n = fmt_str(buf, cap, off, "start-end perms off type file role\n");
    if (!n) return 0;
    off += n;
    const size_t head = off;

    // LINEAGE L-1: a kernel-only Proc (kproc, which the /proc walk reaches) has
    // no address space and so no mappings -- the header alone, which is exactly
    // what an empty VMA list produced before the extraction.
    if (!as) return off;

    // Every redacted row has the same length; take it from the formatter itself.
    // Asked of every read, whoever reads, so a row that outgrew the probe would
    // otherwise empty every listing quietly.
    char probe[64];
    size_t rlen = 0;
    if (!maps_put_redacted(0, probe, sizeof probe, &rlen))
        extinction("format_maps: a redacted row outgrew its probe");
    const size_t budget = (cap - head) / rlen;

    u32    withheld[MAPS_CLASSES];
    size_t nwithheld = 0;
    bool   complete  = true;
    for (u32 c = 0; c < MAPS_CLASSES; c++) withheld[c] = 0;

    // No interrupt mask: this runs after the table walk, under no other lock,
    // and no handler takes a space's lock, so a long holder (a fork's clone)
    // costs this CPU its wait, never its tick.
    spin_lock(&as->lock);
    for (struct Vma *v = as->vmas; v; v = v->next) {
        // The house SLUB-clobber defense every vma.c list walker runs
        // (vma_lookup / vma_insert / vma_remove_in / vma_find_gap). Not optional
        // here just because this is a diagnostic read: a freed entry's
        // `burrow` is a dangling pointer, and dereferencing it below would
        // copy freed slab bytes into a file EL0 reads -- an I-13 leak. Loud is
        // the correct failure for a corrupted list.
        if (v->magic != VMA_MAGIC) extinction("format_maps: corrupted VMA list entry");
        if (!show_code && maps_is_code(v)) {
            if (nwithheld == budget) { complete = false; break; }
            withheld[maps_class(v)]++;
            nwithheld++;
            continue;
        }
        if (!maps_put_vma(v, buf, cap, &off)) { complete = false; break; }
    }
    spin_unlock(&as->lock);

    if (nwithheld == 0 || !complete) return off;
    // Room for the withheld rows comes from dropping whole rows off the end.
    // nwithheld <= budget, so dropping every walked row always makes enough;
    // running out of rows means the budget no longer bounds the walk.
    while (off + nwithheld * rlen > cap) {
        if (off == head) extinction("format_maps: withheld rows exceed the budget");
        size_t i = off - 1;                 // buf[off - 1] is the last row's '\n'
        while (i > head && buf[i - 1] != '\n') i--;
        off = i;
    }
    for (u32 c = 0; c < MAPS_CLASSES; c++)
        for (u32 k = 0; k < withheld[c]; k++)
            if (!maps_put_redacted(c, buf, cap, &off)) return off;
    return off;
}

// exe: the namespace name of the running executable (VIVARIUM V-4a-0) -- the
// source the diorama re-presents as Linux's /proc/self/exe. NOT NUL- or
// newline-terminated: a path is a byte string and Linux's readlink("/proc/self/
// exe") yields the bare path, so a trailing newline here would land inside every
// consumer's buffer. Empty (0 bytes) when the Proc has no recorded name -- kproc
// and the blob-loaded init bin/joey, or a #66 Path alloc failure (I-33 fail-soft).
//
// Runs under g_proc_table_lock (proc_for_each), which keeps `p` alive; the Path
// itself is immutable + ref-held for p's whole life, so the string is stable for
// the copy.
//
// Posture: all-pids-visible for an UNSEALED Proc (devproc.perm_enforced == false,
// Plan 9), refused for a dump-SEALED one -- the path of the image a Proc runs is
// something it HOLDS (devproc_kind_is_image). Visibility, not authority (the #57a
// line); the I-26 two-axis gate on ctl writes is untouched.
static size_t format_exe(struct Proc *p, char *buf, size_t cap) {
    const struct Path *path = p->exe_path;
    if (!path) return 0;
    // Return the CLAMPED length, like every sibling generator (each fmt_* is
    // cap-checked, so format_status/ns also return only what they produced).
    // Load-bearing, not stylistic: devproc_read trusts this as the total and
    // copies content[off .. off+n) out of its DEVPROC_READ_BUF stack buffer,
    // so a length past the bytes written would copy adjacent kernel stack to
    // EL0 -- an OOB read and an I-13 leak. Today the buffer (2 KiB) outgrows
    // any Path (SYS_OPEN_PATH_MAX, 1 KiB), so the clamp is the defence for the
    // day either bound moves: a longer path reads as truncated (honest).
    size_t n = (size_t)path->len;
    if (n > cap) n = cap;
    for (size_t i = 0; i < n; i++) buf[i] = path->s[i];
    return n;
}

// 8a-2a: the /proc/<pid>/ctl READ. ctl is write-only (empty read) EXCEPT the
// self-scoped hardware-breakpoint verify result: if the READER is the Proc that
// armed a verify (a self-read of its own ctl -- current_thread()->proc == p),
// report "hwverify fired=<0|1> elr=0x..\n" so usr/hwbp-verify learns whether its
// EL0 breakpoint delivered EC 0x30. Any other reader (a cross-Proc ctl read)
// gets the empty write-only read -- no cross-Proc leak of the verify result.
static size_t format_ctl_read(struct Proc *p, char *buf, size_t cap) {
    struct Thread *t = current_thread();
    if (!t || t->proc != p) return 0;          // only the arming Proc reads its own result
    bool fired = false;
    u64  elr   = 0;
    if (!hwdebug_verify_result(p->pid, &fired, &elr)) return 0;   // no verify armed by p -> empty
    size_t off = 0, r;
    r = fmt_str(buf, cap, off, "hwverify fired="); if (!r) return 0; off += r;
    r = fmt_udec(buf, cap, off, fired ? 1UL : 0UL); if (!r) return 0; off += r;
    r = fmt_str(buf, cap, off, " elr=");           if (!r) return 0; off += r;
    r = fmt_hex(buf, cap, off, elr);               if (!r) return 0; off += r;
    r = fmt_str(buf, cap, off, "\n");              if (!r) return 0; off += r;
    return off;
}

// =============================================================================
// Decimal pid parser (devproc walk's "<pid>" name component).
// =============================================================================
//
// Returns true on a clean parse; rejects: empty string, leading '-' (no
// negative pids), non-digit chars, overflow past 31 bits.

static bool parse_decimal(const char *s, int *out) {
    if (!s || !*s) return false;
    // Reject a LEADING ZERO on a multi-digit name (VIVARIUM V-4b-5), which is
    // Linux's own rule in fs/proc/base.c::name_to_int ("if (len > 1 && *name ==
    // '0') goto out"). Without it one Proc answers to unboundedly many names --
    // /proc/7, /proc/07, /proc/00000007 all walk to pid 7 -- so the pid -> name
    // map stops being injective. Three things then go wrong at once: readdir
    // lists a name that is not the only name (any dedup keyed on the path is
    // wrong), the VIVARIUM diorama and native /proc DISAGREE about whether a
    // path exists (the diorama's parse_pid already rejects these, so the two
    // /proc renderings of one system diverge -- and coherence between them is
    // the whole point of section 6.2), and a cache keyed by path holds N
    // entries for one Proc. "0" itself stays legal: kproc is pid 0.
    if (s[0] == '0' && s[1] != '\0') return false;
    unsigned long v = 0;
    for (const char *p = s; *p; p++) {
        if (*p < '0' || *p > '9') return false;
        v = v * 10 + (unsigned long)(*p - '0');
        if (v > 0x7fffffffUL) return false;
    }
    *out = (int)v;
    return true;
}

// =============================================================================
// Walk: one step from current qid following name.
// =============================================================================
//
// Returns true on success (filling *out_qid); false on miss. Special
// names: ".." goes up.

static bool devproc_name_eq(const char *a, const char *b) {
    int j = 0;
    while (a[j] && b[j] && a[j] == b[j]) j++;
    return a[j] == 0 && b[j] == 0;
}

static bool devproc_debug_authorized_locked(const struct Proc *caller,
                                            const struct Proc *target);
static struct Thread *devproc_tid_thread_locked(struct Proc *target, int tid);

// Who may list /proc/<pid>/thread/ and walk to a tid (DEBUG-FS-DESIGN 5h): the
// target's owner or a CAP_HOSTOWNER holder (OQ-4, the gate on sched, which
// already discloses every tid), or a caller debug-authorized for it (I-39). The
// walk is gated with the listing: the tid set is what the gate protects, and a
// walk that answered for any tid would give it away one probe at a time. The
// caller holds g_proc_table_lock, as both predicates require.
static bool devproc_threads_visible_locked(const struct Proc *caller,
                                           const struct Proc *target) {
    return devproc_owner_or_hostowner(caller, target) ||
           devproc_debug_authorized_locked(caller, target);
}

struct devproc_tidwalk_ctx {
    int          pid;
    int          tid;
    struct Proc *caller;
    bool         found;
};

static int devproc_tidwalk_cb(struct Proc *target, void *arg) {
    struct devproc_tidwalk_ctx *w = (struct devproc_tidwalk_ctx *)arg;
    if (target->pid != w->pid) return 0;
    if (devproc_threads_visible_locked(w->caller, target)) {
        irq_state_t ts = proc_threads_lock(target);
        w->found = devproc_tid_thread_locked(target, w->tid) != NULL;
        proc_threads_unlock(target, ts);
    }
    return 1;
}

static bool walk_one(const struct Qid *cur, const char *name,
                     struct Qid *out_qid) {
    out_qid->path = 0;
    out_qid->vers = 0;
    out_qid->type = 0;
    out_qid->pad[0] = out_qid->pad[1] = out_qid->pad[2] = 0;

    u64  cur_path = cur->path;
    u32  cur_kind = proc_qid_kind(cur_path);
    bool cur_tid  = proc_qid_is_tid(cur_path);

    // ".." — go up one level: a file to its directory, a directory to the one
    // that lists it, the root to itself (the dev's root is the apex).
    if (name[0] == '.' && name[1] == '.' && name[2] == '\0') {
        out_qid->type = QTDIR;
        if (cur_tid) {
            int pid = devproc_qid_pid(cur);
            if (cur_kind == PQS_TID_DIR) {
                out_qid->path = proc_qid_make(pid, PQS_THREAD_DIR);
            } else {
                out_qid->path = tid_qid_make(devproc_qid_tid(cur), PQS_TID_DIR);
                out_qid->vers = (u32)pid;
            }
            return true;
        }
        if (cur_path == PROC_QID_ROOT_PATH || cur_kind == PQS_PID_DIR) {
            out_qid->path = PROC_QID_ROOT_PATH;
            return true;
        }
        out_qid->path = proc_qid_make(proc_qid_pid(cur_path), PQS_PID_DIR);
        return true;
    }

    // From root: name should be a decimal pid.
    if (cur_path == PROC_QID_ROOT_PATH) {
        int pid;
        if (!parse_decimal(name, &pid)) return false;
        struct Proc *p = proc_find_by_pid(pid);
        if (!p) return false;
        out_qid->path = proc_qid_make(pid, PQS_PID_DIR);
        out_qid->type = QTDIR;
        return true;
    }

    // From /proc/<pid>/thread/<tid>/: one of the per-thread files.
    if (cur_tid) {
        if (cur_kind != PQS_TID_DIR) return false;
        for (size_t i = 0; i < PROC_TID_FILE_COUNT; i++) {
            if (devproc_name_eq(g_proc_tid_files[i].name, name)) {
                out_qid->path = tid_qid_make(devproc_qid_tid(cur), g_proc_tid_files[i].kind);
                out_qid->vers = cur->vers;
                out_qid->type = QTFILE;
                return true;
            }
        }
        return false;
    }

    // From /proc/<pid>/thread/: a decimal tid, gated, of a live thread.
    if (cur_kind == PQS_THREAD_DIR) {
        struct devproc_tidwalk_ctx w = { .pid = proc_qid_pid(cur_path), .found = false };
        if (!parse_decimal(name, &w.tid)) return false;
        struct Thread *self = current_thread();
        w.caller = self ? self->proc : NULL;
        proc_for_each(devproc_tidwalk_cb, &w);
        if (!w.found) return false;
        out_qid->path = tid_qid_make(w.tid, PQS_TID_DIR);
        out_qid->vers = (u32)w.pid;
        out_qid->type = QTDIR;
        return true;
    }

    // From /proc/<pid>/: name should be one of the known files, or thread/.
    if (cur_kind == PQS_PID_DIR) {
        int pid = proc_qid_pid(cur_path);
        if (devproc_name_eq(PROC_THREAD_DIR_NAME, name)) {
            out_qid->path = proc_qid_make(pid, PQS_THREAD_DIR);
            out_qid->type = QTDIR;
            return true;
        }
        for (size_t i = 0; i < PROC_PID_FILE_COUNT; i++) {
            if (devproc_name_eq(g_proc_pid_files[i].name, name)) {
                out_qid->path = proc_qid_make(pid, g_proc_pid_files[i].kind);
                out_qid->type = QTFILE;
                return true;
            }
        }
        return false;
    }

    // From a file qid: walking has no meaning. Plan 9 returns no progress.
    return false;
}

// =============================================================================
// Vtable.
// =============================================================================

static void devproc_reset(void)    { /* no-op */ }
static void devproc_init(void)     { /* no-op */ }
static void devproc_shutdown(void) { /* no-op */ }

static struct Spoor *devproc_attach(const char *spec) {
    (void)spec;
    return dev_simple_attach(&devproc, QTDIR);
    // dev_simple_attach sets qid.path = 0 (= PROC_QID_ROOT_PATH).
}

// Walk: support multi-step. Allocates a Walkqid sized for nname slots;
// walks each step via walk_one until first miss. Returns NULL only on
// allocation failure or invalid args; partial walks (nqid < nname)
// are returned with the partial Walkqid and the caller decides what
// to do.
//
// Reuse-nc contract (stalk / sys_walk_open_handler + clone_walk_zero's
// mount-cross): a non-NULL nc is the caller's pre-clone and MUST be returned as
// wq->spoor -- a 0-element walk then returns nc unchanged with nqid == 0, the
// shape clone_walk_zero needs to cross the /proc mount (#57). nc == NULL is the
// legacy direct-call shape (the kernel-internal devproc tests). Same dual mode
// devramfs_walk adopted at 16b-gamma; without it a mounted devproc is
// unreachable through stalk (wq->spoor != nc -> reject).
static struct Walkqid *devproc_walk(struct Spoor *c, struct Spoor *nc,
                                    const char **name, int nname) {
    if (!c) return NULL;
    if (nname < 0) return NULL;

    struct Walkqid *wq = walkqid_alloc(nname);
    if (!wq) return NULL;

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

    int n = 0;
    for (int i = 0; i < nname; i++) {
        struct Qid next;
        if (!walk_one(&cur->qid, name[i], &next)) {
            break;        // miss; stop and return what we have
        }
        cur->qid = next;
        wq->qid[n++] = next;
    }

    wq->spoor = cur;
    wq->nqid  = n;
    return wq;
}

static int devproc_stat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;        // 9P stat encoding lands when the syscall surface needs it
}

// Per-subkind mode (A-4b). ctl is 0600 (owner rw — the kill-authority gate);
// the info files are 0444 (world-readable, Plan 9 /proc convention); the pid
// dir is 0555.
//
// The FILE-TYPE bits are part of the mode, not decoration (VIVARIUM V-4b-5).
// POSIX splits st_mode into a type field (S_IFMT) and permissions, and S_ISDIR
// / S_ISREG read the type field ALONE -- so a bare 0555 says "a thing with rx
// for everyone" and leaves the type as 0, which is no type at all. Every caller
// that classifies before it descends (find, ftw/nftw, du, a shell glob, Go's
// os.FileInfo.IsDir, and the readdir-then-stat loop any /proc walker is built
// from) then reads a pid directory as NOT-a-directory and stops. The qid_type
// below already carried the distinction for Thylacine-native callers; this
// carries it for POSIX ones, out of the same switch so the two cannot drift.
static u32 devproc_mode_for_kind(u32 kind) {
    switch (kind) {
    case PQS_CTL:     return T_S_IFREG | 0600u;
    case PQS_MEM:     return T_S_IFREG | 0600u;   // 8a-1b-gamma-1: owner-private (I-39-gated at the RW site)
    case PQS_REGS:    return T_S_IFREG | 0600u;   // 8a-1b-gamma-2: owner-private (I-39-gated at the RW site)
    case PQS_FPREGS:  return T_S_IFREG | 0600u;
    case PQS_WAIT:    return T_S_IFREG | 0400u;   // 8a-1b-gamma-3: RO notification (I-39-gated at the read site)
    case PQS_KREGS:   return T_S_IFREG | 0400u;   // 8a-1b-gamma-3: RO kernel frame (I-39-gated at the read site)
    case PQS_KSTACK:  return T_S_IFREG | 0400u;   // 8a-1b-gamma-3: RO symbolized bt (I-39-gated at the read site)
    case PQS_SCHED:   return T_S_IFREG | 0400u;   // prowl-3b: RO deep internals (OQ-4-gated at the read site)
    // IM-2: who is elevated, by what scope, and what flows is a disclosure
    // about ANOTHER user's authority -- the sched/environ posture (0400 + the
    // owner-or-CAP_HOSTOWNER gate at the read site), not status's 0444.
    case PQS_IMPERIUM: return T_S_IFREG | 0400u;
    // What a session holds is another user's business, the sched posture. Text for the
    // shell and diagnostics: SHARED-MEMORY-ACCOUNTING section 13 forbids parsing it to
    // decide policy.
    case PQS_ACCOUNT: return T_S_IFREG | 0400u;
    // V-4b-6: 0400 -- Linux's own mode for environ, and for Linux's own reason.
    // Environment variables are where secrets live by universal convention
    // (tokens, passwords, keys), and unlike exe/cwd/ns/maps nothing AMBIENT
    // discloses another Proc's environment: /env resolves the caller's own, and
    // an open /env/NAME acts on its opener's only because the opener passed the
    // handle on. This file is therefore a genuinely NEW
    // cross-Proc disclosure, which is why it carries a real gate at the read site
    // (devproc_owner_or_hostowner) rather than inheriting the 0444 all-pids-
    // visible posture its info-file siblings share.
    case PQS_ENVIRON: return T_S_IFREG | 0400u;
    case PQS_STATUS:
    case PQS_CMDLINE:
    case PQS_NS:
    case PQS_EXE:
    case PQS_CWD:
    case PQS_MAPS:    return T_S_IFREG | 0444u;   // V-4a-0 / V-4b-1 / V-4b-2: info files, ns's posture
    case PQS_PID_DIR:
    case PQS_THREAD_DIR:
    case PQS_TID_DIR: return T_S_IFDIR | 0555u;
    default:          return 0u;                  // no type, no perms -- see stat_native
    }
}

// stat_native — Thylacine fstat surface (A-4b). Reports the TARGET Proc's
// identity as the per-pid object's owner (uid/gid) with the per-subkind mode.
// devproc.perm_enforced stays false, so the open chokepoint does NOT consult
// this; it serves SYS_FSTAT introspection + documents the ownership model the
// ctl kill-authority (devproc_kill_authorized) enforces directly. Root (the
// dev apex) has no single owner -> -1.
//
// #57a F2: the owner snapshot runs INSIDE a proc_for_each callback (under
// g_proc_table_lock, the kill-path shape), so the target Proc cannot be
// unlinked + freed between the find and the field reads (proc_unlink_child
// requires the lock). Pre-#57a devproc was unmounted -> reachable only
// single-threaded; the mount + SYS_FSTAT on /proc/<pid> make this cross-Proc +
// concurrently-reapable, so the old "no concurrent reap" claim was FALSE for
// the cross-Proc case the mount enables (the bare-pointer-after-unlock deref
// was a UAF). A non-zero callback return early-stops at the matched pid.
struct devproc_stat_ctx {
    int  pid;
    int  tid;        // a per-thread object's thread, which must still be live; -1 = none
    bool found;
    u32  uid;
    u32  gid;
};
static int devproc_stat_cb(struct Proc *p, void *arg) {
    struct devproc_stat_ctx *s = (struct devproc_stat_ctx *)arg;
    if (p->pid != s->pid) return 0;          // continue
    if (s->tid >= 0) {
        irq_state_t ts = proc_threads_lock(p);
        bool live = devproc_tid_thread_locked(p, s->tid) != NULL;
        proc_threads_unlock(p, ts);
        if (!live) return 1;                  // the named thread has gone
    }
    s->found = true;
    s->uid   = p->principal_id;
    s->gid   = p->primary_gid;
    return 1;                                 // matched -> stop
}
static int devproc_stat_native(struct Spoor *c, struct t_stat *out) {
    if (!c || !out)                  return -1;
    u64 path = c->qid.path;
    if (path == PROC_QID_ROOT_PATH) {
        // The /proc apex. It has no per-Proc owner -- but "no owner" and "stat
        // fails" are different statements, and answering -1 made the second
        // one. spoor_stat_native's failure surfaces as EIO, so stat("/proc")
        // failed, and with it realpath() on EVERY path under /proc, since
        // musl's resolver walks each prefix (V-4b-4). The apex is a real
        // directory; answer as one, the way devdev's DEV_KIND_ROOT and the
        // devramfs synth dirs answer for theirs -- SYSTEM-owned and
        // world-searchable, the X bit being what lets the resolver traverse
        // onto the mount point and cross. Not an authority: devproc's
        // perm_enforced is false, so no gate consults this mode (the ctl
        // kill-authority is devproc_kill_authorized's, checked at the write).
        u8 *rz = (u8 *)out;
        for (size_t i = 0; i < sizeof(*out); i++) rz[i] = 0;
        out->uid      = PRINCIPAL_SYSTEM;
        out->gid      = GID_SYSTEM;
        out->mode     = T_S_IFDIR | 0555u;      // same shape as PQS_PID_DIR
        out->nlink    = 1;
        out->blksize  = 4096;
        out->qid_path = path;
        out->qid_type = QTDIR;
        return 0;
    }
    u32 kind = proc_qid_kind(path);
    int pid  = devproc_qid_pid(&c->qid);

    u32 mode = devproc_mode_for_kind(kind);
    // A qid whose subkind this Dev cannot classify is not a typeless file; it
    // is a Spoor we have no business describing. Walk produces only the known
    // kinds, so this is unreachable -- but reporting mode 0 (S_IFMT == 0, no
    // type at all) would hand a POSIX caller a stat it cannot classify, which
    // is exactly the failure the type bits above exist to prevent.
    if (mode == 0)                   return -1;

    struct devproc_stat_ctx s = { .pid = pid, .tid = devproc_qid_tid(&c->qid),
                                  .found = false, .uid = 0, .gid = 0 };
    proc_for_each(devproc_stat_cb, &s);           // snapshot the owner under the lock
    if (!s.found)                    return -1;   // gone since walk

    u8 *z = (u8 *)out;
    for (size_t i = 0; i < sizeof(*out); i++) z[i] = 0;
    out->uid      = s.uid;
    out->gid      = s.gid;
    out->mode     = mode;
    out->nlink    = 1;
    out->blksize  = 4096;
    out->qid_path = path;
    out->qid_type = (kind == PQS_PID_DIR || kind == PQS_THREAD_DIR ||
                     kind == PQS_TID_DIR) ? QTDIR : QTFILE;
    return 0;
}

static struct Spoor *devproc_open(struct Spoor *c, int omode) {
    return dev_simple_open(c, omode);
}

static struct Spoor *devproc_create(struct Spoor *c, const char *name, int omode, u32 perm, u32 gid) {
    (void)c; (void)name; (void)omode; (void)perm; (void)gid;
    // /proc is a synthetic FS — create returns NULL (SYS_WALK_CREATE -> -1).
    return NULL;
}

// The ctl-fd close hook's release walk (8a-1b; identity-matched across ALL
// Procs). A closing debug-owner ctl Spoor releases exactly the target it owns —
// matching by pointer identity is correct under pid reuse (a reused pid with a
// different debug_owner is untouched) and is a no-op if the target was already
// reaped (debug_owner never matches). Runs OUTSIDE g_proc_table_lock (see
// devproc_close). The attach/detach walk (devproc_debug_walk_cb) lives with the
// ctl-verb machinery below.
struct devproc_debug_release_ctx { struct Spoor *ctl; bool found; };
static int devproc_debug_release_cb(struct Proc *p, void *arg) {
    struct devproc_debug_release_ctx *r = (struct devproc_debug_release_ctx *)arg;
    if (p->debug_owner != r->ctl) return 0;        // keep walking
    bool exitkill = p->debug_exitkill;              // 5d: was this a debugger-LAUNCHED target?
    p->debug_owner = NULL;                          // release
    p->debug_exitkill = false;                      // the mark dies with the slot
    hwdebug_bp_clear_all(p->debug_hw);              // 8a-2b-1: a dead debugger's breakpoints are disarmed (else the orphaned target re-traps forever)
    hwdebug_wp_clear_all(p->debug_hw);              // 8a-2b-3: likewise its watchpoints (else the orphaned target re-traps on the watched access forever)
    irq_state_t ts = proc_threads_lock(p);
    proc_debug_cancel_steps_locked(p);              // and its pending step (else the next attacher gets a stop it never asked for)
    proc_threads_unlock(p, ts);
    if (exitkill && p->state == PROC_STATE_ALIVE) {
        // 5d EXITKILL (I-39 die-with-launcher; DEBUG-FS §5d): a debugger-LAUNCHED
        // target dies with its launcher -- the Plan 9 NoStrand-resume would orphan it
        // to init to run forever. proc_group_terminate's #811 death cascade wakes the
        // debug-parked threads (by rendez_blocked_on, NOT debug_stop_req); each hits
        // the EL0-return die-check (death wins over the stop) + terminates; the last
        // out ZOMBIEs and init reaps. Safe under g_proc_table_lock (the
        // devproc_kill_walk_cb idiom: torpor / rendez / cs locks only). A dying /
        // ZOMBIE target (not ALIVE) falls to proc_debug_resume, itself magic-guarded +
        // dying-safe.
        //
        // TRIGGER (audit F1): this fires on a ctl-fd close WITHOUT a prior explicit
        // `detach` verb -- the release-cb runs on the TARGET and cannot observe the
        // debugger's liveness, so the real trigger is "the debugger let go of a marked
        // launched child without detach-and-resume", NOT strictly debugger DEATH. The
        // load-bearing case IS death (the #68 close-at-exit -- the leak scenario); a
        // LIVE debugger's bare SYS_CLOSE of the ctl fd on a marked ALIVE target also
        // terminates it, which is correct for an ephemeral launched child + within the
        // debugger's slot authority (it can already kill it). An explicit `detach`
        // clears the mark first (devproc_debug_walk_cb), so a launched target survives
        // ONLY via detach. debug_stop.tla models the death case (~dbg_live); the
        // live-bare-close is the same-outcome, unexercised edge (see the spec note).
        proc_group_terminate(p, NOTE_SIG_KILL, "debugger exited");
        // StopImpliesOwned (debug_stop.tla; self-audit SA-1): clear the stop flag +
        // focus so they do not outlive the now-NULL owner (the spec's exitkill
        // ReleaseSlot sets sflag'=FALSE). Ordered AFTER the terminate, which is what
        // keeps it from opening a resume window: a parked thread wakes on the
        // terminate's cascade and dies at its loop top, and a thread mid-iteration
        // that reads this clear sees the terminate at el0_stop_park's re-check after
        // its wake condition (RELEASE here and in the CAS, ACQUIRE there). Matches
        // proc_debug_resume's clears minus the wake, which the cascade already did.
        __atomic_store_n(&p->debug_stop_req, 0u, __ATOMIC_RELEASE);
        ts = proc_threads_lock(p);                  // the focus is threads_lock state
        __atomic_store_n(&p->debug_focus_thread, NULL, __ATOMIC_RELEASE);
        proc_threads_unlock(p, ts);
    } else {
        proc_debug_resume(p);                       // 8a-1b-beta: a dead/detached debugger provably resumes an ATTACHED (or already-dying) quarry (ReleaseSlot -> NoStrand)
    }
    r->found = true;
    return 1;                                        // matched -> stop
}

static int devproc_close(struct Spoor *c) {
    // 8a-1b (I-39, DEBUG-FS §7.2): the handle-lifetime-tied stop ownership. If
    // this ctl Spoor holds a debug attach slot (CDEBUGOWNER), releasing the fd —
    // by explicit close, or by debugger death closing its handles at exit
    // (#68/#926) — releases the slot (and, from 8a-1b-beta, resumes the target),
    // so a dead/detached debugger provably never strands its quarry. CDEBUGOWNER
    // gates the walk so a plain kill-user ctl close skips it. Runs OUTSIDE
    // g_proc_table_lock: this hook is reached from handle_release_obj (SYS_CLOSE)
    // and the #68 last-thread-out close, both with g_proc_table_lock DROPPED, so
    // proc_for_each may take it (no recursion).
    if (c && (spoor_flag_get(c) & CDEBUGOWNER)) {   // flag RMW'd cross-domain -- atomic read
        struct devproc_debug_release_ctx r = { .ctl = c, .found = false };
        proc_for_each(devproc_debug_release_cb, &r);
    }
    dev_simple_close(c);
    return 0;
}

// Read: dispatch by qid kind. Generates synthetic content into a stack
// buffer, then copies the requested [off, off+n) slice.
//
// Buffer cap. status fits in <128 B; cmdline is smaller. prowl-3b bumped 512 ->
// 2048: /proc/<pid>/sched formats one row per thread of a possibly heavily-
// threaded Proc (a Go binary / stratumd), each ~40-50 B; 512 truncated at ~8
// threads. 2048 holds ~30 thread rows (the format bounds the walk cleanly on
// overflow either way). ns is the exception to "the whole file fits": its listing
// is as long as the mount table (up to PGRP_MOUNT_CAP entries, each name up to
// SYS_OPEN_PATH_MAX), so it renders the window a read asks for
// (territory_format_ns), and this bounds one read of it, not the file. A 2 KiB
// frame on the 16 KiB kstack is safe on the shallow Dev-read path (the
// DEVCTL_READ_BUF precedent).
#define DEVPROC_READ_BUF 2048

// #57a F2: format under g_proc_table_lock (the kill-path shape) so the target
// Proc cannot be unlinked + freed between the lookup and the field deref
// (proc_unlink_child requires the lock; under it a Proc is either linked-alive
// or already unlinked-not-found). A non-zero callback return early-stops at the
// matched pid (also bounding the lock-hold). g_proc_table_lock keeps p (and thus
// p->territory + p->handles) alive across the format.
//
// ns is the one kind NOT formatted here. Its listing is read under the target
// Territory's ns_lock, which that Territory's own Proc can hold for as long as
// a root swap's shed takes, and every CPU waiting on g_proc_table_lock -- with
// IRQs masked -- would wait with it. So the callback only takes a Territory ref
// under the table lock, and devproc_read renders after dropping it: the ref
// keeps the Territory alive past an exit that detaches it, as
// proc_release_territory_at_exit relies on. The seal's ordering is a lock, so
// devproc_read then walks the table again and asks the admission once more,
// of the Proc that still holds the rendered Territory: a read is refused if a
// seal or a none wall landed during the render.
// prowl-3b: forward-declared so devproc_read_cb (below) can apply the OQ-4 gate;
// the definition sits with the other authority predicates (after
// devproc_kill_authorized).
VISIBLE_IF_KERNEL_TESTS
bool devproc_sched_authorized(const struct Proc *caller, const struct Proc *target);
VISIBLE_IF_KERNEL_TESTS
bool devproc_extract_authorized(const struct Proc *caller, const struct Proc *target);
// Forward-declared STATIC: devproc_read_cb (below) asks devproc_read_sealed, and
// sits above the definitions.
static bool devproc_kind_is_image(u32 kind);
static bool devproc_maps_code_visible_locked(const struct Proc *caller,
                                             const struct Proc *target);
static bool devproc_dump_sealed_against(const struct Proc *caller,
                                        const struct Proc *target);
static bool devproc_read_sealed(const struct Proc *caller, const struct Proc *target,
                                u32 kind);
VISIBLE_IF_KERNEL_TESTS
size_t devproc_sched_read_gated(const struct Proc *caller, struct Proc *target,
                                char *buf, size_t cap, bool *denied);
VISIBLE_IF_KERNEL_TESTS
size_t devproc_imperium_read_gated(const struct Proc *caller, struct Proc *target,
                                   char *buf, size_t cap, bool *denied);

// prowl-3b (prowl-5 F4): the OQ-4-gated sched read, factored out so the unit
// suite can exercise the DENY wiring with a synthetic (caller, target) pair --
// the in-kernel test runner is always kproc, which holds CAP_ALL and is therefore
// the OWNER of every Proc it can name (CAP_ALL excludes every elevation-only bit,
// CAP_HOSTOWNER included -- it passes on the owner axis, not the cap axis), so
// the deny leg is otherwise unreachable in-unit and a wiring regression (drop the
// gate) would leave every test green. Sets *denied on an OQ-4 denial (caller
// neither owner nor CAP_HOSTOWNER), returns 0, and formats NOTHING (no partial
// leak); otherwise formats target's per-thread block. `target` is resolved +
// pinned alive under g_proc_table_lock by the real caller (devproc_read_cb).
VISIBLE_IF_KERNEL_TESTS
size_t devproc_sched_read_gated(const struct Proc *caller, struct Proc *target,
                                char *buf, size_t cap, bool *denied) {
    if (!devproc_sched_authorized(caller, target)) { *denied = true; return 0; }
    *denied = false;
    return format_sched(target, buf, cap);
}

// IM-2 (IMPERIUM-DESIGN.md 11.4): /proc/<pid>/imperium -- the legate scope as
// the kernel holds it, one line:
//   scope N session N propagating 0|1 rods N axe 0|1 caps 0xHEX until NS
// scope/session are the A-4a tag (0 = not a legate); propagating is the
// scope-wide property (imperium.tla PropagatingIsScopeWide, so a member
// reports the same value as its root); rods = popcount(legate_caps), the
// number of caps that FLOW to this Proc's children (the fasces the shell
// prompt shows); axe = CAP_KILL held (the executioner's axe among the rods);
// caps = the Proc's elevation-only caps as held, and what else its scope gave (a
// further redeem's extras show here and NOT in rods); until = legate_valid_until (0 = no deadline).
// This is the section-4 "unforgeable kernel flag": userspace can only read
// it. Every load is atomic where a concurrent writer exists (caps: a peer
// thread's redeem; valid_until: a further redeem); the rest is set once
// before the scope_id RELEASE store and read after an ACQUIRE of it.
static size_t format_imperium(struct Proc *p, char *buf, size_t cap) {
    size_t off = 0;
    size_t n;
    u32    scope = __atomic_load_n(&p->legate_scope_id, __ATOMIC_ACQUIRE);
    u32    sess  = scope ? p->legate_session_id : 0u;
    bool   prop  = scope && (p->legate_flags & LEGATE_FLAG_PROPAGATING);
    caps_t lc    = scope ? p->legate_caps : (caps_t)0;
    caps_t held  = __atomic_load_n(&p->caps, __ATOMIC_ACQUIRE) & ((caps_t)CAP_ELEVATION_ONLY | lc);
    u64    until = scope ? __atomic_load_n(&p->legate_valid_until, __ATOMIC_RELAXED) : 0u;
    unsigned rods = 0;
    for (caps_t x = lc; x; x &= x - 1) rods++;

    // Every formatter returns 0 ONLY for no-room (fmt_udec prints "0" for a
    // zero value), so a bare `!n` is the whole guard -- the `!n && v != 0`
    // idiom of format_status would continue past a truncated zero field.
    n = fmt_str(buf, cap, off, "scope ");        if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)scope); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, " session ");     if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)sess);  if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, prop ? " propagating 1" : " propagating 0"); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, " rods ");        if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)rods);  if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, (held & (caps_t)CAP_KILL) ? " axe 1" : " axe 0"); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, " caps ");        if (!n) return 0; off += n;
    n = fmt_hex(buf, cap, off, (u64)held);       if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, " until ");       if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)until); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n");            if (!n) return 0; off += n;
    return off;
}

// IM-2: the gated imperium read -- the sched shape (prowl-5 F4): factored so the
// unit suite can drive the DENY leg with a synthetic (caller, target) pair, since
// the in-kernel runner passes the gate on its own. (It does so on the OWNER axis,
// not the cap one: CAP_ALL excludes every elevation-only bit, CAP_HOSTOWNER among
// them -- the same wrong parenthetical audit F10 struck at devproc.c:1051 and
// :2392, which this copy outlived.) Same policy predicate as sched/environ
// (devproc_owner_or_hostowner), deliberately NOT the I-39 debug predicate.
VISIBLE_IF_KERNEL_TESTS
size_t devproc_imperium_read_gated(const struct Proc *caller, struct Proc *target,
                                   char *buf, size_t cap, bool *denied) {
    if (!devproc_owner_or_hostowner(caller, target)) { *denied = true; return 0; }
    *denied = false;
    return format_imperium(target, buf, cap);
}

// The same fill SYS_ACCOUNT answers with, so the two views cannot disagree in kind. The
// account is held while p is, and the caller holds g_proc_table_lock over p.
static size_t format_account(const struct Proc *p, char *buf, size_t cap) {
    static const char *const class_names[ACCOUNT_CLASSES] = {
        [CLASS_ALLOC] = "alloc", [CLASS_RETAIN] = "retain",
        [CLASS_META] = "meta", [CLASS_DEVICE] = "device",
    };
    struct account_query q;
    account_query_fill(p->account, &q);

    size_t off = 0;
    size_t n;
    n = fmt_str(buf, cap, off, "incarnation: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)q.h.incarnation); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\nheadroom: "); if (!n) return 0; off += n;
    n = fmt_udec(buf, cap, off, (unsigned long)q.headroom); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\nlimiting: "); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, class_names[q.limiting]); if (!n) return 0; off += n;
    n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;
    for (unsigned cls = 0; cls < ACCOUNT_CLASSES; cls++) {
        n = fmt_str(buf, cap, off, class_names[cls]); if (!n) return 0; off += n;
        n = fmt_str(buf, cap, off, ": used "); if (!n) return 0; off += n;
        n = fmt_udec(buf, cap, off, (unsigned long)q.c[cls].used); if (!n) return 0; off += n;
        n = fmt_str(buf, cap, off, " reserved "); if (!n) return 0; off += n;
        n = fmt_udec(buf, cap, off, (unsigned long)q.c[cls].reserved); if (!n) return 0; off += n;
        n = fmt_str(buf, cap, off, " limit "); if (!n) return 0; off += n;
        if (q.c[cls].limit == ~0ull) n = fmt_str(buf, cap, off, "none");
        else n = fmt_udec(buf, cap, off, (unsigned long)q.c[cls].limit);
        if (!n) return 0;
        off += n;
        n = fmt_str(buf, cap, off, "\n"); if (!n) return 0; off += n;
    }
    return off;
}

VISIBLE_IF_KERNEL_TESTS
size_t devproc_account_read_gated(const struct Proc *caller, struct Proc *target,
                                  char *buf, size_t cap, bool *denied) {
    if (!devproc_owner_or_hostowner(caller, target)) { *denied = true; return 0; }
    *denied = false;
    return format_account(target, buf, cap);
}

struct devproc_read_ctx {
    int                 pid;
    u32                 kind;
    struct Territory   *ns;         // ns: ref-held, rendered after the walk
    bool                recheck;    // ns: the second look, after the render
    bool                same;       // ns: the Proc still holds that Territory; maps: that space
    struct AddrSpace   *as;         // maps: pinned, rendered after the walk
    bool                show_code;  // maps: the code rows' verdict when it was pinned
    char               *buf;
    size_t              cap;
    size_t              total;
    bool                windowed;   // buf holds the read's window, not the whole file
    bool                found;
    // prowl-3b (OQ-4): the reading Proc (captured before proc_for_each) + the
    // gate verdict for a gated kind. `caller` is read-only identity/caps; the
    // target is `p` found under the lock, so the gate resolves both under the
    // lock and sets `denied` for the read() to translate to -T_E_ACCES.
    const struct Proc  *caller;
    bool                denied;
};
static int devproc_read_cb(struct Proc *p, void *arg) {
    struct devproc_read_ctx *r = (struct devproc_read_ctx *)arg;
    if (p->pid != r->pid) return 0;          // continue
    r->found = true;
    // The dump seal, ONCE, before any formatter runs -- so the set of sealed files is
    // what devproc_kind_is_image says it is, not whichever cases remembered a check.
    // Only the SEAL here, not an owner axis: cmdline / ns / exe / cwd / maps stay
    // ambient all-pids-visible for an unsealed Proc, their long-standing Plan 9
    // posture. What changes is that a SEALED Proc no longer hands them out.
    if (devproc_read_sealed(r->caller, p, r->kind)) {
        r->denied = true;
        return 1;                             // matched + refused -> stop
    }
    // ... and Plan 9's posture never reached none: a caller running as none reads
    // none of another Proc's files, every kind this dispatch serves included.
    if (devproc_none_walled(r->caller, p)) {
        r->denied = true;
        return 1;
    }
    switch (r->kind) {
    case PQS_STATUS:  r->total = format_status(r->caller, p, r->buf, r->cap); break;
    case PQS_CMDLINE: r->total = format_cmdline(p, r->buf, r->cap); break;
    case PQS_NS:                               // rendered by devproc_read, unlocked
        if (r->recheck) {
            // No Territory now: the Proc is exiting, and its file reads empty.
            // Another Territory cannot happen today -- pids never recycle, and
            // a linked Proc's Territory only ever goes from its own to NULL --
            // so `same` is a defence: an in-place namespace swap, if one is
            // ever added, must not let this read answer for a namespace the
            // Proc no longer has (and should re-render, not refuse).
            if (!p->territory) r->total = 0;
            r->same = !p->territory || p->territory == r->ns;
            break;
        }
        // A weak ref: if the Proc dies during the render, its own drop releases
        // the namespace at death, and the reader's drop frees only the struct
        // -- a reader never runs another Proc's 9P clunks.
        r->ns = p->territory;
        if (r->ns && r->ns != kpgrp()) territory_weak_ref(r->ns);
        break;
    case PQS_EXE:     r->total = format_exe(p, r->buf, r->cap);     break;  // V-4a-0
    case PQS_CWD:     r->total = format_cwd(p, r->buf, r->cap);     break;  // V-4b-1
    case PQS_MAPS:                             // V-4b-2; B-2b; rendered by devproc_read, unlocked
        if (r->recheck) {
            r->same = p->as == r->as &&
                      devproc_maps_code_visible_locked(r->caller, p) == r->show_code;
            break;
        }
        // A pin, not the space's lock: that is taken for the render, after the
        // table lock drops, so a long holder of it (a fork's clone) never stalls
        // this walk with interrupts off. What a Proc in the table names it
        // owns (an exec swaps it under this lock and an exit clears it), so the
        // pin is taken from a live owner. None: the Proc is dying, and its file
        // reads empty.
        r->as        = p->as;
        r->show_code = devproc_maps_code_visible_locked(r->caller, p);
        if (r->as) addrspace_pin(r->as);
        break;
    case PQS_CTL:     r->total = format_ctl_read(p, r->buf, r->cap); break;  // 8a-2a hwverify result; else empty
    case PQS_SCHED:                            // prowl-3b: OQ-4 owner-or-CAP_HOSTOWNER
        r->total = devproc_sched_read_gated(r->caller, p, r->buf, r->cap, &r->denied);
        break;
    case PQS_IMPERIUM:                         // IM-2: owner-or-CAP_HOSTOWNER
        r->total = devproc_imperium_read_gated(r->caller, p, r->buf, r->cap, &r->denied);
        break;
    case PQS_ACCOUNT:                          // MM-1: owner-or-CAP_HOSTOWNER
        r->total = devproc_account_read_gated(r->caller, p, r->buf, r->cap, &r->denied);
        break;
    default:          break;                  // kind pre-validated by the caller
    }
    return 1;                                 // matched -> stop
}
// 8a-1b-gamma: /proc/<pid>/mem RW (I-39-gated, stopped-only). Defined after
// devproc_debug_authorized; forward-declared so devproc_read/devproc_write reach
// it. `off` is the target user VA (mem is VA-addressed); `buf` is the kernel
// staging buffer the syscall layer bounced.
static long devproc_mem_rw(struct Spoor *c, void *buf, long n, s64 off, bool is_write);
// 8a-1b-gamma-2: /proc/<pid>/regs + fpregs RW (I-39-gated, stopped-only). Same
// forward-decl reason as devproc_mem_rw.
static long devproc_regs_rw(struct Spoor *c, void *buf, long n, s64 off, bool is_write);
// 8a-1b-gamma-3: /proc/<pid>/{kstack,wait} RO reads. devproc_read dispatches them
// (same forward-decl reason); both are DEFINED after the ctl run-control section,
// since devproc_wait_read reuses its bounded-poll machinery (DEBUG_STOP_POLL_NS /
// devproc_debug_poll_never).
static long devproc_kstack_read(struct Spoor *c, void *buf, long n, s64 off);
static long devproc_wait_read(struct Spoor *c, void *buf, long n, s64 off);
// V-4b-6: /proc/<pid>/environ. Its own path rather than a format_* case because
// it is offset-aware -- see the definition for why a format-and-slice render is
// the wrong shape for an environment.
static long devproc_environ_read(struct Spoor *c, void *buf, long n, s64 off);

// The window between an ns read's admission and its render, where a seal, a
// none wall or an exit must be caught by the second look. A test runs a
// function there, on the thread that set it (NULL clears it). Compiled out of
// production.
#ifdef KERNEL_TESTS
static void (*g_ns_test_window)(void);
static struct Thread *g_ns_test_owner;

void devproc_ns_test_set_window_hook(void (*fn)(void)) {
    __atomic_store_n(&g_ns_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_ns_test_window, fn, __ATOMIC_RELEASE);
}

static inline void devproc_ns_test_window(void) {
    void (*fn)(void) = __atomic_load_n(&g_ns_test_window, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_ns_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}

static void (*g_maps_test_window)(void);
static struct Thread *g_maps_test_owner;

void devproc_maps_test_set_window_hook(void (*fn)(void)) {
    __atomic_store_n(&g_maps_test_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_maps_test_window, fn, __ATOMIC_RELEASE);
}

static inline void devproc_maps_test_window(void) {
    void (*fn)(void) = __atomic_load_n(&g_maps_test_window, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_maps_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}

// Between the render and the recheck: what lands here must still refuse the read.
static void (*g_maps_test_rendered)(void);
static struct Thread *g_maps_test_rendered_owner;

void devproc_maps_test_set_rendered_hook(void (*fn)(void)) {
    __atomic_store_n(&g_maps_test_rendered_owner, fn ? current_thread() : NULL, __ATOMIC_RELAXED);
    __atomic_store_n(&g_maps_test_rendered, fn, __ATOMIC_RELEASE);
}

static inline void devproc_maps_test_rendered(void) {
    void (*fn)(void) = __atomic_load_n(&g_maps_test_rendered, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_maps_test_rendered_owner, __ATOMIC_RELAXED) == current_thread())
        fn();
}

static void (*g_mem_test_found)(struct Proc *);
static void (*g_mem_test_dropped)(struct AddrSpace *);
static void (*g_mem_test_waited)(struct AddrSpace *);
static struct Thread *g_mem_test_owner;

void devproc_mem_test_set_hooks(void (*found)(struct Proc *),
                                void (*dropped)(struct AddrSpace *),
                                void (*waited)(struct AddrSpace *)) {
    __atomic_store_n(&g_mem_test_owner, (found || dropped || waited) ? current_thread() : NULL,
                     __ATOMIC_RELAXED);
    __atomic_store_n(&g_mem_test_found, found, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mem_test_dropped, dropped, __ATOMIC_RELEASE);
    __atomic_store_n(&g_mem_test_waited, waited, __ATOMIC_RELEASE);
}

static inline void devproc_mem_test_found(struct Proc *target) {
    void (*fn)(struct Proc *) = __atomic_load_n(&g_mem_test_found, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_mem_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn(target);
}

static inline void devproc_mem_test_dropped(struct AddrSpace *as) {
    void (*fn)(struct AddrSpace *) = __atomic_load_n(&g_mem_test_dropped, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_mem_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn(as);
}

static inline void devproc_mem_test_waited(struct AddrSpace *as) {
    void (*fn)(struct AddrSpace *) = __atomic_load_n(&g_mem_test_waited, __ATOMIC_ACQUIRE);
    if (fn && __atomic_load_n(&g_mem_test_owner, __ATOMIC_RELAXED) == current_thread())
        fn(as);
}
#else
static inline void devproc_ns_test_window(void) {}
static inline void devproc_maps_test_window(void) {}
static inline void devproc_maps_test_rendered(void) {}
static inline void devproc_mem_test_found(struct Proc *target) { (void)target; }
static inline void devproc_mem_test_dropped(struct AddrSpace *as) { (void)as; }
static inline void devproc_mem_test_waited(struct AddrSpace *as) { (void)as; }
#endif

// A maps read whose space an exec keeps replacing stops after this many renders.
#define DEVPROC_MAPS_TRIES 4u

static long devproc_read(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf) return -1;
    if (n < 0) return -1;
    if (n == 0) return 0;
    if (off < 0) return -1;

    u32 kind = proc_qid_kind(c->qid.path);
    int  pid = devproc_qid_pid(&c->qid);

    // A per-thread object reads only through its four debug paths below; its
    // directory lists through readdir.
    if (proc_qid_is_tid(c->qid.path) && kind != PQS_REGS && kind != PQS_FPREGS &&
        kind != PQS_KREGS && kind != PQS_KSTACK) return -1;

    // mem is a VA-addressed cross-Proc read (I-39 + stopped-only), not a
    // formatted info file -- its own path (gamma), before the format dispatch.
    if (kind == PQS_MEM) return devproc_mem_rw(c, buf, n, off, false);
    if (kind == PQS_REGS || kind == PQS_FPREGS) return devproc_regs_rw(c, buf, n, off, false);
    // 8a-1b-gamma-3: kregs reuses the regs read path (devproc_build_regs builds a
    // t_kernel_regs for PQS_KREGS); kstack/wait are their own RO paths.
    if (kind == PQS_KREGS)  return devproc_regs_rw(c, buf, n, off, false);
    if (kind == PQS_KSTACK) return devproc_kstack_read(c, buf, n, off);
    if (kind == PQS_WAIT)   return devproc_wait_read(c, buf, n, off);
    if (kind == PQS_ENVIRON) return devproc_environ_read(c, buf, n, off);

    // Root + pid_dir reads return -1 (directories -- readdir lands with 9P
    // readdir). ctl is write-only at v1.0 (reads return empty; Plan 9: ctl is
    // for commands). Validate the kind BEFORE the lookup so the callback only
    // formats the readable file kinds.
    if (c->qid.path == PROC_QID_ROOT_PATH || kind == PQS_PID_DIR ||
        kind == PQS_THREAD_DIR) return -1;
    // NOTE: this whitelist is the FOURTH place a new readable file must be
    // registered (after g_proc_pid_files, devproc_read_cb, and proc_qid_mode),
    // and the only one whose omission fails SILENTLY as a plain -1 rather than
    // an ENOENT at walk. V-4b-2 was written missing exactly this and the read
    // returned -1 with the file resolving fine -- add new kinds here too.
    //
    // A kind with its OWN read path (mem/regs/kregs/kstack/wait/environ) returns
    // above and is deliberately absent here: this list gates the format-and-slice
    // machinery, and adding one would route it there as well, formatting nothing.
    if (kind != PQS_STATUS && kind != PQS_CMDLINE && kind != PQS_NS &&
        kind != PQS_CTL && kind != PQS_EXE && kind != PQS_SCHED &&
        kind != PQS_CWD && kind != PQS_MAPS && kind != PQS_IMPERIUM &&
        kind != PQS_ACCOUNT) return -1;

    // prowl-3b (OQ-4): capture the reading Proc BEFORE the lock so the gated
    // PQS_SCHED kind can be authorized against the target found inside the walk.
    struct Thread *self = current_thread();
    struct Proc   *caller = self ? self->proc : NULL;

    char content[DEVPROC_READ_BUF];
    // ns renders only the window it is asked for, so it is asked for no more
    // than the caller can take: the window then ends at a line end the caller
    // receives.
    size_t cap = sizeof(content);
    if (kind == PQS_NS && (size_t)n < cap) cap = (size_t)n;
    struct devproc_read_ctx r = {
        .pid = pid, .kind = kind, .ns = NULL, .recheck = false, .same = false,
        .as = NULL, .show_code = false, .buf = content, .cap = cap, .total = 0, .windowed = false, .found = false,
        .caller = caller, .denied = false,
    };
    proc_for_each(devproc_read_cb, &r);
    if (!r.found) return -1;                  // process gone since walk
    if (r.denied) return -T_E_ACCES;          // the seal, the none wall, or an owner gate
    if (kind == PQS_NS) {
        devproc_ns_test_window();
        // territory_format_ns(NULL) renders nothing: an exiting Proc's empty file.
        r.total    = (size_t)territory_format_ns(r.ns, (u64)off, content, (u64)cap);
        r.windowed = true;
        // Rendered outside the table lock, so what admitted the read is asked
        // again under it: a seal or a none wall that landed during the render
        // refuses what was rendered, as it would refuse a read begun after it.
        r.recheck = true;
        r.found   = false;
        proc_for_each(devproc_read_cb, &r);
        if (r.ns && r.ns != kpgrp()) territory_weak_unref(r.ns);
        if (!r.found) return -1;              // gone since the render
        if (r.denied) return -T_E_ACCES;
        if (!r.same) return -1;               // the Proc's Territory changed (unreachable today)
    }
    if (kind == PQS_MAPS) {
        // Rendered outside the table lock as ns is, and admitted again under it
        // after the render; a space an exec replaced meanwhile is rendered anew.
        for (u32 tries = 1; ; tries++) {
            devproc_maps_test_window();
            r.total = format_maps_in(r.as, r.show_code, content, cap);
            devproc_maps_test_rendered();
            struct AddrSpace *rendered = r.as;
            r.recheck = true;
            r.found   = false;
            r.same    = false;
            proc_for_each(devproc_read_cb, &r);
            addrspace_unpin(rendered);        // past the walk: the last pin frees
            if (!r.found) return -1;          // gone since the render
            if (r.denied) return -T_E_ACCES;
            if (r.same) break;
            if (tries == DEVPROC_MAPS_TRIES) return -1;
            r.recheck = false;
            r.found   = false;
            r.as      = NULL;
            proc_for_each(devproc_read_cb, &r);
            if (!r.found) return -1;
            if (r.denied) return -T_E_ACCES;
        }
    }

    // A whole file is sliced at `off`; a window already starts there.
    size_t total = r.total;
    size_t from  = r.windowed ? 0 : (size_t)off;
    if (from >= total) return 0;              // EOF
    size_t avail = total - from;
    size_t copy = avail > (size_t)n ? (size_t)n : avail;

    u8 *out = (u8 *)buf;
    for (size_t i = 0; i < copy; i++) out[i] = (u8)content[from + i];
    return (long)copy;
}

static struct Block *devproc_bread(struct Spoor *c, long n, s64 off) {
    (void)c; (void)n; (void)off;
    return NULL;
}

// =============================================================================
// ctl kill — cross-process termination (A-4b; IDENTITY-DESIGN.md §9.8, I-26).
// =============================================================================

// An authority refusal answers EACCES: ERRORS.md's binding rule forbids -1 for a
// permission denial, which pouch and Go would read as EPERM. Every refusal site sets
// -T_E_ACCES in its walk context; every other failure of a walk (not found, not
// ALIVE, not stopped, not the slot owner, a full table) stays the generic -1.
static long devproc_walk_fail(long result) {
    return result == -T_E_ACCES ? -T_E_ACCES : -1;
}

// The owner relation every owner axis shares: the same principal, where
// PRINCIPAL_NONE owns nothing. Procs that run as none are unrelated -- Plan 9 runs
// a pre-auth server as none, one per remote client -- so two of them sharing that
// principal are nothing to each other (Plan 9's nonone(); IDENTITY-DESIGN's
// reserved ids). Self is each predicate's own arm, keyed on the Proc. Both
// principals are read with ACQUIRE: proc_apply_identity is a cross-thread RELEASE
// writer of either (a peer thread of the caller's own Proc included), so a plain
// load is C11-racy.
static bool devproc_same_owner(const struct Proc *caller, const struct Proc *target) {
    u32 target_principal = __atomic_load_n(&target->principal_id, __ATOMIC_ACQUIRE);
    if (target_principal == PRINCIPAL_NONE) return false;
    return __atomic_load_n(&caller->principal_id, __ATOMIC_ACQUIRE) == target_principal;
}

// Two-axis authority for a kill/killgrp write to /proc/<pid>/ctl. ctl is owned
// by the target's principal/group at mode 0600, so:
//   - identity axis: the caller itself, or the OWNER (same principal_id — the
//     owner always holds the 0600 w-bit; never two none Procs) may kill (covers
//     killing your own processes; the parent-of-same-identity-child case is
//     expressible as ownership);
//   - capability axis: CAP_HOSTOWNER (the unified admin) OR CAP_KILL (the
//     cross-identity override) may kill any target.
// Checked DIRECTLY (not via perm_check): CAP_DAC_OVERRIDE — the generic fs-rwx
// admin — is deliberately NOT a kill axis. The A-4 capability split keeps
// fs-admin and process-kill orthogonal (mirrors Linux CAP_DAC_OVERRIDE vs
// CAP_KILL). No identity bypasses (I-22 — the cap axes are capabilities, never
// identities).
VISIBLE_IF_KERNEL_TESTS
bool devproc_kill_authorized(const struct Proc *caller, const struct Proc *target) {
    if (!caller || !target)                            return false;
    // Self, always: a none Proc owns no other Proc, but it still owns itself, as
    // nonone() lets Plan 9's none write its own ctl.
    if (caller == target)                              return true;
    // The owner axis stays UNCONDITIONAL (I-26) for every principal but none, which
    // owns nothing (devproc_same_owner).
    if (devproc_same_owner(caller, target))            return true;   // owner-rwx on 0600
    // caps read ATOMICALLY (RW-5 F2): proc_become_legate is a cross-thread writer
    // of caller->caps since A-4a; a plain load is C11-racy (CAP_KILL is clearance-grantable).
    if (__atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE) & (CAP_HOSTOWNER | CAP_KILL))
        return true;   // admin OR kill-anyone
    return false;
}

// The owner-or-host-owner policy, shared by every per-Proc file that discloses
// MORE than devproc's ambient all-pids-visible set (prowl-3b's OQ-4 gate on
// sched; V-4b-6's on environ). Extracted rather than copied so the two cannot
// drift into two subtly different policies -- if this predicate ever gains an
// axis, it gains it for every gated file at once, which is the point.
//
// Deliberately NOT the I-39 predicate (devproc_debug_authorized), which also
// admits CAP_DEBUG: these are info files, not debug surfaces, and a debugger's
// authority to stop and single-step a Proc is a different grant from a reader's
// authority to see its internals.
//
// It weighs NO seal, and that is a correction rather than an omission (audit
// 2026-09-24, P2-3). The first cut of the dump seal was applied here, which
// swept in every surface routed through this predicate -- including `imperium`
// and `sched`. Those two are not pieces of a Proc's image at all: `imperium` is
// the kernel's own unforgeable statement ABOUT a Proc (scope, session, flowing
// set, deadline) and `sched` is scheduler telemetry. A seal meaning "cannot be
// EXTRACTED FROM" does not reach the kernel's attestation about its subject, and
// sealing it was actively harmful: SYS_SET_DUMPABLE(0) is an UNGATED one-way
// self-call, so any Proc holding a live propagating legate scope could have
// permanently suppressed the kernel's record of its own elevation, with no
// capability required. I-25's ENFORCEMENT never depended on that file, but its
// observability does, and an audited party must not be able to switch off the
// audit. The extraction axis lives in devproc_extract_authorized below.
bool devproc_owner_or_hostowner(const struct Proc *caller, const struct Proc *target) {
    if (!caller || !target)                            return false;
    if (caller == target)                              return true;   // self, always
    // devproc_same_owner's acquire loads are load hygiene only. They do not order
    // the seal: the seal is stamped under g_proc_table_lock (proc_seal), which every
    // caller of this predicate holds.
    if (devproc_same_owner(caller, target))            return true;   // owner, never none
    // caps read ATOMICALLY (RW-5 F2): proc_become_legate is a cross-thread writer
    // of caller->caps; CAP_HOSTOWNER is clearance-grantable, so a plain load is racy.
    if (__atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER)
        return true;                                                   // host owner
    return false;
}

// Plan 9's nonone() for the files every other reader may read: a caller running
// as none reads no other Proc's per-Proc file (IDENTITY-DESIGN's reserved ids).
// The owner-gated files need no call, since devproc_same_owner already refuses
// none, so this covers status, cmdline, ns, exe, cwd, maps and the read side of
// ctl, and the rows of /ctl/procs. CAP_HOSTOWNER buys through it, as eve does
// through nonone(). Keyed on the CALLER: a none target stays as visible to a real
// reader as any other Proc. A NULL caller is a kernel-internal read, which no wall
// applies to. Non-static: devctl and the test suite ask it.
bool devproc_none_walled(const struct Proc *caller, const struct Proc *target) {
    if (!caller || caller == target)                   return false;
    if (__atomic_load_n(&caller->principal_id, __ATOMIC_ACQUIRE) != PRINCIPAL_NONE)
        return false;
    return (__atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE) & CAP_HOSTOWNER) == 0;
}

// The EXTRACTION axis -- the dump seal (PROC_FLAG_NODUMP), DEBUG-FS-DESIGN 3.2.
// True iff `target`'s seal forbids `caller` taking a piece of its image out. Self is
// never forbidden: a Proc reads its own environment by its own pid (devproc has no
// `self` entry -- every native self-read is by pid), and sealing a Proc against
// itself would protect nobody, since it already holds the secret.
//
// The two seal bits are not synonyms. PROC_FLAG_NOTRACE forbids CONTROL and is read
// by devproc_debug_authorized; NODUMP forbids EXTRACTION and is read here. That split
// is Linux's -- dumpability, not the ptrace flag, is what gates /proc/<pid> content
// there -- because refusing to be dumped and refusing to be driven are different
// promises a process may want to make separately. Before this the NODUMP bit had no
// runtime reader but the re-enable refusal in its own setter, so a SEALED Proc's
// environment was readable by any same-principal peer: the exact actor
// SPAWN_PERM_SEAL exists to shut out.
//
// ABSOLUTE once it applies -- CAP_HOSTOWNER does not buy through it, exactly as the
// NOTRACE seam refuses debug control to every cap holder including the host owner.
// This DIVERGES from Linux deliberately (there a non-dumpable Proc's /proc becomes
// root-owned and CAP_SYS_PTRACE still reads it): the canonical sealed asset is the one
// the kernel seals itself at the seat bind, whose stated contract is that "physical
// keys/private pixels must never be exposed through a debug attach or core dump", and
// keys are extracted by READING.
static bool devproc_dump_sealed_against(const struct Proc *caller,
                                        const struct Proc *target) {
    if (caller == target) return false;                  // never against itself
    // Every caller holds g_proc_table_lock, and proc_seal stamps the bit under it,
    // so this load sees the target wholly sealed or wholly not -- for a reader
    // admitted on ANY axis, and for a Proc that seals itself mid-read (the read
    // completes first, or is refused). One-way, so a later read is only more set.
    return (__atomic_load_n(&target->proc_flags, __ATOMIC_RELAXED)
            & PROC_FLAG_NODUMP) != 0;
}

// THE IMAGE SET -- which /proc/<pid> files the dump seal refuses. A file is in the
// set iff it hands out something the target HOLDS: its arguments, its namespace, the
// path of the image it runs, its working directory, the layout of its memory, its
// environment, and the READ direction of its memory and register state -- kregs
// included, because it carries tpidr_el0, an EL0 register the target holds. What
// the kernel SAYS ABOUT the target is never in it -- status, sched, imperium -- so
// an audited Proc cannot switch off the audit; the control files (ctl, wait) and the
// kernel's own execution state (kstack) belong to NOTRACE, through
// devproc_debug_authorized. One predicate, asked through devproc_read_sealed at every
// read site -- the dispatch and each walk with its own read path -- so a file is
// classified here or not at all. cmdline carries no argv yet, and its place here
// seals argv only if argv is rendered from a per-Proc kernel copy, as environ is:
// argv read off the stack would read through a vfork child sharing that stack
// under its own, unsealed Proc, unless cmdline also joins mem and maps in
// devproc_read_sealed. `name` -- the exe path's basename, stamped at exec -- is
// ledger: status, sched and /ctl/procs carry it, as Linux keeps a non-dumpable
// process's comm public.
static bool devproc_kind_is_image(u32 kind) {
    switch (kind) {
    case PQS_CMDLINE:
    case PQS_NS:
    case PQS_EXE:
    case PQS_CWD:
    case PQS_MAPS:
    case PQS_ENVIRON:
    case PQS_MEM:
    case PQS_REGS:
    case PQS_FPREGS:
    case PQS_KREGS:
        return true;
    default:
        return false;
    }
}

// The seal at a read site. Every read site -- the dispatch and each walk with its
// own read path -- asks THIS with the kind of the file it serves, so a kind classified
// in devproc_kind_is_image is sealed on every path that reads it. A NEW read path
// that skips the call is the one gap the classification cannot close; its row in
// test_devproc_dump_seal_disclosure is what catches it.
static bool devproc_read_sealed(const struct Proc *caller, const struct Proc *target,
                                u32 kind) {
    if (!devproc_kind_is_image(kind)) return false;
    if (devproc_dump_sealed_against(caller, target)) return true;
    if (caller == target) return false;             // never sealed against itself
    // mem and maps are the two image files served out of the ADDRESS SPACE
    // rather than out of the Proc, so a NODUMP held by ANY Proc mapping it seals
    // them here. Without this a sealed Proc's own vfork child -- which the seal
    // never reached -- hands out the sealed image byte for byte. The rest
    // (cmdline, ns, exe, cwd, environ and the register files) are per-Proc or
    // per-Thread state that no sharer holds a copy of, so for those the target's
    // own bit is the whole answer -- cmdline only while it renders no argv off the
    // shared stack (devproc_kind_is_image).
    // PRECONDITION for the join below: g_proc_table_lock is held. Every caller
    // satisfies it today -- the read dispatch and each walk with its own read
    // path all run inside proc_for_each -- and devproc_extract_authorized, the
    // one caller that does NOT obviously sit in a walk, asks only about
    // PQS_ENVIRON and so returns above. A kind ADDED to the joined set would
    // change that, and would need its callers re-checked first.
    if (kind != PQS_MEM && kind != PQS_MAPS) return false;
    struct ProcImageJoin j;
    proc_image_join_locked(target, &j);
    return (j.flags & PROC_FLAG_NODUMP) != 0;
}

// Owner-or-hostowner AND not dump-sealed: the gate for environ, the one image file
// that is not ambient to begin with. Authority first, then the seal -- the order is
// for legibility, not safety: both run under g_proc_table_lock, which is what makes
// the pair atomic against proc_seal.
VISIBLE_IF_KERNEL_TESTS
bool devproc_extract_authorized(const struct Proc *caller, const struct Proc *target) {
    if (!caller || !target)                            return false;
    if (!devproc_owner_or_hostowner(caller, target))   return false;   // authority
    return !devproc_read_sealed(caller, target, PQS_ENVIRON);           // the seal
}

// prowl-3b (PROWL-DESIGN.md OQ-4): the deep-internals visibility gate for
// /proc/<pid>/sched (the per-thread scheduler view). Owner-or-CAP_HOSTOWNER --
// the operator's-or-owner's view: the SUMMARY (name / %cpu / state / mem) stays
// all-visible via /ctl/procs + /proc/<pid>/status (the Plan 9 all-pids posture),
// but a process's deep per-thread scheduler internals are the owner's own or the
// host owner's. STRICTLY NARROWER than the kill / debug gates: CAP_KILL and
// CAP_DEBUG are deliberately NOT axes (reading scheduler telemetry is neither
// killing nor debugging -- keep the capability split orthogonal, I-22); no
// identity bypasses. Composes I-1 (a confined user sees full detail only on its
// own Procs) + the /ctl visibility-not-authority posture; NO new §28 invariant.
VISIBLE_IF_KERNEL_TESTS
bool devproc_sched_authorized(const struct Proc *caller, const struct Proc *target) {
    return devproc_owner_or_hostowner(caller, target);
}

// =============================================================================
// I-39 debug authority (8a-1b; docs/DEBUG-FS-DESIGN.md §3, the I-26 analog).
// =============================================================================
//
// Two-axis authority for the /proc/<pid> debug surface (attach + the mem/regs/
// wait reads in later sub-chunks), the I-26 kill-gate analog. ctl is 0600
// (owner rw), so:
//   - identity axis: the OWNER (same principal_id, never two none Procs:
//     devproc_same_owner) may debug its own target, but
//     ONLY while its own caps COVER the target's (the capability-cover rule,
//     DEBUG-FS-DESIGN §3.1) and the target is charged to its memory account or
//     below it (the account rule, §3.5) — debug is total control, so same-principal
//     is necessary and NOT sufficient. This is where debug deliberately diverges
//     from the I-26 kill gate, whose owner axis is unconditional: killing a
//     more-capable target destroys it, debugging one USES its authority;
//   - capability axis: CAP_HOSTOWNER (the host owner / Plan 9 "eve" — user-voted
//     a debug axis 2026-07-15: it already kills/chowns/DAC-overrides any target,
//     and debug is strictly less invasive than kill) OR CAP_DEBUG (the
//     clearance-grantable cross-identity debug authority) may debug any nameable
//     target.
// Checked DIRECTLY (not via perm_check): CAP_DAC_OVERRIDE — the generic fs-rwx
// admin — is deliberately NOT a debug axis, exactly as the kill gate keeps it
// off the kill axis (fs-admin stays orthogonal to debug). No identity bypasses
// (I-22 — the cap axes are capabilities, never identities). kproc (debugging it
// would stop the kernel) and a PROC_FLAG_NOTRACE target (the SYS_SET_TRACEABLE(0)
// no-trace seam — e.g. the login session Proc, DEBUG-FS-DESIGN §8) are refused
// whatever the authority axes say: kproc before them, the seam after, and no cap
// holder can debug either.
static bool devproc_debug_authorized_locked(const struct Proc *caller,
                                            const struct Proc *target) {
    if (!caller || !target)                            return false;
    if (target == kproc())                             return false;   // kernel: undebuggable
    // The principals are read with ACQUIRE (devproc_same_owner), and the no-trace
    // seam is tested last. The ORDER no longer carries the safety. Every caller holds
    // g_proc_table_lock and proc_seal stamps NOTRACE under it, so the seam load sees
    // the target wholly sealed or wholly not -- including a spawn whose identity
    // never changes and a caller admitted on the CAP_HOSTOWNER / CAP_DEBUG axis,
    // neither of which an ordering built from this identity load could cover (it
    // once carried the safety, and held only for a reader admitted BECAUSE it saw
    // the new principal). Refusing last is identical in OUTCOME to refusing first:
    // no cap holder may debug a NOTRACE target either.
    // BOTH caps words are read ATOMICALLY (RW-5 F2): proc_become_legate is a
    // cross-thread writer of a RUNNING Proc's caps, so a plain load is C11-racy.
    // That now covers the TARGET's set too, not just the caller's.
    caps_t caller_caps = __atomic_load_n(&caller->caps, __ATOMIC_ACQUIRE);
    // ONE join for both questions below -- the cover set and the seam. Taken
    // here so the two cannot drift apart: reading the image twice would let a
    // sharer appear between them, and a gate that weighed one snapshot's caps
    // against another's seals would be answering about no state that existed.
    struct ProcImageJoin image;
    proc_image_join_locked(target, &image);
    bool axis = false;
    if (caller == target) {
        // Reflexive BY CONSTRUCTION, and load-bearing as a short-circuit rather
        // than a comment: cover for a self-read would otherwise be two separate
        // loads of the SAME word, so a peer thread's proc_become_legate landing
        // between them could refuse a Proc access to ITSELF (reachable -- kstack
        // and wait carry no stopped-only requirement). Cannot widen anything.
        axis = true;
    } else if (devproc_same_owner(caller, target)) {   // owner-rwx on 0600, never none
        // The capability-cover rule (DEBUG-FS-DESIGN 3.1, scripture 389c06b9;
        // Linux's cap_ptrace_access_check): the owner axis admits only when the
        // caller's authority COVERS the target's. A debug attach is TOTAL
        // control, so admitting a caller that lacks one of the target's caps
        // would hand it that cap -- and identity cannot separate the two, because
        // elevation leaves the principal unchanged (I-22; IMPERIUM 11.6's
        // same-principal sub-shell). Caps only shrink at fork (I-2), so a spawner
        // always covers its own children and shell-spawned debugging is untouched.
        // Over the whole IMAGE, not this Proc alone. Debugging the target is
        // total control of every byte its address space holds, and under RFMEM
        // those bytes are somebody else's too -- a Proc whose caps the I-2 carve
        // stripped is a LOWER-authority door to a HIGHER-authority image, which
        // is precisely the shape musl's posix_spawn creates on every call. So
        // the caller must cover every mapper, not merely the one it named --
        // and every holder that has left the image, whose authority is still in
        // its bytes (the space's record; proc_image_join_locked).
        caps_t target_caps = __atomic_load_n(&target->caps, __ATOMIC_ACQUIRE);
        axis = ((target_caps | image.caps) & ~caller_caps) == 0;
        // The account rule (DEBUG-FS-DESIGN 3.5): a program under a memory limit would
        // otherwise have a peer outside it allocate. Asked of the target alone, since all
        // who map an image have one account (rfork_internal). A Proc's account is set
        // before it is published and held until it is freed.
        axis = axis && account_within(target->account, caller->account);
    }
    if (!axis)
        axis = (caller_caps & (CAP_HOSTOWNER | CAP_DEBUG)) != 0;   // host owner OR debug-anyone
    if (!axis)                                         return false;
    if (__atomic_load_n(&target->proc_flags, __ATOMIC_ACQUIRE) & PROC_FLAG_NOTRACE)
        return false;                                                   // no-trace seam
    // The seam over the image too, and ABSOLUTE like the target's own bit: no
    // cap holder debugs a Proc that shares an address space with a NOTRACE one,
    // because driving the sharer drives the sealed image. Read after the axes so
    // the CAP_HOSTOWNER / CAP_DEBUG arms cannot buy through it either.
    if (image.flags & PROC_FLAG_NOTRACE)               return false;
    return true;
}

// The locking form, for the kernel tests: the image join needs g_proc_table_lock,
// which every /proc gate site already holds (they run inside proc_for_each and
// call the _locked form directly).
#ifdef KERNEL_TESTS
bool devproc_debug_authorized(const struct Proc *caller, const struct Proc *target) {
    irq_state_t s = proc_table_lock_acquire();
    bool ok = devproc_debug_authorized_locked(caller, target);
    proc_table_lock_release(s);
    return ok;
}
#endif

// May `caller` see where `target`'s code aliases lie (format_maps)? Debug
// authority over it, or the target itself: the reflexive case is stated rather
// than left to the I-39 predicate, which refuses a NOTRACE Proc even to itself,
// and a Proc reading its own layout discloses it to no one.
// PRECONDITION: g_proc_table_lock is held (the image join).
static bool devproc_maps_code_visible_locked(const struct Proc *caller,
                                             const struct Proc *target) {
    if (!caller || !target) return false;
    return caller == target || devproc_debug_authorized_locked(caller, target);
}

// The kernel tests' entry: takes the lock the image join needs.
#ifdef KERNEL_TESTS
bool devproc_maps_code_visible(const struct Proc *caller, const struct Proc *target) {
    irq_state_t s = proc_table_lock_acquire();
    bool ok = devproc_maps_code_visible_locked(caller, target);
    proc_table_lock_release(s);
    return ok;
}
#endif

// =============================================================================
// 8a-1b-gamma: /proc/<pid>/mem -- cross-Proc user-memory RW (I-39; DEBUG-FS 4.5).
// =============================================================================

// True iff every non-EXITING thread of `target` is parked on its OWN debug_rendez
// with on_cpu==false -- the "fully stopped" predicate a coherent cross-Proc
// mem/reg access relies on (specs/debug_stop.tla NoEL0AfterStopped). Caller holds
// target->threads_lock (the p->threads walk is stable under it -- both mutators,
// thread_free and thread_reap_dead, hold it); reads rendez_blocked_on under each
// peer's wait_lock (the
// same lock the park's register-then-observe takes, so it never sees a thread
// about to proceed to EL0), then the #788 spin-until-off_cpu read (a thread
// mid-cpu_switch_context still reads on_cpu==true until it fully deschedules).
// #133: is ONE peer SETTLED in its debug park? The decision, extracted pure so
// it is assertable without building a Thread -- the walk below is plumbing.
//
// All three terms are load-bearing, and the third was missing until #133:
//
//   registered  rendez_blocked_on == &debug_rendez -- it is in the park at all.
//   !on_cpu     not mid-switch / not executing; its ctx is not being written.
//   SLEEPING    it has not been WOKEN. This is the one that distinguishes a
//               thread parked RIGHT NOW from one whose park is STALE.
//
// The stale case, which is the whole bug: wake_rendez_waiter sets
// state = THREAD_RUNNABLE and ready()s the thread but DELIBERATELY leaves
// rendez_blocked_on set (sched.c -- only the OWNING thread may clear it, so the
// group-terminate cascade can read it under wait_lock). So between a resume's
// wakeup and the thread actually being dispatched, `registered` is TRUE and
// `on_cpu` is FALSE -- the first two terms both hold on a thread that is on its
// way OUT of the park. Without the state term the caller reads "fully stopped"
// there, and the read that follows lands after the thread has been dispatched
// and cleared rendez_blocked_on but before it re-parks: EPERM out of nowhere.
//
// That is exactly what the step path warns about at its own call site ("would
// return prematurely on the STALE parked state"); it escapes by polling
// debug_stop_req, which a stop caller cannot use because it SETS that flag
// before waiting. The state term works for both.
//
// This can only turn a TRUE into a FALSE, so it is safe on a privilege surface
// by construction: nothing becomes newly readable. And it converges -- a
// RUNNABLE peer gets dispatched, re-checks its cond, and (if the stop still
// holds) re-registers as SLEEPING, so the caller's poll terminates.
VISIBLE_IF_KERNEL_TESTS
bool devproc_park_state_is_settled(bool registered, bool on_cpu, int state) {
    return registered && !on_cpu && state == THREAD_SLEEPING;
}

VISIBLE_IF_KERNEL_TESTS
bool devproc_all_threads_parked(struct Proc *target) {
    ASSERT_TL_HELD(target);
    for (struct Thread *peer = target->threads; peer; peer = peer->next_in_proc) {
        if (peer->state == THREAD_EXITING) continue;   // dying -- need not park
        irq_state_t ws = spin_lock_irqsave(&peer->wait_lock);
        bool registered = (peer->rendez_blocked_on == &peer->debug_rendez);
        spin_unlock_irqrestore(&peer->wait_lock, ws);
        // on_cpu and state are both written outside wait_lock (state under
        // r->lock by wake_rendez_waiter, on_cpu by the switch path), so both are
        // atomic loads rather than lock-protected reads -- a racy sample either
        // way, and safe in the same direction: a sample that catches a peer
        // mid-transition reports NOT settled, and the caller polls again.
        if (!devproc_park_state_is_settled(
                registered,
                __atomic_load_n(&peer->on_cpu, __ATOMIC_ACQUIRE),
                (int)__atomic_load_n(&peer->state, __ATOMIC_ACQUIRE)))
            return false;
    }
    return true;
}

// The mem/reg access gate (I-39 + stopped-only, DEBUG-FS 3): the target is ALIVE,
// a debugger stop is pending, AND every thread is parked. The _locked form's
// caller holds g_proc_table_lock AND target->threads_lock; the plain form takes
// the latter, for a caller that uses no Thread * afterwards -- what it found
// stays true while g_proc_table_lock is held, since a resume and a death both
// need that lock and a parked target has no running thread to spawn or reap.
// (A ZOMBIE/dying target is refused -- its pgtable_root may be torn down; its
// memory is meaningless to inspect.)
//
// PTY-1f: DELIBERATELY reads debug_stop_req ONLY -- a job-stopped Proc
// (job_stop_req, the second stop owner) is NOT debugger-stopped: its threads
// park on the same debug_rendez, but the mem/regs/wait surface keys on the
// DEBUG owner axis (I-39's attach + stop protocol; a Ctrl-Z'd process must
// not become debugger-readable by whoever holds a ctl fd without issuing the
// debug stop). A debugger stopping an already-job-parked target sets
// debug_stop_req and finds the threads already parked -> fully-stopped
// immediately; correct and cheap. Do NOT generalize this read to
// proc_stop_requested.
static bool devproc_target_fully_stopped_locked(struct Proc *target) {
    ASSERT_TL_HELD(target);
    if (target->state != PROC_STATE_ALIVE) return false;
    if (__atomic_load_n(&target->debug_stop_req, __ATOMIC_ACQUIRE) == 0) return false;
    // 8a-1c holotype F1: a group-terminating target is DYING, not debug-stopped.
    // Its threads transition to THREAD_EXITING and run their exit path
    // (thread_exit_self -> the final sched(), which WRITES t->ctx WITHOUT
    // g_proc_table_lock -- proc.c). devproc_all_threads_parked SKIPS EXITING
    // peers, so without this a dying target reads "fully stopped" and the reg/
    // kstack readers (which read the focus thread's t->ctx) would race the
    // non-settled dying thread (a torn read; bounded to no-UAF only because the
    // reader holds threads_lock, pinning the Thread alive). Death wins: a
    // target with a pending group_exit_msg is never fully-stopped. Serialized
    // with proc_group_terminate's set (it holds both locks).
    if (__atomic_load_n(&target->group_exit_msg, __ATOMIC_ACQUIRE) != NULL) return false;
    // An exec's doomed threads are EXITING on the same exit path, and its
    // claim is set under threads_lock, held here (ARCH 7.3.3).
    if (__atomic_load_n(&target->exec_task, __ATOMIC_ACQUIRE) != NULL) return false;
    return devproc_all_threads_parked(target);
}

static bool devproc_target_fully_stopped(struct Proc *target) {
    irq_state_t ts = proc_threads_lock(target);
    bool stopped = devproc_target_fully_stopped_locked(target);
    proc_threads_unlock(target, ts);
    return stopped;
}

// The g_proc_table_lock hold spans the resolve + gate + walk + copy, so the
// per-op copy is clamped: the debugger loops for a larger range (a rare debug
// path, not a hot one). One page keeps the global-lock hold to a page-copy.
#define DEBUG_MEM_CHUNK  ((long)4096)

// The hold never waits for the target space's lock, which a sharing (RFMEM)
// sibling's fork holds across a whole clone (DEBUG-FS-DESIGN 3.2): a walk that
// finds it busy pins the space, and the caller waits outside and walks again.
// After this many busy walks the copy answers EBUSY (vote 134).
#define DEBUG_MEM_TRIES  8u

struct devproc_mem_ctx {
    int          target_pid;
    struct Proc *caller;
    u64          vaddr;      // the target user VA (= the Dev off)
    void        *kbuf;       // the kernel staging buffer (syscall-bounced)
    long         len;        // clamped to <= DEBUG_MEM_CHUNK
    bool         is_write;
    long         result;     // >=0 bytes moved (short at a hole/RO), -T_E_ACCES refused, -1 not-found / not stopped
    struct AddrSpace *busy;  // its lock was held: pinned here, waited for and unpinned by the caller
};

// Resolve + I-39 gate + stopped-only gate + the cross-Proc copy, all in one
// g_proc_table_lock hold (proc_for_each), which keeps the target stopped (a
// resume and a death both need it) and alive (no reap-UAF of pgtable_root).
// mmu_cross_proc_read/write take no sleeping lock (a direct-map memcpy). The
// space's lock nests below the table lock but is only TRIED here: the hold
// is global, and its holder may be doing a long walk.
static int devproc_mem_walk_cb(struct Proc *target, void *arg) {
    struct devproc_mem_ctx *m = (struct devproc_mem_ctx *)arg;
    if (target->pid != m->target_pid) return 0;   // keep walking
    devproc_mem_test_found(target);
    if (target == kproc())                              { m->result = -T_E_ACCES; return 1; }
    if (!devproc_debug_authorized_locked(m->caller, target))   { m->result = -T_E_ACCES; return 1; }  // I-39
    // The dump seal refuses EXTRACTION, and reading a target's memory is the largest
    // extraction there is (DEBUG-FS-DESIGN 3.2). A write is CONTROL -- NOTRACE's, via
    // the gate above -- so a NODUMP-only target's debugger may still write it.
    if (!m->is_write
        && devproc_read_sealed(m->caller, target, PQS_MEM)) { m->result = -T_E_ACCES; return 1; }
    if (!devproc_target_fully_stopped(target))          { m->result = -1; return 1; }  // stopped-only

    // Interrupts are already masked (proc_for_each), so the plain try serves.
    // A busy space is pinned -- the target, a live owner, links it under this
    // lock -- and nothing is copied: the caller waits, then judges it all again.
    // A dying target parks for its debugger too, in a wait of its last drops, and has
    // left its space by then: there is nothing to read.
    struct AddrSpace *as = target->as;
    if (!as) { m->result = -1; return 1; }
    if (!spin_trylock(&as->lock)) {
        addrspace_pin(as);
        m->busy = as;
        return 1;
    }
    m->result = m->is_write
        ? mmu_cross_proc_write(as->pgtable_root, m->vaddr, m->kbuf, m->len)
        : mmu_cross_proc_read(as->pgtable_root,  m->vaddr, m->kbuf, m->len);
    spin_unlock(&as->lock);
    // Its own stamp rather than the attach's: this path requires authority and a
    // stopped target, NOT the debug-owner slot, so a caller that never attached
    // can reach it while somebody else holds the target stopped.
    if (m->is_write && m->result > 0) proc_mark_debug_tainted_locked(target);
    return 1;
}

static long devproc_mem_rw(struct Spoor *c, void *buf, long n, s64 off, bool is_write) {
    if (!c || !buf || n < 0) return -1;
    if (off < 0)             return -1;   // VA is non-negative (TTBR0 user-half)
    if (n == 0)              return 0;
    if (n > DEBUG_MEM_CHUNK) n = DEBUG_MEM_CHUNK;   // clamp; the debugger loops

    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;

    struct devproc_mem_ctx m = {
        .target_pid = devproc_qid_pid(&c->qid),
        .caller     = t->proc,
        .vaddr      = (u64)off,
        .kbuf       = buf,
        .len        = n,
        .is_write   = is_write,
        .result     = -1,
    };
    for (u32 tries = 1; ; tries++) {
        m.busy   = NULL;
        m.result = -1;   // a walk that never finds the pid answers -1, whatever the last try left
        proc_for_each(devproc_mem_walk_cb, &m);
        struct AddrSpace *busy = m.busy;
        if (!busy) return m.result;   // -T_E_ACCES refused, -1 not-found / not stopped; else bytes moved (0 = a hole at off)
        // Busy on every try answers EBUSY, never the -1 a debugger reads as
        // "resumed or gone": the target was found stopped each time (vote 134).
        // Under no lock, interrupts on: wait the holder out, then walk again
        // from the resolve -- a resume, a death or a seal may land meanwhile.
        devproc_mem_test_dropped(busy);
        if (tries < DEBUG_MEM_TRIES) {
            spin_lock(&busy->lock);
            spin_unlock(&busy->lock);
            devproc_mem_test_waited(busy);
        }
        addrspace_unpin(busy);        // past the walk: the last pin frees
        if (tries == DEBUG_MEM_TRIES) return -T_E_BUSY;
    }
}

// =============================================================================
// 8a-1b-gamma-2: /proc/<pid>/regs + fpregs -- the stopped target's saved EL0
// register frames (I-39; DEBUG-FS 4.5). Same gate as mem. v1.0 reads the FOCUS
// thread (the M at the stop; below) or, absent one, main (the oldest thread not
// exiting); a per-thread /proc/<pid>/thread/<tid>/ layer is v1.x.
// =============================================================================

// 8c-2 #95: the debug-fs FOCUS thread -- the M whose frame regs/kregs/kstack +
// the step verb report. proc_debug_fault_stop sets p->debug_focus_thread to the
// bp/step/wp-firing M (a Go breakpoint fires on whichever M runs the migrated
// goroutine, NOT main); a manual stop / attach leaves it NULL. The
// pointer is validated against the CURRENT p->threads under p->threads_lock
// (every caller holds it, across the whole use of the result): NO UAF, and the
// load-bearing reason is the lock PIN (#95-audit F1; ARCH 7.3.1), NOT a stop
// gate -- every unlink from p->threads holds this lock and comes before the
// free: thread_reap_dead, which clears a focus naming the thread it frees in
// the same hold, and the joiner and creator frees. A pointer that matches an
// in-list thread is therefore a LIVE struct; this validation loop IS the safety
// net (do NOT delete it as "redundant" -- the 8b settled kstack drops the
// fully-stopped gate, so this loop is the only thing turning a stale/foreign focus
// into a safe fallback). Any mismatch (NULL / a stale-uncleared / a foreign
// pointer) -> main.
//
// The fallback is main, never the list head: p->threads is head-inserted, so the
// head is the NEWEST thread, and one that has exited stays there, EXITING, until
// the resume path of its last switch-out frees it (ARCH 7.3.2), while
// devproc_all_threads_parked skips it. Neither arm returns an
// EXITING thread: apply_regs and the step verb have no EXITING gate of their own
// (a step armed on an exiting thread never fires, and the resume lets the target
// run free). NULL when every thread is exiting; each caller refuses NULL. The
// other gates (on_cpu / a valid trapframe) are re-checked by each caller
// downstream. Visible to the tests so the selection is unit-testable
// (#95-audit F3; the focus-selection leg of devproc.debug_stop_start_resume).
VISIBLE_IF_KERNEL_TESTS
struct Thread *devproc_focus_thread(struct Proc *target) {
    ASSERT_TL_HELD(target);
    struct Thread *focus = __atomic_load_n(&target->debug_focus_thread, __ATOMIC_ACQUIRE);
    if (focus)
        for (struct Thread *th = target->threads; th; th = th->next_in_proc)
            if (th == focus && th->state != THREAD_EXITING)
                return focus;
    return proc_main_thread_locked(target);
}

// The thread a per-thread file names (DEBUG-FS-DESIGN 5h): the live thread
// `tid` of `target`, or NULL once it has exited or left the Proc. Every lookup
// of a thread by tid walks the list under target->threads_lock (ARCH 7.3.1),
// and the caller holds it across its whole use of the result -- the pin
// devproc_focus_thread relies on. An EXITING thread is never returned, for
// devproc_focus_thread's reason: apply_regs and the step verb have no EXITING
// gate of their own. Ids are never reused but by an exec's pid move, which
// happens with the old main already off the list, so one thread answers.
static struct Thread *devproc_tid_thread_locked(struct Proc *target, int tid) {
    ASSERT_TL_HELD(target);
    for (struct Thread *th = target->threads; th; th = th->next_in_proc)
        if (th->tid == tid)
            return th->state == THREAD_EXITING ? NULL : th;
    return NULL;
}

// The thread a debug file reports: the named one for a per-thread file
// (tid >= 0), else the focus, else main.
static struct Thread *devproc_named_thread(struct Proc *target, int tid) {
    return tid >= 0 ? devproc_tid_thread_locked(target, tid)
                    : devproc_focus_thread(target);
}

// Build the target focus thread's regs (the EL0 trapframe at the kstack top) or
// fpregs (t->ctx's saved FP/SIMD) into `out`. Returns the struct size, or 0 on
// failure (no live thread / no kstack). The trapframe is at kstack_base +
// kstack_size - EXCEPTION_CTX_SIZE (the outermost EL0->EL1 KERNEL_ENTRY frame;
// a debug-parked thread always entered from EL0, so it is valid). It is kernel
// memory (TTBR1) -- a plain deref, no cross-Proc walk. Caller holds
// g_proc_table_lock + target->threads_lock (the focus pointer's pin) + has gated
// I-39 + fully-stopped (so on_cpu==false: the frame + ctx are settled, not being
// written by a live cpu_switch_context).
// `raw` admits kregs's kernel half (the CAP_DEBUG/CAP_HOSTOWNER tier; see below).
// `tid` names the thread of a per-thread file; -1 reads the focus, else main.
static long devproc_build_regs(struct Proc *target, int tid, u32 kind, u8 *out, bool raw) {
    struct Thread *th = devproc_named_thread(target, tid);   // 8c-2 #95: the M at the stop (else main)
    // 8a-1c holotype F1 (defense-in-depth): never read an EXITING thread's
    // ctx/trapframe -- it is running its exit path (the final sched() writes
    // t->ctx). devproc_named_thread never selects one, and a user Proc's thread
    // is marked EXITING only under the threads_lock this caller holds, so the
    // state clause is unreachable and no test can redden it: defense in depth
    // only. The witnesses are the selector's (devproc.debug_regs leg c).
    if (!th || th->state == THREAD_EXITING) return 0;

    // 8a-1b-gamma-3: kregs reads t->ctx (the saved KERNEL-side callee-saved
    // frame), NOT the EL0 trapframe, so it needs only a valid thread -- no
    // kstack-size guard. The struct offsets mirror struct Context's GP region
    // (context.h), so this is a verbatim field copy. tpidr_el0 is the EL0 TLS
    // base dlv reads for the Go `g` (DEBUG-FS 4.5); ttbr0 is omitted (a kernel
    // pgtable PA -- info-leak, no debug value).
    //
    // I-16: the kernel half is raw slid state. ctx.lr is the return into sched, so
    // lr minus its link address IS the KASLR slide, and fp/sp/x19..x28 are kernel
    // stack and heap addresses. Like kstack's raw addresses it goes only to the
    // CAP_DEBUG/CAP_HOSTOWNER tier (`raw`); the owner axis -- any user debugging its
    // own program -- gets the TLS base alone, which is all Delve reads here.
    if (kind == PQS_KREGS) {
        struct t_kernel_regs *kr = (struct t_kernel_regs *)out;
        for (size_t i = 0; i < sizeof(*kr); i++) ((u8 *)kr)[i] = 0;
        kr->tpidr_el0 = th->ctx.tpidr_el0;
        if (raw) {
            kr->x[0] = th->ctx.x19; kr->x[1] = th->ctx.x20; kr->x[2] = th->ctx.x21;
            kr->x[3] = th->ctx.x22; kr->x[4] = th->ctx.x23; kr->x[5] = th->ctx.x24;
            kr->x[6] = th->ctx.x25; kr->x[7] = th->ctx.x26; kr->x[8] = th->ctx.x27;
            kr->x[9] = th->ctx.x28;
            kr->fp   = th->ctx.fp;
            kr->lr   = th->ctx.lr;
            kr->sp   = th->ctx.sp;
        }
        return (long)sizeof(struct t_kernel_regs);
    }

    // regs/fpregs read the EL0 trapframe (regs) / the ctx FP block (fpregs) --
    // require a real kstack big enough for the outermost KERNEL_ENTRY frame.
    if (!th->kstack_base || th->kstack_size < EXCEPTION_CTX_SIZE) return 0;

    if (kind == PQS_REGS) {
        // 8a-1c: the EL0-entry trapframe is NOT at a fixed kstack offset (its base
        // is SP_EL1-at-entry - EXCEPTION_CTX_SIZE, which is only kstack_top-288 for
        // a thread's first entry; a running thread's outermost frame sits lower).
        // debug_trapframe was captured from the thread's vector ctx: at the
        // RETURN tail by el0_return_stop_check (a TAIL-parked thread), OR at the
        // EL0-sync ENTRY by exception_sync_lower_el (the #88 fix -- a DETOUR-parked
        // sleeper never reaches the tail while stopped, so its frame is the entry
        // frame). Read THAT. Reached ONLY when the target is fully-stopped (parked
        // on debug_rendez, either way), so it is set + fresh -- do NOT delete the
        // entry-store as redundant: it is the sole source for a syscall-blocked
        // detour-parked thread. Validate it lies within the usable kstack (a NULL /
        // corrupt pointer -> no regs).
        struct exception_context *tf = th->debug_trapframe;
        if (!tf) return 0;
        u64 klo = (u64)(uintptr_t)th->kstack_base + (u64)THREAD_KSTACK_GUARD_SIZE;
        u64 ktop = (u64)(uintptr_t)th->kstack_base + (u64)th->kstack_size;
        u64 tfp  = (u64)(uintptr_t)tf;
        if (tfp < klo || tfp + (u64)EXCEPTION_CTX_SIZE > ktop) return 0;
        struct t_user_regs *ur = (struct t_user_regs *)out;
        for (int i = 0; i < 31; i++) ur->regs[i] = tf->regs[i];
        ur->sp     = tf->sp;      // SP_EL0
        ur->pc     = tf->elr;     // ELR_EL1
        ur->pstate = tf->spsr;    // SPSR_EL1 (read reflects it; write ignores it)
        return (long)sizeof(struct t_user_regs);
    }
    // PQS_FPREGS
    struct t_user_fpregs *uf = (struct t_user_fpregs *)out;
    for (int i = 0; i < 512; i++) uf->vregs[i] = th->ctx.fp_v[i];
    uf->fpsr = th->ctx.fpsr;
    uf->fpcr = th->ctx.fpcr;
    return (long)sizeof(struct t_user_fpregs);
}

// Apply an edited struct back to the target's focus thread. regs: x0..x30, sp
// (SP_EL0), pc (ELR_EL1). pstate (SPSR_EL1) is DELIBERATELY NOT written -- an
// arbitrary SPSR could eret the target to EL1 (privilege escalation), so the
// saved SPSR is kept (step-related SPSR.SS is 8a-2). fpregs: all fields (no
// privilege bits). Caller holds g_proc_table_lock + target->threads_lock + gated
// fully-stopped.
static void devproc_apply_regs(struct Proc *target, int tid, u32 kind, const u8 *in) {
    if (kind == PQS_KREGS) return;   // 8a-1b-gamma-3: kregs is RO (no write path routes here; defensive)
    struct Thread *th = devproc_named_thread(target, tid);   // 8c-2 #95: write the M at the stop (else main)
    if (!th || !th->kstack_base || th->kstack_size < EXCEPTION_CTX_SIZE) return;

    if (kind == PQS_REGS) {
        // 8a-1c: write the RECORDED trapframe (same pointer the read uses -- NOT
        // the fixed kstack_top-288 offset). Validated within the usable kstack.
        struct exception_context *tf = th->debug_trapframe;
        if (!tf) return;
        u64 klo = (u64)(uintptr_t)th->kstack_base + (u64)THREAD_KSTACK_GUARD_SIZE;
        u64 ktop = (u64)(uintptr_t)th->kstack_base + (u64)th->kstack_size;
        u64 tfp  = (u64)(uintptr_t)tf;
        if (tfp < klo || tfp + (u64)EXCEPTION_CTX_SIZE > ktop) return;
        const struct t_user_regs *ur = (const struct t_user_regs *)in;
        for (int i = 0; i < 31; i++) tf->regs[i] = ur->regs[i];
        tf->sp  = ur->sp;    // SP_EL0
        tf->elr = ur->pc;    // ELR_EL1 (resume PC; still EL0 -- SPSR unchanged)
        // tf->spsr LEFT UNCHANGED (the privilege guard).
        return;
    }
    const struct t_user_fpregs *uf = (const struct t_user_fpregs *)in;
    for (int i = 0; i < 512; i++) th->ctx.fp_v[i] = uf->vregs[i];
    th->ctx.fpsr = uf->fpsr;
    th->ctx.fpcr = uf->fpcr;
}

struct devproc_regs_ctx {
    int          target_pid;
    int          tid;       // the per-thread file's thread; -1 = the focus, else main
    struct Proc *caller;
    u32          kind;      // PQS_REGS or PQS_FPREGS
    void        *kbuf;      // the kernel staging buffer
    long         n;
    s64          off;       // byte offset into the register struct
    bool         is_write;
    long         result;    // >=0 bytes moved (0 = off past EOF), -T_E_ACCES refused, -1 not-found / not stopped
};

static long devproc_regs_locked(struct Proc *target, struct devproc_regs_ctx *r);

static int devproc_regs_walk_cb(struct Proc *target, void *arg) {
    struct devproc_regs_ctx *r = (struct devproc_regs_ctx *)arg;
    if (target->pid != r->target_pid) return 0;
    if (target == kproc())                              { r->result = -T_E_ACCES; return 1; }
    if (!devproc_debug_authorized_locked(r->caller, target))   { r->result = -T_E_ACCES; return 1; }  // I-39
    // regs/fpregs/kregs READS are extraction (the dump seal; kregs carries tpidr_el0,
    // an EL0 register); writes are control -- NOTRACE's, through the gate above.
    if (!r->is_write
        && devproc_read_sealed(r->caller, target, r->kind)) { r->result = -T_E_ACCES; return 1; }
    // The focus thread is read and written under target->threads_lock, held
    // from the gate to the end of the copy (ARCH 7.3.1).
    irq_state_t ts = proc_threads_lock(target);
    r->result = devproc_regs_locked(target, r);
    proc_threads_unlock(target, ts);
    // Control of a sharer's REGISTERS is control of the shared image: point its
    // pc at a store and it writes the bytes for you. So a register write taints
    // exactly as a memory write does (an image stamp: g_proc_table_lock state).
    if (r->is_write && r->result > 0) proc_mark_debug_tainted_locked(target);
    return 1;
}

static long devproc_regs_locked(struct Proc *target, struct devproc_regs_ctx *r) {
    if (!devproc_target_fully_stopped_locked(target))   return -1;  // stopped-only

    // Build the current struct, apply the [off,off+n) slice (write) or copy it
    // out (read). The build-overlay-apply write path makes a PARTIAL write use
    // the current bytes for the untouched fields -- and the pstate guard holds
    // regardless of the write's offset (devproc_apply_regs never writes SPSR).
    u8 scratch[sizeof(struct t_user_fpregs)];   // the larger struct (520)
    // I-16: only the CAP tier sees kregs's kernel half. Same acquire-load of caps as
    // devproc_debug_authorized and the kstack reader.
    bool raw = (__atomic_load_n(&r->caller->caps, __ATOMIC_ACQUIRE)
                & (CAP_HOSTOWNER | CAP_DEBUG)) != 0;
    long size = devproc_build_regs(target, r->tid, r->kind, scratch, raw);
    if (size == 0)       return -1;   // no live thread / no kstack
    if (r->off >= size)  return 0;    // off past EOF -> 0
    long avail = size - (long)r->off;
    long cnt = (r->n < avail) ? r->n : avail;
    if (r->is_write) {
        for (long i = 0; i < cnt; i++) scratch[r->off + i] = ((const u8 *)r->kbuf)[i];
        devproc_apply_regs(target, r->tid, r->kind, scratch);
    } else {
        for (long i = 0; i < cnt; i++) ((u8 *)r->kbuf)[i] = scratch[r->off + i];
    }
    return cnt;
}

static long devproc_regs_rw(struct Spoor *c, void *buf, long n, s64 off, bool is_write) {
    if (!c || !buf || n < 0) return -1;
    if (off < 0)             return -1;
    if (n == 0)              return 0;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;

    struct devproc_regs_ctx r = {
        .target_pid = devproc_qid_pid(&c->qid),
        .tid        = devproc_qid_tid(&c->qid),
        .caller     = t->proc,
        .kind       = proc_qid_kind(c->qid.path),
        .kbuf       = buf,
        .n          = n,
        .off        = off,
        .is_write   = is_write,
        .result     = -1,
    };
    proc_for_each(devproc_regs_walk_cb, &r);
    return r.result;
}

// ctl verbs. v1.0: kill / killgrp both terminate the target Proc's thread-
// group (no cross-Proc process groups at v1.0 — a distinct killgrp is a v1.x
// seam). stop / start are scheduler integration (ARCH OPEN Q 7.6.D); other
// tokens are rejected.
enum ctl_verb {
    CTL_VERB_NONE, CTL_VERB_KILL, CTL_VERB_KILLGRP,
    CTL_VERB_ATTACH,   // 8a-1b-alpha: claim the one-debugger slot (I-39-gated; Einuse)
    CTL_VERB_DETACH,   // 8a-1b-alpha: release the slot (owner-fd only) + resume (beta)
    CTL_VERB_STOP,     // 8a-1b-beta: park the target's threads; block until stopped/exit
    CTL_VERB_START,    // 8a-1b-beta: resume the target (non-blocking)
    CTL_VERB_WAITSTOP, // 8a-1b-beta: block until the target is stopped/exits
    CTL_VERB_STEP,     // 8a-2b-2: single-step the focus thread (5h: or `step <tid>`'s) one instruction; block until re-stopped
    CTL_VERB_HWVERIFY, // 8a-2a: arm ("hwverify <hexva>") / disarm ("hwverify off") the self-scoped HW-breakpoint verify
    CTL_VERB_HWBREAK,  // 8a-2b-1: arm a real per-Proc HW breakpoint ("hwbreak <hexva>"; slot-owner + stopped-only)
    CTL_VERB_HWRMBREAK,// 8a-2b-1: disarm a per-Proc HW breakpoint ("hwrmbreak <hexva>")
    CTL_VERB_HWWATCH,  // 8a-2b-3: arm a per-Proc HW watchpoint ("hwwatch <rwx> <hexva> <declen>")
    CTL_VERB_HWRMWATCH,// 8a-2b-3: disarm a per-Proc HW watchpoint ("hwrmwatch <hexva>")
    CTL_VERB_SUSPEND,  // prowl-4: job-control stop (I-26-gated; the UNCONDITIONAL /proc stop, NOT the debug attach-gated `stop`)
    CTL_VERB_RESUME,   // prowl-4: job-control cont (I-26-gated; the /proc `resume`, NOT the debug `start`)
    CTL_VERB_EXITKILL, // 5d (I-39 die-with-launcher): mark this target die-on-debugger-death (slot-owner)
    CTL_VERB_OTHER,
};

// Match the token [s, s+len) against a NUL-terminated literal (no libc).
static bool ctl_tok_eq(const char *s, long len, const char *lit) {
    long i = 0;
    while (lit[i]) { if (i >= len || s[i] != lit[i]) return false; i++; }
    return i == len;
}

// Parse the leading whitespace-delimited verb token from a ctl write.
static enum ctl_verb parse_ctl_verb(const char *s, long n) {
    if (!s || n <= 0) return CTL_VERB_NONE;
    long i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    long start = i;
    while (i < n && s[i] != ' '  && s[i] != '\t' && s[i] != '\n' &&
                    s[i] != '\r' && s[i] != '\0') i++;
    long len = i - start;
    if (len == 0)                              return CTL_VERB_NONE;
    if (ctl_tok_eq(s + start, len, "kill"))    return CTL_VERB_KILL;
    if (ctl_tok_eq(s + start, len, "killgrp")) return CTL_VERB_KILLGRP;
    if (ctl_tok_eq(s + start, len, "attach"))   return CTL_VERB_ATTACH;
    if (ctl_tok_eq(s + start, len, "detach"))   return CTL_VERB_DETACH;
    if (ctl_tok_eq(s + start, len, "stop"))     return CTL_VERB_STOP;
    if (ctl_tok_eq(s + start, len, "start"))    return CTL_VERB_START;
    if (ctl_tok_eq(s + start, len, "waitstop")) return CTL_VERB_WAITSTOP;
    if (ctl_tok_eq(s + start, len, "step"))     return CTL_VERB_STEP;
    if (ctl_tok_eq(s + start, len, "hwverify")) return CTL_VERB_HWVERIFY;
    if (ctl_tok_eq(s + start, len, "hwbreak"))  return CTL_VERB_HWBREAK;
    if (ctl_tok_eq(s + start, len, "hwrmbreak")) return CTL_VERB_HWRMBREAK;
    if (ctl_tok_eq(s + start, len, "hwwatch"))  return CTL_VERB_HWWATCH;
    if (ctl_tok_eq(s + start, len, "hwrmwatch")) return CTL_VERB_HWRMWATCH;
    if (ctl_tok_eq(s + start, len, "suspend"))  return CTL_VERB_SUSPEND;
    if (ctl_tok_eq(s + start, len, "resume"))   return CTL_VERB_RESUME;
    if (ctl_tok_eq(s + start, len, "exitkill")) return CTL_VERB_EXITKILL;
    return CTL_VERB_OTHER;
}

// 8a-2a: parse the hwverify argument -- the token after "hwverify". Returns:
//   HWVERIFY_ARG_OFF  = "off"    -> disarm
//   HWVERIFY_ARG_VA   = "0x..."  -> arm at *va_out (hex, user-half; caller bounds)
//   HWVERIFY_ARG_BAD  = missing / malformed
// The VA parse is a bounded hex scan of the second whitespace-delimited token;
// no libc, no allocation.
enum hwverify_arg { HWVERIFY_ARG_BAD, HWVERIFY_ARG_OFF, HWVERIFY_ARG_VA };
static enum hwverify_arg parse_hwverify_arg(const char *s, long n, u64 *va_out) {
    if (!s || n <= 0) return HWVERIFY_ARG_BAD;
    long i = 0;
    // skip the verb token
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    while (i < n && s[i] != ' '  && s[i] != '\t' && s[i] != '\n' &&
                    s[i] != '\r' && s[i] != '\0') i++;
    // skip the separator
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    long start = i;
    while (i < n && s[i] != ' '  && s[i] != '\t' && s[i] != '\n' &&
                    s[i] != '\r' && s[i] != '\0') i++;
    long len = i - start;
    if (len == 0) return HWVERIFY_ARG_BAD;
    if (ctl_tok_eq(s + start, len, "off")) return HWVERIFY_ARG_OFF;
    // hex VA, optionally 0x-prefixed
    const char *p = s + start;
    long j = 0;
    if (len >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) j = 2;
    if (j >= len) return HWVERIFY_ARG_BAD;   // "0x" with no digits
    u64 v = 0;
    for (; j < len; j++) {
        char c = p[j];
        u64 d;
        if (c >= '0' && c <= '9') d = (u64)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u64)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u64)(c - 'A' + 10);
        else return HWVERIFY_ARG_BAD;
        if (v > (~0ull >> 4)) return HWVERIFY_ARG_BAD;   // overflow guard
        v = (v << 4) | d;
    }
    *va_out = v;
    return HWVERIFY_ARG_VA;
}

// 8a-2b: parse the bare hex VA of a "hwbreak <hexva>" / "hwrmbreak <hexva>" write.
// Delegates to the hwverify scan (verb-skip + separator + optional-0x hex +
// overflow guard); a numeric token yields the VA, and "off" (not a VA) is
// correctly rejected. Returns true + *va_out on success.
// `step`'s optional operand (DEBUG-FS-DESIGN 5h): the tid of the thread to step.
// *tid_out is -1 when there is none -- the focus, else main, as before. A
// decimal under the walk's rules (parse_decimal: no leading zero, at most
// 2^31 - 1) names a thread; anything else after the verb refuses the write.
static bool parse_ctl_step_tid(const char *s, long n, int *tid_out) {
    *tid_out = -1;
    long i = 0;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    while (i < n && s[i] != ' '  && s[i] != '\t' && s[i] != '\n' &&
                    s[i] != '\r' && s[i] != '\0') i++;            // the verb
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i >= n || s[i] == '\n' || s[i] == '\r' || s[i] == '\0') return true;
    long start = i;
    u64 v = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        v = v * 10 + (u64)(s[i] - '0');
        if (v > 0x7fffffffu) return false;
        i++;
    }
    long len = i - start;
    if (len == 0 || (len > 1 && s[start] == '0')) return false;
    while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
    if (i < n && s[i] != '\n' && s[i] != '\r' && s[i] != '\0') return false;
    *tid_out = (int)v;
    return true;
}

static bool parse_ctl_hexva(const char *s, long n, u64 *va_out) {
    u64 v = 0;
    if (parse_hwverify_arg(s, n, &v) != HWVERIFY_ARG_VA) return false;
    *va_out = v;
    return true;
}

// 8a-2b-3: parse "hwwatch <rwx> <hexaddr> <declen>". *flags = DEBUG_WP_R|W from the
// rwx token ('r'/'w' chars, at least one), *addr = the hex VA (optional 0x), *len =
// the decimal region length 1..8. Returns false on any missing/malformed token.
// Self-contained bounded scan (no libc, no allocation); mirrors parse_hwverify_arg.
static bool parse_ctl_hwwatch(const char *s, long n, u8 *flags, u64 *addr, u32 *len) {
    if (!s || n <= 0) return false;
    long i = 0;
    long ts[4], tl[4];   // token [start,len) for verb + 3 args
    for (int k = 0; k < 4; k++) {
        while (i < n && (s[i] == ' ' || s[i] == '\t')) i++;
        ts[k] = i;
        while (i < n && s[i] != ' '  && s[i] != '\t' && s[i] != '\n' &&
                        s[i] != '\r' && s[i] != '\0') i++;
        tl[k] = i - ts[k];
    }
    if (tl[1] == 0 || tl[2] == 0 || tl[3] == 0) return false;   // tl[0] = the verb (already matched)

    // rwx (token 1): 'r'/'w' (case-insensitive); at least one, no other char.
    u8 f = 0;
    for (long k = 0; k < tl[1]; k++) {
        char c = s[ts[1] + k];
        if (c == 'r' || c == 'R') f |= DEBUG_WP_R;
        else if (c == 'w' || c == 'W') f |= DEBUG_WP_W;
        else return false;
    }
    if (f == 0) return false;

    // hexaddr (token 2): optional 0x prefix, then hex digits, overflow-guarded.
    const char *p = s + ts[2];
    long pl = tl[2], j = 0;
    if (pl >= 2 && p[0] == '0' && (p[1] == 'x' || p[1] == 'X')) j = 2;
    if (j >= pl) return false;   // "0x" with no digits
    u64 a = 0;
    for (; j < pl; j++) {
        char c = p[j];
        u64 d;
        if (c >= '0' && c <= '9') d = (u64)(c - '0');
        else if (c >= 'a' && c <= 'f') d = (u64)(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') d = (u64)(c - 'A' + 10);
        else return false;
        if (a > (~0ull >> 4)) return false;   // overflow guard
        a = (a << 4) | d;
    }

    // declen (token 3): 1..8 decimal.
    const char *q = s + ts[3];
    long ql = tl[3];
    u32 l = 0;
    for (long k = 0; k < ql; k++) {
        char c = q[k];
        if (c < '0' || c > '9') return false;
        l = l * 10u + (u32)(c - '0');
        if (l > 8u) return false;   // clamp early -- v1.0 supports 1..8 bytes
    }
    if (l == 0u) return false;

    *flags = f;
    *addr = a;
    *len = l;
    return true;
}

// proc_for_each context for the kill walk. result: 0 = target pid not found
// (cb never matched), +1 = killed, -T_E_ACCES = refused (kproc included), -1 = not-ALIVE.
struct devproc_kill_ctx {
    int          target_pid;
    struct Proc *caller;
    int          result;
};

// Resolve + authorize + terminate, all under g_proc_table_lock (proc_for_each
// holds it throughout). The target is ALIVE under the lock, so no reap-UAF;
// proc_group_terminate is safe under the lock (it takes only torpor / rendez /
// cs locks, all below g_proc_table_lock) — the audited postnote_walk_cb idiom
// (kernel/syscall.c). Both verbs dispatch via proc_group_terminate uniformly:
// post-#811 it is the only termination primitive whose death-wake is total (a
// single-thread target blocked in a non-notes sleep would not wake on a bare
// note post). Refuse non-ALIVE targets (no consumer; mirrors postnote R2-F9).
static int devproc_kill_walk_cb(struct Proc *target, void *arg) {
    struct devproc_kill_ctx *k = (struct devproc_kill_ctx *)arg;
    if (target->pid != k->target_pid)                return 0;   // keep walking
    // kproc (the kernel proc, pid 0) is unkillable -- terminating it would take
    // down the kernel. Refuse regardless of caller authority, BEFORE the
    // authority check (a CAP_KILL holder cannot kill the kernel either).
    if (target == kproc())                         { k->result = -T_E_ACCES; return 1; }
    // Authority before liveness: the other order answers an unauthorized caller
    // -1 for a ZOMBIE and EACCES for an ALIVE target, a liveness bit about a Proc
    // whose status it may not read (the none wall).
    if (!devproc_kill_authorized(k->caller, target)) { k->result = -T_E_ACCES; return 1; }
    if (target->state != PROC_STATE_ALIVE)         { k->result = -1; return 1; }
    proc_group_kill(target);
    k->result = 1;
    return 1;
}

// prowl-4: job-control suspend/resume via /proc/<pid>/ctl -- the monitor's pause
// (the Plan-9 `stop`/`start` analog on Thylacine's job_stop_req machinery, the
// SIGTSTP/SIGCONT path of PROWL-DESIGN.md 4.3). Resolve + authorize + apply, all
// under g_proc_table_lock (proc_for_each). Authority is the SAME I-26 two-axis
// gate as kill (devproc_kill_authorized: owner OR CAP_HOSTOWNER/CAP_KILL) --
// stopping is strictly weaker than the killing that gate already permits, so NO
// new authority and NO new invariant (composes I-26). Refuse kproc + non-ALIVE
// targets BEFORE the authority check (a CAP_KILL holder cannot suspend the
// kernel). The stop is UNCONDITIONAL (proc_job_stop_proc posts no note + runs no
// catchability gate) -- the target cannot catch a /proc suspend, exactly as it
// cannot catch a /proc kill. This is DISTINCT from the debug `stop`/`start` verbs
// (8a-1b): those require a debugger attach slot + set debug_stop_req; suspend/
// resume need no attach + set job_stop_req (I-20's second stop owner -- the two
// compose per StopCompatI39).
struct devproc_job_ctx {
    int          target_pid;
    struct Proc *caller;
    bool         resume;      // false = suspend (job-stop), true = resume (job-cont)
    int          result;      // 0 = pid not found, +1 = applied, -T_E_ACCES = refused (kproc included), -1 = not-ALIVE
};
static int devproc_job_walk_cb(struct Proc *target, void *arg) {
    struct devproc_job_ctx *j = (struct devproc_job_ctx *)arg;
    if (target->pid != j->target_pid)                return 0;   // keep walking
    if (target == kproc())                         { j->result = -T_E_ACCES; return 1; }
    if (!devproc_kill_authorized(j->caller, target)) { j->result = -T_E_ACCES; return 1; }   // before liveness, as kill
    if (target->state != PROC_STATE_ALIVE)         { j->result = -1; return 1; }
    if (j->resume) proc_job_cont_proc(target);
    else           proc_job_stop_proc(target);
    j->result = 1;
    return 1;
}

// =============================================================================
// ctl attach / detach — the one-debugger slot (8a-1b; I-39, DEBUG-FS §7.2).
// =============================================================================
//
// The debug attach slot is p->debug_owner: the /proc/<pid>/ctl Spoor that holds
// the debugger's claim (an identity token only — never dereferenced). Guarded
// by g_proc_table_lock; all of attach / detach / the ctl-fd-close release run
// under proc_for_each, so the claim + Einuse check + release are serialized (no
// atomic needed). This is the FOUNDATION: 8a-1b-beta makes the release ALSO
// resume threads parked on the debugger rendez (the model's ReleaseSlot wake) —
// at v1.0-alpha nothing parks yet, so release is a bare slot clear.

// proc_for_each context for the attach/detach walk. result: 0 = target pid not
// found, +1 = success, -T_E_ACCES = refused, -1 = Einuse / not-ALIVE / not-the-owner.
struct devproc_debug_ctx {
    int           target_pid;
    struct Proc  *caller;
    struct Spoor *ctl;         // the caller's ctl Spoor — the attach slot token
    enum ctl_verb verb;        // CTL_VERB_ATTACH or CTL_VERB_DETACH
    int           result;
};

static int devproc_debug_walk_cb(struct Proc *target, void *arg) {
    struct devproc_debug_ctx *d = (struct devproc_debug_ctx *)arg;
    if (target->pid != d->target_pid) return 0;   // keep walking

    if (d->verb == CTL_VERB_ATTACH) {
        // The I-39 gate (kproc / NOTRACE / owner-or-CAP_DEBUG), then a non-ALIVE
        // target, then Einuse: a non-NULL slot is already claimed. Authority first,
        // as kill, so a refused caller learns nothing of the target's liveness; the
        // wait scan already asks the gate of a dying target.
        if (!devproc_debug_authorized_locked(d->caller, target)) { d->result = -T_E_ACCES; return 1; }
        if (target->state != PROC_STATE_ALIVE)            { d->result = -1; return 1; }
        if (target->debug_owner != NULL)                  { d->result = -1; return 1; }  // Einuse
        // The claim is what taints, not the first write, and the difference is
        // the point: an attach IS the authority to stop, step and rewrite this
        // image at will, so by the time a write appears the target has already
        // been under someone else's control. Stamped across the image, before
        // the slot is taken, so no window exists in which the target is owned
        // but not yet marked.
        proc_mark_debug_tainted_locked(target);
        target->debug_owner = d->ctl;              // claim (under g_proc_table_lock)
        target->debug_exitkill = false;            // 5d: a fresh slot starts unmarked (the debugger sends `exitkill` iff it LAUNCHED this target)
        spoor_flag_set(d->ctl, CDEBUGOWNER);       // gate the close-hook release (atomic: `flag` is RMW'd cross-domain -- fcntl CNONBLOCK under a table lock)
        d->result = 1;
        return 1;
    }

    // CTL_VERB_DETACH: release iff THIS ctl Spoor owns the slot (identity match,
    // so a stranger's detach or a stale post-reap detach is a clean -1 / no-op).
    if (target->debug_owner == d->ctl) {
        target->debug_owner = NULL;                // release
        target->debug_exitkill = false;            // 5d: an EXPLICIT detach RESUMES (the debugger's deliberate choice; it would send `kill` to terminate) -- clear the die-with-launcher mark so the release below resumes
        // 8a-2b-1: disarm every breakpoint (bp_count=0) BEFORE the resume, so the
        // resumed threads reload an EMPTY table (their next ctx-switch-IN) and do
        // not re-trap on an orphaned bp. Safe whether the target is stopped (the
        // resume's switch-IN clears MDE) or running (a stale-fire is caught benign
        // by hwdebug_breakpoint_from_el0). The table stays allocated (freed at
        // proc_free) so the ctx-switch reader never derefs freed memory.
        hwdebug_bp_clear_all(target->debug_hw);
        hwdebug_wp_clear_all(target->debug_hw);    // 8a-2b-3: likewise the watchpoints
        // A pending step dies with the slot, as at a whole-Proc stop: left
        // armed, the focus thread's step trap would stop the target for whoever
        // attached next (a spurious step EC after this is benign).
        irq_state_t ts = proc_threads_lock(target);
        proc_debug_cancel_steps_locked(target);
        proc_threads_unlock(target, ts);
        // 5f: an explicit detach is the debugger's choice to run the target, so
        // it releases a birth hold too (before the resume's wake). The IMPLICIT
        // release -- the ctl fd closing without detach -- deliberately does not
        // (devproc_debug_release_cb): the hold is the spawner's, not the slot's.
        proc_birth_hold_release_locked(target);
        proc_debug_resume(target);                 // 8a-1b-beta: clear the stop + wake parked threads (ReleaseSlot -> NoStrand)
        d->result = 1;
    } else {
        d->result = -1;
    }
    return 1;
}

// =============================================================================
// ctl run-control -- stop / start / waitstop (8a-1b-beta; I-39, DEBUG-FS §4.3).
// =============================================================================
//
// Run-control verbs require the caller's ctl fd to OWN the attach slot
// (target->debug_owner == c) -- attach first (I-39-gated), then control. This
// slot-ownership gate is STRICTER than the attach gate: only the attached
// debugger drives the run state, so a stranger who could attach (but hasn't)
// cannot stop/start/resume a target another debugger owns.

enum debug_runctl { DBG_RC_STOP, DBG_RC_START, DBG_RC_WAITSTOP, DBG_RC_EXITKILL };

struct devproc_runctl_ctx {
    int                target_pid;
    struct Spoor      *ctl;      // must == target->debug_owner (slot ownership)
    enum debug_runctl  op;
    int                result;   // 0 not found, +1 ok, -1 not-owner
};

// Resolve + slot-owner-check + (STOP) deliver / (START) resume, all under
// g_proc_table_lock (proc_for_each holds it). proc_debug_stop_deliver /
// proc_debug_resume take no sleeping lock (a flag store + smp_resched_others /
// a per-peer wait_lock wake), so both are safe under the lock -- the audited
// devproc_kill_walk_cb idiom. WAITSTOP mutates nothing here (the block is
// outside the lock, in devproc_debug_wait_stopped).
static int devproc_runctl_walk_cb(struct Proc *target, void *arg) {
    struct devproc_runctl_ctx *rc = (struct devproc_runctl_ctx *)arg;
    if (target->pid != rc->target_pid) return 0;   // keep walking
    if (target->debug_owner != rc->ctl) { rc->result = -1; return 1; }  // not the slot owner
    switch (rc->op) {
        // DEBUG-FS-DESIGN 5f, the birth hold. STOP converts a held target:
        // deliver first, then convert, so the birth park -- which reads the
        // hold before the stop flags -- always sees one of them and the child
        // never runs in between (the conversion refuses without a pending stop,
        // so the reverse order leaves the child held). START releases: clear
        // first, so the resume's wake finds the hold already gone.
        case DBG_RC_STOP:
            proc_debug_stop_deliver(target);
            proc_birth_hold_convert_locked(target);
            break;
        case DBG_RC_START:
            proc_birth_hold_release_locked(target);
            proc_debug_resume(target);
            break;
        case DBG_RC_WAITSTOP: break;   // no mutation; the block is outside the lock
        // 5d EXITKILL (I-39 die-with-launcher): mark the target killed-on-debugger-
        // death. Just records intent (a plain store under g_proc_table_lock,
        // serialized with the release-cb's read); the debugger sends it right after
        // attaching a child it LAUNCHED. Slot-owner gate only (like stop/start) -- the
        // debugger already passed the I-39 attach gate; no stopped-only requirement.
        case DBG_RC_EXITKILL: target->debug_exitkill = true;   break;
    }
    rc->result = 1;
    return 1;
}

// =============================================================================
// ctl HW breakpoints -- hwbreak / hwrmbreak (8a-2b-1; I-39, DEBUG-FS section 5).
// =============================================================================
//
// Arm/disarm a real per-Proc hardware breakpoint at a user VA. Gated like the
// run-control verbs (the caller's ctl fd must OWN the attach slot) PLUS the I-39
// two-axis re-check (a hardware-arming write) PLUS stopped-only (the target's
// threads are all parked -> no CPU is running a target thread -> the per-Proc bp
// table is quiescent, so the ctx-switch install reader never races the mutation;
// and Delve arms breakpoints on a stopped process). The lazy debug_hw table is
// pre-allocated by the caller OUTSIDE g_proc_table_lock (kzalloc may not run
// under the spinlock) and installed here if the target has none yet.
struct devproc_hwbp_ctx {
    int              target_pid;
    struct Proc     *caller;    // I-39 re-check
    struct Spoor    *ctl;       // must == target->debug_owner (slot ownership)
    bool             add;       // true = hwbreak, false = hwrmbreak
    u64              va;
    struct debug_hw *spare;     // pre-allocated table (add only); NULLed if installed
    int              result;    // 0 not found, +1 ok, -T_E_ACCES refused, -1 full / not-present / not-stopped / not the slot owner
};
static int devproc_hwbp_walk_cb(struct Proc *target, void *arg) {
    struct devproc_hwbp_ctx *h = (struct devproc_hwbp_ctx *)arg;
    if (target->pid != h->target_pid) return 0;                                    // keep walking
    if (target == kproc())                            { h->result = -T_E_ACCES; return 1; } // undebuggable
    if (!devproc_debug_authorized_locked(h->caller, target)) { h->result = -T_E_ACCES; return 1; } // I-39
    if (target->debug_owner != h->ctl)                { h->result = -1; return 1; } // slot owner
    if (!devproc_target_fully_stopped(target))        { h->result = -1; return 1; } // stopped-only (quiescent)

    if (h->add) {
        struct debug_hw *hw = target->debug_hw;
        if (!hw) {
            hw = h->spare;
            if (!hw) { h->result = -1; return 1; }   // pre-alloc failed -> ENOMEM-ish
            h->spare = NULL;                         // consumed -- caller must not free it
            __atomic_store_n(&target->debug_hw, hw, __ATOMIC_RELEASE);
        }
        h->result = hwdebug_bp_add(hw, h->va) ? 1 : -1;   // -1 = table full or already armed
    } else {
        struct debug_hw *hw = target->debug_hw;
        h->result = (hw && hwdebug_bp_remove(hw, h->va)) ? 1 : -1;   // -1 = not present
    }
    return 1;
}

// =============================================================================
// ctl HW watchpoints -- hwwatch / hwrmwatch (8a-2b-3; I-39, DEBUG-FS section 5).
// =============================================================================
//
// The watchpoint twin of the hwbreak/hwrmbreak path: same gates (slot owner + the
// I-39 re-check + stopped-only so the per-Proc wp table is quiescent against the
// ctx-switch reader) + the same lazy debug_hw pre-alloc discipline (kzalloc OUTSIDE
// g_proc_table_lock; the spare is installed here iff the target has no table yet).
struct devproc_hwwatch_ctx {
    int              target_pid;
    struct Proc     *caller;    // I-39 re-check
    struct Spoor    *ctl;       // must == target->debug_owner (slot ownership)
    bool             add;       // true = hwwatch, false = hwrmwatch
    u64              va;
    u32              len;        // 1..8 (add only)
    u8               flags;      // DEBUG_WP_R|W (add only)
    struct debug_hw *spare;     // pre-allocated table (add only); NULLed if installed
    int              result;    // 0 not found, +1 ok, -T_E_ACCES refused, -1 full / bad / not-present / not-stopped / not the slot owner
};
static int devproc_hwwatch_walk_cb(struct Proc *target, void *arg) {
    struct devproc_hwwatch_ctx *h = (struct devproc_hwwatch_ctx *)arg;
    if (target->pid != h->target_pid) return 0;                                    // keep walking
    if (target == kproc())                            { h->result = -T_E_ACCES; return 1; } // undebuggable
    if (!devproc_debug_authorized_locked(h->caller, target)) { h->result = -T_E_ACCES; return 1; } // I-39
    if (target->debug_owner != h->ctl)                { h->result = -1; return 1; } // slot owner
    if (!devproc_target_fully_stopped(target))        { h->result = -1; return 1; } // stopped-only (quiescent)

    if (h->add) {
        struct debug_hw *hw = target->debug_hw;
        if (!hw) {
            hw = h->spare;
            if (!hw) { h->result = -1; return 1; }   // pre-alloc failed -> ENOMEM-ish
            h->spare = NULL;                         // consumed -- caller must not free it
            __atomic_store_n(&target->debug_hw, hw, __ATOMIC_RELEASE);
        }
        h->result = hwdebug_wp_add(hw, h->va, h->len, h->flags) ? 1 : -1;   // -1 = full / dup / bad region
    } else {
        struct debug_hw *hw = target->debug_hw;
        h->result = (hw && hwdebug_wp_remove(hw, h->va)) ? 1 : -1;   // -1 = not present
    }
    return 1;
}

// =============================================================================
// ctl single-step -- step (8a-2b-2; I-39, DEBUG-FS section 5.5).
// =============================================================================
//
// Arm the arm64 SS machine on the target's FOCUS thread and resume for exactly ONE
// EL0 instruction. Gated like the run-control verbs (slot owner) + the I-39
// re-check + stopped-only (the target's threads are parked, so the focus
// thread's trapframe is settled -- the PC we read for the step-over decision is real). The
// step-over: if its PC is at an armed breakpoint, that bp is skipped during
// the step (else the resume re-traps on it instead of stepping). v1.0 resumes the
// WHOLE Proc (proc_debug_resume clears the per-Proc stop flag), so a multi-thread
// target's peers briefly run during the focus thread's step -- the per-thread step is a
// v1.x refinement (with the per-thread /proc/<pid>/thread/<tid>/ layer). The EC
// 0x32 handler (hwdebug_singlestep_from_el0) re-stops the Proc after the one
// instruction; the caller then blocks until fully-stopped.
struct devproc_step_ctx {
    int           target_pid;
    int           tid;      // `step <tid>`'s thread; -1 = the focus, else main
    struct Proc  *caller;   // I-39
    struct Spoor *ctl;      // must == target->debug_owner (slot ownership)
    int           result;   // 0 not found, +1 armed+resumed, -T_E_ACCES refused, -1 not-stopped / no-thread / not the slot owner
};
static int devproc_step_walk_cb(struct Proc *target, void *arg) {
    struct devproc_step_ctx *s = (struct devproc_step_ctx *)arg;
    if (target->pid != s->target_pid) return 0;                                    // keep walking
    if (target == kproc())                            { s->result = -T_E_ACCES; return 1; } // undebuggable
    if (!devproc_debug_authorized_locked(s->caller, target)) { s->result = -T_E_ACCES; return 1; } // I-39
    if (target->debug_owner != s->ctl)                { s->result = -1; return 1; } // slot owner
    // The focus pointer is valid only under target->threads_lock: held from the
    // gate through the step writes, and dropped before the resume, which takes it.
    irq_state_t ts = proc_threads_lock(target);
    if (!devproc_target_fully_stopped_locked(target)) {                              // stopped-only
        proc_threads_unlock(target, ts);
        s->result = -1;
        return 1;
    }
    // 8c-2 #95: the M at the stop (step targets it), else main; `step <tid>`
    // names its thread (DEBUG-FS-DESIGN 5h).
    struct Thread *th = devproc_named_thread(target, s->tid);
    if (!th) {                                                                       // no thread to step
        proc_threads_unlock(target, ts);
        s->result = -1;
        return 1;
    }

    // The step-over VA: if the thread's PC (its trapframe's ELR) sits at an armed
    // breakpoint, mark that bp to be skipped during the step (hwdebug_switch_in
    // loads it disabled for this thread). Read the trapframe -- valid because the
    // target is fully-stopped (the thread is parked on this same entry).
    u64 pc = (th->debug_trapframe) ? (th->debug_trapframe->elr & ~3ull) : 0;
    u64 stepover = 0;
    struct debug_hw *hw = target->debug_hw;
    if (hw && pc) {
        u32 count = hw->bp_count;
        for (u32 i = 0; i < count && i < DEBUG_HWBP_SLOTS; i++)
            if (hw->bp_va[i] == pc) { stepover = pc; break; }
    }
    th->debug_stepover_va = stepover;
    __atomic_store_n(&th->debug_ss_armed, true, __ATOMIC_RELEASE);
    proc_threads_unlock(target, ts);

    // Resume: clear debug_stop_req + wake the parked threads. The focus thread runs one
    // instruction with SS armed (SPSR.SS set by el0_return_stop_check, MDSCR.SS by
    // hwdebug_switch_in), takes the EC 0x32, and the whole Proc re-stops.
    proc_debug_resume(target);
    s->result = 1;
    return 1;
}

#ifdef KERNEL_TESTS
// Test hooks: step's operand parse, and one arming pass of the step verb, since
// the write itself blocks until the target re-stops.
bool devproc_parse_step_tid_for_test(const char *s, long n, int *tid_out) {
    return parse_ctl_step_tid(s, n, tid_out);
}

int devproc_step_arm_for_test(int pid, int tid, struct Proc *caller, struct Spoor *ctl) {
    struct devproc_step_ctx s = { .target_pid = pid, .tid = tid, .caller = caller,
                                  .ctl = ctl, .result = 0 };
    proc_for_each(devproc_step_walk_cb, &s);
    return s.result;
}
#endif

// Scan a target (by pid) for full debug-stop. state: -1 gone/not-found, 0
// not-yet-stopped, 1 fully stopped, 2 slot released (debug_owner != ctl). "Fully
// stopped" = every non-EXITING thread is parked on its OWN debug_rendez with
// on_cpu==false (the #788 discipline: a thread mid-cpu_switch_context still reads
// on_cpu==true until it fully deschedules -- required so a later mem/reg read
// (gamma) sees a settled frame). rendez_blocked_on is read under the peer's
// wait_lock (the same lock the park's register-then-observe takes), so this
// never confirms a thread that is about to proceed to EL0 (NoLostStop). A target
// with a syscall-sleeping thread never reaches state 1 until that thread hits a
// checkpoint (the v1.0 non-preemptive stop).
struct devproc_stopscan_ctx {
    int           target_pid;
    struct Spoor *ctl;
    int           state;
};
static int devproc_stopscan_cb(struct Proc *target, void *arg) {
    struct devproc_stopscan_ctx *s = (struct devproc_stopscan_ctx *)arg;
    if (target->pid != s->target_pid) return 0;    // keep walking
    if (target->debug_owner != s->ctl) { s->state = 2; return 1; }  // slot released -- abort the wait
    // A dying target is gone to the wait: its stop will never take (a dying
    // group is never asked to park, proc_stop_requested) and the stopped-only
    // surface refuses it (devproc_target_fully_stopped). Its last thread may
    // still be closing its handles, for as long as a 9P server takes to
    // answer, so waiting for it to read as parked would be waiting for the exit.
    if (__atomic_load_n(&target->group_exit_msg, __ATOMIC_ACQUIRE) != NULL) {
        s->state = -1;
        return 1;
    }
    // A DEBUG stop is what stop and waitstop wait for. Parked threads alone may
    // be a job stop or a birth hold, and neither opens the stopped-only surface
    // (devproc_target_fully_stopped reads debug_stop_req for the same reason),
    // so reporting them as stopped hands the debugger a refusal on its next read.
    irq_state_t ts = proc_threads_lock(target);
    s->state = (__atomic_load_n(&target->debug_stop_req, __ATOMIC_ACQUIRE) != 0 &&
                devproc_all_threads_parked(target)) ? 1 : 0;   // + the gamma-shared "fully parked" predicate
    proc_threads_unlock(target, ts);
    return 1;
}

#ifdef KERNEL_TESTS
// Test hook: one pass of the scan stop and waitstop poll, since waitstop
// itself would block on a target that never stops.
int devproc_debug_stop_state_for_test(int pid, struct Spoor *ctl) {
    struct devproc_stopscan_ctx s = { .target_pid = pid, .ctl = ctl, .state = -1 };
    proc_for_each(devproc_stopscan_cb, &s);
    return s.state;
}
#endif

// tsleep cond for the stop-wait poll: never wakes on the cond (only the deadline
// does), so tsleep is a pure timed sleep between re-scans.
static int devproc_debug_poll_never(void *arg) { (void)arg; return 0; }

// Block the caller until the target (by pid) is fully debug-stopped, exits/is
// reaped, the slot is released, or the CALLER is death-interrupted. v1.0 uses a
// bounded re-poll (the edge-triggered /proc/<pid>/wait file is the gamma / v1.x
// upgrade -- but the poll re-scans under g_proc_table_lock so it can only be
// latent, never wrong). LIFETIME-SAFE: it re-resolves the target by pid each
// round (proc_for_each), holding NO target pointer across the lock drop, so a
// reaped target is simply not found. Sleeps on the caller's OWN stack rendez
// (single-waiter -- only the caller ever sleeps here); the deadline is the sole
// wake source. tsleep is death-interruptible, so a debugger killed while waiting
// unwinds (and its ctl-fd close then resumes the target). Returns +1 stopped,
// 0 gone (reaped or dying) / slot-released, -1 caller death-interrupted.
#define DEBUG_STOP_POLL_NS  (2ull * 1000ull * 1000ull)   // 2 ms between scans
static int devproc_debug_wait_stopped(int pid, struct Spoor *ctl) {
    struct Rendez pollr = RENDEZ_INIT;   // caller-private, single-waiter
    for (;;) {
        struct devproc_stopscan_ctx s = { .target_pid = pid, .ctl = ctl, .state = -1 };
        proc_for_each(devproc_stopscan_cb, &s);
        if (s.state == 1)  return 1;   // fully stopped
        if (s.state != 0)  return 0;   // -1 gone/reaped, or 2 slot released -- either ends the wait
        // state 0: not yet stopped -- sleep ~2 ms, then re-scan.
        u64 deadline = timer_now_ns() + DEBUG_STOP_POLL_NS;
        if (tsleep(&pollr, devproc_debug_poll_never, NULL, deadline) == TSLEEP_INTR)
            return -1;   // the caller's Proc is group-terminating -> unwind
    }
}

// =============================================================================
// 8a-1b-gamma-3: /proc/<pid>/kstack -- the symbolized KERNEL backtrace (I-39;
// DEBUG-FS 4.6, the 8a-1 half of the unified user->kernel stack). The USER
// frames are the debugger's job (walk the EL0 x29 chain via /proc/<pid>/regs +
// /proc/<pid>/mem); the KERNEL frames need a kernel walker because the debugger
// cannot read kernel VAs (TTBR1) through mem. The walk reuses the audited Halls
// fp-chain logic via an ADDITIVE, fault-safe primitive (halls_walk_kernel_frames)
// that leaves the dying-machine dump path byte-unchanged.
//
// 8b (DEBUG-FS 5b): this read is the SETTLED-THREAD INSPECT tier -- the Linux
// /proc/<pid>/stack + Plan 9 model. Gate = I-39 authorization ONLY; NO
// debug-stop required (unlike mem/regs/kregs/wait, which stay fully_stopped-
// gated). The focus thread is walked whenever it is SETTLED (on_cpu==false --
// parked on ANY rendez: the pipe/torpor/debug rendez); a running one reports
// "<running>". Memory-safe regardless of the target's concurrent execution
// (bounded to the thread's own kstack + the g_proc_table_lock lifetime pin);
// best-effort-consistent (coherent for a sleeping thread -- the "why is it
// hung" diagnostic -- garbage-but-bounded for a racing one). This is why 8b
// can show a thread blocked DEEP in a syscall (sleep -> the rendez), which a
// debug-stop -- parking only at the EL0-return tail -- cannot.
// =============================================================================

#define DEBUG_KSTACK_MAX_FRAMES  32u
#define DEBUG_KSTACK_BUF         2048

// Walk + symbolize the focus thread's kernel stack into `buf`; return the byte
// length (0 if no walkable thread). Runs under the target's threads_lock in the
// cb (the focus thread's pin); the walk reads only the target's own USABLE kstack (guard excluded) + the .rodata
// symtab -- no sleep, no alloc. Truncates at a whole-line boundary if `cap` fills
// (best-effort; the shallow checkpoint stack fits easily -- a deep 8a-2 bp stack
// past 2 KiB is a v1.x offset-aware multi-read).
//
// 8b: th->ctx is canonical ONLY off-cpu (the #788 discipline: a running/switching
// thread's live state is in hardware, not th->ctx). Since the 8b relaxation drops
// the fully_stopped gate, a running focus thread is possible -> report "<running>" (no
// walk of a stale ctx). An off-cpu one is walked as a settled snapshot; if it
// then wakes + runs mid-walk, halls_walk_kernel_frames keeps every deref inside
// [lo,hi) (memory-safe, garbage-but-bounded), the best-effort-consistency contract.
// `raw` -- may the caller see the raw slid kernel addresses? The raw `addr` + the
// unslid `link` reveal the KASLR slide (koff = addr - link), an I-16 secret that
// /ctl/kernel-base gates behind the CAP_HOSTOWNER tier (#57a). So they are emitted
// ONLY to a CAP_DEBUG/CAP_HOSTOWNER caller (the debugger tier -- it reads
// /ctl/kernel-base anyway + needs raw addrs to correlate with the kernel DWARF at
// 8c). The owner axis gets the KASLR-INDEPENDENT symbolic frame (name+soff is
// link-relative -> reveals no slide), which IS the "why is it hung" diagnostic.
// (8b-1d holotype F1: without this, an unprivileged owner reads its own koff off a
// settled focus thread -- 8b widened the pre-existing 8a owner-attach-and-stop path.)
static size_t devproc_format_kstack(struct Proc *target, int tid, char *buf, size_t cap,
                                    bool raw) {
    struct Thread *th = devproc_named_thread(target, tid);   // 8c-2 #95: the M at the stop (else main)
    // 8a-1c holotype F1 (defense-in-depth): never walk an EXITING thread's
    // ctx/kstack -- it is executing its exit path on that stack. Unreachable
    // through devproc_named_thread, as in devproc_build_regs.
    if (!th || th->state == THREAD_EXITING || !th->kstack_base) return 0;
    if (th->kstack_size <= THREAD_KSTACK_GUARD_SIZE) return 0;   // no usable region
    // 8b: a running thread has no meaningful saved frame (live regs are in HW).
    if (__atomic_load_n(&th->on_cpu, __ATOMIC_ACQUIRE))
        return fmt_str(buf, cap, 0, "#0  <running>\n");   // 0 if it did not fit

    // Fault-safe bounds: the USABLE kstack [base + guard, base + total). The low
    // guard is no-access -- walking into it would fault (there is no HX-I1 guard
    // on this LIVE path). halls_walk_kernel_frames additionally gates fp+16 <= hi.
    u64 base = (u64)(uintptr_t)th->kstack_base;
    u64 lo   = base + (u64)THREAD_KSTACK_GUARD_SIZE;
    u64 hi   = base + (u64)th->kstack_size;

    u64 frames[DEBUG_KSTACK_MAX_FRAMES];
    unsigned nf = halls_walk_kernel_frames(th->ctx.lr, th->ctx.fp, lo, hi,
                                           frames, DEBUG_KSTACK_MAX_FRAMES);
    u64 koff = kaslr_get_offset();

    size_t off = 0;
    for (unsigned i = 0; i < nf; i++) {
        size_t ls = off;   // line start -- truncate cleanly at a whole-line boundary
        u64 addr = frames[i];
        u64 link = halls_link_addr(addr, koff);
        u64 soff = 0;
        // .rodata table; NULL if unresolved. Frames 1.. are return addresses,
        // named at their call; frame 0 is a resume PC (a never-run thread's is
        // its trampoline's first instruction).
        const char *name = i == 0 ? halls_symbolize(link, &soff)
                                  : halls_symbolize_return(link, &soff);
        size_t r;
        r = fmt_str(buf, cap, off, "#");        if (!r) return ls; off += r;
        r = fmt_udec(buf, cap, off, i);         if (!r) return ls; off += r;
        if (raw) {
            // I-16: the raw slid addr + unslid link leak koff -> CAP tier only.
            r = fmt_str(buf, cap, off, "  ");       if (!r) return ls; off += r;
            r = fmt_hex(buf, cap, off, addr);       if (!r) return ls; off += r;
            r = fmt_str(buf, cap, off, "  link ");  if (!r) return ls; off += r;
            r = fmt_hex(buf, cap, off, link);       if (!r) return ls; off += r;
        }
        if (name) {
            // name+soff is link-relative -> KASLR-independent (safe for the owner).
            r = fmt_str(buf, cap, off, "  ");    if (!r) return ls; off += r;
            r = fmt_str(buf, cap, off, name);    if (!r) return ls; off += r;
            r = fmt_str(buf, cap, off, "+");     if (!r) return ls; off += r;
            r = fmt_hex(buf, cap, off, soff);    if (!r) return ls; off += r;
        } else if (!raw) {
            // Owner axis + unsymbolized: emit no address (a bare slid addr leaks
            // koff). A CAP reader already got the raw addr above.
            r = fmt_str(buf, cap, off, "  <unknown>"); if (!r) return ls; off += r;
        }
        r = fmt_str(buf, cap, off, "\n");        if (!r) return ls; off += r;
    }
    return off;
}

struct devproc_kstack_ctx {
    int          target_pid;
    int          tid;       // the per-thread file's thread; -1 = the focus, else main
    struct Proc *caller;
    char        *buf;
    size_t       cap;
    size_t       total;
    int          result;   // 0 not found, +1 built, -T_E_ACCES refused, -1 no-thread
};

static int devproc_kstack_walk_cb(struct Proc *target, void *arg) {
    struct devproc_kstack_ctx *k = (struct devproc_kstack_ctx *)arg;
    if (target->pid != k->target_pid) return 0;   // keep walking
    if (target == kproc())                            { k->result = -T_E_ACCES; return 1; }
    if (!devproc_debug_authorized_locked(k->caller, target)) { k->result = -T_E_ACCES; return 1; }   // I-39
    if (devproc_read_sealed(k->caller, target, PQS_KSTACK)) { k->result = -T_E_ACCES; return 1; }
    // 8b: the SETTLED-thread inspect -- NO debug-stop required (unlike mem/regs/
    // kregs/wait, which keep the fully_stopped gate). devproc_format_kstack gates
    // the focus thread on on_cpu==false; the walk is bounded to the thread's own kstack
    // (memory-safe) + runs under target->threads_lock (the Thread lifetime pin, ARCH
    // 7.3.1: a running target's own reap unlinks under it). This is what lets 8b
    // inspect a thread blocked DEEP in a syscall (sleep -> rendez).
    //
    // I-16 (8b-1d holotype F1): raw slid kernel addresses reveal the KASLR slide, so
    // they go ONLY to the CAP_DEBUG/CAP_HOSTOWNER tier (the /ctl/kernel-base tier);
    // the owner axis gets the KASLR-independent symbolic form. Same acquire-load of
    // caps as devproc_debug_authorized. (Not "both axes are clearance-grantable":
    // CAP_HOSTOWNER is console-gated ADMIN_ELEVATE, outside CAP_GRANTABLE_CLEARANCE.)
    bool raw = (__atomic_load_n(&k->caller->caps, __ATOMIC_ACQUIRE)
                & (CAP_HOSTOWNER | CAP_DEBUG)) != 0;
    irq_state_t ts = proc_threads_lock(target);
    if (k->tid >= 0 && !devproc_tid_thread_locked(target, k->tid)) {
        // A per-thread file whose thread has gone reads as not found, as a reaped
        // Proc's files do; the focus fallback, with no thread, reads empty.
        proc_threads_unlock(target, ts);
        k->result = -1;
        return 1;
    }
    k->total  = devproc_format_kstack(target, k->tid, k->buf, k->cap, raw);
    proc_threads_unlock(target, ts);
    k->result = 1;
    return 1;
}

static long devproc_kstack_read(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf || n < 0) return -1;
    if (off < 0)             return -1;
    if (n == 0)              return 0;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;

    char content[DEBUG_KSTACK_BUF];
    struct devproc_kstack_ctx k = {
        .target_pid = devproc_qid_pid(&c->qid),
        .tid        = devproc_qid_tid(&c->qid),
        .caller     = t->proc,
        .buf        = content,
        .cap        = sizeof(content),
        .total      = 0,
        .result     = 0,
    };
    proc_for_each(devproc_kstack_walk_cb, &k);
    if (k.result != 1) return devproc_walk_fail(k.result);   // refused, or not found / no thread

    size_t total = k.total;
    if ((size_t)off >= total) return 0;   // EOF
    size_t avail = total - (size_t)off;
    size_t copy = avail > (size_t)n ? (size_t)n : avail;
    u8 *o = (u8 *)buf;
    for (size_t i = 0; i < copy; i++) o[i] = (u8)content[(size_t)off + i];
    return (long)copy;
}

// =============================================================================
// VIVARIUM V-4b-6: /proc/<pid>/environ -- the flat NUL-separated environment
// block, the source the diorama re-presents as Linux's /proc/self/environ.
//
// GATED, unlike its info-file siblings. cmdline/exe/cwd/ns/maps are 0444
// all-pids-visible for an UNSEALED Proc (Plan 9's posture), and every one of them
// -- this file too -- is refused for a dump-SEALED Proc (devproc_kind_is_image).
// Environ gets an owner gate on top because it is a new cross-Proc disclosure:
// /env resolves the caller's own environment, and an open /env/NAME reaches its
// opener's only as a handle the opener passed on, so nothing AMBIENT lets one
// Proc read another's environment, and environment variables are where
// secrets live by universal convention. So it carries the owner-or-CAP_HOSTOWNER
// gate -- the same policy sched uses, and the same posture Linux itself takes
// (mode 0400 plus a ptrace_may_access check) -- composed with the seal in
// devproc_extract_authorized.
//
// A refusal is -T_E_ACCES, formatting nothing: no partial leak, and the same
// shape the sched gate returns. devproc.perm_enforced is false, so the 0400 mode is
// documentation and THIS is the enforcement.
//
// A NOTE FOR PROXIES (VIVARIUM section 6.2). The gate keys on the READER, so a
// 9P server proxying this file for a client is authorized as ITSELF, not as its
// client -- deliberately, since a deputy that could read a peer's environment on
// the peer's say-so would be an authority. That cuts BOTH ways and a proxy must
// reason about both:
//
//   * it may be denied where its client would be allowed (the shared boot
//     diorama is SYSTEM, so a user-principal client's environ is refused). Benign:
//     the client loses a file, gains nothing.
//   * it may be ALLOWED WHERE ITS CLIENT WOULD BE DENIED -- a SYSTEM proxy can
//     read any SYSTEM Proc's environ and hand the bytes to a client of any
//     principal. That is a real leak, and it is the proxy's to prevent: the
//     diorama serves environ for its connection's own peer only, never for an
//     arbitrary pid (usr/diorama/src/server.rs::render_environ).
//
// The general fix for both is a deputy that acts with its CLIENT's authority --
// MANDATE (I-35), reserved and unbuilt. Until then, a proxy of this file must
// either target only its own peer or be running as its client's principal.
struct devproc_environ_ctx {
    int          target_pid;
    struct Proc *caller;
    void        *buf;
    long         n;
    s64          off;
    long         result;   // bytes copied, -T_E_ACCES refused, or -1 not found
};

static int devproc_environ_walk_cb(struct Proc *target, void *arg) {
    struct devproc_environ_ctx *k = (struct devproc_environ_ctx *)arg;
    if (target->pid != k->target_pid) return 0;                 // keep walking
    if (!devproc_extract_authorized(k->caller, target)) {
        k->result = -T_E_ACCES;                                  // refused: no bytes
        return 1;
    }
    // Renders under target->env's lock, nested inside the g_proc_table_lock
    // proc_for_each already holds. That edge is NEW but acyclic on the same
    // ground as ns_lock and as->lock: env->lock is a LEAF -- nothing held under
    // it takes g_proc_table_lock (env.c touches no other kernel lock but the
    // slab's). g_proc_table_lock is what keeps `target` -- and so its Env --
    // alive for the render, since env_free runs from proc_free.
    k->result = env_render_environ(target, k->off, k->buf, k->n);
    return 1;
}

// Per-call byte bound. The FILE is unbounded (that is the point of the
// offset-aware render), but one call copies at most this much, because the copy
// runs with IRQs off under g_proc_table_lock and a caller may legally ask for
// SYS_RW_MAX (128 KiB). A short read is POSIX-legal and every /proc consumer
// already loops to EOF -- Linux's own seq_file reads are short-by-page.
#define DEVPROC_ENVIRON_READ_MAX 8192L

static long devproc_environ_read(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf || n < 0) return -1;
    if (off < 0)             return -1;
    if (n == 0)              return 0;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;
    if (n > DEVPROC_ENVIRON_READ_MAX) n = DEVPROC_ENVIRON_READ_MAX;

    struct devproc_environ_ctx k = {
        .target_pid = devproc_qid_pid(&c->qid),
        .caller     = t->proc,
        .buf        = buf,
        .n          = n,
        .off        = off,
        .result     = -1,        // a pid the walk never matches reads as an error
    };
    proc_for_each(devproc_environ_walk_cb, &k);
    return k.result;
}

// =============================================================================
// 8a-1b-gamma-3: /proc/<pid>/wait -- the debugger's stop-notification channel.
// A read BLOCKS until the target is fully stopped (a checkpoint/trap park),
// exits, or the CALLER is death-interrupted; then returns a short status line.
// Gated by I-39 (the caller can debug the target) -- NOT slot ownership, since
// the wait fd is a distinct Spoor from the attach ctl fd (any authorized
// debugger may wait; the stop is driven by whoever owns the slot). Reuses the
// beta bounded re-poll -- lifetime-safe (no target pointer held across the lock
// drop; a reaped target is simply not found). The edge-triggered one-message-
// per-stop refinement is v1.x; v1.0 is level-triggered (already-stopped returns
// at once -- which still satisfies "blocks until the target stops").
// =============================================================================

struct devproc_waitscan_ctx {
    int           target_pid;
    struct Proc  *caller;
    struct Spoor *ctl;     // step: the slot owner's ctl; /proc/<pid>/wait: NULL (not slot-bound)
    int           state;   // -2 refused (I-39/kproc/the seal), -1 gone/exited, 0 not-yet, 1 stopped, 2 slot released
};
static int devproc_waitscan_cb(struct Proc *target, void *arg) {
    struct devproc_waitscan_ctx *w = (struct devproc_waitscan_ctx *)arg;
    if (target->pid != w->target_pid) return 0;   // keep walking -> not found -> stays -1
    // A step's wait ends when its slot is released: a detach written on the
    // same ctl by another thread resumes the target and cancels its step, so
    // it would never re-stop for it. A close of the ctl fd cannot release the
    // slot meanwhile: the step's own write holds the Spoor (#844), and the
    // close hook runs at the last clunk, after the step returns.
    if (w->ctl && target->debug_owner != w->ctl)      { w->state = 2; return 1; }
    if (target == kproc())                            { w->state = -2; return 1; }  // undebuggable
    if (!devproc_debug_authorized_locked(w->caller, target)) { w->state = -2; return 1; }  // I-39
    if (devproc_read_sealed(w->caller, target, PQS_WAIT)) { w->state = -2; return 1; }
    if (target->state != PROC_STATE_ALIVE)            { w->state = -1; return 1; }  // exiting/zombie -> "exited"
    // A step waits for a re-stop, and a dying target never stops: it is gone
    // to the step as to stop and waitstop (devproc_stopscan_cb), so the step
    // does not wait out the exit close. /proc/<pid>/wait waits for the exit.
    if (w->ctl && __atomic_load_n(&target->group_exit_msg, __ATOMIC_ACQUIRE) != NULL) {
        w->state = -1;
        return 1;
    }
    w->state = devproc_target_fully_stopped(target) ? 1 : 0;   // debug_stop_req + all parked
    return 1;
}

#ifdef KERNEL_TESTS
// Test hook: one pass of the scan /proc/<pid>/wait (ctl NULL) and step (the
// slot owner's ctl) poll.
int devproc_wait_state_for_test(int pid, struct Proc *caller, struct Spoor *ctl) {
    struct devproc_waitscan_ctx w = { .target_pid = pid, .caller = caller, .ctl = ctl,
                                      .state = -1 };
    proc_for_each(devproc_waitscan_cb, &w);
    return w.state;
}
#endif

// The wait's verdict on one scan state: +1 stopped, 0 exited/gone,
// DEVPROC_WAIT_RELEASED for a step's wait whose slot was released, -T_E_ACCES refused,
// DEVPROC_WAIT_POLL for a live target not yet stopped (re-scan).
enum { DEVPROC_WAIT_POLL = 2, DEVPROC_WAIT_RELEASED = 3 };
static int devproc_wait_verdict(int state) {
    if (state == 1)  return 1;                       // stopped
    if (state == -1) return 0;                       // exited/gone
    if (state == 2)  return DEVPROC_WAIT_RELEASED;   // the step's slot released
    if (state == -2) return -T_E_ACCES;              // refused (I-39 / kproc / the seal)
    return DEVPROC_WAIT_POLL;                        // 0: ALIVE, not yet stopped
}

#ifdef KERNEL_TESTS
// Test hook: the verdict for one scan state.
int devproc_wait_verdict_for_test(int state) {
    return devproc_wait_verdict(state);
}
#endif

// Block until a wait event. Returns +1 stopped, 0 exited/gone,
// DEVPROC_WAIT_RELEASED (a step's wait, ctl set) slot released, -T_E_ACCES
// refused, -1 caller death-interrupted. Same
// bounded-poll cadence as devproc_debug_wait_stopped.
static int devproc_wait_block(int pid, struct Proc *caller, struct Spoor *ctl) {
    struct Rendez pollr = RENDEZ_INIT;   // caller-private, single-waiter
    for (;;) {
        struct devproc_waitscan_ctx w = { .target_pid = pid, .caller = caller, .ctl = ctl,
                                          .state = -1 };
        proc_for_each(devproc_waitscan_cb, &w);
        int v = devproc_wait_verdict(w.state);
        if (v != DEVPROC_WAIT_POLL) return v;
        // state 0: ALIVE, not yet stopped -- sleep ~2 ms, then re-scan.
        u64 deadline = timer_now_ns() + DEBUG_STOP_POLL_NS;
        if (tsleep(&pollr, devproc_debug_poll_never, NULL, deadline) == TSLEEP_INTR)
            return -1;   // caller death-interrupted
    }
}

// The step write's return on its wait's verdict. Only a re-stop completes the
// step. A target that is gone, or one this ctl no longer holds (a detach on the
// same ctl resumed it and cancelled the step), fails it with -T_E_SRCH, as
// ptrace(2) answers ESRCH for a tracee that does not exist or is not traced by
// the caller. A refusal is -T_E_ACCES; -1 is the caller's own death interrupt.
static long devproc_step_result(int ev, long n) {
    if (ev == 1) return n;
    if (ev == 0 || ev == DEVPROC_WAIT_RELEASED) return -T_E_SRCH;
    return devproc_walk_fail(ev);
}

#ifdef KERNEL_TESTS
// Test hook: the step write's return for a verdict.
long devproc_step_result_for_test(int ev, long n) {
    return devproc_step_result(ev, n);
}
#endif

static long devproc_wait_read(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf || n < 0) return -1;
    if (off < 0)             return -1;
    if (n == 0)              return 0;
    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;

    int ev = devproc_wait_block(devproc_qid_pid(&c->qid), t->proc, NULL);
    if (ev < 0) return devproc_walk_fail(ev);   // refused, or caller death-interrupted
    const char *msg = (ev == 1) ? "stopped\n" : "exited\n";

    size_t total = 0; while (msg[total]) total++;
    if ((size_t)off >= total) return 0;   // EOF
    size_t avail = total - (size_t)off;
    size_t copy = avail > (size_t)n ? (size_t)n : avail;
    u8 *o = (u8 *)buf;
    for (size_t i = 0; i < copy; i++) o[i] = (u8)msg[(size_t)off + i];
    return (long)copy;
}

// Write: ctl parses kill / killgrp and terminates the target Proc's thread-
// group (A-4b); suspend / resume drive the job-control stop (prowl-4: the
// UNCONDITIONAL /proc job stop, I-26-gated, DISTINCT from the debug attach-gated
// stop / start); and the debug verbs attach / detach / stop / start / waitstop
// (8a-1b). Writes to status / cmdline / ns / dirs, and unrecognized verbs,
// return -1. The verb is offset-agnostic (a control message, not a byte
// stream), so off is ignored.
static long devproc_write(struct Spoor *c, const void *buf, long n, s64 off) {
    if (!c)    return -1;
    if (n < 0) return -1;

    u32 kind = proc_qid_kind(c->qid.path);
    // A per-thread object writes only its register files.
    if (proc_qid_is_tid(c->qid.path) && kind != PQS_REGS && kind != PQS_FPREGS) return -1;
    // mem: a VA-addressed cross-Proc write (I-39 + stopped-only + W^X). `off` is
    // the target VA -- NOT ignored, unlike the ctl control message below.
    if (kind == PQS_MEM) return devproc_mem_rw(c, (void *)buf, n, off, true);
    // regs/fpregs: `off` is the byte offset into the register struct.
    if (kind == PQS_REGS || kind == PQS_FPREGS) return devproc_regs_rw(c, (void *)buf, n, off, true);
    (void)off;
    if (kind != PQS_CTL) return -1;

    enum ctl_verb v = parse_ctl_verb((const char *)buf, n);
    if (v != CTL_VERB_KILL && v != CTL_VERB_KILLGRP &&
        v != CTL_VERB_ATTACH && v != CTL_VERB_DETACH &&
        v != CTL_VERB_STOP && v != CTL_VERB_START && v != CTL_VERB_WAITSTOP &&
        v != CTL_VERB_STEP && v != CTL_VERB_HWVERIFY &&
        v != CTL_VERB_HWBREAK && v != CTL_VERB_HWRMBREAK &&
        v != CTL_VERB_HWWATCH && v != CTL_VERB_HWRMWATCH &&
        v != CTL_VERB_SUSPEND && v != CTL_VERB_RESUME &&
        v != CTL_VERB_EXITKILL) return -1;

    struct Thread *t = current_thread();
    if (!t || !t->proc) return -1;

    if (v == CTL_VERB_HWVERIFY) {
        // 8a-2c F2: the verify is a BOOT-ONLY diagnostic. The boot probe
        // usr/hwbp-verify runs before SYS_BOOT_COMPLETE (arm -> trigger -> read ->
        // disarm, all during boot); post-boot the real HW-debug path is the 8a-2b
        // per-Proc install, so the verify is vestigial. Refuse it post-boot: the
        // verify uses a GLOBAL one-at-a-time slot whose EC-swallow is keyed on an
        // ELR match, NOT the arming Proc, so an unprivileged Proc arming a lingering
        // verify could swallow another (authorized-debug) Proc's real breakpoint at
        // the same VA + transiently clear its MDE. Gating to the boot window removes
        // that surface entirely (no post-boot arm -> the global slot stays idle).
        if (boot_is_complete()) return -1;
        // 8a-2a: the self-scoped EL0 hardware-breakpoint verify. SELF-ONLY (the
        // arm targets the CALLER's own EL0 execution, so the target pid must be
        // the caller) -- which also satisfies I-39 by construction (a Proc is
        // always the owner of itself). Cross-Proc HW breakpoints are 8a-2b (the
        // per-thread install via a stopped debuggee). "off" disarms; a hex VA
        // (user-half, 4-byte aligned) arms bp0. The delivery result is read back
        // from this same ctl file (devproc_read_cb PQS_CTL).
        int target = devproc_qid_pid(&c->qid);
        if (target != t->proc->pid) return -1;    // self-test only
        u64 va = 0;
        switch (parse_hwverify_arg((const char *)buf, n, &va)) {
        case HWVERIFY_ARG_OFF:
            hwdebug_verify_disarm();
            return n;
        case HWVERIFY_ARG_VA:
            if (va == 0 || va >= UACCESS_USER_VA_TOP) return -1;   // user-half only
            return hwdebug_verify_arm(t->proc->pid, va) ? n : -1;  // -1 = a verify already armed
        default:
            return -1;
        }
    }

    if (v == CTL_VERB_ATTACH || v == CTL_VERB_DETACH) {
        struct devproc_debug_ctx d = {
            .target_pid = devproc_qid_pid(&c->qid),
            .caller     = t->proc,
            .ctl        = c,
            .verb       = v,
            .result     = 0,
        };
        proc_for_each(devproc_debug_walk_cb, &d);
        return (d.result == 1) ? n : devproc_walk_fail(d.result);
    }

    if (v == CTL_VERB_STOP || v == CTL_VERB_START || v == CTL_VERB_WAITSTOP ||
        v == CTL_VERB_EXITKILL) {
        int pid = devproc_qid_pid(&c->qid);
        enum debug_runctl op = (v == CTL_VERB_STOP)     ? DBG_RC_STOP     :
                               (v == CTL_VERB_START)    ? DBG_RC_START    :
                               (v == CTL_VERB_EXITKILL) ? DBG_RC_EXITKILL : DBG_RC_WAITSTOP;
        // Resolve + slot-owner-check + (STOP) deliver / (START) resume / (EXITKILL)
        // mark under the lock; a non-owner / not-found is -1.
        struct devproc_runctl_ctx rc = { .target_pid = pid, .ctl = c, .op = op, .result = 0 };
        proc_for_each(devproc_runctl_walk_cb, &rc);
        if (rc.result != 1) return -1;
        if (op == DBG_RC_START || op == DBG_RC_EXITKILL) return n;   // non-blocking
        // stop / waitstop: block (outside the lock) until stopped / exit / slot
        // release; -1 only if the CALLER was death-interrupted.
        return (devproc_debug_wait_stopped(pid, c) >= 0) ? n : -1;
    }

    if (v == CTL_VERB_STEP) {
        // 8a-2b-2: single-step the focus thread, or the one `step <tid>` names
        // (DEBUG-FS-DESIGN 5h), one instruction. Arm + resume under
        // the lock, then block (outside the lock) until the target re-stops (the
        // step completed) / exits / the slot is released; -1 only if the CALLER was
        // death-interrupted, -T_E_SRCH if the target died or the slot went first.
        int pid = devproc_qid_pid(&c->qid);
        int tid;
        if (!parse_ctl_step_tid((const char *)buf, n, &tid)) return -1;
        struct devproc_step_ctx s = { .target_pid = pid, .tid = tid, .caller = t->proc,
                                      .ctl = c, .result = 0 };
        proc_for_each(devproc_step_walk_cb, &s);
        if (s.result != 1) return devproc_walk_fail(s.result);
        // Block until the step COMPLETES + the target RE-stops. Must poll
        // devproc_target_fully_stopped (which checks debug_stop_req, re-set by the
        // EC 0x32 handler) via devproc_wait_block -- NOT devproc_debug_wait_stopped
        // (all_threads_parked), which would return prematurely on the STALE parked
        // state: proc_debug_resume clears debug_stop_req + wakes the parked threads, but the
        // stepping thread's rendez_blocked_on stays &debug_rendez (+ on_cpu==false) until it
        // resumes from sleep(), so all_threads_parked reads "still parked" before
        // the step even runs. fully_stopped's debug_stop_req==0 gate rejects that
        // window and waits for the real re-stop.
        //
        // A target that died during the step fails the write, never succeeds
        // (DEBUG-FS-DESIGN 5.5): the tail delivers notes after the stop clears, so
        // a terminating note can end it on the very resume.
        return devproc_step_result(devproc_wait_block(pid, t->proc, c), n);
    }

    if (v == CTL_VERB_HWBREAK || v == CTL_VERB_HWRMBREAK) {
        // 8a-2b-1: arm/disarm a real per-Proc hardware breakpoint. Parse the VA
        // (user-half, non-zero), pre-allocate the lazy table OUTSIDE the lock (for
        // hwbreak; kzalloc must not run under g_proc_table_lock), then resolve +
        // gate + mutate under proc_for_each. A spare table not consumed by the cb
        // (target already had one, or the gate failed) is freed here.
        u64 va = 0;
        if (!parse_ctl_hexva((const char *)buf, n, &va)) return -1;
        if (va == 0 || va >= UACCESS_USER_VA_TOP) return -1;   // user-half only
        bool add = (v == CTL_VERB_HWBREAK);
        struct debug_hw *spare = add ? (struct debug_hw *)kzalloc(sizeof(struct debug_hw), 0) : NULL;
        struct devproc_hwbp_ctx h = {
            .target_pid = devproc_qid_pid(&c->qid),
            .caller     = t->proc,
            .ctl        = c,
            .add        = add,
            .va         = va,
            .spare      = spare,
            .result     = 0,
        };
        proc_for_each(devproc_hwbp_walk_cb, &h);
        if (h.spare) kfree(h.spare);   // not installed (target had a table / gate failed)
        return (h.result == 1) ? n : devproc_walk_fail(h.result);
    }

    if (v == CTL_VERB_HWWATCH || v == CTL_VERB_HWRMWATCH) {
        // 8a-2b-3: arm/disarm a real per-Proc hardware watchpoint. hwwatch parses
        // "<rwx> <hexva> <declen>"; hwrmwatch parses just the VA (keyed removal).
        // Same lazy-table pre-alloc-outside-the-lock discipline as hwbreak.
        bool add = (v == CTL_VERB_HWWATCH);
        u64 va = 0;
        u32 len = 0;
        u8 flags = 0;
        if (add) {
            if (!parse_ctl_hwwatch((const char *)buf, n, &flags, &va, &len)) return -1;
        } else {
            if (!parse_ctl_hexva((const char *)buf, n, &va)) return -1;
        }
        if (va == 0 || va >= UACCESS_USER_VA_TOP) return -1;   // user-half only
        struct debug_hw *spare = add ? (struct debug_hw *)kzalloc(sizeof(struct debug_hw), 0) : NULL;
        struct devproc_hwwatch_ctx h = {
            .target_pid = devproc_qid_pid(&c->qid),
            .caller     = t->proc,
            .ctl        = c,
            .add        = add,
            .va         = va,
            .len        = len,
            .flags      = flags,
            .spare      = spare,
            .result     = 0,
        };
        proc_for_each(devproc_hwwatch_walk_cb, &h);
        if (h.spare) kfree(h.spare);   // not installed (target had a table / gate failed)
        return (h.result == 1) ? n : devproc_walk_fail(h.result);
    }

    if (v == CTL_VERB_SUSPEND || v == CTL_VERB_RESUME) {
        // prowl-4: job-control suspend/resume. Resolve + I-26 gate + apply the
        // job_stop_req flip under g_proc_table_lock (proc_for_each). Non-blocking
        // (unlike the debug STOP/WAITSTOP): the flag is set + the reschedule IPI
        // issued, and the target parks at its own stop checkpoint asynchronously.
        struct devproc_job_ctx j = {
            .target_pid = devproc_qid_pid(&c->qid),
            .caller     = t->proc,
            .resume     = (v == CTL_VERB_RESUME),
            .result     = 0,
        };
        proc_for_each(devproc_job_walk_cb, &j);
        return (j.result == 1) ? n : devproc_walk_fail(j.result);
    }

    struct devproc_kill_ctx k = {
        .target_pid = devproc_qid_pid(&c->qid),
        .caller     = t->proc,
        .result     = 0,
    };
    proc_for_each(devproc_kill_walk_cb, &k);
    return (k.result == 1) ? n : devproc_walk_fail(k.result);
}

static long devproc_bwrite(struct Spoor *c, struct Block *bp, s64 off) {
    (void)c; (void)bp; (void)off;
    return -1;
}

static void devproc_remove(struct Spoor *c) {
    (void)c;
}

static int devproc_wstat(struct Spoor *c, u8 *dp, int n) {
    (void)c; (void)dp; (void)n;
    return -1;
}

// =============================================================================
// readdir (DEBUG-FS-DESIGN 5h; seam-932's devproc half).
// =============================================================================
//
// The root lists the pids, a pid directory its files and thread/, a thread
// directory the live tids, a tid directory its four files. A cookie is the
// entry's resume point, strictly increasing and never 0 (the readdir contract):
// the id plus one for a pid or a tid, the position plus one in a fixed
// directory. An id listing keeps no snapshot between calls: each pass takes the
// next run of ids at or above the cookie, ascending, under the lock, so an id
// created during a listing appears when it lies past the cookie and one that
// ends is not listed again. Ids are never reused but by an exec's pid move,
// which keeps the pid in use (ARCH 7.3.4), so no cookie names two objects.

#define DEVPROC_READDIR_BATCH 16

// The smallest ids >= lo seen so far, ascending, at most DEVPROC_READDIR_BATCH.
struct devproc_idbatch {
    u32 lo;
    u32 n;
    int id[DEVPROC_READDIR_BATCH];
};

static void devproc_idbatch_offer(struct devproc_idbatch *b, int v) {
    if (v < 0 || (u32)v < b->lo) return;
    if (b->n == DEVPROC_READDIR_BATCH && v >= b->id[b->n - 1]) return;
    u32 i = (b->n < DEVPROC_READDIR_BATCH) ? b->n++ : b->n - 1;   // full: the largest goes
    while (i > 0 && b->id[i - 1] > v) {
        b->id[i] = b->id[i - 1];
        i--;
    }
    b->id[i] = v;
}

struct devproc_pidlist_ctx {
    struct Proc           *caller;
    struct devproc_idbatch b;
};

// A caller running as none sees only its own pid (the /ctl/procs rule).
static int devproc_pidlist_cb(struct Proc *p, void *arg) {
    struct devproc_pidlist_ctx *l = (struct devproc_pidlist_ctx *)arg;
    if (!devproc_none_walled(l->caller, p)) devproc_idbatch_offer(&l->b, p->pid);
    return 0;
}

struct devproc_tidlist_ctx {
    int                    pid;
    struct Proc           *caller;
    long                   result;   // 0 not found, 1 listed, -T_E_ACCES refused
    struct devproc_idbatch b;
};

static int devproc_tidlist_cb(struct Proc *target, void *arg) {
    struct devproc_tidlist_ctx *l = (struct devproc_tidlist_ctx *)arg;
    if (target->pid != l->pid) return 0;
    if (!devproc_threads_visible_locked(l->caller, target)) {
        l->result = -T_E_ACCES;
        return 1;
    }
    // A user Proc's thread turns EXITING only under this lock, so the state read
    // here is stable for the pass (devproc_focus_thread's argument).
    irq_state_t ts = proc_threads_lock(target);
    for (struct Thread *th = target->threads; th; th = th->next_in_proc)
        if (th->state != THREAD_EXITING) devproc_idbatch_offer(&l->b, th->tid);
    proc_threads_unlock(target, ts);
    l->result = 1;
    return 1;
}

// One 9P2000.L dirent, the wire format the SYS_READDIR handler parses: qid(13:
// type, vers, path) + offset(8 LE) + type(1) + name_len(2 LE) + name. devenv and
// devpci write vers 0; a per-thread qid carries the pid there. Returns the entry
// size, or 0 if it does not fit (whole entries only).
static long devproc_emit_dirent(u8 *out, long cap, long pos, u64 qpath, u32 qvers,
                                u8 qtype, u64 cookie, const char *name, u32 nlen) {
    long entry = 24 + (long)nlen;
    if (pos + entry > cap) return 0;
    out[pos + 0] = qtype;
    for (int b = 0; b < 4; b++) out[pos + 1 + b]  = (u8)(qvers >> (8 * b));
    for (int b = 0; b < 8; b++) out[pos + 5 + b]  = (u8)(qpath >> (8 * b));
    for (int b = 0; b < 8; b++) out[pos + 13 + b] = (u8)(cookie >> (8 * b));
    out[pos + 21] = qtype;
    out[pos + 22] = (u8)(nlen & 0xffu);
    out[pos + 23] = (u8)((nlen >> 8) & 0xffu);
    for (u32 i = 0; i < nlen; i++) out[pos + 24 + (long)i] = (u8)name[i];
    return entry;
}

static u32 devproc_cstr_len(const char *s) {
    u32 n = 0;
    while (s[n]) n++;
    return n;
}

// A pid or tid directory: its fixed entries, by position.
static long devproc_readdir_fixed(struct Spoor *c, u8 *out, long n, s64 off) {
    bool tid_dir = proc_qid_is_tid(c->qid.path);
    int  pid     = devproc_qid_pid(&c->qid);
    int  tid     = devproc_qid_tid(&c->qid);
    struct devproc_stat_ctx s = { .pid = pid, .tid = tid, .found = false };
    proc_for_each(devproc_stat_cb, &s);
    if (!s.found) return -1;                       // the Proc, or the thread, has gone

    const struct proc_pid_file *files = tid_dir ? g_proc_tid_files : g_proc_pid_files;
    u64 nfiles = tid_dir ? PROC_TID_FILE_COUNT : PROC_PID_FILE_COUNT;
    u64 total  = nfiles + (tid_dir ? 0 : 1);       // a pid directory also lists thread/
    long pos = 0;
    for (u64 i = (u64)off; i < total; i++) {
        const char *name;
        u64 qpath;
        u8  qtype;
        if (i < nfiles) {
            name  = files[i].name;
            qpath = tid_dir ? tid_qid_make(tid, files[i].kind)
                            : proc_qid_make(pid, files[i].kind);
            qtype = QTFILE;
        } else {
            name  = PROC_THREAD_DIR_NAME;
            qpath = proc_qid_make(pid, PQS_THREAD_DIR);
            qtype = QTDIR;
        }
        long e = devproc_emit_dirent(out, n, pos, qpath, tid_dir ? (u32)pid : 0u, qtype,
                                     i + 1, name, devproc_cstr_len(name));
        if (e == 0) return pos == 0 ? -1 : pos;    // resume from the last cookie
        pos += e;
    }
    return pos;
}

// The root or a thread directory: ids at or above `off`, ascending.
static long devproc_readdir_ids(struct Spoor *c, u8 *out, long n, s64 off) {
    if ((u64)off > PROC_ID_LAST) return 0;         // past the last id
    bool root = c->qid.path == PROC_QID_ROOT_PATH;
    int  pid  = root ? 0 : devproc_qid_pid(&c->qid);
    struct Thread *self = current_thread();
    struct Proc *caller = self ? self->proc : NULL;
    u32 lo = (u32)off;
    long pos = 0;
    for (;;) {
        struct devproc_idbatch b;
        if (root) {
            struct devproc_pidlist_ctx l = { .caller = caller, .b = { .lo = lo, .n = 0 } };
            proc_for_each(devproc_pidlist_cb, &l);
            b = l.b;
        } else {
            struct devproc_tidlist_ctx l = { .pid = pid, .caller = caller, .result = 0,
                                             .b = { .lo = lo, .n = 0 } };
            proc_for_each(devproc_tidlist_cb, &l);
            if (l.result != 1) return pos > 0 ? pos : (l.result < 0 ? l.result : -1);
            b = l.b;
        }
        for (u32 i = 0; i < b.n; i++) {
            char name[12];
            size_t nlen = fmt_udec(name, sizeof(name), 0, (u64)b.id[i]);
            u64 qpath = root ? proc_qid_make(b.id[i], PQS_PID_DIR)
                             : tid_qid_make(b.id[i], PQS_TID_DIR);
            long e = devproc_emit_dirent(out, n, pos, qpath, root ? 0u : (u32)pid, QTDIR,
                                         (u64)b.id[i] + 1, name, (u32)nlen);
            if (e == 0) return pos == 0 ? -1 : pos;    // resume from the last cookie
            pos += e;
        }
        if (b.n < DEVPROC_READDIR_BATCH) return pos;   // nothing above the last id
        lo = (u32)b.id[b.n - 1] + 1;
    }
}

static long devproc_readdir(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf) return -1;
    if (n <= 0)     return 0;
    if (off < 0)    return -1;
    u64 path = c->qid.path;
    u32 kind = proc_qid_kind(path);
    if (path == PROC_QID_ROOT_PATH || kind == PQS_THREAD_DIR)
        return devproc_readdir_ids(c, (u8 *)buf, n, off);
    if (kind == PQS_PID_DIR || kind == PQS_TID_DIR)
        return devproc_readdir_fixed(c, (u8 *)buf, n, off);
    return -1;                                     // a file does not enumerate
}

static struct Spoor *devproc_power(struct Spoor *c, int on) {
    (void)c; (void)on;
    return NULL;
}

struct Dev devproc = {
    .dc       = 'p',
    .name     = "proc",

    .reset    = devproc_reset,
    .init     = devproc_init,
    .shutdown = devproc_shutdown,

    .attach      = devproc_attach,
    .walk        = devproc_walk,
    .stat        = devproc_stat,
    .stat_native = devproc_stat_native,

    .open     = devproc_open,
    .create   = devproc_create,
    .close    = devproc_close,

    // 8a-1b: the debug files are POSITIONED -- /proc/<pid>/mem is VA-addressed and
    // /proc/<pid>/{regs,kregs,kstack,wait} are struct/content-offset-addressed
    // (Plan 9's seekable /proc/<pid>/mem). So devproc read/write honor `off`, and
    // seekable must be set for SYS_PREAD/PWRITE/LSEEK to reach them (the #37 ESPIPE
    // gate rejects positioned I/O on a non-seekable Dev BEFORE devproc_read runs).
    // The pre-debug files (status/cmdline/ns) already slice at `off`; ctl is a
    // control channel whose verb parse ignores `off` (positioned writes are the
    // same kill/attach/stop authority -- no I-26/I-39 change).
    .seekable = true,

    .read     = devproc_read,
    .bread    = devproc_bread,
    .write    = devproc_write,
    .bwrite   = devproc_bwrite,
    .readdir  = devproc_readdir,

    .remove   = devproc_remove,
    .wstat    = devproc_wstat,
    .power    = devproc_power,
};
