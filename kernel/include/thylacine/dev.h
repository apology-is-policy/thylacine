// Dev vtable + bestiary registry — the kernel device model (P4-A).
//
// Per ARCHITECTURE.md §9.2. Every kernel device implements `struct Dev`,
// the verbatim Plan 9 vtable (with C99 const-correct typing). At boot,
// each Dev's `init` is called once; thereafter, attach/walk/open/read/
// write/close drive the device's namespace via Spoors.
//
// Naming (post-rename, see handoff 024):
//   - Plan 9 `Chan` -> Spoor.
//   - Plan 9 `devtab[]` -> bestiary[] (medieval-fauna catalog; on-brand
//     for the marsupial OS).
//   - The `Dev` typename + Walkqid kept verbatim (the conceptual fit is
//     already perfect; renaming would be churn).
//
// At v1.0 P4-A:
//   - bestiary[] is a fixed-size sentinel-terminated array. Devs are
//     registered by dev_register(). Order of registration is the boot
//     init order.
//   - dev_init() walks the bestiary calling each ->init(). Registered
//     devs whose init is NULL are skipped.
//   - dev_lookup_by_dc / dev_lookup_by_name are linear scans (bestiary
//     fits in cache; v1.0 has < 16 devs, lookup is rare).
//   - devnone is registered first by dev_init; it's the no-op stub for
//     unconfigured Spoors and an audit guard for "you forgot to attach
//     to a real Dev" bugs.
//
// Phase 4+ extensions (per ROADMAP §6.1):
//   - kernel-internal Devs land in P4-B (cons / null / zero / random),
//     P4-C (proc), P4-D (ctl), P4-E (ramfs).
//   - userspace-driver Devs (virtio-blk / virtio-net / virtio-input /
//     virtio-gpu) land in P4-I/J/K/L; they implement the vtable in
//     terms of 9P round-trips to a userspace driver process.

#ifndef THYLACINE_DEV_H
#define THYLACINE_DEV_H

#include <thylacine/retain.h>
#include <thylacine/types.h>

struct Spoor;
struct Walkqid;
struct Block;       // 9P-style block I/O carrier; defined when bread/bwrite-using devs land
struct poll_waiter; // <thylacine/poll.h>; the hook a polling thread installs on .poll
struct poll_snap;   // <thylacine/poll.h>; a remote fd's snapshot slot (.poll_snapshot)
struct t_stat;      // <thylacine/syscall.h>; the SYS_FSTAT native metadata record
struct t_timespec;  // <thylacine/syscall.h>; a SYS_WSTAT time
struct t_file_lock; // <thylacine/syscall.h>; SYS_FILE_LOCK's TEST answer
struct offer_box;   // <thylacine/mycelium.h>; what waits at the ends of a connection

// Dev.lock_sync's `how`.
#define DEV_LOCK_SYNC_RELEASE 1u
#define DEV_LOCK_SYNC_ACQUIRE 2u
#define DEV_LOCK_SYNC_TAKE    3u

// Per-call component cap for Dev.walk_attrs (POUNCE). Vtable-level so
// non-9P Devs and the resolver need no wire header; dev9p _Static_asserts
// it equals the wire's P9_MAX_WALK (the Twalkgetattr per-op bound).
#define DEV_WALK_ATTRS_MAX 16

// Distinguished Dev.walk_attrs return: THIS SESSION's backing server does
// not implement the fused op (Twalkgetattr is a Stratum extension; netd and
// any plain 9P2000.L peer answer it Rlerror ENOSYS). The resolver falls back
// to the per-component loop -- correctness identical, RPC count higher.
// Distinct from NULL (a REAL walk failure at the first component). Callers
// must NOT walkqid_free it. dev9p latches the answer per-session, so after
// the one probe RPC the sentinel returns instantly. dev9p answers it unlatched
// too when a multi-name walk failed and cannot say at which name: only the
// per-component loop can then tell what the caller may know. Native
// implementations (devramfs) never return it.
extern struct Walkqid dev_walk_attrs_unsupported;
#define DEV_WALK_ATTRS_UNSUPPORTED (&dev_walk_attrs_unsupported)

// Why a walk failed. Dev.walk and Dev.walk_attrs answer NULL with no errno of their
// own, so a Dev with a reason other than "no such name" records it with
// dev_walk_failed(-errno) just before that NULL, and a caller that reports errnos goes
// through dev_walk or dev_walk_attrs, whose *why is the reason as a T_E_* code, or 0 for
// a plain miss (ERRORS.md ER-2). The reason is read as the Dev returns, ahead of any
// cleanup that could walk again.
struct Spoor;
struct t_stat;
void dev_walk_failed(int rc);
struct Walkqid *dev_walk(struct Spoor *c, struct Spoor *nc, const char **name, int nname,
                         int *why);
struct Walkqid *dev_walk_attrs(struct Spoor *c, struct Spoor *nc, const char **names,
                               const size_t *name_lens, int nname, struct t_stat *sts,
                               int *why);

// The Plan 9 Dev vtable. ARCH §9.2 verbatim with C99 const additions on
// input strings (read-only inputs that were `char *` in 9front; we
// preserve the original typing for buffer params + `void *`/`u8 *` for
// I/O regions).
struct Dev {
    int          dc;     // device character ('-' for none, 'c' for cons, ...)
    const char  *name;   // human-readable name; matches bestiary entry

    // A-2d (IDENTITY-DESIGN.md sections 3.7.1 + 9.6): when true, the kernel
    // rwx-permission layer enforces owner/group/other access at walk/open/
    // create for Spoors backed by this Dev (reading mode/uid/gid via
    // .stat_native against the Proc's principal_id + groups). When false the
    // chokepoint skips the rwx check (handle-RIGHT gating only -- the v1.0
    // status quo). devramfs = true (system-owned -> real per-principal
    // enforcement); dev9p = true (A-3b: the host-bake stamps the pool
    // PRINCIPAL_SYSTEM-owned [mkfs --root-uid + stratumd --bake-owner-uid] +
    // SO_PEERCRED carries the connecting principal, so the server-reported uids
    // reconcile with the PRINCIPAL_SYSTEM boot chain -- the boot chain owns the
    // baked tree, so enforcement does not brick).
    bool         perm_enforced;

    // SYS_LSEEK is permitted only on Devs whose read/write HONOR the byte offset
    // (file content with a meaningful position): devramfs + dev9p set this true.
    // Stream / service / control Devs (devsrv conn+registry, devproc, devnotes,
    // devcons, devnone, devctl) leave it false (the zero default) -> lseek returns
    // -1 (POSIX ESPIPE). Was inferred from `.stat_native != NULL` until RW-4 R2-F2:
    // #957 (devsrv) and A-4b (devproc) added .stat_native to non-seekable Devs for
    // fstat, silently regressing lseek to succeed-on-an-unused-offset; an explicit
    // flag decouples "can fstat" from "can seek".
    bool         seekable;

    // Optional: whether `c` is a file whose bytes are there to be read: stored, or made
    // up by the kernel (/dev/zero). A read of one never makes the caller wait and ends
    // short at a page's or a message's end as well as at the file's, so a read of the
    // user's goes on until it has all it asked for or gets nothing. Without the hook, or
    // with a no, it is one question: the next could sleep with bytes in hand.
    bool  (*stored)(struct Spoor *c);

    // May this Dev's files back EXECUTABLE pages -- exec resolution, or a
    // file-backed PROT_EXEC mapping? An ALLOWLIST: devramfs + dev9p (the two
    // Devs that serve real file content) set it true; every other Dev leaves the
    // zero default and is refused. #217 F1.
    //
    // Why this is a FLOOR under the per-mount MNOEXEC flag rather than the same
    // thing: MNOEXEC is consulted via the (dc, devno) a file shares with its
    // mount source, which assumes devno names the MOUNTED INSTANCE. devenv
    // breaks that assumption on purpose -- devenv_walk stamps the env
    // devno of the Proc whose walk resolved the name (an I-1 fix: entry ids restart at 1 per Env, so without it two
    // Procs' unrelated variables claim to be the same file and the REVENANT
    // Image cache serves one the other's bytes). A container's /env files
    // therefore never match the /env mount source that viv installed, and NO
    // mount flag can ever cover them. An allowlist is immune to that whole class:
    // a Dev is non-exec-backing until it deliberately says otherwise, so a device
    // whose "files" are process state cannot become code however it is mounted.
    //
    // Allowlist and not a denylist, deliberately: a Dev added later is refused by
    // default and must opt in, rather than being exec-capable until someone
    // remembers to exclude it. Same discipline as SYS_MOUNT_VALID_FLAGS, and the
    // same lesson `seekable` above learned when it was inferred from
    // `.stat_native != NULL` and the inference turned out to be wrong.
    bool         may_back_exec;

    // may_back_mapping -- this Dev's files may back a file mapping (mmap, its
    // MAP_FIXED twin, burrow_map_file). Every other Dev's files are refused by
    // both mapping cores with -T_E_NODEV, Linux's answer for a file whose driver
    // has no mmap, after the argument, handle and exec checks (an exec request
    // answers the exec floor's -T_E_PERM first: Linux checks noexec before mmap).
    // Only a Dev whose files are sized content may opt in: dev9p and devramfs.
    // Opt-in, as may_back_exec is, because a Dev whose open Spoor keeps state
    // alive (a /ctl/procs snapshot, a pipe ring, a /srv connection, an /env
    // variable's Env) or whose bytes depend on the reader must never be
    // mappable by forgetting a flag (vote 113). Whether a mapping is shared
    // through the Image cache is a second question, asked per file of
    // content_versioned below: dev9p reaches every userspace 9P server, and a
    // session that has not proven itself a versioned content server maps
    // privately (vote 114). A Dev that backs exec backs mappings too;
    // dev_register enforces it.
    bool         may_back_mapping;

    // whole_messages -- not 0: a write to this Dev's files is one message and a read
    // returns bytes of one message, so the call's length is part of its meaning. The
    // value is the largest message in bytes: a longer read is staged as one of that size.
    // The syscall layer may shorten a byte stream's call when no kernel buffer is
    // to be had, because the caller loops; here that would send half a message, or
    // answer a short read the caller takes for a message's end. Such a call fails
    // with -T_E_NOMEM instead and moves nothing. A message has no offset, so
    // dev_register refuses this beside `seekable`. The largest message must be under
    // SYS_RW_MAX, the most one step of a call moves: a longer write reaches the Dev as
    // a first step of that size, and it refuses that.
    u32          whole_messages;

    // devno_per_walker -- this Dev's walk stamps a devno that depends on WHO is
    // walking rather than on the instance walked (devenv: the calling Proc's
    // Env, an I-1 fix). Every other Dev's walk preserves (dc, devno), which is
    // what lets the mount-table shed (ARCH 9.6.10) reason per device instance:
    // a mount point inside a reachable tree carries that tree's (dc, devno). A
    // Dev that breaks the premise says so here and is matched on dc alone --
    // the conservative direction (the shed may keep an entry, never drop a
    // reachable one). A new per-walk stamper that leaves this false makes the
    // shed drop live mounts.
    bool         devno_per_walker;

    // The device number of this Dev's Spoors, minted by dev_register. An attach of a
    // Dev with several instances gives its root one of its own instead. A Dev that
    // was never registered (a test's) has 0.
    u64          devno;

    // lends(c) -- may the resolver stand on `c`'s own position (spoor_lend) where it only
    // walks on from it or asks for its metadata? For a Dev whose walk takes something
    // bounded for the new position (a 9P fid): true while a zero-element walk of `c` would
    // decide nothing else. False, or no hook: the resolver clones, as a walk that stamps
    // its caller's instance (devno_per_walker) needs, and one that would fail.
    bool       (*lends)(struct Spoor *c);

    // again(c, why) -- `c` is a mount's source, and its server may be gone. The root of the
    // session that serves the same name now, referenced, which the resolver crosses into
    // instead (docs/NET-SUPERVISION-DESIGN.md); or NULL, and it crosses `c` as ever. With a
    // NULL, *why is the errno of a caller that ran out of memory, was interrupted or is the
    // server itself, else 0.
    // Sleeps while the name is opened. No hook: a source is never replaced.
    struct Spoor *(*again)(struct Spoor *c, int *why);
    // family(c) -- one value for the Spoors of every session that took another's place this
    // way, the first one's among them; NULL for a Spoor of none. What a mount says of its
    // source's device (MNOEXEC) holds for all of them. Constant for `c`; takes no lock.
    const void  *(*family)(const struct Spoor *c);
    // newest(c) -- the devno of the session that took the place of c's, 0 for none. Does not
    // sleep; called under a Territory's ns_lock.
    u64          (*newest)(const struct Spoor *c);

    // Lifecycle: called by the kernel.
    //   reset()    — re-initialize the dev (Plan 9 `dev->reset`);
    //                kernel-driven on hardware reset.
    //   init()     — called once by dev_init() during boot.
    //   shutdown() — called at orderly shutdown.
    void   (*reset)(void);
    void   (*init)(void);
    void   (*shutdown)(void);

    // Namespace ops.
    //   attach(spec) — produce a Spoor for the root of this dev's
    //                  namespace. spec is dev-specific (e.g., partition
    //                  number for a disk dev). Returns NULL on failure.
    //   walk(c, nc, name, nname) — advance from c through the path
    //                              components. Either reuses nc OR
    //                              ignores it and returns a fresh Spoor
    //                              inside the Walkqid. Walkqid->nqid
    //                              tells the caller how many components
    //                              succeeded. NULL with no dev_walk_failed
    //                              reads as "no such name".
    //   stat(c, dp, n) — write 9P stat to dp[0:n]; returns bytes
    //                    written or -1 on failure.
    //   stat_native(c, out) — Thylacine-native fstat surface (P6-pouch-
    //                    stratumd-boot sub-chunk 16b-gamma). Fill *out
    //                    with the file's metadata in struct t_stat shape.
    //                    Returns 0 on success, else a -errno (dev9p
    //                    returns the server's) or -1; SYS_FSTAT and stalk
    //                    pass a -errno in [-4095,-2] through and read
    //                    anything else as -T_E_IO (SYS_FSTAT reads a
    //                    -T_E_BADF as -T_E_IO too: its handle is live).
    //                    A NULL slot means "no
    //                    native stat available" (-T_E_IO): devcap and the
    //                    leaf Devs reached only by a direct attach
    //                    (devnull / devzero / devfull / devrandom) leave
    //                    it NULL.
    //   wstat_native(c, valid, mode, uid, gid, size, times) — Thylacine-
    //                    native chmod/chown/ftruncate/utimens surface (A-2a +
    //                    Go Stage 5 + G12; IDENTITY-DESIGN.md §9.5). Apply the
    //                    subset of (mode, uid, gid, size, times) selected by
    //                    the `valid` mask (T_WSTAT_* bits) to the file backed
    //                    by c. `times` is a KERNEL copy of {atime, mtime}, read
    //                    only for a _SET bit (NULL when none is set). Returns 0
    //                    on success, or a -errno in [-4095, -2]. NULL-permitted
    //                    (like .stat_native / .fsync): a NULL slot => SYS_WSTAT
    //                    answers EOPNOTSUPP. dev9p -> Tsetattr; read-only /
    //                    metadata-less Devs (devramfs at v1.0) leave it NULL.
    //                    The handler has already validated the mask + value
    //                    bounds; the Dev forwards to its backing.
    //                    A Dev exposing this MUST set .perm_enforced = true
    //                    (#47 audit F1): SYS_WSTAT's fd gate is kind-only, so
    //                    perm_wstat_check -- which runs only when
    //                    perm_enforced -- is the ONLY write-authority check on
    //                    the metadata path. dev_register extincts on a
    //                    wstat-capable Dev that does not enforce.
    struct Spoor   *(*attach)(const char *spec);
    struct Walkqid *(*walk)(struct Spoor *c, struct Spoor *nc,
                            const char **name, int nname);
    int             (*stat)(struct Spoor *c, u8 *dp, int n);
    int             (*stat_native)(struct Spoor *c, struct t_stat *out);
    // stat_landed(c, out): stat_native for fstat, which is asked for the times too. What
    // the Dev still holds of c's own writes reaches the file first, so the times are the
    // ones behind them. NULL: the Dev holds none, and stat_native tells all.
    int             (*stat_landed)(struct Spoor *c, struct t_stat *out);
    // wstat_bind(c): before SYS_WSTAT reads the stat its policy judges, make
    // stat_native report the file as it is now, not as it was at open. A failure
    // refuses the wstat with that errno. NULL-permitted.
    int             (*wstat_bind)(struct Spoor *c);
    int             (*wstat_native)(struct Spoor *c, u32 valid,
                                    u32 mode, u32 uid, u32 gid, u64 size,
                                    const struct t_timespec *times);

    // walk_attrs(c, nc, names, name_lens, nname, sts) — the walk-fused getattr
    // (POUNCE; docs/POUNCE-DESIGN.md §4). OPTIONAL (NULL-permitted, like
    // .fsync): a NULL slot means the resolver keeps the per-component
    // walk + stat_native loop — correctness identical, only the RPC count
    // differs. Only Devs whose backing can sample per-step attributes in one
    // operation set it (dev9p -> Twalkgetattr; devramfs -> the RAM table).
    //
    // Walks `nname` REAL components (the resolver never passes "." / "..")
    // from c in ONE operation, filling sts[0..nqid) with each walked
    // component's attributes. Names are (ptr, len) pairs — NOT necessarily
    // NUL-terminated (name_lens defines each extent; every len is
    // 1..SYS_WALK_OPEN_NAME_MAX); 1 <= nname <= DEV_WALK_ATTRS_MAX.
    //
    // The Walkqid contract SHARPENS Dev.walk's reuse-nc rule:
    //   - nc != NULL (the BIND form): nc is the caller's spoor_clone(c). On a
    //     FULL walk (w->nqid == nname) nc is transitioned (own backing fid for
    //     dev9p; qid = the leaf's) and w->spoor == nc. On a PARTIAL walk
    //     (w->nqid < nname) nc is left UNTOUCHED (still shallow-sharing c's
    //     aux — the caller detaches + unrefs it) and w->spoor == NULL: nothing
    //     was bound, nothing to clunk. This mirrors the Twalkgetattr session
    //     rule (new_fid binds only on a full walk).
    //   - nc == NULL (the QUERY form): a pure sample — no Spoor transitions,
    //     no fid binds on either end (dev9p sends newfid=P9_NOFID), and
    //     w->spoor == NULL always. The 1-RPC stat.
    //   - NULL return: the walk failed at the FIRST component (or transport /
    //     OOM), with its reason in dev_walk_failed. Nothing bound; nc untouched.
    struct Walkqid *(*walk_attrs)(struct Spoor *c, struct Spoor *nc,
                                  const char **names, const size_t *name_lens,
                                  int nname, struct t_stat *sts);

    // open_cached(c, names, name_lens, nname, sts) — the FID-LIFECYCLE cached
    // open (docs/FID-LIFECYCLE-DESIGN.md §3.3; refines I-38). OPTIONAL
    // (NULL-permitted, like .walk_attrs): stalk calls it on the FINAL run of a
    // plain read-only STALK_OPEN resolution (omode == 0 exactly) BEFORE the
    // normal bind walk. Names are (ptr, len) pairs like walk_attrs; 1 <= nname
    // <= DEV_WALK_ATTRS_MAX.
    //
    // The Dev attempts, wholly internally: an RPC-free eligibility hint; ONE
    // FORCED-WIRE walk of the run (the close-to-open revalidation, which MUST be
    // server-fresh, never served from a cache; its fid stays bound, unopened);
    // a snapshot of the leaf's full content at the fresh content-version; and
    // the mint of an OPENED read-only Spoor with no opened fid. A loose client's
    // mint sends nothing and binds nothing until the open first needs a fid.
    //
    //   - Success: returns the opened Spoor (one owned ref; its destroy waits
    //     for nothing unless a lock was granted on it) AND fills sts[0..nname) with the walk's FRESH per-component
    //     records. The CALLER (the resolver) then MUST run its fail-ordering
    //     post-scan on those records — per-component X-search, mount-membership
    //     scan, final-hop R/W perm — and destroy the Spoor on any denial or
    //     mount crossing; permission policy stays in the resolver (I-28/I-22),
    //     never in the Dev.
    //   - NULL: not servable (ineligible mode/type, coverage miss, budget,
    //     stale, OOM, wire failure). Nothing is bound and nothing is revealed
    //     to the caller; sts may be scribbled. The caller proceeds with the
    //     normal walk + open path, whose outcome is the observable one.
    //   - NULL after dev_walk_failed(-errno): the open must not go on (dev9p:
    //     a write-behind leg ended by a caught note or a death, or that could
    //     not land its run, LARDER-DESIGN 12.6). The caller fails it with EINTR
    //     at once, and with any other asks again one name at a time, for it has
    //     checked no directory of the run yet and no mount. The
    //     caller zeroes the thread's walk_errno before the call.
    // `c` may be lent (spoor_lend). This is the one hook whose result may hold on to its
    // base, and what it holds is then the lender, never `c`.
    struct Spoor *(*open_cached)(struct Spoor *c, const char *const *names,
                                 const size_t *name_lens, int nname,
                                 struct t_stat *sts);

    // Open / create / close.
    //   open(c, omode) — transition c from "walked" to "opened". Returns
    //                    c on success (typically with c->flag |= COPEN).
    //   create(c, name, omode, perm, gid)
    //                  — create `name` in the directory c (whose fid the
    //                    caller has already clone-walked so c is a private
    //                    cursor at the parent dir), then OPEN it. On success
    //                    c is mutated to refer to the new opened object and
    //                    returned (Plan 9 create semantics; mirrors open's
    //                    return shape). `perm` low 9 bits = mode; the DMDIR
    //                    bit selects a directory. `gid` is the new object's
    //                    group -- the parent directory's (IDENTITY-DESIGN 3.5
    //                    F-5) -- carried into the 9P gid field (the Dev treats
    //                    it as an opaque number -- identity-agnostic).
    //                    Returns NULL on failure (the caller
    //                    spoor_clunks c, which clunks the walked fid).
    //                    A read-only Dev returns NULL.
    //   close(c)       — release any per-Spoor resources held while open.
    //                    Called by spoor_clunk on the last drop. Returns 0,
    //                    or a negative error for work the close could not
    //                    hand on (dev9p: a staged run no closer could take);
    //                    close(2) reports that as EIO.
    struct Spoor *(*open)(struct Spoor *c, int omode);
    struct Spoor *(*create)(struct Spoor *c, const char *name, int omode,
                            u32 perm, u32 gid);
    int           (*close)(struct Spoor *c);
    //   fd_close(c, heard) -- c's last descriptor has closed, and c may live on
    //     behind other references (a map, a mount, a Loom registration). What
    //     close(2) owes happens here, on the closing thread, which may wait for a
    //     server: dev9p lands its staged run and releases its locks. 0, or a
    //     negative errno. heard says the caller hands that answer to a program; a
    //     loss nobody will hear is the close's own to report. Runs once: nothing
    //     publishes a Spoor whose count has reached zero. NULL-permitted, and may
    //     run again only when a lock call finds the close passed it.
    //     close, by contrast, runs at the last REFERENCE, which can fall on any
    //     thread (an exec evicting an image, a reap draining a mapping), so it
    //     must never wait on anything outside the kernel.
    //   lock_held(c) -- might a lock taken through c itself stand? fd_close
    //     would release it. A cheap read, may answer true after an unlock.
    //     NULL-permitted.
    int           (*fd_close)(struct Spoor *c, bool heard);
    //   held(c) -- the memory a Proc pays for, once, while a slot of its handle table
    //     names c (I-32; BROWSER-IPC-DESIGN section 9): how many pages, and where the
    //     claims on them are (retain.h). Fixed for c's life, but that a file with none
    //     may be given some once, through handle_held_give. Asked under the table lock,
    //     so it takes no lock and never waits; and only before c's first descriptor or
    //     while it has one, for the last close gives the memory back. That is fd_close,
    //     which a Dev with this must have too (dev_register): whatever else still
    //     refers to c by then (a call in flight, a mount, a Loom registration) is
    //     counted nowhere. NULL-permitted: nothing is counted. What the open of a union
    //     keeps is counted in its place, whatever the Dev (union_snap.pages).
    struct retainee (*held)(struct Spoor *c);
    //   offer_kind(c, &size) -- which kind of file c is to a process that is offered
    //     it (SYS_OFFER_HYPHA, ...), and its size; 0 while it is not ready to be. A
    //     Dev without it is never offered (I-4), and one may have it only when its
    //     last close waits for no other process and c reaches nothing but itself
    //     (BROWSER-IPC-DESIGN 6.3). It must have held, which is how the maker
    //     of an offer pays for it. Takes no lock and never waits. NULL-permitted.
    //   offers(c, &side) -- c is an end of a connection that offers can wait at: its
    //     box, and which side of it c is. Its fd_close shuts that side
    //     (offer_box_shut) and releases what waited there. It must have held, which is
    //     how a table knows its last handle to c. The box lives as long as c does. As
    //     offer_kind otherwise.
    u32               (*offer_kind)(struct Spoor *c, u64 *size);
    struct offer_box *(*offers)(struct Spoor *c, u32 *side);
    bool          (*lock_held)(struct Spoor *c);

    // I/O.
    //   read / write   — byte-stream I/O at offset.
    //   bread / bwrite — block-style I/O carrying a struct Block (used
    //                    by network + 9P transport devs).
    long           (*read)(struct Spoor *c, void *buf, long n, s64 off);
    struct Block  *(*bread)(struct Spoor *c, long n, s64 off);
    long           (*write)(struct Spoor *c, const void *buf, long n, s64 off);
    long           (*bwrite)(struct Spoor *c, struct Block *bp, s64 off);
    //   read_now / write_now -- read and write for a handle that does not wait:
    //     -T_E_AGAIN where the others sleep. A Dev that has them keeps "do not wait"
    //     (SYS_SET_NONBLOCK) for each HANDLE, because processes that share one of its
    //     files need not trust each other: CNONBLOCK, which every other Dev reads, is
    //     the open file's, and one holder could make another's call sleep. Both or
    //     neither (dev_register). NULL-permitted.
    long           (*read_now)(struct Spoor *c, void *buf, long n, s64 off);
    long           (*write_now)(struct Spoor *c, const void *buf, long n, s64 off);

    // Durability + enumeration (FS-mutation foundation; IDENTITY-DESIGN.md
    // section 9.2). Both are NULL-permitted (like .poll / .stat_native -- NOT
    // among the section-9.2 vtable-coverage 16); only Devs that genuinely back
    // these set them.
    //   fsync(c, datasync) — flush durable state (datasync 0 = full, 1 = data
    //                        only). NULL slot => SYS_FSYNC returns -1 (the Dev
    //                        has no durability barrier). dev9p -> Tsync;
    //                        in-memory-durable Devs (devramfs) implement a
    //                        no-op success.
    //   readdir(c, buf, n, off) — read the next run of 9P2000.L dirents into
    //                        buf at the Spoor's offset; return bytes (0 =
    //                        end-of-directory). NULL slot => SYS_READDIR
    //                        returns -1 (not a readdir-able directory).
    int            (*fsync)(struct Spoor *c, u32 datasync);
    // fsync_report(c) -- what a Loom FSYNC whose Tfsync succeeded is told: 0, or
    //   the negative errno of a lost run c's open has not been told of, once
    //   (LARDER-DESIGN 12.6, vote M32). Called under the 9P client's lock: it
    //   takes only a leaf lock and never blocks. NULL-permitted: told nothing.
    int            (*fsync_report)(struct Spoor *c);
    long           (*readdir)(struct Spoor *c, void *buf, long n, s64 off);

    // Rename + unlink (FS-mutation foundation FS-gamma; IDENTITY-DESIGN.md
    // §9.3). Both NULL-permitted (like .fsync / .readdir); only Devs that
    // genuinely back them set them (dev9p at v1.0). The directory Spoors are the
    // caller's looked-up cursors (NOT clone-walked — renameat/unlinkat operate
    // on the dirfid by name without transitioning it, unlike .create).
    //   rename(olddir, oldname, newdir, newname) — move `oldname` under olddir
    //     to `newname` under newdir; an existing destination is atomically
    //     replaced (POSIX rename / 9P Trenameat). olddir + newdir must share the
    //     dev (the SYS_RENAME handler checks) AND, for dev9p, the same session
    //     (dev9p_rename checks).
    //   unlink(parent, name, flags) — remove `name` under parent; flags 0 = a
    //     non-directory, SYS_UNLINK_REMOVEDIR = an empty directory (9P
    //     Tunlinkat).
    //
    // #80 CONTRACT CHANGE: both return 0 on success and a SPECIFIC `-T_E_*` on
    // failure — no longer a flat -1. The handlers propagate the value verbatim,
    // so an impl returning -1 would surface as the generic sentinel (rendered
    // EIO across the pouch boundary-line, per the T_E_PERM warning in
    // <thylacine/errno.h>) and re-open the errno-loss this closed. An impl that
    // forwards a SERVER errno must bound it first (dev9p_wire_errno). A NULL
    // slot => the syscall answers -T_E_OPNOTSUPP (this Dev has no such
    // operation), distinct from any verdict an impl can return.
    int            (*rename)(struct Spoor *olddir, const char *oldname,
                             struct Spoor *newdir, const char *newname);
    int            (*unlink)(struct Spoor *parent, const char *name, u32 flags);

    // readlink(c, buf, n) -- read the symlink target of c (a WALKED, unopened
    // Spoor whose qid carries QTSYMLINK) into buf (DISTRO D-1; docs/DISTRO.md
    // section 4.1). Returns the target length (> 0) on success, or a specific
    // -T_E_* on failure: -T_E_INVAL (the target exceeds n, or the node is not
    // a symlink server-side), -T_E_NOENT (degenerate empty target), a bounded
    // server errno otherwise (the dev9p_wire_errno discipline -- never a flat
    // -1, per the #80 contract note above).
    //
    // NULL-permitted (like .fsync / .rename): a NULL slot means symlinks on
    // this Dev are OPAQUE LEAVES -- the resolver does not expand them, so a
    // mid-path link answers ENOTDIR (the #79 gate) and a final link is the
    // quarry itself (T_E_LOOP under STALK_OPEN). Fail-closed by construction;
    // only dev9p mints QTSYMLINK at v1.0, and it implements the slot.
    long           (*readlink)(struct Spoor *c, char *buf, long n);

    // remote(c) -- does c belong to a session whose transport leaves the
    // machine (the remote declaration, HAUL-DESIGN 4.8)? The resolver contains
    // a symlink such a session serves beneath the mount it was reached through
    // (DISTRO 4.6). Read lock-free, so the answer must be fixed before c's
    // session published. NULL-permitted: a NULL slot is never remote.
    bool           (*remote)(struct Spoor *c);

    // content_versioned(c) -- are c's bytes versioned content, changed only
    // with a qid.vers bump and the same for every reader of c's session? Then
    // one Image of it may be shared between mappers and kept cached past its
    // last unmap. Otherwise each mapping of it gets its own Burrow, never
    // cached, which holds c only as long as a mapping does (vote 114; Linux
    // holds a mapped file exactly as long as the mapping). NULL-permitted: a
    // NULL slot is never versioned. Read lock-free; an answer may move from
    // false to true, never back.
    bool           (*content_versioned)(struct Spoor *c);

    // handover(c) -- c's last reference has gone and only the kernel keeps it
    // open (the image cache; spoor_keep): whatever c holds stops counting
    // against whoever opened it (ARCH 21.12 part 7). At most once for a Spoor,
    // on the thread that dropped the reference, and before c's close.
    // NULL-permitted. May sleep, as a close may: with c's session left to the cache
    // alone, the cache closes what it keeps of it (unheld, below).
    void           (*handover)(struct Spoor *c);

    // unheld(c) -- does nothing but the image cache hold c's session, so that nobody can
    // open a file of it any more? Then an image of it is not kept past its last unmap
    // (ARCH 21.12 part 7). NULL-permitted: a NULL slot is never unheld. Read under a
    // Burrow's lock: takes none, never sleeps. Never goes back to false for good.
    bool           (*unheld)(struct Spoor *c);

    // File locks (B-3h; ARCH 9.6.11). The lock state lives in the file's
    // server; these slots only forward to it. The first four are NULL-permitted
    // together: a Dev with no .lock answers SYS_FILE_LOCK -T_E_NOLCK. Each
    // returns 0 or a specific -T_E_* (a server errno bounded first, the
    // dev9p_wire_errno discipline).
    //   lock(c, type, start, len, test) -- act as the owner c names: take
    //     (SYS_FILE_LOCK_RD / _WR) or drop (_UN) the range on c's own fid, or,
    //     with `test` non-NULL, ask without changing anything and fill *test.
    //     Never waits on a conflict: it is -T_E_AGAIN, and the caller retries.
    //     An unlock that could not be sent for want of memory is sent again,
    //     after a wait only a death ends, until the server answers it or drops
    //     the owner's locks anyway (a dead session); in an exit's close it is
    //     sent once, and what it owes goes to a closer while another reference
    //     holds the open, and otherwise with the fid's clunk. A
    //     granted take leaves c reading what the server holds (lock-to-unlock
    //     consistency); every set-lock sends only after c's staged writes have
    //     landed or are lost, since an unlock and a conversion each give
    //     something up.
    //   lock_owner(c, err) -- mint an UNOPENED Spoor naming c's file with its
    //     own server-side owner (dev9p: a zero-name clone of c's fid). It is
    //     never published as a descriptor; only the Proc owner table holds
    //     it. NULL with *err set on failure.
    //   lock_same_file(a, b) -- do a and b name one file of one server? Called
    //     under the handle-table spinlock: it must not block. It may answer by
    //     what the two Spoors already know of their files.
    //   lock_sync(c, how) -- DEV_LOCK_SYNC_RELEASE: land c's staged writes
    //     before an unlock of its file, by any open of it in the Proc, or lose
    //     them, with the error on c. DEV_LOCK_SYNC_TAKE: the same before a take
    //     or a conversion, which can be refused: -T_E_NOLCK when the server has
    //     no room for them, and -T_E_INTR, the thread's note_call_unwound still
    //     set, when a caught note cancelled the flush; they stay staged, and the
    //     lock call answers that. DEV_LOCK_SYNC_ACQUIRE: from now
    //     on c reads what the server holds (dev9p: a cached open leaves its
    //     snapshot); asked before a take on c's file, and a failure refuses
    //     the take.
    //   lock_ident(c) -- learn what lock_same_file needs to tell c's file from
    //     a file that has since taken its number (dev9p: the inode generation,
    //     asked of the server once per Spoor). 0, or -T_E_STALE when c's file
    //     has died. May block. NULL-permitted: lock_same_file then answers
    //     alone.
    int            (*lock)(struct Spoor *c, u32 type, u64 start, u64 len,
                           struct t_file_lock *test);
    struct Spoor  *(*lock_owner)(struct Spoor *c, int *err);
    bool           (*lock_same_file)(struct Spoor *a, struct Spoor *b);
    int            (*lock_sync)(struct Spoor *c, u32 how);
    int            (*lock_ident)(struct Spoor *c);

    // Readiness probe — the SYS_POLL plumbing (§23.3; specs/poll.tla).
    //   poll(c, events, pw)
    //     Returns the subset of `events` currently ready on c. If `pw`
    //     is non-NULL, atomically registers it on the object's poll-
    //     hook list under the object's own lock — the load-bearing
    //     register-then-observe step. If `pw` is NULL the call is
    //     sample-only (a pass past the poll's deadline hooks nothing).
    //
    // A NULL .poll slot means the fd is always ready for the requested
    // events — the POSIX-correct answer for a regular file. Only Devs
    // with genuine readiness state (devpipe at v1.0; devsrv at
    // P5-poll-b) implement a real .poll.
    short         (*poll)(struct Spoor *c, short events, struct poll_waiter *pw);

    // Remote readiness (#98; <thylacine/poll.h> REMOTE READINESS;
    // specs/net_poll.tla). A Dev whose readiness lives in a server fills
    // all three of these INSTEAD of .poll; the poll core prefers them.
    //   poll_snapshot(c, events, s)
    //     Ask for c's readiness NOW. Either answers here (s->state
    //     ANSWERED, s->revents set, s->remote false: nothing to ask), or
    //     sets s->remote and sends a snapshot, leaving s->state SENT (or
    //     ANSWERED, if the answer beat the return) -- or UNSENT when a
    //     shortage kept it off the wire, never an error or a guess. The
    //     core calls again on an UNSENT slot to resend. The answer is
    //     written to s->revents, then s->state (RELEASE), then s->rendez
    //     is woken.
    //   poll_snapshot_release(c, s)
    //     The core is done with s. After it returns no answer will touch
    //     s, and a snapshot still unanswered has been flushed.
    //   poll_arm(c, events, pw)
    //     The call will park. Register pw on c's hook list, THEN ensure a
    //     request is on the wire that the server answers once c is ready
    //     for `events` (at once if it already is); its answer walks the
    //     list. Returns 1 when one is, 0 when a shortage left c uncovered:
    //     the core then bounds its park by the retry timer.
    void          (*poll_snapshot)(struct Spoor *c, short events,
                                   struct poll_snap *s);
    void          (*poll_snapshot_release)(struct Spoor *c, struct poll_snap *s);
    int           (*poll_arm)(struct Spoor *c, short events,
                              struct poll_waiter *pw);

    // Admin.
    //   remove — delete the file represented by c.
    //   wstat  — modify metadata (mode, length, atime/mtime, etc.).
    //   power  — set device power state (Plan 9 ARM-laptop heritage; we
    //            keep the slot for runtime PM hooks Phase 5+).
    void          (*remove)(struct Spoor *c);
    int           (*wstat)(struct Spoor *c, u8 *dp, int n);
    struct Spoor *(*power)(struct Spoor *c, int on);
};

// Bestiary (devtab) — sentinel-terminated array of registered Devs.
// Filled by dev_register(); the sentinel (NULL pointer) marks the end
// of the table. Iterators stop at the first NULL.
//
// At v1.0 P4-A the size is bounded — adding a Dev beyond the cap is a
// boot-time extinction. The cap is generous (32) for v1.0's expected
// 7-12 devs (cons, null, zero, random, proc, ctl, ramfs + ~5 driver
// classes) plus headroom.
#define BESTIARY_MAX 32

extern struct Dev *bestiary[];        // sentinel-terminated; size <= BESTIARY_MAX + 1

// devnone — the no-op stub Dev (dc='-'). All ops are safe no-ops or
// graceful failures (-1 / NULL). Anchors Spoors that haven't been
// attached to a real Dev yet, and serves as an audit guard: any Spoor
// observed with dev == &devnone in production code is a bug (you forgot
// to attach).
extern struct Dev devnone;

// Kernel-internal trivial Devs (P4-B): single-file leaf Devs that
// expose one resource each. The dc characters are unique kernel-wide.
extern struct Dev devcons;        // dc='c'  — UART console (write-only at v1.0)
extern struct Dev devnull;        // dc='0'  — bit bucket (writes consumed; reads return 0/EOF)
extern struct Dev devzero;        // dc='z'  — produces zeroes
extern struct Dev devfull;        // dc='f'  — full disk (writes fail; reads NUL-fill). P6 sub-chunk 11.
extern struct Dev devrandom;      // dc='r'  — CSPRNG (RNDR-backed at v1.0)
extern struct Dev devnotes;       // dc='n'  — per-Proc note queue (fd-first view). P6 sub-chunk 13a.

// Kernel-internal directory Devs (P4-C+).
extern struct Dev devproc;        // dc='p'  — /proc/<pid>/{status,cmdline,ctl,ns}
extern struct Dev devctl;         // dc='C'  — /ctl/{procs,memory,devices,kernel-base,sched}
extern struct Dev devramfs;       // dc='m'  — /ramfs/<file> from cpio newc initrd
extern struct Dev devdev;         // dc='d'  — /dev char-device directory (#57b)

// H-1 (SYS_FD_DEVCLASS): the effective device class of a devdev-backed Spoor.
// The /dev/cons leaf answers 'c' (the console -- same as a SYS_CONSOLE_OPEN
// fd, so is-a-terminal is exactly dc=='c'); every other leaf answers devdev's
// own 'd'. Callers pass a Spoor whose dev IS devdev; the leaf kind is read
// from the qid (devdev encodes kind in qid.path).
int devdev_fd_devclass(const struct Spoor *c);
extern struct Dev devhw;          // dc='H'  — DTB hardware inventory tree (Menagerie devhw)
extern struct Dev devpci;         // dc='P'  — /hw/pci mediated PCI topology (Menagerie 6b)
extern struct Dev devenv;         // dc='E'  — /env per-Proc environment (G15, Go Stage 4a)

// C2-k1b: is this Spoor the kernel console, by UNFORGEABLE device identity? True
// for both console doors -- devcons (the SYS_CONSOLE_OPEN Dev) and the devdev
// /dev/cons leaf. A 9P server cannot forge either. This deliberately does NOT
// key on CONS_STAT_QID_FLAG, which a dev9p-backed Spoor carries verbatim from
// the server (e.g. tapestryd's PANE_FLAG is the same bit 41), so the qid-bit
// test would let a server-backed fd impersonate the console.
bool spoor_is_console(struct Spoor *sp);

#ifdef KERNEL_TESTS
// devramfs diagnostics (used by tests).
int  devramfs_entry_count(void);       // loaded archive entries: files and directories
int  devramfs_root_child_count(void);  // entries whose parent is the root
int  devramfs_synth_dir_count(void);   // count of synthetic mount-point dirs (srv/proc/ctl/dev/hw/env)
bool devramfs_initialized(void);
int  devramfs_skipped_count(void);     // archive entries the load could not place
bool devramfs_truncated(void);         // the archive overflowed the entry table
#endif // KERNEL_TESTS

// =============================================================================
// Shared helpers for leaf-file Devs (P4-B).
// =============================================================================
//
// Most kernel-internal Devs at v1.0 are single-file leaves: one Spoor
// per opener; no walk; open succeeds for any mode; close releases the
// COPEN flag. Devs implement the read/write semantics that matter and
// inherit the lifecycle plumbing from these helpers.
//
// dev_simple_attach: spoor_alloc + populate qid (path=0, vers=0, type
// = the dev's qtype — typically QTFILE for a single-file leaf).
//
// dev_simple_open: mark COPEN, record the omode and start the cursor at 0
// (Plan 9 devopen). Returns c on success, NULL if c is NULL.
//
// dev_simple_close: clear COPEN. Per-Dev close hooks that need to
// release aux state should call dev_simple_close last.
// dev_all_stored: the .stored of a Dev that has no file of another kind.
struct Spoor *dev_simple_attach(struct Dev *d, u8 qtype);
struct Spoor *dev_simple_open(struct Spoor *c, int omode);
bool          dev_all_stored(struct Spoor *c);
void          dev_simple_close(struct Spoor *c);

// Bring up the device subsystem. Sequence:
//   1. spoor_init()             — SLUB cache for struct Spoor.
//   2. dev_register(&devnone)   — devnone is always first.
//   3. (future P4-B+ devs register themselves before this point or via
//      their own init shims called from dev_init.)
//   4. Walk bestiary[] calling each non-NULL dev->init().
//
// Idempotent guard extincts on re-call. Must run after slub_init.
void dev_init(void);

// Append `d` to bestiary[]. Extincts on:
//   - d == NULL
//   - d->dc collides with an already-registered dev
//   - d->name collides with an already-registered dev
//   - bestiary[] would exceed BESTIARY_MAX entries
//
// Returns the index where the dev was placed (>= 0). Lookups by dc and
// by name will find it after this call returns.
int dev_register(struct Dev *d);

#ifdef KERNEL_TESTS
// Look up a registered Dev by its device character. Returns NULL if no
// dev matches. Linear scan; v1.0 cost is negligible (< 16 entries).
struct Dev *dev_lookup_by_dc(int dc);

// Look up a registered Dev by its name (string-equality). Returns NULL
// on no match.
struct Dev *dev_lookup_by_name(const char *name);

// Number of Devs registered (excluding the sentinel). Tests use this to
// verify boot-time registration count.
int dev_count(void);
// The i-th registered Dev, in the order of registration.
struct Dev *dev_at(int i);
#endif // KERNEL_TESTS

// spoor_open_errno — the cause a FAILED `Dev.open` left on `c`, dispatched by
// the Spoor's Dev. Returns a value in [-4095,-2], or -1 when the Dev has no
// errno channel or recorded no specific cause (the caller then renders the
// generic EIO). Read ONLY after a `Dev.open` returned NULL, and before the
// Spoor is clunked (a clunk frees the Dev-private struct holding the cause).
s64 spoor_open_errno(struct Spoor *c);

#endif  // THYLACINE_DEV_H
