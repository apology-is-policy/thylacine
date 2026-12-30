// REVENANT R-3: the Image cache (qid-keyed shared-text registry).
//
// Exercises kernel/image.c::image_lookup_or_create in isolation (no production
// exec path maps a FILE Burrow until R-4). Six tests cover the cache semantics +
// the refcount/spoor lifecycle:
//
//   image.miss_then_hit_shares
//     First lookup MISSES -> creates a FILE Burrow (handle_count = cache 1 +
//     caller 1). A second lookup of the SAME file identity HITS -> returns the
//     SAME Burrow (the cross-Proc text share) with a third handle ref; the
//     redundant second spoor is consumed (clunked). Callers unref; the strong
//     cache ref keeps it cached; evict frees it + clunks the adopted spoor.
//
//   image.distinct_qid_distinct_entry / image.qid_vers_bump_new_entry /
//   image.distinct_offset_distinct_entry
//     A different qid.path, a bumped qid.vers (atomic-replace coherence), or a
//     different file_offset (a distinct segment) each key a SEPARATE entry.
//
//   image.eviction_bounds_cache
//     Creating more idle images than IMAGE_CACHE_MAX never grows the cache past
//     the cap (the LRU idle victim is evicted); every spoor is clunked.
//
//   image.bad_arg_retains_spoor
//     length==0 -> NULL WITHOUT consuming the spoor (the caller still owns it),
//     matching burrow_create_file's NULL-on-bad-arg contract.
//
// The lost-create-RACE branch of pass 2 (two Procs exec'ing one binary
// concurrently) needs real SMP concurrency a single-threaded harness cannot
// force; it is covered by the file-header proof + the R-5 SMP gate (once R-4
// maps FILE Burrows under load).

#include "test.h"

#include <thylacine/addrspace.h>    // vote 118: a payer for the bypass test
#include <thylacine/burrow.h>
#include <thylacine/dev.h>
#include <thylacine/image.h>
#include <thylacine/memaccount.h>
#include <thylacine/page.h>          // PAGE_SIZE
#include <thylacine/pressure.h>
#include <thylacine/spoor.h>
#include <thylacine/types.h>

#include "../../mm/phys.h"

// Models a content server: its images are shared and cached (vote 114).
static bool fake_content_versioned(struct Spoor *c) {
    (void)c;
    return true;
}

// A trivial backing Dev. The cache never reads it (only R-4's fault path will),
// and the test spoors are never opened, so spoor_clunk skips dev->close -- no
// .read / .close hook is needed.
static struct Dev g_image_test_dev = {
    .dc   = 'I',
    .name = "imgtest",
    .content_versioned = fake_content_versioned,
};

// Mint a fresh stub Spoor with a chosen qid identity (path + vers). spoor_alloc
// gives ref=1 (the test's reference, consumed by image_lookup_or_create).
static struct Spoor *mk_spoor(u64 qpath, u32 qvers) {
    struct Spoor *s = spoor_alloc(&g_image_test_dev);
    if (s) {                 // OOM -> NULL; image_lookup_or_create NULL-checks,
        s->qid.path = qpath; // so the caller's `b != NULL` assert fails cleanly.
        s->qid.vers = qvers;
        s->qid.type = QTFILE;
    }
    return s;
}

void test_image_miss_then_hit_shares(void) {
    image_cache_evict_idle_for_test();   // isolate from any prior case
    u64 live0    = image_cache_live_count_for_test();
    u64 freed0   = spoor_total_freed();
    u64 hits0    = image_cache_hits_for_test();
    u64 creates0 = image_cache_creates_for_test();

    // Every value is read where it holds and asserted only after the refs drop
    // (see private_unless_versioned).
    // First exec: MISS -> create. s1 is ADOPTED into B1.
    struct Burrow *b1 = image_lookup_or_create(mk_spoor(0x1000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    int  hc_miss  = b1 ? burrow_handle_count(b1) : -1;
    u64  live1    = image_cache_live_count_for_test();
    u64  creates  = image_cache_creates_for_test() - creates0;

    // Second exec, SAME identity: HIT -> shares B1. s2 is redundant -> clunked.
    struct Burrow *b2 = image_lookup_or_create(mk_spoor(0x1000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool shared   = b1 != NULL && b2 == b1;
    int  hc_hit   = b1 ? burrow_handle_count(b1) : -1;
    u64  live2    = image_cache_live_count_for_test();
    u64  hits     = image_cache_hits_for_test() - hits0;
    u64  freed2   = spoor_total_freed() - freed0;

    // Both callers drop their refs (exec's post-map burrow_unref).
    if (b2) burrow_unref(b2);
    if (b1) burrow_unref(b1);
    int  hc_idle  = (b1 && shared) ? burrow_handle_count(b1) : -1;
    u64  live3    = image_cache_live_count_for_test();

    // Evict the idle image: drops the cache ref -> B1 frees -> s1 (adopted) clunked.
    int  ev       = image_cache_evict_idle_for_test();
    u64  live4    = image_cache_live_count_for_test();
    u64  freed4   = spoor_total_freed() - freed0;

    TEST_EXPECT_EQ(live0, 0, "cache empty at start");
    TEST_ASSERT(b1 != NULL, "first lookup creates a Burrow");
    TEST_EXPECT_EQ(hc_miss, 2, "B1 handle_count = cache 1 + caller 1");
    TEST_EXPECT_EQ(live1, 1, "one live entry");
    TEST_EXPECT_EQ(creates, 1, "one create");
    TEST_ASSERT(shared, "second lookup SHARES the same Burrow (cross-Proc text share)");
    TEST_EXPECT_EQ(hc_hit, 3, "handle_count = cache 1 + 2 callers");
    TEST_EXPECT_EQ(live2, 1, "still one entry");
    TEST_EXPECT_EQ(hits, 1, "one hit");
    TEST_EXPECT_EQ(freed2, 1, "redundant spoor s2 clunked on the hit");
    TEST_EXPECT_EQ(hc_idle, 1, "back to the cache's single (strong) ref");
    TEST_EXPECT_EQ(live3, 1, "still cached after callers drop");
    TEST_EXPECT_EQ(ev, 1, "one idle image evicted");
    TEST_EXPECT_EQ(live4, 0, "cache empty after evict");
    TEST_EXPECT_EQ(freed4, 2, "s1 clunked at B1 free (2 spoors total)");
}

// Vote 114: the same identity off a Dev that does not answer content_versioned
// (a netd file, an unproven dev9p session) is two private images, each holding
// its Spoor only until its last unref and keeping its own size. The control,
// one variable away: the same identity off the versioned fake is cached.
static struct Dev g_image_private_dev = {
    .dc   = 'I',
    .name = "imgpriv",
};

static struct Spoor *mk_private_spoor(u64 qpath, u32 qvers) {
    struct Spoor *s = spoor_alloc(&g_image_private_dev);
    if (s) {
        s->qid.path = qpath;
        s->qid.vers = qvers;
        s->qid.type = QTFILE;
    }
    return s;
}

void test_image_private_unless_versioned(void) {
    image_cache_evict_idle_for_test();
    u64 freed0   = spoor_total_freed();
    u64 priv0    = image_cache_private_for_test();
    u64 creates0 = image_cache_creates_for_test();

    // Every value is read and every ref dropped before the first assertion: an
    // assertion returns, and a ref it strands is a live image no later test's
    // eviction can take, which fails every cache count after this one.
    struct Burrow *b1 = image_lookup_or_create(mk_private_spoor(0x7000, 0), 0, PAGE_SIZE,
                                               /*exec=*/false, 3 * PAGE_SIZE, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_private_spoor(0x7000, 0), 0, PAGE_SIZE,
                                               /*exec=*/false, PAGE_SIZE, NULL, false);
    bool both     = b1 != NULL && b2 != NULL;
    bool two      = both && b1 != b2;
    int  hc1      = b1 ? burrow_handle_count(b1) : -1;
    u64  live     = image_cache_live_count_for_test();
    u64  privs    = image_cache_private_for_test() - priv0;
    u64  creates  = image_cache_creates_for_test() - creates0;
    u64  lim1     = b1 ? b1->file_limit : 0;
    u64  lim2     = b2 ? b2->file_limit : 0;
    if (b1) burrow_unref(b1);
    u64  freed1   = spoor_total_freed() - freed0;
    if (b2) burrow_unref(b2);
    u64  freed2   = spoor_total_freed() - freed0;

    struct Burrow *b3 = image_lookup_or_create(mk_spoor(0x7000, 0), 0, PAGE_SIZE,
                                               /*exec=*/false, PAGE_SIZE, NULL, false);
    bool control  = b3 != NULL;
    if (b3) burrow_unref(b3);
    u64  live3    = image_cache_live_count_for_test();
    u64  freed3   = spoor_total_freed() - freed0;
    int  evicted  = image_cache_evict_idle_for_test();
    u64  freed4   = spoor_total_freed() - freed0;

    TEST_ASSERT(both, "both created");
    TEST_ASSERT(two, "one identity off an unversioned Dev is two private images");
    TEST_EXPECT_EQ(hc1, 1, "a private image's only ref is the caller's");
    TEST_EXPECT_EQ(live, 0, "nothing was cached");
    TEST_EXPECT_EQ(privs, 2, "two private creates");
    TEST_EXPECT_EQ(creates, 0, "no cached create");
    TEST_EXPECT_EQ(lim1, 3 * PAGE_SIZE, "the first keeps its own size");
    TEST_EXPECT_EQ(lim2, PAGE_SIZE, "the second keeps its own size");
    TEST_EXPECT_EQ(freed1, 1, "the last unref clunks a private image's Spoor: nothing else holds it");
    TEST_EXPECT_EQ(freed2, 2, "and the second's");
    TEST_ASSERT(control, "control created");
    TEST_EXPECT_EQ(live3, 1, "control: the versioned image is cached");
    TEST_EXPECT_EQ(freed3, 2, "control: its Spoor outlives its last caller");
    TEST_EXPECT_EQ(evicted, 1, "control evicted");
    TEST_EXPECT_EQ(freed4, 3, "control Spoor clunked at eviction");
}

void test_image_distinct_qid_distinct_entry(void) {
    image_cache_evict_idle_for_test();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor(0xA000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor(0xB000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = b1 != NULL && b2 != NULL, distinct = b1 != b2;
    u64  live    = image_cache_live_count_for_test();
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    int  evicted = image_cache_evict_idle_for_test();
    u64  live2   = image_cache_live_count_for_test();
    TEST_ASSERT(created, "both created");
    TEST_ASSERT(distinct, "distinct qid.path -> distinct Burrow");
    TEST_EXPECT_EQ(live, 2, "two entries");
    TEST_EXPECT_EQ(evicted, 2, "both evicted");
    TEST_EXPECT_EQ(live2, 0, "cleaned");
}

void test_image_qid_vers_bump_new_entry(void) {
    image_cache_evict_idle_for_test();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor(0xC000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor(0xC000, 2), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = b1 != NULL && b2 != NULL, distinct = b1 != b2;
    u64  live    = image_cache_live_count_for_test();
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    image_cache_evict_idle_for_test();
    u64  live2   = image_cache_live_count_for_test();
    TEST_ASSERT(created, "both created");
    TEST_ASSERT(distinct, "qid.vers bump (atomic replace) -> NEW entry (coherence)");
    TEST_EXPECT_EQ(live, 2, "two entries");
    TEST_EXPECT_EQ(live2, 0, "cleaned");
}

// LARDER-DESIGN 12.6 (a new mapping): a file mapping keys its Image on the
// version its size probe fetched, not the descriptor's open-time one, so a
// mapping made after a write on the client finds no Image from before it. Here
// the probe said 2 through a descriptor opened at 1: keyed on the descriptor's
// own version the lookup misses; keyed on the probe's again it hits (the
// control, one variable away).
void test_image_mapping_keys_on_the_probe_version(void) {
    image_cache_evict_idle_for_test();
    struct Burrow *b1 = image_lookup_or_create_at(mk_spoor(0xD000, 1), 0, PAGE_SIZE, /*exec=*/true,
                                                  BURROW_FILE_LIMIT_UNKNOWN, NULL, false, 2u);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor(0xD000, 1), 0, PAGE_SIZE, /*exec=*/true,
                                               BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b3 = image_lookup_or_create_at(mk_spoor(0xD000, 1), 0, PAGE_SIZE, /*exec=*/true,
                                                  BURROW_FILE_LIMIT_UNKNOWN, NULL, false, 2u);
    bool all  = b1 != NULL && b2 != NULL && b3 != NULL;
    bool miss = b2 != b1;
    bool hit  = b3 == b1;
    int  live = image_cache_live_count_for_test();
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    if (b3) burrow_unref(b3);
    image_cache_evict_idle_for_test();
    int  left = image_cache_live_count_for_test();

    TEST_ASSERT(all, "all three mapped");
    TEST_ASSERT(miss, "keyed on the descriptor's own version, it misses the probe-keyed Image");
    TEST_ASSERT(hit, "keyed on the probe's version again, it hits (control)");
    TEST_EXPECT_EQ(live, 2, "two entries");
    TEST_EXPECT_EQ(left, 0, "cleaned");
}

// devno-u64: two device instances 2^32 apart with the same qid are two files.
// A 32-bit key served the second the first's cached pages (an I-1 alias). The
// control, one variable away: the same wide devno again HITS its own entry.
static struct Spoor *mk_spoor_dev(u64 qpath, u32 qvers, u64 devno) {
    struct Spoor *s = mk_spoor(qpath, qvers);
    if (s) s->devno = devno;
    return s;
}

void test_image_devno_full_width_distinct_entry(void) {
    const u64 lo = 1u, hi = (1ull << 32) + 1u;
    image_cache_evict_idle_for_test();
    u64 hits0 = image_cache_hits_for_test();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor_dev(0xE000, 1, lo), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor_dev(0xE000, 1, hi), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    u64 gap_hits = image_cache_hits_for_test() - hits0;
    struct Burrow *b3 = image_lookup_or_create(mk_spoor_dev(0xE000, 1, hi), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = b1 != NULL && b2 != NULL, distinct = b1 != b2, control = b3 == b2;
    // Every lookup took a ref; drop them BEFORE asserting, so a failure here
    // cannot leave live entries behind for the next test's counts.
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    if (b3) burrow_unref(b3);
    image_cache_evict_idle_for_test();
    TEST_ASSERT(created, "both created");
    TEST_ASSERT(distinct, "devno 1 and 1+2^32 -> distinct Burrows");
    TEST_EXPECT_EQ(gap_hits, 0, "no hit across the 2^32 gap");
    TEST_ASSERT(control, "CONTROL: the same wide devno HITS its own entry");
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "cleaned");
}

void test_image_distinct_offset_distinct_entry(void) {
    image_cache_evict_idle_for_test();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor(0xD000, 1), 0,         PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor(0xD000, 1), PAGE_SIZE, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = b1 != NULL && b2 != NULL, distinct = b1 != b2;
    u64  live    = image_cache_live_count_for_test();
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    image_cache_evict_idle_for_test();
    u64  live2   = image_cache_live_count_for_test();
    TEST_ASSERT(created, "both created");
    TEST_ASSERT(distinct, "same qid, distinct file_offset -> distinct segment entry");
    TEST_EXPECT_EQ(live, 2, "two segment entries");
    TEST_EXPECT_EQ(live2, 0, "cleaned");
}

// #45 audit F1: exec is part of the key. Two segments with an IDENTICAL file
// window (same qid + file_offset + size) but different X-ness -- the crafted-ELF
// alias -- MUST resolve to DISTINCT Burrows, so one FILE Burrow is never mapped
// at both an executable and a non-executable prot (the property the fault arm's
// exec-gated I-cache sync depends on). Fails on the pre-fix prot-less key
// (the exec=false lookup would HIT the exec=true entry -> same Burrow, one create).
void test_image_exec_discriminates_key(void) {
    image_cache_evict_idle_for_test();
    u64 creates0 = image_cache_creates_for_test();
    // SAME identity + window; differ only in exec.
    struct Burrow *bx = image_lookup_or_create(mk_spoor(0xF000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *br = image_lookup_or_create(mk_spoor(0xF000, 1), 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = bx != NULL && br != NULL, distinct = bx != br;
    u64  creates = image_cache_creates_for_test() - creates0;
    u64  live    = image_cache_live_count_for_test();
    // A repeat of each exec-class HITS its own entry (sharing still works per class).
    u64 hits0 = image_cache_hits_for_test();
    struct Burrow *bx2 = image_lookup_or_create(mk_spoor(0xF000, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool shares  = bx2 != NULL && bx2 == bx;
    u64  hits    = image_cache_hits_for_test() - hits0;
    if (bx)  burrow_unref(bx);
    if (bx2) burrow_unref(bx2);
    if (br)  burrow_unref(br);
    int  evicted = image_cache_evict_idle_for_test();
    u64  live2   = image_cache_live_count_for_test();
    TEST_ASSERT(created, "both created");
    TEST_ASSERT(distinct, "same window, different X-ness -> DISTINCT Burrows (no dual-prot alias)");
    TEST_EXPECT_EQ(creates, 2, "TWO creates, not one");
    TEST_EXPECT_EQ(live, 2, "two entries");
    TEST_ASSERT(shares, "exec=true repeat shares the exec entry");
    TEST_EXPECT_EQ(hits, 1, "one hit (per-class sharing intact)");
    TEST_EXPECT_EQ(evicted, 2, "both entries evicted");
    TEST_EXPECT_EQ(live2, 0, "cleaned");
}

// What the runner does after each test: an image that is still held leaves the cache with its
// holder's reference whole, and an idle one stays.
void test_image_a_left_image_leaves_the_cache(void) {
    image_cache_evict_idle_for_test();
    int live0 = image_cache_live_count_for_test();
    struct Burrow *idle = image_lookup_or_create(mk_spoor(0x2100, 1), 0, PAGE_SIZE, /*exec=*/true,
                                                 BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (idle) burrow_unref(idle);
    struct Burrow *held = image_lookup_or_create(mk_spoor(0x2200, 1), 0, PAGE_SIZE, /*exec=*/true,
                                                 BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    int  both  = image_cache_live_count_for_test();
    u32  took  = image_cache_test_release();
    int  after = image_cache_live_count_for_test();
    int  refs  = held ? burrow_handle_count(held) : -1;
    u32  again = image_cache_test_release();
    if (held) burrow_unref(held);
    int  ev    = image_cache_evict_idle_for_test();

    TEST_EXPECT_EQ(live0, 0, "cache empty at start");
    TEST_ASSERT(idle != NULL && held != NULL, "two images");
    TEST_EXPECT_EQ(both, 2, "both are cached");
    TEST_EXPECT_EQ(took, 1u, "the held one is taken out");
    TEST_EXPECT_EQ(after, 1, "the idle one stays");
    TEST_EXPECT_EQ(refs, 1, "its holder's reference is left");
    TEST_EXPECT_EQ(again, 0u, "nothing is left then");
    TEST_EXPECT_EQ(ev, 1, "the idle one was still there");
}

void test_image_eviction_bounds_cache(void) {
    image_cache_evict_idle_for_test();
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "empty start");
    u64 ev0 = image_cache_evictions_for_test();

    // More distinct IDLE images than the cache holds: each miss->create then the
    // caller-ref is dropped (-> idle: handle_count==1, mapping_count==0).
    const int N = IMAGE_CACHE_MAX + 5;
    for (int i = 0; i < N; i++) {
        struct Burrow *b = image_lookup_or_create(mk_spoor(0x10000 + (u64)i, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        TEST_ASSERT(b != NULL, "create");
        burrow_unref(b);     // -> idle
    }

    TEST_EXPECT_EQ(image_cache_live_count_for_test(), IMAGE_CACHE_MAX, "LRU-bounded at the cap");
    TEST_EXPECT_EQ(image_cache_evictions_for_test() - ev0, (u64)(N - IMAGE_CACHE_MAX),
                   "evicted exactly the overflow");

    TEST_EXPECT_EQ(image_cache_evict_idle_for_test(), IMAGE_CACHE_MAX, "all idle images evicted");
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "cleaned");
}

// The image that makes room for another goes with its pages, which are spare until each is free.
void test_image_what_makes_room_goes_in_a_step(void) {
    (void)image_cache_evict_idle_for_test();
    const u32 base = capacity_pool_spare();
    const u64 ev0 = image_cache_evictions_for_test();
    u32 made = 0, spare = 0;
    for (u32 i = 0; i <= IMAGE_CACHE_MAX; i++) {
        if (i == IMAGE_CACHE_MAX) {
            spare = capacity_pool_spare() - base;
            phys_wipes_watch_for_test(true);
        }
        struct Burrow *b = image_lookup_or_create(mk_spoor(0x50000 + (u64)i, 1), 0, 3 * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        if (!b) break;
        made++;
        for (size_t k = 0; i == 0 && k < 3; k++) burrow_file_install_page_for_test(b, k);
        burrow_unref(b);
    }
    phys_wipes_watch_for_test(false);
    const u64 evicted = image_cache_evictions_for_test() - ev0;
    const u32 left = capacity_pool_spare() - base;
    (void)image_cache_evict_idle_for_test();
    TEST_ASSERT(made == IMAGE_CACHE_MAX + 1u && evicted == 1u, "fixture: a full cache, and one image more");
    TEST_ASSERT(spare == 3u && left == 0u, "the oldest had the three pages");
    TEST_EXPECT_EQ(phys_wipes_spare_for_test(), 3u, "control: they were spare when they went");
    TEST_EXPECT_EQ(phys_wipes_loose_for_test(), 0u, "in a step, and under no lock");
}

// Round 34 F2: a cache full of LIVE images bypasses -- the image is never
// registered and never idle-reclaimable, so it takes a payer like a private one.
void test_image_bypass_takes_a_payer(void) {
    (void)image_cache_evict_idle_for_test();
    struct Burrow *held[IMAGE_CACHE_MAX];
    int n = 0;
    for (int i = 0; i < IMAGE_CACHE_MAX; i++) {
        struct Burrow *b = image_lookup_or_create(mk_spoor(0x30000 + (u64)i, 1), 0, PAGE_SIZE,
                                                  /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN,
                                                  NULL, false);
        if (b) held[n++] = b;            // our ref keeps each entry live, not idle
    }
    struct AddrSpace *as = addrspace_alloc(16);
    struct Burrow *x = as ? image_lookup_or_create(mk_spoor(0x3F000, 1), 0, PAGE_SIZE,
                                                   /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN,
                                                   as, false) : NULL;
    bool priv  = x && x->payer_record;
    bool payer = x && burrow_payer_for_test(x) == as;
    bool kept0 = n > 0 && held[0]->spoor_kept;
    bool keptx = !x || x->spoor_kept;
    bool unregistered = true;
    for (int i = 0; i < n; i++) if (held[i] == x) unregistered = false;
    if (x) burrow_unref(x);              // the bypass's only ref: it frees here
    for (int i = 0; i < n; i++) burrow_unref(held[i]);
    (void)image_cache_evict_idle_for_test();
    if (as) addrspace_unref(as);

    TEST_EXPECT_EQ(n, IMAGE_CACHE_MAX, "the cache holds a full set of live images");
    TEST_ASSERT(as != NULL, "a payer space");
    TEST_ASSERT(x != NULL, "one more versioned image is served");
    TEST_ASSERT(unregistered, "by the bypass, not a cached entry");
    TEST_ASSERT(priv, "the bypass image is private");
    TEST_ASSERT(kept0, "control: a registered image keeps its file");
    TEST_ASSERT(!keptx, "the bypass image holds a plain reference on its own");
    TEST_ASSERT(payer, "and its payer is the space it was asked for");
}

void test_image_bad_arg_retains_spoor(void) {
    image_cache_evict_idle_for_test();
    u64 freed0 = spoor_total_freed();
    struct Spoor *s = mk_spoor(0xE000, 1);
    struct Burrow *b = image_lookup_or_create(s, 0, /*length=*/0, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    u64 freed1 = spoor_total_freed() - freed0;
    if (b) burrow_unref(b);  // a wrong create adopted s: its ref is the one to drop
    else   spoor_clunk(s);   // the caller still owns it -> cleans up
    u64 freed2 = spoor_total_freed() - freed0;
    TEST_ASSERT(b == NULL, "length==0 -> NULL");
    TEST_EXPECT_EQ(freed1, 0, "bad-arg path does NOT consume the spoor");
    TEST_EXPECT_EQ(freed2, 1, "caller clunks its retained spoor");
}

// ARCH 21.12 part 7: the file is handed over when only the cache holds it.
static u32 g_image_handovers;
static u32 g_image_keep_closes;
static void fake_handover(struct Spoor *c) {
    (void)c;
    g_image_handovers++;
}
static int fake_keep_close(struct Spoor *c) {
    (void)c;
    g_image_keep_closes++;
    return 0;
}
static struct Dev g_image_keep_dev = {
    .dc   = 'K',
    .name = "imgkeep",
    .content_versioned = fake_content_versioned,
    .handover = fake_handover,
    .close = fake_keep_close,
};
// The same Dev for a file with no versioned content: mapped privately.
static struct Dev g_image_keep_priv_dev = {
    .dc   = 'K',
    .name = "imgkeepp",
    .handover = fake_handover,
    .close = fake_keep_close,
};
static struct Spoor *mk_spoor_keep(u64 qpath, u32 qvers) {
    struct Spoor *s = spoor_alloc(&g_image_keep_dev);
    if (s) {
        s->qid.path = qpath;
        s->qid.vers = qvers;
        s->qid.type = QTFILE;
    }
    return s;
}

// Map one page of the open file `fd` at `off`, and unmap it: what is left is an
// idle entry, or nothing where the file maps privately.
static bool map_once(struct Spoor *fd, u64 off) {
    spoor_ref(fd);                   // the mapping's own
    struct Burrow *b = image_lookup_or_create(fd, off, PAGE_SIZE, /*exec=*/false,
                                              BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (!b) { spoor_clunk(fd); return false; }
    burrow_unref(b);
    return true;
}

static void keep_reset(void) {
    image_cache_evict_idle_for_test();
    g_image_handovers = 0;
    g_image_keep_closes = 0;
}

void test_image_handover_when_only_the_cache_is_left(void) {
    // An open file mapped through two windows, both gone, then closed.
    keep_reset();
    struct Spoor *fd = mk_spoor_keep(0xF000, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    bool mapped = map_once(fd, 0) && map_once(fd, PAGE_SIZE);
    u32 open_h = g_image_handovers;
    spoor_clunk(fd);
    u32 closed_h = g_image_handovers, closed_c = g_image_keep_closes;
    int evicted = image_cache_evict_idle_for_test();
    TEST_ASSERT(mapped, "two windows mapped and unmapped");
    TEST_EXPECT_EQ((u64)open_h, 0ull, "nothing is handed over while the file is open");
    TEST_EXPECT_EQ((u64)closed_h, 1ull, "its close hands it over, once");
    TEST_EXPECT_EQ((u64)closed_c, 0ull, "and the cache keeps it open");
    TEST_EXPECT_EQ(evicted, 2, "in two entries");
    TEST_EXPECT_EQ((u64)g_image_keep_closes, 1ull, "whose eviction closes it, once");
    TEST_EXPECT_EQ((u64)g_image_handovers, 1ull, "with nothing more handed over");

    // A live mapping of the entry holds the entry, not the file.
    keep_reset();
    fd = mk_spoor_keep(0xF001, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    spoor_ref(fd);
    struct Burrow *b = image_lookup_or_create(fd, 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (!b) spoor_clunk(fd);
    spoor_clunk(fd);
    u32 live_h = g_image_handovers;
    if (b) burrow_unref(b);
    TEST_ASSERT(b != NULL, "mapped");
    TEST_EXPECT_EQ((u64)live_h, 1ull, "closed while mapped: handed over at the close");

    // Exec's shape: nothing but the image ever holds the file.
    keep_reset();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor_keep(0xF002, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    u32 installed = g_image_handovers;
    struct Burrow *b2 = image_lookup_or_create(mk_spoor_keep(0xF002, 1), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    u32 hit = g_image_handovers, hit_c = g_image_keep_closes;
    if (b1) burrow_unref(b1);
    if (b2) burrow_unref(b2);
    TEST_ASSERT(b1 != NULL && b2 == b1, "installed, then hit");
    TEST_EXPECT_EQ((u64)installed, 1ull, "the install hands the file over");
    TEST_EXPECT_EQ((u64)hit, 1ull, "a hit hands nothing over");
    TEST_EXPECT_EQ((u64)hit_c, 1ull, "and closes the open it did not need");

    // A private image is no entry: its file is the mapper's to the end.
    keep_reset();
    struct Spoor *p = spoor_alloc(&g_image_keep_priv_dev);
    TEST_ASSERT(p != NULL, "a file with no versioned content");
    struct Burrow *own = image_lookup_or_create(p, 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (own) burrow_unref(own);
    else     spoor_clunk(p);
    TEST_ASSERT(own != NULL, "mapped privately");
    TEST_EXPECT_EQ((u64)g_image_handovers, 0ull, "never handed over");
    TEST_EXPECT_EQ((u64)g_image_keep_closes, 1ull, "closed with its mapping");
    keep_reset();
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "cleaned");
}

// What a strip takes is spare until it is free, and the caller frees it: `between` is the pool's count of
// spare pages before that.
static u32 strip_and_free(struct Burrow *b, u32 want, u32 *between) {
    struct page *leaving = NULL;
    capacity_step_begin();
    const u32 taken = burrow_image_strip(b, want, &leaving);
    *between = capacity_pool_spare();
    while (leaving) {
        struct page *pg = leaving;
        leaving  = pg->next;
        pg->next = NULL;
        free_pages(pg, 0);
    }
    capacity_step_end();
    return taken;
}

// An idle image that gives pages up, or goes, was in nobody's way before and is not for a moment in
// between: with the pool a page short of a WARNING, and a page above leaving one, nobody is told.
void test_image_an_idle_one_goes_quietly(void) {
    u64 some[2], all[2];
    u32 freed = 0, spare = 0, under_way = 0, level[2];
    (void)image_cache_evict_idle_for_test();
    for (u32 high = 0; high < 2; high++) {
        struct Burrow *b = image_lookup_or_create(mk_spoor(0x5A02, 1), 0, 8 * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        TEST_ASSERT(b != NULL, "an image");
        for (size_t i = 0; i < 6; i++) burrow_file_install_page_for_test(b, i);
        const u32 before = capacity_pool_spare(), pool = capacity_pool_pages();
        burrow_unref(b);
        spare += capacity_pool_spare() - before;
        struct account_query q;
        account_query_fill(account_root(), &q);     // the level that was left, before the room is small
        u32 parked = pool - (pool - 1u) / 8u - 1u + high - capacity_pool_taken();
        capacity_pool_park_for_test(parked);
        account_query_fill(account_root(), &q);
        if (high) {
            const u32 back = (u32)pressure_excess(pool, capacity_pool_taken()) - 1u;
            capacity_pool_unpark_for_test(back);
            parked -= back;
            account_query_fill(account_root(), &q);
        }
        level[high] = q.level;
        const u64 told = pressure_told_for_test();
        u32 between = 0;
        freed += strip_and_free(b, 2, &between);
        under_way += between - before;
        some[high] = pressure_told_for_test() - told;
        (void)image_cache_evict_idle_for_test();
        all[high] = pressure_told_for_test() - told;
        capacity_pool_unpark_for_test(parked);
        account_query_fill(account_root(), &q);
    }
    TEST_ASSERT(level[0] == ACCOUNT_NORMAL && level[1] == ACCOUNT_WARNING && spare == 12u && freed == 4u && under_way == 12u,
                "premise: beside either threshold, with six spare pages, also while two are on their way");
    TEST_ASSERT(some[0] == 0u && some[1] == 0u, "it gives two up and nobody is told");
    TEST_ASSERT(all[0] == 0u && all[1] == 0u, "nor when it goes");
}

// So are the nodes over them, which go with the last page below each: who is short by these alone has them.
#define NODES_FAR 600u              // under another leaf than the first pages
void test_image_the_nodes_over_idle_pages_are_spare(void) {
    u32 nodes, idle, between, freed, rest, left, spare, tries = 0;
    bool had;
    do {
        (void)image_cache_evict_idle_for_test();
        const u32 base = capacity_pool_spare();
        struct Burrow *b = image_lookup_or_create(mk_spoor(0x5A03, 1), 0, 2u * NODES_FAR * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        TEST_ASSERT(b != NULL, "an image");
        burrow_file_install_page_for_test(b, 0);
        burrow_file_install_page_for_test(b, 1);
        burrow_file_install_page_for_test(b, NODES_FAR);
        nodes = burrow_image_pages_for_test(b) - burrow_image_resident_count(b);
        burrow_unref(b);
        idle  = capacity_pool_spare() - base;
        freed = strip_and_free(b, 2, &between);
        between -= base;
        rest = capacity_pool_spare() - base;
        test_pool_leave(0);
        had = capacity_charge(rest, false);
        if (had) capacity_uncharge(rest);
        left  = burrow_image_pages_for_test(b);
        spare = capacity_pool_spare() - base;
        (void)image_cache_evict_idle_for_test();
    } while (test_pool_back_moves() != 0u && ++tries < TEST_POOL_TRIES);
    TEST_ASSERT(tries < TEST_POOL_TRIES, "premise: a pool that nobody else moves");
    TEST_EXPECT_EQ(nodes, 3u, "premise: a root, and two leaves");
    TEST_EXPECT_EQ(idle, 6u, "they are spare with the three pages");
    TEST_ASSERT(freed == 3u && between == 6u, "a leaf goes with its last page, and is spare until it is free");
    TEST_EXPECT_EQ(rest, 3u, "a page is left, a leaf and the root");
    TEST_ASSERT(had, "a program has all three");
    TEST_ASSERT(left == 0u && spare == 0u, "and nothing is left or counted");
}

// The pages of an image are spare in the pool while the cache alone holds it, and what it no longer
// has is not. Here its users come and go by a handle; the image fixture has the mappings.
void test_image_idle_pages_are_spare(void) {
    (void)image_cache_evict_idle_for_test();
    const u32 base = capacity_pool_spare();
    struct Burrow *b = image_lookup_or_create(mk_spoor(0x5A00, 1), 0, 4 * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *own = image_lookup_or_create(mk_private_spoor(0x5A01, 1), 0, PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    TEST_ASSERT(b != NULL && own != NULL, "an image, and one that is not the cache's");
    for (size_t i = 0; i < 3; i++) burrow_file_install_page_for_test(b, i);
    burrow_file_install_page_for_test(own, 0);
    burrow_ref(own);
    burrow_unref(own);
    const u32 used = capacity_pool_spare() - base;
    burrow_unref(b);
    const u32 idle = capacity_pool_spare() - base;
    struct Burrow *hit = image_lookup_or_create(mk_spoor(0x5A00, 1), 0, 4 * PAGE_SIZE, false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    const u32 found = capacity_pool_spare() - base;
    burrow_unref(hit);
    const u32 again = capacity_pool_spare() - base, charged = capacity_pool_charged();
    u32 between = 0;
    const u32 freed = strip_and_free(b, 2, &between);
    const u32 stripped = capacity_pool_spare() - base, fewer = charged - capacity_pool_charged();
    const u32 walked = image_cache_idle_pages_for_test();
    (void)image_cache_evict_idle_for_test();
    const u32 left = capacity_pool_spare() - base;
    burrow_unref(own);
    TEST_EXPECT_EQ(used, 0u, "in use, or not the cache's: nothing is spare");
    TEST_EXPECT_EQ(idle, 3u, "its last user goes: its three pages are");
    TEST_ASSERT(hit == b, "it is found again");
    TEST_EXPECT_EQ(found, 0u, "and they are not");
    TEST_EXPECT_EQ(again, 3u, "until that one goes");
    TEST_ASSERT(freed == 2u && fewer >= 2u, "the pool has two of them back");
    TEST_EXPECT_EQ(between - base, 3u, "which are spare until they are free");
    TEST_ASSERT(stripped == 1u && walked == 1u, "one is left");
    TEST_EXPECT_EQ(left, 0u, "and goes with the image");
}

// The reclaim answers how many files it closed: an entry whose file something
// else still holds gives a walk nothing back.
void test_image_reclaim_counts_what_it_closes(void) {
    keep_reset();
    struct Spoor *fd = mk_spoor_keep(0xF010, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    bool mapped = map_once(fd, 0);
    int n_open = image_cache_reclaim_dev('K', 0);
    int live = image_cache_live_count_for_test();
    u32 open_c = g_image_keep_closes;
    spoor_clunk(fd);
    TEST_ASSERT(mapped, "mapped and unmapped");
    TEST_EXPECT_EQ(n_open, 0, "an open file's entry gives nothing back");
    TEST_EXPECT_EQ(live, 0, "though it goes");
    TEST_EXPECT_EQ((u64)open_c, 0ull, "with the file still open");
    TEST_EXPECT_EQ((u64)g_image_keep_closes, 1ull, "until its own close");
    TEST_EXPECT_EQ((u64)g_image_handovers, 0ull, "which has nothing to hand over");

    // Two windows of one closed file are one file.
    keep_reset();
    fd = mk_spoor_keep(0xF011, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    mapped = map_once(fd, 0) && map_once(fd, PAGE_SIZE);
    spoor_clunk(fd);
    int n_two = image_cache_reclaim_dev('K', 0);
    TEST_ASSERT(mapped, "two windows mapped and unmapped");
    TEST_EXPECT_EQ(n_two, 1, "one file given back");
    TEST_EXPECT_EQ((u64)g_image_keep_closes, 1ull, "and closed");
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "both entries gone");
}

// A file that lost a name: its idle images go at once, one in use with its last user, and no
// other file's do, neither then nor when that last user lets go.
void test_image_a_lost_name_lets_the_file_go(void) {
    keep_reset();
    struct Spoor *fd = mk_spoor_keep(0xF020, 1), *other = mk_spoor_keep(0xF021, 1);
    TEST_ASSERT(fd != NULL && other != NULL, "two open files");
    bool mapped = map_once(fd, 0) && map_once(fd, PAGE_SIZE) && map_once(other, 0);
    spoor_ref(fd);
    struct Burrow *used = image_lookup_or_create(fd, 2 * PAGE_SIZE, PAGE_SIZE, /*exec=*/false,
                                                 BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    if (!used) spoor_clunk(fd);
    spoor_clunk(fd);

    image_cache_name_gone('K', 1, 0xF020);              // the same number on another device
    image_cache_name_gone('J', 0, 0xF020);              // and of another kind
    int before = image_cache_live_count_for_test();
    image_cache_name_gone('K', 0, 0xF020);
    int after = image_cache_live_count_for_test();
    u32 closed_in_use = g_image_keep_closes;
    int refs = used ? burrow_handle_count(used) : -1;
    if (used) burrow_unref(used);                        // its last user
    int idle = image_cache_live_count_for_test();
    u32 closed = g_image_keep_closes;
    u64 made = image_cache_creates_for_test();
    bool again = map_once(other, 0);
    made = image_cache_creates_for_test() - made;
    spoor_clunk(other);
    int left = image_cache_evict_idle_for_test();

    TEST_ASSERT(mapped && used != NULL && again, "three idle images and one in use");
    TEST_EXPECT_EQ(before, 4, "control: another file's name is none of theirs");
    TEST_EXPECT_EQ(after, 2, "the file's two idle images are gone");
    TEST_EXPECT_EQ((u64)closed_in_use, 0ull, "the one in use has the file open");
    TEST_EXPECT_EQ(refs, 2, "and is an entry still");
    TEST_EXPECT_EQ(idle, 1, "it goes with its last user");
    TEST_EXPECT_EQ((u64)closed, 1ull, "and the file is closed");
    TEST_EXPECT_EQ(made, 0ull, "the other file's image is the one that stays");
    TEST_EXPECT_EQ(left, 1, "and the only one");
}

// The images of a file leave a few at a time, and all of them.
void test_image_a_lost_name_takes_every_window(void) {
    enum { WINDOWS = 20 };
    keep_reset();
    struct Spoor *fd = mk_spoor_keep(0xF060, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    bool mapped = true;
    for (u32 i = 0; i < WINDOWS; i++) mapped = map_once(fd, (u64)i * PAGE_SIZE) && mapped;
    spoor_clunk(fd);
    int before = image_cache_live_count_for_test();
    image_cache_name_gone('K', 0, 0xF060);
    int after = image_cache_live_count_for_test();
    u32 closed = g_image_keep_closes;
    (void)image_cache_evict_idle_for_test();

    TEST_ASSERT(mapped, "mapped through many windows");
    TEST_EXPECT_EQ(before, (int)WINDOWS, "each an idle image");
    TEST_EXPECT_EQ(after, 0, "none is left");
    TEST_EXPECT_EQ((u64)closed, 1ull, "and the file is closed");
}

// The name goes on one CPU and the last user on another. Each looks at what the other did in the
// hold in which it does its own part, so in every order one of them lets the image go, and one alone.
static struct Burrow   *g_meet;
static enum burrow_hold g_meet_at;
static void meet(const struct Burrow *v, enum burrow_hold at) {
    (void)v;
    if (at != g_meet_at) return;
    burrow_hold_hook_for_test(NULL, NULL);
    if (at == BURROW_AFTER_DROP) image_cache_name_gone('K', 0, 0xF050);
    else                         burrow_unref(g_meet);
}
void test_image_a_lost_name_meets_the_last_drop(void) {
    bool made = true, idle[3] = { false, true, true };
    int  live[3] = { -1, -1, -1 };
    u32  closed[3] = { 0, 0, 0 };
    for (u32 at = BURROW_BEFORE_MARK; at <= BURROW_AFTER_DROP; at++) {
        keep_reset();
        struct Spoor *fd = mk_spoor_keep(0xF050, 1);
        g_meet = fd ? image_lookup_or_create(fd, 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false) : NULL;
        if (!g_meet) {
            spoor_clunk(fd);
            made = false;
            break;
        }
        g_meet_at = (enum burrow_hold)at;
        burrow_hold_hook_for_test(g_meet, meet);
        if (at == BURROW_AFTER_DROP) burrow_unref(g_meet);
        else                         idle[at] = burrow_lose_name(g_meet);
        burrow_hold_hook_for_test(NULL, NULL);
        live[at]   = image_cache_live_count_for_test();
        closed[at] = g_image_keep_closes;
    }
    keep_reset();

    TEST_ASSERT(made, "an image in use, three times");
    TEST_ASSERT(idle[BURROW_BEFORE_MARK], "the user went first: the mark finds the image idle");
    TEST_EXPECT_EQ(live[BURROW_BEFORE_MARK], 1, "which is for the one that marks to let go");
    TEST_ASSERT(!idle[BURROW_AFTER_MARK], "the mark went first: it found the image in use");
    TEST_EXPECT_EQ(live[BURROW_AFTER_MARK], 0, "and the user, who sees the mark, lets it go");
    TEST_EXPECT_EQ((u64)closed[BURROW_AFTER_MARK], 1ull, "with its file");
    TEST_EXPECT_EQ(live[BURROW_AFTER_DROP], 0, "a user who saw no mark leaves it to the name");
    TEST_EXPECT_EQ((u64)closed[BURROW_AFTER_DROP], 1ull, "and the file is closed once");
}

// The number of a file that was removed can be another's while an image of the old one is in use.
// The old one's last user takes none of the new one's images, nor marks them.
void test_image_a_lost_names_number_is_anothers(void) {
    keep_reset();
    struct Spoor *fd[2] = { mk_spoor_keep(0xF040, 1), mk_spoor_keep(0xF040, 2) };
    TEST_ASSERT(fd[0] != NULL && fd[1] != NULL, "two files of one number, one after the other");
    struct Burrow *used[2] = { NULL, NULL };
    bool mapped = true;
    for (u32 i = 0; i < 2; i++) {
        spoor_ref(fd[i]);
        used[i] = image_lookup_or_create(fd[i], 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        if (!used[i]) spoor_clunk(fd[i]);
        if (i == 0) image_cache_name_gone('K', 0, 0xF040);
        else        mapped = map_once(fd[1], PAGE_SIZE);
        spoor_clunk(fd[i]);
    }
    int live0 = image_cache_live_count_for_test();
    if (used[0]) burrow_unref(used[0]);
    int live1 = image_cache_live_count_for_test();
    if (used[1]) burrow_unref(used[1]);
    int live2 = image_cache_live_count_for_test();
    u32 closed = g_image_keep_closes;
    int left = image_cache_evict_idle_for_test();

    TEST_ASSERT(mapped && used[0] != NULL && used[1] != NULL && used[0] != used[1], "an image each, and an idle one of the new file");
    TEST_EXPECT_EQ(live0, 3, "all of them entries");
    TEST_EXPECT_EQ(live1, 2, "the old file's goes with its last user, alone");
    TEST_EXPECT_EQ(live2, 2, "the new file's stay when nobody uses them");
    TEST_EXPECT_EQ((u64)closed, 1ull, "one file was closed");
    TEST_EXPECT_EQ(left, 2, "until they are evicted");
}

// A file can have another name. An image in use that lost one serves whoever maps the file
// by the other, and goes with the last of them; the image that comes after it stays.
void test_image_a_lost_name_and_another(void) {
    keep_reset();
    struct Spoor *fd = mk_spoor_keep(0xF030, 1);
    TEST_ASSERT(fd != NULL, "an open file");
    struct Burrow *used[2] = { NULL, NULL };
    u64 made[3];
    for (u32 i = 0; i < 2; i++) {
        spoor_ref(fd);
        used[i] = image_lookup_or_create(fd, 0, PAGE_SIZE, /*exec=*/false, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
        if (!used[i]) spoor_clunk(fd);
        if (i == 0) { image_cache_name_gone('K', 0, 0xF030); image_cache_name_gone('K', 0, 0xF030); }
    }
    bool one = used[0] != NULL && used[0] == used[1];
    if (used[0]) burrow_unref(used[0]);
    int  live0 = image_cache_live_count_for_test();
    if (used[1]) burrow_unref(used[1]);
    int  live1 = image_cache_live_count_for_test();
    made[0] = image_cache_creates_for_test();
    bool mapped = map_once(fd, 0);
    made[1] = image_cache_creates_for_test();
    mapped = map_once(fd, 0) && mapped;
    made[2] = image_cache_creates_for_test();
    int  live2 = image_cache_live_count_for_test();
    spoor_clunk(fd);
    int  left = image_cache_evict_idle_for_test();

    TEST_ASSERT(one, "the second mapper has the image of the first");
    TEST_EXPECT_EQ(live0, 1, "one of its two users is left");
    TEST_EXPECT_EQ(live1, 0, "it goes with the last");
    TEST_ASSERT(mapped, "the file is mapped again, twice");
    TEST_EXPECT_EQ(made[1] - made[0], 1ull, "by a new image");
    TEST_EXPECT_EQ(made[2] - made[1], 0ull, "and by that one again");
    TEST_EXPECT_EQ(live2, 1, "which stays");
    TEST_EXPECT_EQ(left, 1, "until it is evicted");
}

// The reclaim for one session evicts only that device's idle entries.
void test_image_reclaim_dev_takes_only_its_idle(void) {
    image_cache_evict_idle_for_test();
    struct Burrow *b1 = image_lookup_or_create(mk_spoor_dev(0xF100, 1, 7), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b2 = image_lookup_or_create(mk_spoor_dev(0xF101, 1, 7), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    struct Burrow *b3 = image_lookup_or_create(mk_spoor_dev(0xF102, 1, 8), 0, PAGE_SIZE, /*exec=*/true, BURROW_FILE_LIMIT_UNKNOWN, NULL, false);
    bool created = b1 && b2 && b3;
    if (b1) burrow_unref(b1);   // idle
    if (b3) burrow_unref(b3);   // idle, another device
    int n1 = image_cache_reclaim_dev('I', 7);
    int live = image_cache_live_count_for_test();
    int n2 = image_cache_reclaim_dev('I', 7);
    if (b2) burrow_unref(b2);   // idle now
    int n3 = image_cache_reclaim_dev('I', 7);
    int n4 = image_cache_reclaim_dev('I', 8);
    image_cache_evict_idle_for_test();
    TEST_ASSERT(created, "three images");
    TEST_EXPECT_EQ(n1, 1, "device 7's idle entry");
    TEST_EXPECT_EQ(live, 2, "the one in use and the other device's stay");
    TEST_EXPECT_EQ(n2, 0, "an image in use is not reclaimed");
    TEST_EXPECT_EQ(n3, 1, "idle once its last holder lets go");
    TEST_EXPECT_EQ(n4, 1, "control: device 8's own reclaim takes its entry");
    TEST_EXPECT_EQ(image_cache_live_count_for_test(), 0, "cleaned");
}
