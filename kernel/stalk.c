// stalk -- the per-Proc multi-component pathname resolver. See
// <thylacine/stalk.h> + docs/STALK-DESIGN.md. Invariant I-28.
//
// stalk-2 adds Plan 9 `domount`: after resolving a component, stalk crosses to
// the mounted tree iff the resolved Spoor's (dc, devno, qid.path) identity
// matches a Territory mount-table entry (territory.c::mount_lookup). The
// resolver takes N hops, each clone->walk->clunk, via a `trail` of owned clones, with
// `.`/`..` handled in the resolver (never passed to Dev.walk), `..` contained at
// `start`, and a per-component perm_check X-search at each directory hop.
//
// Crossing is "on descent" (Plan 9 namec): a trail Spoor is crossed the moment
// it is used as a directory to walk THROUGH (replaced in place by the mounted
// root, which is then X-checked), and the quarry is crossed at the end (so
// opening a walked mount point opens the mounted root) -- EXCEPT under
// STALK_MOUNT, which returns the mount point's OWN identity so SYS_MOUNT's MREPL
// re-keys the same underlying point. When no mounts exist cross_mounts is a
// table-lookup no-op, so stalk-1 behavior is preserved exactly.
//
// Lifetime discipline:
//   - `start` is BORROWED; never clunked, and reffed only as the answer of a STALK_REMOVE.
//   - each hop: nc = spoor_clone(parent) -- nc->aux is a SHALLOW copy of the
//     parent's aux (a SHARED dev9p fid) until a successful Dev.walk REPLACES it
//     with nc's own fid. So:
//       * walk returns NULL (or the reuse-nc contract is violated): nc still
//         shares the parent's aux -> detach (nc->aux = NULL) + spoor_unref, NOT
//         spoor_clunk (which would clunk the parent's fid).
//       * walk succeeds: nc owns its fid -> push on the trail; clunk-safe.
//   - a crossed Spoor on the trail is LENT by the mount's source (spoor_lend): it
//     walks from the source's fid and holds a reference of the source ->
//     clunk-safe, and nothing was bound for it. A source that is an opened file
//     is cloned instead (no Dev need walk from one), and so is one that its Dev
//     does not lend (Dev.lends).
//   - on return, every trail entry is spoor_clunk'd EXCEPT the quarry, and a
//     quarry that leaves the resolver owns its fid: a crossed Spoor that becomes
//     the answer is cloned then (clone_walk_zero).

#include <thylacine/stalk.h>

#include <thylacine/dev.h>
#include <thylacine/dev9p.h>
#include <thylacine/errno.h>      // T_E_* (the errno-rollout arc; stalk *errp)
#include <thylacine/perm.h>
#include <thylacine/proc.h>       // struct Proc -> territory
#include <thylacine/thread.h>     // current_thread -> note_interruptible
#include <thylacine/notes.h>      // thread_die_pending (a union search's end)
#include <thylacine/spoor.h>
#include <thylacine/syscall.h>    // SYS_WALK_OPEN_NAME_MAX + struct t_stat
#include <thylacine/territory.h>  // mount_lookup + PGRP_MOUNT_CAP + root_ref

#include "../mm/slub.h"           // kmalloc/kfree (the D-1 expansion state)

// Map a spoor_stat_native / Dev return (0 ok, a negative errno, or the generic
// -1) into a POSITIVE T_E_* code for stalk's *errp. A real -errno in [-4095,-2]
// yields its magnitude; -1 (the generic sentinel -- and == -T_E_PERM, which must
// never surface as errno 1) and anything else collapse to T_E_IO.
int stalk_err_code(int ret) {
    if (ret <= -2 && ret >= -4095) return -ret;
    return T_E_IO;
}

// stalk_tip_is_dir -- is the current resolution position a directory? The
// subject is the trail tip, or `start` at depth 0.
//
// #81: POSIX resolves "." and ".." as PATH COMPONENTS, so the thing they are
// resolved *in* must be a directory -- `/etc/passwd/..` is ENOTDIR, not a
// lexical pop back to /etc. stalk handles both tokens itself (they never reach
// Dev.walk), so the #79 gate -- which sits on the real-component path -- never
// saw them, and a file tip silently accepted both.
//
// The type read is deliberately UNCROSSED, unlike the #79 gate (which runs
// after cross-on-descent). Not an oversight -- crossing would be wrong here:
//   - '..' pops a TRAIL ENTRY, and the pop lands on trail[depth-2] whichever
//     Spoor occupies the tip. Crossing would spend a clone_walk_zero to read a
//     type and change nothing about where we land.
//   - '.' must leave the resolution EXACTLY where it was: `/mnt/.` has to mean
//     `/mnt`, and under STALK_MOUNT `/mnt` deliberately does NOT cross (MREPL
//     re-keys the mount point's own identity). Crossing on '.' would make
//     `/mnt/.` return the mounted root while `/mnt` returns the mount point --
//     a divergence this gate would be INTRODUCING, not fixing.
// The two types can disagree only for a mount whose point and root differ in
// kind (a directory grafted onto a file). SYS_MOUNT refuses to install one
// (Plan 9's Emount, ARCH 9.6.1), but that is an install-time check and mount()
// itself does not gate on type; if one existed, `/f/..` would answer ENOTDIR
// while `/f/x` crossed and resolved.
//
// qid.type is the same TOTAL, fetch-free signal #79 established: every Spoor
// carries one, so this gate takes no lock, issues no RPC, and cannot itself
// fail -- there is no "type fetch failed" case to disposition.
static bool stalk_tip_is_dir(struct Spoor **trail, int depth,
                             struct Spoor *start) {
    struct Spoor *tip = (depth > 0) ? trail[depth - 1] : start;
    return (tip->qid.type & QTDIR) != 0;
}

// stalk_tip_may_search -- may the caller SEARCH the current resolution
// position? Same subject as stalk_tip_is_dir: the trail tip, or `start` at
// depth 0. Returns 0, or the errno to fail with.
//
// #84: POSIX resolves "." and ".." INSIDE the current directory, so they are
// lookups like any other and require X (search) on the directory performing
// them. Measured on a POSIX host, non-root: with `chmod 000 d`, `stat("d")`
// SUCCEEDS (the lookup happens in d's parent) while `stat("d/.")`,
// `stat("d/..")` and `stat("d/x")` are all EACCES. The real-component arm has
// always X-checked its parent; the dot arms never reach that arm, so `d000/..`
// resolved where the sibling `d000/x` was denied. Both tokens need it -- the
// task named only '..', but the two measure identically in every row, exactly
// as #81 found for the type gate.
//
// ORDER: the caller runs stalk_tip_is_dir FIRST. That is #79's rule (the x bit
// on a non-directory is meaningless) and it is what POSIX does: a 0000 REGULAR
// FILE answers ENOTDIR for `f/..`, not EACCES -- measured, both tokens. Type
// before permission also keeps this gate free in the common failure.
//
// COST: `carried` when the pounce fused the tip's attrs into the walk that
// produced it (the '.' case -- a '.' breaks a pounce RUN but does not disable
// pouncing, so the previous run's leaf record describes exactly this tip),
// else one spoor_stat_native. That stat is NOT a new cost class: it is the
// same call the real-component arm makes at this same position, and on dev9p
// it is served from the Larder attr cache -- which exists for precisely this
// traffic ("the base X-check (stalk.c) re-stat storm", dev9p_stat_native).
// A '..' path never pounces at all (path_has_dotdot), so nothing is slowed
// that was fast.
//
// The subject is UNCROSSED, matching stalk_tip_is_dir -- required, not merely
// consistent: crossing on '.' would move resolution (`/mnt/.` must still mean
// `/mnt`, the divergence that comment refuses to introduce), so the two halves
// of one gate must read one object. A mount whose point and root differ in X
// is therefore judged by the point. That grants nothing: '.' stays put and
// '..' pops to a Spoor the caller already holds, and reaching any real
// component crosses and X-checks the mounted root as always.
static int stalk_tip_may_search(struct Proc *p, struct Spoor **trail, int depth,
                                struct Spoor *start, const struct t_stat *carried,
                                bool carried_valid) {
    struct Spoor *tip = (depth > 0) ? trail[depth - 1] : start;
    if (!tip->dev || !tip->dev->perm_enforced) return 0;

    struct t_stat st;
    if (carried_valid) {
        st = *carried;
    } else {
        int sr = spoor_stat_native(tip, &st);
        if (sr != 0) return stalk_err_code(sr);
    }
    return (perm_check(p, &st, PERM_X) != 0) ? T_E_ACCES : 0;
}

// Clunk every owned trail entry trail[0..depth). Used both on the success path
// (after the quarry is popped, this releases the ancestors) and on every
// failure path.
static void stalk_unwind(struct Spoor **trail, int depth) {
    while (depth > 0) {
        spoor_clunk(trail[--depth]);
    }
}

// clone_walk_zero -- mint an INDEPENDENT, openable clone of `src` (Plan 9
// cclone): spoor_clone + a zero-element Dev.walk, so dev9p allocates a FRESH fid
// (the clone does NOT keep sharing src's fid via the shallow-copied aux).
// Returns an owned Spoor (ref == 1) or NULL. On failure the clone's still-shared
// aux is detached before unref (NEVER clunk -- that would clunk src's fid).
// Used for the 0-component quarry (clone of `start`) and for a mount cross whose
// result leaves the resolver (clone of the mount source). On NULL, *why (when given) is the reason the Dev
// recorded (dev_walk_failed: a full fid table's ENFILE, a caught note's EINTR),
// ENOMEM for the clone itself, else EIO: the clone binds a fresh fid, so it meets
// every refusal a walk does.
static struct Spoor *clone_walk_zero(struct Spoor *src, int *why) {
    if (why) *why = T_E_IO;
    if (!src || !src->dev || !src->dev->walk) return NULL;
    struct Spoor *q = spoor_clone(src);
    if (!q) { if (why) *why = T_E_NOMEM; return NULL; }
    int reason = 0;
    struct Walkqid *w = dev_walk(src, q, (const char **)0, 0, &reason);
    // Validate the reply shape with the same rigor as the main resolution loop
    // (which rejects w->nqid != 1): a 0-element walk MUST yield w->nqid == 0. A
    // Dev returning w->spoor == q with a phantom step (nqid != 0) would hand back
    // a crossed root carrying a qid the Dev set during a step that never
    // happened. All real Devs honor nname==0 -> nqid==0; reject otherwise.
    if (!w || w->spoor != q || w->nqid != 0) {
        if (w) walkqid_free(w);
        else if (why && reason != 0) *why = reason;
        q->aux = NULL;
        spoor_unref(q);
        return NULL;
    }
    walkqid_free(w);              // a clone-walk has nqid == 0 (no path steps)
    q->flag |= spoor_flag_get(src) & CITSELF;
    if (why) *why = 0;
    return q;
}

// A Spoor standing where `src` stands: with `lend`, on src's own fid, for a caller that
// only walks from it or asks for its metadata; else a clone. An opened `src` is cloned
// either way, since a Dev may refuse to walk from it, or read its opener's state there;
// so is one that its Dev does not lend (a dead 9P session's, whose clone says why).
// *why as clone_walk_zero's.
static struct Spoor *stalk_stand_on(struct Spoor *src, bool lend, int *why) {
    if (!lend || !src || !src->dev || !src->dev->lends || !src->dev->lends(src) ||
        (spoor_flag_get(src) & COPEN))
        return clone_walk_zero(src, why);
    struct Spoor *q = spoor_lend(src);
    if (why) *why = q ? 0 : T_E_NOMEM;
    return q;
}

// Whether to look once more, for a peer Thread has changed the mounts under this walk (*why
// STALK_GONE). STALK_MAX_FOLLOWS times in one walk, as for links: every turn takes another change, and a
// peer that keeps step with the walk would hold it for good. *why is T_E_LOOP then.
static bool stalk_look_again(int *turns, int *why) {
    if (*why != STALK_GONE)               return false;
    if (++*turns <= STALK_MAX_FOLLOWS)    return true;
    *why = T_E_LOOP;
    return false;
}

// `s` with a fid of its own, as every Spoor has that leaves the resolver. Consumes s; NULL with
// *why as clone_walk_zero's.
static struct Spoor *stalk_own(struct Spoor *s, int *why) {
    if (!s->lender) return s;
    struct Spoor *own = clone_walk_zero(s, why);
    spoor_clunk(s);
    return own;
}

// Stand on the source of a mount in `t`. Only here is a session whose server is gone replaced
// by the one that serves its name now: an open file, a working directory and every other Spoor
// of the old session stay what they are (I-11). The new root goes into `t`'s entries in the old
// one's place, so what is asked of an entry's source (I-3's cycle check, MNOEXEC, the shed) is
// asked of the tree the paths go into; other namespaces learn of it on a path of their own (I-1).
static struct Spoor *stalk_stand_on_source(struct Territory *t, struct Spoor *src, bool lend,
                                           int *why) {
    int out = 0;
    struct Spoor *now = (src && src->dev && src->dev->again) ? src->dev->again(src, &out) : NULL;
    int rc = now ? mount_source_replace(t, src, now) : 0;
    if (rc != 0) {
        spoor_clunk(now);
        now = NULL;
        out = rc == MOUNT_REPLACE_RING ? T_E_LOOP : 0;      // else the mount stays the dead one it is
    }
    if (!now) {
        if (out == 0) return stalk_stand_on(src, lend, why);
        if (why) *why = out;
        return NULL;
    }
    struct Spoor *q = stalk_stand_on(now, lend, why);
    spoor_clunk(now);
    return q;
}

// stalk_cross_mounts -- one cross (Plan 9 domount), for the tests alone. Test `probe`'s
// (dc, devno, qid.path) identity against `p`'s Territory mount table; if it is a mount point, mint an
// independent clone-walk of the mounted source and (looping) follow a
// mount-over-a-mount chain to the leaf. `probe` is NOT consumed -- the caller
// decides whether to clunk it.
//   *out == NULL, return 0 : probe is not a mount point (no crossing).
//   *out != NULL, return 0 : crossed; *out is owned (caller clunks it).
//   return -1              : probe IS a mount point but minting the crossed
//                            Spoor failed (OOM / walk error); *out == NULL and
//                            probe is still owned -- the caller fails the walk.
// stalk_cross_src -- cross an already-held mount SOURCE to its leaf root:
// clone_walk_zero mints an INDEPENDENT crossed Spoor (with `lend`, for a caller that
// keeps it inside the resolver, stalk_stand_on takes the source's), then follow any
// mount-over-mount chain (mount_lookup on each crossed link's primary). Does
// NOT consume `src`'s ref (the caller clunks it). Returns the crossed root
// (owned) or NULL on OOM / walk failure, *why (when given) the reason as
// clone_walk_zero's. The #66 path transplant is the
// CALLER's job (the crossed Spoor takes the MOUNT-POINT's name, not the
// source's). Bounded by PGRP_MOUNT_CAP -- I-3 (would_create_mount_cycle at
// mount()) makes the graph acyclic; the bound is a defensive backstop. Extracted
// (UM-8) so a caller holding a source from mount_members_snapshot can cross the
// EXACT snapshot entry rather than re-deriving it by index (UM-7 F4).
// `src_flags` are the entry's: a covered member (MCOVERED) IS its mount point's
// own directory, so it is cloned and never crossed -- crossing it would re-enter
// the union it belongs to -- and a chain that reaches a point whose primary
// member is covered stops there, on that directory. What stands on such a directory
// at the end of a chain, or on the copy of a covered member at another point (MSELF),
// first or on the chain, gets CITSELF, and the lookups find nothing mounted on it:
// neither here, nor at a later step of the walk, nor from a handle on it.
static struct Spoor *stalk_cross_src(struct Proc *p, struct Spoor *src, u32 src_flags,
                                     bool lend, bool *crossed_pheno, int *why) {
    if (why) *why = T_E_IO;
    if (!p || !p->territory || !src) return NULL;
    // A covered member is its point's own directory, not a tree that somebody serves here.
    struct Spoor *cur = (src_flags & MCOVERED) ? stalk_stand_on(src, lend, why)
                                               : stalk_stand_on_source(p->territory, src, lend, why);
    if (!cur) return NULL;
    if (src_flags & MCOVERED) return cur;
    if (src_flags & MSELF) cur->flag |= CITSELF;   // and nothing is found mounted on it
    struct Spoor *id = cur;                        // identity to re-test each round
    for (int hops = 1; hops < PGRP_MOUNT_CAP; hops++) {
        u32 mflags = 0;
        struct Spoor *next = mount_lookup(p->territory, id, &mflags);
        if (!next) break;                          // the crossed link is not itself a point
        if (mflags & MCOVERED) {                   // `cur` is that directory, itself
            spoor_clunk(next);
            cur->flag |= CITSELF;
            break;
        }
        if ((mflags & MPHENO_LINUX) && crossed_pheno) *crossed_pheno = true;
        struct Spoor *crossed = stalk_stand_on_source(p->territory, next, lend, why);
        spoor_clunk(next);
        if (!crossed) { spoor_clunk(cur); return NULL; }
        spoor_clunk(cur);                          // keep only the latest link
        cur = crossed; id = cur;                   // mount-over-mount: re-test
        if (mflags & MSELF) cur->flag |= CITSELF;
    }
    return cur;
}

// Cross `probe` to the root of the member `src`, mounted there with `mflags`; consumes src's
// ref. Returns 0 with *out, or -1 with *why (when given) clone_walk_zero's.
//
// VIVARIUM section 13: *crossed_pheno is only ever set (the caller inits it, NULL when it does
// not resolve for exec), so a pheno-mount at ANY hop of a mount-over-mount chain counts; and
// it is set BEFORE the cross can fail, so that a failure does not lose it.
static int stalk_cross_member(struct Proc *p, struct Spoor *probe, struct Spoor *src, u32 mflags,
                              bool lend, struct Spoor **out, bool *crossed_pheno, int *why) {
    if ((mflags & MPHENO_LINUX) && crossed_pheno) *crossed_pheno = true;
    struct Spoor *root = stalk_cross_src(p, src, mflags, lend, crossed_pheno, why);
    spoor_clunk(src);
    *out = root;
    if (!root) return -1;
    // #66: a crossed Spoor takes the MOUNT-POINT's namespace name -- the user
    // named `probe`'s path (e.g. /mnt), and crossing into the mounted tree keeps
    // that name, NOT the mount source's internal name. Non-load-bearing (I-33).
    spoor_path_transplant(root, probe);
    return 0;
}

// Cross `probe` to the root of its first member. Returns 0 with *out == NULL when nothing is
// mounted there, and -1 when the cross fails. With `several`, a union (two members or more) is
// told in *several and not crossed: how many there are and which is the first come from ONE look
// at the table, since a peer Thread's mount between two would cross a new first member as if
// it stood alone, and the names of the others would be gone for that step.
static int stalk_cross_from(struct Proc *p, struct Spoor *probe, bool *several, bool lend,
                            struct Spoor **out, bool *crossed_pheno, int *why) {
    *out = NULL;
    if (several) *several = false;
    if (!p || !p->territory || !probe) return 0;
    u32 mflags = 0, members = 0;
    struct Spoor *src = mount_first(p->territory, probe, &mflags, &members);
    if (!src) return 0;
    if (several && members > 1) {
        spoor_clunk(src);
        *several = true;
        return 0;
    }
    return stalk_cross_member(p, probe, src, mflags, lend, out, crossed_pheno, why);
}

#ifdef KERNEL_TESTS
int stalk_cross_mounts(struct Proc *p, struct Spoor *probe,
                       struct Spoor **out, bool *crossed_pheno, int *why) {
    return stalk_cross_from(p, probe, NULL, /*lend=*/false, out, crossed_pheno, why);
}
#endif

// ARCH 8.8.3: once a caught note has unwound a wait of this call (its mark, kept
// until an op's own reply stands) or a death is pending, the call sleeps no more:
// a loop over a union's members ends there, since a later member would be walked
// with the note claimed and a hit there is a file the path does not name. A
// server's own EINTR leaves no mark: that member refused, and is skipped.
bool stalk_call_ended(void) {
    struct Thread *t = current_thread();
    return t && (t->note_call_unwound || thread_die_pending(t));
}

bool stalk_shortage(int why) {
    return why == T_E_MFILE || why == T_E_NFILE || why == T_E_NOMEM;
}

// stalk_union_has_child (UM) -- raw Dev.walk existence probe for the union
// readdir dedup (see stalk.h). Mirrors the per-component walk's three miss-path
// cleanups exactly (NULL / reuse-violation share the parent aux -> detach+unref;
// nqid mismatch reused nc -> clunk-safe). No perm_check, no symlink follow: this
// asks only whether the NAME is present, so an earlier member's entry shadows a
// later member's same-named entry regardless of access or link-ness. A member that
// cannot answer reads as not holding the name: the later entry is still listed, so a
// listing may show a name twice. A probe the caller had no fid or memory for
// (stalk_shortage) answers that instead, and one a caught note or a death ended
// -T_E_INTR (stalk_call_ended).
int stalk_union_has_child(struct Proc *p, struct Spoor *dir,
                          const char *name, u32 namelen) {
    (void)p;
    if (stalk_call_ended())                                return -T_E_INTR;
    if (!dir || !dir->dev || !dir->dev->walk)              return 0;
    if (namelen == 0 || namelen > SYS_WALK_OPEN_NAME_MAX)  return 0;
    char nb[SYS_WALK_OPEN_NAME_MAX + 1];
    for (u32 i = 0; i < namelen; i++) nb[i] = name[i];
    nb[namelen] = '\0';

    struct Spoor *nc = spoor_clone(dir);
    if (!nc)                                               return -T_E_NOMEM;
    const char *names[1] = { nb };
    int why = 0;
    struct Walkqid *w = dev_walk(dir, nc, names, 1, &why);
    if (!w) {
        nc->aux = NULL; spoor_unref(nc);
        if (stalk_call_ended()) return -T_E_INTR;
        return stalk_shortage(why) ? -why : 0;
    }
    if (w->spoor != nc) { walkqid_free(w); nc->aux = NULL; spoor_unref(nc); return 0; }
    int found = (w->nqid == 1);
    walkqid_free(w);
    spoor_clunk(nc);    // nc was reused (w->spoor == nc) -> clunk-safe either way
    return found;
}

// A union's members, snapshotted in one ns_lock hold (mount_members_snapshot).
// The common union fits the inline arrays; a larger one gets a stage (proc_stage_alloc, I-32) sized
// from its count, snapshotted again if it grew in between. No array here is
// sized from PGRP_MOUNT_CAP (ARCH 9.1): at the cap one would not fit a kernel
// stack.
#define UNION_MEMBERS_INLINE 16
struct union_members {
    struct Spoor **src;
    u32           *flags;
    int            n;
    size_t         heap;            // the array's bytes (proc_stage_alloc, I-32); 0 while inline
    struct Spoor  *src_inline[UNION_MEMBERS_INLINE];
    u32            flags_inline[UNION_MEMBERS_INLINE];
};

// Snapshot the members of the union at `point` into `um`, each ref-held.
// Returns 0, or T_E_NOMEM with nothing held. union_members_release undoes it.
static void union_members_drop_array(struct union_members *um) {
    if (um->heap) proc_stage_free(current_thread()->proc, um->src, um->heap);
    um->heap  = 0;
    um->src   = um->src_inline;
    um->flags = um->flags_inline;
}

static int union_members_take(struct Proc *p, struct Spoor *point,
                              struct union_members *um) {
    um->heap = 0;
    um->n    = 0;
    union_members_drop_array(um);
    int room = UNION_MEMBERS_INLINE;
    for (;;) {
        int n = mount_members_snapshot(p->territory, point, um->src, um->flags, room);
        if (n <= room) {
            um->n = n;
            return 0;
        }
        // Doubling ends the rounds: a point's members never pass the cap.
        union_members_drop_array(um);
        room = n > PGRP_MOUNT_CAP / 2 ? PGRP_MOUNT_CAP : 2 * n;
        const size_t bytes = (size_t)room * (sizeof(struct Spoor *) + sizeof(u32));
        void *buf = proc_stage_alloc(current_thread()->proc, bytes);
        if (!buf) return T_E_NOMEM;
        um->heap  = bytes;
        um->src   = buf;
        um->flags = (u32 *)(um->src + room);
    }
}

static void union_members_release(struct union_members *um) {
    for (int k = 0; k < um->n; k++) spoor_clunk(um->src[k]);
    union_members_drop_array(um);
    um->n = 0;
}

// stalk_union_create_member (UM) -- the create-target member of the union at
// `base`: the FIRST member (declared order) whose mount entry carries MCREATE,
// crossed to its leaf root, ref-held (ARCH 9.5 "create in the first writable
// mount"). Returns the crossed member (caller clunks), or NULL when no member
// is MCREATE-flagged (caller answers -T_E_ACCES: the union has no writable
// target) or a member cross fails (*errp = T_E_IO). The create is member-scoped
// (Plan 9): it does NOT check other members for the leaf name -- the merged-view
// existence check is the open-first leg's job.
//
// A point holding ONE member is not a union (ARCH 9.5: a union is several mounts)
// and its create target is that member, MCREATE or not -- what the resolver's
// plain cross gives openat(O_CREAT) through the same point. Decided on the same
// atomic snapshot, so a union unmounted down to one member answers alike on the
// path and on a dirfd; before, the dirfd paths (SYS_WALK_CREATE, rename's
// destination) refused with ACCES what the path created (shed audit r4 F5).
// MCREATE routes a create inside a union; it was never the authority to create,
// which is the member Dev's own permission check.
struct Spoor *stalk_union_create_member(struct Proc *p, struct Spoor *base, int *errp) {
    *errp = 0;
    if (!p || !p->territory || !base) return NULL;
    // UM-8 F4: members and flags in one hold, then the FIRST MCREATE source is crossed itself: a
    // concurrent unmount must not put another member, not flagged writable, in its place.
    struct union_members um;
    int err = union_members_take(p, base, &um);
    if (err) { *errp = err; return NULL; }
    if (um.n == 0) *errp = STALK_GONE;
    struct Spoor *cm = NULL;
    for (int k = 0; k < um.n; k++) {
        if ((um.flags[k] & MCREATE) || um.n == 1) {
            int cw = T_E_IO;
            cm = stalk_cross_src(p, um.src[k], um.flags[k], false, NULL, &cw);   // the FIRST MCREATE member (or the only one)
            if (cm) spoor_path_transplant(cm, base);  // #66: the mount-point name
            else    *errp = stalk_call_ended() ? T_E_INTR : cw;   // the chosen member failed to cross
            break;                                     // Plan 9: create in the FIRST writable
        }
    }
    union_members_release(&um);
    // cm NULL + *errp 0  -> no MCREATE member (caller: -T_E_ACCES);
    // cm NULL + *errp set -> the first MCREATE member failed to cross (its
    //                       reason: the Dev's, else IO);
    // cm NULL + *errp NOMEM -> the snapshot could not be taken.
    return cm;
}

// union_snap_point_only (UM-8c R2-F2) -- a POINT-ONLY snapshot: the retained
// union mount point with NO member opens (no list). Tags an O_PATH (STALK_WALK)
// union base so the F5 fd-mutation / fd-resolution consumers -- which key on
// union_snap->point -- reach the union off this handle (native fs:: opens its
// mutation parent O_PATH) WITHOUT opening any member (the O_PATH no-byte-I/O
// posture). An O_PATH handle is CWALKONLY so it never readdirs. Returns NULL +
// *errp on OOM.
static struct union_snap *union_snap_point_only(struct Spoor *point, int *errp) {
    *errp = 0;
    struct union_snap *snap = kmalloc(sizeof(*snap), KP_ZERO);
    if (!snap) { *errp = T_E_NOMEM; return NULL; }
    snap->point = point;
    spoor_ref(point);
    return snap;
}

// stalk_build_union_snap (UM-8 F1/F2/F4/F7) -- capture the opened-member
// snapshot of the union at `point` (a mount point with >= 2 members) for a
// STALK_OPEN, so spoor_readdir_run can merge every member. Snapshots all member
// sources ATOMICALLY (mount_members_snapshot, one ns_lock hold -- F4), then per
// member in declared order: cross to its leaf root (stalk_cross_src on the held
// source, never a re-derived index -- F4), skip a non-directory, R-gate (PERM_R;
// a denied member is SKIPPED, Plan 9 union semantics -- F2), and OPEN it OREAD
// (F1: a dev9p member EINVALs a Treaddir on a clone-walked-but-unopened fid, so
// each member must be opened HERE and RETAINED -- F7 -- for the fd's life).
// Returns a snapshot (its list may be of 0 members: every one denied/failed
// -> the union reads as empty), or NULL at a shortage (stalk_shortage) or a caught
// note, *errp saying which. The caller stores it on the opened (member[0]) Spoor;
// spoor_free_internal frees it. *paid is what the list costs, counted on p's calls
// (I-32) whatever is returned: the caller gives it back when its own call ends, for
// from there on a handle table counts it. *first is the first member's source, ref-held, with its
// flags, and the handle is crossed from it: a handle that stood in another member than its
// listing begins with would be neither the union before a peer's mount nor the one after.
// NULL with *errp 0: there is no union any more.
static struct union_snap *stalk_build_union_snap(struct Proc *p, struct Spoor *point, u32 *paid,
                                                 struct Spoor **first, u32 *first_flags, int *errp) {
    struct union_snap *snap = union_snap_point_only(point, errp);
    if (!snap) return NULL;
    struct union_members um;
    int err = union_members_take(p, point, &um);
    if (err) {
        union_snap_free(snap);
        *errp = err;
        return NULL;
    }
    if (um.n < 2) {
        union_members_release(&um);
        union_snap_free(snap);
        return NULL;
    }
    const u32 pages = union_list_pages((u32)um.n);
    struct union_list *list = NULL;
    if (proc_call_charge(p, pages)) {
        *paid = pages;
        list = kmalloc_user(sizeof(*list) + (size_t)um.n * sizeof(struct union_member), 0,
                            proc_resource_exempt(p));
    }
    if (!list) {
        union_members_release(&um);
        union_snap_free(snap);
        *errp = T_E_NOMEM;
        return NULL;
    }
    list->refs  = 1;
    list->n     = 0;
    snap->list  = list;
    snap->pages = pages;
    int why = 0;
    for (int k = 0; k <= um.n; k++) {
        // A member skipped for a caught note, or for a shortage that passes, would
        // leave the fd's listing short for its life: the open fails instead (ARCH 8.8.3).
        bool ended = stalk_call_ended();
        if (ended || stalk_shortage(why)) {
            union_members_release(&um);
            union_snap_free(snap);
            *errp = ended ? T_E_INTR : why;
            return NULL;
        }
        if (k == um.n) break;
        struct Spoor *root = stalk_cross_src(p, um.src[k], um.flags[k], false, NULL, &why);  // pheno irrelevant to readdir
        if (!root)                              continue;        // cross hole -> skip (Plan 9)
        if (!(root->qid.type & QTDIR)) { spoor_clunk(root); continue; }  // non-directory member
        if (root->dev && root->dev->perm_enforced) {            // R-gate (F2): deny -> SKIP
            struct t_stat st;
            int sr = spoor_stat_native(root, &st);
            if (sr != 0) why = stalk_err_code(sr);
            if (sr != 0 || perm_check(p, &st, PERM_R) != 0) { spoor_clunk(root); continue; }
        }
        if (!root->dev || !root->dev->open) { spoor_clunk(root); continue; }
        // R2-F1: mint the UNOPENED walkable clone BEFORE opening. A 9P server
        // rejects a Twalk from an OPENED fid (Stratum h_walk is_open -> EINVAL),
        // so the readdir dedup probe cannot reuse the opened member; clone_walk_
        // zero mints an independent 0-walk fid off the still-unopened root.
        struct Spoor *walkable = clone_walk_zero(root, &why);
        if (!walkable)                      { spoor_clunk(root); continue; }
        struct Spoor *op = root->dev->open(root, 0 /* OREAD */); // opened fid for readdir
        if (!op) {
            why = stalk_err_code((int)spoor_open_errno(root));
            spoor_clunk(walkable); spoor_clunk(root); continue;
        }
        if (op != root) spoor_clunk(root);   // Dev.open replaced the Spoor -> adopt the opened one
        list->m[list->n].opened   = op;
        list->m[list->n].walkable = walkable;
        list->n++;
    }
    *first       = um.src[0];
    *first_flags = um.flags[0];
    spoor_ref(*first);
    union_members_release(&um);                                  // done with the sources
    return snap;
}

// stalk_union_handle_walkable -- the Spoor to RESOLVE FROM once a union
// handle's union has dissolved (ARCH 9.6.10: the handle is then a plain handle
// on member[0]). A STALK_OPEN union handle IS member[0], but OPENED, and a Dev
// may refuse to walk an opened Spoor (9P forbids a Twalk -- a zero-element clone
// included -- from an opened fid: Stratum h_walk, mirrored by the test fixture).
// While the union lives that never shows, because every resolution leaves
// through the point; dissolved, the opened handle would answer an I/O error for
// "." and for member[0]'s own names on exactly the Devs that matter. The snapshot
// retains the member the handle was opened on UNOPENED (union_snap_attach).
// Borrowed: it is set before the handle is published and lives as long as `h`, which
// the caller holds across the resolution.
static struct Spoor *stalk_union_handle_walkable(struct Spoor *h) {
    return h->union_snap && h->union_snap->self ? h->union_snap->self : h;
}

// Tag `h`, crossed from the union's point and not yet published, with `snap`. Its own
// member's unopened twin is in the list, matched by identity, never by index -- the
// list skips a member it could not open, and a mount landing between the snapshot and
// the handle's own cross can make m[0] a different member. No match: the handle is
// resolved from itself.
static void union_snap_attach(struct Spoor *h, struct union_snap *snap) {
    for (int k = 0; snap->list && k < snap->list->n; k++) {
        struct Spoor *w = snap->list->m[k].walkable;
        if (w->dc != h->dc || w->devno != h->devno || w->qid.path != h->qid.path) continue;
        spoor_ref(w);
        snap->self = w;
        break;
    }
    h->union_snap = snap;
}

// The handle that a path ending on the union at `point` gives: its first member, crossed. With
// STALK_OPEN it holds the opened-member snapshot (UM-8: union_snap = Chan.umh), from which
// spoor_readdir_run merges every member (dedup first-wins); that is built from the point, for
// each member must be crossed + R-gated + OPENED (a clone-walked one EINVALs dev9p readdir --
// UM-7 F1). With STALK_WALK (O_PATH) it holds the point alone and no member is opened (R2-F2):
// native fs:: opens its mutation parent so, and the calls by descriptor reach the union off it.
// A STALK_STAT asks for neither. NULL with *why, STALK_GONE when there is no union any more.
__attribute__((noinline))
static struct Spoor *stalk_union_handle(struct Proc *p, struct Spoor *point, int amode, bool lend,
                                        u32 *paid, bool *crossed_pheno, int *why) {
    struct union_snap *snap = NULL;
    struct Spoor *first = NULL, *h = NULL;
    u32 flags = 0, members = 0;
    *why = 0;
    if (amode == STALK_OPEN) {
        snap = stalk_build_union_snap(p, point, paid, &first, &flags, why);
    } else {
        if (amode == STALK_WALK) snap = union_snap_point_only(point, why);
        if (*why == 0) first = mount_first(p->territory, point, &flags, &members);
        if (first && members < 2) { spoor_clunk(first); first = NULL; }
    }
    if (first) {
        if (stalk_cross_member(p, point, first, flags, lend, &h, crossed_pheno, why) == 0) {
            if (snap) union_snap_attach(h, snap);
            return h;
        }
    } else if (*why == 0) {
        *why = STALK_GONE;
    }
    union_snap_free(snap);
    return NULL;
}

// The point of the union that `base` is a handle on, borrowed from it, while something is
// mounted there in p's Territory; else NULL.
static struct Spoor *stalk_handle_point(struct Proc *p, struct Spoor *base) {
    struct Spoor *point = base->union_snap ? base->union_snap->point : NULL;
    struct Spoor *m = point ? mount_lookup(p ? p->territory : NULL, point, NULL) : NULL;
    if (!m) return NULL;
    spoor_clunk(m);
    return point;
}

// The point of the union that `base` is, or is a handle on: the handle's while something is
// mounted there, else `base` itself when two or more are mounted on it. NULL when neither.
static struct Spoor *stalk_base_point(struct Proc *p, struct Spoor *base) {
    struct Spoor *point = stalk_handle_point(p, base);
    if (point) return point;
    u32 members = 0;
    struct Spoor *m = mount_first(p ? p->territory : NULL, base, NULL, &members);
    if (m) spoor_clunk(m);
    return members > 1 ? base : NULL;
}

struct Spoor *stalk_unopened(struct Spoor *h, int *why) {
    struct Spoor *d = clone_walk_zero(stalk_union_handle_walkable(h), why);
    if (!d || !h->union_snap || !h->union_snap->point) return d;
    d->union_snap = union_snap_point_only(h->union_snap->point, why);
    if (d->union_snap) return d;
    spoor_clunk(d);
    return NULL;
}

// path_has_dotdot -- pre-scan for a ".." component. The POUNCE compresses a
// run of components into ONE trail entry (intermediates never materialize as
// Spoors), which is incompatible with `..`'s pop-one-component semantics --
// a pop into the middle of a pounced run has no Spoor to land on. Any ".."
// in the path therefore disables the pounce wholesale and the resolver runs
// today's per-component loop (the design's stated worst case). Toolchain paths
// in the motivating workloads are absolute and '..'-free, so the pounce
// applies to them.
//
// #83 note: the cwd join no longer collapses '..' (collapsing it popped
// components that were never walked -- see cwd_join), so a cwd-relative path
// SPELLED with '..' now takes this per-component path. That is the same cost
// an absolute path spelled with '..' has always paid, on exactly the paths
// that were previously resolving incorrectly.
static bool path_has_dotdot(const char *path, u64 pathlen) {
    u64 i = 0;
    while (i < pathlen) {
        while (i < pathlen && path[i] == '/') i++;
        u64 s = i;
        while (i < pathlen && path[i] != '/') i++;
        if (i - s == 2 && path[s] == '.' && path[s + 1] == '.') return true;
    }
    return false;
}

// path_has_trailing_slash -- POSIX 4.13: a pathname holding at least one
// non-'/' character and ending in one or more '/' characters names a
// DIRECTORY. The tokenizer collapses separator runs, so without this the
// trailing '/' is simply dropped and `/etc/passwd/` resolves the file (#82).
//
// The "at least one non-'/'" clause is why this scans back rather than testing
// the last byte: "/" and "//" have NO component before the trailing run, so
// the rule does not apply to them at all (they name the base, which the caller
// already vouched for). "" is likewise exempt.
static bool path_has_trailing_slash(const char *path, u64 pathlen) {
    if (pathlen == 0 || path[pathlen - 1] != '/') return false;
    u64 t = pathlen;
    while (t > 0 && path[t - 1] == '/') t--;
    return t > 0;   // a real component precedes the trailing separator run
}

// =============================================================================
// D-1: symlink expansion (docs/DISTRO.md section 4; refines I-28).
// =============================================================================

// Byte copy (freestanding kernel; spans bounded by SYS_OPEN_PATH_MAX).
static void sx_copy(char *dst, const char *src, u64 n) {
    for (u64 b = 0; b < n; b++) dst[b] = src[b];
}

// Lazily-allocated expansion state: a symlink-free resolution (the entire
// native boot surface) never allocates it. A little over 4 KiB, made at the FIRST
// expansion, freed on every stalk_core exit. The walk asks servers with it in hand,
// so it is a stage of the walking thread's Proc (proc_stage_alloc, I-32).
struct stalk_expand {
    char buf[2][SYS_OPEN_PATH_MAX + 1];   // spliced component streams (flip:
                                          // a build reads buf[cur] / the
                                          // caller's original and writes
                                          // buf[cur^1] -- never overlapping)
    char tgt[SYS_OPEN_PATH_MAX + 1];      // readlink scratch
    // The CONSUMED RECORD: the concatenation, across superseded buffers, of
    // every component span consumed before its splice point. Each recorded
    // component was PHYSICALLY WALKED by this resolution when it was
    // consumed, so re-resolving the record reproduces the walk (a restart
    // races concurrent renames exactly as two sequential resolutions would).
    // Appended at each splice; reset on restart (the rebuilt path
    // re-consumes) and on re-anchor (the position is the root -- nothing
    // before it survives).
    char consumed[SYS_OPEN_PATH_MAX + 1];
    u64  consumed_len;
    u64  buflen;                 // length of buf[cur]
    int  cur;                    // which buf[] the resolver's `path` aliases
    int  follows;                // expansions so far (bound: STALK_MAX_FOLLOWS)
    struct Spoor *owned_base;    // absolute re-anchor: ref-held Territory root
    struct Spoor *owned_anchor;  // served re-anchor (DISTRO 4.6): ref-held
                                 // anchor -- the base while base == it
    bool anchor_pheno;           // the phenotype crossed on the way to
                                 // owned_anchor (it carries while it is the base)
};

static void stalk_expand_free(struct stalk_expand *ex) {
    if (!ex) return;
    if (ex->owned_base)   spoor_clunk(ex->owned_base);
    if (ex->owned_anchor) spoor_clunk(ex->owned_anchor);
    proc_stage_free(current_thread()->proc, ex, sizeof(*ex));
}

// What the batched walk gathers and is told: the run's names, where each ends in the path, and
// the server's record of each. Two KiB that everything below a crossing or a link would else have
// above it on the kernel stack. Without memory for it a path is walked one name at a time.
struct stalk_run {
    const char   *names[DEV_WALK_ATTRS_MAX];
    size_t        lens [DEV_WALK_ATTRS_MAX];
    u64           ends [DEV_WALK_ATTRS_MAX];
    struct t_stat sts  [DEV_WALK_ATTRS_MAX];
};

static void stalk_run_free(struct stalk_run *run) {
    proc_stage_free(current_thread()->proc, run, sizeof(*run));
}

// The logical offset of the current buffer's first byte: the consumed record
// precedes it (section 4.1's splice state).
static u64 stalk_lbase(const struct stalk_expand *ex) {
    return ex ? ex->consumed_len : 0;
}

// stalk_anchors -- the mount crossings standing on the trail, for the
// served-link anchor (DISTRO 4.6). Bit d of `mask`: trail[d] is a root that a
// mount crossing produced (the base cross or a descent cross) -- or, with the
// same bit in `umask`, a union child, whose member root is not on the trail.
// loff[d] is the LOGICAL offset (stalk_lbase) where the components walked
// below that root begin; a splice never moves a consumed component, so the
// offset survives one. `pmask` bit d: the phenotype accumulated by that
// crossing. No bit is ever set at or above `depth`: a pop clears its bit and
// a restart clears them all. `base_point` is what stands in for the entry below
// trail[0]: the point of the union that steps from the base go through
// (stalk_stand_at_base), borrowed from the base, or NULL.
struct stalk_anchors {
    struct Spoor *base_point;
    u64 mask;
    u64 umask;
    u64 pmask;
    u16 loff[STALK_MAX_DEPTH];
};
_Static_assert(STALK_MAX_DEPTH <= 64, "one anchor bit per trail entry");
_Static_assert(2 * SYS_OPEN_PATH_MAX <= 0xFFFF,
               "a logical offset (consumed record + buffer) fits a u16");

static void stalk_anchor_set(struct stalk_anchors *a, int d, u64 loff,
                             bool via_union, bool pheno) {
    u64 bit = 1ull << d;
    a->mask |= bit;
    a->umask = via_union ? (a->umask | bit) : (a->umask & ~bit);
    a->pmask = pheno     ? (a->pmask | bit) : (a->pmask & ~bit);
    a->loff[d] = (u16)loff;
}

static void stalk_anchor_clear(struct stalk_anchors *a, int d) {
    u64 keep = ~(1ull << d);
    a->mask  &= keep;
    a->umask &= keep;
    a->pmask &= keep;
}

// The phenotype of what is on the trail: its innermost crossing has that of every one
// below it, and `seed` is what the pass began with.
static bool stalk_pheno_left(const struct stalk_anchors *a, bool seed) {
    if (!a->mask) return seed;
    int d = 63 - __builtin_clzll(a->mask);
    return (a->pmask >> d) & 1;
}

// stalk_name -- the name of where a resolution stands, relative to its start,
// for stalk_landed (SYS_CHDIR stores it; STALK-DESIGN section 4.3).
// It is BUILT the way the trail is -- a push appends the components its entry
// consumed, a '..' pop truncates to the entry below, a restart truncates to
// the new base's name -- and never read from a Spoor's Path (I-33). Nothing in
// the resolver consults it. end[d] is the length once trail[d] stands; `base`
// is the name of the current base. A name that outgrows the buffer latches
// `overflow` and the caller fails, even if a later '..' would shorten it.
struct stalk_name {
    char *buf;
    u32   cap;
    u32   len;
    u32   base;
    bool  overflow;
    u16   end[STALK_MAX_DEPTH];
};
_Static_assert(SYS_OPEN_PATH_MAX + 1 <= 0xFFFF, "a name length fits a u16");

static void stalk_name_append(struct stalk_name *nm, const char *c, u64 clen) {
    if (nm->overflow || nm->len + 1 + clen >= nm->cap) { nm->overflow = true; return; }
    nm->buf[nm->len++] = '/';
    for (u64 k = 0; k < clen; k++) nm->buf[nm->len++] = c[k];
}

// trail[d] is about to stand, having consumed names[0..n).
static void stalk_name_push(struct stalk_name *nm, int d,
                            const char *const *names, const size_t *lens, int n) {
    if (!nm) return;
    for (int j = 0; j < n; j++) stalk_name_append(nm, names[j], lens[j]);
    nm->end[d] = (u16)nm->len;
}

static void stalk_name_push1(struct stalk_name *nm, int d, const char *c, u64 clen) {
    if (!nm) return;
    stalk_name_append(nm, c, clen);
    nm->end[d] = (u16)nm->len;
}

// The trail is `depth` deep after a pop or an unwind: stand on its tip's name.
static void stalk_name_settle(struct stalk_name *nm, int depth) {
    if (nm) nm->len = depth > 0 ? nm->end[depth - 1] : nm->base;
}

// Stand at the base. A union there is left as it is, and an->base_point, borrowed, is the point
// that a step from the base goes through: of a union handle its own while that hosts a member,
// else the base itself when two or more are mounted on it. Of one mount the mounted root becomes
// trail[0], which no `..` pops, with the names below it from `loff` on. Returns the depth, or -1
// with *why.
static int stalk_stand_at_base(struct Proc *p, struct Spoor *base, u64 loff, struct Spoor **trail,
                               struct stalk_anchors *an, struct stalk_name *nm,
                               bool *crossed_pheno, int *why) {
    an->base_point = stalk_handle_point(p, base);
    if (an->base_point) return 0;
    struct Spoor *top = NULL;
    bool several;
    if (stalk_cross_from(p, base, &several, /*lend=*/true, &top, crossed_pheno, why) < 0) return -1;
    if (several) an->base_point = base;
    if (!top) return 0;
    stalk_anchor_set(an, 0, loff, false, crossed_pheno && *crossed_pheno);
    stalk_name_push(nm, 0, NULL, NULL, 0);         // a cross keeps the name
    trail[0] = top;
    return 1;
}

// stalk_expand_link -- read `link`'s target and splice it into the component
// stream. Caller: the per-component arm, on a walked QTSYMLINK Spoor whose
// Dev has a readlink slot and whose disposition says FOLLOW; the caller
// clunks `link` afterward regardless of outcome. `s` / `i` delimit the link
// component in the CURRENT buffer (s = its first byte; i = just past it).
//
// Returns:
//    0 : in-place splice. ex->buf[ex->cur] = target ++ remaining; the caller
//        continues the SAME resolution (trail intact) at i = 0.
//    1 : RESTART. ex->buf[ex->cur] = the full rebuilt path; the caller
//        unwinds the trail and re-enters from *basep. Taken for an ABSOLUTE
//        target (re-anchored at the caller's own Territory root -- I-28:
//        never a global root, so a confined Proc's /bin/sh -> /bin/busybox
//        resolves inside its container BY CONSTRUCTION, not by call-site
//        audit; the restart is FREE of re-walk cost, since the rebuilt path
//        is exactly target ++ remaining resolved from the anchor) and for a
//        '..'-BEARING RELATIVE target (the load-bearing case: a '..' pop
//        must land on a 1:1 trail entry, and only a fresh resolution --
//        pounce disabled by the '..' now in the path -- guarantees the whole
//        trail is 1:1; the soundness argument lives at the '..' arm).
//   -1 : failure; *errp set (T_E_LOOP at the bound, T_E_NOMEM, T_E_INVAL on
//        overflow / a NUL-bearing target, a propagated readlink errno).
//
// A SERVED link -- one whose Dev answers remote (DISTRO 4.6) -- always takes
// the RESTART, from its anchor rather than from *basep: stalk_expand_served.
// `trail`/`depth`/`an` are the resolution's position, `held` is the root of the member
// that holds the link when it was walked through the union at the trail tip, else NULL (the
// link is not on the trail yet), and `pheno` is the phenotype accumulated so far.
static int stalk_expand_served(struct Proc *p, struct stalk_expand *ex,
                               struct Spoor *link,
                               const char *path, u64 pathlen, u64 s, u64 i,
                               u64 tlen, bool tgt_abs, struct Spoor **basep,
                               struct Spoor *const *trail, int depth,
                               const struct stalk_anchors *an,
                               struct Spoor *held, bool pheno,
                               struct stalk_name *nm, int *errp);

static int stalk_expand_link(struct Proc *p, struct stalk_expand **exp,
                             struct Spoor *link,
                             const char *path, u64 pathlen, u64 s, u64 i,
                             struct Spoor **basep,
                             struct Spoor *const *trail, int depth,
                             const struct stalk_anchors *an,
                             struct Spoor *held, bool pheno,
                             struct stalk_name *nm, int *errp) {
    struct stalk_expand *ex = *exp;
    if (!ex) {
        ex = proc_stage_alloc(current_thread()->proc, sizeof(*ex));
        if (!ex) { *errp = T_E_NOMEM; return -1; }
        ex->consumed_len = 0;
        ex->buflen       = 0;
        ex->cur          = 0;
        ex->follows      = 0;
        ex->owned_base   = NULL;
        ex->owned_anchor = NULL;
        ex->anchor_pheno = false;
        *exp = ex;
    }
    if (++ex->follows > STALK_MAX_FOLLOWS) { *errp = T_E_LOOP; return -1; }

    // Bound the return BEFORE it is used as one. `tlen` indexes ex->tgt in the
    // NUL scan and path_has_dotdot below, and both run before the splice-time
    // length checks -- so a Dev returning more than it was given would read
    // past the buffer (and past the kmalloc'd struct) at those two sites, not
    // at the splice. Every other vtable contract in this file is defended the
    // same way (the reuse-nc rule, the walk shape check, the ATTRS_UNSUPPORTED
    // sentinel re-check), all of them "unreachable" for the in-tree Devs;
    // .readlink is a public NULL-permitted slot and gets the same treatment.
    long tlen = link->dev->readlink(link, ex->tgt, SYS_OPEN_PATH_MAX);
    if (tlen <= 0 || tlen > SYS_OPEN_PATH_MAX) {
        *errp = (tlen < 0) ? stalk_err_code((int)tlen)
                           : ((tlen == 0) ? T_E_NOENT : T_E_INVAL);
        return -1;
    }
    // A hostile server can put arbitrary bytes in the target string. The
    // resolver is length-delimited, but Dev.walk's namebuf is NUL-terminated
    // -- an embedded NUL would silently truncate a component into a DIFFERENT
    // name. Fail closed (the same class as the handlers' NUL-in-path reject).
    for (long b = 0; b < tlen; b++)
        if (ex->tgt[b] == '\0') { *errp = T_E_INVAL; return -1; }

    bool  tgt_abs = (ex->tgt[0] == '/');
    if (link->dev->remote && link->dev->remote(link))
        return stalk_expand_served(p, ex, link, path, pathlen, s, i, (u64)tlen,
                                   tgt_abs, basep, trail, depth, an,
                                   held, pheno, nm, errp);

    bool  tgt_dd  = path_has_dotdot(ex->tgt, (u64)tlen);
    char *nb      = ex->buf[ex->cur ^ 1];
    u64   rem     = pathlen - i;         // unconsumed tail, incl. leading '/'

    if (tgt_abs) {
        // Absolute: re-anchor at the caller's own Territory root + restart.
        // No territory (a synthetic test Proc) -> no root to anchor at ->
        // fail closed.
        if (!p || !p->territory) { *errp = T_E_IO; return -1; }
        if (!ex->owned_base) {
            // The RW-4 SA-F1 accessor: read + ref atomic under ns_lock, so a
            // concurrent pivot_root cannot free the root mid-expansion. Held
            // for the rest of the resolution (later absolute targets reuse
            // it), released at stalk_expand_free.
            ex->owned_base = territory_root_ref(p->territory);
            if (!ex->owned_base) { *errp = T_E_NOENT; return -1; }
        }
        *basep = ex->owned_base;
        if (nm) nm->base = 0;          // the Territory root names itself ""
        ex->consumed_len = 0;
        if ((u64)tlen + rem > SYS_OPEN_PATH_MAX) { *errp = T_E_INVAL; return -1; }
        sx_copy(nb, ex->tgt, (u64)tlen);
        sx_copy(nb + tlen, path + i, rem);
        ex->cur   ^= 1;
        ex->buflen = (u64)tlen + rem;
        return 1;
    }

    if (tgt_dd) {
        // Relative with '..': rebuild the FULL path -- the consumed record +
        // the current buffer's consumed prefix + target + remaining -- and
        // restart. path[0..s) ends at a component boundary (path[s-1] is '/'
        // or s == 0), so the chunks self-separate.
        u64 need = ex->consumed_len + s + (u64)tlen + rem;
        if (need > SYS_OPEN_PATH_MAX) { *errp = T_E_INVAL; return -1; }
        sx_copy(nb, ex->consumed, ex->consumed_len);
        sx_copy(nb + ex->consumed_len, path, s);
        sx_copy(nb + ex->consumed_len + s, ex->tgt, (u64)tlen);
        sx_copy(nb + ex->consumed_len + s + (u64)tlen, path + i, rem);
        ex->consumed_len = 0;
        ex->cur   ^= 1;
        ex->buflen = need;
        return 1;
    }

    // Relative, '..'-free: record the consumed prefix, splice in place.
    if (ex->consumed_len + s > SYS_OPEN_PATH_MAX) { *errp = T_E_INVAL; return -1; }
    sx_copy(ex->consumed + ex->consumed_len, path, s);
    ex->consumed_len += s;
    if ((u64)tlen + rem > SYS_OPEN_PATH_MAX) { *errp = T_E_INVAL; return -1; }
    sx_copy(nb, ex->tgt, (u64)tlen);
    sx_copy(nb + tlen, path + i, rem);
    ex->cur   ^= 1;
    ex->buflen = (u64)tlen + rem;
    return 0;
}

// The path as it stands, with what was spliced into it, once more from the base: a restart
// that takes nothing in the link's place. The pieces separate themselves, as in the rebuild
// of a relative target with a '..'.
static int stalk_expand_again(struct stalk_expand *ex, const char *path, u64 pathlen,
                              int *errp) {
    u64 lb = ex->consumed_len;
    if (lb + pathlen > SYS_OPEN_PATH_MAX) { *errp = T_E_INVAL; return -1; }
    char *nb = ex->buf[ex->cur ^ 1];
    sx_copy(nb, ex->consumed, lb);
    sx_copy(nb + lb, path, pathlen);
    ex->consumed_len = 0;
    ex->cur         ^= 1;
    ex->buflen       = lb + pathlen;
    return 1;
}

// stalk_expand_served -- re-anchor a SERVED link's resolution at its anchor and
// restart (DISTRO 4.6). The anchor is the root of the innermost mount crossed
// on the way to the link: `held`, the member's, when the link was found through
// the union at the tip; else the highest trail entry `an` marks. Of a union child
// there, whose member root never stands on the trail, it is the member that holds
// that child, found the way a remove finds it (stalk_union_member_holding): that
// very child, for a peer Thread may have changed the members since, and another
// member's directory of the name is another file's tree. Without it the path is
// asked again from the base, a follow that counts like any other. With no crossing
// on the trail the anchor is the base itself (a dirfd inside the served tree). The
// rebuilt path is the components walked below the anchor (none for an absolute
// target), then the target, then the rest, and it resolves FROM the anchor -- so no
// `..` rises above it, the target's or the caller's. Every served link takes this
// arm, a '..'-free relative target too, so that every later restart (a local link's
// '..' rebuild included) begins at the anchor and never falls back to an earlier base.
//
// Fail-closed: no anchor, an anchor that is not remote, or one that is not on
// the link's own session refuses the link with T_E_ACCES.
static int stalk_expand_served(struct Proc *p, struct stalk_expand *ex,
                               struct Spoor *link,
                               const char *path, u64 pathlen, u64 s, u64 i,
                               u64 tlen, bool tgt_abs, struct Spoor **basep,
                               struct Spoor *const *trail, int depth,
                               const struct stalk_anchors *an,
                               struct Spoor *held, bool pheno,
                               struct stalk_name *nm, int *errp) {
    u64  lb     = ex->consumed_len;
    u64  from   = lb + s;              // stream offset of the below-anchor text
    bool apheno = false;
    int  uerr   = 0;
    struct Spoor *anchor = NULL;

    int d = -1;                        // the innermost marked trail entry
    u32 aname = nm ? nm->base : 0;     // the anchor's name; a crossing's below
    if (!held)
        for (int k = depth - 1; k >= 0; k--)
            if (an->mask & (1ull << k)) { d = k; break; }

    if (held) {
        anchor = held;
        spoor_ref(anchor);
        apheno = pheno;
        if (nm && depth > 0) aname = nm->end[depth - 1];   // the union point's
    } else if (d >= 0 && (an->umask & (1ull << d))) {
        // Entry d is a union child. Its union point is the entry below it, or at
        // index 0 the base's.
        struct Spoor *point = (d > 0) ? trail[d - 1] : an->base_point;
        // The child's name, read from the logical stream: the consumed record,
        // then the current buffer. A component never straddles the two.
        u64 at = an->loff[d];
        const char *seg;
        u64 seglen;
        if (at < lb) { seg = ex->consumed + at; seglen = lb - at; }
        else         { seg = path + (at - lb);  seglen = pathlen - (at - lb); }
        char *name = ex->buf[ex->cur ^ 1];     // idle until the rebuild below
        u64   n = 0;
        while (n < seglen && seg[n] != '/') {
            if (n >= SYS_WALK_OPEN_NAME_MAX) { *errp = T_E_INVAL; return -1; }
            name[n] = seg[n];
            n++;
        }
        name[n] = '\0';
        if (point && n > 0) {
            anchor = stalk_union_member_holding(p, point, name, trail[d], &uerr);
            if (uerr == STALK_GONE) return stalk_expand_again(ex, path, pathlen, errp);
        }
        from   = at;
        apheno = ((an->pmask >> d) & 1) != 0;
        if (nm && d > 0) aname = nm->end[d - 1];     // the union point's
    } else if (d >= 0) {
        anchor = trail[d];
        spoor_ref(anchor);
        if (nm) aname = nm->end[d];    // the crossing stands at its mount point
        from   = an->loff[d];
        apheno = ((an->pmask >> d) & 1) != 0;
    } else {
        // A union handle anchors at its walkable form, never with its union: a
        // restart from the handle would search the union's other members.
        struct Spoor *b = *basep;
        if (b->union_snap) {
            int aw = T_E_IO;
            anchor = clone_walk_zero(stalk_union_handle_walkable(b), &aw);
            if (!anchor) uerr = aw;       // a mint failure, as at a crossing
        } else {
            anchor = b;
            spoor_ref(anchor);
        }
        from   = 0;
        apheno = (b == ex->owned_anchor) && ex->anchor_pheno;
    }

    if (!anchor) { *errp = uerr > 0 ? uerr : T_E_ACCES; return -1; }
    if (!anchor->dev || !anchor->dev->remote || !anchor->dev->remote(anchor) ||
        anchor->dc != link->dc || anchor->devno != link->devno ||
        from > lb + s) {
        spoor_clunk(anchor);
        *errp = T_E_ACCES;
        return -1;
    }

    u64 blen = tgt_abs ? 0 : (lb + s) - from;
    u64 rem  = pathlen - i;            // unconsumed tail, incl. leading '/'
    if (blen + tlen + rem > SYS_OPEN_PATH_MAX) {
        spoor_clunk(anchor);
        *errp = T_E_INVAL;
        return -1;
    }
    // The link's tree is the anchor and not what is mounted on it: a path that ends there
    // names that directory, for a remove or a create as for an open. One that is a point is a
    // union's own directory, reached as the member that holds the link; the base, which was
    // no point when the walk began, may be a Spoor that others hold.
    if (anchor != *basep && p && p->territory &&
        mount_is_point_id(p->territory, anchor->dc, anchor->devno, anchor->qid.path))
        anchor->flag |= CITSELF;
    char *nb = ex->buf[ex->cur ^ 1];
    if (blen) {
        if (from < lb) {
            u64 c1 = lb - from;
            sx_copy(nb, ex->consumed + from, c1);
            sx_copy(nb + c1, path, s);
        } else {
            sx_copy(nb, path + (from - lb), blen);
        }
    }
    sx_copy(nb + blen, ex->tgt, tlen);
    sx_copy(nb + blen + tlen, path + i, rem);

    // The new anchor is referenced before the old one is let go: they may be
    // the same Spoor (a second served link with no crossing since the first).
    struct Spoor *old = ex->owned_anchor;
    ex->owned_anchor  = anchor;
    ex->anchor_pheno  = apheno;
    *basep            = anchor;
    if (nm) nm->base  = aname;
    if (old) spoor_clunk(old);
    ex->consumed_len  = 0;
    ex->cur          ^= 1;
    ex->buflen        = blen + tlen + rem;
    return 1;
}

// stalk() -- the errp==NULL convenience wrapper (the common, errno-agnostic
// API the bulk of callers + the test suite use). The errno-rollout consumers
// (SYS_OPEN) call stalk_err() directly.
struct Spoor *stalk(struct Proc *p, struct Spoor *start,
                    const char *path, u64 pathlen, int amode, u32 omode) {
    return stalk_err(p, start, path, pathlen, amode, omode, NULL);
}

// stalk_union_child (UM) -- resolve component `namebuf` in the UNION at
// `union_base` (a pre-cross mount point with >= 2 members): snapshot every
// member ATOMICALLY (UM-8 F4 -- one ns_lock hold, so a concurrent unmount
// cannot shift the set mid-walk and cross a DIFFERENT member than it
// inspected), cross each to its leaf (mount-over-mount followed, stalk_cross_src
// on the held source), then per-member X-search + directory-type + walk; return
// the FIRST member's resolved child (ref-held, its qid set), or NULL when no
// member has a searchable entry for the name. Plan 9 union skip semantics: a
// member that FAILS TO CROSS (UM-8 F8: a dead session),
// is not a directory, denies X-search, or lacks the component is SKIPPED (not
// an error) -- unlike a lone directory, where an X denial is EACCES; only
// exhausting all members is a miss (the caller reports ENOENT). *errp is set when
// the caller had no fid or memory to ask a member (stalk_shortage: no skip, the next
// member's entry would be a file the path does not name), and when no member held the
// name and one could not say, since "absent" is then not known (union_walk_failure).
// An ordinary all-miss leaves *errp 0. The phenotype of the WINNING member (only) is OR'd into
// *crossed_pheno -- a losing member's Linux mount must not stamp a resolution
// that landed elsewhere. *errp STALK_GONE: fewer than `least` members are there by now, which
// is no answer about the name; the caller asks again what it stands on. Of a link found here
// *held is the root of the member that holds it, the caller's to clunk, else NULL.
static int union_walk_failure(int first, int why) {
    return first ? first : (why == T_E_NOENT ? 0 : why);
}

static struct Spoor *stalk_union_child(struct Proc *p, struct Spoor *union_base,
                                       const char *namebuf, int least, struct Spoor **held,
                                       bool *crossed_pheno, int *errp) {
    *held = NULL;
    *errp = 0;
    int failed = 0;
    struct union_members um;
    int err = union_members_take(p, union_base, &um);
    if (err) { *errp = err; return NULL; }
    if (um.n < least) {
        union_members_release(&um);
        *errp = STALK_GONE;
        return NULL;
    }
    struct Spoor *hit = NULL;
    for (int k = 0; k < um.n && !hit; k++) {
        if (stalk_call_ended()) { *errp = T_E_INTR; break; }
        // Per-member phenotype: accumulate locally, propagate only on a WIN. The
        // entry's own mark first: stalk_cross_src tells of the links behind it.
        bool member_pheno = (um.flags[k] & MPHENO_LINUX) != 0;
        // Cross the EXACT snapshot source (never a re-derived index -- F4).
        int lw = T_E_IO;
        // Lent: the member's root is walked from and let go.
        struct Spoor *leaf = stalk_cross_src(p, um.src[k], um.flags[k], true, &member_pheno, &lw);
        // UM-8 F8: a member that fails to cross (a dead 9P session) is
        // SKIPPED -- matching the readdir merge and Plan 9's union
        // skip-on-error -- NOT a hard failure of the whole walk, which hid a
        // name held by a LATER member behind an earlier member's fault. With no
        // other member holding the name, though, "absent" is not known: the tree's
        // other cross failure says the same (stalk_union_create_member).
        if (!leaf) {
            if (stalk_shortage(lw)) { *errp = lw; break; }
            failed = union_walk_failure(failed, lw);
            continue;
        }
        // #66/I-33: the crossed member leaf takes the MOUNT-POINT's namespace
        // name (union_base's, e.g. "/bin"), NOT the member source's internal
        // name -- so the child nc, cloned from leaf, inherits it and the
        // caller's spoor_path_extend yields "/bin/<component>". stalk_cross_from
        // did this transplant inline; stalk_cross_src leaves it to the caller.
        spoor_path_transplant(leaf, union_base);
        // Skip a non-directory member (a union is over directories).
        if (!(leaf->qid.type & QTDIR)) { spoor_clunk(leaf); continue; }
        // Per-member X-search: a member that denies search is SKIPPED (Plan 9
        // union semantics), not an EACCES failure.
        if (leaf->dev && leaf->dev->perm_enforced) {
            struct t_stat st;
            int sr = spoor_stat_native(leaf, &st);
            int se = sr != 0 ? stalk_err_code(sr) : 0;
            if (stalk_shortage(se)) { spoor_clunk(leaf); *errp = se; break; }
            if (se != 0) failed = union_walk_failure(failed, se);
            if (se != 0 || perm_check(p, &st, PERM_X) != 0) {
                spoor_clunk(leaf); continue;
            }
        }
        if (!leaf->dev || !leaf->dev->walk) { spoor_clunk(leaf); continue; }
        // Walk the component in this member. Cleanup mirrors the non-union arm's
        // three miss cases exactly (NULL -> shares aux; reuse-violation ->
        // shares aux; nqid!=1 -> reused, clunk-safe).
        struct Spoor *nc = spoor_clone(leaf);
        if (!nc) { spoor_clunk(leaf); *errp = T_E_NOMEM; break; }   // OOM: hard fail
        const char *names[1] = { namebuf };
        int why = 0;
        struct Walkqid *w = dev_walk(leaf, nc, names, 1, &why);
        if (!w) {
            nc->aux = NULL; spoor_unref(nc); spoor_clunk(leaf);
            if (stalk_shortage(why)) { *errp = why; break; }
            failed = union_walk_failure(failed, why);
            continue;
        }
        if (w->spoor != nc) {
            walkqid_free(w); nc->aux = NULL; spoor_unref(nc); spoor_clunk(leaf); continue;
        }
        if (w->nqid != 1) {
            walkqid_free(w); spoor_clunk(nc); spoor_clunk(leaf); continue;
        }
        walkqid_free(w);
        if (nc->qid.type & QTSYMLINK) *held = leaf;    // a served link's anchor
        else                          spoor_clunk(leaf);
        if (member_pheno && crossed_pheno) *crossed_pheno = true;  // winner only
        hit = nc;                      // HIT: first member with the component
    }
    union_members_release(&um);
    if (!hit && !*errp) *errp = stalk_call_ended() ? T_E_INTR : failed;
    return hit;                        // NULL: all members exhausted -> ENOENT
}


// stalk_union_member_holding (UM, UM-7 F3) -- the member of the union at
// `point` (a pre-cross mount point with >= 2 members) whose directory HOLDS
// the entry `leafname` (NUL-terminated): the FIRST member (declared order)
// whose Dev.walk resolves it -- the SAME first-hit selection as stalk_union_
// child, but it returns the crossed MEMBER ROOT (the directory a remove of
// `leafname` must act on) rather than the child. Plan 9 union skip: a member
// that fails to cross / is not a directory / denies X-search / lacks the name
// is SKIPPED (not an error). Returns the ref-held member, with a fid of its own
// unless `want` is given (mount-point name
// transplanted -- #66/I-33) or NULL when no member holds the name (the caller
// answers -T_E_NOENT). With `want`, what a walk found under the name before, only that is
// taken: another entry there, or none, is *errp STALK_GONE. *errp is also set at a shortage
// of the caller's (stalk_shortage), when no member held the name and one could not say
// (union_walk_failure), and to T_E_INTR when a caught note or a death ended the search
// (stalk_call_ended).
struct Spoor *stalk_union_member_holding(struct Proc *p, struct Spoor *point,
                                         const char *leafname, const struct Spoor *want,
                                         int *errp) {
    *errp = 0;
    int failed = 0;
    if (!p || !p->territory || !point || !leafname) return NULL;
    struct union_members um;
    int err = union_members_take(p, point, &um);
    if (err) { *errp = err; return NULL; }
    if (um.n == 0) *errp = STALK_GONE;
    struct Spoor *hit = NULL;
    for (int k = 0; k < um.n && !hit; k++) {
        if (stalk_call_ended()) { *errp = T_E_INTR; break; }
        // Cross the EXACT snapshot source (never a re-derived index -- F4).
        int mw = T_E_IO;
        // Lent, as the walk does it (stalk_union_child): a member that gives no fid to stand on
        // but answers for a name would hold it for the walk and not here.
        struct Spoor *mroot = stalk_cross_src(p, um.src[k], um.flags[k], true, NULL, &mw);
        if (!mroot) {                                      // F8: cross-fail -> skip
            if (stalk_shortage(mw)) { *errp = mw; break; }
            failed = union_walk_failure(failed, mw);
            continue;
        }
        // #66/I-33: the crossed member takes the MOUNT-POINT's namespace name.
        spoor_path_transplant(mroot, point);
        if (!(mroot->qid.type & QTDIR)) { spoor_clunk(mroot); continue; }
        // Per-member X-search skip (Plan 9 union), not EACCES; the remove's own
        // W|X gate (spoor_unlink_in_dir / spoor_rename_in_dirs) is the mutation
        // authority.
        if (mroot->dev && mroot->dev->perm_enforced) {
            struct t_stat st;
            int sr = spoor_stat_native(mroot, &st);
            int se = sr != 0 ? stalk_err_code(sr) : 0;
            if (stalk_shortage(se)) { spoor_clunk(mroot); *errp = se; break; }
            if (se != 0) failed = union_walk_failure(failed, se);
            if (se != 0 || perm_check(p, &st, PERM_X) != 0) { spoor_clunk(mroot); continue; }
        }
        if (!mroot->dev || !mroot->dev->walk) { spoor_clunk(mroot); continue; }
        // Existence probe: walk `leafname` in this member. Cleanup mirrors the
        // non-union arm's three miss cases exactly (NULL -> shares aux;
        // reuse-violation -> shares aux; nqid!=1 -> reused, clunk-safe).
        struct Spoor *nc = spoor_clone(mroot);
        if (!nc) { spoor_clunk(mroot); *errp = T_E_NOMEM; break; }   // OOM: hard fail
        const char *names[1] = { leafname };
        int why = 0;
        struct Walkqid *w = dev_walk(mroot, nc, names, 1, &why);
        if (!w) {
            nc->aux = NULL; spoor_unref(nc); spoor_clunk(mroot);
            if (stalk_shortage(why)) { *errp = why; break; }
            failed = union_walk_failure(failed, why);
            continue;
        }
        if (w->spoor != nc) {
            walkqid_free(w); nc->aux = NULL; spoor_unref(nc); spoor_clunk(mroot); continue;
        }
        if (w->nqid != 1) {
            walkqid_free(w); spoor_clunk(nc); spoor_clunk(mroot); continue;
        }
        walkqid_free(w);
        bool other = want && (nc->dc != want->dc || nc->devno != want->devno ||
                              nc->qid.path != want->qid.path);
        spoor_clunk(nc);            // the child was only an existence probe
        if (other) { spoor_clunk(mroot); break; }
        hit = mroot;               // HIT: first member that holds `leafname`
    }
    union_members_release(&um);
    // What a change is made in leaves the resolver; a link's anchor stays in it.
    if (hit && !want) {
        hit = stalk_own(hit, errp);
        if (!hit && stalk_call_ended()) *errp = T_E_INTR;
        return hit;
    }
    if (!hit && !*errp) *errp = stalk_call_ended() ? T_E_INTR : failed;
    if (!hit && !*errp && want) *errp = STALK_GONE;
    return hit;                    // NULL: no member holds the leaf -> ENOENT
}

// stalk_core -- the resolver body. stat_out/stat_done are the STALK_STAT
// walk-query sink (stalk_stat only): when the final run resolves through
// Dev.walk_attrs and the leaf is clean, the core fills *stat_out, sets
// *stat_done, unwinds, and returns NULL WITHOUT touching *errp -- no quarry
// Spoor ever exists. Every other caller passes NULL/NULL.
// Not inlined: tools/check-kernel-stack.py says by its name what a walk never closes.
__attribute__((noinline))
static struct Spoor *stalk_resolve(struct Proc *p, struct Spoor *start,
                                   const char *path, u64 pathlen,
                                   int amode, u32 omode, int *errp,
                                   struct t_stat *stat_out, bool *stat_done,
                                   bool *crossed_pheno, bool *union_point_out,
                                   struct stalk_name *nm, bool open_intr) {
    if (!start || !path) { if (errp) *errp = T_E_INVAL; return NULL; }
    // Reject an unknown amode LOUDLY rather than silently degrading to walk-only
    // (stalk-1 audit F1). stalk-2 adds STALK_MOUNT; POUNCE adds STALK_STAT; D-1
    // adds the STALK_NOFOLLOW FLAG (the one admitted flag bit); any future
    // amode/flag must be added here AND given its dispatch arms below -- a
    // missed arm must fail-closed, not skip an open / a cross / a follow.
    bool nofollow_req = (amode & STALK_NOFOLLOW) != 0;
    if ((amode & ~(STALK_AMODE_MASK | STALK_NOFOLLOW)) != 0)
        { if (errp) *errp = T_E_INVAL; return NULL; }
    amode &= STALK_AMODE_MASK;
    if (amode != STALK_WALK && amode != STALK_OPEN && amode != STALK_MOUNT &&
        amode != STALK_STAT && amode != STALK_CREATE && amode != STALK_REMOVE)
        { if (errp) *errp = T_E_INVAL; return NULL; }
    // The quarry may stand on a mount source's own fid only where it is asked for its
    // metadata and dropped. A caller that gives no sink keeps the Spoor it gets.
    bool lend_quarry = amode == STALK_STAT && stat_done != NULL;
    // D-1: the mount POINT is never followed (STALK_MOUNT's no-cross-final
    // precedent extends to no-follow-final -- SYS_MOUNT names the link's own
    // identity; DISTRO.md section 4.3).
    if (amode == STALK_MOUNT) nofollow_req = true;

    struct Spoor *trail[STALK_MAX_DEPTH];
    int           depth  = 0;
    struct stalk_run *run = NULL;   // the batched walk's, once one is made
    struct Spoor *quarry = NULL;
    u32           snap_pages = 0;   // the quarry's snapshot, counted on p's calls until this ends
    // DISTRO 4.6: which trail entries a mount crossing produced, for a served
    // link's anchor. Cleared at `restart`, with the trail.
    struct stalk_anchors an;
    // Errno-rollout: the cause of a NULL return, written to *errp at `fail`.
    // Set precisely before each `goto fail` (T_E_NOENT walk-miss, T_E_ACCES
    // perm denial, T_E_INVAL structural, T_E_NOMEM where a Spoor could not be
    // made, propagated for a stat/open failure); T_E_IO is the default for the rest.
    int           err    = T_E_IO;

    // D-1: the resolution BASE. `start` (borrowed) until an absolute symlink
    // target re-anchors at the caller's own Territory root (then the expand
    // state's ref-held owned_base). Everything that used to read `start` as
    // the depth-0 position reads `base`.
    struct Spoor        *base = start;
    struct stalk_expand *ex   = NULL;
    bool                 pheno_seed = false;    // the phenotype this pass began with

    // UM (union mounts): when the directory being searched is a union mount
    // point (>= 2 grafted members), `union_base` holds a ref to the pre-cross
    // mount-point Spoor so the per-component walk can iterate its members in
    // declared order (stalk_union_child). Set at the descent cross when a
    // second member is detected; POUNCE is disabled for that component; the
    // per_component union branch consumes (clunks) it. NULL for the common
    // single-source path. Clunked at `fail` if a goto slips past the consume.
    struct Spoor        *union_base = NULL;
    // Where a depth-0 component is walked FROM when no union answers for it: `base`,
    // except off a union handle (stalk_union_handle_walkable). Set at the base cross,
    // every pass, since a restart may have re-anchored `base`.
    struct Spoor        *wbase = start;
    // Trail entries '..' may not pop: 1 when the base was crossed (trail[0] is then its
    // mounted root -- the bottom of the resolution, not a component walked below it),
    // else 0. Set at the base cross, every pass.
    int                  floor_depth = 0;
    // The zero-component quarry was cloned from a union handle's POINT (set
    // where the quarry is determined; read after the final cross, which finds
    // nothing there only when a peer Thread has just emptied it).
    bool                 zero_from_point = false;
    bool                 mount_names_base = false;
    // The trail's tip is the root a split already crossed to, and the next step takes it
    // as it is: a step crosses once, and a root that is a point itself (a union with a
    // covered member) is not searched as one.
    bool                 tip_crossed = false;
    // The trail's tip is a link that is not followed because something was mounted on it when
    // it was walked. False again after the next look at the tip.
    bool                 link_left = false;
    int                  turns = 0;       // stalk_look_again, over all restarts

    // POUNCE state (docs/POUNCE-DESIGN.md §5). `carried` holds the current
    // trail tip's attrs when they arrived fused with the walk that produced it
    // (the previous run's leaf record) -- the next run's base X-check and the
    // final-hop R/W check consume it instead of a fresh stat_native RPC.
    // Invalidated whenever the tip stops being the Spoor the record describes:
    // a cross (mounted root != mount point), a '..' pop, an old-path hop
    // (plain walk fetches no attrs). `logical_depth` counts REAL components
    // consumed -- runs compress the trail array, so `depth` alone would let a
    // pounced path exceed the STALK_MAX_DEPTH surface the per-component loop
    // enforces; monotone because pounce_ok excludes '..' (the only pop).
    // Declared WITHOUT initializers: the D-1 restart re-enters at the label
    // below and every path-derived field recomputes there.
    bool          pounce_ok;
    struct t_stat carried;
    bool          carried_valid;
    int           logical_depth;
    bool          trailing_slash;
    bool          nofollow_final;
    bool          pounce_skip_one;
    u64           pounce_past;    // up to here in `path` one component at a time (0: none)
    u64           i;

    // D-1 restart: a symlink expansion that re-anchors (absolute target) or
    // rebuilds the path (a '..'-bearing target) unwinds the trail and
    // re-enters HERE, with `path`/`pathlen` aliasing the expand state's
    // rebuilt buffer and `base` possibly re-anchored. All path-derived state
    // recomputes from the new buffer; trail/depth were reset by the jumper.
restart:
    stalk_name_settle(nm, 0);
    tip_crossed     = false;
    link_left       = false;
    pounce_ok       = !path_has_dotdot(path, pathlen);
    carried_valid   = false;
    logical_depth   = 0;
    an.mask = an.umask = an.pmask = 0;
    // D-1: the pounce resumes ONE component per-component after a symlink
    // split (the split's resumed component must not re-gather -- it would
    // re-walk the same run and split again, forever). Set only by the two
    // split-for-expansion sites; cleared the moment a component reaches the
    // per-component arm.
    pounce_skip_one = false;
    pounce_past     = 0;
    // #82: does this path end in a separator, asserting a directory? Computed
    // from the RAW current buffer -- the tokenizer below drops the trailing
    // run, so by the time resolution finishes nothing remembers it was there.
    trailing_slash  = path_has_trailing_slash(path, pathlen);
    // D-1: a trailing slash FORCES following even for a no-follow caller
    // (POSIX 4.13 -- "link/" names the directory the link resolves to;
    // measured Linux behavior, O_NOFOLLOW included).
    nofollow_final  = nofollow_req && !trailing_slash;
    i               = 0;

    // VIVARIUM section 13: the phenotype is a property of the FINAL resolved
    // binary's location, not of any abandoned prefix. A symlink re-anchor (an
    // absolute target, or a '..'-rebuild) jumps here having unwound the trail;
    // the crossing accumulated by the DISCARDED prefix must be discarded with
    // it, so the restarted resolution re-derives the crossing from scratch (the
    // base-cross below + the per-component walk). Without this, an absolute
    // symlink INSIDE a pheno-mount (`/viv/bin/helper -> /bin/ut`) would run the
    // NATIVE target under the Linux phenotype -- I-43-safe (over-declaration
    // degrades to malfunction, never escalation) but a violation of the stated
    // contract "the SAME file reached by another path is native" (territory.h).
    //
    // Design D (VIVARIUM 13.10.5): the reset is a SEED, not a false. The
    // resolving Territory's own declaration (territory_root_pheno -- the
    // container's, since chroot swaps root_spoor and no crossing can ever fire
    // from inside) is the floor every pass starts from; walk crossings
    // accumulate on top. Seeded HERE, at the shared restart: label, so one line
    // covers the first pass AND every re-anchor -- and it must stay here: a
    // seed hoisted above the label (first pass only) would let an absolute
    // symlink inside a container drop the declaration and revert its target to
    // native. Both outcomes are preserved: in the user namespace (seed false)
    // the /viv/bin/helper -> /bin/ut case above still lands native; in a
    // container (seed true) it stays Linux.
    //
    // A served re-anchor (DISTRO 4.6) is not a departure: the resolution stays
    // beneath the anchor, so the mounts crossed to REACH the anchor still
    // stand above the final location. Their phenotype carries in the seed for
    // as long as the anchor is the base.
    if (crossed_pheno)
        *crossed_pheno = pheno_seed = territory_root_pheno(p ? p->territory : NULL) ||
                                      (ex && base == ex->owned_anchor && ex->anchor_pheno);

    // Where a depth-0 component is walked FROM: a union handle in its UNOPENED
    // form, since a Dev may refuse to walk the opened one (9P forbids a Twalk from
    // an opened fid). == base for everything but a full-snap union handle.
    wbase = stalk_union_handle_walkable(base);

    // Cross the BASE: `base` itself may be a mount point. Then trail[0] is its
    // mounted root, which the first component searches, X-checked like any parent.
    // Else it stays `base` (borrowed, or the ref-held re-anchor root) and depth stays
    // 0. So it does where a step from it goes through a union (an.base_point), its
    // own or the one that it is a handle on: as on a descent, the point is not crossed,
    // each member is, and nothing has to be stood on for a step.
    //
    // A served link's anchor (stalk_expand_served) is a root that a crossing already
    // led to, and it is taken as it is. It can be a point all the same: a union's own
    // directory, as the member that holds the link. Crossing it again would look for
    // the link's target in the other members, which are not the link's tree.
    an.base_point = NULL;
    if (!(ex && base == ex->owned_anchor)) {
        int cw = T_E_IO;
        int cd = stalk_stand_at_base(p, base, stalk_lbase(ex), trail, &an, nm, crossed_pheno, &cw);
        if (cd < 0)                                  { err = cw; goto fail; }
        depth = cd;
    }
    floor_depth = depth;

    while (i < pathlen) {
        // Skip the separator run (collapses a leading '/' and any '//').
        while (i < pathlen && path[i] == '/') i++;
        if (i >= pathlen) break;
        u64 s = i;
        while (i < pathlen && path[i] != '/') i++;
        u64 clen = i - s;   // component is path[s .. i)

        // "." -- a no-op (stay at the current directory), but only if there IS
        // a directory to stay in (#81; see stalk_tip_is_dir).
        if (clen == 1 && path[s] == '.') {
            if (!stalk_tip_is_dir(trail, depth, base))
                                                 { err = T_E_NOTDIR; goto fail; }
            // #84: '.' is a lookup performed IN the tip, so it needs X there.
            // Type first (a non-directory is ENOTDIR, never EACCES).
            int se = stalk_tip_may_search(p, trail, depth, base,
                                          &carried, carried_valid);
            if (se != 0)                         { err = se;         goto fail; }
            continue;
        }

        // ".." -- pop the trail. Contained at `base`: at the bottom this is a
        // no-op, so resolution can never escape above the base (the
        // chroot/pivot boundary -- I-28). The bottom is `floor_depth`, not 0: a
        // base that CROSSED sits on the trail as trail[0], and popping it would
        // leave resolution standing on the uncrossed base -- the directory the
        // mount COVERS -- so "../x" would read under a mount that "x" reads
        // over. The popped Spoor is clunk-safe (a walked child owns its fid; a
        // crossed root gives its loan back, or owns one too).
        //
        // D-1 SOUNDNESS: a pop is 1:1 -- it lands exactly one component up --
        // ONLY when no trail entry compresses a pounced run. That holds here
        // BY CONSTRUCTION: a '..' in the CURRENT buffer implies pounce_ok has
        // been false since this buffer started resolving (the entry
        // recompute at `restart`, or the original-path pre-scan; an in-place
        // symlink splice only ever ADDS a '..'-free target, and its
        // pounce_ok update is sticky-AND). pounce_ok false means every entry
        // pushed from this buffer is per-component (1:1), and a restart
        // unwound whatever compressed entries an earlier buffer pushed. So
        // compressed entries and '..' pops can NEVER coexist -- which is
        // exactly why a '..'-bearing symlink TARGET forces the restart
        // instead of an in-place splice (stalk_expand_link).
        //
        // #81 gates the pop on the tip being a directory. This STRENGTHENS
        // I-28 rather than touching it: the gate can only turn a resolution
        // that used to succeed into a failure, never move a pop further up, so
        // no path that previously stopped at `start` can now pass it. At depth
        // 0 the subject is `start` itself -- an `openat()` on a non-directory
        // fd answers ENOTDIR instead of handing back the file.
        if (clen == 2 && path[s] == '.' && path[s + 1] == '.') {
            if (!stalk_tip_is_dir(trail, depth, base))
                                                 { err = T_E_NOTDIR; goto fail; }
            // #84: the pop is a lookup of ".." performed IN the tip, so it
            // needs X on the directory being popped OUT of -- checked BEFORE
            // the pop, while that directory is still the subject. Containment
            // is untouched: the gate can only turn a success into a failure.
            int se = stalk_tip_may_search(p, trail, depth, base,
                                          &carried, carried_valid);
            if (se != 0)                         { err = se;         goto fail; }
            if (depth > floor_depth) {
                stalk_anchor_clear(&an, depth - 1);
                spoor_clunk(trail[--depth]);
                stalk_name_settle(nm, depth);
                if (crossed_pheno) *crossed_pheno = stalk_pheno_left(&an, pheno_seed);
            }
            carried_valid = false;   // hygiene; unreachable while pounce_ok
            continue;
        }

        // A real component. Bound its length (the Dev.walk vtable takes a
        // NUL-terminated name; an over-long component is rejected, not
        // truncated).
        if (clen > SYS_WALK_OPEN_NAME_MAX) { err = T_E_INVAL; goto fail; }

        // The directory we are about to search. CROSS IT ON DESCENT: if the
        // trail tip is a mount point, replace it in place with the mounted root
        // so we walk INTO the mounted tree and X-check the mounted root (not the
        // shadowed mount point). At depth 0 the walk stands on the base, which the
        // base cross above left as it is: no mount point, or one of a union. One
        // that it crossed is on the trail and never popped (floor_depth).
        struct Spoor *parent;
stand_again:
        if (depth > 0) {
            // UM: detect a UNION (>= 2 members) at this point. For one we do NOT cross
            // here -- we leave the mount POINT as the trail tip (so a later '..'
            // lands on the union point and the recorded parent stays accurate)
            // and let the per_component union branch cross each member via
            // stalk_union_child. union_base refs the mount-point Spoor. The mount
            // point is itself a directory, so the #79 QTDIR check below passes.
            if (!tip_crossed) {
                struct Spoor *crossed = NULL;
                bool several;
                int cw = T_E_IO;
                if (stalk_cross_from(p, trail[depth - 1], &several, /*lend=*/true, &crossed,
                                     crossed_pheno, &cw) < 0) {
                    err = cw;
                    goto fail;
                }
                if (several) {
                    union_base = trail[depth - 1];
                    spoor_ref(union_base);
                }
                if (link_left && !crossed && !several)   goto begin_again;
                link_left = false;
                if (crossed) {
                    // Common single-source path: cross the tip in place to the
                    // mounted root so we walk INTO the mounted tree.
                    spoor_clunk(trail[depth - 1]);
                    trail[depth - 1] = crossed;
                    carried_valid = false;   // the tip changed; the record
                                             // described the mount point, not
                                             // the mounted root
                    stalk_anchor_set(&an, depth - 1, stalk_lbase(ex) + s, false,
                                     crossed_pheno && *crossed_pheno);
                }
            }
            tip_crossed = false;
            parent = trail[depth - 1];
        } else {
            // UM-8c F5: a step from the base goes through the members of its union,
            // like one from a point on the trail, and so does a later one, when `..` led
            // back here. A union DIRFD is member[0] and has the union's point in its
            // union_snap; what is mounted on member[0] itself is asked only once that
            // union is gone.
            //
            // TWO obligations ride this consult (the zero-component `zbase` below is
            // the other one -- keep them in step):
            //  - It reaches a Spoor the walk never WALKED to, so the mount-table shed's
            //    closure must SEED it (territory_shed_unreachable_locked; AUDIT-TRIGGERS
            //    "Mount-table SHED" items 8 + 11). A new consult of this kind is a new
            //    seed there, and no spec can notice one missing from both sides.
            //  - That point is the directory the union was mounted OVER. It is consulted
            //    only while it still hosts a member in THIS Territory; once the members
            //    are gone (unmounted, or shed by a chroot elsewhere) the handle is a
            //    plain handle on member[0] (ARCH 9.6.10), walked from as `wbase`.
            //
            // The table is asked again: a peer Thread can have taken the union apart since,
            // and what is mounted there now must not be walked under.
            if (an.base_point) {
                int cw = T_E_IO;
                int cd = stalk_stand_at_base(p, base, stalk_lbase(ex) + s, trail, &an, nm,
                                             crossed_pheno, &cw);
                if (cd < 0)                          { err = cw; goto fail; }
                depth = floor_depth = cd;
                union_base = an.base_point;
                if (union_base) spoor_ref(union_base);
            }
            parent = depth > 0 ? trail[0] : wbase;
        }

        // #79: the thing we are about to search must BE a directory. Without
        // this, resolution walked a real component out of a file and reported
        // the Dev's miss as T_E_NOENT -- so `/bin/ls/foo` answered "no such
        // file" instead of ENOTDIR, and `os.IsNotExist` (the errno a build
        // tool branches on to decide "safe to create") read TRUE for a path
        // that can never exist. Note this is the resolver computing the answer
        // itself, NOT transporting one: a Dev.walk returns `struct Walkqid *`
        // with no errno channel, so a Dev's own ENOTDIR could not have reached
        // EL0 even if it sent one.
        //
        // BEFORE the X-search check below, deliberately: the x bit on a
        // non-directory is meaningless for traversal, so gating on it first
        // would answer EACCES for a 0644 file and ENOTDIR for a 0755 one --
        // the errno would turn on a bit that has no bearing on the question.
        // This ordering discloses nothing new: reaching the gate already
        // required X on every ancestor, and a plain stat() of `parent` (which
        // needs only that same ancestor X) already reveals its type.
        //
        // qid.type is the signal because it is TOTAL -- every Spoor carries
        // one, with no fetch and no RPC -- and because it is what dev9p.c
        // already says it is for ("the kernel-side QT* superset only
        // distinguishes DIR vs FILE for walk-time directory checks"). QTFILE
        // is 0x00, so a Dev that never sets the field reads as "file", which
        // is correct for the leaf Devs (null/zero/full/random/devnotes/pipe)
        // that have no hierarchy to walk. Every Dev that DOES mint directory
        // Spoors sets QTDIR, and spoor_clone copies qid -- so a mount cross
        // and a 0-element clone-walk both preserve directory-ness.
        if (!(parent->qid.type & QTDIR))  { err = T_E_NOTDIR; goto fail; }

        // =====================================================================
        // POUNCE (docs/POUNCE-DESIGN.md §5) -- batch the maximal run of
        // consecutive real components through ONE Dev.walk_attrs call (one wire
        // RPC on dev9p), then enforce the per-component X-search + mount scan
        // in a LEFT-TO-RIGHT post-scan whose outcome is byte-identical to the
        // per-component loop below (the fail-ordering invariant, §6).
        // Disabled when the path contains '..' (pounce_ok) or the Dev lacks
        // the slot -- those take the per-component loop unchanged.
        // =====================================================================
        if (pounce_ok && !pounce_skip_one && i > pounce_past && !union_base && parent->dev &&
            parent->dev->walk_attrs && logical_depth < STALK_MAX_DEPTH &&
            (run || (run = proc_stage_try(current_thread()->proc, sizeof(*run))))) {
            // -- Gather the run. The already-tokenized component is names[0];
            // keep consuming real components (a '.' / '..' / over-long token
            // ends the run and is LEFT for the outer loop, preserving its
            // existing disposition + ordering). ends[j] = the scan position
            // just past component j -- the split-resume point.
            const char   **names = run->names;
            size_t        *lens  = run->lens;
            u64           *ends  = run->ends;
            struct t_stat *sts   = run->sts;
            int            nrun  = 1;
            names[0] = &path[s]; lens[0] = (size_t)clen; ends[0] = i;
            int budget = STALK_MAX_DEPTH - logical_depth;
            if (budget > DEV_WALK_ATTRS_MAX) budget = DEV_WALK_ATTRS_MAX;
            while (nrun < budget) {
                u64 save = i;
                while (i < pathlen && path[i] == '/') i++;
                if (i >= pathlen) { i = save; break; }
                u64 s2 = i;
                while (i < pathlen && path[i] != '/') i++;
                u64 cl2 = i - s2;
                bool tok_dot    = (cl2 == 1 && path[s2] == '.');
                bool tok_dotdot = (cl2 == 2 && path[s2] == '.' &&
                                   path[s2 + 1] == '.');
                if (tok_dot || tok_dotdot || cl2 > SYS_WALK_OPEN_NAME_MAX) {
                    i = save;   // not part of the run; the outer loop owns it
                    break;
                }
                names[nrun] = &path[s2];
                lens [nrun] = (size_t)cl2;
                ends [nrun] = i;
                nrun++;
            }
            bool final_run;
            {
                u64 peek = i;
                while (peek < pathlen && path[peek] == '/') peek++;
                final_run = (peek >= pathlen);
            }

            // -- Base X-check: one stat_native per run, or the previous run's
            // carried leaf record (both server-fresh samples of THIS
            // resolution; the same unsynchronized-snapshot TOCTOU shape as the
            // per-component loop -- §6).
            if (parent->dev->perm_enforced) {
                struct t_stat pst;
                if (carried_valid) {
                    pst = carried;
                } else {
                    int sr = spoor_stat_native(parent, &pst);
                    if (sr != 0)                         { err = stalk_err_code(sr); goto fail; }
                }
                if (perm_check(p, &pst, PERM_X) != 0)    { err = T_E_ACCES;    goto fail; }
            }

            // ================================================================
            // FID-LIFECYCLE cached-open (docs/FID-LIFECYCLE-DESIGN.md §3.3):
            // the FINAL run of a plain read-only STALK_OPEN (omode == 0
            // exactly -- OTRUNC / write / OEXEC / O_PATH never take it) may be
            // served from a snapshot. The Dev revalidates server-fresh (a
            // forced-wire walk that binds the fid the open keeps unopened; on a
            // B1 LOOSE client [the I-38 per-attach opt-in, docs/chase/B1-VOTE.md]
            // the records may instead be cache-served and nothing binds until
            // the open first needs a fid -- see dev9p_open_cached step 2),
            // snapshots the fully-page-cached content, and returns an OPENED
            // Spoor plus the walk's records in sts. The RESOLVER keeps every
            // permission decision: the same left-to-right X + mount post-scan
            // as the batched walk below, then the final-hop R/W gate --
            // identical fail ordering (§6). ANY mount hit (including the leaf
            // -- this path has no quarry-cross) discards the cached open and
            // falls back to the normal walk, whose split/cross machinery owns
            // the crossing. A NULL return reveals nothing: the observable
            // outcome is the normal path's -- unless the Dev recorded a reason
            // (dev_walk_failed): EINTR ends the open, any other goes name by name.
            // ================================================================
            if (amode == STALK_OPEN && omode == 0 && final_run &&
                parent->dev->open_cached) {
                current_thread()->walk_errno = 0;
                struct Spoor *co = parent->dev->open_cached(
                        parent, (const char *const *)names, lens, nrun, sts);
                if (!co && current_thread()->walk_errno != 0) {
                    // The Dev ended the operation (a write-behind leg's, LARDER-DESIGN
                    // 12.6). As for a fused walk's failure below: the reason may be
                    // about a file past a directory that this caller cannot search, or
                    // one that a mount covers.
                    int cwhy = current_thread()->walk_errno;
                    if (cwhy != T_E_INTR) {
                        i           = ends[0];
                        pounce_past = ends[nrun - 1];
                        goto per_component;
                    }
                    err = cwhy;
                    goto fail;
                }
                if (co) {
                    bool co_mount = false;
                    for (int j = 0; j < nrun; j++) {
                        if (j > 0 && parent->dev->perm_enforced &&
                            perm_check(p, &sts[j - 1], PERM_X) != 0) {
                            spoor_clunk(co);   // waits for nothing
                            err = T_E_ACCES;
                            goto fail;
                        }
                        if (p && p->territory &&
                            mount_is_point_id(p->territory, parent->dc,
                                              parent->devno,
                                              sts[j].qid_path)) {
                            co_mount = true;
                            break;
                        }
                        // D-1: any symlink in the run -- the cached open
                        // resolved through/at a link the resolver must
                        // expand. Discard + fall back to the normal walk
                        // (which owns expansion), exactly like the mount
                        // case. Rarely reachable: a MID-run link makes the
                        // Dev's internal query walk partial (-> NULL), so
                        // this catches the full-walk LEAF-link shape.
                        if (sts[j].qid_type & QTSYMLINK) {
                            co_mount = true;
                            break;
                        }
                    }
                    if (!co_mount) {
                        // (Exit parity: this return + the query return + the
                        // two tail exits all release the D-1 expand state.)
                        // #82: this exit never reaches the quarry gate below,
                        // so re-state it here on the leaf's fused record. That
                        // record IS the quarry: the scan above proved no
                        // component -- the leaf included -- is a mount point,
                        // so no cross is owed and crossed == uncrossed. Before
                        // the R/W check, the same type-before-permission order
                        // the quarry gate uses.
                        if (trailing_slash && !(sts[nrun - 1].qid_type & QTDIR)) {
                            spoor_clunk(co);
                            err = T_E_NOTDIR;
                            goto fail;
                        }
                        if (parent->dev->perm_enforced &&
                            perm_check(p, &sts[nrun - 1],
                                       perm_want_for_omode(omode)) != 0) {
                            spoor_clunk(co);
                            err = T_E_ACCES;
                            goto fail;
                        }
                        stalk_unwind(trail, depth);
                        stalk_expand_free(ex);
                        stalk_run_free(run);
                        return co;
                    }
                    spoor_clunk(co);   // a mount in the run: the normal path
                                       // (split + cross) owns the crossing
                }
            }

            // -- The batched walk. STALK_STAT's FINAL run is the walk-QUERY
            // (nc == NULL -> dev9p sends newfid = P9_NOFID): the leaf's attrs
            // return in the reply and no Spoor/fid ever exists. Every other
            // run binds (the leaf becomes the next trail entry / the quarry).
            bool query = (amode == STALK_STAT) && final_run &&
                         (stat_out != NULL) && (stat_done != NULL);
            struct Spoor *nc = NULL;
            if (!query) {
                if (depth >= STALK_MAX_DEPTH)            { err = T_E_INVAL; goto fail; }
                nc = spoor_clone(parent);
                if (!nc)                                 { err = T_E_NOMEM; goto fail; }
            }
            int why = 0;
            struct Walkqid *w = dev_walk_attrs(parent, nc, names, lens, nrun, sts, &why);
            if (w == DEV_WALK_ATTRS_UNSUPPORTED) {
                // This SESSION's server does not implement the fused op
                // (dev9p latches the first ENOSYS; the sentinel then returns
                // RPC-free), or this run failed at a name it cannot name.
                // Not a walk failure -- nothing about the path was learned.
                // Release the untouched clone, rewind the gather to just past
                // the first component, and resolve per-component to the run's
                // end: the outer loop re-tokenizes the rest, each iteration
                // consuming at least one name.
                if (nc) { nc->aux = NULL; spoor_unref(nc); }
                i           = ends[0];
                pounce_past = ends[nrun - 1];
                goto per_component;
            }
            if (!w) {
                // Failed with nothing bound, nc untouched (contract). A miss is at
                // the first component; dev9p answers a longer run's other failures
                // with the sentinel above, and another Dev's errnos may be at any
                // component. Only the base was X-checked, so with more than one name
                // a reason could answer past a directory this caller cannot search,
                // and tell it that a name exists; with one, it could be about a file
                // that a mount covers, or that this walk does not open. Take the run one component at a
                // time, whose X-checks come first, and all of it: a fused walk of
                // what is left would ask for the same failure again, and a Dev may
                // have waited for it. A caught note's EINTR names no
                // component, and a step would walk again with the note claimed.
                if (nc) { nc->aux = NULL; spoor_unref(nc); }
                if (why && why != T_E_NOENT && why != T_E_INTR) {
                    i           = ends[0];
                    pounce_past = ends[nrun - 1];
                    goto per_component;
                }
                err = why ? why : T_E_NOENT;
                goto fail;
            }
            int  k     = w->nqid;
            bool full  = (k == nrun);
            bool bound = (nc != NULL && full && w->spoor == nc);
            // Valid shapes (the sharpened contract): a full BIND walk MUST
            // have transitioned nc (w->spoor == nc); everything else --
            // partial, or the query form -- MUST carry w->spoor == NULL. A
            // full bind walk with spoor == NULL is a VIOLATION (pushing the
            // untransitioned nc would later clunk the parent's shared fid).
            bool shape_ok = (nc && full) ? bound : (w->spoor == NULL);
            if (k < 0 || k > nrun || !shape_ok) {
                // Contract violation (defense-in-depth; dev9p + devramfs honor
                // the sharpened reuse-nc rule).
                bool was_bound = (nc && w->spoor == nc);
                walkqid_free(w);
                if (nc) {
                    if (was_bound) spoor_clunk(nc);
                    else { nc->aux = NULL; spoor_unref(nc); }
                }
                goto fail;
            }

            // -- Fail-ordering post-scan, LEFT-TO-RIGHT (§6). Component j's
            // parent X-gate: the base was checked pre-batch; thereafter
            // component j-1's own fused record (sts[j-1]) vouches for j. An
            // X-denial MASKS everything deeper -- including a partial walk's
            // miss -- so a caller cannot probe existence under a forbidden
            // directory (T_E_ACCES, never T_E_NOENT). Interleaved with the
            // mount scan in the SAME order as the per-component loop (a
            // component's mount test precedes its own X-check; its X-check
            // precedes the next component's consumption).
            int split_at = -1;
            int link_at  = -1;
            for (int j = 0; j < k; j++) {
                if (j > 0 && parent->dev->perm_enforced &&
                    perm_check(p, &sts[j - 1], PERM_X) != 0) {
                    walkqid_free(w);
                    if (bound) spoor_clunk(nc);
                    else if (nc) { nc->aux = NULL; spoor_unref(nc); }
                    err = T_E_ACCES;
                    goto fail;
                }
                // Mount membership of walked component j (identity = the run
                // parent's (dc, devno) + the reply qid; batch intermediates
                // are never materialized as Spoors). A hit means the batch
                // walked PAST a mount point server-side, so everything past j
                // -- including a partial walk's miss verdict -- is the
                // UNDERLYING tree's answer: split the run at j. EXCEPT the
                // leaf of a full BIND walk, where nc IS the mount point and
                // the existing machinery (cross-on-descent when it becomes a
                // parent; the quarry cross; STALK_MOUNT's no-cross) already
                // handles it exactly as today.
                if (p && p->territory &&
                    mount_is_point_id(p->territory, parent->dc, parent->devno,
                                      w->qid[j].path)) {
                    if (!(bound && j == nrun - 1)) { split_at = j; break; }
                }
                // D-1: a symlink among the walked components (mount tested
                // FIRST for the same j -- a mount over the link's identity
                // shadows it, matching the per-component arm's order). A
                // FOLLOWED link splits the run at its PARENT and resumes at
                // the link component per-component (pounce_skip_one) -- the
                // per-component arm owns expansion, ONE site. A no-followed
                // FINAL leaf does NOT split: the bound leaf / query record
                // IS the quarry (the lstat / O_NOFOLLOW shape), handled by
                // the normal exits below. This test also covers a PARTIAL
                // walk whose deepest step is a link (the server stops AT a
                // link -- Stratum walks by dirent lookup, never following):
                // j == k-1 < nrun-1 there, so it reads as mid-path = follow,
                // and the miss verdict past the link never masquerades as
                // ENOTDIR/ENOENT.
                if (w->qid[j].type & QTSYMLINK) {
                    bool leaf_final = final_run && (j == nrun - 1);
                    if (!(leaf_final && nofollow_final)) { link_at = j; break; }
                }
            }

            if (split_at >= 0) {
                // Split: discard the batch (a bound leaf lives in the WRONG
                // tree -- past the mount point) and go on from the mount point.
                const struct Qid at_qid = w->qid[split_at];
                walkqid_free(w);
                if (bound) spoor_clunk(nc);
                else if (nc) { nc->aux = NULL; spoor_unref(nc); }
                if (depth >= STALK_MAX_DEPTH)            { err = T_E_INVAL; goto fail; }

                // A split is followed by a name, or by the end of a STALK_STAT: a
                // run stops before a '.', and a bound leaf does not split. Either
                // needs the mounted root alone, and the walk above has told which
                // point it was. So the point is not walked to: a Spoor with its
                // identity and its name finds the mount, and is thrown away. Only
                // a union is searched from its point.
                struct Spoor *at = spoor_clone(parent);
                if (!at)                                 { err = T_E_NOMEM; goto fail; }
                at->aux = NULL;              // the run parent's
                at->qid = at_qid;
                for (int j = 0; j <= split_at; j++)
                    spoor_path_extend(at, names[j], lens[j]);
                struct Spoor *crossed = NULL;
                bool several;
                int cw = T_E_IO;
                int crc = stalk_cross_from(p, at, &several, /*lend=*/true, &crossed, crossed_pheno, &cw);
                spoor_unref(at);
                if (crc < 0)                             { err = cw; goto fail; }
                if (crossed) {
                    u64 below = ends[split_at];
                    while (below < pathlen && path[below] == '/') below++;
                    stalk_anchor_set(&an, depth, stalk_lbase(ex) + below, false,
                                     crossed_pheno && *crossed_pheno);
                    stalk_name_push(nm, depth, names, lens, split_at + 1);
                    trail[depth++] = crossed;
                    logical_depth += split_at + 1;
                    carried_valid = false;   // nobody has asked for the root's yet
                    tip_crossed   = true;
                    i = ends[split_at];
                    continue;
                }

                // A union, or a point unmounted since the scan.
                // Materialize a Spoor AT the mount point by re-walking the
                // validated prefix [0..split_at], push it, and resume the outer
                // loop after component split_at. The next iteration's
                // cross-on-descent (or the quarry cross) then crosses it and
                // X-checks the MOUNTED root.
                struct Spoor *mc = spoor_clone(parent);
                if (!mc)                                 { err = T_E_NOMEM; goto fail; }
                // Reuse sts -- the consumed prefix's records are spent.
                int rwhy = 0;
                struct Walkqid *rw = dev_walk_attrs(parent, mc, names, lens,
                                                    split_at + 1, sts, &rwhy);
                if (rw == DEV_WALK_ATTRS_UNSUPPORTED) {
                    // This re-walk of the prefix can fail where the batch above
                    // succeeded (it binds a fid, and the caller's share may be
                    // full), and a multi-name failure answers the sentinel, a
                    // static object that must never reach walkqid_free. It says no
                    // more here than it does of the batch: name by name, where the
                    // name that is refused gives its reason.
                    mc->aux = NULL;
                    spoor_unref(mc);
                    i           = ends[0];
                    pounce_past = ends[split_at];
                    goto per_component;
                }
                if (!rw || rw->nqid != split_at + 1 || rw->spoor != mc) {
                    // The tree changed between the two walks (racing
                    // unlink/rename) -- fail as a sequential resolution racing
                    // the same mutation would.
                    if (rw) {
                        bool rbound = (rw->spoor == mc);
                        walkqid_free(rw);
                        if (rbound) spoor_clunk(mc);
                        else { mc->aux = NULL; spoor_unref(mc); }
                    } else {
                        mc->aux = NULL; spoor_unref(mc);
                    }
                    err = rwhy ? rwhy : T_E_NOENT;
                    goto fail;
                }
                walkqid_free(rw);
                // #66: the prefix components join mc's namespace name
                // (non-load-bearing, I-33).
                for (int j = 0; j <= split_at; j++)
                    spoor_path_extend(mc, names[j], lens[j]);
                stalk_name_push(nm, depth, names, lens, split_at + 1);
                trail[depth++] = mc;
                link_left     = (mc->qid.type & QTSYMLINK) != 0;
                logical_depth += split_at + 1;
                carried_valid = false;   // the tip is a mount point; the
                                         // resumed loop crosses + re-stats
                i = ends[split_at];
                continue;
            }

            if (link_at >= 0) {
                // D-1: split-for-expansion at a followed symlink (the
                // mount-split's sibling, EXCLUSIVE of the link: the prefix
                // materialized is [0..link_at-1] -- the link's PARENT -- and
                // the outer loop resumes AT the link component, which the
                // per-component arm walks, readlinks, and splices).
                // The discarded batch's bound leaf lives past the link --
                // meaningless until the link expands.
                //
                // pounce_skip_one routes that resumed component to the
                // per-component arm, which is where expansion lives -- ONE
                // site, rather than a second copy inside the batch.
                //
                // IT IS ALSO THE TERMINATION GUARD, and the `link_at == 0`
                // case is the proof. That case pushes nothing, charges no
                // depth, no logical_depth, no follows, and resumes at i = s --
                // the run's own start. Without the flag every input to the
                // gather is then byte-identical to the previous turn, so the
                // resolver spins forever issuing one walk_attrs per turn. It
                // is not an exotic shape: `link_at == 0` is EVERY final-
                // component symlink follow on a walk_attrs-bearing Dev (a
                // 1-component run whose only component is the link) -- the
                // first leg of stalk.symlink_follow reaches it.
                //
                // MEASURED, after an earlier draft of this comment claimed
                // the loop, a revert probe reported no loop, and this comment
                // was narrowed to say the failure mode was undemonstrated.
                // That narrowing was wrong: re-running the probe against the
                // BUILT ARTIFACT (object timestamp checked against the source
                // edit) hangs at `stalk.symlink_follow`, the first symlink
                // test, exactly as the trace above predicts. The earlier probe
                // never reached the kernel it claimed to test.
                walkqid_free(w);
                if (bound) spoor_clunk(nc);
                else if (nc) { nc->aux = NULL; spoor_unref(nc); }
                if (link_at > 0) {
                    if (depth >= STALK_MAX_DEPTH)    { err = T_E_INVAL; goto fail; }
                    struct Spoor *lc = spoor_clone(parent);
                    if (!lc)                         { err = T_E_NOMEM; goto fail; }
                    // Reuse sts -- the consumed prefix's records are spent.
                    int rwhy = 0;
                    struct Walkqid *rw = dev_walk_attrs(parent, lc, names, lens,
                                                        link_at, sts, &rwhy);
                    if (rw == DEV_WALK_ATTRS_UNSUPPORTED) {
                        // As at the mount split: name by name. The sentinel is
                        // static -- never walkqid_free it.
                        lc->aux = NULL;
                        spoor_unref(lc);
                        i           = ends[0];
                        pounce_past = ends[link_at - 1];
                        goto per_component;
                    }
                    if (!rw || rw->nqid != link_at || rw->spoor != lc) {
                        // The tree changed between the two walks (racing
                        // unlink/rename) -- fail as a sequential resolution
                        // racing the same mutation would.
                        if (rw) {
                            bool rbound = (rw->spoor == lc);
                            walkqid_free(rw);
                            if (rbound) spoor_clunk(lc);
                            else { lc->aux = NULL; spoor_unref(lc); }
                        } else {
                            lc->aux = NULL; spoor_unref(lc);
                        }
                        err = rwhy ? rwhy : T_E_NOENT;
                        goto fail;
                    }
                    walkqid_free(rw);
                    // #66: the prefix components join lc's namespace name
                    // (non-load-bearing, I-33).
                    for (int j = 0; j < link_at; j++)
                        spoor_path_extend(lc, names[j], lens[j]);
                    stalk_name_push(nm, depth, names, lens, link_at);
                    trail[depth++] = lc;
                    logical_depth += link_at;
                }
                carried_valid   = false;   // the resumed per-component arm
                                           // stats its parent fresh
                pounce_skip_one = true;
                i = (link_at == 0) ? s : ends[link_at - 1];
                continue;
            }

            if (!full) {
                // Partial walk with no mount among the walked prefix: the miss
                // at component k is a REAL miss in the correct tree. Its
                // parent is component k-1 (the base for k == 0, X-checked
                // pre-batch): the fail-ordering invariant's last obligation --
                // an X-denial on the miss's parent masks the miss.
                walkqid_free(w);
                if (nc) { nc->aux = NULL; spoor_unref(nc); }   // never bound on partial
                // #79: the batch's own not-a-directory case. The miss's parent
                // is component k-1, whose fused record vouches for its type --
                // so a run over `/a/file/c` stops at k=2 with sts[1] naming a
                // non-directory, and the answer is ENOTDIR, not "no such c".
                // Same ordering as the base gate above (type before X, for the
                // same reason). k == 0 means the miss's parent is the run BASE,
                // already gated before the batch was issued.
                if (k > 0 && !(sts[k - 1].qid_type & QTDIR)) {
                    err = T_E_NOTDIR;
                    goto fail;
                }
                if (k > 0 && parent->dev->perm_enforced &&
                    perm_check(p, &sts[k - 1], PERM_X) != 0) {
                    err = T_E_ACCES;
                    goto fail;
                }
                err = T_E_NOENT;
                goto fail;
            }

            // Full walk, no split.
            if (query) {
                // #82: the third gate site -- this exit skips the quarry too.
                // The leaf record IS the would-be quarry: the split post-scan
                // above tests EVERY component for mount membership in the
                // query form (`bound` is false when nc == NULL, so the
                // leaf-of-a-bind-walk carve-out cannot apply), so reaching
                // here proves nothing in the run is a mount point.
                if (trailing_slash && !(sts[nrun - 1].qid_type & QTDIR)) {
                    walkqid_free(w);
                    err = T_E_NOTDIR;
                    goto fail;
                }
                // The 1-RPC stat: the leaf's fused record is the answer; no
                // quarry Spoor / fid ever existed -- nothing to clunk, on
                // either end. Success exit WITHOUT touching *errp.
                walkqid_free(w);
                *stat_out  = sts[nrun - 1];
                stat_out->devno = parent->devno;   // #100: the run's base carries the
                                                   // session identity (Chan.dev); the
                                                   // fused leaf inherits it, matching
                                                   // spoor_stat_native's stamp.
                *stat_done = true;
                stalk_unwind(trail, depth);
                stalk_expand_free(ex);
                stalk_run_free(run);
                return NULL;
            }
            walkqid_free(w);
            // #66: the walked components join nc's namespace name (the leaf
            // Spoor carries the whole run; intermediates never materialize).
            for (int j = 0; j < nrun; j++)
                spoor_path_extend(nc, names[j], lens[j]);
            stalk_name_push(nm, depth, names, lens, nrun);
            trail[depth++] = nc;
            logical_depth += nrun;
            carried = sts[nrun - 1];   // the new tip's walk-fused record seeds
            carried_valid = true;      // the next run's base X-check and the
                                       // final-hop R/W check (STALK_OPEN)
            continue;
        }

        // Per-component X-search: a perm_enforced Dev gates traversal on PERM_X
        // for the caller's principal (A-2d/A-3: every hop,
        // and the mounted root we crossed into). Fail-closed if the Dev cannot vouch for the metadata.
        // (`per_component` is the pounce's walk_attrs-unsupported fall-through.)
per_component:
        // What a walk can do without gives way to what it cannot: a link's buffers, a
        // large union's members.
        stalk_run_free(run);
        run = NULL;
        pounce_skip_one = false;   // D-1: the protected component reached the
                                   // per-component arm; pouncing may resume on
                                   // the components that follow it

        // NUL-terminate the single component for the Dev.walk strlen scan
        // (dev9p_walk discovers each name's length by scanning for '\0'). Both
        // the union + non-union walks pass it to Dev.walk.
        char namebuf[SYS_WALK_OPEN_NAME_MAX + 1];
        for (u64 k = 0; k < clen; k++) namebuf[k] = path[s + k];
        namebuf[clen] = '\0';

        struct Spoor *nc;
        struct Spoor *held     = NULL;    // of a link found through a union: its member's root
        bool          nc_union = false;   // walked through the union at the tip
        if (union_base) {
            // UM: the parent is a UNION mount point (>= 2 members). Search the
            // members in declared order (each: cross -> per-member X-search ->
            // directory-type -> walk the component, Plan 9 skip-on-miss/deny),
            // first that resolves the component wins. The single-parent
            // perm_check below is intentionally skipped -- it checks member 0
            // only; the helper does the check per member. The trail-full bound
            // still applies to the resulting entry.
            if (depth >= STALK_MAX_DEPTH ||
                (pounce_ok && logical_depth >= STALK_MAX_DEPTH)) {
                spoor_clunk(union_base); union_base = NULL;
                err = T_E_INVAL; goto fail;   // trail full
            }
            int uerr = 0;
            // A union handle goes through its point down to the last member.
            const int least = depth == 0 && union_base != base ? 1 : 2;
            nc = stalk_union_child(p, union_base, namebuf, least, &held, crossed_pheno, &uerr);
            spoor_clunk(union_base); union_base = NULL;   // consumed
            // Taken apart by a peer Thread since the look above: what is there now is searched.
            if (stalk_look_again(&turns, &uerr))      goto stand_again;
            if (!nc) { err = uerr ? uerr : T_E_NOENT; goto fail; }
            nc_union = true;
        } else {
            if (parent->dev && parent->dev->perm_enforced) {
                struct t_stat st;
                int sr = spoor_stat_native(parent, &st);
                if (sr != 0)                         { err = stalk_err_code(sr); goto fail; }
                if (perm_check(p, &st, PERM_X) != 0) { err = T_E_ACCES;    goto fail; }
            }

            // Trail-full reject. When pouncing is possible on this path, ALSO
            // enforce the cap on the LOGICAL component count -- runs compress the
            // trail array, and without this a >STALK_MAX_DEPTH-component path
            // whose tail lands on a walk_attrs-less Dev would resolve where the
            // per-component loop INVALs (a surface divergence). Monotone since
            // pounce_ok excludes '..'.
            if (depth >= STALK_MAX_DEPTH ||
                (pounce_ok && logical_depth >= STALK_MAX_DEPTH))
                                                 { err = T_E_INVAL; goto fail; }  // trail full
            if (!parent->dev || !parent->dev->walk)  { err = T_E_INVAL; goto fail; }

            nc = spoor_clone(parent);
            if (!nc)                                 { err = T_E_NOMEM; goto fail; }

            const char *names[1] = { namebuf };

            int why = 0;
            struct Walkqid *w = dev_walk(parent, nc, names, 1, &why);
            if (!w) {
                // Walk failed: nc still shares the parent's aux -> detach + unref.
                // A miss is the common case and reads ENOENT, and ER-2 says only a
                // miss may: a Stratum EIO, a dead session or an OOM is not an
                // answer about the name, and a program that read "absent" could
                // recreate a file that is there.
                nc->aux = NULL;
                spoor_unref(nc);
                err = why ? why : T_E_NOENT;
                goto fail;
            }
            if (w->spoor != nc) {
                // Dev violated the reuse-nc contract (defense-in-depth; dev9p +
                // devramfs both honor it). nc still shares the parent's aux.
                walkqid_free(w);
                nc->aux = NULL;
                spoor_unref(nc);
                goto fail;
            }
            if (w->nqid != 1) {
                // Walk-miss (devramfs returns nqid=0; dev9p returns NULL above).
                // nc was reused (w->spoor == nc) with a non-heap (devramfs) aux,
                // so clunk is safe.
                walkqid_free(w);
                spoor_clunk(nc);
                err = T_E_NOENT;            // walk-miss (devramfs)
                goto fail;
            }
            walkqid_free(w);
        }

        // ====================================================================
        // D-1: symlink expansion (docs/DISTRO.md section 4). The just-walked
        // component is a link iff its qid carries QTSYMLINK (dev9p maps
        // P9_QTSYMLINK; native Devs never mint it). MOUNT MEMBERSHIP WINS
        // FIRST: a mount over the link's identity SHADOWS it -- skip
        // expansion and let the existing lazy cross machinery replace it
        // (the same mount-before-symlink order the pounce post-scan uses).
        // Then the final-component disposition: an INTERMEDIATE link always
        // follows; a FINAL link follows unless nofollow_final. A no-followed
        // link -- or one on a readlink-less Dev (the opaque-leaf fail-closed
        // arm) -- falls through and is pushed like any leaf: mid-path it
        // answers ENOTDIR at the next hop's #79 gate; as the quarry,
        // STALK_OPEN answers T_E_LOOP below and WALK/STAT/MOUNT return the
        // link itself (the lstat / mount-point shape).
        //
        // Expansion produces COMPONENTS, not answers: the spliced target
        // re-enters THIS loop, so the whole gate family (#79/#81/#82/#84
        // + the per-component X-search + mount crossing) binds it BY
        // CONSTRUCTION -- the design's central soundness claim (I-28).
        // ====================================================================
        const bool covered = (nc->qid.type & QTSYMLINK) && p && p->territory &&
                             mount_is_point_id(p->territory, nc->dc, nc->devno, nc->qid.path);
        if ((nc->qid.type & QTSYMLINK) && !covered) {
            bool is_final;
            {
                u64 peek = i;
                while (peek < pathlen && path[peek] == '/') peek++;
                is_final = (peek >= pathlen);
            }
            if ((!is_final || !nofollow_final) &&
                nc->dev && nc->dev->readlink) {
                int xrc = stalk_expand_link(p, &ex, nc, path, pathlen, s, i,
                                            &base, trail, depth, &an, held,
                                            crossed_pheno && *crossed_pheno,
                                            nm, &err);
                spoor_clunk(nc);   // the link fid is spent either way
                spoor_clunk(held);
                if (xrc < 0) goto fail;
                path    = ex->buf[ex->cur];
                pathlen = ex->buflen;
                if (xrc == 1) {
                    // Restart: absolute re-anchor, a '..'-bearing target (the
                    // 1:1-pop requirement -- see the '..' arm), or a served
                    // link re-anchored at its mount (DISTRO 4.6).
                    stalk_unwind(trail, depth);
                    depth = 0;
                    goto restart;
                }
                // In-place splice: the trail stands; recompute the
                // path-derived state from the new buffer. pounce_ok is
                // STICKY-AND, never re-enabled mid-resolution: the '..'
                // soundness argument requires that a compressed trail entry
                // and a '..' pop never coexist, and only a buffer that was
                // '..'-free END TO END may have compressed entries behind it.
                pounce_ok      = pounce_ok && !path_has_dotdot(path, pathlen);
                trailing_slash = path_has_trailing_slash(path, pathlen);
                nofollow_final = nofollow_req && !trailing_slash;
                pounce_past    = 0;
                // The link is not where the walk goes on: the mark of the member that
                // held it goes with it.
                if (crossed_pheno) *crossed_pheno = stalk_pheno_left(&an, pheno_seed);
                i = 0;
                continue;
            }
        }

        spoor_clunk(held);     // a link that is not followed

        // #66: append the walked component to nc's namespace name. nc SHARES
        // parent's Path (from spoor_clone); spoor_path_extend reads that shared
        // Path as the base and replaces it with the extended one. Non-load-bearing
        // (I-33) -- an OOM leaves nc->path NULL ("unknown") and the walk still
        // succeeds. (`.`/`..` never reach here in stalk -- the resolver handles
        // them above -- so this is always a real component.)
        spoor_path_extend(nc, namebuf, clen);

        // Push UN-crossed. The cross happens lazily when nc later becomes a
        // parent (cross-on-descent above) or, for the quarry, at the end below.
        // A union child marks its entry: its member's root is the anchor for a
        // served link below it (DISTRO 4.6), and that root is not on the trail.
        if (nc_union)
            stalk_anchor_set(&an, depth, stalk_lbase(ex) + s, true,
                             crossed_pheno && *crossed_pheno);
        stalk_name_push1(nm, depth, namebuf, clen);
        trail[depth++] = nc;   // owned (own fid post-walk for dev9p)
        link_left = covered;
        logical_depth++;       // (only consumed while pounce_ok)
        carried_valid = false; // a plain walk fetches no attrs for the new tip
    }

    // STALK_MOUNT names a mount POINT, never a mounted root. A resolution that
    // ends at the bottom of a CROSSED base -- no real component ("/", "."), or a
    // `..` run back down to it -- would otherwise hand SYS_MOUNT the base's
    // mounted root as the key, which nothing is keyed on: unmount("/") could
    // never name a mount over the root, and MREPL would stack instead of
    // replacing. Name the base itself, as "/mnt/." names "/mnt" (#81). Plan 9's
    // namec(Amount) likewise never crosses the channel it starts from.
    // The base's OWN identity is the one the base cross looked up. Of a handle whose
    // union has gone that is member[0]'s, never the point's; while the union is there
    // the base was not crossed, and the zero-component arm below names the point.
    if (amode == STALK_MOUNT && floor_depth > 0 && depth == floor_depth) {
        stalk_unwind(trail, depth);
        depth = 0;
        stalk_name_settle(nm, 0);
        carried_valid = false;
        mount_names_base = true;
    }

    // Determine the quarry.
    if (depth > 0) {
        // Pop the deepest resolved Spoor off the trail; trail[0..depth) now
        // holds only the ancestors (released by stalk_unwind below). A valid
        // `carried` record describes exactly this Spoor (it was set when the
        // tip was pushed and invalidated on every event that changed the tip).
        quarry = trail[--depth];
        if (!lend_quarry) {
            // A mounted root the path came back to is the answer: it leaves the resolver.
            int qw = T_E_IO;
            quarry = stalk_own(quarry, &qw);
            if (!quarry) { err = qw; goto fail; }
        }
    } else if (mount_names_base) {
        // The crossed base, named for STALK_MOUNT: its walkable form (the
        // handle itself unless it is a union handle) -- a key, never crossed.
        int qw = T_E_IO;
        quarry = clone_walk_zero(wbase, &qw);
        if (!quarry) { err = qw; goto fail; }
    } else {
        // Zero real components ("/", ".", or a ".." run netted back to the
        // base): the quarry is `base` itself, clone-walked to an owned,
        // openable Spoor (base is borrowed / the ref-held re-anchor root).
        // base is no mount point that the base cross would have crossed, so no cross
        // is owed before this clone. R2-F3: off a UNION base, clone the POINT (not
        // member[0]) so the final-quarry dispatch below keeps the union -- else
        // a bare-leaf create (parent nets to ".") lands in member[0] regardless
        // of MCREATE, and openat(ufd,".") drops the union to member[0]. The
        // second consult of the point: same two obligations as a step from it
        // (union_base above). A peer Thread's unmount between this look and the
        // cross below is met there (zero_from_point). A handle whose union has gone
        // is member[0], and the point is not asked for a clone, which its tree may
        // not give (its session is gone -- a per-user tree torn down at logout).
        // Not so for STALK_MOUNT: it keys the POINT, live or dissolved (ARCH
        // 9.6.10), and a key that changed with the point's reachability would move
        // a mount between trees (shed r4 F4).
        // A change is made in a member and asks nothing of the point, whose own server may
        // be gone: there the point is the quarry itself, and no clone of it.
        struct Spoor *zbase = an.base_point ? stalk_base_point(p, base) : NULL;
        if (zbase && (amode == STALK_REMOVE || amode == STALK_CREATE)) {
            quarry = zbase;
            spoor_ref(quarry);
            zero_from_point = true;
        } else {
            if (!zbase && amode == STALK_MOUNT && base->union_snap) zbase = base->union_snap->point;
            if (!zbase || zbase == base) zbase = wbase;
            zero_from_point = base->union_snap && zbase == base->union_snap->point;
            int qw = T_E_IO;
            quarry = stalk_stand_on(zbase, lend_quarry, &qw);
            if (!quarry) { err = qw; goto fail; }
        }
    }

    // Cross the quarry so a walked mount point yields the MOUNTED ROOT (Plan 9
    // domount on the final element), EXCEPT under STALK_MOUNT, which wants the
    // mount point's OWN identity so SYS_MOUNT's MREPL re-keys the same
    // underlying point even when it already hosts a mount. On failure the quarry
    // is still owned -> the fail path clunks it.
    stalk_run_free(run);
    run = NULL;
cross_quarry:
    if (amode != STALK_MOUNT) {
        // One look: a union (two members or more) is told and not crossed, anything
        // else is crossed here.
        struct Spoor *crossed = NULL;
        bool is_union;
        int cw = T_E_IO;
        if (stalk_cross_from(p, quarry, &is_union, lend_quarry, &crossed, crossed_pheno, &cw) < 0) {
            err = cw;
            goto fail;
        }

        if (is_union && amode == STALK_REMOVE) {
            // UM-7 F3: a REMOVE parent (unlink / rmdir / rename source) leaves
            // the union point UNCROSSED (like STALK_MOUNT). The caller then
            // selects the member that HOLDS the leaf via
            // stalk_union_member_holding -- a remove must act on the entry's own
            // member, never member 0 or the MCREATE member. `carried` still
            // describes the (uncrossed) mount point, so it stays valid. The
            // caller learns it holds a union POINT from HERE, not from probing
            // the table afterwards: a peer's unmount between this decision and
            // that probe would make the point read as an ordinary directory --
            // the covered one -- and route the mutation into it.
            if (union_point_out) *union_point_out = true;
        } else if (is_union && amode == STALK_CREATE) {
            // A create PARENT: cross to the FIRST MCREATE member (ARCH 9.5), not
            // member 0. No MCREATE member -> the union has no writable target ->
            // -T_E_ACCES. (Non-union creates fall through to the normal cross.)
            int cerr = 0;
            struct Spoor *cm = stalk_union_create_member(p, quarry, &cerr);
            if (stalk_look_again(&turns, &cerr)) goto cross_quarry;      // what is there now
            if (!cm) { err = cerr ? cerr : T_E_ACCES; goto fail; }
            spoor_clunk(quarry);
            quarry = cm;
            carried_valid = false;   // the record described the mount point
        } else {
            if (is_union) {
                crossed = stalk_union_handle(p, quarry, amode, lend_quarry, &snap_pages, crossed_pheno, &cw);
                if (!crossed && stalk_look_again(&turns, &cw)) goto cross_quarry;   // what is there now
                if (!crossed)                        { err = cw; goto fail; }
            }
            if (crossed) {
                spoor_clunk(quarry);
                quarry = crossed;
                carried_valid = false;   // the record described the mount point
            } else if (zero_from_point) {
                // The quarry is a union's POINT, or a clone of a handle's, and nothing is
                // mounted there any more: the union DISSOLVED in this Territory.
                // Uncrossed, the point is the COVERED directory -- one the
                // handle never named, in a tree its holder may have no other
                // path into (reachable by plain unmount("/"), and by a chroot
                // whose shed dropped the union's entries). Degrade to member[0],
                // which is what the handle itself is -- cloned from its walkable
                // form (`wbase`), since a Dev may refuse to walk the opened one --
                // and to whatever is mounted there.
                spoor_clunk(quarry);
                quarry = stalk_stand_on(wbase, lend_quarry, &cw);
                if (!quarry) { err = cw; goto fail; }
                carried_valid   = false;
                zero_from_point = false;
                goto cross_quarry;
            } else if (link_left) {
                goto begin_again;
            }
        }
    }

    // #82: a trailing '/' asserts the path names a DIRECTORY. Gate the QUARRY,
    // and deliberately AFTER the cross above -- unlike #81's dot gate, which
    // reads the tip UNCROSSED. The two ask different questions of the same
    // field:
    //   - `.`/`..` are about WHERE RESOLUTION STANDS. Under STALK_MOUNT a mount
    //     point deliberately does not cross, so `/mnt/.` must equal `/mnt`;
    //     crossing there would INTRODUCE a divergence.
    //   - a trailing slash is about WHAT THE PATH NAMES, which is the crossed
    //     result: `/mnt/` names the MOUNTED ROOT, not the shadowed point.
    // The distinction is observable, not academic: below SYS_MOUNT nothing
    // requires a mount point and its mounted root to agree on type (Emount is
    // SYS_MOUNT's install-time refusal; territory.c's mount() has no QTDIR
    // check), so a directory mounted over a file makes `/mnt/` legal and
    // a file mounted over a directory makes it ENOTDIR -- gating the uncrossed
    // point would be wrong in BOTH directions. Placing it on the quarry gets
    // every amode right for free, because the quarry is by construction the
    // thing the resolution names (STALK_MOUNT's uncrossed quarry included: a
    // trailing slash there asserts the MOUNT POINT is a directory, which is
    // exactly what SYS_MOUNT names).
    //
    // BEFORE the final-hop R/W gate, matching #79's type-before-permission
    // ordering: `open("/a/file/", O_RDONLY)` on an unreadable file is ENOTDIR,
    // not EACCES -- the answer must not turn on a mode bit that has no bearing
    // on whether the path is even well-formed.
    if (trailing_slash && !(quarry->qid.type & QTDIR)) { err = T_E_NOTDIR; goto fail; }

    // D-1: an un-followed symlink quarry under STALK_OPEN answers T_E_LOOP --
    // Linux O_NOFOLLOW semantics (the caller asked for not-a-symlink and the
    // final component is one; a symlink cannot be opened), and the same
    // answer covers the readlink-less-Dev fail-closed leftover (a followable
    // link the resolver could not expand). WALK / STAT / MOUNT return the
    // link itself (the lstat / mount-point shape). Type-class before
    // permission (#79's ordering), hence before the R/W gate below. A
    // FOLLOWED open never reaches here as a link: expansion consumed it.
    if (amode == STALK_OPEN && (quarry->qid.type & QTSYMLINK)) {
        err = T_E_LOOP;
        goto fail;
    }

    // Final hop. STALK_WALK (O_PATH) + STALK_MOUNT + STALK_STAT return the
    // resolved quarry unopened (a navigation / create / chroot / mount /
    // metadata base; exempt from the R/W gate, as O_PATH
    // is -- POSIX stat authority is the path
    // X-search only, exactly what the O_PATH+fstat emulation granted).
    // STALK_STAT's pure-query fast path returned earlier via stat_done; a
    // quarry reaching here (walk_attrs-less final Dev / leaf mount point /
    // zero-component path) is stat_native'd by the stalk_stat wrapper.
    // STALK_OPEN runs the R/W perm_check then Dev.open.
    if (amode == STALK_OPEN) {
        if (quarry->dev && quarry->dev->perm_enforced) {
            struct t_stat st;
            if (carried_valid) {
                // The quarry's own walk-fused record (the final run's leaf) --
                // the same server sample a fresh Tgetattr would re-fetch,
                // taken by THIS resolution (§6: zero staleness added).
                st = carried;
            } else {
                int sr = spoor_stat_native(quarry, &st);
                if (sr != 0)                                          { err = stalk_err_code(sr); goto fail; }
            }
            if (perm_check(p, &st, perm_want_for_omode(omode)) != 0)  { err = T_E_ACCES;    goto fail; }
        }
        if (!quarry->dev || !quarry->dev->open)                       { err = T_E_INVAL; goto fail; }
        // Dev.open returns EITHER the same Spoor opened in place (dev9p /
        // devramfs: a read/write cursor over the walked node, ref unchanged) OR
        // a DIFFERENT owned Spoor that REPLACES the quarry (devsrv open=connect:
        // a /srv/<name> service node is consumed and the connection endpoint --
        // a dev9p root Spoor for a 9p-mode service, a byte-conn Spoor for a
        // byte-mode one -- is returned; STALK-DESIGN.md §5.2). The returned
        // Spoor carries one owned ref; if it differs, the old quarry is spent
        // (open did not consume its ref) -> clunk it and adopt the replacement.
        current_thread()->note_interruptible = open_intr;
        struct Spoor *opened = quarry->dev->open(quarry, (int)omode);
        current_thread()->note_interruptible = false;
        if (!opened) {
            err = stalk_err_code((int)spoor_open_errno(quarry));
            goto fail;
        }
        if (opened != quarry) {
            // #66 (audit F2): the replacement (devsrv open=connect's connection
            // endpoint) is born with its OWN name ("/" for a 9P-mode conn root,
            // unknown for a byte conn). It was reached by the user under the
            // quarry's name (e.g. /srv/corvus), so transplant that name onto it --
            // fd2path must report the path the caller opened, not the conn root's
            // "/". `opened` is thread-local (not yet installed), so this stays
            // within the set-before-publish discipline (I-33). Non-load-bearing.
            spoor_path_transplant(opened, quarry);
            spoor_clunk(quarry);
            quarry = opened;
        }
    }

    stalk_unwind(trail, depth);   // release the ancestors; quarry survives
    stalk_expand_free(ex);        // D-1: owned_base ref + the state buffers
    stalk_run_free(run);
    proc_call_uncharge(p, snap_pages);
    return quarry;

    // The tip is a link that was left as it is for what was mounted on it, and a peer Thread
    // has unmounted that since: the path leads through the link now, and is walked once more.
begin_again:
    if (stalk_call_ended()) { err = T_E_INTR; goto fail; }
    err = STALK_GONE;
    if (!stalk_look_again(&turns, &err)) goto fail;
    if (ex) {
        if (stalk_expand_again(ex, path, pathlen, &err) < 0) goto fail;
        path    = ex->buf[ex->cur];
        pathlen = ex->buflen;
    }
    spoor_clunk(quarry);
    quarry = NULL;
    stalk_unwind(trail, depth);
    depth = 0;
    goto restart;

fail:
    if (errp) *errp = err;             // the cause, for the caller's -*errp
    if (union_base) spoor_clunk(union_base);  // UM: a goto slipped past the consume
    if (quarry) spoor_clunk(quarry);   // quarry was popped off the trail
    stalk_unwind(trail, depth);        // release any remaining ancestors
    stalk_expand_free(ex);             // D-1
    stalk_run_free(run);
    proc_call_uncharge(p, snap_pages);
    return NULL;
}

// ARCH 8.8.3: a call's interruptible wait is its open, never the walk to it. A failed
// walk has no errno to carry EINTR and reads as ENOENT, for a file that exists. So the
// walk rides a caught note out, as a Linux path lookup does, and the open's wait takes it.
static struct Spoor *stalk_core(struct Proc *p, struct Spoor *start,
                                const char *path, u64 pathlen,
                                int amode, u32 omode, int *errp,
                                struct t_stat *stat_out, bool *stat_done,
                                bool *crossed_pheno, bool *union_point_out,
                                struct stalk_name *nm) {
    struct Thread *t    = current_thread();
    bool           intr = t->note_interruptible;
    t->note_interruptible = false;
    struct Spoor *q = stalk_resolve(p, start, path, pathlen, amode, omode, errp, stat_out,
                                    stat_done, crossed_pheno, union_point_out, nm, intr);
    t->note_interruptible = intr;
    return q;
}

struct Spoor *stalk_err(struct Proc *p, struct Spoor *start,
                        const char *path, u64 pathlen, int amode, u32 omode,
                        int *errp) {
    return stalk_core(p, start, path, pathlen, amode, omode, errp, NULL, NULL, NULL,
                      NULL, NULL);
}

// `a` and `b` are the same place: one directory, both with what is mounted on it or both
// without (CITSELF), and both on the same union or on none.
static bool stalk_same_place(struct Spoor *a, struct Spoor *b) {
    const struct Spoor *x = a->union_snap ? a->union_snap->point : NULL;
    const struct Spoor *y = b->union_snap ? b->union_snap->point : NULL;
    return a->dc == b->dc && a->devno == b->devno && a->qid.path == b->qid.path &&
           ((spoor_flag_get(a) ^ spoor_flag_get(b)) & CITSELF) == 0 &&
           (x == y || (x && y && x->dc == y->dc && x->devno == y->devno && x->qid.path == y->qid.path));
}

struct Spoor *stalk_landed(struct Proc *p, struct Spoor *start,
                           const char *path, u64 pathlen, int *errp,
                           char *name, u32 cap, u32 *name_len) {
    if (!name || cap < 2 || cap > SYS_OPEN_PATH_MAX + 1 || !name_len)
        { if (errp) *errp = T_E_INVAL; return NULL; }
    int turns = 0;
again:;
    u32 edits = p ? territory_edits(p->territory) : 0;
    struct stalk_name nm = { .buf = name, .cap = cap };
    struct Spoor *q = stalk_core(p, start, path, pathlen, STALK_WALK, 0, errp,
                                 NULL, NULL, NULL, NULL, &nm);
    if (q && nm.overflow) {
        spoor_clunk(q);
        if (errp) *errp = T_E_INVAL;
        return NULL;
    }
    if (!q) return NULL;
    name[nm.len] = '\0';
    // The name must walk back to q. A served link resolved from a union member
    // past the first can land on a node an earlier member shadows, and one that ends
    // at the top of its tree on a member alone where the name is the union's. Such a
    // node has no name in the caller's namespace: a re-walk that lands elsewhere
    // or misses answers EINVAL. One that fails for its own reason (an
    // interrupted RPC, a stat, memory) answers that errno.
    int cerr = 0;
    struct Spoor *chk = stalk_core(p, start, nm.len ? name : "/", nm.len ? nm.len : 1,
                                   STALK_WALK, 0, &cerr, NULL, NULL, NULL, NULL, NULL);
    bool same = chk && stalk_same_place(chk, q);
    if (chk) spoor_clunk(chk);
    if (!same) {
        spoor_clunk(q);
        // The two walks met two tables, which says nothing about the name.
        if (p && territory_edits(p->territory) != edits && !stalk_call_ended() &&
            ++turns <= STALK_MAX_FOLLOWS) goto again;
        if (errp) *errp = (!chk && cerr > 0 && cerr != T_E_NOENT) ? cerr : T_E_INVAL;
        return NULL;
    }
    *name_len = nm.len;
    return q;
}

struct Spoor *stalk_remove_parent(struct Proc *p, struct Spoor *start,
                                  const char *path, u64 pathlen, int *errp,
                                  bool *union_point) {
    return stalk_core(p, start, path, pathlen, STALK_REMOVE, 0, errp, NULL, NULL,
                      NULL, union_point, NULL);
}

// stalk_exec (VIVARIUM section 13) -- the exec-resolution variant: identical to
// stalk_err but reports, via *crossed_pheno, whether the resolution decided
// Linux: SEEDED from the resolving Territory's declaration (territory_root_pheno,
// Design D 13.10.5) at stalk_core's restart: label, then OR-accumulated with
// every MPHENO_LINUX mount crossed. The caller inits *crossed_pheno = false and
// reads it ONLY on success -- and that "only" is load-bearing (audit F5): a
// NULL start/path returns before the seed and leaves the init, but a walk that
// fails AFTER restart: has already written the seed, so on failure the value
// may read true. No caller consults it then: a failed resolve loads no image,
// so nothing is stamped (fail-safe -- the caller keeps its own image). Every
// image-load path -- all spawn variants and execve -- consumes this;
// stalk_err's own callers are untouched.
struct Spoor *stalk_exec(struct Proc *p, struct Spoor *start,
                         const char *path, u64 pathlen, int amode, u32 omode,
                         int *errp, bool *crossed_pheno) {
    return stalk_core(p, start, path, pathlen, amode, omode, errp, NULL, NULL,
                      crossed_pheno, NULL, NULL);
}

int stalk_stat(struct Proc *p, struct Spoor *start,
               const char *path, u64 pathlen, u32 flags,
               struct t_stat *out, int *errp) {
    if (!out) { if (errp) *errp = T_E_INVAL; return -1; }
    // D-1: STALK_NOFOLLOW is the one admitted flag (the lstat shape); reject
    // anything else loudly (the stalk-1 F1 amode-guard discipline).
    if (flags & ~(u32)STALK_NOFOLLOW) { if (errp) *errp = T_E_INVAL; return -1; }
    bool done = false;
    struct Spoor *q = stalk_core(p, start, path, pathlen,
                                 STALK_STAT | (int)flags, 0,
                                 errp, out, &done, NULL, NULL, NULL);
    if (done) return 0;   // the walk-query fast path filled *out; no Spoor existed
    if (!q)   return -1;  // *errp carries the cause
    // Fallback quarry (walk_attrs-less final Dev / leaf mount point crossed to
    // the mounted root / zero-component path): stat it and release it --
    // exactly the O_PATH+fstat emulation this syscall replaces, minus the
    // handle-table round trip.
    int sr = spoor_stat_native(q, out);
    spoor_clunk(q);
    if (sr != 0) { if (errp) *errp = stalk_err_code(sr); return -1; }
    return 0;
}
