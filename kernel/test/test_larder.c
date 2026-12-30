// Larder tests (L1c -- the guest FS cache substrate + attr sub-cache; I-38).
// The attr cache maps to specs/fs_cache.tla:
//   serve HIT      = Read          (serve a valid entry without an RPC)
//   install        = Open/Refetch  (install fresh {attr, cvers}, gen-guarded)
//   invalidate     = OwnWrite      (drop + bump gen, write-through)
//   gen guard      = the atomic-Open realization (the populate-after-invalidate
//                    resurrection close -- larder.h note (2))
//   eviction/bound = Bounded (I-32 / I-38)

#include "test.h"

#include <thylacine/larder.h>
#include <thylacine/types.h>

#include "../../arch/arm64/gic.h"
#include "../../mm/phys.h"
#include <thylacine/image.h>   // image_cache_evict_idle_for_test
#include <thylacine/sched.h>
#include <thylacine/smp.h>
#include <thylacine/thread.h>

// struct larder is now small (pointers + counters): all three sub-cache arrays are
// HEAP + lazy (attr 4096 / dentry 4096 / page 32768 entries; the page BUFFERS too),
// allocated on first install -- file scope, not stack.
static struct larder g_larder;

// Destroy-then-init between tests: all three sub-cache arrays are heap + lazy
// (the FID-LIFECYCLE re-size), so a bare re-init would leak the prior test's
// arrays. Destroy guards NULL, so the first call (boot-zeroed g_larder) no-ops.
static void larder_reset(void) {
    larder_destroy(&g_larder);
    larder_init(&g_larder);
}
// Page-sized scratch (the 16 KiB kstack won't hold two 4 KiB frames per test).
static u8 g_pgsrc[LARDER_PAGE_SIZE];
static u8 g_pgout[LARDER_PAGE_SIZE];

static void fill_pattern(u8 *b, u32 n, u8 seed) {
    for (u32 i = 0; i < n; i++) b[i] = (u8)((u32)seed + i);
}
static bool bytes_eq(const u8 *a, const u8 *b, u32 n) {
    for (u32 i = 0; i < n; i++) if (a[i] != b[i]) return false;
    return true;
}

// Build a t_stat whose `mode` is a distinct marker so a serve round-trips it.
static struct t_stat mk_stat(u32 mode_marker) {
    struct t_stat s;
    for (size_t i = 0; i < sizeof(s); i++) ((u8 *)&s)[i] = 0;
    s.mode = mode_marker;
    return s;
}

static size_t nlen(const char *s) { size_t n = 0; while (s[n]) n++; return n; }

// Install a positive dentry (parent, name) -> child AND the child's attr, so a
// positive serve round-trips (the serve reads the reply attr from the attr
// sub-cache). Neither install bumps gen, so one snapshot covers both.
static void put_pos(u64 parent, const char *name, u64 child, u32 mode) {
    u64 seq = larder_gen_snapshot(&g_larder);
    struct t_stat a = mk_stat(mode);
    a.qid_path = child;
    a.qid_vers = 1;
    a.qid_type = 0;
    larder_attr_install(&g_larder, seq, child, /*cvers=*/1, &a, NULL);
    larder_dentry_install(&g_larder, seq, parent, name, nlen(name), child,
                          /*negative=*/false);
}

void test_larder_install_serve(void) {
    larder_reset();
    struct t_stat in = mk_stat(0755);
    u64 seq = larder_gen_snapshot(&g_larder);
    larder_attr_install(&g_larder, seq, /*qid_path=*/5, /*cvers=*/10, &in, NULL);

    struct t_stat out;
    u64 seq0 = 0;
    bool hit = larder_attr_serve(&g_larder, 5, &out, &seq0);
    TEST_ASSERT(hit, "installed entry serves as a hit");
    TEST_EXPECT_EQ(out.mode, 0755u, "served attr round-trips (Read)");
    TEST_EXPECT_EQ(g_larder.attr_hits, 1ull, "one hit counted");
    TEST_EXPECT_EQ(g_larder.attr_installs, 1ull, "one install counted");
}

void test_larder_serve_miss(void) {
    larder_reset();
    struct t_stat out;
    u64 seq0 = 999;   // must be overwritten by the miss
    bool hit = larder_attr_serve(&g_larder, 42, &out, &seq0);
    TEST_ASSERT(!hit, "empty cache misses");
    TEST_EXPECT_EQ(seq0, 0ull, "miss returns the current gen snapshot (0 here)");
    TEST_EXPECT_EQ(g_larder.attr_misses, 1ull, "one miss counted");
}

// An entry knows the generation only of the fetch that installed it: an install
// that did not learn it forgets the old one, so a number never keeps the
// generation of the file that had it before an overwrite.
void test_larder_attr_gen(void) {
    larder_reset();
    struct t_stat in = mk_stat(0644);
    u64 g = 0;
    TEST_ASSERT(!larder_attr_gen(&g_larder, 7, &g), "no entry: unknown");
    u64 known = 0x55;
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &in, &known);
    TEST_ASSERT(larder_attr_gen(&g_larder, 7, &g), "an install that learned it");
    TEST_EXPECT_EQ(g, 0x55ull, "keeps it");
    TEST_ASSERT(!larder_attr_gen(&g_larder, 8, &g), "another number: unknown");
    known = 0x56;
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &in, &known);
    TEST_ASSERT(larder_attr_gen(&g_larder, 7, &g) && g == 0x56, "an overwrite replaces it");
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &in, NULL);
    TEST_ASSERT(!larder_attr_gen(&g_larder, 7, &g), "an install that did not learn it forgets it");
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &in, &known);
    larder_attr_invalidate(&g_larder, 7);
    TEST_ASSERT(!larder_attr_gen(&g_larder, 7, &g), "an invalidate drops it");
}

void test_larder_invalidate(void) {
    larder_reset();
    struct t_stat in = mk_stat(0644);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &in, NULL);

    struct t_stat out;
    u64 seq0 = 0;
    TEST_ASSERT(larder_attr_serve(&g_larder, 7, &out, &seq0), "hit before invalidate");

    larder_attr_invalidate(&g_larder, 7);   // OwnWrite
    TEST_ASSERT(!larder_attr_serve(&g_larder, 7, &out, &seq0),
                "invalidate drops the entry (miss after)");
    TEST_EXPECT_EQ(g_larder.attr_invalidations, 1ull, "one invalidation counted");
}

// The load-bearing SMP property: a populate whose RPC raced an invalidate is
// skipped (the resurrection close). Model: seq captured pre-RPC; an invalidate
// bumps gen; the install with the stale seq is a no-op.
void test_larder_gen_guard_skips_raced_install(void) {
    larder_reset();
    struct t_stat in = mk_stat(0700);

    u64 seq = larder_gen_snapshot(&g_larder);        // "before the RPC"
    larder_attr_invalidate(&g_larder, 8);            // a concurrent own-write on the
                                                     //   SAME key (G4: the guard is
                                                     //   qid-scoped; an unrelated
                                                     //   event admits -- see
                                                     //   test_larder_gen_scope_qid)
    larder_attr_install(&g_larder, seq, 8, 5, &in, NULL);  // "install the now-stale RPC result"

    struct t_stat out;
    u64 seq0 = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 8, &out, &seq0),
                "gen-guard skips an install that raced an invalidate");
    TEST_EXPECT_EQ(g_larder.attr_install_skips, 1ull, "one guard skip counted");

    // A fresh snapshot after the invalidate installs normally.
    u64 seq2 = larder_gen_snapshot(&g_larder);
    larder_attr_install(&g_larder, seq2, 8, 5, &in, NULL);
    TEST_ASSERT(larder_attr_serve(&g_larder, 8, &out, &seq0),
                "a fresh-snapshot install succeeds");
}

// Root's qid.path is 0x0 -- the `valid` bit (not path==0) marks empty, so root
// caches like any other key.
void test_larder_root_qid_zero(void) {
    larder_reset();
    struct t_stat out;
    u64 seq0 = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 0, &out, &seq0),
                "qid.path 0 misses on an empty cache (not a false hit)");

    struct t_stat in = mk_stat(040755);   // a dir mode
    larder_attr_install(&g_larder, seq0, 0, 3, &in, NULL);
    TEST_ASSERT(larder_attr_serve(&g_larder, 0, &out, &seq0),
                "root (qid.path 0) serves after install");
    TEST_EXPECT_EQ(out.mode, 040755u, "root's attr round-trips");
}

// Overwrite (revalidate-by-overwrite): a second install for the same qid.path
// replaces the entry (latest content-version wins), never duplicates it.
void test_larder_overwrite_wins(void) {
    larder_reset();
    struct t_stat a = mk_stat(0111);
    struct t_stat b = mk_stat(0222);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 9, 1, &a, NULL);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 9, 2, &b, NULL);

    struct t_stat out;
    u64 seq0 = 0;
    TEST_ASSERT(larder_attr_serve(&g_larder, 9, &out, &seq0), "hit after overwrite");
    TEST_EXPECT_EQ(out.mode, 0222u, "the latest install wins");

    // Exactly one valid entry for qid 9 (no duplicate slot).
    u32 count9 = 0;
    for (u32 i = 0; i < LARDER_ATTR_ENTRIES; i++)
        if (g_larder.attr[i].valid && g_larder.attr[i].qid_path == 9) count9++;
    TEST_EXPECT_EQ(count9, 1u, "overwrite reuses the slot (no duplicate)");
}

// Bounded (I-32): filling past capacity evicts the LRU victim and never exceeds
// LARDER_ATTR_ENTRIES valid entries.
void test_larder_eviction_bounded(void) {
    larder_reset();
    struct t_stat s = mk_stat(0600);
    // Fill exactly to capacity with qid.paths 0..N-1 (lru order 0 oldest).
    for (u64 k = 0; k < LARDER_ATTR_ENTRIES; k++)
        larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), k, 1, &s, NULL);

    u32 valid = 0;
    for (u32 i = 0; i < LARDER_ATTR_ENTRIES; i++) if (g_larder.attr[i].valid) valid++;
    TEST_EXPECT_EQ(valid, (u32)LARDER_ATTR_ENTRIES, "cache is full at capacity");
    TEST_EXPECT_EQ(g_larder.attr_evictions, 0ull, "no eviction while filling");

    // One more entry evicts the LRU (qid 0 -- installed first, never re-served).
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder),
                        (u64)LARDER_ATTR_ENTRIES, 1, &s, NULL);
    TEST_EXPECT_EQ(g_larder.attr_evictions, 1ull, "one eviction on overflow");

    valid = 0;
    for (u32 i = 0; i < LARDER_ATTR_ENTRIES; i++) if (g_larder.attr[i].valid) valid++;
    TEST_EXPECT_EQ(valid, (u32)LARDER_ATTR_ENTRIES, "still bounded at capacity");

    struct t_stat out;
    u64 seq0 = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 0, &out, &seq0),
                "the LRU victim (qid 0) was evicted");
    TEST_ASSERT(larder_attr_serve(&g_larder, LARDER_ATTR_ENTRIES, &out, &seq0),
                "the newest entry is present");
}

// -- L1d dentry sub-cache ------------------------------------------------------
//
// Maps to fs_cache.tla's Read + OwnWrite subset (NO Open gate -- a name-binding
// has no content-version to revalidate; the parent's si_cvers does not track a
// dirent change, so own-write invalidation is the sole coherence mechanism).

// Serve (Read): a cached positive dentry + the child's attr resolve a one-hop
// walk RPC-free.
void test_larder_dentry_serve(void) {
    larder_reset();
    put_pos(/*parent=*/100, "foo", /*child=*/200, 0644);

    const char *names[] = {"foo"};
    size_t      lens[]  = {3};
    struct t_stat sts[4];
    int  nres = -1;
    bool miss = true;
    bool ok = larder_walk_serve(&g_larder, 100, names, lens, 1, sts, &nres, &miss, NULL);
    TEST_ASSERT(ok, "cached positive dentry serves the walk");
    TEST_ASSERT(!miss, "positive serve is not a miss");
    TEST_ASSERT(nres == 1, "one component resolved");
    TEST_EXPECT_EQ(sts[0].qid_path, 200ull, "served qid.path is the child");
    TEST_EXPECT_EQ(sts[0].mode, 0644u, "served attr round-trips from the attr cache");
    TEST_EXPECT_EQ(g_larder.dentry_hits, 1ull, "one dentry hit counted");
}

void test_larder_dentry_serve_miss(void) {
    larder_reset();
    const char *names[] = {"foo"};
    size_t      lens[]  = {3};
    struct t_stat sts[4];
    int nres = 7; bool miss = false;
    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, names, lens, 1, sts, &nres, &miss, NULL),
                "empty dentry cache bails to the RPC");
    TEST_EXPECT_EQ(g_larder.dentry_misses, 1ull, "one dentry miss counted");
}

// A NEGATIVE dentry serves the walk-miss RPC-free (the failed-lookup storm win).
void test_larder_dentry_negative(void) {
    larder_reset();
    larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), 100,
                          "nope", 4, 0, /*negative=*/true);
    const char *names[] = {"nope"};
    size_t      lens[]  = {4};
    struct t_stat sts[4];
    int nres = -1; bool miss = false;
    bool ok = larder_walk_serve(&g_larder, 100, names, lens, 1, sts, &nres, &miss, NULL);
    TEST_ASSERT(ok, "negative dentry serves");
    TEST_ASSERT(miss, "negative serve reports a miss");
    TEST_ASSERT(nres == 0, "the walk misses at component 0 (nothing resolved)");
    TEST_EXPECT_EQ(g_larder.dentry_neg_hits, 1ull, "one negative hit counted");
}

// A multi-hop run serves fully when every hop's dentry + attr is cached; the
// chain advances cur = base -> child0 -> child1.
void test_larder_dentry_multi_hop(void) {
    larder_reset();
    put_pos(100, "a", 200, 040755);   // a dir
    put_pos(200, "b", 300, 0644);     // a file under it
    const char *nm[] = {"a", "b"};
    size_t      ln[] = {1, 1};
    struct t_stat sts[4];
    int nres = -1; bool miss = true;
    bool ok = larder_walk_serve(&g_larder, 100, nm, ln, 2, sts, &nres, &miss, NULL);
    TEST_ASSERT(ok && !miss && nres == 2, "two-hop chain serves fully");
    TEST_EXPECT_EQ(sts[0].qid_path, 200ull, "hop 0 -> a (qid 200)");
    TEST_EXPECT_EQ(sts[1].qid_path, 300ull, "hop 1 -> b (qid 300)");
    TEST_EXPECT_EQ(g_larder.dentry_hits, 2ull, "two positive hops counted");
}

// A chain with an uncached intermediate hop bails to the RPC (a partial prefix
// serve cannot skip the whole-run RPC).
void test_larder_dentry_partial_chain_bails(void) {
    larder_reset();
    put_pos(100, "a", 200, 040755);   // hop 0 cached; (200,"b") is NOT
    const char *nm[] = {"a", "b"};
    size_t      ln[] = {1, 1};
    struct t_stat sts[4];
    int nres = -1; bool miss = true;
    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, nm, ln, 2, sts, &nres, &miss, NULL),
                "a chain with an uncached hop bails to the RPC");
}

// A positive dentry whose child attr is NOT cached bails (a served qid must
// carry a coherent attr from the attr sub-cache).
void test_larder_dentry_attr_miss_bails(void) {
    larder_reset();
    larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), 100,
                          "foo", 3, 200, /*negative=*/false);   // no attr(200)
    const char *nm[] = {"foo"};
    size_t      ln[] = {3};
    struct t_stat sts[4];
    int nres = -1; bool miss = true;
    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, nm, ln, 1, sts, &nres, &miss, NULL),
                "a positive dentry without a cached child attr bails to the RPC");
}

// THE GROUND-TRUTH CORE: own-write invalidation is the SOLE dentry coherence
// mechanism. A create in a directory (which does NOT bump the parent's si_cvers
// in Stratum) must drop the parent's cached dentries -- else a stale NEGATIVE
// entry would serve ENOENT for the now-existing file. Non-vacuous (fails if
// invalidate-parent does not drop the negative).
void test_larder_dentry_invalidate_name(void) {
    larder_reset();
    larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), 100,
                          "foo", 3, 0, /*negative=*/true);   // "foo" absent in 100
    put_pos(100, "bar", 200, 0644);                          // "bar" -> 200 in 100

    const char *nf[] = {"foo"}; size_t lf[] = {3};
    const char *nb[] = {"bar"}; size_t lb[] = {3};
    struct t_stat sts[4]; int nres; bool miss;

    TEST_ASSERT(larder_walk_serve(&g_larder, 100, nf, lf, 1, sts, &nres, &miss, NULL) &&
                miss && nres == 0, "negative 'foo' serves the miss before the create");
    TEST_ASSERT(larder_walk_serve(&g_larder, 100, nb, lb, 1, sts, &nres, &miss, NULL) &&
                !miss && nres == 1, "positive 'bar' serves the hit before the create");

    // A create of "foo" in dir 100 (own-write on exactly (100,"foo")): drop ONLY
    // that binding. The "bar" sibling MUST survive -- the whole point of the L1d
    // narrowing (a whole-parent drop would evict it and force a needless re-walk,
    // the cold-band wga thrash). This assertion FAILS on the old whole-parent code.
    larder_dentry_invalidate_name(&g_larder, 100, "foo", 3);

    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, nf, lf, 1, sts, &nres, &miss, NULL),
                "invalidate-name drops the stale NEGATIVE 'foo' (no ENOENT for a new file)");
    TEST_ASSERT(larder_walk_serve(&g_larder, 100, nb, lb, 1, sts, &nres, &miss, NULL) &&
                !miss && nres == 1,
                "invalidate-name PRESERVES the 'bar' sibling (the narrowing)");
    // The child's attr survives -- invalidate-name drops only the named dentry.
    struct t_stat out; u64 s0 = 0;
    TEST_ASSERT(larder_attr_serve(&g_larder, 200, &out, &s0),
                "invalidate-name leaves the child's attr (dentry-only drop)");
    TEST_ASSERT(g_larder.dentry_invalidations >= 1ull, "the named dentry dropped");
}

// The gen guard covers dentry populates: an install whose RPC raced an
// invalidate-parent (which bumps the shared gen) is skipped.
void test_larder_dentry_gen_guard(void) {
    larder_reset();
    u64 seq = larder_gen_snapshot(&g_larder);               // "before the RPC"
    larder_dentry_invalidate_name(&g_larder, 100, "x", 1);  // a concurrent own-write
                                                            //   under the SAME parent
                                                            //   (G4: the dentry guard
                                                            //   keys on the parent)
    larder_dentry_install(&g_larder, seq, 100, "foo", 3, 200, false);  // stale install

    const char *nf[] = {"foo"}; size_t lf[] = {3};
    struct t_stat sts[4]; int nres; bool miss;
    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, nf, lf, 1, sts, &nres, &miss, NULL),
                "gen-guard skips a dentry install that raced an invalidate");
    TEST_EXPECT_EQ(g_larder.dentry_install_skips, 1ull, "one dentry guard skip counted");
}

// A component longer than LARDER_DENTRY_NAME_MAX is not cached (fail-safe to the
// RPC) -- neither installed nor matched.
void test_larder_dentry_name_too_long(void) {
    larder_reset();
    char longname[LARDER_DENTRY_NAME_MAX + 8];
    for (size_t i = 0; i < sizeof(longname); i++) longname[i] = 'x';
    larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), 100,
                          longname, LARDER_DENTRY_NAME_MAX + 1, 200, false);
    u32 cnt = 0;
    if (g_larder.dentry)   // heap + lazy: a declined install allocates nothing
        for (u32 i = 0; i < LARDER_DENTRY_ENTRIES; i++)
            if (g_larder.dentry[i].valid) cnt++;
    TEST_EXPECT_EQ(cnt, 0u, "a too-long component is not cached");
}

// Bounded (I-32): filling past capacity evicts LRU victims; never exceeds
// LARDER_DENTRY_ENTRIES valid entries.
void test_larder_dentry_bounded(void) {
    larder_reset();
    for (u64 k = 0; k < (u64)LARDER_DENTRY_ENTRIES + 8u; k++)
        larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder),
                              /*parent=*/k, "x", 1, /*child=*/k + 1, false);
    u32 valid = 0;
    for (u32 i = 0; i < LARDER_DENTRY_ENTRIES; i++)
        if (g_larder.dentry[i].valid) valid++;
    TEST_EXPECT_EQ(valid, (u32)LARDER_DENTRY_ENTRIES, "dentry cache bounded at capacity");
    TEST_ASSERT(g_larder.dentry_evictions >= 8ull, "evictions fired on overflow");
}

// -- L1e page sub-cache ---------------------------------------------------------
//
// Maps to fs_cache.tla's Read + Open + OwnWrite on content tokens keyed
// (qid.path, page_index): serve = Read (cvers-gated), install = Open/Refetch
// (gen-guarded), invalidate = OwnWrite (drop + bump gen). Each test that
// installs pages calls larder_destroy at the end to free the lazily-allocated
// buffers (larder_init on the next test zeroes the slot pointers, so a prior
// buffer must be freed first -- production never re-inits a used larder).

// Install a full page, serve it whole -- the bytes round-trip (fs_cache.tla Read).
void test_larder_page_serve(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x11);
    u64 seq = larder_gen_snapshot(&g_larder);
    larder_page_install(&g_larder, seq, /*qid=*/7, /*page=*/3, /*cvers=*/5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    u64 s0 = 0;
    u32 got = larder_page_serve(&g_larder, 7, 3, /*page_off=*/0, LARDER_PAGE_SIZE,
                                /*want_cvers=*/5, g_pgout, &s0);
    TEST_EXPECT_EQ(got, (u32)LARDER_PAGE_SIZE, "page serve returns the full page");
    TEST_ASSERT(bytes_eq(g_pgout, g_pgsrc, LARDER_PAGE_SIZE),
                "page serve returns the cached bytes verbatim");
    TEST_EXPECT_EQ(g_larder.page_hits, 1ull, "one page hit counted");
    larder_destroy(&g_larder);
}

// A miss returns 0 and hands back the gen snapshot for the populate guard.
void test_larder_page_serve_miss(void) {
    larder_reset();
    u64 s0 = 999;
    u32 got = larder_page_serve(&g_larder, 7, 3, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0);
    TEST_EXPECT_EQ(got, 0u, "an empty page cache misses");
    TEST_EXPECT_EQ(s0, g_larder.gen, "miss returns the current gen for the guard");
    TEST_EXPECT_EQ(g_larder.page_misses, 1ull, "one page miss counted");
}

// A serve within a page honors page_off + `want`: offset 100, want 200 -> the 200
// bytes starting at src[100].
void test_larder_page_offset(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x40);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 3, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    u64 s0 = 0;
    u32 got = larder_page_serve(&g_larder, 7, 3, /*page_off=*/100, /*want=*/200,
                                5, g_pgout, &s0);
    TEST_EXPECT_EQ(got, 200u, "an offset serve returns `want` bytes");
    TEST_ASSERT(bytes_eq(g_pgout, g_pgsrc + 100, 200),
                "an offset serve returns bytes from page_off");
    larder_destroy(&g_larder);
}

// The cvers gate (the close-to-open Open discipline): a page fetched at cvers 5 is
// NOT served to a reader whose fid version is 6 (a cross-open external write); it
// IS served at 5. (Within one client, own-write invalidation is the primary gate;
// cvers catches the cross-open change.)
void test_larder_page_cvers_mismatch(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x22);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 3,
                        /*cvers=*/5, g_pgsrc, LARDER_PAGE_SIZE);
    u64 s0 = 0;
    u32 stale = larder_page_serve(&g_larder, 7, 3, 0, LARDER_PAGE_SIZE,
                                  /*want_cvers=*/6, g_pgout, &s0);
    TEST_EXPECT_EQ(stale, 0u, "a cvers mismatch misses (cross-open write)");
    u32 fresh = larder_page_serve(&g_larder, 7, 3, 0, LARDER_PAGE_SIZE,
                                  /*want_cvers=*/5, g_pgout, &s0);
    TEST_EXPECT_EQ(fresh, (u32)LARDER_PAGE_SIZE, "the matching cvers serves");
    larder_destroy(&g_larder);
}

// A partial (small-file / EOF) page: valid_len 100. A serve within [0,100) returns
// up to valid_len (clamped); a serve AT/PAST valid_len misses (the caller refetches
// -- sound without an EOF determination). No hole is ever served.
void test_larder_page_partial(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x55);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, /*len=*/100);
    u64 s0 = 0;
    // off 50, want 200 -> only 50 bytes (valid_len - page_off), from src[50].
    u32 mid = larder_page_serve(&g_larder, 7, 0, /*page_off=*/50, /*want=*/200,
                                5, g_pgout, &s0);
    TEST_EXPECT_EQ(mid, 50u, "a partial page serves only up to valid_len");
    TEST_ASSERT(bytes_eq(g_pgout, g_pgsrc + 50, 50), "partial serve bytes correct");
    // off 0, want the whole page -> clamped to valid_len (100).
    u32 whole = larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0);
    TEST_EXPECT_EQ(whole, 100u, "a whole-page want clamps to valid_len");
    // off AT valid_len -> miss (past the known content).
    u32 past = larder_page_serve(&g_larder, 7, 0, /*page_off=*/100, 8, 5, g_pgout, &s0);
    TEST_EXPECT_EQ(past, 0u, "a serve at/past valid_len misses");
    larder_destroy(&g_larder);
}

// OwnWrite: invalidate(qid_path) drops every page of the file + bumps gen.
void test_larder_page_invalidate(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x33);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    u64 gen_before = g_larder.gen;
    larder_page_invalidate(&g_larder, /*qid=*/7);
    TEST_ASSERT(g_larder.gen > gen_before, "invalidate bumps gen");
    u64 s0 = 0;
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   0u, "page 0 dropped by own-write invalidate");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 1, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   0u, "page 1 dropped by own-write invalidate");
    larder_destroy(&g_larder);
}

// The F3 O(pages-of-file) invalidate (task #29): the page_qhash secondary index drops
// EVERY page of the written file and NO page of any OTHER file, and re-uses the freed
// slots cleanly (the qhash unlink kept the "in qhash IFF in page_hash" invariant).
void test_larder_page_invalidate_multifile(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x55);
    // File A (qid 7): pages 0,1,2.  File B (qid 8): pages 0,1.  Interleaved installs so
    // A's pages are NOT contiguous in the entry array (exercises the qbucket chain walk).
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5, g_pgsrc, LARDER_PAGE_SIZE);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 8, 0, 5, g_pgsrc, LARDER_PAGE_SIZE);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, 5, g_pgsrc, LARDER_PAGE_SIZE);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 8, 1, 5, g_pgsrc, LARDER_PAGE_SIZE);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 2, 5, g_pgsrc, LARDER_PAGE_SIZE);
    u64 inv_before = g_larder.page_invalidations;
    larder_page_invalidate(&g_larder, /*qid=*/7);
    // Exactly file A's 3 pages dropped -- the qbucket walk found ALL of A and ONLY A.
    TEST_EXPECT_EQ(g_larder.page_invalidations - inv_before, 3ull,
                   "invalidate dropped exactly file A's 3 pages");
    u64 s0 = 0;
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0), 0u, "A page 0 dropped");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 1, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0), 0u, "A page 1 dropped");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 2, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0), 0u, "A page 2 dropped");
    // File B UNTOUCHED -- the qid_path discrimination (the correctness the qbucket must keep).
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 8, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   LARDER_PAGE_SIZE, "B page 0 survives A's invalidate");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 8, 1, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   LARDER_PAGE_SIZE, "B page 1 survives A's invalidate");
    // A's freed slots re-install cleanly (proves the qhash unlink kept the invariant so a
    // CLOCK/free-cursor reuse of an invalidated slot re-links both indexes correctly).
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 6, g_pgsrc, LARDER_PAGE_SIZE);
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 6, g_pgout, &s0),
                   LARDER_PAGE_SIZE, "A page 0 re-installs cleanly after invalidate");
    // ...and the re-installed page is reachable through the QBUCKET (not just page_hash):
    // invalidate again must find + drop it (a re-link into page_hash but NOT page_qhash
    // would pass the serve above yet leak here -- the qhash-relink coverage, audit F3).
    u64 inv2 = g_larder.page_invalidations;
    larder_page_invalidate(&g_larder, /*qid=*/7);
    TEST_EXPECT_EQ(g_larder.page_invalidations - inv2, 1ull,
                   "the re-installed page is in the qbucket (invalidate drops it)");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 6, g_pgout, &s0),
                   0u, "re-installed A page 0 dropped by the second invalidate");
    larder_destroy(&g_larder);
}

// The gen guard (the atomic-Open realization): an invalidate that raced the read
// (gen changed since the seq0 snapshot) skips the install -- the resurrection close.
void test_larder_page_gen_guard(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x44);
    u64 seq = larder_gen_snapshot(&g_larder);        // snapshot BEFORE the "read"
    larder_page_invalidate(&g_larder, 7);            // races on the SAME file (G4:
                                                     //   the guard is qid-scoped)
    larder_page_install(&g_larder, seq, 7, 0, 5, g_pgsrc, LARDER_PAGE_SIZE);
    u64 s0 = 0;
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   0u, "the raced install is skipped (gen guard)");
    TEST_EXPECT_EQ(g_larder.page_install_skips, 1ull, "one page install skip counted");
    larder_destroy(&g_larder);
}

// B1-audit F1 regression: the pages-snapshot GEN WITNESS. A stale-fid
// repopulate between a caller's coverage decision and its snapshot copy
// re-satisfies coverage at the OLD cvers with post-write bytes; the witness
// (seq0 captured before the decision, checked under the snapshot's lock
// hold) fails the snapshot closed on ANY intervening invalidate.
void test_larder_pages_snapshot_gen_witness(void) {
    u8 *snap = test_scratch(LARDER_PAGE_SIZE);
    if (!snap) return;
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x5A);
    // A fully-covered one-page file (qid 7, cvers 5).
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);

    // Fresh witness -> the snapshot serves.
    u64 seq_ok = larder_gen_snapshot(&g_larder);
    TEST_ASSERT(larder_pages_snapshot(&g_larder, 7, 5, LARDER_PAGE_SIZE, snap,
                                      seq_ok),
                "fresh witness -> snapshot serves");
    TEST_ASSERT(bytes_eq(snap, g_pgsrc, LARDER_PAGE_SIZE), "snapshot bytes");

    // The F1 interleave: capture the witness, then an own-write invalidate of
    // THIS file (G4 scoped the witness to the snapshot's qid -- an unrelated
    // file's event no longer fails it) + a stale-tagged repopulate land before
    // the copy. The coverage alone would pass (the page is back at cvers 5);
    // the witness must fail it.
    u64 seq_stale = larder_gen_snapshot(&g_larder);
    larder_page_invalidate(&g_larder, 7);                 // the own-write drop
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);       // the stale-fid repopulate
    TEST_ASSERT(larder_pages_cover(&g_larder, 7, 5, LARDER_PAGE_SIZE),
                "coverage alone re-satisfied (the F1 hole)");
    TEST_ASSERT(!larder_pages_snapshot(&g_larder, 7, 5, LARDER_PAGE_SIZE, snap,
                                       seq_stale),
                "stale witness -> snapshot FAILS closed (the F1 fix)");

    // A fresh re-capture serves again (the fallback path's next attempt).
    TEST_ASSERT(larder_pages_snapshot(&g_larder, 7, 5, LARDER_PAGE_SIZE, snap,
                                      larder_gen_snapshot(&g_larder)),
                "fresh re-capture serves");
    larder_destroy(&g_larder);
}

// Overwrite (revalidate-by-overwrite): re-installing (qid,page) replaces the bytes
// in place (the buffer is reused, no leak).
void test_larder_page_overwrite(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0xA0);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 3, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0xB0);   // new content, same key
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 3, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    u64 s0 = 0;
    u32 got = larder_page_serve(&g_larder, 7, 3, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0);
    TEST_EXPECT_EQ(got, (u32)LARDER_PAGE_SIZE, "overwrite serves");
    TEST_ASSERT(bytes_eq(g_pgout, g_pgsrc, LARDER_PAGE_SIZE),
                "overwrite replaces the cached bytes");
    larder_destroy(&g_larder);
}

// Bounded (I-32): filling past LARDER_PAGE_ENTRIES evicts LRU victims; the last
// page installed is present, an early one evicted; valid slots never exceed
// capacity. Then destroy frees the buffers.
void test_larder_page_bounded(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x01);
    u32 over = LARDER_PAGE_ENTRIES + 50u;
    for (u32 k = 0; k < over; k++)
        larder_page_install(&g_larder, larder_gen_snapshot(&g_larder),
                            /*qid=*/7, /*page=*/k, /*cvers=*/5, g_pgsrc, 64);
    u32 valid = 0;
    for (u32 i = 0; i < LARDER_PAGE_ENTRIES; i++)
        if (g_larder.page[i].valid) valid++;
    TEST_EXPECT_EQ(valid, (u32)LARDER_PAGE_ENTRIES, "page cache bounded at capacity");
    TEST_ASSERT(larder_pages_whole_for_test(&g_larder), "and the full table is whole");
    TEST_ASSERT(g_larder.page_evictions >= 50ull, "evictions fired on overflow");
    u64 s0 = 0;
    TEST_ASSERT(larder_page_serve(&g_larder, 7, over - 1, 0, 64, 5, g_pgout, &s0) == 64u,
                "the most-recent page is present");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, 64, 5, g_pgout, &s0), 0u,
                   "an early page was evicted (LRU)");
    larder_destroy(&g_larder);
}

// destroy frees the buffers + drops the entries: a serve after destroy misses.
void test_larder_page_destroy_frees(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x77);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    larder_destroy(&g_larder);
    u64 s0 = 0;
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   0u, "destroy drops the page (serve misses)");
    // A fresh init + install after destroy still works (buffers re-alloc lazily).
    larder_reset();
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 5,
                        g_pgsrc, LARDER_PAGE_SIZE);
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 5, g_pgout, &s0),
                   (u32)LARDER_PAGE_SIZE, "re-init + install after destroy works");
    larder_destroy(&g_larder);
}

// -- G3 + G4 (term-4) ------------------------------------------------------------

// G3: a parent-dir DOWNGRADE keeps the perm-servable core. A downgraded attr
// misses attr_serve + fresh_size (their consumers read the staled size/times)
// but still serves a resolver INTERMEDIATE hop (the X-check reads mode/uid/gid
// + the immutable qid fields); a downgraded LEAF bails to the RPC; a full
// install upgrades it back. Non-vacuous: with downgrade == invalidate (the
// pre-G3 call sites) the mid-hop walk serve fails on the attr miss.
void test_larder_attr_downgrade_perm_only(void) {
    larder_reset();
    put_pos(100, "d", 200, 040755);   // the dir (the mid hop)
    put_pos(200, "f", 300, 0644);     // the leaf under it

    const char *names[] = {"d", "f"};
    size_t      lens[]  = {1, 1};
    struct t_stat sts[4];
    int nres = -1; bool miss = true;
    TEST_ASSERT(larder_walk_serve(&g_larder, 100, names, lens, 2, sts, &nres, &miss, NULL),
                "baseline 2-hop serve");

    larder_attr_downgrade(&g_larder, 200);
    TEST_EXPECT_EQ(g_larder.attr_downgrades, 1ull, "one downgrade counted");

    struct t_stat out; u64 s0 = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 200, &out, &s0),
                "downgraded attr misses the stat serve");
    u64 sz = 0;
    TEST_ASSERT(!larder_attr_fresh_size(&g_larder, 200, 1, &sz),
                "downgraded attr misses fresh_size");

    nres = -1; miss = true;
    TEST_ASSERT(larder_walk_serve(&g_larder, 100, names, lens, 2, sts, &nres, &miss, NULL),
                "downgraded dir still serves as the MID hop");
    TEST_ASSERT(!miss, "full positive run (not a cached miss)");
    TEST_EXPECT_EQ(nres, 2, "both hops resolved");
    TEST_EXPECT_EQ(sts[0].mode, 040755u, "mid-hop perm core served");

    const char *ln[] = {"d"}; size_t ll[] = {1};
    TEST_ASSERT(!larder_walk_serve(&g_larder, 100, ln, ll, 1, sts, &nres, &miss, NULL),
                "downgraded dir as the LEAF bails to the RPC");

    struct t_stat fresh = mk_stat(040755);
    fresh.qid_path = 200; fresh.qid_vers = 2; fresh.qid_type = 0;
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 200, 2, &fresh, NULL);
    TEST_ASSERT(larder_attr_serve(&g_larder, 200, &out, &s0),
                "a full install upgrades the downgraded entry");
}

// G3 x G4: the downgrade IS an invalidation to the gen guard -- a full populate
// of the SAME dir whose RPC raced the downgrade skips (it observed the
// pre-mutation times, the resurrection class), while the perm core stays
// mid-hop-servable throughout.
void test_larder_downgrade_guards_raced_populate(void) {
    larder_reset();
    struct t_stat in = mk_stat(040755);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 200, 1, &in, NULL);

    u64 seq0 = larder_gen_snapshot(&g_larder);   // a populate's pre-RPC snapshot
    larder_attr_downgrade(&g_larder, 200);       // the mutation lands mid-RPC
    larder_attr_install(&g_larder, seq0, 200, 1, &in, NULL);   // the raced stale install
    struct t_stat out; u64 s0 = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 200, &out, &s0),
                "a raced full populate of the downgraded dir is skipped");
    TEST_EXPECT_EQ(g_larder.attr_install_skips, 1ull, "guard skip counted");
}

// A forget is one store, whatever the cache holds: nothing from before it serves,
// no fill from before it installs, and its slots are free for the next fills.
void test_larder_forget_all(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x31);
    struct t_stat a = mk_stat(0111);
    struct t_stat b = mk_stat(0222);
    for (u64 k = 0; k < LARDER_ATTR_ENTRIES; k++)
        larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), k, 1, &a, NULL);
    for (u64 k = 0; k < LARDER_DENTRY_ENTRIES; k++)
        larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), k, "n", 1,
                              k + 1, /*negative=*/false);
    for (u32 k = 0; k < 64u; k++)
        larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), /*qid=*/7, k,
                            /*cvers=*/5, g_pgsrc, 64);

    struct t_stat out; u64 s0 = 0, child = 0;
    TEST_ASSERT(larder_attr_serve(&g_larder, 3, &out, &s0), "an attr serves before");
    TEST_ASSERT(larder_dentry_lookup(&g_larder, 3, "n", 1, &child), "a dentry serves before");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 3, 0, 64, 5, g_pgout, &s0), 64u,
                   "a page serves before");

    u64 seq0 = larder_gen_snapshot(&g_larder);
    u64 ep0  = larder_epoch(&g_larder);
    larder_forget_all(&g_larder);
    TEST_EXPECT_EQ(larder_epoch(&g_larder), ep0 + 1, "the epoch moved");
    TEST_EXPECT_EQ(g_larder.forgets, 1ull, "one forget counted");

    TEST_ASSERT(!larder_attr_serve(&g_larder, 3, &out, &s0), "no attr serves after");
    TEST_ASSERT(!larder_dentry_lookup(&g_larder, 3, "n", 1, &child), "no dentry serves after");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 3, 0, 64, 5, g_pgout, &s0), 0u,
                   "no page serves after");

    // A fill read before it: refused, for every kind.
    larder_attr_install(&g_larder, seq0, 3, 1, &a, NULL);
    larder_dentry_install(&g_larder, seq0, 3, "n", 1, 4, false);
    larder_page_install(&g_larder, seq0, 7, 3, 5, g_pgsrc, 64);
    TEST_ASSERT(!larder_attr_serve(&g_larder, 3, &out, &s0), "an old attr fill installs nothing");
    TEST_ASSERT(!larder_dentry_lookup(&g_larder, 3, "n", 1, &child),
                "an old dentry fill installs nothing");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 3, 0, 64, 5, g_pgout, &s0), 0u,
                   "an old page fill installs nothing");

    // A fresh fill of the same key, on its old slot.
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 3, 1, &b, NULL);
    TEST_ASSERT(larder_attr_serve(&g_larder, 3, &out, &s0), "a new attr fill serves");
    TEST_EXPECT_EQ(out.mode, 0222u, "the new one");

    // The table refills in full, on forgotten slots: CLOCK takes them before any
    // live entry, so nothing counts as evicted and the first fill survives.
    u64 ae = g_larder.attr_evictions, de = g_larder.dentry_evictions;
    for (u64 k = 1000; k < 1000 + LARDER_ATTR_ENTRIES - 1; k++)
        larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), k, 1, &a, NULL);
    for (u64 k = 10000; k < 10000 + LARDER_DENTRY_ENTRIES; k++)
        larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), k, "n", 1,
                              k + 1, false);
    TEST_EXPECT_EQ(g_larder.attr_evictions, ae, "no live attr was evicted");
    TEST_EXPECT_EQ(g_larder.dentry_evictions, de, "no live dentry was evicted");
    TEST_ASSERT(larder_attr_serve(&g_larder, 3, &out, &s0), "the new attr still serves");

    // Dropping a file whose pages were forgotten counts nothing: they had gone.
    // Then filling one of them again.
    u64 pi = g_larder.page_invalidations;
    larder_page_invalidate(&g_larder, 7);
    TEST_EXPECT_EQ(g_larder.page_invalidations, pi, "no live page was dropped");
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 3, 5, g_pgsrc, 64);
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 3, 0, 64, 5, g_pgout, &s0), 64u,
                   "a page fills again");

    // A client's own write after a forget serves as it did before one.
    larder_page_install_own(&g_larder, 8, 0, 0, g_pgsrc, 64);
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 8, 0, 0, 64, 99, g_pgout, &s0), 64u,
                   "an own page serves");
    larder_destroy(&g_larder);
}

// A key holds one slot across forgets, so a session that forgets in a loop cannot
// build a chain out of one file's fills.
void test_larder_forget_one_slot_per_key(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x41);
    struct t_stat a = mk_stat(0111);
    for (u32 round = 0; round < 8u; round++) {
        u64 seq0 = larder_gen_snapshot(&g_larder);
        larder_attr_install(&g_larder, seq0, 3, 1, &a, NULL);
        larder_dentry_install(&g_larder, seq0, 3, "n", 1, 4, false);
        larder_page_install(&g_larder, seq0, 7, 3, 5, g_pgsrc, 64);
        larder_page_install_own(&g_larder, 8, 0, 0, g_pgsrc, 64);
        larder_forget_all(&g_larder);
    }
    TEST_EXPECT_EQ(g_larder.attr_used, 1u, "one attr slot");
    TEST_EXPECT_EQ(g_larder.dentry_used, 1u, "one dentry slot");
    TEST_EXPECT_EQ(g_larder.page_used, 2u, "one slot for each page");

    struct t_stat out; u64 s0 = 0, child = 0;
    TEST_ASSERT(!larder_attr_serve(&g_larder, 3, &out, &s0), "the last forget still holds");
    u64 seq0 = larder_gen_snapshot(&g_larder);
    larder_attr_install(&g_larder, seq0, 3, 1, &a, NULL);
    larder_dentry_install(&g_larder, seq0, 3, "n", 1, 4, false);
    larder_page_install(&g_larder, seq0, 7, 3, 5, g_pgsrc, 64);
    TEST_ASSERT(larder_attr_serve(&g_larder, 3, &out, &s0), "an attr on its old slot serves");
    TEST_ASSERT(larder_dentry_lookup(&g_larder, 3, "n", 1, &child), "a dentry too");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 3, 0, 64, 5, g_pgout, &s0), 64u, "a page too");
    larder_destroy(&g_larder);
}

// A full page table, forgotten, refills under other keys: CLOCK takes the forgotten
// slots and unlinks them from both indexes. Nothing counts as evicted until the
// table is full of live pages again.
void test_larder_forget_full_page_table(void) {
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 0x51);
    for (u32 k = 0; k < LARDER_PAGE_ENTRIES; k++)
        larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, k, 5, g_pgsrc, 64);
    TEST_EXPECT_EQ(g_larder.page_evictions, 0ull, "the table filled with no eviction");
    larder_forget_all(&g_larder);
    for (u32 k = 0; k < LARDER_PAGE_ENTRIES; k++)
        larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 9, k, 5, g_pgsrc, 64);
    TEST_EXPECT_EQ(g_larder.page_evictions, 0ull, "no live page was evicted");
    TEST_ASSERT(larder_pages_whole_for_test(&g_larder), "and the table is whole");
    u64 s0 = 0;
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 9, 0, 0, 64, 5, g_pgout, &s0), 64u,
                   "the first refill survives");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 9, LARDER_PAGE_ENTRIES - 1u, 0, 64, 5,
                                     g_pgout, &s0), 64u, "and the last");
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 7, 0, 0, 64, 5, g_pgout, &s0), 0u,
                   "the old file serves nothing");

    // The control: the table is live now, so the next fill evicts one.
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 11, 0, 5, g_pgsrc, 64);
    TEST_EXPECT_EQ(g_larder.page_evictions, 1ull, "a live table evicts");
    larder_destroy(&g_larder);
}

// G4: the populate guard is qid-SCOPED via the invalidation ring log. An
// install whose (seq0, gen] window holds only UNRELATED events proceeds (the
// global gen discarded these fills -- the measured 726-886 lost installs per
// S3 window); an event naming the install's own key still skips (the
// resurrection close); a window wider than the ring fail-safes to skip.
// Non-vacuous: with the global guard (inval_hits := gen != seq0) leg (a) fails.
void test_larder_gen_scope_qid(void) {
    larder_reset();
    struct t_stat in = mk_stat(0644);
    struct t_stat out; u64 s0 = 0;

    // (a) an unrelated event admits the fill.
    u64 seq0 = larder_gen_snapshot(&g_larder);
    larder_attr_invalidate(&g_larder, 999);         // a different file's event
    larder_attr_install(&g_larder, seq0, 5, 1, &in, NULL);
    TEST_ASSERT(larder_attr_serve(&g_larder, 5, &out, &s0),
                "an unrelated event no longer discards the fill");
    TEST_ASSERT(g_larder.inval_scope_passes >= 1ull, "scope pass counted");

    // (b) an own-key event still skips.
    seq0 = larder_gen_snapshot(&g_larder);
    larder_attr_invalidate(&g_larder, 7);
    larder_attr_install(&g_larder, seq0, 7, 1, &in, NULL);
    TEST_ASSERT(!larder_attr_serve(&g_larder, 7, &out, &s0),
                "an event naming the key still skips the fill");

    // (c) the page install shares the ring: an unrelated file's page event
    //     admits this file's page fill.
    fill_pattern(g_pgsrc, 64, 0x21);
    seq0 = larder_gen_snapshot(&g_larder);
    larder_page_invalidate(&g_larder, 999);
    larder_page_install(&g_larder, seq0, 5, 0, 1, g_pgsrc, 64);
    TEST_EXPECT_EQ(larder_page_serve(&g_larder, 5, 0, 0, 64, 1, g_pgout, &s0),
                   64u, "an unrelated page event admits the page fill");

    // (d) a window wider than the ring fail-safes to skip (evidence lost).
    seq0 = larder_gen_snapshot(&g_larder);
    for (u64 i = 0; i < (u64)LARDER_INVAL_RING + 1u; i++)
        larder_attr_invalidate(&g_larder, 10000 + i);    // all unrelated
    larder_attr_install(&g_larder, seq0, 11, 1, &in, NULL);
    TEST_ASSERT(!larder_attr_serve(&g_larder, 11, &out, &s0),
                "an over-wide window fail-safes to skip");
    larder_destroy(&g_larder);
}

// A skipped attr fill drops the entry already there: the open whose fetch was
// skipped must not be answered with the file as it was before it. Both causes
// of a skip: the evidence lost (a window wider than the ring), and an event
// naming the key, the entry there by then installed after that event.
void test_larder_skipped_fill_drops_the_entry(void) {
    larder_reset();
    struct t_stat older = mk_stat(0644);
    struct t_stat newer = mk_stat(0600);
    struct t_stat out = mk_stat(0);
    u64 s0 = 0;

    // (a) the evidence lost.
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 21, 1, &older, NULL);
    bool had_a = larder_attr_serve(&g_larder, 21, &out, &s0);
    u32 mode_a = out.mode;
    u64 seq0 = larder_gen_snapshot(&g_larder);
    for (u64 i = 0; i < (u64)LARDER_INVAL_RING + 1u; i++)
        larder_attr_invalidate(&g_larder, 30000 + i);    // all unrelated
    u64 skips0 = g_larder.attr_install_skips;
    larder_attr_install(&g_larder, seq0, 21, 2, &newer, NULL);
    u64 skips_a = g_larder.attr_install_skips - skips0;
    out = mk_stat(0);
    bool served_a = larder_attr_serve(&g_larder, 21, &out, &s0);
    u32 served_mode_a = out.mode;

    // (b) an event naming the key, then a fill from after it, then the skip.
    seq0 = larder_gen_snapshot(&g_larder);
    larder_attr_invalidate(&g_larder, 22);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 22, 1, &older, NULL);
    out = mk_stat(0);
    bool had_b = larder_attr_serve(&g_larder, 22, &out, &s0);
    larder_attr_install(&g_larder, seq0, 22, 2, &newer, NULL);
    out = mk_stat(0);
    bool served_b = larder_attr_serve(&g_larder, 22, &out, &s0);
    u32 served_mode_b = out.mode;

    // (c) the control: a fill that is not skipped replaces the entry.
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 23, 1, &older, NULL);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 23, 2, &newer, NULL);
    out = mk_stat(0);
    bool served_c = larder_attr_serve(&g_larder, 23, &out, &s0);
    u32 served_mode_c = out.mode;
    larder_destroy(&g_larder);

    TEST_ASSERT(had_a && mode_a == 0644, "the entry from before the open is served");
    TEST_EXPECT_EQ(skips_a, 1ull, "the over-wide window skips the fill");
    TEST_ASSERT(!served_a, "the skipped fill dropped the entry from before it");
    TEST_EXPECT_EQ((u64)served_mode_a, 0ull, "nothing served for the lost-evidence skip");
    TEST_ASSERT(had_b, "a fill after the key's event is served");
    TEST_ASSERT(!served_b, "a skip for the key's event drops the entry too");
    TEST_EXPECT_EQ((u64)served_mode_b, 0ull, "nothing served for the key's-event skip");
    TEST_ASSERT(served_c, "an unskipped fill is served");
    TEST_EXPECT_EQ((u64)served_mode_c, 0600ull, "the unskipped fill replaced the entry");
}

// One attr, one name and one page of a file, and what a serve of each then says.
struct one_each { bool attr, name, page; };
static struct one_each fill_one_each(void) {
    struct one_each r;
    struct t_stat got;
    u64 seq = 0;
    put_pos(1, "a", 7, 0100644);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 3);
    larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, 1, g_pgsrc, LARDER_PAGE_SIZE);
    r.attr = larder_attr_serve(&g_larder, 7, &got, &seq);
    r.name = g_larder.dentry_installs != 0;
    r.page = larder_page_serve(&g_larder, 7, 0, 0, LARDER_PAGE_SIZE, 1, g_pgout, &seq) == LARDER_PAGE_SIZE &&
             bytes_eq(g_pgsrc, g_pgout, LARDER_PAGE_SIZE);
    return r;
}

// A user's session caches in user pages, all given back; what the pool refuses is not
// cached and nothing else; the system's session caches in the reserve.
void test_larder_a_users_is_user_memory(void) {
    larder_reset();
    larder_use_pool(&g_larder);
    u32 was = capacity_pool_charged();
    struct one_each user = fill_one_each();
    u32 took = capacity_pool_charged() - was;
    larder_destroy(&g_larder);
    u32 left = capacity_pool_charged() - was;

    larder_init(&g_larder);
    larder_use_pool(&g_larder);
    u32 park = capacity_pool_pages() - was;
    capacity_pool_park_for_test(park);
    struct one_each full = fill_one_each();
    u32 over = capacity_pool_charged() - was - park;
    larder_reset();
    struct one_each system = fill_one_each();
    u32 pool = capacity_pool_charged() - was - park;
    capacity_pool_unpark_for_test(park);
    larder_reset();

    u32 tables = (u32)((LARDER_ATTR_ENTRIES * sizeof(struct larder_attr_ent) +
                        LARDER_DENTRY_ENTRIES * sizeof(struct larder_dentry_ent) +
                        LARDER_PAGE_ENTRIES * sizeof(struct larder_page_ent)) / 4096u);
    TEST_ASSERT(user.attr && user.name && user.page, "control: with room it caches all three");
    TEST_ASSERT(took > tables, "the tables and the page are the pool's");
    TEST_EXPECT_EQ(left, 0u, "and go back with the session");
    TEST_ASSERT(!full.attr && !full.name && !full.page && over == 0, "with none left nothing is cached");
    TEST_ASSERT(system.attr && system.name && system.page, "control: the system's own still is");
    TEST_EXPECT_EQ(pool, 0u, "and not in the pool");
}

static void put_page_in(struct larder *l, u64 index) {
    larder_page_install(l, larder_gen_snapshot(l), 7, index, 1, g_pgsrc, LARDER_PAGE_SIZE);
}
static void put_pages(u64 first, u64 n) {
    for (u64 i = first; i < first + n; i++) put_page_in(&g_larder, i);
}
static bool has_page(u64 index) {
    u64 seq = 0;
    return larder_page_serve(&g_larder, 7, index, 0, LARDER_PAGE_SIZE, 1, g_pgout, &seq) == LARDER_PAGE_SIZE &&
           bytes_eq(g_pgsrc, g_pgout, LARDER_PAGE_SIZE);
}
static u64 pages_there(u64 first, u64 n) {
    u64 there = 0;
    for (u64 i = first; i < first + n; i++) there += has_page(i);
    return there;
}
// Fills the pool with somebody else's pages. Idle images are given back before any cached page.
static u32 pool_filled(void) {
    (void)image_cache_evict_idle_for_test();
    u32 park = capacity_pool_pages() - capacity_pool_charged();
    capacity_pool_park_for_test(park);
    return park;
}
// Charges the full pool page by page, as somebody else's allocations would, until `l` has
// `bufs` cached pages left or it refuses.
static u32 press_on(struct larder *l, u32 bufs) {
    u32 n = 0;
    while (l->page_bufs > bufs && capacity_charge(1, false)) n++;
    return n;
}
static u32 press(u32 bufs) { return press_on(&g_larder, bufs); }
static u32 press_out(void) {        // and until it refuses
    u32 n = press(0);
    while (capacity_charge(1, false)) n++;
    return n;
}

#define GW_REST 8u
#define GW_N    (2u * LARDER_GIVE_MIN + GW_REST)

// Full, the pool takes a user's cached pages before it refuses, page for page: at each step
// LARDER_GIVE_MIN of them, and those nobody has read since the last look first. What an
// empty slot kept goes before any, and a slot whose page went is used again. The system's
// session keeps its own.
void test_larder_gives_way(void) {
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_pages(0, GW_N);
    u64  had    = pages_there(0, GW_N);
    u32  park   = pool_filled();
    u32  took   = press(LARDER_GIVE_MIN + GW_REST);
    u32  bufs   = g_larder.page_bufs;
    bool read   = has_page(LARDER_GIVE_MIN);         // the next to go
    took += press(GW_REST);
    u32  rest   = g_larder.page_bufs;
    bool stayed = has_page(LARDER_GIVE_MIN), next = has_page(LARDER_GIVE_MIN + 1u);
    took += press_out();
    u32  none   = g_larder.page_bufs;
    u64  there  = pages_there(0, GW_N);
    u32  over   = capacity_pool_charged() - capacity_pool_pages();
    capacity_uncharge(took);

    put_pages(0, GW_N);                              // room again
    u64  again  = pages_there(0, GW_N);
    larder_page_invalidate_range(&g_larder, 7, 0, 9);
    u32  took2  = press(LARDER_GIVE_MIN + GW_REST);
    u64  after  = pages_there(10, GW_N - 10u);       // ten of the first 32 to go were empty
    larder_forget_all(&g_larder);
    took2 += press_out();
    u32  none2  = g_larder.page_bufs;
    capacity_uncharge(took2);
    put_pages(0, GW_N);
    u64  third  = pages_there(0, GW_N);
    u32  slots  = g_larder.page_used;
    capacity_pool_unpark_for_test(park);

    larder_reset();                                  // the system's: not on the pool
    put_page_in(&g_larder, 0);
    park = pool_filled();
    bool kept = !capacity_charge(1, false) && has_page(0);
    capacity_pool_unpark_for_test(park);
    larder_reset();

    TEST_EXPECT_EQ(had, (u64)GW_N, "control: the pages are cached");
    TEST_EXPECT_EQ(bufs, LARDER_GIVE_MIN + GW_REST, "a page charged past the bound takes one step");
    TEST_ASSERT(read && rest == GW_REST && stayed && !next, "the one read since stays, the one after it goes");
    TEST_ASSERT(none == 0 && there == 0, "and goes when nothing else is left");
    TEST_EXPECT_EQ(took, GW_N, "each page taken is a page charged, then the pool refuses");
    TEST_EXPECT_EQ(over, 0u, "never past its bound");
    TEST_EXPECT_EQ(again, (u64)GW_N, "with room again the session caches again");
    TEST_EXPECT_EQ(after, (u64)GW_N - 10u - (LARDER_GIVE_MIN - 10u), "an empty slot's buffer goes first");
    TEST_ASSERT(none2 == 0 && took2 == GW_N, "what empty and forgotten slots kept goes back too");
    TEST_EXPECT_EQ(third, (u64)GW_N, "and their slots serve again");
    TEST_EXPECT_EQ(slots, GW_N, "the same slots, each time");
    TEST_ASSERT(kept, "control: the system's session gives nothing");
}

// A fill that the pool refuses leaves no slot behind, and a reclaim looks at the slots that
// hold a page alone: a session read in a full pool must not make everybody's allocations walk
// its table.
void test_larder_refused_fills_cost_nothing(void) {
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_pages(0, 40);
    u32 park  = pool_filled();
    u32 took  = press_out();
    put_pages(1000, 3000);                           // each refused
    u32 slots = g_larder.page_used, bufs = g_larder.page_bufs;
    capacity_uncharge(1);
    took--;
    put_page_in(&g_larder, 5000);
    bool one  = g_larder.page_bufs == 1 && has_page(5000);
    u64 looks = g_larder.page_give_looks;
    took += press_out();
    looks = g_larder.page_give_looks - looks;
    u32 none  = g_larder.page_bufs;
    capacity_uncharge(took);
    capacity_pool_unpark_for_test(park);
    larder_reset();

    TEST_EXPECT_EQ(bufs, 0u, "premise: the pool refused every fill");
    TEST_EXPECT_EQ(slots, 40u, "and none of them kept a slot");
    TEST_ASSERT(one && none == 0, "premise: one page cached, and taken back");
    TEST_EXPECT_EQ(looks, 2ull, "for two looks at it: read, and not read since");
}

// A page that a session is just taking counts as spare before the session shows it. Who is refused
// meanwhile, with nothing else to be had, waits for the session's lock and has that page.
static struct { bool held, asks, told, early, exited; } g_way_in;
static void takes_its_first(void *arg) {
    (void)arg;
    spin_lock(&g_larder.lock);
    const u32 has = g_larder.page_bufs;
    g_larder.page_bufs = 0;
    __atomic_store_n(&g_way_in.held, true, __ATOMIC_RELEASE);
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_way_in.asks, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
    struct test_limit on = test_limit(20ull * 1000000ull);          // long, for an answer that does not wait
    while (!__atomic_load_n(&g_way_in.told, __ATOMIC_ACQUIRE) && test_limit_left(&on)) {}
    g_way_in.early = __atomic_load_n(&g_way_in.told, __ATOMIC_ACQUIRE);
    g_larder.page_bufs = has;
    spin_unlock(&g_larder.lock);
    test_kthread_park_terminal(&g_way_in.exited);
}
static void run_on_the_next_cpu(struct Thread *t) {
    const unsigned cpu = (smp_cpu_idx_self() + 1u) % smp_cpu_count();
    ready_on(cpu, t);
    (void)gic_send_ipi(cpu, IPI_RESCHED);
}
void test_larder_a_page_on_its_way_in_is_had(void) {
    if (smp_cpu_online_count() < 2u) return;
    g_way_in.held = g_way_in.asks = g_way_in.told = g_way_in.early = g_way_in.exited = false;
    struct Thread *t = test_kthread_create_with_arg(takes_its_first, NULL);
    TEST_ASSERT(t, "no thread to run beside");
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_page_in(&g_larder, 0);
    const u32 park = pool_filled();
    u32 took = press_out();
    capacity_uncharge(1);
    took--;
    put_page_in(&g_larder, 1);
    const bool one = g_larder.page_bufs == 1u;
    run_on_the_next_cpu(t);
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_way_in.held, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
    const bool held = __atomic_load_n(&g_way_in.held, __ATOMIC_ACQUIRE);
    __atomic_store_n(&g_way_in.asks, true, __ATOMIC_RELEASE);
    const bool had = capacity_charge(1, false);
    __atomic_store_n(&g_way_in.told, true, __ATOMIC_RELEASE);
    const bool ended = test_kthread_join_free(t, &g_way_in.exited);
    capacity_uncharge(took + had);
    capacity_pool_unpark_for_test(park);
    larder_reset();
    TEST_ASSERT(one && held && ended, "fixture: the one page there is, held back on another CPU");
    TEST_ASSERT(!g_way_in.early, "refused while a page was on its way into a session");
    TEST_ASSERT(had, "and it is had");
}

// What comes back while somebody searches is the searcher's: a fill meanwhile takes none of it, and
// goes on with the page that its session has. Afterwards a fill has one more again.
static u32 g_beside_bufs;
static u32 comes_back_and_a_fill(u32 want) {
    (void)want;
    if (g_beside_bufs) return 0;
    capacity_pool_unpark_for_test(1);
    put_page_in(&g_larder, 1);
    g_beside_bufs = g_larder.page_bufs;
    return 0;
}
void test_larder_a_fill_leaves_a_search_alone(void) {
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_page_in(&g_larder, 0);
    const u32 park = pool_filled();
    g_beside_bufs = 0;
    capacity_reclaim_step_for_test(comes_back_and_a_fill);
    const bool had = capacity_charge(1, false);
    capacity_reclaim_restore_for_test();
    const bool filled = has_page(1);
    if (had) capacity_uncharge(1);
    put_page_in(&g_larder, 2);
    const u32 after = g_larder.page_bufs;
    capacity_pool_unpark_for_test(park - 1u);
    larder_reset();
    TEST_ASSERT(filled, "premise: a page was filled meanwhile");
    TEST_EXPECT_EQ(g_beside_bufs, 1u, "with the buffer that the session had");
    TEST_ASSERT(had, "and what came back is had by who searched");
    TEST_EXPECT_EQ(after, 2u, "a fill has one more once nobody searches");
}

// A request for more than there is with all that is spare is refused as it stands: no cache loses a page
// for it. One for all of that has it.
void test_larder_what_cannot_be_had_takes_nothing(void) {
    u32 had[2], left[2], tries[2] = { 0, 0 };
    bool got[2];
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    for (u32 more = 0; more < 2u; more++) {
        do {
            larder_reset();
            larder_use_pool(&g_larder);
            (void)image_cache_evict_idle_for_test();
            test_pool_leave(capacity_pool_pages());
            put_pages(0, GW_N);
            had[more] = g_larder.page_bufs;
            const u32 all = capacity_pool_pages() - capacity_pool_taken() + more;
            got[more] = capacity_charge(all, false);
            if (got[more]) capacity_uncharge(all);
            left[more] = g_larder.page_bufs;
            larder_reset();
        } while (!test_pool_back() && ++tries[more] < TEST_POOL_TRIES);
    }
    TEST_ASSERT(tries[0] < TEST_POOL_TRIES && tries[1] < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_ASSERT(had[0] == GW_N && had[1] == GW_N, "premise: the pages are cached");
    TEST_ASSERT(got[0] && left[0] == 0u, "all that there is, with the session's pages");
    TEST_ASSERT(!got[1], "one page more is refused");
    TEST_EXPECT_EQ(left[1], GW_N, "and the session has kept all of its own");
}

// A table is several blocks. A session that cannot have them all takes none, for what it takes and gives
// back is missing meanwhile for whoever looks for room; and while somebody does it begins none.
static void fills_a_stat(void) {
    const struct t_stat a = mk_stat(0755);
    larder_attr_install(&g_larder, larder_gen_snapshot(&g_larder), 7, 1, &a, NULL);
}
static void fills_a_name(void) {
    larder_dentry_install(&g_larder, larder_gen_snapshot(&g_larder), 7, "n", 1, 8, false);
}
static void fills_a_page(void) { put_page_in(&g_larder, 0); }
static void writes_pages(void) {
    const struct larder_who by = { .kind = LARDER_WHO_NUMBER };
    (void)larder_page_install_own_run(&g_larder, larder_gen_snapshot(&g_larder), 7, 0, sizeof g_pgsrc, g_pgsrc, &by);
}
static void (*g_first_of)(void);
static bool g_began;
static bool has_a_table(void) { return g_larder.attr || g_larder.dentry || g_larder.page; }
static void a_new_session(void) {
    larder_reset();
    larder_use_pool(&g_larder);
}
static u32 comes_back_and_a_first_fill(u32 want) {
    (void)want;
    (void)capacity_pool_unpark_all_for_test();
    g_first_of();
    g_began = has_a_table();
    return 0;
}
void test_larder_a_table_that_does_not_fit_is_not_begun(void) {
    static void (*const fill[])(void) = { fills_a_stat, fills_a_name, fills_a_page };
    const char *bad = NULL;
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    for (u32 i = 0; i < 3u && !bad; i++) {
        a_new_session();
        fill[i]();
        const bool one = has_a_table();
        const u32 bufs = g_larder.page_bufs;
        phys_wipes_watch_for_test(true);
        a_new_session();
        phys_wipes_watch_for_test(false);
        const u32 table = phys_wipes_freed_for_test() - bufs;
        for (u32 fits = 0; fits < 2u && !bad; fits++) {
            u32 tries = 0, freed;
            bool has;
            do {
                a_new_session();
                test_pool_leave(table - 1u + fits);
                phys_wipes_watch_for_test(true);
                fill[i]();
                phys_wipes_watch_for_test(false);
                freed = phys_wipes_freed_for_test();
                has = has_a_table();
                a_new_session();
            } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
            if (!one || table < 2u)            bad = "premise: a table of more than a page";
            else if (tries == TEST_POOL_TRIES) bad = "premise: a pool that nobody else moves";
            else if (has != (fits != 0u))      bad = fits ? "control: there is room for the table" : "a table without room for it";
            else if (freed != 0u)              bad = "blocks were taken and given back";
        }
        g_first_of = fill[i];
        bool had;
        u32 tries = 0;
        capacity_reclaim_step_for_test(comes_back_and_a_first_fill);
        do {
            a_new_session();
            g_began = true;
            test_pool_leave(0);
            had = capacity_charge(1, false);
            if (had) capacity_uncharge(1);
            a_new_session();
        } while (!test_pool_back() && ++tries < TEST_POOL_TRIES);
        capacity_reclaim_restore_for_test();
        if (!bad && tries == TEST_POOL_TRIES) bad = "premise: a pool that nobody else moves, in a search";
        fill[i]();
        if (!bad && !had)            bad = "premise: what came back is had by who searched";
        if (!bad && g_began)         bad = "a table was begun while somebody searched";
        if (!bad && !has_a_table())  bad = "a session has none once nobody searches";
    }
    // Room by the count, and no block of 2 MiB, which the page table's array is: the halves of three are free,
    // each with its other half taken, so that there are pages enough.
    static void (*const page[])(void) = { fills_a_page, writes_pages };
    for (u32 i = 0; i < 2u && !bad; i++) {
        u32  tries = 0, freed;
        bool has, none;
        do {
            a_new_session();
            struct page *half[6], *late, *all;
            for (u32 b = 0; b < 3u; b++) half[b] = alloc_pages(9, 0);
            all = test_hoard(8);
            for (u32 b = 0; b < 3u; b++) if (half[b]) free_pages(half[b], 9);
            for (u32 b = 0; b < 6u; b++) half[b] = alloc_pages(8, 0);
            for (u32 b = 0; b < 6u; b += 2u) if (half[b]) free_pages(half[b], 8);
            phys_wipes_watch_for_test(true);
            page[i]();
            phys_wipes_watch_for_test(false);
            freed = phys_wipes_freed_for_test();
            has   = has_a_table();
            a_new_session();
            late = alloc_pages(9, KP_NOWAIT);
            none = late == NULL && half[5] != NULL;
            if (late) free_pages(late, 9);
            for (u32 b = 1; b < 6u; b += 2u) if (half[b]) free_pages(half[b], 8);
            test_hoard_back(all);
        } while (!none && ++tries < TEST_POOL_TRIES);
        if (!none)            bad = "premise: no block of 2 MiB";
        else if (has)         bad = "a table without its block";
        else if (freed != 0u) bad = i ? "a write took blocks and gave them back" : "a read took blocks and gave them back";
        else {
            page[i]();
            if (!has_a_table()) bad = "control: with the blocks it has one";
        }
    }
    larder_reset();
    TEST_ASSERT(bad == NULL, bad);
}

// A session's first fill: at no moment has it a page while the pool's reclaim does not know it.
#define FF_PAGES 33u
static struct { bool on, stop, exited; u32 pages, unfound; } g_first_fill;
static void watches_the_fill(void *arg) {
    (void)arg;
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_first_fill.stop, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {
        const u32 has = __atomic_load_n(&g_larder.page_bufs, __ATOMIC_ACQUIRE);
        if (has && !__atomic_load_n(&g_larder.listed, __ATOMIC_ACQUIRE)) g_first_fill.unfound = has;
        if (has) g_first_fill.pages = has;
        __atomic_store_n(&g_first_fill.on, true, __ATOMIC_RELEASE);
    }
    test_kthread_park_terminal(&g_first_fill.exited);
}
void test_larder_a_session_is_known_before_its_first_page(void) {
    if (smp_cpu_online_count() < 2u) return;
    static const struct larder_who by_number = { .kind = LARDER_WHO_NUMBER };
    u8 *data = test_scratch(FF_PAGES * LARDER_PAGE_SIZE);
    if (!data) return;
    g_first_fill.on = g_first_fill.stop = g_first_fill.exited = false;
    g_first_fill.pages = g_first_fill.unfound = 0;
    larder_reset();
    larder_use_pool(&g_larder);
    struct Thread *t = test_kthread_create_with_arg(watches_the_fill, NULL);
    TEST_ASSERT(t, "no thread to run beside");
    run_on_the_next_cpu(t);
    struct test_limit far = test_limit(TEST_YIELD_BUDGET_NS);
    while (!__atomic_load_n(&g_first_fill.on, __ATOMIC_ACQUIRE) && test_limit_left(&far)) {}
    (void)larder_page_install_own_run(&g_larder, larder_gen_snapshot(&g_larder), 7, 0,
                                      FF_PAGES * LARDER_PAGE_SIZE, data, &by_number);
    const u32 bufs = g_larder.page_bufs;
    struct test_limit on = test_limit(TEST_YIELD_BUDGET_NS);        // until it has seen them
    while (__atomic_load_n(&g_first_fill.pages, __ATOMIC_RELAXED) != bufs && test_limit_left(&on)) {}
    __atomic_store_n(&g_first_fill.stop, true, __ATOMIC_RELEASE);
    const bool ended = test_kthread_join_free(t, &g_first_fill.exited);
    larder_reset();
    TEST_ASSERT(ended && g_first_fill.on, "fixture: a thread that watches on another CPU");
    TEST_EXPECT_EQ(bufs, FF_PAGES, "premise: the whole run is cached");
    TEST_EXPECT_EQ(g_first_fill.pages, FF_PAGES, "premise: and seen from there");
    TEST_EXPECT_EQ(g_first_fill.unfound, 0u, "pages of a session that no reclaim would find");
}

// Of two sessions the one that holds more gives first, whichever of them came last.
void test_larder_most_gives_first(void) {
    static struct larder other;
    struct larder *both[2] = { &g_larder, &other };
    u32 rich[2], poor[2];
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    for (int i = 0; i < 2; i++) {
        larder_reset();
        larder_init(&other);
        larder_use_pool(&g_larder);
        larder_use_pool(&other);
        for (int k = 0; k < 2; k++)                  // `other` is always the later one
            for (u64 n = 0; n < (k == i ? GW_N : GW_REST); n++) put_page_in(both[k], n);
        bool had = both[i]->page_bufs == GW_N && both[1 - i]->page_bufs == GW_REST;
        u32 park = pool_filled();
        u32 took = press_on(both[i], LARDER_GIVE_MIN + GW_REST);
        rich[i] = had ? both[i]->page_bufs : 0u;
        poor[i] = both[1 - i]->page_bufs;
        capacity_uncharge(took);
        capacity_pool_unpark_for_test(park);
        larder_destroy(&other);
    }
    larder_reset();
    for (int i = 0; i < 2; i++) {
        TEST_EXPECT_EQ(rich[i], LARDER_GIVE_MIN + GW_REST, "the one with the most gives a step");
        TEST_EXPECT_EQ(poor[i], GW_REST, "and the other keeps its few");
    }
}

// What a session wrote goes back as what it read does. It may hold nothing else: a compiler's
// output, say.
void test_larder_own_pages_go_too(void) {
    static const struct larder_who by_number = { .kind = LARDER_WHO_NUMBER };
    u32 bufs[2], took[2], left[2];
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    for (int run = 0; run < 2; run++) {
        larder_reset();
        larder_use_pool(&g_larder);
        for (u64 i = 0; i < GW_REST; i++) {
            if (run) (void)larder_page_install_own_run(&g_larder, larder_gen_snapshot(&g_larder), 7,
                                                       i * LARDER_PAGE_SIZE, LARDER_PAGE_SIZE,
                                                       g_pgsrc, &by_number);
            else     larder_page_install_own(&g_larder, 7, i, 0, g_pgsrc, LARDER_PAGE_SIZE);
        }
        bufs[run] = g_larder.page_bufs;
        u32 park  = pool_filled();
        took[run] = press_out();
        left[run] = g_larder.page_bufs;
        capacity_uncharge(took[run]);
        capacity_pool_unpark_for_test(park);
    }
    larder_reset();
    for (int run = 0; run < 2; run++) {
        TEST_EXPECT_EQ(bufs[run], GW_REST, "control: the written pages are cached");
        TEST_ASSERT(took[run] == GW_REST && left[run] == 0, "and the pool has them back");
    }
}

// One step holds spinlocks, so what it does has a bound: LARDER_GIVE_MAX pages, and
// LARDER_CHANCES of those read lately passed over. All the pages here are one file's.
#define OS_LATE 100u
#define OS_MORE 72u
_Static_assert(OS_MORE >= LARDER_GIVE_MIN, "the second step takes what is asked");
void test_larder_one_step_is_bounded(void) {
    const u32 n = LARDER_CHANCES + LARDER_GIVE_MAX + OS_LATE, ask = LARDER_GIVE_MAX + OS_MORE;
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_pages(0, n);
    u32  had   = g_larder.page_bufs;
    u32  park  = pool_filled();
    u64  looks = g_larder.page_give_looks;
    phys_wipes_watch_for_test(true);
    bool got   = capacity_charge(ask, false);
    phys_wipes_watch_for_test(false);
    looks = g_larder.page_give_looks - looks;
    u32  left  = g_larder.page_bufs;
    if (got) capacity_uncharge(ask);
    capacity_pool_unpark_for_test(park);
    bool whole = larder_pages_whole_for_test(&g_larder);
    larder_reset();
    TEST_EXPECT_EQ(had, n, "control: the pages are cached");
    TEST_ASSERT(got, "a request larger than a step is served");
    TEST_EXPECT_EQ(left, n - ask, "page for page");
    TEST_EXPECT_EQ(phys_wipes_pages_for_test(), ask, "each is wiped");
    TEST_EXPECT_EQ(phys_wipes_locks_for_test(), 1u, "on one CPU, and under no lock");
    // The first step spends its chances and takes the next; the second passes over the late
    // ones and is back at those the first passed over.
    TEST_EXPECT_EQ(looks, (u64)(LARDER_CHANCES + LARDER_GIVE_MAX + OS_LATE + OS_MORE),
                   "in two steps, each within its bound");
    TEST_ASSERT(whole, "and the table is whole");
}

// Where every session holds a few pages, one step goes on from the fullest to the others.
#define FE_SESSIONS 6u
_Static_assert(FE_SESSIONS * GW_REST > LARDER_GIVE_MIN && GW_REST < LARDER_GIVE_MIN, "it takes several");
void test_larder_few_each(void) {
    struct larder *of = test_scratch(FE_SESSIONS * sizeof(*of));
    if (!of) return;
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    u32 had = 0, left = 0;
    for (u32 k = 0; k < FE_SESSIONS; k++) {
        larder_init(&of[k]);
        larder_use_pool(&of[k]);
        for (u64 i = 0; i < GW_REST; i++) put_page_in(&of[k], i);
        had += of[k].page_bufs;
    }
    u32  park = pool_filled();
    bool got  = capacity_charge(1, false);
    for (u32 k = 0; k < FE_SESSIONS; k++) left += of[k].page_bufs;
    if (got) capacity_uncharge(1);
    capacity_pool_unpark_for_test(park);
    bool whole = true;
    for (u32 k = 0; k < FE_SESSIONS; k++) {
        whole = whole && larder_pages_whole_for_test(&of[k]);
        larder_destroy(&of[k]);
    }
    TEST_EXPECT_EQ(had, FE_SESSIONS * GW_REST, "control: each caches its few");
    TEST_ASSERT(got && whole, "one page is asked for, and had");
    TEST_EXPECT_EQ(left, had - LARDER_GIVE_MIN, "a whole step's worth went, from several");
}

// A session the pool gives nothing more goes on with the pages it has: a new one takes the
// place of the oldest, whether the table has fresh slots or slots that lost their buffers.
void test_larder_full_pool_goes_on(void) {
    larder_reset();
    larder_use_pool(&g_larder);
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_pages(0, GW_N);
    u32  park   = pool_filled();
    put_page_in(&g_larder, 1000);
    bool fresh  = has_page(1000), oldest = has_page(0);
    u32  bufs   = g_larder.page_bufs, slots = g_larder.page_used;
    u32  took   = press(GW_REST);
    park += pool_filled();                       // a step gives more than was asked for
    put_page_in(&g_larder, 2000);
    bool again  = has_page(2000);
    u32  few    = g_larder.page_bufs;
    bool whole  = larder_pages_whole_for_test(&g_larder);
    capacity_uncharge(took);
    capacity_pool_unpark_for_test(park);
    larder_reset();
    TEST_ASSERT(fresh && !oldest, "with none to be had the new page takes the oldest's place");
    TEST_ASSERT(bufs == GW_N && slots == GW_N, "and no slot or page more");
    TEST_ASSERT(again && few == GW_REST, "the same with slots that lost their pages");
    TEST_ASSERT(whole, "and the table is whole");
}

// Fills, appends, drops, forgets and give-backs in an order nobody chose. Whatever is served
// is what was put there last, what was dropped is gone, and the table stays whole: with the
// buckets as made, where no two keys meet, then with so few that all chains are shared, then
// with so few that they are full.
#define PW_FILES 3u
#define PW_PAGES 48u
#define PW_OPS   24000u
#define PW_SHAPES 3u
static u32 pw_next(u32 *s) { *s = *s * 1664525u + 1013904223u; return *s >> 8; }
void test_larder_page_table_stays_whole(void) {
    u16 (*at)[PW_PAGES] = test_scratch(PW_FILES * sizeof(*at));   // what each page holds, 0 = dropped
    if (!at) return;
    u32 s = 20261224u, stale = 0, hits = 0, roomy = 0, broken = 0;
    larder_reset();
    larder_use_pool(&g_larder);
    for (u32 i = 0; i < LARDER_PAGE_SIZE; i++) g_pgsrc[i] = 0;
    put_pages(1000, 2u * PW_FILES * PW_PAGES / 3u);  // all the room there will be: less than the keys
    u32 park = pool_filled();
    const u32 made[2] = { g_larder.page_nbuckets, g_larder.page_qnbuckets };
    const u32 buckets[PW_SHAPES][2] = { { made[0], made[1] }, { 16, 2 }, { 2, 1 } };
    for (u32 op = 0; op < PW_OPS; op++) {
        if (op % (PW_OPS / PW_SHAPES) == 0) {
            // Another shape, while nothing is chained.
            larder_page_invalidate(&g_larder, 7);
            for (u32 k = 0; k < PW_FILES; k++) larder_page_invalidate(&g_larder, 20 + k);
            for (u32 k = 0; k < PW_FILES * PW_PAGES; k++) at[k / PW_PAGES][k % PW_PAGES] = 0;
            g_larder.page_nbuckets  = buckets[op / (PW_OPS / PW_SHAPES)][0];
            g_larder.page_qnbuckets = buckets[op / (PW_OPS / PW_SHAPES)][1];
        }
        u32 r = pw_next(&s) % 100u, f = pw_next(&s) % PW_FILES, i = pw_next(&s) % PW_PAGES;
        u16 tag = (u16)(op % 65535u + 1u);
        g_pgsrc[0] = (u8)tag;
        g_pgsrc[1] = (u8)(tag >> 8);
        if (r < 40) {
            larder_page_install(&g_larder, larder_gen_snapshot(&g_larder), 20 + f, i, 1, g_pgsrc, 64);
            at[f][i] = tag;
        } else if (r < 55) {
            larder_page_install_own(&g_larder, 20 + f, i, 0, g_pgsrc, 64);
            at[f][i] = tag;
        } else if (r < 85) {
            u64 seq = 0;
            if (larder_page_serve(&g_larder, 20 + f, i, 0, 64, 1, g_pgout, &seq) == 64u) {
                hits++;
                if (at[f][i] == 0 || g_pgout[0] != (u8)at[f][i] || g_pgout[1] != (u8)(at[f][i] >> 8)) stale++;
            }
        } else if (r < 90) {
            u32 to = i + pw_next(&s) % 8u;
            larder_page_invalidate_range(&g_larder, 20 + f, i, to);
            for (u32 k = i; k <= to && k < PW_PAGES; k++) at[f][k] = 0;
        } else if (r < 92) {
            larder_page_invalidate(&g_larder, 20 + f);
            for (u32 k = 0; k < PW_PAGES; k++) at[f][k] = 0;
        } else if (r == 92 && op % 7u == 0) {
            larder_forget_all(&g_larder);
            for (u32 k = 0; k < PW_FILES * PW_PAGES; k++) at[k / PW_PAGES][k % PW_PAGES] = 0;
        } else if (r > 96 && capacity_charge(1, false)) {
            capacity_uncharge(1);                    // room for some fills again
            roomy++;
        }
        if (op % 400u == 0) broken += !larder_pages_whole_for_test(&g_larder);
    }
    broken += !larder_pages_whole_for_test(&g_larder);
    capacity_pool_unpark_for_test(park);
    g_larder.page_nbuckets  = made[0];               // what the reset gives back
    g_larder.page_qnbuckets = made[1];
    larder_reset();
    TEST_ASSERT(hits > PW_OPS / 50u && roomy > PW_OPS / 200u, "premise: pages were served, and room was made");
    TEST_EXPECT_EQ(stale, 0u, "no page serves what it does not hold");
    TEST_EXPECT_EQ(broken, 0u, "and the table is whole all along");
}

// Keys that all fall into one bucket, as a server or a program can pick them: no chain grows
// past its bound, the newest are kept, and only their own kind makes way.
#define CB_KEYS (3u * LARDER_CHAIN_MAX)
static u32 cb_there(char *name, bool newest) {
    u32 there = 0;
    for (u32 k = newest ? CB_KEYS - LARDER_CHAIN_MAX : 0; k < (newest ? CB_KEYS : CB_KEYS - LARDER_CHAIN_MAX); k++) {
        struct t_stat st;
        u64 seq = 0, child = 0;
        name[0] = (char)('0' + k);
        there += larder_attr_serve(&g_larder, 100 + k, &st, &seq);
        there += larder_dentry_lookup(&g_larder, 1, name, 1, &child) && child == 100 + k;
        there += has_page(k);
    }
    return there;
}
void test_larder_a_chain_is_bounded(void) {
    char name[1] = { 'x' };
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    struct t_stat st = mk_stat(0644);
    u64 seq = larder_gen_snapshot(&g_larder);
    larder_attr_install(&g_larder, seq, 99, 1, &st, NULL);
    larder_dentry_install(&g_larder, seq, 1, name, 1, 99, false);
    put_page_in(&g_larder, 0);
    larder_attr_invalidate(&g_larder, 99);
    larder_dentry_invalidate_name(&g_larder, 1, name, 1);
    larder_page_invalidate(&g_larder, 7);
    const u32 made[3] = { g_larder.attr_nbuckets, g_larder.dentry_nbuckets, g_larder.page_nbuckets };
    g_larder.attr_nbuckets = g_larder.dentry_nbuckets = g_larder.page_nbuckets = 1;
    for (u32 k = 0; k < CB_KEYS; k++) {
        name[0] = (char)('0' + k);
        seq = larder_gen_snapshot(&g_larder);
        larder_attr_install(&g_larder, seq, 100 + k, 1, &st, NULL);
        larder_dentry_install(&g_larder, seq, 1, name, 1, 100 + k, false);
        put_page_in(&g_larder, k);
    }
    u32 len[3] = { 0, 0, 0 };
    for (s32 si = g_larder.attr_hash[0]; si != -1; si = g_larder.attr[si].hnext) len[0]++;
    for (s32 si = g_larder.dentry_hash[0]; si != -1; si = g_larder.dentry[si].hnext) len[1]++;
    for (s32 si = g_larder.page_hash[0]; si != -1; si = g_larder.page[si].hnext) len[2]++;
    u32  newest = cb_there(name, true), older = cb_there(name, false);
    u64  gone   = g_larder.attr_evictions + g_larder.dentry_evictions + g_larder.page_evictions;
    bool whole  = larder_pages_whole_for_test(&g_larder);
    g_larder.attr_nbuckets   = made[0];              // what the reset gives back
    g_larder.dentry_nbuckets = made[1];
    g_larder.page_nbuckets   = made[2];
    larder_reset();
    TEST_EXPECT_EQ(len[0], LARDER_CHAIN_MAX, "attributes: one chain, and no longer than its bound");
    TEST_EXPECT_EQ(len[1], LARDER_CHAIN_MAX, "names: the same");
    TEST_EXPECT_EQ(len[2], LARDER_CHAIN_MAX, "pages: the same");
    TEST_EXPECT_EQ(newest, 3u * LARDER_CHAIN_MAX, "the newest of each are served");
    TEST_EXPECT_EQ(older, 0u, "the older went");
    TEST_EXPECT_EQ(gone, (u64)(3u * (CB_KEYS - LARDER_CHAIN_MAX)), "one for each that came");
    TEST_ASSERT(whole, "and the page table is whole");
}

// A write of a few pages, and the page that leaves, cost the same however much of the file is
// cached: neither looks at the file's chain, whose head is hidden from them here.
void test_larder_a_write_finds_its_pages(void) {
    enum { N = 200, FIRST = 90, LAST = 92 };
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    put_pages(0, N);
    s32 *head = NULL;
    for (u32 b = 0; b < g_larder.page_qnbuckets; b++)
        if (g_larder.page_qhash[b] != -1) head = &g_larder.page_qhash[b];
    s32 si = head ? *head : -1;
    if (head) *head = -1;
    larder_page_invalidate_range(&g_larder, 7, FIRST, LAST);
    if (head) *head = si;
    bool whole = larder_pages_whole_for_test(&g_larder);
    u64  gone  = LAST - FIRST + 1 - pages_there(FIRST, LAST - FIRST + 1), rest = pages_there(0, N);
    larder_page_invalidate_range(&g_larder, 7, 10, 10 + LARDER_RANGE_FINDS);
    u64  wide  = pages_there(0, N);
    larder_reset();
    TEST_ASSERT(si != -1, "control: the file has a chain");
    TEST_EXPECT_EQ(gone, (u64)(LAST - FIRST + 1), "the pages written are gone");
    TEST_ASSERT(whole, "and out of both chains");
    TEST_EXPECT_EQ(rest, (u64)(N - (LAST - FIRST + 1)), "the others stay");
    TEST_EXPECT_EQ(wide, rest - (LARDER_RANGE_FINDS + 1u), "a range too wide for that goes too, and no more");
}

// A full table where everything was just used: one more entry looks at so many and takes the
// oldest, in each of the three. Looking for one that nobody used would go round all of it and
// leave no mark of use standing. The next takes the oldest of those not looked at yet, and none
// of those the first one spared. `small` is the key in the two smaller tables, 0 for none.
static void eb_put(u32 k, u32 small) {
    struct t_stat st = mk_stat(0644);
    char name[2] = { (char)('0' + small % 64u), (char)('0' + small / 64u) };
    u64  seq = larder_gen_snapshot(&g_larder);
    if (k == 0 || small) {
        larder_attr_install(&g_larder, seq, 100 + small, 1, &st, NULL);
        larder_dentry_install(&g_larder, seq, 1, name, 2, 100 + small, false);
    }
    put_page_in(&g_larder, k);
}
static u32 eb_there(u32 k) {
    struct t_stat st;
    char name[2] = { (char)('0' + k % 64u), (char)('0' + k / 64u) };
    u64  seq = 0, child = 0;
    return (larder_attr_serve(&g_larder, 100 + k, &st, &seq) ? 1u : 0u) +
           (larder_dentry_lookup(&g_larder, 1, name, 2, &child) ? 2u : 0u) + (has_page(k) ? 4u : 0u);
}
void test_larder_an_eviction_is_bounded(void) {
    _Static_assert(LARDER_CHANCES < LARDER_ATTR_ENTRIES && LARDER_ATTR_ENTRIES <= 64u * 64u &&
                   LARDER_DENTRY_ENTRIES == LARDER_ATTR_ENTRIES, "two letters name every key");
    larder_reset();
    fill_pattern(g_pgsrc, LARDER_PAGE_SIZE, 5);
    for (u32 k = 0; k <= LARDER_PAGE_ENTRIES; k++) eb_put(k, k <= LARDER_ATTR_ENTRIES ? k : 0);
    u64 gone[3] = { g_larder.attr_evictions, g_larder.dentry_evictions, g_larder.page_evictions };
    const u32 last = LARDER_CHANCES - 1u;
    bool looked = !g_larder.attr[last].ref && !g_larder.dentry[last].ref && !g_larder.page[last].ref;
    bool unseen = g_larder.attr[last + 1u].ref && g_larder.dentry[last + 1u].ref && g_larder.page[last + 1u].ref;
    u32 oldest = eb_there(0), others = eb_there(1) & eb_there(last) & eb_there(last + 1u);
    eb_put(LARDER_PAGE_ENTRIES + 1u, LARDER_ATTR_ENTRIES + 1u);
    u32 next = eb_there(last + 1u), spared = eb_there(1) & eb_there(2) & eb_there(last);
    larder_reset();
    TEST_ASSERT(gone[0] == 1 && gone[1] == 1 && gone[2] == 1, "control: one more than fits, in each");
    TEST_ASSERT(looked && unseen, "the hand looked at so many, and at no more");
    TEST_EXPECT_EQ(oldest, 0u, "the oldest went");
    TEST_EXPECT_EQ(others, 7u, "and nothing else did");
    TEST_EXPECT_EQ(next, 0u, "then the oldest past those it had looked at");
    TEST_EXPECT_EQ(spared, 7u, "and none that it had spared");
}
