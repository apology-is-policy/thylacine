// The memory account ABI, docs/SHARED-MEMORY-ACCOUNTING.md section 13: the mirror of the
// kernel's thylacine/account.h, held to one byte record by tools/test-account-abi.py.
#ifndef THYLA_ACCOUNT_H
#define THYLA_ACCOUNT_H

#define T_ACCOUNT_VERSION 1u
// The query's longer records, `struct t_account_query2` and `t_account_query3`; every other record
// is version 1.
#define T_ACCOUNT_QUERY_VERSION2 2u
#define T_ACCOUNT_QUERY_VERSION3 3u

// In place of a handle, the caller's own account. No handle is negative.
#define T_ACCOUNT_SELF (-1)

// No ceiling of the account's own: section 4's default for the class bounds it.
#define T_ACCOUNT_LIMIT_NONE (~0ull)

enum {
    T_ACCOUNT_QUERY = 1,
    T_ACCOUNT_CHILD = 2,
    T_ACCOUNT_SET_LIMITS = 3,
    T_VOUCHER_CREATE = 4,
    T_VOUCHER_CLOSE = 5,
    T_ALLOCATE_FUNDED = 6,
    T_ACCOUNT_WATCH = 7,
};

enum {
    T_CLASS_ALLOC = 0,
    T_CLASS_RETAIN = 1,
    T_CLASS_META = 2,
    T_CLASS_DEVICE = 3,
    T_ACCOUNT_CLASSES = 4,
};

enum {
    T_ACCOUNT_NORMAL = 0,
    T_ACCOUNT_WARNING = 1,
    T_ACCOUNT_CRITICAL = 2,
};

enum {
    T_REASON_ACCOUNT_LIMIT = 1,
    T_REASON_RETENTION_LIMIT = 2,
    T_REASON_PHYSICAL_PRESSURE = 3,
    T_REASON_CONTIGUOUS_UNAVAILABLE = 4,
    T_REASON_DEVICE_BUDGET = 5,
    T_REASON_METADATA_LIMIT = 6,
    T_REASON_UNSUPPORTED_LAYOUT = 7,
    T_REASON_PERMISSION_DENIED = 8,
    T_REASON_STALE_GRANT = 9,
};

struct t_account_rec_hdr {
    unsigned int version;
    unsigned int size;
    unsigned int flags;
    unsigned int pad;
    unsigned long long incarnation;
};

struct t_account_class {
    unsigned long long used;
    unsigned long long reserved;
    unsigned long long limit;
};

struct t_account_query {
    struct t_account_rec_hdr h;
    unsigned long long generation;
    unsigned int level;
    unsigned int limiting;
    unsigned long long headroom;
    unsigned long long reclaim_target;
    unsigned long long retained_after_exit;
    unsigned long long awaiting_device;
    struct t_account_class c[T_ACCOUNT_CLASSES];
};

// T_ACCOUNT_QUERY version 2: version 1's record, then the 9P fid slots of the account and
// its descendants. Slots, not bytes; `reserved` is 0 and `limit` T_ACCOUNT_LIMIT_NONE while
// the count refuses nothing.
struct t_account_query2 {
    struct t_account_query q;
    struct t_account_class fids;
};

// ACCOUNT_QUERY version 3: version 2's record, then the room of each class in bytes.
struct t_account_query3 {
    struct t_account_query2 q;
    unsigned long long room[T_ACCOUNT_CLASSES];
};

// ACCOUNT_WATCH, through the self selector: a handle on the caller's own account that can be
// queried and polled and nothing else. h.incarnation comes back as the account's.
struct t_account_watch_rec {
    struct t_account_rec_hdr h;
};

// T_ACCOUNT_CHILD: `h.incarnation` is the account being subdivided. The call returns the
// new account's control handle and `created` carries its incarnation. From then on nobody can
// debug the caller, as after T_SYS_SET_TRACEABLE(0).
struct t_account_child_rec {
    struct t_account_rec_hdr h;
    unsigned long long created;
};

// T_ACCOUNT_SET_LIMITS: the whole vector, in bytes, rounded down to pages. Every class
// changes or none does.
struct t_account_limits_rec {
    struct t_account_rec_hdr h;
    unsigned long long limit[T_ACCOUNT_CLASSES];
};

// VOUCHER_CREATE and VOUCHER_CLOSE. `conn` is the caller's end of a /srv connection, or any
// file of a 9P session over one. CREATE sets `bytes` of T_CLASS_ALLOC, what one object of that
// size takes, aside and answers with `id`; CLOSE names `id`, with cls and bytes zero.
struct t_account_voucher_rec {
    struct t_account_rec_hdr h;
    int conn;
    unsigned int cls;
    unsigned long long bytes;
    unsigned long long id;
};

enum {
    T_FUND_WEAVE = 1,
    T_FUND_GPU_BO = 2,
};

struct t_account_outcome {
    unsigned long long request_id;
    unsigned int cls;
    unsigned int reason;
    unsigned long long requested;
    unsigned long long available;
    unsigned long long limiting_account;
};

// ALLOCATE_FUNDED: an object paid for by voucher `id` of the connection whose server's end
// `conn` is. The call returns its handle; `out` is written when it is refused.
struct t_account_fund_rec {
    struct t_account_rec_hdr h;
    int conn;
    unsigned int kind;
    unsigned int rights;
    unsigned int pad;
    unsigned long long id;
    unsigned long long size;
    struct t_account_outcome out;
};

_Static_assert(sizeof(struct t_account_rec_hdr) == 24, "t_account_rec_hdr ABI: 24 bytes");
_Static_assert(sizeof(struct t_account_class) == 24, "t_account_class ABI: 24 bytes");
_Static_assert(sizeof(struct t_account_query) == 168, "t_account_query ABI: 168 bytes");
_Static_assert(__builtin_offsetof(struct t_account_query, c) == 72, "t_account_query ABI: c@72");
_Static_assert(sizeof(struct t_account_query2) == 192, "t_account_query2 ABI: 192 bytes");
_Static_assert(__builtin_offsetof(struct t_account_query2, fids) == 168,
               "t_account_query2 ABI: fids@168");
_Static_assert(sizeof(struct t_account_query3) == 224, "t_account_query3 ABI: 224 bytes");
_Static_assert(__builtin_offsetof(struct t_account_query3, room) == 192,
               "t_account_query3 ABI: room@192");
_Static_assert(sizeof(struct t_account_watch_rec) == 24, "t_account_watch_rec ABI: 24 bytes");
_Static_assert(sizeof(struct t_account_child_rec) == 32, "t_account_child_rec ABI: 32 bytes");
_Static_assert(sizeof(struct t_account_limits_rec) == 56, "t_account_limits_rec ABI: 56 bytes");
_Static_assert(sizeof(struct t_account_outcome) == 40, "t_account_outcome ABI: 40 bytes");
_Static_assert(sizeof(struct t_account_voucher_rec) == 48, "t_account_voucher_rec ABI: 48 bytes");
_Static_assert(sizeof(struct t_account_fund_rec) == 96, "t_account_fund_rec ABI: 96 bytes");
_Static_assert(__builtin_offsetof(struct t_account_fund_rec, out) == 56,
               "t_account_fund_rec ABI: out@56");

#endif
