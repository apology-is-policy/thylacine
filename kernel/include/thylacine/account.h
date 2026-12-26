// The memory account ABI, docs/SHARED-MEMORY-ACCOUNTING.md section 13. MM-1 serves the query,
// a child and a child's limits, MM-2 the vouchers. tools/test-account-abi.py holds this header, libt's and libthyla-rs's to one
// frozen byte record.
#ifndef THYLACINE_ACCOUNT_H
#define THYLACINE_ACCOUNT_H

#include <thylacine/types.h>

#define ACCOUNT_VERSION 1u
// The query's longer records, `struct account_query2` and `account_query3`; every other record is
// version 1.
#define ACCOUNT_QUERY_VERSION2 2u
#define ACCOUNT_QUERY_VERSION3 3u

// In place of a handle, the caller's own account. No handle is negative.
#define ACCOUNT_SELF (-1)

// No ceiling of the account's own: section 4's default for the class bounds it.
#define ACCOUNT_LIMIT_NONE (~0ull)

enum {
    ACCOUNT_QUERY = 1,
    ACCOUNT_CHILD = 2,
    ACCOUNT_SET_LIMITS = 3,
    VOUCHER_CREATE = 4,
    VOUCHER_CLOSE = 5,
    ALLOCATE_FUNDED = 6,
    ACCOUNT_WATCH = 7,
};

enum {
    CLASS_ALLOC = 0,
    CLASS_RETAIN = 1,
    CLASS_META = 2,
    CLASS_DEVICE = 3,
    ACCOUNT_CLASSES = 4,
};

// Section 8's pressure levels.
enum {
    ACCOUNT_NORMAL = 0,
    ACCOUNT_WARNING = 1,
    ACCOUNT_CRITICAL = 2,
};

// Section 9's outcomes. Zero is no value, so a record never filled in names no reason.
enum {
    REASON_ACCOUNT_LIMIT = 1,
    REASON_RETENTION_LIMIT = 2,
    REASON_PHYSICAL_PRESSURE = 3,
    REASON_CONTIGUOUS_UNAVAILABLE = 4,
    REASON_DEVICE_BUDGET = 5,
    REASON_METADATA_LIMIT = 6,
    REASON_UNSUPPORTED_LAYOUT = 7,
    REASON_PERMISSION_DENIED = 8,
    REASON_STALE_GRANT = 9,
};

// flags and pad are zero. incarnation is the expected account or object, 0 for self.
struct account_rec_hdr {
    u32 version;
    u32 size;
    u32 flags;
    u32 pad;
    u64 incarnation;
};

struct account_class {
    u64 used;
    u64 reserved;
    u64 limit;
};

struct account_query {
    struct account_rec_hdr h;
    u64 generation;
    u32 level;
    u32 limiting;
    u64 headroom;
    u64 reclaim_target;
    u64 retained_after_exit;
    u64 awaiting_device;
    struct account_class c[ACCOUNT_CLASSES];
};

// ACCOUNT_QUERY version 2: version 1's record, then the 9P fid slots of the account and its
// descendants (section 15). Slots, not bytes; `reserved` is 0 and `limit` ACCOUNT_LIMIT_NONE
// while the count refuses nothing.
struct account_query2 {
    struct account_query q;
    struct account_class fids;
};

// ACCOUNT_QUERY version 3: version 2's record, then the room of each class in bytes, under its
// nearest limit and, for a RAM class that meets none, in the pool. `headroom` is one of them.
struct account_query3 {
    struct account_query2 q;
    u64 room[ACCOUNT_CLASSES];
};

// ACCOUNT_WATCH, through the self selector: returns a handle on the caller's own account that can
// be queried and polled and nothing else. `h.incarnation` comes back as the account's.
struct account_watch_rec {
    struct account_rec_hdr h;
};

// ACCOUNT_CHILD: `h.incarnation` is the account being subdivided. The call returns the new
// account's control handle and `created` carries its incarnation. From then on nobody can
// debug the caller, as after SYS_SET_TRACEABLE(0).
struct account_child_rec {
    struct account_rec_hdr h;
    u64 created;
};

// ACCOUNT_SET_LIMITS: the whole vector, in bytes, rounded down to pages. Every class changes
// or none does. ACCOUNT_LIMIT_NONE takes the account's own ceiling off that class.
struct account_limits_rec {
    struct account_rec_hdr h;
    u64 limit[ACCOUNT_CLASSES];
};

// VOUCHER_CREATE and VOUCHER_CLOSE. `conn` is a descriptor of the caller's: its end of a /srv
// connection, or any file of a 9P session over one. CREATE sets `bytes` of `cls`, which is
// CLASS_ALLOC, aside on the account and answers with `id`; the bytes are what one object of
// that size takes, so a voucher for several asks for the sum. CLOSE names `id`, and cls and
// bytes are zero.
struct account_voucher_rec {
    struct account_rec_hdr h;
    s32 conn;
    u32 cls;
    u64 bytes;
    u64 id;
};

// ALLOCATE_FUNDED's `kind`: what SYS_DMA_CREATE_WEAVE and SYS_DMA_CREATE_GPU_BO make.
enum {
    FUND_WEAVE = 1,
    FUND_GPU_BO = 2,
};

struct account_outcome {
    u64 request_id;
    u32 cls;
    u32 reason;
    u64 requested;
    u64 available;
    u64 limiting_account;
};

// ALLOCATE_FUNDED: an object of `size` bytes paid for by voucher `id` of the connection whose
// server's end `conn` is. Returns its KOBJ_DMA handle with `rights`; `out` is written when the
// call is refused.
struct account_fund_rec {
    struct account_rec_hdr h;
    s32 conn;
    u32 kind;
    u32 rights;
    u32 pad;
    u64 id;
    u64 size;
    struct account_outcome out;
};

_Static_assert(sizeof(struct account_rec_hdr) == 24, "account_rec_hdr ABI: 24 bytes");
_Static_assert(__builtin_offsetof(struct account_rec_hdr, incarnation) == 16,
               "account_rec_hdr ABI: incarnation@16");
_Static_assert(sizeof(struct account_class) == 24, "account_class ABI: 24 bytes");
_Static_assert(sizeof(struct account_query) == 168, "account_query ABI: 168 bytes");
_Static_assert(__builtin_offsetof(struct account_query, generation) == 24,
               "account_query ABI: generation@24");
_Static_assert(__builtin_offsetof(struct account_query, level) == 32,
               "account_query ABI: level@32");
_Static_assert(__builtin_offsetof(struct account_query, headroom) == 40,
               "account_query ABI: headroom@40");
_Static_assert(__builtin_offsetof(struct account_query, awaiting_device) == 64,
               "account_query ABI: awaiting_device@64");
_Static_assert(__builtin_offsetof(struct account_query, c) == 72, "account_query ABI: c@72");
_Static_assert(sizeof(struct account_query2) == 192, "account_query2 ABI: 192 bytes");
_Static_assert(__builtin_offsetof(struct account_query2, fids) == 168,
               "account_query2 ABI: fids@168");
_Static_assert(sizeof(struct account_query3) == 224, "account_query3 ABI: 224 bytes");
_Static_assert(__builtin_offsetof(struct account_query3, room) == 192,
               "account_query3 ABI: room@192");
_Static_assert(sizeof(struct account_watch_rec) == 24, "account_watch_rec ABI: 24 bytes");
_Static_assert(sizeof(struct account_child_rec) == 32, "account_child_rec ABI: 32 bytes");
_Static_assert(__builtin_offsetof(struct account_child_rec, created) == 24,
               "account_child_rec ABI: created@24");
_Static_assert(sizeof(struct account_limits_rec) == 56, "account_limits_rec ABI: 56 bytes");
_Static_assert(__builtin_offsetof(struct account_limits_rec, limit) == 24,
               "account_limits_rec ABI: limit@24");
_Static_assert(sizeof(struct account_outcome) == 40, "account_outcome ABI: 40 bytes");
_Static_assert(__builtin_offsetof(struct account_outcome, reason) == 12,
               "account_outcome ABI: reason@12");
_Static_assert(__builtin_offsetof(struct account_outcome, limiting_account) == 32,
               "account_outcome ABI: limiting_account@32");
_Static_assert(sizeof(struct account_voucher_rec) == 48, "account_voucher_rec ABI: 48 bytes");
_Static_assert(__builtin_offsetof(struct account_voucher_rec, conn) == 24,
               "account_voucher_rec ABI: conn@24");
_Static_assert(__builtin_offsetof(struct account_voucher_rec, id) == 40,
               "account_voucher_rec ABI: id@40");
_Static_assert(sizeof(struct account_fund_rec) == 96, "account_fund_rec ABI: 96 bytes");
_Static_assert(__builtin_offsetof(struct account_fund_rec, id) == 40,
               "account_fund_rec ABI: id@40");
_Static_assert(__builtin_offsetof(struct account_fund_rec, out) == 56,
               "account_fund_rec ABI: out@56");

#endif
