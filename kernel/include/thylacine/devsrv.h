// devsrv — the /srv service registry Dev (P5-corvus-srv-impl-a2).
//
// Per ARCHITECTURE.md §9.4 + §11.2c + CORVUS-DESIGN.md §6.1. `/srv` is a
// kernel Dev — `devsrv`, Plan 9's `#s` heritage — deliberately distinct
// from `dev9p` (the Dev backing kernel-mounted 9P trees). The separation
// is structural: every Spoor walked out of `/srv` is a KObj_Srv kernel
// object (non-transferable; ARCH §18.2, specs/handles.tla SrvKObjs), so a
// connection's kernel-stamped peer identity (§6.3) cannot be forged by
// transferring the handle.
//
// A userspace 9P server registers a name with SYS_POST_SERVICE; the
// kernel mediates per-connection client access. `corvus` (CORVUS-DESIGN
// §6) is the v1.0 consumer.
//
// At P5-corvus-srv-impl-a2 (this chunk):
//   - The service registry: a fixed-size table of named services, each
//     keyed to its poster Proc by `stripes` (CORVUS-DESIGN.md §6.3 — by
//     value, never a raw Proc*, so a poster's exit is never a UAF).
//   - SYS_POST_SERVICE registers the calling Proc, gated on the one-way
//     joey-stamped PROC_FLAG_MAY_POST_SERVICE bit.
//   - On poster exit the kernel TOMBSTONES the name (srv_proc_exit_notify
//     from exits()): the name stays reserved, re-postable only by a
//     joey-marked Proc — so a malicious Proc cannot race corvus's restart
//     to claim /srv/corvus.
//   - The devsrv Dev itself attaches a /srv root directory Spoor.
//
// Deferred to P5-corvus-srv-impl-a3: the devsrv walk op (a walk of /srv/
// <name> mints a per-connection KObj_Srv Spoor — specs/handles.tla
// WalkDerive), the transport pair, SYS_SRV_ACCEPT, SYS_SRV_PEER.
//
// Spec: specs/corvus.tla — MarkMayPost / PostService / ServiceTombstone,
// invariant ServicePosterEverMarked.

#ifndef THYLACINE_DEVSRV_H
#define THYLACINE_DEVSRV_H

#include <thylacine/caps.h>
#include <thylacine/poll.h>
#include <thylacine/rendez.h>
#include <thylacine/types.h>

struct Dev;
struct Proc;
struct ProcServiceIdentity;
struct Spoor;
struct SrvConn;
struct SrvRegistry;
struct poll_waiter;

// Maximum service-name length. Service names are short identifiers
// ("corvus"); 32 is generous and bounds the registry entry + the
// SYS_POST_SERVICE kernel-stack name scratch.
#define SRV_NAME_MAX  32u

// Private posting capacity of each registry. Login's D7 factory gives every
// session its own mortal table; immutable resident routes occupy separate
// slots. Trusted tombstones reserve their names until that registry retires.
// Every post, connect and end of a poster scans all of them, one registry lock
// at a time. The number of usernames that have logged in since boot is no
// reason to raise it. The number of trusted names is: the boot registry has to
// have a place for each name that one start posts, a probe's too, for ever.
// The ledger (2026-12-26), 19: stratum-fs, stratum-ctl, system-fs, corvus, net,
// ptyfs, diorama, lictor, tapestry, tapestry-interaction, warp, nocturne,
// nocturne-ctl, mac beside the Mac app, and halcyon where it draws the console;
// the test image's probes pouch-sock-demo, pouch-sock-xproc, pouch-hello-intr
// and smoke-late. SRV_CAP_SLOTS more can be users' posts, 23 in all.
// 24 is what fits into the two pages that a registry has (devsrv.c asserts it).
#define SRV_MAX_SERVICES  24u

// SYS_SRV_REGISTRY_NEW's route manifest; all unused name bytes must be zero.
struct srv_route { u32 name_len; u32 reserved; u8 name[32]; };
_Static_assert(sizeof(struct srv_route) == 40, "D7 route ABI size");
struct Spoor *devsrv_session_root(struct Proc *p, struct Spoor *source,
    const struct srv_route *routes, u32 count, int *err);

// SRV_SERVICE_MAGIC — sentinel at offset 0 of struct SrvService. Lets the
// KObj_Srv handle-release path discriminate a service object from a
// connection object (SRV_CONN_MAGIC, <thylacine/srvconn.h>) by the magic
// word: a KObj_Srv handle's obj is a SrvService for a SYS_POST_SERVICE
// handle, a SrvConn for a client connection handle.
#define SRV_SERVICE_MAGIC  0x53525653564300ULL    // 'SRVSVC' || 0x00

// SRV_REGISTRY_MAGIC — sentinel at offset 0 of struct SrvRegistry
// (stalk-3a). A devsrv root Spoor's aux is its SrvRegistry; this magic
// lets devsrv_close / devsrv_poll / devsrv_conn_of discriminate the root
// (a SrvRegistry) from a service-ref (DEVSRV_SVC_MAGIC) and a connection
// (SRV_CONN_MAGIC) by the aux's first u64 — the same first-u64 dispatch
// the service/connection objects already use. Cleared at free (UAF
// defense), so a stale root-Spoor aux read fast-fails.
#define SRV_REGISTRY_MAGIC  0x5352565245474900ULL  // 'SRVREGI' || 0x00

// Per-service accept backlog depth — the count of kernel-minted-but-not-
// yet-accepted /srv connections held for the poster. A client open past
// the backlog fails fast rather than queueing unboundedly (CORVUS-DESIGN
// §6.2). corvus accepts promptly, so a short backlog suffices.
#define SRV_ACCEPT_BACKLOG  16u
// And one place that only the opening of a mount made for the system takes, when its server is
// a new one (docs/NET-SUPERVISION-DESIGN.md section 7): a program that keeps the other places
// full would keep every process from the service, not only itself.
#define SRV_BACKLOG_ROOM    (SRV_ACCEPT_BACKLOG + 1u)

// October 3 ratified weighted ring budget: 128 KiB per credit, held from
// pre-allocation admission until final storage destruction. Counts are bounded
// too, since the smallest connection costs one. These are NOT total-memory caps.
#define SRV_CREDIT_BYTES (128u * 1024u)
#define SRV_CREDIT_DEFAULT 1u
#define SRV_CREDIT_BULK 4u
#define SRV_CREDITS_GLOBAL 256u
#define SRV_CREDITS_SESSIONS 192u
#define SRV_CREDITS_DOMAIN 96u
#define SRV_MAX_CONNS SRV_CREDITS_GLOBAL
#define SRV_MAX_DOMAINS 16u
#define SRV_MAX_ROUTES 16u

// DEVSRV_SVC_MAGIC — sentinel at offset 0 of struct devsrv_svc_ref, the
// aux of a service Spoor (a /srv root walked to a service name). Lets
// devsrv's read/write/close ops discriminate a service Spoor's aux from
// a connection Spoor's aux (a SrvConn *, SRV_CONN_MAGIC) by the first u64.
#define DEVSRV_SVC_MAGIC  0x5352564E4F444500ULL   // 'SRVNODE' || 0x00

// devsrv_svc_ref — the aux of a service Spoor (devsrv_walk's product). It
// names a posted service by value; devsrv_open / srv_conn_open resolve it
// fresh via srv_lookup (no raw SrvService * — a tombstone-then-rebind
// reuses the registry slot, so a cached pointer could name a different
// service).
struct devsrv_svc_ref {
    u64  magic;                      // DEVSRV_SVC_MAGIC
    u8   name_len;                   // 1..SRV_NAME_MAX
    char name[SRV_NAME_MAX];
    // stalk-3a: the registry this service-ref names into. Carries ONE
    // registry ref (taken in devsrv_walk when the ref is minted, dropped
    // in devsrv_close). The service is resolved fresh in THIS registry
    // (devsrv_open in 3b), never a global — per-territory isolation.
    struct SrvRegistry *reg;
    // (U) the connect-refusal cause. Dev.open returns a Spoor* with no room
    // for an errno, so a refused connect leaves the reason here and the open
    // call sites read it through spoor_open_errno() -- the devsrv twin of
    // dev9p's `open_errno` channel. In [-4095,-2], or 0 for "no specific
    // cause" (the caller then renders the generic EIO). Written only by
    // devsrv_open_connect, on a Spoor thread-local to the opening syscall,
    // so it needs no lock.
    int  open_errno;
};

// AS-2 internal native target/admission API. No userspace layout or raw endpoint
// escape. The target holds the ACTUAL navigation registry view (including its
// domain/source), exact name and post generation. A re-post needs a new target.
struct SrvServiceTarget {
    struct SrvRegistry *view;
    struct SrvService *service; // exact fixed slot; generation alone is per-slot
    u64 generation;
    u8 name_len;
    char name[SRV_NAME_MAX];
};
struct SrvConnectAdmission {
    struct SrvRegistry *view;     // own ref keeps the service slot/source alive
    struct SrvService *service;  // stable storage under view's retained registry
    struct SrvConn *conn;        // own create ref; borrowed until release
    u64 generation;
    bool published;
    bool cap_posted;             // the post is a user's (CAP_POST_SERVICE), not a trusted one's
    bool last_place;             // publishing may take the queue's last place
};
struct MemoryAccount;
// What a mount of a 9P service keeps, to open its name again once the server is gone
// (docs/NET-SUPERVISION-DESIGN.md): the registry and the name, for whom the session was
// made, who paid for it, and who served it. By value but the registry and the account, whose
// references it owns.
struct SrvAgain {
    struct SrvRegistry *view;
    struct MemoryAccount *payer;     // NULL for the system's mount, which nobody pays for
    u64  peer_stripes;
    int  peer_pid;
    u32  peer_principal;
    u32  peer_gid;
    u32  server_principal;
    bool server_cap_posted;
    u8   name_len;
    char name[SRV_NAME_MAX];
};
// Open it: a new session's root, or NULL and *why a positive errno. `walker` is the Proc on
// whose path this happens (proc_stripes); it lends nothing to the new session, and is only
// kept from waiting for itself.
struct Spoor *devsrv_open_again(const struct SrvAgain *of, u64 walker, int *why);
// Whether the name is posted now, and by `walker`.
bool devsrv_again_is_mine(const struct SrvAgain *of, u64 walker);
void devsrv_again_clear(struct SrvAgain *of);
// Caller pins the root Spoor through capture. Only an actual native CWALKONLY
// registry root is accepted. No global fallback, peer I/O or capability mint.
int devsrv_service_target_init(struct Spoor *root, const char *name, u32 len,
                               struct SrvServiceTarget *out);
void devsrv_service_target_clear(struct SrvServiceTarget *target);
// Prepare owns all local storage/credits before publication. No peer can see it.
// Target and identity are immutable caller-owned values during this call.
int devsrv_service_prepare(const struct SrvServiceTarget *target,
                           const struct ProcServiceIdentity *identity,
                           struct SrvConnectAdmission *out);
// Serialize publish with the caller's abort/admission latch. This only takes
// the registry lock: no allocation, wait, protocol byte or waiter callback.
// The post generation/LIVE state is rechecked here. Publish at most once.
int devsrv_connect_publish(struct SrvConnectAdmission *admission);
// After dropping the caller's lock, wake accept/poll waiters. Admission must
// remain owned until this returns. A concurrent tombstone cannot free its slot.
void devsrv_connect_wake(struct SrvConnectAdmission *admission);
// Drop the create and view refs. Unpublished connections are torn down locally;
// published consumers must have taken their own conn ref before release. On
// post-publication failure the caller tears the conn down before releasing.
void devsrv_connect_release(struct SrvConnectAdmission *admission);

// F2 close (P5-corvus-srv-impl audit): pin the magic to offset 0. Read
// by `devsrv_close` / `devsrv_poll` to discriminate the aux's owning
// object kind; a field reorder that buries `magic` elsewhere would
// silently misread garbage at offset 0 — undetected at build time,
// extinction at runtime.
_Static_assert(__builtin_offsetof(struct devsrv_svc_ref, magic) == 0,
               "magic at offset 0 — devsrv_close / devsrv_poll discriminate "
               "by the aux's first u64");

// Service-entry lifecycle.
//
// FREE       — slot unused. Zero-initialized storage reads as FREE.
// RESERVING  — a SYS_POST_SERVICE is in flight: the slot + name are
//              claimed but not yet committed (the handle has not been
//              allocated). Transient — bounded by one syscall; never
//              observed as a connectable service.
// LIVE       — posted; the poster Proc is alive and is the 9P server.
// TOMBSTONED — the poster exited. The name stays reserved (not freed):
//              only a joey-marked Proc may rebind it via SYS_POST_SERVICE.
enum srv_state {
    SRV_STATE_FREE       = 0,
    SRV_STATE_RESERVING  = 1,
    SRV_STATE_LIVE       = 2,
    SRV_STATE_TOMBSTONED = 3,
};

// Service transport mode — selected by the poster at registration.
//
// SRV_MODE_9P    — the 9P-shaped channel (CORVUS-DESIGN.md §6.2). The
//                  client SYS_srv_connect drives a kernel-internal 9P
//                  handshake (Tversion+Tattach+Tlopen) over the SrvConn
//                  before returning; subsequent read/write on the client
//                  KObj_Srv handle become Tread/Twrite frames via the
//                  kernel-owned p9_client. The server endpoint Spoor
//                  reads RAW T-frame bytes from c2s — the userspace
//                  server is a 9P responder (corvus, future stratumd).
//                  This is the default / pre-existing mode.
//
// SRV_MODE_BYTE  — raw byte stream (P6-pouch-sockets, sub-chunk 12).
//                  SYS_srv_connect SKIPS the 9P handshake and refuses a
//                  non-empty path. Client-side read/write route through
//                  srvconn_client_send/recv — raw chan_produce / chan_
//                  consume_nonblock against the SrvConn's c2s/s2c rings.
//                  Server endpoint Spoor reads raw c2s as before. The
//                  net effect: a POSIX AF_UNIX SOCK_STREAM byte-channel
//                  with no 9P framing in the data path.
//
// The mode is captured by value on the SrvConn at mint (srv_conn_open_
// for_proc reads the service mode under the registry lock alongside
// poster_stripes), so a tombstone-then-rebind cannot change the mode
// of an already-minted connection.
enum srv_mode {
    SRV_MODE_9P   = 0,
    SRV_MODE_BYTE = 1,
};

// A registered (or tombstoned) service. The poster identity is captured
// BY VALUE (`poster_stripes`, `poster_pid`) — CORVUS-DESIGN.md §6.3: the
// registry holds no raw Proc*, so a poster Proc that exits and is reaped
// never turns a registry read into a use-after-free.
// Cap-only posters share at most four slots, two per elevated scope.
#define SRV_CAP_SLOTS 4u
#define SRV_CAP_SCOPE_SLOTS 2u

struct SrvService {
    u64            magic;            // SRV_SERVICE_MAGIC
    enum srv_state state;
    bool           accept_active; // pins slot identity; at most one Rendez waiter
    bool           cap_posted; // retained on tombstone; never reclaim a TCB name
    u64            cap_scope;  // zero means a non-propagating/poster-local quota
    u64            generation; // increases at reservation, never wraps or clears
    u64            qid_path;   // this post's node identity, unique in the registry
                               // and never the root's 0 (Plan 9 devsrv's path):
                               // a mount at /srv/<name> keys this post alone
    u8             name_len;         // 1..SRV_NAME_MAX; bytes valid in name[]
    char           name[SRV_NAME_MAX];
    u64            poster_stripes;   // poster Proc's stripes tag (by value)
    int            poster_pid;       // poster Proc's PID (by value; diagnostics)
    u32            poster_principal; // poster Proc's principal at the post (by
                                     // value): a conn's server end in
                                     // /ctl/9p-sessions (IMPERIUM 11.3 item 10)
    enum srv_mode  mode;             // transport: 9P (default) or byte stream
                                     // (P6-pouch-sockets, sub-chunk 12). Set at
                                     // srv_reserve, immutable through LIVE.
    u32            ring_msize;       // the service's conn ring class (CF-3 B):
                                     // SRVCONN_MSIZE (default) or
                                     // SRVCONN_BULK_MSIZE (a DMSRVBULK post).
                                     // Every conn minted for this service gets
                                     // rings of 2x this + a matching kernel-
                                     // client msize proposal. Set at
                                     // srv_reserve; part of the service
                                     // IDENTITY on a tombstone rebind (like
                                     // `mode` -- the F2 rebind discipline), so
                                     // an already-minted conn's geometry can
                                     // never disagree with a rebound poster.
    bool           cape;             // the identity cape (a DMSRVCAPE post;
                                     // IDENTITY-DESIGN 3.2): every attach
                                     // over this service is caped. Byte mode
                                     // only; set at srv_reserve and part of
                                     // the IDENTITY on a tombstone rebind,
                                     // like `mode` and `ring_msize`.
    bool           remote;           // the remote declaration (a DMSRVREMOTE
                                     // post; HAUL-DESIGN 4.8): every attach
                                     // over this service marks its session
                                     // remote. Either mode; set at srv_reserve
                                     // and part of the IDENTITY on a
                                     // tombstone rebind, like `cape`.

    bool           nowait;           // the listener's O_NONBLOCK (vote 222).
                                     // It is the open file's flag, and a post
                                     // has one: its handle cannot be copied.
                                     // Under the registry lock; off at every
                                     // post.

    // Accept backlog — a bounded FIFO ring of kernel-minted connections
    // awaiting SYS_SRV_ACCEPT. A client open enqueues one (holding a
    // srvconn_ref); the poster's accept dequeues it (the ref transfers to
    // the accepted connection Spoor). Mutated under the registry lock.
    struct SrvConn *backlog[SRV_BACKLOG_ROOM];
    u32            backlog_head;     // next-push index;  mod SRV_BACKLOG_ROOM
    u32            backlog_tail;     // next-pop  index;  mod SRV_BACKLOG_ROOM
    u32            backlog_count;    // entries buffered; 0..SRV_BACKLOG_ROOM
    struct Rendez  accept_rendez;    // the poster blocks here in SYS_SRV_ACCEPT

    // Pollers registered on the listener KObj_Srv handle (P5-poll-b). The
    // listener-ready signal is POLLIN when backlog_count > 0 (corvus has
    // a client waiting to accept); a tombstone surfaces POLLHUP.
    // Producers (srv_backlog_push_locked on a successful enqueue,
    // srv_proc_exit_notify on the tombstone, srv_registry_reset on a
    // drain) wake this list AFTER releasing the registry lock — the
    // accept_rendez wake's discipline (specs/poll.tla MakeReady).
    struct poll_waiter_list poll_list;

    // stalk-3a: back-pointer to the owning registry. Stamped once at
    // srv_registry_create (alongside `magic`), never cleared. Lets the
    // svc-taking API (srv_commit / srv_abort / srv_accept_blocking /
    // srv_backlog_depth / svc_listener_poll) reach the registry lock
    // without threading a separate `reg` argument through every signature.
    struct SrvRegistry *reg;
};

// F2 close (P5-corvus-srv-impl audit): pin the magic to offset 0. Read
// by `handle_release_obj` / `srv_handle_poll` / `devsrv_poll` /
// `sys_lookup_rw_handle` / `sys_srv_accept_for_proc` / `handle_close`
// to discriminate SrvService from SrvConn at a KObj_Srv handle's obj
// pointer. SrvConn's matching pin lives in `srvconn.h`.
_Static_assert(__builtin_offsetof(struct SrvService, magic) == 0,
               "magic at offset 0 — KObj_Srv handle-release / poll / accept "
               "paths read the first u64 of the obj to discriminate "
               "SrvService vs SrvConn");

// The devsrv Dev. dc='s' (Plan 9 #s); registered by dev_init().
extern struct Dev devsrv;

// =============================================================================
// Per-territory service registry (stalk-3a).
// =============================================================================
//
// STALK-DESIGN.md §5.1. `/srv` is namespace-resident: the registry is a
// heap-allocated, refcounted SrvRegistry reached THROUGH the mounted
// devsrv root Spoor (the root's `aux`), not a global or a Territory field
// (Plan-9-true — named through the namespace). Boot mounts one immortal
// registry on the kproc `/srv` synthetic dir. Login still inherits that
// boot registry; fresh per-session registries remain the D7 implementation
// target, not the current isolation mechanism.
//
// Registry-ref discipline (mirrors dev9p's attached_owner): EVERY devsrv
// Spoor instance carrying `aux = reg` holds exactly ONE registry ref — the
// mounted root, each clone_walk_zero cross-clone of it, and each
// /srv/<name> service-ref Spoor. devsrv_close drops exactly one. spoor_ref
// (same instance) adds NO registry ref; only a new instance (spoor_clone +
// walk0, or a fresh service-ref) does. The registry outlives any single
// Spoor. Each KObj_Srv listener slot and handle_get snapshot also holds
// one registry ref, released on close/put (poll puts only after its sweep).
// The registry is freed at the last srv_registry_unref.

#ifdef KERNEL_TESTS
// srv_registry_create — allocate a fresh registry (ref = 1; stamps each
// entry's permanent magic + poll_list + reg back-pointer). Returns NULL on
// OOM. The caller owns the initial reference.
struct SrvRegistry *srv_registry_create(void);
#endif // KERNEL_TESTS

// srv_registry_ref / srv_registry_unref — refcount. The last unref drains
// every pending connection (the srv_registry_reset teardown discipline)
// then frees. NULL-safe (unref). Extincts on corrupt magic / underflow.
void srv_registry_ref(struct SrvRegistry *reg);
void srv_registry_unref(struct SrvRegistry *reg);

// devsrv_attach_registry — mint a /srv root directory Spoor whose `aux` is
// `reg` (taking ONE registry ref). The mount source at boot + per session.
// Returns NULL on OOM (no ref taken). spoor_clunk of the returned root
// (on its last holder) runs devsrv_close, which drops the registry ref.
//
// CLONE CONTRACT (the dev9p-aux discipline; audit F3): a `spoor_clone` of
// a devsrv root carries a SHALLOW copy of `aux = reg` but holds NO registry
// ref. The clone's `aux` is UNOWNED until `devsrv.walk` takes ownership
// (its normalize-then-ref discipline). A caller that clones a devsrv root
// and then `spoor_clunk`s it WITHOUT an intervening `devsrv.walk` would
// make devsrv_close phantom-`srv_registry_unref` a ref the clone never
// took -- so a devsrv-root clone MUST pass through `devsrv.walk` (which
// every kernel path does: `stalk`'s clone_walk_zero + main-loop walk), or
// have its `aux` detached before clunk.
struct Spoor *devsrv_attach_registry(struct SrvRegistry *reg);

// srv_boot_registry — the one immortal registry mounted on kproc's /srv at
// boot. The create=post / open=connect path resolves it through the mounted
// /srv root; the in-kernel test harness uses it via the `_in` name-based
// cores + srv_registry_reset. NULL before devsrv_init.
struct SrvRegistry *srv_boot_registry(void);

#ifdef KERNEL_TESTS
// Cumulative registry lifecycle counters (tests verify drain-on-last-unref
// without dereferencing a freed registry). (created - destroyed) == live.
u64 srv_registry_total_created(void);
u64 srv_registry_total_destroyed(void);
#endif // KERNEL_TESTS

// =============================================================================
// Service registry.
// =============================================================================
//
// Posting (create=post -> devsrv_post_listener) is a reserve-then-commit
// two-phase post so a failing handle_alloc rolls back cleanly (the entry is
// never observably LIVE until the handle exists):
//
//   srv_reserve()  — claim a slot + name; the entry goes RESERVING.
//   srv_commit()   — RESERVING -> LIVE (handle allocated; post succeeded).
//   srv_abort()    — RESERVING -> prior (no handle number; rolled back).

#ifdef KERNEL_TESTS
// srv_lookup_in — find a service by name in an explicit `reg` (the devsrv
// open=connect / walk internal lookup). The in-kernel test harness uses it
// against srv_boot_registry() now that the name-only SYS_POST_SERVICE /
// SYS_SRV_CONNECT path is retired (stalk-3c). Takes the registry lock.
struct SrvService *srv_lookup_in(struct SrvRegistry *reg,
                                 const char *name, u8 name_len);
#endif // KERNEL_TESTS

// srv_proc_exit_notify — called by every Proc's last live thread out
// (kernel/proc.c proc_exit_last_out), on either exit path. Any
// LIVE service whose poster is `p` (matched by stripes) is TOMBSTONED:
// the name stays reserved, awaiting a joey-marked rebind. A Proc that
// never posted is a cheap no-op scan. Maps to specs/corvus.tla
// ServiceTombstone.
void srv_proc_exit_notify(struct Proc *p);

#ifdef KERNEL_TESTS
// srv_registry_count — number of non-FREE registry entries. Tests +
// diagnostics; takes the registry lock.
int srv_registry_count(void);
// How many trusted posts have found no place since the boot. The gates take the
// line about one for a failure: `quiet` leaves it out from here on.
u32 srv_full_told_for_test(bool quiet);
// Tests only: run inside devsrv_poll, between its kernel-attached check and
// the conn's sample, on every conn polled while set.
extern void (*volatile g_devsrv_poll_test_hook)(struct SrvConn *cn);
// Clears the hook; true if a test left it set.
bool devsrv_test_poll_hook_release(void);
#endif // KERNEL_TESTS

// devsrv_post_listener — the create=post path (stalk-3b, STALK-DESIGN.md §5.3
// / D2). A SYS_WALK_CREATE against a /srv directory (a devsrv root Spoor) is a
// service post: mint a KObj_Srv listener bound to `p` for service `name` in
// `root`'s registry and return its handle index. `mode` (derived by the
// caller from the create perm's DMSRVBYTE bit) selects byte- vs 9P-mode;
// `bulk` (the DMSRVBULK bit; CF-3 B) selects the SRVCONN_BULK_MSIZE ring
// class for every conn minted on this service (the default is
// SRVCONN_MSIZE). The bulk class is bounded authority: the poster is
// already MAY_POST_SERVICE-gated, and the per-conn cost is capped by the
// two-point ring-class policy x SRV_MAX_CONNS. `cape` (the DMSRVCAPE bit)
// capes every attach over the service (IDENTITY-DESIGN 3.2) and is refused
// unless `mode` is SRV_MODE_BYTE. `remote` (the DMSRVREMOTE bit) marks every
// attach over the service remote (HAUL-DESIGN 4.8), in either mode.
//
// Gated on PROC_FLAG_MAY_POST_SERVICE — the SAME one-way joey-stamped gate
// SYS_POST_SERVICE checks (CORVUS-DESIGN.md §6.1); an unmarked Proc gets -1.
// `root` MUST be a devsrv root (dc='s', aux = a SrvRegistry, SRV_REGISTRY_
// MAGIC) -- the caller (sys_walk_create_handler's devsrv branch) verifies that
// before calling; this re-reads the aux defensively. The post is the same
// reserve -> handle_alloc(KObj_Srv) -> commit two-phase as SYS_POST_SERVICE,
// rolled back via srv_abort on a full handle table. Returns hidx >= 0 or -1
// (bad args / unmarked Proc / oversized-or-non-printable name / name already
// LIVE-or-RESERVING / registry full / handle table full).
//
// Why a dedicated entry, not the Dev `.create` vtable slot: a listener is a
// KObj_Srv handle whose obj is a SrvService, but the generic
// sys_walk_create_handler installs the returned Spoor as a KOBJ_SPOOR. The
// post yields a different handle KIND, so it cannot ride the Spoor-returning
// create path; the handler branches to here and returns the hidx directly.
int devsrv_post_listener(struct Proc *p, struct Spoor *root,
                         const char *name, size_t name_len, enum srv_mode mode,
                         bool bulk, bool cape, bool remote);

// =============================================================================
// Per-connection layer (P5-corvus-srv-impl-a3b).
// =============================================================================
//
// A client Proc reaches corvus over its own kernel-minted connection (a
// SrvConn, <thylacine/srvconn.h>). The kernel mints + owns all transport
// (invariant C-23). CORVUS-DESIGN.md §6.2.

#ifdef KERNEL_TESTS
// devsrv_open_connect — the open=connect core (stalk-3b-β; STALK-DESIGN.md §5.2).
// `c` is a /srv/<name> service-ref Spoor (devsrv_walk's product); mint a SrvConn
// for `p`, enqueue it on the poster's accept backlog, and return the connection
// ENDPOINT as a KOBJ_SPOOR Spoor: a dev9p root (9p-mode, via the two-step
// p9_attached wrap) or a CLIENT-direction byte-conn Spoor (byte-mode, CSRVCLIENT).
// Returns NULL on bad-Spoor / no-LIVE-service / cap / OOM / handshake failure.
//
// The Dev.open vtable slot (devsrv_open) calls this with current_thread()->proc;
// the tests drive it with an explicit Proc.
struct Spoor *devsrv_open_connect(struct Proc *p, struct Spoor *c, int omode);

// devsrv_srv_connect_authorized -- (U) the connect gate's DECISION, extracted
// pure so every arm is assertable without building a Proc, a registry or a
// Spoor (STALK-DESIGN.md section 5.2 / D8). True iff this connect is admitted.
//
//   byte_mode     is the service byte-mode? A 9P-mode connect is never gated:
//                 the kernel does the Tattach itself and bounds every later
//                 message, whereas a byte connect hands over the RAW transport.
//   cap_posted    was the service posted under CAP_POST_SERVICE (a user's own
//                 scoped post) rather than the PROC_FLAG_MAY_POST_SERVICE TCB
//                 mark? Only a mark-posted (TCB) byte service is gated.
//   self_post     does the connector's `stripes` equal the poster's? A Proc may
//                 always dial a service it posted -- it IS the server, so the
//                 connect conveys nothing it does not already hold.
//   caps          the connector's live capability word.
bool devsrv_srv_connect_authorized(bool byte_mode, bool cap_posted,
                                   bool self_post, caps_t caps);
#endif // KERNEL_TESTS

// devsrv_open_errno -- the cause a refused connect left on the service-ref
// Spoor `c` (the devsrv twin of dev9p_open_errno; read through
// spoor_open_errno at the two open call sites). Returns a value in [-4095,-2],
// or -1 when `c` is not a devsrv service-ref Spoor or carries no cause.
s64 devsrv_open_errno(struct Spoor *c);

// srv_accept_blocking — the poster's accept: block until a connection is
// on `svc`'s accept backlog, then dequeue and return it. The returned
// SrvConn carries the one reference the backlog held — ownership passes
// to the caller. Returns NULL if `svc` ceased to be LIVE while blocked
// (the poster exited, or a test reset the registry).
//
// Caller ownership and one-active-accepter are checked under the registry
// lock. A concurrent accept returns NULL; the identity pin blocks rebind until
// the first call unwinds, including tombstone and interrupted-sleep paths.
struct t_stat;
struct SrvConn *srv_accept_blocking(struct SrvService *svc, u64 poster_stripes);
// As above, and a caught note ends the wait: NULL with *noted set, nothing taken
// (SYS_SRV_ACCEPT, ARCH 8.8.3). *noted is the caller's to initialize.
// *empty true: the listener does not wait (O_NONBLOCK) and no client stands there.
struct SrvConn *srv_accept_interruptible(struct SrvService *svc, u64 poster_stripes,
                                         bool *noted, bool *empty);

// The listener as an open file (vote 222). `poster_stripes` is the caller's: a handle
// whose service was tombstoned may name an entry that is another poster's by now, and
// must neither read nor write that one's flag. Such a handle is a socket that waits.
bool srv_listener_nowait(struct SrvService *svc, u64 poster_stripes);
void srv_listener_set_nowait(struct SrvService *svc, u64 poster_stripes, bool on);
void srv_listener_stat(struct SrvService *svc, u64 poster_stripes, struct t_stat *out);

// devsrv_make_conn_spoor — wrap an accepted SrvConn in a devsrv connection
// Spoor (dc='s', pre-opened). The Spoor's read/write route to the SrvConn
// server side; its close drops the SrvConn reference the caller passed.
// Returns NULL on OOM (the caller still owns `conn`'s reference).
struct Spoor *devsrv_make_conn_spoor(struct SrvConn *conn);

// devsrv_conn_of — the SrvConn behind a connection Spoor, or NULL if `c`
// is not a devsrv connection Spoor (a NULL / non-devsrv Spoor, or a devsrv
// root / service Spoor — discriminated by dc and the aux's first u64).
// SYS_SRV_PEER (P5-corvus-srv-impl-a3c) resolves corvus's accepted
// endpoint handle to its SrvConn through here.
struct SrvConn *devsrv_conn_of(struct Spoor *c);

#ifdef KERNEL_TESTS
// srv_backlog_depth — current accept-backlog depth of `svc`. Tests +
// diagnostics; takes the registry lock.
int srv_backlog_depth(struct SrvService *svc);
#endif // KERNEL_TESTS

// =============================================================================
// poll — readiness probe on a KObj_Srv handle (P5-poll-b).
// =============================================================================
//
// poll.c routes any KObj_Srv handle to this entry point. The KObj_Srv obj
// is either a SrvService (the listener — the handle SYS_POST_SERVICE
// returned) or a SrvConn (the client-side connection handle); the magic
// at offset 0 discriminates. SrvService is the corvus accept-listener
// case at v1.0; SrvConn handling is fail-closed POLLNVAL until the client
// connection poll story lands (no v1.0 caller polls its client handle —
// the client either drives 9P synchronously or, in joey's case, is the
// kernel-9P-client itself, neither of which uses poll on the KObj_Srv).
//
// Returns the masked revents. POLLNVAL is reported for a NULL / unknown-
// magic obj — a memory corruption or an unsupported KObj_Srv flavor.

short srv_handle_poll(void *obj, short events, struct poll_waiter *pw);

#ifdef KERNEL_TESTS
// The in-kernel tests' reach into devsrv.c (.claude/rules/kernel-code.md,
// "Cross-file declarations"): hooks compiled only with the tests, and
// functions that are static in a production build (VISIBLE_IF_KERNEL_TESTS).
void srv_registry_reset(void);
bool srv_test_accept_pin(struct SrvService *svc, int mode);
#endif // KERNEL_TESTS

#endif  // THYLACINE_DEVSRV_H
