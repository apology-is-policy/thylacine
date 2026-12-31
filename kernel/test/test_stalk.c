// stalk resolver tests (stalk-1; A-5b-0; docs/STALK-DESIGN.md; invariant I-28).
//
// devramfs is a FLAT namespace (every file is a direct child of root), so it
// cannot exercise multi-component resolution, '..', or a mid-path X-search
// denial. These tests run against a small in-file fixture Dev (`stalkfix`) with
// a nested tree + varied perms + a self-referential node for the depth cap. The
// fixture is qid-based (no heap aux, like devramfs) so trail clunks are safe.
//
// Tree (uid/gid = PRINCIPAL_SYSTEM; the synthetic Proc is the SYSTEM owner, so
// the owner rwx bits decide -- no CAP_HOSTOWNER, so perm_check enforces):
//
//   / (0, 0755)
//   |-- a (1, 0755)
//   |   |-- b (2, 0644, file)
//   |   `-- deep (3, 0755)
//   |       `-- leaf (4, 0640, file)
//   |-- nox (5, 0644)            <- owner rw- (no x) -> X-search denies traversal
//   |   `-- sekret (6, 0600, file, unreachable through nox)
//   `-- loop (7, 0755)           <- "loop/loop/loop/..." is self-referential
//                                   (walk "loop" from node 7 -> node 7) to drive
//                                   the STALK_MAX_DEPTH cap.
//
// Coverage note (stalk-1 audit F2): the resolver's reuse-nc-contract-violation
// cleanup branch (a Dev.walk returning w->spoor != nc) is defense-in-depth
// inherited verbatim from the audited sys_walk_open_handler (F4) -- no real Dev
// violates the contract, and this fixture honors it, so that branch is not
// independently exercised. The dev9p-specific `nqid != 1` branch is likewise
// unreachable (dev9p returns NULL on a partial walk); the devramfs-shaped miss
// (nqid == 0) is covered by stalk.missing_component.

#include "test.h"

#include <thylacine/caps.h>
#include <thylacine/dev.h>
#include <thylacine/exec.h>
#include <thylacine/errno.h>    // errno-rollout: T_E_NOENT / T_E_ACCES assertions
#include <thylacine/handle.h>
#include <thylacine/memaccount.h>
#include <thylacine/path.h>     // #66: quarry->path assertions
#include <thylacine/perm.h>
#include <thylacine/proc.h>
#include <thylacine/retain.h>
#include <thylacine/sched.h>    // sched: the dying thread's yield-wait
#include <thylacine/thread.h>
#include <thylacine/spoor.h>
#include <thylacine/stalk.h>
#include <thylacine/syscall.h>   // struct t_stat, T_S_IFDIR/IFREG
#include <thylacine/territory.h> // stalk-2: mount / unmount / territory_alloc
#include <thylacine/types.h>
#include <thylacine/poll.h>
#include <thylacine/devsrv.h>
#include <thylacine/vivarium.h>

#include "../../mm/phys.h"
#include "../../mm/slub.h"

#include "../../arch/arm64/uart.h"

// POUNCE (docs/POUNCE-DESIGN.md): stalkfix implements Dev.walk_attrs, so the
// ENTIRE pre-existing battery below now resolves through the pounce fast path
// -- their unchanged expectations are the pounce==per-component-loop parity
// proof. stalkfix_nowa is the same tree WITHOUT the slot (the per-component
// loop), for explicit A/B parity assertions; the g_fix_*_calls counters prove
// which path engaged (non-vacuity).

// =============================================================================
// The fixture Dev.
// =============================================================================

struct fixnode {
    u64         path;
    u64         parent;
    const char *name;
    u8          type;   // QTDIR | QTFILE | QTSYMLINK
    u32         mode;   // low 9 rwx bits (the X-search reads owner bits)
    const char *target; // D-1: the symlink target (NULL for non-links)
};

static const struct fixnode g_fix[] = {
    { 0, 0, "/",      QTDIR,  0755u, NULL },
    { 1, 0, "a",      QTDIR,  0755u, NULL },
    { 2, 1, "b",      QTFILE, 0644u, NULL },
    { 3, 1, "deep",   QTDIR,  0755u, NULL },
    { 4, 3, "leaf",   QTFILE, 0640u, NULL },
    { 5, 0, "nox",    QTDIR,  0644u, NULL },
    { 6, 5, "sekret", QTFILE, 0600u, NULL },
    { 7, 0, "loop",   QTDIR,  0755u, NULL },
    { 8, 1, "nor",    QTFILE, 0200u, NULL },   // owner write-only: leaf-R deny
    { 9, 0, "xfile",  QTFILE, 0755u, NULL },   // #79: an EXECUTABLE file. The
                                         // only node whose x bit is set while
                                         // it is not a directory -- without it
                                         // the ENOTDIR gate could not be shown
                                         // to be mode-INDEPENDENT (every other
                                         // file here lacks x, so an x-first
                                         // ordering would answer EACCES and
                                         // look equally correct).

    // ---- D-1 symlinks (DISTRO.md section 4). Mode 0777 throughout: POSIX
    // ignores a symlink's own permission bits for traversal, and giving them
    // the widest bits keeps every leg's failure attributable to the FOLLOW
    // logic rather than to a perm denial.
    { 10, 0, "lnb",    QTSYMLINK, 0777u, "a/b" },      // relative, one hop
    { 11, 0, "lnabs",  QTSYMLINK, 0777u, "/a/b" },     // ABSOLUTE -> re-anchor
    { 12, 0, "lndir",  QTSYMLINK, 0777u, "a/deep" },   // link -> a DIRECTORY
    { 13, 0, "lnchain",QTSYMLINK, 0777u, "lnb" },      // link -> link -> file
    { 14, 0, "lnself", QTSYMLINK, 0777u, "lnself" },   // the cycle (ELOOP)
    { 15, 0, "lndead", QTSYMLINK, 0777u, "nosuch" },   // dangling
    { 16, 3, "lnup",   QTSYMLINK, 0777u, "../b" },     // '..'-bearing target:
                                         // resolves a/deep/lnup -> a/b, and
                                         // takes the RESTART arm (a pop needs
                                         // a 1:1 trail).
    { 17, 0, "lnnox",  QTSYMLINK, 0777u, "nox/sekret" },  // through a no-X dir
    { 18, 3, "lnleaf", QTSYMLINK, 0777u, "leaf" },     // MID-RUN link, so a
                                         // pounced run must split at it

    // ---- VIVARIUM section 13 (F1): a fresh, isolated subtree for the
    // pheno-mount symlink-re-anchor regression. `phx` is mounted MPHENO_LINUX in
    // one test; `lnaway` is an ABSOLUTE symlink pointing OUT of phx (to /xfile at
    // the root), so following it re-anchors the resolution out of the pheno
    // mount; `preal` is the plain-file control reached THROUGH the mount. Nothing
    // else in the fixture references phx, so it cannot perturb any other test.
    { 19,  0, "phx",    QTDIR,     0755u, NULL },
    { 20, 19, "lnaway", QTSYMLINK, 0777u, "/xfile" },
    { 21, 19, "preal",  QTFILE,    0644u, NULL },

    // ---- UM (union mounts): an isolated union subtree. `um1` + `um2` are two
    // mount SOURCES with a COLLIDING child name ("shared", distinct qids) plus
    // one unique child each; `umpt` is the empty union mount POINT. Nothing
    // else references them, so they cannot perturb any other test (the phx
    // pattern). The union walk must return the FIRST member's "shared"
    // (order/first-hit), fall through to member 2 for "only2", and miss
    // cleanly on a name in neither.
    { 22,  0, "um1",    QTDIR,  0755u, NULL },
    { 23, 22, "shared", QTFILE, 0644u, NULL },   // collides with qid 26
    { 24, 22, "only1",  QTFILE, 0644u, NULL },
    { 25,  0, "um2",    QTDIR,  0755u, NULL },
    { 26, 25, "shared", QTFILE, 0644u, NULL },   // same NAME as qid 23
    { 27, 25, "only2",  QTFILE, 0644u, NULL },
    { 28,  0, "umpt",   QTDIR,  0755u, NULL },   // the empty union mount point
    // Per-member X-skip: `uma` is a union member the caller cannot search
    // (0600, no owner-x -> X denied even for the SYSTEM owner, as nox proves);
    // `umb` is searchable (0755). Both hold "tgt" -- a union walk must SKIP the
    // unsearchable member and land on umb's tgt, NOT EACCES (Plan 9 union skip,
    // the divergence from a lone directory's EACCES).
    { 29,  0, "uma",    QTDIR,  0600u, NULL },   // X-denied union member
    { 30, 29, "tgt",    QTFILE, 0644u, NULL },   // shadowed (uma unsearchable)
    { 31,  0, "umb",    QTDIR,  0755u, NULL },   // searchable union member
    { 32, 31, "tgt",    QTFILE, 0644u, NULL },   // the one that wins
    { 33,  0, "umpt2",  QTDIR,  0755u, NULL },   // X-skip union mount point
    // Plan 9 unions: `umpt3` is a union mount point with CONTENTS of its own --
    // "own", which no member holds, and a "shared" colliding with um1's (23) and
    // um2's (26). A union started there searches it as the covered member.
    { 34,  0, "umpt3",  QTDIR,  0755u, NULL },
    { 35, 34, "own",    QTFILE, 0644u, NULL },
    { 36, 34, "shared", QTFILE, 0644u, NULL },

    // ---- DISTRO 4.6 (served links): qids FIX_SRV_LO..FIX_SRV_HI answer
    // remote while g_fix_remote_on (fix_remote), so their links are SERVED.
    // `srv` is an export holding its OWN xfile (38) beside the root's (9):
    // every escaping link aims at "xfile", and the qid it lands on says which
    // side of the anchor it resolved -- 38/40 contained, 9 escaped. `uR` is a
    // remote union member beside the local `uL`, both holding "secret".
    // `rsolo` is a remote-answering link in a LOCAL directory, whose anchor
    // can never be remote (the fail-closed refusal). Nothing else references
    // these nodes (the phx pattern).
    { 37,  0, "srv",    QTDIR,     0755u, NULL },
    { 38, 37, "xfile",  QTFILE,    0644u, NULL },
    { 39, 37, "d",      QTDIR,     0755u, NULL },
    { 40, 39, "xfile",  QTFILE,    0644u, NULL },
    { 41, 37, "abs",    QTSYMLINK, 0777u, "/xfile" },
    { 42, 39, "up",     QTSYMLINK, 0777u, "../../../xfile" },
    { 43, 37, "rel",    QTSYMLINK, 0777u, "d" },
    { 44, 39, "n1",     QTSYMLINK, 0777u, "../d2/n2" },   // -> a second served
    { 45, 37, "d2",     QTDIR,     0755u, NULL },          // link, whose rebuild
    { 46, 45, "n2",     QTSYMLINK, 0777u, "../../../xfile" }, // re-walks n1's '..'
    { 47, 39, "abs",    QTSYMLINK, 0777u, "/xfile" },      // the dirfd leg
    { 48,  0, "uR",     QTDIR,     0755u, NULL },
    { 49, 48, "secret", QTFILE,    0644u, NULL },
    { 50, 48, "ln",     QTSYMLINK, 0777u, "secret" },
    { 51, 48, "sub",    QTDIR,     0755u, NULL },
    { 52, 51, "ln2",    QTSYMLINK, 0777u, "../secret" },
    { 53, 60, "rsolo",  QTSYMLINK, 0777u, "../xfile" },
    // Local: the mount points, the local union member, rsolo's directory.
    { 54,  0, "smnt",   QTDIR,     0755u, NULL },
    { 55,  0, "spmnt",  QTDIR,     0755u, NULL },   // srv again, MPHENO_LINUX
    { 56,  0, "supt",   QTDIR,     0755u, NULL },   // the union [uL, uR]
    { 57,  0, "uL",     QTDIR,     0755u, NULL },
    { 58, 57, "secret", QTFILE,    0644u, NULL },
    { 59,  0, "lmnt",   QTDIR,     0755u, NULL },   // lsolo mounted here
    { 60,  0, "lsolo",  QTDIR,     0755u, NULL },
    // A union-handle base with no crossing on its trail: `lnout` is a served
    // ABSOLUTE link in uR (remote, FIX_SRV_LNOUT). Only the LOCAL member uL
    // holds `uonly` (62); the root holds its own (63), where a local absolute
    // target lands. A restart from the handle WITH its union would find 62.
    { 61, 48, "lnout",  QTSYMLINK, 0777u, "/uonly" },
    { 62, 57, "uonly",  QTFILE,    0644u, NULL },
    { 63,  0, "uonly",  QTFILE,    0644u, NULL },
    // Served links in uR whose targets no other member holds, so their landed
    // name walks back to them (stalk.landed_name's union legs).
    { 64, 48, "lnsub",  QTSYMLINK, 0777u, "sub" },
    { 65, 51, "ln3",    QTSYMLINK, 0777u, "../sub" },
    // The create errno order: `rx` may be searched but not written by its owner,
    // and holds a file, a directory and a dangling link. Nothing else references
    // these nodes (the phx pattern).
    { 66,  0, "rx",     QTDIR,     0555u, NULL },
    { 67, 66, "kid",    QTFILE,    0644u, NULL },
    { 68, 66, "sub",    QTDIR,     0755u, NULL },
    { 69, 66, "lnk",    QTSYMLINK, 0777u, "nosuch" },
    // Served links in uR that end at its top (stalk.served_covered_member).
    { 70, 48, "here",   QTSYMLINK, 0777u, "." },
    { 71, 51, "top",    QTSYMLINK, 0777u, ".." },
    { 72, 48, "slash",  QTSYMLINK, 0777u, "/" },
    // srv has the names of uR's links as well, and in its tree they lead elsewhere.
    { 73, 37, "ln",     QTSYMLINK, 0777u, "xfile" },
    { 74, 37, "sub",    QTDIR,     0755u, NULL },
    { 75, 74, "ln2",    QTSYMLINK, 0777u, "../xfile" },
    // Two mount sources that disagree about `t`; `g` is the first's alone.
    { 76,  0, "tdir",   QTDIR,     0755u, NULL },
    { 77, 76, "g",      QTDIR,     0755u, NULL },
    { 78, 76, "t",      QTDIR,     0755u, NULL },
    { 79,  0, "tfile",  QTDIR,     0755u, NULL },
    { 80, 79, "t",      QTFILE,    0644u, NULL },
    { 81, 77, "f",      QTFILE,    0644u, NULL },
};
#define FIX_SRV_LO 37u
#define FIX_SRV_HI 53u
#define FIX_SRV_LNOUT 61u
#define FIX_SRV2_LO 64u
#define FIX_SRV2_HI 65u
#define FIX_SRV3_LO 70u
#define FIX_SRV3_HI 75u
#define FIX_LOOP_PATH 7u
// The first symlink qid -- the boundary the fixture walk uses to answer
// readlink and that the tests reference by name.
#define FIX_LNB_PATH    10u
#define FIX_LNSELF_PATH 14u

static bool fix_streq(const char *a, const char *b) {
    while (*a && (*a == *b)) { a++; b++; }
    return *a == *b;
}

static const struct fixnode *fix_node(u64 path) {
    for (unsigned i = 0; i < sizeof(g_fix) / sizeof(g_fix[0]); i++) {
        if (g_fix[i].path == path) return &g_fix[i];
    }
    return NULL;
}

// #50: the create overlay -- a small MUTABLE extension of the static tree so
// SYS_OPEN_CREATE's core can be driven over the REAL resolver (cwd join,
// containment, X-search, the leaf rows). fix_create records nodes here;
// fix_walk_one / fix_stat_qid consult it after the static table. Reset
// per-test. Overlay qids start at 0x100, clear of the static table's.
#define FIXMADE_MAX  8
#define FIXMADE_BASE 0x100u
struct fixmade {
    u64  parent;
    char name[SYS_WALK_OPEN_NAME_MAX + 1];
    u64  path;
    u8   type;
    u32  mode;
};
static struct fixmade g_fixmade[FIXMADE_MAX];
static int g_fixmade_n;
static u64 g_fix_create_last_parent;   // parent qid of the LAST create -- the
                                       // cwd-parity witness reads this
static int g_fix_create_calls;

static void fixmade_reset(void) {
    g_fixmade_n = 0;
    g_fix_create_last_parent = (u64)-1;
    g_fix_create_calls = 0;
}

static const struct fixmade *fixmade_node(u64 path) {
    for (int i = 0; i < g_fixmade_n; i++)
        if (g_fixmade[i].path == path) return &g_fixmade[i];
    return NULL;
}

static bool fix_walk_one(u64 cur_path, const char *name, struct Qid *out) {
    out->path = 0; out->vers = 0; out->type = 0;
    out->pad[0] = out->pad[1] = out->pad[2] = 0;

    // Self-referential loop node: walking "loop" from node 7 returns node 7.
    if (cur_path == FIX_LOOP_PATH && fix_streq(name, "loop")) {
        out->path = FIX_LOOP_PATH;
        out->type = QTDIR;
        return true;
    }
    for (unsigned i = 0; i < sizeof(g_fix) / sizeof(g_fix[0]); i++) {
        if (g_fix[i].path == 0) continue;   // root has no name to walk to
        if (g_fix[i].parent == cur_path && fix_streq(name, g_fix[i].name)) {
            out->path = g_fix[i].path;
            out->type = g_fix[i].type;
            return true;
        }
    }
    // #50: the create overlay resolves like any other child.
    for (int i = 0; i < g_fixmade_n; i++) {
        if (g_fixmade[i].parent == cur_path &&
            fix_streq(name, g_fixmade[i].name)) {
            out->path = g_fixmade[i].path;
            out->type = g_fixmade[i].type;
            return true;
        }
    }
    return false;
}

// Path-engagement counters: which resolver path actually ran (non-vacuity --
// a pounce test that silently fell back to the per-component loop would
// otherwise pass hollowly).
static int g_fix_walk_calls;
static int g_fix_walkattrs_calls;
static int g_fix_walk0_calls;        // clones asked for, refused ones too
// A zero-name walk (the clone every crossing and anchor mints) fails while
// set: a dead session's Twalk. Set from a readlink hook, cleared by the test.
static bool g_fix_walk0_fail;
static void (*g_fix_walk0_hook)(void);   // != NULL: run by the next clone, once
static u64  g_fix_walk0_fail_qid;   // the same for the clone of this source only
static int  g_fix_walk0_fail_rc;    // the reason those clones record (0: none)
static int  g_fix_walk0_fail_skip;  // clones of that source let through first

static u32  g_fix_intr_walks;
static bool g_fix_walk_intr;
static bool g_fix_open_intr;
static u32  g_fix_intr_closes;
static bool g_fix_close_intr;

// A walk of this name under this parent (0: any) fails as a server's Rlerror does,
// with this reason, and learns nothing about the name. Reason 0 is a NULL with no reason
// given, as dev9p's short reply is. Skip counts matching walks let through first.
static const char *g_fix_walk_err_name;
static u64         g_fix_walk_err_parent;
static int         g_fix_walk_err_rc;
static int         g_fix_walk_err_skip;
static u64         g_fix_stat_err_qid;
static u64         g_fix_walk_err2_parent;
static int         g_fix_walk_err2_rc;
// A refusal above (the walk's first arm, a clone's, the stat's, the readdir's) also
// leaves the call's mark, as a caught note's unwind does (ARCH 8.8.3), and a stat or
// readdir refusal answers EINTR.
static bool        g_fix_err_marks;
static int         g_fix_err_rc;            // a stat or readdir refused without a mark (0: EIO)
static u64         g_fix_readdir_err_qid;   // a readdir of this directory is refused
static int         g_fix_readdir_calls;     // readdirs of an opened directory
static void      (*g_fix_readdir_hook)(void);   // != NULL: run by the next one, once
static u64         g_fix_stat_size;         // the size that every stat answers

// The leaf of a fused walk or a cached open with this name is refused as dev9p's
// write-behind leg refuses it, which a plain walk does not run (LARDER-DESIGN 12.6).
static const char *g_fix_leg_name;

static bool fix_leg_refused(const char *name) {
    if (!g_fix_leg_name || !fix_streq(name, g_fix_leg_name)) return false;
    dev_walk_failed(-T_E_NOSPC);
    return true;
}

static bool fix_walk_refused(u64 parent, const char *name) {
    if (!g_fix_walk_err_name || !fix_streq(name, g_fix_walk_err_name)) return false;
    if (g_fix_walk_err2_parent && g_fix_walk_err2_parent == parent) {
        dev_walk_failed(g_fix_walk_err2_rc);
        return true;
    }
    if (g_fix_walk_err_parent && g_fix_walk_err_parent != parent)      return false;
    if (g_fix_walk_err_skip > 0) { g_fix_walk_err_skip--; return false; }
    if (g_fix_walk_err_rc) dev_walk_failed(g_fix_walk_err_rc);
    if (g_fix_err_marks) current_thread()->note_call_unwound = true;
    return true;
}

static struct Walkqid *fix_walk(struct Spoor *c, struct Spoor *nc,
                                const char **name, int nname) {
    g_fix_intr_walks++;
    g_fix_walk_intr = g_fix_walk_intr || current_thread()->note_interruptible;
    if (!c || nname < 0) return NULL;
    if (nname == 0) g_fix_walk0_calls++;
    if (nname == 0 && g_fix_walk0_hook) {
        void (*hook)(void) = g_fix_walk0_hook;
        g_fix_walk0_hook = NULL;
        hook();
    }
    if (nname == 0 && (g_fix_walk0_fail ||
                       (g_fix_walk0_fail_qid && c->qid.path == g_fix_walk0_fail_qid &&
                        g_fix_walk0_fail_skip-- <= 0))) {
        if (g_fix_walk0_fail_rc) dev_walk_failed(g_fix_walk0_fail_rc);
        if (g_fix_err_marks) current_thread()->note_call_unwound = true;
        return NULL;
    }
    // R2-F1 regression: a 9P server rejects a Twalk (any nwname) from an OPENED
    // fid (Stratum h_walk: is_open -> EINVAL). The fixture must refuse what
    // production refuses, else the union readdir dedup -- which walks earlier
    // members to drop duplicate names -- passes here while silently failing on
    // dev9p (round-1 F1's inverse: a double LOOSER than production).
    if (c->flag & COPEN) return NULL;
    if (nname > 0) g_fix_walk_calls++;   // real steps only (0-walk = clone)
    if (nname > 0 && fix_walk_refused(c->qid.path, name[0])) return NULL;
    struct Walkqid *wq = walkqid_alloc(nname > 0 ? nname : 1);
    if (!wq) return NULL;

    struct Spoor *cur;
    if (nc) { cur = nc; cur->qid = c->qid; }
    else    { cur = spoor_clone(c); if (!cur) { walkqid_free(wq); return NULL; } }

    int n = 0;
    for (int i = 0; i < nname; i++) {
        struct Qid next;
        if (!fix_walk_one(cur->qid.path, name[i], &next)) break;
        cur->qid = next;
        wq->qid[n++] = next;
    }
    wq->spoor = cur;
    wq->nqid  = n;
    return wq;
}

static int fix_stat_qid(u64 qid_path, struct t_stat *out) {
    const struct fixnode *fn = fix_node(qid_path);
    u8  ntype;
    u32 nmode;
    if (fn) {
        ntype = fn->type;
        nmode = fn->mode;
    } else {
        // #50: overlay nodes stat like static ones (the A-2d parent check +
        // the dot gates + X-search must see a created directory as a real dir).
        const struct fixmade *m = fixmade_node(qid_path);
        if (!m) return -1;
        ntype = m->type;
        nmode = m->mode;
    }
    for (size_t i = 0; i < sizeof(*out); i++) ((u8 *)out)[i] = 0;
    out->mode     = ((ntype & QTDIR)     ? T_S_IFDIR :
                     (ntype & QTSYMLINK) ? T_S_IFLNK : T_S_IFREG) | nmode;
    out->nlink    = 1;
    out->qid_path = qid_path;
    out->qid_type = ntype;
    out->blksize  = 4096;
    out->size     = g_fix_stat_size;
    out->uid      = PRINCIPAL_SYSTEM;
    out->gid      = GID_SYSTEM;
    return 0;
}

// #84: counted, so the dot-arm X-check can PROVE it consumed the pounce's
// carried leaf record instead of issuing a fresh stat (the cost claim in
// stalk_tip_may_search is measured here, not asserted).
static int g_fix_stat_calls;
static void (*g_fix_stat_hook)(void);    // != NULL: run by the next stat, once

static int fix_stat_native(struct Spoor *c, struct t_stat *out) {
    if (!c || !out) return -1;
    void (*hook)(void) = g_fix_stat_hook;
    g_fix_stat_hook = NULL;
    if (hook) hook();
    if (g_fix_stat_err_qid && c->qid.path == g_fix_stat_err_qid) {
        if (!g_fix_err_marks) return g_fix_err_rc ? g_fix_err_rc : -T_E_IO;
        current_thread()->note_call_unwound = true;
        return -T_E_INTR;
    }
    g_fix_stat_calls++;
    return fix_stat_qid(c->qid.path, out);
}

// dev9p's answer to a multi-name walk that failed at a name it cannot name.
static bool g_fix_wa_unknown;
static int  g_fix_wa_unknown_in;   // > 0: the Nth multi-name walk from now answers it

// The POUNCE fixture walk_attrs. Honors the sharpened contract in
// <thylacine/dev.h>: transitions nc ONLY on a full walk; partial/query leave
// nc untouched and return w->spoor == NULL.
static struct Walkqid *fix_walk_attrs(struct Spoor *c, struct Spoor *nc,
                                      const char **names,
                                      const size_t *name_lens,
                                      int nname, struct t_stat *sts) {
    g_fix_intr_walks++;
    g_fix_walk_intr = g_fix_walk_intr || current_thread()->note_interruptible;
    if (!c || nname <= 0 || nname > DEV_WALK_ATTRS_MAX) return NULL;
    if (!names || !name_lens || !sts) return NULL;
    // Stratum refuses a Twalkgetattr from an OPENED fid exactly as it refuses a
    // Twalk (src/9p/server.c: is_open -> EINVAL on both). Until shed audit r4 F3
    // only fix_walk did, so a NAME resolved off an opened base took the pounce
    // here and passed -- the walk-from-opened class the dissolved-union rule got
    // wrong once was invisible to every name leg in this file.
    if (c->flag & COPEN) return NULL;
    g_fix_walkattrs_calls++;
    if (g_fix_wa_unknown && nname > 1) return DEV_WALK_ATTRS_UNSUPPORTED;
    if (nname > 1 && g_fix_wa_unknown_in > 0 && --g_fix_wa_unknown_in == 0)
        return DEV_WALK_ATTRS_UNSUPPORTED;

    struct Walkqid *wq = walkqid_alloc(nname);
    if (!wq) return NULL;

    u64 cur = c->qid.path;
    int n = 0;
    for (int i = 0; i < nname; i++) {
        char nb[SYS_WALK_OPEN_NAME_MAX + 1];
        size_t l = name_lens[i];
        if (l == 0 || l > SYS_WALK_OPEN_NAME_MAX) break;
        for (size_t k = 0; k < l; k++) nb[k] = names[i][k];
        nb[l] = '\0';
        if (fix_walk_refused(cur, nb) || fix_leg_refused(nb)) { walkqid_free(wq); return NULL; }
        struct Qid next;
        if (!fix_walk_one(cur, nb, &next)) break;
        if (fix_stat_qid(next.path, &sts[n]) != 0) break;
        cur = next.path;
        wq->qid[n++] = next;
    }
    wq->nqid = n;
    if (nc && n == nname) {
        nc->qid  = wq->qid[n - 1];
        wq->spoor = nc;
    } else {
        wq->spoor = NULL;
    }
    return wq;
}

static int g_fix_open_calls;
static struct Spoor *fix_open(struct Spoor *c, int omode) {
    g_fix_open_calls++;
    g_fix_open_intr = current_thread()->note_interruptible;
    if (!c) return NULL;
    c->flag |= COPEN;
    c->mode  = omode;
    return c;
}

// #50: the fixture create -- the dev9p create CONTRACT over the overlay:
// exclusive (an existing child answers NULL -- the errno-precision channel is
// dev9p-private, so the fixture's failure surfaces as the generic -1; the
// loopback tests in test_dev9p.c own the EEXIST-exact legs), transitions nc
// onto the new node OPENED and returns nc (the reuse-nc contract
// spoor_create_install enforces).
static struct Spoor *fix_create(struct Spoor *nc, const char *name, int omode,
                                u32 perm, u32 gid) {
    (void)gid;
    g_fix_create_calls++;
    if (!nc) return NULL;
    struct Qid q;
    if (fix_walk_one(nc->qid.path, name, &q)) return NULL;   // exists
    if (g_fixmade_n >= FIXMADE_MAX)           return NULL;
    struct fixmade *m = &g_fixmade[g_fixmade_n];
    m->parent = nc->qid.path;
    size_t l = 0;
    while (name[l] != '\0' && l < SYS_WALK_OPEN_NAME_MAX) {
        m->name[l] = name[l];
        l++;
    }
    m->name[l] = '\0';
    m->path = FIXMADE_BASE + (u64)g_fixmade_n;
    m->type = (perm & SYS_WALK_CREATE_DMDIR) ? QTDIR : QTFILE;
    m->mode = perm & 0777u;
    g_fixmade_n++;
    g_fix_create_last_parent = nc->qid.path;
    nc->qid.path = m->path;
    nc->qid.vers = 0;
    nc->qid.type = m->type;
    nc->flag |= COPEN;
    nc->mode  = omode;
    return nc;
}

// The fixture's removal and rename: the server's checks and errnos over the static
// tree, and a record of what was asked. Nothing leaves the tree, so each row of a
// table meets the same one.
struct fix_mut {
    int  calls;
    u64  dir, dir2;                          // the parents' qid paths
    char name[SYS_WALK_OPEN_NAME_MAX + 1];
    char name2[SYS_WALK_OPEN_NAME_MAX + 1];
    u32  flags;
};
static struct fix_mut g_fix_mut;

#define NOT_ASKED (~0ull)

static void fix_mut_clear(void) {
    g_fix_mut.calls   = 0;
    g_fix_mut.dir     = NOT_ASKED;
    g_fix_mut.dir2    = 0;
    g_fix_mut.name[0] = g_fix_mut.name2[0] = '\0';
    g_fix_mut.flags   = 0;
}

static void fix_mut_name(char *dst, const char *src) {
    size_t l = 0;
    for (; src[l] != '\0' && l < SYS_WALK_OPEN_NAME_MAX; l++) dst[l] = src[l];
    dst[l] = '\0';
}

static int fix_unlink(struct Spoor *parent, const char *name, u32 flags) {
    g_fix_mut.calls++;
    g_fix_mut.dir   = parent->qid.path;
    g_fix_mut.flags = flags;
    fix_mut_name(g_fix_mut.name, name);
    struct Qid q;
    if (!fix_walk_one(parent->qid.path, name, &q)) return -T_E_NOENT;
    bool isdir = (q.type & QTDIR) != 0;
    if (flags & SYS_UNLINK_REMOVEDIR)              return isdir ? 0 : -T_E_NOTDIR;
    return isdir ? -T_E_ISDIR : 0;
}

static int fix_rename(struct Spoor *od, const char *old, struct Spoor *nd,
                      const char *new) {
    g_fix_mut.calls++;
    g_fix_mut.dir  = od->qid.path;
    g_fix_mut.dir2 = nd->qid.path;
    fix_mut_name(g_fix_mut.name, old);
    fix_mut_name(g_fix_mut.name2, new);
    struct Qid q;
    return fix_walk_one(od->qid.path, old, &q) ? 0 : -T_E_NOENT;
}

static int fix_close(struct Spoor *c) {
    (void)c;                                     // qid-based: no heap aux
    g_fix_intr_closes++;
    g_fix_close_intr = g_fix_close_intr || current_thread()->note_interruptible;
    return 0;
}

// D-1: the fixture readlink. Counted so a test can prove the resolver issued
// exactly the expansions it should (a chain costs two, a cached answer would
// cost fewer -- there is no target cache at v1.0, and this is what would
// notice one appearing).
static int g_fix_readlink_calls;

// DISTRO 4.6: a hook run inside the readlink, between the walk that reached
// the link and the expansion that anchors it -- where a peer could change the
// namespace. NULL by default; a test clears it before its first assert.
static void (*g_fix_readlink_hook)(struct Spoor *c);

static long fix_readlink(struct Spoor *c, char *buf, long n) {
    if (!c || !buf || n <= 0) return -T_E_INVAL;
    g_fix_readlink_calls++;
    if (g_fix_readlink_hook) g_fix_readlink_hook(c);
    const struct fixnode *fn = fix_node(c->qid.path);
    if (!fn || !fn->target) return -T_E_INVAL;   // not a symlink (server-side)
    long i = 0;
    while (fn->target[i] != '\0') {
        if (i >= n) return -T_E_INVAL;           // target exceeds the caller's cap
        buf[i] = fn->target[i];
        i++;
    }
    return i;
}

// DISTRO 4.6: the remote declaration, per node. Off by default, so every other
// test resolves as before; a served-link test turns it on and back off BEFORE
// its first assert (TEST_ASSERT returns, and the global outlives the test).
static bool g_fix_remote_on;

static bool fix_remote(struct Spoor *c) {
    return g_fix_remote_on && c &&
           ((c->qid.path >= FIX_SRV_LO && c->qid.path <= FIX_SRV_HI) ||
            c->qid.path == FIX_SRV_LNOUT ||
            (c->qid.path >= FIX_SRV2_LO && c->qid.path <= FIX_SRV2_HI) ||
            (c->qid.path >= FIX_SRV3_LO && c->qid.path <= FIX_SRV3_HI));
}

// FID-LIFECYCLE cached-open fixture slot. Controllable: g_fix_co_enable false
// declines every attempt (the arm must fall back byte-identically); enabled, it
// resolves the run through the FIXTURE table (the "underlying tree" -- blind to
// mounts, exactly like a real Dev), fills FRESH sts, and mints an OPENED Spoor
// for a plain-file leaf. The counters prove engagement/minting non-vacuously.
static int  g_fix_co_calls;    // slot invocations (the arm consulted us)
static int  g_fix_co_minted;   // successful mints (the arm then post-scans)
static bool g_fix_co_enable;

static struct Spoor *fix_open_cached(struct Spoor *c, const char *const *names,
                                     const size_t *name_lens, int nname,
                                     struct t_stat *sts) {
    g_fix_co_calls++;
    if (!g_fix_co_enable) return NULL;
    if (!c || !names || !name_lens || !sts) return NULL;
    if (c->flag & COPEN) return NULL;   // Stratum: no walk from an opened fid (fix_walk_attrs)
    if (nname <= 0 || nname > DEV_WALK_ATTRS_MAX) return NULL;
    u64 cur = c->qid.path;
    for (int i = 0; i < nname; i++) {
        char nb[SYS_WALK_OPEN_NAME_MAX + 1];
        size_t l = name_lens[i];
        if (l == 0 || l > SYS_WALK_OPEN_NAME_MAX) return NULL;
        for (size_t k = 0; k < l; k++) nb[k] = names[i][k];
        nb[l] = '\0';
        if (fix_walk_refused(cur, nb) || fix_leg_refused(nb)) return NULL;
        struct Qid next;
        if (!fix_walk_one(cur, nb, &next)) return NULL;
        if (fix_stat_qid(next.path, &sts[i]) != 0) return NULL;
        cur = next.path;
    }
    if (sts[nname - 1].qid_type & QTDIR) return NULL;   // plain files only
    struct Spoor *co = spoor_clone(c);
    if (!co) return NULL;
    co->qid.path = sts[nname - 1].qid_path;
    co->qid.vers = 0;
    co->qid.type = sts[nname - 1].qid_type;
    co->flag |= COPEN;
    co->mode  = 0;
    g_fix_co_minted++;
    return co;
}

// UM: enumerate `c`'s children as 9P2000.L dirents for the union readdir merge
// tests. Children = fixnodes whose parent == c->qid.path (self-parent root
// excluded). Cookie = a 1-based ordinal in array order (monotonic, like
// devramfs), so union_readdir_run's per-member cursor advances correctly.
static long fix_readdir(struct Spoor *c, void *buf, long n, s64 off) {
    if (!c || !buf) return -1;
    // UM-8 F1 REGRESSION: mirror the PRODUCTION contract -- dev9p issues
    // Treaddir on the fid and Stratum's h_readdir refuses (EINVAL) a fid that
    // was never opened (is_open). The pre-UM-8 union readdir crossed each member
    // via clone_walk_zero (a Twalk clone, never Dev.open'd) then called readdir,
    // so every dev9p member silently vanished (UM-7 F1, the P0). This fixture
    // used to readdir an UNOPENED Spoor happily -- a test double LOOSER than
    // production, so the P0 passed green. Gating on COPEN makes the union readdir
    // tests fail on the old cross-without-open path and pass ONLY on the
    // opened-member snapshot (union_snap).
    if (!(c->flag & COPEN)) return -1;
    g_fix_readdir_calls++;
    void (*hook)(void) = g_fix_readdir_hook;
    g_fix_readdir_hook = NULL;
    if (hook) hook();
    if (g_fix_readdir_err_qid && c->qid.path == g_fix_readdir_err_qid) {
        if (!g_fix_err_marks) return g_fix_err_rc ? g_fix_err_rc : -T_E_IO;
        current_thread()->note_call_unwound = true;
        return -T_E_INTR;
    }
    u8 *out = (u8 *)buf;
    long len = 0;
    u64  ord = 0;
    int  nfix = (int)(sizeof(g_fix) / sizeof(g_fix[0]));
    for (int i = 0; i < nfix; i++) {
        if (g_fix[i].parent != c->qid.path) continue;
        if (g_fix[i].path   == c->qid.path) continue;   // exclude a self-parent root
        ord++;
        if ((s64)ord <= off) continue;                  // resume: already delivered
        const char *nm = g_fix[i].name;
        u32 nlen = 0; while (nm && nm[nlen]) nlen++;
        long entry = 24 + (long)nlen;
        if (len + entry > n) break;                     // batch full
        u8 *e = out + len;
        for (long b = 0; b < entry; b++) e[b] = 0;
        e[0] = (g_fix[i].type & QTDIR) ? QTDIR : 0;                 // qid.type
        for (int b = 0; b < 8; b++)                                 // qid.path @5..12
            e[5 + b] = (u8)((u64)g_fix[i].path >> (8 * b));
        for (int b = 0; b < 8; b++)                                 // offset cookie @13..20
            e[13 + b] = (u8)(ord >> (8 * b));
        e[21] = (g_fix[i].type & QTDIR) ? 4 : 8;                    // d_type (cosmetic)
        e[22] = (u8)(nlen & 0xff);
        e[23] = (u8)((nlen >> 8) & 0xff);
        for (u32 b = 0; b < nlen; b++) e[24 + b] = (u8)nm[b];
        len += entry;
    }
    return len;
}

static bool fix_lends(struct Spoor *c) { (void)c; return true; }

// The fixture Dev. dc is a test-only sentinel; it is NOT dev_register'd, so the
// dc never collides with a real Dev (stalk reaches it only through the Spoors we
// hand it directly).
static struct Dev stalkfix = {
    .dc            = (int)'Z',
    .name          = "stalkfix",
    .perm_enforced = true,
    .attach        = NULL,   // we mint the root via dev_simple_attach(&stalkfix,...)
    .walk          = fix_walk,
    .lends         = fix_lends,      // as dev9p
    .walk_attrs    = fix_walk_attrs,   // POUNCE: the whole battery runs the fast path
    .open_cached   = fix_open_cached,  // FID-LIFECYCLE: the resolver-arm tests
    .stat_native   = fix_stat_native,
    .open          = fix_open,
    .close         = fix_close,
    .readlink      = fix_readlink,   // D-1: the expansion RPC
    .remote        = fix_remote,     // DISTRO 4.6: served links
    .create        = fix_create,     // #50: the SYS_OPEN_CREATE battery
    .rename        = fix_rename,
    .unlink        = fix_unlink,
    .readdir       = fix_readdir,    // UM: the union readdir merge tests
};

// The A/B twin: the SAME tree with NO walk_attrs slot -- resolves through the
// per-component loop. The parity test runs identical paths on both and
// asserts identical outcomes.
static struct Dev stalkfix_nowa = {
    .dc            = (int)'X',
    .name          = "stalkfix_nowa",
    .perm_enforced = true,
    .attach        = NULL,
    .walk          = fix_walk,
    .lends         = fix_lends,      // as dev9p
    .stat_native   = fix_stat_native,
    .open          = fix_open,
    .close         = fix_close,
    .readlink      = fix_readlink,   // D-1: the expansion RPC
    .remote        = fix_remote,     // DISTRO 4.6: served links
};

static struct Spoor *fix_root_nowa(void) {
    return dev_simple_attach(&stalkfix_nowa, QTDIR);
}

// Mint the fixture root Spoor (qid.path 0, QTDIR). Caller owns the ref.
static struct Spoor *fix_root(void) {
    return dev_simple_attach(&stalkfix, QTDIR);
}

// fix_open_replace -- an open that returns a DISTINCT owned Spoor, mirroring
// devsrv open=connect (opening a /srv/<name> node yields a different connection-
// endpoint Spoor: a dev9p root for 9p-mode, a byte-conn Spoor for byte-mode).
// Mints a fresh clone stamped with a marker; leaves c's ref untouched (stalk
// clunks the spent quarry). Drives the stalk-3b-β STALK_OPEN open-returns-a-new-
// Spoor branch (stalk.c). dev9p / devramfs / fix_open return c in place instead.
static struct Spoor *fix_open_replace(struct Spoor *c, int omode) {
    if (!c) return NULL;
    struct Spoor *rep = spoor_clone(c);
    if (!rep) return NULL;
    rep->flag    |= COPEN;
    rep->mode     = omode;
    rep->qid.vers = 0xBEEFu;   // marker proving the returned Spoor != the quarry
    return rep;
}

static struct Dev stalkfix_replace = {
    .dc            = (int)'Y',
    .name          = "stalkfix_replace",
    .perm_enforced = true,
    .attach        = NULL,
    .walk          = fix_walk,
    .lends         = fix_lends,      // as dev9p
    .walk_attrs    = fix_walk_attrs,
    .stat_native   = fix_stat_native,
    .open          = fix_open_replace,
    .close         = fix_close,
    .readlink      = fix_readlink,   // D-1: the expansion RPC
};

static struct Spoor *fix_root_replace(void) {
    return dev_simple_attach(&stalkfix_replace, QTDIR);
}

// #66 F2: a replacement-open whose result carries NO namespace name -- the
// FAITHFUL devsrv open=connect shape (devsrv mints a FRESH endpoint Spoor via
// devsrv_attach / p9_attached_root_spoor, which has its own attach-seed path
// "/" or NULL, NEVER the quarry's "/srv/<name>"). fix_open_replace above clones
// the quarry (sharing its path), so it canNOT prove the adoption-arm transplant;
// this one drops the path so the test is NON-VACUOUS: without the F2 transplant
// the adopted Spoor's name would be NULL, not the walked path.
static struct Spoor *fix_open_replace_nopath(struct Spoor *c, int omode) {
    if (!c) return NULL;
    struct Spoor *rep = spoor_clone(c);
    if (!rep) return NULL;
    rep->flag    |= COPEN;
    rep->mode     = omode;
    rep->qid.vers = 0xBEEFu;
    if (rep->path) { path_unref(rep->path); rep->path = NULL; }   // a nameless mint
    return rep;
}

static struct Dev stalkfix_replace_nopath = {
    .dc            = (int)'Z',
    .name          = "stalkfix_replace_nopath",
    .perm_enforced = true,
    .attach        = NULL,
    .walk          = fix_walk,
    .lends         = fix_lends,      // as dev9p
    .walk_attrs    = fix_walk_attrs,
    .stat_native   = fix_stat_native,
    .open          = fix_open_replace_nopath,
    .close         = fix_close,
    .readlink      = fix_readlink,   // D-1: the expansion RPC
};

static struct Spoor *fix_root_replace_nopath(void) {
    return dev_simple_attach(&stalkfix_replace_nopath, QTDIR);
}

// A synthetic SYSTEM Proc with no caps -- the owner of every fixture node, so
// perm_check decides on the owner rwx bits (no CAP_HOSTOWNER bypass; I-22).
static void mkproc_system(struct Proc *p) {
    for (size_t i = 0; i < sizeof(*p); i++) ((u8 *)p)[i] = 0;
    p->principal_id   = PRINCIPAL_SYSTEM;
    p->primary_gid    = GID_SYSTEM;
    p->supp_gid_count = 0;
    p->caps           = CAP_NONE;
}

// =============================================================================
// Tests.
// =============================================================================

void test_stalk_resolve_multi(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    struct Spoor *q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0 /*OREAD*/);
    TEST_ASSERT(q != NULL, "resolve a/b");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/b -> qid 2 (b)");
    TEST_ASSERT((q->flag & COPEN) != 0, "b is opened (STALK_OPEN)");
    spoor_clunk(q);
    spoor_unref(root);
}

static void open_only_step_case(struct Spoor *root, const char *what) {
    struct Proc p; mkproc_system(&p);
    TEST_ASSERT(root != NULL, what);
    struct Thread *t = current_thread();

    g_fix_intr_walks = 0;
    g_fix_walk_intr  = false;
    g_fix_open_intr  = false;
    t->note_interruptible = true;
    struct Spoor *q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0 /*OREAD*/);
    bool after = t->note_interruptible;
    t->note_interruptible = false;
    TEST_ASSERT(q != NULL, "resolve a/b");
    TEST_ASSERT(g_fix_intr_walks != 0, "the resolver walked");
    TEST_ASSERT(!g_fix_walk_intr, "no walk may unwind");
    TEST_ASSERT(g_fix_open_intr, "the open may");
    TEST_ASSERT(after, "the flag is the call's again");
    spoor_clunk(q);

    g_fix_open_intr = true;
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0 /*OREAD*/);
    TEST_ASSERT(q != NULL, "resolve a/b, not interruptible");
    TEST_ASSERT(!g_fix_open_intr, "a call that may not unwind does not start at its open");
    TEST_ASSERT(!t->note_interruptible, "and stays that way");
    spoor_clunk(q);
    spoor_unref(root);
}

// A call's interruptible wait is its open: a failed walk has no errno to carry EINTR
// and would read as ENOENT. Both walk shapes, the fused and the per-component. What
// follows the open, the trail's release, must complete too.
void test_stalk_open_is_the_only_interruptible_step(void) {
    g_fix_intr_closes = 0;
    g_fix_close_intr  = false;
    open_only_step_case(fix_root(), "fix_root");
    open_only_step_case(fix_root_nowa(), "fix_root_nowa");
    TEST_ASSERT(g_fix_intr_closes != 0, "the resolver released its trail");
    TEST_ASSERT(!g_fix_close_intr, "nothing after the open may unwind");
}

void test_stalk_resolve_deep(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    struct Spoor *q = stalk(&p, root, "a/deep/leaf", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/leaf");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "a/deep/leaf -> qid 4 (leaf)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_leading_and_double_slash(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // Leading '/' + a '//' both collapse to empty components.
    struct Spoor *q = stalk(&p, root, "/a//b", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve /a//b");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "/a//b -> qid 2 (b)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_dot_noop(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    struct Spoor *q = stalk(&p, root, "a/./b", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/./b");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/./b -> qid 2 (b)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_dotdot_pop(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // a/deep/../b : 'deep' is popped (back to a), then b resolves.
    struct Spoor *q = stalk(&p, root, "a/deep/../b", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/../b");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/deep/../b -> qid 2 (b)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_dotdot_containment(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // '..' at the base is a no-op (cannot escape above root, I-28): the leading
    // ".." run nets back to root, then "a" resolves from root.
    struct Spoor *q = stalk(&p, root, "../../a", 7, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve ../../a (contained)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "../../a -> qid 1 (a), never escaped");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_xsearch_deny(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // 'nox' is 0644 (owner rw-, no x) -> the per-component X-search denies
    // traversal INTO it, so sekret is unreachable even though it exists.
    struct Spoor *q = stalk(&p, root, "nox/sekret", 10, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "nox/sekret denied at the X-search on nox");
    spoor_unref(root);
}

void test_stalk_missing_component(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    struct Spoor *q = stalk(&p, root, "a/nope", 6, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "a/nope -> miss -> NULL");
    spoor_unref(root);
}

// A fused run that failed at a name the Dev cannot name decides nothing: the
// resolver walks name by name, so each X gate runs in order and a name that
// exists stays resolvable.
void test_stalk_walk_attrs_unknown_failure(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    g_fix_wa_unknown = true;
    int e = -12345;
    struct Spoor *deny = stalk_err(&p, root, "nox/sekret", 10, STALK_OPEN, 0, &e);
    u64 deny_e = (u64)e;
    e = -12345;
    struct Spoor *miss = stalk_err(&p, root, "a/nope", 6, STALK_OPEN, 0, &e);
    u64 miss_e = (u64)e;
    struct Spoor *ok = stalk_err(&p, root, "a/b", 3, STALK_OPEN, 0, &e);
    g_fix_wa_unknown = false;
    TEST_ASSERT(deny == NULL, "nox/sekret is denied");
    TEST_EXPECT_EQ(deny_e, (u64)T_E_ACCES, "as ACCES: nox's X gate ran");
    TEST_ASSERT(miss == NULL, "a/nope misses");
    TEST_EXPECT_EQ(miss_e, (u64)T_E_NOENT, "as NOENT");
    TEST_ASSERT(ok != NULL, "a/b still resolves");
    if (ok) spoor_clunk(ok);
    spoor_unref(root);
}

// errno-rollout (ER-1): stalk_err writes the cause so SYS_OPEN returns the real
// -errno. The keystone: a missing path -> -T_E_NOENT (Go's os.IsNotExist true ->
// the O_CREATE create-or-open fallback fires) instead of the bare -1 (Go's
// Linux-shaped decode renders that EPERM, "operation not permitted"). A denial
// reports T_E_ACCES, NEVER T_E_PERM (== 1 == the generic -1 sentinel).
void test_stalk_err_codes(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    int e;

    // walk-miss -> T_E_NOENT (the Go os.IsNotExist keystone).
    e = -12345;
    struct Spoor *miss = stalk_err(&p, root, "a/nope", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(miss == NULL, "a/nope -> miss -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "miss reports T_E_NOENT (not the generic -1)");

    // X-search denial -> T_E_ACCES (a permission failure; owner-first denies the
    // 0644 nox even to SYSTEM, and ACCES != T_E_PERM/-1).
    e = -12345;
    struct Spoor *deny = stalk_err(&p, root, "nox/sekret", 10, STALK_OPEN, 0, &e);
    TEST_ASSERT(deny == NULL, "nox/sekret -> X-search denied -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "denial reports T_E_ACCES");

    // success leaves the quarry openable (errp value irrelevant on success).
    struct Spoor *ok = stalk_err(&p, root, "a/b", 3, STALK_OPEN, 0, &e);
    TEST_ASSERT(ok != NULL, "a/b resolves");
    spoor_clunk(ok);

    // the wrapper stalk() == stalk_err(..., NULL): a NULL errp must not fault.
    struct Spoor *wrap = stalk(&p, root, "a/nope", 6, STALK_OPEN, 0);
    TEST_ASSERT(wrap == NULL, "stalk() wrapper (errp==NULL) resolves the miss to NULL, no fault");

    spoor_unref(root);
}

// #79: resolution THROUGH a non-directory answers T_E_NOTDIR, not T_E_NOENT.
//
// The pre-fix behaviour was worse than imprecise -- it was mode-dependent: a
// 0644 file denied the X-search and reported ACCES, while a 0755 file passed it
// and reported NOENT, so the errno turned on a bit that has nothing to do with
// whether the thing can be searched. Both legs below are asserted for exactly
// that reason; `xfile` (0755) exists in the fixture only to make the second one
// expressible.
//
// Non-vacuity: reverting either gate flips a specific leg -- the base gate
// changes `a/b/./x` and the nowa leg, the POUNCE partial arm changes `a/b/x`.
void test_stalk_notdir(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    int e;

    // The POUNCE partial-walk arm: the batch gathers [a, b, x] and the server
    // walks 2 of 3, so the miss's parent is the fused record sts[1] (`b`, a
    // file) rather than the run base.
    e = -12345;
    struct Spoor *q = stalk_err(&p, root, "a/b/x", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/x -> NULL (b is a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "through a 0644 file -> NOTDIR (was ACCES)");

    // Since #81 this leg is caught one step EARLIER -- the '.' token now gates
    // the tip itself, so `b` is rejected before `x` is ever considered. Same
    // verdict, different gate; the base gate's own witness is the nowa leg
    // below (reverting line "parent->qid.type & QTDIR" flips it to ACCES).
    e = -12345;
    q = stalk_err(&p, root, "a/b/./x", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/./x -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'.' after a file -> NOTDIR (#81 gate)");

    // Mode-independence: 0755 sets the x bit, so the X-search would have PASSED
    // and the old answer was NOENT -- a different errno for the same situation.
    e = -12345;
    q = stalk_err(&p, root, "xfile/y", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "xfile/y -> NULL (xfile is a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "through a 0755 file -> NOTDIR (was NOENT)");

    // The per-component loop reaches the same verdict (pounce/loop parity).
    struct Spoor *root_nowa = fix_root_nowa();
    TEST_ASSERT(root_nowa != NULL, "fix_root_nowa");
    e = -12345;
    q = stalk_err(&p, root_nowa, "a/b/x", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/x (no walk_attrs) -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "per-component loop agrees: NOTDIR");
    spoor_unref(root_nowa);

    // The gate must not fire on a file as the FINAL component -- it guards
    // searching THROUGH a node, never naming one. This is the regression that
    // a too-eager gate would trip.
    struct Spoor *ok = stalk_err(&p, root, "a/b", 3, STALK_OPEN, 0, &e);
    TEST_ASSERT(ok != NULL, "a/b still resolves (a file as the leaf is not gated)");
    spoor_clunk(ok);

    // A real X-search denial is still ACCES: `nox` IS a directory (0644), so
    // the type gate passes and the permission check remains the authority.
    // Ordering type-before-permission must not have swallowed this.
    e = -12345;
    struct Spoor *deny = stalk_err(&p, root, "nox/sekret", 10, STALK_OPEN, 0, &e);
    TEST_ASSERT(deny == NULL, "nox/sekret -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "a directory without x is still ACCES, not NOTDIR");

    spoor_unref(root);
}

// #81: "." and ".." are PATH COMPONENTS, so the position they resolve in must
// be a directory. stalk handles both tokens lexically -- they never reach
// Dev.walk -- so #79's gate (which sits on the real-component path) never saw
// them and a file tip silently accepted both: `a/b/..` popped back to `a` and
// `a/b/.` handed back `b`.
//
// Non-vacuity: every ENOTDIR leg below RESOLVED before the fix (returning a
// Spoor, not an error), so reverting either gate turns the assertion from
// "NULL + NOTDIR" into a successful walk.
void test_stalk_dot_notdir(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    int e;
    struct Spoor *q;

    // '..' out of a file. Pre-fix this popped `b` and returned `a` (qid 1) --
    // a successful resolution of a path POSIX rejects.
    e = -12345;
    q = stalk_err(&p, root, "a/b/..", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/.. -> NULL (b is a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'..' out of a file -> NOTDIR");

    // '.' at a file. Pre-fix this returned `b` itself (qid 2).
    e = -12345;
    q = stalk_err(&p, root, "a/b/.", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/. -> NULL (b is a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'.' at a file -> NOTDIR");

    // Mode-independence, the #79 property carried forward: `xfile` is 0755, so
    // an x-bit-first ordering would look equally correct here. The gate reads
    // qid.type, so both files answer the same.
    e = -12345;
    q = stalk_err(&p, root, "xfile/..", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "xfile/.. -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'..' out of a 0755 file -> NOTDIR");
    e = -12345;
    q = stalk_err(&p, root, "xfile/.", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "xfile/. -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'.' at a 0755 file -> NOTDIR");

    // The gate must not fire on a DIRECTORY -- these are the regressions a
    // too-eager gate would trip, and they are the overwhelmingly common case.
    q = stalk_err(&p, root, "a/deep/.", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/. still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "a/deep/. -> qid 3 (deep)");
    spoor_clunk(q);

    q = stalk_err(&p, root, "a/deep/../b", 11, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/../b still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/deep/../b -> qid 2 (b)");
    spoor_clunk(q);

    // I-28 containment is UNCHANGED: the gate can only fail a resolution, never
    // move a pop further up. `start` is a directory, so a leading '..' run is
    // still the no-op that clamps at the base.
    q = stalk_err(&p, root, "../../a", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "../../a still contained + resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "../../a -> qid 1 (a), never escaped");
    spoor_clunk(q);

    // depth 0 with a NON-directory base -- the openat(file_fd, ...) shape, and
    // the case the '..' clamp made invisible (at depth 0 the pop is a no-op, so
    // pre-fix BOTH tokens simply handed the file straight back).
    struct Spoor *bfile = stalk(&p, root, "a/b", 3, STALK_WALK, 0);
    TEST_ASSERT(bfile != NULL, "resolve a/b as a base");
    TEST_EXPECT_EQ((u64)(bfile->qid.type & QTDIR), (u64)0, "a/b is not a directory");
    e = -12345;
    q = stalk_err(&p, bfile, ".", 1, STALK_WALK, 0, &e);
    TEST_ASSERT(q == NULL, "'.' from a file base -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'.' at depth 0 on a file -> NOTDIR");
    e = -12345;
    q = stalk_err(&p, bfile, "..", 2, STALK_WALK, 0, &e);
    TEST_ASSERT(q == NULL, "'..' from a file base -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "'..' at depth 0 on a file -> NOTDIR");
    spoor_clunk(bfile);

    // The per-component loop (no walk_attrs) reaches the same verdict.
    struct Spoor *root_nowa = fix_root_nowa();
    TEST_ASSERT(root_nowa != NULL, "fix_root_nowa");
    e = -12345;
    q = stalk_err(&p, root_nowa, "a/b/..", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/.. (no walk_attrs) -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "per-component loop agrees: NOTDIR");
    spoor_unref(root_nowa);

    spoor_unref(root);
}

// #82: a trailing '/' asserts the path names a DIRECTORY (POSIX 4.13). The
// tokenizer collapses separator runs, so pre-fix the trailing '/' was simply
// dropped and `a/b/` resolved the file. THREE gate sites, because two success
// exits never reach the quarry -- each leg below drives exactly one of them, so
// removing any single gate fails a distinct assertion.
void test_stalk_trailing_slash(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    int e;
    struct Spoor *q;
    struct t_stat st;
    g_fix_co_enable = false;   // site A/C legs take the normal path

    // -- Site A: the quarry gate (the ordinary resolution path).
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    e = -12345;
    q = stalk_err(&p, root, "a/b/", 4, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/ -> NULL (b is a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "trailing slash on a file -> NOTDIR");
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live_before,
                   "the quarry gate's failure path leaks no Spoor");

    // A run of trailing separators is the same assertion.
    e = -12345;
    q = stalk_err(&p, root, "a/b///", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/// -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "a run of trailing slashes -> NOTDIR");

    // Mode-independence (#79's property): xfile is 0755, so an x-bit-first
    // ordering would look correct on 0644 `b` alone. Both files answer NOTDIR.
    e = -12345;
    q = stalk_err(&p, root, "xfile/", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "xfile/ -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "trailing slash on a 0755 file -> NOTDIR");

    // O_PATH (STALK_WALK) is gated too -- Linux answers ENOTDIR there as well.
    e = -12345;
    q = stalk_err(&p, root, "a/b/", 4, STALK_WALK, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/ (O_PATH) -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "O_PATH is gated as well");

    // The DIRECTORY case must keep working -- the regression a too-eager gate
    // trips, and overwhelmingly the common shape (`ls /usr/`, `$(DIR)/`).
    q = stalk_err(&p, root, "a/deep/", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/ still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "a/deep/ -> qid 3 (deep)");
    spoor_clunk(q);
    q = stalk_err(&p, root, "a/", 2, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/ still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "a/ -> qid 1");
    spoor_clunk(q);

    // "/" and "//" are EXEMPT: POSIX scopes the rule to a pathname with at
    // least one non-'/' character, and they have no component before the
    // trailing run. (This is why the discriminator scans back instead of
    // testing the last byte.)
    q = stalk_err(&p, root, "/", 1, STALK_WALK, 0, &e);
    TEST_ASSERT(q != NULL, "\"/\" resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)0, "\"/\" -> the root");
    spoor_clunk(q);
    q = stalk_err(&p, root, "//", 2, STALK_WALK, 0, &e);
    TEST_ASSERT(q != NULL, "\"//\" resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)0, "\"//\" -> the root");
    spoor_clunk(q);

    // A trailing slash on a MISSING path is still ENOENT -- the gate must not
    // pre-empt a real walk miss.
    e = -12345;
    q = stalk_err(&p, root, "a/nope/", 7, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/nope/ -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "a missing component still reports NOENT");

    // -- Site C: the STALK_STAT walk-query fast path, which returns from the
    // fused leaf record WITHOUT ever materializing a quarry.
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "a/b/", 4, 0, &st, &e), (u64)-1,
                   "stat a/b/ fails");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "the stat query path gates too");
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "a/deep/", 7, 0, &st, &e), (u64)0,
                   "stat a/deep/ still succeeds");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)3, "and reports the directory");

    // -- Site B: the FID-LIFECYCLE cached-open arm, the other quarry-skipping
    // exit. Assert the arm actually RAN, else this leg silently re-tests site A.
    g_fix_co_enable = true;
    g_fix_co_calls = 0;
    live_before = spoor_total_allocated() - spoor_total_freed();
    e = -12345;
    q = stalk_err(&p, root, "a/b/", 4, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/ via the cached-open arm -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "the cached-open arm gates too");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 1ull,
                   "the cached-open arm ran (this leg is not site A in disguise)");
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live_before,
                   "the cached-open gate clunks its minted Spoor");
    g_fix_co_enable = false;

    // The per-component loop (no walk_attrs) reaches the same verdict.
    struct Spoor *root_nowa = fix_root_nowa();
    TEST_ASSERT(root_nowa != NULL, "fix_root_nowa");
    e = -12345;
    q = stalk_err(&p, root_nowa, "a/b/", 4, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/ (no walk_attrs) -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "per-component loop agrees: NOTDIR");
    spoor_unref(root_nowa);

    spoor_unref(root);
}

void test_stalk_opath_no_open(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // STALK_WALK resolves but does NOT open (the O_PATH / walkable-base case).
    struct Spoor *q = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep (walk-only)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "a/deep -> qid 3 (deep)");
    TEST_ASSERT((q->flag & COPEN) == 0, "deep is NOT opened (STALK_WALK)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_open_root(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // "/" has zero real components -> the quarry is the base, minted via a
    // clone-walk so it is independently openable (the 0-component path).
    struct Spoor *q = stalk(&p, root, "/", 1, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve / (root)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)0, "/ -> qid 0 (root)");
    TEST_ASSERT((q->flag & COPEN) != 0, "root opened");
    TEST_ASSERT(q != root, "quarry is a distinct Spoor, not the borrowed base");
    spoor_clunk(q);
    spoor_unref(root);
}

// stalk-3b-β: Dev.open may RETURN A DIFFERENT Spoor (devsrv open=connect). The
// resolver must adopt the replacement, clunk the spent quarry, and not leak.
void test_stalk_open_replace(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root_replace();
    TEST_ASSERT(root != NULL, "fix_root_replace");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve+open a/b");
    TEST_EXPECT_EQ((u64)q->qid.vers, (u64)0xBEEFu,
                   "open returned the marked replacement Spoor (opened != quarry)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2,
                   "replacement carries the walked node's qid.path (b == 2)");
    TEST_ASSERT((q->flag & COPEN) != 0, "replacement is opened");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before,
                   "no leak: the spent quarry was clunked, the replacement adopted");

    spoor_unref(root);
}

void test_stalk_depth_cap(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // STALK_MAX_DEPTH + 1 "loop" components (self-referential) overflow the
    // trail cap -> clean NULL, no overrun.
    char path[(STALK_MAX_DEPTH + 1) * 5 + 1];
    u64 n = 0;
    for (int i = 0; i < STALK_MAX_DEPTH + 1; i++) {
        if (i) path[n++] = '/';
        path[n++] = 'l'; path[n++] = 'o'; path[n++] = 'o'; path[n++] = 'p';
    }
    struct Spoor *q = stalk(&p, root, path, n, STALK_WALK, 0);
    TEST_ASSERT(q == NULL, "over-deep loop path -> NULL (depth cap)");
    spoor_unref(root);
}

void test_stalk_lifetime_no_leak(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // Resolve a 3-hop path; every trail ancestor must be clunked and only the
    // quarry survives. After clunking the quarry, the live Spoor count returns
    // to the pre-resolve baseline (root excluded -- it is unref'd after).
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *q = stalk(&p, root, "a/deep/leaf", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/leaf");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across resolve+clunk");

    // The denial path must also balance (the trail unwinds on failure).
    live_before = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *qd = stalk(&p, root, "nox/sekret", 10, STALK_OPEN, 0);
    TEST_ASSERT(qd == NULL, "denied resolve -> NULL");
    live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across a denied resolve");

    spoor_unref(root);
}

// =============================================================================
// stalk-2: cross-mount (Plan 9 domount). The fixture is one Dev instance
// (devno 0); the (dc, devno) axis is constant, so these prove the QID-keyed
// cross + the on-descent/quarry/STALK_MOUNT behavior + the chain + lifetime.
// The devno DISAMBIGUATION axis (two same-(dc,qid) instances) is proven
// separately in test_territory_mount.c (devno_disambiguates).
// =============================================================================

// Set up a SYSTEM Proc with a fresh Territory + a fixture root. The Territory is
// the mount-table home cross_mounts reads. Returns the root (caller owns); fills
// *p (territory must be territory_unref'd by the caller).
static struct Spoor *cross_setup(struct Proc *p) {
    mkproc_system(p);
    p->territory = territory_alloc();
    if (!p->territory) return NULL;
    return fix_root();
}

// #81: the gate reads the tip's UNCROSSED qid.type. The discriminating case is
// a '.' on a mount point under STALK_MOUNT, where the mount point and the
// mounted root are DIFFERENT nodes and the amode deliberately suppresses the
// quarry cross: crossing to read the type would leak the mounted root out as
// the result and break MREPL re-keying. `/mnt/.` must mean `/mnt`, exactly.
void test_stalk_dot_notdir_mount(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // STALK_MOUNT: "loop" yields the mount POINT (qid 7, no cross). "loop/."
    // must yield the same -- a crossing gate would answer qid 1 (a-root).
    struct Spoor *bare = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    struct Spoor *dot  = stalk(&p, root, "loop/.", 6, STALK_MOUNT, 0);
    TEST_ASSERT(bare != NULL && dot != NULL, "resolve loop and loop/. (MOUNT)");
    TEST_EXPECT_EQ((u64)bare->qid.path, (u64)7, "STALK_MOUNT loop -> mount point");
    TEST_EXPECT_EQ((u64)dot->qid.path, (u64)bare->qid.path,
                   "loop/. == loop under STALK_MOUNT (tip read UNCROSSED)");
    spoor_clunk(bare);
    spoor_clunk(dot);

    // STALK_OPEN still crosses the quarry, so "loop/." tracks "loop" there too.
    struct Spoor *q = stalk(&p, root, "loop/.", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop/. (OPEN)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "loop/. crosses to a-root (qid 1)");
    spoor_clunk(q);

    // '..' off a mount point pops the trail entry, landing above it in the
    // ORIGINAL tree (Plan 9): the fixture root, not anything inside `a`.
    q = stalk(&p, root, "loop/..", 7, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop/..");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)0, "loop/.. -> the original root (qid 0)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// #84: '.' and '..' are lookups performed IN the tip, so they need X there --
// the check the real-component arm has always made and the dot arms skipped.
//
// Measured on a POSIX host (non-root, owner of a `chmod 000` directory d):
// stat("d") SUCCEEDS (that lookup happens in d's PARENT) while stat("d/."),
// stat("d/..") and stat("d/x") are ALL EACCES, and fstatat(dirfd_of_d, ".")
// is EACCES too -- so depth 0 counts, with `start` as the subject. `nox`
// (QTDIR, 0644 -- owner rw-, no x) is the fixture's twin of that directory.
void test_stalk_dot_xsearch(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    int e;

    // Pre-#84 these two RESOLVED: '..' popped back to the root (qid 0) and '.'
    // stayed on nox (qid 5) -- while the sibling `nox/sekret` was denied. That
    // asymmetry is the bug.
    struct Spoor *q = stalk_err(&p, root, "nox/..", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "nox/.. -> NULL (no x on nox)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "'..' out of a no-x dir -> ACCES");

    q = stalk_err(&p, root, "nox/.", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "nox/. -> NULL (no x on nox)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "'.' in a no-x dir -> ACCES");

    // A trailing dot is not special: the component still resolves IN nox.
    q = stalk_err(&p, root, "nox/../a", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "nox/../a -> NULL (denied before the pop)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "denied mid-path, never NOENT");

    // DEPTH 0: the subject is `start`. Reaching nox as a base needs x on the
    // ROOT only (0755), which is exactly why stat("d000") succeeds on POSIX --
    // so this base is obtainable, and then '.' / '..' in it must deny.
    struct Spoor *noxdir = stalk(&p, root, "nox", 3, STALK_WALK, 0);
    TEST_ASSERT(noxdir != NULL, "nox itself resolves (x on root suffices)");

    q = stalk_err(&p, noxdir, ".", 1, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "openat(nox, \".\") -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "depth-0 '.' -> ACCES");

    q = stalk_err(&p, noxdir, "..", 2, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "openat(nox, \"..\") -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "depth-0 '..' -> ACCES");
    spoor_clunk(noxdir);

    // ORDER: type BEFORE permission. `b` is a 0644 FILE, so BOTH gates would
    // fire -- POSIX answers ENOTDIR (measured: a 0000 regular file gives
    // ENOTDIR for both tokens, never EACCES). Putting the X-check first would
    // flip this to ACCES.
    q = stalk_err(&p, root, "a/b/..", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/.. -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "type wins over permission ('..')");
    q = stalk_err(&p, root, "a/b/.", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/b/. -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "type wins over permission ('.')");

    // CONTROL: a searchable (0755) directory is unaffected in both arms.
    q = stalk_err(&p, root, "a/deep/.", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/. still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "a/deep/. -> qid 3");
    spoor_clunk(q);
    q = stalk_err(&p, root, "a/deep/../b", 11, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/../b still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/deep/../b -> qid 2");
    spoor_clunk(q);

    // COST -- two A/Bs, MEASURED. Each compares the same resolution with and
    // without a trailing '.', so the delta is attributable to this gate alone
    // (an absolute count would pin unrelated resolver internals: the STALK_OPEN
    // final-hop R/W check stats too).
    //
    // (1) POUNCE path: a '.' breaks a run but does not disable pouncing, so the
    // run that produced the tip fused its attrs into the walk and `carried`
    // describes exactly the object this gate judges -> the check is FREE.
    g_fix_stat_calls = 0;
    q = stalk_err(&p, root, "a/deep", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep resolves (cost baseline)");
    int plain = g_fix_stat_calls;
    spoor_clunk(q);

    g_fix_stat_calls = 0;
    q = stalk_err(&p, root, "a/deep/.", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "a/deep/. resolves (cost probe)");
    TEST_EXPECT_EQ((u64)g_fix_stat_calls, (u64)plain,
                   "'.' adds NO stat -- the gate consumed the carried record");
    spoor_clunk(q);

    // (2) PER-COMPONENT path (the nowa twin: no walk_attrs -- the shape EVERY
    // '..' path takes, since path_has_dotdot disables pouncing). No carried
    // record here, so the gate costs exactly ONE stat: the same call the
    // real-component arm makes at this same position. Not a new cost class --
    // and on dev9p that call is a Larder attr-cache hit (that cache exists for
    // precisely this traffic; see dev9p_stat_native).
    struct Spoor *rn = fix_root_nowa();
    TEST_ASSERT(rn != NULL, "fix_root_nowa");
    g_fix_stat_calls = 0;
    q = stalk_err(&p, rn, "a/deep", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "nowa a/deep resolves");
    int plain_nowa = g_fix_stat_calls;
    spoor_clunk(q);

    g_fix_stat_calls = 0;
    q = stalk_err(&p, rn, "a/deep/.", 8, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "nowa a/deep/. resolves");
    TEST_EXPECT_EQ((u64)g_fix_stat_calls, (u64)(plain_nowa + 1),
                   "no carried record -> exactly one stat, an ordinary hop's cost");
    spoor_clunk(q);
    spoor_unref(rn);

    spoor_unref(root);
}

// #82: the trailing-slash gate reads the CROSSED quarry -- the OPPOSITE of
// #81's dot gate one test up, and deliberately so. The two ask different
// questions of the same field: `.`/`..` are about WHERE RESOLUTION STANDS
// (so `/mnt/.` must equal `/mnt`, uncrossed), a trailing slash about WHAT THE
// PATH NAMES (which is the crossed result). The distinction is observable, not
// academic: territory.c's mount() has no type check, so a mount point and its
// mounted root need not agree -- and then gating the uncrossed point is wrong
// in BOTH directions. Both are built here.
void test_stalk_trailing_slash_mount(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    g_fix_co_enable = false;

    int e;
    struct Spoor *q;

    // (1) A FILE mounted over a DIRECTORY mount point. `loop` now RESOLVES to
    //     a file, so `loop/` names a file -> ENOTDIR. A gate on the uncrossed
    //     point would read QTDIR and wrongly ACCEPT.
    struct Spoor *bfile = stalk(&p, root, "a/b", 3, STALK_WALK, 0);
    struct Spoor *mpdir = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(bfile != NULL && mpdir != NULL, "resolve a/b + loop");
    TEST_EXPECT_EQ((u64)(bfile->qid.type & QTDIR), 0ull, "a/b is a file");
    TEST_EXPECT_EQ((u64)(mpdir->qid.type & QTDIR), (u64)QTDIR, "loop is a directory");
    TEST_EXPECT_EQ(mount(p.territory, bfile, mpdir, 0), 0, "mount the file onto loop");

    e = -12345;
    q = stalk_err(&p, root, "loop/", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "loop/ -> NULL (the mount crosses to a file)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR,
                   "file-over-dir: loop/ is NOTDIR (the CROSSED type decides)");

    // Without the slash it still resolves -- to the mounted file.
    q = stalk_err(&p, root, "loop", 4, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "loop still resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, 2ull, "loop -> the mounted file (qid 2)");
    spoor_clunk(q);

    // (2) The converse: a DIRECTORY mounted over a FILE mount point. `xfile`
    //     now RESOLVES to a directory, so `xfile/` is LEGAL. A gate on the
    //     uncrossed point would read QTFILE and wrongly REJECT.
    struct Spoor *adir  = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mpfil = stalk(&p, root, "xfile", 5, STALK_MOUNT, 0);
    TEST_ASSERT(adir != NULL && mpfil != NULL, "resolve a + xfile");
    TEST_EXPECT_EQ((u64)(mpfil->qid.type & QTDIR), 0ull, "xfile is a file");
    TEST_EXPECT_EQ(mount(p.territory, adir, mpfil, 0), 0, "mount a onto xfile");

    q = stalk_err(&p, root, "xfile/", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q != NULL, "xfile/ resolves (the mount crosses to a directory)");
    TEST_EXPECT_EQ((u64)q->qid.path, 1ull,
                   "dir-over-file: xfile/ -> the mounted dir (qid 1)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(bfile);
    spoor_clunk(mpdir);
    spoor_clunk(adir);
    spoor_clunk(mpfil);
    spoor_unref(root);
}

void test_stalk_cross_mount(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // Resolve the source (subtree "a", qid 1) and the mount point ("loop", qid
    // 7, a 0755 dir). Graft a onto loop.
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // "/loop/b": walk to loop, cross loop->a (domount), walk "b" -> a/b (qid 2).
    struct Spoor *q = stalk(&p, root, "loop/b", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop/b (crossed)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "loop/b crosses to a/b (qid 2)");
    spoor_clunk(q);

    territory_unref(p.territory);   // drops the mount entry's ref on src
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// A crossing's clone binds a fresh fid, so it meets every refusal a walk does,
// and the reason the Dev records (a full fid table's ENFILE, ARCH 21.12) is the
// walk's answer: at the final quarry's cross, and for a zero-component quarry. It
// read EIO at both. The cross on the way to a deeper name clones nothing.
void test_stalk_cross_mount_reason(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    int mrc = (src && mp) ? mount(p.territory, src, mp, 0) : -1;
    int e1 = 0, e2 = 0, e3 = 0, e4 = 0;
    g_fix_walk0_fail_qid = 1;                  // the source "a" (qid 1) will not clone
    g_fix_walk0_fail_rc  = -T_E_NFILE;
    struct Spoor *q1 = mrc == 0 ? stalk_err(&p, root, "loop/b", 6, STALK_OPEN, 0, &e1) : NULL;
    struct Spoor *q2 = mrc == 0 ? stalk_err(&p, root, "loop", 4, STALK_OPEN, 0, &e2) : NULL;
    struct Spoor *q3 = src ? stalk_err(&p, src, ".", 1, STALK_OPEN, 0, &e3) : NULL;
    g_fix_walk0_fail_rc  = 0;
    struct Spoor *q4 = mrc == 0 ? stalk_err(&p, root, "loop", 4, STALK_OPEN, 0, &e4) : NULL;
    g_fix_walk0_fail_qid = 0;
    struct Spoor *q5 = mrc == 0 ? stalk(&p, root, "loop/b", 6, STALK_OPEN, 0) : NULL;
    u64 crossed = q5 ? (u64)q5->qid.path : (u64)-1;
    bool refused = !q2 && !q3 && !q4;
    bool through = q1 && q1->qid.path == 2;
    if (q1) spoor_clunk(q1);
    if (q2) spoor_clunk(q2);
    if (q3) spoor_clunk(q3);
    if (q4) spoor_clunk(q4);
    if (q5) spoor_clunk(q5);
    territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount a onto loop");
    TEST_ASSERT(refused, "a source that will not clone is not crossed");
    TEST_ASSERT(through && e1 == 0, "a name below the mount does not ask for the clone");
    TEST_EXPECT_EQ(e2, T_E_NFILE, "the final quarry's cross answers the Dev's reason: ENFILE, not EIO");
    TEST_EXPECT_EQ(e3, T_E_NFILE, "so does a zero-component quarry's clone");
    TEST_EXPECT_EQ(e4, T_E_IO, "control: a clone refused with no reason reads EIO");
    TEST_EXPECT_EQ(crossed, (u64)2, "control: with the clone allowed, loop/b crosses to a/b");
}

struct refusals { int wrong, leaked, large; };

// Each allocation of a resolution refused in its turn; how many there were. The name is
// there, so the answer is its file, or that there is no memory: "no such name" lets a
// caller make it anew, and EIO blames the disk. And what was made on the way is let go again.
static int refuse_each(struct Proc *p, struct Spoor *root, const char *path, int amode,
                       struct refusals *r) {
    static const char *const caches[] = { "spoor", "kmalloc-8", "kmalloc-16", "kmalloc-32", "kmalloc-64",
                                          "kmalloc-128", "kmalloc-256", "kmalloc-512", "kmalloc-1024",
                                          "kmalloc-2048", "kmalloc-large" };
    enum { CACHES = sizeof(caches) / sizeof(caches[0]) };
    u64 len = 0;
    while (path[len]) len++;
    int refused = 0, err = 0;
    struct Spoor *q = stalk_err(p, root, path, len, amode, 0, &err);
    if (!q) return 0;
    const u64 file = q->qid.path;
    spoor_clunk(q);
    for (unsigned c = 0; c < CACHES; c++) {
        for (u32 skip = 0; skip < 64; skip++) {
            err = 0;
            kmem_cache_test_refuse(caches[c], skip);
            q = stalk_err(p, root, path, len, amode, 0, &err);
            bool fired = kmem_cache_test_refused();
            if (q ? q->qid.path != file : !fired || err != T_E_NOMEM) r->wrong++;
            if (q) spoor_clunk(q);
            if (kmem_cache_test_balance() != 0) r->leaked++;
            if (!fired) break;
            refused++;
            if (c == CACHES - 1) r->large++;
        }
    }
    return refused;
}

void test_stalk_no_memory_is_said(void) {
    static const struct { const char *path; int amode; } legs[] = {
        { "a/deep/leaf", STALK_OPEN },     // a run
        { "a/deep/leaf", STALK_WALK },
        { "a/deep/lnleaf", STALK_OPEN },   // split at a link
        { ".", STALK_OPEN },               // no name: the base's clone
        { "loop/b", STALK_OPEN },          // through a mount
        { "loop", STALK_OPEN },            // to one
        { "umpt/only1", STALK_OPEN },      // the first member of a union, and the second
        { "umpt/only2", STALK_OPEN },
        { "umpt", STALK_OPEN },
    };
    struct refusals r[2] = { { 0, 0, 0 }, { 0, 0, 0 } };
    int unasked = 0, mounted = 0, held = 0;
    for (int nowa = 0; nowa < 2; nowa++) {   // name by name too, as most Devs are walked
        const u64 live = spoor_total_allocated() - spoor_total_freed();
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = nowa ? fix_root_nowa() : fix_root();
        if (!p.territory || !root) continue;
        struct Spoor *a = stalk(&p, root, "a", 1, STALK_WALK, 0), *loop = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
        struct Spoor *um1 = stalk(&p, root, "um1", 3, STALK_WALK, 0), *um2 = stalk(&p, root, "um2", 3, STALK_WALK, 0);
        struct Spoor *pt = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
        if (a && loop && um1 && um2 && pt && mount(p.territory, a, loop, 0) == 0 &&
            mount(p.territory, um1, pt, MBEFORE) == 0 && mount(p.territory, um2, pt, MAFTER) == 0) {
            mounted++;
            for (unsigned i = 0; i < sizeof(legs) / sizeof(legs[0]); i++)
                if (!refuse_each(&p, root, legs[i].path, legs[i].amode, &r[nowa])) unasked++;
        }
        territory_unref(p.territory);
        struct Spoor *all[] = { a, loop, um1, um2, pt };
        for (unsigned i = 0; i < 5; i++) if (all[i]) spoor_clunk(all[i]);
        spoor_unref(root);
        if (spoor_total_allocated() - spoor_total_freed() != live) held++;
    }
    TEST_EXPECT_EQ(mounted, 2, "both trees have their mounts");
    TEST_EXPECT_EQ(unasked, 0, "each path is there, and asks for memory");
    TEST_ASSERT(r[0].large && r[1].large, "what a link needs is more than a cache has, and is refused too");
    TEST_EXPECT_EQ(r[0].wrong, 0, "in a run, want of memory is said to be that");
    TEST_EXPECT_EQ(r[1].wrong, 0, "and so name by name");
    TEST_ASSERT(r[0].leaked == 0 && r[1].leaked == 0, "nothing stays behind");
    TEST_EXPECT_EQ(held, 0, "and nothing that was there before is held");
}

// A crossed root that the resolver only walks from, or whose metadata is the answer, stands
// on the mount source's fid (spoor_lend): a lookup through a mount binds nothing on the way,
// so it neither meets the Proc's fid share (ARCH 21.12) nor pays a server for the detour.
void test_stalk_cross_takes_no_fid(void) {
    static const struct { const char *path; u64 len; u64 qid; int runs; bool from_mp; } leg[] = {
        { "loop/b", 6, 2, 2, false }, { "loop/deep/leaf", 14, 4, 2, false },
        { "loop", 4, 1, 1, false },   { "loop/", 5, 1, 1, false },
        { "/", 1, 0, 0, false },      { ".", 1, 0, 0, false },
        { "b", 1, 2, 1, true },       { ".", 1, 1, 0, true },
    };
    // A ".." has every name walked by itself, so the mount point is stood on.
    static const struct { const char *path; u64 len; u64 qid; } by_name[] = {
        { "loop/deep/../b", 14, 2 }, { "a/../loop", 9, 1 }, { "loop/deep/..", 12, 1 },
    };
    enum { LEGS = sizeof(leg) / sizeof(leg[0]), NAMED = sizeof(by_name) / sizeof(by_name[0]) };
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    int mrc = (src && mp) ? mount(p.territory, src, mp, 0) : -1;
    const int refs = src ? __atomic_load_n(&src->ref, __ATOMIC_ACQUIRE) : -1;
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int i = 0; mrc == 0 && i < LEGS; i++) {
        struct t_stat st = { 0 };
        int e = 0;
        g_fix_walk_calls = g_fix_walkattrs_calls = g_fix_walk0_calls = 0;
        u32 closes = g_fix_intr_closes;
        int rc = stalk_stat(&p, leg[i].from_mp ? mp : root, leg[i].path, leg[i].len, 0, &st, &e);
        if (rc != 0 || st.qid_path != leg[i].qid)     why = "a stat through the mount finds the mounted file";
        else if (g_fix_walk0_calls || g_fix_walk_calls || g_fix_intr_closes != closes)
                                                      why = "and binds nothing on the way";
        else if (g_fix_walkattrs_calls != leg[i].runs) why = "asking once on each side of the mount";
        if (why) break;
    }
    g_fix_walk0_calls = 0;
    int named = 0;
    for (int i = 0; mrc == 0 && i < NAMED; i++) {
        struct t_stat st = { 0 };
        int e = 0;
        if (stalk_stat(&p, root, by_name[i].path, by_name[i].len, 0, &st, &e) == 0 &&
            st.qid_path == by_name[i].qid) named++;
    }
    const int cloned = g_fix_walk0_calls;
    g_fix_walk0_calls = 0;
    u32 closes = g_fix_intr_closes;
    struct Spoor *q = mrc == 0 ? stalk(&p, root, "loop/b", 6, STALK_OPEN, 0) : NULL;
    bool opened = q && q->qid.path == 2 && !q->lender;
    int  minted = g_fix_walk0_calls;
    u32  closed = g_fix_intr_closes - closes;
    if (q) spoor_clunk(q);
    const int refs_after = src ? __atomic_load_n(&src->ref, __ATOMIC_ACQUIRE) : -1;
    const u64 live_after = spoor_total_allocated() - spoor_total_freed();
    territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount a onto loop");
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(named, NAMED, "the walk by single names finds the same");
    TEST_EXPECT_EQ(cloned, 0, "and clones no mount's source either");
    TEST_ASSERT(opened, "an open through the mount has a fid of its own");
    TEST_ASSERT(minted == 0 && closed == 0, "and binds that one alone");
    TEST_EXPECT_EQ(refs_after, refs, "nothing holds the mount's source any more");
    TEST_EXPECT_EQ(live_after, live, "or was left behind");
}

// Where the mounted root itself is the answer, and leaves the resolver, it is cloned: it
// will be opened, created in or kept, none of which the source's fid is for. The clone
// meets what a walk meets, and says so; a path that goes on below does not ask for one.
void test_stalk_crossed_answer_has_its_own_fid(void) {
    static const struct { const char *path; u64 len; int amode; bool from_mp; } leg[] = {
        { "loop", 4, STALK_OPEN, false },          { "loop", 4, STALK_WALK, false },
        { "loop", 4, STALK_CREATE, false },        { "loop", 4, STALK_REMOVE, false },
        { "loop/deep/..", 12, STALK_OPEN, false }, { "loop/deep/..", 12, STALK_WALK, false },
        { "loop/deep/..", 12, STALK_MOUNT, false },
        { ".", 1, STALK_OPEN, true },              { "deep/..", 7, STALK_WALK, true },
        // With no sink for the metadata the caller gets a Spoor, and keeps it.
        { "loop", 4, STALK_STAT, false },          { "loop/deep/..", 12, STALK_STAT, false },
        { ".", 1, STALK_STAT, true },
    };
    enum { LEGS = sizeof(leg) / sizeof(leg[0]) };
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    int mrc = (src && mp) ? mount(p.territory, src, mp, 0) : -1;
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int i = 0; mrc == 0 && !why && i < LEGS; i++) {
        struct Spoor *from = leg[i].from_mp ? mp : root;
        g_fix_walk0_calls = 0;
        struct Spoor *q = stalk(&p, from, leg[i].path, leg[i].len, leg[i].amode, 0);
        if (!q || q->qid.path != 1)     why = "the mounted root is the answer";
        else if (q->lender)             why = "a lent Spoor left the resolver";
        else if (g_fix_walk0_calls != 1) why = "it is cloned once";
        if (q) spoor_clunk(q);
        int e = 0;
        g_fix_walk0_fail_qid = 1;
        g_fix_walk0_fail_rc  = -T_E_NFILE;
        q = stalk_err(&p, from, leg[i].path, leg[i].len, leg[i].amode, 0, &e);
        g_fix_walk0_fail_rc  = 0;
        g_fix_walk0_fail_qid = 0;
        if (!why && (q || e != T_E_NFILE)) why = "a clone that is refused refuses the answer, with its reason";
        if (q) spoor_clunk(q);
    }
    const u64 live_after = spoor_total_allocated() - spoor_total_freed();
    territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount a onto loop");
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(live_after, live, "every answer was the only thing left of its lookup");
}

// A source that is an opened file is cloned as ever, and the clone fails as ever: a 9P
// server refuses to walk from an opened fid, and /env reads its opener's variables there.
void test_stalk_opened_source_is_not_lent(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_OPEN, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    int mrc = (src && mp) ? mount(p.territory, src, mp, 0) : -1;
    struct t_stat st;
    int e = 0;
    g_fix_walk0_calls = 0;
    int rc = mrc == 0 ? stalk_stat(&p, root, "loop/b", 6, 0, &st, &e) : 0;
    int clones = g_fix_walk0_calls;
    // As a member of a union it cannot say what it holds, which another member can.
    struct Spoor *m1 = stalk(&p, root, "um1", 3, STALK_OPEN, 0);
    struct Spoor *m2 = stalk(&p, root, "um2", 3, STALK_WALK, 0);
    struct Spoor *pt = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    int urc = (m1 && m2 && pt) ? mount(p.territory, m1, pt, MBEFORE) : -1;
    if (urc == 0) urc = mount(p.territory, m2, pt, MAFTER);
    int e2 = 0, e3 = 0;
    struct Spoor *q2 = urc == 0 ? stalk_err(&p, root, "umpt/only2", 10, STALK_WALK, 0, &e2) : NULL;
    struct Spoor *q3 = urc == 0 ? stalk_err(&p, root, "umpt/only1", 10, STALK_WALK, 0, &e3) : NULL;
    bool past = q2 && q2->qid.path == 27, none = !q3;
    if (q2) spoor_clunk(q2);
    if (q3) spoor_clunk(q3);
    territory_unref(p.territory);
    if (m1) spoor_clunk(m1);
    if (m2) spoor_clunk(m2);
    if (pt) spoor_clunk(pt);
    if (src) spoor_clunk(src);
    if (mp) spoor_clunk(mp);
    spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount an opened a onto loop");
    TEST_EXPECT_EQ(urc, 0, "and an opened um1 before um2");
    TEST_ASSERT(past, "a union's search goes past a member that will not clone");
    TEST_ASSERT(none && e3 == T_E_IO, "and does not call absent what that member may hold");
    TEST_EXPECT_EQ(clones, 1, "the source is cloned");
    TEST_ASSERT(rc == -1 && e == T_E_IO, "which its Dev refuses");
}

// What a lent Spoor holds and lets go.
void test_stalk_lent_spoor(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *a = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *l = spoor_lend(a), *m = spoor_lend(l), *c = spoor_clone(l);
    TEST_ASSERT(a && l && m && c, "lend a, lend that, clone that");
    bool made = l->lender == a && m->lender == a && !c->lender && l->aux == a->aux &&
                l->qid.path == a->qid.path && l->devno == a->devno;
    int  refs = __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE);
    u32  closes = g_fix_intr_closes;
    c->aux = NULL;
    spoor_unref(c);
    spoor_clunk(a);                      // the caller's own: the two lent ones hold it
    spoor_ref(l);
    spoor_clunk(l);
    int refs2 = __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE);
    spoor_unref(l);                      // either way of letting go gives the loan back
    int refs3 = __atomic_load_n(&a->ref, __ATOMIC_ACQUIRE);
    u32 early = g_fix_intr_closes - closes;
    spoor_clunk(m);
    u32 last = g_fix_intr_closes - closes;
    const u64 live_after = spoor_total_allocated() - spoor_total_freed();
    spoor_unref(root);

    TEST_ASSERT(made, "both are a's, on its Dev state; a clone of one is nobody's");
    TEST_EXPECT_EQ(refs, 3, "each loan holds a");
    TEST_EXPECT_EQ(refs2, 2, "a goes on without its first holder, and a loan with two ends once");
    TEST_EXPECT_EQ(refs3, 1, "a loan let go lets go of a");
    TEST_EXPECT_EQ((u64)early, 0ull, "nothing is closed for a lent Spoor");
    TEST_EXPECT_EQ((u64)last, 1ull, "the last loan closes a, once");
    TEST_EXPECT_EQ(live_after, live, "and frees it");
}

// The batched walk and the walk by single names cross alike. The first passes a mount and
// crosses from what the reply said; the second stands on every mount point.
struct cross_seen { u64 got; char name[64]; u32 nlen; };
static const char *const g_cross_paths[] = {
    "loop", "loop/", "loop/b", "loop/b/", "loop/nosuch", "loop/deep", "loop/deep/only1",
    "loop//deep//only1", "loop/deep/leaf", "loop/deep/shared/x", "loop/./deep/only1",
    "loop/deep/../b", "loop/..", "loop/../a/b", "a/deep/only1", "umpt/shared", "umpt/only2",
    "umpt/nosuch", "umpt", "umpt3/only2", "umpt3/own", "umpt2/own", "umpt2/only2",
    "umpt2/./only2", "umpt2/own/..", "umpt2", "umpt3", "phx/sekret", "phx", "lndir/only1",
    "lndir/leaf", "srv/./d/sekret", "srv/./d",
};
enum { CROSS_PATHS = sizeof(g_cross_paths) / sizeof(g_cross_paths[0]), CROSS_KINDS = 3 };

static const char *cross_table(struct Proc *p, struct Spoor *root) {
    // a on loop; um1 on a/deep, so that loop/deep is a mount below a mount; um1 and um2 on
    // umpt; um2 after umpt3's own files; umpt3's directory on umpt2, whose crossing ends at
    // a point that is a union itself; nox, which nobody may search, on phx and on srv/d.
    static const struct { const char *src; u64 sn; const char *at; u64 an; u32 flags; } m[] = {
        { "a", 1, "loop", 4, 0 },          { "um1", 3, "a/deep", 6, 0 },
        { "um1", 3, "umpt", 4, MBEFORE },  { "um2", 3, "umpt", 4, MAFTER },
        { "um2", 3, "umpt3", 5, MAFTER },  { "umpt3", 5, "umpt2", 5, 0 },
        { "nox", 3, "phx", 3, 0 },         { "nox", 3, "srv/d", 5, 0 },
    };
    struct Spoor *held[2 * (sizeof(m) / sizeof(m[0]))];
    int n = 0;
    const char *why = NULL;
    // Every source and point first, by its own name: a mount hides what is below it.
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]); i++) {
        held[n++] = stalk(p, root, m[i].src, m[i].sn, STALK_WALK, 0);
        held[n++] = stalk(p, root, m[i].at, m[i].an, STALK_MOUNT, 0);
    }
    for (unsigned i = 0; i < sizeof(m) / sizeof(m[0]) && !why; i++)
        if (!held[2 * i] || !held[2 * i + 1] ||
            mount(p->territory, held[2 * i], held[2 * i + 1], m[i].flags) != 0) why = "the mounts";
    while (n > 0) spoor_clunk(held[--n]);
    return why;
}

static u64 cross_len(const char *s) { u64 n = 0; while (s[n]) n++; return n; }

static const char *cross_look(struct Spoor *root, struct cross_seen seen[CROSS_PATHS][CROSS_KINDS]) {
    struct Proc p;
    mkproc_system(&p);
    p.territory = territory_alloc();
    if (!root || !p.territory) return "a root and a namespace";
    const char *why = cross_table(&p, root);
    for (unsigned i = 0; !why && i < CROSS_PATHS; i++) {
        const u64 n = cross_len(g_cross_paths[i]);
        for (int k = 0; k < CROSS_KINDS; k++) {
            struct cross_seen *o = &seen[i][k];
            *o = (struct cross_seen){ 0 };
            int e = 0;
            struct t_stat st = { 0 };
            if (k == 0) {
                o->got = stalk_stat(&p, root, g_cross_paths[i], n, 0, &st, &e) == 0
                       ? st.qid_path : (u64)-e;
                continue;
            }
            struct Spoor *q = k == 1
                ? stalk_err(&p, root, g_cross_paths[i], n, STALK_REMOVE, 0, &e)
                : stalk_landed(&p, root, g_cross_paths[i], n, &e, o->name, sizeof(o->name), &o->nlen);
            o->got = q ? q->qid.path : (u64)-e;
            if (q && q->lender) why = "a lent Spoor left the resolver";
            if (q) spoor_clunk(q);
        }
    }
    territory_unref(p.territory);
    spoor_unref(root);
    return why;
}

void test_stalk_cross_parity(void) {
    struct cross_seen (*seen)[CROSS_PATHS][CROSS_KINDS] = test_scratch(2 * sizeof(*seen));
    TEST_ASSERT(seen, "room for what both walks see");
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *w0 = cross_look(fix_root(), seen[0]);
    const char *w1 = cross_look(fix_root_nowa(), seen[1]);
    TEST_ASSERT(w0 == NULL, w0);
    TEST_ASSERT(w1 == NULL, w1);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
    for (unsigned i = 0; i < CROSS_PATHS; i++)
        for (int k = 0; k < CROSS_KINDS; k++) {
            const struct cross_seen *a = &seen[0][i][k], *b = &seen[1][i][k];
            bool same = a->got == b->got && a->nlen == b->nlen;
            for (u32 c = 0; same && c < a->nlen && c < sizeof(a->name); c++) same = a->name[c] == b->name[c];
            if (!same) { uart_puts("  the two walks part at "); uart_puts(g_cross_paths[i]); uart_puts("\n"); }
            TEST_ASSERT(same, "the two walks land in one place, under one name");
        }
    // What some of them are, so that two wrong answers do not agree unseen.
#define CROSS_GOT(path, kind, want) do { \
        for (unsigned i = 0; i < CROSS_PATHS; i++) \
            if (fix_streq(g_cross_paths[i], path)) \
                TEST_EXPECT_EQ(seen[0][i][kind].got, (u64)(want), path); \
    } while (0)
    CROSS_GOT("loop/b", 0, 2);
    CROSS_GOT("loop/deep/only1", 0, 24);
    CROSS_GOT("loop/deep/leaf", 0, -T_E_NOENT);      // under the mount on a/deep
    CROSS_GOT("umpt/only2", 0, 27);
    CROSS_GOT("umpt2/own", 0, 35);
    CROSS_GOT("umpt2/only2", 0, -T_E_NOENT);         // a crossing ends at the directory
    CROSS_GOT("umpt3/only2", 0, 27);                 // which is a union by its own name
    CROSS_GOT("umpt2/own/..", 0, -T_E_NOTDIR);
    CROSS_GOT("loop/deep/../b", 2, 2);
    CROSS_GOT("umpt2", 0, 34);
    CROSS_GOT("phx/sekret", 0, -T_E_ACCES);          // the mounted root's own mode
    CROSS_GOT("srv/./d/sekret", 0, -T_E_ACCES);      // and not that of srv, asked for before
    CROSS_GOT("lndir/only1", 0, 24);
#undef CROSS_GOT
}

// A mount on the way leaves the bound on a path's names where it was, in the batched walk
// (k == 0), which counts them, and in the walk by single names, which counts its trail.
void test_stalk_depth_cap_through_a_mount(void) {
    char path[4 + STALK_MAX_DEPTH * 5];
    u64 n = 0;
    for (; n < 4; n++) path[n] = "lmnt"[n];
    for (int i = 0; i < STALK_MAX_DEPTH; i++)
        for (int c = 0; c < 5; c++) path[n++] = "/loop"[c];
    u64 got[2][2] = { { 0 } };
    int mrc[2];
    for (int k = 0; k < 2; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k ? fix_root_nowa() : fix_root();
        struct Spoor *src = root ? stalk(&p, root, "loop", 4, STALK_WALK, 0) : NULL;
        struct Spoor *mp  = root ? stalk(&p, root, "lmnt", 4, STALK_MOUNT, 0) : NULL;
        mrc[k] = (p.territory && src && mp) ? mount(p.territory, src, mp, 0) : -1;
        for (int over = 0; mrc[k] == 0 && over < 2; over++) {
            int e = 0;
            struct Spoor *q = stalk_err(&p, root, path, over ? n : n - 5, STALK_WALK, 0, &e);
            got[k][over] = q ? q->qid.path : (u64)-e;
            if (q) spoor_clunk(q);
        }
        if (p.territory) territory_unref(p.territory);
        if (src) spoor_clunk(src);
        if (mp) spoor_clunk(mp);
        if (root) spoor_unref(root);
    }
    for (int k = 0; k < 2; k++) {
        TEST_EXPECT_EQ(mrc[k], 0, "mount loop onto lmnt");
        TEST_EXPECT_EQ(got[k][0], (u64)FIX_LOOP_PATH, "control: as many names as a path may have");
        TEST_EXPECT_EQ(got[k][1], (u64)-T_E_INVAL, "one more is refused behind a mount too");
    }
}

void test_stalk_cross_mount_final_quarry(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // Opening the mount point itself yields the MOUNTED root (Plan 9 domount on
    // the final element): "/loop" (STALK_OPEN) crosses to a-root (qid 1).
    struct Spoor *q = stalk(&p, root, "loop", 4, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop (final-element cross)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "open(loop) -> mounted a-root (qid 1)");
    TEST_ASSERT((q->flag & COPEN) != 0, "mounted root opened");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

void test_stalk_cross_mount_xsearch_deny(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // Mount "nox" (a 0644 dir -- owner rw-, NO x) onto "loop". After crossing
    // loop->nox-root, the X-search on the MOUNTED root denies traversal: the
    // mounted fs's own perms govern, so loop/sekret is unreachable.
    struct Spoor *src = stalk(&p, root, "nox", 3, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve nox + loop");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount nox onto loop");

    struct Spoor *q = stalk(&p, root, "loop/sekret", 11, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "loop/sekret denied at X-search on the mounted nox-root");

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// VIVARIUM section 13 (F1, the holotype's P2): crossed_pheno is a SET-ONLY
// accumulator, and the resolver's `restart:` (a symlink re-anchor / '..'-rebuild)
// must reset it -- otherwise a resolution that crosses a pheno-mount and THEN
// follows an absolute symlink OUT of it would stamp the NATIVE target
// PHENO_LINUX, falsifying territory.h's "the SAME file reached by another path is
// native." This drives the FULL resolver: phx is mounted MPHENO_LINUX at loop;
// loop/lnaway crosses the pheno-mount then re-anchors to /xfile (a native file
// OUT of the mount) -> crossed_pheno must be false; loop/preal reaches a plain
// file THROUGH the mount with no re-anchor -> crossed_pheno stays true. Without
// the restart: reset, loop/lnaway reports true (fails-without-fix).
void test_stalk_pheno_symlink_reanchor(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    if (!root || !p.territory) return;
    // The absolute symlink (lnaway -> /xfile) re-anchors at the caller's OWN
    // Territory root (stalk.c:393, I-28), so the root must be established --
    // cross_setup leaves it NULL, exactly as the lnabs leg of symlink_follow does.
    TEST_EXPECT_EQ(territory_chroot(p.territory, root), 0, "chroot to fixture root");

    struct Spoor *src = stalk(&p, root, "phx", 3, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    int mrc = (src && mp) ? mount(p.territory, src, mp, MPHENO_LINUX) : -1;

    // Leg 1 (the fix): loop/lnaway -> cross loop (pheno) -> lnaway -> re-anchor
    // to /xfile (OUT). Caller inits crossed_pheno false, as exec_resolve does.
    int  e1 = 0;
    bool pheno_link = false;
    struct Spoor *q1 = (mrc == 0)
        ? stalk_exec(&p, root, "loop/lnaway", 11, STALK_OPEN, 0, &e1, &pheno_link)
        : NULL;
    // Leg 2 (control): loop/preal -> a plain file UNDER the pheno-mount, no
    // re-anchor -> crossed_pheno true.
    int  e2 = 0;
    bool pheno_plain = false;
    struct Spoor *q2 = (mrc == 0)
        ? stalk_exec(&p, root, "loop/preal", 10, STALK_OPEN, 0, &e2, &pheno_plain)
        : NULL;

    // Design D (VIVARIUM 13.10.5, review F8.2 = self-audit SA-3): the restart:
    // reset is a SEED from the resolving Territory's declaration. Leg 0 is the
    // seed's own control BEFORE any declaration: a resolution that crosses NO
    // mount (xfile) reports false. Then declare the Territory Linux (the
    // container's namespace-level declaration) and re-run: leg 3 re-anchors OUT
    // of the pheno-mount exactly as leg 1 did and must now report TRUE -- the
    // seed survives the re-anchor because the reset IS the seed (a seed hoisted
    // above restart: would drop it here); leg 4 crosses no mount and must report
    // TRUE on the seed alone.
    int  e0 = 0;
    bool pheno_nomount_undecl = false;
    struct Spoor *q0 = stalk_exec(&p, root, "xfile", 5, STALK_OPEN, 0, &e0,
                                  &pheno_nomount_undecl);
    territory_declare_linux(p.territory);
    int  e3 = 0;
    bool pheno_link_decl = false;
    struct Spoor *q3 = (mrc == 0)
        ? stalk_exec(&p, root, "loop/lnaway", 11, STALK_OPEN, 0, &e3, &pheno_link_decl)
        : NULL;
    int  e4 = 0;
    bool pheno_nomount_decl = false;
    struct Spoor *q4 = stalk_exec(&p, root, "xfile", 5, STALK_OPEN, 0, &e4,
                                  &pheno_nomount_decl);

    // Observe, THEN tear down, THEN assert (TEST_ASSERT returns).
    bool q1ok = (q1 != NULL), q2ok = (q2 != NULL);
    bool q0ok = (q0 != NULL), q3ok = (q3 != NULL), q4ok = (q4 != NULL);
    if (q0) spoor_clunk(q0);
    if (q3) spoor_clunk(q3);
    if (q4) spoor_clunk(q4);
    u64  q1qid = q1 ? (u64)q1->qid.path : (u64)-1;
    u64  q2qid = q2 ? (u64)q2->qid.path : (u64)-1;
    if (q1) spoor_clunk(q1);
    if (q2) spoor_clunk(q2);
    territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp)  spoor_clunk(mp);
    spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount phx at loop MPHENO_LINUX");
    TEST_ASSERT(q1ok, "loop/lnaway resolves (re-anchored to /xfile)");
    TEST_ASSERT(q2ok, "loop/preal resolves (through the pheno-mount)");
    TEST_EXPECT_EQ(q1qid, (u64)9,
        "loop/lnaway -> /xfile (qid 9, OUT of the pheno-mount)");
    TEST_EXPECT_EQ(q2qid, (u64)21,
        "loop/preal -> phx/preal (qid 21, via the pheno-mount)");
    TEST_ASSERT(pheno_link == false,
        "F1: a symlink re-anchor OUT of a pheno-mount RESETS crossed_pheno "
        "(the native /xfile is not stamped PHENO_LINUX)");
    TEST_ASSERT(pheno_plain == true,
        "CONTROL: a plain file reached THROUGH the pheno-mount keeps "
        "crossed_pheno (final-location, no re-anchor)");
    TEST_ASSERT(q0ok && q3ok && q4ok, "the Design D legs resolve");
    TEST_ASSERT(pheno_nomount_undecl == false,
        "SEED CONTROL: no crossing + no declaration -> false (rule 3)");
    TEST_ASSERT(pheno_link_decl == true,
        "Design D: a declared Territory's seed SURVIVES the re-anchor OUT of the "
        "pheno-mount (the restart: reset is the seed, not a false)");
    TEST_ASSERT(pheno_nomount_decl == true,
        "Design D: a declared Territory decides Linux with NO crossing at all");
}

void test_stalk_mount_amode_no_cross(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // STALK_MOUNT must NOT cross the final element: resolving "loop" yields
    // loop's OWN identity (qid 7), not the mounted a-root -- so a SECOND mount
    // onto "loop" MREPL-replaces the SAME entry (re-keying correctness).
    struct Spoor *mp2 = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(mp2 != NULL, "re-resolve loop (STALK_MOUNT)");
    TEST_EXPECT_EQ((u64)mp2->qid.path, (u64)7,
        "STALK_MOUNT returns loop's own identity (qid 7), not the crossed a-root");

    // Prove MREPL re-keys the same point: mount "deep" (qid 3) onto loop with
    // MREPL; nmounts stays 1; "/loop" now crosses to deep (qid 3).
    struct Spoor *src2 = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    TEST_ASSERT(src2 != NULL, "resolve a/deep");
    TEST_EXPECT_EQ(mount(p.territory, src2, mp2, MREPL), 0, "MREPL deep onto loop");
    TEST_EXPECT_EQ(territory_nmounts(p.territory), 1, "MREPL kept ONE entry");

    struct Spoor *q = stalk(&p, root, "loop", 4, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop after MREPL");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "loop now crosses to deep (qid 3)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(src2);
    spoor_clunk(mp);
    spoor_clunk(mp2);
    spoor_unref(root);
}

void test_stalk_cross_mount_chain(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // mount-over-a-mount: a onto loop, AND deep onto a. "/loop" then crosses
    // loop->a (qid 1), and a is ITSELF a mount point -> crosses again to deep
    // (qid 3). The bounded domount loop must follow the chain to the leaf.
    struct Spoor *src_a    = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp_loop  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    struct Spoor *src_deep = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    struct Spoor *mp_a     = stalk(&p, root, "a", 1, STALK_MOUNT, 0);
    TEST_ASSERT(src_a && mp_loop && src_deep && mp_a, "resolve chain pieces");
    TEST_EXPECT_EQ(mount(p.territory, src_a, mp_loop, 0), 0, "mount a onto loop");
    TEST_EXPECT_EQ(mount(p.territory, src_deep, mp_a, 0), 0, "mount deep onto a");

    struct Spoor *q = stalk(&p, root, "loop", 4, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop (chain)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3,
        "loop -> a -> deep chain crosses to qid 3 (deep)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src_a);
    spoor_clunk(mp_loop);
    spoor_clunk(src_deep);
    spoor_clunk(mp_a);
    spoor_unref(root);
}

void test_stalk_cross_mount_no_leak(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // A crossing resolve takes a transient Spoor from the source (spoor_lend)
    // that must be let go, not leaked: live count balances across resolve+clunk.
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *q = stalk(&p, root, "loop/b", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop/b (crossed)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across a crossed resolve");

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// =============================================================================
// UM (union mounts): the union WALK. Grafts multiple sources at one point and
// drives the REAL resolver through the union -- declared-order search,
// first-hit, fallthrough on miss, per-member X-skip, clean miss. The spec
// (specs/territory.tla WalkFirstHit / OrderCorrect + the buggy cfgs) proves the
// model; these prove the impl matches it.
// =============================================================================

void test_stalk_union_walk(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    // Seed the root Path (the qid-Dev fixture carries none; the real devramfs/
    // dev9p roots are attach-seeded) so the resolver accumulates names and the
    // union-child Path regression below is observable.
    root->path = path_make_root();
    TEST_ASSERT(root->path != NULL, "seed root path /");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");

    // Union [um1, um2]: um1 MBEFORE (searched first), um2 MAFTER (last).
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "mount um1 MBEFORE umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "mount um2 MAFTER umpt");

    // Leak accounting spans the four resolves (the union path adds union_snap
    // ref/clunk + the helper's per-member clone/clunk -- balance them).
    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    // First-hit: "shared" is in BOTH members; member 0 (um1) wins -> qid 23.
    struct Spoor *q = stalk(&p, root, "umpt/shared", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve umpt/shared");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "union first-hit -> um1's shared (qid 23)");
    // UM-8 regression (#66/I-33): the union child takes the MOUNT-POINT name
    // (/umpt), not the winning member's internal name (/um1). A stalk_cross_src
    // that omits the transplant yields "/um1/shared" -- which crashes joey's
    // V-4a-0 exe-path assert at boot ("got '/ptyfs' want '/bin/ptyfs'").
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/umpt/shared"),
        "union child Path = /umpt/shared (mount-point name, not the member's)");
    spoor_clunk(q);

    // Member-0 hit: "only1" exists only in um1 -> qid 24.
    q = stalk(&p, root, "umpt/only1", 10, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve umpt/only1");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)24, "union member-0 hit (qid 24)");
    spoor_clunk(q);

    // Fallthrough: "only2" exists only in um2 -> um1 misses, um2 wins qid 27.
    q = stalk(&p, root, "umpt/only2", 10, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve umpt/only2 (fallthrough)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)27, "union fallthrough -> um2's only2 (qid 27)");
    spoor_clunk(q);

    // Clean miss: neither member has "nosuch".
    int err = 0;
    q = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &err);
    TEST_ASSERT(q == NULL, "umpt/nosuch misses");
    TEST_EXPECT_EQ(err, T_E_NOENT, "union all-miss -> ENOENT");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across union resolves");

    territory_unref(p.territory);
    spoor_clunk(um1);
    spoor_clunk(um2);
    spoor_clunk(pt);
    spoor_unref(root);
}

// The ORDER flip: mounting um2 MBEFORE (prepend -> searched first) makes um2's
// "shared" win instead of um1's -- the declared order is load-bearing (the
// OrderCorrect / BUGGY_MOUNT_ORDER counterexample, at runtime).
void test_stalk_union_order(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");

    // um1 MAFTER, then um2 MBEFORE -> union [um2, um1] (MBEFORE prepends).
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MAFTER),  0, "mount um1 MAFTER umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MBEFORE), 0, "mount um2 MBEFORE umpt");

    // um2 is now searched first -> "shared" resolves to um2's (qid 26), not 23.
    struct Spoor *q = stalk(&p, root, "umpt/shared", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve umpt/shared (order flipped)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)26, "MBEFORE order -> um2's shared (qid 26)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(um1);
    spoor_clunk(um2);
    spoor_clunk(pt);
    spoor_unref(root);
}

// Per-member X-skip: a union member the caller cannot search is SKIPPED, and
// the walk lands on the next searchable member's entry -- NOT EACCES (the union
// divergence from a lone directory, where an X denial is fatal).
void test_stalk_union_xskip(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *uma = stalk(&p, root, "uma",   3, STALK_WALK,  0);  // 0600, no X
    struct Spoor *umb = stalk(&p, root, "umb",   3, STALK_WALK,  0);  // 0755
    struct Spoor *pt  = stalk(&p, root, "umpt2", 5, STALK_MOUNT, 0);
    TEST_ASSERT(uma && umb && pt, "resolve uma + umb + umpt2");

    // union [uma, umb]: uma (unsearchable) first, umb (searchable) second.
    TEST_EXPECT_EQ(mount(p.territory, uma, pt, MBEFORE), 0, "mount uma MBEFORE umpt2");
    TEST_EXPECT_EQ(mount(p.territory, umb, pt, MAFTER),  0, "mount umb MAFTER umpt2");

    // "tgt" is in BOTH members; uma is unsearchable (0600) -> SKIPPED, umb wins.
    struct Spoor *q = stalk(&p, root, "umpt2/tgt", 9, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve umpt2/tgt (uma X-skipped)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)32,
                   "X-denied member skipped -> umb's tgt (qid 32)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(uma);
    spoor_clunk(umb);
    spoor_clunk(pt);
    spoor_unref(root);
}

// How many members the open of a union directory opened, -1 for any other handle.
static int union_opened(const struct Spoor *c) {
    return c && c->union_snap && c->union_snap->list ? c->union_snap->list->n : -1;
}

// =============================================================================
// UM (union mounts) -- union READDIR merge/dedup/pagination (UM-5).
//
// The merge logic lives in kernel/syscall.c (union_readdir_run, visible to the tests like
// viv_dirent64_encode_run so the byte-level behavior is unit-testable). These
// tests build a real union over the fixture (fix_readdir emits each member's
// children as 9P2000.L dirents), open it through the real resolver (which tags
// union_snap), and assert the merged stream: dedup first-member-wins, member
// declared order, 1-based ordinal cookies, and correct paginated resume.
// =============================================================================

// Parse the idx-th 9P2000.L dirent in buf[0..len). Returns its byte span (> 0)
// or 0 if idx is past the last complete entry. Fills qid_path / cookie / name.
static long urd_entry(const u8 *buf, long len, int idx,
                      u64 *qid_path, u64 *cookie, char *name, u32 namecap) {
    long pos = 0;
    for (int i = 0; ; i++) {
        if (pos + 24 > len) return 0;
        u32  nlen  = (u32)buf[pos + 22] | ((u32)buf[pos + 23] << 8);
        long entry = 24 + (long)nlen;
        if (pos + entry > len) return 0;
        if (i == idx) {
            u64 q = 0, ck = 0;
            for (int b = 0; b < 8; b++) q  |= (u64)buf[pos + 5  + b] << (8 * b);
            for (int b = 0; b < 8; b++) ck |= (u64)buf[pos + 13 + b] << (8 * b);
            if (qid_path) *qid_path = q;
            if (cookie)   *cookie   = ck;
            if (name) {
                u32 c = 0;
                for (; c < nlen && c + 1 < namecap; c++) name[c] = (char)buf[pos + 24 + c];
                name[c] = '\0';
            }
            return entry;
        }
        pos += entry;
    }
}

static bool urd_name_eq(const char *a, const char *b) {
    while (*a && *b) { if (*a != *b) return false; a++; b++; }
    return *a == *b;
}

void test_stalk_union_readdir(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER umpt");

    // Open the union directory: the resolver tags union_snap and the fd's own
    // identity is member[0] (um1 root, qid 22).
    struct Spoor *q = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "open union dir umpt");
    TEST_ASSERT(q->union_snap != NULL, "STALK_OPEN of a union tags union_snap");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "opened union identity = member[0] (qid 22)");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    u8  buf[512];
    s64 got = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(got > 0, "union readdir returns a run");

    // Merged-dedup sequence [shared(um1,qid23), only1(qid24), only2(um2,qid27)];
    // um2's "shared"(qid26) is DROPPED (first-member-wins). Ordinals 1,2,3.
    u64 qp = 0, ck = 0; char nm[64];
    TEST_ASSERT(urd_entry(buf, (long)got, 0, &qp, &ck, nm, sizeof(nm)) > 0, "entry 0");
    TEST_ASSERT(urd_name_eq(nm, "shared"), "entry 0 name = shared");
    TEST_EXPECT_EQ(qp, (u64)23, "shared dedup first-wins -> um1's qid 23");
    TEST_EXPECT_EQ(ck, (u64)1,  "entry 0 ordinal cookie = 1");

    TEST_ASSERT(urd_entry(buf, (long)got, 1, &qp, &ck, nm, sizeof(nm)) > 0, "entry 1");
    TEST_ASSERT(urd_name_eq(nm, "only1"), "entry 1 name = only1");
    TEST_EXPECT_EQ(qp, (u64)24, "only1 -> qid 24");
    TEST_EXPECT_EQ(ck, (u64)2,  "entry 1 ordinal = 2");

    TEST_ASSERT(urd_entry(buf, (long)got, 2, &qp, &ck, nm, sizeof(nm)) > 0, "entry 2");
    TEST_ASSERT(urd_name_eq(nm, "only2"), "entry 2 name = only2 (um2 fallthrough)");
    TEST_EXPECT_EQ(qp, (u64)27, "only2 -> qid 27");
    TEST_EXPECT_EQ(ck, (u64)3,  "entry 2 ordinal = 3");

    // Exactly three (um2's shared deduped away): a 4th entry is absent.
    TEST_EXPECT_EQ(urd_entry(buf, (long)got, 3, &qp, &ck, nm, sizeof(nm)), (long)0,
                   "exactly 3 merged entries");

    // The members it holds meanwhile are a page of the caller's, and so is the batch it reads
    // into once the bounce budget is spent.
    p.principal_id = 1000;
    const s64 none = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    p.page_budget  = 1;
    const s64 one  = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    p.bounce_bytes = PROC_BOUNCE_MAX;
    const s64 half = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    p.page_budget  = 2;
    const s64 two  = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    p.bounce_bytes -= PROC_BOUNCE_MAX;
    const u64 left = p.call_pages + p.bounce_bytes;
    p.page_budget  = 0;
    p.principal_id = PRINCIPAL_SYSTEM;
    TEST_EXPECT_EQ(none, -(s64)T_E_NOMEM, "no page in the budget, no listing");
    TEST_ASSERT(one != -(s64)T_E_NOMEM, "one is enough for the members");
    TEST_EXPECT_EQ(half, -(s64)T_E_NOMEM, "but not for the batch as well");
    TEST_ASSERT(two != -(s64)T_E_NOMEM, "for which it takes two");
    TEST_EXPECT_EQ(left, 0ull, "and all of it is given back");

    // Resume past the last ordinal -> end-of-directory.
    TEST_EXPECT_EQ((long)union_readdir_run(&p, q, buf, (long)sizeof(buf), 3), (long)0,
                   "resume past last ordinal -> EOD");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across union readdir");

    spoor_clunk(q);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Paginated resume: a `want` that holds only part of the merged stream splits
// it across calls; the ordinal carries the cursor with no gap and no dup.
void test_stalk_union_readdir_paginate(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");

    struct Spoor *q = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL && q->union_snap != NULL, "open + tag union");

    // shared=24+6=30, only1=24+5=29, only2=24+5=29. want=60 holds page 1
    // (shared+only1 = 59), not only2 (would be 88).
    u8  buf[512];
    u64 qp = 0, ck = 0; char nm[64];

    s64 g0 = union_readdir_run(&p, q, buf, 60, 0);
    TEST_ASSERT(g0 > 0, "page 1 returns");
    TEST_ASSERT(urd_entry(buf, (long)g0, 0, &qp, &ck, nm, sizeof(nm)) > 0 &&
                urd_name_eq(nm, "shared"), "page1 e0 = shared");
    TEST_ASSERT(urd_entry(buf, (long)g0, 1, &qp, &ck, nm, sizeof(nm)) > 0 &&
                urd_name_eq(nm, "only1"), "page1 e1 = only1");
    TEST_EXPECT_EQ(ck, (u64)2, "page1 last ordinal = 2");
    TEST_EXPECT_EQ(urd_entry(buf, (long)g0, 2, &qp, &ck, nm, sizeof(nm)), (long)0,
                   "page1 holds exactly 2");

    // Page 2 resumes at ordinal 2 -> only2 (ordinal 3), then EOD.
    s64 g1 = union_readdir_run(&p, q, buf, 60, 2);
    TEST_ASSERT(g1 > 0, "page 2 returns");
    TEST_ASSERT(urd_entry(buf, (long)g1, 0, &qp, &ck, nm, sizeof(nm)) > 0 &&
                urd_name_eq(nm, "only2"), "page2 e0 = only2 (no gap, no dup)");
    TEST_EXPECT_EQ(ck, (u64)3, "page2 ordinal = 3");
    TEST_EXPECT_EQ(urd_entry(buf, (long)g1, 1, &qp, &ck, nm, sizeof(nm)), (long)0,
                   "page2 holds exactly 1");
    TEST_EXPECT_EQ((long)union_readdir_run(&p, q, buf, 60, 3), (long)0, "page 3 EOD");

    spoor_clunk(q);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Control: a plain directory open and a SINGLE-member mount are NOT unions, so
// union_snap stays NULL -- readdir takes the ordinary single-Dev path. Proves
// the tag is set only for a >= 2-member mount (no over-tagging regression). One
// MBEFORE graft IS a union: the directory it covers is its second member.
void test_stalk_union_readdir_nontagged(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // (a) plain directory (um1 is not a mount point).
    struct Spoor *q1 = stalk(&p, root, "um1", 3, STALK_OPEN, 0);
    TEST_ASSERT(q1 != NULL, "open plain dir um1");
    TEST_ASSERT(q1->union_snap == NULL, "plain dir open is not tagged");
    spoor_clunk(q1);

    // (b) single-member mount (one MREPL graft on umpt) is not a union.
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um2 && pt, "resolve um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MREPL), 0, "single mount um2 -> umpt");
    struct Spoor *q2 = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(q2 != NULL, "open single-mount umpt");
    TEST_ASSERT(q2->union_snap == NULL, "single-member mount is not a union");
    spoor_clunk(q2);

    // (c) the same lone graft MBEFORE starts a union with the covered umpt.
    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount the single mount");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MBEFORE), 0, "um2 MBEFORE -> [um2, covered umpt]");
    struct Spoor *q3 = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(q3 != NULL, "open the union umpt");
    TEST_ASSERT(q3->union_snap != NULL, "one MBEFORE graft is a union (the covered directory)");
    spoor_clunk(q3);

    territory_unref(p.territory);
    spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// =============================================================================
// UM (union mounts) -- union CREATE targets the first MCREATE member (UM-5a).
//
// A create in a union lands in the FIRST member (declared order) whose mount
// entry carries MCREATE (ARCH 9.5 "create in the first writable mount";
// territory.tla::CreateTargetCorrect). The parent resolves via STALK_CREATE,
// which differs from STALK_WALK only at a union final quarry. These drive the
// REAL create path (sys_open_create_kpath_for_proc, asserting the create's
// parent qid via the fixture's g_fix_create_last_parent) plus a stalk-level
// first-wins check.
// =============================================================================

// The #50 create-driver helpers are defined lower in this file (the
// SYS_OPEN_CREATE battery); forward-declare them for the two e2e create tests
// here.
static struct Proc *ocp_proc(const char *dot);
static void ocp_teardown(struct Proc *p);

// The MCREATE flag -- not member position -- selects the create target: member 0
// (um1) is NOT MCREATE, member 1 (um2) is, so the create lands in um2.
void test_stalk_union_create(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");

    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p->territory, um1, pt, MBEFORE),          0, "um1 MBEFORE (no MCREATE)");
    TEST_EXPECT_EQ(mount(p->territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);

    fixmade_reset();
    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "/umpt/newfile", 13, 1 /*OWRITE*/, 0644);
    TEST_ASSERT(fd >= 0, "create /umpt/newfile in the union");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)25,
                   "create landed in the MCREATE member (um2, qid 25), NOT member[0] um1 (22)");

    ocp_teardown(p);
}

// First MCREATE member (declared order) wins when MORE THAN ONE is writable:
// both um1 (MBEFORE) and um2 (MAFTER) carry MCREATE, so um1 -- searched first --
// is the target. Stalk-level: STALK_CREATE returns the chosen member root.
void test_stalk_union_create_first_wins(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE | MCREATE), 0, "um1 MBEFORE|MCREATE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER  | MCREATE), 0, "um2 MAFTER|MCREATE");

    struct Spoor *q = stalk(&p, root, "umpt", 4, STALK_CREATE, 0);
    TEST_ASSERT(q != NULL, "STALK_CREATE resolves the union create target");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22,
                   "first MCREATE member wins (um1 root, qid 22), not um2 (25)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// A union with NO MCREATE member has no writable create target -> the create is
// denied -T_E_ACCES and NOTHING is created (not silently placed in a read-only
// member). Real create path.
void test_stalk_union_create_no_target(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");

    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p->territory, um1, pt, MBEFORE), 0, "um1 MBEFORE (no MCREATE)");
    TEST_EXPECT_EQ(mount(p->territory, um2, pt, MAFTER),  0, "um2 MAFTER (no MCREATE)");
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);

    fixmade_reset();
    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "/umpt/newfile", 13, 1 /*OWRITE*/, 0644);
    TEST_EXPECT_EQ((long)fd, (long)(-(s64)T_E_ACCES),
                   "no MCREATE member -> create denied EACCES");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)-1,
                   "nothing was created in any member");

    ocp_teardown(p);
}

// A union unmounted down to ONE member is not a union (ARCH 9.5: a union is
// several mounts), so its create target is that member, MCREATE or not -- on
// BOTH routes (shed audit r4 F5). The resolver's STALK_CREATE has always crossed
// a one-member point plainly; stalk_union_create_member, which the dirfd routes
// use (SYS_WALK_CREATE, rename's destination, a whole path's parent), answered
// NULL -> EACCES for the same point, so openat(O_CREAT) created what a create
// through the union dirfd refused. um2 is member[0] and the only MCREATE member;
// unmount drops member[0], leaving um1 (qid 22), which has no MCREATE. um2 is
// grafted MREPL: an MBEFORE graft would start a union with the covered umpt,
// which then outlives um2 (the point never drops to one member that way).
void test_stalk_union_one_member_creates_alike(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MREPL | MCREATE), 0, "um2 MREPL|MCREATE (member[0])");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MAFTER),            0, "um1 MAFTER (no MCREATE)");

    int e = 0;
    struct Spoor *cm = stalk_union_create_member(&p, pt, &e);
    TEST_ASSERT(cm != NULL, "live union: the helper finds the MCREATE member");
    TEST_EXPECT_EQ((u64)cm->qid.path, (u64)25, "control: two members -> the MCREATE one (um2, qid 25)");
    spoor_clunk(cm);

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount member[0] (um2)");
    struct Spoor *m1 = mount_member_at(p.territory, pt, 1, NULL);
    TEST_ASSERT(m1 == NULL, "the point now holds one member");
    struct Spoor *m0 = mount_member_at(p.territory, pt, 0, NULL);
    TEST_ASSERT(m0 != NULL, "... and still holds one (not dissolved)");
    spoor_clunk(m0);

    struct Spoor *q = stalk(&p, root, "umpt", 4, STALK_CREATE, 0);
    TEST_ASSERT(q != NULL, "the path route: STALK_CREATE crosses the one-member point");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "the path route lands in um1 (qid 22)");

    e = 0;
    cm = stalk_union_create_member(&p, pt, &e);
    TEST_ASSERT(cm != NULL, "the dirfd route: the helper answers the one member, not EACCES");
    TEST_EXPECT_EQ(e, 0, "no cross error");
    TEST_EXPECT_EQ((u64)cm->qid.path, (u64)q->qid.path, "both routes name the SAME member (um1)");
    spoor_clunk(cm);
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// A union with more members than the resolver's inline snapshot holds (16,
// stalk.c UNION_MEMBERS_INLINE) is searched whole: its snapshot is taken again
// into a heap array sized from the count. Sixteen um1 members come first; um2,
// the only member holding "only2" and the only one mounted MCREATE, is the
// seventeenth. So the walk, the create target and the remove's holder reach it
// only through the heap snapshot, and an open's readdir snapshot holds all
// seventeen. No Spoor leaks.
void test_stalk_union_past_the_inline_snapshot(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *um1[16];
    int resolved = 0;
    for (int i = 0; i < 16; i++) {
        um1[i] = stalk(&p, root, "um1", 3, STALK_WALK, 0);
        if (um1[i]) resolved++;
    }
    TEST_ASSERT(pt && um2 && resolved == 16, "resolve umpt, um2 and sixteen um1s");
    // MREPL first, so no covered member: the union is exactly the seventeen.
    int mounted = 0;
    for (int i = 0; i < 16; i++)
        if (mount(p.territory, um1[i], pt, i == 0 ? MREPL : MAFTER) == 0) mounted++;
    int seventeenth = mount(p.territory, um2, pt, MAFTER | MCREATE);
    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    struct Spoor *q = stalk(&p, root, "umpt/only2", 10, STALK_OPEN, 0);
    u64 walked = q ? q->qid.path : 0;
    if (q) spoor_clunk(q);
    int ce = 0, he = 0;
    struct Spoor *cm = stalk_union_create_member(&p, pt, &ce);
    u64 create_target = cm ? cm->qid.path : 0;
    if (cm) spoor_clunk(cm);
    struct Spoor *hm = stalk_union_member_holding(&p, pt, "only2", NULL, &he);
    u64 holder = hm ? hm->qid.path : 0;
    if (hm) spoor_clunk(hm);
    struct Spoor *d = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    int opened = union_opened(d);
    if (d) spoor_clunk(d);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();

    territory_unref(p.territory);
    for (int i = 0; i < 16; i++) spoor_clunk(um1[i]);
    spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);

    TEST_EXPECT_EQ(mounted, 16, "sixteen um1 members");
    TEST_EXPECT_EQ(seventeenth, 0, "um2 MAFTER|MCREATE, the seventeenth");
    TEST_EXPECT_EQ(walked, (u64)27, "the walk reaches um2's only2 past the inline snapshot");
    TEST_EXPECT_EQ(ce, 0, "the create's snapshot was taken");
    TEST_EXPECT_EQ(create_target, (u64)25, "the create target is the seventeenth member, um2");
    TEST_EXPECT_EQ(he, 0, "the remove's snapshot was taken");
    TEST_EXPECT_EQ(holder, (u64)25, "the member holding only2 is um2");
    TEST_EXPECT_EQ(opened, 17, "an open of the union holds all seventeen members");
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the four");
}

// =============================================================================
// UM (union mounts) -- REMOVE targets the member HOLDING the leaf (UM-7 F3).
//
// unlink / rmdir / rename-source must act on the member that HOLDS the entry
// (walk first-hit), NOT the MCREATE member a create would pick. Pre-fix these
// routed through STALK_CREATE, so `rm /u/foo` on a union whose foo lived in a
// non-MCREATE member hit the writable member instead (ENOENT, or unlinking a
// shadow). territory.tla::RemoveTargetCorrect + BUGGY_REMOVE_MCREATE_MEMBER.
// =============================================================================

// stalk_union_member_holding returns the member whose walk FINDS the leaf, in
// declared order -- distinct from the MCREATE member. Union [um1 MBEFORE (NOT
// MCREATE), um2 MAFTER|MCREATE]: "only1" lives in um1 (member 0), so the holder
// is um1 (qid 22), NOT the MCREATE member um2 (qid 25) a create would choose.
void test_stalk_union_member_holding(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE),          0, "um1 MBEFORE (no MCREATE)");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    // "only1" is held by um1 (member 0, NOT MCREATE). The holder is um1, NOT the
    // MCREATE member -- the exact F3 mis-selection (STALK_CREATE would give 25).
    int e = 0;
    struct Spoor *m = stalk_union_member_holding(&p, pt, "only1", NULL, &e);
    TEST_ASSERT(m != NULL, "only1 has a holder");
    TEST_EXPECT_EQ((u64)m->qid.path, (u64)22,
                   "holder of only1 = um1 (member 0), NOT the MCREATE member um2 (25)");
    spoor_clunk(m);

    // "only2" is held only by um2 (which is also the MCREATE member) -> um2.
    e = 0;
    m = stalk_union_member_holding(&p, pt, "only2", NULL, &e);
    TEST_ASSERT(m != NULL, "only2 has a holder");
    TEST_EXPECT_EQ((u64)m->qid.path, (u64)25, "holder of only2 = um2 (25)");
    spoor_clunk(m);

    // "shared" is held by BOTH -> the FIRST member (um1), matching walk first-hit.
    e = 0;
    m = stalk_union_member_holding(&p, pt, "shared", NULL, &e);
    TEST_ASSERT(m != NULL, "shared has a holder");
    TEST_EXPECT_EQ((u64)m->qid.path, (u64)22, "holder of shared = first member um1 (22)");
    spoor_clunk(m);

    // No member holds "nosuch" -> NULL, and NOT an error (the caller answers
    // ENOENT; *errp stays 0, distinguishing a miss from a clone OOM).
    e = 0;
    m = stalk_union_member_holding(&p, pt, "nosuch", NULL, &e);
    TEST_ASSERT(m == NULL, "nosuch has no holder");
    TEST_EXPECT_EQ(e, 0, "a no-holder miss is not an error");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across member_holding");

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// STALK_REMOVE resolves a union parent to the UNCROSSED mount point (so the
// caller selects the holder), while STALK_CREATE crosses to the MCREATE member.
// The divergence at the final quarry is the whole of the F3 stalk change.
void test_stalk_union_remove_uncrossed(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE),          0, "um1 MBEFORE (no MCREATE)");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");

    // STALK_REMOVE: the union quarry is left UNCROSSED -- still the mount point
    // (qid 28) and still a union (member 1 exists).
    struct Spoor *r = stalk(&p, root, "umpt", 4, STALK_REMOVE, 0);
    TEST_ASSERT(r != NULL, "STALK_REMOVE resolves umpt");
    TEST_EXPECT_EQ((u64)r->qid.path, (u64)28, "STALK_REMOVE yields the mount point (28), uncrossed");
    struct Spoor *rm1 = mount_member_at(p.territory, r, 1, NULL);
    TEST_ASSERT(rm1 != NULL, "STALK_REMOVE left umpt a union point (member 1 present)");
    spoor_clunk(rm1);
    spoor_clunk(r);

    // STALK_CREATE: the union quarry crosses to the MCREATE member (um2, 25),
    // which is NOT itself a mount point.
    struct Spoor *c = stalk(&p, root, "umpt", 4, STALK_CREATE, 0);
    TEST_ASSERT(c != NULL, "STALK_CREATE resolves umpt");
    TEST_EXPECT_EQ((u64)c->qid.path, (u64)25, "STALK_CREATE crosses to the MCREATE member um2 (25)");
    struct Spoor *cm1 = mount_member_at(p.territory, c, 1, NULL);
    TEST_ASSERT(cm1 == NULL, "STALK_CREATE result is a crossed member, not a union point");
    spoor_clunk(c);

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// =============================================================================
// UM (union mounts) -- an fd-based union resolution base sees ALL members
// (UM-7 F5). A handle to a union directory is member[0] + the union_snap (which
// UM-8c makes retain the mount POINT). Resolving RELATIVE to that fd must search
// every member, not just member[0].
// =============================================================================

void test_stalk_union_fd_base(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");

    // Open the union dir -> the fd is member[0] (um1, qid 22) + a union_snap that
    // UM-8c makes retain the union POINT (qid 28).
    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(ufd != NULL, "open the union dir");
    TEST_ASSERT(ufd->union_snap != NULL, "opened union fd carries a union_snap");
    TEST_ASSERT(ufd->union_snap->point != NULL, "union_snap retains the point (UM-8c F5)");
    TEST_EXPECT_EQ((u64)ufd->union_snap->point->qid.path, (u64)28,
                   "retained point is the mount point umpt (qid 28)");
    struct Spoor *pm1 = mount_member_at(p.territory, ufd->union_snap->point, 1, NULL);
    TEST_ASSERT(pm1 != NULL, "the retained point is still a union point");
    spoor_clunk(pm1);

    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    // F5: "only2" lives only in member 1 (um2). WITHOUT the base-cross fix the
    // resolution walks member[0] (um1) only and misses it; WITH it the union is
    // searched -> um2's only2 (qid 27).
    struct Spoor *q = stalk(&p, ufd, "only2", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative resolve only2 (member 1)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)27, "fd-relative walk sees member 1 (only2 qid 27)");
    spoor_clunk(q);

    // "only1" (member 0) still resolves relative to the fd -> qid 24.
    q = stalk(&p, ufd, "only1", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative resolve only1 (member 0)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)24, "fd-relative walk member 0 (only1 qid 24)");
    spoor_clunk(q);

    // "shared" (both) -> first member (um1, qid 23) -- first-hit off the fd too.
    q = stalk(&p, ufd, "shared", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative resolve shared");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "fd-relative first-hit (shared qid 23)");
    spoor_clunk(q);

    // A clean miss relative to the fd -> ENOENT (no member has it).
    int err = 0;
    q = stalk_err(&p, ufd, "nosuch", 6, STALK_OPEN, 0, &err);
    TEST_ASSERT(q == NULL, "fd-relative miss");
    TEST_EXPECT_EQ(err, T_E_NOENT, "fd-relative all-miss -> ENOENT");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across fd-relative union resolves");

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// R2-F2: an O_PATH (STALK_WALK) union base carries the POINT-ONLY snap (no
// member opens) so fd-relative resolution off it reaches every member -- the
// handle class native fs:: uses for mutation, which the STALK_OPEN-only snap
// missed.
void test_stalk_union_opath_base(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE),          0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");

    // Resolve the union with STALK_WALK (the O_PATH amode) -> member[0] + a
    // POINT-ONLY snap: point set, NO members opened (n == 0).
    struct Spoor *op = stalk(&p, root, "umpt", 4, STALK_WALK, 0);
    TEST_ASSERT(op != NULL, "O_PATH-resolve the union");
    TEST_ASSERT(op->union_snap != NULL, "O_PATH union base carries a union_snap (R2-F2)");
    TEST_ASSERT(op->union_snap->list == NULL && op->union_snap->pages == 0,
                "point-only snap: no member opens");
    TEST_ASSERT(op->union_snap->point != NULL &&
                (u64)op->union_snap->point->qid.path == (u64)28,
                "point-only snap retains the mount point (qid 28)");
    TEST_ASSERT((op->flag & COPEN) == 0, "O_PATH handle is NOT opened");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    // Fd-relative resolution off the O_PATH base reaches member 1.
    struct Spoor *q = stalk(&p, op, "only2", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "O_PATH-relative only2");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)27, "O_PATH base sees member 1 (only2 qid 27)");
    spoor_clunk(q);
    q = stalk(&p, op, "shared", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "O_PATH-relative shared");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "O_PATH base first-hit (shared qid 23)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no leak across O_PATH-relative resolves");

    spoor_clunk(op);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// R2-F3: a zero-component resolution off a union base ("." / a bare-leaf parent)
// keeps the union -- STALK_CREATE lands the MCREATE member, STALK_REMOVE the
// uncrossed point, NOT member[0] (which would bypass MCREATE / drop the union).
void test_stalk_union_zero_component(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE),          0, "um1 MBEFORE (no MCREATE)");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");

    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(ufd != NULL && ufd->union_snap != NULL, "open the union fd");

    // "." off the union base, STALK_CREATE -> the MCREATE member (um2, qid 25),
    // NOT member[0] (um1, qid 22). Pre-fix the zero-component clone of member[0]
    // bypassed MCREATE.
    struct Spoor *c = stalk(&p, ufd, ".", 1, STALK_CREATE, 0);
    TEST_ASSERT(c != NULL, "zero-component STALK_CREATE off the union fd");
    TEST_EXPECT_EQ((u64)c->qid.path, (u64)25,
                   "zero-component create keeps the union -> MCREATE member um2 (25), not member[0]");
    spoor_clunk(c);

    // "." off the union base, STALK_REMOVE -> the uncrossed point (qid 28).
    struct Spoor *r = stalk(&p, ufd, ".", 1, STALK_REMOVE, 0);
    TEST_ASSERT(r != NULL, "zero-component STALK_REMOVE off the union fd");
    TEST_EXPECT_EQ((u64)r->qid.path, (u64)28, "zero-component remove -> uncrossed point (28)");
    struct Spoor *rm1 = mount_member_at(p.territory, r, 1, NULL);
    TEST_ASSERT(rm1 != NULL, "still a union point");
    spoor_clunk(rm1);
    spoor_clunk(r);

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// ARCH 9.6.10 (shed audit r2 F1): a DISSOLVED union degrades to member[0], never
// to the covered directory. The handle's point is the directory the union was
// mounted OVER; once it hosts no member, an uncrossed clone of it is a directory
// the handle never named. Pre-fix "." off the fd returned the point (qid 28).
void test_stalk_union_dissolved_degrades(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");

    // Both handle classes carry the point: a full snap and a point-only one.
    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    struct Spoor *uop = stalk(&p, root, "umpt", 4, STALK_WALK, 0);
    TEST_ASSERT(ufd && ufd->union_snap && uop && uop->union_snap, "union fd + O_PATH fd");

    // Control, while the union lives: "." keeps the union (crosses to member[0]
    // WITH a snap) and a later member's name resolves.
    struct Spoor *q = stalk(&p, ufd, ".", 1, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "live union: \".\"");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "live union: \".\" is member[0] (um1, 22)");
    TEST_ASSERT(q->union_snap != NULL, "live union: \".\" is still a UNION handle");
    spoor_clunk(q);
    q = stalk(&p, ufd, "only2", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "live union: a member-1 name resolves");
    spoor_clunk(q);

    // Dissolve it the plain way -- no shed involved.
    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount member 0");
    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount member 1");
    TEST_EXPECT_NE(unmount(p.territory, pt), 0, "the point hosts nothing now");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *handles[2] = { ufd, uop };
    for (int i = 0; i < 2; i++) {
        q = stalk(&p, handles[i], ".", 1, STALK_WALK, 0);
        TEST_ASSERT(q != NULL, "dissolved: \".\" still resolves");
        TEST_EXPECT_EQ((u64)q->qid.path, (u64)22,
                       "dissolved: \".\" is member[0] (22), NOT the covered point (28)");
        TEST_ASSERT(q->union_snap == NULL, "dissolved: a plain handle, no union");
        spoor_clunk(q);
        q = stalk(&p, handles[i], "shared", 6, STALK_OPEN, 0);
        TEST_ASSERT(q != NULL, "dissolved: member[0]'s own name still resolves");
        TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "dissolved: shared is member[0]'s (23)");
        spoor_clunk(q);
        q = stalk(&p, handles[i], "only2", 5, STALK_OPEN, 0);
        TEST_ASSERT(q == NULL, "dissolved: a name only member 1 held is gone");
    }
    // STALK_MOUNT keeps the point as a KEY (it hands no Spoor to EL0).
    q = stalk(&p, ufd, ".", 1, STALK_MOUNT, 0);
    TEST_ASSERT(q != NULL, "dissolved: STALK_MOUNT \".\"");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)28, "STALK_MOUNT still names the point (28)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the dissolved resolves");

    spoor_clunk(uop); spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// A base that CROSSED is the bottom of the trail. '..' at the bottom is a no-op
// (I-28 containment at the base) -- and the bottom is the crossed clone, not the
// directory the mount covers: popping it leaves resolution standing on the
// COVERED directory, so "../x" off a masked base read under the mask while "x"
// read over it.
void test_stalk_dotdot_crossed_base_floor(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "um1", 3, STALK_WALK,  0);
    struct Spoor *mp  = stalk(&p, root, "a",   1, STALK_MOUNT, 0);   // UNCROSSED a (qid 1)
    TEST_ASSERT(src != NULL && mp != NULL, "resolve um1 + the point a");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount um1 over a");

    // Controls: `mp` as a base crosses. um1's name resolves; a's own does not.
    struct Spoor *q = stalk(&p, mp, "shared", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "control: a mounted name off the base");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "control: shared is um1's (23)");
    spoor_clunk(q);
    q = stalk(&p, mp, "b", 1, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "control: the covered a/b is masked");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    q = stalk(&p, mp, "../shared", 9, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "'..' at a crossed base is a no-op: still the mount");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "../shared is um1's (23)");
    spoor_clunk(q);
    q = stalk(&p, mp, "../b", 4, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "'..' must not drop under the mask to the covered a/b");
    q = stalk(&p, mp, "./../.././shared", 16, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "a '..' run nets back to the crossed base");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "still um1's shared (23)");
    spoor_clunk(q);
    q = stalk(&p, mp, "..", 2, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "bare '..'");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "bare '..' is the mounted root (22)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak");

    territory_unref(p.territory);
    spoor_clunk(src); spoor_clunk(mp);
    spoor_unref(root);
}

// Shed audit round 3, F2: a LIVE union handle is walked in its UNOPENED form once
// resolution is back at the base. The first component goes through the members;
// "deep/../b" then walks "b" from depth 0 -- pre-fix from the OPENED handle, which
// the fixture refuses to walk exactly as Stratum does (a Twalk from an opened fid).
void test_stalk_union_live_dotdot_walks_unopened(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *a   = stalk(&p, root, "a",    1, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(a && um2 && pt, "resolve a + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, a,   pt, MBEFORE), 0, "a MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");
    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(ufd && ufd->union_snap && (ufd->flag & COPEN) != 0, "an OPENED union fd");

    struct Spoor *q = stalk(&p, ufd, "deep", 4, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "control: the first component goes through the union");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "control: a/deep (3)");
    spoor_clunk(q);

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    q = stalk(&p, ufd, "deep/../b", 9, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "back at the base, b is walked from the UNOPENED member");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "deep/../b is member[0]'s b (2)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak");

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(a); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Shed audit round 3, F2 (second half): a DISSOLVED union's "." falls back to
// member[0] even when the point itself will not clone -- its tree's session gone,
// e.g. a per-user tree torn down at logout. member[0] never needed the point.
// The fault is injected at the fixture: COPEN on the retained point makes its
// zero-element walk refused, as a dead 9P session would.
void test_stalk_union_dissolved_point_unreachable(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");
    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(ufd && ufd->union_snap && ufd->union_snap->point, "union fd");
    struct Spoor *point = ufd->union_snap->point;

    // The LIVE arm (shed audit r4 F3): while member[0] is mounted, "." names the
    // union, which is reached only through the point -- an unreachable point
    // fails the resolution; it never silently degrades a live union to one
    // member. A kernel whose fallback ignored liveness passed the dissolved leg.
    point->flag |= COPEN;
    struct Spoor *lq = stalk(&p, ufd, ".", 1, STALK_WALK, 0);
    point->flag &= ~COPEN;
    TEST_ASSERT(lq == NULL, "a LIVE union with an unreachable point does not fall back to member[0]");
    if (lq) spoor_clunk(lq);

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount member 0");
    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount member 1");

    point->flag |= COPEN;            // the point's session is gone
    struct Spoor *q = stalk(&p, ufd, ".", 1, STALK_WALK, 0);
    point->flag &= ~COPEN;
    TEST_ASSERT(q != NULL, "\".\" of a dissolved union does not need the point");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "it is member[0] (22)");
    if (q) spoor_clunk(q);

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Shed audit round 3, F3: a REMOVE parent that is a union point is REPORTED by the
// resolver, at the moment it chose -- not re-derived by the caller from the table
// later, where a dissolve to zero members read as "an ordinary directory" and
// handed the covered one to the mutation. After a dissolve the member selection
// finds nothing; the point is never a target.
void test_stalk_remove_parent_reports_union_point(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");

    int e = 0;
    bool up = false;
    struct Spoor *plain = stalk_remove_parent(&p, root, "a", 1, &e, &up);
    TEST_ASSERT(plain != NULL, "control: a plain directory parent");
    TEST_ASSERT(!up, "control: not reported as a union point");
    spoor_clunk(plain);

    up = false;
    struct Spoor *par = stalk_remove_parent(&p, root, "umpt", 4, &e, &up);
    TEST_ASSERT(par != NULL, "the union parent resolves");
    TEST_ASSERT(up, "reported as a union point");
    TEST_EXPECT_EQ((u64)par->qid.path, (u64)28, "left UNCROSSED (the point, 28)");

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "a peer dissolves it: member 0");
    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "a peer dissolves it: member 1");
    e = 0;
    struct Spoor *m = stalk_union_member_holding(&p, par, "shared", NULL, &e);
    TEST_ASSERT(m == NULL, "no member holds the leaf -- the point is never the target");
    if (m) spoor_clunk(m);
    spoor_clunk(par);

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Shed audit round 3, F4: STALK_MOUNT names a mount POINT. A resolution that ends
// at the bottom of a CROSSED base ("." / "..") names the base, not its mounted
// root -- so a mount over the base can be unmounted by naming the base, as a mount
// over "/" must be by unmount("/"). Pre-fix the key was the mounted root's
// identity, which nothing is keyed on.
void test_stalk_mount_names_crossed_base(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *src = stalk(&p, root, "um1", 3, STALK_WALK,  0);
    struct Spoor *mp  = stalk(&p, root, "a",   1, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve um1 + the point a");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount um1 over a");

    struct Spoor *q = stalk(&p, mp, ".", 1, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "control: STALK_WALK \".\"");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)22, "control: a walk still crosses (um1, 22)");
    spoor_clunk(q);

    q = stalk(&p, mp, "..", 2, STALK_MOUNT, 0);
    TEST_ASSERT(q != NULL, "STALK_MOUNT \"..\" at the crossed base");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "names the base a (1), not um1's root");
    spoor_clunk(q);
    q = stalk(&p, mp, ".", 1, STALK_MOUNT, 0);
    TEST_ASSERT(q != NULL, "STALK_MOUNT \".\" at the crossed base");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)1, "names the base a (1)");
    TEST_EXPECT_EQ(unmount(p.territory, q), 0, "and that name unmounts the mount over it");
    spoor_clunk(q);

    q = stalk(&p, mp, "b", 1, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "the mask is gone: a/b resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/b (2)");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src); spoor_clunk(mp);
    spoor_unref(root);
}

// Every path from `base` by a walk and by a stat: the qid each lands on, or its negated errno.
// The first that is not as wanted, or NULL.
struct lands { const char *path; s64 at; };
static const char *lands_wrong(struct Proc *p, struct Spoor *base, const struct lands *w, u32 n) {
    for (u32 i = 0; i < n; i++) {
        const u64 len = cross_len(w[i].path);
        int e = 0, es = 0;
        struct t_stat st = { 0 };
        struct Spoor *q = stalk_err(p, base, w[i].path, len, STALK_WALK, 0, &e);
        s64 walked = q ? (s64)q->qid.path : -(s64)e;
        if (q) spoor_clunk(q);
        s64 asked = stalk_stat(p, base, w[i].path, len, 0, &st, &es) == 0 ? (s64)st.qid_path : -(s64)es;
        if (walked != w[i].at || asked != w[i].at) return w[i].path;
    }
    return NULL;
}
#define LANDS_WRONG(p, base, w) lands_wrong(p, base, w, sizeof(w) / sizeof((w)[0]))

// The same rule off a UNION handle: `.` names what the handle was opened on, the union's
// point, as `umpt` does, whatever is mounted on its first member's own directory. An unmount
// of it takes a member of the union away. With the union gone the handle is a plain one on
// that first member, and `.` names the member's directory.
void test_stalk_mount_names_the_handles_union(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    struct Spoor *a   = stalk(&p, root, "a",    1, STALK_WALK,  0);
    struct Spoor *k1  = stalk(&p, root, "um1",  3, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt && a && k1, "resolve um1 + um2 + umpt + a + um1's key");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER");
    struct Spoor *ufd = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    TEST_ASSERT(ufd && ufd->union_snap && ufd->union_snap->point, "a union fd (member[0] = um1)");
    TEST_EXPECT_EQ(mount(p.territory, a, k1, 0), 0, "mount a over member[0]'s identity");

    u64 named[2] = { 0, 0 };
    int gone[2] = { -9, -9 };
    static const struct lands both[]  = { { "umpt/b", 2 }, { "umpt/only2", 27 }, { "um1/b", 2 } };
    static const struct lands after[] = { { "umpt/b", -T_E_NOENT }, { "umpt/only2", 27 }, { "um1/b", 2 } };
    static const struct lands last[]  = { { "umpt/only2", -T_E_NOENT }, { "um1/b", -T_E_NOENT }, { "um1/only1", 24 } };
    const char *why = LANDS_WRONG(&p, root, both);
    struct Spoor *q = stalk(&p, ufd, ".", 1, STALK_MOUNT, 0);
    if (q) {
        named[0] = q->qid.path;
        gone[0]  = unmount(p.territory, q);
        spoor_clunk(q);
    }
    if (!why) why = LANDS_WRONG(&p, root, after);
    while (unmount(p.territory, pt) == 0) { }
    q = stalk(&p, ufd, ".", 1, STALK_MOUNT, 0);
    if (q) {
        named[1] = q->qid.path;
        gone[1]  = unmount(p.territory, q);
        spoor_clunk(q);
    }
    if (!why) why = LANDS_WRONG(&p, root, last);

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt); spoor_clunk(a); spoor_clunk(k1);
    spoor_unref(root);
    TEST_ASSERT(named[0] == 28 && gone[0] == 0, "`.` names the union's point (28)");
    TEST_ASSERT(named[1] == 22 && gone[1] == 0, "with the union gone, the first member's directory (22)");
    TEST_ASSERT(why == NULL, why);
}

// =============================================================================
// Plan 9 unions: an MBEFORE / MAFTER graft at a directory hosting no member also
// makes the directory it covers a member (MCOVERED), so the union searches it --
// `bind -b um1 umpt3` shows um1's names, then umpt3's own. Before the vote the
// union searched only its grafts, and umpt3/own, which only umpt3 holds, was
// hidden.
// =============================================================================

// MBEFORE: [um1, covered umpt3]. A name um1 holds wins; a name only the covered
// directory holds is found there; a name in neither misses.
void test_stalk_union_covered_walk(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    root->path = path_make_root();
    TEST_ASSERT(root->path != NULL, "seed root path /");

    struct Spoor *um1 = stalk(&p, root, "um1",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && pt, "resolve um1 + umpt3");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE umpt3 -> [um1, covered]");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    struct Spoor *q = stalk(&p, root, "umpt3/own", 9, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3/own resolves: the covered directory is searched");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)35, "own is the covered directory's (35)");
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/umpt3/own"),
        "its name is the mount point's (/umpt3/own)");
    spoor_clunk(q);

    q = stalk(&p, root, "umpt3/shared", 12, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3/shared resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)23, "shared is um1's (23): the MBEFORE member first");
    spoor_clunk(q);

    q = stalk(&p, root, "umpt3/only1", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3/only1 resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)24, "only1 is um1's (24)");
    spoor_clunk(q);

    int err = 0;
    q = stalk_err(&p, root, "umpt3/nosuch", 12, STALK_OPEN, 0, &err);
    TEST_ASSERT(q == NULL, "umpt3/nosuch misses");
    TEST_EXPECT_EQ(err, T_E_NOENT, "every member misses -> ENOENT");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the covered walks");

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(pt);
    spoor_unref(root);
}

// MAFTER: [covered umpt3, um2]. The covered directory is searched FIRST, so its
// "shared" (36) shadows um2's (26); um2's own names resolve behind it. An opened
// union handle is member[0] -- here the covered directory, the point's own
// identity (34) -- and resolution relative to it still searches every member.
void test_stalk_union_covered_after(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um2 = stalk(&p, root, "um2",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um2 && pt, "resolve um2 + umpt3");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER), 0, "um2 MAFTER umpt3 -> [covered, um2]");

    struct Spoor *q = stalk(&p, root, "umpt3/shared", 12, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3/shared resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)36, "shared is the covered directory's (36), not um2's (26)");
    spoor_clunk(q);
    q = stalk(&p, root, "umpt3/only2", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3/only2 resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)27, "only2 falls through to um2 (27)");
    spoor_clunk(q);

    struct Spoor *ufd = stalk(&p, root, "umpt3", 5, STALK_OPEN, 0);
    TEST_ASSERT(ufd != NULL && ufd->union_snap != NULL, "open the union");
    TEST_EXPECT_EQ((u64)ufd->qid.path, (u64)34, "the handle is member[0]: the covered umpt3 (34)");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    q = stalk(&p, ufd, "only2", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative only2");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)27, "a base that is the covered directory still reaches um2 (27)");
    spoor_clunk(q);
    q = stalk(&p, ufd, "own", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative own");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)35, "and the covered directory's own name (35)");
    spoor_clunk(q);
    q = stalk(&p, ufd, "shared", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fd-relative shared");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)36, "first hit off the fd too (36)");
    spoor_clunk(q);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the fd-relative resolves");

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// Readdir merges the covered directory in its place: [um1, covered umpt3, um2]
// lists um1's names, then umpt3's own ("own"; its "shared" deduped behind
// um1's), then um2's ("only2").
void test_stalk_union_covered_readdir(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",   3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt3");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE -> [um1, covered]");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER  -> [um1, covered, um2]");

    struct Spoor *q = stalk(&p, root, "umpt3", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL && q->union_snap != NULL, "open + tag union");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    u8  buf[512];
    s64 got = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
    TEST_ASSERT(got > 0, "union readdir returns a run");

    static const char *const want_nm[4] = { "shared", "only1", "own", "only2" };
    static const u64 want_q[4] = { 23, 24, 35, 27 };
    for (int i = 0; i < 4; i++) {
        u64 qp = 0, ck = 0; char nm[64];
        TEST_ASSERT(urd_entry(buf, (long)got, i, &qp, &ck, nm, sizeof(nm)) > 0, "entry present");
        TEST_ASSERT(urd_name_eq(nm, want_nm[i]), "merged order: um1, the covered umpt3, um2");
        TEST_EXPECT_EQ(qp, want_q[i], "each name from its first holder");
        TEST_EXPECT_EQ(ck, (u64)(i + 1), "ordinal cookie");
    }
    TEST_EXPECT_EQ(urd_entry(buf, (long)got, 4, NULL, NULL, NULL, 0), (long)0,
                   "exactly four: umpt3's shared and um2's deduped");
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the readdir");

    spoor_clunk(q);
    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// A create at a union lands in its first MCREATE member, and the covered
// directory is never one (Plan 9: a union with no member mounted MCREATE
// refuses creates). So one `bind -b` refuses a create the plain directory took,
// on both routes; re-mounting the member MCREATE -- a reposition, which adds no
// second covered entry -- sends the create there.
void test_stalk_union_covered_create(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");

    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && pt, "resolve um1 + umpt3");

    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "/umpt3/plain", 12, 1 /*OWRITE*/, 0644);
    TEST_ASSERT(fd >= 0, "control: a create in the plain umpt3");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)34, "control: it landed in umpt3 (34)");

    int n0 = territory_nmounts(p->territory);
    TEST_EXPECT_EQ(mount(p->territory, um1, pt, MBEFORE), 0, "um1 MBEFORE (no MCREATE) -> [um1, covered]");
    fixmade_reset();
    fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                        "/umpt3/newfile", 14, 1 /*OWRITE*/, 0644);
    TEST_EXPECT_EQ((long)fd, (long)(-(s64)T_E_ACCES), "no MCREATE member -> the create is refused");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)-1, "nothing was created, not even in the covered umpt3");
    int e = 0;
    struct Spoor *cm = stalk_union_create_member(p, pt, &e);
    TEST_ASSERT(cm == NULL && e == 0, "the dirfd route agrees: no create member");
    if (cm) spoor_clunk(cm);

    TEST_EXPECT_EQ(mount(p->territory, um1, pt, MBEFORE | MCREATE), 0, "um1 re-mounted MBEFORE|MCREATE");
    TEST_EXPECT_EQ(territory_nmounts(p->territory), n0 + 2, "a reposition: still um1 + the covered entry");
    fixmade_reset();
    fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                        "/umpt3/newfile", 14, 1 /*OWRITE*/, 0644);
    TEST_ASSERT(fd >= 0, "create in the union");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)22, "it landed in the MCREATE member um1 (22)");
    e = 0;
    cm = stalk_union_create_member(p, pt, &e);
    TEST_ASSERT(cm != NULL && (u64)cm->qid.path == (u64)22, "the dirfd route names um1 (22) too");
    if (cm) spoor_clunk(cm);

    spoor_clunk(um1); spoor_clunk(pt);
    ocp_teardown(p);
}

// A directory mounted on itself MREPL|MCREATE (ARCH 9.5): [own umpt3, um2]. A
// create lands in umpt3 itself, in front of um2, on both routes, though um2 is
// MCREATE as well; um2's names resolve behind it. Alone, before and after um2,
// the own entry changes nothing: umpt3 opens as itself and takes its creates.
void test_stalk_union_own_create(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");

    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um2 = stalk(p, root, "um2",   3, STALK_WALK,  0);
    struct Spoor *own = stalk(p, root, "umpt3", 5, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um2 && own && pt, "resolve um2 + umpt3 twice");

    int n0 = territory_nmounts(p->territory);
    TEST_EXPECT_EQ(mount(p->territory, own, pt, MREPL | MCREATE), 0, "umpt3 on itself");
    for (int leg = 0; leg < 3; leg++) {
        if (leg == 1)
            TEST_EXPECT_EQ(mount(p->territory, um2, pt, MAFTER | MCREATE), 0, "um2 behind it");
        if (leg == 2)
            TEST_EXPECT_EQ(unmount(p->territory, pt), 0, "um2 unmounted");
        TEST_EXPECT_EQ(territory_nmounts(p->territory), n0 + (leg == 1 ? 2 : 1), "entries");

        struct Spoor *q = stalk(p, root, "umpt3", 5, STALK_OPEN, 0);
        TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)34, "umpt3 opens as itself (34)");
        TEST_EXPECT_EQ(q->union_snap != NULL, leg == 1, "a union only while um2 is there");
        spoor_clunk(q);
        q = stalk(p, root, "umpt3/own", 9, STALK_OPEN, 0);
        TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)35, "its own name (35)");
        spoor_clunk(q);
        q = stalk(p, root, "umpt3/shared", 12, STALK_OPEN, 0);
        TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)36, "its shared before um2's (36)");
        spoor_clunk(q);
        q = stalk(p, root, "umpt3/only2", 11, STALK_OPEN, 0);
        TEST_EXPECT_EQ(q ? (u64)q->qid.path : 0, leg == 1 ? (u64)27 : 0, "um2's name behind it (27)");
        if (q) spoor_clunk(q);

        fixmade_reset();
        s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                                "/umpt3/newfile", 14, 1 /*OWRITE*/, 0644);
        TEST_ASSERT(fd >= 0, "a create at umpt3");
        TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)34, "it landed in umpt3 itself (34)");
        int e = 0;
        struct Spoor *cm = stalk_union_create_member(p, pt, &e);
        TEST_ASSERT(cm != NULL && (u64)cm->qid.path == (u64)34, "the dirfd route agrees (34)");
        spoor_clunk(cm);
    }
    TEST_EXPECT_EQ(unmount(p->territory, pt), 0, "the own entry, alone, is unmounted");
    TEST_EXPECT_EQ(territory_nmounts(p->territory), n0, "as at the start");

    spoor_clunk(um2); spoor_clunk(own); spoor_clunk(pt);
    ocp_teardown(p);
}

// Unmounting a union's members never unmounts the covered directory by itself:
// [um1, covered, um2] loses um1 and is still a union of umpt3 and um2; losing
// um2 takes the covered entry with it, and umpt3 is a plain directory again --
// it opens untagged, its own names resolve, and nothing is left to unmount.
void test_stalk_union_covered_unmount(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    struct Spoor *um1 = stalk(&p, root, "um1",   3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt3");
    int n0 = territory_nmounts(p.territory);
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "um2 MAFTER -> [um1, covered, um2]");
    TEST_EXPECT_EQ(territory_nmounts(p.territory), n0 + 3, "three entries");

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount um1");
    TEST_EXPECT_EQ(territory_nmounts(p.territory), n0 + 2, "[covered, um2]");
    struct Spoor *q = stalk(&p, root, "umpt3/shared", 12, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "shared resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)36, "now the covered directory's (36): um1 is gone");
    spoor_clunk(q);
    q = stalk(&p, root, "umpt3/only2", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "um2 is still a member (only2)");
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "umpt3/only1", 11, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "um1's only1 is gone");

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount um2");
    TEST_EXPECT_EQ(territory_nmounts(p.territory), n0, "the covered entry left with it");
    TEST_EXPECT_NE(unmount(p.territory, pt), 0, "nothing is left to unmount");
    q = stalk(&p, root, "umpt3", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "umpt3 opens");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)34, "as itself (34)");
    TEST_ASSERT(q->union_snap == NULL, "a plain directory, no union");
    spoor_clunk(q);
    q = stalk(&p, root, "umpt3/own", 9, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)35, "its own names resolve (own, 35)");
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "umpt3/only2", 11, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "um2's only2 is gone");

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// ARCH 9.6.10: a dissolved union degrades to member[0] -- the directory the
// HANDLE named when it was opened. When that was the covered directory (an
// MAFTER union), it is the point's own directory, legitimately: "." and its own
// names resolve there, the departed member's do not.
void test_stalk_union_covered_dissolved(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um2 = stalk(&p, root, "um2",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um2 && pt, "resolve um2 + umpt3");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER), 0, "um2 MAFTER -> [covered, um2]");

    struct Spoor *ufd = stalk(&p, root, "umpt3", 5, STALK_OPEN, 0);
    TEST_ASSERT(ufd && ufd->union_snap, "a union fd");
    TEST_EXPECT_EQ((u64)ufd->qid.path, (u64)34, "member[0] is the covered umpt3 (34)");

    struct Spoor *q = stalk(&p, ufd, ".", 1, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "live: \".\"");
    TEST_ASSERT(q->union_snap != NULL, "live: \".\" is still a union handle");
    spoor_clunk(q);

    TEST_EXPECT_EQ(unmount(p.territory, pt), 0, "unmount um2 -- the covered entry goes with it");
    TEST_EXPECT_NE(unmount(p.territory, pt), 0, "the point hosts nothing now");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    q = stalk(&p, ufd, ".", 1, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "dissolved: \".\" resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)34, "dissolved: member[0], the directory the handle named (34)");
    TEST_ASSERT(q->union_snap == NULL, "dissolved: a plain handle");
    spoor_clunk(q);
    q = stalk(&p, ufd, "own", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)35, "dissolved: its own name (own, 35)");
    if (q) spoor_clunk(q);
    q = stalk(&p, ufd, "only2", 5, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "dissolved: the departed member's only2 is gone");
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the dissolved resolves");

    q = stalk(&p, ufd, "/", 1, STALK_CREATE, 0);
    TEST_ASSERT(q != NULL && (u64)q->qid.path == (u64)34 && !(q->flag & COPEN),
                "dissolved: what a create changes is member[0] (34), unopened");
    if (q) spoor_clunk(q);

    spoor_clunk(ufd);
    territory_unref(p.territory);
    spoor_clunk(um2); spoor_clunk(pt);
    spoor_unref(root);
}

// A remove in a union acts on the member HOLDING the name (UM-7 F3), and the
// covered directory is a member like any other: umpt3/own is held by umpt3
// itself, umpt3/shared by um1 ahead of it.
void test_stalk_union_covered_holder(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",   3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && pt, "resolve um1 + umpt3");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "um1 MBEFORE -> [um1, covered]");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    int e = 0;
    struct Spoor *m = stalk_union_member_holding(&p, pt, "own", NULL, &e);
    TEST_ASSERT(m != NULL, "own has a holder");
    TEST_EXPECT_EQ((u64)m->qid.path, (u64)34, "the covered umpt3 holds own (34)");
    spoor_clunk(m);
    m = stalk_union_member_holding(&p, pt, "shared", NULL, &e);
    TEST_ASSERT(m != NULL, "shared has a holder");
    TEST_EXPECT_EQ((u64)m->qid.path, (u64)22, "um1 holds shared first (22)");
    spoor_clunk(m);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor leak across the holder lookups");

    territory_unref(p.territory);
    spoor_clunk(um1); spoor_clunk(pt);
    spoor_unref(root);
}

// =============================================================================
// A union mounted elsewhere (ARCH 9.5). umpt3's is [um1, umpt3 itself], and umpt gets it. The
// directory it covers comes along as itself: seen at umpt, umpt3 is a directory and not the
// mount point it also is.
// =============================================================================

// `src`, a handle opened as `how` says, mounted at `at` with MREPL.
static int mount_by_name(struct Proc *p, struct Spoor *root, const char *src, int how, const char *at) {
    struct Spoor *h = stalk(p, root, src, cross_len(src), how, 0);
    struct Spoor *m = stalk(p, root, at, cross_len(at), STALK_MOUNT, 0);
    int rc = h && m ? mount(p->territory, h, m, MREPL) : -9;
    if (h) spoor_clunk(h);
    if (m) spoor_clunk(m);
    return rc;
}
static int unmount_by_name(struct Proc *p, struct Spoor *root, const char *at) {
    struct Spoor *m = stalk(p, root, at, cross_len(at), STALK_MOUNT, 0);
    int rc = m ? unmount(p->territory, m) : -9;
    if (m) spoor_clunk(m);
    return rc;
}

// um1 before `at`'s own files, and that union at umpt. NULL, or what failed.
static const char *union_elsewhere(struct Proc *p, struct Spoor *root, const char *at, int how) {
    struct Spoor *um1 = stalk(p, root, "um1", 3, STALK_WALK, 0);
    struct Spoor *pt  = stalk(p, root, at, cross_len(at), STALK_MOUNT, 0);
    int rc = um1 && pt ? mount(p->territory, um1, pt, MBEFORE) : -9;
    if (um1) spoor_clunk(um1);
    if (pt) spoor_clunk(pt);
    if (rc != 0) return "the union";
    return mount_by_name(p, root, at, how, "umpt") == 0 ? NULL : "the union, mounted elsewhere";
}

// All of it is found and listed there, from an opened and an unopened handle.
void test_stalk_union_elsewhere(void) {
    static const struct lands names[] = {
        { "umpt", 22 }, { "umpt/shared", 23 }, { "umpt/only1", 24 }, { "umpt/own", 35 },
        { "umpt/nosuch", -T_E_NOENT }, { "umpt/../umpt/own", 35 }, { "umpt3/own", 35 }, { "umpt3/only1", 24 },
    };
    static const struct lands from_it[] = { { ".", 22 }, { "own", 35 }, { "only1", 24 }, { "shared", 23 } };
    static const char *const want[3] = { "shared", "only1", "own" };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    bool listed = true, whole = true;
    for (int k = 0; k < 4 && !why; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k & 1 ? fix_root_nowa() : fix_root();
        why = !root || !p.territory ? "a root and a namespace"
            : union_elsewhere(&p, root, "umpt3", k & 2 ? STALK_OPEN : STALK_WALK);
        if (!why) why = LANDS_WRONG(&p, root, names);
        struct Spoor *q = why ? NULL : stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
        if (q) {
            why = LANDS_WRONG(&p, q, from_it);
            whole = whole && union_opened(q) == 2;
            u8  buf[256];
            s64 got = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
            for (int i = 0; i < 4 && !(k & 1); i++) {           // the other Dev lists nothing
                char nm[16];
                long len = got > 0 ? urd_entry(buf, (long)got, i, NULL, NULL, nm, sizeof(nm)) : 0;
                listed = listed && (i < 3 ? len > 0 && urd_name_eq(nm, want[i]) : len == 0);
            }
            spoor_clunk(q);
        } else if (!why) {
            why = "umpt opens";
        }
        territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_ASSERT(whole && listed, "it opens as a union of both, and lists um1's names and then umpt3's");
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// umpt when um1 has left it: umpt3 itself, alone, while umpt3 is still a union. Whatever stands
// on it stays there: a walk past it, `.`, a handle and what is looked up from that, a handle
// from it in turn, a mount of umpt somewhere, and a mount of such a handle.
void test_stalk_union_elsewhere_itself(void) {
    static const struct lands names[] = {
        { "umpt", 34 }, { "umpt/own", 35 }, { "umpt/shared", 36 }, { "umpt/only1", -T_E_NOENT },
        { "umpt/./only1", -T_E_NOENT }, { "umpt/./shared", 36 }, { "umpt/../umpt/only1", -T_E_NOENT },
        { "loop", 34 }, { "loop/own", 35 }, { "loop/only1", -T_E_NOENT }, { "loop/./only1", -T_E_NOENT },
        { "umpt2", 34 }, { "umpt2/shared", 36 }, { "umpt2/only1", -T_E_NOENT },
        // control: by its own name it is the union
        { "umpt3", 22 }, { "umpt3/only1", 24 }, { "umpt3/./only1", 24 }, { "umpt3/shared", 23 },
    };
    static const struct lands from_it[] = {
        { ".", 34 }, { "./shared", 36 }, { "own", 35 }, { "shared", 36 }, { "only1", -T_E_NOENT },
        { "..", 34 }, { "../only1", -T_E_NOENT },
    };
    static const struct lands from_the_union[] = { { ".", 22 }, { "only1", 24 }, { "shared", 23 } };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 2 && !why; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k ? fix_root_nowa() : fix_root();
        why = !root || !p.territory ? "a root and a namespace" : union_elsewhere(&p, root, "umpt3", STALK_WALK);
        // loop -> umpt -> umpt3 itself, the first step to umpt's own directory.
        struct Spoor *umpt = why ? NULL : stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
        struct Spoor *loop = why ? NULL : stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
        if (!why && (unmount_by_name(&p, root, "umpt") != 0 || !umpt || !loop ||
                     mount(p.territory, umpt, loop, 0) != 0 ||
                     mount_by_name(&p, root, "umpt", STALK_WALK, "umpt2") != 0)) why = "the mounts";
        if (umpt) spoor_clunk(umpt);
        if (loop) spoor_clunk(loop);
        if (!why) why = LANDS_WRONG(&p, root, names);
        for (int how = 0; how < 2 && !why; how++) {
            struct Spoor *h  = stalk(&p, root, "umpt", 4, how ? STALK_OPEN : STALK_WALK, 0);
            struct Spoor *h2 = h && !how ? stalk(&p, h, ".", 1, STALK_WALK, 0) : NULL;
            struct Spoor *u  = stalk(&p, root, "umpt3", 5, how ? STALK_OPEN : STALK_WALK, 0);
            if (!h || (!how && !h2) || !u) why = "the handles";
            // Nobody walks from an opened directory of this Dev, so that one only says it.
            if (!why && how && !(spoor_flag_get(h) & CITSELF)) why = "the opened handle is umpt3 itself";
            if (!why && !how) why = LANDS_WRONG(&p, h, from_it);
            if (!why && !how) why = LANDS_WRONG(&p, h2, from_it);
            if (!why) why = LANDS_WRONG(&p, u, from_the_union);
            if (h) spoor_clunk(h);
            if (h2) spoor_clunk(h2);
            if (u) spoor_clunk(u);
        }
        territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A directory below the copy, and back by `..`; one that is a mount point, which it stays; and
// the handle on a union that began with the copy, after that union has ended.
void test_stalk_union_elsewhere_and_back(void) {
    struct Proc p;
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    static const struct lands names[] = {
        { "umpt/deep/leaf", 4 }, { "umpt/deep/../b", 2 }, { "umpt/deep/../only1", -T_E_NOENT },
        { "umpt/deep/..", 1 }, { "umpt/deep/../deep/leaf", 4 },
        { "a/deep/../b", 2 }, { "a/deep/../only1", 24 },            // control: a is the union
    };
    static const struct lands from_it[] = { { "deep/../b", 2 }, { "deep/../only1", -T_E_NOENT } };
    static const struct lands live_union[] = { { "b", 2 }, { "only2", 27 }, { "only1", -T_E_NOENT } };
    static const struct lands ended[] = { { ".", 1 }, { "b", 2 }, { "only2", -T_E_NOENT }, { "only1", -T_E_NOENT } };
    const char *why = union_elsewhere(&p, root, "a", STALK_WALK);
    if (!why && unmount_by_name(&p, root, "umpt") != 0) why = "um1 leaves umpt";
    if (!why) why = LANDS_WRONG(&p, root, names);
    struct Spoor *h = why ? NULL : stalk(&p, root, "umpt", 4, STALK_WALK, 0);
    if (h) why = LANDS_WRONG(&p, h, from_it);
    static const struct lands below[] = { { "umpt/deep/only2", 27 }, { "umpt/deep", 25 }, { "umpt/./deep/only2", 27 } };
    static const struct lands below_it[] = { { "deep/only2", 27 }, { "deep", 25 }, { "deep/leaf", -T_E_NOENT } };
    if (!why && mount_by_name(&p, root, "um2", STALK_WALK, "a/deep") != 0) why = "um2 on a/deep";
    if (!why) why = LANDS_WRONG(&p, root, below);
    if (!why) why = LANDS_WRONG(&p, h, below_it);

    // [a itself, um2] at umpt, opened, and taken away again.
    struct Spoor *um2 = stalk(&p, root, "um2", 3, STALK_WALK, 0), *pt = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    if (!why && (!h || !um2 || !pt || mount(p.territory, um2, pt, MAFTER) != 0)) why = "um2 behind it";
    struct Spoor *u = why ? NULL : stalk(&p, root, "umpt", 4, STALK_OPEN, 0);
    if (!why && (!u || union_opened(u) != 2)) why = "a union of the two";
    if (!why) why = LANDS_WRONG(&p, u, live_union);
    if (!why && (unmount(p.territory, pt) != 0 || unmount(p.territory, pt) != 0)) why = "both leave";
    if (!why) why = LANDS_WRONG(&p, u, ended);
    if (!why && mount(p.territory, u, pt, MREPL) != 0) why = "the handle, mounted again";
    static const struct lands again[] = { { "umpt/b", 2 }, { "umpt/only1", -T_E_NOENT }, { "a/only1", 24 } };
    if (!why) why = LANDS_WRONG(&p, root, again);

    if (u) spoor_clunk(u);
    if (h) spoor_clunk(h);
    if (um2) spoor_clunk(um2);
    if (pt) spoor_clunk(pt);
    territory_unref(p.territory);
    spoor_unref(root);
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A create at the mounted union goes to its first member, when the mount says that it takes
// creates, and not to the member that takes those of the union it came from.
void test_stalk_union_elsewhere_create(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");
    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1", 3, STALK_WALK, 0), *own = stalk(p, root, "umpt3", 5, STALK_WALK, 0);
    struct Spoor *pt3 = stalk(p, root, "umpt3", 5, STALK_MOUNT, 0), *pt = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && own && pt3 && pt, "resolve");
    // [um1, umpt3 itself, taking creates]
    int made = mount(p->territory, own, pt3, MREPL | MCREATE) | mount(p->territory, um1, pt3, MBEFORE);
    struct Spoor *h = stalk(p, root, "umpt3", 5, STALK_WALK, 0);
    u64 landed[3];
    s64 fd[3];
    static const char *const at[3] = { "/umpt3/new", "/umpt/new", "/umpt/new" };
    for (int i = 0; i < 3; i++) {
        if (i > 0) made |= h ? mount(p->territory, h, pt, i == 1 ? MREPL : MREPL | MCREATE) : -9;
        fixmade_reset();
        fd[i]     = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, at[i], cross_len(at[i]), 1, 0644);
        landed[i] = g_fix_create_last_parent;
    }
    if (h) spoor_clunk(h);
    spoor_clunk(um1); spoor_clunk(own); spoor_clunk(pt3); spoor_clunk(pt);
    ocp_teardown(p);
    TEST_EXPECT_EQ(made, 0, "the mounts");
    TEST_ASSERT(fd[0] >= 0 && landed[0] == 34, "control: at umpt3, in umpt3 (34)");
    TEST_ASSERT(fd[1] == -(s64)T_E_ACCES && landed[1] == (u64)-1, "without MCREATE there is no place for it");
    TEST_ASSERT(fd[2] >= 0 && landed[2] == 22, "with it the first member has it, um1 (22)");
}

// Which member holds the file says whether it is a Linux one: the mark is that member's mount's.
// Of a union copied by a mount that carries the mark, every member has it.
void test_stalk_union_marks(void) {
    static const struct { const char *path; u64 at; bool is[3]; } leg[] = {
        // the mark on um2 alone, on um1 alone, on neither
        { "umpt/only1", 24, { false, true, false } }, { "umpt/only2", 27, { true, false, false } },
        { "umpt/shared", 23, { false, true, false } },
        // the same union copied to umpt2, marked in that call
        { "umpt2/only1", 24, { true, true, true } },  { "umpt2/only2", 27, { true, true, true } },
        // and to umpt3 without: each keeps its own
        { "umpt3/only1", 24, { false, true, false } }, { "umpt3/only2", 27, { true, false, false } },
        // [uL, uR], marked as they are. A link, or a directory that `..` left, says nothing of what
        // the path leads to: `ln` is uR's and leads to `secret`, which uL has too.
        { "supt/sub", 51, { true, false, false } },       { "supt/lnsub", 51, { true, false, false } },
        { "supt/ln", 58, { false, true, false } },        { "supt/sub/../secret", 58, { false, true, false } },
        { "supt/sub/../ln", 58, { false, true, false } }, { "supt/sub/../sub", 51, { true, false, false } },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 3 && !why; k++) {
        struct Proc p;
        struct Spoor *root = cross_setup(&p);
        struct Spoor *um1 = root ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2 = root ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *pt = root ? stalk(&p, root, "umpt", 4, STALK_MOUNT, 0) : NULL;
        struct Spoor *pt2 = root ? stalk(&p, root, "umpt2", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *pt3 = root ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *ul  = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0) : NULL;
        struct Spoor *ur  = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0) : NULL;
        struct Spoor *su  = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
        bool made = um1 && um2 && pt && pt2 && pt3 && ul && ur && su &&
                    mount(p.territory, um1, pt, MREPL | (k == 1 ? MPHENO_LINUX : 0)) == 0 &&
                    mount(p.territory, um2, pt, MAFTER | (k == 0 ? MPHENO_LINUX : 0)) == 0 &&
                    mount(p.territory, ul, su, MREPL | (k == 1 ? MPHENO_LINUX : 0)) == 0 &&
                    mount(p.territory, ur, su, MAFTER | (k == 0 ? MPHENO_LINUX : 0)) == 0;
        struct Spoor *u = made ? stalk(&p, root, "umpt", 4, STALK_WALK, 0) : NULL;
        if (!u || mount(p.territory, u, pt2, MREPL | MPHENO_LINUX) != 0 ||
            mount(p.territory, u, pt3, MREPL) != 0) why = "the unions";
        for (u32 i = 0; i < sizeof(leg) / sizeof(leg[0]) && !why; i++) {
            bool is = false;
            int  e = 0;
            struct Spoor *q = stalk_exec(&p, root, leg[i].path, cross_len(leg[i].path), STALK_OPEN, 0, &e, &is);
            if (!q || (u64)q->qid.path != leg[i].at || is != leg[i].is[k]) why = leg[i].path;
            if (q) spoor_clunk(q);
        }
        struct Spoor *all[] = { u, um1, um2, pt, pt2, pt3, ul, ur, su };
        for (int i = 0; i < 9; i++) if (all[i]) spoor_clunk(all[i]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// The mark of a mount that a path has left by `..` says nothing of what it leads to. What the path
// began with stays, and so does the mark of a mount that it is still in.
void test_stalk_pheno_after_dotdot(void) {
    static const struct { const char *path; u64 at; bool is; } leg[] = {
        { "loop/b", 2, true },                  { "loop/deep/../b", 2, true },
        { "loop/deep/../../xfile", 9, false },  { "loop/deep/only1/../../../xfile", 0, false },
        { "loop/../xfile", 9, false },          { "loop/deep/../../loop/b", 2, true },
        { "loop/deep/only1", 24, true },        { "a/deep/only1", 24, false },
        { "a/deep/../b", 2, false },            { "loop/deep/../../a/deep/only1", 24, false },
        { "umpt3/b", 2, true },                 { "umpt3/own", 35, false },
        { "umpt3/deep/../own", 35, false },     { "umpt3/deep/../b", 2, true },
        { "umpt3/deep/../../xfile", 9, false }, { "xfile", 9, false },
        // the root again at umpt, without the mark: a marked mount inside an unmarked one
        { "umpt/xfile", 9, false },             { "umpt/loop/deep/../b", 2, true },
        { "umpt/loop/deep/../../xfile", 9, false },
    };
    static const struct { const char *path; u64 at; bool is; } inside[] = {
        { "b", 2, true }, { "deep/../b", 2, true }, { "../b", 2, true }, { "deep/../../b", 2, true },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 2 && !why; k++) {
        struct Proc p;
        struct Spoor *root = cross_setup(&p);
        struct Spoor *a = root ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
        struct Spoor *deep = root ? stalk(&p, root, "a/deep", 6, STALK_MOUNT, 0) : NULL;
        struct Spoor *um1 = root ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *loop = root ? stalk(&p, root, "loop", 4, STALK_MOUNT, 0) : NULL;
        struct Spoor *pt = root ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *in = root ? stalk(&p, root, "umpt", 4, STALK_MOUNT, 0) : NULL;
        if (!a || !deep || !um1 || !loop || !pt || !in || mount(p.territory, a, loop, MREPL | MPHENO_LINUX) != 0 ||
            mount(p.territory, root, in, MREPL) != 0 ||
            mount(p.territory, um1, deep, MREPL) != 0 || mount(p.territory, a, pt, MBEFORE | MPHENO_LINUX) != 0)
            why = "the mounts";
        // k: the whole name space is a Linux one, so every path begins with the mark.
        if (!why && k) territory_declare_linux(p.territory);
        for (u32 i = 0; i < sizeof(leg) / sizeof(leg[0]) && !why; i++) {
            bool is = false;
            int e = 0;
            struct Spoor *q = stalk_exec(&p, root, leg[i].path, cross_len(leg[i].path), STALK_OPEN, 0, &e, &is);
            if (leg[i].at == 0 ? (q || e != T_E_NOTDIR)
                               : (!q || (u64)q->qid.path != leg[i].at || is != (leg[i].is || k))) why = leg[i].path;
            if (q) spoor_clunk(q);
        }
        for (u32 i = 0; i < sizeof(inside) / sizeof(inside[0]) && !why; i++) {
            bool is = false;
            int e = 0;
            struct Spoor *q = stalk_exec(&p, loop, inside[i].path, cross_len(inside[i].path), STALK_OPEN, 0, &e, &is);
            if (!q || (u64)q->qid.path != inside[i].at || is != inside[i].is) why = "from the marked directory";
            if (q) spoor_clunk(q);
        }
        struct Spoor *all[] = { a, deep, um1, loop, pt, in };
        for (int i = 0; i < 6; i++) if (all[i]) spoor_clunk(all[i]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A directory that is held already when others are joined to it: whoever starts from it, as from a
// working directory or a root, has the whole union, at every step that leaves it and after `..`.
// So has one who starts from a handle on the union itself.
void test_stalk_union_on_the_base(void) {
    static const struct lands joined[] = {      // [um1, umpt3 itself, um2]
        { "only1", 24 }, { "own", 35 }, { "only2", 27 }, { "shared", 23 }, { "nosuch", -T_E_NOENT },
        { "./only2", 27 }, { "../only2", 27 }, { "/", 22 }, { ".", 22 }, { "..", 22 },
        { "only1/..", -T_E_NOTDIR }, { "deep/../only2", 27 }, { "deep/../own", 35 }, { "deep/leaf", 4 },
        { "deep/../../only2", 27 }, { "deep/../deep/../own", 35 },
    };
    static const struct lands alone[] = {       // when they have gone
        { "own", 35 }, { "shared", 36 }, { "only1", -T_E_NOENT }, { "only2", -T_E_NOENT }, { ".", 34 },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 4 && !why; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k & 1 ? fix_root_nowa() : fix_root();
        bool ok = root && p.territory;
        struct Spoor *base = ok ? stalk(&p, root, "umpt3", 5, k & 2 ? STALK_WALK : STALK_MOUNT, 0) : NULL;
        struct Spoor *um1 = ok ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2 = ok ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *a = ok ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
        if (!base || !um1 || !um2 || !a) why = "the directories";
        if (!why) why = LANDS_WRONG(&p, base, alone);
        // `a` lends the directory `deep`, behind all the others.
        if (!why && (mount(p.territory, um1, base, MBEFORE) != 0 || mount(p.territory, um2, base, MAFTER) != 0 ||
                     mount(p.territory, a, base, MAFTER) != 0)) why = "the mounts";
        if (!why) why = LANDS_WRONG(&p, base, joined);
        struct Spoor *on = why ? NULL : stalk(&p, root, "umpt3", 5, STALK_WALK, 0);
        if (!why && !on) why = "a handle on the union";
        if (!why) why = LANDS_WRONG(&p, on, joined);
        // The directory itself is what a mount names, and what an open of it opens is all of them.
        struct Spoor *m = why ? NULL : stalk(&p, base, "deep/..", 7, STALK_MOUNT, 0);
        struct Spoor *q = why ? NULL : stalk(&p, base, ".", 1, STALK_OPEN, 0);
        if (!why && (!m || (u64)m->qid.path != 34)) why = "a mount at `deep/..` is one at umpt3";
        if (!why && (!q || union_opened(q) != 4)) why = "`.` opens as a union of four";
        // None of them takes creates.
        int e = 0;
        struct Spoor *c = why ? NULL : stalk_err(&p, base, ".", 1, STALK_CREATE, 0, &e);
        if (!why && (c || e != T_E_ACCES)) why = "a create has no place there";
        if (!why) while (unmount(p.territory, base) == 0) { }
        if (!why) why = LANDS_WRONG(&p, base, alone);
        struct Spoor *all[] = { c, q, m, on, a, um1, um2, base };
        for (int i = 0; i < 8; i++) if (all[i]) spoor_clunk(all[i]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// The same of a directory that was opened before the others were joined to it. Its server lets nobody
// walk from an opened file, so it answers for none of its names itself, and it is not asked: the
// members are. Nor is it when it cannot be copied. A path that ends on it is the one that needs it.
void test_stalk_union_on_an_opened_base(void) {
    static const struct lands joined[] = {      // [um1, umpt3 itself, um2, a]
        { "only1", 24 }, { "own", 35 }, { "only2", 27 }, { "shared", 23 }, { "nosuch", -T_E_NOENT },
        { "./only2", 27 }, { "../only2", 27 }, { "deep/../only2", 27 }, { "deep/../own", 35 }, { "deep/leaf", 4 },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 4 && !why; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k & 1 ? fix_root_nowa() : fix_root();
        bool ok = root && p.territory;
        const bool opened = !(k & 2);
        struct Spoor *base = ok ? stalk(&p, root, "umpt3", 5, opened ? STALK_OPEN : STALK_WALK, 0) : NULL;
        struct Spoor *pt  = ok ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *um1 = ok ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2 = ok ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *a = ok ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
        if (!base || !pt || !um1 || !um2 || !a) why = "the directories";
        int e = 0;
        struct Spoor *q = why || !opened ? NULL : stalk_err(&p, base, "own", 3, STALK_WALK, 0, &e);
        if (!why && opened && q) why = "control: nobody walks from the opened one";
        if (q) spoor_clunk(q);
        if (!why && (mount(p.territory, um1, pt, MBEFORE) != 0 || mount(p.territory, um2, pt, MAFTER) != 0 ||
                     mount(p.territory, a, pt, MAFTER) != 0)) why = "the mounts";
        if (!opened) { g_fix_walk0_fail_qid = 34; g_fix_walk0_fail_rc = -T_E_NFILE; g_fix_walk0_fail_skip = 0; }
        if (!why) why = LANDS_WRONG(&p, base, joined);
        q = why ? NULL : stalk_err(&p, base, ".", 1, STALK_WALK, 0, &e);
        if (!why && (q || e != (opened ? T_E_IO : T_E_NFILE))) why = "`.` is the directory, and it cannot be had";
        if (q) spoor_clunk(q);
        g_fix_walk0_fail_qid = 0; g_fix_walk0_fail_rc = 0;
        struct Spoor *all[] = { a, um1, um2, pt, base };
        for (int i = 0; i < 5; i++) if (all[i]) spoor_clunk(all[i]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// One directory has one set of names, however the walk came to stand on it. `a` is mounted at umpt, and
// um1 joined to it behind its own names: what umpt shows is `a` itself and no union, at the first step,
// after `..`, and to whoever held umpt before. And a handle on [um1, umpt3 itself] is on both of them,
// also when something is mounted on um1 later: the first member is that, and the others stay.
void test_stalk_union_seen_one_way(void) {
    static const struct lands from_root[] = {
        { "umpt/b", 2 }, { "umpt/only1", -T_E_NOENT }, { "umpt/deep/../only1", -T_E_NOENT }, { "umpt/deep/../b", 2 },
        { "umpt/", 1 }, { "a/b", 2 }, { "a/only1", 24 }, { "a/deep/../only1", 24 },
        { "umpt3/shared", 23 }, { "umpt3/own", 35 },
    };
    static const struct lands from_umpt[] = {
        { "b", 2 }, { "only1", -T_E_NOENT }, { "deep/../only1", -T_E_NOENT }, { "deep/../b", 2 }, { ".", 1 },
    };
    static const struct lands changed[] = {     // um2 on um1: from the handle, and by the path
        { "only2", 27 }, { "shared", 26 }, { "own", 35 }, { "only1", -T_E_NOENT }, { "/", 25 }, { "../own", 35 },
    };
    static const struct lands gone[] = {        // the union has gone, and um1 has two of its own: um2, srv
        { "only2", 27 }, { "xfile", 38 }, { "d/../only2", 27 }, { "own", -T_E_NOENT }, { "only1", -T_E_NOENT }, { ".", 25 },
    };
    static const struct lands changed_root[] = {
        { "umpt3/only2", 27 }, { "umpt3/shared", 26 }, { "umpt3/own", 35 }, { "umpt3/only1", -T_E_NOENT }, { "umpt3", 25 },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int k = 0; k < 4 && !why; k++) {
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = k & 1 ? fix_root_nowa() : fix_root();
        bool ok = root && p.territory;
        struct Spoor *a    = ok ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
        struct Spoor *um1  = ok ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2  = ok ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *umpt = ok ? stalk(&p, root, "umpt", 4, STALK_MOUNT, 0) : NULL;
        struct Spoor *pt3  = ok ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *srv  = ok ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
        if (!a || !um1 || !um2 || !umpt || !pt3 || !srv) why = "the directories";
        if (!why && (mount(p.territory, a, umpt, MREPL) != 0 || mount(p.territory, um1, a, MAFTER) != 0 ||
                     mount(p.territory, um1, pt3, MBEFORE) != 0)) why = "the mounts";
        if (!why) why = LANDS_WRONG(&p, root, from_root);
        if (!why) why = LANDS_WRONG(&p, umpt, from_umpt);
        // Which way it was come by does not matter to a mount either: what umpt shows is no place for one.
        struct Spoor *in = why ? NULL : stalk(&p, root, "umpt", 4, STALK_WALK, 0);
        if (!why && (!in || in->union_snap || mount(p.territory, um2, in, MREPL) != -5)) why = "a mount on what umpt shows";
        struct Spoor *h = why ? NULL : stalk(&p, root, "umpt3", 5, k & 2 ? STALK_OPEN : STALK_WALK, 0);
        if (!why && (!h || mount(p.territory, um2, um1, MREPL) != 0)) why = "um2 on um1";
        if (!why) why = LANDS_WRONG(&p, root, changed_root);
        if (!why) why = LANDS_WRONG(&p, h, changed);
        if (!why && mount(p.territory, srv, um1, MAFTER) != 0) why = "srv on um1 as well";
        if (!why) while (unmount(p.territory, pt3) == 0) { }
        if (!why) why = LANDS_WRONG(&p, h, gone);
        struct Spoor *all[] = { h, in, a, um1, um2, umpt, pt3, srv };
        for (int i = 0; i < 8; i++) if (all[i]) spoor_clunk(all[i]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A peer thread takes the union apart while a path from it is on its way: after the base was looked at
// and before the step, or before the end is crossed. The path goes on in what is there now: the member
// that is left, or what the base is with nothing on it. It never comes out in the directory under a mount.
static struct { struct Territory *t; struct Spoor *pt; int n; } g_apart;
static void union_apart(void) {
    for (int i = 0; i < g_apart.n; i++) (void)unmount(g_apart.t, g_apart.pt);
}
void test_stalk_union_taken_apart(void) {
    static const struct { const char *path; bool handle, at_end; int n; s64 at; } leg[] = {
        // [um1, um2] at umpt3, whose own directory is no member; `a` on um1 when a handle starts
        { "./own", false, false, 1, -T_E_NOENT }, { "./shared", false, false, 1, 26 },
        { "./only2", false, false, 1, 27 },       { "./own", false, false, 2, 35 },
        { ".", false, true, 1, 25 },              { ".", false, true, 2, 34 },
        { "./only2", true, false, 1, 27 },        { "./b", true, false, 2, 2 },
        { "./only1", true, false, 2, -T_E_NOENT }, { "./own", true, false, 2, -T_E_NOENT },
        { "./deep/../../b", true, false, 2, 2 },   { "./deep/../../only1", true, false, 2, -T_E_NOENT },
        { ".", true, true, 1, 25 },               { ".", true, true, 2, 1 },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (u32 i = 0; i < 2 * sizeof(leg) / sizeof(leg[0]) && !why; i++) {
        const u32 l = i / 2;
        struct Proc p;
        mkproc_system(&p);
        p.territory = territory_alloc();
        struct Spoor *root = i & 1 ? fix_root_nowa() : fix_root();
        bool ok = root && p.territory;
        struct Spoor *a   = ok ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
        struct Spoor *um1 = ok ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2 = ok ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *pt  = ok ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        if (!a || !um1 || !um2 || !pt || mount(p.territory, um1, pt, MREPL) != 0 ||
            mount(p.territory, um2, pt, MAFTER) != 0) why = "the union";
        struct Spoor *h = why ? NULL : stalk(&p, root, "umpt3", 5, STALK_WALK, 0);
        if (!why && (!h || mount(p.territory, a, um1, MREPL) != 0)) why = "a handle on it";
        g_apart.t = p.territory; g_apart.pt = pt; g_apart.n = leg[l].n;
        if (leg[l].at_end) g_fix_walk0_hook = union_apart;
        else               g_fix_stat_hook  = union_apart;
        int e = 0;
        struct Spoor *q = why ? NULL : stalk_err(&p, leg[l].handle ? h : pt, leg[l].path, cross_len(leg[l].path),
                                                 STALK_WALK, 0, &e);
        if (!why && (g_fix_walk0_hook || g_fix_stat_hook)) why = "the hook never ran";
        g_fix_walk0_hook = NULL; g_fix_stat_hook = NULL;
        if (!why && (q ? (s64)q->qid.path : -(s64)e) != leg[l].at) why = leg[l].path;
        struct Spoor *all[] = { q, h, a, um1, um2, pt };
        for (int j = 0; j < 6; j++) if (all[j]) spoor_clunk(all[j]);
        if (p.territory) territory_unref(p.territory);
        if (root) spoor_unref(root);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A peer thread changes what is mounted at umpt3 while a path goes through it: after the first look at the
// table, after the second, and so on to the last. What the path comes to is what it came to before the
// change or what it comes to after it, and never a third thing: not "no such file" for a name that is
// there both times, and no handle on a union that is none any more.
// Or the root, or the working directory (`dot`).
static struct { struct Territory *t; struct Spoor *pt, *on, *root; int off, at, seen; u32 how; bool pivots; const char *dot; } g_peer;
static void peer_acts(void) {
    for (int i = 0; i < g_peer.off; i++) (void)unmount(g_peer.t, g_peer.pt);
    if (g_peer.on) (void)mount(g_peer.t, g_peer.on, g_peer.pt, g_peer.how);
    if (g_peer.root && g_peer.pivots) (void)territory_pivot_root(g_peer.t, g_peer.root);
    else if (g_peer.root)             (void)territory_chroot(g_peer.t, g_peer.root);
    if (g_peer.dot) (void)territory_setdot(g_peer.t, g_peer.dot);
}
static void peer_looks(struct Territory *t) {
    (void)t;
    if (g_peer.seen++ == g_peer.at) peer_acts();
}
#define ON_UNION   0x1000       // a handle on a union
#define OTHER_LIST 0x2000       // whose listing begins in another member than it stands in
#define LANDED     100          // for an amode: what a chdir asks (stalk_landed)
static s64 comes_to(struct Proc *p, struct Spoor *base, const char *path, int amode) {
    int e = 0;
    char name[32];
    u32 n = 0;
    struct Spoor *q = amode == LANDED ? stalk_landed(p, base, path, cross_len(path), &e, name, sizeof(name), &n)
                                      : stalk_err(p, base, path, cross_len(path), amode, 0, &e);
    if (!q) return -(s64)e;
    s64 at = (s64)q->qid.path;
    if (q->union_snap) at |= ON_UNION;
    if (q->union_snap && q->union_snap->list && q->union_snap->list->n &&
        q->union_snap->list->m[0].opened->qid.path != q->qid.path) at |= OTHER_LIST;
    spoor_clunk(q);
    return at;
}
void test_stalk_union_changes_on_the_way(void) {
    enum { UM1, UM2, A, UMA, UMB, UR, SRV, NSRC, NONE = NSRC };
    static const char *const src_name[NSRC] = { "um1", "um2", "a", "uma", "umb", "uR", "srv" };
    enum { ROOT, POINT, HANDLE };       // HANDLE: on [first, second], and the first has been unmounted since
    // `amid`: what a path of several steps can come to besides, when the change is in its middle.
    static const struct { int from; const char *path; int amode, first, second, off, on; s64 was, is, amid; } leg[] = {
        { ROOT,   "umpt3/only1",  STALK_WALK,   UM1, NONE, 0, UM2,  24, 24, 0 },
        { POINT,  "only1",        STALK_WALK,   UM1, NONE, 0, UM2,  24, 24, 0 },
        { ROOT,   "umpt3/shared", STALK_WALK,   UM1, UM2,  2, NONE, 23, 36, 0 },
        { POINT,  "shared",       STALK_WALK,   UM1, UM2,  2, NONE, 23, 36, 0 },
        { HANDLE, "shared",       STALK_WALK,   UM1, UM2,  1, NONE, 26, 23, 0 },
        { HANDLE, ".",            STALK_OPEN,   UM1, UM2,  1, NONE, 25, 22, 0 },
        { ROOT,   "umpt3/tgt",    STALK_WALK,   UMB, UMA,  1, NONE, 32, -T_E_ACCES, 0 },
        { ROOT,   "umpt3",        STALK_WALK,   UM1, UM2,  1, NONE, 22 | ON_UNION, 25, 0 },
        { ROOT,   "umpt3",        STALK_OPEN,   UM1, UM2,  1, NONE, 22 | ON_UNION, 25, 0 },
        { ROOT,   "umpt3",        STALK_OPEN,   UM1, NONE, 0, UM2,  22, 25 | ON_UNION, 0 },
        { ROOT,   "umpt3",        STALK_OPEN,   UM1, UM2,  0, A,    22 | ON_UNION, 1 | ON_UNION, 0 },
        { ROOT,   "umpt3",        STALK_CREATE, UM1, UM2,  2, NONE, 25, 34, 0 },
        // A new first member that takes no create, where one took it or the directory itself did.
        { ROOT,   "umpt3",        STALK_CREATE, UM1, NONE, 0, UM2,  22, -T_E_ACCES, 0 },
        { ROOT,   "umpt3",        STALK_CREATE, NONE, NONE, 0, UM2, 34, -T_E_ACCES, 0 },
        // A served link is read in the tree of the member it was found in, or of the one that is there now.
        { ROOT,   "umpt3/ln",      STALK_WALK,  UR, SRV,   1, NONE, 49, 38, 0 },
        { ROOT,   "umpt3/sub/ln2", STALK_WALK,  UR, SRV,   1, NONE, 49, 38, 0 },
        { POINT,  "sub/ln2",       STALK_WALK,  UR, SRV,   1, NONE, 49, 38, 0 },
        // `d` is srv's alone. After the `..` one member is left, and its tree begins at `sub`.
        { POINT,  "d/../sub/ln2",  STALK_WALK,  SRV, UR,   1, NONE, 38, -T_E_NOENT, 49 },
        // The name is walked twice, and each walk may meet another table.
        { ROOT,   "umpt3/shared",  LANDED,      UM1, UM2,  1, NONE, 23, 26, 0 },
        { ROOT,   "umpt3/shared",  LANDED,      UM1, NONE, 0, UM2,  23, 26, 0 },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (u32 i = 0; i < 2 * sizeof(leg) / sizeof(leg[0]) && !why; i++) {
        const u32 l = i / 2;
        bool amid = leg[l].amid == 0;
        // at == -1: no peer, and then the change by itself: the two answers there are.
        for (int at = -1; !why; at++) {
            struct Proc p;
            mkproc_system(&p);
            p.territory = territory_alloc();
            struct Spoor *root = i & 1 ? fix_root_nowa() : fix_root();
            struct Spoor *s[NSRC + 1] = { NULL }, *h = NULL;
            struct Spoor *pt = root && p.territory ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
            for (int k = 0; pt && k < NSRC; k++)
                if (!(s[k] = stalk(&p, root, src_name[k], cross_len(src_name[k]), STALK_WALK, 0))) why = "a source";
            if (!pt || why || (s[leg[l].first] && mount(p.territory, s[leg[l].first], pt, MREPL) != 0) ||
                (s[leg[l].second] && mount(p.territory, s[leg[l].second], pt, MAFTER | MCREATE) != 0)) why = "the mounts";
            if (!why && leg[l].from == HANDLE &&
                (!(h = stalk(&p, root, "umpt3", 5, STALK_WALK, 0)) || unmount(p.territory, pt) != 0)) why = "the handle";
            struct Spoor *base = leg[l].from == ROOT ? root : leg[l].from == POINT ? pt : h;
            g_peer.t = p.territory; g_peer.pt = pt; g_peer.on = s[leg[l].on]; g_peer.off = leg[l].off; g_peer.at = at; g_peer.seen = 0; g_peer.how = MBEFORE;
            bool acted = true;
            g_fix_remote_on = true;
            if (!why && at < 0) {
                if (comes_to(&p, base, leg[l].path, leg[l].amode) != leg[l].was) why = "before the change";
                peer_acts();
                if (!why && comes_to(&p, base, leg[l].path, leg[l].amode) != leg[l].is) why = "after the change";
            } else if (!why) {
                mount_look_hook_for_test(p.territory, peer_looks);
                s64 got = comes_to(&p, base, leg[l].path, leg[l].amode);
                mount_look_hook_for_test(NULL, NULL);
                acted = g_peer.seen > at;
                if (leg[l].amid && got == leg[l].amid) amid = true;
                else if (got != leg[l].was && got != leg[l].is) {
                    uart_puts("    leg "); uart_putdec(l); uart_puts(" look "); uart_putdec((u64)at);
                    uart_puts(": "); uart_puthex64((u64)got); uart_puts("\n");
                    why = leg[l].path;
                }
                if (at == 0 && !acted) why = "the peer never came";
                if (at > 40) why = "looks without an end";
                if (!acted && !amid && !why) why = "the answer of the middle";
            }
            g_fix_remote_on = false;
            for (int k = 0; k < NSRC; k++) if (s[k]) spoor_clunk(s[k]);
            if (h) spoor_clunk(h);
            if (pt) spoor_clunk(pt);
            if (p.territory) territory_unref(p.territory);
            if (root) spoor_unref(root);
            if (!acted) break;
        }
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// The union goes after an open has listed its members and before the end is crossed. The handle is then its
// first member, which has a union of its own, and that is listed as well: what the first list was
// counted for goes back. Not for SYSTEM, whose calls are not counted.
static void union_apart_later(void) { g_fix_walk0_hook = union_apart; }
void test_stalk_union_listed_for_nothing(void) {
    struct Proc p;
    mkproc_system(&p);
    p.territory = territory_alloc();
    struct Spoor *root = fix_root();
    bool ok = root && p.territory;
    struct Spoor *a   = ok ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
    struct Spoor *um1 = ok ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
    struct Spoor *um2 = ok ? stalk(&p, root, "um2", 3, STALK_WALK, 0) : NULL;
    struct Spoor *pt  = ok ? stalk(&p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
    ok = a && um1 && um2 && pt && mount(p.territory, um1, pt, MREPL) == 0 && mount(p.territory, um2, pt, MAFTER) == 0;
    struct Spoor *h = ok ? stalk(&p, root, "umpt3", 5, STALK_WALK, 0) : NULL;
    ok = h && mount(p.territory, a, um1, MREPL) == 0 && mount(p.territory, um2, um1, MAFTER) == 0;
    p.principal_id = 1000;
    p.page_budget  = 64;
    g_apart.t = p.territory; g_apart.pt = pt; g_apart.n = 2;
    s64 at[2] = { 0 };
    u32 left[2] = { 1, 1 };
    bool ran = true;
    for (int i = 0; i < 2 && ok; i++) {
        int e = 0;
        if (i == 1) g_fix_walk0_hook = union_apart_later;
        struct Spoor *q = stalk_err(&p, h, ".", 1, STALK_OPEN, 0, &e);
        if (i == 1) { ran = !g_fix_walk0_hook; g_fix_walk0_hook = NULL; }
        at[i] = q ? (s64)q->qid.path : -(s64)e;
        left[i] = p.call_pages;
        if (q) spoor_clunk(q);
    }
    struct Spoor *all[] = { h, a, um1, um2, pt };
    for (int i = 0; i < 5; i++) if (all[i]) spoor_clunk(all[i]);
    if (p.territory) territory_unref(p.territory);
    if (root) spoor_unref(root);
    TEST_ASSERT(ok, "the two unions");
    TEST_EXPECT_EQ(at[0], (s64)1, "control: the first member of the first union, with `a` on it");
    TEST_ASSERT(ran, "the peer came");
    TEST_EXPECT_EQ(at[1], (s64)1, "and what is on it once the union has gone");
    TEST_EXPECT_EQ(left[0], 0u, "control: an open gives its count back");
    TEST_EXPECT_EQ(left[1], 0u, "and so does one that listed twice");
}

// =============================================================================
// #66 -- namespace-name accumulation through the real resolver.
//
// The fixture root is a qid Dev (not devramfs/dev9p), so it carries no seeded
// Path; these tests seed `root->path = "/"` manually (mimicking the attach
// seed) and then assert the quarry's accumulated name.
// =============================================================================

void test_stalk_path_accumulate(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    root->path = path_make_root();
    TEST_ASSERT(root->path != NULL, "seed root /");

    u64 pa0 = path_total_allocated(), pf0 = path_total_freed();
    struct Spoor *q = stalk(&p, root, "a/deep/leaf", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/leaf");
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/a/deep/leaf"),
                "quarry path accumulated to /a/deep/leaf");
    spoor_clunk(q);
    // Every Path allocated during the resolve (one per hop) is freed: the trail
    // unwinds inside stalk; the quarry's path frees with q above. (root's "/"
    // was allocated before this window and frees at unref below.)
    TEST_EXPECT_EQ(path_total_allocated() - pa0, path_total_freed() - pf0,
                   "no Path leak across a multi-hop resolve");
    spoor_unref(root);
}

void test_stalk_path_dotdot(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    root->path = path_make_root();
    // 'deep' is walked then popped by '..'; the name must reflect the pop.
    struct Spoor *q = stalk(&p, root, "a/deep/../b", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/../b");
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/a/b"),
                ".. yields /a/b (deep popped from the name, not /a/deep/b)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_path_cross_transplant(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    root->path = path_make_root();

    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    // Resolving loop/b crosses the /loop mount: the crossed clone (a clone of
    // the 'a' subtree root, whose OWN name is /a) must take the MOUNT-POINT's
    // name /loop, NOT the source's /a -- so the child b reads /loop/b.
    struct Spoor *q = stalk(&p, root, "loop/b", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve loop/b (crossed)");
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/loop/b"),
                "crossed quarry takes the mount-point name: /loop/b");
    spoor_clunk(q);

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// #66 F2 (owed from the #66a audit): the STALK_OPEN open=connect adoption arm
// (stalk.c -- Dev.open RETURNS a different Spoor) must TRANSPLANT the walked
// namespace name onto the adopted replacement. With fix_open_replace_nopath
// (the faithful devsrv mint: the replacement carries NO name of its own), the
// only way q->path == "/a/b" is the spoor_path_transplant the F2 fix added; the
// pre-fix code (adopt without transplant) would leave q->path == NULL.
void test_stalk_path_adopt_transplant(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root_replace_nopath();
    TEST_ASSERT(root != NULL, "fix_root_replace_nopath");
    root->path = path_make_root();
    TEST_ASSERT(root->path != NULL, "seed root /");

    struct Spoor *q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve+open a/b (adoption arm)");
    TEST_EXPECT_EQ((u64)q->qid.vers, (u64)0xBEEFu,
                   "open returned the nameless replacement (opened != quarry)");
    TEST_ASSERT(q->path != NULL && fix_streq(q->path->s, "/a/b"),
                "adopted Spoor takes the WALKED name /a/b (F2 transplant; "
                "pre-fix this was NULL)");
    spoor_clunk(q);
    spoor_unref(root);
}

// #36: content-addressed names must pass the per-component bound. The Go build
// cache names every entry <64-hex>-a / <64-hex>-d (66 chars); the pre-#36 cap
// of 64 EINVAL'd every such open/create at stalk's component check, so the
// on-device GOCACHE could neither read the host-baked entries nor persist its
// own -- a TOTAL cache miss that cmd/go absorbs silently (every cache error is
// a best-effort miss). Pin: a 66-char and a 255-char component PASS the bound
// (reach the Dev and report a clean walk-miss, T_E_NOENT -- proving the
// component validator no longer rejects them); a 256-char component still
// fails CLOSED with T_E_INVAL (the bound itself stays enforced).
void test_stalk_long_component_bound(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    char name[258];
    int e;

    // 66 chars -- the exact Go-cache entry shape.
    for (int i = 0; i < 66; i++) name[i] = 'x';
    e = -12345;
    struct Spoor *q66 = stalk_err(&p, root, name, 66, STALK_OPEN, 0, &e);
    TEST_ASSERT(q66 == NULL, "66-char unknown name -> walk-miss");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT,
                   "66-char component PASSES the bound (miss, not EINVAL)");

    // 255 chars -- the new bound, inclusive.
    for (int i = 0; i < 255; i++) name[i] = 'y';
    e = -12345;
    struct Spoor *q255 = stalk_err(&p, root, name, 255, STALK_OPEN, 0, &e);
    TEST_ASSERT(q255 == NULL, "255-char unknown name -> walk-miss");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT,
                   "255-char component PASSES the bound (miss, not EINVAL)");

    // 256 chars -- over the bound; fail-closed rejection, never truncation.
    for (int i = 0; i < 256; i++) name[i] = 'z';
    e = -12345;
    struct Spoor *q256 = stalk_err(&p, root, name, 256, STALK_OPEN, 0, &e);
    TEST_ASSERT(q256 == NULL, "256-char name -> NULL");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_INVAL,
                   "over-bound component rejected with T_E_INVAL");

    spoor_unref(root);
}

// =============================================================================
// POUNCE (docs/POUNCE-DESIGN.md §5/§6) -- the batched fast path. The whole
// battery above already runs THROUGH the pounce (stalkfix has walk_attrs);
// these tests pin the properties the batching itself introduces: engagement
// (non-vacuity), the fail-ordering invariant, the mount-mid-run split, the
// A/B parity vs the per-component loop, and the stalk_stat walk-query.
// =============================================================================

void test_stalk_pounce_engaged(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // A 3-component path resolves in ONE walk_attrs batch and ZERO
    // per-component walks (fix_walk counts only real steps; the quarry is
    // popped, not clone-walked). This is the non-vacuity anchor: if the
    // pounce silently fell back to the loop, every "parity" pass above
    // would be hollow.
    g_fix_walk_calls = 0; g_fix_walkattrs_calls = 0;
    struct Spoor *q = stalk(&p, root, "a/deep/leaf", 11, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/leaf");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "a/deep/leaf -> qid 4");
    TEST_EXPECT_EQ((u64)g_fix_walkattrs_calls, (u64)1,
                   "ONE batched walk_attrs call for the whole run");
    TEST_EXPECT_EQ((u64)g_fix_walk_calls, (u64)0,
                   "ZERO per-component walks (the run never fell back)");
    spoor_clunk(q);
    spoor_unref(root);
}

void test_stalk_pounce_acces_masks_noent(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // THE fail-ordering invariant (POUNCE-DESIGN §6; the audit's #1 target):
    // nox (0644, no x) followed by a MISSING component. The batch walks nox
    // then misses -- a naive post-scan would report the walk's NOENT, leaking
    // "no such entry under nox" to a caller with no X on nox. The post-scan
    // must consume left-to-right: the X-denial on nox (the miss's parent)
    // MASKS the miss -> T_E_ACCES, never T_E_NOENT.
    int e = -12345;
    g_fix_walkattrs_calls = 0;
    struct Spoor *q = stalk_err(&p, root, "nox/missing", 11, STALK_WALK, 0, &e);
    TEST_ASSERT(q == NULL, "nox/missing denied");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES,
                   "X-denial at nox MASKS the deeper miss (ACCES, not NOENT)");
    TEST_ASSERT(g_fix_walkattrs_calls >= 1, "the pounce path ran (non-vacuous)");

    // The same masking one level deeper: nox/sekret/missing -- sekret EXISTS
    // (a file) but nox denies X; still ACCES.
    e = -12345;
    struct Spoor *q2 = stalk_err(&p, root, "nox/sekret/x", 12, STALK_WALK, 0, &e);
    TEST_ASSERT(q2 == NULL, "nox/sekret/x denied");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "deeper probe still masked (ACCES)");

    spoor_unref(root);
}

void test_stalk_pounce_parity_nowa(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root_wa   = fix_root();
    struct Spoor *root_nowa = fix_root_nowa();
    TEST_ASSERT(root_wa != NULL && root_nowa != NULL, "both roots");

    // A/B parity: identical paths through the pounce (stalkfix) and the
    // per-component loop (stalkfix_nowa) yield identical (qid | errno).
    static const struct { const char *path; u64 len; } cases[] = {
        { "a/b",           3 },   // plain multi-component
        { "a/deep/leaf",  11 },   // 3-deep
        { "/a//b",         5 },   // separator collapsing
        { "a/./b",         5 },   // '.' breaks the run
        { "a/deep/../b",  11 },   // '..' disables the pounce entirely
        { "a/nope",        6 },   // miss under a searchable dir -> NOENT
        { "nox/sekret",   10 },   // X-denial on an existing deeper file
        { "nox/nope",      8 },   // X-denial masking a miss
        { "/",             1 },   // zero real components
    };
    for (unsigned i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
        int ea = 0, eb = 0;
        struct Spoor *qa = stalk_err(&p, root_wa, cases[i].path, cases[i].len,
                                     STALK_WALK, 0, &ea);
        struct Spoor *qb = stalk_err(&p, root_nowa, cases[i].path, cases[i].len,
                                     STALK_WALK, 0, &eb);
        TEST_EXPECT_EQ((u64)(qa != NULL), (u64)(qb != NULL),
                       "parity: same success/failure");
        if (qa && qb) {
            TEST_EXPECT_EQ((u64)qa->qid.path, (u64)qb->qid.path,
                           "parity: same resolved qid");
        } else if (!qa && !qb) {
            TEST_EXPECT_EQ((u64)ea, (u64)eb, "parity: same errno");
        }
        if (qa) spoor_clunk(qa);
        if (qb) spoor_clunk(qb);
    }
    spoor_unref(root_wa);
    spoor_unref(root_nowa);
}

void test_stalk_pounce_full_walk_past_mount(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // Mount deep (qid 3) onto a (qid 1). The underlying `a` HAS a child `b`
    // (qid 2), so the batched walk of [a, b] FULLY succeeds server-side --
    // walking PAST the mount point into the underlying tree. The post-scan's
    // mount test must catch `a` mid-run, SPLIT, cross to the mounted deep,
    // and resolve `b` there -- where it does NOT exist. A broken pounce
    // returns the underlying b (qid 2); the correct answer is NOENT.
    struct Spoor *src = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "a", 1, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve deep + a");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount deep onto a");

    int e = -12345;
    struct Spoor *q = stalk_err(&p, root, "a/b", 3, STALK_WALK, 0, &e);
    TEST_ASSERT(q == NULL,
        "a/b resolves in the MOUNTED tree (deep has no b) -- the batch's "
        "underlying full-walk result was discarded");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "miss in the mounted tree");

    // And the positive twin: a/leaf lives ONLY in the mounted tree (deep's
    // child, qid 4); the underlying a has no `leaf`, so the batch goes
    // partial at it -- the split + cross must still find it.
    struct Spoor *q2 = stalk(&p, root, "a/leaf", 6, STALK_WALK, 0);
    TEST_ASSERT(q2 != NULL, "a/leaf resolves through the crossed mount");
    TEST_EXPECT_EQ((u64)q2->qid.path, (u64)4, "a/leaf -> mounted deep/leaf (qid 4)");
    spoor_clunk(q2);

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// A fused run past a union, or a symlink, re-walks its prefix to it, and that
// re-walk can be refused where the batch was not. A refusal of two names answers the
// sentinel, which says nothing about them: they are walked one at a time. A refusal
// that has passed changes nothing, and one that lasts gives its own reason.
void test_stalk_walk_attrs_unknown_mount_split(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // loop has no leaf; a/deep, under it, does.
    struct Spoor *src = stalk(&p, root, "loop", 4, STALK_WALK, 0);
    struct Spoor *two = stalk(&p, root, "um1", 3, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "a/deep", 6, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && two != NULL && mp != NULL, "resolve loop + um1 + a/deep");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount loop onto a/deep");
    TEST_EXPECT_EQ(mount(p.territory, two, mp, MAFTER), 0, "and um1 after it");

    int e[4], armed[4];
    struct Spoor *q[4];
    u64 link = 0;
    s64 live = -(s64)(spoor_total_allocated() - spoor_total_freed());
    e[0] = -12345;
    q[0] = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e[0]);
    armed[0] = 0;

    g_fix_wa_unknown_in = 2;          // the batch of three, then the re-walk of two
    e[1] = -12345;
    q[1] = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e[1]);
    armed[1] = g_fix_wa_unknown_in;

    g_fix_wa_unknown_in  = 2;
    g_fix_walk_err_name  = "deep";    // the batch passes it, then every walk is refused
    g_fix_walk_err_rc    = -T_E_MFILE;
    g_fix_walk_err_skip  = 1;
    e[2] = -12345;
    q[2] = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e[2]);
    armed[2] = g_fix_wa_unknown_in + g_fix_walk_err_skip;
    g_fix_walk_err_name  = NULL;
    g_fix_walk_err_rc    = 0;
    g_fix_walk_err_skip  = 0;

    int un = unmount(p.territory, mp);     // the first member, then the other
    int un2 = unmount(p.territory, mp);
    g_fix_wa_unknown_in  = 2;         // the same at a link: a/deep, before lnleaf
    e[3] = -12345;
    q[3] = stalk_err(&p, root, "a/deep/lnleaf", 13, STALK_WALK, 0, &e[3]);
    armed[3] = g_fix_wa_unknown_in;
    if (q[3]) link = q[3]->qid.path;
    struct t_stat st = { 0 };
    int es = 0;
    g_fix_wa_unknown_in  = 2;         // and of a stat, whose last run binds nothing
    int rs = stalk_stat(&p, root, "a/deep/lnleaf", 13, 0, &st, &es);
    int armed_s = g_fix_wa_unknown_in;
    g_fix_wa_unknown_in  = 0;

    for (u32 k = 0; k < 4; k++) if (q[k]) spoor_clunk(q[k]);
    live += (s64)(spoor_total_allocated() - spoor_total_freed());
    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(two);
    spoor_clunk(mp);
    spoor_unref(root);

    TEST_ASSERT(q[0] == NULL, "the control: no leaf in the mounted tree");
    TEST_EXPECT_EQ((u64)e[0], (u64)T_E_NOENT, "a miss");
    TEST_ASSERT(q[1] == NULL, "nor when the re-walk was refused once");
    TEST_EXPECT_EQ((u64)e[1], (u64)T_E_NOENT, "the same miss");
    TEST_ASSERT(q[2] == NULL, "a refusal that lasts resolves nothing");
    TEST_EXPECT_EQ((u64)e[2], (u64)T_E_MFILE, "and says why");
    TEST_EXPECT_EQ(un, 0, "unmount");
    TEST_EXPECT_EQ(un2, 0, "and um1");
    TEST_ASSERT(q[3] != NULL, "past a link the name is found");
    TEST_EXPECT_EQ(link, 4ull, "a/deep/leaf");
    TEST_EXPECT_EQ(rs, 0, "a stat finds it too");
    TEST_EXPECT_EQ((u64)st.qid_path, 4ull, "the same file");
    TEST_EXPECT_EQ((u64)(armed[1] + armed[2] + armed[3] + armed_s), 0ull, "each reached the re-walk");
    TEST_EXPECT_EQ(live, 0ll, "and no Spoor is left behind");
}

void test_stalk_stat_query(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // The walk-QUERY 1-RPC stat: attrs arrive fused with the walk; NO quarry
    // Spoor is ever materialized. The live-Spoor balance across the call is
    // the no-materialization proof (a fallback-shaped implementation would
    // mint + clunk a quarry -- balanced too -- so ALSO pin the engagement
    // counters: one batch, zero per-component walks, zero plain clones).
    struct t_stat st;
    int e = -12345;
    g_fix_walk_calls = 0; g_fix_walkattrs_calls = 0;
    u64 alloc_before = spoor_total_allocated();
    int rc = stalk_stat(&p, root, "a/deep/leaf", 11, 0, &st, &e);
    u64 alloc_after = spoor_total_allocated();
    TEST_EXPECT_EQ((u64)rc, (u64)0, "stalk_stat a/deep/leaf");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)4, "attrs are the leaf's (qid 4)");
    TEST_EXPECT_EQ((u64)st.mode, (u64)(T_S_IFREG | 0640u), "leaf mode 0640");
    TEST_EXPECT_EQ((u64)st.uid, (u64)PRINCIPAL_SYSTEM, "leaf uid SYSTEM");
    TEST_EXPECT_EQ((u64)g_fix_walkattrs_calls, (u64)1, "ONE batched query walk");
    TEST_EXPECT_EQ((u64)g_fix_walk_calls, (u64)0, "zero per-component walks");
    TEST_EXPECT_EQ(alloc_after, alloc_before,
                   "the query materialized NO Spoor at all");

    // Resolution failures carry the stalk errnos.
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "a/nope", 6, 0, &st, &e), (u64)-1,
                   "stat of a missing path fails");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "missing -> NOENT");
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "nox/sekret", 10, 0, &st, &e), (u64)-1,
                   "stat under a no-X dir fails");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "denied -> ACCES (fail-ordering)");

    // The stat of "/" (zero real components) takes the fallback quarry path.
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "/", 1, 0, &st, &e), (u64)0, "stat /");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)0, "root attrs");
    TEST_EXPECT_EQ((u64)st.mode, (u64)(T_S_IFDIR | 0755u), "root mode");

    spoor_unref(root);
}

void test_stalk_stat_mount_leaf(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // stat ON a mount point reports the MOUNTED root (POSIX: stat of /mnt
    // shows the mounted fs root). The query walked the UNDERLYING loop, so
    // the leaf-mount split discards the query and crosses, and the wrapper
    // stats the crossed a-root.
    struct Spoor *src = stalk(&p, root, "a", 1, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "loop", 4, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mount point");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount a onto loop");

    struct t_stat st;
    int e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "loop", 4, 0, &st, &e), (u64)0,
                   "stat of a mount point succeeds");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)1,
                   "attrs are the MOUNTED a-root's (qid 1), not loop's (qid 7)");

    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// SYS_STAT's testable inner (the #37 *_for_proc shape; kernel path + kernel
// t_stat -- the handler's uaccess staging wraps it).
void test_sys_stat_for_proc(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);   // synthetic Proc + fresh Territory
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    // The Territory root is the fixture root (SYS_STAT resolves from
    // territory_root_ref, the FROM_ROOT arm).
    TEST_EXPECT_EQ(territory_chroot(p.territory, root), 0, "chroot to fixture");

    struct t_stat st;
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/a/b", 4, 0, &st), (u64)0,
                   "SYS_STAT inner: absolute path");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)2, "/a/b -> qid 2");
    TEST_EXPECT_EQ((u64)st.mode, (u64)(T_S_IFREG | 0644u), "b mode 0644");

    // Relative path joins the cwd (dot unset == "/"); same answer.
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "a/b", 3, 0, &st), (u64)0,
                   "SYS_STAT inner: relative path via the cwd join");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)2, "a/b -> qid 2");

    // Resolution errnos pass through as -errno.
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/a/nope", 7, 0, &st),
                   (u64)(s64)-T_E_NOENT, "missing -> -T_E_NOENT");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/nox/sekret", 11, 0, &st),
                   (u64)(s64)-T_E_ACCES, "denied -> -T_E_ACCES");

    // Structural rejects -> the bare -1.
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, NULL, 3, 0, &st), (u64)(s64)-1,
                   "NULL path -> -1");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/a/b", 0, 0, &st), (u64)(s64)-1,
                   "zero-length path -> -1");

    territory_unref(p.territory);
    spoor_unref(root);
}

// The native SYS_LSTAT and SYS_READLINK (vote 2026-10-20) over the symlink
// fixture, through the cores their handlers call: sys_stat_for_proc with
// STALK_NOFOLLOW, and the readlink inner. Then each handler's own path checks,
// which run before either core.

void test_sys_lstat_readlink_for_proc(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);   // the symlink fixture's root
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    TEST_EXPECT_EQ(territory_chroot(p.territory, root), 0, "chroot to fixture");

    struct t_stat st;
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lnb", 4, STALK_NOFOLLOW, &st),
                   (u64)0, "lstat /lnb");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)FIX_LNB_PATH, "-> the link itself (qid 10)");
    TEST_EXPECT_EQ((u64)(st.mode & T_S_IFMT), (u64)T_S_IFLNK, "-> S_IFLNK");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "lnb", 3, STALK_NOFOLLOW, &st),
                   (u64)0, "lstat lnb, relative, through the cwd join");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)FIX_LNB_PATH, "-> the same link");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lndead", 7, STALK_NOFOLLOW, &st),
                   (u64)0, "lstat of a dangling link succeeds");
    TEST_EXPECT_EQ((u64)(st.mode & T_S_IFMT), (u64)T_S_IFLNK, "-> S_IFLNK");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lndead", 7, 0, &st),
                   (u64)(s64)-T_E_NOENT, "stat of the same link -> NOENT");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lnself", 7, STALK_NOFOLLOW, &st),
                   (u64)0, "lstat of a self-loop succeeds");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)FIX_LNSELF_PATH, "-> the link (qid 14)");
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lnself", 7, 0, &st),
                   (u64)(s64)-T_E_LOOP, "stat of the same link -> LOOP");
    // Only the FINAL component is held back: a link earlier in the path is
    // followed, so this is a/deep/leaf.
    TEST_EXPECT_EQ((u64)sys_stat_for_proc(&p, "/lndir/leaf", 11, STALK_NOFOLLOW, &st),
                   (u64)0, "lstat through a link to a directory");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)4, "-> a/deep/leaf (qid 4)");

    char tgt[SYS_OPEN_PATH_MAX + 1];
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/lnb", 4, tgt), (u64)3,
                   "readlink /lnb reads 3 bytes");
    TEST_EXPECT_EQ((u64)(tgt[0] == 'a' && tgt[1] == '/' && tgt[2] == 'b'), (u64)1,
                   "-> a/b");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/lndead", 7, tgt), (u64)6,
                   "readlink of a dangling link reads its target (nosuch)");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/lnabs", 6, tgt), (u64)4,
                   "readlink of an absolute link reads /a/b, unanchored");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/lndir/lnleaf", 13, tgt),
                   (u64)4, "an earlier link is followed, the final one read (leaf)");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/a/b", 4, tgt),
                   (u64)(s64)-T_E_INVAL, "a file is not a link -> INVAL");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/a", 2, tgt),
                   (u64)(s64)-T_E_INVAL, "a directory is not a link -> INVAL");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/nope", 5, tgt),
                   (u64)(s64)-T_E_NOENT, "absent -> NOENT");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/nox/sekret", 11, tgt),
                   (u64)(s64)-T_E_ACCES, "no X-search -> ACCES");
    TEST_EXPECT_EQ((u64)sys_readlink_target_for_proc(&p, "/lnself/x", 9, tgt),
                   (u64)(s64)-T_E_LOOP, "an intermediate loop -> LOOP");

    territory_unref(p.territory);
    spoor_unref(root);

    // The handlers on the test thread's Proc. Each check fires before any
    // resolution, and a kernel-half buffer is what a user pointer outside
    // the user half looks like.
    static const char kpath[] = "/lnb";
    u64 kva = (u64)(unsigned long)kpath;
    TEST_EXPECT_EQ(sys_lstat_handler(kva, 0, kva), (s64)-T_E_INVAL,
                   "SYS_LSTAT: an empty path -> INVAL");
    TEST_EXPECT_EQ(sys_lstat_handler(kva, SYS_OPEN_PATH_MAX + 1, kva),
                   (s64)-T_E_INVAL, "SYS_LSTAT: an over-long path -> INVAL");
    TEST_EXPECT_EQ(sys_lstat_handler(kva, 4, kva), (s64)-T_E_FAULT,
                   "SYS_LSTAT: a path outside the user half -> FAULT");
    TEST_EXPECT_EQ(sys_readlink_handler(kva, 0, kva, 16), (s64)-T_E_INVAL,
                   "SYS_READLINK: an empty path -> INVAL");
    TEST_EXPECT_EQ(sys_readlink_handler(kva, SYS_OPEN_PATH_MAX + 1, kva, 16),
                   (s64)-T_E_INVAL, "SYS_READLINK: an over-long path -> INVAL");
    TEST_EXPECT_EQ(sys_readlink_handler(kva, 4, kva, 16), (s64)-T_E_FAULT,
                   "SYS_READLINK: a path outside the user half -> FAULT");
}

// A Dev whose walk_attrs always reports the backing as incapable (the netd
// case: a 9P server without the Twalkgetattr extension; dev9p latches the
// first ENOSYS and then returns this sentinel RPC-free). The resolver must
// degrade to the per-component loop with identical results.
static struct Walkqid *fix_walk_attrs_unsup(struct Spoor *c, struct Spoor *nc,
                                            const char **names,
                                            const size_t *name_lens,
                                            int nname, struct t_stat *sts) {
    (void)c; (void)nc; (void)names; (void)name_lens; (void)nname; (void)sts;
    g_fix_walkattrs_calls++;
    return DEV_WALK_ATTRS_UNSUPPORTED;
}

static struct Dev stalkfix_unsup = {
    .dc            = (int)'W',
    .name          = "stalkfix_unsup",
    .perm_enforced = true,
    .attach        = NULL,
    .walk          = fix_walk,
    .lends         = fix_lends,      // as dev9p
    .walk_attrs    = fix_walk_attrs_unsup,
    .stat_native   = fix_stat_native,
    .open          = fix_open,
    .close         = fix_close,
};

void test_stalk_pounce_unsupported_fallback(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = dev_simple_attach(&stalkfix_unsup, QTDIR);
    TEST_ASSERT(root != NULL, "unsup root");

    // The full resolution succeeds through the per-component loop; every
    // component's walk_attrs probe returned the sentinel (no real batch).
    g_fix_walk_calls = 0; g_fix_walkattrs_calls = 0;
    struct Spoor *q = stalk(&p, root, "a/deep/leaf", 11, STALK_WALK, 0);
    TEST_ASSERT(q != NULL, "resolution degrades to the loop and succeeds");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "same answer as the pounce");
    TEST_EXPECT_EQ((u64)g_fix_walk_calls, (u64)3, "three per-component walks");
    TEST_EXPECT_EQ((u64)g_fix_walkattrs_calls, (u64)1, "the sentinel was consulted once for the run");
    spoor_clunk(q);

    // stalk_stat degrades too: the fallback quarry path stats + clunks.
    struct t_stat st;
    int e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "a/b", 3, 0, &st, &e), (u64)0,
                   "stalk_stat via the fallback");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)2, "correct attrs via stat_native");

    // The X-search still enforces (the sentinel path is the audited loop).
    e = -12345;
    struct Spoor *deny = stalk_err(&p, root, "nox/sekret", 10, STALK_WALK, 0, &e);
    TEST_ASSERT(deny == NULL, "denial intact on the fallback path");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "ACCES on the fallback path");

    spoor_unref(root);
}

// =============================================================================
// FID-LIFECYCLE cached-open: the resolver arm (docs/FID-LIFECYCLE-DESIGN.md
// section 3.3). The Dev-slot internals (hint / fresh query / snapshot / budget)
// are dev9p's tests; THESE prosecute the stalk side -- engagement, the strict
// mode gate, the mandatory fail-ordering post-scan, and the mount discard.
// =============================================================================

void test_stalk_cached_open_arm(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // Engaged: the arm serves the open FROM the slot -- the batched walk never
    // runs (short-circuit), the result is the opened leaf.
    g_fix_co_enable = true;
    g_fix_co_calls = 0; g_fix_co_minted = 0;
    int wa0 = g_fix_walkattrs_calls;
    struct Spoor *q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "cached-open resolves a/b");
    TEST_EXPECT_EQ((u64)q->qid.path, 2ull, "the leaf qid");
    TEST_ASSERT((q->flag & COPEN) != 0, "opened");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 1ull, "the arm consulted the slot");
    TEST_EXPECT_EQ((u64)g_fix_co_minted, 1ull, "the slot minted");
    TEST_EXPECT_EQ((u64)(g_fix_walkattrs_calls - wa0), 0ull,
                   "the batched walk was short-circuited");
    spoor_clunk(q);

    // The strict mode gate: anything but a plain OREAD never consults the
    // slot (write / OTRUNC / OEXEC / a non-open amode).
    g_fix_co_calls = 0;
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 1);          // OWRITE
    TEST_ASSERT(q != NULL, "OWRITE resolves via the normal path");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 0ull, "OWRITE never consults the slot");
    spoor_clunk(q);
    g_fix_co_calls = 0;
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0x10);       // OTRUNC (R|W want)
    TEST_ASSERT(q != NULL, "OTRUNC resolves via the normal path");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 0ull, "OTRUNC never consults the slot");
    spoor_clunk(q);
    g_fix_co_calls = 0;
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 3);          // OEXEC
    // (b is 0644 -- no x bit -- so the NORMAL final hop denies OEXEC with
    // PERM_R|PERM_X; the sub-test's point is only that the slot never ran.)
    TEST_ASSERT(q == NULL, "OEXEC denied via the normal path (no x on b)");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 0ull, "OEXEC never consults the slot");
    g_fix_co_calls = 0;
    q = stalk(&p, root, "a/b", 3, STALK_WALK, 0);          // O_PATH shape
    TEST_ASSERT(q != NULL, "STALK_WALK resolves");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 0ull, "STALK_WALK never consults the slot");
    spoor_clunk(q);

    // Declined (the slot returns NULL): byte-identical fallback -- the normal
    // pounce walk resolves + opens the same leaf.
    g_fix_co_enable = false;
    g_fix_co_calls = 0;
    wa0 = g_fix_walkattrs_calls;
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "fallback resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, 2ull, "fallback parity: same leaf");
    TEST_ASSERT((q->flag & COPEN) != 0, "fallback parity: opened");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 1ull, "the slot was consulted");
    TEST_ASSERT(g_fix_walkattrs_calls > wa0, "the batched walk ran (fallback)");
    spoor_clunk(q);

    // For want of a Spoor it declines too: it is a shortcut, and the walk may still do.
    g_fix_co_enable = true;
    g_fix_co_calls = 0; g_fix_co_minted = 0;
    kmem_cache_test_refuse("spoor", 0);
    q = stalk(&p, root, "a/b", 3, STALK_OPEN, 0);
    bool fired = kmem_cache_test_refused();
    g_fix_co_enable = false;
    TEST_ASSERT(fired && g_fix_co_calls == 1 && g_fix_co_minted == 0, "the slot found no Spoor");
    TEST_ASSERT(q != NULL && q->qid.path == 2, "and the walk opened the leaf");
    spoor_clunk(q);

    spoor_unref(root);
}

void test_stalk_cached_open_denials(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");
    g_fix_co_enable = true;

    // X-search denial ON THE CACHED PATH: the slot mints (the fixture tree
    // resolves nox/sekret -- it is perm-blind, like a real Dev), and the ARM's
    // post-scan denies on nox (0644, no x): T_E_ACCES, the minted Spoor
    // destroyed. The fail-ordering invariant holds on the fast path.
    int e = -12345;
    g_fix_co_calls = 0; g_fix_co_minted = 0;
    struct Spoor *q = stalk_err(&p, root, "nox/sekret", 10, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "nox/sekret denied on the cached path");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "T_E_ACCES (never NOENT past a denied dir)");
    TEST_EXPECT_EQ((u64)g_fix_co_minted, 1ull,
                   "the slot HAD minted -- the ARM's post-scan denied");

    // Leaf R denial: a/nor is 0200 (owner write-only) -- the final-hop R gate
    // on the FRESH leaf record denies the read-only open.
    e = -12345;
    g_fix_co_minted = 0;
    q = stalk_err(&p, root, "a/nor", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a/nor read-open denied (leaf R)");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES, "T_E_ACCES");
    TEST_EXPECT_EQ((u64)g_fix_co_minted, 1ull,
                   "the slot HAD minted -- the ARM's leaf gate denied");

    g_fix_co_enable = false;
    spoor_unref(root);
}

void test_stalk_cached_open_mount_fallback(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");

    // Graft deep(3) onto a(1). The UNDERLYING tree still resolves a/b -- the
    // wrong tree once a is a mount point.
    struct Spoor *src = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    struct Spoor *mp  = stalk(&p, root, "a", 1, STALK_MOUNT, 0);
    TEST_ASSERT(src != NULL && mp != NULL, "resolve src + mp");
    TEST_EXPECT_EQ(mount(p.territory, src, mp, 0), 0, "mount deep onto a");

    g_fix_co_enable = true;

    // The slot mints from the UNDERLYING tree (a/b = qid 2); the arm's mount
    // scan hits a (j == 0) and DISCARDS the mint -- the normal path then
    // crosses into deep, where "b" does not exist. The observable outcome is
    // the MOUNTED tree's NOENT, never the underlying tree's qid-2 Spoor.
    int e = -12345;
    g_fix_co_calls = 0; g_fix_co_minted = 0;
    struct Spoor *q = stalk_err(&p, root, "a/b", 3, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "the underlying a/b is NOT served across the mount");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "the mounted tree's NOENT");
    TEST_EXPECT_EQ((u64)g_fix_co_minted, 1ull,
                   "the slot HAD minted from the underlying tree (discarded)");

    // The mounted tree's real leaf resolves correctly: the slot declines the
    // PRE-cross run (the underlying chain has no a/leaf), the normal path
    // splits + crosses, and the RESUMED run inside the MOUNTED tree
    // legitimately mints a cached-open there -- the fast path composes with
    // the split/cross machinery.
    g_fix_co_calls = 0; g_fix_co_minted = 0;
    q = stalk(&p, root, "a/leaf", 6, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "a/leaf resolves in the MOUNTED tree");
    TEST_EXPECT_EQ((u64)q->qid.path, 4ull, "deep/leaf's qid");
    TEST_ASSERT((q->flag & COPEN) != 0, "opened");
    TEST_EXPECT_EQ((u64)g_fix_co_calls, 2ull,
                   "pre-cross run declined + resumed run consulted");
    TEST_EXPECT_EQ((u64)g_fix_co_minted, 1ull,
                   "the RESUMED run minted inside the mounted tree");
    spoor_clunk(q);

    g_fix_co_enable = false;
    territory_unref(p.territory);
    spoor_clunk(src);
    spoor_clunk(mp);
    spoor_unref(root);
}

// =============================================================================
// D-1: symlink expansion (docs/DISTRO.md section 4; the I-28 refinement).
// =============================================================================

// The follow legs: a link in the MIDDLE of a path, at the END, chained, to a
// directory, and one whose target is absolute (the re-anchor + restart arm).
void test_stalk_symlink_follow(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // FINAL component is a link -> the resolution lands on its TARGET.
    g_fix_readlink_calls = 0;
    struct Spoor *q = stalk(&p, root, "lnb", 3, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve lnb");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "lnb -> a/b (qid 2), not the link");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)1, "exactly one readlink");
    spoor_clunk(q);

    // MID-PATH link: lndir -> a/deep, so lndir/leaf is a/deep/leaf. Without
    // expansion this is the #79 ENOTDIR gate (a link is not a directory), so
    // this leg fails LOUDLY on a resolver that only handles the final hop.
    g_fix_readlink_calls = 0;
    q = stalk(&p, root, "lndir/leaf", 10, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve lndir/leaf");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "lndir/leaf -> a/deep/leaf (qid 4)");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)1, "one readlink mid-path");
    spoor_clunk(q);

    // CHAIN: lnchain -> lnb -> a/b. Two expansions, and the count PROVES the
    // second one happened rather than the first having landed by luck.
    g_fix_readlink_calls = 0;
    q = stalk(&p, root, "lnchain", 7, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve lnchain");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "lnchain -> lnb -> a/b (qid 2)");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)2, "two readlinks (the chain)");
    spoor_clunk(q);

    // ABSOLUTE target: the RESTART arm. Requires a Territory (the re-anchor
    // reads its root), so this leg uses the cross_setup Proc rather than the
    // bare fixture one -- and that is the point: an absolute target re-anchors
    // at the CALLER'S OWN root, never a global one (I-28).
    spoor_unref(root);
    struct Proc p2;
    struct Spoor *root2 = cross_setup(&p2);
    TEST_ASSERT(root2 != NULL && p2.territory != NULL, "cross_setup");
    TEST_EXPECT_EQ(territory_chroot(p2.territory, root2), 0, "chroot to fixture");
    g_fix_readlink_calls = 0;
    q = stalk(&p2, root2, "lnabs", 5, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve lnabs (absolute target)");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "/a/b re-anchored at OUR root -> qid 2");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)1, "one readlink");
    spoor_clunk(q);
    // A Proc without a root has nothing to re-anchor at: the target is not there.
    struct Territory *rooted = p2.territory;
    p2.territory = territory_alloc();
    int no_root = 0;
    struct Spoor *lost = p2.territory ? stalk_err(&p2, root2, "lnabs", 5, STALK_OPEN, 0, &no_root) : NULL;
    if (p2.territory) territory_unref(p2.territory);
    p2.territory = rooted;
    TEST_ASSERT(lost == NULL && no_root == T_E_NOENT, "without a root an absolute target is ENOENT");

    // A '..'-BEARING target (a/deep/lnup -> ../b): the other restart arm. The
    // pop must land 1:1, which is why this target cannot take the in-place
    // splice -- and the assertion here is simply that it RESOLVES, which a
    // splice into a pounced trail would not.
    q = stalk(&p2, root2, "a/deep/lnup", 11, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/lnup");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)2, "a/deep/lnup -> a/b (qid 2)");
    spoor_clunk(q);

    territory_unref(p2.territory);
    spoor_unref(root2);
}

// The refusal legs: the follow bound (a cycle), a dangling target, and a link
// whose target crosses a directory the caller cannot search (fail-ordering:
// the DENIAL must survive expansion, not be laundered into a miss).
void test_stalk_symlink_bounds(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // The cycle: lnself -> lnself. Terminates on the follow budget with ELOOP
    // (never spins -- a hang here is the failure mode this bound exists for).
    int e = -12345;
    g_fix_readlink_calls = 0;
    struct Spoor *q = stalk_err(&p, root, "lnself", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a symlink cycle does not resolve");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_LOOP, "cycle -> T_E_LOOP");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)STALK_MAX_FOLLOWS,
                   "exactly STALK_MAX_FOLLOWS expansions, then the bound");

    // Dangling: lndead -> nosuch. The target is expanded and then MISSES --
    // ENOENT, the same answer the spelled-out path gives.
    e = -12345;
    q = stalk_err(&p, root, "lndead", 6, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a dangling symlink does not resolve");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "dangling -> T_E_NOENT");

    // Through a no-X directory: lnnox -> nox/sekret. The expansion re-enters
    // the SAME loop, so the per-component X-search binds the expanded
    // components exactly as it binds spelled-out ones -- EACCES, not ENOENT.
    // This is the I-28 containment claim in its sharpest form: expansion
    // cannot be used to reach past a gate.
    e = -12345;
    q = stalk_err(&p, root, "lnnox", 5, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "a link into a no-X dir does not resolve");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_ACCES,
                   "the expanded path is X-gated -> ACCES (never NOENT)");

    spoor_unref(root);
}

// The no-follow dispositions (POSIX + Linux): open(O_NOFOLLOW) -> ELOOP,
// O_PATH|O_NOFOLLOW -> the link itself, lstat -> the link's own record, and a
// TRAILING SLASH overriding the flag.
void test_stalk_symlink_nofollow(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // A byte-open of a link with the flag: ELOOP (a symlink cannot be opened).
    int e = -12345;
    struct Spoor *q = stalk_err(&p, root, "lnb", 3,
                                STALK_OPEN | STALK_NOFOLLOW, 0, &e);
    TEST_ASSERT(q == NULL, "O_NOFOLLOW open of a link fails");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_LOOP, "-> T_E_LOOP (Linux O_NOFOLLOW)");

    // O_PATH|O_NOFOLLOW: the navigation handle IS the link.
    q = stalk(&p, root, "lnb", 3, STALK_WALK | STALK_NOFOLLOW, 0);
    TEST_ASSERT(q != NULL, "O_PATH|O_NOFOLLOW resolves");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)FIX_LNB_PATH,
                   "the quarry is the LINK (qid 10), not its target");
    TEST_ASSERT((q->qid.type & QTSYMLINK) != 0, "and it is marked QTSYMLINK");
    spoor_clunk(q);

    // Only the FINAL component is held back: an INTERMEDIATE link still
    // follows even under the flag (POSIX -- a mid-path link is a directory
    // position, and no-follow is a statement about what the path NAMES).
    q = stalk(&p, root, "lndir/leaf", 10, STALK_OPEN | STALK_NOFOLLOW, 0);
    TEST_ASSERT(q != NULL, "an intermediate link follows under NOFOLLOW");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "-> a/deep/leaf");
    spoor_clunk(q);

    // TRAILING SLASH overrides the flag (POSIX 4.13): "lndir/" names the
    // directory the link resolves to, so it follows and answers the target.
    q = stalk(&p, root, "lndir/", 6, STALK_OPEN | STALK_NOFOLLOW, 0);
    TEST_ASSERT(q != NULL, "lndir/ follows despite NOFOLLOW");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)3, "-> a/deep (qid 3)");
    spoor_clunk(q);

    // A trailing slash on a link to a FILE is ENOTDIR (the #82 gate reads the
    // followed quarry -- the link resolved, and what it named is not a dir).
    e = -12345;
    q = stalk_err(&p, root, "lnb/", 4, STALK_OPEN, 0, &e);
    TEST_ASSERT(q == NULL, "lnb/ (link to a file) fails");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOTDIR, "-> T_E_NOTDIR");

    // An unknown amode/flag bit is still rejected LOUDLY (the stalk-1 F1
    // guard, which D-1 widened by exactly one bit and no more).
    e = -12345;
    q = stalk_err(&p, root, "a/b", 3, STALK_OPEN | 0x200, 0, &e);
    TEST_ASSERT(q == NULL, "an unknown amode flag is refused");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_INVAL, "-> T_E_INVAL");

    spoor_unref(root);
}

// stalk_stat's two shapes: stat FOLLOWS (reporting the target) and lstat does
// not (reporting the link -- S_IFLNK). The pounce serves both from the fused
// leaf record, so this also pins that the fast path does not silently follow.
void test_stalk_symlink_stat_vs_lstat(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    struct t_stat st;
    int e = -12345;

    // stat("lnb") -> the TARGET's record.
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "lnb", 3, 0, &st, &e), (u64)0,
                   "stat lnb");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)2, "stat follows -> a/b (qid 2)");
    TEST_EXPECT_EQ((u64)(st.mode & T_S_IFMT), (u64)T_S_IFREG, "-> a regular file");

    // lstat("lnb") -> the LINK's own record.
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "lnb", 3, STALK_NOFOLLOW, &st, &e),
                   (u64)0, "lstat lnb");
    TEST_EXPECT_EQ((u64)st.qid_path, (u64)FIX_LNB_PATH,
                   "lstat does NOT follow -> the link (qid 10)");
    TEST_EXPECT_EQ((u64)(st.mode & T_S_IFMT), (u64)T_S_IFLNK, "-> S_IFLNK");

    // lstat of a DANGLING link succeeds (the link exists even though its
    // target does not) -- the divergence a follow-always resolver cannot show.
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "lndead", 6, STALK_NOFOLLOW, &st, &e),
                   (u64)0, "lstat of a dangling link succeeds");
    TEST_EXPECT_EQ((u64)(st.mode & T_S_IFMT), (u64)T_S_IFLNK, "-> S_IFLNK");
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "lndead", 6, 0, &st, &e), (u64)-1,
                   "stat of the same dangling link FAILS");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_NOENT, "-> NOENT");

    // An unknown flag bit is refused (stalk_stat's own guard).
    e = -12345;
    TEST_EXPECT_EQ((u64)stalk_stat(&p, root, "a/b", 3, 0x4u, &st, &e), (u64)-1,
                   "an unknown stat flag is refused");
    TEST_EXPECT_EQ((u64)e, (u64)T_E_INVAL, "-> T_E_INVAL");

    spoor_unref(root);
}

// The POUNCE interaction: a link INSIDE a batched run must split the run at
// its parent and resume per-component. Asserted by ENGAGEMENT counters, since
// a resolver that silently fell back to the per-component loop everywhere
// would answer correctly and prove nothing about the split.
void test_stalk_symlink_pounce_split(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    // a/deep/lnleaf: the run gathers all three, walk_attrs reports component 2
    // as QTSYMLINK, and the resolver splits at its parent (a/deep), resumes at
    // `lnleaf` per-component, expands it, and lands on a/deep/leaf.
    g_fix_walk_calls = 0; g_fix_walkattrs_calls = 0; g_fix_readlink_calls = 0;
    struct Spoor *q = stalk(&p, root, "a/deep/lnleaf", 13, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "resolve a/deep/lnleaf");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "-> a/deep/leaf (qid 4)");
    TEST_EXPECT_EQ((u64)g_fix_readlink_calls, (u64)1, "one expansion");
    TEST_ASSERT(g_fix_walkattrs_calls > 0, "the POUNCE ran (not a silent fallback)");
    TEST_ASSERT(g_fix_walk_calls > 0,
                "and the split resumed PER-COMPONENT for the link hop");
    spoor_clunk(q);

    // The same tree resolved with NO walk_attrs slot must agree exactly -- the
    // A/B parity the pounce battery uses, extended to symlinks.
    struct Spoor *rootn = fix_root_nowa();
    TEST_ASSERT(rootn != NULL, "fix_root_nowa");
    q = stalk(&p, rootn, "a/deep/lnleaf", 13, STALK_OPEN, 0);
    TEST_ASSERT(q != NULL, "the no-walk_attrs twin resolves it too");
    TEST_EXPECT_EQ((u64)q->qid.path, (u64)4, "-> the SAME qid 4");
    spoor_clunk(q);
    spoor_unref(rootn);

    spoor_unref(root);
}

// Lifetime: a resolution that expands must leak no Spoor and free no Spoor
// twice. The allocated-minus-freed identity is the same instrument the
// stalk.lifetime battery uses; a link adds a transient clone per expansion
// (the walked link, clunked after its readlink), so a leak here is a real
// per-symlink leak on the commonest path in a stock rootfs.
void test_stalk_symlink_lifetime(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    TEST_ASSERT(root != NULL, "fix_root");

    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    // Every shape: follow, chain, mid-path, no-follow, refusal, cycle.
    struct Spoor *q = stalk(&p, root, "lnb", 3, STALK_OPEN, 0);
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "lnchain", 7, STALK_OPEN, 0);
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "lndir/leaf", 10, STALK_OPEN, 0);
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "lnb", 3, STALK_WALK | STALK_NOFOLLOW, 0);
    if (q) spoor_clunk(q);
    q = stalk(&p, root, "lndead", 6, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "dangling still fails");
    q = stalk(&p, root, "lnself", 6, STALK_OPEN, 0);
    TEST_ASSERT(q == NULL, "the cycle still fails");

    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    TEST_EXPECT_EQ(live_after, live_before,
                   "expansion leaks no Spoor and double-frees none");

    spoor_unref(root);
}

// =============================================================================
// DISTRO 4.6: a SERVED link -- one a remote session serves -- resolves beneath
// the mount it was reached through (operator vote 2026-10-05). Every leg runs
// with the remote declaration OFF first (the control, one variable away:
// section 4.2's answer, the caller's own files) and then ON.
// =============================================================================

// A SYSTEM Proc whose Territory is chrooted at the fixture root (an absolute
// LOCAL target re-anchors there), on the pounce fixture or the per-component
// twin. Returns the root (caller owns; territory_unref the Territory first).
static struct Spoor *served_setup(struct Proc *p, bool nowa) {
    mkproc_system(p);
    p->territory = territory_alloc();
    if (!p->territory) return NULL;
    struct Spoor *root = nowa ? fix_root_nowa() : fix_root();
    if (root && territory_chroot(p->territory, root) != 0) {
        spoor_unref(root);
        return NULL;
    }
    return root;
}

static u64 served_len(const char *s) {
    u64 n = 0;
    while (s[n]) n++;
    return n;
}

// srv mounted at smnt. Every escaping link aims at "xfile": qid 9 is the
// root's (escaped), 38 the export's own (contained).
static const struct {
    const char *path;
    u64         off_qid;   // declaration off: section 4.2's answer
    u64         on_qid;    // declaration on: contained beneath smnt
    int         links;     // readlinks taken (the same either way)
    const char *off_msg;
    const char *on_msg;
} g_served_legs[] = {
    { "smnt/abs", 9, 38, 1,
      "control: an absolute link re-anchors at the caller's root (qid 9)",
      "served: an absolute target resolves from the anchor -- the export's "
      "own /xfile (qid 38)" },
    { "smnt/d/up", 9, 38, 1,
      "control: a '..' target climbs out of the mount (qid 9)",
      "served: a '..' target climbs to the anchor and no further (qid 38)" },
    { "smnt/rel/../../xfile", 9, 38, 1,
      "control: the caller's '..' after an in-place splice climbs out (qid 9)",
      "served: after a served link the caller's own '..' stops at the anchor "
      "too (qid 38)" },
    { "smnt/d/n1", 9, 38, 2,
      "control: the nested rebuild climbs out (qid 9)",
      "served: the second link's rebuild re-walks the first target's '..' "
      "from the anchor, not the original base (qid 38)" },
    { "smnt/rel/xfile", 40, 40, 1,
      "control: a relative link inside the export (qid 40)",
      "served: an export's internal relative link still works (qid 40)" },
    { "smnt/d/xfile", 40, 40, 0,
      "control: no link (qid 40)",
      "served: a path with no link is untouched (qid 40)" },
};
#define SERVED_NLEG ((int)(sizeof(g_served_legs) / sizeof(g_served_legs[0])))

static void served_contain_run(bool nowa) {
    u64 qid[2][SERVED_NLEG];
    int nrl[2][SERVED_NLEG];
    struct Proc p;
    struct Spoor *root = served_setup(&p, nowa);
    struct Spoor *src  = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *mp   = root ? stalk(&p, root, "smnt", 4, STALK_MOUNT, 0) : NULL;
    int mrc = (src && mp) ? mount(p.territory, src, mp, MREPL) : -1;
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        for (int k = 0; k < SERVED_NLEG; k++) {
            const char *path = g_served_legs[k].path;
            g_fix_readlink_calls = 0;
            struct Spoor *q = (mrc == 0)
                ? stalk(&p, root, path, served_len(path), STALK_OPEN, 0) : NULL;
            qid[on][k] = q ? (u64)q->qid.path : (u64)-1;
            nrl[on][k] = g_fix_readlink_calls;
            if (q) spoor_clunk(q);
        }
    }
    g_fix_remote_on = false;
    if (p.territory) territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp)  spoor_clunk(mp);
    if (root) spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount srv at smnt");
    for (int k = 0; k < SERVED_NLEG; k++) {
        TEST_EXPECT_EQ(qid[0][k], g_served_legs[k].off_qid, g_served_legs[k].off_msg);
        TEST_EXPECT_EQ(qid[1][k], g_served_legs[k].on_qid,  g_served_legs[k].on_msg);
        TEST_EXPECT_EQ(nrl[0][k], g_served_legs[k].links,
                       "control: every link in the leg was followed");
        TEST_EXPECT_EQ(nrl[1][k], g_served_legs[k].links,
                       "served: every link in the leg was followed");
    }
}

void test_stalk_served_contain(void)      { served_contain_run(false); }
void test_stalk_served_contain_nowa(void) { served_contain_run(true); }

// A union's top level: a served link resolves from the MEMBER that holds it,
// never from the union point -- which would search the local member first.
// `supt` is the union [uL, uR]; both hold "secret" (uL's 58 is the caller's,
// uR's 49 the export's). `ln -> secret` sits at uR's top level, `sub/ln2 ->
// ../secret` one level down (the anchor is then found again from the union
// child's name in the logical stream).
void test_stalk_served_union(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *ul = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *ur = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *pt = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
    int m1 = (ul && pt) ? mount(p.territory, ul, pt, MBEFORE) : -1;
    int m2 = (ur && pt) ? mount(p.territory, ur, pt, MAFTER)  : -1;
    u64 top[2], deep[2], plain[2];
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        struct Spoor *q = (m1 == 0 && m2 == 0)
            ? stalk(&p, root, "supt/ln", 7, STALK_OPEN, 0) : NULL;
        top[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        q = (m1 == 0 && m2 == 0)
            ? stalk(&p, root, "supt/sub/ln2", 12, STALK_OPEN, 0) : NULL;
        deep[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        q = (m1 == 0 && m2 == 0)
            ? stalk(&p, root, "supt/secret", 11, STALK_OPEN, 0) : NULL;
        plain[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
    }
    g_fix_remote_on = false;
    if (p.territory) territory_unref(p.territory);
    if (ul) spoor_clunk(ul);
    if (ur) spoor_clunk(ur);
    if (pt) spoor_clunk(pt);
    if (root) spoor_unref(root);

    TEST_ASSERT(m1 == 0 && m2 == 0, "union [uL, uR] at supt");
    TEST_EXPECT_EQ(plain[0], (u64)58, "premise: the union finds uL's secret first");
    TEST_EXPECT_EQ(plain[1], (u64)58, "premise: no link, no change (uL's secret)");
    TEST_EXPECT_EQ(top[0], (u64)58,
        "control: a relative link spliced at the union point searches uL first");
    TEST_EXPECT_EQ(top[1], (u64)49,
        "served: a link at the union's top level resolves from ITS member (uR)");
    TEST_EXPECT_EQ(deep[0], (u64)58,
        "control: a '..' target below a union member pops to the union point");
    TEST_EXPECT_EQ(deep[1], (u64)49,
        "served: below a union member the anchor is that member's root (uR)");
}

// A base INSIDE the served tree with no crossing on its trail (a dirfd): the
// anchor is the base. And the fail-closed arm: a served link whose anchor is
// not remote -- with no crossing (the base is the local root) and through a
// local mount -- is refused, never resolved at the caller's root.
void test_stalk_served_dirfd_and_refusal(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *src  = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *mp   = root ? stalk(&p, root, "smnt", 4, STALK_MOUNT, 0) : NULL;
    struct Spoor *ls   = root ? stalk(&p, root, "lsolo", 5, STALK_WALK, 0) : NULL;
    struct Spoor *lm   = root ? stalk(&p, root, "lmnt", 4, STALK_MOUNT, 0) : NULL;
    int mrc  = (src && mp) ? mount(p.territory, src, mp, MREPL) : -1;
    int lmrc = (ls && lm)  ? mount(p.territory, ls, lm, MREPL)  : -1;
    // The dirfd: srv/d, walked once through smnt; resolutions from it cross
    // nothing.
    struct Spoor *dfd = (mrc == 0) ? stalk(&p, root, "smnt/d", 6, STALK_WALK, 0) : NULL;
    u64 fd_q[2];
    u64 solo_q[2], lsolo_q[2];
    int solo_e[2], lsolo_e[2];
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        struct Spoor *q = dfd ? stalk(&p, dfd, "abs", 3, STALK_OPEN, 0) : NULL;
        fd_q[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        solo_e[on] = 0;
        q = stalk_err(&p, root, "lsolo/rsolo", 11, STALK_OPEN, 0, &solo_e[on]);
        solo_q[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        lsolo_e[on] = 0;
        q = (lmrc == 0)
            ? stalk_err(&p, root, "lmnt/rsolo", 10, STALK_OPEN, 0, &lsolo_e[on])
            : NULL;
        lsolo_q[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
    }
    g_fix_remote_on = false;
    if (dfd) spoor_clunk(dfd);
    if (p.territory) territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp)  spoor_clunk(mp);
    if (ls)  spoor_clunk(ls);
    if (lm)  spoor_clunk(lm);
    if (root) spoor_unref(root);

    TEST_ASSERT(mrc == 0 && lmrc == 0 && dfd != NULL, "mounts + the srv/d dirfd");
    TEST_EXPECT_EQ(fd_q[0], (u64)9,
        "control: an absolute link off a dirfd re-anchors at the caller's root");
    TEST_EXPECT_EQ(fd_q[1], (u64)40,
        "served: with no crossing on the trail the dirfd base is the anchor "
        "(srv/d/xfile, qid 40)");
    TEST_EXPECT_EQ(solo_q[0], (u64)9, "control: rsolo -> ../xfile resolves (qid 9)");
    TEST_ASSERT(solo_q[1] == (u64)-1,
        "served, no remote anchor (the base is the local root): refused");
    TEST_EXPECT_EQ(solo_e[1], T_E_ACCES, "the refusal is T_E_ACCES");
    TEST_EXPECT_EQ(lsolo_q[0], (u64)9,
        "control: rsolo through a local mount resolves (qid 9)");
    TEST_ASSERT(lsolo_q[1] == (u64)-1,
        "served, the innermost crossing is a LOCAL mount: refused");
    TEST_EXPECT_EQ(lsolo_e[1], T_E_ACCES, "the refusal is T_E_ACCES");
}

// The phenotype (VIVARIUM 13): a served re-anchor stays beneath the mounts it
// crossed to reach its anchor, so a Linux-declared mount's phenotype carries
// across the restart. srv is mounted again at spmnt, MPHENO_LINUX. With the
// declaration off an absolute link re-anchors OUT at the caller's root and
// rightly drops the phenotype (the F1 rule); a relative link splices in place
// and keeps it. With the declaration on both restart from the anchor and both
// must keep it -- the relative leg is the regression guard: it kept the
// phenotype before containment.
void test_stalk_served_pheno(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *src  = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *mp   = root ? stalk(&p, root, "spmnt", 5, STALK_MOUNT, 0) : NULL;
    int mrc = (src && mp) ? mount(p.territory, src, mp, MREPL | MPHENO_LINUX) : -1;
    u64  abs_q[2], rel_q[2];
    bool abs_ph[2], rel_ph[2];
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        int e = 0;
        abs_ph[on] = false;
        struct Spoor *q = (mrc == 0)
            ? stalk_exec(&p, root, "spmnt/abs", 9, STALK_OPEN, 0, &e, &abs_ph[on])
            : NULL;
        abs_q[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        rel_ph[on] = false;
        q = (mrc == 0)
            ? stalk_exec(&p, root, "spmnt/rel/xfile", 15, STALK_OPEN, 0, &e,
                         &rel_ph[on])
            : NULL;
        rel_q[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
    }
    g_fix_remote_on = false;
    if (p.territory) territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp)  spoor_clunk(mp);
    if (root) spoor_unref(root);

    TEST_EXPECT_EQ(mrc, 0, "mount srv at spmnt MPHENO_LINUX");
    TEST_EXPECT_EQ(abs_q[0], (u64)9, "control: spmnt/abs re-anchors out (qid 9)");
    TEST_ASSERT(abs_ph[0] == false,
        "control: re-anchored OUT of the pheno-mount, the phenotype drops (F1)");
    TEST_EXPECT_EQ(rel_q[0], (u64)40, "control: spmnt/rel/xfile (qid 40)");
    TEST_ASSERT(rel_ph[0] == true,
        "control: an in-place splice keeps the pheno-mount's phenotype");
    TEST_EXPECT_EQ(abs_q[1], (u64)38, "served: spmnt/abs stays in the export (qid 38)");
    TEST_ASSERT(abs_ph[1] == true,
        "served: the restart from the anchor keeps the pheno-mount's phenotype");
    TEST_EXPECT_EQ(rel_q[1], (u64)40, "served: spmnt/rel/xfile (qid 40)");
    TEST_ASSERT(rel_ph[1] == true,
        "served: a relative served link keeps the phenotype it kept before "
        "containment");
}

// Lifetime: the anchor reference a served expansion takes (and the union
// member it finds again) is released on every exit -- success, refusal, and a
// second served link that replaces the first anchor.
void test_stalk_served_lifetime(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *src  = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *mp   = root ? stalk(&p, root, "smnt", 4, STALK_MOUNT, 0) : NULL;
    struct Spoor *ul   = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *ur   = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *pt   = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
    int ok = (src && mp && ul && ur && pt) &&
             mount(p.territory, src, mp, MREPL) == 0 &&
             mount(p.territory, ul, pt, MBEFORE) == 0 &&
             mount(p.territory, ur, pt, MAFTER) == 0;
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    int resolved = 0;
    g_fix_remote_on = true;
    if (ok) {
        static const char *const paths[] = {
            "smnt/abs", "smnt/d/up", "smnt/rel/../../xfile", "smnt/d/n1",
            "smnt/rel/xfile", "supt/ln", "supt/sub/ln2", "lsolo/rsolo",
        };
        for (unsigned k = 0; k < sizeof(paths) / sizeof(paths[0]); k++) {
            struct Spoor *q = stalk(&p, root, paths[k], served_len(paths[k]),
                                    STALK_OPEN, 0);
            if (q) { resolved++; spoor_clunk(q); }
        }
    }
    g_fix_remote_on = false;
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    if (p.territory) territory_unref(p.territory);
    if (src) spoor_clunk(src);
    if (mp)  spoor_clunk(mp);
    if (ul)  spoor_clunk(ul);
    if (ur)  spoor_clunk(ur);
    if (pt)  spoor_clunk(pt);
    if (root) spoor_unref(root);

    TEST_ASSERT(ok, "mounts");
    TEST_EXPECT_EQ(resolved, 7, "seven served legs resolve, the refusal does not");
    TEST_EXPECT_EQ(live_after, live_before,
                   "served expansion leaks no Spoor and double-frees none");
}

// A union HANDLE as the base (an openat dirfd on a union): its first component
// goes through the members, so a served link there is a union child at trail
// index 0, and its union point is the one the handle retains. [uL, uR] at
// supt; the handle's own member is uL.
void test_stalk_served_handle_base(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *ul = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *ur = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *pt = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
    int ok = (ul && ur && pt) &&
             mount(p.territory, ul, pt, MBEFORE) == 0 &&
             mount(p.territory, ur, pt, MAFTER) == 0;
    struct Spoor *h = ok ? stalk(&p, root, "supt", 4, STALK_OPEN, 0) : NULL;
    bool tagged = h && h->union_snap != NULL;
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    u64 top[2], deep[2];
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        struct Spoor *q = tagged ? stalk(&p, h, "ln", 2, STALK_OPEN, 0) : NULL;
        top[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
        q = tagged ? stalk(&p, h, "sub/ln2", 7, STALK_OPEN, 0) : NULL;
        deep[on] = q ? (u64)q->qid.path : (u64)-1;
        if (q) spoor_clunk(q);
    }
    g_fix_remote_on = false;
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    if (h) spoor_clunk(h);
    if (p.territory) territory_unref(p.territory);
    if (ul) spoor_clunk(ul);
    if (ur) spoor_clunk(ur);
    if (pt) spoor_clunk(pt);
    if (root) spoor_unref(root);

    TEST_ASSERT(ok, "union [uL, uR] at supt");
    TEST_ASSERT(tagged, "STALK_OPEN of the union is a union handle");
    TEST_EXPECT_EQ(top[0], (u64)58,
        "control: spliced in place, the target walks from the handle's own "
        "member (uL)");
    TEST_EXPECT_EQ(top[1], (u64)49,
        "served: a link found through the handle's union resolves from the "
        "member that holds it (uR)");
    TEST_EXPECT_EQ(deep[0], (u64)58,
        "control: the '..' rebuild restarts at the handle and lands in uL");
    TEST_EXPECT_EQ(deep[1], (u64)49,
        "served: below a member reached through the handle, the anchor is that "
        "member's root (uR)");
    TEST_EXPECT_EQ(live_after, live_before,
                   "a handle-based served expansion leaks no Spoor");
}

// A served link in the directory that a union covers: its tree is that directory and not the
// union that stands on it, where the caller's own uL is asked first. From the root, and from the
// directory held since before the mount.
void test_stalk_served_covered_member(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *ul = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *pt = root ? stalk(&p, root, "uR", 2, STALK_MOUNT, 0) : NULL;
    int ok = ul && pt && mount(p.territory, ul, pt, MBEFORE) == 0;
    static const char *const path[3] = { "ln", "sub/ln2", "lnout" };
    static const char *const from_root[3] = { "uR/ln", "uR/sub/ln2", "uR/lnout" };
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    s64 got[2][2][3];
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        for (int k = 0; k < 2; k++)
            for (int i = 0; i < 3; i++) {
                const char *name = k ? path[i] : from_root[i];
                int e = 0;
                struct Spoor *q = ok ? stalk_err(&p, k ? pt : root, name, served_len(name), STALK_OPEN, 0, &e) : NULL;
                got[on][k][i] = q ? (s64)q->qid.path : -(s64)e;
                if (q) spoor_clunk(q);
            }
    }
    // A link that ends at the top of its tree leads to that directory itself: to walk to, to open,
    // to take a name out of and to make one in, and from a handle on it. uL, which stands before it,
    // has no place there, and the union takes no creates.
    static const char *const end[] = { "here", "sub/top", "slash", "here/sub/..", "here/.", "sub/top/here/" };
    static const char *const end_root[] = { "uR/here", "uR/sub/top", "uR/slash", "uR/here/sub/..", "uR/here/.",
                                            "uR/sub/top/here/" };
    const char *why = NULL;
    for (int k = 0; k < 2 && ok; k++)
        for (u32 i = 0; i < sizeof(end) / sizeof(end[0]) && !why; i++) {
            const char *name = k ? end[i] : end_root[i];
            struct Spoor *from = k ? pt : root;
            const u64 len = served_len(name);
            static const int how[4] = { STALK_WALK, STALK_OPEN, STALK_CREATE, STALK_REMOVE };
            for (int m = 0; m < 4 && !why; m++) {
                int e = 0;
                bool up = false;
                struct Spoor *q = how[m] == STALK_REMOVE ? stalk_remove_parent(&p, from, name, len, &e, &up)
                                                         : stalk_err(&p, from, name, len, how[m], 0, &e);
                if (!q || q->qid.path != 48 || q->union_snap || up) why = name;
                struct Spoor *in  = !why && m == 0 ? stalk_err(&p, q, "secret", 6, STALK_OPEN, 0, &e) : NULL;
                struct Spoor *not = !why && m == 0 ? stalk_err(&p, q, "uonly", 5, STALK_OPEN, 0, &e) : NULL;
                if (!why && m == 0 && (!in || in->qid.path != 49 || not)) why = "a handle on where it leads";
                if (!why && m == 0 && mount(p.territory, ul, q, MREPL) != -5) why = "a mount there";
                struct Spoor *all[] = { in, not, q };
                for (int j = 0; j < 3; j++) if (all[j]) spoor_clunk(all[j]);
            }
        }
    // It has no name of its own there, so it is no working directory.
    char landed[32];
    u32  nlen = 0;
    int  le = 0;
    struct Spoor *cd = ok ? stalk_landed(&p, root, "/uR/here", 8, &le, landed, sizeof(landed), &nlen) : NULL;
    bool stood = cd != NULL;
    if (cd) spoor_clunk(cd);
    g_fix_remote_on = false;
    int oe = 0;
    struct Spoor *local = ok ? stalk_err(&p, root, "uR/here", 7, STALK_WALK, 0, &oe) : NULL;
    s64 at_local = local ? (s64)local->qid.path : -(s64)oe;
    if (local) spoor_clunk(local);
    g_fix_remote_on = true;
    // Nor when uR comes first and the name, /uR, leads to the same directory: with uL behind it.
    int le2 = 0, le3 = 0;
    ok = ok && unmount(p.territory, pt) == 0 && mount(p.territory, ul, pt, MAFTER) == 0;
    cd = ok ? stalk_landed(&p, root, "/uR/here", 8, &le2, landed, sizeof(landed), &nlen) : NULL;
    bool stood_first = cd != NULL;
    if (cd) spoor_clunk(cd);
    cd = ok ? stalk_landed(&p, root, "/uR", 3, &le3, landed, sizeof(landed), &nlen) : NULL;
    bool on_union = cd && cd->qid.path == 48 && cd->union_snap;
    if (cd) spoor_clunk(cd);
    // Where uR is mounted alone at smnt, the top that a link leads to is a place like any other.
    struct Spoor *sm = ok ? stalk(&p, root, "smnt", 4, STALK_MOUNT, 0) : NULL;
    while (ok && unmount(p.territory, pt) == 0) { }
    bool top_ok = sm && mount(p.territory, pt, sm, MREPL) == 0;
    int te = 0;
    struct Spoor *top = top_ok ? stalk_err(&p, root, "smnt/here", 9, STALK_WALK, 0, &te) : NULL;
    int top_mount = top && top->qid.path == 48 ? mount(p.territory, ul, top, MREPL) : -99;
    if (top) spoor_clunk(top);
    if (sm) spoor_clunk(sm);
    g_fix_remote_on = false;
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    if (p.territory) territory_unref(p.territory);
    if (ul) spoor_clunk(ul);
    if (pt) spoor_clunk(pt);
    if (root) spoor_unref(root);

    TEST_ASSERT(ok, "uL before uR's own files, at uR");
    TEST_EXPECT_EQ(at_local, (s64)57, "control: a local link to `.` leads to the union, uL first");
    TEST_ASSERT(why == NULL, why);
    TEST_ASSERT(!stood && le == T_E_INVAL, "nobody can stand there by that name");
    TEST_ASSERT(on_union, "control: the union itself is a working directory");
    TEST_ASSERT(!stood_first && le2 == T_E_INVAL, "nor there when the name leads to the union that begins with it");
    TEST_EXPECT_EQ(top_mount, 0, "a mount on an export's own top, reached by a link");
    for (int k = 0; k < 2; k++) {
        TEST_EXPECT_EQ(got[0][k][0], (s64)58, "control: a local link's target is looked up in the union, uL first");
        TEST_EXPECT_EQ(got[0][k][1], (s64)58, "control: and so is that of one below");
        TEST_EXPECT_EQ(got[0][k][2], (s64)63, "control: an absolute one at the caller's root");
        TEST_EXPECT_EQ(got[1][k][0], (s64)49, "served: in uR, which holds the link");
        TEST_EXPECT_EQ(got[1][k][1], (s64)49, "served: and so is that of one below");
        TEST_EXPECT_EQ(got[1][k][2], (s64)-T_E_NOENT, "served: an absolute one in uR too, which has no such name");
    }
    TEST_EXPECT_EQ(live_after, live_before, "no Spoor is left");
}

static void served_fail_walk0(struct Spoor *c) {
    (void)c;
    g_fix_walk0_fail = true;
}

// A step from a union handle after `..`, onto a served link: [uR, uL] at supt, so the handle's
// own member is uR, which holds the links. While the union stands the step goes through it, and
// the link's tree is the member that holds it. When it is gone the handle is uR alone, with no
// crossing on the trail: the link anchors at the BASE, in its walkable form. Either way
// `lnout -> /uonly` finds nothing, for only the LOCAL member holds that name. A session that dies
// after the readlink then fails the clone that an anchor is made with, which must read as the
// failure it is. Only the base makes one: a member is held since the step, or lent when it is
// looked for again (`sub/ln2`).
struct popped {
    u64 out_q[2], held_q, below_q, clone_q, none_q;
    int out_e[2], out_rl[2], clone_e;
    bool clone_hit, none_hit;
};
static u64 popped_clone_fails(struct Proc *p, struct Spoor *h, const char *path, int *e, bool *hit) {
    g_fix_readlink_hook = served_fail_walk0;
    struct Spoor *q = stalk_err(p, h, path, served_len(path), STALK_WALK, 0, e);
    g_fix_readlink_hook = NULL;
    *hit = g_fix_walk0_fail;
    g_fix_walk0_fail = false;
    u64 at = q ? (u64)q->qid.path : (u64)-1;
    if (q) spoor_clunk(q);
    return at;
}
static struct popped served_popped(struct Proc *p, struct Spoor *h) {
    struct popped r = { 0 };
    struct Spoor *q;
    for (int on = 0; on < 2; on++) {
        g_fix_remote_on = (on == 1);
        g_fix_readlink_calls = 0;
        q = stalk_err(p, h, "sub/../lnout", 12, STALK_OPEN, 0, &r.out_e[on]);
        r.out_q[on]  = q ? (u64)q->qid.path : (u64)-1;
        r.out_rl[on] = g_fix_readlink_calls;
        if (q) spoor_clunk(q);
    }
    // One variable away (the target): the same step resolves a name the member holds.
    q = stalk(p, h, "sub/../ln", 9, STALK_OPEN, 0);
    r.held_q = q ? (u64)q->qid.path : (u64)-1;
    if (q) spoor_clunk(q);
    q = stalk(p, h, "sub/../sub/ln2", 14, STALK_WALK, 0);
    r.below_q = q ? (u64)q->qid.path : (u64)-1;
    if (q) spoor_clunk(q);
    int e = 0;
    r.clone_q = popped_clone_fails(p, h, "sub/../sub/ln2", &r.clone_e, &r.clone_hit);
    r.none_q  = popped_clone_fails(p, h, "sub/../ln", &e, &r.none_hit);
    g_fix_remote_on = false;
    return r;
}
void test_stalk_served_handle_popped(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *ul = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *ur = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0)  : NULL;
    struct Spoor *pt = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
    int ok = (ul && ur && pt) &&
             mount(p.territory, ur, pt, MBEFORE) == 0 &&
             mount(p.territory, ul, pt, MAFTER) == 0;
    struct Spoor *h = ok ? stalk(&p, root, "supt", 4, STALK_OPEN, 0) : NULL;
    bool tagged = h && h->union_snap != NULL;
    struct popped r[2] = { 0 };
    s64  other[2] = { 0, 0 };
    int  gone = 0;
    u64  live_before = spoor_total_allocated() - spoor_total_freed(), live_after = 0;
    for (int k = 0; k < 2 && tagged; k++) {
        if (k == 1) while (unmount(p.territory, pt) == 0) gone++;
        int e = 0;
        struct Spoor *q = stalk_err(&p, h, "sub/../uonly", 12, STALK_OPEN, 0, &e);
        other[k] = q ? (s64)q->qid.path : -(s64)e;
        if (q) spoor_clunk(q);
        r[k] = served_popped(&p, h);
        if (k == 0) live_after = spoor_total_allocated() - spoor_total_freed();
    }
    if (h) spoor_clunk(h);
    if (p.territory) territory_unref(p.territory);
    if (ul) spoor_clunk(ul);
    if (ur) spoor_clunk(ur);
    if (pt) spoor_clunk(pt);
    if (root) spoor_unref(root);

    TEST_ASSERT(ok, "union [uR, uL] at supt");
    TEST_ASSERT(tagged && gone == 2, "STALK_OPEN of the union is a union handle; then both leave");
    TEST_EXPECT_EQ(other[0], (s64)62, "premise: the step finds uL's uonly while the union stands");
    TEST_EXPECT_EQ(other[1], (s64)-T_E_NOENT, "premise: and not when it is gone");
    for (int k = 0; k < 2; k++) {
        TEST_EXPECT_EQ(r[k].out_q[0], (u64)63, "control: a local absolute link lands at the caller's root (qid 63)");
        TEST_EXPECT_EQ(r[k].out_rl[0], 1, "control: the link was followed");
        TEST_ASSERT(r[k].out_q[1] == (u64)-1, "served: resolved from uR alone, which holds no uonly -- neither the "
            "root's (63) nor the local member's (62)");
        TEST_EXPECT_EQ(r[k].out_e[1], T_E_NOENT, "served: the miss is ENOENT");
        TEST_EXPECT_EQ(r[k].out_rl[1], 1, "served: the link was followed");
        TEST_EXPECT_EQ(r[k].held_q, (u64)49, "served: the anchor resolves a name its member holds (uR's secret)");
        TEST_EXPECT_EQ(r[k].below_q, (u64)49, "control: the link below sub resolves while clones are made");
        TEST_ASSERT(r[k].clone_hit && r[k].none_hit, "the hook armed the clone failure");
    }
    TEST_EXPECT_EQ(r[0].none_q, (u64)49, "a link found through the union needs no clone: its member is held");
    TEST_EXPECT_EQ(r[0].clone_q, (u64)49, "nor does one below a directory of the union: the member is lent");
    TEST_ASSERT(r[1].clone_q == (u64)-1 && r[1].none_q == (u64)-1,
                "with the union gone both need the base's: a failed anchor clone fails the walk");
    TEST_EXPECT_EQ(r[1].clone_e, T_E_IO, "a failed anchor clone is T_E_IO, never the T_E_ACCES of a refusal");
    TEST_EXPECT_EQ(live_after, live_before, "a served expansion off a union handle leaks no Spoor");
}

// A served link is resolved in the tree it was read from, and a peer can change
// the namespace while it is read. [uL, uR] at supt; during the readlink the hook
// replaces the members with [uL, X]. X is the same uR (the control), or a uR that
// holds the same names and answers remote but is another session, one axis from the
// control: the nowa twin's (another Dev, the same devno) or a second attach of the
// same Dev with a devno of its own -- the only axis on which two dev9p sessions
// differ, since they share one Dev. `supt/ln` was found through the union, and its
// member is kept: the link's own session answers. `supt/sub/ln2` stands below a
// directory that was, and the member that holds that very directory is gone: the path
// is asked again, and X's session answers with X's link. Never one session's link
// with the other's file.
static struct Territory *g_swap_t;
static struct Spoor     *g_swap_pt, *g_swap_ul, *g_swap_x;
static int               g_swap_rc;
static bool              g_swap_done;

static void served_unmount_all(struct Territory *t, struct Spoor *pt) {
    for (int k = 0; k < 4 && unmount(t, pt) == 0; k++) { }
}

static u64               g_swap_at;      // the link whose reading the change falls into
static void served_swap_members(struct Spoor *c) {
    if (g_swap_done || !c || c->qid.path != g_swap_at) return;
    g_swap_done = true;
    served_unmount_all(g_swap_t, g_swap_pt);
    g_swap_rc = mount(g_swap_t, g_swap_ul, g_swap_pt, MBEFORE) |
                mount(g_swap_t, g_swap_x,  g_swap_pt, MAFTER);
}

void test_stalk_served_same_session(void) {
    struct Proc p;
    struct Spoor *root  = served_setup(&p, false);
    struct Spoor *nroot = fix_root_nowa();
    struct Spoor *sroot = fix_root();
    if (sroot) sroot->devno = spoor_next_devno();   // as dev9p's attach mints one
    struct Spoor *ul  = root  ? stalk(&p, root,  "uL", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *ur  = root  ? stalk(&p, root,  "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *nur = nroot ? stalk(&p, nroot, "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *sur = sroot ? stalk(&p, sroot, "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *pt  = root  ? stalk(&p, root,  "supt", 4, STALK_MOUNT, 0) : NULL;
    bool ok = ul && ur && nur && sur && pt;
    bool dc_only    = ok && nur->dc != ur->dc && nur->devno == ur->devno;
    bool devno_only = ok && sur->dc == ur->dc && sur->devno != ur->devno;
    struct Spoor *xs[3] = { ur, nur, sur };
    static const char *const path[2] = { "supt/ln", "supt/sub/ln2" };
    static const u64 link_at[2] = { 50, 52 };
    bool right[2][3] = { { false } }, swapped[2][3] = { { false } };
    int mrc[2][3], src[2][3];
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    g_fix_remote_on = true;
    for (int leg = 0; ok && leg < 6; leg++) {
        const int w = leg / 3, x = leg % 3;
        mrc[w][x] = mount(p.territory, ul, pt, MBEFORE) |
                    mount(p.territory, ur, pt, MAFTER);
        g_swap_t    = p.territory;
        g_swap_pt   = pt;
        g_swap_ul   = ul;
        g_swap_x    = xs[x];
        g_swap_at   = link_at[w];
        g_swap_rc   = -1;
        g_swap_done = false;
        g_fix_readlink_hook = served_swap_members;
        struct Spoor *q = stalk(&p, root, path[w], cross_len(path[w]), STALK_OPEN, 0);
        g_fix_readlink_hook = NULL;
        swapped[w][x] = g_swap_done;
        src[w][x]     = g_swap_rc;
        const struct Spoor *of = w == 0 ? ur : xs[x];
        right[w][x] = q && q->qid.path == 49 && q->dc == of->dc && q->devno == of->devno;
        if (q) spoor_clunk(q);
        served_unmount_all(p.territory, pt);
    }
    g_fix_remote_on = false;
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    if (p.territory) territory_unref(p.territory);
    if (ul)  spoor_clunk(ul);
    if (ur)  spoor_clunk(ur);
    if (nur) spoor_clunk(nur);
    if (sur) spoor_clunk(sur);
    if (pt)  spoor_clunk(pt);
    if (sroot) spoor_unref(sroot);
    if (nroot) spoor_unref(nroot);
    if (root)  spoor_unref(root);

    TEST_ASSERT(ok, "fixture: uL, uR, the twin's uR, a second attach's uR, supt");
    TEST_ASSERT(dc_only && devno_only,
        "premise: the twin's uR differs from uR in its Dev alone, the second "
        "attach's in its devno alone");
    for (int w = 0; w < 2; w++)
        for (int x = 0; x < 3; x++) {
            TEST_ASSERT(mrc[w][x] == 0, "union [uL, uR] at supt, each leg");
            TEST_ASSERT(swapped[w][x] && src[w][x] == 0, "the members were replaced while the link was read");
        }
    TEST_ASSERT(right[0][0] && right[1][0], "control: the same member again");
    TEST_ASSERT(right[0][1] && right[0][2], "a link found through the union: the session it was found in");
    TEST_ASSERT(right[1][1], "below a directory that is gone: another Dev's member answers, link and file");
    TEST_ASSERT(right[1][2], "below a directory that is gone: another attach's member answers, link and file");
    TEST_EXPECT_EQ(live_after, live_before,
                   "no expansion leaks a Spoor");
}

// A path that starts in a served tree has no crossing before its first link, and the link's
// anchor is the start itself, which the caller goes on using. A peer that mounts there while
// the link is read must not leave it marked as a union's own directory: what is mounted there
// would be hidden from everybody who holds it.
static void served_mount_on_start(struct Spoor *c) {
    (void)c;
    if (g_swap_done) return;
    g_swap_done = true;
    g_swap_rc = mount(g_swap_t, g_swap_x, g_swap_pt, MBEFORE);
}
void test_stalk_served_start_keeps_its_mounts(void) {
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *srv  = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *um1  = root ? stalk(&p, root, "um1", 3, STALK_WALK, 0) : NULL;
    s64 link = 0, later = 0, before = 0;
    g_swap_done = false; g_swap_rc = -1;
    if (srv && um1) {
        g_fix_remote_on = true;
        before = comes_to(&p, srv, "only1", STALK_WALK);
        g_swap_t = p.territory; g_swap_pt = srv; g_swap_x = um1;
        g_fix_readlink_hook = served_mount_on_start;
        link = comes_to(&p, srv, "ln", STALK_WALK);
        g_fix_readlink_hook = NULL;
        later = comes_to(&p, srv, "only1", STALK_WALK);
        g_fix_remote_on = false;
    }
    if (p.territory) territory_unref(p.territory);
    if (srv)  spoor_clunk(srv);
    if (um1)  spoor_clunk(um1);
    if (root) spoor_unref(root);
    TEST_ASSERT(g_swap_done && g_swap_rc == 0, "um1 was mounted on the start while the link was read");
    TEST_EXPECT_EQ(before, -(s64)T_E_NOENT, "control: srv has no only1");
    TEST_EXPECT_EQ(link, 38, "the link leads to srv's own file");
    TEST_EXPECT_EQ(later, 24, "and what is mounted on the start is found from it");
}

// =============================================================================
// #50: SYS_OPEN_CREATE over the fixture (VIVARIUM.md section 6.24; scripture
// b417b307). These drive sys_open_create_kpath_for_proc -- the kernel core
// under the native handler AND the phenotype openat/mkdirat shells -- over the
// REAL resolver: the cwd join, containment, X-search/A-2d, and the lexical
// leaf rows. The EEXIST-exact + bounded-retry legs live in test_dev9p.c (the
// loopback's errno channel is dev9p-private; the fixture's create-fail is the
// generic -1 by design).
// =============================================================================

// One heap Proc with a Territory rooted in the fixture + a cwd. proc_free
// tears the whole thing down (handles -> clunks; territory_unref -> root).
static struct Proc *ocp_proc(const char *dot) {
    struct Proc *p = proc_alloc();
    if (!p) return NULL;
    p->principal_id = PRINCIPAL_SYSTEM;   // fixnode owner: A-2d owner bits
    p->primary_gid  = GID_SYSTEM;
    p->caps         = CAP_NONE;
    p->territory    = territory_alloc();
    if (!p->territory) { p->state = PROC_STATE_ZOMBIE; proc_free(p); return NULL; }
    p->territory->root_spoor = fix_root();   // territory owns this ref
    if (dot && territory_setdot(p->territory, dot) != 0) {
        p->state = PROC_STATE_ZOMBIE; proc_free(p); return NULL;
    }
    return p;
}

static void ocp_teardown(struct Proc *p) {
    p->state = PROC_STATE_ZOMBIE;
    proc_free(p);
}

// THE blocker-3 regression (VIVARIUM.md 6.20 Correction 1, third blocker): a
// RELATIVE create through FROM_ROOT must land in the CWD, not the Territory
// root. SYS_WALK_CREATE's identical-looking sentinel resolves at the ROOT
// with no join -- the silent wrong-directory hazard the shared join helper
// closes. Non-vacuous: re-pointing the create core at a joinless resolve
// lands the file at qid 0 and this fails.
void test_stalk_open_create_cwd_parity(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/a");
    TEST_ASSERT(p != NULL, "proc + territory + cwd=/a");

    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "newfile", 7, 1 /*OWRITE*/, 0644);
    TEST_ASSERT(fd >= 0, "relative create succeeds");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)1,
                   "create landed in the CWD (/a, qid 1), NOT the root (qid 0)");

    // The same call with an ABSOLUTE path ignores the cwd (SYS_OPEN parity).
    s64 fd2 = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                             "/rootfile", 9, 1, 0644);
    TEST_ASSERT(fd2 >= 0, "absolute create succeeds");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)0,
                   "absolute create landed at the root, cwd ignored");
    ocp_teardown(p);
}

// The open-if-present half + create-RPC economy: the second O_CREAT (no EXCL)
// of an existing leaf OPENS it -- no second create call, no second overlay
// entry. Then OEXCL on the same leaf fails and creates nothing (exclusivity;
// the -T_E_EXIST-exact assertion is the loopback test's).
void test_stalk_open_create_open_if_present(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc(NULL);
    TEST_ASSERT(p != NULL, "proc");

    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "/a/deep/fresh", 13, 1, 0644);
    TEST_ASSERT(fd >= 0, "create the absent leaf");
    TEST_EXPECT_EQ((u64)g_fix_create_calls, (u64)1, "one create call");

    s64 fd2 = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                             "/a/deep/fresh", 13, 1, 0644);
    TEST_ASSERT(fd2 >= 0, "O_CREAT on the existing leaf OPENS it");
    TEST_EXPECT_EQ((u64)g_fix_create_calls, (u64)1,
                   "open-first: the present case pays NO create call");
    TEST_EXPECT_EQ((u64)g_fixmade_n, (u64)1, "no duplicate node");

    s64 fd3 = sys_open_create_kpath_for_proc(
        p, SYS_WALK_OPEN_FROM_ROOT, "/a/deep/fresh", 13,
        1 | SYS_WALK_OPEN_OEXCL, 0644);
    TEST_ASSERT(fd3 < 0, "OEXCL on an existing leaf fails");
    TEST_EXPECT_EQ((u64)g_fixmade_n, (u64)1, "OEXCL created nothing");
    ocp_teardown(p);
}

// mkdir-by-path (DMDIR = the exclusive arm) + the created dir is REAL to the
// resolver: a file then creates INSIDE it (X-search + QTDIR + A-2d all read
// the overlay node's stat).
void test_stalk_open_create_mkdir_and_nest(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc(NULL);
    TEST_ASSERT(p != NULL, "proc");

    s64 dfd = sys_open_create_kpath_for_proc(
        p, SYS_WALK_OPEN_FROM_ROOT, "/a/subdir", 9,
        0 /*OREAD*/, (u64)SYS_WALK_CREATE_DMDIR | 0755);
    TEST_ASSERT(dfd >= 0, "mkdir /a/subdir");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)1, "dir created under /a");

    s64 ffd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                             "/a/subdir/inner", 15, 1, 0600);
    TEST_ASSERT(ffd >= 0, "create a file INSIDE the created dir");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)FIXMADE_BASE,
                   "the new dir (first overlay qid) is the parent");

    s64 again = sys_open_create_kpath_for_proc(
        p, SYS_WALK_OPEN_FROM_ROOT, "/a/subdir", 9,
        0, (u64)SYS_WALK_CREATE_DMDIR | 0755);
    TEST_ASSERT(again < 0, "mkdir of an existing dir fails (create-only)");
    ocp_teardown(p);
}

// The lexical leaf rows (Linux open_last_lookups / filename_create parity) +
// the omode envelope. All answered BEFORE any resolution -- no overlay entry
// may appear.
void test_stalk_open_create_leaf_rows(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc(NULL);
    TEST_ASSERT(p != NULL, "proc");
    struct { const char *path; u64 len; u64 omode; u64 perm; s64 want; const char *why; } rows[] = {
        { "/a/f/",  5, 1, 0644, -(s64)T_E_ISDIR, "trailing slash on a FILE create" },
        { "/a/.",   4, 1, 0644, -(s64)T_E_ISDIR, "dot leaf on a FILE create" },
        { "/a/..",  5, 1, 0644, -(s64)T_E_ISDIR, "dotdot leaf on a FILE create" },
        { "/",      1, 1, 0644, -(s64)T_E_ISDIR, "root leaf on a FILE create" },
        { "/a/.",   4, 0, (u64)SYS_WALK_CREATE_DMDIR | 0755, -(s64)T_E_EXIST,
          "mkdir(.) answers EEXIST (Linux filename_create)" },
        { "/",      1, 0, (u64)SYS_WALK_CREATE_DMDIR | 0755, -(s64)T_E_EXIST,
          "mkdir(/) answers EEXIST" },
        { "/nosuch/.", 9, 0, (u64)SYS_WALK_CREATE_DMDIR | 0755, -(s64)T_E_NOENT,
          "a missing parent is reported before the dot leaf" },
        { "",       0, 1, 0644, -(s64)T_E_NOENT, "an empty path" },
        { "/a/x",   4, 1 | 0x80 /*OPATH*/, 0644, -(s64)T_E_INVAL,
          "OPATH is rejected (a navigation handle cannot want creation)" },
        { "/a/x",   4, 1 | 0x8 /*stray bit*/, 0644, -(s64)T_E_INVAL,
          "an omode bit outside the mask is rejected" },
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        s64 rc = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                                rows[i].path, rows[i].len,
                                                rows[i].omode, rows[i].perm);
        TEST_EXPECT_EQ((u64)rc, (u64)rows[i].want, rows[i].why);
    }
    TEST_EXPECT_EQ((u64)g_fixmade_n, (u64)0, "no row created anything");
    TEST_EXPECT_EQ((u64)g_fix_create_calls, (u64)0, "no row reached create");
    ocp_teardown(p);
}

// Containment (I-28, inherited from stalk) + the denial rows: '..' clamps at
// the Territory root; a no-X parent answers ACCES; a missing prefix NOENT;
// mkdir("d/") strips the slash (legal); NOFOLLOW on a final symlink answers
// LOOP and creates nothing; a DANGLING final symlink + O_CREAT fails loudly
// and creates nothing (the documented degradation: Linux would create the
// TARGET; we refuse rather than silently creating the wrong thing).
void test_stalk_open_create_containment_and_denials(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc");

    s64 fd = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "../../esc", 9, 1, 0644);
    TEST_ASSERT(fd >= 0, "'..' spam resolves (clamped), create succeeds");
    TEST_EXPECT_EQ(g_fix_create_last_parent, (u64)0,
                   "clamped at the Territory root -- no escape (I-28)");

    s64 rc = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                            "/nox/inside", 11, 1, 0644);
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_ACCES,
                   "create into a no-X/no-W dir answers ACCES (A-2d)");

    rc = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                        "/nosuch/f", 9, 1, 0644);
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_NOENT,
                   "a missing prefix answers NOENT");

    s64 dfd = sys_open_create_kpath_for_proc(
        p, SYS_WALK_OPEN_FROM_ROOT, "/a/dslash/", 10,
        0, (u64)SYS_WALK_CREATE_DMDIR | 0755);
    TEST_ASSERT(dfd >= 0, "mkdir('d/') strips the trailing slash (legal)");

    int made_before = g_fixmade_n;
    rc = sys_open_create_kpath_for_proc(
        p, SYS_WALK_OPEN_FROM_ROOT, "/lnb", 4,
        1 | SYS_WALK_OPEN_NOFOLLOW, 0644);
    TEST_EXPECT_EQ((u64)rc, (u64)(s64)-T_E_LOOP,
                   "NOFOLLOW + a final symlink answers LOOP, never creates");
    rc = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                        "/lndead", 7, 1, 0644);
    TEST_ASSERT(rc < 0, "O_CREAT through a DANGLING final symlink fails LOUDLY");
    TEST_EXPECT_EQ((u64)g_fixmade_n, (u64)made_before,
                   "neither symlink row created anything");
    ocp_teardown(p);
}

// A whole path in place of a directory handle and a name (IDENTITY-DESIGN 9.3.1).
// `dir` is the qid of the directory the server is asked in, or NOT_ASKED.
#define RMDIR     SYS_UNLINK_REMOVEDIR

static u64 mut_len(const char *z) {
    u64 n = 0;
    while (z[n] != '\0') n++;
    return n;
}

void test_stalk_path_unlink(void) {
    struct Proc *p = ocp_proc("/a");
    TEST_ASSERT(p != NULL, "proc + cwd=/a");
    struct { const char *path; u32 flags; s64 want; u64 dir; const char *name; const char *why; } rows[] = {
        { "b",            0, 0, 1, "b",    "a relative path starts at the cwd" },
        { "/a/deep/leaf", 0, 0, 3, "leaf", "an absolute path of three components" },
        { "/lndir/leaf",  0, 0, 3, "leaf", "a link in the prefix is followed" },
        { "/lnb",         0, 0, 0, "lnb",  "a final link is removed, not followed" },
        { "../../xfile",  0, 0, 0, "xfile", "'..' stops at the root (I-28)" },
        { "/a/deep",      0, -(s64)T_E_ISDIR,  1, "deep", "unlink of a directory: the server's answer" },
        { "/a/deep",  RMDIR, 0, 1, "deep", "rmdir" },
        { "/a/deep/", RMDIR, 0, 1, "deep", "rmdir with an ending slash" },
        { "/a/b/",    RMDIR, -(s64)T_E_NOTDIR, 1, "b", "rmdir of a file: the server's answer" },
        { "/a/deep/",     0, -(s64)T_E_ISDIR,  NOT_ASKED, "", "unlink(dir/)" },
        { "/a/b/",        0, -(s64)T_E_NOTDIR, NOT_ASKED, "", "unlink(file/) removes nothing" },
        { "/a/nosuch/",   0, -(s64)T_E_NOENT,  NOT_ASKED, "", "unlink(nothing/)" },
        { "/lndir/",      0, -(s64)T_E_NOTDIR, NOT_ASKED, "", "unlink(link to a directory/): the link is no directory" },
        { "/",            0, -(s64)T_E_ISDIR,  NOT_ASKED, "", "unlink(/)" },
        { "/",        RMDIR, -(s64)T_E_BUSY,   NOT_ASKED, "", "rmdir(/)" },
        { "/a/.",         0, -(s64)T_E_ISDIR,  NOT_ASKED, "", "unlink(.)" },
        { ".",        RMDIR, -(s64)T_E_INVAL,  NOT_ASKED, "", "rmdir(.)" },
        { "/a/..",        0, -(s64)T_E_ISDIR,  NOT_ASKED, "", "unlink(..)" },
        { "/a/..",    RMDIR, -(s64)T_E_NOTEMPTY, NOT_ASKED, "", "rmdir(..)" },
        { "/nosuch/.", RMDIR, -(s64)T_E_NOENT, NOT_ASKED, "", "a missing parent comes before the dot" },
        { "/nosuch/x",    0, -(s64)T_E_NOENT,  NOT_ASKED, "", "a missing parent" },
        { "/a/b/x",       0, -(s64)T_E_NOTDIR, NOT_ASKED, "", "a file as the parent" },
        { "/nox/sekret",  0, -(s64)T_E_ACCES,  NOT_ASKED, "", "a parent the caller cannot search" },
        { "/nox/sekret/", 0, -(s64)T_E_ACCES,  NOT_ASKED, "", "the ending slash tells nothing about it either" },
        { "",             0, -(s64)T_E_NOENT,  NOT_ASKED, "", "an empty path" },
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fix_mut_clear();
        s64 rc = sys_unlink_kpath_for_proc(p, rows[i].path, mut_len(rows[i].path),
                                           rows[i].flags);
        TEST_EXPECT_EQ(rc, rows[i].want, rows[i].why);
        TEST_EXPECT_EQ(g_fix_mut.dir, rows[i].dir, rows[i].why);
        TEST_EXPECT_EQ(g_fix_mut.flags, rows[i].dir == NOT_ASKED ? 0u : rows[i].flags, rows[i].why);
        TEST_EXPECT_EQ(fix_streq(g_fix_mut.name, rows[i].name), true, rows[i].why);
    }
    ocp_teardown(p);
}

void test_stalk_path_rename(void) {
    struct Proc *p = ocp_proc("/a");
    TEST_ASSERT(p != NULL, "proc + cwd=/a");
    struct { const char *old, *new; s64 want; u64 dir, dir2; const char *n1, *n2, *why; } rows[] = {
        { "b", "deep/c",         0, 1, 3, "b", "c", "two relative paths, two parents" },
        { "/lnb", "/a/x",        0, 0, 1, "lnb", "x", "a final link is renamed, not followed" },
        { "/a/deep/", "/moved/", 0, 1, 0, "deep", "moved", "a directory may carry the slash on both sides" },
        { "/a/b/", "/x",  -(s64)T_E_NOTDIR, NOT_ASKED, 0, "", "", "a file may not, as the source" },
        { "/a/b", "/x/",  -(s64)T_E_NOTDIR, NOT_ASKED, 0, "", "", "nor on the destination" },
        { "/lndir/", "/x", -(s64)T_E_NOTDIR, NOT_ASKED, 0, "", "", "nor a link to a directory" },
        { "/nosuch/", "/x", -(s64)T_E_NOENT, NOT_ASKED, 0, "", "", "nothing there comes before the slash" },
        { "/a/.", "/x",   -(s64)T_E_BUSY,   NOT_ASKED, 0, "", "", "a dot source" },
        { "/a/b", "/a/..", -(s64)T_E_BUSY,  NOT_ASKED, 0, "", "", "a dotdot destination" },
        { "/", "/x",      -(s64)T_E_BUSY,   NOT_ASKED, 0, "", "", "the root" },
        { "/a/.", "/nosuch/y", -(s64)T_E_NOENT, NOT_ASKED, 0, "", "", "a missing parent comes before the dot" },
        { "/nosuch/y", "/x", -(s64)T_E_NOENT, NOT_ASKED, 0, "", "", "a missing source parent" },
        { "/a/b", "/nox/x", -(s64)T_E_ACCES, NOT_ASKED, 0, "", "", "a destination the caller cannot write" },
        { "/a/b", "",     -(s64)T_E_NOENT,  NOT_ASKED, 0, "", "", "an empty destination" },
    };
    for (unsigned i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
        fix_mut_clear();
        s64 rc = sys_rename_kpath_for_proc(p, rows[i].old, mut_len(rows[i].old),
                                           rows[i].new, mut_len(rows[i].new));
        TEST_EXPECT_EQ(rc, rows[i].want, rows[i].why);
        TEST_EXPECT_EQ(g_fix_mut.dir, rows[i].dir, rows[i].why);
        TEST_EXPECT_EQ(g_fix_mut.dir2, rows[i].dir2, rows[i].why);
        TEST_EXPECT_EQ(fix_streq(g_fix_mut.name, rows[i].n1), true, rows[i].why);
        TEST_EXPECT_EQ(fix_streq(g_fix_mut.name2, rows[i].n2), true, rows[i].why);
    }
    ocp_teardown(p);
}

// In a union a removal acts on the member that HOLDS the name; a rename whose two
// paths name one union stays in the source's member, and one that comes from
// elsewhere lands in the MCREATE member. Then another device over a directory: the
// answer is EXDEV, before the rule about the ending slash.
void test_stalk_path_names_in_unions_and_mounts(void) {
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc");
    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    struct Spoor *mp  = stalk(p, root, "loop", 4, STALK_MOUNT, 0);
    struct Spoor *other = fix_root_nowa();
    if (other) other->devno = spoor_next_devno();
    int m1 = um1 && pt ? mount(p->territory, um1, pt, MBEFORE | MCREATE) : -1;
    int m2 = um2 && pt ? mount(p->territory, um2, pt, MAFTER) : -1;
    int m3 = mp && other ? mount(p->territory, other, mp, MREPL) : -1;
    if (um1) spoor_clunk(um1);
    if (um2) spoor_clunk(um2);
    if (pt) spoor_clunk(pt);
    if (mp) spoor_clunk(mp);
    if (other) spoor_clunk(other);

    fix_mut_clear();
    s64 un = sys_unlink_kpath_for_proc(p, "/umpt/only2", 11, 0);
    u64 un_dir = g_fix_mut.dir;
    s64 gone = sys_unlink_kpath_for_proc(p, "/umpt/nosuch", 12, 0);
    fix_mut_clear();
    s64 in = sys_rename_kpath_for_proc(p, "/umpt/only2", 11, "/umpt/z", 7);
    struct fix_mut in_m = g_fix_mut;
    fix_mut_clear();
    s64 into = sys_rename_kpath_for_proc(p, "/a/b", 4, "/umpt/z", 7);
    struct fix_mut into_m = g_fix_mut;
    fix_mut_clear();
    s64 x  = sys_rename_kpath_for_proc(p, "/a/b", 4, "/loop/z", 7);
    s64 xs = sys_rename_kpath_for_proc(p, "/a/b/", 5, "/loop/z", 7);
    int x_calls = g_fix_mut.calls;
    ocp_teardown(p);

    TEST_EXPECT_EQ(m1 | m2 | m3, 0, "the union and the second device are mounted");
    TEST_EXPECT_EQ(un, (s64)0, "unlink in the union");
    TEST_EXPECT_EQ(un_dir, (u64)25, "in the member that holds the name (um2)");
    TEST_EXPECT_EQ(gone, -(s64)T_E_NOENT, "a name no member holds");
    TEST_EXPECT_EQ(in, (s64)0, "rename inside the union");
    TEST_EXPECT_EQ(in_m.dir, (u64)25, "from um2");
    TEST_EXPECT_EQ(in_m.dir2, (u64)25, "to um2, not to the MCREATE member");
    TEST_EXPECT_EQ(into, (s64)0, "rename into the union");
    TEST_EXPECT_EQ(into_m.dir, (u64)1, "from /a");
    TEST_EXPECT_EQ(into_m.dir2, (u64)22, "to the MCREATE member (um1)");
    TEST_EXPECT_EQ(x, -(s64)T_E_XDEV, "another device");
    TEST_EXPECT_EQ(xs, -(s64)T_E_XDEV, "another device, before the slash");
    TEST_EXPECT_EQ(x_calls, 0, "and no server was asked");
}

// What the calls by descriptor answer in a directory, for the names of umpt3, um1 and um2:
// the qid that is found, the directory that is changed, or a negated errno.
struct dir_calls { s64 open[4], made, gone[3], kept[2], into; };
static const char *const g_dir_names[4] = { "only1", "own", "only2", "nosuch" };

static s64 dir_walk(struct Proc *p, u64 dir, const char *name, u64 omode) {
    s64 fd = sys_walk_open_kname_for_proc(p, dir, name, mut_len(name), omode);
    struct Handle got = { 0 };
    if (fd < 0 || handle_get(p, (hidx_t)fd, &got) != 0) return fd < 0 ? fd : -1;
    s64 at = (s64)((struct Spoor *)got.obj)->qid.path;
    handle_put(&got);
    return handle_close(p, (hidx_t)fd) == 0 ? at : -1;
}

static struct dir_calls dir_ask(struct Proc *p, u64 dir, u64 from) {
    struct dir_calls r;
    for (int i = 0; i < 4; i++) r.open[i] = dir_walk(p, dir, g_dir_names[i], SYS_WALK_OPEN_OPATH);
    fixmade_reset();
    s64 fd = sys_walk_create_kname_for_proc(p, dir, "newfile", 7, 1 /*OWRITE*/, 0644);
    r.made = fd < 0 ? fd : (s64)g_fix_create_last_parent;
    if (fd >= 0) (void)handle_close(p, (hidx_t)fd);
    fixmade_reset();
    for (int i = 0; i < 3; i++) {
        fix_mut_clear();
        s64 rc = sys_unlink_kname_for_proc(p, dir, g_dir_names[i], mut_len(g_dir_names[i]), 0);
        r.gone[i] = rc < 0 ? rc : (s64)g_fix_mut.dir;
    }
    fix_mut_clear();
    s64 rc = sys_rename_kname_for_proc(p, dir, "own", 3, dir, "z", 1);
    r.kept[0] = rc < 0 ? rc : (s64)g_fix_mut.dir;
    r.kept[1] = rc < 0 ? rc : (s64)g_fix_mut.dir2;
    fix_mut_clear();
    rc = sys_rename_kname_for_proc(p, from, "b", 1, dir, "z", 1);
    r.into = rc < 0 ? rc : (s64)g_fix_mut.dir2;
    return r;
}

static bool dir_same(const struct dir_calls *a, const struct dir_calls *b) {
    const s64 *x = (const s64 *)a, *y = (const s64 *)b;
    for (u32 i = 0; i < sizeof(*a) / sizeof(*x); i++) if (x[i] != y[i]) return false;
    return true;
}

// The calls that take a directory by a descriptor and one name in it meet what is mounted on that
// directory, as a path from there does: whether the handle was taken before the mount or
// after it, and for the caller's root as well.
void test_stalk_by_descriptor_through_mounts(void) {
    enum { NO = -(int)T_E_NOENT, NOT = -(int)T_E_ACCES };
    static const struct { const char *why; struct dir_calls want; } state[] = {
        { "nothing mounted",             { { NO, 35, NO, NO }, 34,  { NO, 34, NO }, { 34, 34 }, 34 } },
        { "a union, um1 takes creates",  { { 24, 35, 27, NO }, 22,  { 22, 34, 25 }, { 34, 34 }, 22 } },
        { "a union that takes none",     { { 24, 35, 27, NO }, NOT, { 22, 34, 25 }, { 34, 34 }, NOT } },
        { "one directory in its place",  { { 24, NO, NO, NO }, 22,  { 22, NO, NO }, { NO, NO }, 22 } },
        { "all of them gone",            { { NO, 35, NO, NO }, 34,  { NO, 34, NO }, { 34, 34 }, 34 } },
    };
    enum { STATES = sizeof(state) / sizeof(state[0]) };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (int asroot = 0; asroot < 2 && !why; asroot++) {
        struct Proc *p = ocp_proc("/");
        struct Spoor *root = p ? p->territory->root_spoor : NULL;
        struct Spoor *um1 = p ? stalk(p, root, "um1", 3, STALK_WALK, 0) : NULL;
        struct Spoor *um2 = p ? stalk(p, root, "um2", 3, STALK_WALK, 0) : NULL;
        struct Spoor *pt = p ? stalk(p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
        struct Spoor *a = p ? stalk(p, root, "a", 1, STALK_WALK, 0) : NULL;
        struct Spoor *held = p ? stalk(p, root, "umpt3", 5, STALK_WALK, 0) : NULL;
        struct Spoor *top = root ? spoor_clone(root) : NULL;
        if (!um1 || !um2 || !pt || !a || !held || !top) why = "the directories";
        hidx_t from = why ? -1 : handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, a);
        if (from >= 0) a = NULL;
        hidx_t dir = why ? -1 : handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, held);
        if (dir >= 0) held = NULL;
        if (!why && (from < 0 || dir < 0)) why = "the handles";
        if (!why && asroot && territory_chroot(p->territory, pt) != 0) why = "the root";
        for (int s = 0; s < STATES && !why; s++) {
            struct Territory *t = p->territory;
            while (unmount(t, pt) == 0) { }
            bool ok = true;
            if (s == 1 || s == 2)
                ok = mount(t, um1, pt, MBEFORE | (s == 1 ? MCREATE : 0)) == 0 && mount(t, um2, pt, MAFTER) == 0;
            if (s == 3) ok = mount(t, um1, pt, MREPL) == 0;
            struct Spoor *now = ok ? stalk(p, top, "umpt3", 5, STALK_WALK, 0) : NULL;
            hidx_t after = now ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, now) : -1;
            if (now && after < 0) spoor_clunk(now);
            if (after < 0) { why = "the mounts"; break; }
            struct dir_calls first = dir_ask(p, asroot ? SYS_WALK_OPEN_FROM_ROOT : (u64)dir, (u64)from);
            struct dir_calls then  = dir_ask(p, (u64)after, (u64)from);
            (void)handle_close(p, after);
            if (!dir_same(&first, &state[s].want) || !dir_same(&then, &state[s].want)) why = state[s].why;
        }
        struct Spoor *all[] = { um1, um2, pt, a, held, top };
        for (int i = 0; i < 6; i++) if (all[i]) spoor_clunk(all[i]);
        if (p) ocp_teardown(p);
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// And a remove and a rename, whose directory is found first and the member that has the name afterwards.
// After each look at the table in turn the peer thread takes the whole union at umpt3 apart, makes one of
// the mount there with a new first member that takes creates, or mounts another directory in its place.
// Or it covers the directory that the rename stands in, or changes the root or the working directory.
// The two directories of a rename are of one moment: a file never goes from the one table's into the
// other's, and no refusal is the one's for a name that the other does not have. The slash at the
// end is of that moment too: it lets a directory be moved and never a file.
static s64 mut_asks(struct Proc *p, u64 dir, u64 from, int what) {
    s64 rc;
    fix_mut_clear();
    switch (what) {
    case 0:  rc = sys_unlink_kpath_for_proc(p, "/umpt3/shared", 13, 0); break;
    case 1:  rc = sys_unlink_kname_for_proc(p, dir, "shared", 6, 0); break;
    case 2:  rc = sys_rename_kpath_for_proc(p, "/umpt3/shared", 13, "/umpt3/z", 8); break;
    case 3:  rc = sys_rename_kpath_for_proc(p, "/a/b", 4, "/umpt3/z", 8); break;
    case 4:  rc = sys_rename_kname_for_proc(p, from, "b", 1, dir, "z", 1); break;
    case 5:  rc = sys_rename_kpath_for_proc(p, "/umpt3/only1", 12, "/umpt3/z", 8); break;
    case 6:  rc = sys_rename_kname_for_proc(p, dir, "only1", 5, dir, "z", 1); break;
    case 7:  rc = sys_rename_kpath_for_proc(p, "/umpt3/g/f", 10, "/umpt3/t/z", 10); break;
    case 8:  rc = sys_rename_kpath_for_proc(p, "/tfile/t/", 9, "/tfile/z", 8); break;
    case 9:
    case 10: rc = sys_rename_kpath_for_proc(p, "/xfile", 6, "/z", 2); break;
    default: rc = sys_rename_kpath_for_proc(p, "xfile", 5, "z", 1); break;
    }
    return rc != 0 ? rc : (s64)(g_fix_mut.dir2 << 8 | g_fix_mut.dir);
}
void test_stalk_union_changes_under_a_change(void) {
    enum { APART, JOINED, OTHER, COVERED, ROOT, PIVOT, DOT };
    static const struct { const char *why; s64 was, is; int change; } leg[] = {
        { "unlink by a path",                  22,            34,            APART },
        { "unlink by a handle",                22,            34,            APART },
        { "rename in the union",               22 << 8 | 22,  34 << 8 | 34,  APART },
        { "rename into it",                    22 << 8 | 1,   34 << 8 | 1,   APART },
        { "rename into it, by handles",        22 << 8 | 1,   34 << 8 | 1,   APART },
        { "rename where a union comes",        22 << 8 | 22,  22 << 8 | 22,  JOINED },
        { "rename where one comes, by handle", 22 << 8 | 22,  22 << 8 | 22,  JOINED },
        { "rename to where a file comes",      78 << 8 | 77,  -T_E_NOENT,    OTHER },
        { "a slash where a directory comes",   -T_E_NOTDIR,   76 << 8 | 76,  COVERED },
        { "rename under a new root",           0,             37 << 8 | 37,  ROOT },
        { "rename under a pivoted root",       0,             37 << 8 | 37,  PIVOT },
        { "rename in another directory",       0,             37 << 8 | 37,  DOT },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    struct Proc *p = ocp_proc("/");
    struct Spoor *root = p ? territory_root_ref(p->territory) : NULL;
    struct Spoor *um1 = p ? stalk(p, root, "um1", 3, STALK_WALK, 0) : NULL;
    struct Spoor *um2 = p ? stalk(p, root, "um2", 3, STALK_WALK, 0) : NULL;
    struct Spoor *tdir = p ? stalk(p, root, "tdir", 4, STALK_WALK, 0) : NULL;
    struct Spoor *tfile = p ? stalk(p, root, "tfile", 5, STALK_WALK, 0) : NULL;
    struct Spoor *srv = p ? stalk(p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *pt = p ? stalk(p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
    struct Spoor *cov = p ? stalk(p, root, "tfile", 5, STALK_MOUNT, 0) : NULL;
    const char *const taken[2] = { "umpt3", "a" };
    hidx_t h[2] = { -1, -1 };
    for (int i = 0; p && i < 2; i++) {
        struct Spoor *c = stalk(p, root, taken[i], mut_len(taken[i]), STALK_WALK, 0);
        h[i] = c ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, c) : -1;
        if (c && h[i] < 0) spoor_clunk(c);
    }
    if (!um1 || !um2 || !tdir || !tfile || !srv || !pt || !cov || h[0] < 0 || h[1] < 0) why = "the directories";
    for (int l = 0; l < (int)(sizeof(leg) / sizeof(leg[0])) && !why; l++) {
        bool acted = true;
        for (int at = -1; acted && !why; at++) {
            struct Territory *t = p->territory;
            const int change = leg[l].change;
            if (territory_chroot(t, root) != 0 || territory_setdot(t, "/") != 0) { why = "the root"; break; }
            while (unmount(t, pt) == 0) { }
            while (unmount(t, cov) == 0) { }
            if (mount(t, change == OTHER ? tdir : um1, pt, MREPL | MCREATE) != 0 ||
                (change == APART && mount(t, um2, pt, MAFTER) != 0)) { why = "the mounts"; break; }
            g_peer.t = t; g_peer.pt = change == COVERED ? cov : pt; g_peer.at = at; g_peer.seen = 0;
            g_peer.on = change == JOINED ? um2 : change == OTHER ? tfile : change == COVERED ? tdir : NULL;
            g_peer.how = change == JOINED ? MBEFORE | MCREATE : MREPL;
            g_peer.off = change == APART ? 2 : 0;
            g_peer.root = change == ROOT || change == PIVOT ? srv : NULL;
            g_peer.pivots = change == PIVOT;
            g_peer.dot = change == DOT ? "/srv" : NULL;
            if (at < 0) {
                if (mut_asks(p, (u64)h[0], (u64)h[1], l) != leg[l].was) why = leg[l].why;
                peer_acts();
                if (mut_asks(p, (u64)h[0], (u64)h[1], l) != leg[l].is)  why = leg[l].why;
                continue;
            }
            mount_look_hook_for_test(t, peer_looks);
            s64 got = mut_asks(p, (u64)h[0], (u64)h[1], l);
            mount_look_hook_for_test(NULL, NULL);
            acted = g_peer.seen > at;
            if (got != leg[l].was && got != leg[l].is) {
                uart_puts("    leg "); uart_putdec((u64)l); uart_puts(" look "); uart_putdec((u64)at);
                uart_puts(": "); uart_puthex64((u64)got); uart_puts("\n");
                why = leg[l].why;
            }
            if (at == 0 && !acted) why = "the peer never came";
            if (at > 60) why = "looks without an end";
        }
    }
    g_peer.root = NULL; g_peer.dot = NULL;
    for (int i = 0; i < 2; i++) if (h[i] >= 0) (void)handle_close(p, h[i]);
    struct Spoor *all[] = { um1, um2, tdir, tfile, srv, pt, cov };
    for (int i = 0; i < 7; i++) if (all[i]) spoor_clunk(all[i]);
    if (p) ocp_teardown(p);
    if (root) spoor_clunk(root);
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A peer thread that never rests, and calls that end all the same.
// Elsewhere: it binds or unbinds a directory that has nothing to do with the call at every look the call
// takes at the table. The call gives its answer, also when one change besides, after each look in turn, is
// of a directory that it stands in.
// In step: it takes what the call goes through away and puts it back, in rhythms of up to four
// looks until one makes the call give up. In the others it finds the one or the other.
enum { BUSY_LOOKS = 6000, RHYTHMS = 4 };        // past so many looks the peer rests, and the call has failed
static struct {
    struct Territory *t;
    struct Spoor *idle, *aside;                 // elsewhere: what is bound, and where
    struct Spoor *pt, *on, *second;             // the place that changes, its first member and its second
    int looks, at, period;                      // period 0: elsewhere
    u32 rhythm;
    bool there;
} g_busy;
static void busy_puts(bool there) {
    if (there == g_busy.there) return;
    g_busy.there = there;
    while (!there && unmount(g_busy.t, g_busy.pt) == 0) { }
    if (there) (void)mount(g_busy.t, g_busy.on, g_busy.pt, MREPL | (g_busy.second ? MCREATE : 0));
    if (there && g_busy.second) (void)mount(g_busy.t, g_busy.second, g_busy.pt, MAFTER);
}
static void busy_looks(struct Territory *t) {
    const int n = g_busy.looks++;
    if (n >= BUSY_LOOKS) return;
    if (g_busy.period) { busy_puts(g_busy.rhythm >> (n % g_busy.period) & 1u); return; }
    if (n & 1) (void)unmount(t, g_busy.aside);
    else       (void)mount(t, g_busy.idle, g_busy.aside, MREPL);
    if (n == g_busy.at) (void)mount(t, g_busy.on, g_busy.pt, MBEFORE | MCREATE);
}
static s64 busy_asks(struct Proc *p, struct Spoor *root, int what) {
    fix_mut_clear();
    s64 rc;
    switch (what) {
    case 0:  rc = sys_rename_kpath_for_proc(p, "/umpt3/only1", 12, "/umpt3/z", 8); break;
    case 1:  return sys_rename_kpath_for_proc(p, "/a/b", 4, "/nosuch/z", 9);
    case 2:  return comes_to(p, root, "supt/ln", LANDED);
    case 3:  return comes_to(p, root, "lnb", STALK_WALK);
    case 4:  return comes_to(p, root, "umpt3/shared", STALK_WALK);
    case 5:  return comes_to(p, root, "umpt3", STALK_CREATE);
    case 6:  return comes_to(p, root, "umpt3", STALK_OPEN);
    case 7:  rc = sys_unlink_kpath_for_proc(p, "/umpt3/shared", 13, 0); break;
    default: rc = sys_rename_kpath_for_proc(p, "/umpt3/shared", 13, "/umpt3/z", 8); break;
    }
    return rc != 0 ? rc : (s64)(g_fix_mut.dir2 << 8 | g_fix_mut.dir);
}
void test_stalk_a_call_ends_beside_a_busy_peer(void) {
    // is: with what changes there; was: without it. `gives_up`: in step.
    static const struct { const char *why; s64 was, is, gives_up; } leg[] = {
        { "a rename beside a busy peer",       22 << 8 | 22, 22 << 8 | 22, 0 },
        { "a refused rename beside one",       -T_E_NOENT,   -T_E_NOENT,   0 },
        { "a name that leads elsewhere",       -T_E_INVAL,   -T_E_INVAL,   0 },
        { "a link that is covered in step",    2,            9,              -T_E_LOOP },
        { "a union in step: a walk",           36,           23,             -T_E_LOOP },
        { "a union in step: a create",         34,           22,             -T_E_LOOP },
        { "a union in step: an open",          34,           22 | ON_UNION,  -T_E_LOOP },
        { "a union in step: an unlink",        34,           22,             -T_E_BUSY },
        // Whoever keeps step with the call can tear two of its turns alike: a directory of each table.
        { "a union in step: a rename",         34 << 8 | 34, 22 << 8 | 22,   -T_E_BUSY },
    };
    enum { ELSEWHERE = 2, FIRST_IN_STEP = 3, TORN = 8 };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    struct Proc *p = ocp_proc("/");
    struct Spoor *root = p ? territory_root_ref(p->territory) : NULL;
    static const char *const names[] = { "um1", "um2", "xfile", "uL", "uR", "a", "umpt3", "umpt", "supt", "lnb" };
    enum { UM1, UM2, XFILE, UL, UR, A, UMPT3, UMPT, SUPT, LNB, NNAMES };
    struct Spoor *s[NNAMES] = { NULL };
    for (int i = 0; root && i < NNAMES; i++)
        if (!(s[i] = stalk(p, root, names[i], mut_len(names[i]), i < UMPT3 ? STALK_WALK : STALK_MOUNT, 0))) why = "the directories";
    if (!root) why = "the proc";
    struct Territory *t = p ? p->territory : NULL;
    g_fix_remote_on = true;
    if (!why && (mount(t, s[UL], s[SUPT], MREPL) != 0 || mount(t, s[UR], s[SUPT], MAFTER) != 0)) why = "the union at supt";
    g_busy.t = t; g_busy.idle = s[A]; g_busy.aside = s[UMPT];
    for (int l = 0; l < (int)(sizeof(leg) / sizeof(leg[0])) && !why; l++) {
        const bool step = l >= FIRST_IN_STEP;
        const bool link = l == FIRST_IN_STEP;
        g_busy.pt     = step && link ? s[LNB] : s[UMPT3];
        g_busy.on     = !step ? s[UM2] : link ? s[XFILE] : s[UM1];
        g_busy.second = step && !link ? s[UM2] : NULL;
        bool gave_up = false, over = false;
        // Elsewhere, `turn` is the look after which the other change comes. In step it is the rhythm.
        for (int turn = step ? 2 : -1; !over && !why; turn++) {
            int period = 0;
            while (step && turn >> (period + 1)) period++;          // 1, then the rhythm's bits
            if (period > RHYTHMS) break;
            while (unmount(t, s[UMPT3]) == 0) { }
            while (unmount(t, s[UMPT]) == 0) { }
            while (unmount(t, s[LNB]) == 0) { }
            if (!step && mount(t, s[UM1], s[UMPT3], MREPL | MCREATE) != 0) { why = "the mount"; break; }
            g_busy.period = period; g_busy.rhythm = (u32)turn; g_busy.there = false;
            g_busy.at = step ? -1 : turn; g_busy.looks = 0;
            mount_look_hook_for_test(t, busy_looks);
            s64 got = busy_asks(p, root, l);
            mount_look_hook_for_test(NULL, NULL);
            gave_up = gave_up || (step && got == leg[l].gives_up);
            if (l == TORN && (got == (34 << 8 | 22) || got == (22 << 8 | 34))) got = leg[l].is;
            // A name that leads elsewhere takes every round there is, and never stands in what changes.
            over    = step ? gave_up : g_busy.looks <= turn || turn > (l == ELSEWHERE ? 8 : 200);
            if (g_busy.looks >= BUSY_LOOKS || g_busy.looks == 0 ||
                (got != leg[l].was && got != leg[l].is && !(step && got == leg[l].gives_up))) {
                uart_puts("    leg "); uart_putdec((u64)l); uart_puts(" turn "); uart_puthex64((u64)(s64)turn);
                uart_puts(" looks "); uart_putdec((u64)g_busy.looks);
                uart_puts(": "); uart_puthex64((u64)got); uart_puts("\n");
                why = leg[l].why;
            }
        }
        if (step && !gave_up && !why) { uart_puts("    leg "); uart_putdec((u64)l); uart_puts("\n"); why = "no rhythm kept step"; }
    }
    g_fix_remote_on = false;
    for (int i = 0; i < NNAMES; i++) if (s[i]) spoor_clunk(s[i]);
    if (p) ocp_teardown(p);
    if (root) spoor_clunk(root);
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// A directory whose server gives no fid to stand on it, but answers for the names in it (a
// session that is gone, for the point of a union, whose members are asked and not it). A change by
// a handle on a union asks nothing of the point. And it acts on the entry that the walk finds: a
// member that holds the name and gives no fid is the call's failure, never a later member's turn.
void test_stalk_a_change_takes_what_the_walk_finds(void) {
    enum { NO = -(int)T_E_NOENT, IO = -(int)T_E_IO };
    static const struct dir_calls point = { { 24, 35, 27, NO }, 22, { 22, IO, 25 }, { IO, IO }, 22 };
    static const struct dir_calls first = { { 24, 35, 27, NO }, IO, { IO, 34, 25 }, { 34, 34 }, IO };
    struct Proc *p = ocp_proc("/");
    struct Spoor *root = p ? p->territory->root_spoor : NULL;
    static const char *const names[] = { "um1", "um2", "a", "umpt3", "uR", "srv" };
    enum { UM1, UM2, A, BEFORE, UR, SRV, NNAMES };
    struct Spoor *s[NNAMES] = { NULL };
    bool ok = p != NULL;
    for (int i = 0; ok && i < NNAMES; i++) ok = (s[i] = stalk(p, root, names[i], mut_len(names[i]), STALK_WALK, 0)) != NULL;
    struct Spoor *pt = ok ? stalk(p, root, "umpt3", 5, STALK_MOUNT, 0) : NULL;
    ok = pt && mount(p->territory, s[UM1], pt, MBEFORE | MCREATE) == 0 && mount(p->territory, s[UM2], pt, MAFTER) == 0;
    struct Spoor *h = ok ? stalk(p, root, "umpt3", 5, STALK_WALK, 0) : NULL;
    hidx_t on = h ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, h) : -1;
    hidx_t before = ok ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, s[BEFORE]) : -1;
    hidx_t from = ok ? handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, s[A]) : -1;
    if (h && on < 0) spoor_clunk(h);
    if (before >= 0) s[BEFORE] = NULL;
    if (from >= 0) s[A] = NULL;
    ok = on >= 0 && before >= 0 && from >= 0;
    struct dir_calls got[4];
    s64 found = 0, gone = 0, link = 0;
    int asked = -1;
    for (int k = 0; ok && k < 4; k++) {
        g_fix_walk0_fail_qid = k < 2 ? 34 : 22; g_fix_walk0_fail_skip = 0;
        got[k] = dir_ask(p, (u64)(k & 1 ? on : before), (u64)from);
    }
    if (ok) {
        found = dir_walk(p, (u64)on, "shared", SYS_WALK_OPEN_OPATH);
        fix_mut_clear();
        gone  = sys_unlink_kname_for_proc(p, (u64)on, "shared", 6, 0);
        asked = g_fix_mut.calls;
        while (unmount(p->territory, pt) == 0) { }
        ok = mount(p->territory, s[UR], pt, MREPL) == 0 && mount(p->territory, s[SRV], pt, MAFTER) == 0;
        g_fix_walk0_fail_qid = 48; g_fix_walk0_fail_skip = 0;
        g_fix_remote_on = true;
        link = comes_to(p, root, "umpt3/sub/ln2", STALK_WALK);
        g_fix_remote_on = false;
    }
    g_fix_walk0_fail_qid = 0; g_fix_walk0_fail_skip = 0;
    if (on >= 0) (void)handle_close(p, on);
    if (before >= 0) (void)handle_close(p, before);
    if (from >= 0) (void)handle_close(p, from);
    for (int i = 0; i < NNAMES; i++) if (s[i]) spoor_clunk(s[i]);
    if (pt) spoor_clunk(pt);
    if (p) ocp_teardown(p);
    TEST_ASSERT(ok, "the union at umpt3, a handle on it and one from before");
    TEST_ASSERT(dir_same(&got[0], &point), "the directory under the union gives no fid: a handle from before it");
    TEST_ASSERT(dir_same(&got[1], &point), "and a handle on the union");
    TEST_ASSERT(dir_same(&got[2], &first), "the first member gives none: a handle from before");
    TEST_ASSERT(dir_same(&got[3], &first), "and a handle on the union");
    TEST_EXPECT_EQ(found, (s64)23, "the walk finds the first member's `shared`");
    TEST_EXPECT_EQ(gone, (s64)IO, "and its removal fails with that member");
    TEST_EXPECT_EQ(asked, 0, "no server was asked to remove another's");
    TEST_EXPECT_EQ(link, (s64)49, "a served link below such a member is read in its tree");
}

// A link with something mounted on it is not followed: the mount is what the path leads to. A peer
// thread unmounts it after each look at the table in turn, and then the path leads through the
// link: never to the link itself, and never to a refusal because it is no directory.
void test_stalk_a_link_under_a_mount(void) {
    enum { NO = -(int)T_E_NOENT, STAT = 101 };
    static const struct { const char *on, *src, *path; int amode; s64 was, is; } leg[] = {
        { "lnb",            "xfile", "lnb",            STALK_WALK,                   9,  2 },
        { "lnb",            "xfile", "lnb",            STALK_OPEN,                   9,  2 },
        { "lnb",            "xfile", "lnb",            STAT,                         9,  2 },
        { "lnb",            "xfile", "lnb",            STALK_WALK | STALK_NOFOLLOW,  9,  10 },
        { "a/deep/lnleaf",  "xfile", "a/deep/lnleaf",  STALK_WALK,                   9,  4 },
        { "a/deep/lnleaf",  "xfile", "a/deep/lnleaf",  STAT,                         9,  4 },
        { "lndir",          "um1",   "lndir/leaf",     STALK_WALK,                   NO, 4 },
        { "lndir",          "um1",   "lndir/only1",    STAT,                         24, NO },
        // The link is met behind another: with nothing walked before it, and with a prefix.
        { "lnb",            "xfile", "lnchain",        STALK_WALK,                   9,  2 },
        { "uR/sub/ln2",     "xfile", "uR/lnsub/ln2",   STALK_WALK,                   9,  49 },
        // What is mounted there is a link itself. That is the answer, and no reason to begin again.
        { "lndead",         "lnb",   "lndead",         STALK_WALK,                   10, NO },
    };
    const u64 live = spoor_total_allocated() - spoor_total_freed();
    const char *why = NULL;
    for (u32 i = 0; i < 2 * sizeof(leg) / sizeof(leg[0]) && !why; i++) {
        const u32 l = i / 2;
        bool acted = true;
        for (int at = -1; acted && !why; at++) {
            struct Proc p;
            mkproc_system(&p);
            p.territory = territory_alloc();
            struct Spoor *root = i & 1 ? fix_root_nowa() : fix_root();
            bool ok = root && p.territory;
            struct Spoor *pt  = ok ? stalk(&p, root, leg[l].on, cross_len(leg[l].on), STALK_MOUNT, 0) : NULL;
            struct Spoor *src = ok ? stalk(&p, root, leg[l].src, cross_len(leg[l].src), STALK_WALK | STALK_NOFOLLOW, 0) : NULL;
            if (!pt || !src || mount(p.territory, src, pt, MREPL) != 0) why = "the mount";
            g_peer.t = p.territory; g_peer.pt = pt; g_peer.on = NULL; g_peer.off = 1; g_peer.at = at; g_peer.seen = 0;
            for (int turn = 0; turn < (at < 0 ? 2 : 1) && !why; turn++) {
                if (turn == 1) peer_acts();
                if (at >= 0) mount_look_hook_for_test(p.territory, peer_looks);
                s64 got;
                if (leg[l].amode == STAT) {
                    struct t_stat st = { 0 };
                    int e = 0;
                    got = stalk_stat(&p, root, leg[l].path, cross_len(leg[l].path), 0, &st, &e) == 0 ? (s64)st.qid_path : -(s64)e;
                } else {
                    got = comes_to(&p, root, leg[l].path, leg[l].amode);
                }
                mount_look_hook_for_test(NULL, NULL);
                const bool right = at >= 0 ? got == leg[l].was || got == leg[l].is
                                           : got == (turn ? leg[l].is : leg[l].was);
                if (!right) {
                    uart_puts("    leg "); uart_putdec(l); uart_puts(" look "); uart_puthex64((u64)(s64)at);
                    uart_puts(": "); uart_puthex64((u64)got); uart_puts("\n");
                    why = leg[l].path;
                }
            }
            if (at >= 0) acted = g_peer.seen > at;
            if (at == 0 && !acted && !why) why = "the peer never came";
            if (at > 40) why = "looks without an end";
            if (pt) spoor_clunk(pt);
            if (src) spoor_clunk(src);
            if (p.territory) territory_unref(p.territory);
            if (root) spoor_unref(root);
        }
    }
    TEST_ASSERT(why == NULL, why);
    TEST_EXPECT_EQ(spoor_total_allocated() - spoor_total_freed(), live, "no Spoor is left");
}

// SYS_WALK_OPEN takes one component: no path, no `.` or `..`, no link followed, and its root is
// the root and not the working directory. It asks its handle for the right to read, a change
// for the right to write.
void test_stalk_walk_open_is_one_component(void) {
    struct Proc *p = ocp_proc("/a");
    TEST_ASSERT(p != NULL, "proc + cwd=/a");
    struct Spoor *root = p->territory->root_spoor;
    static const struct { const char *path; rights_t rights; } take[] = {
        { ".", RIGHT_READ }, { ".", RIGHT_WRITE }, { "xfile", RIGHT_READ | RIGHT_WRITE }, { "nox", RIGHT_READ },
    };
    u64 h[4] = { 0 };
    bool ok = true;
    for (int i = 0; i < 4; i++) {
        struct Spoor *c = stalk(p, root, take[i].path, mut_len(take[i].path), STALK_WALK, 0);
        hidx_t fd = c ? handle_alloc(p, KOBJ_SPOOR, take[i].rights, c) : -1;
        if (c && fd < 0) spoor_clunk(c);
        ok = ok && fd >= 0;
        h[i] = (u64)fd;
    }
    const u64 top = SYS_WALK_OPEN_FROM_ROOT, o = SYS_WALK_OPEN_OPATH;
    struct { u64 dir; const char *name; u64 omode; s64 want; const char *why; } rows[] = {
        { top,  "a",      o, 1,  "a name in the root" },
        { h[0], "a",      o, 1,  "and from a handle on it" },
        { h[0], "a",      0, 1,  "opened" },
        { top,  "b",      o, -(s64)T_E_NOENT,  "a name of the working directory is none of the root's" },
        { top,  "a/b",    o, -(s64)T_E_INVAL,  "a path" },
        { top,  "/a",     o, -(s64)T_E_INVAL,  "an absolute path" },
        { top,  ".",      o, -(s64)T_E_INVAL,  "." },
        { top,  "..",     o, -(s64)T_E_INVAL,  ".." },
        { top,  "",       o, -(s64)T_E_INVAL,  "no name" },
        { top,  "lnb",    o, 10, "a link with O_PATH is the link" },
        { top,  "lnb",    0, -(s64)T_E_LOOP,   "and is not followed without" },
        { h[1], "a",      o, -(s64)T_E_BADF,   "a handle without the right to read" },
        { h[2], "a",      o, -(s64)T_E_NOTDIR, "a file as the directory" },
        { h[3], "sekret", o, -(s64)T_E_ACCES,  "a directory the caller cannot search" },
        { 9999, "a",      o, -(s64)T_E_BADF,   "no handle" },
    };
    enum { ROWS = sizeof(rows) / sizeof(rows[0]) };
    s64 got[ROWS];
    for (u32 i = 0; i < ROWS; i++) got[i] = ok ? dir_walk(p, rows[i].dir, rows[i].name, rows[i].omode) : -1;
    s64 made = ok ? sys_walk_create_kname_for_proc(p, h[0], "newfile", 7, 1, 0644) : -1;
    s64 un = ok ? sys_unlink_kname_for_proc(p, h[0], "xfile", 5, 0) : -1;
    s64 rn = ok ? sys_rename_kname_for_proc(p, h[1], "xfile", 5, h[0], "z", 1) : -1;
    s64 dot = ok ? sys_unlink_kname_for_proc(p, h[1], "..", 2, 0) : -1;
    fix_mut_clear();
    s64 file = ok ? sys_unlink_kname_for_proc(p, h[2], "a", 1, 0) : -1;
    int asked = g_fix_mut.calls;
    s64 can = ok ? sys_unlink_kname_for_proc(p, h[1], "xfile", 5, 0) : -1;
    ocp_teardown(p);
    TEST_ASSERT(ok, "the handles");
    for (u32 i = 0; i < ROWS; i++) TEST_EXPECT_EQ(got[i], rows[i].want, rows[i].why);
    TEST_EXPECT_EQ(made, -(s64)T_E_BADF, "a create without the right to write");
    TEST_EXPECT_EQ(un, -(s64)T_E_BADF, "an unlink");
    TEST_EXPECT_EQ(rn, -(s64)T_E_BADF, "a rename into such a directory");
    TEST_EXPECT_EQ(dot, -(s64)T_E_INVAL, "`..` is no entry to remove");
    TEST_EXPECT_EQ(file, -(s64)T_E_NOTDIR, "nothing is removed from a file");
    TEST_EXPECT_EQ(asked, 0, "nor is its server asked");
    TEST_EXPECT_EQ(can, (s64)0, "control: with the right to write it is removed");
}

// What a path costs the kernel goes back at the end of its call and is no memory of the
// program's: at its limit it still makes, removes and renames by path, and through a link.
// With its bounce budget spent as well a link is refused, and a walk goes on one name at a
// time, of which its account is not told.
struct at_limit {
    struct Proc *p;
    struct MemoryAccount *a;
    bool full, quiet, walked, link;
    s64  made, un, rn, through, target;
    int  code, home, code_there;
    int  batched, single;
    u64  told_calls, told_walk, told_link;
};
static struct at_limit g_al;

static int al_spawn(struct Proc *p, const char *name, const char *cwd) {
    return sys_spawn_full_argv_cwd_for_proc(p, name, mut_len(name), NULL, 0u, 0u, NULL, 0u,
            CAP_NONE, 0u, false, 0u, 0u, NULL, 0u, NULL, 0u, 0u, 0u, cwd, (u32)mut_len(cwd), 0u);
}

static void al_program(void *arg) {
    (void)arg;
    struct at_limit *l = &g_al;
    struct Proc *self = current_thread()->proc, *p = l->p;
    struct Spoor *root = p->territory->root_spoor;
    const u64 dmdir = (u64)SYS_WALK_CREATE_DMDIR | 0755;
    test_proc_adopt(self, l->a);
    self->principal_id = 4242u;             // no exemption
    struct page *last = alloc_user_pages(0, 0, false);
    u64 t = l->a->refused;
    l->full  = last && !alloc_user_pages(0, 0, false) && l->a->refused == t + 1u;
    t = l->a->refused;
    l->quiet = !alloc_user_pages(0, KP_NOWAIT, false) && l->a->refused == t;

    g_fix_walkattrs_calls = 0;
    l->made    = sys_mkdir_kpath_for_proc(p, "/a/two", 6, dmdir);
    l->un      = sys_unlink_kpath_for_proc(p, "/a/b", 4, 0);
    l->rn      = sys_rename_kpath_for_proc(p, "/a/b", 4, "/a/c", 4);
    l->through = sys_unlink_kpath_for_proc(p, "/lndir/leaf", 11, 0);
    l->batched = g_fix_walkattrs_calls;
    // Each of these ends in its own refusal, past the block it needs.
    size_t size;
    l->target = sys_readlink_for_proc(p, "/lndir", 6, ~(u64)0 - PAGE_SIZE, 8);
    (void)exec_resolve_interp(p, "nosuch", 6, &size, &l->code);
    l->home       = al_spawn(p, "nosuch", "/nosuch");
    l->code_there = al_spawn(p, "nosuch", "/a");
    l->told_calls = l->a->refused - t;

    self->bounce_bytes = PROC_BOUNCE_MAX;
    g_fix_walkattrs_calls = 0;
    t = l->a->refused;
    struct Spoor *q = stalk(p, root, "a/deep/leaf", 11, STALK_WALK, 0);
    l->walked    = q != NULL;
    l->single    = g_fix_walkattrs_calls;
    l->told_walk = l->a->refused - t;
    if (q) spoor_clunk(q);
    t = l->a->refused;
    q = stalk(p, root, "lndir/leaf", 10, STALK_WALK, 0);
    l->link      = q != NULL;
    l->told_link = l->a->refused - t;
    if (q) spoor_clunk(q);
    self->bounce_bytes = 0;
    if (last) free_pages(last, 0);
    exits("ok");
}

void test_stalk_path_calls_at_a_memory_limit(void) {
    fixmade_reset();
    g_al = (struct at_limit){ .p = ocp_proc("/"), .a = account_child(account_root()) };
    u64 lim[ACCOUNT_CLASSES];
    for (unsigned c = 0; c < ACCOUNT_CLASSES; c++) lim[c] = ACCOUNT_LIMIT_NONE;
    lim[CLASS_ALLOC] = PAGE_SIZE;
    bool up = g_al.p && g_al.a && account_set_limits(g_al.a, lim) == 0;
    int status = -1, pid = up ? rfork(RFPROC, al_program, NULL) : -1;
    bool ran = pid > 0 && wait_pid(&status) == pid;
    u64 left = g_al.a ? account_used(g_al.a, CLASS_ALLOC) : 1u;
    if (g_al.a) account_unref(g_al.a);
    if (g_al.p) ocp_teardown(g_al.p);

    TEST_ASSERT(up && ran, "a program with one page");
    TEST_ASSERT(g_al.full, "premise: it has it, and is refused another");
    TEST_ASSERT(g_al.quiet, "who can do without is refused too, and nobody is told");
    TEST_EXPECT_EQ(g_al.made, (s64)0, "mkdir at the limit");
    TEST_EXPECT_EQ(g_al.un, (s64)0, "unlink");
    TEST_EXPECT_EQ(g_al.rn, (s64)0, "rename");
    TEST_EXPECT_EQ(g_al.through, (s64)0, "and through a link");
    TEST_ASSERT(g_al.batched > 0, "their walks go in runs");
    TEST_EXPECT_EQ(g_al.target, -(s64)T_E_FAULT, "a link is read, up to the caller's bad buffer");
    TEST_EXPECT_EQ(g_al.code, T_E_NOENT, "a program is looked for");
    TEST_EXPECT_EQ(g_al.home, -T_E_NOENT, "and the directory of a child");
    TEST_EXPECT_EQ(g_al.code_there, -T_E_NOENT, "and a program from there");
    TEST_EXPECT_EQ(g_al.told_calls, 0ull, "and the account is told of no refusal");
    TEST_ASSERT(g_al.walked && g_al.single == 0, "with the budget spent a walk goes name by name");
    TEST_EXPECT_EQ(g_al.told_walk, 0ull, "of which the account is not told either");
    TEST_ASSERT(!g_al.link && g_al.told_link == 1u, "CONTROL: what a link needs is refused once, and told");
    TEST_EXPECT_EQ(left, 0ull, "nothing is left on the account");
}

// The reason for the path form: with every handle in use a Proc can still remove,
// rename and make a directory. The control is the call that answers a handle.
void test_stalk_path_calls_need_no_handle(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc");
    int filled = 0;
    while (handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL) >= 0) filled++;
    u64 i0 = handle_table_installs(p);
    u64 dmdir = (u64)SYS_WALK_CREATE_DMDIR | 0755;
    s64 opened = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT,
                                                "/a/one", 6, 0, dmdir);
    s64 made = sys_mkdir_kpath_for_proc(p, "/a/two/", 7, dmdir);
    u64 made_in = g_fix_create_last_parent;
    s64 again = sys_mkdir_kpath_for_proc(p, "/a/two", 6, dmdir);
    s64 in = sys_mkdir_kpath_for_proc(p, "/a/two/in", 9, dmdir);
    s64 un = sys_unlink_kpath_for_proc(p, "/a/b", 4, 0);
    s64 rn = sys_rename_kpath_for_proc(p, "/a/b", 4, "/a/c", 4);
    s64 dot = sys_mkdir_kpath_for_proc(p, "/nosuch/.", 9, dmdir);
    s64 file = sys_mkdir_kpath_for_proc(p, "/a/three", 8, 0755);
    u64 installs = handle_table_installs(p) - i0;
    for (u32 i = 0, n = handle_table_span(p); i < n; i++) (void)handle_close(p, (hidx_t)i);
    ocp_teardown(p);

    TEST_EXPECT_EQ(filled > 0, true, "the fill took every free slot");
    TEST_EXPECT_EQ(opened, -(s64)T_E_MFILE, "control: a call that answers a handle is refused");
    TEST_EXPECT_EQ(made, (s64)0, "mkdir by path");
    TEST_EXPECT_EQ(made_in, (u64)1, "in /a");
    TEST_EXPECT_EQ(again < 0, true, "a second one by that name is refused");
    TEST_EXPECT_EQ(in, (s64)0, "and the first is a directory to make another in");
    TEST_EXPECT_EQ(un, (s64)0, "unlink by path");
    TEST_EXPECT_EQ(rn, (s64)0, "rename by path");
    TEST_EXPECT_EQ(dot, -(s64)T_E_NOENT, "mkdir(missing/.) names the missing parent");
    TEST_EXPECT_EQ(file, -(s64)T_E_INVAL, "without DMDIR it is not mkdir");
    TEST_EXPECT_EQ(installs, (u64)0, "nothing was installed");
}

// Too long, by the path and by its last component; one byte less is looked up.
void test_stalk_path_too_long(void) {
    struct Proc *p = ocp_proc("/a");
    TEST_ASSERT(p != NULL, "proc");
    static char buf[SYS_OPEN_PATH_MAX + 2];
    for (u64 i = 0; i < sizeof(buf); i++) buf[i] = 'n';
    buf[0] = '/';
    s64 path  = sys_unlink_kpath_for_proc(p, buf, SYS_OPEN_PATH_MAX + 1, 0);
    s64 name  = sys_unlink_kpath_for_proc(p, buf, SYS_WALK_OPEN_NAME_MAX + 2, 0);
    s64 fits  = sys_unlink_kpath_for_proc(p, buf, SYS_WALK_OPEN_NAME_MAX + 1, 0);
    s64 join  = sys_unlink_kpath_for_proc(p, buf + 1, SYS_OPEN_PATH_MAX, 0);
    s64 to    = sys_rename_kpath_for_proc(p, "b", 1, buf, SYS_WALK_OPEN_NAME_MAX + 2);
    s64 mk    = sys_mkdir_kpath_for_proc(p, buf, SYS_WALK_OPEN_NAME_MAX + 2,
                                         (u64)SYS_WALK_CREATE_DMDIR | 0755);
    ocp_teardown(p);

    TEST_EXPECT_EQ(path, -(s64)T_E_NAMETOOLONG, "a path over the bound");
    TEST_EXPECT_EQ(name, -(s64)T_E_NAMETOOLONG, "a name over the bound");
    TEST_EXPECT_EQ(fits, -(s64)T_E_NOENT, "the longest name is looked up");
    TEST_EXPECT_EQ(join, -(s64)T_E_NAMETOOLONG, "a relative path the cwd makes too long");
    TEST_EXPECT_EQ(to, -(s64)T_E_NAMETOOLONG, "a rename's destination");
    TEST_EXPECT_EQ(mk, -(s64)T_E_NAMETOOLONG, "mkdir");
}

// An existing name in a directory the caller may search but not write answers
// EEXIST from mkdir and an exclusive create, where it used to answer EACCES:
// the write check ran before existence was asked. The ABSENT name in the same
// directory is the control one variable away (still EACCES), and a directory
// the caller cannot SEARCH discloses nothing (EACCES for a name it holds).
void test_stalk_open_create_exists_before_access(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc");
    const u64 mk   = (u64)SYS_WALK_CREATE_DMDIR | 0755;
    const u64 excl = 1 | (u64)SYS_WALK_OPEN_OEXCL;
    u64 live_before = spoor_total_allocated() - spoor_total_freed();

    s64 m_dir  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/sub", 7, 0, mk);
    s64 m_file = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/kid", 7, 0, mk);
    s64 m_lnk  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/lnk", 7, 0, mk);
    s64 m_new  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/new", 7, 0, mk);
    s64 x_kid  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/kid", 7, excl, 0644);
    s64 x_new  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/new", 7, excl, 0644);
    s64 m_nox  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/nox/sekret", 11, 0, mk);
    s64 p_lnk  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/lnk", 7, 1, 0644);
    // A caught note in the probe's walk ends the create; the server's own EINTR is
    // that walk's refusal, and the name reads as absent.
    g_fix_walk_err_name = "kid";
    g_fix_walk_err_rc   = -T_E_INTR;
    g_fix_err_marks     = true;
    s64 n_kid  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/kid", 7, 0, mk);
    current_thread()->note_call_unwound = false;
    g_fix_err_marks     = false;
    s64 r_kid  = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/rx/kid", 7, 0, mk);
    g_fix_walk_err_name = NULL;
    g_fix_walk_err_rc   = 0;
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    int calls = g_fix_create_calls;
    ocp_teardown(p);

    TEST_EXPECT_EQ(m_dir,  -(s64)T_E_EXIST, "mkdir of an existing directory is EEXIST");
    TEST_EXPECT_EQ(m_file, -(s64)T_E_EXIST, "mkdir over an existing file is EEXIST");
    TEST_EXPECT_EQ(m_lnk,  -(s64)T_E_EXIST,
                   "mkdir over a dangling link is EEXIST: the probe does not follow");
    TEST_EXPECT_EQ(m_new,  -(s64)T_E_ACCES, "CONTROL: an absent name is still EACCES");
    TEST_EXPECT_EQ(x_kid,  -(s64)T_E_EXIST, "an exclusive create of an existing file is EEXIST");
    TEST_EXPECT_EQ(x_new,  -(s64)T_E_ACCES, "CONTROL: an exclusive create of an absent name is EACCES");
    TEST_EXPECT_EQ(m_nox,  -(s64)T_E_ACCES,
                   "no search right, no disclosure: a held name in a no-X dir is EACCES");
    TEST_EXPECT_EQ(p_lnk,  -(s64)T_E_NOENT,
                   "a plain O_CREAT through a dangling link is NOENT, never EEXIST");
    TEST_EXPECT_EQ(n_kid,  -(s64)T_E_INTR,
                   "a caught note in the existence probe ends the create: EINTR");
    TEST_EXPECT_EQ(r_kid,  -(s64)T_E_ACCES,
                   "CONTROL: the server's own EINTR in the probe reads as absent: EACCES");
    TEST_EXPECT_EQ(calls, 0, "no leg reached the Dev's create");
    TEST_EXPECT_EQ(live_after, live_before, "the existence probe leaks no Spoor");
}

// =============================================================================
// stalk_landed (STALK-DESIGN 4.3): SYS_CHDIR's store, the name of where a walk
// LANDED, built from the components it consumed. Each leg names its landing.
// A followed link contributes its target, a '..' climbs out of where the walk
// stands (lndir/.. is /a, where `ls lndir/..` reads -- the lexical answer is
// /), a restart re-bases the name, a mount crossing keeps the mount point's
// name, and a served link's name starts at its anchor. The served legs run
// remote; /smnt/d/up runs once local as the control one variable away, where
// the same link climbs out of the mount and the name says so. Through the
// union [uL, uR] at supt a served link's name starts at the union point; one
// that lands on a node uL shadows has no name and is refused (want NULL), while
// the same link resolved locally searches uL first and is named.
// =============================================================================
struct landed_leg { const char *path; bool remote; const char *want; };
static const struct landed_leg g_landed_legs[] = {
    { "/",             false, "" },
    { "/a/deep",       false, "/a/deep" },
    { "/a/deep/..",    false, "/a" },
    { "/a/./deep/",    false, "/a/deep" },
    { "/lndir",        false, "/a/deep" },      // in-place splice
    { "/lndir/..",     false, "/a" },           // the physical '..'
    { "/lnabs",        false, "/a/b" },         // absolute: re-anchor at the root
    { "/a/deep/lnup",  false, "/a/b" },         // '..'-bearing: the rebuild restart
    { "/lnchain",      false, "/a/b" },         // two expansions
    { "/loop/deep",    false, "/loop/deep" },   // a crossing keeps the point's name
    { "/loop/deep/..", false, "/loop" },
    { "/smnt/rel",     true,  "/smnt/d" },      // a served link names from its anchor
    { "/smnt/d/up",    true,  "/smnt/xfile" },  // ...and its '..' stops there
    { "/smnt/d/n1",    true,  "/smnt/xfile" },  // a served chain's rebuild
    { "/smnt/abs",     true,  "/smnt/xfile" },  // an absolute served target
    { "/smnt/d/abs",   true,  "/smnt/xfile" },  // ...one level below the crossing
    { "/smnt/d/up",    false, "/xfile" },       // control: a local link climbs out
    { "/supt/lnsub",   true,  "/supt/sub" },    // a union child's anchor: its point
    { "/supt/sub/ln3", true,  "/supt/sub" },    // ...one level below the member
    { "/supt/ln",      true,  NULL },           // lands on uR's secret, uL's shadows it
    { "/supt/ln",      false, "/supt/secret" }, // control: the union finds uL's first
};
#define LANDED_NLEG (sizeof(g_landed_legs) / sizeof(g_landed_legs[0]))

static bool landed_eq(const char *a, u32 alen, const char *b) {
    u32 i = 0;
    for (; i < alen && b[i] != '\0'; i++) if (a[i] != b[i]) return false;
    return i == alen && b[i] == '\0' && a[alen] == '\0';
}

void test_stalk_landed_name(void) {
    bool ok[LANDED_NLEG];
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    struct Spoor *asrc = root ? stalk(&p, root, "a", 1, STALK_WALK, 0) : NULL;
    struct Spoor *loop = root ? stalk(&p, root, "loop", 4, STALK_MOUNT, 0) : NULL;
    struct Spoor *ssrc = root ? stalk(&p, root, "srv", 3, STALK_WALK, 0) : NULL;
    struct Spoor *smnt = root ? stalk(&p, root, "smnt", 4, STALK_MOUNT, 0) : NULL;
    struct Spoor *ul   = root ? stalk(&p, root, "uL", 2, STALK_WALK, 0) : NULL;
    struct Spoor *ur   = root ? stalk(&p, root, "uR", 2, STALK_WALK, 0) : NULL;
    struct Spoor *supt = root ? stalk(&p, root, "supt", 4, STALK_MOUNT, 0) : NULL;
    int m1 = (asrc && loop) ? mount(p.territory, asrc, loop, MREPL) : -1;
    int m2 = (ssrc && smnt) ? mount(p.territory, ssrc, smnt, MREPL) : -1;
    int m3 = (ul && ur && supt && mount(p.territory, ul, supt, MBEFORE) == 0)
           ? mount(p.territory, ur, supt, MAFTER) : -1;
    char name[SYS_OPEN_PATH_MAX + 1];
    for (u32 k = 0; k < LANDED_NLEG; k++) {
        g_fix_remote_on = g_landed_legs[k].remote;
        u32 nl = 0xFFFFu;
        int e = 0;
        const char *path = g_landed_legs[k].path;
        struct Spoor *q = (m1 == 0 && m2 == 0 && m3 == 0)
            ? stalk_landed(&p, root, path, served_len(path), &e, name, sizeof name, &nl)
            : NULL;
        ok[k] = g_landed_legs[k].want ? q && landed_eq(name, nl, g_landed_legs[k].want)
                                      : !q && e == T_E_INVAL && m3 == 0;
        if (q) spoor_clunk(q);
    }
    g_fix_remote_on = false;
    // An absolute local link reached below a served anchor re-bases the name at
    // the root: phx (local) mounted over the export's d2, after the legs above
    // (d2's n2 is theirs).
    struct Spoor *phx = root ? stalk(&p, root, "phx", 3, STALK_WALK, 0) : NULL;
    struct Spoor *sd2 = (m2 == 0) ? stalk(&p, root, "smnt/d2", 7, STALK_MOUNT, 0) : NULL;
    int m4 = (phx && sd2) ? mount(p.territory, phx, sd2, MREPL) : -1;
    const char *apath = "/smnt/rel/../d2/lnaway";
    u32 al = 0xFFFFu;
    int ae = 0;
    g_fix_remote_on = true;
    struct Spoor *aq = (m4 == 0)
        ? stalk_landed(&p, root, apath, served_len(apath), &ae, name, sizeof name, &al)
        : NULL;
    g_fix_remote_on = false;
    bool abs_ok = aq && landed_eq(name, al, "/xfile");
    if (aq) spoor_clunk(aq);
    // A name that outgrows the buffer fails the walk, never truncates.
    char tiny[5];
    u32 tl = 0;
    int te = 0;
    struct Spoor *tq = root ? stalk_landed(&p, root, "/a/deep", 7, &te, tiny, sizeof tiny, &tl)
                            : NULL;
    if (tq) spoor_clunk(tq);
    if (p.territory) territory_unref(p.territory);
    if (asrc) spoor_clunk(asrc);
    if (loop) spoor_clunk(loop);
    if (ssrc) spoor_clunk(ssrc);
    if (smnt) spoor_clunk(smnt);
    if (ul) spoor_clunk(ul);
    if (ur) spoor_clunk(ur);
    if (supt) spoor_clunk(supt);
    if (phx) spoor_clunk(phx);
    if (sd2) spoor_clunk(sd2);
    if (root) spoor_unref(root);

    TEST_EXPECT_EQ(m1, 0, "mount a at loop");
    TEST_EXPECT_EQ(m2, 0, "mount srv at smnt");
    TEST_EXPECT_EQ(m3, 0, "union [uL, uR] at supt");
    for (u32 k = 0; k < LANDED_NLEG; k++)
        TEST_ASSERT(ok[k], g_landed_legs[k].path);
    TEST_ASSERT(tq == NULL && te == T_E_INVAL, "a name past the buffer fails with EINVAL");
    TEST_EXPECT_EQ(m4, 0, "mount phx over the export's d2");
    TEST_ASSERT(abs_ok, "an absolute link below a served anchor re-bases the name at the root");
}

// stalk_landed from roots the battery above does not stand on.
// (a) A Territory chrooted below an attach whose root names itself "/": every
//     Spoor's Path carries the outer prefix there, so a name read back from a
//     Path (I-33 forbids it) would say /a/deep where the landed name is /deep.
// (b) A served Territory root: a served link with no crossing on its trail
//     re-anchors at the base, whose name is "".
// (c) A mount over the Territory root itself, which the walk crosses at its
//     base without a component.
static struct Spoor *landed_chroot(struct Proc *p, struct Spoor *at) {
    mkproc_system(p);
    p->territory = territory_alloc();
    return (p->territory && at && territory_chroot(p->territory, at) == 0) ? at : NULL;
}

static bool landed_is(struct Proc *p, struct Spoor *start, const char *path,
                      const char *want, char *name, u32 cap) {
    u32 nl = 0xFFFFu;
    int e = 0;
    struct Spoor *q = start ? stalk_landed(p, start, path, served_len(path), &e,
                                           name, cap, &nl)
                            : NULL;
    bool ok = q && landed_eq(name, nl, want);
    if (q) spoor_clunk(q);
    return ok;
}

void test_stalk_landed_roots(void) {
    char name[SYS_OPEN_PATH_MAX + 1];
    struct Proc po, pa, pc, pd;
    struct Spoor *outer = fix_root();
    if (outer) outer->path = path_make_root();
    struct Spoor *ob   = landed_chroot(&po, outer);
    struct Spoor *adir = ob ? stalk(&po, ob, "a", 1, STALK_WALK, 0) : NULL;
    struct Spoor *sdir = ob ? stalk(&po, ob, "srv", 3, STALK_WALK, 0) : NULL;

    // (a)
    struct Spoor *ab = landed_chroot(&pa, adir);
    struct Spoor *aq = ab ? stalk(&pa, ab, "deep", 4, STALK_WALK, 0) : NULL;
    bool a_premise = aq && aq->path && fix_streq(aq->path->s, "/a/deep");
    if (aq) spoor_clunk(aq);
    bool a_deep  = landed_is(&pa, ab, "/deep", "/deep", name, sizeof name);
    bool a_lnup  = landed_is(&pa, ab, "/deep/lnup", "/b", name, sizeof name);

    // (b)
    struct Spoor *cb = landed_chroot(&pc, sdir);
    g_fix_remote_on = true;
    bool b_rel = landed_is(&pc, cb, "/rel", "/d", name, sizeof name);
    bool b_up  = landed_is(&pc, cb, "/d/up", "/xfile", name, sizeof name);
    g_fix_remote_on = false;

    // (c)
    struct Spoor *droot = fix_root();
    struct Spoor *db    = landed_chroot(&pd, droot);
    struct Spoor *dsrc  = db ? stalk(&pd, db, "a", 1, STALK_WALK, 0) : NULL;
    int dm = dsrc ? mount(pd.territory, dsrc, db, MREPL) : -1;
    bool c_deep = dm == 0 && landed_is(&pd, db, "/deep", "/deep", name, sizeof name);
    bool c_up   = dm == 0 && landed_is(&pd, db, "/deep/..", "", name, sizeof name);

    if (pd.territory) territory_unref(pd.territory);
    if (pc.territory) territory_unref(pc.territory);
    if (pa.territory) territory_unref(pa.territory);
    if (po.territory) territory_unref(po.territory);
    if (dsrc)  spoor_clunk(dsrc);
    if (sdir)  spoor_clunk(sdir);
    if (adir)  spoor_clunk(adir);
    if (droot) spoor_unref(droot);
    if (outer) spoor_unref(outer);

    TEST_ASSERT(ob && ab && cb && db, "fixture: the outer root, a, srv and a fresh root as Territory roots");
    TEST_ASSERT(a_premise, "premise: below the chroot a Path carries the outer prefix (/a/deep)");
    TEST_ASSERT(a_deep, "a chrooted Territory's landed name starts at its own root, not the Path's");
    TEST_ASSERT(a_lnup, "...and through a '..'-bearing link's rebuild");
    TEST_ASSERT(b_rel, "a served link on a served root names from the base");
    TEST_ASSERT(b_up, "...and its '..' stops at the base");
    TEST_EXPECT_EQ(dm, 0, "mount a over the Territory root");
    TEST_ASSERT(c_deep, "a mount over the root is crossed at the base without a component");
    TEST_ASSERT(c_up, "...and a '..' back to it names the root");
}

// stalk_landed's second walk compares the Dev and its instance as well as the
// qid path. supt holds uR alone (a crossing, not a union); while the walk
// follows uR's served `ln`, a readlink hook replaces the mount, but the walk
// goes on from the crossing it holds and lands on uR's secret (49). The name,
// /supt/secret, then walks into the replacement: the same uR again (the
// control), uR on another Dev, or uR from another attach (its own devno) --
// each with secret at qid path 49. The two files differ and the mounts were
// changed on the way, so the whole path is walked again: what is answered is
// the replacement's secret, with the name that leads there.
static struct Spoor *g_lid_x;
static int  g_lid_rc;
static bool g_lid_done;

static void landed_swap_mount(struct Spoor *c) {
    if (g_lid_done || !c || c->qid.path != 50) return;
    g_lid_done = true;
    served_unmount_all(g_swap_t, g_swap_pt);
    g_lid_rc = mount(g_swap_t, g_lid_x, g_swap_pt, MREPL);
}

void test_stalk_landed_identity(void) {
    char name[SYS_OPEN_PATH_MAX + 1];
    struct Proc p;
    struct Spoor *root  = served_setup(&p, false);
    struct Spoor *nroot = fix_root_nowa();
    struct Spoor *sroot = fix_root();
    if (sroot) sroot->devno = spoor_next_devno();   // as dev9p's attach mints one
    struct Spoor *ur  = root  ? stalk(&p, root,  "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *nur = nroot ? stalk(&p, nroot, "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *sur = sroot ? stalk(&p, sroot, "uR", 2, STALK_WALK, 0)   : NULL;
    struct Spoor *pt  = root  ? stalk(&p, root,  "supt", 4, STALK_MOUNT, 0) : NULL;
    bool ok = ur && nur && sur && pt;
    bool dc_only    = ok && nur->dc != ur->dc && nur->devno == ur->devno;
    bool devno_only = ok && sur->dc == ur->dc && sur->devno != ur->devno;
    struct Spoor *xs[3] = { ur, nur, sur };
    bool named[3] = { false, false, false }, there[3] = { false, false, false };
    bool swapped[3] = { false, false, false };
    int mrc[3] = { -1, -1, -1 }, src[3] = { -1, -1, -1 };
    g_fix_remote_on = true;
    for (int leg = 0; ok && leg < 3; leg++) {
        mrc[leg]    = mount(p.territory, ur, pt, MREPL);
        g_swap_t    = p.territory;
        g_swap_pt   = pt;
        g_lid_x     = xs[leg];
        g_lid_rc    = -1;
        g_lid_done  = false;
        g_fix_readlink_hook = landed_swap_mount;
        u32 nl = 0xFFFFu;
        int e = 0;
        struct Spoor *q = stalk_landed(&p, root, "/supt/ln", 8, &e, name, sizeof name, &nl);
        g_fix_readlink_hook = NULL;
        swapped[leg] = g_lid_done;
        src[leg]     = g_lid_rc;
        named[leg]   = q && q->qid.path == 49 && landed_eq(name, nl, "/supt/secret");
        there[leg]   = q && q->dc == xs[leg]->dc && q->devno == xs[leg]->devno;
        if (q) spoor_clunk(q);
        served_unmount_all(p.territory, pt);
    }
    g_fix_remote_on = false;
    g_lid_x = NULL;
    if (p.territory) territory_unref(p.territory);
    if (ur)  spoor_clunk(ur);
    if (nur) spoor_clunk(nur);
    if (sur) spoor_clunk(sur);
    if (pt)  spoor_clunk(pt);
    if (sroot) spoor_unref(sroot);
    if (nroot) spoor_unref(nroot);
    if (root)  spoor_unref(root);

    TEST_ASSERT(ok, "fixture: uR, the twin's uR, a second attach's uR, supt");
    TEST_ASSERT(dc_only && devno_only,
        "premise: the twin's uR differs from uR in its Dev alone, the second "
        "attach's in its devno alone");
    TEST_ASSERT(mrc[0] == 0 && mrc[1] == 0 && mrc[2] == 0, "uR at supt, each leg");
    TEST_ASSERT(swapped[0] && swapped[1] && swapped[2] &&
                src[0] == 0 && src[1] == 0 && src[2] == 0,
                "the hook replaced the mount during every readlink");
    TEST_ASSERT(named[0], "control: the same uR again -- the name walks back to secret");
    TEST_ASSERT(named[1] && named[2] && there[0], "so it does after each of the others");
    TEST_ASSERT(there[1], "the answer is the other Dev's secret, not uR's (same qid path)");
    TEST_ASSERT(there[2], "the answer is the other attach's secret, not uR's (same Dev, qid path)");
}

// The open and create cores on a full table answer EMFILE (operator vote M75;
// SYS_OPEN's core answered -1 and SYS_WALK_CREATE's ENOMEM). A create makes
// its leaf before the install is refused, as Plan 9's create does. The control,
// one variable away: with one slot freed, the same open installs.
static hidx_t g_stalk_full_last;
void test_stalk_open_full_table_is_emfile(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc(NULL);
    TEST_ASSERT(p != NULL, "proc");
    handle_table_limit_for_test(p, HANDLE_TEST_LIMIT);
    int filled = 0;
    g_stalk_full_last = -1;
    for (;;) {
        hidx_t h = handle_alloc(p, KOBJ_THREAD, RIGHT_READ, NULL);
        if (h < 0) break;
        g_stalk_full_last = h;
        filled++;
    }
    u64 i0   = handle_table_installs(p);
    int o0   = g_fix_open_calls;
    s64 op   = sys_open_finish_for_test(p, "/a", 2, 0, false, 0, false, false, NULL);
    s64 cr   = sys_open_finish_for_test(p, "/a/full", 7, 1 /*OWRITE*/, true,
                                        0644, false, false, NULL);
    u64 i_no = handle_table_installs(p) - i0;
    int opens = g_fix_open_calls - o0, creates = g_fix_create_calls;
    int freed = handle_close(p, g_stalk_full_last);
    s64 again = freed == 0 ? sys_open_finish_for_test(p, "/a", 2, 0, false, 0, false, false, NULL)
                           : -1;
    for (int i = 0; i < HANDLE_TEST_LIMIT; i++) (void)handle_close(p, (hidx_t)i);
    ocp_teardown(p);

    TEST_EXPECT_EQ(filled > 0, true, "the fill took every free slot");
    TEST_EXPECT_EQ(op, -(s64)T_E_MFILE, "an open on a full table answers EMFILE");
    TEST_EXPECT_EQ(cr, -(s64)T_E_MFILE, "a create on a full table answers EMFILE");
    TEST_EXPECT_EQ(i_no, (u64)0, "and neither installed anything");
    TEST_EXPECT_EQ(opens, 0, "nor was the device asked to open, which could truncate");
    TEST_EXPECT_EQ(creates, 0, "nor to create");
    TEST_EXPECT_EQ(freed, 0, "control: one slot freed");
    TEST_EXPECT_EQ(again, (s64)g_stalk_full_last, "control: the open installs there");
}

// The finish policy the close-by-number sweep moved mkdirat, fchmodat and
// openat onto (vault dec-2026-10-14-descriptor-slot-reservation): a kept Spoor
// installs nothing, O_DIRECTORY refuses a non-directory before any install,
// and close-on-exec lands in the install itself.
void test_stalk_open_finish_policy(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc(NULL);
    TEST_ASSERT(p != NULL, "proc");

    // A create that keeps its Spoor (mkdirat's shape): made, nothing installed.
    struct Spoor *kept = NULL;
    u64 i0      = handle_table_installs(p);
    s64 kc      = sys_open_finish_for_test(p, "/a/kept", 7, 1 /*OWRITE*/, true,
                                           0644, false, false, &kept);
    u64 i_keep  = handle_table_installs(p) - i0;
    u32 creates = (u32)g_fix_create_calls;
    bool have   = kept != NULL;
    if (kept) spoor_clunk(kept);

    // An open that keeps its Spoor (fchmodat's shape).
    struct Spoor *ko = NULL;
    u64 i1     = handle_table_installs(p);
    s64 kr     = sys_open_finish_for_test(p, "/a", 2, 0, false, 0, false, false, &ko);
    u64 i_ko   = handle_table_installs(p) - i1;
    bool have_o = ko != NULL;
    if (ko) spoor_clunk(ko);

    // O_DIRECTORY on the file just made: refused, nothing installed. The
    // control, one variable away: the directory opens and installs once.
    u64 i2     = handle_table_installs(p);
    s64 nd     = sys_open_finish_for_test(p, "/a/kept", 7, 0, false, 0, false, true, NULL);
    u64 i_nd   = handle_table_installs(p) - i2;
    s64 dd     = sys_open_finish_for_test(p, "/a", 2, 0, false, 0, false, true, NULL);
    u64 i_dd   = handle_table_installs(p) - i2;

    // close-on-exec from the policy, on both cores.
    s64 cx     = sys_open_finish_for_test(p, "/a", 2, 0, false, 0, true, false, NULL);
    int cx_bit = cx >= 0 ? handle_get_cloexec(p, (hidx_t)cx) : -1;
    s64 cc     = sys_open_finish_for_test(p, "/a/kept2", 8, 1, true, 0644, true, false, NULL);
    int cc_bit = cc >= 0 ? handle_get_cloexec(p, (hidx_t)cc) : -1;

    ocp_teardown(p);

    TEST_EXPECT_EQ(kc, (s64)0, "a kept create answers 0");
    TEST_ASSERT(have, "and hands back the Spoor");
    TEST_EXPECT_EQ(creates, (u32)1, "the leaf was created");
    TEST_EXPECT_EQ(i_keep, (u64)0, "and no descriptor was installed");
    TEST_EXPECT_EQ(kr, (s64)0, "a kept open answers 0");
    TEST_ASSERT(have_o, "and hands back the Spoor");
    TEST_EXPECT_EQ(i_ko, (u64)0, "and installs nothing");
    TEST_EXPECT_EQ(nd, -(s64)T_E_NOTDIR, "O_DIRECTORY refuses a file");
    TEST_EXPECT_EQ(i_nd, (u64)0, "before anything is installed");
    TEST_ASSERT(dd >= 0, "O_DIRECTORY opens a directory");
    TEST_EXPECT_EQ(i_dd, (u64)1, "with one install");
    TEST_EXPECT_EQ(cx_bit, 1, "an open's close-on-exec is set at install");
    TEST_EXPECT_EQ(cc_bit, 1, "a create's close-on-exec is set at install");
}

// The directory resolver SYS_CHDIR and a spawn's cwd tail share (STALK-DESIGN
// 4.3): the landed name, and each refusal's errno -- never the bare -1 that
// pouch and Go read as EPERM.
void test_stalk_dir_landed_name(void) {
    char joined[SYS_OPEN_PATH_MAX + 1];
    char n_abs[SYS_OPEN_PATH_MAX + 1], n_root[SYS_OPEN_PATH_MAX + 1];
    char n_rel[SYS_OPEN_PATH_MAX + 1], n_junk[SYS_OPEN_PATH_MAX + 1];
    // No initializer: a literal into this array is a memcpy, which the kernel has none of.
    char alias[SYS_OPEN_PATH_MAX + 1];
    for (u32 i = 0; i < sizeof "/a/deep"; i++) alias[i] = "/a/deep"[i];
    struct Proc p;
    struct Spoor *root = served_setup(&p, false);
    bool up = root != NULL;
#define DLN(path, len, out) \
    (up ? sys_dir_landed_name(&p, (path), (len), joined, sizeof joined, (out), SYS_OPEN_PATH_MAX + 1) : 1)
    s64 r_abs  = DLN("/a/deep", 7, n_abs);
    s64 r_root = DLN("/", 1, n_root);
    int sd     = up ? territory_setdot(p.territory, "/a") : -1;
    s64 r_rel  = DLN("deep", 4, n_rel);
    s64 r_nf   = DLN("/zz", 3, n_junk);
    s64 r_nd   = DLN("/a/b", 4, n_junk);
    s64 r_nx   = DLN("/nox", 4, n_junk);
    s64 r_em   = DLN("", 0, n_junk);
    s64 r_nul  = DLN("a\0b", 3, n_junk);
    s64 r_al   = DLN(alias, 7, alias);
#undef DLN
    if (p.territory) territory_unref(p.territory);
    if (root) spoor_unref(root);

    TEST_ASSERT(up, "fixture root + Territory");
    TEST_ASSERT(r_abs == 0 && landed_eq(n_abs, 7, "/a/deep"), "an absolute directory lands on its own name");
    TEST_ASSERT(r_root == 0 && n_root[0] == '/' && n_root[1] == '\0', "the root lands on \"/\"");
    TEST_ASSERT(sd == 0 && r_rel == 0 && landed_eq(n_rel, 7, "/a/deep"),
                "a relative path is joined to the cwd: deep under /a is /a/deep");
    TEST_EXPECT_EQ(r_nf, -(s64)T_E_NOENT, "a missing directory answers ENOENT");
    TEST_EXPECT_EQ(r_nd, -(s64)T_E_NOTDIR, "a file answers ENOTDIR");
    TEST_EXPECT_EQ(r_nx, -(s64)T_E_ACCES, "a directory without search (X) answers EACCES");
    TEST_EXPECT_EQ(r_em, -(s64)T_E_INVAL, "an empty path answers EINVAL");
    TEST_EXPECT_EQ(r_nul, -(s64)T_E_INVAL, "an embedded NUL answers EINVAL");
    TEST_ASSERT(r_al == 0 && landed_eq(alias, 7, "/a/deep"),
                "the name may overwrite the path it was resolved from (chdir's reuse)");
}

// ER-2: a walk that fails for a reason other than a missing name says so, in the fused
// arm and the per-component arm, and in the query form, which has no nc to carry it.
static void walk_reason_set(const char *name, u64 parent, int rc, int skip) {
    g_fix_walk_err_name   = name;
    g_fix_walk_err_parent = parent;
    g_fix_walk_err_rc     = rc;
    g_fix_walk_err_skip   = skip;
}

static void walk_reason_clear(void) {
    walk_reason_set(NULL, 0, 0, 0);
    g_fix_walk_err2_parent = 0;
    g_fix_walk_err2_rc     = 0;
}

#define WALK_REASONS 7u
static void walk_reason_case(struct Spoor *root) {
    // The NULL with no reason follows a real one: the reason is the call's, not the thread's.
    static const struct { int rc; int want; const char *what; } cases[WALK_REASONS] = {
        { -T_E_IO,    T_E_IO,    "an integrity EIO reads EIO, not absent" },
        { 0,          T_E_NOENT, "a NULL with no reason is a miss, after one that had one" },
        { -116,       116,       "ESTALE crosses, by value" },
        { -T_E_ACCES, T_E_ACCES, "a server's EACCES crosses" },
        { -T_E_NOENT, T_E_NOENT, "a server's ENOENT is a miss" },
        { -1,         T_E_IO,    "-1 never reads as errno 1" },
        { -5000,      T_E_IO,    "an errno out of range reads EIO" },
    };
    struct Proc p; mkproc_system(&p);
    int first[WALK_REASONS], deep[WALK_REASONS], queried[WALK_REASONS];
    bool resolved = false;
    u64 live_before = spoor_total_allocated() - spoor_total_freed();
    for (u32 i = 0; i < WALK_REASONS; i++) {
        int err = 0;
        walk_reason_set("a", 0, cases[i].rc, 0);
        struct Spoor *q = stalk_err(&p, root, "a/b", 3, STALK_WALK, 0, &err);
        if (q) { resolved = true; spoor_clunk(q); }
        first[i] = err;

        struct t_stat st;
        err = 0;
        if (stalk_stat(&p, root, "a", 1, 0, &st, &err) == 0) resolved = true;
        queried[i] = err;

        err = 0;
        walk_reason_set("b", 0, cases[i].rc, 0);
        q = stalk_err(&p, root, "a/b", 3, STALK_WALK, 0, &err);
        if (q) { resolved = true; spoor_clunk(q); }
        deep[i] = err;
    }
    // One name at a time: a failed run of two re-walks through the plain wrapper, which clears
    // the slot on its own, and that would hide a fused wrapper that does not.
    struct t_stat one_st;
    int one_failed = 0, one_missed = 0;
    walk_reason_set("a", 0, -T_E_IO, 0);
    if (stalk_stat(&p, root, "a", 1, 0, &one_st, &one_failed) == 0) resolved = true;
    walk_reason_set("a", 0, 0, 0);
    if (stalk_stat(&p, root, "a", 1, 0, &one_st, &one_missed) == 0) resolved = true;
    walk_reason_clear();
    int cerr = 0;
    struct Spoor *c = stalk_err(&p, root, "a/b", 3, STALK_WALK, 0, &cerr);
    bool control = c && c->qid.path == 2u;
    if (c) spoor_clunk(c);
    u64 live_after = spoor_total_allocated() - spoor_total_freed();
    spoor_unref(root);

    TEST_ASSERT(control, "control: with no failure a/b resolves");
    TEST_ASSERT(!resolved, "no failed walk resolved");
    TEST_EXPECT_EQ(live_after, live_before, "no failed walk leaks a Spoor");
    TEST_EXPECT_EQ(one_failed, T_E_IO, "control: a one-name query keeps its reason");
    TEST_EXPECT_EQ(one_missed, T_E_NOENT, "the next one's miss has no reason left over");
    for (u32 i = 0; i < WALK_REASONS; i++) {
        TEST_EXPECT_EQ(first[i], cases[i].want, cases[i].what);
        TEST_EXPECT_EQ(queried[i], cases[i].want, cases[i].what);
        TEST_EXPECT_EQ(deep[i], cases[i].want, cases[i].what);
    }
}

void test_stalk_walk_failure_keeps_its_errno(void) {
    walk_reason_case(fix_root());
    walk_reason_case(fix_root_nowa());
}

// What the reason is for: a lookup that could not answer must not create the file.
void test_stalk_create_refuses_on_a_failed_walk(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");

    // Nor through a union whose members could not be asked.
    struct Spoor *uroot = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, uroot, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(p, uroot, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, uroot, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p->territory, um1, pt, MBEFORE),          0, "um1 MBEFORE");
    TEST_EXPECT_EQ(mount(p->territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE");
    g_fix_walk0_fail = true;
    s64 u_refused = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/umpt/wf", 8,
                                                   1 /*OWRITE*/, 0644);
    g_fix_walk0_fail = false;
    int u_calls = g_fix_create_calls;
    spoor_clunk(um1);
    spoor_clunk(um2);
    spoor_clunk(pt);
    TEST_EXPECT_EQ(u_calls, 0, "a union with no member to ask created nothing");
    TEST_EXPECT_EQ(u_refused, (s64)-T_E_IO, "and says why");

    walk_reason_set("wf", 0, -T_E_IO, 0);
    s64 refused = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/a/wf", 5,
                                                 1 /*OWRITE*/, 0644);
    int calls_refused = g_fix_create_calls;
    walk_reason_clear();
    s64 made = sys_open_create_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "/a/wf", 5,
                                              1 /*OWRITE*/, 0644);
    int calls_made = g_fix_create_calls;
    ocp_teardown(p);

    TEST_EXPECT_EQ(refused, (s64)-T_E_IO, "the create reports the walk's reason");
    TEST_EXPECT_EQ(calls_refused, 0, "and created nothing");
    TEST_ASSERT(made >= 0, "control: a real miss creates");
    TEST_EXPECT_EQ(calls_made, 1, "control: through the Dev");
}

// A union keeps Plan 9's skip: a member that cannot answer does not hide a name another
// member holds. But with no other member holding it, "absent" is not known.
void test_stalk_union_walk_failure(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MBEFORE), 0, "mount um1 MBEFORE umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER),  0, "mount um2 MAFTER umpt");

    int e_skip = 0, e_first = 0, e_second = 0, e_named = 0, e_plain = 0, e_mixed = 0;
    int h_fail = 0, h_plain = 0, h_held = 0, h_named = 0, h_mixed = 0;
    int e_dead = 0, h_dead = 0, e_nostat = 0, h_nostat = 0, e_stat_held = 0;

    walk_reason_set("shared", 22, -T_E_IO, 0);
    struct Spoor *skip = stalk_err(&p, root, "umpt/shared", 11, STALK_OPEN, 0, &e_skip);
    u64 skip_qid = skip ? skip->qid.path : 0u;
    if (skip) spoor_clunk(skip);
    int h_skip = 0;
    struct Spoor *m0 = stalk_union_member_holding(&p, pt, "shared", NULL, &h_skip);
    u64 m0_qid = m0 ? m0->qid.path : 0u;
    if (m0) spoor_clunk(m0);

    walk_reason_set("only1", 22, -T_E_IO, 0);
    struct Spoor *q1 = stalk_err(&p, root, "umpt/only1", 10, STALK_OPEN, 0, &e_first);
    struct Spoor *m1 = stalk_union_member_holding(&p, pt, "only1", NULL, &h_fail);

    walk_reason_set("nosuch", 25, -T_E_IO, 0);
    struct Spoor *q2 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_second);

    walk_reason_set("nosuch", 22, -T_E_NOENT, 0);
    struct Spoor *q3 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_named);
    struct Spoor *m4 = stalk_union_member_holding(&p, pt, "nosuch", NULL, &h_named);

    g_fix_walk_err2_parent = 25;
    g_fix_walk_err2_rc     = -T_E_IO;
    struct Spoor *q5 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_mixed);
    struct Spoor *m5 = stalk_union_member_holding(&p, pt, "nosuch", NULL, &h_mixed);

    walk_reason_clear();
    g_fix_walk0_fail = true;
    struct Spoor *q6 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_dead);
    struct Spoor *m6 = stalk_union_member_holding(&p, pt, "nosuch", NULL, &h_dead);
    g_fix_walk0_fail = false;

    g_fix_stat_err_qid = 22;
    struct Spoor *q7 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_nostat);
    struct Spoor *m7 = stalk_union_member_holding(&p, pt, "nosuch", NULL, &h_nostat);
    struct Spoor *held_past = stalk_err(&p, root, "umpt/shared", 11, STALK_OPEN, 0, &e_stat_held);
    u64 past_qid = held_past ? held_past->qid.path : 0u;
    if (held_past) spoor_clunk(held_past);
    g_fix_stat_err_qid = 0;

    walk_reason_set("shared", 22, -T_E_IO, 0);
    bool dedup_failed = stalk_union_has_child(&p, um1, "shared", 6);
    walk_reason_clear();
    bool dedup_held   = stalk_union_has_child(&p, um1, "shared", 6);
    bool dedup_missed = stalk_union_has_child(&p, um1, "nosuch", 6);

    struct Spoor *q4 = stalk_err(&p, root, "umpt/nosuch", 11, STALK_OPEN, 0, &e_plain);
    struct Spoor *m2 = stalk_union_member_holding(&p, pt, "nosuch", NULL, &h_plain);
    struct Spoor *m3 = stalk_union_member_holding(&p, pt, "only1", NULL, &h_held);
    bool held = m3 != NULL;
    if (m3) spoor_clunk(m3);

    bool none = !q1 && !q2 && !q3 && !q4 && !q5 && !q6 && !q7 &&
                !m1 && !m2 && !m4 && !m5 && !m6 && !m7;
    territory_unref(p.territory);
    spoor_clunk(um1);
    spoor_clunk(um2);
    spoor_clunk(pt);
    spoor_unref(root);

    TEST_EXPECT_EQ(skip_qid, (u64)26, "um1 cannot say: um2's shared wins");
    TEST_EXPECT_EQ(e_skip, 0, "and that is no error");
    TEST_ASSERT(m0_qid != 0, "the member holding a leaf: a later member still answers");
    TEST_EXPECT_EQ(h_skip, 0, "and that is no error either");
    TEST_ASSERT(none, "a name no member could produce resolves to nothing");
    TEST_ASSERT(!dedup_failed, "a member that cannot answer hides no later member's entry");
    TEST_ASSERT(dedup_held, "control: a member that holds the name shadows it");
    TEST_ASSERT(!dedup_missed, "control: a member that misses it does not");
    TEST_EXPECT_EQ(e_first, T_E_IO, "the first member failed, no other holds it: EIO");
    TEST_EXPECT_EQ(e_second, T_E_IO, "a miss, then a failure: EIO");
    TEST_EXPECT_EQ(e_named, T_E_NOENT, "a member's own ENOENT is a miss");
    TEST_EXPECT_EQ(h_named, 0, "and leaves the caller nothing to report");
    TEST_EXPECT_EQ(e_mixed, T_E_IO, "a member's ENOENT does not hide the next one's EIO");
    TEST_EXPECT_EQ(h_mixed, T_E_IO, "the member holding a leaf: the same");
    TEST_EXPECT_EQ(e_dead, T_E_NOENT, "a member's root is searched without a clone of it: absent");
    TEST_EXPECT_EQ(h_dead, 0, "the member holding a leaf: the same, and nothing to report");
    TEST_EXPECT_EQ(e_nostat, T_E_IO, "a member whose stat failed, no other holds it: EIO");
    TEST_EXPECT_EQ(h_nostat, T_E_IO, "the member holding a leaf: the same");
    TEST_EXPECT_EQ(past_qid, (u64)26, "and a later member holding it still answers");
    TEST_EXPECT_EQ(e_stat_held, 0, "with no error");
    TEST_EXPECT_EQ(e_plain, T_E_NOENT, "control: an all-miss is ENOENT");
    TEST_EXPECT_EQ(h_fail, T_E_IO, "the member holding a leaf: the same");
    TEST_EXPECT_EQ(h_plain, 0, "control: no member holds it, no failure");
    TEST_ASSERT(held, "control: a member holds only1");
    TEST_EXPECT_EQ(h_held, 0, "control: and no failure");
}

// A fused run that failed with a reason never reported its components, so none was
// X-checked: the answer waits for the per-component gate, and a caller with no search
// on nox reads EACCES, as it does for a miss, not the state of a name under nox.
void test_stalk_fused_failure_keeps_the_x_gate(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    int e_gated = 0, e_plain = 0;
    int calls = g_fix_walkattrs_calls;
    walk_reason_set("sekret", 0, -T_E_IO, 0);
    struct Spoor *g = stalk_err(&p, root, "nox/sekret", 10, STALK_WALK, 0, &e_gated);
    int fused = g_fix_walkattrs_calls - calls;
    // The cached open's reason, which stands before any walk.
    int e_cached = 0, e_told = 0;
    g_fix_co_enable = true;
    g_fix_co_calls  = 0;
    walk_reason_set("sekret", 0, -T_E_NOSPC, 0);
    struct Spoor *o = stalk_err(&p, root, "nox/sekret", 10, STALK_OPEN, 0, &e_cached);
    int asked = g_fix_co_calls;
    walk_reason_set("b", 0, -T_E_NOSPC, 0);
    struct Spoor *t = stalk_err(&p, root, "a/b", 3, STALK_OPEN, 0, &e_told);
    g_fix_co_enable = false;
    walk_reason_clear();
    struct Spoor *c = stalk_err(&p, root, "nox/sekret", 10, STALK_WALK, 0, &e_plain);
    if (g) spoor_clunk(g);
    if (o) spoor_clunk(o);
    if (t) spoor_clunk(t);
    if (c) spoor_clunk(c);
    spoor_unref(root);
    TEST_ASSERT(fused >= 1, "the run went through the fused walk");
    TEST_ASSERT(g == NULL && c == NULL, "neither resolved");
    TEST_EXPECT_EQ(e_plain, T_E_ACCES, "control: no search on nox");
    TEST_EXPECT_EQ(e_gated, T_E_ACCES, "a failure past it says no more than that");
    TEST_ASSERT(o == NULL && t == NULL && asked == 1, "the cached open was asked, and gave a reason");
    TEST_EXPECT_EQ(e_cached, T_E_ACCES, "which says no more either");
    TEST_EXPECT_EQ(e_told, T_E_NOSPC, "control: who may search the directory hears it");
}

// A Dev may have waited before it gave its reason (a write-behind leg does), so a run that
// failed is not asked for again with each name that gets through.
void test_stalk_a_failed_run_is_not_asked_again(void) {
    struct Proc p; mkproc_system(&p);
    struct Spoor *root = fix_root();
    int e_walk = 0, e_open = 0, e_good = 0;
    walk_reason_set("leaf", 0, -T_E_NOSPC, 0);
    int calls = g_fix_walkattrs_calls;
    struct Spoor *w = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e_walk);
    int walked = g_fix_walkattrs_calls - calls;
    g_fix_co_enable = true;
    g_fix_co_calls  = 0;
    calls = g_fix_walkattrs_calls;
    struct Spoor *o = stalk_err(&p, root, "a/deep/leaf", 11, STALK_OPEN, 0, &e_open);
    int cached = g_fix_co_calls, behind = g_fix_walkattrs_calls - calls;
    walk_reason_clear();
    // Refused by the leg alone, the leaf is reached name by name, from one name as from three.
    struct Spoor *deep = stalk(&p, root, "a/deep", 6, STALK_WALK, 0);
    struct Spoor *by[4] = { NULL, NULL, NULL, NULL };
    int e_by[4] = { 0, 0, 0, 0 }, by_fused[4];
    g_fix_leg_name = "leaf";
    for (u32 i = 0; i < 4u; i++) {
        int amode = i < 2u ? STALK_WALK : STALK_OPEN;
        calls = g_fix_walkattrs_calls;
        if (deep) by[i] = (i & 1u) ? stalk_err(&p, deep, "leaf", 4, amode, 0, &e_by[i])
                                   : stalk_err(&p, root, "a/deep/leaf", 11, amode, 0, &e_by[i]);
        by_fused[i] = g_fix_walkattrs_calls - calls;
    }
    g_fix_leg_name = NULL;
    g_fix_co_enable = false;
    bool all = true;
    for (u32 i = 0; i < 4u; i++) {
        all = all && by[i] && by[i]->qid.path == 4u && by_fused[i] == (i < 2u ? 1 : 0);
        if (by[i]) spoor_clunk(by[i]);
    }
    if (deep) spoor_clunk(deep);
    // A server that cannot name what failed: one fused walk of the run too.
    g_fix_wa_unknown = true;
    calls = g_fix_walkattrs_calls;
    int e_unknown = 0;
    struct Spoor *u = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e_unknown);
    int unknown = g_fix_walkattrs_calls - calls;
    g_fix_wa_unknown = false;
    if (u) spoor_clunk(u);
    calls = g_fix_walkattrs_calls;
    struct Spoor *g = stalk_err(&p, root, "a/deep/leaf", 11, STALK_WALK, 0, &e_good);
    int fused = g_fix_walkattrs_calls - calls;
    u64 qid = g ? g->qid.path : 0u;
    if (w) spoor_clunk(w);
    if (o) spoor_clunk(o);
    if (g) spoor_clunk(g);
    spoor_unref(root);
    TEST_ASSERT(w == NULL && o == NULL, "neither resolved");
    TEST_EXPECT_EQ(e_walk, T_E_NOSPC, "the leaf's own reason");
    TEST_EXPECT_EQ(walked, 1, "after one fused walk of the three names");
    TEST_EXPECT_EQ(e_open, T_E_NOSPC, "the cached open's");
    TEST_EXPECT_EQ(cached, 1, "asked once");
    TEST_EXPECT_EQ(behind, 0, "with no fused walk behind it");
    TEST_ASSERT(all, "a leg's reason stops neither one name nor three, and is asked once");
    TEST_ASSERT(u != NULL && unknown == 1, "nor does the server's, and the run is fused once");
    TEST_EXPECT_EQ(e_good, 0, "control: with no reason it resolves");
    TEST_EXPECT_EQ(qid, (u64)4, "to the leaf");
    TEST_EXPECT_EQ(fused, 1, "in one fused walk");
}

// A spawn is a walk: it reports the walk's reason, and only a miss reads ENOENT. A
// file the walk found and the loader cannot use is no miss either.
static int spawn_reason(struct Proc *p, const char *path, size_t len) {
    return sys_spawn_full_argv_debug_for_proc(p, path, len, NULL, 0u, 0u, NULL, 0u,
                                              CAP_NONE, 0u, false, 0u, 0u, NULL, 0u,
                                              NULL, 0u, 0u, 0u);
}

void test_stalk_spawn_reports_the_walk_reason(void) {
    fixmade_reset();
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");
    walk_reason_set("wf", 0, -T_E_IO, 0);
    int refused = spawn_reason(p, "/a/wf", 5);
    walk_reason_set("wf", 0, -116, 0);
    int stale = spawn_reason(p, "/a/wf", 5);
    walk_reason_clear();
    int missed = spawn_reason(p, "/a/wf", 5);
    int denied = spawn_reason(p, "/nox/sekret", 11);
    int unreadable = spawn_reason(p, "/xfile", 6);   // the fixture Dev has no read op
    ocp_teardown(p);
    TEST_EXPECT_EQ(refused, -T_E_IO, "a binary's walk failed: EIO, not absent");
    TEST_EXPECT_EQ(stale, -116, "the server's own errno, by value");
    TEST_EXPECT_EQ(missed, -T_E_NOENT, "control: a real miss reads ENOENT");
    TEST_EXPECT_EQ(denied, -T_E_ACCES, "the X-search denied it: EACCES, not absent");
    TEST_EXPECT_EQ(unreadable, -T_E_ACCES, "a Dev with no read: EACCES");
}

// The fused run went through and the re-walk to its split or its link did not.
void test_stalk_walk_failure_on_the_rewalk(void) {
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    int calls = g_fix_walkattrs_calls;
    int e_link = 0, e_split = 0;

    walk_reason_set("deep", 0, -T_E_IO, 1);
    struct Spoor *l = stalk_err(&p, root, "a/deep/lnleaf", 13, STALK_WALK, 0, &e_link);
    int link_calls = g_fix_walkattrs_calls - calls;
    walk_reason_clear();
    int e_lc = 0;
    struct Spoor *lc = stalk_err(&p, root, "a/deep/lnleaf", 13, STALK_WALK, 0, &e_lc);
    u64 link_qid = lc ? lc->qid.path : 0u;
    if (lc) spoor_clunk(lc);

    struct Spoor *um1 = stalk(&p, root, "um1",    3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "a/deep", 6, STALK_MOUNT, 0);
    int mounted = (um1 && pt) ? mount(p.territory, um1, pt, MBEFORE) : -1;
    calls = g_fix_walkattrs_calls;
    walk_reason_set("deep", 0, -T_E_IO, 1);
    struct Spoor *s = stalk_err(&p, root, "a/deep/only1", 12, STALK_WALK, 0, &e_split);
    int split_calls = g_fix_walkattrs_calls - calls;
    walk_reason_clear();
    int e_sc = 0;
    struct Spoor *sc = stalk_err(&p, root, "a/deep/only1", 12, STALK_WALK, 0, &e_sc);
    u64 split_qid = sc ? sc->qid.path : 0u;
    if (sc) spoor_clunk(sc);

    bool none = !l && !s;
    territory_unref(p.territory);
    if (um1) spoor_clunk(um1);
    if (pt) spoor_clunk(pt);
    spoor_unref(root);

    TEST_ASSERT(none, "neither resolved");
    TEST_ASSERT(link_calls >= 2, "the link's run walked, then re-walked to its parent");
    TEST_EXPECT_EQ(e_link, T_E_IO, "the re-walk to the link's parent keeps its reason");
    TEST_EXPECT_EQ(link_qid, (u64)4, "control: the link resolves");
    TEST_EXPECT_EQ(mounted, 0, "mount um1 over a/deep");
    TEST_ASSERT(split_calls >= 2, "the mount's run walked, then re-walked to the mount");
    TEST_EXPECT_EQ(e_split, T_E_IO, "the re-walk to the mount keeps its reason");
    TEST_EXPECT_EQ(split_qid, (u64)24, "control: the mount's name resolves");
}

// Round 10 F1 (ARCH 8.8.3): once a caught note has ended a member's walk, the union's
// search ends with EINTR -- um2, which holds the same name, is never walked, so no
// call acts on a file the path does not name. The control, one variable away (the
// same refusal, no mark: the member refused on its own), skips um1 and finds um2's
// entry, as Plan 9's union skip says. Every loop over the members: the holder
// search, the path walk, the readdir dedup's probe, a member's readdir, the union
// open's snapshot; and a death pending ends the holder search the same way.
static struct Proc      *g_un_p;
static struct Spoor     *g_un_pt;
static struct Spoor     *g_un_hit;
static int               g_un_err;
static int               g_un_walks;
static struct test_dying g_un_thread;

static void un_dying_holding(void *arg) {
    (void)arg;
    g_fix_walk_calls = 0;
    g_un_hit   = stalk_union_member_holding(g_un_p, g_un_pt, "shared", NULL, &g_un_err);
    g_un_walks = g_fix_walk_calls;
}

static long un_count_entries(const u8 *buf, s64 got, u64 *q2) {
    long n = 0;
    u64 qp = 0, ck = 0;
    char nm[64];
    while (got > 0 && urd_entry(buf, (long)got, (int)n, &qp, &ck, nm, sizeof(nm)) > 0) {
        if (n == 2 && q2) *q2 = qp;
        n++;
    }
    return n;
}

void test_stalk_union_note_ends_the_search(void) {
    static struct Proc p;               // not this frame: a walker the test cannot reap reads it
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    TEST_ASSERT(um1 && um2 && pt, "resolve um1 + um2 + umpt");
    // MREPL, so no covered member: the union is exactly um1, then um2.
    TEST_EXPECT_EQ(mount(p.territory, um1, pt, MREPL), 0, "um1 MREPL umpt");
    TEST_EXPECT_EQ(mount(p.territory, um2, pt, MAFTER | MCREATE), 0, "um2 MAFTER|MCREATE umpt");
    struct Thread *t = current_thread();
    TEST_ASSERT(t != NULL && !t->note_call_unwound, "a test thread's call has no mark");
    struct Spoor *q = stalk(&p, root, "umpt", 4, STALK_OPEN, 0);   // for the readdir arms

    for (u32 i = 0; i < 2; i++) {
        bool noted = i == 0;
        g_fix_err_marks = noted;
        walk_reason_set("shared", 22, -T_E_INTR, 0);    // um1's "shared" is refused: EINTR

        g_fix_walk_calls = 0;
        int eh = 0;
        struct Spoor *h = stalk_union_member_holding(&p, pt, "shared", NULL, &eh);
        int hw = g_fix_walk_calls;
        t->note_call_unwound = false;                  // what the EL0-return tail clears
        u64 hq = h ? h->qid.path : 0;
        if (h) spoor_clunk(h);

        int ec = 0;
        struct Spoor *c = stalk_err(&p, root, "umpt/shared", 11, STALK_WALK, 0, &ec);
        t->note_call_unwound = false;
        u64 cq = c ? c->qid.path : 0;
        if (c) spoor_clunk(c);

        int hc = stalk_union_has_child(&p, um1, "shared", 6);
        t->note_call_unwound = false;

        t->note_call_unwound = noted;                  // a call a note has ended already
        g_fix_walk_calls = 0;
        int hp = stalk_union_has_child(&p, um1, "only1", 5);
        int hpw = g_fix_walk_calls;
        t->note_call_unwound = false;

        u8  buf[512];
        u64 q2 = 0;
        g_fix_readdir_calls = 0;
        s64 gd = q ? union_readdir_run(&p, q, buf, (long)sizeof(buf), 0) : -1;
        int rdd = g_fix_readdir_calls;
        t->note_call_unwound = false;
        long nd = un_count_entries(buf, gd, &q2);

        walk_reason_clear();
        g_fix_readdir_err_qid = 22;                    // um1's own listing is refused
        g_fix_readdir_calls = 0;
        s64 gr = q ? union_readdir_run(&p, q, buf, (long)sizeof(buf), 0) : -1;
        int rdr = g_fix_readdir_calls;
        t->note_call_unwound = false;
        g_fix_readdir_err_qid = 0;
        long nr = un_count_entries(buf, gr, NULL);

        g_fix_stat_err_qid = 25;                       // um2's search check is refused
        int eo = 0;
        struct Spoor *o = stalk_err(&p, root, "umpt", 4, STALK_OPEN, 0, &eo);
        t->note_call_unwound = false;
        g_fix_stat_err_qid = 0;
        int on = union_opened(o);
        if (o) spoor_clunk(o);

        g_fix_walk0_fail_qid = 25;                     // um2, the last member, cannot be crossed
        int ex = 0;
        struct Spoor *x = stalk_union_create_member(&p, pt, &ex);
        t->note_call_unwound = false;
        if (x) spoor_clunk(x);
        int e2 = 0;
        struct Spoor *h2 = stalk_union_member_holding(&p, pt, "only2", NULL, &e2);
        t->note_call_unwound = false;
        if (h2) spoor_clunk(h2);
        // The path walk only searches a member's root, so it stands on the source's own fid
        // and needs no such cross, unless the source is an opened file.
        int c2e = 0, l2e = 0;
        struct Spoor *l2 = stalk_err(&p, root, "umpt/only2", 10, STALK_WALK, 0, &l2e);
        bool lent = l2 && l2->qid.path == 27 && !t->note_call_unwound;
        t->note_call_unwound = false;
        if (l2) spoor_clunk(l2);
        um2->flag |= COPEN;
        struct Spoor *c2 = stalk_err(&p, root, "umpt/only2", 10, STALK_WALK, 0, &c2e);
        t->note_call_unwound = false;
        if (c2) spoor_clunk(c2);
        um2->flag &= ~COPEN;
        g_fix_walk0_fail_qid = 0;
        g_fix_err_marks = false;

        TEST_ASSERT(q != NULL, "the union opens");
        TEST_ASSERT(lent, "the path walk finds only2 without a clone of um2, and asks um2 nothing for it");
        if (noted) {
            TEST_ASSERT(h == NULL, "a caught note in um1's walk ends the holder search");
            TEST_EXPECT_EQ(eh, T_E_INTR, "with EINTR");
            TEST_EXPECT_EQ(hw, 1, "um2 is never walked");
            TEST_ASSERT(c == NULL, "the path walk ends too");
            TEST_EXPECT_EQ(ec, T_E_INTR, "with EINTR");
            TEST_EXPECT_EQ(hc, -T_E_INTR, "the dedup probe answers EINTR");
            TEST_EXPECT_EQ(hp, -T_E_INTR, "a probe in a call a note has ended answers EINTR");
            TEST_EXPECT_EQ(hpw, 0, "and walks nothing");
            TEST_EXPECT_EQ(nd, 2l, "the listing stops at the probe: um1's two entries");
            TEST_EXPECT_EQ(rdd, 3, "and reads no member after it: um1 to its end, um2 once");
            TEST_EXPECT_EQ(gr, -(s64)T_E_INTR, "a refused member listing ends the readdir: EINTR");
            TEST_EXPECT_EQ(rdr, 1, "um2 is never read");
            TEST_ASSERT(o == NULL, "a refused member's search check fails the union open");
            TEST_EXPECT_EQ(eo, T_E_INTR, "with EINTR");
            TEST_ASSERT(x == NULL, "the create target's cross failed");
            TEST_EXPECT_EQ(ex, T_E_INTR, "a caught note in the create target's cross answers EINTR");
            TEST_ASSERT(h2 == NULL && c2 == NULL, "um2 holds only2 but gives no fid");
            TEST_EXPECT_EQ(e2, T_E_INTR, "um2 holds it, and a caught note ends the clone that is handed out: EINTR");
            TEST_EXPECT_EQ(c2e, T_E_INTR, "and the path walk, where um2 is an opened file: EINTR");
        } else {
            TEST_EXPECT_EQ(hq, (u64)25, "CONTROL: um1 refused on its own: um2 holds shared");
            TEST_EXPECT_EQ(hw, 2, "CONTROL: both members walked");
            TEST_EXPECT_EQ(cq, (u64)26, "CONTROL: the path walk finds um2's shared");
            TEST_EXPECT_EQ(hc, 0, "CONTROL: the probe reads as absent");
            TEST_EXPECT_EQ(hp, 1, "CONTROL: a probe in a call no note ended walks: um1 holds only1");
            TEST_EXPECT_EQ(hpw, 1, "CONTROL: one walk");
            TEST_EXPECT_EQ(nd, 4l, "CONTROL: the listing goes on, um2's shared listed too");
            TEST_EXPECT_EQ(q2, (u64)26, "CONTROL: the third entry is um2's shared");
            TEST_EXPECT_EQ(rdd, 4, "CONTROL: both members read to their end");
            TEST_EXPECT_EQ(nr, 1l, "CONTROL: um1's listing skipped: um2's only2 alone");
            TEST_EXPECT_EQ(rdr, 3, "CONTROL: um1 refused once, um2 read to its end");
            TEST_EXPECT_EQ(on, 1, "CONTROL: the open skips um2: one member");
            TEST_ASSERT(x == NULL, "CONTROL: the create target's cross failed");
            TEST_EXPECT_EQ(ex, T_E_IO, "CONTROL: the cross's own failure answers EIO");
            TEST_ASSERT(h2 == NULL && c2 == NULL, "CONTROL: um2 could not be crossed");
            TEST_EXPECT_EQ(e2, T_E_IO, "CONTROL: the holder search answers EIO, not absent");
            TEST_EXPECT_EQ(c2e, T_E_IO, "CONTROL: the path walk the same");
        }
    }

    // A death pending: the holder search walks no member. Control, one variable away
    // (the same refusal, no death): um2 holds shared.
    walk_reason_set("shared", 22, -T_E_IO, 0);
    int ek = 0;
    g_fix_walk_calls = 0;
    struct Spoor *hk = stalk_union_member_holding(&p, pt, "shared", NULL, &ek);
    int kw = g_fix_walk_calls;
    u64 kq = hk ? hk->qid.path : 0;
    if (hk) spoor_clunk(hk);
    g_un_p = &p; g_un_pt = pt; g_un_hit = NULL; g_un_err = 0; g_un_walks = -1;
    bool started = test_dying_start(&g_un_thread, un_dying_holding, NULL, /*dead_now=*/true);
    if (started) {
        TEST_YIELD_UNTIL_SOFT(test_dying_done(&g_un_thread));
        if (test_dying_done(&g_un_thread)) test_dying_reap(&g_un_thread);
    }
    walk_reason_clear();
    bool settled = !g_un_thread.proc;           // a walker still running keeps all it walks
    bool dhit = settled && g_un_hit != NULL;
    if (settled) {
        if (g_un_hit) spoor_clunk(g_un_hit);
        if (q) spoor_clunk(q);
        territory_unref(p.territory);
        spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
        spoor_unref(root);
    }

    TEST_EXPECT_EQ(kq, (u64)25, "CONTROL: no death: um1 refused, um2 holds shared");
    TEST_EXPECT_EQ(kw, 2, "CONTROL: both members walked");
    TEST_ASSERT(started, "a dying thread");
    TEST_ASSERT(settled, "the walker was reaped");
    TEST_ASSERT(!dhit, "a death pending ends the holder search");
    TEST_EXPECT_EQ(g_un_err, T_E_INTR, "with EINTR");
    TEST_EXPECT_EQ(g_un_walks, 0, "no member walked");
}

// A shortage of the caller's own (no fid, no table slot, no memory) is no hole in a
// union: the member it could not ask may hold the name, and the next member's entry is
// another file. Each search, the open and the listing end with the reason. The control,
// one variable away, is a member that is broken (EIO): skipped, and um2 answers. The path
// walk and the search for the member that holds a name stand on a member's own fid and ask for no
// clone, unless the member is an opened file, as um1 is for that row; what they can still be
// refused there is the Spoor.
#define UNS_N 4
void test_stalk_union_shortage_is_no_hole(void) {
    static const int rcs[UNS_N] = { -T_E_MFILE, -T_E_NFILE, -T_E_NOMEM, -T_E_IO };
    struct Proc p;
    struct Spoor *root = cross_setup(&p);
    TEST_ASSERT(root != NULL && p.territory != NULL, "cross_setup");
    struct Spoor *um1 = stalk(&p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(&p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(&p, root, "umpt", 4, STALK_MOUNT, 0);
    bool up = um1 && um2 && pt && mount(p.territory, um1, pt, MREPL) == 0 &&
              mount(p.territory, um2, pt, MAFTER) == 0;
    int eq = 0;
    struct Spoor *q = up ? stalk_err(&p, root, "umpt", 4, STALK_OPEN, 0, &eq) : NULL;

    // [what is refused: a member's clone, its stat, its walk of "shared"]
    int walk_e[UNS_N][3], hold_e[UNS_N][3], open_e[UNS_N][3], open_n[UNS_N][3];
    u64 walk_q[UNS_N][3], hold_q[UNS_N][3];
    int  probe[UNS_N];
    long first[UNS_N], next[UNS_N], short_n[UNS_N];
    s64  next_rc[UNS_N], short_rc[UNS_N];
    static u8 buf[512];
    s64 live = -(s64)(spoor_total_allocated() - spoor_total_freed());
    int none_e[4] = { 0 };
    for (u32 k = 0; q && k < 4; k++) {                 // no fixture's word: the Walkqid itself
        g_walkqid_fail_in   = k == 1 ? 2 : 1;          // the name's, then the member's own fid's
        g_walkqid_fail_more = k == 2;                  // a path's name is walked once more
        struct Spoor *c = k < 2
            ? stalk_union_member_holding(&p, pt, "shared", NULL, &none_e[k])
            : stalk_err(&p, root, "umpt", 4, STALK_OPEN, 0, &none_e[k]);
        g_walkqid_fail_in = g_walkqid_fail_more = 0;
        if (c) { none_e[k] = -1; spoor_clunk(c); }
    }
    int shy_n = 0, shy_odd = 0;                        // each Spoor they take, refused in turn
    for (u32 k = 0; q && k < 2; k++)
        for (int i = 1, left = 0; left == 0 && i < 32; i++) {
            int e = 0;
            g_spoor_fail_in = i;
            struct Spoor *c = k == 0
                ? stalk_err(&p, root, "umpt/shared", 11, STALK_WALK, 0, &e)
                : stalk_union_member_holding(&p, pt, "shared", NULL, &e);
            left = g_spoor_fail_in;                    // not reached: they take fewer
            g_spoor_fail_in = 0;
            const u64 at = c ? c->qid.path : 0;
            if (c) spoor_clunk(c);
            shy_n   += !c;
            shy_odd += c ? at != (k == 0 ? 23u : 22u) : e != T_E_NOMEM;
        }
    for (u32 r = 0; q && r < UNS_N; r++) {
        for (u32 w = 0; w < 3; w++) {
            if (w == 0) { g_fix_walk0_fail_qid = 22; g_fix_walk0_fail_rc = rcs[r]; }
            if (w == 1) { g_fix_stat_err_qid   = 22; g_fix_err_rc        = rcs[r]; }
            if (w == 2) walk_reason_set("shared", 22, rcs[r], 0);
            walk_e[r][w] = hold_e[r][w] = open_e[r][w] = 0;
            if (w == 0) um1->flag |= COPEN;
            struct Spoor *c = stalk_err(&p, root, "umpt/shared", 11, STALK_WALK, 0, &walk_e[r][w]);
            walk_q[r][w] = c ? c->qid.path : 0;
            if (c) spoor_clunk(c);
            struct Spoor *h = stalk_union_member_holding(&p, pt, "shared", NULL, &hold_e[r][w]);
            um1->flag &= ~COPEN;
            hold_q[r][w] = h ? h->qid.path : 0;
            if (h) spoor_clunk(h);
            walk_reason_clear();
            g_fix_walk0_fail_qid = 0;
            // The open: um2, since the fd itself is um1 and an open without um1 fails
            // anyway. It walks no name; its third refusal is the clone the listing probes.
            if (w == 1) g_fix_stat_err_qid = 25;
            else { g_fix_walk0_fail_qid = 25; g_fix_walk0_fail_rc = rcs[r]; g_fix_walk0_fail_skip = (int)w / 2; }
            struct Spoor *o = stalk_err(&p, root, "umpt", 4, STALK_OPEN, 0, &open_e[r][w]);
            open_n[r][w] = union_opened(o);
            if (o) spoor_clunk(o);
            g_fix_walk0_fail_qid = 0; g_fix_walk0_fail_rc = 0; g_fix_walk0_fail_skip = 0;
            g_fix_stat_err_qid   = 0; g_fix_err_rc        = 0;
        }
        walk_reason_set("shared", 22, rcs[r], 0);      // the listing asks um1 for um2's "shared"
        probe[r]   = stalk_union_has_child(&p, um1, "shared", 6);
        s64 got    = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
        first[r]   = un_count_entries(buf, got, NULL);
        next_rc[r] = union_readdir_run(&p, q, buf, (long)sizeof(buf), 2);
        next[r]    = un_count_entries(buf, next_rc[r], NULL);
        walk_reason_clear();
        g_fix_readdir_err_qid = 22; g_fix_err_rc = rcs[r];
        short_rc[r] = union_readdir_run(&p, q, buf, (long)sizeof(buf), 0);
        short_n[r]  = un_count_entries(buf, short_rc[r], NULL);
        g_fix_readdir_err_qid = 0;  g_fix_err_rc = 0;
    }
    bool ran = q != NULL;
    live += (s64)(spoor_total_allocated() - spoor_total_freed());
    if (q) spoor_clunk(q);
    territory_unref(p.territory);
    if (um1) spoor_clunk(um1);
    if (um2) spoor_clunk(um2);
    if (pt)  spoor_clunk(pt);
    spoor_unref(root);

    TEST_ASSERT(ran, "the union opens");
    TEST_EXPECT_EQ(live, 0ll, "no early end leaves a Spoor behind");
    for (u32 k = 0; k < 3; k++)
        TEST_EXPECT_EQ(none_e[k], T_E_NOMEM, "a walk that finds no memory for its answer says so");
    TEST_EXPECT_EQ(none_e[3], -1, "and one that finds it at the second try opens the union");
    TEST_ASSERT(shy_n >= 3, "a walk and a search that each find no memory for a Spoor");
    TEST_EXPECT_EQ(shy_odd, 0, "say so, and never answer with um2's");
    for (u32 r = 0; r < UNS_N; r++) {
        bool own = r < UNS_N - 1;
        int  why = -rcs[r];
        for (u32 w = 0; w < 3; w++) {
            TEST_EXPECT_EQ(walk_q[r][w], own ? 0ull : 26ull, "um2's shared stands in only for a broken um1");
            TEST_EXPECT_EQ(walk_e[r][w], own ? why : 0, "the path walk says what it was short of");
            TEST_EXPECT_EQ(hold_q[r][w], own ? 0ull : 25ull, "nor is um2 the member a remove would act on");
            TEST_EXPECT_EQ(hold_e[r][w], own ? why : 0, "and its search says why");
            TEST_EXPECT_EQ(open_n[r][w], own ? -1 : 1, "a directory opens whole, or without a broken member");
            TEST_EXPECT_EQ(open_e[r][w], own ? why : 0, "or says why not");
        }
        TEST_EXPECT_EQ(probe[r], own ? rcs[r] : 0, "a probe that was not made is no absence");
        TEST_EXPECT_EQ(first[r], own ? 2l : 4l, "the listing stops at it, with what is sure");
        TEST_EXPECT_EQ(next[r], own ? 0l : 2l, "and goes on from there once it can");
        if (own) TEST_EXPECT_EQ(next_rc[r], (s64)rcs[r], "until then it says why");
        TEST_EXPECT_EQ(short_n[r], own ? 0l : 1l, "a member that could not be read is not passed over");
        if (own) TEST_EXPECT_EQ(short_rc[r], (s64)rcs[r], "with the reason");
    }
}

// What a walk keeps while it asks a server is counted on the Proc whose thread walks
// (I-32): the buffers of a symlink's expansion, and the members of a union too large for the
// stack. They need no page of its own while it has its bounce budget; with that spent, each
// by the smallest page budget that serves it. The control walks for the kernel.
static struct { struct Proc *p, *ns; struct Spoor *root; u64 q[2], free_q[2], left; u32 least[2], sound; } g_wb;
static struct Spoor *wb_walk(u32 k, int *e) {
    return k == 0 ? stalk_err(g_wb.ns, g_wb.root, "lnb", 3, STALK_WALK, 0, e)
                  : stalk_err(g_wb.ns, g_wb.root, "umpt/only2", 10, STALK_WALK, 0, e);
}
static long wb_legs(void *arg) {
    (void)arg;
    const u32 whole = g_wb.p->page_budget;
    g_wb.p->page_budget = 0;
    for (u32 k = 0; k < 2; k++) {
        struct Spoor *c = wb_walk(k, NULL);
        g_wb.left += g_wb.p->call_pages + g_wb.p->bounce_bytes;
        g_wb.free_q[k] = c ? c->qid.path : 0;
        if (c) spoor_clunk(c);
    }
    g_wb.p->bounce_bytes = PROC_BOUNCE_MAX;
    for (u32 k = 0; k < 2; k++)
        for (u32 b = 0; b <= 8u; b++) {
            int e = 0;
            g_wb.p->page_budget = b;
            struct Spoor *c = wb_walk(k, &e);
            g_wb.left += g_wb.p->call_pages;
            if (c) {
                g_wb.q[k]     = c->qid.path;
                g_wb.least[k] = b;
                spoor_clunk(c);
                break;
            }
            g_wb.sound += e == T_E_NOMEM;
        }
    g_wb.p->page_budget  = whole;
    g_wb.p->bounce_bytes = 0;
    return 0;
}

void test_stalk_a_walks_memory_is_counted(void) {
    for (size_t i = 0; i < sizeof(g_wb); i++) ((u8 *)&g_wb)[i] = 0;
    static struct Proc ns;                             // another Proc's thread reads it
    g_wb.ns   = &ns;
    g_wb.root = cross_setup(&ns);
    TEST_ASSERT(g_wb.root != NULL && ns.territory != NULL, "cross_setup");
    struct Spoor *pt  = stalk(&ns, g_wb.root, "umpt", 4, STALK_MOUNT, 0);
    struct Spoor *um[17];                              // a Spoor each: the same one again only moves
    int mounted = 0;
    for (int i = 0; i < 17; i++) {
        um[i] = stalk(&ns, g_wb.root, i < 16 ? "um1" : "um2", 3, STALK_WALK, 0);
        mounted += pt && um[i] && mount(ns.territory, um[i], pt, i == 0 ? MREPL : MAFTER) == 0;
    }
    u64 ctl[2] = { 0 };
    for (u32 k = 0; k < 2; k++) {
        struct Spoor *c = wb_walk(k, NULL);
        ctl[k] = c ? c->qid.path : 0;
        if (c) spoor_clunk(c);
    }
    const u64 live0 = spoor_total_allocated() - spoor_total_freed();
    struct Proc *p = g_wb.p = test_caught_proc(/*linux_pheno=*/false);
    struct test_caught_leg leg = test_caught_run(p, wb_legs, NULL, NULL, NULL, false);
    if (p) test_caught_proc_free(p, &leg);
    const u64 live1 = spoor_total_allocated() - spoor_total_freed();
    territory_unref(ns.territory);
    if (pt) spoor_clunk(pt);
    for (int i = 0; i < 17; i++) if (um[i]) spoor_clunk(um[i]);
    spoor_unref(g_wb.root);

    TEST_ASSERT(leg.joined && mounted == 17, "a thread of the Proc's own, and a union of seventeen");
    TEST_ASSERT(ctl[0] != 0 && ctl[1] == 27, "control: the kernel's own walks arrive");
    TEST_ASSERT(g_wb.q[0] == ctl[0] && g_wb.q[1] == ctl[1], "and so do the Proc's, with room");
    TEST_ASSERT(g_wb.free_q[0] == ctl[0] && g_wb.free_q[1] == ctl[1], "without a page as well, out of the bounce budget");
    TEST_EXPECT_EQ(g_wb.least[0], 2u, "past that a symlink's expansion is two pages");
    TEST_EXPECT_EQ(g_wb.least[1], 1u, "the members of a large union one");
    TEST_EXPECT_EQ(g_wb.sound, 3u, "below that the walk says that it had no memory");
    TEST_EXPECT_EQ(g_wb.left, 0ull, "and none stays counted");
    TEST_EXPECT_EQ(live1, live0, "nor any Spoor behind");
}

// What an open of a union keeps for its listings is paid for (I-32): on the opener's
// calls while it is made, on the table that names it afterwards, once however many
// descriptors do. It ends with the last of them -- but for a listing in flight -- though
// something else, as a mount would, keeps the handle; and the handle of a union that has
// dissolved still resolves in its member[0] then.
void test_stalk_an_open_union_is_counted(void) {
    enum { MEMBERS = 18 };
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");
    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *pt = stalk(p, root, "umpt", 4, STALK_MOUNT, 0), *um[MEMBERS];
    int mounted = 0;
    for (int i = 0; i < MEMBERS; i++) {
        um[i] = stalk(p, root, i < MEMBERS - 1 ? "um1" : "um2", 3, STALK_WALK, 0);
        mounted += pt && um[i] && mount(p->territory, um[i], pt, i == 0 ? MREPL : MAFTER) == 0;
    }
    const u32 each = union_list_pages(MEMBERS), budget = p->page_budget;
    const bool apart = test_proc_own_account(p);
    const u64 live0 = spoor_total_allocated() - spoor_total_freed();
    p->principal_id = 1000;

    // The table has room, but another call of its holds a page.
    p->page_budget = each;
    p->call_pages  = 1;
    const s64 few = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
    const u32 few_calls = p->call_pages - 1u, few_held = handle_held_pages(p);
    p->call_pages  = 0;
    p->page_budget = each + 1;
    const s64 a = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
    const u32 a_calls = p->call_pages, a_held = handle_held_pages(p);
    const u64 a_claim = test_proc_retains(p);
    const u64 live1 = spoor_total_allocated() - spoor_total_freed();
    const s64 second = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
    const u32 second_calls = p->call_pages, second_held = handle_held_pages(p);
    const u64 live2 = spoor_total_allocated() - spoor_total_freed();
    // With room for a second, each Spoor that it takes is refused in turn.
    int shy = 0, shy_odd = 0;
    u32 shy_left = 0;
    p->page_budget = 2 * each + 1;
    for (int i = 1, left = 0; a >= 0 && left == 0 && i < 8 * MEMBERS; i++) {
        g_spoor_fail_in = i;
        const s64 r = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
        left = g_spoor_fail_in;                        // not reached: it takes fewer
        g_spoor_fail_in = 0;
        if (r >= 0) (void)handle_close(p, (hidx_t)r);
        shy      += r < 0;
        shy_odd  += r >= 0 ? left == 0 : r != -(s64)T_E_NOMEM;
        shy_left += p->call_pages + (handle_held_pages(p) - each);
    }
    const u64 live_shy = spoor_total_allocated() - spoor_total_freed();
    p->page_budget = each + 1;
    const hidx_t b = a >= 0 ? handle_dup(p, (hidx_t)a, RIGHT_READ) : -1;
    const u32 b_held = handle_held_pages(p), b_again = handle_held_recount(p);
    const u64 b_claim = test_proc_retains(p);

    struct Handle got = { 0 };
    struct Spoor *c = a >= 0 && handle_get(p, (hidx_t)a, &got) == 0 ? (struct Spoor *)got.obj : NULL;
    const int close_a = a >= 0 ? handle_close(p, (hidx_t)a) : -1;
    const u32 one_held = handle_held_pages(p);
    const u64 one_claim = test_proc_retains(p);
    struct union_list *listing = c ? union_list_ref(c) : NULL;
    const int close_b = b >= 0 ? handle_close(p, b) : -1;
    const u32 none_held = handle_held_pages(p);
    const u64 none_claim = test_proc_retains(p);
    const bool left = c && c->union_snap && !c->union_snap->list;
    const int n = listing ? listing->n : -1;
    const u64 live3 = spoor_total_allocated() - spoor_total_freed();
    static u8 buf[256];
    const s64 late = c ? union_readdir_run(p, c, buf, (long)sizeof(buf), 0) : 0;
    union_list_unref(listing);
    const u64 live4 = spoor_total_allocated() - spoor_total_freed();

    p->principal_id = PRINCIPAL_SYSTEM;
    p->page_budget  = budget;
    int gone = 0, why = 0;
    while (pt && gone < MEMBERS && unmount(p->territory, pt) == 0) gone++;
    struct Spoor *m0 = c ? stalk_err(p, c, "/", 1, STALK_CREATE, 0, &why) : NULL;
    const bool dissolved = m0 && !m0->union_snap;
    const u64 at = m0 ? m0->qid.path : 0;
    if (m0) spoor_clunk(m0);
    if (c) spoor_clunk(c);
    if (pt) spoor_clunk(pt);
    for (int i = 0; i < MEMBERS; i++) if (um[i]) spoor_clunk(um[i]);
    ocp_teardown(p);

    TEST_ASSERT(mounted == MEMBERS && each > 1, "a union of eighteen, more than a page");
    TEST_EXPECT_EQ(few, -(s64)T_E_NOMEM, "one page short: its calls may not hold it");
    TEST_EXPECT_EQ(few_calls + few_held, 0u, "and nothing stays counted");
    TEST_ASSERT(a >= 0, "with that page it opens");
    TEST_EXPECT_EQ(a_held, each, "the table pays for the members");
    TEST_EXPECT_EQ(a_calls, 0u, "and the call no longer");
    TEST_EXPECT_EQ(second, -(s64)T_E_NOMEM, "a second is past what the Proc may hold");
    TEST_ASSERT(second_held == each && second_calls == 0 && live2 == live1, "and leaves nothing");
    TEST_ASSERT(shy >= 2 * MEMBERS && shy_odd == 0, "with room, one that finds no Spoor says so, whichever it was");
    TEST_ASSERT(shy_left == 0 && live_shy == live2, "and nothing stays counted or open");
    TEST_ASSERT(b >= 0 && b_held == each && b_again == each, "a second descriptor costs nothing");
    TEST_ASSERT(close_a == 0 && one_held == each, "a close of one of two gives nothing back");
    TEST_ASSERT(close_b == 0 && none_held == 0, "the last gives all back");
    TEST_ASSERT(apart && a_claim == each && b_claim == each && one_claim == each && none_claim == 0,
                "and the account claims them for as long, once");
    TEST_ASSERT(left && n == MEMBERS, "the handle, kept, has no list; the listing in flight has");
    TEST_EXPECT_EQ(late, -(s64)T_E_BADF, "none begins any more");
    TEST_EXPECT_EQ(live3 - live4, (u64)(2 * MEMBERS - 1), "every member goes, but for one's twin");
    TEST_EXPECT_EQ(live4 - live0, 3ull, "which the handle keeps, as it does the point");
    TEST_ASSERT(gone > 0 && dissolved && at == 22, "and resolves in, its union dissolved (22)");
}

// um1 and um2 at umpt, in a Proc of its own that is nobody's system. NULL without memory.
static struct Proc *union_proc(void) {
    struct Proc *p = ocp_proc("/");
    if (!p) return NULL;
    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1", 3, STALK_WALK, 0), *um2 = stalk(p, root, "um2", 3, STALK_WALK, 0);
    struct Spoor *pt  = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    bool ok = um1 && um2 && pt && mount(p->territory, um1, pt, MREPL) == 0 &&
              mount(p->territory, um2, pt, MAFTER) == 0;
    spoor_clunk(um1); spoor_clunk(um2); spoor_clunk(pt);
    if (ok) return p;
    ocp_teardown(p);
    return NULL;
}

// The last descriptor closes while a listing sleeps on a member: no table pays for the
// members any more, so the call does. The listing is whole, and the rest goes with it.
static struct { struct Proc *p; hidx_t fd; int closed; u32 before, held, calls; u64 stage; } g_ll;
static void ll_close(void) {
    g_ll.before = handle_held_pages(g_ll.p);
    g_ll.closed = handle_close(g_ll.p, g_ll.fd);
    g_ll.held   = handle_held_pages(g_ll.p);
    g_ll.calls  = g_ll.p->call_pages;
    g_ll.stage  = g_ll.p->bounce_bytes;
}

void test_stalk_a_listing_outlasts_the_close(void) {
    struct Proc *p = union_proc();
    TEST_ASSERT(p != NULL, "a Proc with a union");
    const u64 live0 = spoor_total_allocated() - spoor_total_freed();
    p->principal_id = 1000;
    const s64 fd = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
    struct Handle got = { 0 };
    const bool held = fd >= 0 && handle_get(p, (hidx_t)fd, &got) == 0;
    g_ll.p = p; g_ll.fd = (hidx_t)fd; g_ll.closed = -1;
    static u8 buf[512];
    g_fix_readdir_hook = ll_close;
    const s64 n = held ? union_readdir_run(p, (struct Spoor *)got.obj, buf, (long)sizeof(buf), 0) : -1;
    g_fix_readdir_hook = NULL;
    const u64 after = p->call_pages + p->bounce_bytes;
    if (held) handle_put(&got);
    const u64 live1 = spoor_total_allocated() - spoor_total_freed();
    p->principal_id = PRINCIPAL_SYSTEM;
    ocp_teardown(p);
    u64 qp = 0, ck = 0; char nm[64];
    TEST_ASSERT(held && g_ll.closed == 0, "closed in the middle of a listing");
    TEST_ASSERT(g_ll.before == 1 && g_ll.held == 0, "the table paid a page for the members, and no longer");
    TEST_EXPECT_EQ(g_ll.calls, 1u, "the call pays for them");
    TEST_EXPECT_EQ(g_ll.stage, (u64)PAGE_SIZE, "beside the page it reads into, out of the bounce budget");
    TEST_ASSERT(n > 0 && urd_entry(buf, (long)n, 2, &qp, &ck, nm, sizeof(nm)) > 0 && qp == 27,
                "all three names are there, the last out of um2 (27)");
    TEST_EXPECT_EQ(after, 0ull, "nothing stays counted");
    TEST_EXPECT_EQ(live1, live0, "nor any Spoor behind");
}

// An open that gets no descriptor keeps nothing for a listing: no table would pay for the
// members of a union (I-32). It is one Spoor, member[0]'s directory. The control is an open
// that gets one. An exec's resolution of the same name keeps no more.
static long fix_no_read(struct Spoor *c, void *buf, long n, s64 off) {
    (void)c; (void)buf; (void)n; (void)off;
    return -1;
}

void test_stalk_a_private_open_keeps_no_list(void) {
    struct Proc *p = union_proc();
    TEST_ASSERT(p != NULL, "a Proc with a union");
    const u64 live0 = spoor_total_allocated() - spoor_total_freed();
    struct Spoor *q[2] = { NULL, NULL };
    bool bare[2] = { false, false };
    u64  live[2] = { 0, 0 };
    rights_t r;
    size_t   size = 0;
    const s64 rc = sys_open_private(p, "umpt", 4, 0, &q[0], &r);
    bare[0] = q[0] && !q[0]->union_snap;
    live[0] = spoor_total_allocated() - spoor_total_freed();
    const u64 at = q[0] ? q[0]->qid.path : 0;
    spoor_clunk(q[0]);
    stalkfix.may_back_exec = true;
    stalkfix.read          = fix_no_read;
    g_fix_stat_size        = PAGE_SIZE;
    q[1] = exec_resolve_from_namespace(p, "/umpt", 5, &size);
    g_fix_stat_size        = 0;
    stalkfix.read          = NULL;
    stalkfix.may_back_exec = false;
    bare[1] = q[1] && !q[1]->union_snap;
    live[1] = spoor_total_allocated() - spoor_total_freed();
    spoor_clunk(q[1]);
    const s64 fd = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
    struct Handle got = { 0 };
    int listed = -1;
    if (fd >= 0 && handle_get(p, (hidx_t)fd, &got) == 0) {
        listed = union_opened((struct Spoor *)got.obj);
        handle_put(&got);
    }
    if (fd >= 0) (void)handle_close(p, (hidx_t)fd);
    ocp_teardown(p);
    TEST_ASSERT(rc == 0 && at == 22, "the open lands in member[0] (22)");
    TEST_ASSERT(bare[0], "and keeps nothing of the union");
    TEST_EXPECT_EQ(live[0] - live0, 1ull, "it is one Spoor");
    TEST_ASSERT(q[1] != NULL && bare[1], "nor does the resolution of a program");
    TEST_EXPECT_EQ(live[1] - live0, 1ull, "one Spoor as well");
    TEST_EXPECT_EQ(listed, 2, "control: a descriptor's open has both members");
}

static u64 spoors_live(void) { return spoor_total_allocated() - spoor_total_freed(); }

// A fork leaves a hole for a /srv handle, and a hole costs the child nothing, also when the
// handle is a union's with /srv as its first member. The other way round it is copied, and
// the child pays as its parent does. Each account claims the members for itself, and the last
// is refunded when they are gone.
void test_stalk_a_fork_with_an_open_srv_union(void) {
    struct { s64 fd; int copied; u32 held, child, again; u64 claim[4], at_refund, after; bool same; } r[2] = {{ 0 }};
    for (u32 k = 0; k < 2; k++) {
        const struct test_retained was = test_retained_now();
        struct Proc *p = ocp_proc("/"), *kid = proc_alloc();
        struct Spoor *root = p ? p->territory->root_spoor : NULL;
        struct Spoor *srv = devsrv_attach_registry(srv_boot_registry());
        struct Spoor *um1 = root ? stalk(p, root, "um1",  3, STALK_WALK,  0) : NULL;
        struct Spoor *pt  = root ? stalk(p, root, "umpt", 4, STALK_MOUNT, 0) : NULL;
        r[k].fd = r[k].copied = -99;
        if (kid && srv && um1 && pt && test_proc_own_account(p) && test_proc_own_account(kid) &&
            mount(p->territory, k ? um1 : srv, pt, MREPL) == 0 &&
            mount(p->territory, k ? srv : um1, pt, MAFTER) == 0) {
            r[k].fd     = sys_open_kpath_for_proc(p, SYS_WALK_OPEN_FROM_ROOT, "umpt", 4, 0);
            r[k].held   = handle_held_pages(p);
            r[k].copied = handle_table_copy_into(kid, p);
            r[k].child  = handle_held_pages(kid);
            r[k].again  = handle_held_recount(kid);
            r[k].claim[0] = test_proc_retains(p);
            r[k].claim[1] = test_proc_retains(kid);
            if (r[k].fd >= 0) handle_close(p, (hidx_t)r[k].fd);
            r[k].claim[2] = test_proc_retains(p);
            r[k].claim[3] = test_proc_retains(kid);
            retain_watch_for_test(spoors_live);
            if (r[k].copied == 1) handle_close(kid, (hidx_t)r[k].fd);
            r[k].at_refund = retain_watch_for_test(NULL);
            r[k].after = spoors_live();
        }
        if (srv) spoor_clunk(srv);
        if (um1) spoor_clunk(um1);
        if (pt)  spoor_clunk(pt);
        if (kid) ocp_teardown(kid);
        if (p)   ocp_teardown(p);
        r[k].same = test_retained_same(&was);
    }
    TEST_ASSERT(r[0].fd >= 0 && r[1].fd >= 0, "both unions open");
    TEST_ASSERT(r[0].held > 0 && r[1].held == r[0].held, "and are paid for");
    TEST_ASSERT(r[0].copied == 0 && r[0].child == 0 && r[0].again == 0, "/srv first: a hole, for nothing");
    TEST_ASSERT(r[1].copied == 1 && r[1].child == r[1].held && r[1].again == r[1].held,
                "control: the other way round the child has it, and pays");
    TEST_ASSERT(r[0].claim[0] == r[0].held && r[0].claim[1] == 0, "a hole has no claim either");
    TEST_ASSERT(r[1].claim[0] == r[1].held && r[1].claim[1] == r[1].held, "and a copy has the child's own");
    TEST_ASSERT(r[1].claim[2] == 0 && r[1].claim[3] == r[1].held, "the parent's close ends the parent's alone");
    TEST_ASSERT(r[1].at_refund == r[1].after, "the child's ends when the members are gone");
    TEST_ASSERT(r[0].same && r[1].same, "and nothing of a claim is left behind");
}

// A create by the handle of a dissolved union binds a fid for the handle's member[0]:
// at the caller's share it says so, and no EIO, which reads as a broken directory. The
// control has the fid.
void test_stalk_union_dissolved_at_the_share(void) {
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");
    struct Spoor *root = p->territory->root_spoor;
    struct Spoor *um1 = stalk(p, root, "um1",  3, STALK_WALK,  0);
    struct Spoor *um2 = stalk(p, root, "um2",  3, STALK_WALK,  0);
    struct Spoor *pt  = stalk(p, root, "umpt", 4, STALK_MOUNT, 0);
    s64 r[2] = { 0 };
    u64 parent = 0;
    hidx_t fd = -1;
    if (um1 && um2 && pt && mount(p->territory, um1, pt, MBEFORE) == 0 &&
        mount(p->territory, um2, pt, MAFTER) == 0) {
        struct Spoor *ufd = stalk(p, root, "umpt", 4, STALK_OPEN, 0);
        if (ufd) fd = handle_alloc(p, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, ufd);
        if (ufd && fd < 0) spoor_clunk(ufd);
    }
    bool gone = fd >= 0 && unmount(p->territory, pt) == 0 && unmount(p->territory, pt) == 0;
    fixmade_reset();
    if (gone) {
        g_fix_walk0_fail_qid = 22;
        g_fix_walk0_fail_rc  = -T_E_MFILE;
        r[0] = sys_walk_create_kname_for_proc(p, (u64)fd, "newfile", 7, 1 /*OWRITE*/, 0644);
        g_fix_walk0_fail_qid = 0;
        g_fix_walk0_fail_rc  = 0;
        r[1] = sys_walk_create_kname_for_proc(p, (u64)fd, "newfile", 7, 1 /*OWRITE*/, 0644);
        parent = g_fix_create_last_parent;
    }
    if (um1) spoor_clunk(um1);
    if (um2) spoor_clunk(um2);
    if (pt)  spoor_clunk(pt);
    ocp_teardown(p);
    TEST_ASSERT(gone, "a handle whose union has dissolved");
    TEST_EXPECT_EQ(r[0], -(s64)T_E_MFILE, "no fid for its member[0]: the caller's shortage");
    TEST_ASSERT(r[1] >= 0, "control: with one it creates");
    TEST_EXPECT_EQ(parent, (u64)22, "in member[0] (22)");
}

// A walk on a kernel Dev that finds no memory is no miss: the name may be there, and
// what reads "absent" creates. Each Dev answers NULL for want of its Walkqid; the
// reason is the allocator's to record. The control walks with memory.
void test_stalk_no_memory_is_no_miss(void) {
    static const char dcs[] = { 'm', 'p', 'C', 'd', 'H' };
    int asked = 0;
    for (u32 k = 0; k < sizeof dcs; k++) {
        struct Dev *d = dev_lookup_by_dc(dcs[k]);
        struct Spoor *at = d && d->attach && d->walk ? d->attach(NULL) : NULL;
        if (!at) continue;
        int why[2] = { -1, -1 };
        for (u32 m = 0; m < 2; m++) {
            struct Spoor *nc = spoor_clone(at);
            if (!nc) continue;
            g_walkqid_fail_in = m == 0 ? 1 : 0;
            struct Walkqid *w = dev_walk(at, nc, NULL, 0, &why[m]);
            g_walkqid_fail_in = 0;
            if (w) { walkqid_free(w); spoor_clunk(nc); }
            else   { nc->aux = NULL; spoor_unref(nc); }
        }
        spoor_clunk(at);
        asked++;
        TEST_EXPECT_EQ(why[0], T_E_NOMEM, "a walk without memory says so");
        TEST_EXPECT_EQ(why[1], 0, "control: with memory it lands");
    }
    TEST_ASSERT(asked > 0, "a Dev was asked");
}

// A guest's poll opens a socket's readiness file. A Proc at its fid share is short, not
// its socket broken: POLLNVAL would have an event loop close a live connection. The
// control, one variable away, is a /net that fails.
void test_stalk_guest_poll_at_the_share(void) {
    struct Proc *p = ocp_proc("/");
    TEST_ASSERT(p != NULL, "proc + territory");
    p->phenotype = PHENO_LINUX;
    p->socktab   = (struct viv_socktab *)kzalloc(sizeof(struct viv_socktab), 0);
    s64 r[2] = { 0 };
    s16 got[2] = { 0 };
    bool up = p->socktab != NULL;
    if (up) {
        for (u32 i = 0; i < VIV_SOCK_MAX; i++) p->socktab->s[i].fd = -1;
        viv_socktab_claim(p->socktab, 5, VIV_NET_TCP, 9, VIV_SOCK_CONNECTED, NULL);
        for (u32 k = 0; k < 2; k++) {
            struct pollfd fd = { .fd = 5, .events = POLLIN, .revents = 0 };
            walk_reason_set("net", 0, k == 0 ? -T_E_MFILE : -T_E_IO, 0);
            r[k] = viv_poll_translated(p, &fd, 1, 0);
            walk_reason_clear();
            got[k] = fd.revents;
        }
    }
    ocp_teardown(p);
    TEST_ASSERT(up, "a socket table");
    TEST_EXPECT_EQ(r[0], -(s64)T_E_NOMEM, "at the share the whole call says it is short");
    TEST_EXPECT_EQ(got[0], (s16)0, "and nothing of the socket");
    TEST_EXPECT_EQ(r[1], 1ll, "control: a /net that fails answers for the entry");
    TEST_EXPECT_EQ(got[1], (s16)POLLNVAL, "as POLLNVAL");
}
