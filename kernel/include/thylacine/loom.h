// Loom -- a shared-memory ring transport for 9P (the io_uring inversion).
//
// docs/LOOM.md (signed off 2026-06-05). Userspace posts 9P-shaped ops into a
// submission ring living in a shared Burrow; the kernel's #841 elected-reader
// 9P client drives them; R-messages return as completion-queue entries. No new
// opcode namespace -- the opcodes ARE the p9_client_* surface, so the async
// batching layer covers files, /net, /proc, /srv, and devices uniformly.
//
// Spec: specs/loom.tla (TLC-green; gates the impl). Reserves ARCH 28 I-29
// (completion integrity: no lost / double / stale) + I-30 (submit-time
// capability pin). Audit-trigger surface per ARCH 25.4.
//
// This header carries BOTH the userspace ABI (loom_sqe / loom_cqe /
// loom_ring_hdr / loom_params + the opcode/flag constants, mirrored by
// libthyla-rs at Loom-6) AND the kernel-internal `struct Loom` (the KObj_Loom
// object) + its lifecycle. The ABI portion is byte-pinned by _Static_assert; a
// layout change is an ABI break.
//
// Sub-chunk status (LOOM.md 10):
//   Loom-2a (this): the ring substrate -- SYS_LOOM_SETUP (alloc + map the ring
//     Burrow + report geometry), SYS_LOOM_REGISTER(LOOM_REGISTER_HANDLES) (the
//     fixed-handle table), KObj_Loom lifecycle. No op flows yet -- the SQE
//     opcodes + the SQE/CQE flags are reserved ABI, dispatched at Loom-3..5.
//   Loom-2b: the pluggable-completion seam in the 9P engine.
//   Loom-3: SYS_LOOM_ENTER + SQE dispatch + the submit-time pin + CQE post.

#ifndef THYLACINE_LOOM_H
#define THYLACINE_LOOM_H

#include <thylacine/loom_service_abi.h>
#include <thylacine/loom_service_close_queue.h> // reserved AS-0 surface; not enabled
#include <thylacine/loom_service_requests.h>
#include <thylacine/loom_service_engine.h>
#include <thylacine/loom_service_pool.h> // canonical internal extent
#include <thylacine/handle.h>     // rights_t
#include <thylacine/poll.h>       // struct poll_waiter_list (the Loom-4 CQ wait-list)
#include <thylacine/rendez.h>     // struct Rendez (the Loom-4c SQPOLL park)
#include <thylacine/spinlock.h>
#include <thylacine/types.h>

struct Burrow;
struct FidPayer;
struct Spoor;
struct Proc;
struct AddrSpace;
struct loom_pool;
struct loom_pool_bank;
struct loom_slot_table;
struct loom_service_pool_table;
struct loom_service_target_table;
struct loom_service_node_table;
struct SrvServiceTarget;
struct loom_async_op;   // Loom-3: one in-flight async op (defined in kernel/loom.c)
struct loom_chain_op;   // Loom-5b: one held LINK/DRAIN chain entry (defined in kernel/loom.c)

#define LOOM_MAGIC 0x4C4F4F4D52494E47ULL   // "LOOMRING"

// =============================================================================
// Limits.
// =============================================================================

// Max submission-queue entries (must be a power of two). With 4096 entries the
// ring Burrow is ~400 KiB (16 KiB sq-index + 256 KiB sqes + 128 KiB cqes at the
// 2x cq default) -- well within burrow_create_anon's reach.
#define LOOM_MAX_ENTRIES        4096u

// Max registered handles per ring (the "fixed files" analog). Not tied to how
// many handles a Proc may hold: the bound is per-RING cost -- a Proc may hold
// many rings and each registered entry pins a Spoor ref. 64 covers the v1.0
// consumers.
#define LOOM_MAX_REG_HANDLES    64u

// Max registered buffers per ring (the "fixed buffers" / zero-copy analog;
// io_uring IORING_REGISTER_BUFFERS -- Loom-6). A handful suffices for the v1.0
// consumers (Tapestry's triple-buffered framebuffers + an event buffer); 64 is
// generous + cheap (LOOM_MAX_REG_BUFFERS * sizeof(struct loom_reg_buffer) on
// struct Loom).
#define LOOM_MAX_REG_BUFFERS    64u

// =============================================================================
// SQE -- one submission entry (a native 9P op-descriptor). Fixed 64 bytes (one
// cache line; the io_uring SQE size). LOOM.md 7: native descriptor dispatched
// straight to p9_client_<op>. The reserved tail holds opcode-specific fields
// carved in at Loom-3..5 (walk name slices, create mode/gid, ...) without an
// ABI break.
// =============================================================================

struct loom_sqe {
    u8  opcode;          // LOOM_OP_*
    u8  flags;           // LOOM_SQE_* (LINK / DRAIN / CQE_SKIP / MULTISHOT)
    u16 _resv0;
    u32 handle_idx;      // registered-handle index, or LOOM_HANDLE_RAW
    u64 offset;          // op offset (read / write / readdir)
    u32 len;             // op length / count
    u32 buf_idx_or_off;  // registered-buffer index or in-ring offset (Loom-6)
    u64 user_data;       // correlation token (echoed verbatim in the CQE)
    u64 _resv1[4];       // opcode-specific / future
};

_Static_assert(sizeof(struct loom_sqe) == 64, "loom_sqe ABI pinned at 64 bytes");
_Static_assert(__builtin_offsetof(struct loom_sqe, opcode) == 0, "opcode at 0");
_Static_assert(__builtin_offsetof(struct loom_sqe, user_data) == 24, "user_data at 24");

// Per-opcode SQE field usage (Loom-6). The buffer-backed ops carry a
// registered-buffer reference; the reserved tail names the buffer sub-offset
// without an ABI break (the field already exists). Every one requires
// buf_off + len <= the registered buffer's length (bounds-checked at submit
// against the kernel snapshot -- never re-read from the shared ring), so a
// short or hostile descriptor can never drive an out-of-bounds copy.
//
//   LOOM_OP_READ (6a):  handle_idx = registered file fid; offset = FILE offset;
//                  len = byte count; buf_idx_or_off = registered-buffer index;
//                  _resv1[0] = byte offset WITHIN that registered buffer.
//                  The reply data is copied INTO buffer[buf_off .. buf_off+len);
//                  the CQE result is the byte count actually read.
//   LOOM_OP_WRITE (6a): same fields; the data is copied FROM buffer[buf_off ..
//                  buf_off+len) onto the wire; the CQE result is the accepted
//                  count.
//   LOOM_OP_READDIR (6b): same shape as READ -- offset = the directory read
//                  offset; the dirent byte stream is copied INTO the buffer;
//                  result = bytes placed (the consumer parses dirents). len is
//                  the requested/dest byte count.
//   LOOM_OP_READLINK (6b): handle_idx = symlink fid; buf_idx_or_off + _resv1[0]
//                  + len name the dest slice; the link target is copied INTO it
//                  (truncated to len); result = bytes placed.
//   LOOM_OP_GETATTR (6b): handle_idx = fid; offset = request_mask (P9_GETATTR_*);
//                  the dest slice receives a `struct p9_attr` record (160 bytes;
//                  len should be >= that for a full record -- a shorter dest
//                  truncates, never overruns); result = bytes placed.
//   LOOM_OP_STATFS (6b): handle_idx = fid; the dest slice receives a
//                  `struct p9_statfs` record (64 bytes); result = bytes placed.
//
// The read-shaped 6b ops require RIGHT_READ on the registered handle (the
// SYS_FSTAT gate); WRITE requires RIGHT_WRITE. The GETATTR / STATFS output
// layout IS struct p9_attr / struct p9_statfs (pinned by _Static_assert in
// loom.c; the native libthyla_rs::loom side mirrors them at Loom-6d).
//
// Metadata-MUTATION ops (Loom-6b-2). Each reads its name(s) FROM the pinned
// buffer region (the WRITE-payload discipline) -- `len` is the TOTAL region
// span the kernel bounds-checks + pins, and the build thunk reads names within
// it. The per-op scalars ride the reserved tail; the two-fid ops name a SECOND
// registered handle uniformly in LOOM_SQE_FID2 (= _resv1[3]). Each mirrors the
// kernel-syscall handle-rights gate for the equivalent op (RIGHT_WRITE on a
// mutated directory / file). All are single-shot + scalar-result (0 success /
// -errno); the create ops drop the returned qid at v1.0.
//
// The six CHILD-mutation ops (MKDIR, MKNOD, SYMLINK, UNLINKAT, RENAMEAT, LINK)
// also run the DAC at submit, LOOM.md 8.5.1. A directory handle's RIGHT_WRITE is
// hollow when it is O_PATH, and the kernel is the only rwx enforcer, so:
//   - each mutated directory must grant the ring's creator W|X (RENAMEAT: both;
//     LINK: the one the link lands in); -EACCES otherwise, -EIO with no stat;
//   - an SQPOLL ring refuses them, -EOPNOTSUPP (the kthread never blocks on a
//     stat RPC);
//   - a create's gid of 0 means the creator's primary group; any other must be
//     a group the creator is in, or it must hold CAP_HOSTOWNER / CAP_CHOWN;
//     -EACCES otherwise, -EINVAL above u32. The wire carries the resolved gid;
//   - a create's mode crosses as its rwx bits only (MKNOD keeps its type), as
//     the sync create's `perm & 0777`;
//   - each child name follows sys_copy_name's rule (1..255 bytes, no '/'
//     or NUL, not "." or ".."; SYMLINK's target is a path), -EINVAL before any
//     stat, checked on a kernel copy the build then sends;
//   - the directory is the one that SYS_WALK_CREATE, SYS_UNLINK and SYS_RENAME
//     would take: what is mounted on the handle's, and in a union the member that
//     takes creates or holds the name. All that is asked here is asked of it. A
//     mounted directory of another Dev than 9P answers -EOPNOTSUPP, a mounted
//     server that went -ENODEV, and a RENAMEAT or UNLINKAT beside a thread that
//     never stops changing the mounts -EBUSY. An op on a mounted directory holds
//     one fid of the program's share (a RENAMEAT up to two) until it is reaped;
//     with none left it answers -EMFILE.
// LCREATE joins them when it is dispatched (it creates a child too).
//
//   LOOM_OP_SETATTR:  handle_idx = file fid (RIGHT_WRITE); the pinned region is
//                  a `struct p9_setattr` (len >= sizeof, 56 bytes) the build
//                  reads as the input.
//   LOOM_OP_UNLINKAT: handle_idx = dir fid (RIGHT_WRITE); region = the name
//                  (len = name_len); offset = flags (P9_UNLINK_AT_REMOVEDIR).
//   LOOM_OP_MKDIR:    handle_idx = dir fid (RIGHT_WRITE); region = name;
//                  _resv1[1] = mode; _resv1[2] = gid.
//   LOOM_OP_MKNOD:    handle_idx = dir fid (RIGHT_WRITE); region = name;
//                  _resv1[1] = mode; _resv1[2] = major; _resv1[3] = minor;
//                  offset = gid.
//   LOOM_OP_SYMLINK:  handle_idx = dir fid (RIGHT_WRITE); region = name ++
//                  symtgt (len = total span); _resv1[1] = name_len (the split,
//                  <= len); symtgt = region[name_len .. len); _resv1[2] = gid.
//   LOOM_OP_RENAMEAT: handle_idx = olddir fid (RIGHT_WRITE); _resv1[3] = newdir
//                  fid (RIGHT_WRITE); region = oldname ++ newname (len = span);
//                  _resv1[1] = oldname_len (<= len); newname = region[oldname_len
//                  .. len). The two directories that the op takes must be in one
//                  9P session, -EXDEV otherwise, whichever sessions the handles are of.
//   LOOM_OP_LINK:     handle_idx = dir fid (RIGHT_WRITE, where the link lands);
//                  _resv1[3] = source fid (RIGHT_READ); region = the link name
//                  (len = name_len). The directory that the op takes and the file
//                  must be in one 9P session, -EXDEV otherwise.
//
// NOT YET DISPATCHED (post-6b): the fid-lifecycle / direct-descriptor ops
// (LOOM_OP_WALK / LOPEN / LCREATE / CLUNK) mint, open, or release a fid. Our
// registered handles wrap ALREADY-OPEN fids, so these need a registered-slot
// install/release surface (the io_uring direct-descriptor analog) + their own
// audit -- a documented seam (LOOM.md, task #916). LOOM_OP_WIRE_PASSTHROUGH
// stays reserved. All post -ENOSYS until their sub-chunk lands.
#define LOOM_SQE_BUF_OFF(sqe)  ((sqe)->_resv1[0])

// The second registered-handle index for the two-fid mutation ops (RENAMEAT
// newdir, LINK source). Uniform across both so the submit path reads it from
// one place; ignored for every single-fid op (which may reuse _resv1[3] for an
// unrelated scalar, e.g. MKNOD's minor -- the field is opcode-tagged).
#define LOOM_SQE_FID2(sqe)     ((u32)(sqe)->_resv1[3])

// =============================================================================
// CQE -- one completion entry. 16 bytes. result >= 0 = byte count / packed qid
// / 0; result < 0 = -errno (the Rlerror passthrough, mapped by the client's
// existing errno convention).
// =============================================================================

struct loom_cqe {
    u64 user_data;       // echoed from the submitting SQE
    s32 result;          // >= 0 success payload; < 0 = -errno
    u32 flags;           // LOOM_CQE_* (LOOM_CQE_MORE for multishot)
};

_Static_assert(sizeof(struct loom_cqe) == 16, "loom_cqe ABI pinned at 16 bytes");
_Static_assert(__builtin_offsetof(struct loom_cqe, user_data) == 0, "user_data at 0");
_Static_assert(__builtin_offsetof(struct loom_cqe, result) == 8, "result at 8");

// =============================================================================
// Ring header -- the shared control words, at offset 0 of the ring Burrow. The
// head/tail pairs are the wait/wake state machine specs/loom.tla models (ring
// TOCTOU; CQ back-pressure). 64 bytes (one cache line).
//
// Ownership (single-producer / single-consumer per ring):
//   sq_tail -- USER writes (produces SQEs); kernel reads.
//   sq_head -- KERNEL writes (consumes SQEs); user reads.
//   cq_tail -- KERNEL writes (posts CQEs); user reads.
//   cq_head -- USER writes (reaps CQEs); kernel reads.
// Indices are free-running u32; the live slot is `index & mask`. A side only
// ever advances its own producer/consumer word, so no torn cross-write.
// =============================================================================

struct loom_ring_hdr {
    u32 sq_head;         // kernel-owned: consumed (kernel advances)
    u32 sq_tail;         // user-owned:   produced (user advances)
    u32 sq_mask;         // sq_entries - 1 (immutable; set at setup)
    u32 sq_entries;      // immutable
    u32 cq_head;         // user-owned:   reaped (user advances)
    u32 cq_tail;         // kernel-owned: posted (kernel advances)
    u32 cq_mask;         // cq_entries - 1 (immutable)
    u32 cq_entries;      // immutable
    u32 flags;           // LOOM_RING_* runtime flags (SQ_NEED_WAKEUP -- Loom-4)
    u32 dropped;         // SQEs dropped (invalid index) -- diagnostics (Loom-3)
    u32 overflow;        // CQEs that could not post (CQ full) -- back-pressure
    u32 _pad[5];
};

_Static_assert(sizeof(struct loom_ring_hdr) == 64, "loom_ring_hdr pinned at 64 bytes");
_Static_assert(__builtin_offsetof(struct loom_ring_hdr, sq_head) == 0, "sq_head at 0");

// =============================================================================
// loom_params -- the SYS_LOOM_SETUP in/out struct. `flags` is IN (the
// LOOM_SETUP_* the caller requests). Everything else is OUT (the kernel fills
// the resulting geometry so userspace can map the regions). 88 bytes.
// =============================================================================

struct loom_params {
    u32 flags;           // IN: LOOM_SETUP_*; OUT: echoed
    u32 sq_entries;      // OUT: actual (power-of-two rounded)
    u32 cq_entries;      // OUT: 2 * sq_entries by default
    u32 ring_size;       // OUT: total mapped bytes (page-rounded)
    u64 ring_va;         // OUT: base user-VA of the mapped ring Burrow
    u32 hdr_off;         // OUT: byte offsets within the ring
    u32 sq_array_off;
    u32 sqe_off;
    u32 cqe_off;
    u32 sq_array_size;   // OUT: byte sizes of each region
    u32 sqe_size;
    u32 cqe_size;
    u32 _resv0;
    u64 _resv1[4];
};

_Static_assert(sizeof(struct loom_params) == 88, "loom_params ABI pinned at 88 bytes");
_Static_assert(__builtin_offsetof(struct loom_params, ring_va) == 16, "ring_va at 16");

// =============================================================================
// loom_buf_reg -- one SYS_LOOM_REGISTER(LOOM_REGISTER_BUFFERS) array element
// (Loom-6; the io_uring iovec analog). Userspace passes an array of these (an
// in-ring or scratch buffer of `n` entries); the kernel resolves each `va`
// range to its backing anonymous Burrow, validates the range lies within one
// RW VMA, and pins the Burrow (#847 handle_count) for the registration's
// lifetime. The pinned Burrow's contiguous direct-map base is the zero-copy
// payload region. 16 bytes.
// =============================================================================
struct loom_buf_reg {
    u64 va;              // base user-VA of the buffer (within one anon RW VMA)
    u64 len;             // byte length (the whole registered region)
};

_Static_assert(sizeof(struct loom_buf_reg) == 16, "loom_buf_reg ABI pinned at 16 bytes");
_Static_assert(__builtin_offsetof(struct loom_buf_reg, va) == 0, "va at 0");

// =============================================================================
// Opcodes -- the p9_client_* surface (LOOM.md 8.3). Defined now as the fixed
// ABI; dispatched at Loom-3..5. LOOM_OP_WIRE_PASSTHROUGH is the reserved seam
// (designed, NOT implemented at v1.0 -- LOOM.md 7).
// =============================================================================

enum {
    LOOM_OP_NOP        = 0,    // no-op; completes with result 0 (Loom-3 smoke)
    LOOM_OP_WALK       = 1,
    LOOM_OP_LOPEN      = 2,
    LOOM_OP_LCREATE    = 3,
    LOOM_OP_READ       = 4,
    LOOM_OP_WRITE      = 5,
    LOOM_OP_GETATTR    = 6,
    LOOM_OP_SETATTR    = 7,
    LOOM_OP_READDIR    = 8,
    LOOM_OP_FSYNC      = 9,
    LOOM_OP_CLUNK      = 10,
    LOOM_OP_RENAMEAT   = 11,
    LOOM_OP_UNLINKAT   = 12,
    LOOM_OP_MKDIR      = 13,
    LOOM_OP_SYMLINK    = 14,
    LOOM_OP_LINK       = 15,
    LOOM_OP_MKNOD      = 16,
    LOOM_OP_READLINK   = 17,
    LOOM_OP_STATFS     = 18,
    LOOM_OP_WIRE_PASSTHROUGH = 19,  // RESERVED -- not implemented at v1.0
    LOOM_OP_COUNT      = 20,
};

// SQE flags (LOOM.md 8.3). Reserved ABI; LINK/DRAIN/CQE_SKIP at Loom-5,
// MULTISHOT at Loom-5.
#define LOOM_SQE_LINK       (1u << 0)   // the next SQE runs after this one
#define LOOM_SQE_DRAIN      (1u << 1)   // wait for all prior ops before this one
#define LOOM_SQE_CQE_SKIP   (1u << 2)   // suppress this op's CQE on success
#define LOOM_SQE_MULTISHOT  (1u << 3)   // one SQE -> many CQEs (accept loop)

// CQE flags. LOOM_CQE_MORE: more completions for this SQE follow (multishot).
// LOOM_CQE_F_NOTIF: this is the NOTIFICATION CQE of a two-CQE F_NOTIF zero-copy
// send (Weft-5; weft.tla) -- the registered buffer is now reusable. A *true* ZC
// send posts a RESULT CQE (LOOM_CQE_MORE = "queued"; a notification follows) then,
// once the LAST of {netd stack, NIC DMA, peer ACK} releases, this NOTIFICATION
// CQE (the I-30 buffer pin dropped at notification-terminal, never op-terminal).
// AS-BUILT REALIZATION (Weft-6c-1): a weft WRITE is a zero-copy send across the
// guest<->netd boundary, but at v1.0 netd's h_weftio COPIES the ring into its
// socket buffer, so the slice is reusable the instant Rweftio returns -- the
// io_uring SEND_ZC "copied" path: a SINGLE terminal CQE (no LOOM_CQE_MORE) is the
// reusability signal, and LOOM_CQE_F_NOTIF is NOT posted (there is no deferral).
// The consumer checks LOOM_CQE_MORE: clear => reusable now (v1.0); set => wait for
// the F_NOTIF CQE (the v1.x deferred path, which needs a netd-holds-the-page TX
// path + a netd->kernel holder-clear channel). The flag stays reserved + forward-
// compatible; the native consumer's wait-for-reusable logic is identical either way.
#define LOOM_CQE_MORE       (1u << 0)
#define LOOM_CQE_F_NOTIF    (1u << 1)

// handle_idx sentinel: the op carries a raw (path-resolved at submit) target
// rather than a registered-handle index. Reserved; v1.0 uses registered
// handles only.
#define LOOM_HANDLE_RAW     0xFFFFFFFFu

// Ring runtime flags (loom_ring_hdr.flags). SQ_NEED_WAKEUP: the SQPOLL thread
// idled; userspace must SYS_LOOM_ENTER to wake it (Loom-4). A program that goes by
// the flag loads it after its sq_tail (or cq_head) store is visible: both sequentially
// consistent, or a full fence between them. A release store and an acquire load are not
// enough: from ARMv8.3 a compiler may let the load (LDAPR) pass the store.
#define LOOM_RING_SQ_NEED_WAKEUP  (1u << 0)

// =============================================================================
// SYS_LOOM_SETUP flags. Reserved ABI; each rejected until its sub-chunk lands
// (Loom-2a accepts flags == 0 only).
// =============================================================================
#define LOOM_SETUP_SQPOLL   (1u << 0)   // start a cpu_pinned-able poll-thread (Loom-4)
#define LOOM_SETUP_CQSIZE   (1u << 1)   // caller-chosen cq size (later)
#define LOOM_SETUP_VALID    (LOOM_SETUP_SQPOLL | LOOM_SETUP_CQSIZE)

// =============================================================================
// SYS_LOOM_ENTER flags (Loom-3). The wait is driven by min_complete; NONBLOCK
// suppresses it. GETEVENTS is the io_uring-compat "wait" signal, accepted but
// informational at v1.0 (min_complete drives the wait).
// =============================================================================
#define LOOM_ENTER_GETEVENTS  (1u << 0)   // wait for min_complete (informational)
#define LOOM_ENTER_NONBLOCK   (1u << 1)   // never block; reap only what is posted
#define LOOM_ENTER_VALID      (LOOM_ENTER_GETEVENTS | LOOM_ENTER_NONBLOCK)

// SYS_LOOM_REGISTER ops.
enum {
    LOOM_REGISTER_HANDLES = 0,   // install 9P files into the fixed table
    LOOM_REGISTER_BUFFERS = 1,   // pin Burrow regions for zero-copy payload (Loom-6)
};

// =============================================================================
// Kernel-internal: the KObj_Loom object.
// =============================================================================

// One registered-handle table slot (the "fixed file" analog; LOOM.md 8.1).
// The held Spoor ref + the rights snapshot are the I-30 substrate: the
// dispatch (Loom-3) resolves (client, fid) from `spoor` at submit and the held
// ref pins the object for the op's lifetime; `rights` is the snapshot the
// submit-time gate reads. `spoor == NULL` => empty slot.
struct loom_reg_handle {
    struct Spoor *spoor;
    rights_t      rights;
};

// One registered-buffer table slot (Loom-6; the "fixed buffer" / zero-copy
// analog). `burrow` is an INDEPENDENT handle_count ref (burrow_ref) on the
// anonymous Burrow that backs the registered VA range -- the #847 dual-refcount
// keeps the pages alive even after userspace munmaps the VA. `kva` is the
// kernel direct-map base of the registered slice (stable: a BURROW_TYPE_ANON
// Burrow is one contiguous alloc_pages chunk), `len` its byte length. A
// data-path op (READ / WRITE) resolves buf_idx -> this slot at submit, takes
// its OWN burrow_ref (the I-30 buffer pin held for the op's lifetime), and
// bounds-checks its slice against `len`. `burrow == NULL` => empty slot. `hold`
// is what the pin costs the registering Proc's account, shared by the slot and
// every op that pinned the buffer through it: a re-register can empty the slot
// while an op still keeps the pages.
struct loom_reg_buffer {
    struct Burrow      *burrow;
    u8                 *kva;
    struct retain_hold *hold;
    u32                 len;
    u32                 _pad;
};

#include <thylacine/loom_service_fixed.h>

struct Loom {
    u64                  magic;        // LOOM_MAGIC; offset 0 (SLUB-free UAF defense)
    int                  refcount;     // atomic ACQ_REL; 1 at create (the handle's ref)
    spin_lock_t          lock;         // protects reg[] + reg_buf[]/n_reg_buf + cq_tail + sq_head + inflight_ops + async_inflight + chain/chain_tail/chain_len (geometry is immutable post-setup); cq_waiters carries its OWN lock
    u32                  _pad;
    struct Burrow       *ring;         // the SQ/CQ ring Burrow (handle_count ref held)
    u8                  *ring_kva;     // kernel direct-map base of `ring` (stable for life)
    // #130: the I-32 charge ledger. `owner`/`owner_pid` are the Proc
    // SYS_LOOM_SETUP charged (see loom_owner_live for why the pointer is safe
    // and why the pid backstops it). All three are set once at setup -- in the
    // as->lock hold that charges and maps the ring, before anything can fail
    // after it -- and never mutated: a Loom cannot change hands. A private ring
    // never binds them (its charge is recorded on its ring at creation).
    //
    // #132: `ring_pages` is now INFORMATIONAL ONLY. The settle amount comes from
    // the Burrow's own charge record (burrow_unref_settled), because a pin this
    // Loom holds is not necessarily a region this owner paid for -- a registered
    // buffer may be a weft ring the SHARER paid for. Kept because it is the
    // charge as billed, which is worth having in a dump; do NOT reintroduce it
    // as a refund amount.
    struct Proc         *owner;
    int                  owner_pid;   // matches struct Proc.pid's type
    u32                  ring_pages;  // informational since #132 -- not a refund source
    // LOOM.md 8.5.1: the identity the directory-mutation ops are perm_checked
    // against -- the creating Proc, read LIVE at each submit (so a legate's caps
    // count only while its scope holds them). Stamped by SYS_LOOM_SETUP right
    // after loom_create, BEFORE the handle publishes, so no submit can precede
    // it. Not `owner`: that names who PAID, a ledger fact, and an authority must
    // not be read off a ledger. Sound without a ref: KObj_Loom is
    // non-transferable, so every submitter is a thread of this Proc. Validated
    // at use (magic + pid) like `owner`; NULL (a kernel-internal Loom) fails
    // those ops closed.
    struct Proc         *ident;
    int                  ident_pid;
    // Geometry (immutable after loom_create). Mirrors loom_params.
    u32 sq_entries;
    u32 cq_entries;
    u32 hdr_off;
    u32 sq_array_off;
    u32 sqe_off;
    u32 cqe_off;
    u32 sq_array_size;
    u32 sqe_size;
    u32 cqe_size;
    u32 ring_size;
    u32 receipt_off;  // optional paired32-byte CQ receipts; zero for legacy rings
    u32 receipt_size;
    // Non-NULL only for internally admitted private owners. Immutable until
    // retirement; the exact image pin outlives both the creator and the fd, so
    // the refund at retirement names an AddrSpace and never a Proc pointer.
    struct AddrSpace *service_as;
    // Private-only, one separately charged buddy page; identity/borrow ledger.
    struct loom_slot_table *service_slots;
    struct loom_service_pool_table *service_pools;
    struct loom_service_target_table *service_targets;
    struct loom_service_node_table *service_nodes; // separately charged buddy page
    struct loom_service_engine *service_engine; // separately charged buddy page
    struct loom_request_table service_requests; // CQ-sized precharged terminal storage
    struct loom_private_fixed *service_fixed; // exact accepted fixed extents, under lock
    u32 service_fixed_settling; // physical drops outside Ll, still local borrows
    u32 service_fixed_count; // bounded by existing CQ terminal-obligation capacity
    u64 service_creator;
    // The creator's fid payer, its walks' (ARCH 21.12 part 5): set at the first
    // WALK's prepare, a reference held until loom_free, since the executor builds
    // after the submitting call returns.
    struct FidPayer *service_fid_payer;
    u32 service_metadata_pages;
    bool service_closing;              // serialized with result commit by lock
    u64 service_close_visits; // Q-locked diagnostic, never a reclamation deadline
    struct loom_close_work service_close_work; // Q-locked; one root until DONE
    struct Loom *service_retire_next;  // preadmitted last-reference queue link
    // Kernel-PRIVATE authoritative completion-queue tail (under `lock`). The
    // shared `loom_ring_hdr.cq_tail` is a userspace-READABLE mirror; loom_post_cqe
    // computes its write index from THIS + the private `cq_entries` mask, NEVER
    // from the shared header (which userspace can corrupt -> an OOB kernel write).
    u32 cq_tail;
    // Bumped under `lock` (loom_drive_moved_locked) by every CQE post on a
    // public ring (a private ring has no drive_gen waiter), every
    // completion's state update (a re-arm flagged, a chain result, an op
    // terminal), every op that goes in flight (a submit's link, a re-arm
    // claimed), and everything that comes back and an admission check counts (a
    // reservation, an op, a held-op entry). A waiter that read it before driving
    // the ring and finds it moved when it would sleep re-drives instead: a
    // sibling's submit can put an op on a client the waiter has not hooked, and
    // what this one was refused for may be there now (LOOM.md 8.6). Read lock-free (acquire) at a waiter's loop top.
    u32 drive_gen;
    // Loom-3. Kernel-PRIVATE authoritative submission-queue head (under `lock`):
    // the SQ-index ring slot the kernel consumes next. The shared
    // loom_ring_hdr.sq_head is a userspace-READABLE mirror; the consume index is
    // computed from THIS + the private sq_entries mask, NEVER the shared header
    // (the SA-1 discipline generalized to the SQ -- a userspace-corrupted
    // sq_head/sq_mask must not drive the kernel's read index).
    u32 sq_head;
    // In-flight async ops (Loom-3). Singly-linked via loom_async_op.next; mutated
    // under `lock` (submit links, reap/quiesce unlink). async_inflight counts the
    // submitted-not-yet-terminal ops -- when it is 0 a SYS_LOOM_ENTER wait knows
    // no more completions can arrive. The loom owns each op; loom_free quiesces
    // any still in flight (the #898 abandon-before-free).
    struct loom_async_op *inflight_ops;
    u32                   async_inflight;
    // The ops themselves: cq_entries of them in single pages, made with the ring and
    // charged with it (loom_op_pages). With none free nothing is dispatched and the
    // drain leaves the SQE where it is. `op_free` under `lock`; `op_pages` immutable,
    // NULL for a private ring.
    struct loom_op_page  *op_pages;
    struct loom_async_op *op_free;
    // Exact concurrent admission (the Loom-5 audit F2 residual, closed with
    // LOOM.md 8.5.1): SQEs a driver has CONSUMED (or a chain entry it has
    // CLAIMED) whose CQE slot is reserved but not yet counted by cq_ready (posted)
    // or async_inflight (in flight). Without it a driver between consume and
    // dispatch is invisible to a sibling's admission, so the two over-admit and
    // loom_post_cqe's full-CQ guard drops a completion (I-29) -- and the 8.5.1
    // parent stat can hold a driver in that gap for a whole wire RPC. ++ in the
    // same `lock` hold as the room check, -- once the op's disposition landed.
    u32                   admitting;
    // Loom-5 (specs/loom_multishot.tla): count of ops in the MORE-pending re-arm
    // state (op->rearm == true) -- a multishot op that posted a MORE shot and is
    // awaiting re-issue. Mutated under `lock` (++ in loom_async_complete, -- in
    // loom_rearm_pending when an op is claimed for re-arm), but READ LOCK-FREE by
    // the SQPOLL park cond (which cannot take `lock`): a non-zero count with CQ
    // room means the kthread has deferred re-arm work, so it must NOT stay parked
    // on a reap-only wake (the back-pressure-resume liveness). Atomic for the
    // cross-lock read.
    u32                   rearm_pending;
    // Loom-5b (specs/loom_order.tla): the LINK/DRAIN held-submission chain. An
    // ordering-relevant SQE (LINK or DRAIN set, or any SQE consumed while the
    // chain is already non-empty) is enqueued HELD here instead of dispatched
    // immediately; loom_admit_chain walks head->tail and dispatches each entry
    // once its ordering gates open (a linked successor after its predecessor is
    // done ok; a drain barrier after all prior are done), cancelling the rest of
    // a chain when a link member fails (each cancelled op posts exactly one
    // -ECANCELED CQE -- EveryDoneOpPosted). The entries are the ring's own, cq_entries
    // of them, made with it and charged with it (loom_chain_pages), so a held burst
    // takes no memory: with none free the drain leaves the SQE where it is. All of it
    // is mutated under `lock`. chain_tail gives O(1) append. Invariants LinkOrdered / DrainOrdered /
    // EveryDoneOpPosted / NoOrphanCancel.
    struct loom_chain_op *chain;
    struct loom_chain_op *chain_tail;
    u32                   chain_len;
    u32                   chain_gen;    // counts the times entries went back to the ring
    // A LINK binds the next SQE of the ring, whenever that is taken. When the entry of the
    // last one taken goes back first, this is what its successor has to know: it failed.
    bool                  link_failed;
    // The program's cq_head as the last ENTER found it: room no kernel event made.
    u32                   cq_head_seen;
    struct loom_chain_op *chain_pool;   // the block; NULL for a private ring
    struct loom_chain_op *chain_free;
    // Loom-4 (LOOM.md 8.6): the CQ wait-list. A thread in SYS_LOOM_ENTER with
    // min_complete >= 1 that finds a sibling thread already holding the elected-
    // reader role installs a poll_waiter here and sleeps; loom_post_cqe wakes the
    // list after publishing a CQE (the SQPOLL kthread / a peer ENTER's demux is
    // the producer). The list owns its own lock -- the register-then-observe
    // discipline is poll.tla's (object lock = l->lock for the readiness sample;
    // the list lock serializes the hook walk). Lock order: l->lock -> cq_waiters
    // list -> rendez -> cpu_sched (the poll.h global order, with
    // l->lock as the "object"). specs/loom.tla: CqWaitRegister / PostCqe-wake /
    // CqWaitCommitOrSleep; invariants CqFlagTracksCq + NoMissedCqWake (I-9 on the
    // CQ wait-list) + NoStrandedWaiter + CqWaitFlagSound.
    struct poll_waiter_list cq_waiters;
    // cq_waiters' walk, owed past a 9P client's lock (poll.h): an async op's
    // completion posts its CQE under the client's c->lock. The Loom is the
    // record's WAIT owner -- nothing references it from the op -- so loom_free
    // awaits it once every op is abandoned.
    struct poll_deferred    cq_owed;
    // Loom-4c (LOOM.md 8.6): the SQPOLL poll-thread. NULL unless the ring was
    // set up with LOOM_SETUP_SQPOLL. A per-ring kproc() kthread (the console_mgr
    // precedent) that drains the SQ + drives the elected reader so steady-state
    // submission is zero-syscall. The Loom OWNS the kthread: loom_free sets
    // `sqpoll_stopping`, wakes `sqpoll_park`, and JOINS (BLOCKS on `sqpoll_join`
    // until `sqpoll_exited`, then thread_free) BEFORE freeing the ring -- the
    // join is a SLEEP, never a spin: it runs inside a syscall body, and a
    // syscall body is non-preemptible (`Thread.in_syscall`, ARCH 8.1), so a
    // spin there can never yield the CPU to the very kthread it waits on --
    // at -smp 1 that is a guaranteed hang. Servicing an interrupt is not
    // scheduling a thread. The kthread only ever touches
    // the still-allocated `struct Loom`, guaranteed by the join (the kthread
    // holds NO loom ref; a ref would deadlock loom_free's join). `sqpoll` is set
    // once at setup (before the handle is returned to userspace) and never
    // rewritten while alive. `sqpoll_stopping` / `sqpoll_exited` are the
    // single-writer flags of the join handshake (release/acquire paired). The
    // kthread reads only over a ready stream and parks on readiness hooks
    // (LOOM.md 8.6), so its pump never waits in a recv and the stop's wake
    // reaches its park. Nor does a reap's last reference wait for a server: a
    // last reference never does (Dev.close), so its Tclunk goes to the closer
    // where it would wait for a tag or ring space (ARCH 8.8.1.1), and a staged
    // write-behind run goes to the closer as a close job (ARCH 7.9.1 part C).
    // The join's bound is the kthread's own work.
    struct Thread          *sqpoll;          // the kthread (NULL = no SQPOLL)
    bool                    sqpoll_stopping; // loom_free sets (release); kthread reads (acquire)
    bool                    sqpoll_exited;   // kthread sets at terminal (release); joiner reads (acquire)
    struct Rendez           sqpoll_park;     // kthread parks here when idle; woken by ENTER / stop
    struct Rendez           sqpoll_join;     // the JOINER sleeps here; woken by the kthread's terminal
    // The fid-lift audit F1 charge: the kthread counts against the CREATING
    // Proc's thread budget, settled against `owner` -- which setup binds with
    // the ring's page charge, BEFORE it can take this one, so a charged thread
    // always has a payer. `sqpoll_charged` keys the uncharge (set iff the
    // charge succeeded, whether or not the kthread then started), so every
    // unwind path settles the budget exactly once, in loom_free.
    bool                    sqpoll_charged;
    // The registered-handle table.
    struct loom_reg_handle reg[LOOM_MAX_REG_HANDLES];
    // Loom-6: the registered-buffer table (zero-copy payload). `n_reg_buf` is
    // the count of valid slots [0..n_reg_buf); resolve + (re)install + the
    // per-op pin all run under `l->lock`. Like reg[], a re-register clunks the
    // prior pins OUTSIDE the lock.
    struct loom_reg_buffer reg_buf[LOOM_MAX_REG_BUFFERS];
    u32                    n_reg_buf;
};

_Static_assert(__builtin_offsetof(struct Loom, magic) == 0,
               "magic at offset 0 -- SLUB freelist write on free clobbers it "
               "(use-after-free defense, mirrors struct Burrow / struct Spoor)");

// Create a Loom ring sized for `sq_entries` (power-of-two, 1..LOOM_MAX_ENTRIES)
// + `cq_entries` (power-of-two, >= sq_entries, <= 2*LOOM_MAX_ENTRIES).
// Allocates the ring Burrow (handle_count = 1, held by the returned Loom),
// computes + stamps the geometry into the ring header, refcount = 1. Does NOT
// map the ring into any address space -- SYS_LOOM_SETUP's handler does that.
// Returns NULL on bad args / OOM. `exempt` is the creator's I-32 exemption:
// the ring is a user allocation, refused past the user pool unless exempt.
struct Loom *loom_create(u32 sq_entries, u32 cq_entries, bool exempt);
// The pages of the ring's held-op entries, which its creator is charged beside the ring's.
u32 loom_chain_pages(const struct Loom *l);
// The same of its ops.
u32 loom_op_pages(const struct Loom *l);
#ifdef KERNEL_TESTS
bool loom_idle_for_test(struct Loom *l);
void loom_no_op_hook_for_test(void (*hook)(struct Loom *));
void loom_reap_for_test(struct Loom *l);
void loom_look_hook_for_test(void (*hook)(struct Loom *));
u64  loom_look_steps_for_test(void);
void loom_chain_mark_for_test(struct Loom *l, u32 nth, bool done);
#endif
#ifdef KERNEL_TESTS
// Internal layout constructor for the private service owner. Geometry only:
// no identity, charge, mapping, authority or public setup-feature activation.
struct Loom *loom_create_with_receipts(u32 sq_entries, u32 cq_entries, bool exempt);


// Internal empty private owner; public setup remains disabled. Captures the
// caller's live, exclusively owned image and reserves all base storage charges.
// Caller retains p and its image throughout construction. No scopes, registered
// buffers or worker are admitted until their private engine is qualified.
struct Loom *loom_create_private(struct Proc *p, u32 sq, u32 cq, bool receipts);
#endif // KERNEL_TESTS
// The same, reporting a refusal: -EINVAL (geometry/Proc), -EBUSY (address space
// shared, or its private-ring guard count exhausted), -ENOMEM (budget or
// allocation), -EAGAIN (the retirer is not up yet). *why is 0 on success.
struct Loom *loom_create_private_why(struct Proc *p, u32 sq, u32 cq, bool receipts,
                                     int *why);
#ifdef KERNEL_TESTS
// One-shot test seam: the next loom_create_private treats its ring layout
// allocation as failed. Sound only while the in-kernel fixture is that
// function's sole caller; rescope it before any concurrent or engine caller.
void loom_private_layout_fault_arm_for_test(void);
void loom_private_layout_fault_disarm_for_test(void);
bool loom_private_layout_fault_armed_for_test(void);
// Refuse the slot page instead; same sole-caller restriction and consumed even
// on an early refusal, before charge or allocation.
void loom_private_slots_fault_arm_for_test(void);
void loom_private_slots_fault_disarm_for_test(void);
bool loom_private_slots_fault_armed_for_test(void);
void loom_private_pools_fault_arm_for_test(void);
void loom_private_pools_fault_disarm_for_test(void);
bool loom_private_pools_fault_armed_for_test(void);
void loom_private_targets_fault_arm_for_test(void);
void loom_private_targets_fault_disarm_for_test(void);
bool loom_private_targets_fault_armed_for_test(void);
void loom_private_engine_fault_arm_for_test(void);
void loom_private_engine_fault_disarm_for_test(void);
bool loom_private_engine_fault_armed_for_test(void);
void loom_private_requests_fault_arm_for_test(void);
void loom_private_requests_fault_disarm_for_test(void);
bool loom_private_requests_fault_armed_for_test(void);
void loom_private_nodes_fault_arm_for_test(void);
void loom_private_nodes_fault_disarm_for_test(void);
bool loom_private_nodes_fault_armed_for_test(void);
// One-shot keyed to the arming thread: that thread's next loom_create_layout
// treats its ring Burrow as refused AFTER allocating the Loom metadata, and
// arms the large-kfree watch on that metadata.
void loom_layout_ring_fault_arm_for_test(void);
void loom_layout_ring_fault_disarm_for_test(void);
bool loom_layout_ring_fault_armed_for_test(void);
#endif
void loom_handle_closed(struct Loom *l);
// External close prerequisite changed; caller retains l, no outer locks.
// Call only AFTER ending the physical borrow; internal close puts are quiet.
void loom_private_close_changed(struct Loom *l);
// Publish sq_head past one consumed position, after its index and SQE are copied.
// Caller holds l->lock.
void loom_sq_release(struct Loom *l, struct loom_ring_hdr *h);
#ifdef KERNEL_TESTS
// Runs under l->lock right after sq_head is published; shared ring memory only.
void loom_sq_release_hook_for_test(void (*hook)(struct Loom *));
// Runs in a setup the moment its handle is installed: where a sibling thread's
// close of the new fd can land.
void loom_setup_installed_hook_for_test(void (*hook)(struct Proc *, hidx_t));
void loom_setup_installed_for_test(struct Proc *p, hidx_t fd);
// Runs in an ordinary setup right after the ring is mapped and the lock that
// mapped it dropped: where a sibling thread can first reach the mapping.
void loom_setup_mapped_hook_for_test(void (*hook)(struct Proc *, u64));
void loom_setup_mapped_for_test(struct Proc *p, u64 ring_va);
// Deterministic unlocked owner-boundary interleavings, test builds only.
void loom_private_close_hook_for_test(void (*hook)(struct Loom *, u32));
void loom_private_close_boundary_for_test(struct Loom *, u32);
u32 loom_private_close_observe_for_test(struct Loom *, u64 *visits);
#endif
void loom_exec_latch(struct Loom *l); // leaf only; caller retains the table owner
bool loom_is_private(const struct Loom *l);
void loom_retire_init(void);
void loom_retirer_main(void);
#ifdef KERNEL_TESTS
u64 loom_private_retired(void);
u64 loom_private_created(void);
#endif // KERNEL_TESTS


// Refcount. loom_unref's last drop clunks every registered Spoor and
// burrow_unref's the ring (releasing the kernel's handle_count; the user
// mapping's mapping_count, if any, independently keeps the pages until the VMA
// tears down -- the dual-refcount discipline of #847).
void loom_ref(struct Loom *l);
void loom_unref(struct Loom *l);

// Replace the registered-handle table with the `n` (<= LOOM_MAX_REG_HANDLES)
// Spoors in `spoors` (with their rights snapshots in `rights`). ADOPTS the
// caller's ref on each spoor[i] on SUCCESS (the table releases them at
// loom_unref / the next re-register); on failure (n out of range, or a dev9p
// Spoor's write-behind flush failed or had latched an error:
// dev9p_loom_register, which may wait) the caller retains its refs and the old
// table stands, though the Spoors before the failing one stay flushed and no
// longer stage (a cost only). Any previously-registered Spoors are clunked
// (outside the lock). Returns 0, the failed flush's negative errno, or
// -T_E_INVAL for bad arguments.
int loom_register_handles(struct Loom *l, struct Spoor **spoors,
                          const rights_t *rights, u32 n);

// Loom-6: replace the registered-BUFFER table with the `n` (<= LOOM_MAX_REG_BUFFERS)
// VA ranges in `bufs`. Each `bufs[i]` is resolved against `p`'s address space
// (vma_lookup under p->as->lock): the range MUST lie within a single anonymous
// (BURROW_TYPE_ANON), writable (VMA_PROT_WRITE) VMA, whose backing Burrow is
// pinned (burrow_ref) and whose contiguous direct-map slice becomes the
// registered buffer. On SUCCESS any previously-registered buffers are unref'd
// (outside the lock) and the new set installed atomically; on FAILURE (any
// range invalid / OOB / non-anon / not writable / n out of range) NOTHING is
// changed and every Burrow ref taken so far is rolled back. Each entry is also a
// retention claim of p's account on its whole Burrow (SHARED-MEMORY-ACCOUNTING.md
// 16), which the ops that pin the buffer share. Returns 0, -T_E_INVAL, or
// -T_E_NOMEM when a claim's record could not be allocated.
// Internal only: retained private Loom + creator Proc in its stable syscall
// image, immutable kernel input. Resolves/pins ANON RW buffers; no usercopy.
// Public setup/register and private I/O activation remain disabled.
int loom_private_register_buffers(struct Loom *l, struct Proc *p,
                                  const struct loom_buf_reg *bufs, u32 n);
// Internal provided-buffer owner front-end. Prepare takes an immutable complete
// kernel record and requires the same stable creator-image contract above.
// Publish/rollback/reap are retained-Loom kernel-owner continuations; user-facing
// authority/copyout dispatch is not enabled. Never mix these pin-owning pools
// with raw ledger-only reservations. No fixed-I/O private engine is enabled;
// request/CQ admission and protocol integration are still required before activation.
int loom_private_pool_prepare(struct Loom *, struct Proc *,
                              const struct loom_service_pool_create *,
                              struct loom_service_ref *);
int loom_private_pool_publish(struct Loom *, struct loom_service_ref);
int loom_private_pool_rollback(struct Loom *, struct loom_service_ref);
int loom_private_pool_reap(struct Loom *, struct loom_service_ref);
// Internal fixed-buffer reservation: immutable kernel member snapshot, retained
// Loom and creator Proc in its stable syscall image, as for private registration.
// Caller has precharged a request and must
// reserve its terminal obligation before making it runnable. The zeroed node
// stays alive through held/running/cancelled local users; release only after
// those users end. These APIs never dispatch or publish a completion.
int loom_private_fixed_acquire(struct Loom *, struct Proc *,
                               const struct loom_service_pool_member *,
                               struct loom_private_fixed *);
int loom_private_fixed_release(struct Loom *, struct loom_private_fixed *);
// Internal SCOPE/FID metadata transactions, not activated register handlers.
// Input is a kernel snapshot. Caller retains l and its stable creator syscall
// image through prepare/copyout/publish-or-rollback; these functions do not add
// a reference. Failed prepare leaves output untouched. Publish rechecks close
// and a FID's exact READY parent. Rollback/reap progress after close; only unused
// RESERVED nodes can use this reap, never active or retired protocol objects.
int loom_private_node_prepare(struct Loom *, struct Proc *,
                              const struct loom_service_reserve *, struct loom_service_ref *);
int loom_private_node_publish(struct Loom *, struct loom_service_ref);
int loom_private_node_rollback(struct Loom *, struct loom_service_ref);
int loom_private_node_reap_unused(struct Loom *, struct loom_service_ref);
// A walked FID, once retired (loom_fid_reap_retired); its scope stays pinned until then.
int loom_private_fid_reap(struct Loom *, struct loom_service_ref);

// Internal target registration: complete immutable kernel record, retained owner
// and creator in its stable syscall image. Resolves the actual registry_fd via
// handle_get; navigation is not connect authority. No syscall activation.
int loom_private_target_prepare(struct Loom *, struct Proc *,
                                const struct loom_service_target *, struct loom_service_ref *);
// Continuations retain the Loom across usercopy and every publish/remove call.
int loom_private_target_publish(struct Loom *, struct loom_service_ref);
int loom_private_target_rollback(struct Loom *, struct loom_service_ref);
int loom_private_target_reap(struct Loom *, struct loom_service_ref);
// Borrow only a published target. Success retains its slot and Loom until put;
// the pointer is immutable during the borrow. Caller owns exactly one put per
// get and never reuses a borrowed pointer after put. Future CONNECT must still
// capture the actual caller and use devsrv_service_prepare's admission checks.
int loom_private_target_get(struct Loom *, struct loom_service_ref,
                            const struct SrvServiceTarget **);
int loom_private_target_put(struct Loom *, struct loom_service_ref);



// Post a committed non-pooled final terminal atomically with its delivery state.
// Caller retains l; CQ full returns AGAIN without consuming the obligation.
int loom_private_post_terminal(struct Loom *, struct loom_request_ref);

int loom_register_buffers(struct Loom *l, struct Proc *p,
                          const struct loom_buf_reg *bufs, u32 n);

#ifdef KERNEL_TESTS
// Post one completion into the CQ ring (the POST_CQE front-end's terminal
// action; Loom-2b). Writes a loom_cqe {user_data, result, flags} at the kernel
// cq_tail and publishes the bump with a release store (so a user-side
// load-acquire of cq_tail sees the CQE bytes). Under l->lock. Returns 0 on a
// successful post.
//
// CQ back-pressure (I-29 CqNeverOverfull): if the CQ is FULL the kernel does
// NOT overwrite an unreaped CQE -- it increments the shared `overflow` counter
// and returns -1. The no-LOST-completion liveness (hold the completion until a
// slot frees) is realized by Loom-3's submit-time admission (consume an SQE
// only when the CQ can hold its completion = io_uring's model), which makes a
// full CQ at completion unreachable -- at which point `overflow` is a pure
// diagnostic. Safe to call from a completion callback running under the 9P
// client's lock (l->lock is a leaf; no sleep, no nesting with c->lock).
//
// Loom-4: after a successful post the CQ becomes non-empty -- this wakes the
// ring's CQ wait-list (poll_waiter_list_wake) so a SYS_LOOM_ENTER thread sleeping
// for min_complete re-evaluates. The wake runs AFTER l->lock is released (the
// pipe.c producer precedent) and does NOT sleep or re-enter p9_client_*, so it
// composes with the c->lock the async-completion path holds (the seam contract).
int loom_post_cqe(struct Loom *l, u64 user_data, s32 result, u32 flags);
#endif // KERNEL_TESTS


// KT-1.5: the KObj_Loom .poll hook (poll_scan_one's KOBJ_LOOM arm). Registers
// pw on l->cq_waiters + reports POLLIN iff a CQE is ready. See loom.c.
short loom_poll(struct Loom *l, short events, struct poll_waiter *pw);

#ifdef KERNEL_TESTS
// Diagnostics (tests).
u64 loom_total_created(void);
u64 loom_total_destroyed(void);

// Tests: hold every SQPOLL kthread before its terminal until released.
void loom_sqpoll_hold_exit_for_test(bool hold);
#endif // KERNEL_TESTS

// Loom-4c: the SQPOLL poll-thread entry + its lifecycle (LOOM.md 8.6). The
// kthread is a kproc() thread (the console_mgr precedent) that drains the SQ +
// drives the elected reader. loom_start_sqpoll spawns + readies it, charged to
// the user pool as `owner`'s thread (the Proc whose setup starts it, read only
// inside the create), and sets l->sqpoll on success; loom_free joins it.
// loom_sqpoll_main is the kthread body (noreturn -- it exits via the EXITING
// terminal handshake, never returns to its caller). Both touch only the
// still-allocated `struct Loom`.
int  loom_start_sqpoll(struct Loom *l, struct Proc *owner);
// Internal private executor admission. Caller retains l across the entire call.
// Charges the creator's thread budget by permanent-stripes ticket and the
// executor's kernel memory to `owner`, which must be that creator (its stripes)
// and stay allocated across the call: setup passes the calling Proc.
int loom_private_start_executor(struct Loom *l, struct Proc *owner);

#ifdef KERNEL_TESTS
// Test knob: a nonzero value caps a fan-in waiter's client set below
// LOOM_MAX_REG_HANDLES, so a test can drive the partial set's timed rescan
// with two clients. 0 in production.
extern u32 g_loom_fanin_test_cap;

// Test knob: while nonzero, a fan-in ENTER that has hooked its clients stops
// before it hooks the CQ, raising g_loom_fanin_test_stalled, so a test can put
// a sibling's submit in that window; on an SQPOLL ring an ENTER stops between its
// kick and its look. 0 in production.
extern volatile u32 g_loom_fanin_test_stall;
extern volatile u32 g_loom_fanin_test_stalled;

// Testable setup inner (the spoor_stat_native pattern -- fills a KERNEL
// loom_params; the SVC handler does the user copy-in/out). Creates the Loom,
// maps the ring into `p` (RW, in the burrow-attach window), installs a
// KObj_Loom handle in p, fills `*out` + `*out_fd`. `flags` accepts
// LOOM_SETUP_SQPOLL (Loom-4c: spawns the poll-thread before the handle is
// returned); other LOOM_SETUP_* bits reject until their sub-chunk lands.
// Returns 0 on success, else a negated errno (-EINVAL, -ENOMEM, -EAGAIN at the
// thread cap, -EMFILE), rolling back the map + the Loom -- which joins any
// spawned kthread -- on any failure.
int sys_loom_setup_for_proc(struct Proc *p, u32 entries, u32 flags,
                            struct loom_params *out, hidx_t *out_fd);
// The same, also handing the caller a reference of its own on the new Loom
// (*out_l, on success only): a sibling thread can close the published fd at
// once, and the reference is what keeps the Loom -- and its identity -- for
// the caller's rollback. The caller drops it, or passes it to the rollback.
int sys_loom_setup_held_for_proc(struct Proc *p, u32 entries, u32 flags,
                                 struct loom_params *out, hidx_t *out_fd,
                                 struct Loom **out_l);
#endif // KERNEL_TESTS
// Detach the ring mapping a setup made, through the charge-settling core, only
// while the mapping at ring_va is still exactly l's ring; true if it did.
// Caller holds a reference on l.
bool sys_loom_ring_detach(struct Proc *p, struct Loom *l, u64 ring_va, u32 ring_size);
#ifdef KERNEL_TESTS
// Undo a successful held setup (legacy or private) whose params never reached
// the caller: close fd only while it still names l, detach only l's own ring
// mapping, then drop the caller's reference -- which can be the Loom's last,
// whose final drop of the ring settles its charge. Consumes that reference.
void sys_loom_setup_rollback(struct Proc *p, hidx_t fd, struct Loom *l,
                             u64 ring_va, u32 ring_size);

// Testable register inner. Resolves the `n` fds in `fds[]` (each must be a
// KOBJ_SPOOR handle in p) into the ring at `loom_fd`'s registered-handle table.
// Returns 0 / -1, -EBADF for a `loom_fd` that names no ring, or -EOPNOTSUPP on
// a private ring (it names targets instead).
int sys_loom_register_for_proc(struct Proc *p, hidx_t loom_fd, u32 op,
                               const hidx_t *fds, u32 n);

// Loom-6: testable register inner for LOOM_REGISTER_BUFFERS. Resolves the `n`
// VA ranges in `bufs[]` (each within one anon RW VMA of `p`) into `loom_fd`'s
// registered-buffer table via loom_register_buffers. Returns 0 / -1, or -EBADF
// for a `loom_fd` that names no ring; a private ring routes to its private
// registration and returns that call's errno.
int sys_loom_register_buffers_for_proc(struct Proc *p, hidx_t loom_fd,
                                       const struct loom_buf_reg *bufs, u32 n);
#endif // KERNEL_TESTS

// Loom-3 batch-enter core. Consume up to `to_submit` slots of the SQ index ring
// (in SQ-index order), copy each to kernel memory (ring TOCTOU), and dispatch:
//   - LOOM_OP_NOP completes inline (CQE result 0);
//   - LOOM_OP_FSYNC resolves handle_idx -> the registered Spoor, snapshots+pins
//     rights (the I-30 submit-time pin), checks RIGHT_WRITE, resolves (client,
//     fid), and submits an async Tfsync to the 9P engine (reply -> CQE later);
//   - every other in-range opcode posts -ENOSYS (the payload opcodes land with
//     Loom-6's registered-buffer surface), out-of-range posts -EINVAL.
// Then, if min_complete > 0 and not LOOM_ENTER_NONBLOCK, wait for completions:
// on a non-SQPOLL ring the caller reads for every 9P client the ring has an op
// in flight on, over a ready stream only, and otherwise sleeps on hooks on all
// of them and on the ring's CQ wait-list (LOOM.md 8.6; death-interruptible,
// #811); on an SQPOLL ring it sleeps on the CQ wait-list while the kthread
// reads. Waits until at least min_complete CQEs are available OR no async op
// remains in flight; more than the CQ holds means as many as it holds. While it waits it also takes what is left of `to_submit` as
// room comes (slots, a dropped one too: never more than the caller offered), until
// there is what it waits for. Finally reap completed-op containers. Returns the
// number of SQEs accepted (>= 0), or -1 on bad args
// (NULL/corrupt l, invalid flags). The caller (SYS_LOOM_ENTER handler) holds a
// loom ref across this call, so loom_free cannot run concurrently.
int loom_enter(struct Loom *l, u32 to_submit, u32 min_complete, u32 flags);
// Publish sq_head past one consumed position, after its index and SQE are copied.
// Caller holds l->lock.
void loom_sq_release(struct Loom *l, struct loom_ring_hdr *h);
#ifdef KERNEL_TESTS
// Runs under l->lock right after sq_head is published; shared ring memory only.
void loom_sq_release_hook_for_test(void (*hook)(struct Loom *));
// Runs in a setup the moment its handle is installed: where a sibling thread's
// close of the new fd can land.
void loom_setup_installed_hook_for_test(void (*hook)(struct Proc *, hidx_t));
void loom_setup_installed_for_test(struct Proc *p, hidx_t fd);
#endif

#ifdef KERNEL_TESTS
// Testable enter inner. Resolves `loom_fd` -> KObj_Loom in `p` (holding a loom
// ref for the call), runs loom_enter, and returns its result. -1 on a bad fd /
// wrong kind. The SVC handler is a thin current_thread() wrapper.
int sys_loom_enter_for_proc(struct Proc *p, hidx_t loom_fd, u32 to_submit,
                            u32 min_complete, u32 flags);
#endif // KERNEL_TESTS

#endif // THYLACINE_LOOM_H
