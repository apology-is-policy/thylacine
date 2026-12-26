// Kernel handle table — typed unforgeable tokens to kernel objects (P2-Fc).
//
// Per ARCHITECTURE.md §18 + specs/handles.tla. A Handle is a per-Proc
// integer index naming a kernel object the process is allowed to access.
// Handles cannot be forged. A process has the ones the kernel made for it, the
// ones it was given at birth, and the ones it claimed from an offer that another
// process made to it (<thylacine/mycelium.h>; I-4).
//
//   - Six rights (per §18.2): READ / WRITE / MAP / TRANSFER / DMA / SIGNAL.
//   - Per-Proc HandleTable grows on demand (struct HandleBlock below).
//   - Each slot holds a reference to its object; most kinds release it at close
//     (handle_release_obj).
//   - Type partitioning (transferable vs hw) is enforced at compile time
//     via _Static_assert on KOBJ_KIND_COUNT — adding a new kind requires
//     bumping the count + extending the masks + reviewing every switch
//     over kobj_kind in the kernel.
//
// State invariants pinned by specs/handles.tla:
//   I-2 (CapsCeiling)        — proc capabilities only reduce.
//   I-4 (CrossesOnlyByRule, OffersOptIn) — a handle crosses only at birth, or by
//                              offer and claim, and a Dev opts in to the latter.
//   I-5 (HwHandlesAtOrigin)  — hw handles never transfer.
//   I-6 (RightsCeiling)      — handle rights only reduce on dup/transfer.
//   SrvHandlesAtOrigin       — KObj_Srv handles never transfer — the
//                              I-5-style structural rule for /srv
//                              connection Spoors (P5-corvus-srv).

#ifndef THYLACINE_HANDLE_H
#define THYLACINE_HANDLE_H

#include <thylacine/retain.h>
#include <thylacine/spinlock.h>     // #844: per-Proc handle-table lock
#include <thylacine/types.h>

struct Proc;

// HANDLE_MAGIC — sentinel set at handle_alloc; checked at handle_get /
// handle_close. Slot is FREE iff magic == 0 (KP_ZERO clears table to
// all-free at alloc; handle_close zeros the slot on release).
#define HANDLE_MAGIC 0x4844BAD2u    // 'HD' | 0xBAD2

// HANDLE_RESERVED -- a number a call holds and has not filled yet (Linux's
// get_unused_fd_flags). Not free: no scan and no dup3 takes it. Not live: get,
// close, replace, the flag setters, close-on-exec, the fork copy and the count
// pass it by. Only the reserving call fills it or returns it, so a failed call
// never publishes a descriptor and never unwinds another thread's
// (vault dec-2026-10-14-descriptor-slot-reservation).
#define HANDLE_RESERVED 0x52535644u // 'RSVD'

// Per ARCH §18.2. Eight kinds. Order matters — _Static_asserts pin the
// enum values to specific bits in the transferable + hw masks below.
enum kobj_kind {
    KOBJ_INVALID    = 0,    // zero-initialized; not usable
    KOBJ_PROCESS    = 1,    // a struct Proc *
    KOBJ_THREAD     = 2,    // a struct Thread *
    KOBJ_BURROW        = 3,    // a struct Burrow * (P2-Fd)
    KOBJ_SPOOR       = 4,    // an open 9P channel (Phase 4)
    KOBJ_MMIO       = 5,    // an MMIO range, non-transferable
    KOBJ_IRQ        = 6,    // an IRQ subscription, non-transferable
    KOBJ_DMA        = 7,    // a DMA buffer, non-transferable
    KOBJ_INTERRUPT  = 8,    // an eventfd-like interrupt, non-transferable
    KOBJ_SRV        = 9,    // a /srv service or connection object, non-transferable (P5-corvus-srv)
    KOBJ_LOOM       = 10,   // a Loom ring (KObj_Loom), non-transferable (Loom-2a)
    KOBJ_PCI        = 11,   // a claimed VirtIO-PCI function (KObj_PCI), hardware, non-transferable (pci-1b)
    KOBJ_ACCOUNT    = 12,   // control of a memory account (MM-1c), non-transferable
    KOBJ_ACCOUNT_WATCH = 13, // a reader of the holder's own account, non-transferable
    KOBJ_KIND_COUNT = 14,
};

// _Static_assert pins KIND_COUNT — adding a new kind requires bumping
// this constant + extending the transferable/hw/srv/loom/account masks below +
// reviewing every switch over kobj_kind in the kernel (per ARCH §18.3 typed
// transferability).
_Static_assert(KOBJ_KIND_COUNT == 14,
               "kobj_kind drift: when adding a new kind, update "
               "KOBJ_KIND_TRANSFERABLE_MASK / KOBJ_KIND_HW_MASK / "
               "KOBJ_KIND_SRV_MASK / KOBJ_KIND_LOOM_MASK / "
               "KOBJ_KIND_ACCOUNT_MASK + every switch over "
               "kobj_kind (handle_release_obj, handle_acquire_obj).");

// Per ARCH §28 I-4 + I-5 + §18.2: handles are partitioned into
// disjoint sets — transferable (Process / Thread / BURROW / Spoor —
// what a child may be given at its birth; of these only a Spoor is ever offered,
// and only one whose Dev opts in), hardware (MMIO / IRQ / DMA / Interrupt — pinned to
// the origin Proc), and srv (Srv — a /srv connection Spoor, likewise
// pinned to its origin Proc). KOBJ_INVALID is in none.
//
// Implementing specs/handles.tla's TxKObjs / HwKObjs / SrvKObjs
// partition (its three pairwise-disjoint ASSUMEs). The _Static_asserts
// below are the runtime guarantee that no kind ever appears in two
// sets — a violation would silently let a non-transferable handle
// transfer.
#define KOBJ_KIND_TRANSFERABLE_MASK \
    ((1u << KOBJ_PROCESS) | (1u << KOBJ_THREAD) | \
     (1u << KOBJ_BURROW)     | (1u << KOBJ_SPOOR))

// pci-1b: KObj_PCI (a claimed VirtIO-PCI function) is hardware — a driver holds
// exactly one handle per PCI function, pinned to the claiming Proc. Joining the
// HW mask gives I-5 non-transferability + NoHwDup for free (no per-kind code in
// handle_dup / the 9P transfer path).
#define KOBJ_KIND_HW_MASK \
    ((1u << KOBJ_MMIO) | (1u << KOBJ_IRQ) | \
     (1u << KOBJ_DMA)  | (1u << KOBJ_INTERRUPT) | (1u << KOBJ_PCI))

// P5-corvus-srv: KObj_Srv is non-transferable but NOT hardware — a
// distinct third partition. A /srv connection Spoor is pinned to the
// Proc that opened it, so the kernel-stamped peer identity behind it
// (CORVUS-DESIGN.md §6.3) is unforgeable across a 9P walk.
#define KOBJ_KIND_SRV_MASK \
    (1u << KOBJ_SRV)

// Loom-2a: KObj_Loom is non-transferable + non-hardware — a fourth
// partition. A Loom ring is pinned to the Proc whose address space holds
// the ring Burrow + whose handle table the registered handles name, so it
// is meaningless to pass to another Proc (and is never dup-able).
#define KOBJ_KIND_LOOM_MASK \
    (1u << KOBJ_LOOM)

// MM-1c: KObj_Account is non-transferable + non-hardware, a fifth partition, so a
// budget's control stays with the Proc that subdivided it and authority can only narrow
// down the Proc tree (operator vote 58). docs/SHARED-MEMORY-ACCOUNTING.md section 13.
// A watch is in it too: it reads its holder's own account, which another Proc's is not.
#define KOBJ_KIND_ACCOUNT_MASK \
    ((1u << KOBJ_ACCOUNT) | (1u << KOBJ_ACCOUNT_WATCH))

_Static_assert((KOBJ_KIND_TRANSFERABLE_MASK & KOBJ_KIND_HW_MASK) == 0,
               "transferable + hw kind masks must be disjoint");
_Static_assert((KOBJ_KIND_TRANSFERABLE_MASK & KOBJ_KIND_SRV_MASK) == 0,
               "transferable + srv kind masks must be disjoint");
_Static_assert((KOBJ_KIND_HW_MASK & KOBJ_KIND_SRV_MASK) == 0,
               "hw + srv kind masks must be disjoint");
_Static_assert((KOBJ_KIND_TRANSFERABLE_MASK & KOBJ_KIND_LOOM_MASK) == 0,
               "transferable + loom kind masks must be disjoint");
_Static_assert((KOBJ_KIND_HW_MASK & KOBJ_KIND_LOOM_MASK) == 0,
               "hw + loom kind masks must be disjoint");
_Static_assert((KOBJ_KIND_SRV_MASK & KOBJ_KIND_LOOM_MASK) == 0,
               "srv + loom kind masks must be disjoint");
_Static_assert((KOBJ_KIND_TRANSFERABLE_MASK & KOBJ_KIND_ACCOUNT_MASK) == 0,
               "transferable + account kind masks must be disjoint");
_Static_assert((KOBJ_KIND_HW_MASK & KOBJ_KIND_ACCOUNT_MASK) == 0,
               "hw + account kind masks must be disjoint");
_Static_assert((KOBJ_KIND_SRV_MASK & KOBJ_KIND_ACCOUNT_MASK) == 0,
               "srv + account kind masks must be disjoint");
_Static_assert((KOBJ_KIND_LOOM_MASK & KOBJ_KIND_ACCOUNT_MASK) == 0,
               "loom + account kind masks must be disjoint");
_Static_assert((KOBJ_KIND_TRANSFERABLE_MASK | KOBJ_KIND_HW_MASK |
                KOBJ_KIND_SRV_MASK | KOBJ_KIND_LOOM_MASK | KOBJ_KIND_ACCOUNT_MASK)
                   == (((1u << KOBJ_KIND_COUNT) - 1u) & ~(1u << KOBJ_INVALID)),
               "every kobj_kind except KOBJ_INVALID must be classified "
               "into exactly one of the five partitions");

// Per ARCH §18.2. Handle rights — bitmask of what the holder can do.
typedef u32 rights_t;
#define RIGHT_NONE      0u
#define RIGHT_READ      (1u << 0)
#define RIGHT_WRITE     (1u << 1)
#define RIGHT_MAP       (1u << 2)
#define RIGHT_TRANSFER  (1u << 3)
#define RIGHT_DMA       (1u << 4)
#define RIGHT_SIGNAL    (1u << 5)
#define RIGHT_ALL       0x3fu

struct Handle {
    u32               magic;       // HANDLE_MAGIC; 0 means free slot
    // A live slot's ring: the slots of its table that name the same object. It
    // holds every such slot when obj is a file with memory to count
    // (Dev.held), so one alone in its ring is the last that pays for it;
    // for any other object, only the slots duplicated from each other. Means
    // nothing in a snapshot.
    u16               next;
    u16               prev;
    enum kobj_kind    kind;
    rights_t          rights;
    void             *obj;         // pointer to underlying kernel object
};

_Static_assert(sizeof(struct Handle) == 24,
               "struct Handle pinned at 24 bytes (4 magic + 4 ring + 4 kind + 4 "
               "rights + 8 obj). A larger slot must still fit "
               "HANDLE_BLOCK_SLOTS of them in one page.");
_Static_assert(__builtin_offsetof(struct Handle, magic) == 0,
               "magic at offset 0 — KP_ZERO clearing a block at alloc "
               "makes every slot's magic == 0, naturally signaling free");

// A Proc's handle table grows on demand, a block of HANDLE_BLOCK_SLOTS numbers
// at a time (operator vote M116). A block is one page. It never moves and goes
// only with the table, so a slot's address is good for as long as the table
// lock is held, and no reader ever meets a table being copied. A block that
// does not exist reads as free numbers.
//
// HANDLE_NUMBER_MAX is above every number a table can issue: the directory
// page's reach. A system call refuses a wider value before it narrows one to
// hidx_t, and the table answers for everything below.
#define HANDLE_BLOCK_SLOTS 128
#define HANDLE_DIR_ENTRIES 512
#define HANDLE_NUMBER_MAX  (HANDLE_BLOCK_SLOTS * HANDLE_DIR_ENTRIES)

// How many numbers a Proc may take. Most objects behind a handle are charged to
// nobody, so this is a bound on kernel memory (I-32) and not only on a number.
// It refuses new numbers; one already held stays good. The system's own services
// (proc_resource_exempt) have more: the compositor holds a handle for each
// buffer of each GPU client. A Linux program has Linux's default, which its
// select() needs: FD_SET of a number past 1023 writes past the set.
#define PROC_HANDLE_LIMIT        4096
#define PROC_HANDLE_LIMIT_EXEMPT 16384
#define PROC_HANDLE_LIMIT_LINUX  1024

// Close-on-exec is a bitmap beside the slots and not a field of struct Handle,
// because it is a property of the descriptor and not of the object behind it:
// dup() yields a second descriptor with the flag clear, and F_SETFD on one does
// not touch the other. Linux keeps close_on_exec beside fd[] for this reason.
struct HandleBlock {
    struct Handle slots[HANDLE_BLOCK_SLOTS];
    u64           cloexec[HANDLE_BLOCK_SLOTS / 64];
    // The handles whose calls do not wait, of files whose Dev keeps that for each
    // handle (Dev.read_now); every other file's is its Spoor's CNONBLOCK, and the bit
    // is clear here.
    u64           nowait[HANDLE_BLOCK_SLOTS / 64];
    u64           seen[HANDLE_BLOCK_SLOTS / 64];     // of a walk by rings; else clear
    // Live and reserved slots, so a search passes a full block and a walk an
    // empty one without reading it.
    u32           taken;
};

_Static_assert(sizeof(struct HandleBlock) <= 4096, "a handle block is one page");
_Static_assert(HANDLE_BLOCK_SLOTS % 64 == 0,
               "the close-on-exec bitmap covers every slot of its block");
_Static_assert(HANDLE_DIR_ENTRIES * sizeof(struct HandleBlock *) <= 4096,
               "the block directory is one page");
_Static_assert(PROC_HANDLE_LIMIT <= HANDLE_NUMBER_MAX &&
               PROC_HANDLE_LIMIT_EXEMPT <= HANDLE_NUMBER_MAX &&
               PROC_HANDLE_LIMIT_LINUX <= HANDLE_NUMBER_MAX,
               "a limit past the directory's reach could never be met");

// B-3h (ARCH 9.6.11): the Proc owner of SYS_FILE_LOCK_PROC locks. Linux's POSIX
// lock owner is the descriptor table, so the entries live with this table: one
// per file the Proc has locked, each an UNOPENED Spoor naming that file with its
// own server-side owner (Dev.lock_owner). Threads share them; rfork copies none
// (the child's table starts empty); exec keeps them. A close of any descriptor
// naming the file, other than a navigation-only one, lands the file's staged writes, unlocks the whole file through
// the entry, and drops the entry unless a lock call is using it. Bounded (I-32):
// a new file past the bound answers -T_E_NOLCK.
//
// `users` counts lock calls between handle_lock_owner_get and _put, and an entry
// is removed only when no call is using it: by a close (or the table's
// teardown), or by the put that leaves unused an entry that holds nothing (never
// granted, or retired). A close's removal waits for its users because the
// server orders the close's unlock against an in-flight call's request, so
// either order is a true history (the close before the request, or the request
// before the close), and an entry left behind holds nothing a later close or
// the teardown will not drop. A RETIRED entry's file has died: its fid answered
// ESTALE, the server dropped its locks with the file, and the file's number may
// now name another file, so a retired entry is never found again.
#define PROC_LOCK_OWNER_MAX 128

struct Spoor;
struct offer;       // <thylacine/mycelium.h>
struct offered;     // <thylacine/mycelium.h>

// The files a table's own waiting offers name, by address (struct offered).
#define HANDLE_OFFERED_BUCKETS 128u

struct lock_owner_ent {
    struct Spoor *spoor;    // ref-held by the table; NULL = free
    u32           users;
    u16           granted;  // a lock was ever granted on it (else it holds none)
    u16           dead;     // retired: never found, removed when unused
};

struct lock_walk;

struct HandleTable {
    // #844: serializes all slot ops (alloc / close / get / dup) -- the Plan 9
    // Fgrp lock. Peer threads of a multi-threaded Proc share one HandleTable,
    // so a sibling's handle_close must not free a slot's obj or zero the slot
    // under a concurrent handle_get. Plain spin_lock (process-context only --
    // handle ops never run from IRQ; matches p->as->lock). KP_ZERO at
    // handle_table_alloc inits it unlocked. The obj refcount (bumped under
    // this lock in handle_get/dup, dropped OUTSIDE it in handle_put/close)
    // carries the obj's lifetime past the lock release.
    //
    // It covers everything below and in the blocks: the slots, the close-on-exec
    // and nowait bits, the counts, the directory and the lock-owner entries. No page
    // is allocated under it: a call that needs a block drops the lock, allocates,
    // and looks at the table again.
    spin_lock_t   lock;
    u32           nlockowners;   // live entries: lockowners[0, nlockowners)
    // Objects ever installed at a number of this table (under `lock`). A
    // reservation is not an install, so a call that fails after reserving
    // leaves it unchanged: the tests' witness that nothing was published.
    u64           installs;
    // The walks at work over the slots (under `lock`), each on its caller's frame
    // (lock_sync_table).
    struct lock_walk *walks;
    // Pages the Proc pays for in the files that its slots or its own waiting offers
    // name (Dev.held), each file once however many do (I-32). It is here and
    // not on the address space because exec replaces that and keeps the table. A
    // file's pages stay in the count until the release that gives them back is over,
    // and are in it before they are allocated (handle_held_reserve), so it can run
    // high for a moment and never low. held_loose is the part that no slot names:
    // these two, and a file that only an offer names. A fork's child does not get it.
    u32           held_pages;
    u32           held_loose;
    // One reference for the Proc and one for each offer of its making, so that a
    // process that claims or drops one can still settle the count after the maker
    // has gone. Atomic; the rest of the table, its blocks included, ends with the
    // Proc's.
    int           ref;
    u32           offering;      // files in its own offers that are not released yet
    u32           nblocks;       // the highest block that exists, plus one
#ifdef KERNEL_TESTS
    u32           test_limit;    // non-zero: this table's limit in place of the Proc's
#endif
    // Whom the table's retention claims are on (retain.h): the Proc's account, written once,
    // with the first claim. There is a claim for each DMA buffer's slot, and one for each
    // file with memory that the slots or the offers in `offered` name. A claim keeps the
    // account alive, so a table that has one may read this after its Proc has gone, and
    // one that has none may not.
    struct MemoryAccount *account;
    struct HandleBlock  *first;  // numbers below HANDLE_BLOCK_SLOTS: there until the Proc is done
    struct HandleBlock **dir;    // blocks 1 and up; NULL until there is one, then set for good
    struct offered      *offered[HANDLE_OFFERED_BUCKETS];
    struct lock_owner_ent lockowners[PROC_LOCK_OWNER_MAX];
};

_Static_assert(HANDLE_NUMBER_MAX <= 65536, "a slot's ring links are 16 bits");
_Static_assert(sizeof(struct lock_owner_ent) == 16, "lock_owner_ent: 16 bytes");
_Static_assert(sizeof(struct HandleTable) <= 4096,
               "the table's header stays one page");

// Handle index — signed; -1 indicates invalid / not-found / table-full.
typedef int hidx_t;

// A fresh table for a new Proc: the header and the first block, every number
// free. NULL when no page is left.
struct HandleTable *handle_table_alloc(void);

// The Proc is done with its HandleTable: closes every open handle, which ends every
// offer it made, then drops the Proc's reference.
void handle_table_free(struct HandleTable *t);

// An offer's reference on its maker's table (kernel/mycelium.c). The last put frees
// the memory, here and nowhere else.
void handle_table_get(struct HandleTable *t);
void handle_table_put(struct HandleTable *t);
// The table's lock, for an offer's and a claim's one hold, and a live slot under it:
// NULL for a number that names nothing. A lock taken inside must be a leaf.
void handle_table_lock(struct HandleTable *t);
void handle_table_unlock(struct HandleTable *t);
const struct Handle *handle_slot_locked(const struct HandleTable *t, hidx_t h);
// `pages` that no slot and no offer of t names any more have been given back.
void handle_held_gone(struct HandleTable *t, u32 pages);
// t's claim on obj, named to be settled once what it was for has gone (retain.h). The
// caller holds obj, and t names it still or did until now.
struct retain_claim handle_claim_name(const struct HandleTable *t, enum kobj_kind kind,
                                      void *obj);

// Allocate a handle in p's table.
//
// kind: must be in [KOBJ_PROCESS .. KOBJ_KIND_COUNT-1]. KOBJ_INVALID
//   and out-of-range values are rejected.
// rights: non-empty bitmask drawn from RIGHT_ALL. Empty rights or
//   bits outside RIGHT_ALL are rejected.
// obj: pointer to the underlying kernel object. May be NULL at v1.0
//   for kinds whose underlying impl isn't yet integrated (test paths);
//   production callers always pass a valid obj.
//
// Returns the slot index on success, -T_E_MFILE when the Proc is at its limit,
// -T_E_NOMEM when the table must grow and no page is left or the Proc may not
// hold the file's memory (Dev.held, proc_held_limit) or there is no room to claim it
// (retain.h) -- every caller passes both up: operator vote M75 -- and -1 on a validation
// failure, which only a kernel caller's bug reaches.
//
// May allocate, as every call that can take a new number may: call with no
// spinlock held. A caller that must publish under a lock takes the number first
// (handle_reserve) and fills it there (handle_install_reserved).
//
// Maps to specs/handles.tla::HandleAlloc(p, k, granted).
hidx_t handle_alloc(struct Proc *p, enum kobj_kind kind,
                    rights_t rights, void *obj);

// handle_alloc with the close-on-exec bit set in the same hold (O_CLOEXEC).
hidx_t handle_alloc_cloexec(struct Proc *p, enum kobj_kind kind,
                            rights_t rights, void *obj, bool cloexec);

// The three-step life of a descriptor whose call can still fail after it knows
// its number (a copy-out, a row keyed on the number). handle_reserve takes the
// lowest free index >= from (-T_E_INVAL for a `from` that is negative or at the
// Proc's limit, else -T_E_MFILE, or -T_E_NOMEM when the table must grow and no
// page is left). handle_install_reserved fills it and
// cannot fail: its arguments obey handle_alloc's contract, and a bad one, a
// slot that is not this call's reservation, or a file with memory to count, is a
// kernel bug and extincts. handle_install_reserved_files takes such files, a
// group at a time: all are installed in one hold, or -T_E_NOMEM, with every
// reservation and every reference still the caller's. `paid` of their pages are in
// the count already, by handle_held_reserve, and still are after a refusal. It takes
// the table's claims on them, so it may allocate, as handle_alloc may.
// handle_dup_into_reserved fills it with a dup of `src` under handle_dup_posix's
// rules; handle_dup_posix_checked's negative errno, with the reservation kept,
// when src is not live or may not be duplicated. handle_unreserve returns an
// unfilled reservation.
hidx_t handle_reserve(struct Proc *p, hidx_t from);
void   handle_install_reserved(struct Proc *p, hidx_t h, enum kobj_kind kind,
                               rights_t rights, void *obj, bool cloexec);
// The same for an object that a slot has a claim on (retain.h; a DMA buffer), which the caller
// took with handle_claim before its locks: false for want of memory, or of room under a limit
// of p's account or one above it. handle_unclaim gives it back, and reads the object for it, so only while the caller still holds a reference. A
// caller that lets the object go names the claim first and settles it after (retain.h).
bool   handle_claim(struct Proc *p, enum kobj_kind kind, void *obj);
void   handle_unclaim(struct Proc *p, enum kobj_kind kind, void *obj);
void   handle_install_claimed(struct Proc *p, hidx_t h, enum kobj_kind kind,
                              rights_t rights, void *obj);
// One file, fresh or not, into a reserved slot. 0, or -T_E_NOMEM with the slot still
// reserved when p may not hold the file's memory (proc_held_limit): an open's own.
int    handle_install_reserved_file(struct Proc *p, hidx_t h, rights_t rights,
                                    struct Spoor *c, bool cloexec);
struct handle_file {
    hidx_t        h;
    rights_t      rights;
    struct Spoor *c;
};
#define HANDLE_RESERVED_FILES_MAX 4
int    handle_install_reserved_files(struct Proc *p, const struct handle_file *f,
                                     u32 n, bool cloexec, u32 paid);
// A claim's files: g->f[0, n) go to the n lowest free numbers of p's table, which the
// caller has locked, each with a new reference. 0 with the numbers in f[].h, or
// -T_E_MFILE / -T_E_NOMEM with nothing installed. A file may be listed twice. The
// table is walked once, whatever n is; the rest of `g` is room for that.
// -T_E_AGAIN when the table must grow first: the caller drops its locks, calls
// handle_group_grow (0 or -T_E_NOMEM), and looks at everything again. The caller took
// a claim on each file first (retain.h): on 0 the table keeps those that enters[] says,
// each a file it had none on, and the rest are the caller's to settle.
#define HANDLE_GROUP_MAX 256
struct handle_group {
    struct handle_file f[HANDLE_GROUP_MAX];
    hidx_t             peer[HANDLE_GROUP_MAX];      // a slot that names f[i].c already
    u16                seat[2 * HANDLE_GROUP_MAX];  // files by address: the first that
                                                    // is c, plus one
    bool               enters[HANDLE_GROUP_MAX];
    u32                need;                        // the block to make, after -T_E_AGAIN
};
int    handle_install_group_locked(struct Proc *p, struct handle_group *g, u32 n,
                                   bool cloexec);
int    handle_group_grow(struct Proc *p, const struct handle_group *g);
int    handle_dup_into_reserved(struct Proc *p, hidx_t src, hidx_t h, bool cloexec);
void   handle_unreserve(struct Proc *p, hidx_t h);
// A file's memory is counted before it is allocated, or many calls at once could
// each allocate the limit and only then be refused. handle_held_reserve takes the
// room, or answers -T_E_NOMEM; handle_held_unreserve gives it back.
int    handle_held_reserve(struct Proc *p, u32 pages);
void   handle_held_unreserve(struct Proc *p, u32 pages);
// Gives memory to a file that is open already and had none, `pages` of it reserved
// as above and claimed by the caller for p's account. `give` does it, under the table
// lock, so that Dev.held answers `pages` from there on; its refusal is passed up. Only
// while every descriptor of c is a slot of p's table: another process holding c would
// not have been counted. 0, with the reservation and the claim now the table's;
// -T_E_BADF when no slot names c; -T_E_BUSY when somebody else's descriptor does.
int    handle_held_give(struct Proc *p, struct Spoor *c, u32 pages,
                        int (*give)(struct Spoor *c, void *arg), void *arg);
#ifdef KERNEL_TESTS
bool   handle_is_reserved(struct Proc *p, hidx_t h);
// The table's count, and the same sum taken afresh from its slots; UINT32_MAX
// when a ring is not what struct Handle says.
u32    handle_held_pages(struct Proc *p);
u32    handle_held_recount(struct Proc *p);
#endif // KERNEL_TESTS
// Runs fn(arg) under the table lock unless `h` is a reservation, and says
// whether it ran. A reservation cannot be taken while fn runs, so fn's answer
// holds against every reserving call. Any lock fn takes must be a leaf
// (spinlock.h): the table lock is refused inside one.
bool   handle_locked_unless_reserved(struct Proc *p, hidx_t h,
                                     void (*fn)(void *), void *arg);

#ifdef KERNEL_TESTS
// Release a handle. Returns 0 on success, -1 if the slot is empty
// (already-closed or never-allocated) or out-of-range. The slot is zeroed
// under the table lock; the object's release (a Spoor's clunk, which may
// sleep) runs after.
//
// Maps to specs/handles.tla::HandleClose(p, h).
int handle_close(struct Proc *p, hidx_t h);
#endif // KERNEL_TESTS

// handle_close that also returns, in *close_rc, what the object's last close
// reported: 0, or a Dev close hook's negative error (close(2)'s EIO). The caller
// hands that to a program; without it, a last close reports its own loss.
int handle_close_report(struct Proc *p, hidx_t h, int *close_rc);

// handle_close, but only while slot h still names (kind, obj); -1 and the slot
// untouched otherwise (and for a NULL obj). For an unwind that must not close a
// number a sibling thread has since closed and reused. Pointer equality is
// identity only while the caller holds its OWN reference on obj: without one,
// obj can be freed and a new object installed at h from the same address.
// A guarded HandleClose(p, h): it adds no transition the spec lacks.
int handle_close_obj(struct Proc *p, hidx_t h, enum kobj_kind kind, const void *obj);

#ifdef KERNEL_TESTS
// Swap what a LIVE handle denotes, in place, keeping the same slot index, and
// only while the slot still names `expect` -- an object the caller holds its
// OWN reference on, so its address cannot be freed and handed to a newcomer.
// connect() sleeps between choosing the socket and the swap; a number a peer
// thread closed and reused meanwhile names another object and is refused,
// never swapped out from under that thread.
// Returns 0 on success, -1 on any refusal (out-of-range h, empty slot, bad
// args, a kind outside the permitted pair, or a slot that no longer names
// `expect`). On success the outgoing object is released exactly once; on any
// refusal nothing is touched and the caller still owns the reference it passed
// in.
//
// WHY THIS EXISTS, AND WHY IT IS THIS NARROW (VIVARIUM V-5, docs/VIVARIUM.md
// section 5.5.1). A Linux `connect()` must turn the guest's socket fd from the
// /net connection's `ctl` file into its `data` file, and the guest is holding a
// SPECIFIC fd number it will then read()/write(). handle_dup cannot serve --
// it allocates a NEW slot. close-then-alloc cannot serve either: the freed
// index is not reserved, so a peer thread's fd-creating syscall can take it.
//
// KOBJ_SPOOR -> KOBJ_SPOOR ONLY. This is deliberately narrower than "not a
// hardware kind", because the primitive has exactly one caller and a narrow
// gate is a cheap audit. Widening it means re-deriving these, none of which
// the current restriction has to argue:
//
//   * I-5 (hardware handles are non-transferable): with hw kinds excluded on
//     BOTH sides, no path here can make a KObj_MMIO/IRQ/DMA/PCI handle appear
//     at, or vanish from, an arbitrary fd. A widened version would have to.
//   * I-6 (rights reduce monotonically): rights come from the CALLER, which
//     derives them from the incoming object's open mode exactly as
//     sys_open_handler does. They are NEVER inherited from the outgoing slot
//     -- inheriting would let a READ-only ctl fd become a WRITE-capable data
//     fd for free, which is a monotonicity break dressed as a convenience.
//   * The #844 lock discipline: the slot swap happens under t->lock so a peer
//     thread sees either the old object or the new one, never a torn slot;
//     the outgoing release runs OUTSIDE the lock because it may sleep
//     (spoor_clunk's Dev close hook).
//
// There is NO EL0 caller and there must not be one: this is reached only from
// the phenotype's socket translators, which have already validated the guest's
// arguments. Exposing it as a syscall would be a new ABI with none of the
// above applied by whoever called it.
int handle_replace(struct Proc *p, hidx_t h, const void *expect,
                   enum kobj_kind kind, rights_t rights, void *obj);
#endif // KERNEL_TESTS

// The same swap with a hook run INSIDE its hold -- after the slot names `obj`,
// before the lock drops, and only when the swap happened. For state beside the
// table keyed by its indices (the phenotype socket table), this makes the swap
// and that state's change ONE step to a reader of both. The hook may take leaf
// locks only (the socket table's nests here: handle -> socktab) and must neither
// sleep nor allocate. `under_lock == NULL` is the plain replace.
int handle_replace_hooked(struct Proc *p, hidx_t h, const void *expect,
                          enum kobj_kind kind, rights_t rights, void *obj,
                          void (*under_lock)(void *arg), void *arg);

// Look up a handle into a caller-owned snapshot, with a reference HELD on
// the underlying kobj. Returns 0 on success (*out filled: kind / rights /
// obj, magic == HANDLE_MAGIC, and the obj's refcount bumped so it stays alive
// until the matching handle_put), -1 on failure (out-of-range h, empty slot,
// NULL/corrupted p, or NULL out -- *out zeroed, no ref held).
//
// #844: the lookup + the snapshot copy + the ref bump run under the per-Proc
// handle-table lock, so a sibling thread's concurrent handle_close cannot
// invalidate the read or free the obj under the caller. The OLD contract
// ("returns a live pointer into the table, valid until the slot is closed")
// was a TOCTOU in a multi-threaded Proc -- the slot pointer dangled and the
// obj could be freed across any use (esp. blocking dev I/O / accept / 9P
// handshake). Callers use out->obj (ref-held, safe across blocking ops) and
// MUST handle_put(out) on EVERY exit path once a get succeeds.
int handle_get(struct Proc *p, hidx_t h, struct Handle *out);

// handle_get for a call that may wait. *nowait: this handle's calls do not, on a file
// whose Dev keeps that for each handle (Dev.read_now). Read in the same lock hold, so
// it is the flag of the handle the snapshot is of. False for every other file, whose
// Dev reads its Spoor's CNONBLOCK.
int handle_get_nowait(struct Proc *p, hidx_t h, struct Handle *out, bool *nowait);

// Release the reference a successful handle_get acquired on h->obj. Runs the
// per-kind release OUTSIDE any handle-table lock (it may sleep -- spoor_clunk's
// Dev close hook, SrvConn teardown). NULL-safe + idempotent: a no-op on a
// NULL/zeroed snapshot (a failed handle_get), and it zeroes *h after release so
// a double handle_put is a no-op. NOT slot deletion -- that is handle_close
// (which drops the TABLE's ref); handle_put drops the CALLER's borrowed ref.
void handle_put(struct Handle *h);

// The snapshot handle_get would give for a READ Spoor held OUTSIDE any table
// (the vivarium's socket readiness cache), with its own reference, so a
// consumer of snapshots takes it unchanged and handle_put releases it.
struct Spoor;
void handle_snapshot_spoor(struct Handle *out, struct Spoor *sp);

// Duplicate a handle within p's table with possibly reduced rights.
//
// new_rights MUST be a subset of the parent's rights — elevation is
// rejected (-1 returned). This is the impl-side enforcement of the
// spec's RightsCeiling invariant: BuggyDupElevate produces a counter-
// example by adding bits not in parent's rights, which this check
// rejects at runtime.
//
// Returns the new slot index on success, -T_E_MFILE or -T_E_NOMEM as
// handle_alloc does, and -1 on:
//   - h out-of-range / empty slot
//   - new_rights NOT a subset of parent's rights (rights elevation)
//   - new_rights == 0 or has bits outside RIGHT_ALL
//
// Maps to specs/handles.tla::HandleDup(p, h, new_rights).
hidx_t handle_dup(struct Proc *p, hidx_t h, rights_t new_rights);

#ifdef KERNEL_TESTS
// LINEAGE L-3c: copy `src`'s handle table into `dst` -- the fd inheritance a
// forked child gets and a spawned child does not. Called from rfork_internal
// on the FORK shape only; `dst` must be a freshly-allocated, still-unpublished
// Proc whose table is empty.
//
// SLOT INDICES ARE PRESERVED: the parent's fd N becomes the child's fd N. That
// is POSIX, and it is why this cannot be a loop over handle_dup -- dup installs
// into the first free slot, so a single skipped handle would renumber every fd
// after it and the child's inherited stdout would land somewhere else entirely.
//
// A slot is copied only if `handle_slot_may_alias` admits it -- the SAME
// predicate handle_dup uses, because both create a second handle naming one
// object and so face the identical hazard. The consequence worth stating: a
// hardware handle (I-5), a /srv connection Spoor, and a Loom ring are NOT
// copied, and the child gets a HOLE at that index rather than the fork being
// refused. That is deliberate. I-5 is a property of the handle -- "pinned to
// the Proc that created it" -- not a property of forking, so the fork proceeds
// and the child simply does not hold what it cannot hold. Refusing the whole
// fork would instead punish a parent for holding a handle it never intended to
// pass, and would make a driver unable to create a process at all. A child that
// needs hardware authority gets it the way every other Proc does: the warden's
// confer path (the I-34 allowance), never fd inheritance.
//
// The hole is observable (the child sees EBADF at that index, and its next
// open lands there where Linux's would not), which is the honest report of an
// authority the child was never eligible to hold.
//
// Rights are carried verbatim (I-6 is satisfied by non-increasing, and POSIX
// fork gives the child the parent's access). Each copied slot takes its own
// reference on the underlying object; the child's handle_table_free releases
// them, so a failed rfork's proc_free rollback is already correct.
//
// Returns the number of slots copied (a diagnostic, and what the regression
// tests assert on), or -T_E_NOMEM when the child's table cannot be made as large
// as the parent's (nothing is copied then, and the hook has not run) or there is no
// room for the child's claims on its files (retain.h; the slots are filled then, and
// the hook has run). Either way the child is only good for freeing.
int handle_table_copy_into(struct Proc *dst, struct Proc *src);
#endif // KERNEL_TESTS

// The same copy with a hook run INSIDE the source-lock hold -- after every
// slot is copied, before either lock drops. For state that lives BESIDE the
// handle table but is keyed by its indices (the phenotype socket table), this
// is the only way its snapshot and the table's can be ONE: the source lock is
// what stops a peer thread of a multi-threaded parent closing fd N and opening
// a different object at N between the two, and it stops that only for a
// snapshot taken while it is held. The hook may take leaf locks (the socket
// table's nests here: handle -> socktab) and must neither sleep nor allocate.
// `under_src_lock == NULL` is the plain copy. The child's account and principal
// are set before the call: its own blocks are charged as its own.
int handle_table_copy_into_hooked(struct Proc *dst, struct Proc *src,
                                  void (*under_src_lock)(void *arg), void *arg);

// The files a spawn gives its child: file fds[i] of `from` becomes the child's number i,
// with the rights that `from` has on it and without its close-on-exec.
struct handle_endowment {
    struct Proc *from;
    const u32   *fds;
    u32          n;
    u32          limit;     // the most pages the child may hold (proc_held_limit_for)
};

// Installs them in the empty table of a Proc that nobody can reach yet, so that the
// child counts them from birth and no file is ever on its way. All or none: 0; -1 for
// a number that names no open file; -T_E_OPNOTSUPP for a file that dup and fork refuse;
// -T_E_NOMEM past the limit, or with no room for the child's claims on them (retain.h),
// when the child has them and is only good for freeing.
int handle_table_endow(struct Proc *child, const struct handle_endowment *e);

#ifdef KERNEL_TESTS
// #151: dup with the parent's rights carried VERBATIM, installing at the lowest
// free index >= min_idx, and with the new descriptor's close-on-exec flag set to
// `cloexec`. This is POSIX dup / F_DUPFD / F_DUPFD_CLOEXEC; handle_dup above is
// the rights-REDUCING form the capability surface uses, and the two are kept
// separate rather than folded behind a sentinel because "0 rights" already means
// RIGHT_NONE and would have to mean its opposite here.
//
// `min_idx` is why this exists at all and is not a convenience. A shell's
// savefd() does F_DUPFD_CLOEXEC(fd, 10) precisely to move its bookkeeping fd out
// of the low range where a user redirection could collide with it. Returning the
// first free slot regardless would hand back fd 3 and break the guarantee the
// call was made to obtain -- silently, and only under a redirection.
//
// Rights are read under the same lock hold as the install, so a peer thread's
// close cannot land between reading the parent's rights and copying them.
//
// Returns the new index, or -1 on the same refusals handle_dup makes (empty
// slot, non-transferable kind, devsrv Spoor, no number to be had) plus an
// out-of-range min_idx.
hidx_t handle_dup_posix(struct Proc *p, hidx_t h, hidx_t min_idx, bool cloexec);
#endif // KERNEL_TESTS
// B-3b: handle_dup_posix with the refusal's reason, decided under the table
// lock: the new index, or -T_E_BADF (no live source), -T_E_INVAL (min_idx out of
// range), -T_E_ACCES (a kind the alias rules refuse), -T_E_MFILE (no free slot
// at or above min_idx), -T_E_NOMEM (one could not be made).
// SYS_HANDLE_DUP_TO's lowest-free form is this call.
int handle_dup_posix_checked(struct Proc *p, hidx_t h, hidx_t min_idx,
                             bool cloexec);

// #157: dup `old` onto the SPECIFIC index `new_h`, closing whatever was there.
// This is POSIX dup2 / Linux dup3, and it is a genuinely new combination rather
// than a convenience over the three neighbours -- each of them fixes a different
// one of the two axes (where the source comes from, whether the destination may
// be occupied):
//
//   handle_dup_posix       source = a slot; destination = first free >= min;
//                          destination must be FREE, and which index you get is
//                          an OUTPUT.
//   handle_replace         source = a caller-held object; destination = a fixed
//                          index that must be LIVE; outgoing released.
//   handle_table_copy_into source = a slot in ANOTHER table; destination = the
//                          same fixed index, which must be FREE.
//   handle_dup_to          source = a slot; destination = a fixed index, free
//                          OR live; outgoing released if live.
//
// WHY NOT close-then-handle_dup_posix(min_idx=new_h). handle_replace's header
// already carries this argument for `connect` and it applies here verbatim: the
// freed index is not reserved, so a peer thread's fd-creating syscall can take
// it between the two calls and the dup then lands somewhere else entirely --
// silently, and only under concurrency. Doing it in one lock hold is also what
// makes the outgoing release happen AFTER the new object is installed, so the
// slot is never momentarily empty for anyone to allocate into.
//
// Rights are carried VERBATIM (POSIX: the new descriptor has the same access;
// I-6 is satisfied by non-increasing, exactly as handle_table_copy_into's
// carry). Close-on-exec is SET FROM `cloexec`, never inherited from `old` --
// that is POSIX dup2 (the flag belongs to the descriptor, and this is a new
// descriptor) and it is why dup3 has a flags argument at all.
//
// The SOURCE passes the same `handle_slot_may_alias` gate handle_dup uses,
// because this creates a second handle naming one object and so faces the
// identical hazard. The DESTINATION is deliberately UNGATED by kind: it is
// being closed, and handle_close places no kind restriction on closing, so
// refusing here would invent a rule that dup2-onto-fd-N is less permitted than
// close(N)-then-dup. (handle_replace refuses a non-Spoor outgoing for a reason
// that does not transfer: its swap is INTERNAL to connect() and invisible to
// the guest, whereas a dup3 caller has explicitly named the fd it wants gone.)
//
// Returns `new_h` on success, -T_E_NOMEM when the block that holds it could not
// be made, -1 on: either index out of range, old == new_h
// (refused rather than made a no-op -- the caller's own EINVAL should have
// caught it, and a primitive that cannot corrupt beats one that happens not
// to), an empty `old`, or a source the alias gate rejects; HANDLE_DUP_TO_BUSY
// when `new_h` is another call's reservation (Linux's EBUSY).
#define HANDLE_DUP_TO_BUSY (-2)
hidx_t handle_dup_to(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec);
// Same atomic operation with checked errno results. Source/alias failures
// are decided under the table lock, never re-queried after failure. A target
// that is another call's reservation answers -T_E_BUSY.
int handle_dup_to_checked(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec);

// The object at `old` goes to `new_h`, and `old` is a free number, in one hold of
// the table lock: at no moment do two slots name it, and at none does neither. So
// it is allowed for every kind, those whose second handle the alias rules refuse
// among them; that is what it is for (operator vote 219: connect(2) puts a /srv
// connection at the number socket(2) gave). What `new_h` named is closed. Rights go
// along unchanged, close-on-exec is set from `cloexec`, and a call of a peer thread
// already at work on the object goes on. Refusals as handle_dup_to_checked's, less
// -T_E_ACCES.
int handle_move_to(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec);

// Which file a caller means, as SYS_FSTAT tells it.
struct file_ident { u64 devno; u64 qid_path; };

// The two calls above for a caller that says what it replaces: with `new_h` free, or
// naming anything but `want`, the answer is -T_E_STALE and nothing has changed. The look
// and the replacement are one hold of the table lock, so no thread of the Proc can come
// between them (operator vote 234). It is the FILE that is compared, not the open of it,
// and only a Spoor is one: a /srv listener, which SYS_FSTAT answers for too, never is.
int handle_replace_expected(struct Proc *p, hidx_t old, hidx_t new_h, bool cloexec,
                            bool move, const struct file_ident *want);

// #151: read / write a slot's close-on-exec flag. Returns 0 or 1 (get) and 0
// (set) on success; -1 if h is out of range or names a free slot.
//
// A caller that wants an fd born with the flag set does alloc-then-set rather
// than passing it through handle_alloc, which would mean touching ~100 call
// sites for one bit. The window between the two is provably empty: only exec
// consumes the flag, exec's commit waits until it is the Proc's only live
// thread (proc_exec_claim), and the caller IS a live thread mid-syscall that
// cannot commit its exit before its own die-check at the call's end -- no path
// between the alloc and the set reaches one -- so no exec can commit between
// them.
int handle_set_cloexec(struct Proc *p, hidx_t h, bool on);
int handle_get_cloexec(struct Proc *p, hidx_t h);

// #91-follow (non-blocking pipes): O_NONBLOCK is a per-open-file (per-Spoor)
// status flag (CNONBLOCK), not a per-fd one, except on a file whose Dev has read_now
// (a hypha's end): there it is the handle's own, a dup and a fork copy it, and a file
// that comes by a spawn or a claim starts without it. A /srv listener keeps its own.
// set_nonblock sets/clears it (any other kind is a no-op success); get_status_flags reads the access mode (omode & 3)
// + the nonblock bit for F_GETFL. Both return -1 on a bad/closed fd. See
// kernel/handle.c for the lock-domain argument.
int handle_set_nonblock(struct Proc *p, hidx_t h, bool on);
int handle_get_status_flags(struct Proc *p, hidx_t h,
                            int *omode_out, bool *nonblock_out);

// B-3b: everything F_GETFD and F_GETFL report, read under ONE table-lock hold so
// the descriptor flag and the open-file status describe the same occupant of
// the slot (two calls could straddle a peer's close and reuse). `omode` is the
// Spoor's open-time omode word, unmasked (access mode, OTRUNC, OAPPEND); a /srv
// listener reports ORDWR and its flag, any other kind 0 and nonblock false. Returns 0, or -1 for an
// out-of-range or free slot.
struct handle_status {
    bool cloexec;
    u32  omode;
    bool nonblock;
};
int handle_get_status(struct Proc *p, hidx_t h, struct handle_status *out);

// B-3h (ARCH 9.6.11): the Proc owner's entries (struct lock_owner_ent above).
//
// handle_lock_owner_get -- find the Proc's lock owner for c's file and mark it
// in use; with `mint`, create it through c's Dev when there is none (outside the
// table lock; a peer's racing insert is adopted). c learns its file's identity
// first (Dev.lock_ident), so an entry naming the file that took the number of
// c's dead one is not found for it. 0 with *out ref-held, or with *out NULL
// when there is none and `mint` is false; -T_E_NOLCK when c's Dev serves no
// locks or the table is full; -T_E_STALE when c's file has died; else the
// mint's errno. Every 0 with a non-NULL *out pairs with exactly one
// handle_lock_owner_put, whose `granted` says the call's lock was taken. An
// entry no call ever took a lock on holds none, so the put that leaves it
// unused removes it: a slot is spent only on an owner that has locked
// something.
int  handle_lock_owner_get(struct Proc *p, struct Spoor *c, bool mint,
                           struct Spoor **out);
void handle_lock_owner_put(struct Proc *p, struct Spoor *owner, bool granted);

// Retire owner's entry: its fid answered ESTALE, so its file has died. A later
// get never finds it, and the put that leaves it unused removes it. Between a
// get and its put.
void handle_lock_owner_retire(struct Proc *p, struct Spoor *owner);

// Run Dev.lock_sync(how) on every Spoor in p's table that names owner's file.
// May sleep; takes no lock across a sync. A release runs on every one and
// answers 0, unless stop_cancelled and a caught note cancelled one's flush: it
// stops there and answers -T_E_INTR, the mark still set. A take asks that; an
// unlock, which nothing may refuse, does not. An acquire stops at the first
// failure and answers it.
int handle_lock_sync_file(struct Proc *p, struct Spoor *owner, u32 how,
                          bool stop_cancelled);

// Diagnostics: p's live lock-owner entries.
u32  handle_lock_owner_count(struct Proc *p);

// #151: close every handle whose close-on-exec flag is set. Returns the number
// closed. Called from execve AFTER the commit point, for two reasons that pull
// in the same direction: the closes may SLEEP (a Spoor's Dev close hook sends a
// 9P Tclunk), so this cannot run under any lock; and a failed exec must leave
// the process unchanged, so it must not run before the last thing that can fail.
// Linux places do_close_on_exec() after its own point of no return for the
// second reason.
int handle_close_on_exec(struct Proc *p);

#ifdef KERNEL_TESTS
// Type classifiers. Map to specs/handles.tla's TxKObjs / HwKObjs /
// SrvKObjs partitions. kobj_kind_is_transferable returns true for
// Process / Thread / BURROW / Spoor; kobj_kind_is_hw for MMIO / IRQ /
// DMA / Interrupt / PCI; kobj_kind_is_srv for Srv. At most one is true,
// and none is for KOBJ_INVALID, for any out-of-range value, and for the
// two kinds these three do not name: Loom and Account.
bool kobj_kind_is_transferable(enum kobj_kind k);
bool kobj_kind_is_hw(enum kobj_kind k);
bool kobj_kind_is_srv(enum kobj_kind k);

// Per-Proc count of in-use handle slots (linear scan; for tests +
// diagnostics, not perf-critical).
int handle_table_count(const struct HandleTable *t);

// Bounds p's table at `limit` numbers in place of the Proc's own limit, so a
// test can fill one. 0 restores it.
#define HANDLE_TEST_LIMIT 1024
void handle_table_limit_for_test(struct Proc *p, u32 limit);

// p's live handle h in place, or NULL: for a test that owns p.
struct Handle *handle_peek_for_test(struct Proc *p, hidx_t h);

// The block that holds number h exists in p's table.
bool handle_block_present_for_test(struct Proc *p, hidx_t h);

// Runs fn(arg) once, on the thread that next grows p's table, after its page is
// allocated and before it takes the table lock: a peer's turn in that window.
void handle_grow_hook_for_test(struct Proc *p, void (*fn)(void *), void *arg);

// The next page a table of p asks for is refused.
void handle_grow_refuse_for_test(struct Proc *p);
// Disarms both, and says whether either still waited. The test runner asks after every
// test: a hook left armed would act on a later Proc at the same address.
bool handle_grow_disarm_for_test(void);

// The next install of a file at a reserved number is refused, as for want of memory.
void handle_refuse_install_for_test(void);
bool handle_refuse_install_disarm_for_test(void);   // the runner's, after every test

// p's table's install count (struct HandleTable.installs).
u64 handle_table_installs(struct Proc *p);

// Diagnostics — cumulative cache statistics.
u64 handle_total_allocated(void);
u64 handle_total_freed(void);
#endif // KERNEL_TESTS

// One past the highest number p's table has room for now: Linux's max_fds, which
// select() clamps its count to.
u32 handle_table_span(struct Proc *p);

// The next live slot of t at or after *h, with its number in *h; NULL when there
// is none. Under the table lock, or on a table no other thread can reach. A walk
// is `for (hidx_t h = 0; (s = handle_next_live(t, &h)) != NULL; h++)`.
struct Handle *handle_next_live(struct HandleTable *t, hidx_t *h);

// Infallible exec commit, before the image swap. Leaf latches only; descriptor
// removal and wakes follow outside the process-table lock through
// handle_close_on_exec.
void handle_private_exec_latch(struct Proc *p);

#endif // THYLACINE_HANDLE_H
