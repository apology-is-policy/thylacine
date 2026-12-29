// Process descriptor — Plan 9 Proc struct, Thylacine adaptation.
//
// Per ARCHITECTURE.md §7.2 + §7.4 + §7.9. A Proc owns an address space,
// territory, fd table, handle table, credentials, threads, notes,
// parent/child links. The struct grows by appending; existing field
// offsets stay stable so incremental sub-chunks don't churn the SLUB
// cache size. New fields default to zero/NULL via KP_ZERO at allocation
// (P2-A audit R4 F40 close).
//
// History:
//   P2-A:  pid + threads list + thread_count.
//   P2-D:  + state (ALIVE / ZOMBIE) + parent + children + sibling
//          + exit_status + exit_msg + the child-reap wait (multi-waiter
//          child_waiters since #344; single-waiter child_done Rendez before).
//   P2-E:  + territory pointer (Territory).
//   P2-F:  + handle table head.
//   P2-G:  + address space (page table root, vma_tree) + credentials
//          + capability bitmask + notes queue.

#ifndef THYLACINE_PROC_H
#define THYLACINE_PROC_H

#include <thylacine/addrspace.h> // struct AddrSpace (LINEAGE L-1: Proc.as)
#include <thylacine/caps.h>     // caps_t (P4-Ic3 rfork_with_caps signature)
#include <thylacine/page.h>     // paddr_t
#include <thylacine/rendez.h>
#include <thylacine/poll.h>      // poll_waiter_list -- the multi-waiter child-reap wait (#344)
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Thread;
struct Proc;

// PROC_MAGIC — sentinel set at proc_alloc / proc_init; checked at proc_free.
// Sits at offset 0 so SLUB's `*(void **)obj = freelist` write on
// kmem_cache_free naturally clobbers it; a subsequent proc_free reads the
// clobbered value, sees magic != PROC_MAGIC, and extincts with a clear
// double-free diagnostic (P2-A audit R4 F42 close).
#define PROC_MAGIC 0x50524F43C0DEFADEULL    // 'PROC' || 0xC0DE'FADE

// P2-D: Proc lifecycle state.
//
// INVALID  — zero-initialized; not usable. Detectable via state == 0
//            (parallels THREAD_STATE_INVALID).
// ALIVE    — has at least one running/runnable/sleeping thread, OR is
//            in the act of exiting but hasn't reached ZOMBIE yet.
// ZOMBIE   — all threads have terminated; exit_status + exit_msg are
//            set; waiting to be reaped by parent's wait().
//
// REAPED is not a state — by the time wait() returns the child PID,
// the Proc descriptor has been kmem_cache_freed and the magic is
// clobbered.
enum proc_state {
    PROC_STATE_INVALID = 0,
    PROC_STATE_ALIVE   = 1,
    PROC_STATE_ZOMBIE  = 2,
};

_Static_assert(PROC_STATE_INVALID == 0,
               "PROC_STATE_INVALID == 0 is the invariant that makes "
               "zero-initialized Proc structs detectably invalid");

struct Territory;
struct HandleTable;
struct Vma;
struct Path;      // VIVARIUM V-4a-0: Proc.exe_path (the #66 namespace name)
struct viv_sigtab;  // VIVARIUM V-6b: Proc.sigtab (Linux signal dispositions)
struct viv_socktab; // VIVARIUM V-5:  Proc.socktab (Linux socket state)
struct Allowance;   // I-34 hardware allowance (<thylacine/allowance.h>)
struct Env;         // G15 per-Proc environment group (<thylacine/env.h>)
struct Spoor;       // 8a-1b debug_owner slot token (<thylacine/spoor.h>)
struct debug_hw;    // 8a-2b per-Proc HW-breakpoint table (arch/arm64/hwdebug.h)

// A-1a: identity model (docs/IDENTITY-DESIGN.md §3.3 + §9.1; ARCH §28 I-22).
//
// A Proc carries a DURABLE identity (principal_id + groups) that is
// INHERITED across rfork/spawn — distinct from `caps` (subset-reduced)
// and `stripes` (fresh per Proc). corvus is the authority for the full
// id<->name<->groups<->keys mapping; the kernel caches the active set.
//
// Reserved ids/gids, NONE privileged (I-22 — no identity carries ambient
// authority; there is no superuser identity):
//   *_INVALID (0)      — never assigned; KP_ZERO default, fail-closed.
//   PRINCIPAL_SYSTEM   — the boot/kernel-proc identity (kproc, joey,
//                        pre-login). Holds caps via the boot chain, NOT
//                        via identity. Cannot be SET via the spawn path.
//   PRINCIPAL_NONE     — unauthenticated "nobody" (Plan 9 `none`); the
//                        lowest baseline; also reported for a dead peer.
//   Real users/roles: corvus-assigned in [1, 0xFFFFFFFD].
#define PRINCIPAL_INVALID  0u
#define PRINCIPAL_SYSTEM   0xFFFFFFFEu
#define PRINCIPAL_NONE     0xFFFFFFFFu
#define GID_INVALID        0u
#define GID_SYSTEM         0xFFFFFFFEu
#define GID_NONE           0xFFFFFFFFu

// Max supplementary groups cached on the Proc (1 primary + up to 15
// supplementary = 16 total, matching the practical 9P/POSIX group bound).
// Fixed-size to keep the Proc cache slot bounded; corvus holds the full
// membership and a consumer resolves beyond the cache by principal_id.
#define PROC_SUPP_GIDS_MAX 15

// AS-2: immutable admission values, not references to a Proc. A private service
// operation samples the creator once before admission; completion never borrows
// a kernel worker's identity or resamples a dead/replaced process. Not an ABI.
struct ProcAccessIdentity {
    caps_t caps;
    u32 principal_id;
    u32 primary_gid;
    u32 supp_gids[PROC_SUPP_GIDS_MAX];
    u8 supp_gid_count;
};
struct ProcServiceIdentity {
    struct ProcAccessIdentity access;
    u64 stripes;
    int pid;
    bool console_attached;
};

// Direct capture requires an already lifetime-safe caller Proc (ordinary open).
// The stripes+exact-AS variant is for asynchronous admission: caller pins `as`,
// and the process-table lock covers ALIVE, incarnation and exec's AS swap. Only
// values escape. Failed capture clears output; NULL/zero inputs fail closed.
// A successful capture is submission-time authority, not an ongoing liveness
// proof. The consumer must still serialize publication with its abort latch.
bool proc_service_identity_snapshot(const struct Proc *p,
                                    struct ProcServiceIdentity *out);
bool proc_service_snapshot_by_stripes(u64 stripes, const struct AddrSpace *as,
                                      struct ProcServiceIdentity *out);

// The creation mask a Proc starts with (IDENTITY-DESIGN 9.7 M8): POSIX's
// conventional 022. kproc carries it and every child inherits its parent's.
#define PROC_UMASK_DEFAULT 0022u

// #65 (invariant I-32): the per-Proc resource floor. Fixed maxima that bound a
// non-TCB Proc's resource use so a fork/thread/memory bomb is bounded, not
// box-extincting. Tunable; generous for any v1.0 user workload (shell +
// coreutils + editor) yet a bomb hits them fast. The TCB (PRINCIPAL_SYSTEM) is
// exempt (proc_resource_exempt). Full rationale: IDENTITY-DESIGN.md §3.8.
//
//   page budget     -- live anon pages (the memory-bomb bound; checked under
//                      as->lock so it is exact). B-1a' (ARCH 6.5 "Capacity, and
//                      the I-32 default"): no longer a constant -- see
//                      proc_default_page_budget below.
//   thread budget   -- live threads (an exited one stops counting at its
//                      EXITING commit; until its last switch-out frees it, it
//                      is one of at most one per CPU) and SQPOLL kthreads,
//                      against the Proc's own thread_budget (ARCH 7.3.5). A
//                      thread's unswappable kernel stack and slot are charged
//                      to the user pool (THREAD_POOL_PAGES), so the pool bounds
//                      every Proc's threads together, as it bounds pages.
//   PROC_CHILD_MAX  -- live DIRECT children (the direct-fork rate).
//
// B-1a': the DEFAULT anon budget a Proc is seeded with, and the hard maximum a
// spawn may raise it to, are BOTH the user pool -- free RAM minus the TCB reserve
// (mm/phys.h, capacity_init) -- so a program is never refused memory while
// free memory exists, and no Proc can be granted more than the machine has.
// The per-Proc budget stays what a parent NARROWS a child with (monotonic
// reduction with no authority; a raise past the parent's own needs
// SPAWN_PERM_MAY_RAISE_PAGE_BUDGET -- CL-5), and the memory-bomb floor is the
// POOL, shared by every non-exempt Proc, which is what keeps N Procs at the
// default from reaching the reserve. History: the default was a 256 MiB
// constant (PROC_PAGE_MAX) with a 4 GiB hard cap; measured on-device (the clade
// gate's CL-5 probe), one template-heavy C++ TU costs ~250 MiB through cc1 and
// real project TUs 500-650 MiB, so the constant did not fit one compile, and a
// Wasm or JS engine reserves 4 GiB regions as a matter of course. Physical
// exhaustion still fails the fault -> proc_fault_terminate (graceful OOM, never
// a box extinction), and the TCB (exempt) keeps its reserve.
#ifdef KERNEL_TESTS
u32 proc_default_page_budget(void);    // = capacity_pool_pages()
#endif // KERNEL_TESTS
u32 proc_page_budget_hard_max(void);   // = capacity_pool_pages()
// The thread budget (ARCH 7.3.5, operator vote 4): seeded to
// min(PROC_THREAD_BUDGET_DEFAULT, the hard max), inherited across rfork, and
// set by a spawn exactly as the page budget is (SPAWN_EXT_THREADS; a raise past
// the spawner's own needs SPAWN_PERM_MAY_RAISE_THREAD_BUDGET). The hard max is
// derived, never pinned: as many threads as the user pool can hold.
#define PROC_THREAD_BUDGET_DEFAULT 4096u
u32 proc_default_thread_budget(void);  // = min(PROC_THREAD_BUDGET_DEFAULT, hard max)
u32 proc_thread_budget_hard_max(void); // = capacity_pool_pages() / THREAD_POOL_PAGES
// CF-3 A audit F1: per-Proc cap on the TRANSIENT heap of its calls (proc_stage_alloc): the
// SYS_RW_MAX kmalloc tier in the read/write/pread/pwrite handlers, and what a path costs.
// 512 KiB = four concurrent 128-KiB bulk ops -- ample for the measured
// build workloads (84% of ops run at in-flight depth 1) while bounding
// the order-5 heap a Proc's BLOCKED ops can pin (a held-open pipe / idle
// socket / hung server holds its bounce for the block's duration) at
// 64x below the unbudgeted threads x SYS_RW_MAX. An op past the budget takes its
// block out of the user pool; if that refuses too, a file's op goes on with the
// 4-KiB stack tier (shorter, never failed) and a conversation's, whose bytes may
// be one datagram, is refused with ENOMEM.
#define PROC_BOUNCE_MAX (512u * 1024u)
#define PROC_CHILD_MAX  256
// PROC_VMA_MAX -- live VMAs (the I-32 FOURTH axis; overcommit, ARCH section 6.5).
// The Linux vm.max_map_count analog. The eager attach path is already transitively
// bounded (each VMA charges >=1 page, so the page budget caps eager VMAs), but a FREE
// lazy reservation (SYS_BURROW_ATTACH_LAZY -- uncharged at attach) reopens a
// VMA-slab DoS this axis closes. Charged at vma_insert / uncharged at vma_remove_in,
// both under p->as->lock; TCB-exempt. 65536 * sizeof(struct Vma) (64 B) = 4 MiB of
// Vma slab for the mappings a space has (7.5 MiB if every one is a struct KeyedVma with a
// struct Stake of its own), and as much again while one long unmap gives back what it took, which
// this does not count (burrow_unmap_ahead).
#define PROC_VMA_MAX    65536u
// PROC_SHARED_MAP_MAX_PAGES -- cross-Proc shared-in mappings (G-2; the I-32
// FIFTH axis; TAPESTRY.md §18.12 R2-F3). burrow_share_into maps ANOTHER Proc's
// memory (a netd flow ring, a tapestryd weave) into this one: those pages are
// charged to the SHARER's own budget (netd's SYS_BURROW_ATTACH page_count /
// tapestryd's DMA pool), NOT the client's page_count -- so without this axis a
// client's shared-in footprint is unbounded AND (the R2-F3 crash leg) a client
// mapping pins a crashed compositor's DMA pages charged to nothing live. 128 MiB
// = room for two live weave generations of a large surface (≤ 2 x 64 MiB across
// a reweave) + a full complement of flow rings; a DoS floor, not an accountant.
// Charged in burrow_share_into / uncharged at the SHARED_IN-flagged VMA's
// teardown (burrow_unmap / vma_drain), all under p->as->lock; TCB-exempt. A waterhole's
// mapping is on this axis too, and only while the total also fits the page_budget
// (addrspace_charge_waterhole_map).
#define PROC_SHARED_MAP_MAX_PAGES  32768u   // 128 MiB at 4-KiB pages
// PROC_HELD_MAX_PAGES -- the memory of the files a Proc's handle table names
// (Dev.held: the ends of hyphae), or its page_budget if that is smaller
// (proc_held_limit; BROWSER-IPC-DESIGN section 9). Apart from the axis above, so
// that files held cannot keep a program from mapping its windows. Counted in
// HandleTable.held_pages under the table lock; TCB-exempt.
#define PROC_HELD_MAX_PAGES        32768u   // 128 MiB at 4-KiB pages

// prowl-1 (docs/PROWL-DESIGN.md section 3.2): the bounded process name -- the
// basename of the execed binary (the resolved namespace path, not caller-
// controlled argv[0]). Fixed-size to keep the Proc cache slot bounded; 32 covers
// the longest v1.0 binary basename ("pouch-stratumd-boot-e2e" = 23) with margin.
// A longer name truncates (best-effort telemetry). Set once at exec via
// proc_set_name; KP_ZERO leaves it "" (a pre-exec / boot Proc reads empty ->
// the formatters substitute "?").
#define PROC_NAME_MAX   32u

struct FidPayer;

// A grant of the `cap` device that waits to be taken (kernel/devcap.c, CORVUS-DESIGN.md
// 5.5.1): made out by corvus to one Proc and kept in that Proc. None waits when cap_mask is 0.
struct cap_grant {
    caps_t cap_mask;
    u64    expiry_ns;      // until when it can be taken (timer_now_ns)
    u64    valid_for_ns;   // CLEARANCE: how long the legate lives from the redeem on, 0 = unbounded
    u32    session_id;     // CLEARANCE: corvus's audit tag
    u8     kind;           // enum cap_grant_kind
    u8     flags;          // CLEARANCE: CAP_GRANT_FLAG_*
    bool   seat_held;      // a graphical grant that waits for SEAT_RESTORED
    u8     pad;
};
_Static_assert(sizeof(struct cap_grant) == 32, "cap_grant is in every Proc");

struct Proc {
    u64               magic;            // PROC_MAGIC
    int               pid;
    int               thread_count;
    enum proc_state   state;             // P2-D
    int               exit_status;       // P2-D: 0 = clean; non-zero = error
    struct Thread    *threads;          // doubly-linked list head (Thread.next_in_proc)

    // P2-D: parent/children linkage. parent is set at rfork time and is
    // rewritten only by proc_reparent_children when the parent exits with
    // live children (no setpgrp at v1.0). children is the head of a singly-
    // linked list of child Procs chained via Proc.sibling. On exit, orphaned
    // children re-parent to init (g_init_proc; 2B-F3, ARCH 7.9 step 6),
    // falling back to kproc (PID 0) while init is not up.
    struct Proc      *parent;
    struct Proc      *children;
    struct Proc      *sibling;

    // P2-D: exit reporting. exit_msg is a pointer to a static or
    // caller-owned string ("ok" for clean exit, anything else for
    // failure). msg lifetime is the caller's responsibility — at v1.0
    // we only pass static literals. Phase 5+ (exec'd userspace) needs
    // a per-Proc exit_msg buffer to copy from user.
    const char       *exit_msg;

    // P2-D / #344: parent's child-reap wait list. Every Thread that calls
    // wait_pid_for registers its OWN stack-local poll_waiter here and parks
    // on its OWN private Rendez; a child entering ZOMBIE (the wakeup edge)
    // owes a walk of it under g_proc_table_lock (child_owed, below), which
    // wakes EVERY registered waiter. This is the #344 multi-waiter lift the old single-
    // waiter `struct Rendez child_done` could not do: a 2nd concurrent waiter
    // tripped sleep's single-waiter assert (-> extinction), so the RW-2
    // 2B-F1/F2 `wait_active` guard had to REFUSE the 2nd caller (-1) rather
    // than serve it -- which broke multi-threaded Go's parallel `go build`.
    // `struct poll_waiter_list` is byte-identical in layout to the old
    // `struct Rendez` (a spinlock + a pointer), so the swap is offset-stable
    // (every following field keeps its pinned offset). The list is the
    // wake-RELAY only; the AUTHORITATIVE "is a matching zombie reapable"
    // decision is wait_pid_for's re-scan of `children` under g_proc_table_-
    // lock (register-then-observe, the poll.c discipline). The owed walk
    // begins UNDER g_proc_table_lock, with a bookmark at the head that
    // proc_free waits out, so the parent stays alive through the walk and no
    // death-wake is lost (I-9).
    struct poll_waiter_list  child_waiters;

    // P2-Eb: territory (Plan 9 Territory). At v1.0 each Proc has its own
    // private Territory (rfork(RFPROC) calls territory_clone). Phase 5+ adds
    // RFNAMEG: shared territory via refcount sharing.
    struct Territory      *territory;

    // P2-Fc: handle table. It grows on demand, up to the Proc's limit
    // (see <thylacine/handle.h>). proc_alloc allocates a fresh
    // empty table; proc_free closes any open handles + releases the
    // table. RFFDG (rfork shared fd table — Plan 9 idiom; v1.0 P2-Fc
    // is one of the slots in a future shared-handle-table design) is
    // forward-looking for the Phase 5+ syscall surface.
    struct HandleTable *handles;

    // P3-Bcb / LINEAGE L-1: the address space. Page-table root, rolling-ASID
    // context, VMA list, the VMA lock and the three I-32 memory axes all live
    // in one refcounted object, so that L-3 (rfork RFMEM) and L-5 (fork) can
    // give two Procs one address space -- which was unrepresentable while these
    // were inline fields here. See <thylacine/addrspace.h> for the membership
    // argument for each field.
    //
    // NULL means kernel-only. kproc is built by proc_init via a direct KP_ZERO
    // alloc and never calls proc_alloc, so it never acquires one. This pointer
    // IS the old `pgtable_root == 0` test: every kernel-Proc check now reads
    // `p->as == NULL`. (The mmu API's own `pgtable_root == 0` rejects are
    // parameter validation on a bare paddr_t -- a different question, unchanged.)
    //
    // Allocated by addrspace_alloc in proc_alloc. An exec swaps it, and the last
    // thread out clears it before the Proc is a ZOMBIE (ARCH 7.9), each under
    // g_proc_table_lock; proc_free drops one that no exit did. So a published Proc
    // that is dying is ALIVE with none for a moment.
    struct AddrSpace  *as;

    // P4-Ib: per-Proc capability bitmask. Drawn from CAP_* in
    // <thylacine/caps.h>. Capabilities monotonically reduce: rfork's
    // child inherits a SUBSET of the parent's caps (at v1.0: empty —
    // children start with no caps unless explicitly granted by a future
    // Phase 5+ capability-grant syscall). kproc starts with CAP_ALL.
    //
    // Pinned by specs/handles.tla:
    //   - HwHandleImpliesCap: holding a hw handle requires CAP_HW_CREATE.
    //   - CapsCeiling:        proc_caps[p] subset of InitialCapsOf(p).
    //   - ReduceCaps invariant: CAP_HW_CREATE can't be dropped while
    //     p still holds any hw handle (v1.0 doesn't expose a drop
    //     syscall; this is structural).
    u64                caps;

    // P5-corvus-syscalls / P5-hostowner-a / P5-corvus-srv: per-Proc
    // one-way flag bits. Zero-initialized at proc_alloc; once set, never
    // cleared. Bits 0-2 are set by the v1.0 hardening syscalls
    // (CORVUS-DESIGN.md §4.1.1); bits 3-4 are kernel-stamped (not
    // syscalls). Like every proc_flags bit, none is propagated by rfork
    // (rfork_internal deliberately does not copy proc_flags).
    //
    // PROC_FLAG_NODUMP   (bit 0) — set by SYS_SET_DUMPABLE(0). The
    //                              EXTRACTION seal (DEBUG-FS-DESIGN 3.2):
    //                              while set, every /proc/<pid> file that
    //                              hands out something the Proc HOLDS is
    //                              refused to every OTHER Proc, CAP_HOSTOWNER
    //                              included -- environ, maps, ns, cwd, exe,
    //                              cmdline, and the READ direction of mem,
    //                              regs, fpregs and kregs (devproc_kind_is_image).
    //                              Self is exempt. It never gates status,
    //                              sched or imperium: those are the kernel's
    //                              record ABOUT a Proc, and an audited Proc
    //                              must not be able to switch off the audit.
    //                              Future core-dump paths must also refuse.
    //                              Set at startup by corvus and login, both
    //                              of which also set NOTRACE.
    // PROC_FLAG_NOTRACE  (bit 1) — set by SYS_SET_TRACEABLE(0), and on whoever
    //                              makes a memory account (ACCOUNT_CHILD). The CONTROL
    //                              seal: devproc_debug_authorized refuses
    //                              every caller, CAP_HOSTOWNER included --
    //                              attach, step, breakpoints, wait, kregs,
    //                              kstack, and mem/regs/fpregs in BOTH
    //                              directions. stop/start/exitkill answer to
    //                              the attach SLOT, so a debugger attached
    //                              before the seal keeps them.
    //                              NODUMP alone does not make a Proc safe
    //                              from a peer that may still DRIVE it (a
    //                              driver can make it disclose itself), so a
    //                              Proc guarding a secret sets both --
    //                              SPAWN_PERM_SEAL does.
    //                              Both bits are written only by proc_seal(),
    //                              under g_proc_table_lock.
    // PROC_FLAG_MLOCKED  (bit 2) — set by SYS_MLOCKALL. When set,
    //                              future swap-out paths must skip
    //                              this Proc's pages. v1.0 has no
    //                              swap; same scaffolding pattern.
    // PROC_FLAG_CONSOLE_ATTACHED (bit 3) — kernel-stamped (NOT a
    //                              syscall) via proc_mark_console_-
    //                              attached() on a Proc spawned through
    //                              joey's console-login chain. The
    //                              local-console trust anchor for
    //                              hostowner elevation: corvus's
    //                              ADMIN_ELEVATE grants CAP_HOSTOWNER
    //                              only to a console-attached peer
    //                              (CORVUS-DESIGN §5.5; specs/corvus.tla
    //                              HostownerRequiresConsole). NOT
    //                              propagated by rfork (see
    //                              rfork_internal) — only an explicit
    //                              proc_mark_console_attached confers
    //                              it (corvus.tla MarkConsoleAttached).
    // PROC_FLAG_MAY_POST_SERVICE (bit 4) — kernel-stamped (NOT a
    //                              syscall) via proc_mark_may_post_-
    //                              service(). The post-gate for the
    //                              /srv service registry: SYS_POST_-
    //                              SERVICE refuses a Proc that does not
    //                              carry this bit (CORVUS-DESIGN §6.1;
    //                              specs/corvus.tla MarkMayPost /
    //                              PostService). joey stamps it on the
    //                              corvus Proc it spawns — so an
    //                              ordinary Proc cannot post or hijack
    //                              /srv/corvus, and a tombstoned name is
    //                              re-postable only by a marked Proc.
    //                              NOT propagated by rfork.
    //
    // Bits 0-2: per CORVUS-DESIGN.md C-2, corvus (and per-user stratumd)
    // call all three hardening syscalls at startup; the flags are
    // visible via future debug surfaces for audit verification.
    u32                proc_flags;


    // #344: formerly `wait_active`, the RW-2 2B-F1/F2 per-Proc wait_pid_for
    // serialization that refused a genuinely-concurrent 2nd waiter with -1.
    // The #344 multi-waiter lift -- a per-Thread stack `poll_waiter` on
    // `child_waiters` + the g_proc_table_lock-protected re-scan (replacing the
    // single-waiter `child_done` Rendez + the lockless `wait_pid_cond` walk
    // that the guard existed to protect) -- RETIRES the guard: all may wait.
    // The field's four bytes stay so every following field holds its pinned
    // offset; they hold note_caught now.
    //
    // ARCH 8.8.3: the caught-note latch (low half) and its unwind claim (high
    // half), one bit per note family; CAUGHT_LATCH_MASK below has the
    // discipline. A word of its own, not proc_flags bits: the claim's CAS needs
    // both halves in one word, and no reader needs either half together with a
    // proc_flags bit. NOT propagated by rfork; KP_ZERO at proc_alloc.
    u32                note_caught;

    // P5-corvus-srv: the kernel's per-Proc identity tag — the
    // thylacine's stripe pattern; every animal's is unique. Drawn from
    // a monotonic kernel counter at proc_alloc (kproc + every rfork
    // child get a fresh value — an rfork child's `stripes` DIFFERS from
    // its parent's, so a child is structurally distinct, never an
    // inherited identity). Immutable for the Proc's life — no API
    // mutates it after proc_alloc. `stripes == 0` is a reserved fail-
    // closed sentinel: an unstamped or torn-read Proc reads 0 and
    // authorizes nothing. It is the kernel's unforgeable answer to
    // "is this the same Proc?" — read via proc_stripes by SYS_SRV_PEER
    // (P5-corvus-srv-impl-a3) to stamp a /srv connection's peer
    // identity (CORVUS-DESIGN.md §6.3; specs/corvus.tla ConnRecord.peer).
    u64                stripes;

    // (LINEAGE L-1: the VMA lock moved to AddrSpace.lock -- it serializes the
    // VMA list, so it belongs to the address space that owns the list, not to
    // any one Proc sharing it. Reached as `&p->as->lock`; the #713 discipline
    // and the lock order are unchanged. See <thylacine/addrspace.h>.)

    // P6-pouch-signals-impl (sub-chunk 13a): per-Proc note state.
    //
    // `notes` is the per-Proc note queue — heap-allocated by proc_alloc via
    // notes_queue_alloc; freed by proc_free. The queue is ~544 bytes
    // inline; we pointer it to keep the Proc cache slot compact (same
    // pattern as handles, territory). NULL only briefly during proc_alloc/
    // proc_free; ALIVE Procs always carry a valid pointer.
    //
    // `handler_va` is the registered async-handler entry point (user-VA).
    // 0 = no handler (the fd-shaped path is the only consumer; the EL0-
    // return-tail check leaves all notes queued for devnotes_read). Set
    // by SYS_NOTIFY; cleared by SYS_NOTIFY(0).
    //
    // F13 audit close: at v1.0 `handler_va` is NOT inherited across
    // rfork — the child Proc starts with handler_va == 0 (the
    // proc_alloc KP_ZERO default). The Plan 9 inherit-on-fork semantic
    // is deferred to v1.x alongside RFNOTEG, when the rfork primitive
    // gains real fork-without-exec semantics. v1.0 SYS_SPAWN-shaped
    // creation always replaces the binary, so the parent's handler_va
    // wouldn't apply to the child's code anyway.
    //
    // F9 audit close: reads/writes use __atomic_load_n / __atomic_store_n
    // with acquire / release ordering so multi-thread Procs observe a
    // coherent value across CPUs.
    //
    // ARCH §7.6.2 invariants: the queue is the truth; the fd is a view;
    // the handler is the legacy consumer. The discipline holds at v1.0
    // (single-thread Procs at start; multi-thread per sub-chunk 9a).
    struct NoteQueue  *notes;
    u64                handler_va;

    // A-1a: durable identity (docs/IDENTITY-DESIGN.md §3.3 + §9.1).
    // INHERITED across rfork/spawn (rfork_internal copies parent->child);
    // kproc is stamped {PRINCIPAL_SYSTEM, GID_SYSTEM} at proc_init; the
    // spawn thunk optionally overrides via proc_apply_identity when the
    // parent holds CAP_SET_IDENTITY. KP_ZERO at proc_alloc leaves these at
    // INVALID (0) — the fail-closed transient before inherit/stamp runs.
    // NEVER mutated on a running Proc that another Proc observes (the
    // override lands in the child's own thunk before userland_enter), so a
    // plain read is a coherent snapshot. supp_gids[0..supp_gid_count) are
    // live; the tail is zeroed. Identity confers NO caps (I-22): caps flow
    // only through cap_mask; these fields gate the PERMISSION axis (A-2d),
    // never the CAPABILITY axis.
    u32                principal_id;
    u32                primary_gid;
    u32                supp_gids[PROC_SUPP_GIDS_MAX];
    u8                 supp_gid_count;

    // gcpark-b: the POSIX signal the Proc died of (notes.h NOTE_SIG_*), 0 for a
    // Proc that exited. term_sig is the ZOMBIE record, written beside
    // exit_status by proc_become_zombie_locked and read by wait_pid_for, both
    // under g_proc_table_lock. group_term_sig is the group-termination stash,
    // group_exit_code's companion: written once, in the set-once claim that
    // publishes group_exit_msg, and read by the last Thread out, again under
    // g_proc_table_lock (I-24). Bytes, not ints: a signal is 1..127.
    u8                 term_sig;
    u8                 group_term_sig;
    u8                 _pad_identity;      // explicit align padding

    // SYS_EXIT_GROUP / cross-Proc kill cross-thread shootdown (ARCH §7.9.1,
    // invariant I-24). NULL = no group termination in progress; non-NULL =
    // proc_group_terminate has flagged every Thread of this Proc to die at
    // its next EL0-return die-check, and the LAST Thread out (thread_exit_self)
    // transitions the Proc to ZOMBIE with THIS msg (status derived as exits()
    // does: "ok" -> 0, else -> 1) instead of the default 0/"ok". Set ONCE via
    // an atomic CAS in proc_group_terminate (first msg wins; a racing second
    // group-terminate is a no-op); never cleared (the Proc is terminating).
    // Read __ATOMIC_ACQUIRE at every EL0-return die-check + thread_exit_self's
    // last-out path; the release/acquire pairing gives a cross-CPU peer a
    // coherent view independent of any lock. KP_ZERO inits it to NULL. NOT
    // propagated by rfork (a transient terminating state, not an inherited
    // property).
    const char        *group_exit_msg;

    // A-4a legate elevation (IDENTITY-DESIGN.md §9.8, invariant I-25). A
    // "legate" is the durable user (principal_id UNCHANGED) granted extra
    // caps for a bounded scope via the `cap` device clearance redeem
    // (devcap.c). These tag the scope; KP_ZERO -> not-a-legate.
    //   legate_scope_id    -- the scope this Proc belongs to (0 = none).
    //     Set on the legate ROOT at redeem (fresh, monotonic); INHERITED
    //     across rfork (a child of a scoped Proc joins the scope, carrying
    //     only the fork-grantable subset of the caps -- the elevation-only
    //     members are rfork-stripped, I-2). The subtree-membership tag the
    //     teardown walk matches on.
    //   legate_session_id  -- ephemeral attribution id (0 = not a legate).
    //     Audit reads "principal P via legate-session N". Set on the root
    //     at redeem; inherited across rfork. Durable principal_id is
    //     UNCHANGED by elevation (scripture §3.1).
    //   legate_valid_until -- ns deadline (0 = none); copied from the
    //     grant, inherited across rfork. On `now > legate_valid_until`
    //     (checked at the EL0-return tail) the whole scope is torn down.
    // PROC_FLAG_LEGATE_ROOT (proc_flags) marks the redeeming Proc; when it
    // DIES the scope is torn down (proc_group_terminate each member). The
    // teardown fires from proc_become_zombie_locked -- the shared ZOMBIE
    // chokepoint -- so it covers EVERY death path (a clean exit AND a kill /
    // group-terminate / SYS_EXIT_GROUP death), not only exits() (A-4a audit
    // F1). The flag is NOT propagated by rfork (proc_flags never are), so a
    // child is a scope MEMBER, never a second root. Evaporation = scope
    // teardown (reuses the #809/#811 cascade): no elevated Proc outlives
    // the scope. A-4a-2a lands these fields + the rfork-inherit + the
    // membership tag; the devcap redeem that SETS them (creates a legate)
    // and the teardown triggers (the zombie-chokepoint root death + the
    // EL0-tail valid_until expiry) land together in A-4a-2b -- so a legate
    // never exists without its teardown (I-25 holds at every commit).
    u32                legate_session_id;
    u32                legate_scope_id;
    u64                legate_valid_until;

    // #65 (invariant I-32): per-Proc resource-floor counters. A DoS bound,
    // NOT a privilege axis -- they cap a non-TCB Proc's resource use so a
    // fork/thread/memory bomb hits a clean limit instead of stressing the
    // allocator toward the box-killing cliff. `live_threads`, admitted against
    // `thread_budget`, is the third counter.
    //
    // page_count -- moved to AddrSpace.page_count at LINEAGE L-1 (it counts the
    //   ADDRESS SPACE's pages, so sharing an address space must mean sharing one
    //   charge; the per-Proc cap becomes a per-AS cap, and a fork bomb is still
    //   bounded because N children means N address spaces). Reached as
    //   `p->as->page_count`; the charge discipline is unchanged -- under the AS
    //   lock, so the cap stays EXACT, with __atomic_load_n for stat readers.
    // child_count -- live DIRECT children == the length of the `children` list.
    //   ++ at proc_link_child, -- at proc_unlink_child, and re-based at
    //   proc_reparent_children (adopter += N) -- all under g_proc_table_lock.
    //   The child cap is checked EARLY in rfork_internal (before the heavy
    //   proc_alloc/territory_clone/thread_create), so it carries a bounded
    //   TOCTOU overshoot (<= ncpus-1 concurrent spawners) -- acceptable for a
    //   floor (a bound, not an exact accountant).
    // NEITHER is propagated by rfork (a child starts with its own zeroed
    // counts -- KP_ZERO). PRINCIPAL_SYSTEM Procs (the TCB) maintain the
    // counters for observability but are EXEMPT from the caps
    // (proc_resource_exempt).
    u32                child_count;

    // I-34 (ARCH section 28; docs/MENAGERIE.md section 4; specs/allowance.tla):
    // the per-Proc hardware allowance -- the narrowing of CAP_HW_CREATE the
    // warden confers when it spawns a per-device driver. NULL = BROAD (the
    // warden + the existing trusted servers, bounded only by the I-5 kernel
    // reservation -- the as-built v1.0 behavior). Non-NULL = NARROWED: the
    // driver may create KObj_MMIO/IRQ/DMA only within the conferred set, and
    // only while not revoked. Heap-allocated by proc_confer_allowance; deep-
    // copied across rfork by allowance_clone_into (a narrowed parent's child
    // is equally narrowed -- the hardware-axis analog of caps' monotonic
    // reduction, I-2); freed by proc_free (allowance_free). KP_ZERO inits it
    // NULL (broad/none). See <thylacine/allowance.h>.
    struct Allowance  *allowance;

    // (LINEAGE L-1: the I-32 FOURTH axis, vma_count, moved to
    // AddrSpace.vma_count -- it bounds the VMA slab, and the VMA list lives in
    // the address space. Reached as `p->as->vma_count`; the discipline is
    // unchanged -- ++ at vma_insert gated on PROC_VMA_MAX unless exempt, -- at
    // vma_remove_in, both under the AS lock so the cap stays EXACT.)

    // CL-5's page_peak (the high-water mark of page_count, the Linux
    // /proc/<pid>/status VmHWM analog) is NOT here. It went with page_count to
    // struct AddrSpace at the aux-2 merge -- see addrspace.h.
    //
    // Worth stating rather than silently omitting, because the auto-merge left
    // it behind here: aux's L-1 moved page_count out, main's CL-5 added
    // page_peak in, and neither side conflicted, so the merged tree briefly had
    // a high-water mark tracking a counter in a different struct. A peak
    // separated from its counter is not a peak. Reached as `p->as->page_peak`.

    // G15 (ARCH section 9.7): the per-Proc environment group -- the Plan 9 Egrp
    // surfaced as the per-Proc /env directory (devenv). Lazily allocated (NULL ==
    // empty), deep-COPIED across rfork by env_clone_into (the Plan 9 default-copy;
    // the reserved RFENVG share-flag stays deferred); proc_free drops this
    // Proc's reference (env_free), and an open /env/NAME Spoor holds one too,
    // so the Env can outlive the Proc. KP_ZERO inits it NULL. Shared across a
    // Proc's threads (one p->env, env->lock serializes). See <thylacine/env.h>.
    struct Env        *env;

    // CF-3 A audit F1 (an I-32-shaped resource axis): live TRANSIENT bounce
    // bytes -- the byte-I/O syscall staging's heap tier currently allocated
    // by this Proc's in-flight reads/writes. Charged before the kmalloc,
    // uncharged at the free on every path. A blocked dev->read/write (a
    // held-open pipe, an idle socket, a hung server) holds its charge for
    // the block's duration, so the cap bounds the order-5 heap a Proc can
    // pin: an over-budget op DEGRADES to the stack tier (a short op, never
    // a failure). PRINCIPAL_SYSTEM is exempt per proc_resource_exempt (the
    // I-32 pattern; the counter is not maintained for exempt Procs -- the
    // charge and uncharge gates are symmetric). NOT propagated by rfork
    // (KP_ZERO -> 0). __atomic_* CAS charge / fetch_sub uncharge; no lock.
    u64                bounce_bytes;

    // 8a-1b (I-39; docs/DEBUG-FS-DESIGN.md section 7.2): the one-debugger attach
    // slot. NULL = not being debugged; non-NULL = the /proc/<pid>/ctl Spoor that
    // holds the debug attach (an IDENTITY TOKEN only -- NEVER dereferenced, only
    // compared for pointer-equality, so no spoor_ref is taken and the debugger's
    // fd Spoor and this target have independent lifetimes: no cross-ref, no UAF).
    // Guarded by g_proc_table_lock: claimed (attach), released (detach / the
    // ctl-fd close hook, incl. debugger death via #68/#926 close-at-exit), and
    // -- from 8a-1b-beta -- read by proc_group_terminate's death cascade, all
    // under proc_for_each. A second attach on a non-NULL slot is Einuse (the Plan
    // 9 one-debugger-per-target shape). KP_ZERO at proc_alloc inits it NULL, so a
    // reused Proc struct never carries a stale token. NOT propagated by rfork.
    struct Spoor      *debug_owner;

    // 8a-1b-beta (I-39; docs/DEBUG-FS-DESIGN.md section 4.2/4.4): the per-Proc
    // debugger stop flag (the model's `sflag`). 0 = run, 1 = a debugger has
    // requested every thread park at its next EL0-return checkpoint. SET (RELEASE)
    // by proc_debug_stop_deliver, CLEARED (RELEASE) by proc_debug_resume -- the
    // clear is ordered BEFORE the resume's per-peer wake so a thread registering
    // on the tail after the wake re-observes the cleared flag (the I-9 register-
    // then-observe close, the mirror of proc_group_terminate's set-before-walk).
    // READ (ACQUIRE) at the EL0-return tail (el0_return_stop_check) + in the park
    // wake-cond. A plain u32 driven by __atomic_* (the group_exit_msg / proc_flags
    // idiom). KP_ZERO -> 0 (a reused struct never carries a stale stop); NOT
    // propagated by rfork (a spawned child is not being debugged).
    u32                debug_stop_req;

    // PTY-1f (I-20 stop leg; PTY-DESIGN.md section 4; specs/pty_stop.tla
    // stopOwners): the SECOND, INDEPENDENT stop owner -- the job-control
    // stop (an uncaught tty:susp on a foreground-group member). A thread
    // parks at its EL0-return checkpoint (or the sleep/tsleep stop detour)
    // iff `debug_stop_req | job_stop_req` (proc_stop_requested), and each
    // resume clears ONLY its own owner: proc_job_resume_one_locked clears
    // THIS flag (the tty:cont fan / SYS_TTY_CONT / the F8 teardown + orphan
    // rule), proc_debug_resume clears only debug_stop_req -- a tty:cont can
    // never run a debugger-stopped thread (StopCompatI39; the
    // BUGGY_DOUBLE_STOP counterexample). Death overrides both: the park
    // loop's group_exit_msg check precedes, and proc_stop_requested answers
    // false once group_exit_msg is set (the models' GroupDie clears
    // stopOwners; the kernel keeps the flags and gates the predicate).
    // SET (RELEASE) by proc_job_stop_pgrp's uncaught-susp arm (the pts SIGTSTP
    // fan) AND proc_job_stop_proc (the prowl-4 /proc/<pid>/ctl `suspend`),
    // both under g_proc_table_lock; CLEARED (RELEASE) by the job-resume paths
    // (proc_job_cont_pgrp / proc_job_cont_proc) under the same lock; READ
    // (ACQUIRE) at the park predicate sites, exactly the debug_stop_req
    // discipline. Occupies the pad slot after debug_stop_req
    // (same cache line as the debug flag -- the tail's fast path reads both;
    // no struct growth). KP_ZERO -> 0; NOT propagated by rfork.
    u32                job_stop_req;

    // 8a-2b (I-39; DEBUG-FS-DESIGN section 5): the per-Proc hardware-breakpoint
    // table (struct debug_hw, arch/arm64/hwdebug.h). NULL = no breakpoints (the
    // overwhelmingly common case); non-NULL = lazily kmalloc'd on the first
    // `hwbreak` ctl verb and freed at proc_free (never at detach -- so the
    // context-switch reader hwdebug_switch_in never derefs freed memory; detach
    // clears the table to bp_count=0 instead). The POINTER is set once (RELEASE)
    // under g_proc_table_lock when the target is fully-stopped, read (ACQUIRE) in
    // the ctx-switch install hook + the EC-0x30 handler. The table CONTENTS
    // (bp_count/bp_va) are mutated only stopped (add/remove) or benign-running
    // (detach's count=0), guarded by the atomic bp_count. KP_ZERO inits it NULL;
    // NOT propagated by rfork (a spawned child is not being debugged).
    struct debug_hw   *debug_hw;

    // 8c-2 #95 (I-39; DEBUG-FS-DESIGN section 5c): the debugger's FOCUS thread --
    // the M whose frame /proc/<pid>/{regs,fpregs,kregs,kstack} + the step verb
    // report. NULL = report main (proc_main_thread_locked; the manual-stop /
    // attach default). A multi-M Go breakpoint fires on whichever M runs the
    // migrated goroutine, NOT main, so without this the debug-fs reports main's PC
    // (not the bp) and the debugger cannot attribute the stop -> an auto-resume
    // loop. SET (RELEASE) to current_thread() by proc_debug_fault_stop -- the ONE
    // path every bp/step/wp EC fire routes through, so the firing M becomes the
    // focus uniformly. CLEARED (RELEASE) to NULL by proc_debug_resume (the focus is
    // valid only for the current stop; a manual ctl `stop` follows a resume, so it
    // reads NULL -> main, preserving the attach/8a-2b single-thread behavior).
    // READ (ACQUIRE) under p->threads_lock: devproc_focus_thread validates the
    // pointer is still a live thread of `target` (else main). NO UAF -- and the
    // load-bearing reason is the threads_lock PIN, not a stop gate (#95-audit
    // F1): every unlink from p->threads holds p->threads_lock and comes before the free --
    // thread_reap_dead, which clears a focus naming the thread it frees in the
    // same hold, and the joiner and creator frees -- so a pointer that matches an
    // in-list thread under the lock is a live struct, and the in-list validation
    // rejects any stale/foreign one. The fully-stopped gate is an ADDITIONAL
    // property of the mem / regs / kregs / step readers but NOT of the 8b settled
    // kstack, so it is not the safety net -- the pin + validation are (do not
    // delete the validation loop as "redundant"). KP_ZERO inits it NULL; NOT
    // propagated by rfork.
    struct Thread     *debug_focus_thread;

    // PTY-1a (PTY-DESIGN.md section 4; POSIX sessions + process groups).
    // sid = the session id (the session leader's pid); pgid = the process-
    // group id (the group leader's pid). UNLIKE the debug/resource tail
    // fields these ARE rfork-INHERITED (a child joins its parent's session
    // + group -- POSIX fork semantics; rfork_internal copies them in the
    // identity-inherit block). A parentless Proc defaults to its own
    // session/group (sid = pgid = pid, stamped beside the pid at both
    // assignment sites). Mutated ONLY by proc_setsid / proc_setpgid under
    // g_proc_table_lock; read by the tty seam (fg-pgid routing, PTY-1d),
    // notes_post_pgrp (PTY-1b), and the SYS_WAIT_PID pgrp selectors
    // (PTY-1e). Values are pids (< 2^31), stored u32 per the design.
    u32                sid;
    u32                pgid;

    // PTY-1e (PTY-DESIGN.md section 4; the wait extension). The per-child
    // report latches -- the Linux CLD_STOPPED/CLD_CONTINUED shape. A
    // WAIT_UNTRACED / WAIT_CONTINUED wait_pid_for REPORTS a latched child
    // (returns its pid + a packed status WITHOUT reaping -- report-is-not-
    // reap, round-2 R2-F6) and consumes the latch exactly once, under
    // g_proc_table_lock. SET by the job-stop park / tty:cont resume
    // (PTY-1f -- the setters also wake the parent's child_waiters, the
    // fresh I-9 edge; until 1f nothing sets them, so the report arms are
    // complete-but-quiescent). KP_ZERO-fresh false; never rfork-inherited
    // (a new child has no pending report). A latch set while no wait
    // requests its flag stays LATCHED (a plain wait neither sees nor
    // consumes it).
    // The stop's latch is the signal to report it by (NOTE_SIG_TSTP, NOTE_SIG_TTIN),
    // 0 for none.
    u8                 stop_report;
    bool               cont_report_pending;

    // EXITKILL (I-39 die-with-launcher; DEBUG-FS-DESIGN.md §5d; designed
    // 2026-07-23): set when a debugger LAUNCHED this target and wants it killed on
    // the debugger's death (the PTRACE_O_EXITKILL analog). Set by the ctl `exitkill`
    // verb (owner-gated); read + honored by devproc_debug_release_cb, which
    // proc_group_terminate's a marked ALIVE target on debugger death instead of
    // proc_debug_resume (the Plan 9 resume would orphan a launched debuggee to init
    // to run forever). Cleared on attach (fresh slot), explicit detach (which still
    // resumes -- the debugger's deliberate choice), and release -- all under
    // g_proc_table_lock, serialized with debug_owner, so it is a plain bool (no
    // atomic). NOT rfork-inherited (per-slot debug state, like debug_owner /
    // debug_stop_req). Occupies a tail pad byte @346 (the exe_path-offset and
    // sizeof asserts below are the authoritative layout; VIVARIUM's phenotype +
    // the exe_path/name fields have since grown the total past 352).
    bool               debug_exitkill;

    // VIVARIUM (docs/VIVARIUM.md §5.1 + §12; invariant I-43): this Proc's ABI
    // mode -- how its syscall numbers and argument structures are DECODED at
    // the syscall entry. PHENO_NATIVE (0) is both the default and the
    // KP_ZERO-fresh value, which is the fail-safe direction: a Proc is never
    // INFERRED into a non-default ABI, only DECLARED into one by its vivarium
    // (the Q3 resolution -- EI_OSABI cannot discriminate in either direction,
    // so no ELF byte may set this). Set ONLY at exec; there is deliberately no
    // syscall that changes a Proc's own phenotype at runtime.
    //
    // I-43: a phenotype confers ABI SHAPE, NEVER AUTHORITY. Every capability
    // check, namespace resolution, handle right, permission check and resource
    // charge remains the native one, applied identically to a phenotyped and a
    // native Proc -- a translated call must land on the SAME sys_*_for_proc
    // body, through the SAME gates, that a native caller reaches.
    //
    // rfork-INHERITED (unlike the debug_* slots): a Linux process that forks
    // must produce a Linux child, or the child's first syscall mis-decodes.
    // Occupies the tail pad byte @347 (after debug_exitkill @346); the asserts
    // below are the authoritative layout -- shared_map_pages has since moved to
    // AddrSpace and the total has grown past 352.
    u8                 phenotype;

    // (LINEAGE L-1: the I-32 FIFTH axis, shared_map_pages, moved to
    // AddrSpace.shared_map_pages -- vma.h states its invariant as
    // `shared_map_pages == sum of pages of SHARED_IN VMAs`, and both the charge
    // and the uncharge run off the VMA list, which lives in the address space.
    // Two Procs sharing an AS would otherwise keep divergent counts for one VMA
    // set, and the uncharge would not know whose counter to decrement. Reached
    // as `p->as->shared_map_pages`; the discipline is unchanged.)

    // prowl-1 (PROWL-DESIGN.md section 3.2): the process name -- the basename of
    // the execed binary. Set once at exec (proc_set_name, from the resolved
    // Spoor path / the boot-chain literal); NUL-terminated, "" until set. Read
    // by /proc/<pid>/status + /ctl/procs. NOT rfork-inherited by the field
    // itself, but the child re-execs and re-stamps its own name at exec_setup.
    char               name[PROC_NAME_MAX];

    // #240 (I-20; the freshness guard on #15's deferred stop): the stop notes
    // (tty:susp, tty:ttin) that were posted since the last cont, as a set of
    // notes_stop_bit. proc_job_stop_self applies a stop only for a note whose
    // bit is set. A bit for each: with one for both, the post of the one note
    // would make an old one of the other name fresh again, and stop a job
    // against its cont (specs/pty_stop_pair.tla).
    //
    // It exists because #15 turned "stop now" into "stop later". Pre-#15 the
    // uncaught susp set job_stop_req under g_proc_table_lock in the same
    // critical section that decided it, so no window existed. Post-#15 the
    // decision is made at POST and applied at the handler's SYS_NOTED(NDFLT)
    // -- a gap spanning a full EL0 handler execution, interruptible by
    // preemption, page faults and syscalls. A cont landing inside that gap
    // finds job_stop_req still 0, returns from proc_job_resume_one_locked
    // without doing anything, and is then overwritten by the stop it was meant
    // to prevent. That is a job nobody can resume: the pts teardown's
    // hup-then-cont rescue (which the PTY-1 close named as the carrier-loss
    // guarantee) fires exactly there.
    //
    // The guard is deliberately a FLAG and not a queued-note predicate: a
    // "refuse while an unconsumed tty:cont is queued" test is satisfiable and
    // was checked, but a notes-fd reader can consume the cont, a mask can
    // defer it and a future coalescing change could drop it -- all of which
    // silently re-open the window. Nothing but the stop machinery reads or
    // writes this word.
    //
    // SET (RELEASE, each note its own bit) by notes_arm_susp_stop_locked, on
    // the commit of any note whose g_known_notes `dfl` column is STOP -- inside notes_post, so every
    // present and future poster is covered by construction rather than by
    // remembering to stamp. CLEARED (RELEASE) at the TOP of
    // proc_job_resume_one_locked, BEFORE its `job_stop_req == 0` early return
    // -- the placement IS the fix, since the not-yet-stopped target is the
    // whole case. READ (ACQUIRE) in proc_job_stop_self under
    // g_proc_table_lock, which is also where the clear's own caller holds it,
    // so the read cannot straddle a concurrent cont. Occupies the 4-byte pad
    // between name[] and exe_path -- no struct growth. KP_ZERO-fresh 0 (a
    // reused struct never carries a stale arm, and 0 means "do not stop",
    // the fail-safe direction); NOT rfork-inherited (a fresh child has no
    // pending susp).
    u32                susp_stop_armed;

    // VIVARIUM V-4a-0: the namespace name of the executable this Proc is
    // running -- the #66 `Path` of the Spoor `exec_resolve_from_namespace`
    // resolved, ref-held for the Proc's life. The source for
    // `/proc/<pid>/exe`, which the diorama re-presents as Linux's
    // `/proc/self/exe` (VIVARIUM.md section 6.3 Tier 1).
    //
    // COMPLEMENTARY TO `name[]` ABOVE, not redundant with it, though the two
    // were written independently on separate branches and both originally
    // claimed offset 352. `name[]` is a bounded COPY of the BASENAME, which is
    // what a process listing wants and which survives a Path-alloc failure;
    // `exe_path` is the FULL absolute path, which is what Linux's
    // readlink("/proc/self/exe") means and which a basename cannot reconstruct.
    // Deriving one from the other is a plausible later tidy-up -- recorded as a
    // follow-up rather than done inside a merge resolution, since collapsing
    // them changes both prowl's and the diorama's contracts.
    //
    // Why the kernel has to hold it: nothing else does. The Image cache is
    // qid-keyed, the text Burrow knows no name -- so `/proc/<pid>/exe` cannot be
    // rendered from any existing surface, and a userspace server cannot invent
    // it without becoming an authority (VIVARIUM.md section 6.2). The resolver
    // already holds exactly the right string; this pins a ref to it.
    //
    // STRICTLY NON-LOAD-BEARING (I-33, inherited from Path): nothing resolves,
    // permits, or decides through it. NULL is a valid state and renders as an
    // empty file -- kproc and the init-load `/joey` (which predates any
    // namespace, so it takes the blob path) legitimately have none, and a
    // Path-alloc failure leaves it NULL without failing the exec.
    //
    // Lifetime: set ONLY at the tail of a SUCCESSFUL exec_setup_from_spoor
    // (proc_set_exe_path: ref-new-then-unref-old, so a re-exec never transits
    // through a dangling pointer), rfork-INHERITED (a fork-without-exec keeps
    // running the parent's binary; every v1.0 spawn then execs and replaces
    // it), released at proc_free. Read locklessly by /proc: the Path string is
    // immutable and its ref is held for the whole read window by the reader's
    // g_proc_table_lock (the #57a-F2 envelope).
    struct Path       *exe_path;

    // CL-5 (Clade F4; docs/LLVM-DESIGN.md section 7): this Proc's anon-page
    // budget -- what proc_page_charge caps against, replacing a former hardcoded
    // constant. Seeded to proc_default_page_budget() (B-1a': the user pool) and
    // bounded by proc_page_budget_hard_max() (the same pool).
    //
    // INHERITED across rfork/spawn, and that is load-bearing rather than
    // incidental: the toolchain chain is ut -> make -> clang -> cc1, and make and
    // clang are POUCH ports calling posix_spawn. They know nothing about
    // Thylacine budgets, so a spawn-time-only budget could never reach cc1 --
    // the process that actually needs the memory -- without patching every link.
    // Inheritance means ONE raise at the build root covers the whole tree. This
    // is why Linux rlimits are inherited across fork/exec too.
    //
    // A spawn may LOWER a child's budget with no authority (monotonic reduction,
    // the I-2 shape -- a free sandboxing primitive). RAISING requires
    // SPAWN_PERM_MAY_RAISE_PAGE_BUDGET, gated exactly like the audited
    // SPAWN_PERM_MAY_POST_SERVICE one-hop delegation (console-attached, or a
    // caller that already holds it).
    //
    // Never 0 on a live Proc: proc_alloc seeds it, rfork copies it, and the
    // spawn path validates into [1, proc_page_budget_hard_max()]. PRINCIPAL_SYSTEM is
    // exempt from the cap entirely (proc_resource_exempt), so the TCB's budget
    // is maintained but not consulted.
    u32                page_budget;
    // The thread budget (ARCH 7.3.5): what live_threads + loom_sqpoll_count is
    // admitted against (proc_thread_room_locked). Seeded to
    // proc_default_thread_budget(), inherited across rfork, stamped by a spawn
    // before EL0 within [1, proc_thread_budget_hard_max()]; never 0 on a live
    // Proc. Atomic: devproc reads it lockless cross-Proc, as page_budget.
    u32                thread_budget;

    // VIVARIUM V-6b: the per-Proc Linux signal disposition table, or NULL.
    //
    // Lazily allocated on the Proc's first TRANSLATED `rt_sigaction` (so a
    // native Proc, and a guest that never touches signals, pays only this
    // pointer) and freed at proc_free. NOT rfork-inherited: the `handler_va`
    // precedent (notes.h F13) plus the fact that v1.0 Proc creation always
    // replaces the binary, so a parent's dispositions describe code the child
    // is not running.
    //
    // Installed with a compare-exchange, loser frees -- the alloc happens
    // outside every lock (the 8a-2b debug_hw shape).
    //
    // LOCK-FREE ENTRY ACCESS, AND WHY (task #97 replaced a wrong paragraph
    // here; task #158 replaced its REASON, which had expired the same way;
    // task #254 added the axis all three of them missed).
    //
    // Entries are read and written with no lock, and there are TWO independent
    // axes of concurrency here. Every previous version of this paragraph
    // answered only the first and read as though it had answered both.
    //
    //   INTRA-Proc (peer threads of `p`): excluded. A PHENO_LINUX Proc cannot
    //   obtain a peer thread -- the mechanism is spelled out below -- so there
    //   is no peer to race and nothing to serialise. This is what the writers
    //   (rt_sigaction, SA_RESETHAND) rest on, and it is why they are safe.
    //
    //   CROSS-Proc (another Proc's CPU reading THIS table): NOT excluded, and
    //   real. notes_post's SIG_IGN hook, notes_arm_intr_terminate_locked and
    //   the ^Z fan's disposition gate each take an arbitrary Proc and read its
    //   dispositions lock-free. Sound because the POINTER is stable for the
    //   life of the Proc -- lazily CAS-installed once, reset IN PLACE at exec,
    //   freed only at proc_free where the Proc itself is gone (#254; exec used
    //   to free it here, which was a use-after-free read) -- and because the
    //   VALUE a racing reader observes is covered by the POSIX latitude stated
    //   at the end of this comment, at the granularity of one FIELD: every
    //   entry field is accessed as one atomic u64 (`handler` published last
    //   on install, zeroed first on reset -- vivarium.c, "the access
    //   discipline"), so a reader sees a word some writer stored, never a
    //   torn one; entry-to-entry consistency is NOT promised, and every
    //   cross-Proc reader acts on `handler` alone (main#243 F2/F6).
    //
    // Read the cross-Proc half before adding a reader, and do not narrow this
    // back to a claim about threads: the reader set has grown three times.
    //
    // THE MECHANISM, stated precisely because the previous one stopped being
    // true without anything failing. It is NOT that `clone` is unserved -- it
    // has been a table row since LINEAGE L-3d, and L-6a widened it to the fork
    // shape. It is that `vivarium_clone_decide` admits exactly two words by
    // EXACT EQUALITY (SIGCHLD, and CLONE_VM|CLONE_VFORK|SIGCHLD), and neither
    // carries CLONE_THREAD; the decide's own comment names the thread set as
    // one of the three things that equality exists to refuse. A `fork` gives a
    // new PROC, which has its own table and races nothing here.
    //
    // So this is a property of the clone row's ARGUMENT DOMAIN, and it
    // evaporates the moment that domain admits the thread set -- which is a
    // one-line change with no compiler consequence anywhere near this field.
    // Widening it means re-deriving this; do not assume the comment still holds.
    //
    // The claim this replaced ("entry writes are independent single bytes, so
    // concurrent rt_sigaction calls cannot tear") was true at V-6b, when an
    // entry was one u8. V-6c widened entries to a 32-byte viv_ksigaction and
    // did not update the reason, leaving a false argument that read as
    // reassuring -- exactly what stops the next reader re-checking.
    //
    // A delivery racing a disposition change may observe either value, which
    // is the latitude POSIX gives (sigaction is not ordered against a signal
    // already in flight). That part was and remains true.
    struct viv_sigtab *sigtab;

    // VIVARIUM V-5: the per-Proc Linux socket table, or NULL.
    //
    // The socktab's exact shape and lifetime (this paragraph said "sigtab" and
    // described socket() -- a copy-paste that pointed anyone grepping for the
    // sigtab's lifetime at the wrong field): lazily allocated on the Proc's
    // first translated socket(), CAS-installed outside every lock, freed at
    // proc_free, and COPIED at fork into a table of the child's own
    // (viv_socktab_fork_*, snapshotted inside the handle copy's lock hold).
    // It holds the (proto, N, state) tuple a translated socket needs and that
    // neither the fd nor any path can carry -- docs/VIVARIUM.md section 5.5.2
    // has the measurement showing why.
    //
    // NOT lock-free, unlike the sigtab: since N-3 a PHENO_LINUX Proc CAN have
    // peer threads (CLONE_THREAD is served), so the table carries a leaf
    // spinlock held over array ops only, readers snapshot, writers are
    // epoch-keyed (vivarium.h). The sentence that stood here -- "sound only
    // because a PHENO_LINUX Proc cannot obtain a PEER THREAD" -- described the
    // pre-N-3 tree.
    struct viv_socktab *socktab;

    // SQPOLL kernel threads this Proc has MINTED (SYS_LOOM_SETUP with
    // LOOM_SETUP_SQPOLL). They run under kproc (immortal, TCB-exempt), so
    // nothing counted them -- and each pins a kernel stack and its slot, so the
    // handle table was the only bound and the fid-lift audit (F1) showed a
    // non-TCB Proc could mint 4x its own thread cap's worth of unswappable
    // kstacks. They are this Proc's workers in every meaningful sense, so
    // they SHARE the thread budget: proc_thread_cap_ok and
    // proc_sqpoll_charge both gate on live_threads + loom_sqpoll_count.
    // A SEPARATE field (not thread_count) because exit/teardown logic
    // drains thread_count and must never wait on a kthread the Proc does
    // not own; the kthreads are reaped by loom_free's join at handle close.
    // Guarded by p->threads_lock, with thread_count.
    int loom_sqpoll_count;

    // #91 (I-24): the real integer exit code (low byte, 0..255) recorded for a
    // GROUP-terminating Proc, so the last Thread out reconstructs the ZOMBIE
    // exit_status without collapsing to 0/1. The parallel int stash to
    // group_exit_msg: proc_group_terminate_code writes it EXACTLY ONCE, in the
    // same set-once CAS-winner branch that publishes group_exit_msg, so the code
    // always matches the winning msg. thread_exit_self reads it (the gmsg!=NULL
    // arm) to seed proc_become_zombie_locked. A PLAIN int, not atomic: unlike
    // group_exit_msg (which the LOCKLESS el0_return_die_check also reads), this
    // field is read ONLY by the last-out tails under p->threads_lock -- the lock
    // the claim's winner writes it under (inside g_proc_table_lock) -- so the
    // lock is the writer/reader ordering. Fills the 4-byte tail pad after
    // loom_sqpoll_count -- no struct growth. KP_ZERO-fresh 0 (never read unless a
    // group-terminate set it; the single-thread exits() path passes its own code
    // straight to proc_become_zombie_locked and never consults this).
    int group_exit_code;

    // IM-2 (IMPERIUM-DESIGN.md 11.4; I-25 STRENGTHENED; specs/imperium.tla):
    // the fork-PROPAGATING legate scope. Appended at the tail so no existing
    // offset moves. Both belong to the A-4a legate block above in meaning --
    // they inherit across rfork with the tag, KP_ZERO reads as not-a-legate --
    // and are written by the same single site (proc_become_legate).
    //   legate_caps  -- the set that FLOWS at rfork. On the root: the cap set
    //     of the redeemed grant (propagating or not). On a member: exactly
    //     what flowed in (the parent's legate_caps iff the scope propagates,
    //     else 0). A FURTHER redeem ORs into `caps` only; this set is fixed
    //     when the scope is joined (imperium.tla ScopeTraitsSetOnce), so a
    //     member's later CAP_JIT never flows to its children.
    //   legate_flags -- LEGATE_FLAG_PROPAGATING: the scope property. Lives in
    //     the legate block (INHERITED, as a MEMBER property) rather than in
    //     proc_flags (which never inherit): every Proc of a scope carries the
    //     same value (imperium.tla PropagatingIsScopeWide), so rfork reads its
    //     own parent's copy without a table walk and /proc/<pid>/imperium
    //     reports a scope fact.
    //   Both are written BEFORE the legate_scope_id RELEASE store; a reader
    //   that ACQUIRE-loads scope_id first (rfork does) sees them coherent.
    caps_t             legate_caps;
    u32                legate_flags;

    // The birth hold (DEBUG-FS-DESIGN 5f; I-39): a SPAWN_DEBUG_HELD child parks
    // before its first instruction. BIRTH_HOLD_UNBORN from rfork_spawn_held --
    // set in the SAME g_proc_table_lock hold that publishes the child, so no
    // reparent, sweep or walk ever sees it linked but unmarked -- to PARKED at
    // the birth park, and back to NONE when a debugger's stop converts it or
    // `start` / an explicit `detach` releases it. Never set again after that.
    // Every write holds g_proc_table_lock and wakes the parent's child_waiters
    // (a held spawn waits there until the child is no longer UNBORN); the birth
    // park reads it lock-free. KP_ZERO-fresh NONE; never rfork-inherited. Fills
    // the deliberate u32 tail pad, so sizeof is unchanged.
    u32                debug_birth_hold;
    // D7 posting lifetime ledger. Never inherited; close before draining.
    spin_lock_t        srv_post_lock;
    bool               srv_posts_closed;
    struct SrvPostMembership *srv_post_memberships;

    // M8 (IDENTITY-DESIGN 9.7): the creation mask, the rwx bits every create
    // drops before the parent directory's bound applies. Identity-adjacent in
    // meaning, appended here so no offset moves. proc_init_fields sets
    // PROC_UMASK_DEFAULT (KP_ZERO's 0 would be the widest mask), rfork_internal
    // copies the parent's, SYS_UMASK exchanges it. Atomic (proc_umask /
    // proc_umask_exchange): any thread may exchange it while another creates.
    u32                umask;

    // I-32: pages of the user pool that this Proc's calls hold while they sleep
    // (proc_call_alloc): a transfer's stage past the bounce budget, poll's arrays, what a
    // spawn, an exec or a walk keeps of its arguments and answers.
    // At most page_budget, and a count of its own: a Proc that has used up its
    // memory must still be able to read, write and close. __atomic, no lock. An
    // exempt Proc's are not counted. KP_ZERO-fresh, never rfork-inherited.
    u32                call_pages;

    // What the threads thread_reap_dead has freed leave behind, so the Proc's
    // on-CPU time (proc_cpu_ns) and its kernel-stack watermark
    // (proc_kstack_peak, ARCH 8.12: the deepest any of its threads EVER
    // reached) do not shrink when an exited thread is freed while the Proc
    // lives. Written by the reap under p->threads_lock, read by those two under
    // it. KP_ZERO-fresh; never rfork-inherited.
    u64                reaped_run_ns;
    u32                reaped_kstack_peak;
    int                reaped_kstack_tid;

    // The lock on this Proc's threads (thread-model C3, ARCH 7.3.1). It guards
    // `threads` and the links, thread_count, live_threads, loom_sqpoll_count,
    // every THREAD_EXITING commit (thread_commit_exiting_locked is the one
    // writer), debug_focus_thread, exec_task, the per-Proc thread walks and
    // EXIT_CLOSING;
    // the group claim is written under it AND g_proc_table_lock, so a reader
    // holding either reads it exactly. An IRQ-off leaf below g_proc_table_lock,
    // at most one held per CPU. A Thread * read from `threads` stays valid only
    // while it is held. Taken through proc_threads_lock; KP_ZERO is unlocked.
    spin_lock_t        threads_lock;
    // The linked threads not yet EXITING: +1 at the link, -1 at the EXITING
    // commit, or at the unlink of a thread freed without ever exiting. The
    // last-out, exec and kill decisions read it. Under threads_lock.
    int                live_threads;

    // The thread whose exec holds this Proc (ARCH 7.3.3; Linux's
    // signal->group_exec_task), or NULL. Written under threads_lock: set by
    // proc_exec_claim, cleared at the swap or when group death abandons the
    // exec. Read lock-free by the death predicates (proc_exec_dooms), which
    // compare it and never dereference it.
    struct Thread     *exec_task;
    // The execer sleeps here until it is the only live thread. One sleeper at
    // most: only the claim's holder waits.
    struct Rendez      exec_rendez;

    // The walk of `child_waiters` an event under g_proc_table_lock owes
    // (specs/poll_owed.tla): chained on the lock holder's table_owed, begun
    // and finished by its proc_table_lock_release. Under g_proc_table_lock.
    struct poll_owed   child_owed;

    // Section 4's account: never NULL once the Proc exists, and it never changes,
    // so a fork or a spawn cannot reset what a tree of Procs has used. Holds a
    // reference, released at proc_free.
    struct MemoryAccount *account;
    // The record this Proc's fid slots are charged to (ARCH 21.12 part 5), made
    // at its first walk (proc_fid_payer). Holds a reference, released at proc_free.
    struct FidPayer *fid_payer;

    // Set by p's first voucher and until p's exit or exec, which without one walk no
    // connection. Holds a reference (voucher.h).
    struct voucher_maker *voucher_maker;
    // exec's turn (I-32): the thread that builds this Proc's next image, or NULL, and
    // those that wait for it. Taken by compare-and-swap (proc_exec_turn_take), compared
    // and never dereferenced.
    struct Thread          *exec_builder;
    struct poll_waiter_list exec_waiters;

    // The login session this Proc was started in: the pid of the session's leader, or 0
    // for what no login started (IDENTITY-DESIGN 9.9.1). `sid` above is POSIX's and a
    // program leaves it with setsid; this one it cannot leave. Set where the leader is
    // armed, unless there is one already, and copied to every child; nothing else writes
    // it. Under g_proc_table_lock.
    u32                     login_sid;

    // The most pages the space this Proc left at its exit was ever charged, for its status
    // file until it is reaped. Under g_proc_table_lock.
    u32                     left_peak;

    // What the image this Proc left at its exit had on record (ProcImageJoin.caps): its last
    // thread's registers came out of that image, and whoever would debug it is still weighed
    // against it. The seals and the taint go onto proc_flags. Under g_proc_table_lock.
    caps_t                  left_caps;

    // The one grant that waits for this Proc (kernel/devcap.c). Under g_proc_table_lock.
    // KP_ZERO-fresh, so a child is born with none; an exec keeps it, as it keeps `stripes`.
    struct cap_grant        cap_grant;
};

#define BIRTH_HOLD_NONE    0u
#define BIRTH_HOLD_UNBORN  1u   // held; the child is still inside exec_setup
#define BIRTH_HOLD_PARKED  2u   // held; the child is at its birth park

// VIVARIUM: the phenotype values (Proc.phenotype; docs/VIVARIUM.md §5.1).
// NATIVE is 0 so a KP_ZERO-fresh Proc is native by construction -- the
// fail-safe default the Q3 resolution requires.
#define PHENO_NATIVE  0u
#define PHENO_LINUX   1u

// Design D (VIVARIUM 13.10.1): THE phenotype decision, one function so the four
// image-load sites (the three spawn thunks and execve's commit) cannot disagree.
// PHENO_LINUX iff the exec resolution crossed an MPHENO_LINUX mount OR the
// resolving Territory declares Linux (territory_root_pheno); else native -- the
// section-12.1 rule-3 fail-safe. A phenotype is the ABI of the LOADED IMAGE:
// decided at every image load, preserved by rfork (no new image).
// M8: the mask is the whole payload, so relaxed ordering suffices.
static inline u32 proc_umask(const struct Proc *p) {
    return __atomic_load_n(&p->umask, __ATOMIC_RELAXED);
}

static inline u32 proc_umask_exchange(struct Proc *p, u32 mask) {
    return __atomic_exchange_n(&p->umask, mask, __ATOMIC_RELAXED);
}

static inline u32 phenotype_decide(bool crossed_pheno, bool territory_linux) {
    return (crossed_pheno || territory_linux) ? PHENO_LINUX : PHENO_NATIVE;
}

#define PROC_FLAG_NODUMP            (1u << 0)
#define PROC_FLAG_NOTRACE           (1u << 1)
#define PROC_FLAG_MLOCKED           (1u << 2)
#define PROC_FLAG_CONSOLE_ATTACHED  (1u << 3)
#define PROC_FLAG_MAY_POST_SERVICE  (1u << 4)
// A-4a: marks the legate ROOT -- the Proc that redeemed a `cap`-device
// clearance grant. Set at redeem; one-way; NOT propagated by rfork (no
// proc_flag is). When the root DIES, proc_become_zombie_locked tears down
// its scope on every death path (clean exit AND kill / group-terminate;
// A-4a audit F1). I-25.
#define PROC_FLAG_LEGATE_ROOT       (1u << 5)
// IM-2: Proc.legate_flags bits (NOT proc_flags -- these INHERIT across rfork
// with the legate tag). LEGATE_FLAG_PROPAGATING marks a scope whose redeemed
// caps (legate_caps) FLOW to rfork children: set on the root from the grant's
// CAP_GRANT_FLAG_PROPAGATING, copied to every member. A scope's value never
// changes after the join (a further redeem keeps it; a PROPAGATING redeem on a
// Proc already in any scope is refused -- propagating never nests).
#define LEGATE_FLAG_PROPAGATING     (1u << 0)
#define LEGATE_FLAGS_VALID          (LEGATE_FLAG_PROPAGATING)
// LS-5 (P2 default disposition, ARCH 8.8.2): marks a Proc that opened its
// notes fd (devnotes, via SYS_NOTE_OPEN) -- it has declared it consumes its
// OWN notes (the shell's wait_pids_interruptible notes-fd poll). The
// discriminator the EL0-return-tail uncaught-`interrupt` default-terminate
// uses: a self-managing Proc is EXEMPT (it reads + acts on its notes), while a
// non-self-managing Proc with no async handler default-terminates on an
// uncaught, unmasked interrupt. One-way (a Proc that ever opened its notes fd
// stays self-managing for life); NOT propagated by rfork (a spawned child
// starts fresh -- a dumb coreutil never opens it, so Ctrl-C terminates it).
#define PROC_FLAG_SELF_MANAGING_NOTES (1u << 6)
// LS-5c (P3-terminate, ARCH 8.8.2): a terminate-disposition `interrupt` is
// pending -- notes_post enqueued an `interrupt` while the Proc had no async
// handler and was not self-managing, so (per the LS-5b default disposition)
// the Proc terminates at its next EL0-return tail. The latch is the
// LOCK-FREE wake-hint the #811 sleep/tsleep register-then-observe reads
// (the widened death predicate, thread_die_pending: group_exit_msg OR this
// bit while `interrupt` is unmasked for the thread) -- the sleep path can
// never take p->notes->lock (the devnotes F3-close ABBA), so the
// disposition decided at post time is cached here. The EL0-return tail
// remains the TRUTH (it re-runs the full LS-5b predicate against the live
// queue); a stale-positive latch costs one spurious *_INTR unwind, never a
// wrong termination. UNLIKE the one-way bits above this one is a LATCH:
// set and cleared ONLY under p->notes->lock (set: notes_post's interrupt
// arm; cleared: handler registration [notes_set_handler], the self-managing
// mark [notes_mark_self_managing], draining the last queued interrupt) so
// it tracks its disposition inputs race-free. NOT propagated by rfork (a
// pending interrupt is the parent's, not the child's). NEVER set on kproc
// (the arm guards it: in-kernel tests post to kproc's queue via the boot
// thread, and an armed kproc would *_INTR every kernel-thread sleep).
#define PROC_FLAG_INTR_TERMINATE_PENDING (1u << 7)
// PTY-1b: the tty-class twins of the LS-5c latch above -- a terminate-
// disposition tty:quit (QUIT) or tty:hup (HUP) is pending (posted with no handler
// + not self-managing). One latch per note, not one for the pair, so the latch a
// committed death leaves armed names its note (ARCH 8.8.2): the two die with
// different signals. SEPARATE bits, not a widening of the interrupt latch,
// because the lock-free #811 die-pending predicate pairs each latch with
// ITS OWN family mask bit (interrupt <-> NOTE_BIT_INTERRUPT, tty <->
// NOTE_BIT_TTY, for both) -- one shared latch would make a thread that masked only
// interrupts spuriously *_INTR-unwind for a pending tty note it HAS
// masked, breaking the "a latch-woken thread never unwinds into a tail
// that refuses to act" property. Same latch discipline as the interrupt
// bit: set/cleared ONLY under p->notes->lock (armed by notes_post's
// terminate-class arm; cleared by handler registration, the self-managing
// mark, or draining the last queued note of its name); NOT
// propagated by rfork; never set on kproc.
#define PROC_FLAG_QUIT_TERMINATE_PENDING (1u << 8)
#define PROC_FLAG_HUP_TERMINATE_PENDING  (1u << 15)
// G-4 (TAPESTRY.md section 18.12 R2-F6): marks the bound console RENDERER --
// the Proc granted the /dev/consdrain + /dev/consfeed pair (Aurora). The THIRD
// console role, orthogonal to BOTH console-ATTACH (the elevation gate; the
// renderer has NO elevation authority) and console-OWNER (the Ctrl-C target;
// the drain/feed conveys no interrupt-target authority) -- I-27's three-role
// split. Kernel-stamped via SPAWN_PERM_CONSOLE_RENDERER only (never a
// syscall self-mark); one-way; NOT propagated by rfork. Single-holder: the
// stamp succeeds only while g_console_renderer is NULL (proc_set_console_-
// renderer's claim under g_proc_table_lock); cleared on the holder's death.
#define PROC_FLAG_CONSOLE_RENDERER  (1u << 9)
// PROC_FLAG_MAY_RAISE_PAGE_BUDGET (CL-5) -- kernel-stamped from
// SPAWN_PERM_MAY_RAISE_PAGE_BUDGET; the authority to spawn a child whose
// page_budget exceeds this Proc's own. One-hop delegable (a holder may confer
// it), NOT propagated by rfork. See the SPAWN_PERM_* comment in syscall.h.
#define PROC_FLAG_MAY_RAISE_PAGE_BUDGET (1u << 10)
// PROC_FLAG_MAY_RAISE_THREAD_BUDGET (thread-model C6) -- the same authority for
// the thread budget, stamped from SPAWN_PERM_MAY_RAISE_THREAD_BUDGET.
#define PROC_FLAG_MAY_RAISE_THREAD_BUDGET (1u << 13)

// The signal chunk's S-2: the TERM terminate-disposition latch -- the FOURTH
// terminate family (interrupt, tty:quit/hup, pipe, term). Armed when
// notes_post commits an unhandled + unmasked `term` note on a Proc that is not
// self-managing; paired with NOTE_BIT_TERM in thread_die_pending exactly as the
// other latches pair with theirs, so a thread that masked term never unwinds
// for it and one that masked only interrupt still does (SIGINT ignored must not
// silence SIGTERM). Same latch discipline: set/cleared ONLY under
// p->notes->lock; NOT propagated by rfork; never armed on kproc. Bit 11 was the
// first bit of the caught-note sub-field until that sub-field moved to
// Proc.note_caught to make room for this family.
#define PROC_FLAG_TERM_TERMINATE_PENDING (1u << 11)

// The user-defined notes' terminate latches, one each for the reason the term
// latch is its own: a thread that masked usr1 still unwinds for a pending usr2.
// Same discipline as the term latch above.
#define PROC_FLAG_USR1_TERMINATE_PENDING (1u << 22)
#define PROC_FLAG_USR2_TERMINATE_PENDING (1u << 23)

// item 11 (ARCH §8.8.3): the CAUGHT-note-deliverable latch -- the non-death
// sibling of the terminate latches above. The LOW HALF of Proc.note_caught, not
// proc_flags: it was the sub-field at proc_flags bits 11..17 until the `term`
// family needed an eighth bit and proc_flags had none left. Every reader and
// writer touches only note_caught (the claim's CAS needs both halves in one
// word; nothing needs either beside a proc_flags bit), so the move kept every
// atomicity the code relied on. One bit per note family ALIGNED TO NOTE_BIT_*
// (INTERRUPT=0 .. TTY=5, SAK=6, TERM=7, USR1=8, USR2=9),
// so thread_caught_note_deliverable can gate it by the per-Thread note_mask
// exactly as thread_die_pending gates the terminate latches. The per-family
// pairing is REQUIRED for the same reason the PTY-1b comment above gives: a
// single shared bit would make a thread that masked one family spuriously
// EINTR-unwind for another family's queued caught note. A family bit is armed
// when notes_post commits a CAUGHT note of that family (a live handler exists
// OR the Proc is self-managing -- the exact COMPLEMENT of the terminate arm,
// which refuses precisely then) and cleared when the last queued note of that
// family drains. Same latch discipline as the terminate bits: set/cleared ONLY
// under p->notes->lock; NOT propagated by rfork; never armed on kproc (the arm
// inherits notes_post's kproc guard). The mask is a literal here because proc.h
// does not include notes.h; notes.c static_asserts it equals
// NOTE_MASK_SUPPORTED << CAUGHT_LATCH_SHIFT.
#define CAUGHT_LATCH_SHIFT      0u
#define CAUGHT_LATCH_MASK       (0x7ffu << CAUGHT_LATCH_SHIFT)  // note_caught bits 0..10

// #237: the PIPE terminate-disposition latch -- the THIRD terminate family
// (interrupt, tty:quit/hup, now pipe). Armed when notes_post commits an
// unhandled + unmasked `pipe` note (g_known_notes gives `pipe` NOTE_DFL_-
// TERMINATE), so an EL0 program that writes to a closed pipe default-
// terminates -- making the I-19 `pipe`=TERMINATE row TRUE (before #237 the
// name had no terminate latch, so the note was retained forever, a fidelity
// gap #15 named). Same latch discipline as the two above: set/cleared ONLY
// under p->notes->lock (armed by notes_post's terminate-class arm; cleared by
// handler registration, the self-managing mark, or draining the last queued
// pipe note); NOT propagated by rfork; never armed on kproc.
//
// BIT 18, not the next literal gap: bits 11..17 were the caught-note sub-field
// (dense, one bit per NOTE_BIT_* family), and NOTE_MASK_SUPPORTED grows per
// chunk, so that field grows UPWARD from bit 11. 18 is the first bit above it
// today; the static_assert makes a future widening (an 8th note family) that
// grows the field into this bit a compile-time relocation rather than a silent
// alias -- exactly what happened once already: this latch sat at bit 17 until
// IM-1's `sak` family (NOTE_BIT_SAK = 6) grew the field into it, and the
// assert below turned that into this relocation. (The design memo's "next
// free bit = 11" missed the sub-field: bit 11 is the INTERRUPT family's
// caught-note bit -- using it would have aliased two unrelated latches, a
// collision no build would catch.) The sub-field has since left proc_flags for
// Proc.note_caught; the latch stays at 18, and PROC_FLAGS_ALL's disjointness
// assert below now guards every bit at once.
#define PROC_FLAG_PIPE_TERMINATE_PENDING (1u << 18)

// PROC_FLAG_SESSION_HANGUP (arm-6, IDENTITY-DESIGN §9.9.1) -- kernel-stamped
// from SPAWN_PERM_SESSION_HANGUP in the spawn thunk (paired with a proc_setsid
// that makes the child a session leader). When a Proc carrying this flag AND
// leading its own session (p->sid == p->pid) becomes a zombie,
// proc_become_zombie_locked terminates the remaining ALIVE members of its
// session, and whatever else the session started (Proc.login_sid; of a leader within
// a login's session, only the members, for what left them is the outer login's) -- the
// legate-teardown pattern applied to the login session, so logout reclaims
// the user's session (A-5 decision (3)). Set-once, never
// cleared, NOT propagated by rfork (proc_flags is not copied), so only the
// armed leader carries it. Bit 19: it was placed above the caught-note
// sub-field (then 11..17) and the pipe latch (18); PROC_FLAGS_ALL's assert
// below makes any alias a compile error.
#define PROC_FLAG_SESSION_HANGUP    (1u << 19)
// Warden's designation of the normal compositor took, so this Proc's threads are
// INTERACTIVE up to SEAT_CLIENT_BAND_THREADS live at once (ARCH 8.3). One-way; not
// propagated by rfork (no proc_flag is).
#define PROC_FLAG_SEAT_CLIENT       (1u << 24)
#define SEAT_CLIENT_BAND_THREADS    2
// Boot-only graphical seat manager designation; not propagated through rfork.
#define PROC_FLAG_SEAT_MANAGER       (1u << 20)
_Static_assert((PROC_FLAG_SEAT_MANAGER & (PROC_FLAG_TERM_TERMINATE_PENDING |
    PROC_FLAG_SESSION_HANGUP | PROC_FLAG_PIPE_TERMINATE_PENDING)) == 0,
    "seat manager flag must not overlap note, session or pipe flags");
// This Proc's image has been under debug CONTROL, so it may never gain authority
// again (Linux's LSM_UNSAFE_PTRACE half of the ptrace model, which the
// capability-cover rule alone does not supply). Set at the `attach` claim and at
// every mem / regs WRITE, refused at the clearance redeem and at the legate stamp.
//
// MONOTONE IN EVERY DIRECTION, and each direction is necessary rather than merely
// conservative. It crosses FORK because a forked child's memory IS the debugged
// memory, byte for byte. It survives EXEC because the attacker that owned this
// Proc chose what it execs, with what argv, environment and descriptors -- so a
// fresh image under an attacker-chosen exec is not a fresh start. Both together
// are what make "debug a peer, then have it elevate for you" unreachable; drop
// either and the peer simply spawns a clean elevator instead.
//
// It is stamped across the whole ADDRESS SPACE, not one Proc: the image is the
// asset, and every Proc mapping it is a door to the same bytes.
#define PROC_FLAG_DEBUG_TAINTED      (1u << 21)

// The proc_flags bits that restrict an IMAGE rather than confer anything: the two
// seals and the taint. An address space records them from every holder that
// leaves it (AddrSpace.guards_ever), so they must never include a bit a reader
// could take as permission. The taint is redundant in the record today (it is
// inherited at fork and stamped on every mapper); it is kept so the record is the
// image's whole guard history.
#define PROC_IMAGE_GUARDS (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE | PROC_FLAG_DEBUG_TAINTED)
_Static_assert((PROC_FLAG_DEBUG_TAINTED & (PROC_FLAG_TERM_TERMINATE_PENDING |
    PROC_FLAG_SESSION_HANGUP | PROC_FLAG_PIPE_TERMINATE_PENDING |
    PROC_FLAG_SEAT_MANAGER)) == 0,
    "the debug taint must not overlap the term latch or the flags below it");

// ARCH 8.8.3: the CLAIM, the HIGH HALF of Proc.note_caught (proc_flags bits
// 22..28 until S-2 moved it with the latch), one bit per note family aligned
// like the latch above. One caught note unwinds ONE interruptible sleeper,
// as Linux interrupts one thread for a process-directed signal: the sleeper
// that unwinds sets its family's claim bit with a CAS on the whole note_caught
// word, so the claim
// is taken only while that family's caught bit is still set, and records it in
// its own Thread (note_claim). Only that thread clears the bit, at its next
// EL0-return tail, whatever the tail delivered -- the tail can end short of the
// claimed note, so a claim that waited for the note to drain could outlive the
// claimant's unwind and refuse every wait in the Proc. Exec clears the field (a
// Proc execs alone). NOT propagated by rfork; never set on kproc (the caught bit
// never is).
#define CAUGHT_CLAIM_SHIFT     16u
#define CAUGHT_CLAIM_MASK      (0x7ffu << CAUGHT_CLAIM_SHIFT)  // note_caught bits 16..26
_Static_assert((CAUGHT_CLAIM_MASK & CAUGHT_LATCH_MASK) == 0 &&
               (((u64)CAUGHT_CLAIM_MASK | CAUGHT_LATCH_MASK) >>
                (8u * sizeof(((struct Proc *)0)->note_caught))) == 0,
    "the caught latch and its claim are disjoint and both fit Proc.note_caught");

// A Proc the in-kernel test harness spliced into the table (proc_test_link /
// proc_test_link_child, the test support in proc.c), read only by the test
// runner's release of a fixture a failing test left linked. rfork links a real
// child through proc_link_child directly, so no real Proc carries it.
#define PROC_FLAG_TEST_FIXTURE       (1u << 29)
_Static_assert((PROC_FLAG_TEST_FIXTURE & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE |
    PROC_FLAG_MLOCKED | PROC_FLAG_CONSOLE_ATTACHED | PROC_FLAG_MAY_POST_SERVICE |
    PROC_FLAG_LEGATE_ROOT | PROC_FLAG_SELF_MANAGING_NOTES |
    PROC_FLAG_INTR_TERMINATE_PENDING | PROC_FLAG_QUIT_TERMINATE_PENDING |
    PROC_FLAG_HUP_TERMINATE_PENDING |
    PROC_FLAG_CONSOLE_RENDERER | PROC_FLAG_MAY_RAISE_PAGE_BUDGET |
    PROC_FLAG_MAY_RAISE_THREAD_BUDGET | PROC_FLAG_TERM_TERMINATE_PENDING |
    PROC_FLAG_PIPE_TERMINATE_PENDING | PROC_FLAG_SESSION_HANGUP |
    PROC_FLAG_SEAT_MANAGER | PROC_FLAG_DEBUG_TAINTED)) == 0,
    "the test-fixture mark must not overlap another flag");

// ARCH 7.9.1 part B: a kill found this Proc already terminating, or the Proc is
// confined and was ended from outside, so its final close no longer waits on a
// server -- thread_die_pending honours the flag under exit_close_active. Set
// once, by group_terminate, before its death wake.
#define PROC_FLAG_EXIT_CLOSE_FORCED  (1u << 30)
// The last thread is in the final close (proc_close_handles_at_exit), so the
// Proc is terminating even when nothing set group_exit_msg (an exits()): a kill
// that finds it forces the close. Set once, never cleared.
#define PROC_FLAG_EXIT_CLOSING       (1u << 31)
// The Proc's first thread has taken the pid as its tid (thread_id_for, ARCH
// 7.3.4): every later thread draws a fresh id. Set once, by the first thread
// create; never cleared (an exec moves the pid to the execer explicitly).
#define PROC_FLAG_MAIN_TID           (1u << 12)
_Static_assert((PROC_FLAG_EXIT_CLOSE_FORCED & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE |
    PROC_FLAG_MLOCKED | PROC_FLAG_CONSOLE_ATTACHED | PROC_FLAG_MAY_POST_SERVICE |
    PROC_FLAG_LEGATE_ROOT | PROC_FLAG_SELF_MANAGING_NOTES |
    PROC_FLAG_INTR_TERMINATE_PENDING | PROC_FLAG_QUIT_TERMINATE_PENDING |
    PROC_FLAG_HUP_TERMINATE_PENDING |
    PROC_FLAG_CONSOLE_RENDERER | PROC_FLAG_MAY_RAISE_PAGE_BUDGET |
    PROC_FLAG_MAY_RAISE_THREAD_BUDGET | PROC_FLAG_TERM_TERMINATE_PENDING |
    PROC_FLAG_PIPE_TERMINATE_PENDING | PROC_FLAG_SESSION_HANGUP |
    PROC_FLAG_SEAT_MANAGER | PROC_FLAG_DEBUG_TAINTED | PROC_FLAG_TEST_FIXTURE)) == 0,
    "the forced-final-close mark must not overlap another flag");
_Static_assert((PROC_FLAG_EXIT_CLOSING & (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE |
    PROC_FLAG_MLOCKED | PROC_FLAG_CONSOLE_ATTACHED | PROC_FLAG_MAY_POST_SERVICE |
    PROC_FLAG_LEGATE_ROOT | PROC_FLAG_SELF_MANAGING_NOTES |
    PROC_FLAG_INTR_TERMINATE_PENDING | PROC_FLAG_QUIT_TERMINATE_PENDING |
    PROC_FLAG_HUP_TERMINATE_PENDING |
    PROC_FLAG_CONSOLE_RENDERER | PROC_FLAG_MAY_RAISE_PAGE_BUDGET |
    PROC_FLAG_MAY_RAISE_THREAD_BUDGET | PROC_FLAG_TERM_TERMINATE_PENDING |
    PROC_FLAG_PIPE_TERMINATE_PENDING | PROC_FLAG_SESSION_HANGUP |
    PROC_FLAG_SEAT_MANAGER | PROC_FLAG_DEBUG_TAINTED | PROC_FLAG_TEST_FIXTURE |
    PROC_FLAG_EXIT_CLOSE_FORCED)) == 0,
    "the final-close mark must not overlap another flag");

// The Proc may mint a fresh service registry for its login session
// (SYS_SRV_REGISTRY_NEW) and name its console owner (SPAWN_PERM_CONSOLE_OWNER); set
// once by proc_mark_session_registry.
#define PROC_FLAG_SESSION_REGISTRY   (1u << 14)
void proc_mark_session_registry(struct Proc *p);
bool proc_may_create_srv_registry(const struct Proc *p);

// ARCH 8.8.3: this native Proc's dispositions are its note table's, from its first
// SYS_NOTE_DISPOSE until its next exec. A Linux Proc's always are, so the bit is
// never asked of one: notes_table_governs is the one spelling. Crosses rfork
// explicitly, because proc_flags otherwise never do. Bit 25: SEAT_CLIENT took 24
// first, and PROC_FLAGS_ALL's disjointness assert caught the join.
#define PROC_FLAG_NOTE_TABLE         (1u << 25)
// Born without a root (SPAWN_ROOT_NONE; docs/BROWSER-IPC-DESIGN.md section 10). Such a Proc
// runs no code from a file (exec_map_vouched), makes no child (rfork_internal), prints
// nothing on the system console (SYS_PUTS), changes no file it was given for reading
// (SYS_WSTAT) and is killed when its parent ends (proc_launcher_rule_locked), its final close
// forced (group_terminate). Set only by proc_confine, before the Proc is published, and
// never cleared: a root that it takes later from a directory it holds changes nothing here.
#define PROC_FLAG_CONFINED           (1u << 26)

// The server of a user's home: a login's child that took a user's identity with the right to
// post a service and leads no session (proc_spawn_identity). The end of the machine spares it,
// since the ended programs still write through it as their files close. A mark, because its
// login may die before it. One-way; not inherited.
#define PROC_FLAG_HOME_SERVER        (1u << 27)

// It has opened /ctl/power to carry a shutdown through (power_keeper_open). What it says
// through SYS_PUTS is for the person in front of the machine, and is on the screen even if
// the log is not (cons.c). One-way; not inherited.
#define PROC_FLAG_POWER_KEEPER       (1u << 28)

// ARCH 8.8.2 (vote 35): a death a terminate latch began is committed. Set once,
// by the compare-and-swap in thread_die_pending that also leaves armed only the
// latch it acted on, which names the note (notes_death_committed); never cleared.
// While it is set no latch is armed or cleared (notes_latch_write_locked), every
// thread's waits end whatever its mask, el0_return_die_check ends the Proc by the
// named note, and a stop park, an exec claim and an rfork are refused, as group
// death refuses them. Not inherited.
#define PROC_FLAG_TERMINATE_COMMITTED (1u << 16)

// The terminate-CLASS latch set (interrupt, tty:quit, tty:hup, pipe, term, usr1, usr2). Used by the
// whole-class clears -- handler registration, the self-managing mark, the
// lock-free wake gate -- which suppress/observe EVERY terminate family at once.
// NOT for thread_die_pending's per-family checks, which stay per-latch so a
// thread that masked one family never unwinds for another's pending note.
#define PROC_FLAG_TERMINATE_PENDING_MASK \
    (PROC_FLAG_INTR_TERMINATE_PENDING | \
     PROC_FLAG_QUIT_TERMINATE_PENDING | \
     PROC_FLAG_HUP_TERMINATE_PENDING | \
     PROC_FLAG_PIPE_TERMINATE_PENDING | \
     PROC_FLAG_TERM_TERMINATE_PENDING | \
     PROC_FLAG_USR1_TERMINATE_PENDING | \
     PROC_FLAG_USR2_TERMINATE_PENDING)

// Every proc_flags bit, and a check DERIVED from the list rather than pinned to
// pairs: the flags are disjoint iff the popcount of their union is the sum of
// their popcounts. A new flag joins this list, and an alias anywhere fails here.
#define PROC_FLAGS_ALL \
    (PROC_FLAG_NODUMP | PROC_FLAG_NOTRACE | PROC_FLAG_MLOCKED | \
     PROC_FLAG_CONSOLE_ATTACHED | PROC_FLAG_MAY_POST_SERVICE | PROC_FLAG_LEGATE_ROOT | \
     PROC_FLAG_SELF_MANAGING_NOTES | PROC_FLAG_INTR_TERMINATE_PENDING | \
     PROC_FLAG_QUIT_TERMINATE_PENDING | PROC_FLAG_HUP_TERMINATE_PENDING | \
     PROC_FLAG_CONSOLE_RENDERER | \
     PROC_FLAG_MAY_RAISE_PAGE_BUDGET | PROC_FLAG_TERM_TERMINATE_PENDING | \
     PROC_FLAG_PIPE_TERMINATE_PENDING | PROC_FLAG_SESSION_HANGUP | \
     PROC_FLAG_SEAT_MANAGER | PROC_FLAG_SEAT_CLIENT | PROC_FLAG_DEBUG_TAINTED | \
     PROC_FLAG_TEST_FIXTURE | PROC_FLAG_CONFINED | \
     PROC_FLAG_EXIT_CLOSE_FORCED | PROC_FLAG_EXIT_CLOSING | PROC_FLAG_MAIN_TID | \
     PROC_FLAG_MAY_RAISE_THREAD_BUDGET | PROC_FLAG_SESSION_REGISTRY | \
     PROC_FLAG_USR1_TERMINATE_PENDING | PROC_FLAG_USR2_TERMINATE_PENDING | \
     PROC_FLAG_NOTE_TABLE | PROC_FLAG_TERMINATE_COMMITTED | PROC_FLAG_HOME_SERVER | \
     PROC_FLAG_POWER_KEEPER)
_Static_assert(__builtin_popcount(PROC_FLAGS_ALL) ==
    __builtin_popcount(PROC_FLAG_HOME_SERVER) + __builtin_popcount(PROC_FLAG_POWER_KEEPER) +
    __builtin_popcount(PROC_FLAG_NODUMP) + __builtin_popcount(PROC_FLAG_NOTRACE) +
    __builtin_popcount(PROC_FLAG_MLOCKED) + __builtin_popcount(PROC_FLAG_CONSOLE_ATTACHED) +
    __builtin_popcount(PROC_FLAG_MAY_POST_SERVICE) + __builtin_popcount(PROC_FLAG_LEGATE_ROOT) +
    __builtin_popcount(PROC_FLAG_SELF_MANAGING_NOTES) +
    __builtin_popcount(PROC_FLAG_INTR_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_QUIT_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_HUP_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_CONSOLE_RENDERER) +
    __builtin_popcount(PROC_FLAG_MAY_RAISE_PAGE_BUDGET) +
    __builtin_popcount(PROC_FLAG_TERM_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_USR1_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_USR2_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_PIPE_TERMINATE_PENDING) +
    __builtin_popcount(PROC_FLAG_SESSION_HANGUP) + __builtin_popcount(PROC_FLAG_SEAT_MANAGER) +
    __builtin_popcount(PROC_FLAG_SEAT_CLIENT) +
    __builtin_popcount(PROC_FLAG_DEBUG_TAINTED) + __builtin_popcount(PROC_FLAG_TEST_FIXTURE) +
    __builtin_popcount(PROC_FLAG_CONFINED) +
    __builtin_popcount(PROC_FLAG_EXIT_CLOSE_FORCED) + __builtin_popcount(PROC_FLAG_EXIT_CLOSING) +
    __builtin_popcount(PROC_FLAG_MAIN_TID) +
    __builtin_popcount(PROC_FLAG_MAY_RAISE_THREAD_BUDGET) +
    __builtin_popcount(PROC_FLAG_SESSION_REGISTRY) +
    __builtin_popcount(PROC_FLAG_NOTE_TABLE) +
    __builtin_popcount(PROC_FLAG_TERMINATE_COMMITTED),
    "two proc_flags bits alias");

// LINEAGE L-1 re-based EVERY offset below: extracting struct AddrSpace removed
// seven fields from struct Proc and added one pointer, so the struct went
// 408 -> 376 bytes. The ASSERT EXPRESSION is the authoritative number; the
// message prose carries only each field's landing RATIONALE. Absolute offsets
// were deliberately stripped from that prose -- duplicating the number in a
// comment is what made it go stale here in the first place.
_Static_assert(sizeof(struct Proc) == 608,
 "struct Proc size: cap_grant (32 bytes) at the end: 576 -> 608. Before that: left_peak (a u32) took login_sid's padding. left_caps (a caps_t) at the end: 568 -> 576. Before that: login_sid (a u32, padded to the next 8-byte boundary) at the end: "
 "560 -> 568. Before that: MM-2c appended voucher_maker (a pointer): 552 -> 560. Before that: exec's turn appended exec_builder (a pointer) and exec_waiters (a "
 "16-byte list): 528 -> 552. Before that: the fid share appended fid_payer (a pointer) after account: "
 "520 -> 528. Before that: MM-1 appended account (a pointer) after M8's creation mask "
 "(umask u32, padded to the next 8-byte boundary): 504 -> 520. Before that: "
 "the poll hook chunk appended child_owed (a 32-byte "
 "struct poll_owed): 472 -> 504. Before that: "
 "thread-model C5 appended exec_task (a pointer) + "
 "exec_rendez (a 16-byte Rendez), thread-model C3 threads_lock (a u32 "
 "spinlock) + live_threads int, and D7's posting ledger (srv_post_lock, "
 "srv_posts_closed, srv_post_memberships): 424 -> 472. Before that: "
 "the in-Proc thread reap appended reaped_run_ns u64 + "
 "reaped_kstack_peak u32 + reaped_kstack_tid int (what a freed exited peer "
 "leaves behind) each appended 16 bytes without moving an earlier offset: "
 "408 -> 440. Before that: "
 "IM-2 appended the propagating-legate pair (legate_caps "
 "u64 + legate_flags u32, tail-padded to the 8-byte struct alignment): "
 "392 -> 408. Before that: "
 "struct Proc size pinned at 376 bytes. LINEAGE L-1 took it 408 -> 376: "
 "seven fields left for struct AddrSpace and one pointer replaced them. "
 "The growth history below is the PRE-L-1 layout's, kept because its "
 "reasoning still explains why each field landed where it did. "
 "(An earlier message said 392 while the value said 400 -- corrected at "
 "V-5; this line said 408 while the value said 376 -- corrected at L-1. "
 "Twice now the prose and the number have disagreed, which is why the "
 "block header says the assert expression is the authority.) "
 "The 352 baseline (the 328 "
 "baseline + the 8c-2 #95 debug_focus_thread + the PTY-1a "
 "sid/pgid pair + the PTY-1e report latches + "
 "the G-2 shared_map_pages filling the former tail pad) then "
 "prowl-1's name[PROC_NAME_MAX=32] -> 384, then the VIVARIUM "
 "V-4a-0 exe_path pointer -> 392, then the V-6b sigtab "
 "pointer -> 400, then the V-5 socktab pointer -> 408. "
 "prowl-1 and V-4a-0 were "
 "written on separate branches and BOTH originally appended at 352; "
 "the merge stacked them (see the field comments -- they are "
 "complementary, basename-copy vs full-Path). "
 "Adding a field grows the SLUB cache; update this assert "
 "deliberately so the change is intentional.");
_Static_assert(__builtin_offsetof(struct Proc, name) == 316,
 "prowl-1 name[] appends after shared_map_pages+4=352; "
 "KP_ZERO leaves it \"\" until proc_set_name at exec.");
_Static_assert(__builtin_offsetof(struct Proc, socktab) == 376,
 "VIVARIUM V-5 socktab (the per-Proc Linux socket state) appends "
 "after sigtab+8 = 400. KP_ZERO-fresh NULL == 'this Proc has "
 "no sockets', correct both initially and for every native Proc.");
_Static_assert(__builtin_offsetof(struct Proc, group_exit_code) == 388,
 "#91 group_exit_code (the real int exit code for a group-terminating "
 "Proc, I-24) fills the 4-byte tail pad after loom_sqpoll_count (@384) "
 "-- no struct growth, sizeof stays 392. The sizeof assert above is the "
 "control: if this pad were not free the field would push sizeof and "
 "fail there.");
_Static_assert(__builtin_offsetof(struct Proc, sigtab) == 368,
 "VIVARIUM V-6b sigtab (the per-Proc Linux signal dispositions) "
 "appends after exe_path+8 = 392. KP_ZERO-fresh NULL == "
 "'every signal is SIG_DFL', which is the correct initial state "
 "AND the correct state for a native Proc that never has one.");
_Static_assert(__builtin_offsetof(struct Proc, exe_path) == 352,
 "VIVARIUM V-4a-0 exe_path (the #66 Path of the running executable, "
 "the /proc/<pid>/exe source) appends after prowl-1's name[]+32 "
 "= 384, itself 8-aligned. Every pre-existing offset stays stable; "
 "KP_ZERO-fresh NULL == 'unknown name' (I-33).");
_Static_assert(__builtin_offsetof(struct Proc, susp_stop_armed) == 348,
 "#240 susp_stop_armed (the freshness guard on #15's deferred NDFLT "
 "stop, I-20) occupies the 4-byte pad between prowl-1's "
 "name[PROC_NAME_MAX=32] (@316, ending @348) and the 8-aligned "
 "exe_path -- no struct growth, every existing offset stable. The "
 "exe_path == 352 assert below is the control: if this pad were not "
 "free, inserting the field would push exe_path and fail there.");
_Static_assert(__builtin_offsetof(struct Proc, phenotype) == 315,
 "VIVARIUM phenotype (the per-Proc ABI mode, I-43) occupies the "
 "LAST tail pad byte, between debug_exitkill and "
 "the former shared_map_pages slot -- no struct growth. "
 "KP_ZERO-fresh 0 == PHENO_NATIVE is the fail-safe default.");
_Static_assert(__builtin_offsetof(struct Proc, debug_exitkill) == 314,
 "EXITKILL debug_exitkill (I-39 die-with-launcher, DEBUG-FS §5d) "
 "occupies a tail pad byte between cont_report_pending and "
 "the former shared_map_pages slot -- no struct growth; KP_ZERO-fresh "
 "false, never rfork-inherited (per-slot debug state).");
_Static_assert(__builtin_offsetof(struct Proc, debug_focus_thread) == 296,
 "8c-2 #95 debug_focus_thread (the debug-fs focus M) appends after "
 "debug_hw (the next 8-aligned slot past the pointer); "
 "existing offsets stay stable (KP_ZERO inits it NULL = report head).");
_Static_assert(__builtin_offsetof(struct Proc, sid) == 304,
 "PTY-1a sid (the POSIX session id) follows debug_focus_thread (offset "
 "336, the next 4-aligned slot); rfork-INHERITED, unlike the KP_ZERO "
 "debug/report fields around it.");
_Static_assert(__builtin_offsetof(struct Proc, pgid) == 308,
 "PTY-1a pgid (the POSIX process-group id) follows sid.");
_Static_assert(__builtin_offsetof(struct Proc, stop_report) == 312,
 "PTY-1e stop_report appends after pgid ("
 "KP_ZERO-fresh 0, never rfork-inherited).");
_Static_assert(__builtin_offsetof(struct Proc, cont_report_pending) == 313,
 "PTY-1e cont_report_pending follows.");
_Static_assert(__builtin_offsetof(struct Proc, debug_hw) == 288,
 "8a-2b debug_hw (the per-Proc HW-breakpoint table pointer) appends "
 "after debug_stop_req (the next 8-aligned slot past the "
 "u32 + its pad -- the pad PTY-1f's job_stop_req now occupies); "
 "existing offsets stay stable (KP_ZERO inits it NULL = no "
 "breakpoints).");
_Static_assert(__builtin_offsetof(struct Proc, job_stop_req) == 284,
 "PTY-1f job_stop_req (the second stop owner, I-20) occupies the pad "
 "slot after debug_stop_req -- same cache line as the debug flag "
 "(the EL0-return tail's fast path reads both), NO struct growth, "
 "every existing offset stable.");
_Static_assert(__builtin_offsetof(struct Proc, debug_stop_req) == 280,
 "8a-1b-beta debug_stop_req (the I-39 per-Proc debugger stop flag) "
 "appends after debug_owner (the next slot past the Spoor* "
 "the Spoor*); existing offsets stay stable (KP_ZERO inits it 0 = run).");
_Static_assert(__builtin_offsetof(struct Proc, bounce_bytes) == 264,
 "CF-3 A bounce_bytes appends after the G15 env pointer; "
 "existing offsets stay stable (KP_ZERO inits it 0).");
_Static_assert(__builtin_offsetof(struct Proc, debug_owner) == 272,
 "8a-1b debug_owner (the I-39 one-debugger attach slot) appends after "
 "bounce_bytes (the next 8-aligned slot past the u64); "
 "existing offsets stay stable (KP_ZERO inits it NULL = not debugged).");
_Static_assert(__builtin_offsetof(struct Proc, env) == 256,
 "G15 per-Proc env pointer appends after vma_count (the "
 "next 8-aligned slot past the u32 + its pad); existing offsets "
 "stay stable (KP_ZERO inits it NULL = empty).");
_Static_assert(__builtin_offsetof(struct Proc, child_count) == 240,
 "child_count follows page_count in the #65 resource-floor "
 "block.");
_Static_assert(__builtin_offsetof(struct Proc, allowance) == 248,
 "I-34 hardware-allowance pointer appends after the #65 "
 "resource-floor block (8-byte aligned); existing "
 "offsets stay stable (KP_ZERO inits it NULL = broad).");
_Static_assert(__builtin_offsetof(struct Proc, principal_id) == 144,
 "A-1a identity block appends after handler_va; existing "
 "offsets must stay stable (KP_ZERO inits the new tail).");
_Static_assert(__builtin_offsetof(struct Proc, group_exit_msg) == 216,
 "SYS_EXIT_GROUP group_exit_msg appends after the A-1a identity "
 "block; existing offsets stay stable (KP_ZERO inits it NULL).");
_Static_assert(__builtin_offsetof(struct Proc, legate_session_id) == 224,
 "A-4a legate block appends after group_exit_msg; existing "
 "offsets stay stable (KP_ZERO inits the new tail to "
 "not-a-legate).");
_Static_assert(__builtin_offsetof(struct Proc, legate_caps) == 392,
 "IM-2: the propagating-legate pair appends at the TAIL (after "
 "group_exit_code) so no existing offset moves; KP_ZERO inits it to "
 "nothing-flows.");
_Static_assert(__builtin_offsetof(struct Proc, legate_flags) == 400,
 "IM-2: legate_flags follows legate_caps; the 4-byte tail pad to the "
 "8-byte struct alignment is deliberate (the next u32 field lands there).");
_Static_assert(__builtin_offsetof(struct Proc, debug_birth_hold) == 404,
 "the birth hold (DEBUG-FS-DESIGN 5f) is that next u32: it fills the tail "
 "pad after legate_flags, so sizeof stays 408 -- the sizeof assert above is "
 "the control.");
_Static_assert(__builtin_offsetof(struct Proc, umask) == 424,
 "M8's creation mask appends after D7's 16-byte posting ledger; the thread "
 "reap's block follows it at the next 8-byte boundary.");
_Static_assert(__builtin_offsetof(struct Proc, reaped_run_ns) == 432,
 "the thread reap's block starts at the 8-byte boundary after umask and "
 "call_pages.");
_Static_assert(__builtin_offsetof(struct Proc, call_pages) == 428,
 "call_pages fills the 4 bytes after umask: no growth, nothing moves.");
// CL-5 page_budget, placed by the aux-2 merge. On main it sat at 392 in a
// 400-byte Proc; aux's L-1 had moved the whole address-space block OUT of Proc
// (pgtable_root, vma_lock, vma_count, page_count, shared_map_pages,
// context_id), taking it 392 -> 376, so the field lands at 376 here and the
// struct is 384 (the u32 plus 4 bytes of new tail pad after socktab @368+8).
//
// This is the AUTHORIZATION only -- "the cap this Proc may seed or raise an
// address space to" -- NOT the enforced bound. The enforced cap is
// AddrSpace.page_budget, seeded from this at addrspace_alloc, because sharing
// an address space must mean sharing the cap (I-32 shape (A); the RFMEM
// argument is in addrspace.h). page_peak went with the counter it mirrors and
// is NOT on Proc any more.
_Static_assert(__builtin_offsetof(struct Proc, page_budget) == 360,
               "CL-5 page_budget sits at 360, BEFORE the V-6b/V-5 pointers, which "
               "the merge therefore pushed 360/368 -> 368/376 (sizeof 376 -> 384). "
               "Adding a field grows the SLUB cache; update the size assert "
               "deliberately so the change is intentional.");
_Static_assert(__builtin_offsetof(struct Proc, thread_budget) == 364,
               "thread-model C6 thread_budget fills the 4-byte pad after "
               "page_budget -- no struct growth; the sizeof assert is the control.");
_Static_assert(__builtin_offsetof(struct Proc, threads_lock) == 448 &&
               __builtin_offsetof(struct Proc, live_threads) == 452,
               "thread-model C3: threads_lock and live_threads append after "
               "reaped_kstack_tid, behind D7's 16-byte posting ledger; nothing moves.");
_Static_assert(__builtin_offsetof(struct Proc, exec_task) == 456 &&
               __builtin_offsetof(struct Proc, exec_rendez) == 464,
               "thread-model C5: exec_task and exec_rendez append after "
               "live_threads; nothing moves.");
_Static_assert(__builtin_offsetof(struct Proc, magic) == 0,
 "magic must be at offset 0 so SLUB's freelist write on "
 "kmem_cache_free clobbers it (double-free defense — "
 "P2-A audit R4 F42)");

// Bring up the process subsystem. Allocates the kernel proc (PID 0) via
// SLUB; subsequent thread_init wires kthread to kproc. Must be called
// after slub_init.
void proc_init(void);

// Accessor for the kernel proc (PID 0). Returns NULL before proc_init.
struct Proc *kproc(void);

// VIVARIUM V-4a-0: record `path` as this Proc's executable name (Proc.exe_path;
// the /proc/<pid>/exe source). Takes a ref on the NEW path BEFORE dropping the
// OLD one, so a re-exec never leaves the field pointing at freed storage even
// when both are the same Path. `path` may be NULL (an unnamed exec -- the blob
// init-load path, or a #66 alloc failure): the field then becomes NULL and the
// file renders empty, which is I-33's fail-soft, never an exec failure.
//
// Called ONLY from the tail of a successful exec_setup_from_spoor, in the
// exec'ing Proc's own context before it has any peer thread, so it needs no
// lock: the sole writer is the Proc itself and readers hold g_proc_table_lock,
// which the exec'ing thread is not under. The rfork inherit and the proc_free
// release are the other two lifecycle points.
void proc_set_exe_path(struct Proc *p, struct Path *path);

// 2B-F3: publish `p` as init — the orphan-adopter (ARCH section 7.9
// step 6). Called once per boot from joey_thunk in the child's own
// context, before exec. Extincts on double-publish or a corrupted Proc.
void proc_publish_init(struct Proc *p);

// One id space for Procs and threads (thread-model C6, ARCH 7.3.4). A Proc
// draws its pid here and its first thread takes the pid as its tid, so a main
// thread's tid is its pid; every later thread draws its own. Ids are never
// reused, except that an exec moves the pid to the execer. -1 once the space
// is spent: ids end at PROC_ID_LAST, below 2^31, and a refusal is the caller's
// to report, never an extinction (I-32). 0 is kproc's and its boot thread's,
// PROC_ID_INIT is init's (rfork_init); the draws start after it. The last
// PROC_ID_TCB_TAIL ids are drawn only for the TCB (`exempt`: a creator or a
// thread's payer that proc_resource_exempt), so a user's churn spends at most
// the ids below them and the TCB can still spawn (ARCH 7.3.4).
#define PROC_ID_INIT      1
#define PROC_ID_LAST      0x7fffffffu
#define PROC_ID_TCB_TAIL  0x100000u
#define PROC_ID_USER_LAST (PROC_ID_LAST - PROC_ID_TCB_TAIL)
int  proc_id_alloc(bool exempt);
bool proc_id_space_spent(bool exempt);

#ifdef KERNEL_TESTS
// Accessor for init (joey, the first user Proc). NULL while init is not
// up — early boot before joey, the in-kernel test phase, or after init
// died; proc_reparent_children falls back to kproc then. Lock-free
// (acquire load paired with the publish/clear store-release).
struct Proc *proc_init_proc(void);

// SLUB-allocate a fresh Proc descriptor. Initializes pid (next monotonic
// pid), threads = NULL, thread_count = 0, state = ALIVE, child_waiters
// initialized. parent / children / sibling left NULL (caller wires
// linkage). Returns NULL on OOM, or when the pid space is spent (pids are
// never recycled, so that refusal is permanent).
struct Proc *proc_alloc(void);

// LINEAGE L-3: the same, but with an explicit address space. `share` NULL gives
// the Proc a fresh one (identical to proc_alloc, which is now this with NULL);
// non-NULL takes a reference to an existing one, which is what makes
// rfork(RFPROC|RFMEM) two Procs in one address space.
//
// This is the `_in` shape L-2a used for the VMA primitives, and for the same
// reason: the ~10 existing proc_alloc callers all want a fresh space and stay
// untouched, while the one caller that does not says so explicitly.
struct Proc *proc_alloc_in(struct AddrSpace *share, u32 page_budget);

// Release a Proc descriptor. Caller must ensure thread_count == 0
// (no live threads) and state == ZOMBIE (or post-reap path). Extincts
// on violation.
void proc_free(struct Proc *p);
#endif // KERNEL_TESTS

// #65 (invariant I-32): the per-Proc resource floor.
//
// proc_resource_exempt -- the TCB (PRINCIPAL_SYSTEM: kproc + the boot/service
//   chain) is exempt from the caps so the floor cannot pinch the FS server /
//   the orphan-adopter / the kthread root. UNFORGEABLE: a post-login Proc
//   cannot acquire PRINCIPAL_SYSTEM (CAP_SET_IDENTITY rejects it, §3.3), and
//   principal_id is immutable on a running Proc, so a plain read is sound. A
//   NULL p is treated as non-exempt (fail-closed).
bool proc_resource_exempt(const struct Proc *p);

// The vouchers p made on connections that outlive it, or its image: what is left in them goes
// back to the account. At the last thread's exit and at exec.
void proc_vouchers_end(struct Proc *p);

// Kernel memory that a call of p's holds while it may sleep: a kmalloc_user block of n
// bytes, counted on p->call_pages for as long. NULL, with nothing held or counted, when
// p's calls hold page_budget already or the pool or the buddy refuses. The free is told
// the same n; NULL is no block.
void *proc_call_alloc(struct Proc *p, size_t n);
void  proc_call_free(struct Proc *p, void *block, size_t n);

// What a call needs only to do its work and gives back at its end: the stage of a transfer,
// a path joined, a link followed. Out of the Proc's bounce budget first (PROC_BOUNCE_MAX),
// which is the kernel's own memory and asks no limit: a program at its limit can still save
// its file and remove another. Past the budget it is proc_call_alloc's.
// proc_stage_try is for a call that can do without: from what is free now (KP_NOWAIT).
void *proc_stage_alloc(struct Proc *p, size_t n);
void *proc_stage_try(struct Proc *p, size_t n);
void  proc_stage_free(struct Proc *p, void *block, size_t n);

// The same count for memory that a call takes by other means. False, with nothing
// counted, past page_budget or without a Proc.
bool  proc_call_charge(struct Proc *p, u32 pages);
void  proc_call_uncharge(struct Proc *p, u32 pages);

// proc_page_charge / proc_page_uncharge -- the SYS_BURROW_ATTACH anon-page
//   counter. The CALLER MUST HOLD p->as->lock (the lock that serializes the
//   attach/detach path), so the check + charge is atomic against sibling
//   attaches and the page cap is EXACT. charge returns true (and adds npages)
//   if the Proc is exempt OR the new total fits the address space's budget and
//   the user pool (addrspace.h, B-1a'); false (charging
//   nothing) if it would exceed (caller rejects with -ENOMEM) or npages would
//   overflow. uncharge clamp-subtracts (never underflows past 0).
bool proc_page_charge(struct Proc *p, u32 npages);
void proc_page_uncharge(struct Proc *p, u32 npages);
// The refund of a caller that may be no thread of `p`'s, so an exec may be swapping the
// space beside it: `npages` back to `p`'s space if that is the one named `as_id`, which
// paid them, and to nobody if it is not. Takes g_proc_table_lock.
void proc_page_refund(struct Proc *p, u64 as_id, u32 npages);
// The same for a caller that knows no Proc of the space: to the space `as_id`, if one has it.
void proc_page_refund_space(u64 as_id, u32 npages);

#ifdef KERNEL_TESTS
// proc_vma_charge / proc_vma_uncharge -- the live-VMA counter (I-32 FOURTH axis;
//   the overcommit VMA-slab DoS bound). The CALLER MUST HOLD p->as->lock (the
//   vma_insert/vma_remove_in domain), so the check + charge is atomic against a
//   sibling attach and the cap is EXACT. charge returns true (and ++vma_count) if
//   the Proc is exempt OR vma_count < PROC_VMA_MAX; false (charging nothing) if it
//   would exceed (the vma_insert caller rejects with -1, like an overlap) or the
//   counter would saturate. uncharge clamp-decrements (never underflows past 0).
bool proc_vma_charge(struct Proc *p);
void proc_vma_uncharge(struct Proc *p);
#endif // KERNEL_TESTS

// proc_shared_map_charge / proc_shared_map_uncharge -- the cross-Proc shared-in
//   mapping counter (G-2; the I-32 FIFTH axis). The CALLER MUST HOLD p->as->lock
//   (burrow_share_into's precondition -- the same domain as the flagged-VMA
//   teardown sites), so the check + charge is atomic against sibling shares and
//   the cap is EXACT. charge returns true (and adds npages) if the Proc is
//   exempt OR the new total fits PROC_SHARED_MAP_MAX_PAGES; false (charging
//   nothing) on exceed/overflow (the share fails clean, -1 -- the flow stays
//   byte-copy / the surface map fails, never a box event). uncharge
//   clamp-subtracts (never underflows past 0).
bool proc_shared_map_charge(struct Proc *p, u32 npages);
void proc_shared_map_uncharge(struct Proc *p, u32 npages);

// The most pages of files p's handle table may name (PROC_HELD_MAX_PAGES);
//   UINT32_MAX for an exempt Proc. The _for form asks for a Proc not born yet.
u32 proc_held_limit(const struct Proc *p);
u32 proc_held_limit_for(u32 principal_id, u32 page_budget);

// prowl-1 (PROWL-DESIGN.md section 3): the process-monitor telemetry.
//
// proc_set_name -- stamp p->name with the BASENAME of `path` (the last
//   '/'-delimited component), bounded to PROC_NAME_MAX-1 + NUL. Called once at
//   exec (exec_setup_from_spoor from the resolved Spoor path; the boot chain
//   passes its literal). A NULL / empty path leaves the name unchanged. No lock:
//   the name is set in the Proc's OWN exec path before it runs at EL0, so no
//   concurrent reader observes a torn write in practice; a /proc reader that
//   races the one-time stamp sees either the old ("") or the new bytes of a
//   fixed 32-byte field (never out of bounds). The stored name holds only
//   printable ASCII graphics; any other byte of the basename is stored as '?'.
void proc_set_name(struct Proc *p, const char *path, size_t len);

// proc_state_word -- the state word of /ctl/procs and /proc/<pid>/status:
//   ALIVE / ZOMBIE / INVALID, and STOPPED for an ALIVE Proc under a job stop
//   that is not dying. The caller pins p (g_proc_table_lock, or a test's own).
const char *proc_state_word(const struct Proc *p);

// proc_cpu_ns -- sum run_ns over p->threads (the per-Proc cumulative on-CPU
//   time, PROWL-DESIGN section 3.1). Takes p->threads_lock for the walk (the
//   list's mutation domain, ARCH 7.3.1); the CALLER pins p -- the formatters
//   call this from inside proc_for_each, under g_proc_table_lock -- and holds
//   no threads_lock of its own. Each run_ns is read __atomic (a single-writer coherent
//   snapshot); the sum is a snapshot-of-snapshots, exact enough for the
//   diff-across-polls %CPU the reader derives. Does NOT include a running
//   thread's time since its last fold (its switch-in or the last tick on its
//   CPU, so under a tick). Returns 0 for a NULL p.
u64 proc_cpu_ns(struct Proc *p);

// proc_kstack_peak -- the deepest kernel stack any of p's threads has ever
// reached, in bytes, and (via tid_out) which thread. Locking as for
// proc_cpu_ns. ARCH 8.12.
u32 proc_kstack_peak(struct Proc *p, int *tid_out, u32 *budget_words);

// The whole-system peak + its owning pid/tid. The boot-complete report's
// witness for the ARCH 8.12 static stack bound (audit F8).
u32 proc_kstack_peak_system(int *pid_out, int *tid_out);

// proc_thread_cap_ok -- the thread-spawn PRE-check, so a refused spawn
//   usually allocates nothing. True if the Proc is exempt OR live_threads +
//   loom_sqpoll_count < p->thread_budget (SQPOLL kthreads share the budget --
//   fid-lift audit F1), read under p->threads_lock. Not the gate: a peer can
//   spawn between it and the admit, which re-checks (proc_thread_admit).
//   A thread stops counting at its EXITING commit, before its joiner is woken;
//   thread_count, which keeps it until its last switch-out frees it, may
//   exceed the cap by at most one thread per CPU (ARCH 7.3.2, vote 7).
bool proc_thread_cap_ok(struct Proc *p);

// proc_thread_admit -- the thread-spawn GATE (ARCH 7.3.1). Links `nt` (built
//   by thread_alloc_user / thread_alloc_forked, on no list) into p, in ONE
//   p->threads_lock hold with the two refusals: the group claim is set
//   (group_exit_msg) or the thread cap is reached (exempt Procs skip only the
//   cap). On refusal returns false and nt stays unlinked -- the caller frees it
//   with thread_free_unlinked. The hold makes the cap exact and admits no
//   thread to a dying group (specs/thread_reap.tla Admit). Caller: a RUNNING
//   thread of p, holding no threads_lock.
bool proc_thread_admit(struct Proc *p, struct Thread *nt);

// proc_sqpoll_charge / _uncharge -- the SQPOLL-kthread half of the shared
//   thread budget (fid-lift audit F1). Charge is check-AND-increment under one
//   p->threads_lock hold (a Loom setup has no other serialization point);
//   false = at the cap, the setup must refuse. Counts even for exempt Procs
//   (they skip only the cap), so the uncharge -- loom_free's join path, keyed
//   on Loom.sqpoll_charged -- is unconditional.
bool proc_sqpoll_charge(struct Proc *p);
void proc_sqpoll_uncharge(struct Proc *p);

// Private service worker charge: no Proc pointer survives admission. The ticket
// is zero-initialized, noncopyable kernel-owned storage, retained through actual
// worker retirement. Both operations serialize its contents under the process
// table lock; never call while holding that lock or a Loom/protocol lock.
// Admission is the creator's thread budget (its live threads plus its workers),
// read under its thread lock inside the walk.
// Caller retains the original AddrSpace descriptor across admission. Admission
// requires that live original image; refund matches only stripes so
// exec cannot strand a charge in the surviving Proc. A reaped creator needs no
// counter refund, and cannot make a replacement Proc receive one. Concurrent
// refunds of this same ticket are harmless; do not reuse it until both return.
struct ProcSqpollTicket { u64 stripes; };
bool proc_sqpoll_ticket_charge(u64 stripes, const struct AddrSpace *as,
                               struct ProcSqpollTicket *ticket);
void proc_sqpoll_ticket_release(struct ProcSqpollTicket *ticket);

#ifdef KERNEL_TESTS
// proc_child_cap_ok -- the rfork/spawn gate. Returns true if the Proc is exempt
//   OR child_count < PROC_CHILD_MAX. Takes g_proc_table_lock for the read (the
//   child_count write domain). Checked EARLY in rfork_internal (before the heavy
//   alloc), so it carries the same bounded TOCTOU overshoot as the thread cap.
bool proc_child_cap_ok(struct Proc *p);

// RW-7 R3-F1: reset every virtio device this Proc drove (via its KObj_MMIO
// handles) before its KObj_DMA pages free back to the buddy allocator, so a
// driver that died abnormally cannot DMA into recycled memory. Called from
// the proc-exit handle-close sites (proc_close_handles_at_exit + proc_free);
// must run only on a quiesced handle table (no peer mutator). Returns the
// number of devices reset (a no-op returning 0 on a NULL Proc / NULL table).
// Exposed for the device-death-quiesce regression test.
int proc_quiesce_owned_devices(struct Proc *p);
#endif // KERNEL_TESTS

// The same reset for the devices mapped in `as` alone (proc_quiesce_owned_devices'
// walk (b)), for a caller that knows nobody else holds `as`; the last
// addrspace_unref runs it before its drain. Returns the number reset.
int addrspace_quiesce_mapped_devices(struct AddrSpace *as);

#ifdef KERNEL_TESTS
// LINEAGE L-3c-2: has a vfork child let go of its parent's address space --
// and so of the parent's live stack frame, which under RFMEM is the thing the
// suspend exists to protect? True iff the child exec'd (a different AddrSpace),
// died, or is no longer in the parent's children list at all (`child` NULL).
//
// This is the whole of the suspend's release decision, exposed so a kernel test
// can drive all four cases without needing a real fork -- the condition is not
// a RECORD of the release, it is the release, so there is no flag to inspect
// instead. Caller holds g_proc_table_lock.
bool vfork_child_released(const struct Proc *parent, const struct Proc *child);
#endif // KERNEL_TESTS

// P2-D: rfork — Plan 9 process/thread creation primitive.
//
// `flags` selects which resources are shared vs cloned (per ARCH §7.4).
// Supported: RFPROC, and RFPROC|RFMEM (LINEAGE L-3 — the child references the
// caller's address space rather than getting its own). Every other flag still
// extincts; each shares a different per-Proc structure and each should arrive
// with its own reasoning rather than inheriting approval from RFMEM's.
//
// `entry` is the kernel function the new process's initial thread will
// run. `arg` is passed to entry in x0 via the trampoline. Both must be
// non-NULL (entry must not be NULL).
//
// On success: returns the new child's PID (≥ 1; allocated by proc_alloc).
// The child is fully wired (ALIVE state, linked to parent's children
// list, initial Thread RUNNABLE in the local CPU's run tree). Caller
// returns immediately; child runs asynchronously when sched picks it.
//
// On failure (OOM): returns -1. No partial state — any allocations are
// rolled back.
//
// Conceptually models the parent's return from rfork; the child's
// "return from rfork" is replaced by entry(arg) executing in the kernel
// at v1.0 (no userspace yet). When P2-G lands the ELF loader and
// userspace, rfork's semantics extend to the syscall split (parent gets
// PID, child gets 0 — a register-set tweak in the syscall-return path).
int rfork(unsigned flags, void (*entry)(void *), void *arg);

// LINEAGE L-3b: the child's EL0 continuation, for a fork rather than a
// kernel-entry spawn.
struct fork_context {
    // The PARENT's live EL0 trapframe. For a syscall that is exactly the `ctx`
    // syscall_dispatch is already holding -- no capture mechanism is needed,
    // because the frame the child must resume IS the frame the parent trapped
    // on. (thread.h's `debug_trapframe` is the same object published for the
    // debugger; a handler with `ctx` in hand should use `ctx`.)
    const struct exception_context *frame;
    // MANDATORY. Two Procs sharing an address space must not share a stack
    // pointer; the syscall layer validates it before we get here.
    u64 child_sp;
    // Programmed verbatim into the child's TPIDR_EL0 -- the ABI's "0 means
    // inherit" is resolved by the caller, which has the live value.
    u64 child_tls;
};

// LINEAGE L-3b: rfork whose child RESUMES `fc->frame` at EL0 instead of
// entering a kernel function. `fc->frame->regs[0]` is replaced with 0 in the
// child's copy -- that single difference is the whole of "fork returns twice".
//
// Inherits identically to `rfork` in every other respect: the two shapes run
// the same body and differ only in how the child's first Thread is built.
//
// LINEAGE L-3c: the child's HANDLE TABLE is a COPY of the caller's, at the
// same slot indices -- CLONE_VM without CLONE_FILES, which is both posix_spawn's
// shape and POSIX fork's. Descriptors a child may not alias (hardware per I-5,
// a /srv connection Spoor, a Loom ring) are SKIPPED, leaving a hole rather than
// refusing the fork; `handle_table_copy_into`'s header carries that reasoning.
// Note this is the fork shape's inheritance, NOT rfork()'s: a kernel-entry
// child still gets a fresh empty table, because SYS_SPAWN_* endows its fds
// explicitly and inheriting on top of that would hand over the whole table.
//
// Returns the child pid to the parent, or -1. The CHILD does not return from
// here at all -- it resumes at EL0 with x0 = 0.
int rfork_forked(unsigned flags, const struct fork_context *fc);

// The caps-bearing fork (I-43): rfork_forked with an explicit caps_mask rather
// than the CAP_NONE default. The phenotype clone path passes CAP_ALL so a Linux
// fork inherits the parent's caps (Linux's own semantics); rfork_internal still
// intersects with the parent's held caps and strips CAP_ELEVATION_ONLY, so the
// child never exceeds the parent (I-2) and elevation never propagates. Native
// fork keeps CAP_NONE via rfork_forked.
int rfork_forked_with_caps(unsigned flags, const struct fork_context *fc,
                           caps_t caps_mask);

// P4-Ic3: kernel-internal rfork that grants the child a capability subset.
//
// Identical to `rfork` except the child's caps field is set to
// `(parent->caps & caps_mask)` — the AND with the parent's current caps
// is the impl-side enforcement of specs/handles.tla::RforkWithCaps's
// `granted \subseteq proc_caps[parent]` precondition (CapsCeiling). A
// caller cannot grant a capability the caller itself doesn't hold; if
// `caps_mask` requests bits beyond the parent's caps, the resulting
// child gets only the intersection. The parent's caps are read under
// `__ATOMIC_ACQUIRE` to coalesce a single observable snapshot.
//
// At v1.0 the only intended caller is kernel-internal context that runs
// as kproc (which holds CAP_ALL) and wants to spawn a driver Proc
// holding a specific subset (e.g., CAP_HW_CREATE for the virtio-blk
// driver). Phase 5+ can lift this to a syscall — the spec's
// `RforkWithCaps` action already models the userspace-callable form.
//
// Returns the child's PID on success; -1 on OOM (identical to `rfork`).
int rfork_with_caps(unsigned flags, void (*entry)(void *), void *arg,
                    caps_t caps_mask);

struct handle_endowment;
struct SrvConn;
// The job a spawn names for its child (SPAWN_EXT_JOB).
struct proc_birth_job {
    u32  pgid;                              // 0: a new group the child leads
    bool mint_if_gone;                      // ... and so when `pgid` has no live member
    const struct SrvConn *tty;              // NULL: no terminal; else its transport and qid,
    u64  tty_qid;                           // compared, never followed (pts.h)
};
// What a spawn gives its child before anybody can reach it, so that no moment exists in
// which the child is visible without it. All zeros: what rfork_with_caps gives.
struct proc_birth {
    const struct handle_endowment *files;   // NULL: none
    struct MemoryAccount *account;          // NULL: the parent's; the caller holds a reference
    bool          held;                     // SPAWN_DEBUG_HELD: marked BIRTH_HOLD_UNBORN
    bool          root_set;                 // it does not keep the parent's root and mounts:
    struct Spoor *root;                     // it has this one (the caller's reference), or,
                                            // when NULL, none, and is confined (proc_confine)
    const struct proc_birth_job *job;       // NULL: the parent's group
};

// A spawn's fork: rfork_with_caps(flags, ...), with the child born as `birth` says. `flags`
// is RFPROC, or RFPROC|RFCENVG. Same return contract as rfork_with_caps, and
// handle_table_endow's errno when it refuses the files, and -T_E_ACCES for a job's group
// with no live member in the parent's session. May sleep.
int rfork_spawn_under(unsigned flags, void (*entry)(void *), void *arg,
                      caps_t caps_mask, const struct proc_birth *birth);

// Confine `p`, for good: no root and no mounts (territory_drop_root), and
// PROC_FLAG_CONFINED. For a Proc nobody else can reach yet. May sleep.
void proc_confine(struct Proc *p);
bool proc_confined(const struct Proc *p);

#ifdef KERNEL_TESTS
// rfork_spawn_under with `held` true and the parent's account.
int rfork_spawn_held(unsigned flags, void (*entry)(void *), void *arg,
                     caps_t caps_mask);
#endif

// rfork_with_caps(RFPROC, ...) for init: the child takes PROC_ID_INIT as its
// pid, so init is pid 1 however many kernel threads boot started before it
// (Unix and Plan 9 both keep init at 1; daemons test getppid() == 1). Once
// per boot: a second call extincts.
int rfork_init(void (*entry)(void *), void *arg, caps_t caps_mask);

// The held spawn's synchronous return: park the calling thread until its child
// `child_pid` is no longer UNBORN (parked at birth, or released), is no longer
// ALIVE, or has left `p`'s children list. vfork_await_release's discipline
// (child_waiters, registered under g_proc_table_lock with the scan); #811
// unwinds it. `p` is the child's parent -- the caller's own Proc.
void spawn_await_birth(struct Proc *p, int child_pid);

#ifdef KERNEL_TESTS
// spawn_await_birth's whole release decision, exposed for the kernel tests.
// `child` NULL means "not in the parent's children list". Caller holds
// g_proc_table_lock.
bool spawn_birth_released(const struct Proc *parent, const struct Proc *child);
#endif // KERNEL_TESTS

// rfork flags. Per ARCH §7.4. RFPROC, RFMEM and the kernel-internal RFCENVG
// implemented; the rest extinct.
//
// Note the POLARITY, which diverges from Plan 9 deliberately: here set == SHARE
// for every sharing flag, whereas Plan 9 reads RFFDG/RFNAMEG as "give me a copy".
// RFCENVG alone asks for less than a copy: an empty group, as Plan 9's does. Under this
// polarity `RFPROC|RFMEM` with RFFDG clear is exactly the posix_spawn child --
// new pid, shared memory, copied descriptors.
#define RFPROC      0x0001    // create a new Proc (always required)
#define RFMEM       0x0002    // share address space (LINEAGE L-3)
#define RFNAMEG     0x0004    // share territory (future P2-E)
#define RFFDG       0x0008    // share fd table (future P2-F)
#define RFCRED      0x0010    // share credentials (future P2-G)
#define RFNOTEG     0x0020    // share note queue (future Phase 5)
#define RFNOWAIT    0x0040    // detach from parent's children list (future)
#define RFREND      0x0080    // share rendezvous space (future Phase 5)
#define RFENVG      0x0100    // share environment (future P2-G)
// RFCENVG: the child starts with NO environment group instead of a copy of
// the parent's (Plan 9's clean-group flag). Kernel-internal: only a spawn whose
// SPAWN_EXT_ENV tail names the child's environment sets it, so the spawner's
// environment is never the child's, even before the thunk installs the named
// one. SYS_RFORK refuses it like every flag but RFPROC and RFMEM.
#define RFCENVG     0x0200

// P2-D: exits — terminate the calling process.
//
// `msg` is a status string ("ok" for clean exit, anything else for
// failure — translated to exit_status 0 vs 1). msg is captured into
// p->exit_msg by reference; caller must ensure msg lives until the
// parent calls wait() (typically a string literal).
//
// Steps:
//   1. Mark the Proc ZOMBIE, set exit_status + exit_msg.
//   2. Mark the calling Thread EXITING — sched() will leave it out of
//      the run tree.
//   3. Wake parent's child_waiters -- every Thread waiting in wait_pid_for
//      (if a parent exists). #344 multi-waiter.
//   4. yield via sched(). exits() never returns; the thread is left in
//      EXITING state until wait() reaps it.
//
// At v1.0 P2-D, only a single thread per Proc is supported (mirrors
// what rfork(RFPROC) creates). Multi-threaded Procs at Phase 5+ require
// exits() to terminate ALL threads of the Proc atomically (a Phase 2
// close refinement).
//
// Re-parenting of orphaned children: if the exiting Proc has children, they
// re-parent to init (g_init_proc), or to kproc() while init is not up. The
// adopter's child_waiters wake IS load-bearing: a child adopted already-ZOMBIE gets an
// explicit wakeup so an adopter blocked in wait_pid reaps it rather than
// sleeping over it (the I-9 fix in proc_reparent_children); init reaps adoptees
// via its getty supervisor loop.
__attribute__((noreturn))
void exits(const char *msg);

// #91: the code-carrying core of exits(). Records `code` (low byte, 0..255) as
// the Proc's exit_status verbatim instead of collapsing to 0/1 -- so a
// phenotype exit(N) / native t_exits(N) reaches the parent's wait as WEXITSTATUS
// == N. exits(msg) is the string-only wrapper (0 iff msg=="ok", else 1); the
// SYS_EXITS entry point calls this directly with the real byte.
void exits_code(int code, const char *msg);

// gcpark-b: a death by a note -- a fault, an uncaught terminating note, a kill.
// exit_status 1 as exits(msg) records it, plus the POSIX signal `sig` (notes.h
// NOTE_SIG_*) the packed wait word reports (docs/ERRORS.md "Exit-status
// semantics"). In a multi-thread Proc the signal rides the same set-once group
// claim as the status (I-24). `msg` has exits()'s lifetime rule.
__attribute__((noreturn))
void exits_signalled(int sig, const char *msg);

// exits_signalled(notes_death_signal(name), name): the death by the note
// `name`, a canonical .rodata name (a NOTE_NAME_* literal or a g_known_notes
// row pointer).
__attribute__((noreturn))
void exits_note(const char *name);

// P6 hardening #3a (scripture e45a571): terminate the calling Thread's
// Proc with a snare:* death. Three callers: arch/arm64/exception.c::
// exception_sync_lower_el for every EL0 sync exception that previously
// called extinction_with_addr, and the two syscall paths where a Proc
// chooses the death for itself -- SYS_POSTNOTE's self arm
// (notes_self_death_snare) and the Linux phenotype's kill (viv_kill).
//
// `name` MUST be one of the NOTE_NAME_SNARE_* constants from
// <thylacine/notes.h>. `faulting_addr` is FAR_EL1 (data abort, SP
// alignment), ELR_EL1 (PC alignment, BTI, BRK) or ESR_EL1 (an illegal
// instruction); for a chosen death it is the ELR of the SVC, the
// instruction after the call. Printed in the diagnostic.
//
// NEVER returns. Emits a uart diagnostic line + calls exits_note(name),
// which records the snare's signal (notes_death_signal) and routes a
// multi-thread Proc through the group cascade (I-24).
// In the corruption / impossible cases (no current thread, no proc,
// kproc-routed, ...) it extincts with a defense-in-depth message.
//
// See docs/ERRORS.md "Fault-note naming -- the snare:* family" for
// the design rationale + the per-cause `snare:*` table.
__attribute__((noreturn))
void proc_fault_terminate(const char *name, uintptr_t faulting_addr);

// P6-pouch-threads (sub-chunk 9): terminate the calling Thread.
//
// NEVER returns. In order:
//   1. Commit THREAD_EXITING under p->threads_lock. The last live Thread
//      first closes the Proc's handles (still RUNNING), then commits and
//      marks the Proc ZOMBIE -- exit_status 0, or the group claim's -- in
//      one g_proc_table_lock hold (mirrors exits("ok")).
//   2. If t->clear_child_tid != 0, uaccess_store_u32(0) at that user-VA
//      + torpor_wake(UINT32_MAX). Best-effort; an unmapped tidptr, or a
//      page only a sleeping read could bring in, skips the wake.
//   3. yield via sched(); never returns.
//
// Used by SYS_THREAD_EXIT. Distinct from exits() in two ways:
//   - exits() requires the caller to be the last live Thread (extincts
//     if any peer is non-EXITING) and sets a caller-specified
//     exit_status. thread_exit_self() does not — it cleanly exits a
//     non-last Thread without touching Proc state, OR cleanly
//     transitions the Proc to ZOMBIE if this turns out to be the last.
//   - thread_exit_self() does the clear_child_tid handoff (for
//     pthread_join). exits() also does it for the calling Thread
//     (any one of the Proc's threads may carry a tidptr if the
//     program registered one).
__attribute__((noreturn))
void thread_exit_self(void);

// SYS_EXIT_GROUP / cross-Proc kill cross-thread shootdown (ARCH §7.9.1,
// invariant I-24). Flag `p` for group termination + wake/kick its Threads so
// each self-terminates at its next EL0-return die-check (el0_return_die_check).
// Does NOT wait for peers; the LAST Thread out reaps the Proc -> ZOMBIE with
// `msg` (NULL -> "killed"). Idempotent (CAS the flag; first msg wins).
//
// Mechanism: (1) CAS p->group_exit_msg = msg; (2) the #811 universal death-wake
// (ARCH 8.8.1): walk p->threads, per-peer wait_lock -> rendez_blocked_on ->
// wakeup, so EVERY rendez sleeper, a futex waiter among them, returns *_INTR and
// dies at its EL0-return die-check; (3) smp_resched_others() so a peer running in userspace on
// another CPU traps + hits its IRQ-from-EL0 die-check (the periodic timer is
// the floor if the IPI is missed).
//
// LOCK CONTRACT (#811, C3): the caller MUST hold g_proc_table_lock and no
// threads_lock. The claim, the stashes and the p->threads walk run inside
// p->threads_lock, taken here; the walk then takes per-peer
// wait_lock + (via wakeup) rendez lock, all below it in the order.
//
// gcpark-b: `sig` is the POSIX signal the termination records (notes.h
// NOTE_SIG_*; 0 = none): every production caller is a kill-class termination
// -- a legate scope's end and an orphaned birth hold and EXITKILL are
// NOTE_SIG_KILL, a session hangup is NOTE_SIG_HUP. Set-once with the msg.
void proc_group_terminate(struct Proc *p, int sig, const char *msg);

// #91: the code-carrying core of proc_group_terminate(). Stashes `code` (low
// byte, 0..255) into p->group_exit_code in the SAME set-once CAS-winner branch
// that publishes group_exit_msg, so the last Thread out (thread_exit_self)
// seeds the ZOMBIE exit_status with the real code instead of msg-derived 0/1.
// proc_group_terminate(p, sig, msg) is the string-only wrapper (kept for the
// kill / legate / debugger callers): code = 0 iff msg=="ok", else 1. This one
// records no signal: its callers (SYS_EXIT_GROUP) are exits.
void proc_group_terminate_code(struct Proc *p, int code, const char *msg);

// A kill (SYS_POSTNOTE "kill", the /proc/<pid>/ctl kill verb, a second
// proc_sessions_close):
// proc_group_terminate(p, "killed"), and when p is already terminating -- its
// group exiting, or its last thread in the final close -- it also
// forces p's final close (ARCH 7.9.1 part B; PROC_FLAG_EXIT_CLOSE_FORCED),
// published before the death wake so a final close asleep on its server wakes
// into it. Other terminations (a hangup, EXITKILL, a legate scope) never
// force -- except a confined p's, which every NOTE_SIG_KILL forces, the first
// included. Same lock contract as proc_group_terminate.
void proc_group_kill(struct Proc *p);

// LINEAGE L-2 (docs/LINEAGE.md section 5.2, I-44): execve's address-space swap.
//
// proc_exec_turn_take -- the right to build a new image for `p`, one thread at a time
// (I-32), as Linux's cred_guard_mutex gives it: the image is charged to a space of its
// own with the whole page budget, and it is built asleep on the file's server, so threads
// building at once would each hold a budget. Taken once the program is found, given back
// when the load or the claim fails and after the swap. 0, or -T_E_INTR for a thread that
// is dying: an exec that got its image ends the ones that wait. A caught note does not
// end the wait, as it ends no other wait of an exec. A thread that serves the file
// another one executes must not exec meanwhile: it would wait for its own answer, until
// the Proc is killed (Linux's would too).
int  proc_exec_turn_take(struct Proc *p);
void proc_exec_turn_give(struct Proc *p);

// proc_exec_claim -- exec's claim on `p` (ARCH 7.3.3, LINEAGE L-2b), taken by
// the calling thread once its new image has loaded: dooms every other thread
// of `p`, wakes them as group termination does, and sleeps until the caller
// is the only live thread. Returns 0 holding the claim (proc_exec_replace
// clears it at the swap), or -1 without it: a group death or another exec
// holds `p`, or a group death arrived during the wait. On -1 the caller drops
// its new image and returns; its EL0-return die-check kills it.
int proc_exec_claim(struct Proc *p);

// True iff an exec by a thread other than `t` holds `p`, which every death
// predicate reads as `t`'s death (ARCH 7.3.3). Lock-free; compares the claim,
// never dereferences it.
static inline bool proc_exec_dooms(const struct Proc *p, const struct Thread *t) {
    const struct Thread *x = __atomic_load_n(&p->exec_task, __ATOMIC_ACQUIRE);
    return x != NULL && x != t;
}

// Called with threads_lock held after every decrement of live_threads: wakes
// a waiting execer once it is the only live thread.
void proc_exec_live_dropped_locked(struct Proc *p);

// proc_exec_replace -- commit `nas` as `p`'s address space and destroy the
// outgoing one, then reset the per-image state a new program must not inherit
// (signal handlers, TLS, FP/SIMD).
//
// INFALLIBLE by construction, and that is the point: everything that can fail
// has already happened (the program was resolved, its ELF parsed, and `nas`
// fully built) before this is called, so a failed execve returns to a caller
// whose address space was never touched. There is no rollback here because
// there is nothing left to roll back.
//
// PRECONDITIONS: the caller is the execing thread; it is the only live thread of
// `p` (proc_exec_claim); `nas` is a completely built address space no other
// thread can reach. Each is re-checked or extincts -- a violation is structural
// corruption, not a runtime error.
// Design D (VIVARIUM 13.10.4): `new_pheno` is the phenotype the NEW image was
// decided to have (phenotype_decide at the resolve, BEFORE the load). It is
// stored into p->phenotype only here, in the infallible commit region -- a
// failed load must leave the surviving old image's ABI untouched -- with a
// RELEASE store ordered before the phenotype-conditional signal reset, which
// branches on this parameter and never on the field.
void proc_exec_replace(struct Proc *p, struct AddrSpace *nas, u32 new_pheno);

// The note-side half of that reset (handler_va, the sigtab rows -- IN PLACE,
// never freed: the table has lockless cross-Proc readers -- the mask, and the
// in-handler latch) lives in proc.c's proc_exec_drop_image_state, kept static
// on purpose so it stays the ONE place; the kernel test reaches it through the
// *_for_test hook. Its precondition is proc_exec_replace's: the caller is the
// only live thread of `p`.

// EL0-return-tail die-check (ARCH §7.9.1, invariant I-24). Called at every
// return-to-EL0 (the sync-from-EL0 SVC + fault-handled tails in
// exception.c, and the IRQ-from-EL0 tail in vectors.S 0x480). If the calling
// Thread's Proc is group-terminating (group_exit_msg != NULL), or another
// thread's exec holds it (proc_exec_dooms, ARCH 7.3.3), the Thread
// self-terminates here via thread_exit_self() (NEVER returns in that case).
// Otherwise returns. #713: runs BEFORE the DAIF-masked ELR-set..eret window;
// the die path sched()s away and never reaches the eret.
void el0_return_die_check(void);

// 8a-1b-beta debugger stop/resume (I-39; docs/DEBUG-FS-DESIGN.md section 4.2/4.4;
// specs/debug_stop.tla). The stop machinery sits on the death-path lineage and
// composes with it (DeathWinsOverStop): the EL0-return tail runs the stop-check
// AFTER el0_return_die_check, so death always wins; a resume re-runs the die-
// check on unpark.
//
// proc_debug_stop_deliver: request every thread of `p` park at its next EL0-
// return checkpoint. Sets p->debug_stop_req (RELEASE), then (8c-2) WAKES every
// sleeping peer (the per-peer wait_lock rendez wake, which sets no futex mark, so a
// futex waiter keeps its wait [#19]) so a thread blocked in an indefinite syscall
// sleep returns, re-observes the flag, and DETOURS to park on its debug_rendez
// (proc_stop_sleeper_park), then smp_resched_others() so a peer RUNNING at
// EL0 on another CPU traps to its tail (the periodic tick is the floor). A thread
// already in the kernel observes the flag when its syscall/handler returns to the
// tail. A peer already in its stop park is passed by: a second stop changes
// nothing that park waits on (DEBUG-FS-DESIGN 5g). A dying Proc takes no new
// stop -- death wins, and the flag would serve no park and no report
// (pty_stop.tla's StopDebug is guarded ~gflag) -- so it sets nothing and returns
// false; true iff it delivered. LOCK CONTRACT: caller holds g_proc_table_lock
// and no threads_lock; this takes p->threads_lock, under which the set-once
// group_exit_msg CAS runs, so the dying check is exact (the flag-set + wake +
// IPI take no sleeping lock; the per-peer walk is threads_lock -> wait_lock ->
// r->lock).
bool proc_debug_stop_deliver(struct Proc *p);

// proc_debug_cancel_steps_locked: cancel every thread's pending single-step
// (debug_ss_armed and the step-over VA). A whole-Proc stop does it, and so does
// the end of the debugger's slot (a detach, the ctl-fd close's release): a step
// left armed would stop the target for whoever attaches next, before it asked.
// Caller holds p->threads_lock.
void proc_debug_cancel_steps_locked(struct Proc *p);

// proc_stop_sleeper_park: the nested stop park a blocking sleep()/tsleep()
// detours into when ANY stop is pending -- a debugger stop (8c-2,
// DEBUG-FS-DESIGN 5c.2) or a job-control stop (PTY-1f; the park predicate is
// proc_stop_requested's disjunction). Sleeps on the caller's own debug_rendez
// (the shared stop-park rendez -- one park, two owners, per-owner clears)
// until BOTH stop owners clear; returns SLEEP_OK (re-check the original wait
// cond + re-block) or SLEEP_INTR (group death while stop-parked -> unwind + die
// at the tail; DEATH WINS -- pty_stop.tla DeathWinsOverJobStop is the
// job-owner leg). SLEEP_OK can also mean the group is dying: a death published
// before the first cond read, which the caller's own die-check then meets, or
// an exit-close closer, whose die-checks are off (exit_close_active) and which
// carries on with its close. The sleep is death-only (DEBUG-FS-DESIGN 5g): a latched
// interrupt or a caught note waits for the stop to clear, and the caller's own
// wait meets it then. Called from sched.c's sleep()/tsleep() detour, poll's
// loop and the 9P client's stop park, with their locks RELEASED. The
// `r != &debug_rendez` detour gate makes this
// nested park (r == debug_rendez) skip the stop-check -> no recursion.
// (Named proc_debug_stop_sleeper_park before PTY-1f generalized the cond.)
int proc_stop_sleeper_park(struct Thread *t);

// proc_debug_fault_stop: the EC-path (hardware bp/wp hit or single-step
// completion) stop delivery. Unlike proc_debug_stop_deliver (the ctl `stop`
// verb, which runs under g_proc_table_lock via proc_for_each with debug_owner
// already verified), a hardware fire arrives in the TARGET's own exception
// context holding no lock, so it must SERIALIZE with a concurrent detach / ctl-fd
// close (which clears debug_owner + the hw table + calls proc_debug_resume, all
// under g_proc_table_lock). This takes g_proc_table_lock and delivers the stop
// ONLY while a debugger still owns the slot (p->debug_owner != NULL), then
// returns whether it delivered. Without the gate a fire's debug_stop_req store
// could land AFTER a detach's proc_debug_resume cleared it, parking the target
// with no debugger left to resume it -- the 8a-2 SA-1 strand (specs/debug_stop.
// tla StopImpliesOwned / NoStrand). Returns false (deliver skipped) when the
// debugger detached in the race window, or when the Proc is dying (it takes no
// new stop); the EC caller then treats the fire as a benign STALE arm (disables
// this CPU's debug regs + resumes the instruction), and a dying thread dies at
// its tail's die check before any EL0 instruction.
bool proc_debug_fault_stop(struct Proc *p);

// proc_debug_resume: resume `p` -- clear p->debug_stop_req (RELEASE, ordered
// BEFORE the wake so a thread registering at the tail after the walk re-observes
// the cleared flag: the I-9 register-then-observe close, the mirror of
// proc_group_terminate's set-before-walk) then wake every thread parked on its
// OWN debug_rendez (walk p->threads, per-peer wait_lock -> wakeup, exactly the
// #811 death-cascade shape, waking only debug-parked peers). Drives the model's
// StartResume (start verb) AND ReleaseSlot (detach / ctl-fd close / debugger
// death) -- the release paths in devproc.c call this after clearing debug_owner,
// so a dead/detached debugger provably resumes its quarry (NoStrand). LOCK
// CONTRACT: caller holds no threads_lock; the p->threads walk runs under
// p->threads_lock, taken here (threads_lock -> wait_lock -> r->lock).
// PTY-1f (pty_stop.tla ResumeDebug): clears ONLY the debug owner -- a woken
// thread whose Proc is ALSO job-stopped re-checks the park cond (both flags)
// and re-parks; job_stop_req is never touched here (StopCompatI39's twin:
// neither resume may clear the other's owner).
void proc_debug_resume(struct Proc *p);

// The birth hold (DEBUG-FS-DESIGN 5f). Each caller holds g_proc_table_lock.
//
// proc_birth_hold_convert_locked: the owner's stop takes the hold over. Called
// AFTER proc_debug_stop_deliver, it clears the hold only while a debug stop is
// pending, so a conversion issued before its delivery leaves the child held
// instead of releasing it. NONE, then wake the parent's child_waiters in case
// the spawner still waits for the birth.
//
// proc_birth_hold_release_locked: start, or an explicit detach, runs the child.
// Called BEFORE proc_debug_resume's wake, so the woken park reads NONE. NONE,
// then the same wake.
//
// Both are no-ops on an unheld Proc.
//
// proc_birth_hold_mark_parked_locked: the birth park's arrival -- UNBORN to
// PARKED, then the same wake. A no-op unless UNBORN.
//
// proc_launcher_rule_locked: `p` is dying; terminate every ALIVE child whose hold is
// still set, and every confined one ("launcher exited"). Run by
// proc_become_zombie_locked before the reparent consumes the children list.
void proc_birth_hold_convert_locked(struct Proc *p);
void proc_birth_hold_release_locked(struct Proc *p);
#ifdef KERNEL_TESTS
void proc_birth_hold_mark_parked_locked(struct Proc *p);
#endif // KERNEL_TESTS

// =============================================================================
// PTY-1f: the job-control stop (I-20 stop leg; PTY-DESIGN.md section 4;
// specs/pty_stop.tla). The SECOND stop owner beside the debugger's -- same
// park (debug_rendez + the EL0-return tail / sleep-detour machinery), its own
// flag (job_stop_req), per-owner clears.
// =============================================================================

// A stop owner holds: either owner's flag, dying or not. Two ACQUIRE loads off
// one cache line (job_stop_req occupies debug_stop_req's pad slot). The
// EL0-return tail reads this rather than the park predicate below: its park
// checks group death first, so a dying thread with a stop pending ends there
// instead of erets (debug_stop.tla NoEretIntoDeath).
static inline bool proc_stop_owned(const struct Proc *p) {
    return (__atomic_load_n(&p->debug_stop_req, __ATOMIC_ACQUIRE) |
            __atomic_load_n(&p->job_stop_req,  __ATOMIC_ACQUIRE)) != 0;
}

// The park predicate: is ANY stop owner requesting this Proc parked, in a group
// that is not dying? The sleep()/tsleep() stop detours, poll's loop, the 9P
// client's client_stop_pending and both parks' wake conditions ALL read this
// (round-2 R2-F2: a flag the audited park machinery does not read re-opens the
// #89 whole-FS freeze via the job axis). The elected-reader handoff reads
// rpc->stop_parked instead (DEBUG-FS-DESIGN 5c.6).
// A dying group is never asked to park (DEBUG-FS-DESIGN 5g): group death clears
// no stop owner, and a dying Proc's closer reads no death in its sleeps
// (exit_close_active), so a stop honoured there would hold the exit until the
// stop cleared. The owners' flags a stop set before the death stay set: the
// EL0-return tail reads them (proc_stop_owned), so a thread killed after its
// die check still parks and dies in the park instead of erets; clearing them at
// the terminate would lose that. Both delivers refuse a dying Proc, so nothing
// sets them after the kill. The flags are read first, so the common case costs
// the same two loads. An exec's claim reads the same way (ARCH 7.3.3): its
// doomed threads die rather than park, and the execer's wait must not hold for
// a stop. The flags stay set, so the stop parks the new image at its first EL0
// return.
static inline bool proc_stop_requested(const struct Proc *p) {
    return proc_stop_owned(p) &&
           __atomic_load_n(&p->group_exit_msg, __ATOMIC_ACQUIRE) == NULL &&
           !(__atomic_load_n(&p->proc_flags, __ATOMIC_ACQUIRE) &
             PROC_FLAG_TERMINATE_COMMITTED) &&
           __atomic_load_n(&p->exec_task, __ATOMIC_ACQUIRE) == NULL;
}

// May a stop end or park this thread's wait? What the sleeps' stop detours and the 9P client
// ask: a kernel thread is never stopped, and stop_held puts a stop off (thread.h).
bool thread_stop_requested(const struct Thread *t);

// proc_job_stop_pgrp: the SYS_TTY_SIGNAL TSTP fan-out -- deliver the
// job-control suspend to every ALIVE member of `pgid` under ONE
// g_proc_table_lock hold (the notes_post_pgrp shape: membership read under
// the lock that serializes setpgid/rfork/exit -- never a half-delivered
// group). Per member, the catchability gate (round-2 R2-F3, the LS-5
// notes_interrupt_should_terminate_locked analog) decides the disposition:
//   - CAUGHT (an async handler registered, OR self-managing via the notes
//     fd, OR every thread masks NOTE_BIT_TTY): the tty:susp note is POSTED
//     (delivered/deferred on the target's own terms) and NO stop happens.
//     All-masked, the stop is applied where a thread lets the class in: at
//     its tail (notes_deliver_at_el0_return), at the start of a wait with a
//     mask of its own (notes_wait_mask_begin), or here, when a thread let it
//     in between this answer and the post. The question is asked again after
//     the post, for such a thread may sleep, and a queued default stop wakes
//     nobody (specs/pty_stop_post.tla). For the same reason whoever else lets
//     a queued stop out asks for the threads: proc_job_stop_queued.
//   - UNCAUGHT + the group ORPHANED (no member has a parent in the same
//     session but another group -- nobody to resume it): DISCARDED entirely
//     (the POSIX orphan rule's stop-suppression half; no note, no stop).
//   - UNCAUGHT otherwise: the default STOP -- job_stop_req set + the
//     sleeper-wake cascade (the proc_debug_stop_deliver shape) + the
//     stop_report latch + the parent's child_waiters wake (the
//     PTY-1e WAIT_UNTRACED edge). The signal is CONSUMED by the default
//     action (no note queued -- nothing stays pending across the stop,
//     POSIX-exact; a stale susp delivered after a later cont would
//     re-suspend a resumed program).
// An already-job-stopped member is skipped (a second Ctrl-Z on a stopped
// group is a no-op -- POSIX discards a stop signal for a stopped process).
// A held child still short of its birth park is passed over, uncounted, when its
// spawner is a member that the fan left running (DEBUG-FS-DESIGN 5f.3).
// A dying member takes no stop (DEBUG-FS-DESIGN 5g). pgid 0 refused (the
// notes_post_pgrp precedent). Returns the count of members the fan reached,
// less those held children and an orphaned group's discarded ones: posted,
// stopped, already stopped, or dying. Lock-free callers only (takes
// g_proc_table_lock itself; the pts seam calls it with g_pts_lock RELEASED).
int proc_job_stop_pgrp(u32 pgid);

// A read of the caller's controlling terminal while another group is in the
// foreground (PTY-DESIGN 4.2). `t` is the reader, current, and `sp` the terminal.
// The fan above, for its own group and with tty:ttin; it returns after a stop that
// it caused has ended. Whether the reader is behind is asked again in the hold of the
// table lock that stops it: the `fg` that has put it in front since is then followed
// by its continue, which takes that lock, and nobody would continue it otherwise.
//   0            ask again: it was stopped and has been continued, or is in front.
//   -T_E_INTR    a handler has the note, or the thread is dying.
//   -T_E_IO      nothing would stop it from reading on. The note is ignored or
//                masked, or the group is orphaned: no note goes out. Or the Proc
//                reads its own notes: it has this one to read.
// Holds no lock on entry; may sleep.
int proc_job_read_behind(struct Thread *t, struct Spoor *sp);
#ifdef KERNEL_TESTS
// `resume` runs in a resume between the marks and the lift of the stop, under the table lock and
// the member's threads_lock. `behind` runs in proc_job_read_behind before it takes the table lock.
void proc_job_hooks_for_test(void (*resume)(struct Proc *m), void (*behind)(struct Thread *t));
#endif

// #15: proc_job_stop_self -- the SELF job-stop, the STOP disposition of
// SYS_NOTED(NDFLT). A Proc whose handler received tty:susp and then asked the
// kernel for the note's default action stops HERE, having already consumed the
// note at delivery.
//
// It is proc_job_stop_pgrp's uncaught arm narrowed to one Proc: the ORPHAN
// rule still applies (an orphaned group's stop is DISCARDED -- nobody could
// resume it, so applying it would hang the Proc forever), but the CATCHABILITY
// gate does NOT (it already ran, and answering it again would refuse the stop
// on the grounds that a handler exists -- the handler that just asked for it).
// Idempotent: an already-job-stopped Proc answers false and re-latches nothing.
//
// Returns true iff it stopped `m`. FALSE IS NOT AN ERROR -- it means the stop
// was correctly discarded (orphaned group, a cont since the post, or a dying
// Proc, which takes no stop) or already in effect, and the caller's syscall
// still succeeds. The stop takes EFFECT at the caller's own EL0-return tail
// (el0_return_stop_check), which runs AFTER el0_return_die_check, so a
// group-terminate racing this one dies rather than parking (DeathWinsOverStop);
// a caller at the start of a wait (notes_wait_mask_begin) parks in that wait.
// pty_stop.tla's StopJob is guarded ~gflag, and the set enforces it
// (proc_job_stop_one_locked).
//
// `stops` are the notes whose default this is, as a set of notes_stop_bit: all that the
// caller has taken. The stop is one, and carries the name of the first of them, in the
// order of the table of notes, that no cont has overtaken: tty:susp before tty:ttin.
//
// Lock-free callers only -- takes g_proc_table_lock itself.
bool proc_job_stop_self(struct Proc *m, u32 stops);

// The stop of a tty:susp or tty:ttin that lies in the queue, for a caller that may have let it out under a
// thread that sleeps: the disposition is the default again (notes_disposition_reread), a wait
// for notes took the fatal note that the stop was left for, or put the stop back
// (notes_wait_take, notes_wait_untake; specs/pty_stop_left.tla). The queued notes are taken
// and `m` stops, if a thread lets the class in and no fatal note beside it, and
// proc_job_stop_self's rules allow it. Else the note stays, for whoever lets it in. Returns
// true iff it stopped `m`; a caller past its tail's stop check goes back to it. Lock-free
// callers only.
bool proc_job_stop_queued(struct Proc *m);

// proc_job_cont_pgrp: the tty:cont fan-out -- SYS_TTY_CONT (the shell's
// `fg`/`bg`), the F8 pts-teardown resume, and the orphan rule's cont half.
// Under one g_proc_table_lock hold, every ALIVE member of `pgid` gets the
// tty:cont note POSTED (catchable-informational, best-effort -- the resume
// side effect is the kernel's, not a note disposition) and, iff job-stopped,
// its job_stop_req CLEARED + its debug_rendez-parked threads woken (the
// proc_debug_resume walk -- a member ALSO debugger-stopped re-parks on the
// still-set debug flag: the per-owner clear, pty_stop.tla ResumeJob vs
// BUGGY_DOUBLE_STOP) + cont_report_pending latched + the parent's
// child_waiters woken (the PTY-1e WAIT_CONTINUED edge). The resume is
// UNCONDITIONAL on catchability (POSIX: SIGCONT resumes whether or not
// caught; a handler observes the note after resuming). pgid 0 refused.
// Returns the count of ALIVE members visited.
int proc_job_cont_pgrp(u32 pgid);

// prowl-4: single-Proc job-control stop/cont -- the /proc/<pid>/ctl `suspend` /
// `resume` verb path (a monitor pausing an arbitrary process by pid; I-26-gated
// at the devproc write site, the same two-axis gate as `kill`). Caller holds
// g_proc_table_lock. UNCONDITIONAL (no tty:susp/tty:cont note, no catchability
// gate -- the Plan-9 `stop`, uncatchable like the /proc `kill`; stopping is
// strictly weaker than the killing the gate already authorizes). Reuse the
// PTY-1f per-member helpers: stop = proc_job_stop_one_locked + the one hoisted
// smp_resched_others IPI; cont = proc_job_resume_one_locked (its own wake walk).
// Idempotent. proc_job_stop_proc returns true iff `m` was freshly stopped.
// See kernel/proc.c.
bool proc_job_stop_proc(struct Proc *m);
void proc_job_cont_proc(struct Proc *m);

// 8a-1b-beta EL0-return-tail stop-check (specs/debug_stop.tla TailStep). Called
// at every return-to-EL0 AFTER el0_return_die_check and, on the sync tail, BEFORE
// the notes leg (DEBUG-FS-DESIGN 4.2), so death wins over a stop and a stop over
// a note; the notes leg calls it again to park for a stop it applied itself.
// Fast-paths out when NO stop is pending
// (neither owner -- PTY-1f: the check reads proc_stop_owned's debug|job
// disjunction, deliberately not the park predicate, so a group that dies
// after the die check still meets the park's death check); otherwise parks
// the calling Thread on its own debug_rendez (register-then-observe under
// wait_lock) until BOTH owners clear, re-checking group death (terminate
// here, never eret) on every wake.
// Returns to the tail only when the stop is cleared: a latched interrupt does
// not end the park, and the notes leg that follows takes it (the IRQ tail has
// none, so there it waits for the next checkpoint; DEBUG-FS-DESIGN 5g). 8a-1c: `ctx` is the vector-supplied EL0 trapframe pointer (== the current SP);
// recorded into the Thread so /proc/<pid>/regs reads the RIGHT saved frame (its
// kstack offset is not fixed -- see thread.h debug_trapframe).
struct exception_context;
void el0_return_stop_check(struct exception_context *ctx);

// A first entry's frame and the birth hold's park (DEBUG-FS-DESIGN 5f;
// thread-model C7). el0_birth_frame_init builds the initial EL0 frame of every
// first entry (userland_enter, userland_enter_held, thread_alloc_user): every
// field zero, then ELR = entry, SPSR = EL0t with DAIF clear, SP_EL0 = sp.
// el0_birth_park, called from userland_enter_held, is the birth tail's stop leg: it announces the arrival,
// then parks while the hold OR any stop owner holds, re-checking death on every
// wake. It returns only to proceed to the notes leg and the eret: group death
// ends the thread in the park, and a latched interrupt does not end it -- a held
// child stays held until it is released, or converted and resumed, and meets
// the note in the notes leg right after (DEBUG-FS-DESIGN 4.2, 5g).
void el0_birth_frame_init(struct exception_context *ctx, u64 entry, u64 sp);
void el0_birth_park(struct exception_context *ctx);

// Cross-module access to `g_proc_table_lock` (kept static in proc.c), for the
// callers that need the process tree: the cross-Proc fans, proc_group_terminate's
// contract, the tests. The thread list is NOT under it any more -- it is each
// Proc's threads_lock (ARCH 7.3.1, below). Exposed as an acquire/release pair
// rather than the raw spin_lock_t to keep the lock's storage private to proc.c.
//
// Lock-order discipline (per CLAUDE.md §28 + the existing exits/wait_pid
// commentary): proc_table_lock is at the "lineage" level — acquired
// BEFORE r->lock-via-wakeup but AFTER any leaf locks the caller already
// holds. Sound iff no path that holds a per-thread Rendez or a space's
// as->lock tries to acquire it.
//
// The helpers wrap spin_lock_irqsave / spin_unlock_irqrestore so the
// IRQ-state thread-through stays explicit at the call site (irq_state_t
// is the public spinlock primitive's typedef from <thylacine/spinlock.h>,
// already included above). They are the ONLY way the lock is taken or
// dropped, proc.c included: the release walks the hook lists the hold owed
// (proc_wake_or_owe), and so may take the lock again before it returns. A
// caller therefore never holds a lock ordered after this one across a
// release.
irq_state_t proc_table_lock_acquire(void);
void        proc_table_lock_release(irq_state_t s);

// Wake `o->list`'s hooks: when the calling thread holds g_proc_table_lock,
// owe the walk to the lock's release instead (specs/poll_owed.tla). The lock
// masks IRQs for as long as it is held and is what keeps the list's owner
// alive, so the release begins each owed walk under it -- a bookmark at the
// list's head, which proc_free waits out -- and finishes it unlocked.
void proc_wake_or_owe(struct poll_owed *o);

// p->threads_lock (thread-model C3, ARCH 7.3.1). Order: g_proc_table_lock ->
// threads_lock -> t->wait_lock. Never two threads_locks on one
// CPU: cross-Proc work holds g_proc_table_lock and takes each Proc's lock in
// turn. Under KERNEL_TESTS a per-CPU slot names the held lock -- a second
// acquire extincts, and ASSERT_TL_HELD(p) extincts unless this CPU holds p's.
irq_state_t proc_threads_lock(struct Proc *p);
void        proc_threads_unlock(struct Proc *p, irq_state_t s);
#ifdef KERNEL_TESTS
void        proc_threads_assert_held(const struct Proc *p, const char *who);
// The slot both checks read: the Proc whose lock this CPU holds, or NULL.
const struct Proc *proc_threads_held_here_for_test(void);
// Run fn(p) at the top of the calling thread's own proc_thread_admit calls.
void proc_thread_admit_test_set_hook(void (*fn)(struct Proc *));
#define ASSERT_TL_HELD(p) proc_threads_assert_held((p), __func__)
#else
#define ASSERT_TL_HELD(p) ((void)(p))
#endif

// P6-pouch-signals-impl (sub-chunk 13a) audit F4 close: cross-module
// access to the live-peer count for the kill-delivery defense-in-depth
// check + the SYS_POSTNOTE multi-thread gate. Counts peer Threads (NOT
// `self`) whose state is not THREAD_EXITING. PRECONDITION: caller holds
// p->threads_lock. `self` may be NULL to count all live Threads. The
// decisions read p->live_threads instead (ARCH 7.3.1); this walk is its
// KERNEL_TESTS cross-check.
int proc_count_live_peers_locked(struct Proc *p, struct Thread *self);

// The Proc's main thread: its oldest thread not exiting -- the debug surface's
// default thread and the caught-note pick's preference. NULL when every thread
// is exiting. PRECONDITION: caller holds p->threads_lock; `p` is not kproc.
struct Thread *proc_main_thread_locked(struct Proc *p);

// WAIT_WNOHANG — wait_pid_for flag: do not block; if no matching zombie
// is ready, return 0 immediately. Mirrors POSIX WNOHANG. Userspace passes
// this in the SYS_WAIT_PID flags arg (x1); the libt / libthyla-rs mirrors
// (WAIT_WNOHANG / T_WAIT_WNOHANG) MUST hold the same value.
#define WAIT_WNOHANG 1

// PTY-1e (PTY-DESIGN.md section 4): the job-control wait flags. Mirror
// POSIX WUNTRACED / WCONTINUED. A wait that passes either OPTS INTO the
// packed status encoding below (a plain wait keeps the raw exit status --
// full compatibility for every pre-PTY caller); a stop/continue REPORT
// returns the child's pid + packed status WITHOUT reaping (round-2 R2-F6:
// only an exit runs the unlink/proc_free teardown) and
// consumes the per-child latch exactly once. Job stops only -- a DEBUGGER
// stop (I-39) is never waitpid-visible; the debug surface has its own
// /proc wait file.
#define WAIT_UNTRACED  2
#define WAIT_CONTINUED 4

// gcpark-b: asks for the packed status encoding below with no stop or continue
// reports -- what Pouch's waitpid and the phenotype wait4 pass, so a child that
// died of a note reads as signalled. The libt / libthyla-rs mirrors (WAIT_PACKED
// / T_WAIT_PACKED) MUST hold the same value.
#define WAIT_PACKED    8

// wait_pid_for's caught-note result (ARCH 8.8.3), distinct from -1 so wait4
// can answer EINTR rather than ECHILD.
#define WAIT_PID_NOTEINTR (-2)

// The packed wait-status encoding (ABI; the Linux wait(2) layout so the
// Pouch boundary-line maps 1:1). In effect ONLY when the caller passed
// WAIT_UNTRACED, WAIT_CONTINUED and/or WAIT_PACKED:
//   exited:    (code & 0xff) << 8         (WAIT_IF_EXITED; WAIT_EXITSTATUS)
//   signalled: sig & 0x7f                 (WAIT_IF_SIGNALED; WAIT_TERMSIG --
//                                          gcpark-b: a death by note, the
//                                          signal Proc.term_sig recorded; no
//                                          core-dump bit, there are no cores)
//   stopped:   0x7f | (sig << 8)          (WAIT_STOPSIG: 20 for a job stop, 21 for
//                                          a read from the background; the Linux
//                                          values, so the boundary-line is the
//                                          identity)
//   continued: 0xffff
#define WAIT_STATUS_EXITED(code)  ((((code) & 0xff)) << 8)
#define WAIT_STATUS_SIGNALED(sig) ((sig) & 0x7f)
#define WAIT_STATUS_STOPPED_BY(sig) (0x7f | ((sig) << 8))
#define WAIT_STATUS_STOPPED       WAIT_STATUS_STOPPED_BY(20)
#define WAIT_STATUS_CONTINUED     0xffff
#define WAIT_IF_EXITED(st)        (((st) & 0x7f) == 0)
#define WAIT_EXITSTATUS(st)       (((st) >> 8) & 0xff)
#define WAIT_IF_SIGNALED(st)      (((st) & 0x7f) != 0 && ((st) & 0x7f) != 0x7f)
#define WAIT_TERMSIG(st)          ((st) & 0x7f)
#define WAIT_IF_STOPPED(st)       (((st) & 0xff) == 0x7f)
#define WAIT_STOPSIG(st)          (((st) >> 8) & 0xff)
#define WAIT_IF_CONTINUED(st)     ((st) == 0xffff)

// wait_pid_for — reap a ZOMBIE child (or, under the PTY-1e flags, REPORT a
// stopped/continued one), optionally filtered by pid/pgrp and/or
// non-blocking. The selection-and-blocking generalization underlying
// SYS_WAIT_PID and the wait_pid wrapper.
//
//   want_pid == -1     : any child (the original wait_pid semantics).
//   want_pid  >  0     : only the child with that pid.
//   want_pid == 0      : any child in the CALLER's process group (the
//                        caller's pgid read at each scan -- POSIX).
//   want_pid  < -1     : any child in process group -want_pid.
//   flags & WAIT_WNOHANG   : do not block (see WAIT_WNOHANG).
//   flags & WAIT_UNTRACED  : also report a child with a pending stop
//                            latch (packed WAIT_STATUS_STOPPED_BY).
//   flags & WAIT_CONTINUED : also report a pending continue latch
//                            (packed WAIT_STATUS_CONTINUED).
//
// Report precedence: an exit outranks a continue outranks a stop (a zombie
// frees resources; the order among reportables is otherwise unspecified by
// POSIX). A child leaving the waited pgrp mid-wait (setpgid) simply stops
// matching at the next authoritative re-scan; if no matching child
// remains, the wait answers -1 (the POSIX ECHILD shape).
//
// Returns:
//   > 0 : the child's pid. For a reap, *status_out holds the exit status
//         (raw, or WAIT_STATUS_EXITED(code) when a PTY-1e flag was
//         passed); for a report, the packed stop/continue status.
//   0   : WAIT_WNOHANG set and a matching child is alive with nothing to
//         report. 0 is never a valid child pid (it is kproc's; the id
//         space hands out PROC_ID_INIT and up), so it is an unambiguous
//         "not ready" sentinel.
//   -1  : no matching child (none at all, or none with want_pid), OR the
//         caller's Proc is group-terminating (#811 SLEEP_INTR).
//   WAIT_PID_NOTEINTR : a caught note ended the wait (ARCH 8.8.3); nothing
//         was reaped or reported. Only a Linux thread in a listed call
//         (wait4) can receive it; a native caller's wait stays death-only.
//
// CALLER NOTE (WAIT_WNOHANG progress): a WNOHANG poll loop MUST yield between
// calls — block on a notes fd (the kernel posts a `child_exit` note on every
// child exit), `torpor_wait`, or `sched` — never hot-busy-spin on the 0
// return. `while (wait_pid_for(pid, WAIT_WNOHANG, …) == 0) {}` with no yield
// can starve the very child it awaits on a constrained CPU set (EEVDF bounds
// it — it is not a deadlock — but it is still wrong). Job control composes
// WNOHANG with `poll()` on the shell's notes fd, not a hot loop.
//
// Picks the first matching zombie in the children list, unlinks it,
// copies exit_status, waits for its last thread to be freed (ARCH 7.3.2)
// and frees the Proc. Only the selection (pid filter) and the blocking
// decision (WNOHANG) differ from a plain wait.
int wait_pid_for(int want_pid, int flags, int *status_out);

// PTY-1a (PTY-DESIGN.md section 4): POSIX sessions + process groups. The
// SYS_SETSID/SETPGID/GETPGID/GETSID cores -- find + validate + mutate under
// one g_proc_table_lock hold. proc_setsid returns the new sid (> 0) or
// -T_E_ACCES (the caller leads its group, or another process is in the group
// that has the caller's number); proc_setpgid returns 0 /
// -T_E_SRCH / -T_E_ACCES / -T_E_INVAL per the POSIX contours (EPERM cases
// map to -T_E_ACCES -- the errno.h -1-alias rule); the reads return the id
// or -T_E_SRCH (pid 0 = the caller; ZOMBIEs answer reads -- waitpid(-pgid)
// matches zombies by pgid -- but reject the setpgid mutation).
int proc_setsid(struct Proc *p);
int proc_setpgid(struct Proc *self, int pid, int pgid);
int proc_getpgid(struct Proc *self, int pid);
int proc_getsid(struct Proc *self, int pid);

// PTY-1d: true iff `pgid` names a process group with at least one ALIVE
// member in session `sid` (one g_proc_table_lock walk). The tcsetpgrp
// membership gate -- POSIX requires the new foreground group to be an
// existing group in the caller's session (a dead-members-only group cannot
// receive signals, so ZOMBIEs do not count here, unlike the getpgid read).
bool proc_pgrp_in_session(u32 pgid, u32 sid);

#ifdef KERNEL_TESTS
// wait_pid — reap ANY zombie child, blocking. The pervasive case;
// equivalent to wait_pid_for(-1, 0, status_out). Plan 9 wait(2) shape.
// Most kernel callers (test harness rfork-then-reap) use this form.
int wait_pid(int *status_out);
#endif // KERNEL_TESTS

// Diagnostic.
u64 proc_total_created(void);
#ifdef KERNEL_TESTS
u64 proc_total_destroyed(void);
#endif // KERNEL_TESTS

// =============================================================================
// P4-C: Proc lookup for devproc.
// =============================================================================
//
// proc_find_by_pid: locate a Proc by its PID via DFS from kproc through
// the children/sibling tree. Returns the matching Proc * or NULL.
// Acquires + releases g_proc_table_lock internally.
//
// At v1.0 P4-C the returned pointer is stable only under the
// "no concurrent reap" assumption: the caller must not be racing a
// wait_pid that's about to free the target. This is safe in v1.0's
// kernel-internal callers (devproc reads under the kernel's
// non-preemptive context; the future syscall layer's /proc reads
// run in the calling thread's context, where the target Proc cannot
// be reaped without the calling thread participating).
//
// Phase 5+ adds proper Proc refcounting: proc_find_by_pid will return a
// proc_get'd reference, requiring proc_put to release.
struct Proc *proc_find_by_pid(int pid);

// proc_for_each: invoke callback(p, arg) for every Proc in the tree
// (pre-order DFS from kproc, without recursion: a walk costs the same stack
// however deep EL0 builds the tree). The callback returns 0 to continue,
// non-zero to stop early. Returns the last callback return value (0 if
// iteration completed). g_proc_table_lock held throughout — callbacks must
// not re-enter proc_find_by_pid / rfork / exits / wait_pid / proc_for_each.
int proc_for_each(int (*callback)(struct Proc *p, void *arg), void *arg);

// The calling-convention-free parent read (#150, the VIVARIUM getppid row).
// Takes g_proc_table_lock itself, so unlike the `parent` derefs in devproc.c and
// devctl.c -- which are correct only because proc_for_each already holds it --
// this one may be called from anywhere. 0 when the Proc has no parent (only
// kproc; an orphan reparents to init), which is also Linux's answer.
int proc_parent_pid(struct Proc *p);

// =============================================================================
// P5-hostowner-a: console attachment.
// =============================================================================
//
// PROC_FLAG_CONSOLE_ATTACHED marks a Proc spawned through joey's
// console-login chain — the local-console trust anchor for hostowner
// elevation (CORVUS-DESIGN.md §5.5). corvus's ADMIN_ELEVATE verb
// (P5-hostowner-b) grants CAP_HOSTOWNER only to a console-attached
// peer; specs/corvus.tla pins this as the HostownerRequiresConsole
// invariant.

// proc_mark_console_attached — stamp PROC_FLAG_CONSOLE_ATTACHED on `p`.
// Idempotent; maps to specs/corvus.tla's MarkConsoleAttached action.
// Callers: joey (the console-login chain root) marks itself at boot; the
// A-4c-2 SAK re-grant marks corvus (the trusted login authority). The bit
// is NEVER conferred by rfork — every console-attached Proc is the result
// of an explicit call here. The OR is atomic (__atomic_or_fetch): A-4c-2
// makes the bit multi-writer (the SAK runs on the console_mgr kthread, a
// DIFFERENT thread than the owner), so the v1.0 single-writer proc_flags
// convention no longer holds for this one bit. Extincts on a NULL/corrupt/
// non-ALIVE Proc.
void proc_mark_console_attached(struct Proc *p);

#ifdef KERNEL_TESTS
// proc_revoke_console_attached — clear PROC_FLAG_CONSOLE_ATTACHED on `p`
// (the unset side the A-4c-2 SAK + the A-5a proc_console_relinquish both use). The
// AND is atomic (multi-writer bit; see proc_mark_console_attached). A
// no-op on a NULL/corrupt Proc (fail-closed). Owner-lifetime is the
// caller's responsibility — proc_console_sak calls this under
// g_proc_table_lock with the owner pinned.
void proc_revoke_console_attached(struct Proc *p);
#endif // KERNEL_TESTS

// proc_is_console_attached — true iff `p` carries
// PROC_FLAG_CONSOLE_ATTACHED. Returns false for a NULL `p`. The read is an
// atomic load (the bit is multi-writer post-A-4c-2).
bool proc_is_console_attached(const struct Proc *p);

// proc_is_console_owner — true iff `p` is the current console owner (the Ctrl-C
// target = the session shell, SPAWN_PERM_CONSOLE_OWNER). Compares the owner
// pointer under g_proc_table_lock WITHOUT dereferencing it (no UAF). RW-11
// SA-1b: gates the devcons_read INTERACTIVE promotion to the trusted console
// session. Fail-closed on NULL.
bool proc_is_console_owner(const struct Proc *p);

// C2-k1b F2: may `p`'s session flip the global console line discipline (a
// phenotype TCSETS)? True iff p's session currently owns the console -- the
// foreground session (owner shell + its spawned apps), refused for background/
// other-session/post-SAK callers. console_session_match is the PURE gate logic
// (owner_sid, caller_sid), split out for unit testing; owner_sid==0 = no owner.
#ifdef KERNEL_TESTS
bool console_session_match(u32 owner_sid, u32 caller_sid);
#endif // KERNEL_TESTS
bool proc_console_owner_in_session(const struct Proc *p);

// A-4c-1: the kernel console owner (the trusted-path anchor for /dev/cons).
//
// proc_set_console_owner — record `p` as the current console owner = the
// `interrupt`/Ctrl-C target (joey at boot; login's session shell via
// SPAWN_PERM_CONSOLE_OWNER). DISTINCT from the console-ATTACH (the elevation
// authority): RW-7 R2-F1 -- the SAK clears the owner to NULL and grants the
// ATTACH only; it does NOT make corvus the owner. Takes g_proc_table_lock. Pass
// NULL to clear. proc_become_zombie_locked also clears it when the owner dies,
// so the pointer never dangles.
void proc_set_console_owner(struct Proc *p);

// proc_console_post_interrupt — post the `interrupt` note (Ctrl-C) to the
// current console owner. Called from the console_mgr kthread (process context).
// No-op when there is no live owner. Takes g_proc_table_lock.
void proc_console_post_interrupt(void);

// #55 (ARCH 23.5.3): post tty:winch to the console OWNER's process group --
// the console winsize changed. The pgrp, not the owner Proc: userspace cannot
// post tty:* (the PTY-1b F4 gate), so owner-only would strand every child; the
// pgrp is the minimal correct set (children share ut's rfork-inherited pgid --
// the console has no job control / ct model at v1.0; the fg refinement is the
// recorded seam). ONE g_proc_table_lock hold covers the owner resolve + the
// membership fan (the notes_post_pgrp discipline); pgid 0 (the boot group) is
// refused, so a bringup-era winch posts nothing. Called from process context
// (a consctl write), AFTER g_cons.lock drops.
void proc_console_post_winch(void);

// proc_console_relinquish — `p` drops its OWN console-attach bit and, if it is
// the current g_console_owner, clears the owner pointer. A-5a / I-27: joey (the
// boot console anchor) calls this (via SYS_CONSOLE_RELINQUISH on itself) at the
// bringup->session boundary so that during a user session corvus is the SOLE
// console-attached Proc -- otherwise a post-SAK state is {joey,corvus} both
// attached. Takes g_proc_table_lock (the owner-pointer clear); the attach-bit
// clear is the atomic proc_revoke_console_attached. owner->NULL pre-SAK means
// Ctrl-C is dropped (no foreground consumer at v1.0); the SAK re-grants corvus
// regardless. The SYS_CONSOLE_RELINQUISH handler only ever passes the caller's
// own Proc (self-only -- it cannot revoke another Proc).
void proc_console_relinquish(struct Proc *p);

// proc_set_console_trusted — record `p` as the trusted login authority (corvus):
// the target the A-4c-2 SAK re-grants the console to. Takes g_proc_table_lock.
// Set when joey establishes corvus (SPAWN_PERM_CONSOLE_TRUSTED). Pass NULL to
// clear; proc_become_zombie_locked also clears it on the trusted Proc's death so
// the pointer never dangles (a then-fired SAK falls back to revoke-only). IM-1:
// a CHANGE of authority disarms the episode consumer (the ARM is a property of
// the identity) and ends an episode the old one left open, fail-safe.
void proc_set_console_trusted(struct Proc *p);

// proc_set_console_renderer — claim `p` as the bound console RENDERER (G-4,
// the R2-F6 third console role: the Aurora drain/feed holder). Single-holder:
// under g_proc_table_lock, succeeds (0) only when no live renderer is
// recorded, stamping PROC_FLAG_CONSOLE_RENDERER + g_console_renderer = p;
// returns -1 when a renderer already holds the role (the loser proceeds
// WITHOUT the flag, and the /dev/consdrain//dev/consfeed open gate then
// refuses it -- fail-closed, never a torn double-claim). Called from
// apply_spawn_perms (the child spawn thunk); the parent-side
// spawn_perm_grant_check already refuses the grant when a holder exists, so
// this CAS is the race-closer for two concurrent grants, not the common
// path. proc_become_zombie_locked clears the holder on its death (every
// death path), after which a fresh grant may claim.
int proc_set_console_renderer(struct Proc *p);

// proc_is_console_renderer — true iff `p` carries PROC_FLAG_CONSOLE_RENDERER
// AND is the current g_console_renderer (the live single holder). The
// /dev/consdrain + /dev/consfeed gate (devdev) and the cons drain/feed I/O
// re-gates call this. Never dereferences a stale pointer (compare-only under
// g_proc_table_lock). Fail-closed on NULL.
bool proc_is_console_renderer(const struct Proc *p);

// proc_console_renderer_held — true iff some Proc holds the role. The spawn
// grant gate's single-holder pre-check; the claim under lock in
// proc_set_console_renderer is what decides a race.
bool proc_console_renderer_held(void);

#ifdef KERNEL_TESTS
// proc_test_console_renderer — test-only: read g_console_renderer.
struct Proc *proc_test_console_renderer(void);

// proc_test_clear_console_renderer — test-only: release the role + flag.
void proc_test_clear_console_renderer(void);
#endif // KERNEL_TESTS

// proc_console_sak — the A-4c-2 SAK transition (I-27 trusted-path handoff). Run
// from the console_mgr kthread on a recognized serial BREAK. Under
// g_proc_table_lock (RW-7 R2-F1/F2 as-built): revoke the console-ATTACH bit from
// the current owner (NO `interrupt` -- LS-5 made it a terminate note, so the
// old courtesy post would KILL a non-self-managing owner), then grant the ATTACH
// to the trusted login authority and clear the OWNER to NULL. owner and attach
// are distinct roles: corvus is the elevation authority, NEVER the Ctrl-C target
// (the owner is re-established when login spawns the session shell). FAIL-SAFE:
// with no trusted Proc alive, no attach is granted -- no Proc can redeem
// CAP_HOSTOWNER / a clearance until a trusted login claims the console.
// The handoff is idempotent once the trusted Proc is the sole attach holder
// with no owner (a BREAK flood re-grants nothing).
//
// IM-1 (IMPERIUM-DESIGN.md 11.3): the SAK is ALSO the trusted EPISODE's
// trigger. Returns true iff an episode must BEGIN -- the trusted Proc is alive,
// ARMED as an episode consumer (SYS_CONSOLE_EPISODE_ARM) and no episode is
// open; the `sak` note is posted to it here, under the same lock hold, and the
// caller (console_mgr) runs cons_episode_begin next. The unseated owner is
// remembered so the episode's END can hand the Ctrl-C target back. Emits one
// `cons: SAK (<decision>)` diagnostic line per SAK -- the harness's witness.
bool proc_console_sak(void);

// proc_console_episode — the SYS_CONSOLE_EPISODE op core (IM-1). Gated on `p`
// being the trusted login authority (the identity, not the attach bit: the
// SAK attached it, and a relinquish ends the episode itself). ARM marks p an
// episode consumer (sticky, idempotent); END ends the open episode and hands
// the pre-SAK owner back into an empty owner slot. One g_proc_table_lock hold
// covers gate + act, so the ZOMBIE chokepoint cannot interleave. 0 / -1.
int proc_console_episode(struct Proc *p, u32 op);

#ifdef KERNEL_TESTS
// Test-only readers: the saved pre-SAK owner / the trusted pointer.
struct Proc *proc_test_console_owner_pre_sak(void);
struct Proc *proc_test_console_trusted(void);
#endif // KERNEL_TESTS

// =============================================================================
// P5-corvus-srv: per-Proc identity tag.
// =============================================================================
//
// `stripes` (see the struct field) is the kernel's unforgeable per-Proc
// identity, set fresh at proc_alloc. proc_stripes is the read API
// SYS_SRV_PEER (P5-corvus-srv-impl-a3) uses to stamp a /srv connection's
// peer identity; specs/corvus.tla pins it as ConnRecord.peer.

// proc_stripes — return `p`'s `stripes` tag. Fail-closed: a NULL or
// corrupted Proc reads as 0 — the reserved sentinel that authorizes
// nothing (never a stale or fabricated tag).
u64 proc_stripes(const struct Proc *p);

// A-1a: the peer snapshot feeding SYS_SRV_PEER's srv_peer_info.
// One walk under g_proc_table_lock snapshots caps + principal_id +
// primary_gid for the ALIVE Proc carrying `stripes`. Fail-closed:
// `stripes == 0` or no ALIVE match -> returns false, out-params untouched.
// Any out-param may be NULL (the caller takes only what it needs). Only
// VALUES escape — never the Proc pointer — so a peer reaped after the scan
// is not a UAF. cfg-3: `renderer_out` reports whether the matched Proc
// holds the LIVE console-RENDERER role (the G-4 single-holder — the same
// lock the claim/release/compare discipline uses covers the walk), feeding
// the SRV_PEER_FLAG_CONSOLE_RENDERER stamp; fail-closed false on no match.
// VIVARIUM V-4a-0b: `pid_out` reports the matched Proc's pid, feeding
// srv_peer_info.pid. It rides the SAME alive-gated walk as caps + identity, so
// a dead/reaped peer fail-closes to 0 -- never a stale pid a server could
// resolve against a REUSED table entry. N-3a-3 (NOCTURNE.md 6.8):
// `console_owner_out` reports whether the matched Proc's session OWNS the
// console (proc_console_owner_in_session, computed under the same lock),
// feeding the SRV_PEER_FLAG_CONSOLE_OWNER stamp; fail-closed false on no match.
bool proc_peer_snapshot_by_stripes(u64 stripes, caps_t *caps_out,
                                   u32 *principal_out, u32 *primary_gid_out,
                                   bool *renderer_out, int *pid_out,
                                   bool *console_owner_out);

// proc_find_by_stripes_locked — the ALIVE Proc that carries `stripes`, or NULL (0 is
// nobody's). The caller holds g_proc_table_lock, and uses the answer under it only.
struct Proc *proc_find_by_stripes_locked(u64 stripes);

// proc_child_snapshot_by_stripes — the same facts, of a living direct child of the
// ALIVE Proc that carries `parent_stripes`, named by the child's pid (corvus's grant to
// a process that cannot ask for itself, CORVUS-DESIGN.md 5.7). The parent, the child and
// every field are read in one walk under g_proc_table_lock, and only values leave it.
// False, with *out untouched: no such parent, no child of that pid in the parent's own
// list, or one that is not ALIVE.
struct proc_child_facts {
    u64    stripes;            // the child's own tag, never the parent's
    caps_t caps;
    u32    principal_id;
    u32    primary_gid;
    bool   renderer;
    bool   console_owner;
    bool   console_attached;
};
bool proc_child_snapshot_by_stripes(u64 parent_stripes, int child_pid,
                                    struct proc_child_facts *out);

// =============================================================================
// A-1a: identity mutation (the single audited write site).
// =============================================================================
//
// proc_apply_identity — overwrite `p`'s durable identity with the given
// principal_id / primary_gid / supplementary gids. The ONLY function that
// mutates a Proc's identity after proc_init/rfork (which set it via
// stamp/inherit). proc_spawn_identity below is its one caller, in the spawn
// thunk BEFORE userland_enter, only after the parent verified CAP_SET_IDENTITY + value bounds. Copies the
// first `supp_gid_count` gids and zeroes the tail so no stale inherited
// gid survives past the count. Extincts on a kernel-internal contract
// violation (the caller should already have gated these): a NULL/corrupted
// Proc; supp_gid_count > PROC_SUPP_GIDS_MAX; or a principal_id/primary_gid
// that is the INVALID or SYSTEM sentinel (never legitimate to STAMP -- the
// boot chain sets SYSTEM directly in proc_init, and the spawn gate
// pre-validates real ids / NONE). Supplementary-gid VALUES are the caller's
// (the spawn gate's) responsibility -- this site bounds the count only.
// Confers NO caps (I-22).
#ifdef KERNEL_TESTS
void proc_apply_identity(struct Proc *p, u32 principal_id, u32 primary_gid,
                         const u32 *supp_gids, u8 supp_gid_count);
#endif

// proc_spawn_identity -- proc_apply_identity for a child that is being spawned, called by the
// thunk after the child's perms are stamped. False, and nothing stamped, once the machine is
// closing: no program starts as a user then, and the caller ends the child.
bool proc_spawn_identity(struct Proc *p, u32 principal_id, u32 primary_gid,
                         const u32 *supp_gids, u8 supp_gid_count);

// Set seal bits (PROC_FLAG_NODUMP and/or PROC_FLAG_NOTRACE; zero bits, or any other
// bit, extincts) under g_proc_table_lock, the lock every /proc reader holds -- so a
// read of `p` happens wholly before the seal or wholly after it. The ONLY writer of
// the two bits, and not a general proc_flags writer. It TAKES the lock, so it must
// not be called with g_proc_table_lock held (a /proc walk callback, the seat bind);
// a path that already holds it needs its own reviewed locked stamp. One-way.
void proc_seal(struct Proc *p, u32 bits);

// =============================================================================
// The image join: every guard on a Proc's IMAGE is evaluated over the whole set
// of Procs that map it.
// =============================================================================
//
// THE DEFECT THIS EXISTS FOR. The capability-cover rule (I-39), both seal bits
// and the debug taint are per-PROC facts, but the thing they guard -- the image:
// the memory, and the layout of it -- lives in the AddrSpace, which
// rfork(RFPROC|RFMEM) SHARES between Procs. An elevated parent's vfork child is
// born with the elevation-only caps carved away (the I-2 strip), so it is a
// LOWER-authority Proc holding the SAME bytes: a peer that merely matches the
// child covers it, attaches, and writes the parent's live image -- which the
// parent then returns into out of vfork_await_release. The seals fail the same
// way round: NOTRACE taken by the parent does not refuse an attach to the
// unsealed child, and NODUMP on the parent does not refuse reading the child's
// mem or maps. Neither needs a redeem; both are ordinary EL0 reach.
// musl's posix_spawn is exactly this shape (CLONE_VM|CLONE_VFORK).
//
// So authority and seals are asked of the JOIN over every live mapper, and the
// two facts that make that sound are both re-read per operation under
// g_proc_table_lock: `->as` is swapped by exec only under that lock
// (proc_exec_replace), and every debug gate already runs inside a proc walk
// holding it. The join is therefore exact at the instant of the access, which is
// what makes it immune to a fork racing alongside -- a child published after the
// check cannot widen what the check admitted, because its caps are bounded by
// the parent the check already weighed. Bounded twice: by the parent's caps as
// its image was cloned and at the carve (audit round 37 P1-1), so a child whose
// image is older than the parent's last unmap never holds what the parent
// gained after it.
struct ProcImageJoin {
    // The union over every OTHER Proc in the table mapping this address space.
    // Plus the space's record of every holder that has LEFT it (caps_ever,
    // guards_ever): what a holder held stays in the bytes after it is gone. For
    // a Proc that has left its own image to die, what that image answered then.
    caps_t caps;
    u32    flags;
    // Whether another Proc could still USE this image: whether it has another
    // owner. A holder drops its count in the hold that takes it out of the
    // walk, at its exec and at its exit, so no dead Proc is one.
    // Also true while p's space is in a share family and maps shared anonymous
    // memory (votes 120 + 122; ever shared, while mapping).
    bool   shared;
};

// Fill `out` with the join over `p`'s address space, EXCLUDING `p` itself (the
// caller already holds p's own caps and flags and weighs them its own way),
// plus its space's share family record while the space maps shared anonymous
// memory (votes 120 + 122; DEBUG-FS-DESIGN 3.4), read in O(1).
// Caller holds g_proc_table_lock, and no address space's lock.
void proc_image_join_locked(const struct Proc *p, struct ProcImageJoin *out);

// A fork's publication (rfork_internal's hold): link the parent's space to the
// share family the clone gave the child's (moving the child onto the parent's
// family if a rival fork gave the parent one first), and OR into it the
// parent's whole join, the parent's own word and the child's. A no-op unless
// the child's space is in a family. Returns the record the child no longer
// needs, or NULL: the caller puts it AFTER releasing the lock. Caller holds
// g_proc_table_lock, and no address space's lock.
struct ShareFamily *proc_image_share_fork_locked(struct Proc *parent, struct Proc *child);

// The fork's caps carve: the child's caps, the parent's legate scope (0 for
// none) and the elevation-only set its scope lets cross.
struct proc_fork_carve {
    caps_t caps;
    caps_t flow;
    u32    scope;
};
#ifdef KERNEL_TESTS
// `caps_at_clone` is the parent's caps read before its image was cloned.
struct proc_fork_carve proc_fork_carve(const struct Proc *parent, caps_t caps_at_clone,
                                       caps_t caps_mask);
#endif

// Stamp PROC_FLAG_DEBUG_TAINTED across the image. Caller holds g_proc_table_lock.
void proc_mark_debug_tainted_locked(struct Proc *p);

// Is `p` tainted -- its own word, or its IMAGE beyond its word: the space's
// record of departed holders and of tainted shared memory it unmapped, and its
// share family's record while it maps shared anonymous memory (votes 120 +
// 122). Every reader of the taint asks this, not the word alone.
// Caller holds g_proc_table_lock, and no address space's lock.
bool proc_image_tainted_locked(const struct Proc *p);

// May `p` gain authority right now? False if its image is tainted (anywhere in
// the join) or still SHARED -- not because caps spread to other mappers (they do
// not), but because a mapper can drive this Proc's memory and so wield the new
// authority indirectly. Caller holds g_proc_table_lock.
bool proc_elevation_allowed_locked(const struct Proc *p);

// proc_become_legate for a caller that ALREADY holds g_proc_table_lock: the
// clearance redeem, whose pending grant that lock guards too.
int proc_become_legate_locked(struct Proc *p, u64 caps_to_or, u32 session_id,
                              u64 valid_until, u32 legate_flags);

#ifdef KERNEL_TESTS
// =============================================================================
// A-4a: the legate stamp (the single audited legate-creation write site).
// =============================================================================
//
// proc_become_legate — the legate stamp (IDENTITY-DESIGN.md §9.8, I-25; since
// IM-2 also IMPERIUM-DESIGN.md 11.4 / specs/imperium.tla RedeemFresh +
// RedeemFurther). The ONLY function that creates or extends a legate; called
// from the `cap` device clearance redeem (devcap.c::cap_redeem_grant_for_writer)
// after it validated the pending grant, UNDER g_proc_table_lock, which is what
// serializes two redeems by peer threads of one Proc (without it both could
// read scope 0 and mint two roots, the second overwriting the first's flowing
// set). Two arms, decided on p->legate_scope_id:
//   FRESH (scope 0): a FRESH kernel-allocated legate_scope_id -- NEVER caller-
//     supplied, since it is the teardown-walk match key and a collision would
//     tear down the wrong subtree -- plus the corvus-supplied session_id, the
//     computed valid_until, legate_caps = `caps_to_or` (the set that flows) and
//     legate_flags; PROC_FLAG_LEGATE_ROOT set. The block is written before the
//     scope_id RELEASE store so an ACQUIRE reader of scope_id sees it whole.
//   FURTHER (scope set): ONE scope per Proc, set once (G6; retires A-4a F2's
//     re-tag). ORs `caps_to_or` into p->caps and keeps the tag, the root status,
//     legate_caps and legate_flags; legate_valid_until becomes the EARLIER
//     nonzero deadline. A PROPAGATING further redeem is REFUSED (-1) --
//     propagating never nests; abdicate first.
// `caps_to_or` (already narrowed by the redeem's self_restriction to a subset
// of the grant) is OR'd with __ATOMIC_ACQ_REL (multi-thread Procs exist since
// P6; a sibling thread may read p->caps in a concurrent syscall cap-check).
// Durable principal_id is UNCHANGED (scripture §3.1: the legate is the same
// human, more authority). Returns 0, or -1 on the refusal / an invalid flag
// (the caller has not consumed the grant yet, so a refusal loses nothing).
// Extincts on a NULL / corrupted Proc (a kernel-internal contract violation).
int proc_become_legate(struct Proc *p, u64 caps_to_or, u32 session_id,
                       u64 valid_until, u32 legate_flags);

// proc_legate_teardown_if_root — if `p` is a legate ROOT, group-terminate every
// OTHER Proc in its legate_scope_id (I-25). Called from proc_become_zombie_locked
// (the shared ZOMBIE chokepoint) so the sweep fires on EVERY root death path
// (clean exit AND kill / group-terminate; A-4a audit F1). A non-root Proc is a
// no-op. PRECONDITION: caller holds g_proc_table_lock (uses the LOCKED walk).
void proc_legate_teardown_if_root(struct Proc *p);
#endif // KERNEL_TESTS

// =============================================================================
// P5-corvus-srv-impl-a2: the /srv service-registry post-gate.
// =============================================================================
//
// PROC_FLAG_MAY_POST_SERVICE gates SYS_POST_SERVICE: only a Proc carrying
// it may register a name in the /srv service registry. joey stamps it on
// the corvus Proc it spawns (CORVUS-DESIGN.md §6.1); specs/corvus.tla
// pins this as MarkMayPost gating PostService.

// proc_mark_may_post_service — stamp PROC_FLAG_MAY_POST_SERVICE on `p`.
// One-way: idempotent, never cleared, never conferred by rfork. v1.0
// caller: joey, on the /sbin/corvus Proc it spawns (wired at
// P5-corvus-srv-impl-b, when corvus posts /srv/corvus for real).
// Extincts on a NULL / corrupted / non-ALIVE Proc.
void proc_mark_may_post_service(struct Proc *p);

// proc_may_post_service — true iff `p` carries PROC_FLAG_MAY_POST_SERVICE.
// Returns false for a NULL / corrupted `p` (fail-closed).
bool proc_may_post_service(const struct Proc *p);

// CL-5 (docs/LLVM-DESIGN.md section 7): the page-budget RAISE authority --
// PROC_FLAG_MAY_RAISE_PAGE_BUDGET, stamped from SPAWN_PERM_MAY_RAISE_PAGE_BUDGET.
// A holder may spawn a child whose page_budget exceeds its own (bounded by
// proc_page_budget_hard_max()). LOWERING never needs this. Fail-closed on
// NULL/corrupt.
void proc_mark_may_raise_page_budget(struct Proc *p);
bool proc_may_raise_page_budget(const struct Proc *p);
// The thread budget's raise authority (thread-model C6): the same rules,
// PROC_FLAG_MAY_RAISE_THREAD_BUDGET from SPAWN_PERM_MAY_RAISE_THREAD_BUDGET.
void proc_mark_may_raise_thread_budget(struct Proc *p);
bool proc_may_raise_thread_budget(const struct Proc *p);

// arm-6 (IDENTITY-DESIGN §9.9.1): stamp PROC_FLAG_SESSION_HANGUP, from
// SPAWN_PERM_SESSION_HANGUP in the spawn thunk (after proc_setsid makes the
// child a session leader). One-way, idempotent, never propagated by rfork.
// Fail-loud on NULL/corrupt/non-ALIVE (a trust-conferring stamp on a live
// child, like proc_mark_may_post_service). False, and nothing stamped, once the
// machine is closing: the caller's child then leads no session and must not run.
bool proc_arm_session_hangup(struct Proc *p);

// The end of the machine, as the sessions see it (docs/POWER-DESIGN.md).
enum sessions_end {
    SESSIONS_OPEN = 0,
    SESSIONS_END_OFF,
    SESSIONS_END_REBOOT,
};

// proc_sessions_close -- from here no program starts as a user, and every login
// session ends, with every other process of a user's but the servers of the users'
// homes. The first caller's `end` stands; a later call ends what is there still,
// and forces the last close of a program that waits in it.
void proc_sessions_close(enum sessions_end end);
enum sessions_end proc_sessions_end(void);

// The logins that have a child, the servers of homes whose login has died, and the
// programs that have been ended and are still alive. A login has a child from the moment
// it starts the home's server until it has unmounted the home and reaped it. A program
// is alive until its last file is closed or left to the kernel's closer. Walks the
// process table.
u32 proc_sessions_left(void);
// Does p go on when the sessions are ended?
bool proc_outlives_sessions(const struct Proc *p);

#ifdef KERNEL_TESTS
void proc_sessions_reopen_for_test(void);
#endif

// proc_spawn_budget_resolve -- the single authority decision for a spawn's
// requested page_budget. `req` is the caller's ABI field: 0 means "inherit"
// (every pre-CL-5 caller zero-fills the struct, so this is the compatible
// default). Returns the child's budget, or 0 if the request must be REFUSED.
//
// Rules: inherit on 0; refuse anything over proc_page_budget_hard_max() (the
// user pool: no authority can demand more than the machine has); allow any value
// at-or-below the parent's own budget with no authority (monotonic reduction --
// the I-2 shape); require PROC_FLAG_MAY_RAISE_PAGE_BUDGET to exceed it.
u32 proc_spawn_budget_resolve(const struct Proc *parent, u32 req);

// proc_spawn_thread_budget_resolve -- the same decision for the thread budget
// (SPAWN_EXT_THREADS; 0 = no tail, inherit): over proc_thread_budget_hard_max()
// refused, at-or-below the parent's own allowed, above it only with
// PROC_FLAG_MAY_RAISE_THREAD_BUDGET. Returns the child's budget, or 0 to refuse.
u32 proc_spawn_thread_budget_resolve(const struct Proc *parent, u32 req);

// =============================================================================
// LS-5: the self-managing-notes mark (P2 default disposition, ARCH 8.8.2).
// =============================================================================
//
// PROC_FLAG_SELF_MANAGING_NOTES marks a Proc that opened its notes fd
// (SYS_NOTE_OPEN). The uncaught-`interrupt` default-terminate
// (notes_deliver_at_el0_return) exempts such a Proc -- it consumes its own
// notes via the fd-read path -- and terminates only a NON-self-managing Proc
// that registered no async handler. The shell qualifies; a dumb coreutil does
// not. Strictly distinct from the console-OWNER / console-ATTACH marks (this
// is "I read my own notes", not "I receive Ctrl-C" or "I am the SAK anchor").

// proc_mark_self_managing_notes — stamp PROC_FLAG_SELF_MANAGING_NOTES on `p`.
// Idempotent; never propagated by rfork; CLEARED at every exec (Design D audit
// F1: the mark is the image's -- proc_exec_drop_image_state). v1.0 caller:
// sys_note_open_handler, on the Proc that opened its notes fd. Atomic OR (the
// proc_flags word is multi-writer post-A-4c-2). Extincts on a NULL / corrupted
// / non-ALIVE Proc (mirrors proc_mark_may_post_service -- a Proc running
// SYS_NOTE_OPEN is always ALIVE).
void proc_mark_self_managing_notes(struct Proc *p);

// proc_is_self_managing_notes — true iff `p` carries
// PROC_FLAG_SELF_MANAGING_NOTES. Fail-closed: a NULL / corrupted `p` reads as
// NOT self-managing -- the SAFE default (an unverifiable Proc does not dodge
// the interrupt default-terminate). Atomic load (multi-writer word).
bool proc_is_self_managing_notes(const struct Proc *p);

// =============================================================================
// LS-5c: the terminate-disposition interrupt wake (P3-terminate, ARCH 8.8.2).
// =============================================================================

// proc_intr_terminate_pending — true iff `p` carries
// PROC_FLAG_INTR_TERMINATE_PENDING (see the flag's comment for the latch
// contract). Fail-closed on a NULL / corrupted `p`. Acquire load: pairs with
// the release set in notes_post's arm so a lock-free reader (the #811 sleep
// predicate via thread_die_pending) observes a fully-published latch.
bool proc_intr_terminate_pending(const struct Proc *p);

// proc_interrupt_terminate_wake — wake every Thread of `p` blocked in a
// rendez sleep so it unwinds (*_INTR) to its EL0-return tail, where the
// LS-5b uncaught-interrupt default-terminate fires. Internally gated on
// proc_intr_terminate_pending (a no-op unless a latch is armed, by this post or
// by an earlier one not yet delivered), so interrupt-posting sites call it
// unconditionally after the post. A thread in a stop park (blocked on its own
// debug_rendez) is skipped: the park is death-only and could only absorb the
// wake (DEBUG-FS-DESIGN 5g).
//
// Takes p->threads_lock for the walk (ARCH 7.3.1); the CALLER pins p -- holds
// g_proc_table_lock, or is a thread of p -- and holds no threads_lock.
// The body is the #811 universal death-wake template: per-peer wait_lock ->
// rendez_blocked_on -> wakeup, lock order threads_lock -> wait_lock ->
// (wakeup: r->lock). Deliberately NO
// smp_resched_others (the IRQ-from-EL0
// tail evaluates only group_exit_msg, so an IPI cannot accelerate a RUNNING
// thread's interrupt-death -- it reaches its next sync-from-EL0 tail
// regardless; the never-syscalling spinner gap is tracked as task #964).
void proc_interrupt_terminate_wake(struct Proc *p);

// item 11 (ARCH §8.8.3): the CAUGHT-note sibling of the two functions above.
//
// proc_caught_note_pending — true iff `p` carries any armed bit in the
// caught latch, CAUGHT_LATCH_MASK of note_caught (a caught, deliverable note of some
// family is queued). Fail-closed on NULL/corrupt. Acquire load, pairing with
// the release arm in notes_post so the lock-free reader
// (thread_caught_note_deliverable at every sleep site) sees a published latch.
bool proc_caught_note_pending(const struct Proc *p);

// proc_caught_note_wake — choose which Thread of `p` takes a queued caught note
// and make it take it soon: proc_caught_note_walk(p, NULL), with the current
// thread as the poster when it is one of p's. The non-death twin of
// proc_interrupt_terminate_wake, on its lock contract (takes p->threads_lock;
// per-peer wait_lock -> rendez_blocked_on -> wakeup),
// internally gated on proc_caught_note_pending so a caller invokes it
// unconditionally after posting. EVERY site that posts a catchable note to a
// Proc under g_proc_table_lock calls it (ARCH 8.8.3: the wake runs on every
// caught commit) -- the interrupt/tty fans beside proc_interrupt_terminate_wake
// (exactly one of the two is a no-op per post; both skip a stop park), and the
// posts that have no
// terminate twin: child_exit (proc_exit_notify_parent_locked), a caught
// tty:susp, tty:cont. Two posters run outside the lock: postnote_self (a Proc
// noting itself), which wakes after the post with no lock held, and
// notes_post_pipe, which needs no wake -- it posts to the writer's own Proc from
// inside the write, which delivers at that thread's EL0-return tail, as Linux
// sends SIGPIPE to the writing thread alone.
void proc_caught_note_wake(struct Proc *p);

// proc_note_thread -- post `name` at the one thread `tid` of `p` (ARCH 7.6.4). 0,
// -T_E_SRCH (no such thread), -T_E_INVAL (a name no program may aim at a thread).
int proc_note_thread(struct Proc *p, int tid, const char *name, struct Proc *sender);

// proc_note_direct_rouse -- every thread of `p` but the caller with a direct note
// pending reads its word again: a disposition just became terminate (ARCH 7.6.4).
void proc_note_direct_rouse(struct Proc *p);

// proc_caught_note_walk — ARCH 8.8.3 "Which thread takes a caught note". For
// each caught family with a note queued: wake a holder (a claim or a
// designation) blocked in an unwinding wait, and if no thread holds the family,
// pick one, never `skip`: the posting thread, main, any thread not blocked,
// main blocked in an unwinding wait, any thread blocked in one. A
// Linux-phenotype walk designates the pick (claims the family on its behalf,
// re-checked under its wait_lock) and wakes it if it is blocked; a native walk
// only kicks it. A pick running on another CPU is kicked (sched_kick_thread).
// specs/caught_target.tla. proc_caught_note_walk takes p->threads_lock (the
// caller pins p and holds no threads_lock); the _locked form runs inside the
// caller's hold -- the EXITING commit's, so no walk designates the exiter.
void proc_caught_note_walk(struct Proc *p, struct Thread *skip);
void proc_caught_note_walk_locked(struct Proc *p, struct Thread *skip);

#ifdef KERNEL_TESTS
// The parent's side of p's exit: wake the parent's wait_pid sleepers, post it
// child_exit, and wake a parent blocked in a caught-note-interruptible wait
// (ARCH 8.8.3). No-op when p has no parent. CALLER HOLDS g_proc_table_lock.
// Called by the exit path's ZOMBIE transition; exposed so a kernel test drives
// the same code.
void proc_exit_notify_parent_locked(struct Proc *p);

// The in-kernel tests' reach into proc.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
u32 caught_force_stale_for_test(struct Proc *p, u32 n);
u32 caught_walks_for_test(void);
u32 caught_repicks_for_test(void);
void proc_close_handles_at_exit_for_test(struct Proc *p);
u64 proc_exec_device_resets_for_test(void);
void proc_exec_drop_image_state_for_test(struct Proc *p, struct Thread *t, u32 pheno);
u64 proc_peer_waits_for_test(void);
u64 proc_exec_walk_a_seq_for_test(void);
void proc_exit_close_test_set_window_hook(void (*fn)(void));
void proc_exit_tail_test_set_hook(void (*fn)(void));
void proc_left_space_test_set_hook(struct Proc *p, void (*fn)(void));
void proc_rfork_test_set_link_hook(void (*fn)(struct Proc *));
u64 proc_id_counter_swap_for_test(u64 v);
bool proc_table_held_for_test(void);
struct Proc *proc_test_console_owner(void);
void proc_test_legate_teardown(u32 scope_id, struct Proc *except);
void proc_test_link(struct Proc *p);
void proc_test_link_child(struct Proc *parent, struct Proc *p);
void proc_test_set_job_stop_window(void (*fn)(struct Proc *q, bool posted));
void proc_release_territory_at_exit_for_test(struct Proc *p);
void proc_test_orphan_rule(struct Proc *dying);
u32 proc_test_release_leaked(int *pids, u32 max);
u32 proc_test_children(int *pids, u32 max);
bool proc_test_kill_child(int pid);
void proc_test_seat_expire(void);
u64 proc_test_seat_deadline(u64 *limit);
void proc_test_seat_limit(u64 limit);
void proc_test_seat_reset(void);
int proc_test_serial_sak(int posture);
void proc_test_set_init(struct Proc *p);
void proc_test_unlink(struct Proc *p);
void vfork_await_release_for_test(struct Proc *p, int child_pid);
#endif // KERNEL_TESTS

#endif // THYLACINE_PROC_H
