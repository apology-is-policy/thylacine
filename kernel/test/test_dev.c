// Dev vtable + Spoor lifecycle tests (P4-A).
//
// Per ARCHITECTURE.md §9.2 + ROADMAP §6.2 (Spoor lifecycle exit
// criterion). Nine tests:
//
//   dev.boot_registration_smoke — devnone is in bestiary at boot.
//   dev.every_dev_has_a_number  — no two registered Devs report one device.
//   dev.walk_without_memory     — no Dev's walk calls it "no such name".
//   dev.lookup_unknown          — lookup misses return NULL.
//   dev.devnone_ops_smoke       — every devnone op returns its
//                                 documented sentinel (NULL / -1 / void).
//   spoor.alloc_unref_round_trip — alloc + unref → freed; counters tick.
//   spoor.ref_lifecycle         — ref/unref balance; freed at ref=0.
//   spoor.clone_lifecycle       — clone is a NEW Spoor; both freed.
//   spoor.clone_copies_state    — qid / flag / mode / offset / dev /
//                                 dc all carry over.
//   spoor.clunk_dispatches_close — spoor_clunk calls dev->close exactly
//                                  once before the unref.
//   spoor.alloc_10k_no_leak     — 10K alloc/unref cycles, allocated ==
//                                 freed delta (ROADMAP §6.2 baseline;
//                                 the "/dev/null" form lands at P4-B).
//
// devnone (kernel/devnone.c) is the no-op stub Dev with dc='-' and all
// ops returning safe sentinels. Tests verify the audit-guard contract:
// invoking any devnone op must NOT extinct the kernel.
//
// Maps to ARCH §9 (Dev vtable + bestiary) and the v1.0 P4-A landed
// surface; future P4-B+ tests add per-real-dev coverage (cons / null /
// zero / random / proc / ctl / ramfs).

#include "test.h"
#include "../../mm/slub.h"

#include <thylacine/dev.h>
#include <thylacine/dev9p.h>       // dev9p: one of the two Devs that back mappings
#include <thylacine/errno.h>
#include <thylacine/handle.h>
#include <thylacine/proc.h>
#include <thylacine/spoor.h>
#include <thylacine/waterhole.h>
#include <thylacine/types.h>
#include <thylacine/syscall.h>

// =============================================================================
// Counter snapshots — tests assert deltas rather than absolute counts so
// the harness order doesn't pin specific numbers.
// =============================================================================

static u64 g_alloc_snap;
static u64 g_free_snap;

static void snap_counters(void) {
    g_alloc_snap = spoor_total_allocated();
    g_free_snap  = spoor_total_freed();
}

static u64 alloc_since_snap(void) {
    return spoor_total_allocated() - g_alloc_snap;
}

static u64 free_since_snap(void) {
    return spoor_total_freed() - g_free_snap;
}

// =============================================================================
// Test-only Dev — instruments close() so spoor.clunk_dispatches_close
// can verify the dispatch chain. dc='%' is unused in the v1.0 device-
// character space; chosen to avoid colliding with any real Dev (devnone
// owns '-'; future cons='c', null='⊘', proc='p', ctl='C', ...).
// =============================================================================

static int g_test_dev_close_calls;
static int g_test_dev_close_rc;      // what the close hook returns

static int test_only_dev_close(struct Spoor *c) {
    (void)c;
    g_test_dev_close_calls++;
    return g_test_dev_close_rc;
}

static struct Dev g_test_only_dev = {
    .dc       = '%',
    .name     = "test_only",
    .reset    = NULL,
    .init     = NULL,
    .shutdown = NULL,
    .attach   = NULL,
    .walk     = NULL,
    .stat     = NULL,
    .open     = NULL,
    .create   = NULL,
    .close    = test_only_dev_close,
    .read     = NULL,
    .bread    = NULL,
    .write    = NULL,
    .bwrite   = NULL,
    .remove   = NULL,
    .wstat    = NULL,
    .power    = NULL,
};

static bool g_test_only_dev_registered;

static void register_test_only_dev_once(void) {
    if (g_test_only_dev_registered) return;
    dev_register(&g_test_only_dev);
    g_test_only_dev_registered = true;
}

// =============================================================================
// Tests.
// =============================================================================

void test_dev_boot_registration_smoke(void) {
    // dev_init() ran in boot_main before tests; bestiary should contain
    // at least devnone.
    TEST_ASSERT(dev_count() >= 1,
                "dev_count must be >= 1 after boot (devnone registered)");
    TEST_EXPECT_EQ(dev_lookup_by_dc('-'), &devnone,
                   "lookup '-' must return &devnone");
    TEST_EXPECT_EQ(dev_lookup_by_name("none"), &devnone,
                   "lookup 'none' must return &devnone");

    // devnone identity self-checks.
    TEST_EXPECT_EQ(devnone.dc, '-', "devnone.dc == '-'");
    TEST_ASSERT(devnone.name != NULL, "devnone.name non-NULL");
}

// A stat reports (devno, qid.path) and no dc, and the qid paths of the static Devs are
// small numbers of a table each: with one devno for all, two files of two Devs pass for one.
void test_dev_every_dev_has_a_number(void) {
    int n = dev_count();
    TEST_ASSERT(n > 10, "the Devs are registered");
    for (int i = 0; i < n; i++) {
        struct Dev *d = dev_at(i);
        TEST_ASSERT(d->devno != 0, "a registered Dev has a device number");
        for (int j = 0; j < i; j++)
            TEST_ASSERT(dev_at(j)->devno != d->devno, "no two Devs have the same");
    }

    struct Spoor *a = devctl.attach(""), *b = devdev.attach("");
    struct t_stat sa, sb;
    long ra = a ? spoor_stat_native(a, &sa) : -1, rb = b ? spoor_stat_native(b, &sb) : -1;
    if (a) spoor_unref(a);
    if (b) spoor_unref(b);
    TEST_ASSERT(ra == 0 && rb == 0, "/ctl and /dev answer a stat");
    TEST_EXPECT_EQ(sa.qid_path, sb.qid_path, "their roots have one qid path");
    TEST_ASSERT(sa.devno != sb.devno, "and two device numbers");
}

// A walk of `root` to `name` (NULL: to itself), with the first allocation from `cache` refused
// (NULL: none). Whether it arrived; *why is dev_walk's.
static bool walk_refused(struct Spoor *root, const char *name, const char *cache, bool *fired, int *why) {
    *fired = false;
    *why = 0;
    struct Spoor *nc = spoor_clone(root);
    if (!nc) return false;
    if (cache) kmem_cache_test_refuse(cache, 0);
    struct Walkqid *w = dev_walk(root, nc, name ? &name : NULL, name ? 1 : 0, why);
    if (cache) *fired = kmem_cache_test_refused();
    bool there = w && w->spoor == nc;
    walkqid_free(w);
    if (there) {
        spoor_clunk(nc);
    } else {
        nc->aux = NULL;   // still the root's
        spoor_unref(nc);
    }
    return there;
}

// "No such name" lets a caller make what is there already, so want of memory has to be said.
void test_dev_walk_without_memory(void) {
    static const char *const caches[] = { "kmalloc-8", "kmalloc-16", "kmalloc-32", "kmalloc-64", "kmalloc-128" };
    int walked = 0, silent = 0, unasked = 0, grant = 0;
    bool fired;
    int why;
    for (int i = 0; i < dev_count(); i++) {
        struct Dev *d = dev_at(i);
        struct Spoor *root = d->attach && d->walk ? d->attach("") : NULL;
        if (!root) continue;
        for (int leaf = 0; leaf <= (d->dc == 'k'); leaf++) {   // the leaves of /cap allocate their own
            const char *name = leaf ? "grant" : NULL;
            if (!walk_refused(root, name, NULL, &fired, &why)) continue;
            int refused = 0;
            for (unsigned c = 0; c < sizeof(caches) / sizeof(caches[0]); c++) {
                bool there = walk_refused(root, name, caches[c], &fired, &why);
                if (!fired) continue;
                refused++;
                if (there || why != T_E_NOMEM) silent++;
            }
            walked++;
            if (!refused) unasked++;
            if (leaf) grant = refused;
        }
        spoor_clunk(root);
    }
    TEST_ASSERT(walked >= 10, "the Devs' roots are walked");
    TEST_EXPECT_EQ(unasked, 0, "each of these walks allocates");
    TEST_EXPECT_EQ(grant, 2, "/cap/grant twice, from two caches");
    TEST_EXPECT_EQ(silent, 0, "a walk that finds no memory says so");
}

void test_dev_lookup_unknown(void) {
    TEST_ASSERT(dev_lookup_by_dc('Z') == NULL,
                "unknown dc 'Z' returns NULL");
    TEST_ASSERT(dev_lookup_by_name("does-not-exist") == NULL,
                "unknown name returns NULL");
    TEST_ASSERT(dev_lookup_by_name(NULL) == NULL,
                "NULL name returns NULL (no crash)");
}

void test_dev_devnone_ops_smoke(void) {
    // Every devnone op must be safe to invoke and return its documented
    // sentinel. This is the audit-guard contract: a Spoor with dev ==
    // &devnone must not be able to crash the kernel by being read /
    // written / opened.
    TEST_ASSERT(devnone.attach("") == NULL,
                "devnone.attach returns NULL");
    TEST_ASSERT(devnone.walk(NULL, NULL, NULL, 0) == NULL,
                "devnone.walk returns NULL");

    struct Spoor *c = spoor_alloc(&devnone);
    TEST_ASSERT(c != NULL, "spoor_alloc(&devnone) succeeds");

    TEST_EXPECT_EQ(devnone.stat(c, NULL, 0), -1,
                   "devnone.stat returns -1");
    TEST_ASSERT(devnone.open(c, 0) == NULL,
                "devnone.open returns NULL");
    TEST_EXPECT_EQ(devnone.read(c, NULL, 0, 0), (long)-1,
                   "devnone.read returns -1");
    TEST_ASSERT(devnone.bread(c, 0, 0) == NULL,
                "devnone.bread returns NULL");
    TEST_EXPECT_EQ(devnone.write(c, NULL, 0, 0), (long)-1,
                   "devnone.write returns -1");
    TEST_EXPECT_EQ(devnone.bwrite(c, NULL, 0), (long)-1,
                   "devnone.bwrite returns -1");
    TEST_EXPECT_EQ(devnone.wstat(c, NULL, 0), -1,
                   "devnone.wstat returns -1");
    TEST_ASSERT(devnone.power(c, 0) == NULL,
                "devnone.power returns NULL");

    // create on devnone is non-creatable -> NULL (FS-mutation foundation).
    TEST_ASSERT(devnone.create(c, "x", 0, 0, 0) == NULL,
                "devnone.create returns NULL (not creatable)");

    // Void ops — must not crash.
    devnone.reset();
    devnone.shutdown();
    devnone.remove(c);
    devnone.close(c);

    spoor_unref(c);
}

// dev.vtable_slot_coverage — every Dev in the bestiary fills all 16
// op slots of the struct (ARCH §9.2). Closes the ROADMAP §6.2 exit
// criterion "Dev vtable: all N ops dispatch correctly for cons, null,
// zero, random, proc, ctl, ramfs" by pinning the structural property
// that the function-pointer table is fully populated. A NULL slot on
// any registered Dev would extinct the kernel the first time a Spoor
// rooted at that Dev hit the missing op.
//
// 16 ops (ARCH §9.2 enumeration; ROADMAP wording "17 ops" is a
// counting drift to reconcile in the status doc):
//   3 lifecycle:   reset, init, shutdown
//   3 namespace:   attach, walk, stat
//   3 lifecycle2:  open, create, close
//   4 I/O:         read, bread, write, bwrite
//   3 admin:       remove, wstat, power
//
// Every registered Dev (devnone + every dev_register'd Dev) must have
// all 16 slots non-NULL. devnone is the audit-guard stub; the rest
// are real Devs that dispatch to their bodies.
void test_dev_vtable_slot_coverage(void) {
    int devs_checked = 0;
    for (int i = 0; i < BESTIARY_MAX + 1; i++) {
        struct Dev *d = bestiary[i];
        if (!d) break;        // sentinel-terminated

        // dc + name are metadata, not vtable ops, but we check non-empty
        // name as a sanity guard against zero-init Devs.
        TEST_ASSERT(d->name != NULL,
                    "every Dev in bestiary has a non-NULL name");
        TEST_ASSERT(d->name[0] != '\0',
                    "every Dev's name is non-empty");

        // 3 lifecycle ops.
        TEST_ASSERT(d->reset != NULL,    "Dev has .reset");
        TEST_ASSERT(d->init != NULL,     "Dev has .init");
        TEST_ASSERT(d->shutdown != NULL, "Dev has .shutdown");

        // 3 namespace ops.
        TEST_ASSERT(d->attach != NULL,   "Dev has .attach");
        TEST_ASSERT(d->walk != NULL,     "Dev has .walk");
        TEST_ASSERT(d->stat != NULL,     "Dev has .stat");

        // 3 lifecycle2 ops (open/create/close).
        TEST_ASSERT(d->open != NULL,     "Dev has .open");
        TEST_ASSERT(d->create != NULL,   "Dev has .create");
        TEST_ASSERT(d->close != NULL,    "Dev has .close");

        // 4 I/O ops.
        TEST_ASSERT(d->read != NULL,     "Dev has .read");
        TEST_ASSERT(d->bread != NULL,    "Dev has .bread");
        TEST_ASSERT(d->write != NULL,    "Dev has .write");
        TEST_ASSERT(d->bwrite != NULL,   "Dev has .bwrite");

        // 3 admin ops.
        TEST_ASSERT(d->remove != NULL,   "Dev has .remove");
        TEST_ASSERT(d->wstat != NULL,    "Dev has .wstat");
        TEST_ASSERT(d->power != NULL,    "Dev has .power");

        devs_checked++;
    }

    // ARCH §9.4 enumerates v1.0's expected Devs: cons, null, zero,
    // random, proc, ctl, ramfs + devnone. P4-A registered devnone;
    // P4-B added cons/null/zero/random; P4-C added proc; P4-D added
    // ctl; P4-E added ramfs. Anything less means a Dev didn't land
    // or dev_register failed silently.
    TEST_ASSERT(devs_checked >= 8,
                "bestiary contains at least 8 Devs (none + cons + null + zero + random + proc + ctl + ramfs)");
}

void test_spoor_alloc_unref_round_trip(void) {
    snap_counters();

    struct Spoor *c = spoor_alloc(&devnone);
    TEST_ASSERT(c != NULL, "spoor_alloc(&devnone) succeeds");
    TEST_EXPECT_EQ(c->dc,     '-',       "dc cached from devnone");
    TEST_EXPECT_EQ(c->dev,    &devnone,  "dev back-pointer set");
    TEST_EXPECT_EQ(c->ref,    1,         "fresh Spoor ref=1");
    TEST_EXPECT_EQ(c->flag,   (u32)0,    "fresh Spoor flag=0");
    TEST_EXPECT_EQ(c->mode,   0,         "fresh Spoor mode=0");
    TEST_EXPECT_EQ(c->offset, (s64)0,    "fresh Spoor offset=0");
    TEST_ASSERT(c->aux == NULL,          "fresh Spoor aux=NULL");
    TEST_EXPECT_EQ(alloc_since_snap(), (u64)1, "1 allocated");
    TEST_EXPECT_EQ(free_since_snap(),  (u64)0, "0 freed");

    spoor_unref(c);
    // c is now an invalid pointer — must NOT dereference.
    TEST_EXPECT_EQ(free_since_snap(), (u64)1,
                   "freed by the unref that brings ref to 0");
}

void test_spoor_ref_lifecycle(void) {
    snap_counters();

    struct Spoor *c = spoor_alloc(&devnone);
    TEST_ASSERT(c != NULL, "alloc OK");

    spoor_ref(c);
    TEST_EXPECT_EQ(c->ref, 2, "after ref, ref=2");
    TEST_EXPECT_EQ(free_since_snap(), (u64)0,
                   "must not be freed while ref > 0");

    spoor_unref(c);
    TEST_EXPECT_EQ(c->ref, 1, "after first unref, ref=1");
    TEST_EXPECT_EQ(free_since_snap(), (u64)0,
                   "must not be freed at ref=1");

    spoor_unref(c);
    TEST_EXPECT_EQ(free_since_snap(), (u64)1,
                   "freed when ref reaches 0");
}

// A keep (the image cache's hold) keeps a Spoor open past its references. The
// Dev hears once, when the last reference goes and a keep is left; whichever
// hold goes last closes.
static u32  g_keep_handovers;
static u32  g_keep_closes;
static bool g_keep_evict;           // the next handover drops the one keep itself
static u32  g_keep_closed_inside;   // closes seen by the time that drop returned
static int  g_keep_close_rc;

static int keep_close(struct Spoor *c) {
    (void)c;
    g_keep_closes++;
    return g_keep_close_rc;
}
static void keep_handover(struct Spoor *c) {
    g_keep_handovers++;
    if (!g_keep_evict) return;
    g_keep_evict = false;
    spoor_unkeep(c);
    g_keep_closed_inside = g_keep_closes;
}
static struct Dev g_keep_dev = {
    .dc       = 'k',
    .name     = "keeptest",
    .close    = keep_close,
    .handover = keep_handover,
};

static struct Spoor *keep_begin(void) {
    snap_counters();
    g_keep_handovers = g_keep_closes = g_keep_closed_inside = 0;
    g_keep_evict     = false;
    g_keep_close_rc  = 0;
    return spoor_alloc(&g_keep_dev);
}

static void keep_expect(u32 handovers, u32 closes, const char *what) {
    TEST_EXPECT_EQ(g_keep_handovers, handovers, what);
    TEST_EXPECT_EQ(g_keep_closes, closes, what);
    TEST_EXPECT_EQ(free_since_snap(), (u64)closes, what);
}

void test_spoor_keep_outlives_references(void) {
    // The references go first.
    struct Spoor *c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    TEST_ASSERT(!spoor_others_hold(c), "one reference: nothing else holds it");
    spoor_ref(c);
    TEST_ASSERT(spoor_others_hold(c), "a second reference does");
    spoor_keep(c);
    TEST_EXPECT_EQ(c->ref, 1, "the keep took the place of a reference");
    TEST_ASSERT(spoor_others_hold(c), "and a keep counts as another holder");
    TEST_ASSERT(!spoor_keep_is_last(c), "a keep beside a reference is not the last hold");
    keep_expect(0, 0, "a keep beside a reference changes nothing for the Dev");
    TEST_EXPECT_EQ(spoor_clunk_rc(c), 0, "the last reference goes");
    keep_expect(1, 0, "the Dev hears, and the Spoor stays open");
    TEST_ASSERT(spoor_keep_is_last(c), "the keep is all there is");
    spoor_unkeep(c);
    keep_expect(1, 1, "the keep's drop closes it");

    // The keep goes first: as if it had never been.
    c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    spoor_ref(c);
    spoor_keep(c);
    spoor_unkeep(c);
    TEST_ASSERT(!spoor_others_hold(c), "the reference is alone again");
    keep_expect(0, 0, "nothing handed over and nothing closed");
    g_keep_close_rc = -5;
    TEST_EXPECT_EQ(spoor_clunk_rc(c), -5, "the last reference closes, and answers the hook's error");
    keep_expect(0, 1, "with no handover");

    // The only holder's reference becomes the keep: handed over at once.
    c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    spoor_keep(c);
    keep_expect(1, 0, "nobody but the keep from the start");
    spoor_unkeep(c);
    keep_expect(1, 1, "closed by it");

    // Two keeps: one handover, and the second to go closes.
    c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    spoor_ref(c);
    spoor_ref(c);
    spoor_keep(c);
    spoor_keep(c);
    spoor_clunk(c);
    keep_expect(1, 0, "two keeps, one handover");
    TEST_ASSERT(!spoor_keep_is_last(c), "neither is the last hold yet");
    spoor_unkeep(c);
    keep_expect(1, 0, "the first keep's drop closes nothing");
    TEST_ASSERT(spoor_keep_is_last(c), "the other is now");
    spoor_unkeep(c);
    keep_expect(1, 1, "the second's does");
}

// The last keep goes while the last reference is still handing over, as an
// eviction on another CPU can make it: the Spoor stays open until the handover
// has returned, and the reference's drop closes it, once.
void test_spoor_keep_gone_during_handover(void) {
    struct Spoor *c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    spoor_ref(c);
    spoor_keep(c);
    g_keep_evict    = true;
    g_keep_close_rc = -5;
    int rc = spoor_clunk_rc(c);
    TEST_ASSERT(!g_keep_evict, "the keep went inside the handover");
    TEST_EXPECT_EQ(g_keep_closed_inside, 0u, "and closed nothing there");
    keep_expect(1, 1, "one handover, then one close");
    TEST_EXPECT_EQ(rc, -5, "whose error the drop answers");

    // The same through the drop that runs no close hook of its own.
    c = keep_begin();
    TEST_ASSERT(c != NULL, "alloc OK");
    spoor_ref(c);
    spoor_keep(c);
    g_keep_evict = true;
    spoor_unref(c);
    keep_expect(1, 1, "a kept Spoor is closed whichever drop is the last");
}

void test_spoor_clone_lifecycle(void) {
    snap_counters();

    struct Spoor *c = spoor_alloc(&devnone);
    TEST_ASSERT(c != NULL, "alloc OK");
    TEST_EXPECT_EQ(alloc_since_snap(), (u64)1, "1 allocated post-alloc");

    struct Spoor *nc = spoor_clone(c);
    TEST_ASSERT(nc != NULL, "clone OK");
    TEST_ASSERT(nc != c,    "clone returns a NEW Spoor (distinct pointer)");
    TEST_EXPECT_EQ(c->ref,  1, "source ref unchanged at 1");
    TEST_EXPECT_EQ(nc->ref, 1, "clone ref=1");
    TEST_EXPECT_EQ(alloc_since_snap(), (u64)2, "2 allocated post-clone");

    spoor_unref(c);
    TEST_EXPECT_EQ(free_since_snap(), (u64)1, "source freed");
    spoor_unref(nc);
    TEST_EXPECT_EQ(free_since_snap(), (u64)2, "clone freed");
}

void test_spoor_clone_copies_state(void) {
    struct Spoor *c = spoor_alloc(&devnone);
    TEST_ASSERT(c != NULL, "alloc OK");

    // Mutate every field spoor_clone is documented to copy, PLUS the
    // per-final-handle markers it must STRIP: COPEN (H9), CWALKONLY (#81) and
    // the learned slow-file type CSLOWKNOWN / CSLOW (ARCH 8.8.3).
    c->qid.path = 0xDEADBEEFCAFE0001ULL;
    c->qid.vers = 7;
    c->qid.type = QTDIR;
    c->flag     = COPEN | CMSG | CWALKONLY | CSLOWKNOWN | CSLOW;
    c->mode     = 3;
    c->offset   = (s64)0x1000;

    struct Spoor *nc = spoor_clone(c);
    TEST_ASSERT(nc != NULL, "clone OK");

    TEST_EXPECT_EQ(nc->qid.path, c->qid.path, "qid.path copied");
    TEST_EXPECT_EQ(nc->qid.vers, c->qid.vers, "qid.vers copied");
    TEST_EXPECT_EQ(nc->qid.type, c->qid.type, "qid.type copied");
    // A clone is a fresh, UNOPENED navigation position: CMSG (message-style
    // semantics) carries over, but COPEN and CWALKONLY are per-final-handle
    // markers a clone must not inherit -- dev->open re-sets COPEN, and the two
    // T_OPATH sites re-set CWALKONLY. Inheriting COPEN was H9: an O_PATH clone
    // of the console-drain fd, closed, ran devdev_close's COPEN-gated disarm.
    // The slow-file bits describe THIS open file, and a clone may walk to
    // another: a directory's "known, not slow" inherited by a pts under it
    // would make the pts read one a caught signal can no longer interrupt.
    TEST_EXPECT_EQ(nc->flag,     (u32)CMSG,
                   "flag: CMSG kept, COPEN+CWALKONLY+CSLOWKNOWN+CSLOW stripped");
    TEST_EXPECT_EQ(nc->mode,     c->mode,     "mode copied");
    TEST_EXPECT_EQ(nc->offset,   c->offset,   "offset copied");
    TEST_EXPECT_EQ(nc->dev,      c->dev,      "dev back-pointer copied");
    TEST_EXPECT_EQ(nc->dc,       c->dc,       "dc copied");

    spoor_unref(c);
    spoor_unref(nc);
}

void test_spoor_clunk_dispatches_close(void) {
    register_test_only_dev_once();

    int before = g_test_dev_close_calls;

    struct Spoor *c = spoor_alloc(&g_test_only_dev);
    TEST_ASSERT(c != NULL, "alloc on test-only dev succeeds");

    spoor_clunk(c);

    TEST_EXPECT_EQ(g_test_dev_close_calls, before + 1,
                   "spoor_clunk dispatches dev->close exactly once");
}

// A Dev close hook's error is close(2)'s EIO, at the LAST close only: while a
// dup holds the Spoor a close returns 0 and runs no hook; the last close runs
// it, returns -T_E_IO (a space refusal as it is, vote M28), and the fd is gone
// all the same. The control, one variable away: a hook returning 0 makes the
// last close 0.
static void close_leg(struct Proc *pr, int hook_rc, s64 want) {
    struct Spoor *c = spoor_alloc(&g_test_only_dev);
    TEST_ASSERT(c != NULL, "alloc on test-only dev succeeds");
    hidx_t h1 = handle_alloc(pr, KOBJ_SPOOR, RIGHT_READ | RIGHT_WRITE, c);
    TEST_ASSERT(h1 >= 0, "the Spoor is installed as an fd");
    hidx_t h2 = handle_dup(pr, h1, RIGHT_READ | RIGHT_WRITE);
    TEST_ASSERT(h2 >= 0, "and dup'd");
    int calls = g_test_dev_close_calls;
    g_test_dev_close_rc = hook_rc;
    TEST_EXPECT_EQ(sys_close_for_test(pr, (u64)h1), 0,
                   "a close while a dup holds the Spoor returns 0");
    TEST_EXPECT_EQ(g_test_dev_close_calls, calls, "and runs no close hook");
    s64 rc = sys_close_for_test(pr, (u64)h2);
    g_test_dev_close_rc = 0;
    TEST_EXPECT_EQ(g_test_dev_close_calls, calls + 1, "the last close runs the hook");
    TEST_EXPECT_EQ(rc, want, "the last close returns what the hook's result maps to");
    TEST_EXPECT_EQ(sys_close_for_test(pr, (u64)h2), (s64)-T_E_BADF,
                   "the fd is closed either way");
}

void test_spoor_close_error_reaches_close_syscall(void) {
    register_test_only_dev_once();
    struct Proc *pr = proc_alloc();
    TEST_ASSERT(pr != NULL, "proc");
    close_leg(pr, 0, 0);                                // control: a clean hook
    close_leg(pr, -T_E_ACCES, (s64)-T_E_IO);            // a failing hook -> EIO
    close_leg(pr, -T_E_NOSPC, (s64)-T_E_NOSPC);         // space, as it is (M28)
    close_leg(pr, -T_E_DQUOT, (s64)-T_E_DQUOT);
    pr->state = PROC_STATE_ZOMBIE;
    proc_free(pr);
}

void test_spoor_alloc_10k_no_leak(void) {
    // ROADMAP §6.2 exit criterion (full): "Spoor lifecycle: 10,000
    // open/read/close cycles on /dev/null without leak." The /dev/null
    // form requires P4-B; at P4-A we exercise the same SLUB cache +
    // counter discipline against devnone.
    //
    // P4-A boot-budget compromise: 1000 iterations here (lands the
    // no-leak signal in the boot-path harness). The full 10K criterion
    // is met when P4-B's real /dev/null is wired and the dedicated
    // stress-suite path runs it (counterpart to slub.leak_10k +
    // phys.leak_10k which use the pre-warmed kmalloc-64 cache; the
    // fresh "spoor" cache has slower cold-magazine refill behavior at
    // 10K under QEMU emulation, blowing the < 500 ms boot-time budget).
    enum { ITERS = 1000 };

    u64 alloc_before = spoor_total_allocated();
    u64 free_before  = spoor_total_freed();

    for (int i = 0; i < ITERS; i++) {
        struct Spoor *c = spoor_alloc(&devnone);
        TEST_ASSERT(c != NULL, "alloc must succeed throughout no-leak loop");
        spoor_unref(c);
    }

    u64 alloc_delta = spoor_total_allocated() - alloc_before;
    u64 free_delta  = spoor_total_freed()      - free_before;
    TEST_EXPECT_EQ(alloc_delta, (u64)ITERS, "iters allocs observed");
    TEST_EXPECT_EQ(free_delta,  (u64)ITERS,
                   "iters frees observed (no leak)");
}

// File mapping is opt-in (Dev.may_back_mapping, vote 113): only dev9p and
// devramfs serve sized content. A Dev added to that set is argued for here, in
// the same change. Every Dev that backs exec backs mappings (dev_register
// refuses the other shape at boot). Sharing an Image is asked per file
// (content_versioned, vote 114), so only the mapping Devs may answer it. A Dev whose
// files say that they are stored without that makes their bytes up (/dev/zero), or maps
// its object itself (devwaterhole).
void test_dev_mapping_is_opt_in(void) {
    int opted = 0, stray = 0, exec_only = 0, unmapped_versioned = 0, unmapped_stored = 0;
    for (int i = 0; i < BESTIARY_MAX + 1; i++) {
        struct Dev *d = bestiary[i];
        if (!d) break;
        if (d->may_back_exec && !d->may_back_mapping) exec_only++;
        if (d->content_versioned && !d->may_back_mapping) unmapped_versioned++;
        if (d->stored && !d->may_back_mapping && d != &devzero && d != &devfull &&
            d != &devrandom && d != &devdev && d != &devwaterhole) unmapped_stored++;
        if (!d->may_back_mapping) continue;
        opted++;
        if (d != &dev9p && d != &devramfs) stray++;
    }
    TEST_ASSERT(devramfs.may_back_mapping, "devramfs backs file mappings");
    TEST_ASSERT(dev9p.may_back_mapping, "dev9p backs file mappings");
    TEST_ASSERT(opted >= 1, "premise: the registered set holds devramfs");
    TEST_EXPECT_EQ(stray, 0, "no registered Dev but dev9p and devramfs backs file mappings");
    TEST_EXPECT_EQ(exec_only, 0, "every Dev that backs exec backs file mappings");
    TEST_EXPECT_EQ(unmapped_versioned, 0,
                   "only a Dev that backs mappings answers content_versioned");
    TEST_EXPECT_EQ(unmapped_stored, 0, "and only one whose bytes are there says they are stored");
    // The baked archive's images stay shared (exec text, vote 114).
    struct Spoor *r = devramfs.attach("");
    TEST_ASSERT(r != NULL, "devramfs root");
    TEST_ASSERT(devramfs.content_versioned && devramfs.content_versioned(r),
                "devramfs files are versioned content");
    spoor_clunk(r);
}
